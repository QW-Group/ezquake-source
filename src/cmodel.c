/*
This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// cmodel.c - collision model.

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "common.h"
#include "cvar.h"
#endif

#include <inttypes.h>
#include <limits.h>

typedef struct cnode_s {
	// common with leaf
	int                contents; // 0, to differentiate from leafs
	struct cnode_s     *parent;

	// node specific
	mplane_t           *plane;
	struct cnode_s     *children[2];
} cnode_t;

typedef struct cleaf_s {
	// common with node
	int                contents;         // a negative contents number
	struct cnode_s     *parent;

	// leaf specific
	byte               ambient_sound_level[NUM_AMBIENTS];
	int                visofs;           // offset into the map-owned compressed PVS, or -1
} cleaf_t;

// A BSP owns its planes and hulls. Only the world supplies visibility and entities.
typedef struct {
	const char *tag;
	qbool halflife;
	cmodel_t *models;
	mplane_t *planes;
	cnode_t *nodes;
	mclipnode_t *clipnodes;
	cleaf_t *leafs;
	int numcmodels, numplanes, numnodes, numclipnodes, numleafs, visleafs;
} cm_geometry_t;

static cm_geometry_t cm_world;
static cmodel_t		map_cmodels[MAX_MAP_MODELS];
static char			loadname[32];	// for hunk tags
static char			map_name[MAX_QPATH];
static unsigned int	map_checksum, map_checksum2;

static byte			*map_pvs_novis;
static byte			*map_pvs_decompressed;
static byte			*map_visdata;       // retained compressed rows for on-demand lookup
static int			map_vislength;
static size_t		map_vis_matrixbytes;

static byte			*map_pvs;					// fully expanded and decompressed
static byte			*map_phs;					// only valid if we are the server
static int			map_vis_rowbytes;			// for both pvs and phs
static int			map_vis_rowlongs;			// map_vis_rowbytes / 4

static char			*map_entitystring;

static mphysicsnormal_t* map_physicsnormals;     // must be same number as clipnodes to save reallocations in worst case scenario

// lumps immediately follow:
typedef struct {
	char lumpname[24];
	int fileofs;
	int filelen;
} bspx_lump_t;

static bspx_lump_t* CM_LoadBSPX(vfsfile_t* vf, dheader_t* header, bspx_header_t *xheader);
static byte* CM_BSPX_ReadLump(vfsfile_t* vf, bspx_header_t *xheader, bspx_lump_t* lump, char* lumpname, int* plumpsize);
static byte *DecompressVis(const byte *in);

/*
===============================================================================

HULL BOXES

===============================================================================
*/

static hull_t		box_hull;
static mclipnode_t	box_clipnodes[6];
static mplane_t		box_planes[6];

/*
** CM_InitBoxHull
**
** Set up the planes and clipnodes so that the six floats of a bounding box
** can just be stored out and get a proper hull_t structure.
*/
static void CM_InitBoxHull(void)
{
	int side, i;

	box_hull.clipnodes = box_clipnodes;
	box_hull.planes = box_planes;
	box_hull.firstclipnode = 0;
	box_hull.lastclipnode = 5;

	for (i = 0; i < 6; i++) {
		box_clipnodes[i].planenum = i;
		side = i & 1;
		box_clipnodes[i].children[side] = CONTENTS_EMPTY;
		box_clipnodes[i].children[side ^ 1] = (i != 5) ? (i + 1) : CONTENTS_SOLID;
		box_planes[i].type = i >> 1;
		box_planes[i].normal[i >> 1] = 1;
	}
}

/*
** CM_HullForBox
**
** To keep everything totally uniform, bounding boxes are turned into small
** BSP trees instead of being compared directly.
*/
hull_t *CM_HullForBox (vec3_t mins, vec3_t maxs)
{
	box_planes[0].dist = maxs[0];
	box_planes[1].dist = mins[0];
	box_planes[2].dist = maxs[1];
	box_planes[3].dist = mins[1];
	box_planes[4].dist = maxs[2];
	box_planes[5].dist = mins[2];

	return &box_hull;
}

// the hull of a map model that fits a moving box best, by the width of the box
hull_t *CM_ModelHullForSize(cmodel_t *model, vec3_t mins, vec3_t maxs)
{
	float width = maxs[0] - mins[0];

	if (width < 3) {
		return &model->hulls[0];
	}
	if (width <= 32) {
		return &model->hulls[1];
	}
	return &model->hulls[2];
}

int CM_CachedHullPointContents(hull_t* hull, int num, vec3_t p, float* min_dist)
{
	mclipnode_t* node;
	mplane_t* plane;
	float d;

	*min_dist = 999;
	while (num >= 0) {
		if (num < hull->firstclipnode || num > hull->lastclipnode) {
			if (cm_world.halflife && hull->planes == cm_world.planes && num == hull->lastclipnode + 1) {
				return CONTENTS_EMPTY;
			}
			Sys_Error("CM_HullPointContents: bad node number");
		}

		node = hull->clipnodes + num;
		plane = hull->planes + node->planenum;

		d = PlaneDiff(p, plane);
		if (d < 0) {
			*min_dist = min(*min_dist, -d);
			num = node->children[1];
		}
		else {
			*min_dist = min(*min_dist, d);
			num = node->children[0];
		}
	}

	return num;
}

int CM_HullPointContents(hull_t *hull, int num, vec3_t p)
{
	mclipnode_t *node;
	mplane_t *plane;
	float d;

	while (num >= 0) {
		if (num < hull->firstclipnode || num > hull->lastclipnode) {
			if (cm_world.halflife && hull->planes == cm_world.planes && num == hull->lastclipnode + 1) {
				return CONTENTS_EMPTY;
			}
			Sys_Error("CM_HullPointContents: bad node number");
		}

		node = hull->clipnodes + num;
		plane = hull->planes + node->planenum;

		d = PlaneDiff(p, plane);
		num = (d < 0) ? node->children[1] : node->children[0];
	}

	return num;
}

/*
===============================================================================

LINE TESTING IN HULLS

===============================================================================
*/

// 1/32 epsilon to keep floating point happy
#define	DIST_EPSILON	0.03125

enum { TR_EMPTY, TR_SOLID, TR_BLOCKED };

typedef struct {
	hull_t *hull;
	trace_t	trace;
	int leafcount;
} hulltrace_local_t;

//====================
int RecursiveHullTrace (hulltrace_local_t *htl, int num, float p1f, float p2f, const vec3_t p1, const vec3_t p2)
{
	mplane_t	*plane;
	float		t1, t2;
	mclipnode_t *node;
	int			i;
	int			nearside;
	float		frac, midf;
	vec3_t		mid;
	int			check, oldcheck;
	hull_t *hull = htl->hull;
	trace_t *trace = &htl->trace;

start:
	if (num < 0) {
		// this is a leaf node
		htl->leafcount++;
		if (num == CONTENTS_SOLID) {
			if (htl->leafcount == 1)
				trace->startsolid = true;
			return TR_SOLID;
		}
		else {
			if (num == CONTENTS_EMPTY)
				trace->inopen = true;
			else
				trace->inwater = true;
			return TR_EMPTY;
		}
	}

	// FIXME, check at load time
	if (num < hull->firstclipnode || num > hull->lastclipnode)
	{
		if (cm_world.halflife && hull->planes == cm_world.planes && num == hull->lastclipnode + 1)
			return TR_EMPTY;
		Sys_Error ("RecursiveHullTrace: bad node number");
	}

	node = hull->clipnodes + num;

	//
	// find the point distances
	//
	plane = hull->planes + node->planenum;

	if (plane->type < 3) {
		t1 = p1[plane->type] - plane->dist;
		t2 = p2[plane->type] - plane->dist;
	}
	else {
		t1 = DotProduct (plane->normal, p1) - plane->dist;
		t2 = DotProduct (plane->normal, p2) - plane->dist;
	}

	// see which sides we need to consider
	if (t1 >= 0 && t2 >= 0) {
		num = node->children[0];	// go down the front side
		goto start;
	}
	if (t1 < 0 && t2 < 0) {
		num = node->children[1];	// go down the back side
		goto start;
	}

	// find the intersection point
	frac = t1 / (t1 - t2);
	frac = bound (0, frac, 1);
	midf = p1f + (p2f - p1f)*frac;
	for (i = 0; i < 3; i++)
		mid[i] = p1[i] + frac*(p2[i] - p1[i]);

	// move up to the node
	nearside = (t1 < t2) ? 1 : 0;
	check = RecursiveHullTrace (htl, node->children[nearside], p1f, midf, p1, mid);
	if (check == TR_BLOCKED)
		return check;

	// if we started in solid, allow us to move out to an empty area
	if (check == TR_SOLID && (trace->inopen || trace->inwater))
		return check;
	oldcheck = check;

	// go past the node
	check = RecursiveHullTrace (htl, node->children[1 - nearside], midf, p2f, mid, p2);
	if (check == TR_EMPTY || check == TR_BLOCKED)
		return check;

	if (oldcheck != TR_EMPTY)
		return check;	// still in solid

	// near side is empty, far side is solid
	// this is the impact point
	if (!nearside) {
		VectorCopy (plane->normal, trace->plane.normal);
		trace->plane.dist = plane->dist;
	}
	else {
		VectorNegate (plane->normal, trace->plane.normal);
		trace->plane.dist = -plane->dist;
	}

	// put the final point DIST_EPSILON pixels on the near side
	if (t1 < t2)
		frac = (t1 + DIST_EPSILON) / (t1 - t2);
	else
		frac = (t1 - DIST_EPSILON) / (t1 - t2);
	frac = bound (0, frac, 1);
	midf = p1f + (p2f - p1f)*frac;
	for (i = 0; i < 3; i++)
		mid[i] = p1[i] + frac*(p2[i] - p1[i]);

	trace->fraction = midf;
	VectorCopy (mid, trace->endpos);
	// External clipnode numbers have no matching entry in the world normal table.
	if (hull == &box_hull || hull->planes == cm_world.planes) {
		trace->physicsnormal = !nearside ? num + 1 : -(num + 1);
	}

	return TR_BLOCKED;
}

trace_t CM_HullTrace (hull_t *hull, vec3_t start, vec3_t end)
{
	int check;

	// this structure is passed as a pointer to RecursiveHullTrace
	// so as not to use much stack but still be thread safe
	hulltrace_local_t htl;
	htl.hull = hull;
	htl.leafcount = 0;
	// fill in a default trace
	memset (&htl.trace, 0, sizeof(htl.trace));
	htl.trace.fraction = 1;
	htl.trace.startsolid = false;
	VectorCopy (end, htl.trace.endpos);

	check = RecursiveHullTrace (&htl, hull->firstclipnode, 0, 1, start, end);

	if (check == TR_SOLID) {
		htl.trace.startsolid = htl.trace.allsolid = true;
		// it would be logical to set fraction to 0, but original id code
		// would leave it at 1.   We emulate that just in case.
		// (FIXME: is it just QW, or NQ as well?)
		//htl.trace.fraction = 0;
		VectorCopy (start, htl.trace.endpos);
	}

	return htl.trace;
}

//===========================================================================

int	CM_NumInlineModels (void)
{
	return cm_world.numcmodels;
}

char *CM_EntityString (void)
{
	return map_entitystring;
}

int CM_Leafnum (const cleaf_t *leaf)
{
	assert (leaf);
	return leaf - cm_world.leafs;
}

int	CM_LeafAmbientLevel (const cleaf_t *leaf, int ambient_channel)
{
	assert ((unsigned)ambient_channel <= NUM_AMBIENTS);
	assert (leaf);

	return leaf->ambient_sound_level[ambient_channel];
}

// always returns a valid cleaf_t pointer
cleaf_t *CM_PointInLeaf (const vec3_t p)
{
	float d;
	cnode_t *node;
	mplane_t *plane;

	if (!cm_world.numnodes)
		Host_Error ("CM_PointInLeaf: numnodes == 0");

	node = cm_world.nodes;
	while (1) {
		if (node->contents < 0) {
			return (cleaf_t *)node;
		}

		plane = node->plane;
		d = DotProduct(p, plane->normal) - plane->dist;
		node = (d > 0) ? node->children[0] : node->children[1];
	}

	return NULL; // never reached
}


byte *CM_LeafPVS (const cleaf_t *leaf)
{
	if (leaf == cm_world.leafs)
		return map_pvs_novis;

	if (map_pvs)
		return map_pvs + (size_t)(leaf - 1 - cm_world.leafs) * map_vis_rowbytes;
	if (!map_visdata || leaf->visofs == -1)
		return map_pvs_novis;
	return DecompressVis(map_visdata + leaf->visofs);
}

// Width of a borrowed visibility row, including initialized word padding.
int CM_PVSRowBytes(void)
{
	return map_vis_rowbytes;
}

/*
** only the server may call this
*/
byte *CM_LeafPHS (const cleaf_t *leaf)
{
	if (leaf == cm_world.leafs)
		return map_pvs_novis;

	if (!map_phs) {
		return NULL;
	}

	return map_phs + (size_t)(leaf - 1 - cm_world.leafs) * map_vis_rowbytes;
}

/*
=============================================================================

The PVS must include a small area around the client to allow head bobbing
or other small motion on the client side.  Otherwise, a bob might cause an
entity that should be visible to not show up, especially when the bob
crosses a waterline.

=============================================================================
*/

static int	fatbytes;
static byte	*map_pvs_fatpvs;
static vec3_t	fatpvs_org;

static void AddToFatPVS_r (cnode_t *node)
{
	int i;
	float d;
	byte *pvs;
	mplane_t *plane;

	while (1)
	{ // if this is a leaf, accumulate the pvs bits
		if (node->contents < 0)
		{
			if (node->contents != CONTENTS_SOLID)
			{
				pvs = CM_LeafPVS ( (cleaf_t *)node);
				for (i=0 ; i<fatbytes ; i++)
					map_pvs_fatpvs[i] |= pvs[i];
			}
			return;
		}

		plane = node->plane;
		d = DotProduct (fatpvs_org, plane->normal) - plane->dist;
		if (d > 8)
			node = node->children[0];
		else if (d < -8)
			node = node->children[1];
		else
		{ // go down both
			AddToFatPVS_r (node->children[0]);
			node = node->children[1];
		}
	}
}

/*
=============
CM_FatPVS

Calculates a PVS that is the inclusive or of all leafs within 8 pixels of the
given point.
=============
*/
byte *CM_FatPVS (vec3_t org)
{
	VectorCopy (org, fatpvs_org);

	fatbytes = map_vis_rowbytes;
	memset (map_pvs_fatpvs, 0, fatbytes);
	AddToFatPVS_r (cm_world.nodes);
	return map_pvs_fatpvs;
}


/*
** Recursively build a list of leafs touched by a rectangular volume
*/
static int leafs_count;
static int leafs_maxcount;
static qbool leafs_overflow;
static int *leafs_list;
static int leafs_topnode;
static vec3_t leafs_mins, leafs_maxs;

static void FindTouchedLeafs_r(const cnode_t *node)
{
	mplane_t *splitplane;
	cleaf_t *leaf;
	int sides;

	while (1) {
		if (node->contents == CONTENTS_SOLID) {
			return;
		}

		// the node is a leaf
		if (node->contents < 0) {
			if (leafs_count == leafs_maxcount) {
				leafs_overflow = true;
				return;
			}

			leaf = (cleaf_t *)node;
			leafs_list[leafs_count++] = leaf - cm_world.leafs;
			return;
		}

		// NODE_MIXED
		splitplane = node->plane;
		sides = BOX_ON_PLANE_SIDE(leafs_mins, leafs_maxs, splitplane);

		// recurse down the contacted sides
		if (sides == 1) {
			node = node->children[0];
		}
		else if (sides == 2) {
			node = node->children[1];
		}
		else {
			if (leafs_topnode == -1) {
				leafs_topnode = node - cm_world.nodes;
			}
			FindTouchedLeafs_r(node->children[0]);
			node = node->children[1];
		}
	}
}

/*
** Returns an array filled with leaf nums
*/
int CM_FindTouchedLeafs (const vec3_t mins, const vec3_t maxs, int leafs[], int maxleafs, int headnode, int *topnode)
{
	leafs_count = 0;
	leafs_maxcount = maxleafs;
	leafs_list = leafs;
	leafs_topnode = -1;
	leafs_overflow = false;
	VectorCopy (mins, leafs_mins);
	VectorCopy (maxs, leafs_maxs);

	FindTouchedLeafs_r (&cm_world.nodes[headnode]);

	if (leafs_overflow) {
		leafs_count = -1;
	}

	if (topnode)
		*topnode = leafs_topnode;

	return leafs_count;
}


/*
===============================================================================

                          BRUSHMODEL LOADING

===============================================================================
*/

static void CM_LoadEntities (byte *buffer, int length)
{
	if (!length) {
		map_entitystring = NULL;
		return;
	}
	map_entitystring = (char *) Hunk_AllocName ((size_t)length + 1, loadname);
	memcpy (map_entitystring, buffer, length);
	map_entitystring[length] = '\0';
}


/*
=================
CM_SubmodelHeadNode

Checks the head node of hull hullnum of submodel modelnum: a node, or
contents when negative. Hull 0 must have a node, as the renderer requires.
qbsp gives a hull that is a single leaf the number of nodes written before
it, which is one past the last node when no model with nodes follows; such
a hull is empty. A Quake map leaves hull 3 unused, and some compilers write
garbage there.
=================
*/
static int CM_SubmodelHeadNode (cm_geometry_t *g, int modelnum, int hullnum, int headnode)
{
	int count = (hullnum == 0) ? g->numnodes : g->numclipnodes;

	if (hullnum == 3 && !g->halflife)
		return headnode;
	if (headnode == count)
		return CONTENTS_EMPTY;
	if (headnode > count || (hullnum == 0 && headnode < 0))
		Host_Error ("CM_LoadMap: model %d has bad head node %d in hull %d (%d nodes)", modelnum, headnode, hullnum, count);

	return headnode;
}

/*
=================
CM_LoadSubmodels
=================
*/
static void CM_LoadSubmodels (cm_geometry_t *g, byte *buffer, int length)
{
	dmodel_t *in;
	cmodel_t *out;
	int i, j, count;

	in = (dmodel_t *) buffer;

	if (length % sizeof(*in))
		Host_Error ("CM_LoadMap: funny lump size");

	count = length / sizeof(*in);

	if (count < 1)
		Host_Error ("Map with no models");

	if (count > MAX_MAP_MODELS)
		Host_Error ("Map has too many models (%d vs %d)", count, MAX_MAP_MODELS);

	if (!g->models) {
		g->models = Hunk_AllocName(count * sizeof(*out), g->tag);
	}
	out = g->models;
	g->numcmodels = count;

	g->visleafs = LittleLong (in[0].visleafs);

	for (i = 0; i < count; i++, in++, out++)
	{
		for (j = 0; j < 3; j++) {
			// spread the mins / maxs by a pixel
			out->mins[j] = LittleFloat (in->mins[j]) - 1;
			out->maxs[j] = LittleFloat (in->maxs[j]) + 1;
			out->origin[j] = LittleFloat (in->origin[j]);
		}
		for (j = 0; j < MAX_MAP_HULLS; j++) {
			out->hulls[j].planes = g->planes;
			out->hulls[j].clipnodes = g->clipnodes;
			out->hulls[j].firstclipnode = CM_SubmodelHeadNode (g, i, j, LittleLong (in->headnode[j]));
			out->hulls[j].lastclipnode = g->numclipnodes - 1;
		}

		VectorClear (out->hulls[0].clip_mins);
		VectorClear (out->hulls[0].clip_maxs);

		if (g->halflife)
		{
			VectorSet (out->hulls[1].clip_mins, -16, -16, -36);
			VectorSet (out->hulls[1].clip_maxs, 16, 16, 36);

			VectorSet (out->hulls[2].clip_mins, -32, -32, -36);
			VectorSet (out->hulls[2].clip_maxs, 32, 32, 36);
			// not really used
			VectorSet (out->hulls[3].clip_mins, -16, -16, -18);
			VectorSet (out->hulls[3].clip_maxs, 16, 16, 18);
		}
		else
		{
			VectorSet (out->hulls[1].clip_mins, -16, -16, -24);
			VectorSet (out->hulls[1].clip_maxs, 16, 16, 32);

			VectorSet (out->hulls[2].clip_mins, -32, -32, -24);
			VectorSet (out->hulls[2].clip_maxs, 32, 32, 64);
		}
	}
}

/*
=================
CM_SetParents

Sets the node and leaf parents, walking the node trees from node 0 and from
every submodel's headnode without recursion. Rejects a node reached twice,
trees deeper than MAX_NODE_DEPTH, and a world tree that reaches a leaf past
the visible leafs, which have no visibility row. Call after CM_LoadSubmodels.
=================
*/
#define MAX_NODE_DEPTH 4096

static void CM_SetParents (cm_geometry_t *g)
{
	int *stack, *depth;
	int i, j, sp, root, num;
	cnode_t *node, *child;

	stack = (int *) Hunk_TempAllocMore (g->numnodes * sizeof(*stack));
	depth = (int *) Hunk_TempAllocMore (g->numnodes * sizeof(*depth));
	memset (depth, 0, g->numnodes * sizeof(*depth));

	// node 0 first, then the submodels
	for (i = -1; i < g->numcmodels; i++) {
		root = (i < 0) ? 0 : g->models[i].hulls[0].firstclipnode;
		if (root < 0 || root >= g->numnodes || depth[root])
			continue;

		g->nodes[root].parent = NULL;
		depth[root] = 1;
		stack[0] = root;
		sp = 1;

		while (sp) {
			node = g->nodes + stack[--sp];
			for (j = 0; j < 2; j++) {
				child = node->children[j];
				child->parent = node;
				if (child->contents < 0) {
					num = (cleaf_t *)child - g->leafs;
					if (i < 0 && num > g->visleafs)
						Host_Error ("CM_LoadMap: world node %d reaches leaf %d past the %d visible leafs",
							(int)(node - g->nodes), num, g->visleafs);
					continue; // leafs may be shared
				}

				num = child - g->nodes;
				if (depth[num])
					Host_Error ("CM_LoadMap: node %d is reached twice", num);
				depth[num] = depth[node - g->nodes] + 1;
				if (depth[num] > MAX_NODE_DEPTH)
					Host_Error ("CM_LoadMap: node tree is deeper than %d", MAX_NODE_DEPTH);
				stack[sp++] = num;
			}
		}
	}
}

/*
=================
CM_CheckClipHulls

Walks each model's clip hulls from their headnodes without recursion and
rejects a clipnode that appears twice on one path. Clipnodes may be shared.
=================
*/
static void CM_CheckClipHulls (cm_geometry_t *g)
{
	int *stack;
	byte *side, *state; // state: 0 not seen, 1 on the current path, 2 done
	int i, j, sp, num, child;

	if (!g->numclipnodes)
		return;

	stack = (int *) Hunk_TempAllocMore (g->numclipnodes * sizeof(*stack));
	side = (byte *) Hunk_TempAllocMore (g->numclipnodes);
	state = (byte *) Hunk_TempAllocMore (g->numclipnodes);
	memset (state, 0, g->numclipnodes);

	for (i = 0; i < g->numcmodels; i++) {
		for (j = 1; j < MAX_MAP_HULLS; j++) {
			num = g->models[i].hulls[j].firstclipnode;
			if (num < 0 || num >= g->numclipnodes || state[num])
				continue;

			state[num] = 1;
			stack[0] = num;
			side[0] = 0;
			sp = 1;

			while (sp) {
				num = stack[sp - 1];
				if (side[sp - 1] == 2) {
					state[num] = 2;
					sp--;
					continue;
				}

				child = g->clipnodes[num].children[side[sp - 1]++];
				// contents, a bad number left to the hull code, or checked already
				if (child < 0 || child >= g->numclipnodes || state[child] == 2)
					continue;
				if (state[child] == 1)
					Host_Error ("CM_LoadMap: clipnode %d loops in model %d hull %d", child, i, j);

				state[child] = 1;
				stack[sp] = child;
				side[sp] = 0;
				sp++;
			}
		}
	}
}

/*
=================
CM_NodePlane
=================
*/
static mplane_t *CM_NodePlane (cm_geometry_t *g, int p)
{
	if (p < 0 || p >= g->numplanes)
		Host_Error ("CM_LoadMap: bad node plane %d (%d planes)", p, g->numplanes);

	return g->planes + p;
}

/*
=================
CM_NodeChild

A node child is a node (p >= 0) or a leaf (-1 - p).
Call after CM_LoadLeafs and once numnodes is set.
=================
*/
static cnode_t *CM_NodeChild (cm_geometry_t *g, int p)
{
	if (p >= 0) {
		if (p >= g->numnodes)
			Host_Error ("CM_LoadMap: bad node child %d (%d nodes)", p, g->numnodes);
		return g->nodes + p;
	}

	p = -1 - p;
	if (p >= g->numleafs)
		Host_Error ("CM_LoadMap: bad leaf child %d (%d leafs)", p, g->numleafs);
	// nodes and leafs are told apart by contents < 0
	if (g->leafs[p].contents >= 0)
		Host_Error ("CM_LoadMap: leaf %d has bad contents %d", p, g->leafs[p].contents);

	return (cnode_t *)(g->leafs + p);
}

/*
=================
CM_LoadNodes
=================
*/
static void CM_LoadNodes (cm_geometry_t *g, byte *buffer, int length)
{
	int i, j, count, p;
	dnode_t *in;
	cnode_t *out;

	in = (dnode_t *) buffer;
	if (length % sizeof(*in))
		Host_Error ("CM_LoadMap: funny lump size");

	count = length / sizeof(*in);
	if (count < 1)
		Host_Error ("CM_LoadMap: map with no nodes");
	out = (cnode_t *) Hunk_AllocName ( count*sizeof(*out), g->tag);

	g->nodes = out;
	g->numnodes = count;

	for (i = 0; i < count; i++, in++, out++)
	{
		p = LittleLong(in->planenum);
		out->plane = CM_NodePlane(g, p);

		for (j=0 ; j<2 ; j++)
		{
			// Read the child unsigned so that a map may have more than 32767
			// nodes; a value past the last node is a leaf.
			p = (unsigned short)LittleShort (in->children[j]);
			if (p >= count)
				p -= 0x10000;
			out->children[j] = CM_NodeChild(g, p);
		}
	}
}

static void CM_LoadNodes29a(cm_geometry_t *g, byte *buffer, int length)
{
	int i, j, count, p;
	dnode29a_t *in;
	cnode_t *out;

	in = (dnode29a_t *) buffer;
	if (length % sizeof(*in))
		Host_Error("CM_LoadMap: funny lump size");

	count = length / sizeof(*in);
	if (count < 1)
		Host_Error("CM_LoadMap: map with no nodes");
	out = (cnode_t *)Hunk_AllocName(count * sizeof(*out), g->tag);

	g->nodes = out;
	g->numnodes = count;

	for (i = 0; i < count; i++, in++, out++) {
		p = LittleLong(in->planenum);
		out->plane = CM_NodePlane(g, p);

		for (j = 0; j < 2; j++) {
			p = LittleLong(in->children[j]);
			out->children[j] = CM_NodeChild(g, p);
		}
	}
}

static void CM_LoadNodesBSP2(cm_geometry_t *g, byte *buffer, int length)
{
	int i, j, count, p;
	dnode_bsp2_t *in;
	cnode_t *out;

	in = (dnode_bsp2_t *) buffer;
	if (length % sizeof(*in))
		Host_Error("CM_LoadMap: funny lump size");

	count = length / sizeof(*in);
	if (count < 1)
		Host_Error("CM_LoadMap: map with no nodes");
	out = (cnode_t *)Hunk_AllocName(count * sizeof(*out), g->tag);

	g->nodes = out;
	g->numnodes = count;

	for (i = 0; i < count; i++, in++, out++) {
		p = LittleLong(in->planenum);
		out->plane = CM_NodePlane(g, p);

		for (j = 0; j < 2; j++) {
			p = LittleLong(in->children[j]);
			out->children[j] = CM_NodeChild(g, p);
		}
	}
}

/*
** CM_LoadLeafs
*/
static void CM_LoadLeafs (cm_geometry_t *g, byte *buffer, int length)
{
	dleaf_t *in;
	cleaf_t *out;
	int i, j, count, p;

	in = (dleaf_t *) buffer;

	if (length % sizeof(*in))
		Host_Error ("CM_LoadMap: funny lump size");
	count = length / sizeof(*in);
	if (count < 1)
		Host_Error ("CM_LoadMap: map with no leafs");
	out = (cleaf_t *) Hunk_AllocName ( count*sizeof(*out), g->tag);

	g->leafs = out;
	g->numleafs = count;

	for (i = 0; i < count; i++, in++, out++) {
		p = LittleLong(in->contents);
		out->contents = p;
		out->visofs = LittleLong(in->visofs);
		for (j = 0; j < 4; j++)
			out->ambient_sound_level[j] = in->ambient_level[j];
	}
}

static void CM_LoadLeafs29a (cm_geometry_t *g, byte *buffer, int length)
{
	dleaf29a_t *in;

	cleaf_t *out;
	int i, j, count, p;

	in = (dleaf29a_t *) buffer;
	if (length % sizeof(*in)) {
		Host_Error("CM_LoadMap: funny lump size");
	}

	count = length / sizeof(*in);
	if (count < 1) {
		Host_Error("CM_LoadMap: map with no leafs");
	}
	out = Hunk_AllocName ( count*sizeof(*out), g->tag);

	g->leafs = out;
	g->numleafs = count;

	for (i = 0; i < count; i++, in++, out++) {
		p = LittleLong(in->contents);
		out->contents = p;
		out->visofs = LittleLong(in->visofs);
		for (j = 0; j < 4; j++)
			out->ambient_sound_level[j] = in->ambient_level[j];
	}

}

static void CM_LoadLeafsBSP2 (cm_geometry_t *g, byte *buffer, int length)
{
	dleaf_bsp2_t *in;

	cleaf_t *out;
	int i, j, count, p;

	in = (dleaf_bsp2_t *) buffer;

	if (length % sizeof(*in)) {
		Host_Error("CM_LoadMap: funny lump size");
	}

	count = length / sizeof(*in);
	if (count < 1) {
		Host_Error("CM_LoadMap: map with no leafs");
	}
	out = Hunk_AllocName ( count*sizeof(*out), g->tag);

	g->leafs = out;
	g->numleafs = count;

	for (i = 0; i < count; i++, in++, out++) {
		p = LittleLong(in->contents);
		out->contents = p;
		out->visofs = LittleLong(in->visofs);
		for (j = 0; j < 4; j++)
			out->ambient_sound_level[j] = in->ambient_level[j];
	}
}

/*
=================
CM_LoadClipnodes
=================
*/
static void CM_LoadClipnodes(cm_geometry_t *g, byte *buffer, int length)
{
	dclipnode_t *in;
	mclipnode_t *out;
	int i, count;

	in = (dclipnode_t *) buffer;
	if (length % sizeof(*in))
		Host_Error("CM_LoadMap: funny lump size");
	count = length / sizeof(*in);
	out = (mclipnode_t *)Hunk_AllocName(count * sizeof(*out), g->tag);

	g->clipnodes = out;
	g->numclipnodes = count;

	for (i = 0; i < count; i++, out++, in++) {
		out->planenum = LittleLong(in->planenum);
		if (out->planenum < 0 || out->planenum >= g->numplanes)
			Host_Error("CM_LoadMap: clipnode %d has bad plane %d (%d planes)", i, out->planenum, g->numplanes);
		// Read the children unsigned so that a map may have more than 32767
		// clipnodes; a value past the last clipnode is a negative contents.
		out->children[0] = (unsigned short)LittleShort(in->children[0]);
		out->children[1] = (unsigned short)LittleShort(in->children[1]);
		if (out->children[0] >= count)
			out->children[0] -= 0x10000;
		if (out->children[1] >= count)
			out->children[1] -= 0x10000;
	}
}

static void CM_LoadClipnodesBSP2(cm_geometry_t *g, byte *buffer, int length)
{
	dclipnode29a_t *in;
	mclipnode_t *out;
	int i, count;

	in = (void *) buffer;
	if (length % sizeof(*in))
		Host_Error("CM_LoadMap: funny lump size");
	count = length / sizeof(*in);
	out = Hunk_AllocName(count * sizeof(*out), g->tag);

	g->clipnodes = out;
	g->numclipnodes = count;

	for (i = 0; i < count; i++, out++, in++) {
		out->planenum = LittleLong(in->planenum);
		if (out->planenum < 0 || out->planenum >= g->numplanes)
			Host_Error("CM_LoadMap: clipnode %d has bad plane %d (%d planes)", i, out->planenum, g->numplanes);
		out->children[0] = LittleLong(in->children[0]);
		out->children[1] = LittleLong(in->children[1]);
	}
}

static qbool CM_LoadPhysicsNormalsData(byte* data, int datalength)
{
	mphysicsnormal_t* in = (mphysicsnormal_t*)(data + 8);
	int i;

	if (datalength != 8 + sizeof(map_physicsnormals[0]) * cm_world.numclipnodes) {
		return false;
	}

#ifndef CLIENTONLY
	{
		float* cvars = (float*)data;
		extern cvar_t pm_rampjump;

		Cvar_SetValue(&pm_rampjump, LittleFloat(cvars[0]));
	}
#endif
	// Meag: previously the maximum speed was set here but I don't think it should be map-specific (?)

	for (i = 0; i < cm_world.numclipnodes; ++i) {
		map_physicsnormals[i].normal[0] = LittleFloat(in[i].normal[0]);
		map_physicsnormals[i].normal[1] = LittleFloat(in[i].normal[1]);
		map_physicsnormals[i].normal[2] = LittleFloat(in[i].normal[2]);
		map_physicsnormals[i].flags = PHYSICSNORMAL_SET | (int)LittleLong(in[i].flags);
	}
	return true;
}

static void CM_LoadPhysicsNormals(byte *physnormals, int len_physnormals)
{
	// Same logic as .lit file support: load from bspx, allow over-ride with .qpn files
	//   As client-side movement prediction will be incorrect if physics normals don't
	//     match, I strongly recommend the .bspx solution
	int i;
	qbool bspx_loaded = false;

	// Allocate memory, all maps default to rampjump off
#ifndef CLIENTONLY
	{
		extern cvar_t pm_rampjump;
		Cvar_SetValue(&pm_rampjump, 0);
	}
#endif
	map_physicsnormals = Hunk_AllocName(cm_world.numclipnodes * sizeof(map_physicsnormals[0]), loadname);

	// Try and load from BSPX lump
	if (physnormals) {
		bspx_loaded = CM_LoadPhysicsNormalsData(physnormals, len_physnormals);
		if (bspx_loaded) {
			Con_Printf("Loading BSPX physics normals\n");
		}
	}

	// If not supplied, initialise with default values from clipnodes
	if (!bspx_loaded) {
		for (i = 0; i < cm_world.numclipnodes; ++i) {
			VectorCopy(cm_world.planes[cm_world.clipnodes[i].planenum].normal, map_physicsnormals[i].normal);
			map_physicsnormals[i].flags = PHYSICSNORMAL_SET;
		}
	}

	// Now over-ride from external file
	{
		char extfile[MAX_OSPATH];
		int extfilesize = 0;
		void* data = NULL;
		size_t mark;

		mark = Hunk_LowMark();
		snprintf(extfile, sizeof(extfile), "maps/%s.qpn", loadname);
		data = FS_LoadGameHunkFile(extfile, &extfilesize);
		if (data) {
			if (CM_LoadPhysicsNormalsData(data, extfilesize)) {
				Con_Printf("Loading external physics normals\n");
			}
			else {
				Con_Printf("%s is corrupt or wrong size\n", extfile);
			}
			Hunk_FreeToLowMark(mark);
		}
	}
}

/*
=================
CM_MakeHull0

Deplicate the drawing hull structure as a clipping hull
=================
*/
static void CM_MakeHull0(cm_geometry_t *g)
{
	cnode_t *in, *child;
	mclipnode_t *out;
	int i, j, count;

	in = g->nodes;
	count = g->numnodes;
	out = (mclipnode_t *)Hunk_AllocName(count * sizeof(*out), g->tag);

	// fix up hull 0 in all cmodels
	for (i = 0; i < g->numcmodels; i++) {
		g->models[i].hulls[0].clipnodes = out;
		g->models[i].hulls[0].lastclipnode = count - 1;
	}

	// build clipnodes from nodes
	for (i = 0; i < count; i++, out++, in++) {
		out->planenum = in->plane - g->planes;
		for (j = 0; j < 2; j++) {
			child = in->children[j];
			out->children[j] = (child->contents < 0) ? (child->contents) : (child - g->nodes);
		}
	}
}

/*
=================
CM_LoadPlanes
=================
*/
static void CM_LoadPlanes(cm_geometry_t *g, byte *buffer, int length)
{
	int i, j, count, bits;
	mplane_t *out;
	dplane_t *in;

	in = (dplane_t *) buffer;

	if (length % sizeof(*in))
		Host_Error("CM_LoadMap: funny lump size");

	count = length / sizeof(*in);
	if (count < 1)
		Host_Error("CM_LoadMap: map with no planes");
	out = (mplane_t *)Hunk_AllocName(count * sizeof(*out), g->tag);

	g->planes = out;
	g->numplanes = count;

	for (i = 0; i < count; i++, in++, out++) {
		bits = 0;
		for (j = 0; j < 3; j++) {
			out->normal[j] = LittleFloat(in->normal[j]);
			if (out->normal[j] < 0)
				bits |= 1 << j;
		}

		out->dist = LittleFloat(in->dist);
		out->type = LittleLong(in->type);
		out->signbits = bits;
	}
}


/*
** DecompressVis
**
** Decode one semantic row; callers may copy/OR the initialized word padding.
*/
static byte *DecompressVis(const byte *in)
{
	const byte *end = map_visdata + map_vislength;
	byte *out = map_pvs_decompressed;
	int remaining = (int)(((size_t)cm_world.visleafs + 7) >> 3);
	int count;

	memset(out, 0, map_vis_rowbytes);
	while (remaining > 0) {
		if (in >= end)
			Host_Error("DecompressVis: truncated PVS row");
		if (*in) {
			*out++ = *in++;
			remaining--;
			continue;
		}
		in++;
		if (in >= end)
			Host_Error("DecompressVis: truncated PVS run");
		count = *in++;
		if (!count)
			Host_Error("DecompressVis: invalid PVS run");
		// hlvis rounds rows up to a multiple of 64 leafs, so the last zero run may end past the row
		if (count > remaining)
			count = remaining;
		out += count;
		remaining -= count;
	}
	return map_pvs_decompressed;
}

#define MAX_EXPANDED_PVS_BYTES 0x100000

/* Expand small visibility matrices automatically; the full policy forces expansion. */
static qbool CM_ExpandPVS(size_t matrixbytes, cm_vispolicy_t policy)
{
	return policy == CM_VIS_FULL || matrixbytes < MAX_EXPANDED_PVS_BYTES;
}

/* Called once per map. Buffers do not allocate during visibility queries. */
static void CM_AllocPVSBuffers(size_t rowbytes)
{
	map_pvs_novis = (byte *)Hunk_AllocName(rowbytes, "novis");
	memset(map_pvs_novis, 0xff, rowbytes);
	map_pvs_fatpvs = (byte *)Hunk_AllocName(rowbytes, "fatpvs");
	map_pvs_decompressed = (byte *)Hunk_AllocName(rowbytes, "visdec");
}

/* Retain only the representation selected for this map; disk leaves are copied. */
static void CM_BuildPVS(byte *visdata, int vis_len, cm_vispolicy_t policy)
{
	size_t rowbytes;
	int i, offset;
	qbool expand;

	if (cm_world.visleafs < 0 || cm_world.visleafs >= cm_world.numleafs || vis_len < 0)
		Host_Error("CM_BuildPVS: invalid visibility dimensions");
	rowbytes = (((size_t)cm_world.visleafs + 31) >> 5) * 4;
	if (rowbytes > INT_MAX || (cm_world.visleafs && rowbytes > (size_t)-1 / cm_world.visleafs))
		Host_Error("CM_BuildPVS: visibility size overflow");
	map_vis_rowbytes = (int)rowbytes;
	map_vis_rowlongs = map_vis_rowbytes / 4;
	map_vis_matrixbytes = rowbytes * cm_world.visleafs;
	expand = CM_ExpandPVS(map_vis_matrixbytes, policy);
	CM_AllocPVSBuffers(rowbytes);

	map_visdata = NULL;
	map_vislength = vis_len;
	map_pvs = NULL;
	if (vis_len) {
		map_visdata = visdata;
		if (!expand) {
			map_visdata = (byte *)Hunk_AllocName(vis_len, "visdata");
			memcpy(map_visdata, visdata, vis_len);
		}
		for (i = 1; i <= cm_world.visleafs; i++) {
			offset = cm_world.leafs[i].visofs;
			if (offset < -1 || offset >= vis_len)
				Host_Error("CM_BuildPVS: invalid visibility offset");
		}
	}

	if (expand) {
		map_pvs = (byte *)Hunk_AllocName(map_vis_matrixbytes, "pvs");
		for (i = 0; i < cm_world.visleafs; i++) {
			offset = cm_world.leafs[i + 1].visofs;
			memcpy(map_pvs + (size_t)i * rowbytes,
				!vis_len || offset == -1 ? map_pvs_novis : DecompressVis(map_visdata + offset), rowbytes);
		}
	}
	if (expand) {
		map_visdata = NULL;
		map_vislength = 0;
	}
	Con_DPrintf("PVS: mode %d, %d leafs, %d bytes/row, %zu expanded bytes, %s (%d compressed bytes)\n",
		policy, cm_world.visleafs, map_vis_rowbytes, map_vis_matrixbytes,
		map_pvs ? "expanded" : "on demand", vis_len);
}

/*
** CM_BuildPHS
**
** Expands the PVS and calculates the PHS (potentially hearable set)
** Call after CM_BuildPVS (so that map_vis_rowbytes & map_vis_rowlongs are set)
*/
static void CM_BuildPHS (cm_vispolicy_t policy)
{
	int i, j, k, l, index1, bitbyte;
	unsigned *dest, *src;
	byte *scan;

	map_phs = NULL;
	if (policy == CM_VIS_NO_PHS || !map_pvs || !CM_ExpandPVS(map_vis_matrixbytes, policy)) {
		return;
	}

	map_phs = (byte *) Hunk_AllocName (map_vis_matrixbytes, "phs");
	scan = map_pvs;
	dest = (unsigned *)map_phs;
	for (i = 0; i < cm_world.visleafs; i++, dest += map_vis_rowlongs, scan += map_vis_rowbytes)
	{
		// copy from pvs
		memcpy (dest, scan, map_vis_rowbytes);

		// or in hearable leafs
		for (j = 0; j < map_vis_rowbytes; j++)
		{
			bitbyte = scan[j];
			if (!bitbyte)
				continue;
			for (k = 0; k < 8; k++)
			{
				if (! (bitbyte & (1<<k)) )
					continue;
				// or this pvs row into the phs
				index1 = (j<<3) + k;
				if (index1 >= cm_world.visleafs)
					continue;
				src = (unsigned *)map_pvs + (size_t)index1 * map_vis_rowlongs;
				for (l = 0; l < map_vis_rowlongs; l++)
					dest[l] |= src[l];
			}
		}
	}
}



/*
** hunk was reset by host, so the data is no longer valid
*/
void CM_InvalidateMap (void)
{
	map_name[0] = 0;

	// null out the pointers to turn up any attempt to call CM functions
	memset(&cm_world, 0, sizeof(cm_world));
	map_pvs = NULL;
	map_pvs_novis = NULL;
	map_pvs_fatpvs = NULL;
	map_pvs_decompressed = NULL;
	map_visdata = NULL;
	map_vislength = 0;
	map_vis_matrixbytes = 0;
	map_vis_rowbytes = map_vis_rowlongs = 0;
	map_phs = NULL;
	map_entitystring = NULL;
	map_physicsnormals = NULL;
}

static vfsfile_t *CM_OpenMap(const char *name, dheader_t *header, qbool world)
{
	vfsfile_t *vf;
	int i, read;

	vf = FS_OpenVFS(name, "rb", FS_GAME);
	if (!vf) {
		if (world) {
			Host_Error ("CM_OpenMap: %s not found", name);
		}
		return NULL;
	}

	read = VFS_READ(vf, header, sizeof(dheader_t), NULL);
	if (read != sizeof(dheader_t))
	{
		Con_Printf("Failed to read BSP header, got %d of %d bytes\n", read, sizeof(dheader_t));
		VFS_CLOSE(vf);
		return NULL;
	}

	for (i = 0; i < sizeof(dheader_t) / 4; i++) {
		((int *)header)[i] = LittleLong(((int *)header)[i]);
	}

	switch (header->version) {
	case HL_BSPVERSION:
		if (!world) {
			VFS_CLOSE(vf);
			return NULL;
		}
		break;
	case Q1_BSPVERSION:
	case Q1_BSPVERSION2:
	case Q1_BSPVERSION29a:
		break;
	default:
		VFS_CLOSE(vf);
		if (world) {
			Host_Error ("CM_OpenMap: %s has wrong version number (%i should be %i (Quake), %i (HalfLife), %i (BSP2) or %i (2PSB))",
				name, header->version, Q1_BSPVERSION, HL_BSPVERSION, Q1_BSPVERSION2, Q1_BSPVERSION29a);
		}
		return NULL;
	}

	return vf;
}

static qbool CM_CheckLumps(vfsfile_t *vf, dheader_t *header)
{
	int64_t filesize = VFS_GETLEN(vf);
	int i;

	for (i = 0; i < HEADER_LUMPS; i++) {
		lump_t *lump = &header->lumps[i];

		if (lump->fileofs < 0 || lump->filelen < 0 || (int64_t)lump->fileofs + lump->filelen > filesize)
		{
			Con_Printf("Invalid BSP lump %d position, ofs: %d, len: %d, filelen: %" PRId64 "\n",
				i, lump->fileofs, lump->filelen, filesize);
			return false;
		}
	}

	return true;
}

static qbool CM_CalcChecksum(vfsfile_t *f, dheader_t *header, unsigned *checksum, unsigned *checksum2)
{
	byte *buf;
	int i, read;

	// checksum all of the map, except for entities
	map_checksum = map_checksum2 = 0;
	for (i = 0; i < HEADER_LUMPS; i++) {
		if (i == LUMP_ENTITIES)
			continue;

		if (VFS_SEEK(f, header->lumps[i].fileofs, SEEK_SET) < 0)
		{
			Con_Printf("Seek to BSP lump at %d failed\n", header->lumps[i].fileofs);
			return false;
		}

		buf = Hunk_TempAlloc (header->lumps[i].filelen);

		read = VFS_READ(f, buf, header->lumps[i].filelen, NULL);
		if (read != header->lumps[i].filelen)
		{
			Con_Printf("Failed to read BSP lump, got %d of %d bytes\n", read, header->lumps[i].filelen);
			return false;
		}

		map_checksum ^= LittleLong(Com_BlockChecksum(buf, header->lumps[i].filelen));

		if (i == LUMP_VISIBILITY || i == LUMP_LEAFS || i == LUMP_NODES)
			continue;

		map_checksum2 ^= LittleLong(Com_BlockChecksum(buf, header->lumps[i].filelen));
	}

	if (checksum)
		*checksum = map_checksum;

	if (checksum2)
		*checksum2 = map_checksum2;

	return true;
}

static byte *CM_ReadLump(vfsfile_t *vf, lump_t *lump)
{
	byte *out;
	int read;

	if (VFS_SEEK(vf, lump->fileofs, SEEK_SET) < 0)
	{
		Con_Printf("Seek to BSP lump at %d failed\n", lump->fileofs);
		return NULL;
	}
	out = Hunk_TempAllocMore(lump->filelen);

	read = VFS_READ(vf, out, lump->filelen, NULL);
	if (read != lump->filelen)
	{
		Con_Printf("Failed to read BSP lump, got %d of %d bytes\n", read, lump->filelen);
		return NULL;
	}

	return out;
}

static qbool CM_ReadGeometry(vfsfile_t *vf, dheader_t *header, byte **lumps)
{
	static const int indices[] = { LUMP_PLANES, LUMP_LEAFS, LUMP_NODES, LUMP_CLIPNODES, LUMP_MODELS };
	size_t i;

	for (i = 0; i < sizeof(indices) / sizeof(indices[0]); i++) {
		int k = indices[i];
		lumps[k] = CM_ReadLump(vf, &header->lumps[k]);
		if (!lumps[k]) {
			return false;
		}
	}
	return true;
}

static void CM_LoadGeometry(cm_geometry_t *g, const dheader_t *header, byte **lumps)
{
	g->halflife = header->version == HL_BSPVERSION;
	CM_LoadPlanes(g, lumps[LUMP_PLANES], header->lumps[LUMP_PLANES].filelen);
	if (header->version == Q1_BSPVERSION29a) {
		CM_LoadLeafs29a(g, lumps[LUMP_LEAFS], header->lumps[LUMP_LEAFS].filelen);
		CM_LoadNodes29a(g, lumps[LUMP_NODES], header->lumps[LUMP_NODES].filelen);
		CM_LoadClipnodesBSP2(g, lumps[LUMP_CLIPNODES], header->lumps[LUMP_CLIPNODES].filelen);
	}
	else if (header->version == Q1_BSPVERSION2) {
		CM_LoadLeafsBSP2(g, lumps[LUMP_LEAFS], header->lumps[LUMP_LEAFS].filelen);
		CM_LoadNodesBSP2(g, lumps[LUMP_NODES], header->lumps[LUMP_NODES].filelen);
		CM_LoadClipnodesBSP2(g, lumps[LUMP_CLIPNODES], header->lumps[LUMP_CLIPNODES].filelen);
	}
	else {
		CM_LoadLeafs(g, lumps[LUMP_LEAFS], header->lumps[LUMP_LEAFS].filelen);
		CM_LoadNodes(g, lumps[LUMP_NODES], header->lumps[LUMP_NODES].filelen);
		CM_LoadClipnodes(g, lumps[LUMP_CLIPNODES], header->lumps[LUMP_CLIPNODES].filelen);
	}
	CM_LoadSubmodels(g, lumps[LUMP_MODELS], header->lumps[LUMP_MODELS].filelen);
	CM_SetParents(g);
	CM_CheckClipHulls(g);
	CM_MakeHull0(g);
}

// The external model shares the map's hunk lifetime but has its own hulls.
cmodel_t *CM_LoadExternalModel(const char *name)
{
	dheader_t header;
	cm_geometry_t geometry = { 0 };
	byte *lumps[HEADER_LUMPS];
	vfsfile_t *vf = CM_OpenMap(name, &header, false);
	qbool valid;

	if (!vf) {
		return NULL;
	}
	valid = CM_CheckLumps(vf, &header) && CM_ReadGeometry(vf, &header, lumps);
	VFS_CLOSE(vf);
	if (valid) {
		geometry.tag = "bspmodel";
		CM_LoadGeometry(&geometry, &header, lumps);
	}
	Hunk_TempFlush();
	return geometry.models;
}

/*
** CM_LoadMap
*/
cmodel_t *CM_LoadMap (char *name, qbool clientload, cm_vispolicy_t vispolicy,
                     unsigned *checksum, unsigned *checksum2)
{
	dheader_t header = { 0 };
	vfsfile_t *vf;
	byte *lumps[HEADER_LUMPS], *l_entities, *l_vis;
	bspx_header_t xheader = { 0 };
	bspx_lump_t *xlumps;
	byte *l_physnormals = NULL;
	int l_physnormals_len = 0;

	if (map_name[0]) {
		if (strcmp(name, map_name))
			Con_Printf("CM_LoadMap: '%s' != '%s'\n", name, map_name);

		if (checksum)
			*checksum = map_checksum;
		*checksum2 = map_checksum2;
		return &map_cmodels[0]; // still have the right version
	}

	vf = CM_OpenMap(name, &header, true);
	if (!vf)
	{
		return NULL;
	}

	if (!CM_CheckLumps(vf, &header))
	{
		VFS_CLOSE(vf);
		return NULL;
	}

	if (!CM_CalcChecksum(vf, &header, checksum, checksum2))
	{
		VFS_CLOSE(vf);
		return NULL;
	}

#ifndef CLIENTONLY
	{
		extern cvar_t sv_bspversion, sv_halflifebsp;
		qbool bsp2 = header.version == Q1_BSPVERSION2 || header.version == Q1_BSPVERSION29a;
		Cvar_SetROM(&sv_bspversion, bsp2 ? "2" : "1");
		Cvar_SetROM(&sv_halflifebsp, header.version == HL_BSPVERSION ? "1" : "0");
	}
#endif
	COM_FileBase (name, loadname);

	// Flush to temp zone to leave as much heap available to map loading as possible.
	Hunk_TempFlush();

	if (!CM_ReadGeometry(vf, &header, lumps)) {
		VFS_CLOSE(vf);
		Hunk_TempFlush();
		return NULL;
	}
	l_entities = CM_ReadLump(vf, &header.lumps[LUMP_ENTITIES]);
	l_vis = CM_ReadLump(vf, &header.lumps[LUMP_VISIBILITY]);

	xlumps = CM_LoadBSPX(vf, &header, &xheader);
	if (xlumps)
		l_physnormals = CM_BSPX_ReadLump(vf, &xheader, xlumps, "MVDSV_PHYSICSNORMALS", &l_physnormals_len);

	VFS_CLOSE(vf);

	if (!l_entities || !l_vis)
	{
		Hunk_TempFlush();
		return NULL;
	}

	// load into heap
	cm_world.tag = loadname;
	cm_world.models = map_cmodels;
	CM_LoadGeometry(&cm_world, &header, lumps);
	CM_LoadEntities (l_entities, header.lumps[LUMP_ENTITIES].filelen);
	CM_LoadPhysicsNormals(l_physnormals, l_physnormals_len);

	CM_BuildPVS(l_vis, header.lumps[LUMP_VISIBILITY].filelen, vispolicy);

	if (!clientload) // client doesn't need PHS
		CM_BuildPHS (vispolicy);

	strlcpy (map_name, name, sizeof(map_name));

	// Flush temp zone to leave as much heap available to mods as possible.
	Hunk_TempFlush();

	return &map_cmodels[0];
}

cmodel_t *CM_InlineModel (char *name)
{
	int num;

	if (!name || name[0] != '*')
		Host_Error ("CM_InlineModel: bad name");

	num = atoi (name+1);
	if (num < 1 || num >= cm_world.numcmodels)
		Host_Error ("CM_InlineModel: bad number");

	return &map_cmodels[num];
}

void CM_Init (void)
{
	CM_InitBoxHull ();
}

#ifndef SERVER_ONLY
// Allow in-memory modifications to ground normals...
void CM_PhysicsNormalSet(int num, float x, float y, float z, int flags)
{
	if (num > 0 && num <= cm_world.numclipnodes) {
		VectorSet(map_physicsnormals[num - 1].normal, x, y, z);
		map_physicsnormals[num - 1].flags = flags;
	}
}

// Allow map developer to dump normals
void CM_PhysicsNormalDump(FILE* out, float rampjump, float maxgroundspeed)
{
	if (map_physicsnormals) {
		fwrite(&rampjump, 4, 1, out);
		fwrite(&maxgroundspeed, 4, 1, out);
		fwrite(map_physicsnormals, sizeof(*map_physicsnormals) * cm_world.numclipnodes, 1, out);
	}
}
#endif

mphysicsnormal_t CM_PhysicsNormal(int num)
{
	mphysicsnormal_t ret;
	qbool inverse = num < 0;

	memset(&ret, 0, sizeof(ret));

	num = abs(num);

	if (num > 0 && num <= cm_world.numclipnodes) {
		ret = map_physicsnormals[num - 1];
		if (inverse) {
			VectorNegate(ret.normal, ret.normal);
		}
	}

	return ret;
}

static int CM_BSPX_FindOffset(dheader_t *header, int filesize)
{
	int i, xofs = 0;

	for (i = 0; i < HEADER_LUMPS; i++) {
		xofs = max(xofs, header->lumps[i].fileofs + header->lumps[i].filelen);
	}

	if (xofs + sizeof(bspx_header_t) > filesize) {
		return -1;
	}

	// FTE and ericw-tools put the BSPX header at the next 4-byte boundary
	xofs = (xofs + 3) & ~3;
	if (xofs + sizeof(bspx_header_t) > filesize) {
		return -1;
	}

	return xofs;
}

static qbool CM_BSPX_LoadLumps(bspx_lump_t *lump, int numlumps, int filesize)
{
	int i;

	// byte-swap and check sanity
	for (i = 0; i < numlumps; i++, lump++) {
		lump->lumpname[sizeof(lump->lumpname) - 1] = '\0'; // make sure it ends with zero
		lump->fileofs = LittleLong(lump->fileofs);
		lump->filelen = LittleLong(lump->filelen);
		if (lump->fileofs < 0 || lump->filelen < 0 || (long long)lump->fileofs + lump->filelen > filesize) {
			Con_Printf("Invalid BSPX lump position, ofs: %d, len: %d, filelen: %d\n", lump->fileofs, lump->filelen, filesize);
			return false;
		}
	}

    return true;
}

#ifndef SERVERONLY
// Used by ezquake
void* Mod_BSPX_FindLump(bspx_header_t* bspx_header, char* lumpname, int* plumpsize, byte* mod_base)
{
	int i;
	bspx_lump_t* lump;

	if (!bspx_header) {
		return NULL;
	}

	lump = (bspx_lump_t*)(bspx_header + 1);
	for (i = 0; i < bspx_header->numlumps; i++, lump++) {
		if (!strcmp(lump->lumpname, lumpname)) {
			if (plumpsize) {
				*plumpsize = lump->filelen;
			}
			return mod_base + lump->fileofs;
		}
	}

	return NULL;
}

// Used by ezquake
bspx_header_t* Mod_LoadBSPX(int filesize, byte* mod_base)
{
	dheader_t* header;
	bspx_header_t* xheader;
	bspx_lump_t* lump;
	int xofs;

	// find end of last lump
	header = (dheader_t*)mod_base;
	xofs = CM_BSPX_FindOffset(header, filesize);
	if (xofs < 0) {
		return NULL;
	}

	xheader = (bspx_header_t*)(mod_base + xofs);
	if (memcmp(xheader->id, "BSPX", sizeof(xheader->id))) {
		return NULL;
	}
	xheader->numlumps = LittleLong(xheader->numlumps);

	// CM_BSPX_FindOffset leaves room for the header
	if (xheader->numlumps < 0 || xheader->numlumps > (filesize - xofs - (int)sizeof(bspx_header_t)) / (int)sizeof(bspx_lump_t)) {
		return NULL;
	}

	lump = (bspx_lump_t*)(xheader + 1); // lumps immediately follow the header
	if (!CM_BSPX_LoadLumps(lump, xheader->numlumps, filesize)) {
		return NULL;
	}

	// success
	return xheader;
}

// Returns the offset one past the map data in the .bsp open on vf, counting a
// BSPX directory and lumps after the core lumps, or -1 if the header or a lump
// is invalid. Leaves the file position undefined.
int Mod_BSPX_FindDataEnd(vfsfile_t *vf)
{
	dheader_t header;
	bspx_header_t xheader;
	bspx_lump_t xlump;
	int64_t len;
	int filesize, end, xofs, numlumps, i;

	len = VFS_GETLEN(vf);
	if (len < 0 || len > INT_MAX) {
		return -1;
	}
	filesize = (int)len;

	if (VFS_SEEK(vf, 0, SEEK_SET) < 0 || VFS_READ(vf, &header, sizeof(header), NULL) != sizeof(header)) {
		return -1;
	}
	for (i = 0; i < (int)(sizeof(header) / 4); i++) {
		((int *)&header)[i] = LittleLong(((int *)&header)[i]);
	}

	switch (header.version) {
		case Q1_BSPVERSION:
		case HL_BSPVERSION:
		case Q1_BSPVERSION2:
		case Q1_BSPVERSION29a:
			break;
		default:
			return -1;
	}

	if (!CM_CheckLumps(vf, &header)) {
		return -1;
	}

	// CM_CheckLumps bounded every lump by filesize, so these sums fit an int
	end = 0;
	for (i = 0; i < HEADER_LUMPS; i++) {
		end = max(end, header.lumps[i].fileofs + header.lumps[i].filelen);
	}

	xofs = CM_BSPX_FindOffset(&header, filesize);
	if (xofs < 0) {
		return end;
	}
	if (VFS_SEEK(vf, xofs, SEEK_SET) < 0 || VFS_READ(vf, &xheader, sizeof(xheader), NULL) != sizeof(xheader)) {
		return -1;
	}
	if (memcmp(xheader.id, "BSPX", sizeof(xheader.id))) {
		return end;
	}

	end = xofs + (int)sizeof(xheader);
	numlumps = LittleLong(xheader.numlumps);
	if (numlumps < 0 || numlumps > (filesize - end) / (int)sizeof(xlump)) {
		return -1;
	}
	end += numlumps * (int)sizeof(xlump);

	for (i = 0; i < numlumps; i++) {
		if (VFS_READ(vf, &xlump, sizeof(xlump), NULL) != sizeof(xlump)) {
			return -1;
		}
		xlump.fileofs = LittleLong(xlump.fileofs);
		xlump.filelen = LittleLong(xlump.filelen);
		if (xlump.fileofs < 0 || xlump.filelen < 0 || xlump.filelen > filesize - xlump.fileofs) {
			return -1;
		}
		end = max(end, xlump.fileofs + xlump.filelen);
	}

	return end;
}
#endif

static byte* CM_BSPX_ReadLump(vfsfile_t *vf, bspx_header_t *xheader, bspx_lump_t* lump, char* lumpname, int* plumpsize)
{
	byte *buffer;
	int i, read;

	if (!lump) {
		return NULL;
	}

	for (i = 0; i < xheader->numlumps; i++, lump++) {
		if (!strcmp(lump->lumpname, lumpname)) {
			if (plumpsize) {
				*plumpsize = lump->filelen;
			}

			buffer = Hunk_TempAllocMore(lump->filelen);
			if (VFS_SEEK(vf, lump->fileofs, SEEK_SET) < 0)
			{
				Con_Printf("Seek to BSPX lump at %d failed\n", lump->fileofs);
				return NULL;
			}
			read = VFS_READ(vf, buffer, lump->filelen, NULL);
			if (read != lump->filelen)
			{
				Con_Printf("Failed to read BSPX lump, got %d of %d bytes\n", read, lump->filelen);
				return NULL;
			}

			return buffer;
		}
	}

	return NULL;
}

static bspx_lump_t* CM_LoadBSPX(vfsfile_t *vf, dheader_t *header, bspx_header_t *xheader)
{
	bspx_lump_t* lump;
	int xofs;
	int read, lumpssize;
	int64_t filesize = VFS_GETLEN(vf);

	if (filesize < 0 || filesize > INT_MAX) {
		return NULL;
	}

	// find end of last lump
	xofs = CM_BSPX_FindOffset(header, (int)filesize);
	if (xofs < 0) {
		return NULL;
	}

	if (VFS_SEEK(vf, xofs, SEEK_SET) < 0)
	{
		return NULL;
	}

	read = VFS_READ(vf, xheader, sizeof(bspx_header_t), NULL);
	if (read != sizeof(bspx_header_t) || memcmp(xheader->id, "BSPX", sizeof(xheader->id))) {
		return NULL;
	}

	xheader->numlumps = LittleLong(xheader->numlumps);

	// CM_BSPX_FindOffset leaves room for the header
	if (xheader->numlumps < 0 || xheader->numlumps > (filesize - xofs - (int)sizeof(bspx_header_t)) / (int)sizeof(bspx_lump_t)) {
        Con_Printf("Corrupt BSPX header\n");
		return NULL;
	}

	lumpssize = sizeof(bspx_lump_t) * xheader->numlumps;

	lump = (bspx_lump_t*)Hunk_TempAllocMore(lumpssize);

	read = VFS_READ(vf, lump, lumpssize, NULL);
	if (read != lumpssize)
	{
		Con_Printf("Failed to read BSPX lumps header, got %d of %d bytes\n", read, lumpssize);
		return NULL;
	}

	if (!CM_BSPX_LoadLumps(lump, xheader->numlumps, (int)filesize)) {
		return NULL;
	}

	return lump;
}
