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

#include "quakedef.h"
#include "gl_model.h"
#include "vx_stuff.h"
#include "pmove.h"
#include "utils.h"
#include "qmb_particles.h"
#include "rulesets.h"
#include "teamplay.h"
#include "csqc_client.h"

/* Separate RD buffers keep legacy frame capacities and demo layouts unchanged. */
struct cl_rd_state_s {
	rd_client_entity_t *current, *previous, *candidate; // Atomic publish and interpolation buffers.
	rd_client_entity_t *baselines;       // RD baselines have different defaults/fields from QW.
	rd_entity_state_t *statics;          // Raw RD statics, indexed by the existing static list.
	float time, oldtime;                // Server timestamps for the two published frames.
	qbool valid;                       // A reset-world marker established the initial state.
	int slot_limit;                    // Exclusive inspected slot extent; includes failed scratch writes, never shrinks.
	int player_lerp_sequence[MAX_CLIENTS]; // Animation bases retained across chunks of one MVD frame.
	int player_lerp_frame;              // Parsecount for the captured player bases.
	float player_lerp_time;             // RD server timestamp for the captured player bases.
	qbool player_lerp_valid;            // Distinguish initial storage from frame zero.
};

void CL_RD_ToLegacy(const rd_entity_state_t *s, entity_state_t *to)
{
	memset(to, 0, sizeof(*to));
	to->number = s->number;
	VectorCopy(s->origin, to->origin);
	VectorCopy(s->angles, to->angles);
	to->modelindex = s->modelindex;
	to->frame = s->frame;
	to->skinnum = s->skinnum;
	to->colormap = s->colormap;
	to->effects = s->effects;
#ifdef FTE_PEXT_SCALE
	to->scale = s->scale;
#endif
#ifdef FTE_PEXT_TRANS
	/* Legacy zero means opaque; approximate RD zero with its minimum alpha. */
	to->trans = s->trans == 255 ? 0 : max(1, s->trans);
#endif
#ifdef FTE_PEXT_COLOURMOD
	memcpy(to->colourmod, s->colourmod, sizeof(to->colourmod));
#endif
}

void CL_RD_ToPlayer(const rd_client_entity_t *entity, player_state_t *to)
{
	const rd_entity_state_t *s = &entity->state;
	int i;
	memset(to, 0, sizeof(*to));
	to->flags = s->solidsize ? PF_SOLID : 0;
	switch (s->pmovetype & RD_MOVETYPE_MASK) {
	case RD_MOVETYPE_NOCLIP:
		to->pm_type = cl.z_ext & Z_EXT_PM_TYPE_NEW ? PM_SPECTATOR : PM_OLD_SPECTATOR;
		break;
	case RD_MOVETYPE_FLY:
		to->pm_type = PM_FLY;
		break;
	case RD_MOVETYPE_NONE:
		to->pm_type = PM_NONE;
		break;
	case RD_MOVETYPE_LOCK:
		to->pm_type = PM_LOCK;
		break;
	case RD_MOVETYPE_TOSS:
	case RD_MOVETYPE_BOUNCE:
		to->pm_type = PM_DEAD;
		to->flags |= PF_DEAD;
		break;
	default:
		to->pm_type = PM_NORMAL;
		break;
	}
	to->onground = !!(s->pmovetype & RD_MOVETYPE_ONGROUND);
	to->jump_held = !!(s->pmovetype & RD_MOVETYPE_JUMP_HELD);
	to->messagenum = cl.parsecount;
	to->state_time = entity->state_time - s->msec * 0.001;
	VectorCopy(s->origin, to->origin);
	/* Playerinfo uses signed angles; retain the cyclic RD representation separately. */
	for (i = 0; i < 3; ++i) {
		float angle = entity->viewangles[i];
		if (angle >= 180.0f) {
			angle -= 360.0f;
		}
		to->viewangles[i] = angle;
		to->command.angles[i] = angle;
		to->velocity[i] = s->velocity[i] / 8.0f;
	}
	to->command.forwardmove = s->movement[0];
	to->command.sidemove = s->movement[1];
	to->command.upmove = s->movement[2];
	to->command.msec = s->msec;
	to->modelindex = s->modelindex;
	to->frame = s->frame;
	to->skinnum = s->skinnum;
	to->effects = s->effects;
	to->weaponframe = s->weaponframe;
#ifdef FTE_PEXT_SCALE
	to->scale = s->scale;
#endif
#ifdef FTE_PEXT_TRANS
	to->alpha = s->trans == 255 ? 0 : max(1, s->trans);
#endif
	/* Player modelindex2 selects the vwep table; other entities use model precaches. */
	to->vw_index = (unsigned int)s->modelindex2 < MAX_VWEP_MODELS ? s->modelindex2 : 0;
}

/* FTE base-RD null defaults, including identity appearance values. */
static void CL_RD_InitEntity(rd_client_entity_t *entity)
{
	memset(entity, 0, sizeof(*entity));
	MSG_RD_InitState(&entity->state);
}

/* Allocate only when an RD signon or entity stream actually needs these buffers. */
static struct cl_rd_state_s *CL_RD_EnsureState(void)
{
	if (!cl.rd) {
		cl.rd = Q_calloc(1, sizeof(*cl.rd));
		cl.rd->slot_limit = MAX_CLIENTS + 1; // Missing players must still be cleared when publishing.

		cl.rd->current = Q_calloc(CL_MAX_EDICTS, sizeof(*cl.rd->current));
		cl.rd->previous = Q_calloc(CL_MAX_EDICTS, sizeof(*cl.rd->previous));
		cl.rd->candidate = Q_calloc(CL_MAX_EDICTS, sizeof(*cl.rd->candidate));
		cl.rd->baselines = Q_calloc(CL_MAX_EDICTS, sizeof(*cl.rd->baselines));
	}
	return cl.rd;
}

/* Release retained allocations before the owning client state is wiped. */
void CL_RD_Clear(void)
{
	if (!cl.rd) {
		return;
	}
	Q_free(cl.rd->current);
	Q_free(cl.rd->previous);
	Q_free(cl.rd->candidate);
	Q_free(cl.rd->baselines);
	Q_free(cl.rd->statics);
	Q_free(cl.rd);
}

/* Startup writers read the accepted baseline without a legacy projection. */
const rd_client_entity_t *CL_RD_Baseline(int number)
{
	if (!cl.rd || number <= 0 || number >= CL_MAX_EDICTS || !cl.rd->baselines[number].state.number) {
		return NULL;
	}
	return &cl.rd->baselines[number];
}

/* Raw statics share the renderer static list's indices and map lifetime. */
const rd_entity_state_t *CL_RD_Static(int index)
{
	return cl.rd && cl.rd->statics && index >= 0 && index < MAX_STATIC_ENTITIES
		? &cl.rd->statics[index] : NULL;
}

/* Retain only successfully parsed static records for demo startup. */
void CL_RD_SetStatic(int index, const rd_entity_state_t *state)
{
	struct cl_rd_state_s *rd = CL_RD_EnsureState();
	if (index < 0 || index >= MAX_STATIC_ENTITIES) {
		Host_Error("Invalid RD static index");
	}
	if (!rd->statics) {
		rd->statics = Q_calloc(MAX_STATIC_ENTITIES, sizeof(*rd->statics));
	}
	rd->statics[index] = *state;
}

// MVD's entity-only float coordinates apply to RD baselines and live states too.
static float CL_RD_ReadCoord(void)
{
	return cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS ? MSG_ReadFloat() : MSG_ReadCoord();
}

/* Decode one base-RD payload transactionally, consuming unsupported visuals too. */
qbool CL_RD_ReadState(rd_client_entity_t *result, const rd_client_entity_t *old,
					 const rd_client_entity_t *baseline, int number)
{
	rd_client_entity_t next;
	rd_entity_state_t *s = &next.state;
	unsigned int bits = (unsigned int)MSG_ReadByte(), pred = 0;
	int i;
	if (bits & UF_EXTEND1) {
		bits |= (unsigned int)MSG_ReadByte() << 8;
	}
	if (bits & UF_EXTEND2) {
		bits |= (unsigned int)MSG_ReadByte() << 16;
	}
	if (bits & UF_EXTEND3) {
		bits |= (unsigned int)MSG_ReadByte() << 24;
	}
	if (msg_badread || number < 0 || number >= CL_MAX_EDICTS || (bits & (UF_BONEDATA | UF_UNUSED1 | UF_EXTEND4))) {
		return false;
	}
	if ((bits & UF_RESET) && baseline) {
		next = *baseline;
	} else if (!(bits & UF_RESET) && old) {
		next = *old;
	} else {
		CL_RD_InitEntity(&next);
	}
	s->number = number;
	next.reset = !!(bits & UF_RESET);
	if (bits & UF_FRAME) {
		s->frame = bits & UF_16BIT_LERPTIME ? (unsigned short)MSG_ReadShort() : MSG_ReadByte();
	}
	if (bits & UF_ORIGINXY) {
		s->origin[0] = CL_RD_ReadCoord();
		s->origin[1] = CL_RD_ReadCoord();
	}
	if (bits & UF_ORIGINZ) {
		s->origin[2] = CL_RD_ReadCoord();
	}
	if (bits & UF_ANGLESXZ) {
		s->angles[0] = bits & UF_PREDINFO ? MSG_ReadAngle16() : MSG_ReadAngle();
		s->angles[2] = bits & UF_PREDINFO ? MSG_ReadAngle16() : MSG_ReadAngle();
	}
	if (bits & UF_ANGLESY) {
		s->angles[1] = bits & UF_PREDINFO ? MSG_ReadAngle16() : MSG_ReadAngle();
	}
	if ((bits & (UF_EFFECTS | UF_EFFECTS2_OLD)) == (UF_EFFECTS | UF_EFFECTS2_OLD)) {
		s->effects = MSG_ReadLong();
	} else if (bits & UF_EFFECTS2_OLD) {
		s->effects = (unsigned short)MSG_ReadShort();
	} else if (bits & UF_EFFECTS) {
		s->effects = MSG_ReadByte();
	}
	memset(s->movement, 0, sizeof(s->movement));
	memset(s->velocity, 0, sizeof(s->velocity));
	s->msec = 0;
	if (bits & UF_PREDINFO) {
		pred = MSG_ReadByte();
		for (i = 0; i < 3; ++i) {
			if (pred & (UFP_FORWARD << i)) {
				s->movement[i] = MSG_ReadShort();
			}
		}
		if (pred & UFP_MOVETYPE) {
			s->pmovetype = MSG_ReadByte();
		}
		if (pred & UFP_VELOCITYXY) {
			s->velocity[0] = MSG_ReadShort();
			s->velocity[1] = MSG_ReadShort();
		}
		if (pred & UFP_VELOCITYZ) {
			s->velocity[2] = MSG_ReadShort();
		}
		if (pred & UFP_MSEC) {
			s->msec = MSG_ReadByte();
		}
		if (pred & UFP_WEAPONFRAME_OLD) {
			s->weaponframe = MSG_ReadByte();
			if (s->weaponframe & 128) {
				s->weaponframe = (s->weaponframe & 127) | ((unsigned int)MSG_ReadByte() << 7);
			}
		}
	}
	for (i = 0; i < 3; ++i) {
		if (bits & (i == 1 ? UF_ANGLESY : UF_ANGLESXZ)) {
			float a = s->angles[i] * (i == 0 ? (bits & UF_PREDINFO ? -3 : -1) : 1);
			next.viewangles[i] = ((int)(a * 65536.0f / 360.0f) & 65535) * (360.0f / 65536.0f);
		}
	}
	if (bits & UF_MODEL) {
		s->modelindex = bits & UF_16BIT_LERPTIME ? (unsigned short)MSG_ReadShort() : MSG_ReadByte();
	}
	if (bits & UF_SKIN) {
		s->skinnum = bits & UF_16BIT_LERPTIME ? MSG_ReadShort() : MSG_ReadByte();
	}
	if (bits & UF_COLORMAP) {
		s->colormap = MSG_ReadByte();
	}
	if (bits & UF_SOLID) {
		s->solidsize = (unsigned short)MSG_ReadShort();
	}
	if (bits & UF_FLAGS) {
		s->dpflags = MSG_ReadByte();
	}
	if (bits & UF_ALPHA) {
		s->trans = MSG_ReadByte();
	}
	if (bits & UF_SCALE) {
		s->scale = MSG_ReadByte();
	}
	if (bits & UF_DRAWFLAGS) {
		s->drawflags = MSG_ReadByte();
		s->abslight = (s->drawflags & MLS_MASK) >= MLS_ADDLIGHT ? MSG_ReadByte() : 0;
	}
	if (bits & UF_TAGINFO) {
		s->tagentity = MSG_RD_ReadEntityRef();
		s->tagindex = MSG_ReadByte();
	}
	if (bits & UF_LIGHT) {
		for (i = 0; i < 4; ++i) {
			s->light[i] = (unsigned short)MSG_ReadShort();
		}
		s->lightstyle = MSG_ReadByte();
		s->lightpflags = MSG_ReadByte();
	}
	if (bits & UF_TRAILEFFECT) {
		unsigned int trail = (unsigned short)MSG_ReadShort();
		s->traileffect = trail & RD_TRAILEFFECT_MASK;
		s->emiteffect = trail & RD_TRAILEFFECT_EMIT ? ((unsigned short)MSG_ReadShort() & RD_TRAILEFFECT_MASK) : 0;
	}
	if (bits & UF_COLORMOD) {
		for (i = 0; i < 3; ++i) {
			s->colourmod[i] = MSG_ReadByte();
		}
	}
	if (bits & UF_GLOW) {
		s->glowsize = MSG_ReadByte();
		s->glowcolour = MSG_ReadByte();
		for (i = 0; i < 3; ++i) {
			s->glowmod[i] = MSG_ReadByte();
		}
	}
	if (bits & UF_FATNESS) {
		s->fatness = MSG_ReadChar();
	}
	if (bits & UF_MODELINDEX2) {
		s->modelindex2 = bits & UF_16BIT_LERPTIME ? (unsigned short)MSG_ReadShort() : MSG_ReadByte();
	}
	if (bits & UF_GRAVITYDIR) {
		s->gravitydir[0] = MSG_ReadByte();
		s->gravitydir[1] = MSG_ReadByte();
	}
	if (msg_badread || (unsigned int)s->modelindex >= MAX_MODELS || (unsigned int)s->modelindex2 >= MAX_MODELS || s->tagentity >= CL_MAX_EDICTS) {
		return false;
	}
	for (i = 0; i < 3; ++i) {
		if (!isfinite(s->origin[i]) || !isfinite(s->angles[i])) {
			return false;
		}
	}
	*result = next;
	return true;
}

/* RD statics omit the entity reference; numbered baselines retain full RD data. */
qbool CL_RD_ReadBaseline(rd_client_entity_t *result, qbool numbered)
{
	unsigned int number = numbered ? MSG_RD_ReadEntityRef() : 0;
	rd_client_entity_t next;
	if (number >= CL_MAX_EDICTS || !CL_RD_ReadState(&next, NULL, NULL, number)) {
		return false;
	}
	if (numbered) {
		CL_RD_EnsureState()->baselines[number] = next;
	}
	*result = next;
	return true;
}

/* Decode a complete frame before replacing the last valid persistent state. */
qbool CL_RD_ParseEntities(void)
{
	struct cl_rd_state_s *rd = CL_RD_EnsureState();
	rd_client_entity_t *swap;
	float time = MSG_ReadFloat();
	qbool valid = rd->valid;
	int last = 0, i;
	if (msg_badread || !isfinite(time)) {
		return false;
	}
	/* All three active buffers remain allocation-zero beyond slot_limit. Keep
	 * the extent after a failed decode so the next copy also clears dirty scratch. */
	memcpy(rd->candidate, rd->current, rd->slot_limit * sizeof(*rd->current));
	for (i = 0; i < rd->slot_limit; ++i) {
		rd->candidate[i].reset = false;
	}
	for (;;) {
		unsigned int word = (unsigned short)MSG_ReadShort(), number;
		qbool remove = !!(word & RD_ENTITYINDEX_REMOVE);
		if (msg_badread) {
			return false;
		}
		if (!word) {
			break;
		}
		number = word & RD_ENTITYINDEX_MASK;
		if (word & RD_ENTITYINDEX_EXTEND) {
			number |= (unsigned int)MSG_ReadByte() << 14;
		}
		if (msg_badread || number >= CL_MAX_EDICTS) {
			return false;
		}
		rd->slot_limit = max(rd->slot_limit, number + 1);
		if (!number && remove && !last) {
			memset(rd->candidate, 0, rd->slot_limit * sizeof(*rd->candidate));
			valid = true;
			continue;
		}
		if (!number || number <= (unsigned int)last) {
			return false;
		}
		last = number;
		if (remove) {
			memset(&rd->candidate[number], 0, sizeof(rd->candidate[number]));
		} else {
			const rd_client_entity_t *old = rd->candidate[number].state.number ? &rd->candidate[number] : NULL;
			const rd_client_entity_t *base = rd->baselines[number].state.number ? &rd->baselines[number] : NULL;
			if (!CL_RD_ReadState(&rd->candidate[number], old, base, number)) {
				return false;
			}
			rd->candidate[number].state_time = cl.parsecounttime;
		}
	}
	if (!valid) {
		return true; /* Await reset-world recovery without publishing unknown state. */
	}
	swap = rd->previous;
	rd->previous = rd->current;
	rd->current = rd->candidate;
	rd->candidate = swap;
	rd->oldtime = rd->time;
	rd->time = time;
	rd->valid = true;
	return true;
}

/* Access only published state, and suppress interpolation through explicit resets. */
const rd_client_entity_t *CL_RD_Entity(int number, qbool previous)
{
	const rd_client_entity_t *entity;
	if (!cl.rd || !cl.rd->valid || number <= 0 || number >= cl.rd->slot_limit) {
		return NULL;
	}
	if (previous && cl.rd->current[number].reset) {
		return NULL;
	}
	entity = previous ? &cl.rd->previous[number] : &cl.rd->current[number];
	return entity->state.number ? entity : NULL;
}

/* Report whether the initial world reset was received. */
qbool CL_RD_Valid(void)
{
	return cl.rd && cl.rd->valid;
}

/* Bound consumer scans by the retained extent, including previous high slots. */
int CL_RD_SlotLimit(void)
{
	return CL_RD_Valid() ? cl.rd->slot_limit : 0;
}

/* RD timestamps are independent of the legacy frame ring. */
float CL_RD_Time(qbool previous)
{
	return cl.rd ? (previous ? cl.rd->oldtime : cl.rd->time) : 0;
}

static int MVD_TranslateFlags(int src);
void TP_ParsePlayerInfo(player_state_t *, player_state_t *, player_info_t *info);	

#ifdef FTE_PEXT_TRANS
// FTE switches playerinfo to the extended flags layout (PF_EXTRA_PFS byte,
// PF_ONGROUND/PF_SOLID moved to bits 22/23) when any of HULLSIZE, TRANS,
// SCALE or FATNESS is negotiated. These are the ones ezQuake supports.
#ifdef FTE_PEXT_SCALE
#define PF_EXTRA_PFS_EXTENSIONS (FTE_PEXT_TRANS | FTE_PEXT_SCALE)
#else
#define PF_EXTRA_PFS_EXTENSIONS (FTE_PEXT_TRANS)
#endif
#endif

extern cvar_t cl_predict_players, cl_solid_players, cl_rocket2grenade;
extern cvar_t cl_predict_half, cl_predict_interp;
static void CL_SetSolidPlayersEx(int playernum, qbool include_self);
extern cvar_t cl_model_bobbing;		
extern cvar_t cl_nolerp, cl_lerp_monsters, cl_newlerp;
extern cvar_t r_drawvweps;		
extern  unsigned int     cl_dlight_active[MAX_DLIGHTS/32];       

#define CL_PREDICT_INTERP_SNAP_DISTANCE 120.0f // farther than this, the glide jumps instead

static struct predicted_player {
	int flags;
	qbool active;
	vec3_t origin;	// predicted origin

	qbool predict;
	vec3_t	oldo;
	vec3_t	olda;
	vec3_t	oldv;
	player_state_t *oldstate;

	qbool drawn;
	vec3_t drawn_origin;
	int msec;
	float paused_sec;

	// cl_predict_interp: the glide between received positions
	qbool interp_valid;
	int interp_messagenum;
	double interp_start, interp_len;
	vec3_t interp_from, interp_to;
	vec3_t interp_velocity; // in the last update, to tell braking
	qbool interp_stepped; // the last target was one step up
	int interp_stops; // updates in a row that said he stops before the step
	qbool interp_dead; // in the last update, to tell a respawn
} predicted_players[MAX_CLIENTS];

char *cl_modelnames[cl_num_modelindices];
int cl_modelindices[cl_num_modelindices];

void CL_InitEnts(void) {
	int i;

	memset(cl_modelnames, 0, sizeof(cl_modelnames));

	cl_modelnames[mi_spike] = "progs/spike.mdl";
	cl_modelnames[mi_player] = "progs/player.mdl";
	cl_modelnames[mi_eyes] = "progs/eyes.mdl";
	cl_modelnames[mi_flag] = "progs/flag.mdl";
	cl_modelnames[mi_tf_flag] = "progs/tf_flag.mdl";
	cl_modelnames[mi_tf_stan] = "progs/tf_stan.mdl";
	cl_modelnames[mi_stag] = "progs/stag.mdl";
	cl_modelnames[mi_basrkey] = "progs/basrkey.bsp";
	cl_modelnames[mi_basbkey] = "progs/basbkey.bsp";
	cl_modelnames[mi_w_s_key] = "progs/w_s_key.mdl";
	cl_modelnames[mi_w_g_key] = "progs/w_g_key.mdl";
	cl_modelnames[mi_b_g_key] = "progs/b_g_key.mdl";
	cl_modelnames[mi_b_s_key] = "progs/b_s_key.mdl";
	cl_modelnames[mi_ff_flag] = "progs/ff_flag.mdl";
	cl_modelnames[mi_harbflag] = "progs/harbflag.mdl";
	cl_modelnames[mi_princess] = "progs/princess.mdl";
	cl_modelnames[mi_explod1] = "progs/s_explod.spr";
	cl_modelnames[mi_explod2] = "progs/s_expl.spr";
	cl_modelnames[mi_h_player] = "progs/h_player.mdl";
	cl_modelnames[mi_gib1] = "progs/gib1.mdl";
	cl_modelnames[mi_gib2] = "progs/gib2.mdl";
	cl_modelnames[mi_gib3] = "progs/gib3.mdl";
	cl_modelnames[mi_rocket] = "progs/missile.mdl";
	cl_modelnames[mi_grenade] = "progs/grenade.mdl";
	cl_modelnames[mi_bubble] = "progs/s_bubble.spr";
	cl_modelnames[mi_flame] = "progs/flame.mdl";	//joe

	// carried weapon models (drawviewmodel)
	cl_modelnames[mi_weapon1] = "progs/v_axe.mdl";
	cl_modelnames[mi_weapon2] = "progs/v_shot.mdl";
	cl_modelnames[mi_weapon3] = "progs/v_shot2.mdl";
	cl_modelnames[mi_weapon4] = "progs/v_nail.mdl";
	cl_modelnames[mi_weapon5] = "progs/v_nail2.mdl";
	cl_modelnames[mi_weapon6] = "progs/v_rock.mdl";
	cl_modelnames[mi_weapon7] = "progs/v_rock2.mdl";
	cl_modelnames[mi_weapon8] = "progs/v_light.mdl";

	cl_modelnames[mi_vaxe] = "progs/v_axe.mdl";
	cl_modelnames[mi_vbio] = "progs/v_bio.mdl";
	cl_modelnames[mi_vgrap] = "progs/v_grap.mdl";
	cl_modelnames[mi_vknife] = "progs/v_knife.mdl";
	cl_modelnames[mi_vknife2] = "progs/v_knife2.mdl";
	cl_modelnames[mi_vmedi] = "progs/v_medi.mdl";
	cl_modelnames[mi_vspan] = "progs/v_span.mdl";
	// monsters
	cl_modelnames[mi_monster1] = "progs/soldier.mdl";
	cl_modelnames[mi_m2] = "progs/dog.mdl";
	cl_modelnames[mi_m3] = "progs/demon.mdl";
	cl_modelnames[mi_m4] = "progs/ogre.mdl";
	cl_modelnames[mi_m5] = "progs/shambler.mdl";
	cl_modelnames[mi_m6] = "progs/knight.mdl";
	cl_modelnames[mi_m7] = "progs/zombie.mdl";
	cl_modelnames[mi_m8] = "progs/wizard.mdl";
	cl_modelnames[mi_m9] = "progs/enforcer.mdl";
	cl_modelnames[mi_m10] = "progs/fish.mdl";
	cl_modelnames[mi_m11] = "progs/hknight.mdl";
	cl_modelnames[mi_m12] = "progs/shalrath.mdl";
	cl_modelnames[mi_m13] = "progs/tarbaby";
	// hipnotic monsters
	cl_modelnames[mi_m14] = "progs/armabody.mdl";
	cl_modelnames[mi_m15] = "progs/armalegs.mdl";
	cl_modelnames[mi_m16] = "progs/grem.mdl";
	cl_modelnames[mi_m17] = "progs/scor.mdl";

	// Item sprites.
	// FIXME : 32-bit sprites not working properly.
	#if 0
	cl_modelnames[mi_2dshells]		= "sprites/s_shells.spr";
	cl_modelnames[mi_2dcells]		= "sprites/s_cells.spr";
	cl_modelnames[mi_2drockets]		= "sprites/s_rockets.spr";
	cl_modelnames[mi_2dnails]		= "sprites/s_nails.spr";
	cl_modelnames[mi_2dmega]		= "sprites/s_mega.spr";
	cl_modelnames[mi_2dpent]		= "sprites/s_invuln.spr";
	cl_modelnames[mi_2dquad]		= "sprites/s_quad.spr";
	cl_modelnames[mi_2dring]		= "sprites/s_invis.spr";
	cl_modelnames[mi_2dsuit]		= "sprites/s_suit.spr";
	cl_modelnames[mi_2darmor1]		= "sprites/s_armor1.spr";
	cl_modelnames[mi_2darmor2]		= "sprites/s_armor2.spr";
	cl_modelnames[mi_2darmor3]		= "sprites/s_armor3.spr";
	cl_modelnames[mi_2dbackpack]	= "sprites/s_backpack.spr";
	cl_modelnames[mi_2dhealth10]	= "sprites/s_health10.spr";
	cl_modelnames[mi_2dhealth25]	= "sprites/s_health25.spr";
	#endif

	for (i = 0; i < cl_num_modelindices; i++) {
		if (!cl_modelnames[i]) {
			Sys_Error("cl_modelnames[%d] not initialized", i);
		}
	}

	CL_ClearScene();
}

static qbool is_monster (int modelindex)
{
	int i;
	if (!cl_lerp_monsters.value)
		return false;
	for (i = 1; i < 17; i++)
		if (modelindex == cl_modelindices[mi_monster1 + i - 1])
			return true;
	return false;
}

void CL_ClearScene(void) {
	if (cl_visents.count > 0)
	{
		memset(cl_visents.list, 0, sizeof(cl_visents.list[0]) * cl_visents.count);
	}
	memset(cl_visents.typecount, 0, sizeof(cl_visents.typecount));
	cl_visents.count = 0;
	CSQC_Client_ClearViewModels();
}

void CL_AddEntityToList(visentlist_t* list, visentlist_entrytype_t vistype, entity_t* ent, modtype_t type, qbool shell)
{
	extern cvar_t gl_outline;
	entity_t saved;

	if (list->count == list->capacity) {
		int capacity;
		if (list->capacity > INT_MAX / 2 / sizeof(list->list[0])) {
			Host_Error("Visible entity list is too large");
		}
		capacity = list->capacity ? list->capacity * 2 : MAX_STANDARD_ENTITIES;
		// The input may itself be an entry in the allocation being moved.
		saved = *ent;
		list->list = Q_realloc(list->list, capacity * sizeof(list->list[0]));
		memset(list->list + list->capacity, 0, (capacity - list->capacity) * sizeof(list->list[0]));
		list->capacity = capacity;
		ent = &saved;
	}
	list->list[list->count].ent = *ent;

	ent = &list->list[list->count].ent;
	list->list[list->count].type = type;
	if (vistype == visent_alpha) {
		// Sort transparent entities based on closest point for stable back-to-front rendering.
		vec3_t distance;
		float scale = R_EntityScale(ent);
		int i;
		for (i = 0; i < 3; i++) {
			distance[i] = r_refdef.vieworg[i] - ent->origin[i];
			distance[i] -= bound(scale * ent->model->mins[i], distance[i], scale * ent->model->maxs[i]);
		}
		list->list[list->count].distance = DotProduct(distance, distance);
	} else {
		list->list[list->count].distance = VectorDistanceQuick(cl.simorg, ent->origin);
	}
	list->list[list->count].draw[vistype] = true;

	ent->outlineScale = 0.5f * (r_refdef2.outlineBase + DotProduct(ent->origin, r_refdef2.outline_vpn));
	ent->outlineScale = bound(ent->outlineScale, 0, 2);

	++list->typecount[vistype];
	if (shell) {
		list->list[list->count].draw[visent_shells] = true;
		++list->typecount[visent_shells];
	}
	// Check for outline on models.
	// We don't support outline for transparent models,
	// and we also check for ruleset, since we don't want outline on eyes.
	if (((gl_outline.integer & 1) && !RuleSets_DisallowModelOutline(ent->model))) {
		list->list[list->count].draw[visent_outlines] = true;
		++list->typecount[visent_outlines];
	}

	++list->count;
}

// Adds the entity whether or not an r_effect replaces its model.
static void CL_AddEntityModel(entity_t *ent)
{
	extern qbool R_CanDrawSimpleItem(entity_t* ent);
	visentlist_entrytype_t vistype;
	modtype_t type = ent->model->type;
	qbool shell = false;
	extern cvar_t gl_powerupshells;

	if ((ent->effects & (EF_BLUE | EF_RED | EF_GREEN)) && bound(0, gl_powerupshells.value, 1)) {
		if (R_CanDrawSimpleItem(ent)) {
			vistype = visent_alpha;
			type = mod_sprite;
		}
		else {
			vistype = visent_normal;
			shell = true;
		}
	}
	else if (ent->renderfx & RF_NORMALENT) {
		vistype = visent_normal;
	}
	else if (ent->model->type == mod_sprite || R_CanDrawSimpleItem(ent)) {
		vistype = visent_alpha;
		type = mod_sprite;
	}
	else if (ent->model->modhint == MOD_PLAYER || ent->model->modhint == MOD_EYES || ent->renderfx & RF_PLAYERMODEL) {
		vistype = visent_firstpass;
		ent->renderfx |= RF_NOSHADOW;
	}
	else if (ent->alpha > 0.0f && ent->alpha < 1.0f) {
		vistype = visent_alpha;
	}
	else {
		vistype = visent_normal;
	}

	CL_AddEntityToList(&cl_visents, vistype, ent, type, shell);
}

// An r_effect that replaces its model hides the model on every entity that
// CL_ScriptedEmitter allows it for. That includes explosion sprites, which
// run no emitter: the scripted explosion stands in for them.
void CL_AddEntity(entity_t *ent)
{
	if (CL_ScriptedEmitter(ent) && (ent->model->emitflags & PSCRIPT_EMIT_REPLACE)) {
		return;
	}
	CL_AddEntityModel(ent);
}

static void CL_AddMapEntity(int modelindex, const float *origin, const float *angles, int frame, int skinnum)
{
	entity_t ent;
	model_t *model;

	if (modelindex <= 1 || modelindex >= MAX_MODELS) {
		return;
	}
	model = cl.model_precache[modelindex];
	if (!model || model->type != mod_brush || model->name[0] != '*') {
		return;
	}
	memset(&ent, 0, sizeof(ent));
	ent.model = model;
	ent.colormap = vid.colormap;
	ent.skinnum = skinnum;
	ent.frame = frame;
	VectorCopy(origin, ent.origin);
	VectorCopy(angles, ent.angles);
	CL_AddEntity(&ent);
}

// The scene of a menu's view of the map has a list of its own: the HUD and the statistics
// use the player's after it.
static visentlist_t cl_map_visents;

static void CL_SwapMapScene(void)
{
	visentlist_t scene = cl_visents;

	cl_visents = cl_map_visents;
	cl_map_visents = scene;
}

// The map's doors, lifts and the like where they were when it was entered, which tells
// nothing about where they are now.
void CL_BeginMapScene(void)
{
	int i;

	CL_SwapMapScene();
	if (cl_visents.count > 0) {
		memset(cl_visents.list, 0, sizeof(cl_visents.list[0]) * cl_visents.count);
	}
	memset(cl_visents.typecount, 0, sizeof(cl_visents.typecount));
	cl_visents.count = 0;

	for (i = 1; i < CL_MAX_EDICTS; i++) {
		const rd_client_entity_t *rd = CL_RD_Baseline(i);
		const entity_state_t *s = &cl_entities[i].baseline;

		if (rd) {
			CL_AddMapEntity(rd->state.modelindex, rd->state.origin, rd->state.angles, rd->state.frame, rd->state.skinnum);
		}
		else {
			CL_AddMapEntity(s->modelindex, s->origin, s->angles, s->frame, s->skinnum);
		}
	}
}

void CL_EndMapScene(void)
{
	CL_SwapMapScene();
}

void CL_FreeScenes(void)
{
	Q_free(cl_visents.list);
	cl_visents.capacity = 0;
	Q_free(cl_map_visents.list);
	memset(&cl_map_visents, 0, sizeof(cl_map_visents));
}

// NUM_DLIGHTTYPES - this constant not used here, but help u find dynamic light related code if u change something
static dlighttype_t dl_colors[] = {lt_red, lt_blue, lt_redblue, lt_green, lt_redgreen, lt_bluegreen, lt_white};
static int dl_colors_cnt = sizeof(dl_colors) / sizeof(dl_colors[0]);

dlighttype_t dlightColor(float f, dlighttype_t def, qbool random) {

	if ((int) f >= 1 && (int) f <= dl_colors_cnt)
		return dl_colors[(int) f - 1];
	else if (((int) f == dl_colors_cnt + 1) && random)
		return dl_colors[rand() % dl_colors_cnt];
	else
		return def;
}

// if we have color in "r g b" format use it overwise use pre defined colors
customlight_t *dlightColorEx(float f, char *str, dlighttype_t def, qbool random, customlight_t *l) 
{
	// TODO : Ok to use this in software also?
	byte color[4];
	int i;

	i = StringToRGB_W(str, color);

	if (i > 1)
		l->type = lt_custom; // we got at least two params so treat this as custom color
	else
		l->type = dlightColor(f, def, random); // this may set lt_custom too

	if (l->type == lt_custom)
		for (i = 0; i < 3; i++)
			l->color[i] = min(128, color[i]); // i've seen color set in float form to 0.5 maximum and to 128 in byte form, so keep this tradition even i'm do not understand why they do so
	l->alpha = color[3];

	return l;
}

dlight_t *CL_AllocDlight(int key)
{
	unsigned int i;
	unsigned int j;
	dlight_t *dl;

	// first look for an exact key match
	if (key) {
		dl = cl_dlights;
		for (i = 0; i < MAX_DLIGHTS; i++, dl++) {
			if (dl->key == key) {
				memset (dl, 0, sizeof(*dl));
				dl->key = key;
				cl_dlight_active[i/32] |= (1u<<(i%32));
				return dl;
			}
		}
	}

	// then look for anything else
	for (i = 0; i < MAX_DLIGHTS/32; i++) {
		if (cl_dlight_active[i] != 0xffffffff) {
			for (j = 0; j < 32; j++) {
				if (!(cl_dlight_active[i] & (1u<<j)) && i*32+j < MAX_DLIGHTS) {
					dl = cl_dlights + i * 32 + j;
					memset(dl, 0, sizeof(*dl));
					dl->key = key;
					cl_dlight_active[i] |= 1u<<j;
					return dl;
				}
			}
		}
	}

	dl = &cl_dlights[0];
	memset (dl, 0, sizeof(*dl));
	dl->key = key;
	cl_dlight_active[0] |= 1;

	return dl;
}


void CL_NewDlight (int key, vec3_t origin, float radius, float time, dlighttype_t type, int bubble) {
	dlight_t *dl;

	dl = CL_AllocDlight (key);
	VectorCopy (origin, dl->origin);
	dl->radius = radius;
	dl->die = cl.time + time;
	dl->type = type;
	dl->bubble = bubble;		
}

void CL_NewDlightEx (int key, vec3_t origin, float radius, float time, customlight_t *l, int bubble) {
// same as CL_NewDlight {
	dlight_t *dl;

	dl = CL_AllocDlight (key);
	VectorCopy (origin, dl->origin);
	dl->radius = radius;
	dl->die = cl.time + time;
	dl->type = l->type; // <= only here difference
	dl->bubble = bubble;
// }

	// and GL addon for custom color
	if (dl->type == lt_custom)
		VectorCopy(l->color, dl->color);
}

void CL_DecayLights(void)
{
	unsigned int i;
	unsigned int j;
	dlight_t *dl;
	extern cvar_t r_lightdecayrate;
	float colorfadetime;

	if (cls.state < ca_active) {
		return;
	}

	colorfadetime = ISPAUSED ? 0 : cls.frametime;

	for (i = 0; i < MAX_DLIGHTS/32; i++) {
		if (cl_dlight_active[i]) {
			for (j = 0; j < 32; j++) {
				if ((cl_dlight_active[i]&(1u<<j)) && i*32+j < MAX_DLIGHTS) {
					dl = cl_dlights + i*32 + j;

					if (dl->die < cl.time) {
						cl_dlight_active[i] &= ~(1u << j);
						dl->radius = 0;
						continue;
					}

					dl->radius -= max(r_lightdecayrate.value, 1) * cls.frametime * dl->decay;

					if (dl->radius <= 0) {
						cl_dlight_active[i] &= ~(1u << j);
						dl->radius = 0;
						continue;
					}

					// Fades follow game time, not r_lightdecayrate. The color
					// stays within the byte range when a channel brightens.
					if (dl->colorfade) {
						int k;

						for (k = 0; k < 3; k++) {
							float c = dl->fadecolor[k] - colorfadetime * dl->channelfade[k];

							c = c > 0 ? min(c, 255) : 0;
							dl->fadecolor[k] = c;
							dl->color[k] = (byte)c;
						}
					}
				}
			}
		}
	}
}

qbool NewLerp_AbleModel(int idx)
{
	return !cls.demoplayback && cl_newlerp.value && 
			(idx == cl_modelindices[mi_rocket] || idx == cl_modelindices[mi_grenade] || idx == cl_modelindices[mi_spike]);
}

void CL_SetupPacketEntity (int number, entity_state_t *state, qbool changed) {
	centity_t *cent;
	int t;

	cent = &cl_entities[number];

	if (!cl.oldvalidsequence || cl.oldvalidsequence != cent->sequence ||
		state->modelindex != cent->current.modelindex ||
		!VectorL2Compare(state->origin, cent->current.origin, 200)
	) {
		cent->startlerp = cl.time;
		cent->deltalerp = -1;
		cent->frametime = -1;
		cent->oldsequence = 0;
		cent->trail_number = (cent->trail_number + 1) % 1000;
		for (t = 0; t < sizeof(cent->trails) / sizeof(cent->trails[0]); ++t) {
			cent->trails[t].lasttime = 0;
			VectorCopy(state->origin, cent->trails[t].stop);
		}
		PScript_DelinkTrailstate(&cent->pscript_trail);
		PScript_DelinkTrailstate(&cent->pscript_emit);
		PScript_DelinkTrailstate(&cent->pscript_msgtrail);
		cent->pscript_trailframe = 0;
	}
	else {
		cent->oldsequence = cent->sequence;
		
		if (state->frame != cent->current.frame) {
			cent->frametime = cl.time;
			cent->oldframe = cent->current.frame;
		}
		
		if (changed) {
			if (!VectorCompare(state->origin, cent->current.origin) || !VectorCompare(state->angles, cent->current.angles)) {
			    if (NewLerp_AbleModel(state->modelindex)) {
			    	float s  = (cls.mvdplayback ? nextdemotime - olddemotime : cl.time - cent->startlerp); // time delta
			    	float s2 = 1.0 / (s ? s : 1); // here no function which divide vector by X value, so we multiplay vector by 1/X
			    	vec3_t tmp, tmp2;
					VectorSubtract(state->origin, cent->current.origin, tmp); // origin delta, also move direction
					VectorScale(tmp, s2, tmp2); // we divide origin delta by time delta, that velocity in other words

					if (cent->deltalerp == -1) {
						VectorCopy(tmp2, cent->velocity); // we got first velocity for our enitity, just save it
					}
					else {
						VectorAdd(tmp2, cent->velocity, cent->velocity);
						VectorScale(cent->velocity, 0.5, cent->velocity); // (previous velocity + current) / 2, we got average velocity
					}

//					Com_Printf("v: %6.1f %6.1f %6.1f %f %f\n", VectorLength(tmp), VectorLength(tmp2), VectorLength(cent->velocity), s2, s);

					if (cent->deltalerp == -1) { // seems we get second update for enitity from server, just save some vectors
						VectorCopy(cent->current.origin, cent->old_origin);
						VectorCopy(cent->current.origin, cent->lerp_origin);
					}
					else {
						// its correction due to round/interploation, we have our own vision where object, and server vision,
						// use 90% of our vision and 10% of server, that make things smooth and somehow accurate
						VectorInterpolate(cent->lerp_origin, cl_newlerp.value, cent->current.origin, cent->old_origin);
					}
			    }
				else 
				{
					VectorCopy(cent->current.origin, cent->old_origin);
				}

				VectorCopy(cent->current.angles, cent->old_angles);
				if (cls.mvdplayback) {
					cent->deltalerp = nextdemotime - olddemotime;
					cent->startlerp = cls.demotime;
				} else {
					cent->deltalerp = cl.time - cent->startlerp;
					cent->startlerp = cl.time;
				}
			}
		}
	}
 
	cent->current = *state;
	cent->sequence = cl.validsequence;
}

//Can go from either a baseline or a previous packet_entity
void CL_ParseDelta (entity_state_t *from, entity_state_t *to, int bits) {
	int i;
#ifdef PROTOCOL_VERSION_FTE
	int morebits;
#endif

	// set everything to the state we are delta'ing from
	*to = *from;

	to->number = bits & 511;
	bits &= ~511;

	if (bits & U_MOREBITS) {	// read in the low order bits
		i = MSG_ReadByte ();
		bits |= i;
	}

#ifdef PROTOCOL_VERSION_FTE
	if (bits & U_FTE_EVENMORE && cls.fteprotocolextensions) {
		morebits = MSG_ReadByte ();
		if (morebits & U_FTE_YETMORE)
			morebits |= MSG_ReadByte()<<8;
	} else {
		morebits = 0;
	}
#ifdef FTE_PEXT_ENTITYDBL
	if (morebits & U_FTE_ENTITYDBL) {
		to->number += 512;
	}
#endif
#ifdef FTE_PEXT_ENTITYDBL2
	if (morebits & U_FTE_ENTITYDBL2) {
		to->number += 1024;
	}
#endif
#endif

	to->flags = bits;
	// Removals have no update fields. Older servers leave high entity-number
	// bits in the leading word, where they overlap the origin flags.
	if (bits & U_REMOVE) {
		return;
	}

	if (bits & U_MODEL) {
		to->modelindex = MSG_ReadByte();
#ifdef FTE_PEXT_MODELDBL
		if (morebits & U_FTE_MODELDBL) {
			to->modelindex += 256;
		}
	} else if (morebits & U_FTE_MODELDBL) {
		to->modelindex = MSG_ReadShort();
#endif
	}
	if ((unsigned)to->modelindex >= MAX_MODELS)
		Host_Error ("CL_ParseDelta: invalid modelindex %d", to->modelindex);

	if (bits & U_FRAME)
		to->frame = MSG_ReadByte ();

	if (bits & U_COLORMAP)
		to->colormap = MSG_ReadByte();

	if (bits & U_SKIN)
		to->skinnum = MSG_ReadByte();

	if (bits & U_EFFECTS)
		to->effects = MSG_ReadByte();

	if (bits & U_ORIGIN1) {
		if (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			to->origin[0] = MSG_ReadFloatCoord();
		}
		else {
			to->origin[0] = MSG_ReadCoord();
		}
	}

	if (bits & U_ANGLE1)
		to->angles[0] = MSG_ReadAngle();

	if (bits & U_ORIGIN2) {
		if (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			to->origin[1] = MSG_ReadFloatCoord();
		}
		else {
			to->origin[1] = MSG_ReadCoord();
		}
	}

	if (bits & U_ANGLE2)
		to->angles[1] = MSG_ReadAngle();

	if (bits & U_ORIGIN3) {
		if (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			to->origin[2] = MSG_ReadFloatCoord();
		}
		else {
			to->origin[2] = MSG_ReadCoord();
		}
	}

	if (bits & U_ANGLE3)
		to->angles[2] = MSG_ReadAngle();

	if (bits & U_SOLID) {
		// FIXME
	}

#ifdef PROTOCOL_VERSION_FTE
#ifdef FTE_PEXT_SCALE
	if ((morebits & U_FTE_SCALE) && (cls.fteprotocolextensions & FTE_PEXT_SCALE)) {
		to->scale = MSG_ReadByte();
	}
#endif

#ifdef FTE_PEXT_TRANS
	if (morebits & U_FTE_TRANS && cls.fteprotocolextensions & FTE_PEXT_TRANS) {
		to->trans = MSG_ReadByte();
	}
#endif

#ifdef FTE_PEXT_COLOURMOD
	if ((morebits & U_FTE_COLOURMOD) && (cls.fteprotocolextensions & FTE_PEXT_COLOURMOD))
	{
		to->colourmod[0] = MSG_ReadByte();
		to->colourmod[1] = MSG_ReadByte();
		to->colourmod[2] = MSG_ReadByte();
	}
#endif

#endif
}

void FlushEntityPacket (void) {
	int word;
	entity_state_t olde, newe;

	Com_DPrintf ("FlushEntityPacket\n");

	memset (&olde, 0, sizeof(olde));

	cl.delta_sequence = 0;
	cl.frames[cls.netchan.incoming_sequence & UPDATE_MASK].invalid = true;

	// read it all, but ignore it
	while (1) {
		word = (unsigned short) MSG_ReadShort ();
		if (msg_badread) {	// something didn't parse right...
			Host_Error ("msg_badread in packetentities");
			return;
		}

		if (!word)
			break;	// done

		CL_ParseDelta (&olde, &newe, word);
	}
}

// An svc_packetentities has just been parsed, deal with the rest of the data stream.
void CL_ParsePacketEntities (qbool delta) 
{
	int oldpacket, newpacket, oldindex, newindex, word, newnum, oldnum;
	packet_entities_t *oldp, *newp, dummy;
	qbool full;
	byte from;
	int maxentities = MAX_MVD_PACKET_ENTITIES; // allow as many as we can handle
	qbool copy = (cls.netchan.incoming_sequence == 0 && cls.mvdplayback);

	newpacket = cls.netchan.incoming_sequence & UPDATE_MASK;
	newp = &cl.frames[newpacket].packet_entities;
	cl.frames[newpacket].invalid = false;
	cl.frames[newpacket].in_qwd = false;

	if (delta) 
	{
		from = MSG_ReadByte ();

		oldpacket = cl.frames[newpacket].delta_sequence;
		if (cls.mvdplayback) {
			from = oldpacket = cls.netchan.incoming_sequence - 1;
		}

		if (cls.netchan.outgoing_sequence - cls.netchan.incoming_sequence >= UPDATE_BACKUP - 1) 
		{
			// There are no valid frames left, so drop it.
			FlushEntityPacket();
			cl.validsequence = 0;
			return;
		}

		if ((from & UPDATE_MASK) != (oldpacket & UPDATE_MASK)) 
		{
			Com_DPrintf ("WARNING: from mismatch (%d vs %d, %d vs %d)\n", (from & UPDATE_MASK), (oldpacket & UPDATE_MASK), from, oldpacket);
			FlushEntityPacket();
			cl.validsequence = 0;
			return;
		}

		if (cls.netchan.outgoing_sequence - oldpacket >= UPDATE_BACKUP - 1) 
		{
			// We can't use this, it is too old.
			FlushEntityPacket ();
			// Don't clear cl.validsequence, so that frames can still be rendered;
			// it is possible that a fresh packet will be received before
			// (outgoing_sequence - incoming_sequence) exceeds UPDATE_BACKUP - 1
			return;
		}

		oldp = &cl.frames[oldpacket & UPDATE_MASK].packet_entities;
		full = false;
	} 
	else 
	{
		// This is a full update that we can start delta compressing from now.
		oldp = &dummy;
		dummy.num_entities = 0;
		full = true;
	}

	cl.oldvalidsequence = cl.validsequence;
	cl.validsequence = cls.netchan.incoming_sequence;
	cl.delta_sequence = cl.validsequence;

	oldindex = 0;
	newindex = 0;
	newp->num_entities = 0;

	while (1) 
	{
		word = (unsigned short) MSG_ReadShort ();
		if (msg_badread)
		{
			// something didn't parse right...
			Host_Error ("msg_badread in packetentities");
			return;
		}

		if (!word) 
		{
			while (oldindex < oldp->num_entities) 
			{
				// Copy all the rest of the entities from the old packet
				
				if (newindex >= maxentities)
					Host_Error ("CL_ParsePacketEntities: newindex == MAX_PACKET_ENTITIES");

				newp->entities[newindex] = oldp->entities[oldindex];
				CL_SetupPacketEntity(newp->entities[newindex].number, &newp->entities[newindex], false);
				newindex++;
				oldindex++;
			}
			break;
		}

		newnum = word & 511;
	
		#ifdef PROTOCOL_VERSION_FTE
		if (word & U_MOREBITS && (cls.fteprotocolextensions & FTE_PEXT_ENTITYDBL))
		{
			// Fte extensions for huge entity counts
			int oldpos = msg_readcount;
			int excessive;
			excessive = MSG_ReadByte();
			
			if (excessive & U_FTE_EVENMORE) 
			{
				excessive = MSG_ReadByte();
				#ifdef FTE_PEXT_ENTITYDBL
				if (excessive & U_FTE_ENTITYDBL)
					newnum += 512;
				#endif // FTE_PEXT_ENTITYDBL
				
				#ifdef FTE_PEXT_ENTITYDBL2
				if (excessive & U_FTE_ENTITYDBL2)
					newnum += 1024;
				#endif // FTE_PEXT_ENTITYDBL2
			}

			msg_readcount = oldpos; // undo the read...
		}
		#endif // PROTOCOL_VERSION_FTE

		oldnum = oldindex >= oldp->num_entities ? 9999 : oldp->entities[oldindex].number;

		while (newnum > oldnum)
		{
			if (full) 
			{
				Com_Printf ("WARNING: oldcopy on full update");
				FlushEntityPacket ();
				cl.validsequence = 0;	// can't render a frame
				return;
			}

			// Copy one of the old entities over to the new packet unchanged
			if (newindex >= maxentities)
				Host_Error ("CL_ParsePacketEntities: newindex == MAX_PACKET_ENTITIES");

			newp->entities[newindex] = oldp->entities[oldindex];
			CL_SetupPacketEntity(oldnum, &newp->entities[newindex], word > 511);
			newindex++;
			oldindex++;
			oldnum = oldindex >= oldp->num_entities ? 9999 : oldp->entities[oldindex].number;
		}

		if (newnum < oldnum) 
		{
			// New from baseline

			if (word & U_REMOVE) 
			{
				#ifdef PROTOCOL_VERSION_FTE
				if (word & U_MOREBITS && (cls.fteprotocolextensions & FTE_PEXT_ENTITYDBL))
				{
					if (MSG_ReadByte() & U_FTE_EVENMORE)
						MSG_ReadByte();
				}
				#endif // PROTOCOL_VERSION_FTE

				if (full) 
				{
					Com_Printf ("WARNING: U_REMOVE on full update\n");
					FlushEntityPacket ();
					cl.validsequence = 0;	// can't render a frame
					return;
				}
				continue;
			}

			if (newindex >= maxentities)
				Host_Error ("CL_ParsePacketEntities: newindex == MAX_PACKET_ENTITIES");

			CL_ParseDelta (&cl_entities[newnum].baseline, &newp->entities[newindex], word);
			CL_SetupPacketEntity (newnum, &newp->entities[newindex], word > 511); 
			newindex++;
			continue;
		}

		if (newnum == oldnum) 
		{
			// Delta from previous
			if (full) 
			{
				cl.validsequence = 0;
				cl.delta_sequence = 0;
				Com_Printf ("WARNING: delta on full update");
			}
			
			if (word & U_REMOVE) 
			{
				#ifdef PROTOCOL_VERSION_FTE
				if (word & U_MOREBITS && (cls.fteprotocolextensions & FTE_PEXT_ENTITYDBL))
				{
					if (MSG_ReadByte() & U_FTE_EVENMORE)
						MSG_ReadByte();
				}
				#endif // PROTOCOL_VERSION_FTE
				oldindex++;
				continue;
			}

			CL_ParseDelta (&oldp->entities[oldindex], &newp->entities[newindex], word);
			CL_SetupPacketEntity (newnum, &newp->entities[newindex], word > 511);
			newindex++;
			oldindex++;
		}
	}

	newp->num_entities = newindex;
	if (cl.validsequence) {
		CSQC_Client_SnapshotAccepted(false);
	}
	if (copy) {
		// do this incase it's FTE demo...
		memcpy(&cl.frames[1], &cl.frames[0], sizeof(cl.frames[1]));
	}

	if (cls.state == ca_onserver) {
		// we can now render a frame
		CL_MakeActive();
	}
}

static qbool CL_SetAlphaByDistance(entity_t* ent)
{
	vec3_t diff;
	float distance;

	VectorSubtract(ent->origin, cl.simorg, diff);
	distance = VectorLength(diff);

	// If too close to player, just hide entirely
	if (distance < KTX_RACING_PLAYER_MIN_DISTANCE)
		return false;

	ent->alpha = min(distance, KTX_RACING_PLAYER_MAX_DISTANCE) / KTX_RACING_PLAYER_ALPHA_SCALE;
	ent->renderfx |= RF_NORMALENT;
	return true;
}

// Any modhint qualifies: CL_AddParticleTrail picks the effect, if there is one.
static qbool CL_EntityHasTrail(const model_t *model, int number)
{
	return (model->flags & ~EF_ROTATE) || model->modhint || ((model->traileffect != P_INVALID || CL_EntityTrailEffect(number) != P_INVALID) && PScript_DynamicActive());
}

// TODO: OMG SPLIT THIS UP!
void CL_LinkPacketEntities(void) 
{
	entity_t ent;
	centity_t *cent;
	packet_entities_t *pack;
	entity_state_t *state;
	model_t *model;
	double time;
	float autorotate, lerp;
	int i, pnum, flicker;
	customlight_t cst_lt = {0};
	extern qbool cl_nolerp_on_entity_flag;
	qbool emitter;

	pack = &cl.frames[cl.validsequence & UPDATE_MASK].packet_entities;

	autorotate = anglemod(100 * cl.time);

	memset(&ent, 0, sizeof(ent));

	for (pnum = 0; pnum < (CL_RD_Valid() ? cl.rd->slot_limit : pack->num_entities); pnum++)
	{
		entity_state_t projected;
		if (CL_RD_Valid()) {
			const rd_client_entity_t *entity = CL_RD_Entity(pnum, false);
			if (pnum <= MAX_CLIENTS || !entity) {
				continue;
			}
			CL_RD_ToLegacy(&entity->state, &projected);
			state = &projected;
		}
		else {
			state = &pack->entities[pnum];
		}

		// MASK_DELTA: the module's delta callback took ownership of this entity.
		if (CSQC_Client_DeltaEntityOwned(state->number)) {
			continue;
		}
		cent = &cl_entities[state->number];

		// Control powerup glow for bots.
		if (state->modelindex != cl_modelindices[mi_player] || r_powerupglow.value) 
		{
			flicker = r_lightflicker.value ? (rand() & 31) : 0;
			
			// Spawn light flashes, even ones coming from invisible objects.
			if ((state->effects & (EF_BLUE | EF_RED | EF_GREEN)) == (EF_BLUE | EF_RED | EF_GREEN)) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_white, 0);
			} 
			else if ((state->effects & (EF_BLUE | EF_RED)) == (EF_BLUE | EF_RED)) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_redblue, 0);
			} 
			else if ((state->effects & (EF_BLUE | EF_GREEN)) == (EF_BLUE | EF_GREEN)) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_bluegreen, 0);
			}
			else if ((state->effects & (EF_RED | EF_GREEN)) == (EF_RED | EF_GREEN)) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_redgreen, 0);
			} 
			else if (state->effects & EF_BLUE)
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_blue, 0);
			} 
			else if (state->effects & EF_RED) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_red, 0);
			}
			else if (state->effects & EF_GREEN) 
			{
				CL_NewDlight (state->number, state->origin, 200 + flicker, 0.1, lt_green, 0);
			}
			else if (state->effects & EF_BRIGHTLIGHT) 
			{
				vec3_t	tmp;
				VectorCopy (state->origin, tmp);
				tmp[2] += 16;
				CL_NewDlight (state->number, tmp, 400 + flicker, 0.1, lt_default, 0);
			}
			else if (state->effects & EF_DIMLIGHT)
			{
				qbool flagcolor = false;

				if (cl.teamfortress && (state->modelindex == cl_modelindices[mi_tf_flag] || 
										state->modelindex == cl_modelindices[mi_tf_stan] || 
										state->modelindex == cl_modelindices[mi_stag] || 
										state->modelindex == cl_modelindices[mi_basrkey] || 
										state->modelindex == cl_modelindices[mi_basbkey] || 
										state->modelindex == cl_modelindices[mi_w_s_key] ||
										state->modelindex == cl_modelindices[mi_w_g_key] ||
										state->modelindex == cl_modelindices[mi_b_g_key] ||
										state->modelindex == cl_modelindices[mi_b_s_key] ||
										state->modelindex == cl_modelindices[mi_ff_flag] ||
										state->modelindex == cl_modelindices[mi_harbflag] ||
										state->modelindex == cl_modelindices[mi_princess]))
					flagcolor = true;
				else if (state->modelindex == cl_modelindices[mi_flag])
					flagcolor = true;

				if (flagcolor)
				{
					dlightColorEx(r_flagcolor.value, r_flagcolor.string, lt_default, false, &cst_lt);
					CL_NewDlightEx(state->number, state->origin, 200 + flicker, 0.1, &cst_lt, 0);
				}
				else
				{
					CL_NewDlight(state->number, state->origin, 200 + flicker, 0.1, lt_default, 0);
				}
			}
		}

		if (!state->modelindex)		// If set to invisible, skip
			continue;

		ent.effects = state->effects; // Electro - added for shells

		if (state->modelindex == cl_modelindices[mi_player]) 
		{
			i = state->frame;

			if ((cl_deadbodyfilter.value == 3) & !cl.teamfortress)
			{ // will instantly filter dead bodies unless gamedir is fortress (because in TF you probably want to see dead bodies as they may be feigned spies)
					if (ISDEAD(i))
						continue;
			}
			if (cl_deadbodyfilter.value == 2)
			{
				if (ISDEAD(i))
					continue;
			}
			else if (cl_deadbodyfilter.value == 1) 
			{
				// These indices are the last animation of a death sequence in the player.mdl
				//49=axdeth9, 60=deatha11, 69=deathb9, 84=deathc15, 93=deathd9, 102=deathe9
				if (i == 49 || i == 60 || i == 69 || i == 84 || i == 93 || i == 102)
					continue;
			}
		}

		if (cl_gibfilter.value &&
			(state->modelindex == cl_modelindices[mi_h_player]
			|| state->modelindex == cl_modelindices[mi_gib1]
			|| state->modelindex == cl_modelindices[mi_gib2]
			|| state->modelindex == cl_modelindices[mi_gib3]))
			continue;

		if (!(model = cl.model_precache[state->modelindex]))
		{
			Host_Error ("CL_LinkPacketEntities: bad modelindex");
		}

		ent.model = model;

		if (state->modelindex == cl_modelindices[mi_rocket])
		{
			if (cl_rocket2grenade.value && cl_modelindices[mi_grenade] != -1)
				ent.model = cl.model_precache[cl_modelindices[mi_grenade]];
		}

		ent.skinnum = state->skinnum;

		if (ent.model->modhint == MOD_BACKPACK && cl_backpackfilter.value) 
		{
			continue;
		}

		ent.frame = state->frame;
		if (cent->frametime >= 0 && cent->frametime <= cl.time)
		{
			ent.oldframe = cent->oldframe;
			ent.framelerp = (cl.time - cent->frametime) * 10;
		} 
		else 
		{
			ent.oldframe = ent.frame;
			ent.framelerp = -1;
		}

		if (state->colormap >=1 && state->colormap <= MAX_CLIENTS
		&& (ent.model->modhint == MOD_PLAYER || (ent.renderfx & RF_PLAYERMODEL)))
		{
			ent.colormap = cl.players[state->colormap - 1].translations;
			ent.scoreboard = &cl.players[state->colormap - 1];
		}
		else
		{
			ent.colormap = vid.colormap;
			ent.scoreboard = NULL;
		}
	
		if (((cl_nolerp.value || cl_nolerp_on_entity_flag) && !cls.mvdplayback && !is_monster(state->modelindex))
			|| cent->deltalerp <= 0)
		{
			lerp = -1;
			VectorCopy(cent->current.origin, ent.origin);
		} 
		else 
		{
			time = cls.mvdplayback ? cls.demotime : cl.time;
			lerp = (time - cent->startlerp) / (cent->deltalerp);
			lerp = min(lerp, 1);

			if (NewLerp_AbleModel(cent->current.modelindex))
			{
				float d = time - cent->startlerp;

				if (d >= 2 * cent->deltalerp) // Seems enitity stopped move.
					VectorCopy(cent->lerp_origin, ent.origin);
				else // interpolate
					VectorMA(cent->old_origin, d, cent->velocity, ent.origin);
			}
			else
			{
				VectorInterpolate(cent->old_origin, lerp, cent->current.origin, ent.origin);
			}
		}
#if defined(FTE_PEXT_SCALE)
		// 1/16 units, 0 (unset) stays 0 which the renderer treats as unscaled.
		ent.scale = state->scale / 16.0f;
#endif
#if defined(FTE_PEXT_TRANS)
		// set trans, 0 and 255 are both opaque, represented by alpha 0.
		ent.alpha = state->trans == 255 ? 0.0f : (float)state->trans / 254.0f;
#endif
#if defined(FTE_PEXT_COLOURMOD)
		// colourmod 0 is unset, 32 (1.0) incurs no color change
		if ((state->colourmod[0] > 0 || state->colourmod[1] > 0 || state->colourmod[2] > 0) &&
			!(state->colourmod[0] == 32 && state->colourmod[1] == 32 && state->colourmod[2] == 32))
		{
			ent.r_modelcolor[0] = ((float) state->colourmod[0] * 8.0f) / 256.0f;
			ent.r_modelcolor[1] = ((float) state->colourmod[1] * 8.0f) / 256.0f;
			ent.r_modelcolor[2] = ((float) state->colourmod[2] * 8.0f) / 256.0f;
			ent.renderfx |= RF_FORCECOLOURMOD;
		}
		else
		{
			ent.renderfx &= ~RF_FORCECOLOURMOD;
		}
#endif

		if (ent.model->flags & EF_ROTATE)
		{
			ent.angles[0] = ent.angles[2] = 0;
			ent.angles[1] = autorotate;
			if (cl_model_bobbing.value)
				ent.origin[2] += sin(autorotate / 90 * M_PI) * 5 + 5;
		} 
		else 
		{
			if (lerp != -1) 
			{
				AngleInterpolate(cent->old_angles, lerp, cent->current.angles, ent.angles);
			}
			else 
			{
				VectorCopy(cent->current.angles, ent.angles);
			}
		}

		// A scripted emitter stands in for the QMB flames and bubbles below.
		emitter = CL_RunModelEmitter(&ent, &cent->pscript_emit, &cent->pscript_emitframe, &cent->pscript_emittype);

		if (qmb_initialized && !emitter)
		{
			if (state->modelindex == cl_modelindices[mi_explod1] || state->modelindex == cl_modelindices[mi_explod2]) 
			{
				extern cvar_t gl_part_inferno;

				if (gl_part_inferno.value) 
				{
					QMB_InfernoFlame (ent.origin);
					continue;
				}
			}

			if (state->modelindex == cl_modelindices[mi_bubble]) 
			{
				extern cvar_t gl_part_bubble;

				if (gl_part_bubble.value) {
					QMB_StaticBubble(&ent);
					continue;
				}
			}
		}

		// Add trails
		VectorCopy(ent.origin, cent->lerp_origin);
		if (CL_EntityHasTrail(model, state->number)) {
			CL_AddParticleTrail(&ent, cent, &cst_lt, state, true);
		}

		if ((!cls.mvdplayback || Cam_TrackNum() >= 0) && cl.racing && cl.race_pacemaker_ent == state->number && !CL_SetAlphaByDistance(&ent)) {
			continue;
		}

		ent.renderfx &= ~(RF_BACKPACK_FLAGS);
		if (cls.mvdplayback && model->modhint == MOD_BACKPACK) {
			if (cent->contents == IT_ROCKET_LAUNCHER) {
				ent.renderfx |= RF_ROCKETPACK;
			}
			else if (cent->contents == IT_LIGHTNING) {
				ent.renderfx |= RF_LGPACK;
			}
		}

		CL_AddEntity (&ent);
	}
}

// For a packet entity that something else draws, so the link skips it: keeps its lerp
// origin as the link would, and with trail runs the model's trail without lights.
void CL_UpdateUnlinkedEntity(entity_state_t *state, vec3_t origin, vec3_t angles, qbool trail)
{
	model_t *model = cl.model_precache[state->modelindex];
	centity_t *cent = &cl_entities[state->number];
	customlight_t cst_lt = { 0 };
	entity_t ent;

	VectorCopy(origin, cent->lerp_origin);
	if (!trail || !model || !CL_EntityHasTrail(model, state->number)) {
		return;
	}
	memset(&ent, 0, sizeof(ent));
	ent.model = model;
	VectorCopy(origin, ent.origin);
	VectorCopy(angles, ent.angles);
	ent.frame = state->frame;
	ent.skinnum = state->skinnum;
	CL_AddParticleTrail(&ent, cent, &cst_lt, state, false);
}



typedef struct 
{
	int		modelindex;
	vec3_t	origin;
	vec3_t	angles;
	int		num;	
} projectile_t;

projectile_t	cl_projectiles[MAX_PROJECTILES];
int				cl_num_projectiles;

projectile_t	cl_oldprojectiles[MAX_PROJECTILES];		
int				cl_num_oldprojectiles;					

void CL_ClearProjectiles (void) 
{
	if (cls.mvdplayback) 
	{
		static int parsecount = 0;

		if (parsecount == cl.parsecount)
			return;

		parsecount = cl.parsecount;
		memset(cl.int_projectiles, 0, sizeof(cl.int_projectiles));
		cl_num_oldprojectiles = cl_num_projectiles;
		memcpy(cl_oldprojectiles, cl_projectiles, sizeof(cl_projectiles));
	}

	cl_num_projectiles = 0;
}

// Nails are passed as efficient temporary entities
void CL_ParseProjectiles (qbool indexed) 
{
	int i, c, j, num;
	byte bits[6];
	projectile_t *pr;
	interpolate_t *int_projectile;	

	c = MSG_ReadByte ();
	for (i = 0; i < c; i++) 
	{
		num = indexed ? MSG_ReadByte() : 0;	

		for (j = 0 ; j < 6 ; j++)
			bits[j] = MSG_ReadByte ();

		if (cl_num_projectiles == MAX_PROJECTILES)
			continue;

		pr = &cl_projectiles[cl_num_projectiles];
		int_projectile = &cl.int_projectiles[cl_num_projectiles];	
		cl_num_projectiles++;

		pr->modelindex = cl_modelindices[mi_spike];
		pr->origin[0] = (( bits[0] + ((bits[1] & 15) << 8)) << 1) - 4096;
		pr->origin[1] = (((bits[1] >> 4) + (bits[2] << 4)) << 1) - 4096;
		pr->origin[2] = ((bits[3] + ((bits[4] & 15) << 8)) << 1) - 4096;
		pr->angles[0] = 360 * (bits[4] >> 4) / 16;
		pr->angles[1] = 360 * bits[5] / 256;

		if (!(pr->num = num))
			continue;

		for (j = 0; j < cl_num_oldprojectiles; j++) 
		{
			if (cl_oldprojectiles[j].num == num)
			{
				int_projectile->interpolate = true;
				int_projectile->oldindex = j;
				VectorCopy(pr->origin, int_projectile->origin);
				break;
			}
		}		
	}	
}

void CL_LinkProjectiles (void) 
{
	int i;
	projectile_t *pr;
	entity_t ent;

	memset(&ent, 0, sizeof(entity_t));
	ent.colormap = vid.colormap;

	for (i = 0, pr = cl_projectiles; i < cl_num_projectiles; i++, pr++)	
	{
		if (pr->modelindex < 1)
			continue;
		ent.model = cl.model_precache[pr->modelindex];
		VectorCopy(pr->origin, ent.origin);
		VectorCopy(pr->angles, ent.angles);
		// Nails have no state to run an emitter with, so one that replaces
		// their model would leave them invisible.
		CL_AddEntityModel(&ent);
	}
}

/* Return the interpolation base, or zero when this update breaks continuity. */
static int CL_SetupPlayerEntity(int num, player_state_t *state, int previous_sequence)
{
	centity_t *cent;

	cent = &cl_entities[num];

	if (!cl.oldparsecount || cl.oldparsecount != previous_sequence ||
		state->modelindex != cent->current.modelindex ||
		!VectorL2Compare(state->origin, cent->current.origin, 200)) 
	{
		previous_sequence = 0;
		cent->startlerp = cl.time;
		cent->deltalerp = -1;
		cent->frametime = -1;
	} 
	else 
	{
		
		if (state->frame != cent->current.frame) 
		{
			cent->frametime = cl.time;
			cent->oldframe = cent->current.frame;
			if (state->vw_index == cent->old_vw_index)
				cent->old_vw_frame = cent->oldframe;
			else
				cent->old_vw_frame = state->frame;	// no lerping if vwep model changed
		}

		if (!VectorCompare(state->origin, cent->current.origin) || !VectorCompare(state->viewangles, cent->current.angles)) {
			VectorCopy(cent->current.origin, cent->old_origin);
			VectorCopy(cent->current.angles, cent->old_angles);
			if (cls.mvdplayback) 
			{
				cent->deltalerp = nextdemotime - olddemotime;
				cent->startlerp = cls.demotime;
			} 
			else
			{
				cent->deltalerp = cl.time - cent->startlerp;
				cent->startlerp = cl.time;
			}
		}
	}

	VectorCopy(state->origin, cent->current.origin);
	VectorCopy(state->viewangles, cent->current.angles);
	cent->current.frame = state->frame;
	cent->sequence = state->messagenum;	
	cent->current.modelindex = state->modelindex;
	cent->old_vw_index = state->vw_index;
	return previous_sequence;
}

void SetupPlayerEntity(int num, player_state_t *state)
{
	CL_SetupPlayerEntity(num, state, cl_entities[num].sequence);
}

player_state_t oldplayerstates[MAX_CLIENTS];	

static int MVD_WeaponModelNumber (int cweapon)
{
	int i;

	for (i = 0; i < 8; i++)
	{
		if (cweapon == cl_modelindices[mi_weapon1 + i])
			return i + 1;
	}

	return 0;
}

void CL_ParsePlayerinfo (void) 
{
	extern cvar_t cl_fix_mvd;
	int	msec=0, flags, pm_code;
	centity_t *cent;
	player_info_t *info;
	player_state_t *state;

	player_state_t *prevstate, dummy;
	int num, i;

	extern void TP_ParsePlayerInfo(player_state_t *, player_state_t *, player_info_t *info);

	num = MSG_ReadByte ();
	if (num >= MAX_CLIENTS)
		Host_Error ("CL_ParsePlayerinfo: num >= MAX_CLIENTS");

	info = &cl.players[num];
	state = &cl.frames[cl.parsecountmod].playerstate[num];
	cent = &cl_entities[num + 1];

	if (cls.mvdplayback)
	{
		if (!cl.parsecount || cent->sequence > cl.parsecount || cl.parsecount - cent->sequence >= UPDATE_BACKUP - 1)
	 	{
			memset(&dummy, 0, sizeof(dummy));
			dummy.pm_type = PM_SPECTATOR; // so camera able to fly
			prevstate = &dummy;
		}
		else
		{
			prevstate = &cl.frames[cent->sequence & UPDATE_MASK].playerstate[num];
		}

		memcpy(state, prevstate, sizeof(player_state_t));

		if (cls.findtrack && info->name[0] && !info->spectator)
		{
			cl.autocam = CAM_TRACK;
			Cam_Lock(num);
			cl.ideal_track = num;
			cls.findtrack = false;
		}

		flags = MSG_ReadShort ();
		state->flags = MVD_TranslateFlags(flags);

		state->messagenum = cl.parsecount;

		state->frame = MSG_ReadByte ();

		state->state_time = cl.parsecounttime;
		state->command.msec = 0;

		for (i = 0; i < 3; i++) 
		{
			if (flags & (DF_ORIGIN << i)) {
				state->origin[i] = MSG_ReadCoord();
			}
		}

		for (i = 0; i < 3; i++) 
		{
			if (flags & (DF_ANGLES << i))
				state->command.angles[i] = MSG_ReadAngle16 ();
		}

		if (flags & DF_MODEL) {
			state->modelindex = MSG_ReadByte();
		}
		else if (cl_fix_mvd.integer && !state->modelindex && !cl.players[num].spectator && cl_modelindices[mi_player] != -1) {
			// old bug in mvd/qtv
			state->modelindex = cl_modelindices[mi_player];
		}

		if (flags & DF_SKINNUM) {
			state->skinnum = MSG_ReadByte();

			if (cls.fteprotocolextensions & FTE_PEXT_MODELDBL) {
				if ((state->skinnum & (1 << 7)) && (flags & DF_MODEL)) {
					state->skinnum &= ~(1 << 7);
					state->modelindex += 256;
				}
				else if ((unsigned)state->modelindex < MAX_MODELS
						&& cl.model_precache[state->modelindex] != NULL
						&& cl.model_precache[state->modelindex]->type == mod_brush
						&& state->modelindex + 256 == cl_modelindices[mi_player]) {
					// Temporary hack to detect demos where the modelindex needs to be +256, but not encoded in the skin field
					state->modelindex = cl_modelindices[mi_player];
				}
			}

		}

		if (flags & DF_EFFECTS)
			state->effects = MSG_ReadByte ();

		if (flags & DF_WEAPONFRAME)
			state->weaponframe = MSG_ReadByte ();

		if (cl.vwep_enabled && !(state->flags & PF_GIB) && state->modelindex == cl_modelindices[mi_player] /* no vweps for ring! */) {
			state->vw_index = MVD_WeaponModelNumber(info->stats[STAT_WEAPON]);
		}
		else {
			state->vw_index = 0;
		}
	} 
	else 
	{
#ifdef FTE_PEXT_TRANS
		flags = (unsigned short) MSG_ReadShort ();
		if (cls.fteprotocolextensions & PF_EXTRA_PFS_EXTENSIONS)
		{
			if (flags & PF_EXTRA_PFS)
				flags |= MSG_ReadByte() << 16;
		}
		else
		{
			// Without the extended layout there's no PF_EXTRA_PFS, move
			// PF_ONGROUND and PF_SOLID to their expected offsets.
			flags = (flags & 0x3fff) | (flags & 0xc000) << 8;
		}
		state->flags = flags;
#else
		state->flags = flags = MSG_ReadShort ();
#endif

		state->messagenum = cl.parsecount;
		if (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			state->origin[0] = MSG_ReadFloatCoord();
			state->origin[1] = MSG_ReadFloatCoord();
			state->origin[2] = MSG_ReadFloatCoord();
		}
		else {
			state->origin[0] = MSG_ReadCoord();
			state->origin[1] = MSG_ReadCoord();
			state->origin[2] = MSG_ReadCoord();
		}
		state->frame = MSG_ReadByte ();

		// the other player's last move was likely some time before the packet was sent out,
		// so accurately track the exact time it was valid at
		if (flags & PF_MSEC) 
		{
			msec = MSG_ReadByte ();
			state->state_time = cl.parsecounttime - msec * 0.001;
		} 
		else
		{
			state->state_time = cl.parsecounttime;
		}

		if (flags & PF_COMMAND) 
		{
			MSG_ReadDeltaUsercmd (&nullcmd, &state->command, cl.protoversion);
			CL_CalcPlayerFPS(info, state->command.msec);
		}
		else
		{
			if (num != cl.playernum)	
				info->fps = -1;
		}

		if (cl.z_ext & Z_EXT_VWEP && !(state->flags & PF_GIB))
			state->vw_index = state->command.impulse;
		else
			state->vw_index = 0;

		for (i = 0; i < 3; i++)
		{
			if (flags & (PF_VELOCITY1 << i) )
				state->velocity[i] = MSG_ReadShort();
			else
				state->velocity[i] = 0;
		}
		if (flags & PF_MODEL) {
			state->modelindex = MSG_ReadByte();
		}
		else {
			state->modelindex = cl_modelindices[mi_player];
		}

		if (flags & PF_SKINNUM) {
			state->skinnum = MSG_ReadByte();
			if (state->skinnum & (1<<7) && (flags & PF_MODEL)) {
				state->modelindex += 256;
				state->skinnum -= (1<<7);
			}
		}
		else {
			state->skinnum = 0;
		}

		if (flags & PF_EFFECTS)
			state->effects = MSG_ReadByte ();
		else
			state->effects = 0;

		if (flags & PF_WEAPONFRAME)
			state->weaponframe = MSG_ReadByte ();
		else
			state->weaponframe = 0;


#ifdef FTE_PEXT_SCALE
		// Only sent while the scale differs from 1, and the slot still holds
		// the state from UPDATE_BACKUP frames ago, so reset it first.
		state->scale = 0;
		if ((flags & PF_SCALE) && (cls.fteprotocolextensions & FTE_PEXT_SCALE))
			state->scale = MSG_ReadByte();
#endif
#ifdef FTE_PEXT_TRANS
		// Likewise only sent while translucent; 0 = not sent (opaque).
		state->alpha = 0;
		if (flags & PF_TRANS_Z && cls.fteprotocolextensions & FTE_PEXT_TRANS)
			state->alpha = MSG_ReadByte();
#endif

		if (cl.z_ext & Z_EXT_PM_TYPE)
		{
			pm_code = (flags >> PF_PMC_SHIFT) & PF_PMC_MASK;
			if (pm_code == PMC_NORMAL || pm_code == PMC_NORMAL_JUMP_HELD)
			{
				if (flags & PF_DEAD)
				{
					state->pm_type = PM_DEAD;
				}
				else
				{
					state->pm_type = PM_NORMAL;
					state->jump_held = (pm_code == PMC_NORMAL_JUMP_HELD);
				}
			}
			else
				if (pm_code == PMC_OLD_SPECTATOR)
					state->pm_type = PM_OLD_SPECTATOR;
				else
				{
					if (cl.z_ext & Z_EXT_PM_TYPE_NEW)
					{
						switch (pm_code)
						{
							case PMC_SPECTATOR:
								state->pm_type = PM_SPECTATOR;
								break;
							case PMC_FLY:
								state->pm_type = PM_FLY;
								break;
							case PMC_NONE:
								state->pm_type = PM_NONE;
								break;
							case PMC_LOCK:
								state->pm_type = PM_LOCK;
								break;
							default:
								// future extension?
								goto guess_pm_type;
						}
					}
					else
					{
						// future extension?
						goto guess_pm_type;
					}
				}
		}
		else
		{
guess_pm_type:
			if (cl.players[num].spectator)
				state->pm_type = PM_OLD_SPECTATOR;
			else if (flags & PF_DEAD)
				state->pm_type = PM_DEAD;
			else
				state->pm_type = PM_NORMAL;
		}

		if (cls.demorecording)
		{
			// Write out here - generally packets are copied, but flags for userdelta were changed
			//   in protocol 27 - we always write out in new format
			MSG_WriteByte(&cls.demomessage, num);
#if defined(FTE_PEXT_TRANS)
			if (cls.fteprotocolextensions & PF_EXTRA_PFS_EXTENSIONS)
			{
				if (flags & 0xff0000)
				{
					flags |= PF_EXTRA_PFS;
				}
				MSG_WriteShort (&cls.demomessage, flags & 0xffff);
				if (flags & PF_EXTRA_PFS)
				{
					MSG_WriteByte(&cls.demomessage, (flags & 0xff0000) >> 16);
				}
			}
			else
			{
				// Without the extended layout there's no PF_EXTRA_PFS, move
				// PF_ONGROUND and PF_SOLID to their expected offsets.
				MSG_WriteShort (&cls.demomessage, (flags & 0x3fff) | ((flags & 0xc00000) >> 8));
			}
#else
			MSG_WriteShort(&cls.demomessage, flags);
#endif

			if (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
				MSG_WriteLongCoord(&cls.demomessage, state->origin[0]);
				MSG_WriteLongCoord(&cls.demomessage, state->origin[1]);
				MSG_WriteLongCoord(&cls.demomessage, state->origin[2]);
			}
			else {
				MSG_WriteCoord(&cls.demomessage, state->origin[0]);
				MSG_WriteCoord(&cls.demomessage, state->origin[1]);
				MSG_WriteCoord(&cls.demomessage, state->origin[2]);
			}
			MSG_WriteByte(&cls.demomessage, state->frame);
			if (flags & PF_MSEC)
				MSG_WriteByte(&cls.demomessage, msec);
			if (flags & PF_COMMAND)
				MSG_WriteDeltaUsercmd(&cls.demomessage, &nullcmd, &state->command, 0);
			for (i = 0; i < 3; i++)
				if (flags & (PF_VELOCITY1 << i) )
					MSG_WriteShort(&cls.demomessage, state->velocity[i]);
			if (flags & PF_MODEL)
				MSG_WriteByte(&cls.demomessage, state->modelindex);
			if (flags & PF_SKINNUM)
				MSG_WriteByte(&cls.demomessage, state->skinnum);
			if (flags & PF_EFFECTS)
				MSG_WriteByte(&cls.demomessage, state->effects);
			if (flags & PF_WEAPONFRAME)
				MSG_WriteByte(&cls.demomessage, state->weaponframe);
#ifdef FTE_PEXT_SCALE
			if ((flags & PF_SCALE) && (cls.fteprotocolextensions & FTE_PEXT_SCALE))
				MSG_WriteByte(&cls.demomessage, state->scale);
#endif
#ifdef FTE_PEXT_TRANS
			if (flags & PF_TRANS_Z && cls.fteprotocolextensions & FTE_PEXT_TRANS)
				MSG_WriteByte(&cls.demomessage, state->alpha);		
#endif
		}
	}

	if ((unsigned)state->modelindex >= MAX_MODELS)
		Host_Error ("CL_ParsePlayerinfo: invalid modelindex %d", state->modelindex);

	if (cl.z_ext & Z_EXT_PF_ONGROUND)
		state->onground = (flags & PF_ONGROUND) != 0;
	else
		state->onground = false;

	if (!(cl.z_ext & Z_EXT_PF_SOLID))
	{	// the PF_SOLID bit is unsupported, use our best guess
		if (cl.players[num].spectator || (state->flags & PF_DEAD))
			state->flags &= ~PF_SOLID;
		else
			state->flags |= PF_SOLID;
	}

	VectorCopy (state->command.angles, state->viewangles);
	
	TP_ParsePlayerInfo(&oldplayerstates[num], state, info);
	oldplayerstates[num] = *state;
	
	SetupPlayerEntity(num + 1, state);
}

void CL_RD_PublishFrame(void)
{
	int number;
	frame_t *frame = &cl.frames[cl.parsecountmod];
	if (!CL_RD_Valid()) {
		return;
	}
	cl.oldvalidsequence = cl.validsequence;
	cl.validsequence = cls.netchan.incoming_sequence;
	cl.delta_sequence = cl.validsequence;
	cl.frames[cl.validsequence & UPDATE_MASK].invalid = false;
	frame->invalid = false;
	cl.servertime = CL_RD_Time(false);
	cl.servertime_works = true;
	CSQC_Client_SnapshotAccepted(true);
	if (cls.mvdplayback && (!cl.rd->player_lerp_valid
		|| cl.rd->player_lerp_frame != cl.parsecount
		|| cl.rd->player_lerp_time != cl.servertime)) {
		/* Repeated chunks use the preceding frame, including its loss/reset status. */
		for (number = 1; number <= MAX_CLIENTS; ++number) {
			cl.rd->player_lerp_sequence[number - 1] = cl_entities[number].sequence;
		}
		cl.rd->player_lerp_frame = cl.parsecount;
		cl.rd->player_lerp_time = cl.servertime;
		cl.rd->player_lerp_valid = true;
	}
	for (number = 1; number < cl.rd->slot_limit; ++number) {
		const rd_client_entity_t *entity = CL_RD_Entity(number, false);
		const rd_client_entity_t *previous = CL_RD_Entity(number, true);
		if (number <= MAX_CLIENTS) {
			player_state_t *player = &frame->playerstate[number - 1];
			if (!entity) {
				player->messagenum = -1;
				continue;
			}
			CL_RD_ToPlayer(entity, player);
			TP_ParsePlayerInfo(&oldplayerstates[number - 1], player, &cl.players[number - 1]);
			oldplayerstates[number - 1] = *player;
			if (!previous) {
				cl_entities[number].sequence = 0;
				cl.rd->player_lerp_sequence[number - 1] = 0;
			}
			if (cls.mvdplayback) {
				cl.rd->player_lerp_sequence[number - 1] = CL_SetupPlayerEntity(number, player,
					cl.rd->player_lerp_sequence[number - 1]);
			}
			else {
				SetupPlayerEntity(number, player);
			}
		}
		else if (entity) {
			entity_state_t state;
			CL_RD_ToLegacy(&entity->state, &state);
			if (!previous) {
				cl_entities[number].sequence = 0;
			}
			CL_SetupPacketEntity(number, &state, !previous || memcmp(&entity->state, &previous->state, sizeof(entity->state)) != 0);
		}
	}
	if (cls.state == ca_onserver) {
		CL_MakeActive();
	}
}

// Called when the CTF flags are set
void CL_AddFlagModels (entity_t *ent, int team) 
{
	int i;
	float f, scale;
	vec3_t v_forward, v_right;
	entity_t newent;

	if (cl_modelindices[mi_flag] == -1)
		return;

	f = 14;
	if (ent->frame >= 29 && ent->frame <= 40) {
		if (ent->frame >= 29 && ent->frame <= 34) { //axpain
			if      (ent->frame == 29) f = f + 2; 
			else if (ent->frame == 30) f = f + 8;
			else if (ent->frame == 31) f = f + 12;
			else if (ent->frame == 32) f = f + 11;
			else if (ent->frame == 33) f = f + 10;
			else if (ent->frame == 34) f = f + 4;
		} else if (ent->frame >= 35 && ent->frame <= 40) { // pain
			if      (ent->frame == 35) f = f + 2; 
			else if (ent->frame == 36) f = f + 10;
			else if (ent->frame == 37) f = f + 10;
			else if (ent->frame == 38) f = f + 8;
			else if (ent->frame == 39) f = f + 4;
			else if (ent->frame == 40) f = f + 2;
		}
	} else if (ent->frame >= 103 && ent->frame <= 118) {
		if      (ent->frame >= 103 && ent->frame <= 104) f = f + 6;  //nailattack
		else if (ent->frame >= 105 && ent->frame <= 106) f = f + 6;  //light 
		else if (ent->frame >= 107 && ent->frame <= 112) f = f + 7;  //rocketattack
		else if (ent->frame >= 112 && ent->frame <= 118) f = f + 7;  //shotattack
	}

	memset (&newent, 0, sizeof(entity_t));
	newent.model = cl.model_precache[cl_modelindices[mi_flag]];
	newent.skinnum = team;
	newent.colormap = vid.colormap;
	newent.scale = ent->scale;

	// keep the flag on the back of a scaled player
	scale = R_EntityScale(ent);
	AngleVectors (ent->angles, v_forward, v_right, NULL);
	v_forward[2] = -v_forward[2]; // reverse z component
	for (i = 0; i < 3; i++)
		newent.origin[i] = ent->origin[i] - scale * f * v_forward[i] + scale * 22 * v_right[i];
	newent.origin[2] -= 16 * scale;

	VectorCopy (ent->angles, newent.angles);
	newent.angles[2] -= 45;

	CL_AddEntity (&newent);
}

/*
================
CL_AddVWepModel
================
*/
static qbool CL_AddVWepModel (entity_t *ent, int vw_index, int old_vw_frame)
{
	entity_t	newent;

	if ((unsigned)vw_index >= MAX_VWEP_MODELS)
		return false;

	if (cl.vw_model_name[vw_index][0] == '-')
		return true;	// empty vwep model

	if (!cl.vw_model_precache[vw_index])
		return false;	// vwep model not present - draw default player.mdl

	// build the weapon entity
	memset (&newent, 0, sizeof(entity_t));
	VectorCopy (ent->origin, newent.origin);
	VectorCopy (ent->angles, newent.angles);
	newent.model = cl.vw_model_precache[vw_index];
	newent.frame = ent->frame;
	newent.oldframe = old_vw_frame;
	newent.framelerp = ent->framelerp;
	newent.skinnum = 0;
	newent.colormap = vid.colormap;
	newent.renderfx |= RF_PLAYERMODEL;	// not really, but use same lighting rules
	newent.renderfx |= RF_VWEPMODEL;
	if(ent->renderfx & RF_BEHINDWALL)
		newent.renderfx |= RF_BEHINDWALL;
	newent.effects = ent->effects; // Electro - added for shells
	newent.scoreboard = ent->scoreboard; // for team color in gl_outline
	newent.scale = ent->scale; // shares the player transform

	if ((!cls.mvdplayback || Cam_TrackNum() >= 0) && cl.racing && !CL_SetAlphaByDistance(&newent)) {
		return false;
	}

	CL_AddEntity (&newent);
	return true;
}

static double CL_PlayerTime (void)
{
	double current_time = (cls.demoplayback && !cls.mvdplayback) ? cls.demotime : cls.realtime;
	double playertime = current_time - cls.latency + 0.02;

	return min(playertime, current_time);
}

void CL_StorePausePredictionLocations(void)
{
	int i;
	frame_t* frame = &cl.frames[cl.parsecount & UPDATE_MASK];
	double playertime = CL_PlayerTime();

	for (i = 0; i < MAX_CLIENTS; ++i) {
		predicted_players[i].paused_sec = playertime - frame->playerstate[i].state_time;
	}
}

// CL_PredictUsercmd recursively halves moves over 50 ms. Run the lost
// remainder separately to preserve the original substeps under friction.
static void CL_PredictExactMsec(player_state_t *state, player_state_t *moved, int msec)
{
	usercmd_t cmd = state->command;
	int parts = 1;

	*moved = *state;
	cmd.msec = msec;
	CL_PredictUsercmd(state, moved, &cmd);
	while (msec / parts > 50) {
		parts *= 2;
	}
	cmd.msec = msec % parts;
	if (cmd.msec) {
		player_state_t from = *moved;

		CL_PredictUsercmd(&from, moved, &cmd);
	}
}

// Glide to each received target over one server update. Account for the age of
// the player's command, MVDSV's expected antilag time, and the glide's own delay.
#define CL_PREDICT_INTERP_MAX_AGE 0.03f
#define CL_PREDICT_INTERP_MAX_GAP 8 // updates; after a longer gap the glide starts over

static double interp_packet_time = 1.0 / 77.0; // seconds between server updates, measured

static int interp_last_messagenum;
static double interp_last_time;
static qbool interp_low_ping;

static void CL_InterpMeasurePacket(int messagenum)
{
	int n = messagenum - interp_last_messagenum;

	if (n == 0) {
		return;
	}
	if (n > 0 && n <= 4 && cl.time > interp_last_time && cl.time - interp_last_time < 0.2) {
		interp_packet_time += 0.01 * ((cl.time - interp_last_time) / n - interp_packet_time);
		interp_packet_time = bound(1.0 / 250, interp_packet_time, 1.0 / 20);
	}
	interp_last_messagenum = messagenum;
	interp_last_time = cl.time;
}

// Lead in seconds, including the age of the command in this update.
static float CL_InterpLead(const player_state_t *state)
{
	float age = cl.parsecounttime - state->state_time;
	float lead;
	int ping = cl.players[cl.playernum].ping;

	// The scoreboard ping is the server's measurement, averaged. Leave some slack around
	// the server's 20 ms limit so a ping near it does not flip the lead back and forth.
	if (ping < 18) {
		interp_low_ping = true;
	}
	else if (ping > 22) {
		interp_low_ping = false;
	}
	lead = (interp_low_ping ? interp_packet_time : 0.02f) + 0.5f * interp_packet_time;
	return lead + bound(0, age, CL_PREDICT_INTERP_MAX_AGE);
}

// Moves the box from pos by move the way player movement does: whatever it runs into,
// the rest of the move slides along that surface instead of being lost.
// If first_hit is given, it gets the first trace.
static void CL_InterpSlide(vec3_t pos, const vec3_t move, trace_t *first_hit)
{
	vec3_t end, left;
	trace_t tr;
	int i;

	VectorCopy(move, left);
	for (i = 0; i < 3; i++) {
		VectorAdd(pos, left, end);
		tr = PM_PlayerTrace(pos, end);
		if (i == 0 && first_hit) {
			*first_hit = tr;
		}
		if (tr.startsolid) {
			return;
		}
		VectorCopy(tr.endpos, pos);
		if (tr.fraction == 1) {
			return;
		}
		VectorScale(left, 1 - tr.fraction, left);
		VectorMA(left, -DotProduct(left, tr.plane.normal), tr.plane.normal, left);
		if (DotProduct(left, move) <= 0) {
			return;
		}
	}
}

static float CL_InterpFlatDistance2(const vec3_t a, const vec3_t b)
{
	return (b[0] - a[0]) * (b[0] - a[0]) + (b[1] - a[1]) * (b[1] - a[1]);
}

// True if the player, braking toward the riser as hard as since the last update,
// stops before reaching it: then he turns at the foot of the step, not on top of it.
static qbool CL_InterpStopsBeforeStep(const struct predicted_player *p, const player_state_t *state,
	const trace_t *riser, float t)
{
	int gap = state->messagenum - p->interp_messagenum;
	float speed, previous_speed, deceleration;

	if (!p->interp_valid || gap <= 0 || gap > 4 || p->interp_velocity[2] != 0 ||
		riser->fraction >= 1 || riser->startsolid || riser->e.entnum != 0 ||
		fabs(riser->plane.normal[2]) >= 0.1f) {
		return false;
	}
	// only the speed into the riser: turning along the wall takes that away
	// without much change in his overall speed
	speed = -DotProduct(state->velocity, riser->plane.normal);
	previous_speed = -DotProduct(p->interp_velocity, riser->plane.normal);
	deceleration = (previous_speed - speed) / (gap * interp_packet_time);
	if (speed <= 0 || deceleration <= 0) {
		return false;
	}
	// stopping distance v^2 / 2a against the distance to the riser, plus one coordinate step
	return speed * speed < 2 * deceleration * (speed * t * riser->fraction + 0.125f);
}

// Once the target is on a step, require two braking updates before lowering it.
static qbool CL_InterpStepAllowed(struct predicted_player *p, const player_state_t *state,
	const trace_t *riser, float t)
{
	if (!p->interp_valid || !VectorCompare(state->velocity, p->interp_velocity)) {
		p->interp_stops = CL_InterpStopsBeforeStep(p, state, riser, t) ? p->interp_stops + 1 : 0;
	}
	return p->interp_stops < (p->interp_stepped ? 2 : 1);
}

// Returns true when an upward step was considered and its braking history should be kept.
static qbool CL_InterpVelocityTarget(struct predicted_player *p, player_state_t *state, float t,
	vec3_t target)
{
	vec3_t move, up, end;
	trace_t tr, riser;

	if (VectorCompare(state->velocity, vec3_origin)) {
		return false;
	}
	VectorScale(state->velocity, t, move);
	CL_InterpSlide(target, move, &riser);
	if (state->velocity[2] != 0) {
		return false;
	}
	if (CL_InterpFlatDistance2(state->origin, target) > 0.99f * DotProduct(move, move)) {
		return false;
	}

	// Compare the slide with the same move started one stair height higher.
	VectorCopy(state->origin, end);
	end[2] += 18;
	tr = PM_PlayerTrace(state->origin, end);
	if (tr.startsolid) {
		return false;
	}
	VectorCopy(tr.endpos, up);
	CL_InterpSlide(up, move, NULL);
	VectorCopy(up, end);
	end[2] = state->origin[2];
	tr = PM_PlayerTrace(up, end);
	if (tr.startsolid || tr.fraction >= 1 || tr.plane.normal[2] < 0.7f ||
		CL_InterpFlatDistance2(state->origin, tr.endpos) <= CL_InterpFlatDistance2(state->origin, target)) {
		return false;
	}
	if (tr.endpos[2] > state->origin[2]) {
		if (CL_InterpStepAllowed(p, state, &riser, t)) {
			VectorCopy(tr.endpos, target);
		}
		return true;
	}
	VectorCopy(tr.endpos, target);
	return false;
}

// Limit how far a possibly stale command can move the velocity-based target.
#define CL_PREDICT_INTERP_COMMAND_REACH 8

// Use our box from the same packet for both predictions. Otherwise the velocity
// target can pass through us and the next update pulls the player back.
static qbool CL_InterpAddOwnBox(const player_state_t *state)
{
	const player_state_t *self = &cl.frames[state->messagenum & UPDATE_MASK].playerstate[cl.playernum];
	physent_t *pent = pmove.physents + pmove.numphysent;
	extern vec3_t player_mins, player_maxs;

	if (!cl_solid_players.value || cl.spectator || pmove.numphysent == MAX_PHYSENTS ||
		self->messagenum != state->messagenum || !(self->flags & PF_SOLID)) {
		return false;
	}
	memset(pent, 0, sizeof(*pent));
	VectorCopy(self->origin, pent->origin);
	VectorCopy(player_mins, pent->mins);
	VectorCopy(player_maxs, pent->maxs);
	pmove.numphysent++;
	return true;
}

static void CL_InterpTarget(struct predicted_player *p, player_state_t *state, vec3_t target)
{
	float t = CL_InterpLead(state);
	vec3_t candidate;
	int physents = pmove.numphysent;
	player_state_t moved;
	trace_t tr;

	VectorCopy(state->origin, target);
	if (state->pm_type != PM_NORMAL || PM_PlayerTrace(state->origin, state->origin).startsolid) {
		p->interp_stops = 0;
		return;
	}

	// Discard the packet's local box if it contains the remote player's start.
	if (CL_InterpAddOwnBox(state) && PM_PlayerTrace(state->origin, state->origin).startsolid) {
		pmove.numphysent = physents;
	}
	if (!CL_InterpVelocityTarget(p, state, t, target)) {
		p->interp_stops = 0;
	}

	CL_PredictExactMsec(state, &moved, (int)(t * 1000 + 0.5f));
	// Apply half the command correction if the player hull can reach it.
	if (!VectorCompare(target, moved.origin) && VectorDistance(moved.origin, target) < CL_PREDICT_INTERP_COMMAND_REACH) {
		VectorInterpolate(target, 0.5f, moved.origin, candidate);
		tr = PM_PlayerTrace(state->origin, candidate);
		if (tr.fraction == 1) {
			VectorCopy(candidate, target);
		}
	}
}

static void CL_InterpRemotePlayer(int playernum, player_state_t *state, vec3_t origin)
{
	struct predicted_player *p = &predicted_players[playernum];
	vec3_t target;
	float f;

	if (!p->interp_valid || state->messagenum != p->interp_messagenum) {
		int gap = state->messagenum - p->interp_messagenum;
		int numphysent = pmove.numphysent;

		CL_InterpMeasurePacket(state->messagenum);
		CL_SetSolidPlayersEx(playernum, false);
		CL_InterpTarget(p, state, target);
		pmove.numphysent = numphysent;
		p->interp_stepped = state->velocity[2] == 0 && target[2] > state->origin[2] + 1;
		VectorCopy(state->velocity, p->interp_velocity);
		p->interp_len = gap * interp_packet_time;
		// a respawn jumps however close it is to the corpse
		if (!p->interp_valid || gap < 0 || gap > CL_PREDICT_INTERP_MAX_GAP ||
			(p->interp_dead && state->pm_type != PM_DEAD) ||
			VectorDistance(target, p->drawn_origin) > CL_PREDICT_INTERP_SNAP_DISTANCE) {
			VectorCopy(target, p->drawn_origin);
			p->interp_len = 0;
		}
		VectorCopy(p->drawn_origin, p->interp_from);
		VectorCopy(target, p->interp_to);
		// the update arrived during the frame that just ended, so the glide starts there;
		// starting it now would hold the model still for one frame on every update
		p->interp_start = cl.time - cls.frametime;
		p->interp_valid = true;
		p->interp_messagenum = state->messagenum;
		p->interp_dead = state->pm_type == PM_DEAD;
	}

	f = p->interp_len > 0 ? (cl.time - p->interp_start) / p->interp_len : 1;
	f = bound(0, f, 1);
	VectorInterpolate(p->interp_from, f, p->interp_to, origin);
}

// A remote player's drawn origin: the glide, the prediction or the received origin.
// Calling it again in the same frame gives the same origin.
static void CL_PlayerOrigin(int j, player_state_t *state, double playertime, vec3_t origin)
{
	player_state_t exact;
	int msec, oldphysent;

	if (cl_predict_interp.integer && cl_predict_players.value && !cls.mvdplayback && !cl.paused) {
		CL_InterpRemotePlayer(j, state, origin);
		msec = 0;
	}
	else {
		predicted_players[j].interp_valid = false;
		// only predict half the move to minimize overruns
		msec = (cl_predict_half.value ? 500 : 1000) * (cl.paused ? predicted_players[j].paused_sec : (playertime - state->state_time));
		if (msec <= 0 || !cl_predict_players.value || cls.mvdplayback) {
			VectorCopy(state->origin, origin);
			msec = 0;
		}
		else {
			msec = min(msec, 255);
			state->command.msec = msec;
			oldphysent = pmove.numphysent;
			CL_SetSolidPlayers(j);
			CL_PredictUsercmd(state, &exact, &state->command);
			pmove.numphysent = oldphysent;
			VectorCopy(exact.origin, origin);
		}
	}
	VectorCopy(origin, predicted_players[j].drawn_origin);
	predicted_players[j].msec = msec;
}

qbool CL_PlayerDrawOrigin(int pnum, vec3_t origin)
{
	player_state_t *state;

	if (pnum < 0 || pnum >= MAX_CLIENTS) {
		return false;
	}
	state = &cl.frames[cl.parsecount & UPDATE_MASK].playerstate[pnum];
	if (state->messagenum != cl.parsecount) {
		return false;
	}
	if (pnum == cl.playernum) {
		VectorCopy(cl.simorg, origin);
	}
	else {
		CL_PlayerOrigin(pnum, state, CL_PlayerTime(), origin);
	}
	return true;
}

// Create visible entities in the correct position for all current players
static void CL_LinkPlayers(void)
{
	int j, i, flicker;
	float *org, distance;
	vec3_t tmp, end, diff;
	double playertime = CL_PlayerTime();
	player_info_t *info;
	player_state_t *state;
	entity_t ent;
	centity_t *cent;
	frame_t *frame;
	trace_t trace;
	customlight_t cst_lt = {0};
	extern cvar_t cl_debug_antilag_ghost, cl_debug_antilag_view;
	extern cvar_t gl_spec_xray, gl_spec_xray_distance;

	frame = &cl.frames[cl.parsecount & UPDATE_MASK];
	memset (&ent, 0, sizeof(entity_t));

	for (j = 0; j < MAX_CLIENTS; j++, info++, state++) 
	{
		info = &cl.players[j];
		state = &frame->playerstate[j];
		cent = &cl_entities[j + 1];

		predicted_players[j].drawn = false;

		if (state->messagenum != cl.parsecount) {
			// not present this frame; when he returns, the glide starts from where he is
			predicted_players[j].interp_valid = false;
			continue;
		}

		// MASK_DELTA: the module's delta callback took ownership of this player.
		if (CSQC_Client_DeltaPlayerOwned(j)) {
			continue;
		}

		// spawn light flashes, even ones coming from invisible objects
		if (r_powerupglow.value && !(r_powerupglow.value == 2 && j == cl.viewplayernum)) 
		{
			org = (j == cl.playernum) ? cl.simorg : state->origin;
			flicker = r_lightflicker.value ? (rand() & 31) : 0;

			if ((state->effects & (EF_BLUE | EF_RED | EF_GREEN)) == (EF_BLUE | EF_RED | EF_GREEN)) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_white, 0);
			} 
			else if ((state->effects & (EF_BLUE | EF_RED)) == (EF_BLUE | EF_RED)) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_redblue, 0);
			}
			else if ((state->effects & (EF_BLUE | EF_GREEN)) == (EF_BLUE | EF_GREEN)) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_bluegreen, 0);
			} 
			else if ((state->effects & (EF_RED | EF_GREEN)) == (EF_RED | EF_GREEN)) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_redgreen, 0);
			} 
			else if (state->effects & EF_BLUE) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_blue, 0);
			}
			else if (state->effects & EF_RED) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_red, 0);
			}
			else if (state->effects & EF_GREEN) 
			{
				CL_NewDlight (j + 1, org, 200 + flicker, 0.1, lt_green, 0);
			} 
			else if (state->effects & EF_BRIGHTLIGHT) 
			{
				VectorCopy (org, tmp);
				tmp[2] += 16;
				CL_NewDlight (j + 1, tmp, 400 + flicker, 0.1, lt_default, 0);
			}
			else if (state->effects & EF_DIMLIGHT)
			{
				qbool flagcolor = false;
				if (cl.teamfortress)	
					flagcolor = true;
				else if (state->effects & (EF_FLAG1|EF_FLAG2))
					flagcolor = true;

				if (flagcolor) {
					dlightColorEx(r_flagcolor.value, r_flagcolor.string, lt_default, false, &cst_lt);
					CL_NewDlightEx(j + 1, org, 200 + flicker, 0.1, &cst_lt, 0);
				}
				else
					CL_NewDlight(j + 1, org, 200 + flicker, 0.1, lt_default, 0);
			}
		}

		// VULT MOTION TRAILS
		ent.alpha = 0;
#ifdef FTE_PEXT_SCALE
		// Scale uses 1/16 units in RD and 1/50 in legacy; zero is unscaled.
		ent.scale = state->scale / ((cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) ? 16.0f : 50.0f);
#endif
		// The player object never gets added.
		if (j == cl.playernum) {
			// VULT CAMERAS
			if (cameratype != C_NORMAL && !cl.spectator) {
				ent.alpha = -1;
			}
			else {
				continue;
			}
		}

		if (!Cam_DrawPlayer(j)) {
			continue;
		}

		if (!state->modelindex)
			continue;

		if (cl_gibfilter.value && state->modelindex == cl_modelindices[mi_h_player]) {
			continue;
		}

		if (state->modelindex == cl_modelindices[mi_player])
		{
			i = state->frame;

			if (cl_deadbodyfilter.value == 3 && !cl.teamfortress) {
				// will instantly filter dead bodies unless gamedir is fortress (in TF they may be feigned spies)
				if (ISDEAD(i))
					continue;
			}
			else if (cl_deadbodyfilter.value == 2)  {
				if (ISDEAD(i))
					continue;
			} 
			else if (cl_deadbodyfilter.value == 1) 
			{
				// These indices are the last animation of a death sequence in the player.mdl
				//49=axdeth9, 60=deatha11, 69=deathb9, 84=deathc15, 93=deathd9, 102=deathe9
				if (i == 49 || i == 60 || i == 69 || i == 84 || i == 93 || i == 102)
					continue;
			}
		}

		if (!(ent.model = cl.model_precache[state->modelindex]))
		{
			Host_Error ("CL_LinkPlayers: bad modelindex");
		}
		else if (state->modelindex == cl_modelindices[mi_player] && ISDEAD(state->frame)
				&& cl.vw_model_precache[0] && r_drawvweps.value
				&& cls.mvdplayback) // For non-mvd, let the server decide 
		{
			ent.model = cl.vw_model_precache[0];
			ent.renderfx |= RF_PLAYERMODEL;
		}

		ent.skinnum = state->skinnum;
		ent.colormap = info->translations;
		ent.scoreboard = (state->modelindex == cl_modelindices[mi_player]) ? info : NULL;
		ent.frame = state->frame;
		ent.effects = state->effects; // Electro - added for shells

		if (cent->frametime >= 0 && cent->frametime <= cl.time) 
		{
			ent.oldframe = cent->oldframe;
			ent.framelerp = (cl.time - cent->frametime) * 10;
		} 
		else 
		{
			ent.oldframe = ent.frame;
			ent.framelerp = -1;
		}

		// angles
		ent.angles[PITCH] = -state->viewangles[PITCH] / 3;
		ent.angles[YAW] = state->viewangles[YAW];
		ent.angles[ROLL] = 0;
		ent.angles[ROLL] = 4 * V_CalcRoll (ent.angles, state->velocity);

		CL_PlayerOrigin(j, state, playertime, ent.origin);
		predicted_players[j].drawn = true;

		if (state->effects & (EF_FLAG1|EF_FLAG2))
			CL_AddFlagModels (&ent, !!(state->effects & EF_FLAG2));

		// VULT CAMERAS
		if (j == cl.playernum)
		{
			if (cl.stats[STAT_HEALTH] <= 0)
			{
				VectorCopy(state->viewangles, ent.angles);
				//This doesn't work... But no one has noticed yet :D
			}
			else
				VectorCopy(cl.simangles, ent.angles);
			ent.angles[0] = state->viewangles[0];
			VectorCopy (cl.simorg, ent.origin);
		}

		// Set alpha after origin determined
		if ((!cls.mvdplayback || Cam_TrackNum() >= 0) && cl.racing && !CL_SetAlphaByDistance(&ent)) {
			continue;
		}

		// Add mvd ghost
		if (cls.mvdplayback && cl_debug_antilag_ghost.integer != cl_debug_antilag_view.integer) {
			vec3_t temp;
			float old_alpha;

			VectorCopy(ent.origin, temp);
			old_alpha = ent.alpha;

			ent.alpha = 0.2f;
			switch (cl_debug_antilag_ghost.integer) {
			case 0:
				if (state->antilag_flags & dbg_antilag_position_set) {
					VectorCopy(state->current_origin, ent.origin);
					CL_AddEntity(&ent);
				}
				break;
			case 1:
				if (state->antilag_flags & dbg_antilag_rewind_present) {
					VectorCopy(state->rewind_origin, ent.origin);
					CL_AddEntity(&ent);
				}
				break;
			case 2:
				if (state->antilag_flags & dbg_antilag_client_present) {
					VectorCopy(state->client_origin, ent.origin);
					CL_AddEntity(&ent);
				}
				break;
			}

			VectorCopy(temp, ent.origin);
			ent.alpha = old_alpha;
		}

		VectorCopy (ent.origin, cent->lerp_origin);

		// VULT DEATH EFFECT
		if (amf_part_deatheffect.value)
		{
			if (ISDEAD(state->frame) && amf_part_deatheffect.value == 2)
			{
				if (info->dead == false) //dead effect not played yet
				{
					//deatheffect
					VX_DeathEffect (state->origin);
					info->dead = true;
				}
			}
			else if (state->modelindex == cl_modelindices[mi_h_player])
			{
				if (info->dead == false)
				{
					//gibeffect
					VX_GibEffect (state->origin);
					info->dead = true;
				}
			}
			else
			{
				info->dead = false;
			}
		}

		if (gl_spec_xray.value && (cls.demoplayback || cls.mvdplayback))
		{
			VectorCopy(cent->lerp_origin, end);
			end[2] += 12;
			trace = PM_TraceLineForVisibility(r_refdef.vieworg, end);

			if (trace.fraction != 1) {
				VectorSubtract(cent->lerp_origin, r_refdef.vieworg, diff);
				distance = VectorLength(diff);

				if(distance > gl_spec_xray_distance.value)
					continue;
				else
					ent.renderfx |= RF_BEHINDWALL;
			} else
				ent.renderfx &= ~RF_BEHINDWALL;
		}

		ent.renderfx |= RF_PLAYERMODEL;

		if ((cl.vwep_enabled && r_drawvweps.value && state->vw_index) && (state->modelindex != cl_modelindices[mi_eyes]))
		{
			qbool vwep;
			vwep = CL_AddVWepModel (&ent, state->vw_index, cent->old_vw_frame);
			if (vwep)
			{
				if (cl.vw_model_name[0][0] != '-') 
				{
					ent.model = cl.vw_model_precache[0];
					if (Cam_TrackNum() >= 0 && cl.racing) {
						CL_SetAlphaByDistance(&ent);
					}
					CL_AddEntity (&ent);
				}
				else 
				{
					// server said don't add vwep player model
				}
			}
			else {
				CL_AddEntity(&ent);
			}
		}
		else {
			CL_AddEntity(&ent);
		}
	}
}

/* Diagnose the bounded movement reserve once per map, rather than per object. */
static void CL_PhysentOverflow(void)
{
	static int warned_servercount = -1;

	if (warned_servercount != cl.servercount) {
		Con_DPrintf("Client movement candidate limit reached\n");
		warned_servercount = cl.servercount;
	}
}

// The box of a replacement-delta solid size other than 0 and ES_SOLID_BSP.
void CL_RD_DecodeSolidSize(unsigned int solid, vec3_t mins, vec3_t maxs)
{
	VectorSet(mins, -(int)(solid & 31) * 8, -(int)(solid & 31) * 8, -(int)((solid >> 5) & 31) * 8);
	VectorSet(maxs, (solid & 31) * 8, (solid & 31) * 8, ((solid >> 10) & 63) * 8 - 32);
}

// Builds all the pmove physents for the current frame
void CL_SetSolidEntities (void)
{
	int i;
	frame_t	*frame;
	packet_entities_t *pak;
	entity_state_t *state;

	pmove.physents[0].model = cl.clipmodels[1];
	VectorClear (pmove.physents[0].origin);
	pmove.physents[0].info = 0;
	pmove.numphysent = 1;

	frame = &cl.frames[cl.parsecountmod];
	pak = &frame->packet_entities;

	for (i = 0; i < (CL_RD_Valid() ? cl.rd->slot_limit : pak->num_entities); i++)
	{
		entity_state_t projected;
		const rd_client_entity_t *rd = NULL;
		if (CL_RD_Valid()) {
			rd = CL_RD_Entity(i, false);
			if (i <= MAX_CLIENTS || !rd || !rd->state.solidsize) {
				continue;
			}
			CL_RD_ToLegacy(&rd->state, &projected);
			state = &projected;
		}
		else {
			state = &pak->entities[i];
		}

		if (rd && rd->state.solidsize != ES_SOLID_BSP) {
			physent_t *phys;
			unsigned int solid = rd->state.solidsize;
			if (pmove.numphysent == MAX_PHYSENTS) {
				CL_PhysentOverflow();
				break;
			}
			phys = &pmove.physents[pmove.numphysent++];
			memset(phys, 0, sizeof(*phys));
			phys->info = state->number;
			VectorCopy(state->origin, phys->origin);
			CL_RD_DecodeSolidSize(solid, phys->mins, phys->maxs);
			continue;
		}

		if (!state->modelindex)
			continue;

		if (cl.clipmodels[state->modelindex])
		{
			if (pmove.numphysent == MAX_PHYSENTS) {
				CL_PhysentOverflow();
				break;
			}

			pmove.physents[pmove.numphysent].model = cl.clipmodels[state->modelindex];
#if defined(FTE_PEXT_TRANS)
			pmove.physents[pmove.numphysent].is_transparent =
				state->trans > 0 && state->trans < 255 ? true : false;
#endif
			VectorCopy (state->origin, pmove.physents[pmove.numphysent].origin);
			pmove.physents[pmove.numphysent].info = state->number; // lets #347 exclude the simulated entity
			pmove.numphysent++;
		}
	}
}

// Calculate the new position of players, without other player clipping
//
// We do this to set up real player prediction.
// Players are predicted twice, first without clipping other players,
// then with clipping against them.
// This sets up the first phase.
void CL_SetUpPlayerPrediction(qbool dopred)
{
	int j, msec;
	player_state_t *state, exact;
	double playertime = CL_PlayerTime();
	frame_t *frame;
	struct predicted_player *pplayer;

#ifdef EXPERIMENTAL_SHOW_ACCELERATION
	extern qbool flag_player_pmove;
#endif

	frame = &cl.frames[cl.parsecount & UPDATE_MASK];

	for (j = 0; j < MAX_CLIENTS; j++) 
	{
		pplayer = &predicted_players[j];
		state = &frame->playerstate[j];

		pplayer->active = false;

		if (state->messagenum != cl.parsecount)
			continue;	// not present this frame

		if (!state->modelindex)
			continue;

		pplayer->active = true;
		pplayer->flags = state->flags;

#ifdef EXPERIMENTAL_SHOW_ACCELERATION
		flag_player_pmove = (j == cl.playernum);
#endif
		// the local player moves locally, CL_SetSolidPlayers takes his box from cl.simorg
		if (j != cl.playernum) 
		{
			msec = (cl_predict_half.value ? 500 : 1000) * (playertime - state->state_time);
			if (msec <= 0 || !cl_predict_players.value || !dopred || cls.mvdplayback) 
			{ 
				VectorCopy (state->origin, pplayer->origin);
			} 
			else 
			{
				// Predict players movement
				if (msec > 255)
					msec = 255;
				state->command.msec = msec;

				CL_PredictUsercmd (state, &exact, &state->command);
				VectorCopy (exact.origin, pplayer->origin);
			}
		}
	}
}

// Builds all the pmove physents for the current frame.
// Note that CL_SetUpPlayerPrediction() must be called first!
// pmove must be setup with world and solid entity hulls before calling (via CL_PredictMove)
static void CL_SetSolidPlayersEx(int playernum, qbool include_self)
{
	int j;
	struct predicted_player *pplayer;
	physent_t *pent;
	extern vec3_t player_mins, player_maxs;

	if (!cl_solid_players.value)
		return;

	pent = pmove.physents + pmove.numphysent;

	for (j = 0; j < MAX_CLIENTS; j++) 
	{
		pplayer = &predicted_players[j];
	
		if (pmove.numphysent == MAX_PHYSENTS) {
			CL_PhysentOverflow();
			break;
		}

		if (!pplayer->active)
			continue;	// not present this frame

		// the player object never gets added
		if (j == playernum || (!include_self && j == cl.playernum))
			continue;

		if (!(pplayer->flags & PF_SOLID))
			continue;

		pent->model = 0;
		// cl.simorg can move between physics frames (cl_independentPhysics), so take
		// the local player's box from where he is drawn now
		VectorCopy(j == cl.playernum ? cl.simorg : pplayer->origin, pent->origin);
		VectorCopy(player_mins, pent->mins);
		VectorCopy(player_maxs, pent->maxs);
		pmove.numphysent++;
		pent++;
	}
}

void CL_SetSolidPlayers(int playernum)
{
	CL_SetSolidPlayersEx(playernum, true);
}

// Appends a brush solid that is not a packet entity (CSQC #347). The entry is zeroed
// first: physents past numphysent still hold what an earlier set left there.
qbool CL_AddSolidBrush(cmodel_t *model, vec3_t origin)
{
	physent_t *pent;

	if (pmove.numphysent == MAX_PHYSENTS) {
		CL_PhysentOverflow();
		return false;
	}
	pent = &pmove.physents[pmove.numphysent++];
	memset(pent, 0, sizeof(*pent));
	pent->model = model;
	VectorCopy(origin, pent->origin);
	return true;
}

static qbool CL_EmitEntitiesReady(void)
{
	if (cls.state != ca_active)
		return false;

	if (cls.demoseeking)
		return false;

	if (!cl.validsequence && !cls.nqdemoplayback)
		return false;

	return true;
}

static void CL_LinkEntityList(void)
{
	if (cls.nqdemoplayback) {
		NQD_LinkEntities();
	}
	else {
		CSQC_Client_DeltaLink();
		CL_LinkPlayers();
		CL_LinkPacketEntities();
		CL_LinkProjectiles();
	}

	CL_UpdateTEnts();
}

// Builds the visedicts array for cl.time
// Made up of: clients, packet_entities, nails, and tents
void CL_EmitEntities(void)
{
	if (!CL_EmitEntitiesReady()) {
		return;
	}

	CL_ClearScene();
	CL_LinkEntityList();
}

// CSQC #301 addentities(mask&1): link engine entities without clearing the scene.
// Clearing is the module's job (#300 clearscene); CL_ClearScene here would discard
// entities already added with #302 addentity this frame.
void CL_EmitEntitiesKeepScene(void)
{
	if (!CL_EmitEntitiesReady()) {
		return;
	}

	CL_LinkEntityList();
}

unsigned int	mvd_fixangle;

static int MVD_TranslateFlags(int src) 
{
	int dst = 0;

	if (src & DF_EFFECTS)
		dst |= PF_EFFECTS;
	if (src & DF_SKINNUM)
		dst |= PF_SKINNUM;
	if (src & DF_DEAD)
		dst |= PF_DEAD;
	if (src & DF_GIB)
		dst |= PF_GIB;
	if (src & DF_WEAPONFRAME)
		dst |= PF_WEAPONFRAME;
	if (src & DF_MODEL)
		dst |= PF_MODEL;

	return dst;
}

static float MVD_AdjustAngle(float current, float ideal, float fraction) {
	float move;

	move = ideal - current;
	if (move >= 180)
		move -= 360;
	else if (move <= -180)
		move += 360;

	return current + fraction * move;
}

static void MVD_InitInterpolation(void) {
	player_state_t *state, *oldstate;
	qbool dead_body, was_dead_body;
	int i, tracknum;
	frame_t	*frame, *oldframe;
	vec3_t dist;
	struct predicted_player *pplayer;

	if (!cl.validsequence)
		 return;

	if (nextdemotime <= olddemotime)
		return;

	frame = &cl.frames[cl.parsecount & UPDATE_MASK];
	oldframe = &cl.frames[cl.oldparsecount & UPDATE_MASK];

	// clients
	for (i = 0; i < MAX_CLIENTS; i++) {
		pplayer = &predicted_players[i];
		state = &frame->playerstate[i];
		oldstate = &oldframe->playerstate[i];

		if (pplayer->predict) {
			VectorCopy(pplayer->oldo, oldstate->origin);
			VectorCopy(pplayer->olda, oldstate->command.angles);
			VectorCopy(pplayer->oldv, oldstate->velocity);
		}

		pplayer->predict = false;

		tracknum = Cam_TrackNum();
		if (mvd_fixangle & (1u << i)) {
			if (i == tracknum) {
				VectorCopy(cl.viewangles, state->command.angles);
				VectorCopy(cl.viewangles, state->viewangles);
			}

			// no angle interpolation
			VectorCopy(state->command.angles, oldstate->command.angles);

			mvd_fixangle &= ~(1u << i);
		}

		// we dont interpolate ourself if we are spectating
		if (i == cl.playernum && cl.spectator)
			continue;

		memset(state->velocity, 0, sizeof(state->velocity));

		if (state->messagenum != cl.parsecount)
			continue;	// not present this frame

		if (oldstate->messagenum != cl.oldparsecount || !oldstate->messagenum)
			continue;	// not present last frame

		// Identify dead bodies
		dead_body = (state->modelindex == cl_modelindices[mi_player] && ISDEAD(state->frame)) || state->modelindex == cl_modelindices[mi_h_player];
		was_dead_body = (oldstate->modelindex == cl_modelindices[mi_player] && ISDEAD(oldstate->frame)) || oldstate->modelindex == cl_modelindices[mi_h_player];

		// Don't lerp if respawning
		if (!dead_body && was_dead_body) {
			continue;
		}

		// Don't lerp if first frame being gibbed
		if (state->modelindex == cl_modelindices[mi_h_player] && !was_dead_body) {
			continue;
		}

		VectorSubtract(state->origin, oldstate->origin, dist);
		if (DotProduct(dist, dist) > 22500)
			continue;

		VectorScale(dist, 1 / (nextdemotime - olddemotime), pplayer->oldv);

		VectorCopy(state->origin, pplayer->oldo);
		VectorCopy(state->command.angles, pplayer->olda);

		pplayer->oldstate = oldstate;
		pplayer->predict = true;
	}

	// nails
	for (i = 0; i < cl_num_projectiles; i++) {
		if (!cl.int_projectiles[i].interpolate)
			continue;

		VectorCopy(cl.int_projectiles[i].origin, cl_projectiles[i].origin);
	}
}

void MVD_Interpolate(void)
{
	int i, j;
	float f;
	frame_t	*frame, *oldframe;
	player_state_t *state, *oldstate, *self, *oldself;
	struct predicted_player *pplayer;
	static double old;

	self = &cl.frames[cl.parsecount & UPDATE_MASK].playerstate[cl.playernum];
	oldself = &cl.frames[(cls.netchan.outgoing_sequence - 1) & UPDATE_MASK].playerstate[cl.playernum];

	self->messagenum = cl.parsecount;

	VectorCopy(oldself->origin, self->origin);
	VectorCopy(oldself->velocity, self->velocity);
	VectorCopy(oldself->viewangles, self->viewangles);

	if (old != nextdemotime) {
		old = nextdemotime;
		MVD_InitInterpolation();
	}

	CL_ParseClientdata();

	cls.netchan.outgoing_sequence = cl.parsecount + 1;

	if (!cl.validsequence)
		return;

	if (nextdemotime <= olddemotime)
		return;

	frame = &cl.frames[cl.parsecount & UPDATE_MASK];
	oldframe = &cl.frames[cl.oldparsecount & UPDATE_MASK];

	f = bound(0, (cls.demotime - olddemotime) / (nextdemotime - olddemotime), 1);

	// interpolate nails
	for (i = 0; i < cl_num_projectiles; i++)	{
		if (!cl.int_projectiles[i].interpolate)
			continue;

		for (j = 0; j < 3; j++) {
			cl_projectiles[i].origin[j] = cl_oldprojectiles[cl.int_projectiles[i].oldindex].origin[j] +
				f * (cl.int_projectiles[i].origin[j] - cl_oldprojectiles[cl.int_projectiles[i].oldindex].origin[j]);
		}
	}

	// interpolate clients
	for (i = 0; i < MAX_CLIENTS; i++) {
		extern cvar_t cl_debug_antilag_view;
		extern cvar_t cl_debug_antilag_ghost;
		extern cvar_t cl_debug_antilag_self;

		pplayer = &predicted_players[i];
		state = &frame->playerstate[i];
		oldstate = &oldframe->playerstate[i];

		if (pplayer->predict) {
			for (j = 0; j < 3; j++) {
				state->viewangles[j] = MVD_AdjustAngle(oldstate->command.angles[j], pplayer->olda[j], f);
				state->origin[j] = oldstate->origin[j] + f * (pplayer->oldo[j] - oldstate->origin[j]);
				state->velocity[j] = oldstate->velocity[j] + f * (pplayer->oldv[j] - oldstate->velocity[j]);
			}
		}

		// copy the antilag values for currently viewed client
		VectorCopy(state->origin, state->current_origin);
		VectorCopy(cl.antilag_positions[i].pos, state->rewind_origin);
		VectorCopy(cl.antilag_positions[i].clientpos, state->client_origin);
		state->antilag_flags = (cl.antilag_positions[i].present ? dbg_antilag_rewind_present : 0) | (cl.antilag_positions[i].clientpresent ? dbg_antilag_client_present : 0);

		if (i == cl.viewplayernum && !cl_debug_antilag_self.integer) {
			// only move the other players, not the current view
			continue;
		}

		// show the antilagged positions from the current player's point of view
		if (cl_debug_antilag_view.integer && cl.spectator == cl.autocam) {
			if (cl_debug_antilag_view.integer == 1) {
				if (cl.antilag_positions[i].present) {
					VectorCopy(cl.antilag_positions[i].pos, state->origin);
					state->antilag_flags |= dbg_antilag_position_set;
				}
			}
			else if (cl_debug_antilag_view.integer == 2) {
				if (cl.antilag_positions[i].clientpresent) {
					VectorCopy(cl.antilag_positions[i].clientpos, state->origin);
					state->antilag_flags |= dbg_antilag_position_set;
				}
			}
		}
	}
}

void CL_ClearPredict(void) {
	interp_packet_time = 1.0 / 77.0;
	interp_last_time = 0;
	interp_last_messagenum = 0;
	interp_low_ping = false;
	memset(predicted_players, 0, sizeof(predicted_players));
	mvd_fixangle = 0;
}

void CL_CalcPlayerFPS(player_info_t *info, int msec)
{
    info->fps_msec += msec;
    info->fps_frames++;
    if (info->fps < 0  ||  cls.realtime - info->fps_measure_time > 2  ||  cls.realtime < info->fps_measure_time)
    {
        info->fps_measure_time = cls.realtime;
        info->fps_frames = 0;
        info->fps_msec = 0;
        info->fps = 0;
    }

    if (cls.realtime - info->fps_measure_time >= 1)
    {
        if (info->fps_msec  &&  info->fps_frames)
        {
            info->fps = (int)(1000.0/(info->fps_msec/(double)info->fps_frames));
            info->last_fps = info->fps;
        }
        else
			info->fps = 0;
		info->fps_msec = 0;
		info->fps_frames = 0;
		info->fps_measure_time += 1.0;
    }
}

qbool CL_DrawnPlayerPosition(int player_num, float* pos, int* msec)
{
	if (pos) {
		VectorCopy(predicted_players[player_num].drawn_origin, pos);
	}
	if (msec) {
		*msec = predicted_players[player_num].msec;
	}
	return predicted_players[player_num].drawn;
}
