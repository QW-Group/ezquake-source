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

	$Id: cl_tent.c,v 1.31 2007-10-29 00:13:26 d3urk Exp $
*/
// cl_tent.c -- client side temporary entities

#include "quakedef.h"
#include "gl_model.h"
#include "vx_stuff.h"
#include "rulesets.h"
#include "pmove.h"
#include "utils.h"
#include "qsound.h"
#include "qmb_particles.h"
#include "cl_tent.h"
#include "r_part_script.h"
#include "csqc_client.h"

extern cvar_t gl_no24bit;

temp_entity_list_t temp_entities;

#define	MAX_BEAMS 32
typedef struct 
{
	int entity;
	model_t *model;
	float endtime;
	vec3_t start, end;
	// Scripted effects along the beam and where it hits, and their states.
	pscript_effect_t effect, impact_effect;
	trailkey_t trail, impact;
	int trailtype, impacttype; // the types trail and impact were last used for
	int trailframe;            // pscript_hostframe stamp of the trail
} beam_t;

beam_t cl_beams[MAX_BEAMS];

static vec3_t playerbeam_end;
static qbool playerbeam_update;

#define MAX_EXPLOSIONS 32
typedef struct explosion_s 
{
	struct explosion_s *prev, *next;
	vec3_t origin;
	float start;
	model_t *model;
	int firstframe;
	int numframes; // 0 = through the model's last frame
	float framerate;
	qbool fade;
} explosion_t;


// cl_free_explosions = linear linked list of free explosions
explosion_t	cl_explosions[MAX_EXPLOSIONS];
explosion_t cl_explosions_headnode, *cl_free_explosions;

static model_t	*cl_explo_mod, *cl_bolt1_mod, *cl_bolt2_mod, *cl_bolt3_mod, *cl_beam_mod;

sfx_t	*cl_sfx_wizhit, *cl_sfx_knighthit, *cl_sfx_tink1, *cl_sfx_ric1, *cl_sfx_ric2, *cl_sfx_ric3, *cl_sfx_r_exp3;

cvar_t r_lgbloodColor = {"r_lgbloodColor", "225"};
cvar_t r_rlbloodColor_small = {"r_rlbloodColor_small", "225"};
cvar_t r_rlbloodColor_big = {"r_rlbloodColor_big", "73"};
cvar_t r_sgbloodColor = {"r_sgbloodColor", "73"};
cvar_t r_shiftbeam = {"r_shiftbeam", "0"};

void CL_InitTEnts(void)
{
	cl_sfx_wizhit = S_PrecacheSound ("wizard/hit.wav");
	cl_sfx_knighthit = S_PrecacheSound ("hknight/hit.wav");
	cl_sfx_tink1 = S_PrecacheSound ("weapons/tink1.wav");
	cl_sfx_ric1 = S_PrecacheSound ("weapons/ric1.wav");
	cl_sfx_ric2 = S_PrecacheSound ("weapons/ric2.wav");
	cl_sfx_ric3 = S_PrecacheSound ("weapons/ric3.wav");
	cl_sfx_r_exp3 = S_PrecacheSound ("weapons/r_exp3.wav");
}

void CL_InitTEntsCvar(void)
{
	Cvar_SetCurrentGroup(CVAR_GROUP_EYECANDY);
	Cvar_Register(&r_lgbloodColor);
	Cvar_Register(&r_rlbloodColor_small);
	Cvar_Register(&r_rlbloodColor_big);
	Cvar_Register(&r_sgbloodColor);
	Cvar_Register(&r_shiftbeam);
	Cvar_ResetCurrentGroup();
}

// Particle effects the server numbered with svc_fte_precache; [0] is unused.
#define MAX_SERVER_PARTICLE_EFFECTS 1024

typedef struct {
	char *name;
	int type;  // scripted effect type, valid while refresh is pscript_refreshcount
	int refresh;
} server_particle_effect_t;

static server_particle_effect_t cl_server_peffects[MAX_SERVER_PARTICLE_EFFECTS];

static void CL_ClearServerParticleEffects(void)
{
	int i;

	for (i = 1; i < MAX_SERVER_PARTICLE_EFFECTS; i++) {
		Q_free(cl_server_peffects[i].name);
	}
	memset(cl_server_peffects, 0, sizeof(cl_server_peffects));
}

void CL_SetServerParticleEffect(int index, const char *name)
{
	server_particle_effect_t *e;

	if (index < 1 || index >= MAX_SERVER_PARTICLE_EFFECTS || !name || !name[0]) {
		return;
	}
	e = &cl_server_peffects[index];
	Q_free(e->name);
	e->name = Q_strdup(name);
	e->type = P_INVALID;
	e->refresh = 0;
}

int CL_FindServerParticleEffect(const char *name)
{
	int i;

	if (!name || !name[0]) {
		return 0;
	}
	for (i = 1; i < MAX_SERVER_PARTICLE_EFFECTS; i++) {
		if (cl_server_peffects[i].name && !strcmp(cl_server_peffects[i].name, name)) {
			return i;
		}
	}
	return 0;
}

const char *CL_ServerParticleEffectName(int index)
{
	if (index < 1 || index >= MAX_SERVER_PARTICLE_EFFECTS) {
		return NULL;
	}
	return cl_server_peffects[index].name;
}

// Resolves every server effect name not resolved since the particle sets last
// changed, in index order: a name of the form "set.x" loads its set, so the
// sets a mod precaches first (such as "effectinfo.txt") are there
// before the plain names that use them are looked up, as in FTE.
static void CL_ResolveServerParticleEffects(void)
{
	server_particle_effect_t *e;
	int i;

	for (i = 1; i < MAX_SERVER_PARTICLE_EFFECTS; i++) {
		e = &cl_server_peffects[i];
		if (e->name && e->refresh != pscript_refreshcount) {
			e->type = PScript_FindParticleType(e->name);
			e->refresh = pscript_refreshcount;
			if (e->type == P_INVALID) {
				Con_DPrintf("Server particle effect %d not found: %s\n", i, e->name);
			}
		}
	}
}

int CL_ServerParticleEffectType(int index)
{
	server_particle_effect_t *e;

	if (index < 1 || index >= MAX_SERVER_PARTICLE_EFFECTS || !cl_server_peffects[index].name) {
		return P_INVALID;
	}
	e = &cl_server_peffects[index];
	if (e->refresh != pscript_refreshcount) {
		CL_ResolveServerParticleEffects();
	}
	return e->type;
}

// The scripted trail the server gave entity number in its replacement-delta
// state (FTE's .traileffectnum), or P_INVALID.
int CL_EntityTrailEffect(int number)
{
	const rd_client_entity_t *entity = CL_RD_Entity(number, false);

	if (!entity || !entity->state.traileffect) {
		return P_INVALID;
	}
	return CL_ServerParticleEffectType(entity->state.traileffect);
}

void CL_ClearTEnts(void) 
{
	int i;

	CL_ClearServerParticleEffects();

	cl_explo_mod = cl_bolt1_mod = cl_bolt2_mod = cl_bolt3_mod = cl_beam_mod = NULL;

	memset (&cl_beams, 0, sizeof(cl_beams));
	memset (&cl_explosions, 0, sizeof(cl_explosions));

	// link explosions 
	cl_free_explosions = cl_explosions; 
	cl_explosions_headnode.next = cl_explosions_headnode.prev = &cl_explosions_headnode; 

	for (i = 0; i < MAX_EXPLOSIONS - 1; i++) 
		cl_explosions[i].next = &cl_explosions[i + 1]; 
}

explosion_t *CL_AllocExplosion(void) 
{
	explosion_t *ex;

	if (cl_free_explosions) 
	{	
		// Take a free explosion if possible.
		ex = cl_free_explosions;
		cl_free_explosions = ex->next;
	} 
	else
	{
		// Grab the oldest one otherwise.
		ex = cl_explosions_headnode.prev;
		ex->prev->next = ex->next;
		ex->next->prev = ex->prev;
	}

	// Put the explosion at the start of the list.
	ex->prev = &cl_explosions_headnode;
	ex->next = cl_explosions_headnode.next;
	ex->next->prev = ex;
	ex->prev->next = ex;

	return ex;
}

void CL_FreeExplosion(explosion_t *ex)
{
	// Remove from linked active list.
	ex->prev->next = ex->next;
	ex->next->prev = ex->prev;

	// Insert into front linked free list.
	ex->next = cl_free_explosions;
	cl_free_explosions = ex;
}

/* Keep FTE and legacy encoded rail trails on the same user-selected renderer. */
static void CL_DrawRailTrail(vec3_t start, vec3_t end, int color)
{
	// Most trail styles ignore the palette color.
	switch (r_instagibtrail.integer) {
		case 1:
			R_ParticleTrail(start, end, GRENADE_TRAIL);
			break;

		case 2:
			R_ParticleTrail(start, end, ROCKET_TRAIL);
			break;

		case 3:
			R_ParticleTrail(start, end, ALT_ROCKET_TRAIL);
			break;

		case 4:
			R_ParticleTrail(start, end, BLOOD_TRAIL);
			break;

		case 5:
			R_ParticleTrail(start, end, BIG_BLOOD_TRAIL);
			break;

		case 6:
			R_ParticleTrail(start, end, TRACER1_TRAIL);
			break;

		case 7:
			R_ParticleTrail(start, end, TRACER2_TRAIL);
			break;

		case 8:
			R_ParticleTrail(start, end, VOOR_TRAIL);
			break;

		case 9:
			Classic_ParticleRailTrail(start, end, color);
			break;

		case 10:
			R_ParticleTrail(start, end, RAIL_TRAIL);
			break;

		case 11:
			QMB_ParticleRailTrail(start, end, color);
			break;

		case 12:
			R_ParticleTrail(start, end, LAVA_TRAIL);
			break;

		case 13:
			R_ParticleTrail(start, end, AMF_ROCKET_TRAIL);
			break;

		default:
			break;
	}
}

/*
 * Draws a temp entity's rail-style trail with its scripted effect when one is
 * loaded, else in the r_instagibtrail style with the given palette color.
 * r_instagibtrail 0 hides the scripted trail too.
 */
static void CL_DrawRailTrailEffect(vec3_t start, vec3_t end, pscript_effect_t effect, int color)
{
	if (!r_instagibtrail.integer) {
		return;
	}
	if (!PScript_ParticleTrail(start, end, PScript_EffectType(effect), 1, 0, NULL)) {
		CL_DrawRailTrail(start, end, color);
	}
}

void CL_TE_RailTrail(vec3_t start, vec3_t end)
{
	CL_DrawRailTrailEffect(start, end, PSCRIPT_TE_RAILTRAIL, 208);
}

/* FTE QW rail trails carry only two positions and use the standard blue color. */
static void CL_ParseRailTrail(vec3_t end)
{
	vec3_t start;

	start[0] = MSG_ReadCoord();
	start[1] = MSG_ReadCoord();
	start[2] = MSG_ReadCoord();
	end[0] = MSG_ReadCoord();
	end[1] = MSG_ReadCoord();
	end[2] = MSG_ReadCoord();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}
	CL_TE_RailTrail(start, end);
}

/* RD lightning and FTE beams use entity references; legacy lightning keeps aliases. */
static void CL_ParseBeam(int type, vec3_t end)
{
	int ent;
	vec3_t start;
	qbool rd = (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) != 0;
	qbool reference = rd || (type == 4 && !cls.nqdemoplayback);

	ent = rd ? MSG_RD_ReadEntityRef() : MSG_ReadShort();
	if (reference && !rd) {
		ent = (unsigned short)ent;
	}

	start[0] = MSG_ReadCoord();
	start[1] = MSG_ReadCoord();
	start[2] = MSG_ReadCoord();

	end[0] = MSG_ReadCoord();
	end[1] = MSG_ReadCoord();
	end[2] = MSG_ReadCoord();

	if (msg_badread) {
		return;
	}

	CL_CreateBeam(type, ent, start, end);
}

// Runs the scripted impact effect once per beam message. A slot taken over
// from another entity or from an ended beam starts its states over.
static void CL_SetBeam(beam_t *b, int ent, model_t *m, pscript_effect_t effect, pscript_effect_t impact, vec3_t start, vec3_t end)
{
	int type = PScript_EffectType(impact);

	if (b->entity != ent || !b->model || b->endtime < cl.time) {
		PScript_DelinkTrailstate(&b->trail);
		PScript_DelinkTrailstate(&b->impact);
	}
	b->entity = ent;
	b->model = m;
	b->effect = effect;
	b->impact_effect = impact;
	b->endtime = cl.time + 0.2;
	VectorCopy(start, b->start);
	VectorCopy(end, b->end);

	PScript_MatchTrailstate(&b->impact, &b->impacttype, type);
	PScript_RunParticleEffectState(end, vec3_origin, 1, type, &b->impact);
}

void CL_CreateBeam(int type, int ent, vec3_t start, vec3_t end)
{
	int i;
	beam_t *b;
	struct model_s *m;
	pscript_effect_t effect, impact;

	if (CL_Demo_SkipMessage(true))
		return;

	if (cl.intermission && ent >= 1 && ent <= MAX_CLIENTS) {
		return;
	}

	// Legacy lightning entity aliases encode rail colors rather than references.
	if (type == 1 && ent >= -512 && ent <= -1) {
		int colors[8] = { 6, 208, 180, 35, 224, 133, 192, 6 };

		// -512..-257 additionally encode a player number in the upper bits.
		CL_DrawRailTrailEffect(start, end, PSCRIPT_TE_RAILTRAIL, colors[ent & 7]);
		return;
	}

	switch (type) 
	{
		case 1:
			if (!cl_bolt1_mod)
				cl_bolt1_mod = Mod_CustomModel(custom_model_bolt, true);
			m = cl_bolt1_mod;
			effect = PSCRIPT_TE_LIGHTNING1;
			impact = PSCRIPT_TE_LIGHTNING1_END;
			break;
		case 2:
			if (!cl_bolt2_mod)
				cl_bolt2_mod = Mod_CustomModel(custom_model_bolt2, true);
			m = cl_bolt2_mod;
			effect = PSCRIPT_TE_LIGHTNING2;
			impact = PSCRIPT_TE_LIGHTNING2_END;
			break;
		case 3:
			if (!cl_bolt3_mod)
				cl_bolt3_mod = Mod_CustomModel(custom_model_bolt3, true);
			m = cl_bolt3_mod;
			effect = PSCRIPT_TE_LIGHTNING3;
			impact = PSCRIPT_TE_LIGHTNING3_END;
			break;
		case 4: default:
			if (!cl_beam_mod)
				cl_beam_mod = Mod_CustomModel(custom_model_beam, true);
			m = cl_beam_mod;
			effect = PSCRIPT_TE_BEAM;
			impact = PSCRIPT_TE_BEAM_END;
			break;
	}
	
	if (ent == cl.viewplayernum + 1) {
		VectorCopy(end, playerbeam_end); // for cl_fakeshaft
		playerbeam_update = true;
	}

	// Override any beam with the same entity.
	for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++) 
	{
		if (b->entity == ent) 
		{
			CL_SetBeam(b, ent, m, effect, impact, start, end);
			return;
		}
	}

	// Find a free beam.
	for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++)
	{
		if (!b->model || b->endtime < cl.time) 
		{
			CL_SetBeam(b, ent, m, effect, impact, start, end);
			return;
		}
	}
	Com_DPrintf ("beam list overflow!\n");
}

void CL_ExplosionSprite(vec3_t pos) 
{					
	explosion_t	*ex;

	ex = CL_AllocExplosion();
	VectorCopy(pos, ex->origin);
	ex->start = cl.time;
	if (!cl_explo_mod)
		cl_explo_mod = Mod_CustomModel(custom_model_explosion, true);
	ex->model = cl_explo_mod;
	ex->firstframe = 0;
	ex->numframes = 0;
	ex->framerate = 10;
	ex->fade = false;
}

void CL_ModelEffect(vec3_t org, model_t *model, int startframe, int framecount, float framerate)
{
	explosion_t *ex;

	// The rate must be positive for the effect to end and finite for it to have a frame.
	if (!model || !(framerate > 0) || !isfinite(framerate)) {
		return;
	}
	if (startframe < 0 || startframe >= model->numframes || framecount < 0) {
		return;
	}
	if (framecount > model->numframes - startframe) {
		framecount = 0;
	}

	ex = CL_AllocExplosion();
	VectorCopy(org, ex->origin);
	ex->start = cl.time;
	ex->model = model;
	ex->firstframe = startframe;
	ex->numframes = framecount;
	ex->framerate = framerate;
	ex->fade = (model->type != mod_sprite);
}

void CL_ParseEffect(qbool effect2)
{
	vec3_t org;
	int modelindex, startframe, framecount, framerate;

	org[0] = MSG_ReadCoord();
	org[1] = MSG_ReadCoord();
	org[2] = MSG_ReadCoord();
	if (effect2) {
		modelindex = (unsigned short)MSG_ReadShort();
		startframe = (unsigned short)MSG_ReadShort();
	}
	else {
		modelindex = MSG_ReadByte();
		startframe = MSG_ReadByte();
	}
	framecount = MSG_ReadByte();
	framerate = MSG_ReadByte();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}
	if (modelindex >= MAX_MODELS) {
		return;
	}
	CL_ModelEffect(org, cl.model_precache[modelindex], startframe, framecount, framerate);
}

/* dir may be NULL. Returns true when the effect ran, so the caller skips its own particles. */
static qbool CL_TE_Effect(pscript_effect_t effect, vec3_t pos, vec3_t dir, float count)
{
	return PScript_RunParticleEffectState(pos, dir, count, PScript_EffectType(effect), NULL);
}

/* Falls back to a gunshot of ten, then to the sets' point effect. */
static qbool CL_TE_SpikeEffect(pscript_effect_t effect, vec3_t pos)
{
	return CL_TE_Effect(effect, pos, NULL, 1) || CL_TE_Effect(PSCRIPT_TE_GUNSHOT, pos, NULL, 10) || PScript_RunParticleEffect(pos, vec3_origin, 0, 10);
}

/* Falls back to two plain impacts, then to a gunshot of twenty, then to the sets' point effect. */
static qbool CL_TE_SuperSpikeEffect(pscript_effect_t effect, pscript_effect_t plain, vec3_t pos)
{
	return CL_TE_Effect(effect, pos, NULL, 1) || CL_TE_Effect(plain, pos, NULL, 2) || CL_TE_Effect(PSCRIPT_TE_GUNSHOT, pos, NULL, 20) || PScript_RunParticleEffect(pos, vec3_origin, 0, 20);
}

/* Wizard spike impacts; scripted tells that a scripted effect drew the particles. */
static void CL_Parse_TE_WIZSPIKE(vec3_t pos, qbool scripted)
{
	if (!scripted)
	{
		if (amf_part_sparks.value && !Rulesets_RestrictParticles())
		{
			byte col[3] = {0, 124, 0};
			SparkGen(pos, col, 20, 90, 1);
		}
		else
		{
			R_RunParticleEffect(pos, vec3_origin, 20, 30);
		}
	}
	S_StartSound(-1, 0, cl_sfx_wizhit, pos, 1, 1);
}

/* Knight spike impacts; scripted tells that a scripted effect drew the particles. */
static void CL_TE_KnightSpike(vec3_t pos, qbool scripted)
{
	if (!scripted) {
		if (amf_part_sparks.value && !Rulesets_RestrictParticles()) {
			byte col[3] = { 255, 77, 0 };
			SparkGen(pos, col, 20, 150, 1);
		}
		else {
			R_RunParticleEffect(pos, vec3_origin, 226, 20);
		}
	}
	S_StartSound(-1, 0, cl_sfx_knighthit, pos, 1, 1);
}

/* Spike and bullet impacts; scripted tells that a scripted effect drew the particles. */
static void CL_Parse_TE_SPIKE(vec3_t pos, qbool scripted)
{
	int rnd;

	if (!scripted)
	{
		if (amf_part_spikes.value && !Rulesets_RestrictParticles() && !gl_no24bit.integer)
			VXNailhit(pos, 10 * amf_part_spikes.value);
		else
		{
			R_RunParticleEffect(pos, vec3_origin, 0, 10);
		}
	}

	if ( rand() % 5 ) 
	{
		S_StartSound(-1, 0, cl_sfx_tink1, pos, 1, 1);
	}
	else
	{
		rnd = rand() & 3;
		if (rnd == 1)
			S_StartSound(-1, 0, cl_sfx_ric1, pos, 1, 1);
		else if (rnd == 2)
			S_StartSound(-1, 0, cl_sfx_ric2, pos, 1, 1);
		else
			S_StartSound(-1, 0, cl_sfx_ric3, pos, 1, 1);
	}
}

/* Super spike and bullet impacts; scripted tells that a scripted effect drew the particles. */
static void CL_Parse_TE_SUPERSPIKE(vec3_t pos, qbool scripted)
{
	int rnd;

	if (!scripted)
	{
		if (amf_part_spikes.value && !Rulesets_RestrictParticles() && !gl_no24bit.integer)
			VXNailhit(pos, 20 * amf_part_spikes.value);
		else
		{
			R_RunParticleEffect(pos, vec3_origin, 0, 20);
		}
	}

	if (rand() % 5) 
	{
		S_StartSound(-1, 0, cl_sfx_tink1, pos, 1, 1);
	}
	else
	{
		rnd = rand() & 3;
		if (rnd == 1)
			S_StartSound(-1, 0, cl_sfx_ric1, pos, 1, 1);
		else if (rnd == 2)
			S_StartSound(-1, 0, cl_sfx_ric2, pos, 1, 1);
		else
			S_StartSound(-1, 0, cl_sfx_ric3, pos, 1, 1);
	}
}

/*
 * A scripted explosion replaces every r_explosiontype style but 10, which hides
 * it too. sprite draws the QuakeWorld sprite over a scripted explosion unless
 * the sets or r_explosiontype 9 turn it off. Returns the light it spawned, if
 * any, so variants can adjust it.
 */
static dlight_t *CL_Parse_TE_EXPLOSION(vec3_t pos, qbool nq_particles, qbool sprite, pscript_effect_t effect)
{
	dlight_t *dl = NULL;
	extern cvar_t gl_part_explosions;

	if (cls.state != ca_active) {
		return NULL;
	}

	if (r_explosiontype.value == 10) {
		/* Explosions turned off */
	}
	else if (CL_TE_Effect(effect, pos, NULL, 1) || (effect != PSCRIPT_TE_EXPLOSION && CL_TE_Effect(PSCRIPT_TE_EXPLOSION, pos, NULL, 1)) || PScript_RunParticleEffect(pos, NULL, 107, 1024)) {
		if (sprite && r_explosiontype.value != 9 && PScript_ExplosionSprite()) {
			CL_ExplosionSprite(pos);
		}
	}
	else if (r_explosiontype.value == 2) {
		if (amf_part_teleport.value) {
			VXTeleport(pos);
		}
		else {
			// Teleport splash
			R_TeleportSplash(pos);
		}

		if (amf_coronas_tele.integer) {
			R_CoronasNew(C_BLUEFLASH, pos);
		}
	}
	else if (r_explosiontype.value == 3) {
		// lightning blood
		R_RunParticleEffect(pos, vec3_origin, r_rlbloodColor_small.value ? r_rlbloodColor_small.integer : 225, 50);
	}
	else if (r_explosiontype.value == 4) {
		// Big blood
		R_RunParticleEffect(pos, vec3_origin, r_rlbloodColor_big.value ? r_rlbloodColor_big.integer : 73, 20 * 32);
	}
	else if (r_explosiontype.value == 5) {
		// Double gunshot
		R_RunParticleEffect(pos, vec3_origin, 0, 20 * 14);
	}
	else if (r_explosiontype.value == 6) {
		if (amf_part_blobexplosion.value) {
			VXBlobExplosion(pos);
		}
		else {
			R_BlobExplosion(pos); // Blob explosion
		}
		if (amf_coronas.integer) {
			R_CoronasNew(C_BLUEFLASH, pos);
		}
	}
	else if (r_explosiontype.value == 7 && qmb_initialized && gl_part_explosions.value) {
		QMB_DetpackExplosion(pos);	// Detpack explosion
	}
	else if (r_explosiontype.value == 8 && qmb_initialized) {
		FuelRodExplosion(pos);
	}
	else {
		// sprite and particles
		if (amf_part_explosion.value)
			VXExplosion(pos);
		else if (nq_particles) {
			R_NQParticleExplosion(pos);
		}
		else {
			R_ParticleExplosion(pos); // Normal explosion
		}
	}

	if (r_explosionlight.value) {
		dl = CL_AllocDlight(0);
		VectorCopy(pos, dl->origin);
		dl->radius = 150 + 200 * bound(0, r_explosionlight.value, 1);
		dl->die = cl.time + 0.5;
		dl->decay = 300;
		if (r_explosiontype.value == 8) {
			dl->type = lt_green;
		}
		else {
			customlight_t cst_lt = { 0 };
			dlightColorEx(r_explosionlightcolor.value, r_explosionlightcolor.string, lt_explosion, true, &cst_lt);
			dl->type = cst_lt.type;

			if (dl->type == lt_custom) {
				VectorCopy(cst_lt.color, dl->color);
			}
		}
		if (amf_coronas.integer && r_explosiontype.integer != 7 && r_explosiontype.integer != 2 && r_explosiontype.integer != 8) {
			R_CoronasNew(C_FLASH, pos);
		}
	}

	S_StartSound(-1, 0, cl_sfx_r_exp3, pos, 1, 1);

	return dl;
}

static void CL_Parse_TE_TAREXPLOSION(vec3_t pos)
{
	if (!CL_TE_Effect(PSCRIPT_TE_TAREXPLOSION, pos, NULL, 1)) {
		if (amf_part_blobexplosion.value) {
			VXBlobExplosion(pos);
		}
		else {
			R_BlobExplosion(pos); // Blob explosion
		}
	}
	
	if (amf_coronas.integer) {
		R_CoronasNew(C_BLUEFLASH, pos);
	}

	S_StartSound(-1, 0, cl_sfx_r_exp3, pos, 1, 1);
}

static void CL_Parse_TE_TELEPORT(vec3_t pos)
{
	if (r_telesplash.value)
	{
		if (!CL_TE_Effect(PSCRIPT_TE_TELEPORT, pos, NULL, 1)) {
			if (amf_part_teleport.value) {
				VXTeleport(pos);
			}
			else {
				R_TeleportSplash(pos); // Teleport splash
			}
		}
		if (amf_coronas_tele.integer) {
			R_CoronasNew(C_BLUEFLASH, pos);
		}
	}
}

static void CL_TE_GunshotEffect(vec3_t pos, int count)
{
	if (amf_part_gunshot.value && !Rulesets_RestrictParticles()) {
		VXGunshot(pos, 5 * count * amf_part_gunshot.value);
	}
	else {
		R_RunParticleEffect(pos, vec3_origin, 256 /* magic! */, 20 * count);
	}
}

void CL_TE_Gunshot(vec3_t pos, int count)
{
	// Only QuakeWorld's counted gunshot falls back to TE_QWGUNSHOT; a NetQuake one is TE_GUNSHOT.
	if (!CL_TE_Effect(cls.nqdemoplayback ? PSCRIPT_TE_GUNSHOT : PSCRIPT_TE_QWGUNSHOT, pos, NULL, count) && !PScript_RunParticleEffect(pos, vec3_origin, 0, 20 * count)) {
		CL_TE_GunshotEffect(pos, count);
	}
}

static void CL_Parse_TE_GUNSHOT(vec3_t pos)
{
	int count;

	if (cls.nqdemoplayback) {
		count = 1;
	}
	else {
		count = MSG_ReadByte();
	}

	pos[0] = MSG_ReadCoord();
	pos[1] = MSG_ReadCoord();
	pos[2] = MSG_ReadCoord();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_Gunshot(pos, count);
}

/* The light and sound of a colored explosion. */
static void CL_TE_Explosion2Flash(vec3_t pos)
{
	dlight_t *dl = CL_AllocDlight(0);

	VectorCopy(pos, dl->origin);
	dl->radius = 350;
	dl->die = cl.time + 0.5;
	dl->decay = 300;
	S_StartSound(-1, 0, cl_sfx_r_exp3, pos, 1, 1);
}

// Runs the scripted effect of a colored explosion; returns false when none ran.
static qbool CL_TE_Explosion2Effect(vec3_t pos, int color_start, int color_length)
{
	// A config may define an effect per palette range; TE_EXPLOSION2 is tinted with the range instead.
	// The check skips the name lookup while no event effect can run.
	return (PScript_DynamicActive() && PScript_RunParticleEffectState(pos, NULL, 1, PScript_FindParticleType(va("TE_EXPLOSION2_%i_%i", color_start, color_length)), NULL)) ||
		PScript_RunParticleEffectTinted(pos, NULL, 1, PScript_EffectType(PSCRIPT_TE_EXPLOSION2), color_start, color_length) ||
		CL_TE_Effect(PSCRIPT_TE_EXPLOSION, pos, NULL, 1);
}

void CL_TE_Explosion2(vec3_t pos, int color_start, int color_length)
{
	if (!CL_TE_Explosion2Effect(pos, color_start, color_length)) {
		Classic_ParticleExplosion2(pos, color_start, color_length);
	}
	CL_TE_Explosion2Flash(pos);
}

static void CL_Parse_TE_EXPLOSION2(vec3_t pos)
{
	int color_start, color_length;

	pos[0] = MSG_ReadCoord();
	pos[1] = MSG_ReadCoord();
	pos[2] = MSG_ReadCoord();
	color_start = MSG_ReadByte();
	color_length = MSG_ReadByte();
	if (msg_badread) {
		Host_Error("CL_ParseTEnt: truncated colored explosion");
		return;
	}
	if (CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_Explosion2(pos, color_start, color_length);
}

void CL_TE_Blood(vec3_t pos, int count)
{
	if (CL_TE_Effect(PSCRIPT_TE_QWBLOOD, pos, NULL, count) || PScript_RunParticleEffect(pos, vec3_origin, 73, 20 * count)) {
		return;
	}

	if (amf_part_blood.value) {
		VXBlood(pos, 5 * count * amf_part_blood.value);
	}
	else {
		extern cvar_t gl_part_blood;

		R_RunParticleEffect(pos, vec3_origin, gl_part_blood.value ? 73 : r_sgbloodColor.integer, 20 * count);
	}
}

static void CL_Parse_TE_BLOOD(vec3_t pos)
{
	int count;

	if (cls.nqdemoplayback) {
		// NQ_TE_EXPLOSION2: without a scripted effect it shows no particles.
		int color_start, color_length;

		pos[0] = MSG_ReadCoord();
		pos[1] = MSG_ReadCoord();
		pos[2] = MSG_ReadCoord();
		color_start = MSG_ReadByte();
		color_length = MSG_ReadByte();

		if (CL_Demo_SkipMessage(true)) {
			return;
		}

		CL_TE_Explosion2Effect(pos, color_start, color_length);
		CL_TE_Explosion2Flash(pos);
		return;
	}

	count = MSG_ReadByte();
	pos[0] = MSG_ReadCoord();
	pos[1] = MSG_ReadCoord();
	pos[2] = MSG_ReadCoord();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_Blood(pos, count);
}

static void CL_TE_LightningBlood(vec3_t pos)
{
	extern cvar_t gl_part_blood;

	if (!CL_TE_Effect(PSCRIPT_TE_LIGHTNINGBLOOD, pos, NULL, 1) && !PScript_RunParticleEffect(pos, vec3_origin, 225, 50)) {
		R_RunParticleEffect(pos, vec3_origin, gl_part_blood.value ? 225 : r_lgbloodColor.integer, 50); // 225 default
	}
}

static void CL_Parse_TE_LIGHTNINGBLOOD(vec3_t pos)
{
	if (cls.nqdemoplayback) {
		// NQ_TE_BEAM - grappling hook beam
		CL_ParseBeam(4, pos);
	}
	else {
		pos[0] = MSG_ReadCoord();
		pos[1] = MSG_ReadCoord();
		pos[2] = MSG_ReadCoord();

		if (CL_Demo_SkipMessage(true)) {
			return;
		}

		CL_TE_LightningBlood(pos);
	}
}

static void CL_ReadVector(vec3_t v)
{
	v[0] = MSG_ReadCoord();
	v[1] = MSG_ReadCoord();
	v[2] = MSG_ReadCoord();
}

/*
 * Servers send light colors with full intensity at 255. Custom lights here
 * reach it at 128, the cap dlightColorEx applies to user colors.
 */
static void CL_SetServerDlightColor(dlight_t *dl, const byte *color)
{
	dl->type = lt_custom;
	dl->color[0] = color[0] / 2;
	dl->color[1] = color[1] / 2;
	dl->color[2] = color[2] / 2;
}

/*
 * DarkPlaces blood, sparks, flame jets, smoke and plasma hits. Only flame
 * jets have a fallback; without a scripted effect the rest draw nothing and
 * return false.
 */
qbool CL_TE_DirectedEffect(int type, vec3_t pos, vec3_t vel, int count)
{
	pscript_effect_t effect;

	switch (type) {
		case TEDP_BLOOD: effect = PSCRIPT_TE_BLOOD; break;
		case TEDP_SPARK: effect = PSCRIPT_TE_SPARK; break;
		case TEDP_FLAMEJET: effect = PSCRIPT_TE_FLAMEJET; break;
		case TEDP_SMOKE: effect = PSCRIPT_TE_TEI_SMOKE; break;
		default: effect = PSCRIPT_TE_TEI_PLASMAHIT; break;
	}

	if (CL_TE_Effect(effect, pos, vel, count)) {
		return true;
	}
	if (type != TEDP_FLAMEJET) {
		return false;
	}
	if (!PScript_RunParticleEffect(pos, vel, 232, count)) {
		R_RunParticleEffect(pos, vel, 232, count);
	}
	return true;
}

static void CL_Parse_TEDP_DirectedEffect(int type, vec3_t pos)
{
	vec3_t vel;
	qbool packed = (type == TEDP_BLOOD || type == TEDP_SPARK);
	int i, count;

	CL_ReadVector(pos);
	for (i = 0; i < 3; i++) {
		vel[i] = packed ? MSG_ReadChar() : MSG_ReadCoord();
	}
	count = MSG_ReadByte();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_DirectedEffect(type, pos, vel, count);
}

/*
 * DarkPlaces blood showers, particle cubes, rain and snow fill a box. They
 * exist only as scripted effects; without one they draw nothing and return
 * false.
 */
qbool CL_TE_ParticleBox(int type, vec3_t mins, vec3_t maxs, vec3_t dir, int count, int color, qbool gravity)
{
	switch (type) {
		case TEDP_BLOODSHOWER:
			return PScript_RunParticleCube(PScript_FindParticleType("te_bloodshower"), mins, maxs, dir, NULL, count, 0, false);

		case TEDP_PARTICLECUBE:
			return PScript_RunParticleCube(P_INVALID, mins, maxs, dir, NULL, count, color, gravity);

		case TEDP_PARTICLERAIN:
			return PScript_RunParticleWeather(mins, maxs, dir, count, color, "rain");

		default:
			return PScript_RunParticleWeather(mins, maxs, dir, count, color, "snow");
	}
}

static void CL_Parse_TEDP_ParticleBox(int type, vec3_t mins)
{
	vec3_t maxs, dir;
	int count, color = 0;
	qbool gravity = false;

	CL_ReadVector(mins);
	CL_ReadVector(maxs);

	// DarkPlaces writes the counts as unsigned shorts.
	if (type == TEDP_BLOODSHOWER) {
		// The explosion speed becomes a downward velocity.
		VectorSet(dir, 0, 0, -MSG_ReadCoord());
		count = (unsigned short)MSG_ReadShort();
	}
	else {
		CL_ReadVector(dir);
		count = (unsigned short)MSG_ReadShort();
		color = MSG_ReadByte();

		if (type == TEDP_PARTICLECUBE) {
			gravity = (MSG_ReadByte() != 0);
			MSG_ReadCoord(); // velocity jitter, ignored
		}
	}

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_ParticleBox(type, mins, maxs, dir, count, color, gravity);
}

void CL_TE_ExplosionRGB(vec3_t pos, const byte *color)
{
	dlight_t *dl;

	// Only the QuakeWorld and quad explosions draw the sprite.
	dl = CL_Parse_TE_EXPLOSION(pos, false, false, PSCRIPT_TE_EXPLOSION);
	if (dl) {
		CL_SetServerDlightColor(dl, color);
	}
}

static void CL_Parse_TEDP_EXPLOSIONRGB(vec3_t pos)
{
	byte color[3];

	CL_ReadVector(pos);
	color[0] = MSG_ReadByte();
	color[1] = MSG_ReadByte();
	color[2] = MSG_ReadByte();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_ExplosionRGB(pos, color);
}

void CL_TE_CustomFlash(vec3_t pos, float radius, float lifetime, const byte *color)
{
	dlight_t *dl;

	// The radius fades out over the lifetime, so it must be positive.
	if (!(lifetime > 0)) {
		return;
	}

	dl = CL_AllocDlight(0);
	VectorCopy(pos, dl->origin);
	dl->radius = radius;
	dl->die = cl.time + lifetime;
	dl->decay = radius / lifetime; // the lifetime byte encodes at least 1/256 s
	CL_SetServerDlightColor(dl, color);
}

static void CL_Parse_TEDP_CUSTOMFLASH(vec3_t pos)
{
	byte color[3];
	float radius, lifetime;

	CL_ReadVector(pos);
	radius = MSG_ReadByte() * 8;
	lifetime = (MSG_ReadByte() + 1) / 256.0f;
	color[0] = MSG_ReadByte();
	color[1] = MSG_ReadByte();
	color[2] = MSG_ReadByte();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	CL_TE_CustomFlash(pos, radius, lifetime, color);
}

/* Nexuiz's nex beam. Without a scripted effect it is drawn like a rail trail, in white. */
void CL_TE_TeiG3(vec3_t start, vec3_t end)
{
	CL_DrawRailTrailEffect(start, end, PSCRIPT_TE_TEI_G3, 15);
}

static void CL_Parse_TEDP_TEI_G3(vec3_t end)
{
	vec3_t start;
	int i;

	CL_ReadVector(start);
	CL_ReadVector(end);

	// The beam angles are ignored.
	for (i = 0; i < 3; i++) {
		MSG_ReadCoord();
	}

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}
	CL_TE_TeiG3(start, end);
}

static void CL_TE_SmallFlash(vec3_t pos)
{
	dlight_t *dl = CL_AllocDlight(0);

	VectorCopy(pos, dl->origin);
	dl->radius = 200;
	dl->die = cl.time + 0.2;
	dl->decay = 1000;
	dl->type = lt_white;
}

/* Tei's big explosion lights a larger area for longer than a rocket's. */
static void CL_TE_BigExplosion(vec3_t pos)
{
	dlight_t *dl = CL_Parse_TE_EXPLOSION(pos, false, false, PSCRIPT_TE_TEI_BIGEXPLOSION);

	if (dl) {
		dl->radius = 500 * bound(0, r_explosionlight.value, 1);
		dl->die = cl.time + 1;
		dl->decay = 500;
	}
}

qbool CL_TempEntityEffect(int type, vec3_t pos)
{
	switch (type) {
		// Spike hitting wall.
		case TE_WIZSPIKE:
			CL_Parse_TE_WIZSPIKE(pos, CL_TE_Effect(PSCRIPT_TE_WIZSPIKE, pos, NULL, 1) || PScript_RunParticleEffect(pos, vec3_origin, 20, 30));
			return true;

		// Spike hitting wall.
		case TE_KNIGHTSPIKE:
			CL_TE_KnightSpike(pos, CL_TE_Effect(PSCRIPT_TE_KNIGHTSPIKE, pos, NULL, 1) || PScript_RunParticleEffect(pos, vec3_origin, 226, 20));
			return true;

		// Spike hitting wall.
		case TE_SPIKE:
			CL_Parse_TE_SPIKE(pos, CL_TE_SpikeEffect(PSCRIPT_TE_SPIKE, pos));
			return true;

		case TE_BULLET:
			CL_Parse_TE_SPIKE(pos, CL_TE_SpikeEffect(PSCRIPT_TE_BULLET, pos));
			return true;

		// Super spike hitting wall.
		case TE_SUPERSPIKE:
			CL_Parse_TE_SUPERSPIKE(pos, CL_TE_SuperSpikeEffect(PSCRIPT_TE_SUPERSPIKE, PSCRIPT_TE_SPIKE, pos));
			return true;

		case TEQW_SUPERBULLET:
			CL_Parse_TE_SUPERSPIKE(pos, CL_TE_SuperSpikeEffect(PSCRIPT_TE_SUPERBULLET, PSCRIPT_TE_BULLET, pos));
			return true;

		// Rocket explosion.
		case TE_EXPLOSION:
			// NetQuake's is the NQ-style explosion, whose sprite the QC spawns.
			CL_Parse_TE_EXPLOSION(pos, false, !cls.nqdemoplayback, PSCRIPT_TE_EXPLOSION);
			return true;

		case TEQW_NQEXPLOSION:
			CL_Parse_TE_EXPLOSION(pos, true, false, PSCRIPT_TE_EXPLOSION);
			return true;

		case TEQW_NQGUNSHOT:
			if (!CL_TE_Effect(PSCRIPT_TE_GUNSHOT, pos, NULL, 1) && !PScript_RunParticleEffect(pos, vec3_origin, 0, 20)) {
				CL_TE_GunshotEffect(pos, 1);
			}
			return true;

		// Tarbaby explosion
		case TE_TAREXPLOSION:
			CL_Parse_TE_TAREXPLOSION(pos);
			return true;

		case TE_LAVASPLASH:
			if (!CL_TE_Effect(PSCRIPT_TE_LAVASPLASH, pos, NULL, 1)) {
				R_LavaSplash(pos);
			}
			return true;

		case TE_TELEPORT:
			CL_Parse_TE_TELEPORT(pos);
			return true;

		// Without scripted particles, quad damage hits draw like normal ones.
		case TEDP_GUNSHOTQUAD:
			if (!CL_TE_Effect(PSCRIPT_TE_GUNSHOTQUAD, pos, NULL, 1) && !CL_TE_Effect(PSCRIPT_TE_GUNSHOT, pos, NULL, 1) && !PScript_RunParticleEffect(pos, vec3_origin, 0, 20)) {
				CL_TE_GunshotEffect(pos, 1);
			}
			return true;

		case TEDP_SPIKEQUAD:
			CL_Parse_TE_SPIKE(pos, CL_TE_Effect(PSCRIPT_TE_SPIKEQUAD, pos, NULL, 1) || CL_TE_SpikeEffect(PSCRIPT_TE_SPIKE, pos));
			return true;

		case TEDP_SUPERSPIKEQUAD:
			CL_Parse_TE_SUPERSPIKE(pos, CL_TE_Effect(PSCRIPT_TE_SUPERSPIKEQUAD, pos, NULL, 1) || CL_TE_SuperSpikeEffect(PSCRIPT_TE_SUPERSPIKE, PSCRIPT_TE_SPIKE, pos));
			return true;

		case TEDP_EXPLOSIONQUAD:
			CL_Parse_TE_EXPLOSION(pos, false, true, PSCRIPT_TE_EXPLOSIONQUAD);
			return true;

		case TEDP_SMALLFLASH:
			// The flash has no particles for a scripted effect to replace, so its light stays.
			CL_TE_Effect(PSCRIPT_TE_SMALLFLASH, pos, NULL, 1);
			CL_TE_SmallFlash(pos);
			return true;

		case TEDP_PLASMABURN:
			if (!CL_TE_Effect(PSCRIPT_TE_PLASMABURN, pos, NULL, 1) && !PScript_RunParticleEffect(pos, vec3_origin, 15, 50)) {
				R_RunParticleEffect(pos, vec3_origin, 15, 50);
			}
			return true;

		case TEDP_TEI_BIGEXPLOSION:
			CL_TE_BigExplosion(pos);
			return true;

		case TE_LIGHTNINGBLOOD:
			CL_TE_LightningBlood(pos);
			return true;

		default:
			return false;
	}
}

void CL_ParseTEnt (void) 
{
	int	type;
	vec3_t pos;
	qbool parsed = false;
	
	memset(pos, 0, sizeof(pos));
	
	if (!CL_Demo_SkipMessage(true) && CSQC_Client_ParseTempEntity()) {
		return;
	}

	type = MSG_ReadByte();

	// Handle special cases first (need to parse more than just position).
	switch (type)
	{
		// Lightning bolts.
		case TE_LIGHTNING1:			
			CL_ParseBeam(1, pos);
			parsed = true;
			break;

		case TE_LIGHTNING2:
			CL_ParseBeam(2, pos);
			parsed = true;
			break;

		case TE_LIGHTNING3:
			CL_ParseBeam(3, pos);
			parsed = true;
			break;

		case TEQW_RAILTRAIL:
			if (cls.nqdemoplayback) {
				break;
			}
			CL_ParseRailTrail(pos);
			parsed = true;
			break;

		case TEQW_BEAM:
			if (cls.nqdemoplayback) {
				break;
			}
			CL_ParseBeam(4, pos);
			parsed = true;
			break;

		case TEQW_EXPLOSION2:
			if (cls.nqdemoplayback) {
				break;
			}
			CL_Parse_TE_EXPLOSION2(pos);
			parsed = true;
			break;

		// Bullet hitting wall.
		case TE_GUNSHOT:
			CL_Parse_TE_GUNSHOT(pos);
			parsed = true;
			break;

		// Bullets hitting body.
		case TE_BLOOD: 
			CL_Parse_TE_BLOOD(pos);
			parsed = true;
			break;

		// Lightning hitting body
		case TE_LIGHTNINGBLOOD: 
			CL_Parse_TE_LIGHTNINGBLOOD(pos);
			parsed = true;
			break;

		case TEDP_BLOOD:
		case TEDP_SPARK:
		case TEDP_FLAMEJET:
		case TEDP_SMOKE:
		case TEDP_TEI_PLASMAHIT:
			CL_Parse_TEDP_DirectedEffect(type, pos);
			parsed = true;
			break;

		case TEDP_BLOODSHOWER:
		case TEDP_PARTICLECUBE:
		case TEDP_PARTICLERAIN:
		case TEDP_PARTICLESNOW:
			CL_Parse_TEDP_ParticleBox(type, pos);
			parsed = true;
			break;

		case TEDP_EXPLOSIONRGB:
			CL_Parse_TEDP_EXPLOSIONRGB(pos);
			parsed = true;
			break;

		case TEDP_CUSTOMFLASH:
			CL_Parse_TEDP_CUSTOMFLASH(pos);
			parsed = true;
			break;

		case TEDP_TEI_G3:
			CL_Parse_TEDP_TEI_G3(pos);
			parsed = true;
			break;
	}

	if (!parsed)
	{
		// The rest only needs position.
		pos[0] = MSG_ReadCoord();
		pos[1] = MSG_ReadCoord();
		pos[2] = MSG_ReadCoord();

		// These QW extensions overlap unrelated NetQuake effect numbers.
		if (type == TE_BULLET || type == TEQW_SUPERBULLET || type == TEQW_EXPLOSION2 ||
			type == TEQW_NQEXPLOSION || type == TEQW_NQGUNSHOT) {
			if (cls.nqdemoplayback) {
				Host_Error("CL_ParseTEnt: unknown NetQuake type %d", type);
				return;
			}
			if (msg_badread) {
				Host_Error("CL_ParseTEnt: truncated type %d", type);
				return;
			}
		}

		if (CL_Demo_SkipMessage(true)) {
			return;
		}
		
		if (!CL_TempEntityEffect(type, pos)) {
			Host_Error("CL_ParseTEnt: unknown type %d", type);
		}
	}
	else if (CL_Demo_SkipMessage(true)) {
		return;
	}

	// Save the temp entities.
	VectorCopy(pos, temp_entities.list[temp_entities.count].pos);
	temp_entities.list[temp_entities.count].time = cls.demoplayback ? cls.demotime : cls.realtime; // FIXME: Use realtime here?
	temp_entities.list[temp_entities.count].type = type;
	temp_entities.count = (temp_entities.count + 1 >= MAX_TEMP_ENTITIES) ? 0 : temp_entities.count + 1;
}

// Runs a scripted trail, keeping key, when given, to the trail of that type.
static qbool CL_ServerParticleTrail(vec3_t start, vec3_t end, int type, int dlkey, trailkey_t *key, int *keytype)
{
	if (type == P_INVALID) {
		return false;
	}
	if (key) {
		PScript_MatchTrailstate(key, keytype, type);
	}
	return PScript_ParticleTrail(start, end, type, 1, dlkey, key);
}

void CL_ParseTrailParticles(void)
{
	int ent, effect;
	vec3_t start, end;
	trailkey_t *key = NULL;
	int *keytype = NULL;
	int dlkey = 0;

	ent = (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) ? MSG_RD_ReadEntityRef() : (unsigned short)MSG_ReadShort();
	effect = (unsigned short)MSG_ReadShort();

	start[0] = MSG_ReadCoord();
	start[1] = MSG_ReadCoord();
	start[2] = MSG_ReadCoord();
	end[0] = MSG_ReadCoord();
	end[1] = MSG_ReadCoord();
	end[2] = MSG_ReadCoord();

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	if (ent > 0 && ent < CL_MAX_EDICTS) {
		key = &cl_entities[ent].pscript_msgtrail;
		keytype = &cl_entities[ent].pscript_msgtype;
		dlkey = ent;
	}

	// The scripted and the classic fallback are both the gib trail.
	if (!CL_ServerParticleTrail(start, end, CL_ServerParticleEffectType(effect), dlkey, key, keytype) &&
		!CL_ServerParticleTrail(start, end, PScript_EffectType(PSCRIPT_TR_BLOOD), dlkey, key, keytype)) {
		R_ParticleTrail(start, end, BLOOD_TRAIL);
	}
}

void CL_ParsePointParticles(qbool compact)
{
	int effect;
	float count;
	vec3_t org, dir;

	effect = (unsigned short)MSG_ReadShort();
	org[0] = MSG_ReadCoord();
	org[1] = MSG_ReadCoord();
	org[2] = MSG_ReadCoord();
	if (compact) {
		VectorClear(dir);
		count = 1;
	}
	else {
		dir[0] = MSG_ReadCoord();
		dir[1] = MSG_ReadCoord();
		dir[2] = MSG_ReadCoord();
		count = (unsigned short)MSG_ReadShort();
	}

	if (msg_badread || CL_Demo_SkipMessage(true)) {
		return;
	}

	if (!PScript_RunParticleEffectState(org, dir, count, CL_ServerParticleEffectType(effect), NULL) &&
		!PScript_RunParticleEffect(org, dir, 15, 15)) {
		R_RunParticleEffect(org, dir, 15, 15);
	}
}

void vectoangles(vec3_t vec, vec3_t ang);

#define MAX_LIGHTNINGBEAMS 10

static float fakeshaft_policy (void)
{
	if (cls.demoplayback || cl.spectator) {
		return 1;
	}
	else {
		return cl.fakeshaft_policy;
	}
}

// Runs the beam's scripted trail once per host frame. Returns false when it
// has none, so the caller draws the beam.
static qbool CL_ScriptedBeam(beam_t *b)
{
	int type;

	if (!PScript_Active()) {
		return false;
	}
	type = PScript_EffectType(b->effect);
	if (type == P_INVALID) {
		return false;
	}
	if (PScript_EmitterDue(&b->trailframe)) {
		PScript_MatchTrailstate(&b->trail, &b->trailtype, type);
		// Capped so that a hitch does not emit a burst.
		PScript_ParticleTrail(b->start, b->end, type, min(pscript_frametime, 0.1), b->entity, &b->trail);
	}
	return true;
}

static void CL_UpdateBeams(void)
{
	int i;
	beam_t *b;	
	vec3_t dist, org;
	entity_t ent;
	float d, yaw, pitch, forward, fakeshaft;
	extern cvar_t v_viewheight;

	float lg_size = bound(3, amf_lightning_size.value, 30);
	int beamstodraw, j, k;
	qbool sparks = false;
	qbool scripted, scripted_impact;
	vec3_t beamstart[MAX_LIGHTNINGBEAMS], beamend[MAX_LIGHTNINGBEAMS];
	vec3_t furthest_sparks;
	beamstodraw = bound(1, amf_lightning.value, MAX_LIGHTNINGBEAMS);	

	memset (&ent, 0, sizeof(entity_t));
	ent.colormap = vid.colormap;

	fakeshaft = cl.intermission ? 0 : bound(0, cl_fakeshaft.value, fakeshaft_policy());

	// Update lightning.
	for (i = 0, b = cl_beams; i < MAX_BEAMS; i++, b++) {
		sparks = false;

		if (!b->model || b->endtime < cl.time) {
			continue;
		}
		if (b->entity >= 1 && b->entity <= MAX_CLIENTS && cl.intermission) {
			continue;
		}

		// if coming from the player, update the start position
		if (b->entity == cl.viewplayernum + 1) {
			VectorCopy (cl.simorg, b->start);
			b->start[2] += cl.crouch + bound(-7, v_viewheight.value, 4);
			VectorMA(b->start, r_shiftbeam.value, vright, b->start);

			if (fakeshaft && (cl_fakeshaft_extra_updates.value || playerbeam_update)) {
				vec3_t	forward, v, org, ang, target_angles, target_origin;
				float	delta;
				trace_t	trace;

				playerbeam_update = false;

				if (cl_fakeshaft.value == 2 && !cl.spectator && !cls.nqdemoplayback) {
					// try to simulate 13 ms ping
					frame_t *frame = &cl.frames[(cls.netchan.outgoing_sequence - 2) & UPDATE_MASK];
					VectorCopy(frame->cmd.angles, target_angles);
					VectorCopy(frame->playerstate[cl.viewplayernum].origin, target_origin);
				}
				else {
					VectorCopy(cl.simangles, target_angles);
					VectorCopy(cl.simorg, target_origin);
				}

				VectorSubtract (playerbeam_end, target_origin, v);
				v[2] -= 22;	// Adjust for view height.
				vectoangles (v, ang);

				// Lerp pitch.
				ang[0] = -ang[0];
				if (ang[0] < -180) {
					ang[0] += 360;
				}
				ang[0] += (target_angles[0] - ang[0]) * fakeshaft;

				// Lerp yaw.
				delta = target_angles[1] - ang[1];
				if (delta > 180) {
					delta -= 360;
				}
				if (delta < -180) {
					delta += 360;
				}
				ang[1] += delta * fakeshaft;
				ang[2] = 0;

				AngleVectors (ang, forward, NULL, NULL);
				VectorScale (forward, 600, forward);
				VectorCopy (target_origin, org);
				org[2] += 16;
				VectorAdd (org, forward, b->end);

				trace = PM_TraceLine (org, b->end);
				if (trace.fraction < 1) {
					VectorCopy(trace.endpos, b->end);
				}
			}
		}

		// The scripted beam stands in for the beam model and the VX beams,
		// and a scripted effect where it hits for the sparks; coronas stay.
		scripted = CL_ScriptedBeam(b);
		scripted_impact = PScript_Active() && PScript_EffectType(b->impact_effect) != P_INVALID;

		// Calculate pitch and yaw.
		VectorSubtract (b->end, b->start, dist);

		if (dist[1] == 0 && dist[0] == 0) {
			yaw = 0;
			pitch = (dist[2] > 0) ? 90 : 270;
		}
		else {
			yaw = atan2(dist[1], dist[0]) * 180 / M_PI;
			if (yaw < 0) {
				yaw += 360;
			}
	
			forward = sqrt (dist[0]*dist[0] + dist[1]*dist[1]);
			pitch = atan2(dist[2], forward) * 180 / M_PI;
			if (pitch < 0) {
				pitch += 360;
			}
		}

		// Add new entities for the lightning.
		VectorCopy (b->start, org);
		
		for (k = 0; k < beamstodraw; k++) {
			VectorCopy(b->start, beamstart[k]);
		}
		
		d = VectorNormalize(dist);
		VectorScale (dist, 30, dist);

		for ( ; d > 0; d -= 30) {
			if (!scripted && (!amf_lightning.value || Rulesets_RestrictParticles())) {
				VectorCopy (org, ent.origin);
				ent.model = b->model;
				ent.angles[0] = pitch;
				ent.angles[1] = yaw;
				ent.angles[2] = (cl.racing ? 0 : rand() % 360);
				if ((cl.racing && b->entity >= MAX_CLIENTS) || !Rulesets_RestrictParticles()) {
					ent.alpha = r_shaftalpha.value;
				}

				CL_AddEntity (&ent);
			}
			else if (!scripted && !ISPAUSED) {
				//VULT - Some people might like their lightning beams thicker
				for (k = 0; k < beamstodraw; k++) {
					VectorAdd(org, dist, beamend[k]);
					if (!cl.racing) {
						for (j = 0; j < 3; j++) {
							beamend[k][j] += f_rnd(-lg_size, lg_size);
						}
					}
					VX_LightningBeam(beamstart[k], beamend[k]);
					VectorCopy(beamend[k], beamstart[k]);
				}
			}

			// The infamous d-light glow has been replaced with a simple corona so it doesn't light up the room anymore.
			if (amf_coronas.value && amf_lightning.value && !ISPAUSED) {
				if (b->entity == cl.viewplayernum + 1 && !((cls.demoplayback || cl.spectator) && cl_camera_tpp.integer)) {
					R_CoronasNew(C_SMALLLIGHTNING, org);
				}
				else {
					R_CoronasNew(C_LIGHTNING, org);
				}
			}

			VectorAdd (org, dist, org);

			// LIGHTNING SPARKS
			if (amf_lightning_sparks.value && !Rulesets_RestrictParticles() && !ISPAUSED && !gl_no24bit.integer && !scripted_impact) {
				trace_t	trace;
				trace = PM_TraceLine (org, b->end);
				if (trace.fraction < 1) {
					VectorCopy(trace.endpos, furthest_sparks);
					sparks = true;
				}
			}
		}

		if (sparks) {
			SparkGen(furthest_sparks, amf_lightning_color.color, (int)(3 * amf_lightning_sparks.value), amf_lightning_sparks_size.value, 0.25);
		}
	}
}

static void CL_UpdateExplosions(void)
{
	int f, numframes;
	double progress;
	explosion_t	*ex, *next, *hnode;
	entity_t ent;

	memset (&ent, 0, sizeof(entity_t));
	ent.colormap = vid.colormap;

	hnode = &cl_explosions_headnode;
	for (ex = hnode->next; ex != hnode; ex = next) {
		next = ex->next;
		progress = ex->framerate * (cl.time - ex->start);
		numframes = ex->numframes ? ex->numframes : ex->model->numframes - ex->firstframe;

		if (progress >= numframes) {
			CL_FreeExplosion (ex);
			continue;
		}
		f = progress;

		VectorCopy (ex->origin, ent.origin);
		ent.model = ex->model;
		ent.frame = ex->firstframe + f;
		if (ex->fade) {
			// Blends in from the previous frame, and fades from 1 towards 0, which is opaque.
			ent.oldframe = f ? ent.frame - 1 : ent.frame;
			ent.framelerp = progress - f;
			ent.alpha = 1 - progress / numframes;
		}
		else {
			ent.oldframe = 0;
			ent.framelerp = 0;
			ent.alpha = 0;
		}

		CL_AddEntity (&ent);
	}
}

void CL_UpdateTEnts (void)
{
	CL_UpdateBeams();
	CL_UpdateExplosions();
}

