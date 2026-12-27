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

extern float v_blend[4];
void V_AddLightBlend (float r, float g, float b, float a2, qbool suppress_polyblend);

extern cvar_t v_gamma;
extern cvar_t v_contrast;

void V_Init (void);
void V_ParseDamage (void);
void V_SetContentsColor (int contents);
void V_CalcBlend (void);
void V_RecalcBlend(void);

float V_CalcRoll (vec3_t angles, vec3_t velocity);

float V_ViewWeaponBob(void);
void V_CalcViewWeaponOrigin(float bob, vec3_t origin);
qbool V_CalcRefdefAt(vec3_t origin, vec3_t velocity, qbool onground);
void V_RestorePlayer(void);
// With map its camera takes the place of the player's, until V_RestoreMapView.
qbool V_PreRenderView(const struct mapview_s *map);
void V_RestoreMapView(void);

void V_StartPitchDrift (void);
void V_StopPitchDrift (void);

void V_TF_ClearGrenadeEffects (void); // BorisU
