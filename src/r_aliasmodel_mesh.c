/*
Copyright (C) 1996-1997 Id Software, Inc.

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
// gl_mesh.c: triangle model functions

#include <limits.h>
#include "quakedef.h"
#include "gl_model.h"
#include "r_local.h"
#include "r_aliasmodel.h"
#include "glsl/constants.glsl"

#ifdef RENDERER_OPTION_MODERN_OPENGL
void GLM_CreateAliasModelVAO(void);
#endif

// Links of the vertices of a pose, as indexes into the pose
typedef struct pose_vertex_s {
	int first; // first vertex at the same position
	int next;  // for a first vertex, the next one in its hash bucket or -1
	int count; // for a first vertex, the number of vertices at its position
} pose_vertex_t;

// Equal for positions that VectorCompare finds equal, which includes 0 and -0
static unsigned int R_HashPosition(const float *position)
{
	unsigned int bits, hash = 0;
	float value;
	int i;

	for (i = 0; i < 3; ++i) {
		value = position[i] == 0 ? 0 : position[i];
		memcpy(&bits, &value, sizeof(bits));
		hash = (hash ^ bits) * 0x9E3779B1u;
		hash ^= hash >> 15;
	}
	return hash;
}

// Gives the vertices of a pose that share a position the average of their normals.
// Also used by .md3
void GL_AliasModelFixNormals(vbo_model_vert_t* vbo_buffer, int v, int vertsPerPose)
{
	vbo_model_vert_t *verts = vbo_buffer + v;
	pose_vertex_t *links;
	size_t num_buckets = 1;
	int *buckets;
	int j;

	if (vertsPerPose < 2) {
		return;
	}

	while (num_buckets < (size_t)vertsPerPose) {
		num_buckets *= 2;
	}
	buckets = Q_malloc(num_buckets * sizeof(*buckets));
	memset(buckets, -1, num_buckets * sizeof(*buckets));
	links = Q_malloc(vertsPerPose * sizeof(*links));

	// The first vertex at a position collects the sum of the normals
	for (j = 0; j < vertsPerPose; ++j) {
		int *bucket, first;

		links[j].first = j;
		links[j].count = 1;
		// A position with a NaN equals none
		if (!VectorCompare(verts[j].position, verts[j].position)) {
			continue;
		}

		bucket = &buckets[R_HashPosition(verts[j].position) & (num_buckets - 1)];
		for (first = *bucket; first >= 0; first = links[first].next) {
			if (VectorCompare(verts[first].position, verts[j].position)) {
				break;
			}
		}

		if (first >= 0) {
			VectorAdd(verts[first].normal, verts[j].normal, verts[first].normal);
			links[j].first = first;
			links[first].count++;
		}
		else if (!(verts[j].flags & AM_VERTEX_NORMALFIXED)) {
			links[j].next = *bucket;
			*bucket = j;
		}
	}

	for (j = 0; j < vertsPerPose; ++j) {
		int first = links[j].first;

		if (first != j) {
			VectorCopy(verts[first].normal, verts[j].normal);
			verts[j].flags |= AM_VERTEX_NORMALFIXED;
		}
		else if (links[j].count > 1) {
			VectorScale(verts[j].normal, 1.0f / links[j].count, verts[j].normal);
		}
	}

	Q_free(links);
	Q_free(buckets);
}

void GL_PrepareAliasModel(model_t* m, aliashdr_t* hdr)
{
	// 
	extern float r_avertexnormals[NUMVERTEXNORMALS][3];
	vbo_model_vert_t* vbo_buffer;
	int pose, j, k, v;

	v = 0;
	hdr->poseverts = hdr->vertsPerPose = 3 * hdr->numtris;
	m->vertsInVBO = hdr->vertsPerPose * hdr->numposes;
	m->temp_vbo_buffer = vbo_buffer = Q_malloc_named(m->vertsInVBO * sizeof(vbo_model_vert_t), m->name);

	// 
	for (pose = 0; pose < hdr->numposes; ++pose) {
		v = pose * hdr->vertsPerPose;
		for (j = 0; j < hdr->numtris; ++j) {
			for (k = 0; k < 3; ++k, ++v) {
				trivertx_t* src;
				float x, y, z, s, t;
				int l;
				int vert = triangles[j].vertindex[k];

				src = &poseverts[pose][vert];

				l = src->lightnormalindex < NUMVERTEXNORMALS ? src->lightnormalindex : 0;
				x = src->v[0] * hdr->scale[0] + hdr->scale_origin[0];
				y = src->v[1] * hdr->scale[1] + hdr->scale_origin[1];
				z = src->v[2] * hdr->scale[2] + hdr->scale_origin[2];
				if (m->modhint == MOD_EYES) {
					x *= 2;
					y *= 2;
					z *= 2;
					z -= 30;
				}
				s = stverts[vert].s;
				t = stverts[vert].t;

				if (!triangles[j].facesfront && stverts[vert].onseam) {
					s += pheader->skinwidth / 2;	// on back side
				}
				s = (s + 0.5) / pheader->skinwidth;
				t = (t + 0.5) / pheader->skinheight;

				memset(&vbo_buffer[v], 0, sizeof(vbo_buffer[v]));
				VectorSet(vbo_buffer[v].position, x, y, z);
				vbo_buffer[v].texture_coords[0] = s;
				vbo_buffer[v].texture_coords[1] = t;
				VectorCopy(r_avertexnormals[l], vbo_buffer[v].normal);
				vbo_buffer[v].flags = 0;
				vbo_buffer[v].lightnormalindex = l;
			}
		}

		GL_AliasModelFixNormals(vbo_buffer, pose * hdr->vertsPerPose, hdr->vertsPerPose);
	}
}

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
extern cvar_t gl_program_aliasmodels;
#define R_GLSLAliasModelRendering() ((!R_UseImmediateOpenGL()) || gl_program_aliasmodels.integer)
#else
#define R_GLSLAliasModelRendering() (1)
#endif

static int alias_buffers_build; // counts the builds of the alias model buffers

void R_AliasModelPopulateVBO(model_t* mod, vbo_model_vert_t* aliasModelBuffer, int position)
{
	// Don't delete if using immediate mode as we loop over them ourselves
	if (mod->temp_vbo_buffer && R_GLSLAliasModelRendering()) {
		memcpy(aliasModelBuffer + position, mod->temp_vbo_buffer, mod->vertsInVBO * sizeof(vbo_model_vert_t));

		mod->vbo_start = position;
		mod->vbo_build = alias_buffers_build;
		Q_free(mod->temp_vbo_buffer);
	}
}

static void R_ImportSpriteCoordsToVBO(vbo_model_vert_t* verts, int* position)
{
	verts = &verts[*position];

	memset(verts, 0, sizeof(vbo_model_vert_t) * 4);

	VectorSet(verts[0].position, 0, -1, -1);
	verts[0].texture_coords[0] = 1;
	verts[0].texture_coords[1] = 1;
	verts[0].flags = 0;

	VectorSet(verts[1].position, 0, -1, 1);
	verts[1].texture_coords[0] = 1;
	verts[1].texture_coords[1] = 0;
	verts[1].flags = 1;

	VectorSet(verts[2].position, 0, 1, 1);
	verts[2].texture_coords[0] = 0;
	verts[2].texture_coords[1] = 0;
	verts[2].flags = 2;

	VectorSet(verts[3].position, 0, 1, -1);
	verts[3].texture_coords[0] = 0;
	verts[3].texture_coords[1] = 1;
	verts[3].flags = 3;

	*position += 4;
}

static void R_ImportModelToVBO(model_t* mod, vbo_model_vert_t* aliasmodel_data, int* new_vbo_position)
{
	if (mod->type == mod_alias || mod->type == mod_alias3) {
		R_AliasModelPopulateVBO(mod, aliasmodel_data, *new_vbo_position);
		*new_vbo_position += mod->vertsInVBO;
	}
	else if (mod->type == mod_sprite) {
		mod->vbo_start = 0;
	}
	else if (mod->type == mod_brush) {
		mod->vbo_start = 0;
	}
}

// Alias models loaded outside the map's model lists, which every build of the alias model buffers takes too.
// An entry stays while a keeper claims it; each keeper is a bit of its own.
typedef struct kept_alias_model_s {
	model_t *mod;
	int keepers;
} kept_alias_model_t;

static kept_alias_model_t *kept_models;
static int kept_model_count;
static int kept_model_size;
static qbool alias_buffers_outdated; // the map's model lists gained an alias model since the last build

// Fails only for a model that is not an alias model
qbool R_KeepAliasModel(model_t *mod, r_alias_keeper_t keeper)
{
	int i;

	if (!mod || mod->type != mod_alias) {
		return false;
	}
	for (i = 0; i < kept_model_count; ++i) {
		if (kept_models[i].mod == mod) {
			kept_models[i].keepers |= keeper;
			return true;
		}
	}
	if (kept_model_count == kept_model_size) {
		kept_model_size = kept_model_size ? kept_model_size * 2 : 64;
		kept_models = Q_realloc(kept_models, kept_model_size * sizeof(kept_models[0]));
	}
	kept_models[kept_model_count].mod = mod;
	kept_models[kept_model_count].keepers = keeper;
	++kept_model_count;
	return true;
}

// Ends the keeper's claims; a model nobody keeps stays in the buffers until the next build
void R_ReleaseAliasModels(r_alias_keeper_t keeper)
{
	int i, count = 0;

	for (i = 0; i < kept_model_count; ++i) {
		kept_models[i].keepers &= ~keeper;
		if (kept_models[i].keepers) {
			kept_models[count++] = kept_models[i];
		}
	}
	kept_model_count = count;
}

int R_KeptAliasModelCount(void)
{
	return kept_model_count;
}

// NULL when the model's file can't be loaded (any more)
model_t *R_KeptAliasModel(int i)
{
	model_t *mod = kept_models[i].mod;

	return mod->cached_data || Mod_ForNameTolerant(mod->name, false) ? mod : NULL;
}

// The map's model lists gained a model after the alias model buffers were built
void R_AliasModelListedLate(model_t *mod)
{
	if (mod && mod->type == mod_alias) {
		alias_buffers_outdated = true;
	}
}

// Whether the vertices of an alias model are where its draws read them from
qbool R_AliasModelInBuffers(model_t *mod)
{
	if (!buffers.supported || !mod || !(mod->cached_data || Mod_ForNameTolerant(mod->name, false)) || mod->type != mod_alias) {
		return false;
	}
	if (R_GLSLAliasModelRendering()) {
		return mod->vbo_build == alias_buffers_build && !mod->temp_vbo_buffer && R_BufferReferenceIsValid(r_buffer_aliasmodel_vertex_data);
	}
	// lerped from the model's own vertices into a pose buffer that grows as needed
	return true;
}

// Builds the alias model buffers again when a model they should hold is missing from them.
// Runs before anything of a frame is drawn, so no draw of the frame reads replaced buffers.
void R_AliasModelBuffersFrame(void)
{
	double start;
	int i;

	if (!buffers.supported || !R_GLSLAliasModelRendering()) {
		return;
	}
	for (i = 0; i < kept_model_count && !alias_buffers_outdated; ++i) {
		model_t *mod = R_KeptAliasModel(i);

		if (mod && mod->type == mod_alias && !R_AliasModelInBuffers(mod)) {
			alias_buffers_outdated = true;
		}
	}
	if (!alias_buffers_outdated) {
		return;
	}

	// an error in the reload is not raised again every frame
	alias_buffers_outdated = false;
	start = Sys_DoubleTime();
	Mod_ReloadPresentModels();
	if (!R_BufferReferenceIsValid(r_buffer_instance_number)) {
		R_CreateInstanceVBO();
	}
	R_CreateAliasModelVBO();
	Com_DPrintf("Alias model buffers built again in %.1f ms\n", (Sys_DoubleTime() - start) * 1000);
}

// Adds the vertices of an alias model to the length of the vertex buffer,
// which must fit in the int size in bytes that buffers.Create takes
static void R_AddAliasModelVertices(const model_t *mod, int *vbo_length)
{
	if (mod && (mod->type == mod_alias || mod->type == mod_alias3)) {
		if (mod->vertsInVBO > INT_MAX / (int)sizeof(vbo_model_vert_t) - *vbo_length) {
			Host_Error("R_CreateAliasModelVBO: vertex buffer too large to add %s", mod->name);
		}
		*vbo_length += mod->vertsInVBO;
	}
}

void R_CreateAliasModelVBO(void)
{
	vbo_model_vert_t* aliasModelData;
	int new_vbo_position = 0;
	int required_vbo_length = 4;
	int i;

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	// Fixed-function rendering interpolates each pose from the model's CPU vertices.
	if (!R_GLSLAliasModelRendering()) {
		GLC_AllocateAliasPoseBuffer();
		return;
	}
#endif

	for (i = 1; i < MAX_MODELS; ++i) {
		R_AddAliasModelVertices(cl.model_precache[i], &required_vbo_length);
	}

	for (i = 0; i < MAX_VWEP_MODELS; i++) {
		R_AddAliasModelVertices(cl.vw_model_precache[i], &required_vbo_length);
	}

	// custom models are explicitly loaded by client, not notified by server
	for (i = 0; i < custom_model_count; ++i) {
		R_AddAliasModelVertices(Mod_CustomModel(i, false), &required_vbo_length);
	}

	for (i = 0; i < kept_model_count; ++i) {
		R_AddAliasModelVertices(R_KeptAliasModel(i), &required_vbo_length);
	}
	++alias_buffers_build;
	alias_buffers_outdated = false;

	// Go back through all models, populating VBO content
	aliasModelData = Q_malloc(required_vbo_length * sizeof(vbo_model_vert_t));

	// VBO starts with simple-model/sprite vertices
	R_ImportSpriteCoordsToVBO(aliasModelData, &new_vbo_position);

	for (i = 1; i < MAX_MODELS; ++i) {
		model_t* mod = cl.model_precache[i];

		if (mod) {
			R_ImportModelToVBO(mod, aliasModelData, &new_vbo_position);
		}
	}

	for (i = 0; i < MAX_VWEP_MODELS; i++) {
		model_t* mod = cl.vw_model_precache[i];

		if (mod) {
			R_ImportModelToVBO(mod, aliasModelData, &new_vbo_position);
		}
	}

	for (i = 0; i < custom_model_count; ++i) {
		model_t* mod = Mod_CustomModel(i, false);

		if (mod) {
			R_ImportModelToVBO(mod, aliasModelData, &new_vbo_position);
		}
	}

	for (i = 0; i < kept_model_count; ++i) {
		model_t* mod = R_KeptAliasModel(i);

		if (mod) {
			R_ImportModelToVBO(mod, aliasModelData, &new_vbo_position);
		}
	}

	buffers.Create(r_buffer_aliasmodel_vertex_data, buffertype_vertex, "aliasmodel-vertex-data", required_vbo_length * sizeof(vbo_model_vert_t), aliasModelData, bufferusage_reuse_many_frames);
#ifdef RENDERER_OPTION_MODERN_OPENGL
	if (R_UseModernOpenGL()) {
		GLM_CreateAliasModelVAO();
#ifdef EZQ_GL_BINDINGPOINT_ALIASMODEL_SSBO
		aliasModel_ssbo = buffers.Create(buffertype_storage, "aliasmodel-vertex-ssbo", required_vbo_length * sizeof(vbo_model_vert_t), aliasModelData, bufferusage_constant_data);
		buffers.BindBase(aliasModel_ssbo, EZQ_GL_BINDINGPOINT_ALIASMODEL_SSBO);
#endif
	}
#endif
	Q_free(aliasModelData);

#ifdef RENDERER_OPTION_CLASSIC_OPENGL
	if (R_UseImmediateOpenGL()) {
		GLC_AllocateAliasPoseBuffer();
	}
#endif
}
