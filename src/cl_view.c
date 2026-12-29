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
#include "vx_stuff.h"
#include "gl_model.h"
#include "teamplay.h"
#include "rulesets.h"
#include "utils.h"
#include "hud.h"
#include "hud_common.h"
#include "mvd_utils.h"
#include "r_matrix.h"
#include "pmove.h"
#include "csqc_client.h"

#include "r_local.h"
#include "r_draw.h"
#include "r_renderer.h"
#include "r_brushmodel.h"

/*
The view is allowed to move slightly from its true position for bobbing,
but if it exceeds 8 pixels linear distance (spherical, not box), the list of
entities sent from the server may not include everything in the pvs, especially
when crossing a water boudnary.
*/

static cvar_t cl_bob      = { "cl_bob",      "0"   };
static cvar_t cl_bobcycle = { "cl_bobcycle", "0.0" };
static cvar_t cl_bobup    = { "cl_bobup",    "0.0" };
static cvar_t cl_bobhead  = { "cl_bobhead",  "0"   };

cvar_t	cl_rollspeed = {"cl_rollspeed", "200"};
cvar_t	cl_rollangle = {"cl_rollangle", "0"};
cvar_t	cl_rollalpha = {"cl_rollalpha", "20"};
cvar_t	v_kicktime = {"v_kicktime", "0.0"};
cvar_t	v_kickroll = {"v_kickroll", "0.0"};
cvar_t	v_kickpitch = {"v_kickpitch", "0.0"};
cvar_t	v_gunkick = {"v_gunkick", "0"};
cvar_t	v_viewheight = {"v_viewheight", "0"};

cvar_t	cl_drawgun = {"r_drawviewmodel", "1"};
cvar_t	cl_drawgun_invisible = {"r_drawviewmodel_invisible", "0"};
cvar_t  r_nearclip = {"r_nearclip", "2", CVAR_RULESET_MAX | CVAR_RULESET_MIN, NULL, R_MINIMUM_NEARCLIP, R_MAXIMUM_FARCLIP, R_MINIMUM_NEARCLIP };
cvar_t	r_viewmodelsize = {"r_viewmodelSize", "1"};
cvar_t	r_viewmodeloffset = {"r_viewmodeloffset", ""};
cvar_t  r_viewpreselgun = {"r_viewpreselgun", "0"};
cvar_t	r_viewlastfired = {"r_viewmodellastfired", "0"};

void Change_v_idle (cvar_t *var, char *value, qbool *cancel);
cvar_t	v_iyaw_cycle = {"v_iyaw_cycle", "2", 0, Change_v_idle};
cvar_t	v_iroll_cycle = {"v_iroll_cycle", "0.5", 0, Change_v_idle};
cvar_t	v_ipitch_cycle = {"v_ipitch_cycle", "1", 0, Change_v_idle};
cvar_t	v_iyaw_level = {"v_iyaw_level", "0.3", 0, Change_v_idle};
cvar_t	v_iroll_level = {"v_iroll_level", "0.1", 0, Change_v_idle};
cvar_t	v_ipitch_level = {"v_ipitch_level", "0.3", 0, Change_v_idle};
cvar_t	v_idlescale = {"v_idlescale", "0", 0, Change_v_idle};

cvar_t	crosshair = {"crosshair", "4",};
cvar_t	crosshaircolor = {"crosshaircolor", "255 0 0", CVAR_COLOR};
cvar_t	crosshairsize	= {"crosshairsize", "1"};
cvar_t  cl_crossx = {"cl_crossx", "0"};
cvar_t  cl_crossy = {"cl_crossy", "0"};

// QW262: less flash grenade effect in demos
cvar_t cl_demoplay_flash       = { "cl_demoplay_flash",      "0.33" };

cvar_t v_contentblend          = { "v_contentblend",         "0.2" };
cvar_t v_damagecshift          = { "v_damagecshift",         "0.2" };
static cvar_t v_deathcshift = { "v_deathcshift", "0.2" };
static cvar_t v_healthvignette = { "v_healthvignette", "0" };
static cvar_t v_healthvignette_width = { "v_healthvignette_width", "5" };
static cvar_t v_healthvignette_alpha = { "v_healthvignette_alpha", "0.5" };
static cvar_t v_healthvignette_pulse = { "v_healthvignette_pulse", "1" };
cvar_t v_quadcshift            = { "v_quadcshift",           "0.5" };
cvar_t v_suitcshift            = { "v_suitcshift",           "0.5" };
cvar_t v_ringcshift            = { "v_ringcshift",           "0.5" };
cvar_t v_pentcshift            = { "v_pentcshift",           "0.5" };
cvar_t v_dlightcshift          = { "v_dlightcshift",         "1" };
cvar_t v_dlightcolor           = { "v_dlightcolor",          "1" };
cvar_t v_dlightcshiftpercent   = { "v_dlightcshiftpercent",  "0.5" };

cvar_t v_bonusflash            = { "cl_bonusflash",          "0" };

float	v_dmg_time, v_dmg_roll, v_dmg_pitch;

frame_t			*view_frame;
player_state_t	view_message;

void Change_v_idle (cvar_t *var, char *value, qbool *cancel) {
	// Don't allow cheating in TF
	*cancel = (cl.teamfortress && cls.state >= ca_connected && cbuf_current != &cbuf_svc);
}

float V_CalcRoll (vec3_t angles, vec3_t velocity) {
	vec3_t right;
	float sign, side;

	AngleVectors (angles, NULL, right, NULL);
	side = DotProduct (velocity, right);
	sign = side < 0 ? -1 : 1;
	side = fabs(side);

	side = (side < cl_rollspeed.value) ? side * Ruleset_RollAngle() / cl_rollspeed.value : Ruleset_RollAngle();

	if (side > 45)
		side = 45;

	return side * sign;
	
}

// Smoothing state the first-person view carries from one frame to the next.
typedef struct {
	double bobtime;
	float bob;
	float rollangle;
} v_viewstate_t;

static v_viewstate_t v_engineview;

static float V_CalcBob (v_viewstate_t *state, vec3_t velocity, qbool onground) {
	float cycle;
	
	if (cl.spectator)
		return 0;

	if (!onground)
		return state->bob;		// just use old value

	if (cl_bobcycle.value <= 0)	
		return 0;

	state->bobtime += cls.frametime;
	cycle = state->bobtime - (int) (state->bobtime / cl_bobcycle.value) * cl_bobcycle.value;
	cycle /= cl_bobcycle.value;
	if (cycle < cl_bobup.value)
		cycle = M_PI * cycle / cl_bobup.value;
	else
		cycle = M_PI + M_PI * (cycle - cl_bobup.value) / (1.0 - cl_bobup.value);

	// bob is proportional to simulated velocity in the xy plane
	// (don't count Z, or jumping messes it up)
	state->bob = sqrt(velocity[0] * velocity[0] + velocity[1] * velocity[1]) * cl_bob.value;
	state->bob = state->bob * 0.3 + state->bob * 0.7 * sin(cycle);
	state->bob = bound (-7, state->bob, 4);
	return state->bob;
}

//=============================================================================

cvar_t	v_centermove = {"v_centermove", "0.15"};
cvar_t	v_centerspeed = {"v_centerspeed","500"};

void Force_Centerview_f (void)
{
	if (concussioned)
		return;

	cl.viewangles[PITCH] = 0;
}

void V_StartPitchDrift (void) {
	if (cl.laststop == cl.time)
		return;		// something else is keeping it from drifting

	if (cl.nodrift || !cl.pitchvel) {
		cl.pitchvel = v_centerspeed.value;
		cl.nodrift = false;
		cl.driftmove = 0;
	}
}

void V_StopPitchDrift (void) {
	cl.laststop = cl.time;
	cl.nodrift = true;
	cl.pitchvel = 0;
}

/*
Moves the client pitch angle towards cl.idealpitch sent by the server.

If the user is adjusting pitch manually, either with lookup/lookdown,
mlook and mouse, or klook and keyboard, pitch drifting is constantly stopped.

Drifting is enabled when the center view key is hit, mlook is released and
lookspring is non 0, or when 
*/
void V_DriftPitch (void) {
	float delta, move;

	if (!cl.onground || cls.demoplayback ) {
		cl.driftmove = cl.pitchvel = 0;
		return;
	}

// don't count small mouse motion
	if (cl.nodrift) {
		if (abs(cl.frames[(cls.netchan.outgoing_sequence-1)&UPDATE_MASK].cmd.forwardmove) < 200)
			cl.driftmove = 0;
		else
			cl.driftmove += cls.frametime;
	
		if ( cl.driftmove > v_centermove.value)
			V_StartPitchDrift ();

		return;
	}
	
	delta = 0 - cl.viewangles[PITCH];

	if (!delta) {
		cl.pitchvel = 0;
		return;
	}

	move = cls.frametime * cl.pitchvel;
	cl.pitchvel += cls.frametime * v_centerspeed.value;

	if (delta > 0) {
		if (move > delta) {
			cl.pitchvel = 0;
			move = delta;
		}
		cl.viewangles[PITCH] += move;
	} else if (delta < 0) {
		if (move > -delta) {
			cl.pitchvel = 0;
			move = -delta;
		}
		cl.viewangles[PITCH] -= move;
	}
}

/*
============================================================================== 
 						PALETTE FLASHES 
============================================================================== 
*/
 
cshift_t	cshift_empty = { {130,80,50}, 0 };
cshift_t	cshift_water = { {130,80,50}, 128 };
cshift_t	cshift_slime = { {0,25,5}, 150 };
cshift_t	cshift_lava = { {255,80,0}, 150 };

cvar_t		gl_cshiftpercent = {"gl_cshiftpercent", "100"};
float		v_blend[4];		// rgba 0.0 - 1.0
static void V_GammaChanged(cvar_t *var, char *value, qbool *cancel);
cvar_t		v_gamma = {"gl_gamma", "1.0", 0, V_GammaChanged};
cvar_t		v_contrast = {"gl_contrast", "1.0"};

void V_ParseDamage (void)
{
	int armor, blood, i;
	vec3_t from, forward, right;
	float side, count, fraction;

	armor = MSG_ReadByte ();
	blood = MSG_ReadByte ();
	for (i = 0; i < 3; i++)
		from[i] = MSG_ReadCoord ();

	if (cls.mvdplayback && cls.lastto >= 0 && cls.lastto < MAX_CLIENTS) {
		cl.players[cls.lastto].max_health_last_set = cls.demotime;
	}

	if (CL_Demo_SkipMessage(true))
		return;

	count = blood * 0.5 + armor * 0.5;
	if (count < 10)
		count = 10;

	cl.faceanimtime = cl.time + 0.2;		// put sbar face into pain frame

	// A nonzero return suppresses the color shift and view kick. Checked after
	// faceanim, before hurtblur/cshift.
	if (CSQC_Client_ParseDamage(armor, blood, from)) {
		return;
	}

	cl.hurtblur = cl.time + count / 24;		// use hurt motion blur.

	cl.cshifts[CSHIFT_DAMAGE].percent += 3*count;
	if (cl.cshifts[CSHIFT_DAMAGE].percent < 0)
		cl.cshifts[CSHIFT_DAMAGE].percent = 0;
	if (cl.cshifts[CSHIFT_DAMAGE].percent > 150)
		cl.cshifts[CSHIFT_DAMAGE].percent = 150;

	fraction = bound(0, v_damagecshift.value, 1);
	cl.cshifts[CSHIFT_DAMAGE].percent *= fraction;

	if (armor > blood) {
		cl.cshifts[CSHIFT_DAMAGE].destcolor[0] = 200;
		cl.cshifts[CSHIFT_DAMAGE].destcolor[1] = cl.cshifts[CSHIFT_DAMAGE].destcolor[2] = 100;
	} else if (armor) {
		cl.cshifts[CSHIFT_DAMAGE].destcolor[0] = 220;
		cl.cshifts[CSHIFT_DAMAGE].destcolor[1] = cl.cshifts[CSHIFT_DAMAGE].destcolor[2] = 50;
	} else {
		cl.cshifts[CSHIFT_DAMAGE].destcolor[0] = 255;
		cl.cshifts[CSHIFT_DAMAGE].destcolor[1] = cl.cshifts[CSHIFT_DAMAGE].destcolor[2] = 0;
	}

	// calculate view angle kicks
	VectorSubtract (from, cl.simorg, from);
	VectorNormalizeFast (from);

	AngleVectors (cl.simangles, forward, right, NULL);

	side = DotProduct (from, right);
	v_dmg_roll = count * side * v_kickroll.value;

	side = DotProduct (from, forward);
	v_dmg_pitch = count * side * v_kickpitch.value;

	v_dmg_time = v_kicktime.value;
}

// disconnect -->
qbool flashed = false; // it should be used for f_flashout tirgger
extern cvar_t v_gamma, v_contrast;
static qbool tf_flash_changing_gamma;

static void V_GammaChanged(cvar_t *var, char *value, qbool *cancel)
{
	extern cvar_t vid_software_palette;
	const char *palette;

	if (!host_everything_loaded || tf_flash_changing_gamma) {
		return;
	}

	palette = vid_software_palette.latchedString ? vid_software_palette.latchedString : vid_software_palette.string;
	if (Q_atoi(palette) == 0) {
		Com_Printf("%s has no effect unless %s is 1 (hardware gamma is no longer supported).\n", var->name, vid_software_palette.name);
	}
}

void V_TF_FlashSettings(qbool flashed)
{
	static float old_gamma, old_contrast;

	// remove read only flag if it was set
	if (Cvar_GetFlags(&v_gamma) & CVAR_ROM) {
		Cvar_SetFlags(&v_gamma, Cvar_GetFlags(&v_gamma) & ~CVAR_ROM);
	}
	if (Cvar_GetFlags(&v_contrast) & CVAR_ROM) {
		Cvar_SetFlags(&v_contrast, Cvar_GetFlags(&v_contrast) & ~CVAR_ROM);
	}

	if (flashed) {
		// store normal settings
		old_gamma = v_gamma.value;
		old_contrast = v_contrast.value;

		// set MTFL flash settings	
		tf_flash_changing_gamma = true;
		Cvar_SetValue(&v_gamma, MTFL_FLASH_GAMMA);
		tf_flash_changing_gamma = false;
		Cvar_SetValue(&v_contrast, MTFL_FLASH_CONTRAST);

		// made gamma&contrast read only
		Cvar_SetFlags(&v_gamma, Cvar_GetFlags(&v_gamma) | CVAR_ROM);
		Cvar_SetFlags(&v_contrast, Cvar_GetFlags(&v_contrast) | CVAR_ROM);
	}
	else {
		// restore old settings
		tf_flash_changing_gamma = true;
		Cvar_SetValue(&v_gamma, old_gamma);
		tf_flash_changing_gamma = false;
		Cvar_SetValue(&v_contrast, old_contrast);
	}
}

void V_TF_FlashStuff (void)
{
	static float last_own_flash_time;
	static float last_other_flash_time;
	float blocktime;

	// 240 = Normal TF || 255 = Angel TF
	if (cshift_empty.percent == 240 || cshift_empty.percent == 255 ) {
		TP_ExecTrigger ("f_flash");
		if (!flashed && Rulesets_ToggleWhenFlashed()) {
			V_TF_FlashSettings(true);
		}

		flashed = true;
		last_other_flash_time = cls.realtime;
	}

	if (cshift_empty.percent == 160) {
		// flashed by your own flash
		if (!flashed && Rulesets_ToggleWhenFlashed()) {
			V_TF_FlashSettings(true);
		}

		flashed = true;
		last_own_flash_time = cls.realtime;
	}

	blocktime = (last_other_flash_time > last_own_flash_time) ? 20.0 : 10.0;

	{
		qbool flashed_for_10seconds = (!(cls.realtime - max(last_own_flash_time, last_other_flash_time) < blocktime));
		qbool death_while_flashed = (cshift_empty.percent == 0 && cbuf_current == &cbuf_svc);

		if (flashed_for_10seconds || death_while_flashed) {
			// turn gamma and contrast back
			if (flashed && Rulesets_ToggleWhenFlashed()) {
				V_TF_FlashSettings(false);
			}
			flashed = false;
		}
	}

	if (cls.demoplayback && cshift_empty.destcolor[0] == cshift_empty.destcolor[1]) {
		cshift_empty.percent *= bound(0, cl_demoplay_flash.value, 1.0f);
	}
}
// <-- disconnect

void V_cshift_f (void) {
	// don't allow cheating in TF
	if (cls.state >= ca_connected && cl.teamfortress && cbuf_current != &cbuf_svc)
		return;

	cshift_empty.destcolor[0] = atoi(Cmd_Argv(1));
	cshift_empty.destcolor[1] = atoi(Cmd_Argv(2));
	cshift_empty.destcolor[2] = atoi(Cmd_Argv(3));
	cshift_empty.percent = atoi(Cmd_Argv(4));

	// TF flash grenades stuff
	if (cl.teamfortress)
		V_TF_FlashStuff ();
}

//When you run over an item, the server sends this command
void V_BonusFlash_f (void) {
        static double last_bonusflashtrigger = 0;

	if (cls.realtime != last_bonusflashtrigger) { // do not trigger twice a frame
		TP_ExecTrigger ("f_bonusflash");
		last_bonusflashtrigger = cls.realtime;
	}

	if (!v_bonusflash.value && cbuf_current == &cbuf_svc)
		return;

	cl.cshifts[CSHIFT_BONUS].destcolor[0] = 215;
	cl.cshifts[CSHIFT_BONUS].destcolor[1] = 186;
	cl.cshifts[CSHIFT_BONUS].destcolor[2] = 69;
	cl.cshifts[CSHIFT_BONUS].percent = 50;
}

//Underwater, lava, etc each has a color shift
void V_SetContentsColor (int contents)
{
	extern cvar_t gl_polyblend;

	if (!v_contentblend.value) {
		cl.cshifts[CSHIFT_CONTENTS] = cshift_empty;
		cl.cshifts[CSHIFT_CONTENTS].percent *= 100;
		return;
	}

	switch (contents) {
		case CONTENTS_EMPTY:
			cl.cshifts[CSHIFT_CONTENTS] = cshift_empty;
			break;
		case CONTENTS_LAVA:
			cl.cshifts[CSHIFT_CONTENTS] = cshift_lava;
			break;
		case CONTENTS_SOLID:
		case CONTENTS_SLIME:
			cl.cshifts[CSHIFT_CONTENTS] = cshift_slime;
			break;
		default:
			cl.cshifts[CSHIFT_CONTENTS] = cshift_water;
			break;
	}

	if (v_contentblend.value > 0 && v_contentblend.value < 1 && contents != CONTENTS_EMPTY) {
		cl.cshifts[CSHIFT_CONTENTS].percent *= v_contentblend.value;
	}

	if (!gl_polyblend.value && !cl.teamfortress) {
		cl.cshifts[CSHIFT_CONTENTS].percent = 0;
	}
	else {
		// ignore gl_cshiftpercent on custom cshifts (set with v_cshift
		// command) to avoid cheating in TF
		if (contents != CONTENTS_EMPTY) {
			if (!gl_polyblend.value) {
				cl.cshifts[CSHIFT_CONTENTS].percent = 0;
			}
			else {
				cl.cshifts[CSHIFT_CONTENTS].percent *= gl_cshiftpercent.value;
			}
		}
		else {
			cl.cshifts[CSHIFT_CONTENTS].percent *= 100;
		}
	}
}

void V_CalcPowerupCshift(void)
{
	float fraction;

	if (cl.stats[STAT_ITEMS] & IT_QUAD)	{
		cl.cshifts[CSHIFT_POWERUP].destcolor[0] = 0;
		cl.cshifts[CSHIFT_POWERUP].destcolor[1] = 0;
		cl.cshifts[CSHIFT_POWERUP].destcolor[2] = 255;
		fraction = bound (0, v_quadcshift.value, 1);
		cl.cshifts[CSHIFT_POWERUP].percent = 30 * fraction;
	} else if (cl.stats[STAT_ITEMS] & IT_SUIT) {
		cl.cshifts[CSHIFT_POWERUP].destcolor[0] = 0;
		cl.cshifts[CSHIFT_POWERUP].destcolor[1] = 255;
		cl.cshifts[CSHIFT_POWERUP].destcolor[2] = 0;
		fraction = bound (0, v_suitcshift.value, 1);
		cl.cshifts[CSHIFT_POWERUP].percent = 20 * fraction;
	} else if (cl.stats[STAT_ITEMS] & IT_INVISIBILITY) {
		cl.cshifts[CSHIFT_POWERUP].destcolor[0] = 100;
		cl.cshifts[CSHIFT_POWERUP].destcolor[1] = 100;
		cl.cshifts[CSHIFT_POWERUP].destcolor[2] = 100;
		fraction = bound (0, v_ringcshift.value, 1);
		cl.cshifts[CSHIFT_POWERUP].percent = 100 * fraction;
	} else if (cl.stats[STAT_ITEMS] & IT_INVULNERABILITY) {
		cl.cshifts[CSHIFT_POWERUP].destcolor[0] = 255;
		cl.cshifts[CSHIFT_POWERUP].destcolor[1] = 255;
		cl.cshifts[CSHIFT_POWERUP].destcolor[2] = 0;
		fraction = bound (0, v_pentcshift.value, 1);
		cl.cshifts[CSHIFT_POWERUP].percent = 30 * fraction;
	} else {
		cl.cshifts[CSHIFT_POWERUP].percent = 0;
	}
}

// Fold the current cshift table into v_blend without decaying it, so it is safe to
// call more than once per frame. Used by V_CalcBlend and by R_CSQC_ApplyModuleView
// after V_SetContentsColor updated the contents cshift for the module camera's leaf.
void V_RecalcBlend(void)
{
	float r, g, b, a, a2;
	int j;
	extern cvar_t gl_polyblend;

	r = g = b = a = 0;

	if (cls.state != ca_active) {
		cl.cshifts[CSHIFT_CONTENTS] = cshift_empty;
		cl.cshifts[CSHIFT_POWERUP].percent = 0;
	}
	else {
		V_CalcPowerupCshift ();
	}

	for (j = 0; j < NUM_CSHIFTS; j++)	{
		if ((!gl_cshiftpercent.value || !gl_polyblend.value) && j != CSHIFT_CONTENTS) {
			continue;
		}

		if (j == CSHIFT_CONTENTS) {
			a2 = cl.cshifts[j].percent / 100.0 / 255.0;
		}
		else {
			a2 = ((cl.cshifts[j].percent * gl_cshiftpercent.value) / 100.0) / 255.0;
		}

		if (!a2) {
			continue;
		}
		a = a + a2 * (1-a);

		a2 = a2 / a;
		r = r * (1 - a2) + cl.cshifts[j].destcolor[0] * a2;
		g = g * (1 - a2) + cl.cshifts[j].destcolor[1] * a2;
		b = b * (1 - a2) + cl.cshifts[j].destcolor[2 ]* a2;
	}

	if (cls.state == ca_active && !cl.spectator && !cls.demoplayback && cl.stats[STAT_HEALTH] <= 0) {
		a2 = boundf(0, v_deathcshift.value, 1);
		a = a + a2 * (1 - a);
		a2 = a2 / a;
		r = r * (1 - a2) + 255 * a2;
		g *= 1 - a2;
		b *= 1 - a2;
	}

	v_blend[0] = r / 255.0;
	v_blend[1] = g / 255.0;
	v_blend[2] = b / 255.0;
	v_blend[3] = a;
	v_blend[3] = bound(0, v_blend[3], 1);
}

void V_CalcBlend(void)
{
	float t;

	// Decay the damage/bonus flashes; must run exactly once per frame (from
	// R_SetupFrame, or V_PreRenderView when !ca_active). V_RecalcBlend below may
	// run again later in the frame when a CSQC camera changes the view contents.
	t = cls.frametime * 150;
	cl.cshifts[CSHIFT_DAMAGE].percent -= t;
	if (cl.cshifts[CSHIFT_DAMAGE].percent <= 0) {
		cl.cshifts[CSHIFT_DAMAGE].percent = 0;
	}

	cl.cshifts[CSHIFT_BONUS].percent -= cls.frametime * 100;
	if (cl.cshifts[CSHIFT_BONUS].percent <= 0) {
		cl.cshifts[CSHIFT_BONUS].percent = 0;
	}

	V_RecalcBlend();
}

void V_AddLightBlend(float r, float g, float b, float a2, qbool suppress_polyblend)
{
	float a;
	extern cvar_t gl_polyblend;
	qbool shift_on_dlight = gl_polyblend.integer && (v_dlightcshift.integer == 1 || (v_dlightcshift.integer == 2 && !suppress_polyblend));
	float percentage = bound(0, v_dlightcshiftpercent.value, 1);

	if (percentage <= 0 || !shift_on_dlight) {
		return;
	}

	if (!v_dlightcolor.integer) {
		r = 1.0f;
		g = 0.5f;
		b = 0.0f;
	}
	else {
		// some kind of scaling, the normal colors aren't full red/blue etc
		float max = max(r, max(g, b));

		if (max > 0) {
			r /= max;
			g /= max;
			b /= max;
		}
	}

	a2 = bound(0, a2, 1);
	a2 *= percentage;

	v_blend[3] = a = v_blend[3] + a2 * (1 - v_blend[3]);

	if (!a) {
		return;
	}

	a2 = a2 / a;

	v_blend[0] = v_blend[0] * (1 - a2) + r * a2;
	v_blend[1] = v_blend[1] * (1 - a2) + g * a2;
	v_blend[2] = v_blend[2] * (1 - a2) + b * a2;
}

// BorisU -->
void V_TF_ClearGrenadeEffects (void)
{
	cbuf_t *cbuf_tmp;
	extern cvar_t scr_fov, default_fov;
	
	cbuf_tmp = cbuf_current;
	cbuf_current = &cbuf_svc;
	// Concussion effect off
	concussioned = false;
	Cvar_SetValue (&scr_fov, default_fov.value);
	Cvar_SetValue (&v_idlescale, 0.0f);

	// Flash effect off
	if (flashed && Rulesets_ToggleWhenFlashed()) {
		V_TF_FlashSettings (false);
	}
	flashed = false;

	cshift_empty.destcolor[0] = 0;
	cshift_empty.destcolor[1] = 0;
	cshift_empty.destcolor[2] = 0;
	cshift_empty.percent = 0;
	cbuf_current = cbuf_tmp;
}
// <-- BorisU
/* 
============================================================================== 
						         VIEW RENDERING 
============================================================================== 
*/

float angledelta (float a) {
	a = anglemod(a);
	if (a > 180)
		a -= 360;
	return a;
}

void V_BoundOffsets (void) {
	// absolutely bound refresh relative to entity clipping hull
	// so the view can never be inside a solid wall

	if (r_refdef.vieworg[0] < cl.simorg[0] - 14)
		r_refdef.vieworg[0] = cl.simorg[0] - 14;
	else if (r_refdef.vieworg[0] > cl.simorg[0] + 14)
		r_refdef.vieworg[0] = cl.simorg[0] + 14;

	if (r_refdef.vieworg[1] < cl.simorg[1] - 14)
		r_refdef.vieworg[1] = cl.simorg[1] - 14;
	else if (r_refdef.vieworg[1] > cl.simorg[1] + 14)
		r_refdef.vieworg[1] = cl.simorg[1] + 14;

	if (r_refdef.vieworg[2] < cl.simorg[2] - 22)
		r_refdef.vieworg[2] = cl.simorg[2] - 22;
	else if (r_refdef.vieworg[2] > cl.simorg[2] + 30)
		r_refdef.vieworg[2] = cl.simorg[2] + 30;
}

//Idle swaying
void V_AddIdle (void) {
	r_refdef.viewangles[ROLL] += v_idlescale.value * sin(cl.time * v_iroll_cycle.value) * v_iroll_level.value;
	r_refdef.viewangles[PITCH] += v_idlescale.value * sin(cl.time * v_ipitch_cycle.value) * v_ipitch_level.value;
	r_refdef.viewangles[YAW] += v_idlescale.value * sin(cl.time * v_iyaw_cycle.value) * v_iyaw_level.value;
}

//Roll is induced by movement and damage
static void V_CalcViewRoll (v_viewstate_t *state, vec3_t velocity, float dmg_time) {
	float side, adjspeed;

	side = V_CalcRoll (cl.simangles, velocity);
	adjspeed = cl_rollalpha.value * bound (2, Ruleset_RollAngle(), 45);
	if (side > state->rollangle) {
		state->rollangle += cls.frametime * adjspeed;
		if (state->rollangle > side)
			state->rollangle = side;
	} else if (side < state->rollangle) {
		state->rollangle -= cls.frametime * adjspeed;
		if (state->rollangle < side)
			state->rollangle = side;
	}
	r_refdef.viewangles[ROLL] += state->rollangle;

	if (dmg_time > 0) {
		r_refdef.viewangles[ROLL] += dmg_time/v_kicktime.value*v_dmg_roll;
		r_refdef.viewangles[PITCH] += dmg_time/v_kicktime.value*v_dmg_pitch;
	}
}

// tells the model number of the current carried/selected/preselected weapon
// if user wish so, weapon pre-selection is also taken in account
// todo: if user selects different weapon while the current one is still
// firing, wait until the animation is finished
static int V_CurrentWeaponModel(void)
{
	extern cvar_t cl_weaponpreselect;
	int bestgun;
	int realw = cl.stats[STAT_WEAPON];

	if (cls.demoplayback && r_viewlastfired.integer) {
		if (realw == 0) {
			cl.lastfired = realw;
			cl.lastviewplayernum = cl.viewplayernum;
			return realw;
		}
		if (view_message.weaponframe) {
			cl.lastfired = realw;
			cl.lastviewplayernum = cl.viewplayernum;
			return realw;
		}
		else if (cl.lastfired) {
			if (cl.lastviewplayernum == cl.viewplayernum) {
				return cl.lastfired;
			}
			else {
				cl.lastfired = realw;
				cl.lastviewplayernum = cl.viewplayernum;
				return realw;
			}
		}
		else {
			return realw;
		}
	}
	else {
		if (ShowPreselectedWeap() && r_viewpreselgun.integer && !view_message.weaponframe) {
			bestgun = IN_BestWeaponReal(true);
			if (bestgun == 1) {
				return cl_modelindices[mi_vaxe];
			}
			if (bestgun > 1 && bestgun <= 8) {
				return cl_modelindices[mi_weapon1 - 1 + bestgun];
			}
		}
		return cl.stats[STAT_WEAPON];
	}
}

extern void TP_ParseWeaponModel(model_t *model);

static float v_weaponbob; // the bob the view weapon was last placed with

float V_ViewWeaponBob(void)
{
	return v_weaponbob;
}

// View weapon origin for the current r_refdef.vieworg/viewangles.
void V_CalcViewWeaponOrigin(float bob, vec3_t origin)
{
	extern cvar_t scr_fovmode, scr_newHud;
	vec3_t forward, right, up;

	AngleVectors(r_refdef.viewangles, forward, right, up);
	VectorCopy(r_refdef.vieworg, origin);

	VectorMA(origin, bob * 0.4, forward, origin);

	if (r_viewmodeloffset.string[0]) {
		float offset[3];
		int size = sizeof(offset) / sizeof(offset[0]);

		ParseFloats(r_viewmodeloffset.string, offset, &size);
		VectorMA(origin, offset[0], right, origin);
		VectorMA(origin, -offset[1], up, origin);
		VectorMA(origin, offset[2], forward, origin);
	}

	// fudge position around to keep amount of weapon visible roughly equal with different FOV
	if (!scr_fovmode.value) {
		if (cl_sbar.value && scr_newHud.value == 0 && scr_viewsize.value == 110) {
			origin[2] += 1;
		}
		else if (cl_sbar.value && scr_newHud.value == 0 && scr_viewsize.value == 100) {
			origin[2] += 2;
		}
		else if (scr_viewsize.value == 90) {
			origin[2] += 1;
		}
		else if (scr_viewsize.value == 80) {
			origin[2] += 0.5;
		}
	}
}

static void V_PlaceViewWeapon(centity_t *cent, float bob)
{
	//angles
	cent->current.angles[YAW] = r_refdef.viewangles[YAW];
	cent->current.angles[PITCH] = -r_refdef.viewangles[PITCH];
	cent->current.angles[ROLL] = r_refdef.viewangles[ROLL];
	//origin
	V_CalcViewWeaponOrigin(bob, cent->current.origin);
}

static void V_AddViewWeapon(float bob)
{
	centity_t *cent;
	int gunmodel = V_CurrentWeaponModel();
	extern cvar_t scr_fov;

	cent = CL_WeaponModelForView();
	if ((unsigned)gunmodel >= MAX_MODELS) {
		cent->current.modelindex = 0;
		return;
	}
	TP_ParseWeaponModel(cl.model_precache[gunmodel]);

	if (!cl_drawgun.value
		|| (cl_drawgun.value == 2 && scr_fov.value > 90)
		|| ((view_message.flags & (PF_GIB | PF_DEAD)))
		|| (!cl_drawgun_invisible.value && cl.stats[STAT_ITEMS] & IT_INVISIBILITY)
		|| cl.stats[STAT_HEALTH] <= 0
		|| !Cam_DrawViewModel()) {
		cent->current.modelindex = 0;	//no model
		return;
	}

	V_PlaceViewWeapon(cent, bob);

	if (cent->current.modelindex != gunmodel) {
		cent->frametime = -1;
	}
	else {
		if (cent->current.frame != view_message.weaponframe) {
			cent->frametime = cl.time;
			cent->oldframe = cent->current.frame;
		}
	}

	cent->current.modelindex = gunmodel;
	cent->current.frame = view_message.weaponframe;
}

static void V_CalcIntermissionRefdef(void)
{
	float old;

	VectorCopy (cl.simorg, r_refdef.vieworg);
	VectorCopy (cl.simangles, r_refdef.viewangles);

	// we don't draw weapon in intermission
	CL_WeaponModelForView()->current.modelindex = 0;
	v_weaponbob = 0;

	// always idle in intermission
	old = v_idlescale.value;
	v_idlescale.value = 1;
	V_AddIdle ();
	v_idlescale.value = old;

	CSQC_Client_SnapshotEngineView();
}

static float V_CalcPlayerView(v_viewstate_t *state, vec3_t origin, vec3_t velocity, qbool onground, float crouch, float dmg_time, qbool dead)
{
	vec3_t forward;
	float bob;
	float height_adjustment;

	bob = V_CalcBob(state, velocity, onground);

	height_adjustment = v_viewheight.value ? bound(-7, v_viewheight.value, 4) : V_CalcBob(state, velocity, onground);
	if (cl_bobhead.integer) {
		height_adjustment += bob;
		bob = 0;
	}

	// set up the refresh position
	VectorCopy(origin, r_refdef.vieworg);

	// never let it sit exactly on a node line, because a water plane can
	// dissapear when viewed with the eye exactly on it.
	// the server protocol only specifies to 1/8 pixel, so add 1/16 in each axis
	r_refdef.vieworg[0] += 1.0 / 16;
	r_refdef.vieworg[1] += 1.0 / 16;
	r_refdef.vieworg[2] += 1.0 / 16;

	// add view height
	r_refdef.viewheight_test = 4;
	if (!(cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) && (view_message.flags & PF_GIB)) {
		r_refdef.vieworg[2] += 8;	// gib view height
	}
	else if (!(cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS)
		&& (view_message.flags & PF_DEAD) && cl.stats[STAT_HEALTH] <= 0) {
		r_refdef.vieworg[2] -= 16;	// corpse view height
	}
	else {
		// normal view height
		// Use STAT_VIEWHEIGHT in case of server support it or NQ demoplayback, if not then use default viewheight.
		r_refdef.vieworg[2] += ((cl.z_ext & Z_EXT_VIEWHEIGHT) || cls.nqdemoplayback
			|| (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS)) ? cl.stats[STAT_VIEWHEIGHT] : DEFAULT_VIEWHEIGHT;

		r_refdef.vieworg[2] += height_adjustment;

		// smooth out stair step ups
		r_refdef.vieworg[2] += crouch;

		// standard offset
		r_refdef.viewheight_test = 10;
	}

	// set up refresh view angles
	VectorCopy(cl.simangles, r_refdef.viewangles);
	V_CalcViewRoll(state, velocity, dmg_time);
	V_AddIdle();

	if (v_gunkick.value) {
		// add weapon kick offset
		AngleVectors(r_refdef.viewangles, forward, NULL, NULL);
		VectorMA(r_refdef.vieworg, cl.punchangle, forward, r_refdef.vieworg);

		// add weapon kick angle
		r_refdef.viewangles[PITCH] += cl.punchangle * 0.5;
	}

	if (dead && cl.stats[STAT_HEALTH] <= 0) {
		r_refdef.viewangles[ROLL] = 80;	// dead view angle
	}

	// meag: really viewheight shouldn't be here, but it was incorrectly passed for years instead of bob,
	//       and so without it the gun is rendered too far forward if e.g. viewheight -6
	return bob + height_adjustment;
}

// v_engineview and v_dmg_time as they were before the engine's pass of frame v_engineview_frame
static v_viewstate_t v_engineview_start;
static float v_dmg_time_start;
static int v_engineview_frame;
static qbool v_engineview_recorded;

static qbool V_ViewIsDead(void)
{
	return (view_message.flags & PF_DEAD)
		|| ((cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS)
			&& view_message.pm_type == PM_LOCK && cl.stats[STAT_HEALTH] <= 0);
}

static void V_CalcRefdef(void)
{
	qbool dead = V_ViewIsDead();

	V_DriftPitch();

	v_engineview.rollangle = cl.rollangle;
	v_engineview_start = v_engineview;
	v_dmg_time_start = v_dmg_time;
	v_engineview_frame = cls.framecount;
	v_engineview_recorded = true;
	v_weaponbob = V_CalcPlayerView(&v_engineview, cl.simorg, cl.simvel, cl.onground, cl.crouch, v_dmg_time, dead);
	cl.rollangle = v_engineview.rollangle;
	if (v_dmg_time > 0) {
		v_dmg_time -= cls.frametime;
	}

	//VULT CAMERAS
	CameraUpdate(dead);

	// Apply the module's #303 view properties before V_AddViewWeapon, otherwise the
	// viewmodel is placed at the engine origin and lags behind the world.
	CSQC_Client_SnapshotEngineView();
	CSQC_Client_ApplyViewProps();

	V_AddViewWeapon(v_weaponbob);
}

typedef struct {
	cl_crouch_t crouch;
	v_viewstate_t view;
} v_refdefstate_t;

// The engine's predicted player, while V_CalcRefdefAt has moved them for the scene.
static vec3_t v_player_origin;
static float v_player_crouch;
static qbool v_player_moved;

// Puts back the prediction V_CalcRefdefAt replaced. It must not outlive the scene: the next
// CL_PredictMove does not always work cl.simorg out again.
void V_RestorePlayer(void)
{
	if (v_player_moved) {
		VectorCopy(v_player_origin, cl.simorg);
		cl.crouch = v_player_crouch;
		v_player_moved = false;
	}
}

// The engine's first-person view of this frame for a player at origin, written to r_refdef,
// with stair, bob and roll smoothing of its own that advances once per frame. What the engine
// draws at the player (their beam, model and glow) is there too, until V_RestorePlayer.
// Returns false, changing nothing, in intermission and with the external cameras.
qbool V_CalcRefdefAt(vec3_t origin, vec3_t velocity, qbool onground)
{
	static v_refdefstate_t start, after;
	static int frame;
	static qbool called;
	qbool recorded;
	centity_t *cent;

	if (cl.intermission || cameratype != C_NORMAL) {
		return false;
	}

	recorded = v_engineview_recorded && v_engineview_frame == cls.framecount;
	if (!called || frame != cls.framecount) {
		if (called && frame == cls.framecount - 1) {
			start = after;
		}
		else {
			// Take over the engine's smoothing, so the view does not jump when the calls start.
			CL_CrouchAtFrameStart(&start.crouch);
			if (recorded) {
				start.view = v_engineview_start;
			}
			else {
				start.view = v_engineview;
				start.view.rollangle = cl.rollangle;
			}
		}
		frame = cls.framecount;
		called = true;
	}

	after = start;
	CL_StepCrouch(&after.crouch, origin, onground, false);
	v_weaponbob = V_CalcPlayerView(&after.view, origin, velocity, onground, after.crouch.crouch, recorded ? v_dmg_time_start : v_dmg_time, V_ViewIsDead());

	if (!v_player_moved) {
		VectorCopy(cl.simorg, v_player_origin);
		v_player_crouch = cl.crouch;
		v_player_moved = true;
	}
	VectorCopy(origin, cl.simorg);
	cl.crouch = after.crouch.crouch;

	cent = CL_WeaponModelForView();
	if (cent->current.modelindex) {
		V_PlaceViewWeapon(cent, v_weaponbob);
	}
	return true;
}

void DropPunchAngle (void) {
	if (cl.ideal_punchangle < cl.punchangle) {
		if (cl.ideal_punchangle == -2)	// small kick
			cl.punchangle -= 20 * cls.frametime;
		else							// big kick
			cl.punchangle -= 40 * cls.frametime;

		if (cl.punchangle <= cl.ideal_punchangle) {
			cl.punchangle = cl.ideal_punchangle;
			cl.ideal_punchangle = 0;
		}
	}else {
		cl.punchangle += 20 * cls.frametime;
		if (cl.punchangle > 0)
			cl.punchangle = 0;
	}
}

//The player's clipping box goes from (-16 -16 -24) to (16 16 32) from
//the entity origin, so any view position inside that will be valid
extern vrect_t scr_vrect;

qbool V_PreRenderView(void)
{
	char *p;

	cl.simangles[ROLL] = 0;	// FIXME @@@ 

	if (cls.state != ca_active) {
		V_CalcBlend();
	}
	else {
		view_frame = &cl.frames[cl.validsequence & UPDATE_MASK];
		if (!cls.nqdemoplayback) {
			view_message = view_frame->playerstate[cl.viewplayernum];
		}

		DropPunchAngle();
		if (cl.intermission) {
			// intermission / finale rendering
			V_CalcIntermissionRefdef();
		}
		else {
			V_CalcRefdef();
		}

		MVD_PowerupCam_Frame();

		R_PushDlights();

		r_refdef2.time = cl.time;
		r_refdef2.sin_time = sin(r_refdef2.time);
		r_refdef2.cos_time = cos(r_refdef2.time);

		// scroll parameters for powerup shells
		r_refdef2.powerup_scroll_params[0] = cos(cl.time * 1.5);
		r_refdef2.powerup_scroll_params[1] = sin(cl.time * 1.1);
		r_refdef2.powerup_scroll_params[2] = cos(cl.time * -0.5);
		r_refdef2.powerup_scroll_params[3] = sin(cl.time * -0.5);

		// restrictions
		r_refdef2.allow_cheats = cls.demoplayback || (Info_ValueForKey(cl.serverinfo, "*cheats")[0] && com_serveractive);
		if (cls.demoplayback || cl.spectator) {
			r_refdef2.allow_lumas = true;
			r_refdef2.max_fbskins = 1;
		}
		else {
			r_refdef2.allow_lumas = !strcmp(Info_ValueForKey(cl.serverinfo, "24bit_fbs"), "0") ? false : true;
			r_refdef2.max_fbskins = *(p = Info_ValueForKey(cl.serverinfo, "fbskins")) ? bound(0, Q_atof(p), 1) : (cl.teamfortress ? 0 : 1);
		}

		// Only allow alpha water if the server allows it, or they are spectator and have novis enabled
		{
			extern cvar_t r_novis;

			r_refdef2.max_watervis = *(p = Info_ValueForKey(cl.serverinfo, "watervis")) ? bound(0, Q_atof(p), 1) : 0;
			if ((cls.demoplayback || cl.spectator) && (r_novis.integer || r_refdef2.max_watervis > 0)) {
				// ignore server limit
				r_refdef2.max_watervis = 1;
			}
			// these rely on r_refdef2.max_watervis
			r_refdef2.wateralpha = R_LiquidAlpha(cl.map_wateralpha);
			r_refdef2.slimealpha = R_LiquidAlpha(cl.map_slimealpha);
			r_refdef2.lavaalpha = R_LiquidAlpha(cl.map_lavaalpha);
			r_refdef2.telealpha = R_LiquidAlpha(cl.map_telealpha);
		}

		// time-savers
		{
			extern cvar_t r_drawflat_mode, r_drawflat, gl_caustics;
			extern texture_ref underwatertexture;

			r_refdef2.drawFlatFloors = r_drawflat_mode.integer == 0 && (r_drawflat.integer == 2 || r_drawflat.integer == 1);
			r_refdef2.drawFlatWalls = r_drawflat_mode.integer == 0 && (r_drawflat.integer == 3 || r_drawflat.integer == 1);

			r_refdef2.drawCaustics = (R_TextureReferenceIsValid(underwatertexture) && gl_caustics.integer);
			r_refdef2.drawWorldOutlines = R_DrawWorldOutlines();
			r_refdef2.distanceScale = tan(r_refdef.fov_x * (M_PI / 180) * 0.5f);
			VectorScale(vpn, 0.002 * r_refdef2.distanceScale, r_refdef2.outline_vpn);
			r_refdef2.outlineBase = 1 - DotProduct(r_origin, r_refdef2.outline_vpn);
		}
	}

	renderer.PreRenderView();

	return cls.state == ca_active;
}

//============================================================================

static float V_HealthVignetteOpacity(int health, int armor, int items)
{
	float strength = SCR_HUD_TotalStrength(health, armor, SCR_HUD_ArmorType(items));
	// Fade in below 50 effective HP, reaching full opacity at 10.
	float opacity = (50 - strength) / 40.0f;

	// Raw health overrides armor below 35 HP, reaching full opacity at 10.
	return bound(0, max(opacity, (35 - health) / 25.0f), 1);
}

void V_DrawHealthVignette(void)
{
	static int player = -1;
	static double last_time, beat_time;
	static float opacity;
	int health = cl.stats[STAT_HEALTH];
	int items = cl.stats[STAT_ITEMS];
	float target, alpha, width;
	double elapsed;

	if (!v_healthvignette.integer || !Rulesets_AllowHealthVignette() ||
		cls.state != ca_active || cl.intermission || health <= 0 || (items & IT_INVULNERABILITY) ||
		(cl.spectator && !cl.autocam) || (CL_MultiviewActiveViews() > 1 && CL_MultiviewEnabled())) {
		player = -1;
		return;
	}

	width = boundf(0, v_healthvignette_width.value, 5);
	alpha = boundf(0, v_healthvignette_alpha.value, 1);
	if (!width || !alpha) {
		player = -1;
		return;
	}

	target = V_HealthVignetteOpacity(health, cl.stats[STAT_ARMOR], items);
	elapsed = cl.time - last_time;
	last_time = cl.time;
	if (player != cl.viewplayernum || elapsed < 0 || elapsed > 0.2) {
		player = cl.viewplayernum;
		opacity = target;
		beat_time = 0;
		elapsed = 0;
	}
	else {
		// A full fade takes 0.2 seconds of game time.
		float step = elapsed * 5;
		opacity = bound(opacity - step, target, opacity + step);
	}

	alpha *= opacity;
	if (health < 20 && v_healthvignette_pulse.integer) {
		// Two short beats, followed by a rest that shortens as health drops.
		double period = 0.45 + 0.01 * health;
		double pulse = 0;

		beat_time = fmod(beat_time + elapsed, period);
		if (beat_time < 0.1) {
			pulse = sin(beat_time * 10 * M_PI);
		}
		else if (beat_time >= 0.16 && beat_time < 0.26) {
			pulse = 0.65 * sin((beat_time - 0.16) * 10 * M_PI);
		}
		alpha *= 0.85 + 0.15 * pulse;
	}
	else {
		beat_time = 0;
	}

	if (alpha > 0) {
		R_DrawVignette(&r_refdef.vrect, width * 0.01f, alpha);
	}
}

void V_Init (void) {
	Cmd_AddCommand ("v_cshift", V_cshift_f);	
	Cmd_AddCommand ("bf", V_BonusFlash_f);
	Cmd_AddCommand ("centerview", V_StartPitchDrift);
	Cmd_AddCommand ("force_centerview", Force_Centerview_f);

	Cvar_SetCurrentGroup(CVAR_GROUP_VIEW);
	Cvar_Register (&v_centermove);
	Cvar_Register (&v_centerspeed);
	Cvar_Register (&cl_rollspeed);
	Cvar_Register (&cl_rollangle);
	Cvar_Register (&cl_rollalpha);

	Cvar_Register (&v_idlescale);
	Cvar_Register (&v_iyaw_cycle);
	Cvar_Register (&v_iroll_cycle);
	Cvar_Register (&v_ipitch_cycle);
	Cvar_Register (&v_iyaw_level);
	Cvar_Register (&v_iroll_level);
	Cvar_Register (&v_ipitch_level);
	Cvar_Register (&r_nearclip);

	Cvar_SetCurrentGroup(CVAR_GROUP_CROSSHAIR);
	Cvar_Register(&crosshaircolor);
	Cvar_Register(&crosshair);
	Cvar_Register(&crosshairsize);
	Cvar_Register(&cl_crossx);
	Cvar_Register(&cl_crossy);

	Cvar_SetCurrentGroup(CVAR_GROUP_VIEWMODEL);
	Cvar_Register(&cl_bob);
	Cvar_Register(&cl_bobcycle);
	Cvar_Register(&cl_bobup);
	Cvar_Register(&cl_bobhead);

	Cvar_Register(&cl_drawgun);
	Cvar_Register(&cl_drawgun_invisible);
	Cvar_Register(&r_viewmodelsize);
	Cvar_Register(&r_viewmodeloffset);
	Cvar_Register(&r_viewpreselgun);
	Cvar_Register(&r_viewlastfired);

	Cvar_SetCurrentGroup(CVAR_GROUP_VIEW);
	Cvar_Register (&v_kicktime);
	Cvar_Register (&v_kickroll);
	Cvar_Register (&v_kickpitch);
	Cvar_Register (&v_gunkick);


	Cvar_Register (&v_viewheight);


	Cvar_SetCurrentGroup(CVAR_GROUP_BLEND);

	Cvar_Register (&v_bonusflash);
	Cvar_Register (&v_contentblend);
	Cvar_Register (&v_damagecshift);
	Cvar_Register (&v_deathcshift);
	Cvar_Register (&v_healthvignette);
	Cvar_Register (&v_healthvignette_width);
	Cvar_Register (&v_healthvignette_alpha);
	Cvar_Register (&v_healthvignette_pulse);
	Cvar_Register (&v_quadcshift);
	Cvar_Register (&v_suitcshift);
	Cvar_Register (&v_ringcshift);
	Cvar_Register (&v_pentcshift);
	Cvar_Register (&cl_demoplay_flash); // from QW262

	Cvar_Register(&v_dlightcshift);
	Cvar_Register(&v_dlightcolor);
	Cvar_Register(&v_dlightcshiftpercent);
	Cvar_Register(&gl_cshiftpercent);

	Cvar_SetCurrentGroup(CVAR_GROUP_SCREEN);
	Cvar_Register(&v_gamma);
	Cvar_Register(&v_contrast);

	// we do not need this after host initialized
	if (!host_initialized) {
		int i;
		float def_gamma = 1.0f;
		extern float vid_gamma;

		if ((i = COM_CheckParm(cmdline_param_client_gamma)) != 0 && i + 1 < COM_Argc()) {
			def_gamma = Q_atof(COM_Argv(i + 1));
			def_gamma = bound(0.3, def_gamma, 3);
			Cvar_SetDefaultAndValue(&v_gamma, def_gamma, def_gamma);
			vid_gamma = def_gamma;
		}
		else {
			vid_gamma = 1.0;
		}
	}
	Cvar_ResetCurrentGroup();
}
