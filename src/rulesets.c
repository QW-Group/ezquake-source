/*
Copyright (C) 2001-2002 A Nourai
Copyright (C) 2015 ezQuake team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the included (GNU.txt) GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
*/

#include "quakedef.h"
#include "gl_model.h"
#include "rulesets.h"
#include "input.h"
#include "qsound.h"
#include "fmod.h"
#include "vx_stuff.h"
#include "menuqc.h"

/* FIXME: Figure out a nicer way to do all this */

static void Rulesets_OnChange_ruleset (cvar_t *var, char *value, qbool *cancel);

typedef struct rulesetDef_s {
	ruleset_t ruleset;
	float maxfps;
	qbool restrictTriggers;
	qbool restrictPacket;
	qbool restrictParticles;
	qbool restrictPlay;
	qbool restrictLogging;
	qbool restrictRollAngle;
	qbool restrictIPC;
	qbool restrictExec;
	qbool restrictIf;
	qbool restrictSet;
	qbool restrictSetCalc;
	qbool restrictSetEval;
	qbool restrictSetEx;
} rulesetDef_t;

static rulesetDef_t rulesetDef = {
	rs_default,    // ruleset
	72.0,          // maxfps
	false,         // restrict triggers
	false,         // restrict /packet command
	false,         // restrict particles
	false,         // restrict sound
	false,         // restrict logging
	false,         // restrict rollangle
	false,         // restrict IPC
	false,         // restrict /exec command
	false,         // restrict /if and /if_exists commands
	false,         // restrict /set command
	false,         // restrict /set_calc command
	false,         // restrict /set_eval command
	false          // restrict /set_ex command
};

cvar_t ruleset = {"ruleset", "default", 0, Rulesets_OnChange_ruleset};

qbool Rulesets_IsConservative(void)
{
	return rulesetDef.ruleset == rs_conservative;
}

qbool Rulesets_AllowAssetReplacement(const char *path)
{
	return !Rulesets_IsConservative() || !FMod_FindDefaultAsset(path);
}

qbool RuleSets_DisallowExternalTexture(struct model_s *mod)
{
	switch (mod->modhint) {
		case MOD_EYES:
			return true;
		case MOD_BACKPACK:
			return rulesetDef.ruleset == rs_smackdown || rulesetDef.ruleset == rs_qcon || rulesetDef.ruleset == rs_smackdrive;
		default:
			return false;
	}
}

qbool RuleSets_DisallowSimpleTexture(model_t* mod)
{
	switch (mod->modhint) {
		case MOD_EYES:
		case MOD_PLAYER:
		case MOD_SENTRYGUN: // tf
		case MOD_DETPACK:   // tf
			return true; // no replacement allowed

		case MOD_BACKPACK:
			// Now allowed in Thunderdome...
			return rulesetDef.ruleset == rs_smackdown || rulesetDef.ruleset == rs_qcon || rulesetDef.ruleset == rs_smackdrive;

		default:
			return false; // replacement always allowed
	}
}

// for models (gl_outline 1 and 3)
qbool RuleSets_DisallowModelOutline(struct model_s *mod)
{
	if (rulesetDef.ruleset == rs_conservative) {
		return true;
	}
	if (mod == NULL) {
		// World model - only allow in default ruleset, cheats enabled
		return !(r_refdef2.allow_cheats && rulesetDef.ruleset == rs_default);
	}

	switch (mod->modhint) {
		case MOD_EYES:
		case MOD_THUNDERBOLT:
			return true;
		case MOD_BACKPACK:
			return !cls.demoplayback && (rulesetDef.ruleset == rs_qcon || rulesetDef.ruleset == rs_smackdown || rulesetDef.ruleset == rs_smackdrive);
		default:
			// return to just rs_qcon once backface outlining tested
//			return !cls.demoplayback && (rulesetDef.ruleset == rs_qcon || rulesetDef.ruleset == rs_smackdown || rulesetDef.ruleset == rs_smackdrive);
			return !cls.demoplayback && (rulesetDef.ruleset == rs_qcon);
	}
}

// gl_outline_scale_model
// 0-1 for smackdown and qcon, 0-5 for others
float RuleSets_ModelOutlineScale(void) {
	extern cvar_t gl_outline_scale_model;
	switch(rulesetDef.ruleset) {
		case rs_smackdown:
		case rs_smackdrive:
		case rs_qcon:
			return bound(0.0f, gl_outline_scale_model.value, 1.0f);
		default:
			return bound(0.0f, gl_outline_scale_model.value, 5.0f);
	}
}

// for edges (gl_outline 2 and 3)
qbool RuleSets_AllowEdgeOutline(void)
{
	switch(rulesetDef.ruleset) {
		case rs_conservative:
		case rs_qcon:
			return false;
		default:
			return true;
	}
}

qbool Rulesets_AllowHealthVignette(void)
{
	// QTV streams use demo playback, including when a competitive ruleset is selected.
	return rulesetDef.ruleset == rs_default || cl.spectator || cls.demoplayback;
}

qbool Rulesets_AllowTimerefresh(void)
{
	switch(rulesetDef.ruleset) {
		case rs_conservative:
		case rs_smackdown:
		case rs_smackdrive:
		case rs_thunderdome:
		case rs_qcon:
			return (cl.standby || cl.spectator || cls.demoplayback);
		default:
			return true;
	}
}

qbool Rulesets_AllowNoShadows(void)
{
	switch(rulesetDef.ruleset) {
		case rs_mtfl:
		case rs_conservative:
		case rs_smackdown:
		case rs_smackdrive:
		case rs_thunderdome:
		case rs_qcon:
			return false;
		default:
			return true;
	}
}

qbool Rulesets_AllowAlternateModel (const char* modelName)
{
	switch(rulesetDef.ruleset) {
	case rs_conservative:
		return false;
	case rs_qcon:
		if (! strcmp (modelName, "progs/player.mdl"))
			return false;
		return true;
	default:
		return true;
	}
}

float Rulesets_MaxFPS(void)
{
	return rulesetDef.maxfps;
}

qbool Rulesets_RestrictTriggers(void)
{
	return rulesetDef.restrictTriggers;
}

qbool Rulesets_RestrictPlay(const char* name)
{
	if (!rulesetDef.restrictPlay) {
		return false;
	}

	if (cls.state == ca_active && (cl.spectator || cls.demoplayback || cl.standby)) {
		return false;
	}

	if (name == NULL || cbuf_current != &cbuf_svc) {
		return true;
	}

	if (strstr(name, "ktsound")) {
		return true;
	}

	return false;
}

qbool Rulesets_RestrictPacket(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictPacket;
}

qbool Rulesets_RestrictParticles(void)
{
	return !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictParticles && !r_refdef2.allow_cheats;
}

qbool Rulesets_RestrictIPC(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictIPC && cls.server_adr.type != NA_LOOPBACK;;
}

qbool Rulesets_RestrictExec(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictExec && cls.server_adr.type != NA_LOOPBACK;
}

qbool Rulesets_RestrictIf(void)
{
	return rulesetDef.restrictIf;
}

qbool Rulesets_RestrictSet(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictSet;
}

qbool Rulesets_RestrictSetCalc(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictSetCalc;
}

qbool Rulesets_RestrictSetEval(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictSetEval;
}

qbool Rulesets_RestrictSetEx(void)
{
	return cls.state == ca_active && !cl.spectator && !cls.demoplayback && !cl.standby && rulesetDef.restrictSetEx;
}

qbool Rulesets_RestrictTCL(void)
{
	switch(rulesetDef.ruleset) {
		case rs_conservative:
		case rs_smackdown:
		case rs_smackdrive:
		case rs_thunderdome:
		case rs_qcon:
			return true;
		case rs_mtfl:
		default:
			return false;
	}
}

const char *Rulesets_Ruleset(void)
{
	switch(rulesetDef.ruleset) {
		case rs_mtfl:
			return "MTFL";
		case rs_smackdown:
			return "smackdown";
		case rs_thunderdome:
			return "thunderdome";
		case rs_qcon:
			return "qcon";
		case rs_smackdrive:
			return "smackdrive";
		case rs_conservative:
			return "conservative";
		default:
			return "default";
	}
}

static void Rulesets_Smackdown(qbool enable)
{
	extern cvar_t cl_independentPhysics, cl_c2spps;
	extern cvar_t cl_hud;
	extern cvar_t cl_rollalpha;
	extern cvar_t r_shiftbeam;
	extern cvar_t allow_scripts;
	extern cvar_t cl_iDrive;
	extern cvar_t cl_safestrafe;
	extern cvar_t scr_allowsnap;
	int i;

	locked_cvar_t disabled_cvars[] = {
		{&allow_scripts, "0"},  // disable movement scripting
		{&cl_iDrive, "0"},      // disable strafing aid
		{&cl_safestrafe, "0"},  // disable safestrafe
		{&cl_hud, "0"},         // allows you place any text on the screen & filter incoming messages (hud strings)
		{&cl_rollalpha, "20"},  // allows you to not dodge while seeing enemies dodging
		{&r_shiftbeam, "0"},    // perphaps some people would think this allows you to aim better (maybe should be added for demo playback and spectating only)
		{&scr_allowsnap, "1"}
	};

	if (enable) {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++) {
			Cvar_RulesetSet(disabled_cvars[i].var, disabled_cvars[i].value, 2);
			Cvar_Set(disabled_cvars[i].var, disabled_cvars[i].value);
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) | CVAR_ROM);
		}

		if (cl_independentPhysics.value) {
			Cvar_Set(&cl_c2spps, "0"); // people were complaining that player move is jerky with this. however this has not much to do with independent physics, but people are too paranoid about it
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) | CVAR_ROM);
		}

		rulesetDef.maxfps = 77;
		rulesetDef.restrictTriggers = true;
		rulesetDef.restrictPacket = true; // packet command could have been exploited for external timers
		rulesetDef.restrictParticles = true;
		rulesetDef.restrictLogging = true;
		rulesetDef.restrictRollAngle = true;
		rulesetDef.ruleset = rs_smackdown;
		rulesetDef.restrictIPC = true;
		rulesetDef.restrictExec = true;
		rulesetDef.restrictSetCalc = true;
		rulesetDef.restrictSetEval = true;
		rulesetDef.restrictSetEx = true;
		rulesetDef.restrictPlay = true;
	} else {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++)
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) & ~CVAR_ROM);

		if (cl_independentPhysics.value)
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) & ~CVAR_ROM);

		rulesetDef.maxfps = 72.0;
		rulesetDef.restrictTriggers = false;
		rulesetDef.restrictPacket = false;
		rulesetDef.restrictParticles = false;
		rulesetDef.restrictLogging = false;
		rulesetDef.restrictRollAngle = false;
		rulesetDef.ruleset = rs_default;
		rulesetDef.restrictIPC = false;
		rulesetDef.restrictExec = false;
		rulesetDef.restrictSetCalc = false;
		rulesetDef.restrictSetEval = false;
		rulesetDef.restrictSetEx = false;
		rulesetDef.restrictPlay = false;
	}
}

static void Rulesets_Qcon(qbool enable)
{
	extern cvar_t cl_independentPhysics, cl_c2spps;
	extern cvar_t cl_hud;
	extern cvar_t cl_rollalpha;
	extern cvar_t r_shiftbeam;
	extern cvar_t allow_scripts;
	extern cvar_t cl_iDrive;
	int i;

	locked_cvar_t disabled_cvars[] = {
		{&allow_scripts, "0"},  // disable movement scripting
		{&cl_iDrive, "0"},      // disable strafing aid
		{&cl_hud, "0"},         // allows you place any text on the screen & filter incoming messages (hud strings)
		{&cl_rollalpha, "20"},  // allows you to not dodge while seeing enemies dodging
		{&r_shiftbeam, "0"}     // perphaps some people would think this allows you to aim better (maybe should be added for demo playback and spectating only)
	};

	if (enable) {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++) {
			Cvar_RulesetSet(disabled_cvars[i].var, disabled_cvars[i].value, 2);
			Cvar_Set(disabled_cvars[i].var, disabled_cvars[i].value);
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) | CVAR_ROM);
		}

		if (cl_independentPhysics.value) {
			Cvar_Set(&cl_c2spps, "0"); // people were complaining that player move is jerky with this. however this has not much to do with independent physics, but people are too paranoid about it
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) | CVAR_ROM);
		}

		rulesetDef.maxfps = 77;
		rulesetDef.restrictTriggers = true;
		rulesetDef.restrictPacket = true; // packet command could have been exploited for external timers
		rulesetDef.restrictParticles = true;
		rulesetDef.restrictPlay = true;
		rulesetDef.restrictLogging = true;
		rulesetDef.restrictRollAngle = true;
		rulesetDef.ruleset = rs_qcon;
		rulesetDef.restrictIPC = true;
		rulesetDef.restrictExec = true;
		rulesetDef.restrictSetCalc = true;
		rulesetDef.restrictSetEval = true;
		rulesetDef.restrictSetEx = true;
	} else {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++)
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) & ~CVAR_ROM);

		if (cl_independentPhysics.value)
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) & ~CVAR_ROM);

		rulesetDef.maxfps = 72.0;
		rulesetDef.restrictTriggers = false;
		rulesetDef.restrictPacket = false;
		rulesetDef.restrictParticles = false;
		rulesetDef.restrictPlay = false;
		rulesetDef.restrictLogging = false;
		rulesetDef.restrictRollAngle = false;
		rulesetDef.ruleset = rs_default;
		rulesetDef.restrictIPC = false;
		rulesetDef.restrictExec = false;
		rulesetDef.restrictSetCalc = false;
		rulesetDef.restrictSetEval = false;
		rulesetDef.restrictSetEx = false;
	}
}
static void Rulesets_Thunderdome(qbool enable)
{
	extern cvar_t cl_independentPhysics, cl_c2spps;
	extern cvar_t cl_hud;
	extern cvar_t r_shiftbeam;
	extern cvar_t allow_scripts;
	extern cvar_t cl_iDrive;
	int i;

	locked_cvar_t disabled_cvars[] = {
		{&allow_scripts, "0"},  // disable movement scripting
		{&cl_iDrive, "0"},      // disable strafing aid
		{&cl_hud, "0"},         // allows you place any text on the screen & filter incoming messages (hud strings)
		{&r_shiftbeam, "0"}     // perphaps some people would think this allows you to aim better (maybe should be added for demo playback and spectating only)
	};

	if (enable) {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++) {
			Cvar_RulesetSet(disabled_cvars[i].var, disabled_cvars[i].value, 2);
			Cvar_Set(disabled_cvars[i].var, disabled_cvars[i].value);
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) | CVAR_ROM);
		}

		if (cl_independentPhysics.value) {
			Cvar_Set(&cl_c2spps, "0"); // people were complaining that player move is jerky with this. however this has not much to do with independent physics, but people are too paranoid about it
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) | CVAR_ROM);
		}

		rulesetDef.maxfps = 77;
		rulesetDef.restrictTriggers = true;
		rulesetDef.restrictPacket = true; // packet command could have been exploited for external timers
		rulesetDef.restrictParticles = false;
		rulesetDef.restrictLogging = true;
		rulesetDef.restrictRollAngle = true;
		rulesetDef.ruleset = rs_thunderdome;
		rulesetDef.restrictIPC = true;
		rulesetDef.restrictExec = true;
		rulesetDef.restrictSetCalc = true;
		rulesetDef.restrictSetEval = true;
		rulesetDef.restrictSetEx = true;
		rulesetDef.restrictPlay = true;
	} else {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++)
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) & ~CVAR_ROM);

		if (cl_independentPhysics.value)
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) & ~CVAR_ROM);

		rulesetDef.maxfps = 72.0;
		rulesetDef.restrictTriggers = false;
		rulesetDef.restrictPacket = false;
		rulesetDef.restrictParticles = false;
		rulesetDef.restrictLogging = false;
		rulesetDef.restrictRollAngle = false;
		rulesetDef.ruleset = rs_default;
		rulesetDef.restrictIPC = false;
		rulesetDef.restrictExec = false;
		rulesetDef.restrictSetCalc = false;
		rulesetDef.restrictSetEval = false;
		rulesetDef.restrictSetEx = false;
		rulesetDef.restrictPlay = false;
	}
}
static void Rulesets_MTFL(qbool enable)
{
	/* TODO:
	   f_flashout trigger
	   block all other ways to made textures flat(simple)
	   ?disable external textures for detpacks, grenades, sentry, disp, etc?
	 */
	extern cvar_t cl_c2spps, r_fullbrightSkins;
	extern cvar_t amf_detpacklights;
	extern cvar_t gl_picmip, gl_max_size, r_drawflat;
	extern cvar_t vid_software_palette;
	extern cvar_t gl_textureless;

	int i = 0;

	locked_cvar_t disabled_cvars[] = {
		{&r_drawflat, "0"},
		{&amf_detpacklights, "0"},
		{&gl_textureless, "0"},
		{&r_fullbrightSkins, "0"},
		{&vid_software_palette, "1"},
		{&cl_c2spps, "0"},
	};

	limited_cvar_max_t limited_max_cvars[] = {
		{&gl_picmip, "3"},
	};

	limited_cvar_min_t limited_min_cvars[] = {
		{&gl_max_size, "512"},
	};

	if (enable) {
		for (; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++) {
			Cvar_RulesetSet(disabled_cvars[i].var, disabled_cvars[i].value, 2);
			Cvar_Set(disabled_cvars[i].var, disabled_cvars[i].value);
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) | CVAR_ROM);
		}

		for (i = 0; i < (sizeof(limited_max_cvars) / sizeof(limited_max_cvars[0])); i++) {
			Cvar_RulesetSet(limited_max_cvars[i].var, limited_max_cvars[i].maxrulesetvalue, 1);
			Cvar_SetFlags(limited_max_cvars[i].var, Cvar_GetFlags(limited_max_cvars[i].var) | CVAR_RULESET_MAX);
		}

		for (i = 0; i < (sizeof(limited_min_cvars) / sizeof(limited_min_cvars[0])); i++) {
			Cvar_RulesetSet(limited_min_cvars[i].var, limited_min_cvars[i].minrulesetvalue, 0);
			Cvar_SetFlags(limited_min_cvars[i].var, Cvar_GetFlags(limited_min_cvars[i].var) | CVAR_RULESET_MIN);
		}

		rulesetDef.restrictRollAngle = false;
		rulesetDef.ruleset = rs_mtfl;
	} else {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++)
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) & ~CVAR_ROM);

		for (i = 0; i < (sizeof(limited_max_cvars) / sizeof(limited_max_cvars[0])); i++)
			Cvar_SetFlags(limited_max_cvars[i].var, Cvar_GetFlags(limited_max_cvars[i].var) & ~CVAR_RULESET_MAX);

		for (i = 0; i < (sizeof(limited_min_cvars) / sizeof(limited_min_cvars[0])); i++)
			Cvar_SetFlags(limited_min_cvars[i].var, Cvar_GetFlags(limited_min_cvars[i].var) & ~CVAR_RULESET_MIN);

		rulesetDef.ruleset = rs_default;
		rulesetDef.restrictRollAngle = false;
	}
}

static void Rulesets_Smackdrive(qbool enable)
{
	extern cvar_t cl_independentPhysics, cl_c2spps;
	extern cvar_t cl_hud;
	extern cvar_t cl_rollalpha;
	extern cvar_t r_shiftbeam;
	extern cvar_t allow_scripts;
	extern cvar_t scr_allowsnap;
	int i;

	locked_cvar_t disabled_cvars[] = {
		{&allow_scripts, "0"},  // disable movement scripting
		{&cl_hud, "0"},         // allows you place any text on the screen & filter incoming messages (hud strings)
		{&cl_rollalpha, "20"},  // allows you to not dodge while seeing enemies dodging
		{&r_shiftbeam, "0"},    // perphaps some people would think this allows you to aim better (maybe should be added for demo playback and spectating only)
		{&scr_allowsnap, "1"}
	};

	if (enable) {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++) {
			Cvar_RulesetSet(disabled_cvars[i].var, disabled_cvars[i].value, 2);
			Cvar_Set(disabled_cvars[i].var, disabled_cvars[i].value);
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) | CVAR_ROM);
		}

		if (cl_independentPhysics.value) {
			Cvar_Set(&cl_c2spps, "0"); // people were complaining that player move is jerky with this. however this has not much to do with independent physics, but people are too paranoid about it
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) | CVAR_ROM);
		}

		rulesetDef.maxfps = 77;
		rulesetDef.restrictTriggers = true;
		rulesetDef.restrictPacket = true; // packet command could have been exploited for external timers
		rulesetDef.restrictParticles = true;
		rulesetDef.restrictLogging = true;
		rulesetDef.restrictRollAngle = true;
		rulesetDef.ruleset = rs_smackdrive;
		rulesetDef.restrictIPC = true;
		rulesetDef.restrictExec = true;
		rulesetDef.restrictSetCalc = true;
		rulesetDef.restrictSetEval = true;
		rulesetDef.restrictSetEx = true;
		rulesetDef.restrictPlay = true;
	} else {
		for (i = 0; i < (sizeof(disabled_cvars) / sizeof(disabled_cvars[0])); i++)
			Cvar_SetFlags(disabled_cvars[i].var, Cvar_GetFlags(disabled_cvars[i].var) & ~CVAR_ROM);

		if (cl_independentPhysics.value)
			Cvar_SetFlags(&cl_c2spps, Cvar_GetFlags(&cl_c2spps) & ~CVAR_ROM);

		rulesetDef.maxfps = 72.0;
		rulesetDef.restrictTriggers = false;
		rulesetDef.restrictPacket = false;
		rulesetDef.restrictParticles = false;
		rulesetDef.restrictLogging = false;
		rulesetDef.restrictRollAngle = false;
		rulesetDef.ruleset = rs_default;
		rulesetDef.restrictIPC = false;
		rulesetDef.restrictExec = false;
		rulesetDef.restrictSetCalc = false;
		rulesetDef.restrictSetEval = false;
		rulesetDef.restrictSetEx = false;
		rulesetDef.restrictPlay = false;
	}
}

static void Rulesets_Conservative(qbool enable)
{
	extern cvar_t cl_independentPhysics, cl_c2spps, allow_scripts;
	extern cvar_t cl_iDrive, cl_safestrafe, cl_safestrafe_print;
	extern cvar_t cl_hud, cl_rollalpha, r_shiftbeam, scr_allowsnap;
	extern cvar_t gl_shaftlight, r_drawflat, gl_textureless, gl_simpleitems, r_drawvweps;
	extern cvar_t gl_outline, gl_powerupshells, r_fastsky, r_fastturb;
	extern cvar_t r_explosionlightcolor;

	static const locked_cvar_t locked[] = {
		// Input and client settings
		{ &allow_scripts, "0" },
		{ &allow_rocketjump_scripts, "0" },
		{ &cl_iDrive, "0" },
		{ &cl_safestrafe, "0" },
		{ &cl_safestrafe_print, "0" },
		{ &cl_hud, "0" },
		{ &cl_rollalpha, "20" },
		{ &scr_allowsnap, "1" },
		{ &cl_c2spps, "0" },

		// Lightning and projectiles
		{ &r_shiftbeam, "0" },
		{ &cl_fakeshaft, "0" },
		{ &r_shaftalpha, "1" },
		{ &gl_shaftlight, "1" },
		{ &amf_lightning, "0" },
		{ &amf_lightning_sparks, "0" },
		{ &r_rocketlightcolor, "0" },
		{ &r_explosionlightcolor, "0" },
		{ &amf_nailtrail, "0" },
		{ &amf_hiderockets, "0" },
		{ &amf_hidenails, "0" },

		// World and model rendering
		{ &r_fastsky, "0" },
		{ &r_fastturb, "0" },
		{ &r_drawflat, "0" },
		{ &gl_textureless, "0" },
		{ &gl_simpleitems, "0" },
		{ &r_drawvweps, "0" },
		{ &gl_outline, "0" },
		{ &gl_powerupshells, "0" }
	};
	static char *previous[ARRAY_LEN(locked)];
	size_t i;

	rulesetDef.ruleset = enable ? rs_conservative : rs_default;
	rulesetDef.maxfps = enable ? 77 : 72;
	rulesetDef.restrictTriggers = enable;
	rulesetDef.restrictPacket = enable;
	rulesetDef.restrictParticles = enable;
	rulesetDef.restrictLogging = enable;
	rulesetDef.restrictRollAngle = enable;
	rulesetDef.restrictIPC = enable;
	rulesetDef.restrictExec = enable;
	rulesetDef.restrictIf = enable;
	rulesetDef.restrictSet = enable;
	rulesetDef.restrictSetCalc = enable;
	rulesetDef.restrictSetEval = enable;
	rulesetDef.restrictSetEx = enable;
	rulesetDef.restrictPlay = enable;

	for (i = 0; i < ARRAY_LEN(locked); ++i) {
		cvar_t *var = locked[i].var;

		if (enable) {
			// Some enhanced particle cvars are registered only when their assets exist.
			if (Cvar_Find(var->name) != var || (var == &cl_c2spps && !cl_independentPhysics.value)) {
				continue;
			}

			previous[i] = Q_strdup(var->string);
			Cvar_RulesetSet(var, locked[i].value, 2);
			Cvar_Set(var, locked[i].value);
			Cvar_SetFlags(var, Cvar_GetFlags(var) | CVAR_ROM);
		}
		else if (previous[i]) {
			Cvar_SetFlags(var, Cvar_GetFlags(var) & ~CVAR_ROM);
			Cvar_Set(var, previous[i]);
			Q_free(previous[i]);
		}
	}
}

static void Rulesets_Default(void)
{
	rulesetDef.ruleset = rs_default;
}

// Conservative must verify the palette and other assets loaded before Rulesets_Init.
void Rulesets_SelectInitial(void)
{
	int i = COM_CheckParm(cmdline_param_client_ruleset);
	const char *name = i && i + 1 < COM_Argc() ? COM_Argv(i + 1) : Cvar_String("ruleset");

	if (!strcasecmp(name, "conservative")) {
		rulesetDef.ruleset = rs_conservative;
		rulesetDef.restrictIf = true;
	}
}

void Rulesets_Init(void)
{
	int temp;

	Cvar_SetCurrentGroup(CVAR_GROUP_USERINFO);
	Cvar_Register(&ruleset);

	if (Rulesets_IsConservative()) {
		Cvar_Set(&ruleset, "conservative");
		return;
	}

	if ((temp = COM_CheckParm(cmdline_param_client_ruleset)) && temp + 1 < COM_Argc()) {
		if (!strcasecmp(COM_Argv(temp + 1), "smackdown")) {
			Cvar_Set(&ruleset, "smackdown");
			return;
		} else if (!strcasecmp(COM_Argv(temp + 1), "thunderdome")) {
			Cvar_Set(&ruleset, "thunderdome");
			return;
		} else if (!strcasecmp(COM_Argv(temp + 1), "mtfl")) {
			Cvar_Set(&ruleset, "mtfl");
			return;
		} else if (!strcasecmp(COM_Argv(temp + 1), "qcon")) {
			Cvar_Set(&ruleset, "qcon");
			return;
		} else if (!strcasecmp(COM_Argv(temp + 1), "smackdrive")) {
			Cvar_Set(&ruleset, "smackdrive");
			return;
		} else if (!strcasecmp(COM_Argv(temp + 1), "default")){
			Cvar_Set(&ruleset, "default");
			return;
		} else {
			Cvar_Set(&ruleset, "default");
			return;
		}
	}
}

void Rulesets_OnChange_indphys(cvar_t *var, char *value, qbool *cancel)
{
	if (cls.state != ca_disconnected) {
		Com_Printf("%s can be changed only when disconnected\n", var->name);
		*cancel = true;
	}
	else *cancel = false;
}

void Rulesets_OnChange_r_fullbrightSkins(cvar_t *var, char *value, qbool *cancel)
{
	char *fbs;
	qbool fbskins_policy = (cls.demoplayback || cl.spectator) ? 1 :
		*(fbs = Info_ValueForKey(cl.serverinfo, "fbskins")) ? bound(0, Q_atof(fbs), 1) :
		cl.teamfortress ? 0 : 1;
	float fbskins = bound(0.0, Q_atof (value), fbskins_policy);

	if (!cl.spectator && cls.state != ca_disconnected) {
		if (fbskins > 0.0) {
			Cbuf_AddText(va("say all skins %d%% fullbright\n", (int) (fbskins * 100.0)));
		} else {
			Cbuf_AddText(va("say not using fullbright skins\n"));
		}
	}
}

void Rulesets_OnChange_allow_scripts (cvar_t *var, char *value, qbool *cancel)
{
	char *p;
	qbool progress;
	int val;

	p = Info_ValueForKey(cl.serverinfo, "status");
	progress = (strstr (p, "left")) ? true : false;
	val = Q_atoi(value);

	if (cls.state >= ca_connected && progress && !cl.spectator) {
		Com_Printf ("%s changes are not allowed during the match.\n", var->name);
		*cancel = true;
		return;
	}

	IN_ClearProtectedKeys ();

	if (!cl.spectator && cls.state != ca_disconnected) {
		if (val < 1) {
			Cbuf_AddText("say not using scripts\n");
		} else if (val < 2) {
			Cbuf_AddText("say using simple scripts\n");
		} else {
			Cbuf_AddText("say using advanced scripts\n");
		}
	}
}

void Rulesets_OnChange_cl_delay_packet(cvar_t *var, char *value, qbool *cancel)
{
	int ival = Q_atoi(value);

	if (ival == var->integer) {
		// no change
		return;
	}

	if (var == &cl_delay_packet && (ival < 0 || ival > CL_MAX_PACKET_DELAY * 2)) {
		Com_Printf("%s must be between 0 and %d\n", var->name, CL_MAX_PACKET_DELAY * 2);
		*cancel = true;
		return;
	}

	if (var == &cl_delay_packet_dev && (ival < 0 || ival > CL_MAX_PACKET_DELAY_DEVIATION)) {
		Com_Printf("%s must be between 0 and %d\n", var->name, CL_MAX_PACKET_DELAY_DEVIATION);
		*cancel = true;
		return;
	}

	if (var == &cl_delay_packet_target && (ival < 0 || ival > CL_MAX_PACKET_DELAY_TARGET)) {
		Com_Printf("%s must be between 0 and %d\n", var->name, CL_MAX_PACKET_DELAY_TARGET);
		*cancel = true;
		return;
	}

	if (cls.state == ca_active) {
		if ((cl.standby) || (cl.teamfortress)) {
			char announce[128];
			int delay_target_ms = (var == &cl_delay_packet_target ? ival : cl_delay_packet_target.integer);
			int delay_deviation = (var == &cl_delay_packet_dev ? ival : cl_delay_packet_dev.integer);
			int delay_constant = (var == &cl_delay_packet ? ival : cl_delay_packet.integer);

			if (delay_target_ms) {
				snprintf(announce, sizeof(announce), "say delay packet: target ping %d ms (%dms dev)\n", delay_target_ms, delay_deviation);
			}
			else if (delay_constant) {
				snprintf(announce, sizeof(announce), "say delay packet: adding %d ms (%dms dev)\n", delay_constant, delay_deviation);
			}
			else {
				snprintf(announce, sizeof(announce), "say delay packet: off\n");
			}

			// allow in standby or teamfortress. For teamfortress, more often than not
			// People 1on1 without "match mode" and they may want to sync pings.
			Cbuf_AddText(announce);
		}
		else {
			// disallow during the match
			Com_Printf("%s changes are not allowed during the match\n", var->name);
			*cancel = true;
		}
	}
	else {
		// allow in not fully connected state
	}
}

void Rulesets_OnChange_cl_iDrive(cvar_t *var, char *value, qbool *cancel)
{
	int ival = Q_atoi(value);	// this is used in the code
	float fval = Q_atof(value); // this is used to check value validity

	if (ival == var->integer && fval == var->value) {
		// no change
		return;
	}

	if (fval != 0 && fval != 1) {
		Com_Printf("Invalid value for %s, use 0 or 1.\n", var->name);
		*cancel = true;
		return;
	}

	if (cls.state == ca_active) {
		if (cl.standby) {
			// allow in standby
			Cbuf_AddText(va("say side step aid (strafescript): %s\n", ival ? "on" : "off"));
		}
		else {
			// disallow during the match
			Com_Printf("%s changes are not allowed during the match\n", var->name);
			*cancel = true;
		}
	} else {
		// allow in not fully connected state
	}
}

void Rulesets_OnChange_cl_fakeshaft(cvar_t *var, char *value, qbool *cancel)
{
	float fakeshaft = Q_atof(value);


	if (!cl.spectator && cls.state != ca_disconnected) {
		if (fakeshaft == 2)
			Cbuf_AddText("say fakeshaft 2 (emulation of fakeshaft 0 for servers with antilag feature)\n");
		else if (fakeshaft > 0.999)
			Cbuf_AddText("say fakeshaft on\n");
		else if (fakeshaft < 0.001)
			Cbuf_AddText("say fakeshaft off\n");
		else
			Cbuf_AddText(va("say fakeshaft %.1f%%\n", fakeshaft * 100.0));
	}
}

static qbool rulesets_reload_pending;

static void Rulesets_ReloadAssets(void)
{
	// The call of menu.dat that changed the ruleset may still hold the pics and models freed here.
	if (MenuQC_Running()) {
		rulesets_reload_pending = true;
		return;
	}
	rulesets_reload_pending = false;

	// A disconnected client can still reference models from the last map. A map that loaded
	// since the change keeps its lists, and its models are read again below.
	if (cls.state == ca_disconnected) {
		cl.worldmodel = NULL;
		memset(cl.model_precache, 0, sizeof(cl.model_precache));
		memset(cl.vw_model_precache, 0, sizeof(cl.vw_model_precache));
		memset(cl_custommodels, 0, sizeof(cl_custommodels));
		Mod_ClearAll();
	}
	FMod_ClearChecks();
	S_FlushSoundCache();
	VID_ReloadRulesetAssets();
}

qbool Rulesets_ReloadPending(void)
{
	return rulesets_reload_pending;
}

void Rulesets_ReloadCheck(void)
{
	if (rulesets_reload_pending) {
		Rulesets_ReloadAssets();
	}
}

static void Rulesets_OnChange_ruleset(cvar_t *var, char *value, qbool *cancel)
{
	extern void Cmd_ReInitAllMacro(void);
	qbool was_conservative = Rulesets_IsConservative();

	if (cls.state != ca_disconnected) {
		Com_Printf("%s can be changed only when disconnected\n", var->name);
		*cancel = true;
		return;
	}

	if (strncasecmp(value, "smackdown", sizeof("smackdown")) &&
			strncasecmp(value, "thunderdome", sizeof("thunderdome")) &&
			strncasecmp(value, "mtfl", sizeof("mtfl")) &&
			strncasecmp(value, "qcon", sizeof("qcon")) &&
			strncasecmp(value, "smackdrive", sizeof("smackdrive")) &&
			strncasecmp(value, "conservative", sizeof("conservative")) &&
			strncasecmp(value, "default", sizeof("default"))) {
		Com_Printf_State(PRINT_INFO, "Unknown ruleset \"%s\"\n", value);
		*cancel = true;
		return;
	}

	if (host_initialized && !strcasecmp(value, "conservative")) {
		if (was_conservative) {
			return;
		}
		if (!Draw_CheckConservativeAssets()) {
			*cancel = true;
			return;
		}
	}

	// All checks passed  so we can remove old ruleset and set a new one
	switch (rulesetDef.ruleset) {
		case rs_conservative:
			if (host_initialized) {
				Rulesets_Conservative(false);
			}
			break;
		case rs_mtfl:
			Rulesets_MTFL(false);
			break;
		case rs_smackdown:
			Rulesets_Smackdown(false);
			break;
		case rs_qcon:
			Rulesets_Qcon(false);
			break;
		case rs_thunderdome:
			Rulesets_Thunderdome(false);
			break;
		case rs_smackdrive:
			Rulesets_Smackdrive(false);
		case rs_default:
			break;
		default:
			break;
	}

	// we need to mark custom textures in the memory (like for backpack and eyes) to be reloaded again
	Cache_Flush();

	if (!strncasecmp(value, "smackdown", sizeof("smackdown"))) {
		Rulesets_Smackdown(true);
		Com_Printf_State(PRINT_OK, "Ruleset Smackdown initialized\n");
	} else if (!strncasecmp(value, "mtfl", sizeof("mtfl"))) {
		Rulesets_MTFL(true);
		Com_Printf_State(PRINT_OK, "Ruleset MTFL initialized\n");
	} else if (!strncasecmp(value, "thunderdome", sizeof("thunderdome"))) {
		Rulesets_Thunderdome(true);
		Com_Printf_State(PRINT_OK, "Ruleset Thunderdome initialized\n");
	} else if (!strncasecmp(value, "qcon", sizeof("qcon"))) {
		Rulesets_Qcon(true);
		Com_Printf_State(PRINT_OK, "Ruleset Qcon initialized\n");
	} else if (!strncasecmp(value, "smackdrive", sizeof("smackdrive"))) {
		Rulesets_Smackdrive(true);
		Com_Printf_State(PRINT_OK, "Ruleset Smackdrive initialized\n");
	} else if (!strncasecmp(value, "conservative", sizeof("conservative"))) {
		Rulesets_Conservative(true);
		Com_Printf_State(PRINT_OK, "Ruleset conservative initialized\n");
	} else if (!strncasecmp(value, "default", sizeof("default"))) {
		Rulesets_Default();
		Com_Printf_State(PRINT_OK, "Ruleset default initialized\n");
	} else {
		Sys_Error("OnChange_ruleset: WTF?\n");
		// this will never happen
		*cancel = true;
		return;
	}

	if (host_initialized && was_conservative != Rulesets_IsConservative()) {
		Rulesets_ReloadAssets();
	}

	Cmd_ReInitAllMacro();
	IN_ClearProtectedKeys();
	Info_SetValueForStarKey(cls.userinfo, "*rsn", value, MAX_INFO_STRING);
}

int Rulesets_MaxSequentialWaitCommands(void)
{
	switch (rulesetDef.ruleset) {
	case rs_qcon:
		return 10;
	default:
		return 32768;
	}
}

qbool Ruleset_BlockHudPicChange(void)
{
	switch (rulesetDef.ruleset) {
	case rs_qcon:
	case rs_conservative:
	case rs_smackdown:
	case rs_smackdrive:
	case rs_thunderdome:
		return cls.state != ca_disconnected && !(cl.standby || cl.spectator || cls.demoplayback);
	default:
		return false;
	}
}

qbool Ruleset_AllowPolygonOffset(entity_t* ent)
{
	switch (rulesetDef.ruleset) {
	case rs_qcon:
		return false;
	case rs_default:
		return true;
	default:
		return ent->model && ent->model->isworldmodel;
	}
}

// Not technically ruleset-based but limits functionaly for similar reasons...
qbool Ruleset_IsLumaAllowed(struct model_s *mod)
{
	switch (mod->modhint)
	{
	case MOD_EYES:
	case MOD_BACKPACK:
	case MOD_PLAYER:

	case MOD_SENTRYGUN: // tf
	case MOD_DETPACK:   // tf

		return false; // no luma for such models

	default:

		return true; // luma allowed
	}
}

qbool Rulesets_ToggleWhenFlashed(void)
{
	return rulesetDef.ruleset == rs_mtfl;
}

qbool Rulesets_FullbrightModel(struct model_s* model)
{
	extern cvar_t gl_fb_models;
	qbool protected_model = (model->modhint == MOD_EYES || model->modhint == MOD_BACKPACK) && rulesetDef.ruleset != rs_default;
	qbool fb_requested = gl_fb_models.integer == 1 && model->modhint != MOD_GIB && model->modhint != MOD_VMODEL && !Ruleset_IsLocalSinglePlayerGame();

	return !Rulesets_IsConservative() && !protected_model && fb_requested;
}

const char* Ruleset_BlockPlayerCountMacros(void)
{
	if (rulesetDef.ruleset == rs_mtfl) {
		return BANNED_BY_MTFL;
	}
	return NULL;
}

qbool Ruleset_AllowPowerupShell(model_t* model)
{
	// always allow powerupshells for specs or demos.
	// do not allow powerupshells for eyes in other cases
	extern cvar_t gl_powerupshells;

	return (bound(0, gl_powerupshells.value, 1) && ((cls.demoplayback || cl.spectator) || model->modhint != MOD_EYES));
}

qbool Ruleset_CanLogConsole(void)
{
	return cls.demoplayback || cls.state != ca_active || cl.standby || cl.countdown || !rulesetDef.restrictLogging;
}

float Ruleset_RollAngle(void)
{
	extern cvar_t cl_rollangle;

	if (cls.demoplayback || cl.spectator || !rulesetDef.restrictRollAngle) {
		return fabs(cl_rollangle.value);
	}

	return bound(0.0f, cl_rollangle.value, 5.0f);
}

#ifndef CLIENTONLY
extern cvar_t     maxclients;
qbool Ruleset_IsLocalSinglePlayerGame(void)
{
	return com_serveractive && cls.state == ca_active && !cl.deathmatch && maxclients.integer == 1;
}
#endif
