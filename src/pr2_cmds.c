/*
 *  QW262
 *  Copyright (C) 2004  [sd] angel
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 *
 *
 *  
 */

#ifndef CLIENTONLY
#ifdef USE_PR2

#include <limits.h>
#include <stddef.h>

#include "qwsvdef.h"
#include "vm.h"
#include "vm_local.h"

#define SETUSERINFO_STAR          (1<<0) // allow set star keys

const char *pr2_ent_data_ptr;
vm_t *sv_vm = NULL;
extern gameData_t gamedata;
#ifdef SV_HAS_CSQC
extern sizebuf_t csqcmsgbuffer;
#endif

static int PASSFLOAT(float f)
{
	floatint_t fi;
	fi.f = f;
	return fi.i;
}

#if 0 // Provided for completness.
static float GETFLOAT(int i)
{
	floatint_t fi;
	fi.i = i;
	return fi.f;
}
#endif

typedef intptr_t (*ext_syscall_t)(intptr_t *arg);
#ifdef SV_HAS_CSQC
static intptr_t EXT_SetSendNeeded(intptr_t *args);
static intptr_t EXT_SetSendNeeded64(intptr_t *args);
static intptr_t EXT_clientstat(intptr_t *args);
static intptr_t EXT_pointerstat(intptr_t *args);
static intptr_t EXT_globalstat(intptr_t *args);
static intptr_t EXT_QCRequestArg(intptr_t *args);
#endif
static intptr_t EXT_SkipEntityPhysics(intptr_t *args);
static intptr_t EXT_RunStandardPlayerPhysics(intptr_t *args);
static intptr_t EXT_EnableRunClientCommand(intptr_t *args);
static intptr_t EXT_MapGlobal(intptr_t *args);
static intptr_t EXT_MapExtFieldPtr(intptr_t *args);
static intptr_t EXT_SetExtFieldPtr(intptr_t *args);
static intptr_t EXT_GetExtFieldPtr(intptr_t *args);
static intptr_t EXT_RailTrail(intptr_t *args);
struct
{
	char *extname;
	ext_syscall_t fun;
} ext_syscalls[] =
{
	{"MapExtFieldPtr",	EXT_MapExtFieldPtr},
	{"SetExtFieldPtr",	EXT_SetExtFieldPtr},
	{"GetExtFieldPtr",	EXT_GetExtFieldPtr},
	{"railtrail",		EXT_RailTrail},
#ifdef SV_HAS_CSQC
	{"setsendneeded",		EXT_SetSendNeeded},
	{"setsendneeded64",		EXT_SetSendNeeded64},
	{"clientstat",			EXT_clientstat},
	{"pointerstat",			EXT_pointerstat},
	{"globalstat",			EXT_globalstat},
	{"qcrequestarg",		EXT_QCRequestArg},
#endif
	{"SkipEntityPhysics",	EXT_SkipEntityPhysics},
	{"runstandardplayerphysics",	EXT_RunStandardPlayerPhysics},
	{"EnableRunClientCommand",	EXT_EnableRunClientCommand},
	{"map_global",		EXT_MapGlobal},
};
ext_syscall_t ext_syscall_tbl[256];

int NUM_FOR_GAME_EDICT(byte *e)
{
	int b;

	b = (byte *)e - (byte *)sv.game_edicts;
	b /= pr_edict_size;

	if (b < 0 || b >= sv.num_edicts)
		SV_Error("NUM_FOR_GAME_EDICT: bad pointer");

	return b;
}

intptr_t PR2_EntityStringLocation(string_t offset, int max_size);
void static PR2_SetEntityString_model(edict_t *ed, string_t *target, char *s) {
	if (!sv_vm) {
		PR1_SetString(target, s);
		return;
	}

	switch (sv_vm->type) {
	case VMI_NONE:
		PR1_SetString(target, s);
		return;

	case VMI_NATIVE:
		if (sv_vm->pr2_references) {
			char **location =
					(char **)PR2_EntityStringLocation(*target, sizeof(char *));
			if (location) {
				*location = s;
			}
		}
#ifndef idx64
		else if (target) {
			*target = (string_t)s;
		}
#endif
		return;
	case VMI_BYTECODE:
	case VMI_COMPILED: {
		int off = VM_ExplicitPtr2VM(sv_vm, (byte *)s);

		if (sv_vm->pr2_references) {
			string_t *location =
					(string_t *)PR2_EntityStringLocation(*target, sizeof(string_t));

			if (location) {
				*location = off;
			}
		} else {
			*target = off;
		}
	}
		return;
	}

	*target = 0;
}

/*
============
PR2_RunError
 
Aborts the currently executing function
============
*/
void PR2_RunError(char *error, ...)
{
	va_list		argptr;
	char		string[1024];

	va_start(argptr, error);
	vsnprintf(string, sizeof(string), error, argptr);
	va_end(argptr);

	sv_error = true;

	Con_Printf("%s\n", string);

	SV_Error("Program error: %s", string);
}

void PR2_CheckEmptyString(char *s)
{
	if (!s || s[0] <= ' ')
		PR2_RunError("Bad string");
}

void PF2_precache_sound(char *s)
{
	int i;

	if (sv.state != ss_loading)
		PR2_RunError("PF_Precache_*: Precache can only be done in spawn "
		             "functions");
	PR2_CheckEmptyString(s);

	for (i = 0; i < MAX_SOUNDS; i++)
	{
		if (!sv.sound_precache[i])
		{
			sv.sound_precache[i] = s;
			return;
		}
		if (!strcmp(sv.sound_precache[i], s))
			return;
	}

	PR2_RunError ("PF_precache_sound: overflow");
}

void PF2_precache_model(char *s)
{
	int 	i;

	if (sv.state != ss_loading)
		PR2_RunError("PF_Precache_*: Precache can only be done in spawn "
		             "functions");

	PR2_CheckEmptyString(s);

	for (i = 0; i < MAX_MODELS; i++)
	{
		if (!sv.model_precache[i])
		{
			sv.model_precache[i] = s;
			return;
		}
		if (!strcmp(sv.model_precache[i], s))
			return;
	}

	PR2_RunError ("PF_precache_model: overflow");
}

intptr_t PF2_precache_vwep_model(char *s)
{
	int 	i;

	if (sv.state != ss_loading)
		PR2_RunError("PF_Precache_*: Precache can only be done in spawn "
		             "functions");

	PR2_CheckEmptyString(s);

	// the strings are transferred via the stufftext mechanism, hence the stringency
	if (strchr(s, '"') || strchr(s, ';') || strchr(s, '\n'  ) || strchr(s, '\t') || strchr(s, ' '))
		PR2_RunError ("Bad string\n");

	for (i = 0; i < MAX_VWEP_MODELS; i++)
	{
		if (!sv.vw_model_name[i]) {
			sv.vw_model_name[i] = s;
			return i;
		}
	}
	PR2_RunError ("PF_precache_vwep_model: overflow");
	return 0;
}

/*
=================
PF2_setorigin
 
This is the only valid way to move an object without using the physics of the world (setting velocity and waiting).  Directly changing origin will not set internal links correctly, so clipping would be messed up.  This should be called when an object is spawned, and then only if it is teleported.
 
setorigin (entity, origin)
=================
*/

void PF2_setorigin(edict_t *e, float x, float y, float z)
{
	vec3_t origin;

	origin[0] = x;
	origin[1] = y;
	origin[2] = z;

	VectorCopy(origin, e->v->origin);
	SV_AntilagReset(e);
	SV_LinkEdict(e, false);
}

/*
=================
PF2_setsize
 
the size box is rotated by the current angle
 
setsize (entity, minvector, maxvector)
=================
*/
void PF2_setsize(edict_t *e, float x1, float y1, float z1, float x2, float y2, float z2)
{
	// vec3_t min, max;
	e->v->mins[0] = x1;
	e->v->mins[1] = y1;
	e->v->mins[2] = z1;

	e->v->maxs[0] = x2;
	e->v->maxs[1] = y2;
	e->v->maxs[2] = z2;

	VectorSubtract(e->v->maxs, e->v->mins, e->v->size);

	SV_LinkEdict(e, false);
}

/*
=================
PF2_setmodel
 
setmodel(entity, model)
Also sets size, mins, and maxs for inline bmodels
=================
*/
void PF2_setmodel(edict_t *e, char *m)
{
	char		**check;
	int		i;
	cmodel_t	*mod;

	if (!m)
		m = "";
	// check to see if model was properly precached
	for (i = 0, check = sv.model_precache; i < MAX_MODELS && *check; i++, check++)
		if (!strcmp(*check, m))
			break;

	if (i == MAX_MODELS || !*check)
		PR2_RunError("no precache: %s\n", m);

	PR2_SetEntityString_model(e, &e->v->model, m);
	e->v->modelindex = i;

	// if it is an inline model, get the size information for it
	if (m[0] == '*')
	{
		mod = CM_InlineModel (m);
		VectorCopy(mod->mins, e->v->mins);
		VectorCopy(mod->maxs, e->v->maxs);
		VectorSubtract(mod->maxs, mod->mins, e->v->size);
		SV_LinkEdict(e, false);
	}

}

/*
=================
PF2_sprint
 
single print to a specific client
 
sprint(clientent, value)
=================
*/

// trap_SPrint() flags
#define SPRINT_IGNOREINDEMO   (   1<<0) // do not put such message in mvd demo

void PF2_sprint(int entnum, int level, char *s, int flags)
{
	client_t *client, *cl;
	int i;

	if (entnum < 1 || entnum > MAX_CLIENTS)
	{
		Con_Printf("tried to sprint to a non-client %d (%s)\n", entnum, s);
		return;
	}

	client = &svs.clients[entnum - 1];

	// do not print to client in such state
	if (client->state < cs_connected)
		return;

	if (flags & SPRINT_IGNOREINDEMO)
		SV_ClientPrintf2 (client, level, "%s", s); // this does't go to mvd demo
	else
		SV_ClientPrintf  (client, level, "%s", s); // this will be in mvd demo too

	//bliP: spectator print ->
	if ((int)sv_specprint.value & SPECPRINT_SPRINT)
	{
		for (i = 0, cl = svs.clients; i < MAX_CLIENTS; i++, cl++)
		{
			if (!cl->state || !cl->spectator)
				continue;

			if ((cl->spec_track == entnum) && (cl->spec_print & SPECPRINT_SPRINT))
			{
				if (flags & SPRINT_IGNOREINDEMO)
					SV_ClientPrintf2 (cl, level, "%s", s); // this does't go to mvd demo
				else
					SV_ClientPrintf  (cl, level, "%s", s); // this will be in mvd demo too
			}
		}
	}
	//<-
}

/*
=================
PF2_centerprint

single print to a specific client

centerprint(clientent, value)
=================
*/
void PF2_centerprint(int entnum, char *s)
{
	client_t *cl, *spec;
	int i;

	if (entnum < 1 || entnum > MAX_CLIENTS)
	{
		Con_Printf("tried to centerprint to a non-client %d \n", entnum);
		return;
	}

	cl = &svs.clients[entnum - 1];

	ClientReliableWrite_Begin(cl, svc_centerprint, 2 + strlen(s));
	ClientReliableWrite_String(cl, s);

	if (sv.mvdrecording)
	{
		if (MVDWrite_Begin(dem_single, entnum - 1, 2 + strlen(s)))
		{
			MVD_MSG_WriteByte(svc_centerprint);
			MVD_MSG_WriteString(s);
		}
	}

	//bliP: spectator print ->
	if ((int)sv_specprint.value & SPECPRINT_CENTERPRINT)
	{
		for (i = 0, spec = svs.clients; i < MAX_CLIENTS; i++, spec++)
		{
			if (!cl->state || !spec->spectator)
				continue;

			if ((spec->spec_track == entnum) && (cl->spec_print & SPECPRINT_CENTERPRINT))
			{
				ClientReliableWrite_Begin (spec, svc_centerprint, 2 + strlen(s));
				ClientReliableWrite_String (spec, s);
			}
		}
	}
	//<-

}

/*
=================
PF2_ambientsound
 
=================
*/
void PF2_ambientsound(float x, float y, float z, char *samp, float vol,	float attenuation)
{
	int		soundnum;
	vec3_t 	pos;

	pos[0] = x;
	pos[1] = y;
	pos[2] = z;

	if( !samp )
		samp = "";

	soundnum = SV_AmbientSoundIndex(samp);
	if (soundnum < 0)
	{
		Con_Printf("no precache: %s\n", samp);
		return;
	}
	SV_WriteStaticSound(&sv.signon, pos, soundnum, vol * 255, attenuation * 64);
}

/*
=================
PF2_traceline
 
Used for use tracing and shot targeting
Traces are blocked by bbox and exact bsp entityes, and also slide box entities
if the tryents flag is set.
 
traceline (vector1, vector2, tryents)
=================
*/
void PF2_traceline(float v1_x, float v1_y, float v1_z,
					float v2_x, float v2_y, float v2_z,
					int nomonsters, int entnum)
{
	trace_t	trace;
	edict_t	*ent;
	vec3_t v1, v2;

	ent = EDICT_NUM(entnum);
	v1[0] = v1_x;
	v1[1] = v1_y;
	v1[2] = v1_z;

	v2[0] = v2_x;
	v2[1] = v2_y;
	v2[2] = v2_z;

	if (sv_antilag.value == 2)
	{
		if (!(entnum >= 1 && entnum <= MAX_CLIENTS && svs.clients[entnum - 1].isBot)) {
			nomonsters |= MOVE_LAGGED;
		}
	}

	trace = SV_Trace(v1, vec3_origin, vec3_origin, v2, nomonsters, ent);

	pr_global_struct->trace_allsolid = trace.allsolid;
	pr_global_struct->trace_startsolid = trace.startsolid;
	pr_global_struct->trace_fraction = trace.fraction;
	pr_global_struct->trace_inwater = trace.inwater;
	pr_global_struct->trace_inopen = trace.inopen;
	VectorCopy (trace.endpos, pr_global_struct->trace_endpos);
	VectorCopy (trace.plane.normal, pr_global_struct->trace_plane_normal);
	pr_global_struct->trace_plane_dist = trace.plane.dist;

	if (trace.e.ent)
		pr_global_struct->trace_ent = EDICT_TO_PROG(trace.e.ent);
	else
		pr_global_struct->trace_ent = EDICT_TO_PROG(sv.edicts);
}

/*
=================
PF2_TraceCapsule
 
Used for use tracing and shot targeting
Traces are blocked by bbox and exact bsp entityes, and also slide box entities
if the tryents flag is set.
=================
*/
void PF2_TraceCapsule(float v1_x, float v1_y, float v1_z,
					float v2_x,	float v2_y, float v2_z,
					int nomonsters, edict_t *ent,
					float min_x, float min_y, float min_z,
					float max_x, float max_y, float max_z)
{
	trace_t	trace;
	vec3_t v1, v2, v3, v4;

	v1[0] = v1_x;
	v1[1] = v1_y;
	v1[2] = v1_z;

	v2[0] = v2_x;
	v2[1] = v2_y;
	v2[2] = v2_z;

	v3[0] = min_x;
	v3[1] = min_y;
	v3[2] = min_z;

	v4[0] = max_x;
	v4[1] = max_y;
	v4[2] = max_z;

	trace = SV_Trace(v1, v3, v4, v2, nomonsters, ent);

	pr_global_struct->trace_allsolid = trace.allsolid;
	pr_global_struct->trace_startsolid = trace.startsolid;
	pr_global_struct->trace_fraction = trace.fraction;
	pr_global_struct->trace_inwater = trace.inwater;
	pr_global_struct->trace_inopen = trace.inopen;
	VectorCopy (trace.endpos, pr_global_struct->trace_endpos);
	VectorCopy (trace.plane.normal, pr_global_struct->trace_plane_normal);
	pr_global_struct->trace_plane_dist = trace.plane.dist;

	if (trace.e.ent)
		pr_global_struct->trace_ent = EDICT_TO_PROG(trace.e.ent);
	else
		pr_global_struct->trace_ent = EDICT_TO_PROG(sv.edicts);
}

/*
=================
PF2_checkclient
 
Returns a client (or object that has a client enemy) that would be a
valid target.
 
If there are more than one valid options, they are cycled each frame
 
If (self.origin + self.viewofs) is not in the PVS of the current target,
it is not returned at all.
 
name checkclient ()
=================
*/

int PF2_newcheckclient(int check)
{
	int		i;
	edict_t	*ent;
	vec3_t	org;

	// cycle to the next one
	if (check < 1)
		check = 1;
	if (check > MAX_CLIENTS)
		check = MAX_CLIENTS;

	if (check == MAX_CLIENTS)
		i = 1;
	else
		i = check + 1;

	for ( ; ; i++)
	{
		if (i == MAX_CLIENTS + 1)
			i = 1;

		ent = EDICT_NUM(i);

		if (i == check)
			break;	// didn't find anything else

		if (ent->e.free)
			continue;
		if (ent->v->health <= 0)
			continue;
		if ((int) ent->v->flags & FL_NOTARGET)
			continue;

		// anything that is a client, or has a client as an enemy
		break;
	}

	// get the PVS for the entity
	VectorAdd (ent->v->origin, ent->v->view_ofs, org);
	memcpy(sv.checkpvs, CM_LeafPVS(CM_PointInLeaf(org)), CM_PVSRowBytes());

	return i;
}

#define	MAX_CHECK	16

intptr_t PF2_checkclient(void)
{
	edict_t	*ent, *self;
	int		l;
	vec3_t	view;

	// find a new check if on a new frame
	if (sv.time - sv.lastchecktime >= 0.1)
	{
		sv.lastcheck = PF2_newcheckclient(sv.lastcheck);
		sv.lastchecktime = sv.time;
	}

	// return check if it might be visible
	ent = EDICT_NUM(sv.lastcheck);
	if (ent->e.free || ent->v->health <= 0)
	{
		// RETURN_EDICT(sv.edicts);
		return NUM_FOR_EDICT(sv.edicts);
	}

	// if current entity can't possibly see the check entity, return 0
	self = PROG_TO_EDICT(pr_global_struct->self);
	VectorAdd(self->v->origin, self->v->view_ofs, view);
	l = CM_Leafnum(CM_PointInLeaf(view)) - 1;
	if ((l < 0) || !(sv.checkpvs[l >> 3] & (1 << (l & 7))))
	{
		return NUM_FOR_EDICT(sv.edicts);
	}

	return NUM_FOR_EDICT(ent);
}

//============================================================================
// modified by Tonik
/*
=================
PF2_stuffcmd

Sends text over to the client's execution buffer

stuffcmd (clientent, value)
=================
*/

// trap_stuffcmd() flags
#define STUFFCMD_IGNOREINDEMO   (   1<<0) // do not put in mvd demo
#define STUFFCMD_DEMOONLY       (   1<<1) // put in mvd demo only

void PF2_stuffcmd(int entnum, char *str, int flags)
{
	char *buf = NULL;
	client_t *cl, *spec;
	int j;

	if( !str )
		PR2_RunError("PF2_stuffcmd: NULL pointer");

	// put in mvd demo only
	if (flags & STUFFCMD_DEMOONLY)
	{
		if (strchr( str, '\n' )) // we have \n trail
		{
			if (sv.mvdrecording)
			{
				if (MVDWrite_Begin(dem_all, 0, 2 + strlen(str)))
				{
					MVD_MSG_WriteByte(svc_stufftext);
					MVD_MSG_WriteString(str);
				}
			}
		}

		return; // do not send to client in any case
	}

	if (entnum < 1 || entnum > MAX_CLIENTS)
		PR2_RunError("Parm 0 not a client");


	cl = &svs.clients[entnum - 1];
	if (!strncmp(str, "disconnect\n", MAX_STUFFTEXT))
	{
		// so long and thanks for all the fish
		cl->drop = true;
		return;
	}
	
	buf = cl->stufftext_buf;
	if (strlen(buf) + strlen(str) >= MAX_STUFFTEXT)
		PR2_RunError("stufftext buffer overflow");
	strlcat (buf, str, MAX_STUFFTEXT);

	if( strchr( buf, '\n' ) )
	{
		ClientReliableWrite_Begin(cl, svc_stufftext, 2 + strlen(buf));
		ClientReliableWrite_String(cl, buf);

		if (!(flags & STUFFCMD_IGNOREINDEMO)) // STUFFCMD_IGNOREINDEMO flag is NOT set
		{
			if (sv.mvdrecording)
			{
				if (MVDWrite_Begin(dem_single, cl - svs.clients, 2 + strlen(buf)))
				{
					MVD_MSG_WriteByte(svc_stufftext);
					MVD_MSG_WriteString(buf);
				}
			}
		}

		//bliP: spectator print ->
		if ((int)sv_specprint.value & SPECPRINT_STUFFCMD)
		{
			for (j = 0, spec = svs.clients; j < MAX_CLIENTS; j++, spec++)
			{
				if (!cl->state || !spec->spectator)
					continue;

				if ((spec->spec_track == entnum) && (cl->spec_print & SPECPRINT_STUFFCMD))
				{
					ClientReliableWrite_Begin (spec, svc_stufftext, 2+strlen(buf));
					ClientReliableWrite_String (spec, buf);
				}
			}
		}
		buf[0] = 0;
	}

}

/*
=================
PF2_executecmd
=================
*/
void PF2_executecmd(void)
{
	int old_other, old_self; // mod_consolecmd will be executed, so we need to store this

	old_self = pr_global_struct->self;
	old_other = pr_global_struct->other;

	Cbuf_ExecuteEx(&cbuf_server);

	pr_global_struct->self = old_self;
	pr_global_struct->other = old_other;
}

/*
=================
PF2_readcmd
 
void readmcmd (string str,string buff, int sizeofbuff)
=================
*/

void PF2_readcmd(char *str, char *buf, int sizebuff)
{
	extern char outputbuf[];
	extern 	redirect_t sv_redirected;
	redirect_t old;

	Cbuf_ExecuteEx(&cbuf_server);
	Cbuf_AddTextEx(&cbuf_server, str);

	old = sv_redirected;

	if (old != RD_NONE)
		SV_EndRedirect();

	SV_BeginRedirect(RD_MOD);
	Cbuf_ExecuteEx(&cbuf_server);

	strlcpy(buf, outputbuf, sizebuff);

	SV_EndRedirect();

	if (old != RD_NONE)
		SV_BeginRedirect(old);

}

/*
=================
PF2_redirectcmd
 
void redirectcmd (entity to, string str)
=================
*/

void PF2_redirectcmd(int entnum, char *str)
{

	extern redirect_t sv_redirected;

	if (sv_redirected) {
		Cbuf_AddTextEx(&cbuf_server, str);
		Cbuf_ExecuteEx(&cbuf_server);
		return;
	}

	if (entnum < 1 || entnum > MAX_CLIENTS) {
		PR2_RunError("Parm 0 not a client");
	}

	SV_BeginRedirect((redirect_t)(RD_MOD + entnum));
	Cbuf_AddTextEx(&cbuf_server, str);
	Cbuf_ExecuteEx(&cbuf_server);
	SV_EndRedirect();
}

/*
=================
PF2_FindRadius

Returns a chain of entities that have origins within a spherical area
gedict_t *findradius( gedict_t * start, vec3_t org, float rad );
=================
*/

intptr_t PF2_FindRadius(int e, float *org, float rad)
{
	int j;

	edict_t *ed;
	vec3_t	eorg;

	for ( e++; e < sv.num_edicts; e++ )
	{
		ed = EDICT_NUM( e );

		if (ed->e.free)
			continue;
		if (ed->v->solid == SOLID_NOT)
			continue;
		for (j=0 ; j<3 ; j++)
			eorg[j] = org[j] - (ed->v->origin[j] + (ed->v->mins[j] + ed->v->maxs[j])*0.5);
		if (VectorLength(eorg) > rad)
			continue;
		return VM_Ptr2VM((byte *)ed->v);
	}
	return 0;
}

/*
===============
PF2_walkmove
 
float(float yaw, float dist) walkmove
===============
*/
int PF2_walkmove(edict_t *ent, float yaw, float dist)
{
	vec3_t		move;
	int			oldself;
	int			ret;

	if (!((int) ent->v->flags & (FL_ONGROUND | FL_FLY | FL_SWIM)))
	{
		return 0;
	}

	yaw = yaw * M_PI * 2 / 360;

	move[0] = cos(yaw) * dist;
	move[1] = sin(yaw) * dist;
	move[2] = 0;

	// save program state, because SV_movestep may call other progs
	//	oldf = pr_xfunction;
	oldself = pr_global_struct->self;

	ret = SV_movestep(ent, move, true);

	// restore program state
	//	pr_xfunction = oldf;
	pr_global_struct->self = oldself;
	return ret;
}

/*
===============
PF2_MoveToGoal
 
float(float dist) PF2_MoveToGoal
===============
*/

void PF2_MoveToGoal(float dist)
{
	edict_t		*ent, *goal;

	//	dfunction_t	*oldf;
	int			oldself;

	ent  = PROG_TO_EDICT(pr_global_struct->self);
	goal = PROG_TO_EDICT(ent->v->goalentity);

	if ( !( (int)ent->v->flags & (FL_ONGROUND|FL_FLY|FL_SWIM) ) )
	{
		return;
	}

	// if the next step hits the enemy, return immediately
	if ( PROG_TO_EDICT(ent->v->enemy) != sv.edicts && SV_CloseEnough (ent, goal, dist) )
		return;

	// save program state, because SV_movestep may call other progs
	//	oldf = pr_xfunction;
	oldself = pr_global_struct->self;

	// bump around...
	if ( (rand()&3)==1 || !SV_StepDirection (ent, ent->v->ideal_yaw, dist))
	{
		SV_NewChaseDir (ent, goal, dist);
	}

	// restore program state
	//	pr_xfunction = oldf;
	pr_global_struct->self = oldself;
}

/*
===============
PF2_droptofloor
 
void(entnum) droptofloor
===============
*/
int PF2_droptofloor(edict_t *ent)
{
	vec3_t		end;
	trace_t		trace;

	VectorCopy(ent->v->origin, end);
	end[2] -= 256;

	trace = SV_Trace(ent->v->origin, ent->v->mins, ent->v->maxs, end, false, ent);

	if (trace.fraction == 1 || trace.allsolid)
	{
		return 0;
	}
	else
	{
		VectorCopy(trace.endpos, ent->v->origin);
		SV_LinkEdict(ent, false);
		ent->v->flags = (int) ent->v->flags | FL_ONGROUND;
		ent->v->groundentity = EDICT_TO_PROG(trace.e.ent);
		return 1;
	}
}

/*
===============
PF2_lightstyle
 
void(int style, string value) lightstyle
===============
*/
void PF2_lightstyle(int style, char *val)
{
	client_t	*client;
	int			j;

	// change the string in sv
	sv.lightstyles[style] = val;

	// send message to all clients on this server
	if (sv.state != ss_active)
		return;

	for (j = 0, client = svs.clients; j < MAX_CLIENTS; j++, client++)
		if (client->state == cs_spawned)
		{
			ClientReliableWrite_Begin(client, svc_lightstyle, strlen(val) + 3);
			ClientReliableWrite_Char(client, style);
			ClientReliableWrite_String(client, val);
		}

	if (sv.mvdrecording)
	{
		if (MVDWrite_Begin(dem_all, 0, strlen(val) + 3))
		{
			MVD_MSG_WriteByte(svc_lightstyle);
			MVD_MSG_WriteChar(style);
			MVD_MSG_WriteString(val);
		}
	}
}

/*
=============
PF2_pointcontents
=============
*/
int PF2_pointcontents(float x, float y, float z)
{
	vec3_t origin;

	origin[0] = x;
	origin[1] = y;
	origin[2] = z;

	return SV_PointContents(origin);
}

/*
=============
PF2_nextent

entity nextent(entity)
=============
*/
intptr_t PF2_nextent(int i)
{
	edict_t	*ent;

	while (1)
	{
		i++;
		if (i >= sv.num_edicts)
		{
			return 0;
		}
		ent = EDICT_NUM(i);
		if (!ent->e.free)
		{
			return i;
		}
	}
}

/*
=============
PF2_nextclient

fast walk over spawned clients
 
entity nextclient(entity)
=============
*/
intptr_t PF2_nextclient(int i)
{
	edict_t	*ent;

	while (1)
	{
		i++;
		if (i < 1 || i > MAX_CLIENTS)
		{
			return 0;
		}
		ent = EDICT_NUM(i);
		if (!ent->e.free) // actually that always true for clients edicts
		{
			if (svs.clients[i - 1].state == cs_spawned) // client in game
			{
				return VM_Ptr2VM((byte *)ent->v);
			}
		}
	}
}

/*
=============
PF2_find

entity find(start,fieldoff,str)
=============
*/
intptr_t PF2_Find(int e, int fofs, char *str)
{
	char *t;
	edict_t	*ed;

	if(!str)
		PR2_RunError ("PF2_Find: bad search string");

	for (e++ ; e < sv.num_edicts ; e++)
	{
		ed = EDICT_NUM(e);
		if (ed->e.free)
			continue;

		// Native fields store pointer-sized references. A QVM stores 32-bit offsets.
		if (sv_vm->type == VMI_NATIVE)
			t = VM_ArgPtr(*(intptr_t *)((byte *)ed->v + fofs));
		else
			t = VM_ArgPtr(*(string_t *)((byte *)ed->v + fofs));

		if (!t)
			continue;

		if (!strcmp(t,str))
		{
			return VM_Ptr2VM((byte *)ed->v);
		}
	}
	return 0;
}

/*
=============
PF2_aim ??????
 
Pick a vector for the player to shoot along
vector aim(entity, missilespeed)
=============
*/
/*
==============
PF2_changeyaw ???
 
This was a major timewaster in progs, so it was converted to C
==============
*/

/*
===============================================================================
 
MESSAGE WRITING
 
===============================================================================
*/


#define	MSG_BROADCAST	0		// unreliable to all
#define	MSG_ONE			1		// Deprecated: use MSG_MULTICAST for complete commands
#define	MSG_ALL			2		// reliable to all
#define	MSG_INIT		3		// write to the init string
#define	MSG_MULTICAST	4		// for multicast()
// MSG_CSQC (5) is defined once in server.h, not duplicated here.


sizebuf_t *WriteDest2(int dest)
{
	//	int		entnum;
	//	int		dest;
	//	edict_t	*ent;

	//dest = G_FLOAT(OFS_PARM0);
	switch (dest)
	{
	case MSG_BROADCAST:
		return &sv.datagram;

	case MSG_ONE:
		SV_Error("Shouldn't be at MSG_ONE");
#if 0
		ent = PROG_TO_EDICT(pr_global_struct->msg_entity);
		entnum = NUM_FOR_EDICT(ent);
		if (entnum < 1 || entnum > MAX_CLIENTS)
			PR2_RunError("WriteDest: not a client");
		return &svs.clients[entnum - 1].netchan.message;
#endif

	case MSG_ALL:
		return &sv.reliable_datagram;

	case MSG_INIT:
		if (sv.state != ss_loading)
			PR2_RunError("PF_Write_*: MSG_INIT can only be written in spawn "
			             "functions");
		return &sv.signon;

	case MSG_MULTICAST:
		return &sv.multicast;

#ifdef SV_HAS_CSQC
	case MSG_CSQC:
		// Only valid inside a GAME_EDICT_CSQCSEND call; the buffer is
		// armed per-client inside SV_EmitCSQCUpdate (sv_ents.c).
		if (!csqcmsgbuffer.maxsize || !csqcmsgbuffer.data)
			PR2_RunError("PF_Write_*: MSG_CSQC outside of SendEntity method");
		return &csqcmsgbuffer;
#endif

	default:
		PR2_RunError ("WriteDest: bad destination");
		break;
	}

	return NULL;
}

static client_t *Write_GetClient(void)
{
	int		entnum;
	edict_t	*ent;

	ent = PROG_TO_EDICT(pr_global_struct->msg_entity);
	entnum = NUM_FOR_EDICT(ent);
	if (entnum < 1 || entnum > MAX_CLIENTS)
		PR2_RunError("WriteDest: not a client");
	return &svs.clients[entnum - 1];
}

#ifdef SV_HAS_CSQC
/*
====================
PF2_WriteCheckCSQC

Classify the first byte written into a fresh multicast buffer: svc 83 starts a
CSQC packet (PF2_multicast then routes it through SV_CSQCMulticast so only CSQC
clients receive it), any other value a normal one. Only the first byte is
inspected, so a payload byte equal to 0x53 is never mistaken for the svc.

Writing svc 83 to a broadcast destination is a mod contract violation: it would
bypass the CSQC client filter. MSG_ONE/MSG_INIT are accumulating streams whose
message boundary cannot be recovered, so they cannot be checked here (the mod
contract forbids CSQC packets there; see g_csqc.h in the mod). The broadcast
check only sees a cgamepacket written while the destination is still empty; a
mod that writes any other message first is not caught, so this is a
non-fatal warning rather than an error.
====================
*/
static void PF2_WriteCheckCSQC (int to, int data)
{
	if (to == MSG_MULTICAST)
	{
		if (sv.multicast.cursize == 0 && data == svc_fte_cgamepacket)
			sv.multicast_csqc = true;
	}
	else if ((to == MSG_BROADCAST || to == MSG_ALL) && data == svc_fte_cgamepacket)
	{
		sizebuf_t *d = WriteDest2(to);

		if (d && d->cursize == 0)
			Con_DPrintf("WARNING: CSQC packet written to a broadcast destination, "
				"send it with multicast()\n");
	}
}
#endif

void PF2_WriteByte(int to, int data)
{
#ifdef SV_HAS_CSQC
	PF2_WriteCheckCSQC(to, data);
#endif
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 1);
		ClientReliableWrite_Byte(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 1))
			{
				MVD_MSG_WriteByte(data);
			}
		}
	}
	else
		MSG_WriteByte(WriteDest2(to), data);
}

void PF2_WriteChar(int to, int data)
{
#ifdef SV_HAS_CSQC
	PF2_WriteCheckCSQC(to, data);
#endif
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 1);
		ClientReliableWrite_Char(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 1))
			{
				MVD_MSG_WriteByte(data);
			}
		}
	}
	else
		MSG_WriteChar(WriteDest2(to), data);
}

void PF2_WriteShort(int to, int data)
{
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 2);
		ClientReliableWrite_Short(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 2))
			{
				MVD_MSG_WriteShort(data);
			}
		}
	}
	else
		MSG_WriteShort(WriteDest2(to), data);
}

void PF2_WriteLong(int to, int data)
{
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 4);
		ClientReliableWrite_Long(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 4))
			{
				MVD_MSG_WriteLong(data);
			}
		}
	}
	else
		MSG_WriteLong(WriteDest2(to), data);
}

void PF2_WriteAngle(int to, float data)
{
	if (to == MSG_ONE)
	{
#ifdef FTE_PEXT_FLOATCOORDS
		int size = msg_anglesize;
#else
		int size = 1;
#endif
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, size);
		ClientReliableWrite_Angle(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, size))
			{
				MVD_MSG_WriteAngle(data);
			}
		}
	}
	else
		MSG_WriteAngle(WriteDest2(to), data);
}

void PF2_WriteCoord(int to, float data)
{
	if (to == MSG_ONE)
	{
#ifdef FTE_PEXT_FLOATCOORDS
		int size = msg_coordsize;
#else
		int size = 2;
#endif
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, size);
		ClientReliableWrite_Coord(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, size))
			{
				MVD_MSG_WriteCoord(data);
			}
		}
	}
	else
		MSG_WriteCoord(WriteDest2(to), data);
}

void PF2_WriteString(int to, char *data)
{
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 1 + strlen(data));
		ClientReliableWrite_String(cl, data);
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 1 + strlen(data)))
			{
				MVD_MSG_WriteString(data);
			}
		}
	}
	else
	{
		sizebuf_t *dest = WriteDest2(to);
		int len = (data && *data) ? (int)strlen(data) + 1 : 1;

		// SZ_GetSpace Sys_Errors when a *single* write exceeds
		// maxsize even with allowoverflow (csqcmsgbuffer is only MAX_DATAGRAM).
		// Such a payload can never fit the client datagram anyway, so for
		// allowoverflow destinations mark it overflowed and drop it instead of
		// killing the server. Non-overflow destinations keep the old Sys_Error.
		if (dest->allowoverflow && len > dest->maxsize)
		{
			SZ_Clear(dest);
			dest->overflowed = true;
			return;
		}
		MSG_WriteString(dest, data);
	}
}

void PF2_WriteEntity(int to, int data)
{
	if (to == MSG_ONE)
	{
		client_t *cl = Write_GetClient();
		ClientReliableCheckBlock(cl, 2);
		ClientReliableWrite_Short(cl,data );//G_EDICTNUM(OFS_PARM1)
		if (sv.mvdrecording)
		{
			if (MVDWrite_Begin(dem_single, cl - svs.clients, 2))
			{
				MVD_MSG_WriteShort(data);
			}
		}
	}
	else
		MSG_WriteShort(WriteDest2(to), data);
}

//=============================================================================

int SV_ModelIndex(char *name);

/*
==================
PF2_makestatic 
 
==================
*/
void PF2_makestatic(edict_t *ent)
{
	entity_state_t *s;

	if (sv.static_entity_count >= sizeof(sv.static_entities) / sizeof(sv.static_entities[0])) {
		ED_Free (ent);
		return;
	}

	s = &sv.static_entities[sv.static_entity_count];
	memset(s, 0, sizeof(sv.static_entities[0]));
	s->number = sv.static_entity_count + 1;
	s->modelindex = SV_ModelIndex(PR_GetEntityString(ent->v->model));
	if (!s->modelindex) {
		ED_Free (ent);
		return;
	}
	s->frame = ent->v->frame;
	s->colormap = ent->v->colormap;
	s->skinnum = ent->v->skin;
	VectorCopy(ent->v->origin, s->origin);
	VectorCopy(ent->v->angles, s->angles);
#ifdef FTE_PEXT_TRANS
	s->trans = SV_EdictTrans(ent);
#endif
#ifdef FTE_PEXT_COLOURMOD
	if (ent->xv.colourmod[0] != 1.0f && ent->xv.colourmod[1] != 1.0f && ent->xv.colourmod[2] != 1.0f)
	{
		s->colourmod[0] = bound(0, ent->xv.colourmod[0] * (256.0f / 8.0f), 255);
		s->colourmod[1] = bound(0, ent->xv.colourmod[1] * (256.0f / 8.0f), 255);
		s->colourmod[2] = bound(0, ent->xv.colourmod[2] * (256.0f / 8.0f), 255);
	}
#endif
	++sv.static_entity_count;

	// throw the entity away now
	ED_Free(ent);
}

//=============================================================================

/*
==============
PF2_setspawnparms
==============
*/
void PF2_setspawnparms(int entnum)
{
	int			i;
	client_t	*client;

	if (entnum < 1 || entnum > MAX_CLIENTS)
		PR2_RunError("Entity is not a client");

	// copy spawn parms out of the client_t
	client = svs.clients + (entnum - 1);

	for (i = 0; i < NUM_SPAWN_PARMS; i++)
		(&pr_global_struct->parm1)[i] = client->spawn_parms[i];
}

/*
==============
PF2_changelevel
==============
*/
void PF2_changelevel(char *s, char *entfile)
{
	static int last_spawncount;
	char expanded[MAX_QPATH];

	// check to make sure the level exists.
	// this is work around for bellow check about two changelevels,
	// which lock server in one map if we trying switch to map which does't exist
	snprintf(expanded, MAX_QPATH, "maps/%s.bsp", s);
	if (!FS_FLocateFile(expanded, NULL))
	{
		Sys_Printf ("Can't find %s\n", expanded);
		return;
	}

	// make sure we don't issue two changelevels
	// this check is evil and cause lock on one map, if /map command fail for some reason
	if (svs.spawncount == last_spawncount)
		return;
	last_spawncount = svs.spawncount;

	if (entfile && *entfile) {
		Cbuf_AddTextEx(&cbuf_server, va("map %s %s\n", s, entfile));
	}
	else {
		Cbuf_AddTextEx(&cbuf_server, va("map %s\n", s));
	}
}

/*
==============
PF2_logfrag
 
logfrag (killer, killee)
==============
*/
void PF2_logfrag(int e1, int e2)
{
	char *s;
	// -> scream
	time_t		t;
	struct tm	*tblock;

	if (e1 < 1 || e1 > MAX_CLIENTS || e2 < 1 || e2 > MAX_CLIENTS)
		return;

	// -> scream
	t = time (NULL);
	tblock = localtime (&t);

	//bliP: date check ->
	if (!tblock)
		s = va("%s\n", "#bad date#");
	else
		if ((int)frag_log_type.value) // need for old-style frag log file
			s = va("\\frag\\%s\\%s\\%s\\%s\\%d-%d-%d %d:%d:%d\\\n",
			       svs.clients[e1-1].name, svs.clients[e2-1].name,
			       svs.clients[e1-1].team, svs.clients[e2-1].team,
			       tblock->tm_year + 1900, tblock->tm_mon + 1, tblock->tm_mday,
			       tblock->tm_hour, tblock->tm_min, tblock->tm_sec);
		else
			s = va("\\%s\\%s\\\n",svs.clients[e1-1].name, svs.clients[e2-1].name);
	// <-

	SZ_Print(&svs.log[svs.logsequence & 1], s);
	SV_Write_Log(FRAG_LOG, 1, s);
}
/*
==============
PF2_getinfokey
 
string(entity e, string key) infokey
==============
*/
void PF2_infokey(int e1, char *key, char *valbuff, int sizebuff)
//(int e1, char *key, char *valbuff, int sizebuff)
{
	static char ov[256];
	char		*value;

	value = ov;

	if (e1 == 0)
	{
		if (key && key[0] == '\\') { // so we can check is server support such "hacks" via infokey(world, "\\realip") f.e.
			key++;

			value = "no";

			if (   !strcmp(key, "date_str")
				|| !strcmp(key, "ip") || !strncmp(key, "realip", 7) || !strncmp(key, "download", 9)
				|| !strcmp(key, "ping") || !strcmp(key, "*antilag_rewind")
				|| !strcmp(key, "*ping_current")
				|| !strcmp(key, "*userid") || !strncmp(key, "login", 6)
				|| !strcmp(key, "*VIP") || !strcmp(key, "*state")
				|| !strcmp(key, "netname")
				|| !strcmp(key, "mapname") || !strcmp(key, "modelname")
				|| !strcmp(key, "version") || !strcmp(key, "servername")
			   )
				value = "yes";
		}
		else if (!strcmp(key, "date_str")) { // qqshka - qvm does't have any time builtin support, so add this
			date_t date;

			SV_TimeOfDay(&date, "%a %b %d, %H:%M:%S %Y");
			snprintf(ov, sizeof(ov), "%s", date.str);
		}
		else if (!strcmp(key, "mapname")) {
			value = sv.mapname;
		}
		else if (!strcmp(key, "modelname")) {
			value = sv.modelname;
		}
		else if (!strcmp(key, "version")) {
			value = VersionStringFull();
		}
		else if (!strcmp(key, "servername")) {
			value = SERVER_NAME;
		}
		else if ((value = Info_ValueForKey(svs.info, key)) == NULL || !*value)
			value = Info_Get(&_localinfo_, key);
	}
	else if (e1 > 0 && e1 <= MAX_CLIENTS)
	{
		client_t *cl = &svs.clients[e1-1];

		if (!strcmp(key, "ip"))
			strlcpy(ov, NET_BaseAdrToString(cl->netchan.remote_address), sizeof(ov));
		else if (!strncmp(key, "realip", 7))
			strlcpy(ov, NET_BaseAdrToString (cl->realip), sizeof(ov));
		else if (!strncmp(key, "download", 9))
			snprintf(ov, sizeof(ov), "%d", cl->file_percent ? cl->file_percent : -1); //bliP: file percent
		else if (!strcmp(key, "*antilag_rewind")) {
			snprintf(ov, sizeof(ov), "%.6f", SV_ClientAntilagRewindMsec(cl));
		}
		else if (!strcmp(key, "*ping_current")) {
			// the acknowledged frame's ping, not the averaged one SV_CalcPing returns
			client_frame_t *frame = &cl->frames[cl->netchan.incoming_acknowledged & UPDATE_MASK];

			if (frame->ping_time > 0) {
				snprintf(ov, sizeof(ov), "%.6f", frame->ping_time * 1000);
			}
			else {
				snprintf(ov, sizeof(ov), "%d", (int)SV_CalcPing(cl));
			}
		}
		else if (!strcmp(key, "ping"))
			snprintf(ov, sizeof(ov), "%d", (int)SV_CalcPing(cl));
#ifdef SV_HAS_CSQC
		else if (!strcmp(key, "csqcactive") || !strcmp(key, "*csqcactive"))
		{
			snprintf(ov, sizeof(ov), "%d", (int)cl->csqcactive);
		}
#endif
		else if (!strcmp(key, "*userid"))
			snprintf(ov, sizeof(ov), "%d", cl->userid);
		else if (!strncmp(key, "login", 6))
			value = cl->login;
		else if (!strcmp(key, "*VIP")) // qqshka: also located in userinfo, but this is more safe/secure way, imo
			snprintf(ov, sizeof(ov), "%d", cl->vip);
		else if (!strcmp(key, "netname"))
			value = cl->name;
		else if (!strcmp(key, "*state"))
		{
			switch (cl->state)
			{
				case cs_free:         value = "free"; break;
				case cs_zombie:       value = "zombie"; break;
				case cs_preconnected: value = "preconnected"; break;
				case cs_connected:    value = "connected"; break;
				case cs_spawned:      value = "spawned"; break;

				default: value = "unknown"; break;
			}
		}
		else
			value = Info_Get(&cl->_userinfo_ctx_, key);
	}
	else
		value = "";

	if ((int) strlen(value) > sizebuff)
		Con_DPrintf("PR2_infokey: buffer size too small\n");

	strlcpy(valbuff, value, sizebuff);
	//	RETURN_STRING(value);
}

/*
==============
PF2_multicast
 
void(vector where, float set) multicast
==============
*/
void PF2_multicast(float x, float y, float z, int to)
//(vec3_t o, int to)
{
	vec3_t o;

	// GAME_INIT has not returned the mod's API version or globals yet.
	if (!gamedata.APIversion) {
		SZ_Clear(&sv.multicast);
#ifdef SV_HAS_CSQC
		sv.multicast_csqc = false;
#endif
		return;
	}

	// PR2 API 16/17 only supported modes 0-5 and hidden data at 7.
	if (gamedata.APIversion < 18 && sv.multicast.cursize) {
		if (to == 7)
			to = MULTICAST_MVD_HIDDEN;
		else if (to < MULTICAST_ALL || to > MULTICAST_PVS_R)
			SV_Error("SV_Multicast: bad to:%i", to);
	}

	o[0] = x;
	o[1] = y;
	o[2] = z;
#ifdef SV_HAS_CSQC
	// A CSQC packet (first byte svc_fte_cgamepacket) goes to CSQC clients only.
	// MULTICAST_MVD_HIDDEN is a raw hidden block, not a CSQC packet, so it is
	// never routed here even if its first byte happens to be 0x53.
	if (sv.multicast_csqc && to != MULTICAST_MVD_HIDDEN)
		SV_CSQCMulticast (o, to);
	else
#endif
		SV_Multicast (o, to);
}

/*
==============
PF2_disable_updates
 
void(entiny whom, float time) disable_updates
==============
*/
void PF2_disable_updates(int entnum, float time1)
//(int entnum, float time)
{
	client_t *client;

	//	entnum = G_EDICTNUM(OFS_PARM0);
	//	time1 = G_FLOAT(OFS_PARM1);

	if (entnum < 1 || entnum > MAX_CLIENTS)
	{
		Con_Printf("tried to disable_updates to a non-client\n");
		return;
	}

	client = &svs.clients[entnum - 1];

	client->disable_updates_stop = realtime + time1;
}

#define MAX_PR2_FILES 8

typedef struct {
	vfsfile_t *handle;
	fsMode_t accessmode;
	qbool append_after_seek;
} pr2_file_t;

static pr2_file_t pr2_files[MAX_PR2_FILES];

static pr2_file_t *PR2_File(fileHandle_t fnum)
{
	if (fnum < 1 || fnum > MAX_PR2_FILES || !pr2_files[fnum - 1].handle) {
		return NULL;
	}
	return &pr2_files[fnum - 1];
}

// QVM uses signed 32-bit words even on a 64-bit server.
static int64_t PR2_MaxFilePosition(void)
{
	return sv_vm->type == VMI_NATIVE ? INTPTR_MAX : INT32_MAX;
}

static intptr_t PF2_FS_OpenFile(char *name, fileHandle_t *handle, fsMode_t fmode)
{
	char *mode;
	int i;
	int64_t result;
	vfsfile_t *file;

	*handle = 0;
	if (FS_UnsafeFilename(name)) {
		return -1;
	}

	// Both sets of modes use byte offsets, including on Windows.
	switch (fmode) {
	case FS_READ_BIN:
	case FS_READ_TXT:
		fmode = FS_READ_BIN;
		mode = "rb";
		break;
	case FS_WRITE_BIN:
	case FS_WRITE_TXT:
		fmode = FS_WRITE_BIN;
		mode = "wb";
		break;
	case FS_APPEND_BIN:
	case FS_APPEND_TXT:
		fmode = FS_APPEND_BIN;
		mode = "ab";
		break;
	default:
		return -1;
	}

	for (i = 0; i < MAX_PR2_FILES; i++) {
		if (!pr2_files[i].handle) {
			break;
		}
	}
	if (i == MAX_PR2_FILES) {
		return -1;
	}

	file = FS_OpenVFS(name, mode, fmode == FS_READ_BIN ? FS_GAME : FS_GAME_OS);
	if (!file) {
		return -1;
	}

	// An append stream can start at zero even when writes go to the end.
	if (fmode == FS_APPEND_BIN && VFS_SEEK(file, 0, SEEK_END)) {
		VFS_CLOSE(file);
		return -1;
	}
	result = fmode == FS_READ_BIN ? VFS_GETLEN(file) : VFS_TELL(file);
	if (result < 0 || result > PR2_MaxFilePosition()) {
		VFS_CLOSE(file);
		return -1;
	}

	Con_DPrintf("PF2_FS_OpenFile %s\n", name);
	pr2_files[i].accessmode = fmode;
	pr2_files[i].handle = file;
	pr2_files[i].append_after_seek = false;
	*handle = i + 1;
	return (intptr_t)result;
}

static void PF2_FS_CloseFile(fileHandle_t fnum)
{
	pr2_file_t *file = PR2_File(fnum);

	if (file) {
		VFS_CLOSE(file->handle);
		file->handle = NULL;
	}
}

static int PF2_FS_SeekFile(fileHandle_t fnum, intptr_t offset, fsOrigin_t type)
{
	pr2_file_t *file = PR2_File(fnum);
	int64_t base;

	if (!file) {
		return -1;
	}

	switch (type) {
	case FS_SEEK_SET:
		base = 0;
		break;
	case FS_SEEK_CUR:
		base = VFS_TELL(file->handle);
		break;
	case FS_SEEK_END:
		base = VFS_GETLEN(file->handle);
		break;
	default:
		return -1;
	}

	// Check the destination before moving the stream or adding the offset.
	if (base < 0 || offset < -base || offset > PR2_MaxFilePosition() - base) {
		return -1;
	}
	if (VFS_SEEK(file->handle, base + offset, SEEK_SET)) {
		return -1;
	}
	file->append_after_seek = file->accessmode == FS_APPEND_BIN;
	return 0;
}

static intptr_t PF2_FS_TellFile(fileHandle_t fnum)
{
	pr2_file_t *file = PR2_File(fnum);
	int64_t pos = file ? VFS_TELL(file->handle) : -1;

	return pos < 0 || pos > PR2_MaxFilePosition() ? -1 : (intptr_t)pos;
}

static int PF2_FS_WriteFile(const void *src, int quantity, fileHandle_t fnum)
{
	pr2_file_t *file = PR2_File(fnum);

	if (!file || file->accessmode == FS_READ_BIN) {
		return 0;
	}
	if (PR2_MaxFilePosition() == INT32_MAX) {
		// Reject an oversized append without moving the caller's position.
		int64_t pos = file->append_after_seek ? VFS_GETLEN(file->handle) : VFS_TELL(file->handle);

		if (pos < 0 || quantity > INT32_MAX - pos) {
			return 0;
		}
	}
	// A buffered append can otherwise report the seek position plus the
	// bytes written until the buffer is flushed. Only resync after a seek.
	if (file->append_after_seek) {
		if (VFS_SEEK(file->handle, 0, SEEK_END)) {
			return 0;
		}
		file->append_after_seek = false;
	}
	return VFS_WRITE(file->handle, src, quantity);
}

static int PF2_FS_ReadFile(void *dest, int quantity, fileHandle_t fnum)
{
	pr2_file_t *file = PR2_File(fnum);

	if (!file || file->accessmode != FS_READ_BIN) {
		return 0;
	}
	// The file may have grown since Open. Allow a short read at the limit.
	if (PR2_MaxFilePosition() == INT32_MAX) {
		int64_t pos = VFS_TELL(file->handle);

		if (pos < 0 || pos >= INT32_MAX) {
			return 0;
		}
		quantity = min(quantity, INT32_MAX - (int)pos);
	}
	return VFS_READ(file->handle, dest, quantity, NULL);
}

void PR2_FS_CloseAll(void)
{
	int i;

	for (i = 1; i <= MAX_PR2_FILES; i++) {
		PF2_FS_CloseFile(i);
	}
}

static int GetFileList_Compare (const void *p1, const void *p2)
{
	return strcmp (*((char**)p1), *((char**)p2));
}

#define FILELIST_GAMEDIR_ONLY	(1<<0) // if set then search in gamedir only
#define FILELIST_WITH_PATH		(1<<1) // include path to file
#define FILELIST_WITH_EXT		(1<<2) // include extension of file

static int PF2_FS_GetFileList(const char *path, const char *ext, char *out, size_t remaining, intptr_t flags)
{
	char *list[MAX_DIRFILES];
	char *gpath = NULL;
	char directory[MAX_OSPATH], fullpath[MAX_OSPATH];
	size_t path_len;
	int count = 0, written = 0;
	int i;

	*out = 0;
	if (strstr(path, "..") || strstr(path, "::")) {
		return 0;
	}

	// Ignore trailing separators before checking whether the directory fits.
	path_len = strlen(path);
	while (path_len && IS_SLASH(path[path_len - 1])) {
		path_len--;
	}
	if (path_len >= sizeof(directory)) {
		return 0;
	}

	while (count < MAX_DIRFILES && (gpath = FS_NextPath(gpath))) {
		dir_t dir;

		if ((flags & FILELIST_GAMEDIR_ONLY) && strcmp(gpath, fs_gamedir)) {
			continue;
		}
		if (!FS_FormatOSPath(directory, sizeof(directory), "%s%s%.*s", gpath, path_len ? "/" : "", (int)path_len, path)) {
			continue;
		}

		dir = Sys_listdir_no_metadata(directory, ext);
		for (i = 0; i < dir.numfiles && count < MAX_DIRFILES; i++) {
			char *name = dir.files[i].name;

			if (!(flags & FILELIST_WITH_EXT)) {
				COM_StripExtension(name, name, 0);
			}
			if (!*name) {
				continue;
			}
			if (flags & FILELIST_WITH_PATH) {
				if (!FS_FormatOSPath(fullpath, sizeof(fullpath), "%s/%s", directory, name)) {
					continue;
				}
				name = !strncmp(fullpath, "./", 2) ? fullpath + 2 : fullpath;
			}
			list[count++] = Q_strdup(name);
		}
	}

	// Multiple search paths can yield the same name. Only count it once
	// when deciding how many complete, NUL-terminated names fit.
	qsort(list, count, sizeof(list[0]), GetFileList_Compare);
	for (i = 0; i < count; i++) {
		size_t len;

		if (i && !strcmp(list[i - 1], list[i])) {
			continue;
		}
		len = strlen(list[i]) + 1;
		if (len > remaining) {
			break;
		}
		memcpy(out, list[i], len);
		out += len;
		remaining -= len;
		written++;
	}

	for (i = 0; i < count; i++) {
		Q_free(list[i]);
	}
	return written;
}

#ifdef SV_HAS_CSQC
// Shared broadcast/unicast body of both setsendneeded traps. The mask is
// already shifted to its final position in the pending word (PRESENT/REMOVED
// in bits 0..1 are engine-side and must not be touched by mods).
static void EXT_SetSendNeeded_Apply(unsigned int subject, uint64_t fl, unsigned int to)
{
	if (!to)
	{	// broadcast
		unsigned int i;
		for (i = 0; i < MAX_CLIENTS; i++)
			if (svs.clients[i].pendingcsqcbits && subject < (unsigned int)svs.clients[i].max_net_ents)
				svs.clients[i].pendingcsqcbits[subject] |= fl;
	}
	else
	{
		to--;
		if (to >= MAX_CLIENTS || !svs.clients[to].pendingcsqcbits || subject >= (unsigned int)svs.clients[to].max_net_ents)
			return;
		svs.clients[to].pendingcsqcbits[subject] |= fl;
	}
}

intptr_t EXT_SetSendNeeded(intptr_t *args)
{
	// trap_SetSendNeeded(subject, flags, to)
	//   subject - entity number to flag
	//   flags   - changed-field bits (shifted by SENDFLAGS_SHIFT on resend)
	//   to      - 0 = broadcast, 1..N = specific client
	unsigned int subject = (unsigned int)args[1];
	// args[] are intptr_t and both VM backends sign-extend the mod's 32-bit
	// value (vm_interpreted.c / vm_x86.c movsxd), so a mask with bit31 set must
	// be re-cast to uint32_t first or it would pollute bits 32..63.
	uint64_t fl = (uint64_t)(uint32_t)args[2] << SENDFLAGS_SHIFT;
	unsigned int to = (unsigned int)args[3];

	EXT_SetSendNeeded_Apply(subject, fl, to);
	return 0;
}

// trap_SetSendNeeded64(subject, flagslo, flagshi, to)
 //   64-bit setsendneeded variant: the mod's mask (62 usable bits: lo = 0..31,
 //   hi = 32..61) is passed as two ints, since VM word sizes (native and QVM)
 //   are 32-bit. PRESENT/REMOVED (bits 0..1 of the pending word) are engine-side,
 //   so the mask is trimmed to 62 bits BEFORE the shift to avoid touching them.
intptr_t EXT_SetSendNeeded64(intptr_t *args)
{
	unsigned int subject = (unsigned int)args[1];
	uint64_t fl = ((uint64_t)(uint32_t)args[2]) | ((uint64_t)(uint32_t)args[3] << 32);
	unsigned int to = (unsigned int)args[4];

	fl &= (SENDFLAGS_USABLE >> SENDFLAGS_SHIFT);
	fl <<= SENDFLAGS_SHIFT;

	EXT_SetSendNeeded_Apply(subject, fl, to);
	return 0;
}

// trap_clientstat(statnum, type, fieldoffset)
intptr_t EXT_clientstat(intptr_t *args)
{
	SV_QCStatFieldIdx (args[2], args[3], args[1]);
	return 0;
}

// trap_pointerstat(statnum, type, ptr)
intptr_t EXT_pointerstat(intptr_t *args)
{
	void *ptr = VM_ArgPtr(args[3]);
	SV_QCStatPtr (args[2], ptr, args[1]);
	return 0;
}

// trap_globalstat(statnum, type, name)
intptr_t EXT_globalstat(intptr_t *args)
{
	SV_QCStatGlobal (args[2], VMA(3), args[1]);
	return 0;
}

// trap_qcrequestarg(idx, buf, size): copies argument idx of the qcrequest
// currently being dispatched into the mod's buf and returns its type
// (QCREQ_T_*, or -1 on out-of-range idx). Only meaningful inside the
// GAME_QCREQUEST callback.
intptr_t EXT_QCRequestArg(intptr_t *args)
{
	if (args[3] <= 0)
		return -1;	// negative size would skip VM_CheckBounds and turn into a huge dstsize
	VM_CheckBounds(sv_vm, args[2], args[3]);
	return SV_QCRequestArg(args[1], VMA(2), args[3]);
}
#endif

/*
 * Marks the entity as already run for the current server frame, making
 * SV_RunEntity skip its physics and think. For mods that step an entity
 * themselves (e.g. antilagged projectiles) and do not want the engine to
 * run it again this frame.
 */
intptr_t EXT_SkipEntityPhysics(intptr_t *args)
{
	int entnum = (int)args[1];

	if (entnum <= 0 || entnum >= sv.num_edicts)
		return 0;

	EDICT_NUM(entnum)->e.lastruntime = sv.time;
	return 0;
}

// Moves the entity by the command in the input_* globals.
static intptr_t EXT_RunStandardPlayerPhysics(intptr_t *args)
{
	int entnum = (int)args[1];
	usercmd_t ucmd;
	int msec;

	if (entnum <= 0 || entnum >= sv.num_edicts) {
		return 0;
	}

	msec = PR_GetClientInput(&ucmd);
	SV_RunPlayerPhysics(EDICT_NUM(entnum), &ucmd, msec);
	return 0;
}

// Turns GAME_CLIENT_RUNCOMMAND on or off, from the next client command and for this map.
static intptr_t EXT_EnableRunClientCommand(intptr_t *args)
{
	sv.mod_runs_commands = (int)args[1] != 0;
	return 0;
}

// map_global(name, type, address): tells the server where the mod keeps a global.
// Returns 1, 0 for a name the server does not know, -1 when refused.
static intptr_t EXT_MapGlobal(intptr_t *args)
{
	const char *name = VM_ArgPtr(args[1]);
	namedglobal_t *global = name ? PR_FindNamedGlobal(name) : NULL;
	int type = (int)args[2];
	size_t size;

	if (!global) {
		return 0;
	}

	if (type != (global->type == ev_vector ? F_VECTOR : F_FLOAT)) {
		Con_Printf("map_global: wrong type for %s\n", name);
		return -1;
	}

	size = global->type == ev_vector ? sizeof(vec3_t) : sizeof(float);
	if (!args[3] || (args[3] & (sizeof(float) - 1)) || (sv_vm->type != VMI_NATIVE && (unsigned int)args[3] > sv_vm->dataMask - size)) {
		Con_Printf("map_global: bad address for %s\n", name);
		return -1;
	}

	*global->pointer = VM_ArgPtr(args[3]);
	return 1;
}

// To prevent mods from hardcoding field offsets which would cause engine incompatibilities.
static uint32_t GetExtFieldCookie(void)
{
	static uint32_t cookie = 0;
	while (cookie == 0)
	{
		cookie = ((uint32_t)(rand() & 0xFFFF)) << 16;
	}
	return cookie;
}

static qbool ValidateExtFieldToken(uint32_t token, uint32_t *offset)
{
	uint32_t cookie = GetExtFieldCookie();
	*offset = token & ~cookie;
	return (token & cookie) == cookie;
}

static intptr_t EXT_SetExtFieldPtr(intptr_t *args)
{
	uint32_t field_ref;
	edict_t *e;
	size_t size;

	if (!ValidateExtFieldToken(args[2], &field_ref))
	{
		Con_Printf("SetExtFieldPtr: Corrupt field reference!\n");
		return 0;
	}

	size = args[4];

	if ((field_ref + size) > sizeof(ext_entvars_t))
	{
		Con_Printf("SetExtFieldPtr: Field reference out of bounds!\n");
		return 0;
	}

	e = &sv.edicts[NUM_FOR_GAME_EDICT(VM_ArgPtr(args[1]))];
	memcpy((byte*)&e->xv + field_ref, VM_ArgPtr(args[3]), size);

	return 1;
}

static intptr_t EXT_GetExtFieldPtr(intptr_t *args)
{
	uint32_t field_ref;
	edict_t *e;
	size_t size;

	if (!ValidateExtFieldToken(args[2], &field_ref))
	{
		Con_Printf("GetExtFieldPtr: Corrupt field reference!\n");
		return 0;
	}

	size = args[4];

	if ((field_ref + size) > sizeof(ext_entvars_t))
	{
		Con_Printf("GetExtFieldPtr: Field reference out of bounds!\n");
		return 0;
	}

	e = &sv.edicts[NUM_FOR_GAME_EDICT(VM_ArgPtr(args[1]))];
	memcpy(VM_ArgPtr(args[3]), (byte*)&e->xv + field_ref, size);

	return 1;
}

static intptr_t EXT_MapExtFieldPtr(intptr_t *args)
{
	char *key = VM_ArgPtr(args[1]);
	if (key)
	{
		if (!strcmp(key, "alpha"))
		{
			return offsetof(ext_entvars_t, alpha) | GetExtFieldCookie();
		}
		if (!strcmp(key, "colormod"))
		{
			return offsetof(ext_entvars_t, colourmod) | GetExtFieldCookie();
		}
#ifdef SV_HAS_CSQC
		if (!strcmp(key, "sendflags"))
		{
			return offsetof(ext_entvars_t, sendflags) | GetExtFieldCookie();
		}
		if (!strcmp(key, "SendEntity"))
		{
			return offsetof(ext_entvars_t, sendentity) | GetExtFieldCookie();
		}
		if (!strcmp(key, "pvsflags"))
		{
			return offsetof(ext_entvars_t, pvsflags) | GetExtFieldCookie();
		}
#endif
	}

	return 0;
}

/* Explicit rail requests leave client and recording formats to the server. */
static intptr_t EXT_RailTrail(intptr_t *args)
{
	vec3_t start, end;
	int player = args[7] >= 0 && args[7] <= MAX_CLIENTS ? (int)args[7] : 0;
	int color = args[8] >= 1 && args[8] <= 7 ? (int)args[8] : 1;
	int i;

	for (i = 0; i < 3; i++) {
		start[i] = _vmf(args[i + 1]);
		end[i] = _vmf(args[i + 4]);
	}
	SV_RailTrail(start, end, player, color);
	return 0;
}

/*
  int trap_Map_Extension( const char* ext_name, int mapto)
  return:
    0 	success maping
   -1	not found
   -2	cannot map
*/
intptr_t PF2_Map_Extension(char *name, int mapto)
{
	int i;

	if ((mapto - G_EXTENSIONS_FIRST) >= ARRAY_LEN(ext_syscall_tbl))
	{
		return -2;
	}

	if (!name)
	{
		if (mapto < _G__LASTAPI)
		{
			return -2;
		}
		return -1;
	}
	for (i = 0; i < ARRAY_LEN(ext_syscalls); i++)
	{
		if (!strcmp(ext_syscalls[i].extname, name))
		{
			ext_syscall_tbl[mapto - G_EXTENSIONS_FIRST] = ext_syscalls[i].fun;
			return mapto;
		}
	}

	return -1;
}
/////////Bot Functions
extern cvar_t maxclients, maxspectators;
int PF2_Add_Bot(char *name, int bottomcolor, int topcolor, char *skin)
{
	client_t *cl, *newcl = NULL;
	int     edictnum;
	int     clients, i;
	extern char *shortinfotbl[];
	char   *s;
	edict_t *ent;
	eval_t *val;
	int old_self;
	char info[MAX_EXT_INFO_STRING];

	// Count active player slots.
	clients = 0;
	for ( i = 0, cl = svs.clients; i < MAX_CLIENTS; i++, cl++ )
	{
		if ( cl->state == cs_free )
			continue;
		if ( !cl->spectator )
			clients++;
	}

	// if at server limits, refuse connection
	if ((int)maxclients.value > MAX_CLIENTS )
		Cvar_SetValue( &maxclients, MAX_CLIENTS );
	if ((int)maxspectators.value > MAX_CLIENTS )
		Cvar_SetValue( &maxspectators, MAX_CLIENTS );
	if ((int)maxspectators.value + maxclients.value > MAX_CLIENTS )
		Cvar_SetValue( &maxspectators, MAX_CLIENTS - (int)maxclients.value );

	if ( clients >= ( int ) maxclients.value )
	{
		return 0;
	}
	for ( i = 0, cl = svs.clients; i < MAX_CLIENTS; i++, cl++ )
	{
		if ( cl->state == cs_free )
		{
			newcl = cl;
			break;
		}
	}
	if ( !newcl )
	{
		return 0;
	}

	SV_ClearEntityHistory(newcl);
	SV_ClearServerinfoQueue(&newcl->serverinfo_queue);
	memset(newcl, 0, sizeof(*newcl));
	edictnum = (newcl - svs.clients) + 1;
	ent = EDICT_NUM(edictnum);
	ED_ClearEdict(ent);

	memset(&newcl->_userinfo_ctx_, 0, sizeof(newcl->_userinfo_ctx_));
	memset(&newcl->_userinfoshort_ctx_, 0, sizeof(newcl->_userinfoshort_ctx_));

	snprintf( info, sizeof( info ),
	          "\\name\\%s\\topcolor\\%d\\bottomcolor\\%d\\emodel\\6967\\pmodel\\13845\\skin\\%s\\*bot\\1",
	          name, topcolor, bottomcolor, skin );

	newcl->_userinfo_ctx_.max      = MAX_CLIENT_INFOS;
	newcl->_userinfoshort_ctx_.max = MAX_CLIENT_INFOS;
	Info_Convert(&newcl->_userinfo_ctx_, info);

	newcl->state = cs_spawned;
	newcl->userid = SV_GenerateUserID();
	newcl->datagram.allowoverflow = true;
	newcl->datagram.data = newcl->datagram_buf;
	newcl->datagram.maxsize = sizeof( newcl->datagram_buf );
	newcl->spectator = 0;
	newcl->isBot = 1;
	SV_SetClientConnectionTime(newcl);
	strlcpy(newcl->name, name, sizeof(newcl->name));

	newcl->entgravity = 1.0;
	val = PR2_GetEdictFieldValue( ent, "gravity" ); // FIXME: do it similar to maxspeed
	if ( val )
		val->_float = 1.0;
	sv_client->maxspeed = sv_maxspeed.value;

	if (fofs_maxspeed)
		EdictFieldFloat(ent, fofs_maxspeed) = sv_maxspeed.value;

	newcl->edict = ent;
	ent->v->colormap = edictnum;
	val = PR2_GetEdictFieldValue(ent, "isBot"); // FIXME: do it similar to maxspeed
	if( val )
		val->_int = 1;

	// restore client name.
	PR_SetEntityString(ent, ent->v->netname, newcl->name);

	memset( newcl->stats, 0, sizeof( newcl->stats ) );
	SZ_InitEx (&newcl->netchan.message, newcl->netchan.message_buf, (int)sizeof(newcl->netchan.message_buf), true);
	SZ_Clear( &newcl->netchan.message );
	newcl->netchan.drop_count = 0;
	newcl->netchan.incoming_sequence = 1;

	// copy the most important userinfo into userinfoshort
	// {
	SV_ExtractFromUserinfo( newcl, true );

	for ( i = 0; shortinfotbl[i] != NULL; i++ )
	{
		s = Info_Get( &newcl->_userinfo_ctx_, shortinfotbl[i] );
		Info_SetStar( &newcl->_userinfoshort_ctx_, shortinfotbl[i], s );
	}

	// move star keys to infoshort
	Info_CopyStar( &newcl->_userinfo_ctx_, &newcl->_userinfoshort_ctx_ );

	// }

	newcl->disable_updates_stop = -1.0;	// Vladis

	MVD_PlayerReset(edictnum - 1);
	newcl->sendinfo = true;

	old_self = pr_global_struct->self;
	pr_global_struct->time = sv.time;
	pr_global_struct->self = EDICT_TO_PROG(newcl->edict);

	PR2_GameClientConnect(0);
	PR2_GamePutClientInServer(0);

	pr_global_struct->self = old_self;
	return edictnum;
}

void RemoveBot(client_t *cl)
{

	if( !cl->isBot )
		return;

	SV_ClearEntityHistory(cl);
	SV_ClearServerinfoQueue(&cl->serverinfo_queue);
	pr_global_struct->self = EDICT_TO_PROG(cl->edict);
	if ( sv_vm )
		PR2_GameClientDisconnect(0);

	cl->old_frags = 0;
	cl->edict->v->frags = 0.0;
	cl->name[0] = 0;
	cl->state = cs_free;

	Info_RemoveAll(&cl->_userinfo_ctx_);
	Info_RemoveAll(&cl->_userinfoshort_ctx_);

	cl->sendinfo = true;
	cl->isBot = 0;
}

void PF2_Remove_Bot(int entnum)
{
	client_t *cl;
	int old_self;

	if ( entnum < 1 || entnum > MAX_CLIENTS )
	{
		Con_Printf( "tried to remove a non-botclient %d \n", entnum );
		return;
	}
	cl = &svs.clients[entnum - 1];
	if ( !cl->isBot )
	{
		Con_Printf( "tried to remove a non-botclient %d \n", entnum );
		return;
	}
	old_self = pr_global_struct->self; //save self

	pr_global_struct->self = entnum;
	RemoveBot(cl);
	pr_global_struct->self = old_self;

}

// FIXME: Why PR2_UserInfoChanged is not called here? Like for normal players.
//        Why we need this special handling in the first place?
void PF2_SetBotUserInfo(int entnum, char *key, char *value, int flags)
{
	client_t *cl;
	int     i;
	extern char *shortinfotbl[];

	if (strstr(key, "&c") || strstr(key, "&r") || strstr(value, "&c") || strstr(value, "&r"))
		return;

	if ( entnum < 1 || entnum > MAX_CLIENTS )
	{
		Con_Printf( "tried to change userinfo a non-botclient %d \n", entnum );
		return;
	}
	cl = &svs.clients[entnum - 1];
	if ( !cl->isBot )
	{
		Con_Printf( "tried to change userinfo a non-botclient %d \n", entnum );
		return;
	}

	if ( flags & SETUSERINFO_STAR )
		Info_SetStar( &cl->_userinfo_ctx_, key, value );
	else
		Info_Set( &cl->_userinfo_ctx_, key, value );
	SV_ExtractFromUserinfo( cl, !strcmp( key, "name" ) );

	for ( i = 0; shortinfotbl[i] != NULL; i++ )
	{
		if ( key[0] == '_' || !strcmp( key, shortinfotbl[i] ) )
		{
			char *nuw = Info_Get( &cl->_userinfo_ctx_, key );

			if ( flags & SETUSERINFO_STAR )
				Info_SetStar( &cl->_userinfoshort_ctx_, key, nuw );
			else
				Info_Set( &cl->_userinfoshort_ctx_, key, nuw );

			i = cl - svs.clients;
			MSG_WriteByte( &sv.reliable_datagram, svc_setinfo );
			MSG_WriteByte( &sv.reliable_datagram, i );
			MSG_WriteString( &sv.reliable_datagram, key );
			MSG_WriteString( &sv.reliable_datagram, nuw );
			break;
		}
	}
}

void PF2_SetBotCMD(int entnum, int msec, float a1, float a2, float a3,
				int forwardmove, int sidemove, int upmove, int buttons, int impulse)
{
	client_t *cl;

	if ( entnum < 1 || entnum > MAX_CLIENTS )
	{
		Con_Printf( "tried to set cmd a non-botclient %d \n", entnum );
		return;
	}
	cl = &svs.clients[entnum - 1];
	if ( !cl->isBot )
	{
		Con_Printf( "tried to set cmd a non-botclient %d \n", entnum );
		return;
	}
	cl->botcmd.msec = msec;
	cl->botcmd.angles[0] = a1;
	cl->botcmd.angles[1] = a2;
	cl->botcmd.angles[2] = a3;
	cl->botcmd.forwardmove = forwardmove;
	cl->botcmd.sidemove = sidemove;
	cl->botcmd.upmove = upmove;
	cl->botcmd.buttons = buttons;
	cl->botcmd.impulse = impulse;

	if (cl->edict->v->fixangle)
	{
		VectorCopy(cl->edict->v->angles, cl->botcmd.angles);
		cl->botcmd.angles[PITCH] *= -3;
		cl->edict->v->fixangle = 0;
	}
}

//=========================================
// some time support in QVM
//=========================================

/*
==============
PF2_QVMstrftime
==============
*/
int PF2_QVMstrftime(char *valbuff, int sizebuff, char *fmt, int offset)
{
	struct tm *newtime;
	time_t long_time;
	int ret;

	if (sizebuff <= 0 || !valbuff) {
		Con_DPrintf("PF2_QVMstrftime: wrong buffer\n");
		return 0;
	}

	time(&long_time);
	long_time += offset;
	newtime = localtime(&long_time);

	if (!newtime)
	{
		valbuff[0] = 0; // or may be better set to "#bad date#" ?
		return 0;
	}

	ret = (int)strftime(valbuff, sizebuff-1, fmt, newtime);

	if (!ret) {
		valbuff[0] = 0; // or may be better set to "#bad date#" ?
		Con_DPrintf("PF2_QVMstrftime: buffer size too small\n");
		return 0;
	}
	return ret;
}

// a la the ZQ_PAUSE QC extension
void PF2_setpause(int pause)
{
	if (pause != (sv.paused & 1))
		SV_TogglePause (NULL, 1);
}

void PF2_SetUserInfo(int entnum, char *k, char *v, int flags)
{
	client_t *cl;
	char   key[MAX_KEY_STRING];
	char   value[MAX_KEY_STRING];
	char   s[MAX_KEY_STRING * 4];
	int     i;
	extern char *shortinfotbl[];

	if (strstr(k, "&c") || strstr(k, "&r") || strstr(v, "&c") || strstr(v, "&r"))
		return;

	if ( entnum < 1 || entnum > MAX_CLIENTS )
	{
		Con_Printf( "tried to change userinfo a non-client %d \n", entnum );
		return;
	}

	cl = &svs.clients[entnum - 1];

	// well, our API is weird
	if ( cl->isBot )
	{
		PF2_SetBotUserInfo(entnum, k, v, flags);
		return;
	}

	// tokenize

	snprintf( s, sizeof(s), "PF2_SetUserInfo \"%-.*s\" \"%-.*s\"", (int)sizeof(key), k, (int)sizeof(value), v );

	Cmd_TokenizeString( s );

	// well, PR2_UserInfoChanged() may call PF2_SetUserInfo() again, so we better save thouse
	strlcpy( key, Cmd_Argv(1), sizeof(key) );
	strlcpy( value, Cmd_Argv(2), sizeof(value) );

	if( sv_vm )
	{
		pr_global_struct->time = sv.time;
		pr_global_struct->self = EDICT_TO_PROG(cl->edict);

		if (PR2_UserInfoChanged(0))
			return;
	}

	if ( flags & SETUSERINFO_STAR )
		Info_SetStar( &cl->_userinfo_ctx_, key, value );
	else
		Info_Set( &cl->_userinfo_ctx_, key, value );

	SV_ExtractFromUserinfo( cl, !strcmp( key, "name" ) );
	PR2_UserInfoChanged(1);

	for ( i = 0; shortinfotbl[i] != NULL; i++ )
	{
		if ( !strcmp( key, shortinfotbl[i] ) )
		{
			char *nuw = Info_Get( &cl->_userinfo_ctx_, key );

			// well, here we do not have if ( flags & SETUSERINFO_STAR ) because shortinfotbl[] does't have any star key

			Info_Set( &cl->_userinfoshort_ctx_, key, nuw );

			i = cl - svs.clients;
			MSG_WriteByte( &sv.reliable_datagram, svc_setinfo );
			MSG_WriteByte( &sv.reliable_datagram, i );
			MSG_WriteString( &sv.reliable_datagram, key );
			MSG_WriteString( &sv.reliable_datagram, nuw );
			break;
		}
	}
}

void PF2_VisibleTo(int viewer, int first, int len, byte *visible)
{
	int e, last = first + len;
	edict_t *ent;
	edict_t *viewer_ent = EDICT_NUM(viewer);
	vec3_t org;
	byte *pvs;

	if (last > sv.num_edicts)
		last = sv.num_edicts;

	VectorAdd(viewer_ent->v->origin, viewer_ent->v->view_ofs, org);
	pvs = CM_FatPVS(org);

	for (e = first, ent = EDICT_NUM(e); e < last; e++, ent = NEXT_EDICT(ent))
	{
		int i;
		if (ent->e.num_leafs < 0 || ent->e.free
			|| (e >= 1 && e <= MAX_CLIENTS && svs.clients[e - 1].state != cs_spawned)) {
			continue; // Ignore free edicts or not active client.
		}
		for (i = 0; i < ent->e.num_leafs; i++) {
			if (pvs[ent->e.leafnums[i] >> 3] & (1 << (ent->e.leafnums[i]&7))) {
				visible[e - first] = true; // seems to be visible
				break;
			}
		}
	}
}

static qbool PR2_CvarWritable(const char *name)
{
	cvar_t *var = Cvar_Find(name);

	return !var || !(var->flags & CVAR_NOTFROMSERVER);
}

//===========================================================================
// SysCalls
//===========================================================================

#define VMV(x) _vmf(args[x]), _vmf(args[(x) + 1]), _vmf(args[(x) + 2])
#define VME(x) EDICT_NUM(args[x])
intptr_t PR2_GameSystemCalls(intptr_t *args) {
	switch (args[0]) {
	case G_GETAPIVERSION:
		return GAME_API_VERSION;
	case G_DPRINT:
		Con_DPrintf("%s", (const char *)VMA(1));
		return 0;
	case G_ERROR:
		PR2_RunError(VMA(1));
		return 0;
	case G_GetEntityToken:
		VM_CheckBounds(sv_vm, args[1], args[2]);
		pr2_ent_data_ptr = COM_Parse(pr2_ent_data_ptr);
		strlcpy(VMA(1), com_token, args[2]);
		return pr2_ent_data_ptr != NULL;
	case G_SPAWN_ENT:
		return NUM_FOR_EDICT(ED_Alloc());
	case G_REMOVE_ENT:
		ED_Free(VME(1));
		return 0;
	case G_PRECACHE_SOUND:
		PF2_precache_sound(VMA(1));
		return 0;
	case G_PRECACHE_MODEL:
		PF2_precache_model(VMA(1));
		return 0;
	case G_LIGHTSTYLE:
		PF2_lightstyle(args[1], VMA(2));
		return 0;
	case G_SETORIGIN:
		PF2_setorigin(VME(1), VMV(2));
		return 0;
	case G_SETSIZE:
		PF2_setsize(VME(1), VMV(2), VMV(5));
		return 0;
	case G_SETMODEL:
		PF2_setmodel(VME(1), VMA(2));
		return 0;
	case G_BPRINT:
		SV_BroadcastPrintfEx(args[1], args[3], "%s", VMA(2));
		return 0;
	case G_SPRINT:
		PF2_sprint(args[1], args[2], VMA(3), args[4]);
		return 0;
	case G_CENTERPRINT:
		PF2_centerprint(args[1], VMA(2));
		return 0;
	case G_AMBIENTSOUND:
		PF2_ambientsound(VMV(1), VMA(4), VMF(5), VMF(6));
		return 0;
	case G_SOUND:
		/*
		=================
		PF2_sound

		Each entity can have eight independant sound sources, like voice,
		weapon, feet, etc.

		Channel 0 is an auto-allocate channel, the others override anything
		already running on that entity/channel pair.

		An attenuation of 0 will play full volume everywhere in the level.
		Larger attenuations will drop off.
		void sound( gedict_t * ed, int channel, char *samp, float vol, float att )
		=================
		*/
		SV_StartSound(VME(1), args[2], VMA(3), VMF(4) * 255, VMF(5));
		return 0;
	case G_TRACELINE:
		PF2_traceline(VMV(1), VMV(4), args[7], args[8]);
		return 0;
	case G_CHECKCLIENT:
		return PF2_checkclient();
	case G_STUFFCMD:
		PF2_stuffcmd(args[1], VMA(2), args[3]);
		return 0;
	case G_LOCALCMD:
		/* =================
		Sends text over to the server's execution buffer

		localcmd (string)
		================= */
		Cbuf_AddTextEx(&cbuf_server, VMA(1));
		return 0;
	case G_CVAR:
		return PASSFLOAT(Cvar_Value(VMA(1)));
	case G_CVAR_SET:
		if (PR2_CvarWritable(VMA(1)))
			Cvar_SetByName(VMA(1), VMA(2));
		return 0;
	case G_FINDRADIUS:
		return PF2_FindRadius(NUM_FOR_GAME_EDICT(VMA(1)), (float *)VMA(2), VMF(3));
	case G_WALKMOVE:
		return PF2_walkmove(VME(1), VMF(2), VMF(3));
	case G_DROPTOFLOOR:
		return PF2_droptofloor(VME(1));
	case G_CHECKBOTTOM:
		return SV_CheckBottom(VME(1));
	case G_POINTCONTENTS:
		return PF2_pointcontents(VMV(1));
	case G_NEXTENT:
		return PF2_nextent(args[1]);
	case G_AIM:
		return 0;
	case G_MAKESTATIC:
		PF2_makestatic(VME(1));
		return 0;
	case G_SETSPAWNPARAMS:
		PF2_setspawnparms(args[1]);
		return 0;
	case G_CHANGELEVEL:
		PF2_changelevel(VMA(1), VMA(2));
		return 0;
	case G_LOGFRAG:
		PF2_logfrag(args[1], args[2]);
		return 0;
	case G_GETINFOKEY:
		VM_CheckBounds(sv_vm, args[3], args[4]);
		PF2_infokey(args[1], VMA(2), VMA(3), args[4]);
		return 0;
	case G_MULTICAST:
		PF2_multicast(VMV(1), args[4]);
		return 0;
	case G_DISABLEUPDATES:
		PF2_disable_updates(args[1], VMF(2));
		return 0;
	case G_WRITEBYTE:
		PF2_WriteByte(args[1], args[2]);
		return 0;
	case G_WRITECHAR:
		PF2_WriteChar(args[1], args[2]);
		return 0;
	case G_WRITESHORT:
		PF2_WriteShort(args[1], args[2]);
		return 0;
	case G_WRITELONG:
		PF2_WriteLong(args[1], args[2]);
		return 0;
	case G_WRITEANGLE:
		PF2_WriteAngle(args[1], VMF(2));
		return 0;
	case G_WRITECOORD:
		PF2_WriteCoord(args[1], VMF(2));
		return 0;
	case G_WRITESTRING:
		PF2_WriteString(args[1], VMA(2));
		return 0;
	case G_WRITEENTITY:
		PF2_WriteEntity(args[1], args[2]);
		return 0;
	case G_FLUSHSIGNON:
		SV_FlushSignon();
		return 0;
	case g_memset:
		VM_CheckBounds(sv_vm, args[1], args[3]);
		memset(VMA(1), args[2], args[3]);
		return args[1];
	case g_memcpy:
		VM_CheckBounds2(sv_vm, args[1], args[2], args[3]);
		memcpy(VMA(1), VMA(2), args[3]);
		return args[1];
	case g_strncpy:
		VM_CheckBounds2(sv_vm, args[1], args[2], args[3]);
		strncpy(VMA(1), VMA(2), args[3]);
		return args[1];
	case g_sin:
		return PASSFLOAT(sin(VMF(1)));
	case g_cos:
		return PASSFLOAT(cos(VMF(1)));
	case g_atan2:
		return PASSFLOAT(atan2(VMF(1), VMF(2)));
	case g_sqrt:
		return PASSFLOAT(sqrt(VMF(1)));
	case g_floor:
		return PASSFLOAT(floor(VMF(1)));
	case g_ceil:
		return PASSFLOAT(ceil(VMF(1)));
	case g_acos:
		return PASSFLOAT(acos(VMF(1)));
	case G_CMD_ARGC:
		return Cmd_Argc();
	case G_CMD_ARGV:
		VM_CheckBounds(sv_vm, args[2], args[3]);
		strlcpy(VMA(2), Cmd_Argv(args[1]), args[3]);
		return 0;
	case G_TraceCapsule:
		PF2_TraceCapsule(VMV(1), VMV(4), args[7], VME(8), VMV(9), VMV(12));
		return 0;
	case G_FSOpenFile:
		VM_CheckBounds(sv_vm, args[2], sizeof(fileHandle_t));
		if (!VMA(2)) {
			return -1;
		}
		return PF2_FS_OpenFile(VMA(1), (fileHandle_t *)VMA(2), (fsMode_t)args[3]);
	case G_FSCloseFile:
		PF2_FS_CloseFile((fileHandle_t)args[1]);
		return 0;
	case G_FSReadFile:
		if (args[2] <= 0 || args[2] > INT_MAX) {
			return 0;
		}
		VM_CheckBounds(sv_vm, args[1], args[2]);
		return PF2_FS_ReadFile(VMA(1), args[2], (fileHandle_t)args[3]);
	case G_FSWriteFile:
		if (args[2] <= 0 || args[2] > INT_MAX) {
			return 0;
		}
		VM_CheckBounds(sv_vm, args[1], args[2]);
		return PF2_FS_WriteFile(VMA(1), args[2], (fileHandle_t)args[3]);
	case G_FSSeekFile:
		return PF2_FS_SeekFile((fileHandle_t)args[1], args[2], (fsOrigin_t)args[3]);
	case G_FSTellFile:
		return PF2_FS_TellFile((fileHandle_t)args[1]);
	case G_FSGetFileList:
		if (args[4] <= 0 || args[4] > INT_MAX || !VMA(3)) {
			return 0;
		}
		VM_CheckBounds(sv_vm, args[3], args[4]);
		return PF2_FS_GetFileList(VMA(1), VMA(2), VMA(3), (size_t)args[4], args[5]);
	case G_CVAR_SET_FLOAT:
		if (PR2_CvarWritable(VMA(1)))
			Cvar_SetValueByName(VMA(1), VMF(2));
		return 0;
	case G_CVAR_STRING:
		VM_CheckBounds(sv_vm, args[2], args[3]);
		strlcpy(VMA(2), Cvar_String(VMA(1)), args[3]);
		return 0;
	case G_Map_Extension:
		return PF2_Map_Extension(VMA(1), args[2]);
	case G_strcmp:
		return strcmp(VMA(1), VMA(2));
	case G_strncmp:
		return strncmp(VMA(1), VMA(2), args[3]);
	case G_stricmp:
		return strcasecmp(VMA(1), VMA(2));
	case G_strnicmp:
		return strncasecmp(VMA(1), VMA(2), args[3]);
	case G_Find:
		return PF2_Find(NUM_FOR_GAME_EDICT(VMA(1)), args[2], VMA(3));
	case G_executecmd:
		PF2_executecmd();
		return 0;
	case G_conprint:
		Sys_Printf("%s", VMA(1));
		return 0;
	case G_readcmd:
		VM_CheckBounds(sv_vm, args[2], args[3]);
		PF2_readcmd(VMA(1), VMA(2), args[3]);
		return 0;
	case G_redirectcmd:
		PF2_redirectcmd(NUM_FOR_GAME_EDICT(VMA(1)), VMA(2));
		return 0;
	case G_Add_Bot:
		return PF2_Add_Bot(VMA(1), args[2], args[3], VMA(4));
	case G_Remove_Bot:
		PF2_Remove_Bot(args[1]);
		return 0;
	case G_SetBotUserInfo:
		PF2_SetBotUserInfo(args[1], VMA(2), VMA(3), args[4]);
		return 0;
	case G_SetBotCMD:
		PF2_SetBotCMD(args[1], args[2], VMV(3), args[6], args[7], args[8], args[9], args[10]);
		return 0;
	case G_QVMstrftime:
		VM_CheckBounds(sv_vm, args[1], args[2]);
		return PF2_QVMstrftime(VMA(1), args[2], VMA(3), args[4]);
	case G_CMD_ARGS:
		VM_CheckBounds(sv_vm, args[1], args[2]);
		strlcpy(VMA(1), Cmd_Args(), args[2]);
		return 0;
	case G_CMD_TOKENIZE:
		Cmd_TokenizeString(VMA(1));
		return 0;
	case g_strlcpy:
		VM_CheckBounds(sv_vm, args[1], args[3]);
		return strlcpy(VMA(1), VMA(2), args[3]);
	case g_strlcat:
		VM_CheckBounds(sv_vm, args[1], args[3]);
		return strlcat(VMA(1), VMA(2), args[3]);
	case G_MAKEVECTORS:
		AngleVectors(VMA(1), pr_global_struct->v_forward, pr_global_struct->v_right,
								 pr_global_struct->v_up);
		return 0;
	case G_NEXTCLIENT:
		return PF2_nextclient(NUM_FOR_GAME_EDICT(VMA(1)));
	case G_PRECACHE_VWEP_MODEL:
		return PF2_precache_vwep_model(VMA(1));
	case G_SETPAUSE:
		PF2_setpause(args[1]);
		return 0;
	case G_SETUSERINFO:
		PF2_SetUserInfo(args[1], VMA(2), VMA(3), args[4]);
		return 0;
	case G_MOVETOGOAL:
		PF2_MoveToGoal(VMF(1));
		return 0;
	case G_VISIBLETO:
		VM_CheckBounds(sv_vm, args[4], args[3]);
		memset(VMA(4), 0, args[3]); // Ensure same memory state on each run.
		PF2_VisibleTo(args[1], args[2], args[3], VMA(4));
		return 0;
	default:
		if (args[0] >= _G__LASTAPI && ext_syscall_tbl[args[0] - G_EXTENSIONS_FIRST])
		{
			return ext_syscall_tbl[args[0] - G_EXTENSIONS_FIRST](args);
		}
		else
		{
			SV_Error("Bad game system trap: %ld", (long int)args[0]);
		}
	}
	return 0;
}

#endif /* USE_PR2 */

#endif // !CLIENTONLY
