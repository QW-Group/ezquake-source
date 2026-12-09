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

	$Id: gl_rmisc.c,v 1.27 2007-09-17 19:37:55 qqshka Exp $
*/
// gl_rmisc.c

#include "quakedef.h"
#include "vx_stuff.h"
#include "vx_tracker.h"
#include "gl_model.h"
#include "rulesets.h"
#ifndef  __APPLE__
#include "tr_types.h"
#endif
#include "r_brushmodel_sky.h"
#include "r_texture.h"
#include "r_lightmaps.h"
#include "r_local.h"
#include "r_lighting.h"
#include "r_performance.h"
#include "r_aliasmodel.h" // shelltexture only
#include "r_renderer.h"

static texture_ref R_GenerateShellTexture(void)
{
	int x, y, d;
	byte data[32][32][4];

	for (y = 0;y < 32;y++)
	{
		for (x = 0;x < 32;x++)
		{
			d = (sin(x * M_PI / 8.0f) + cos(y * M_PI / 8.0f)) * 64 + 64;
			if (d < 0)
				d = 0;
			if (d > 255)
				d = 255;
			data[y][x][0] = data[y][x][1] = data[y][x][2] = d;
			data[y][x][3] = 255;
		}
	}

	return R_LoadTexture("shelltexture", 32, 32, &data[0][0][0], TEX_MIPMAP, 4);
}

void R_InitOtherTextures(void)
{
	unsigned char solidwhitetexels[] = { 255, 255, 255, 255 };
	unsigned char solidblacktexels[] = { 0, 0, 0, 255 };
	unsigned char transparenttexels[] = { 0, 0, 0, 0 };
	int flags = TEX_MIPMAP | TEX_ALPHA;
	extern cvar_t gl_caustics, gl_detail, gl_powerupshells;

	underwatertexture = R_LoadTextureImage("textures/water_caustic", NULL, 0, 0, flags | (gl_caustics.value ? TEX_COMPLAIN : 0));
	detailtexture = R_LoadTextureImage("textures/detail", NULL, 256, 256, flags | (gl_detail.value ? TEX_COMPLAIN : 0));

	shelltexture = R_LoadTextureImage("textures/shellmap", NULL, 0, 0, flags | TEX_PREMUL_ALPHA | TEX_ZERO_ALPHA | (bound(0, gl_powerupshells.value, 1) ? TEX_COMPLAIN : 0));
	if (!R_TextureReferenceIsValid(shelltexture)) {
		shelltexture = R_GenerateShellTexture();
	}

	solidwhite_texture = R_LoadTexture("billboard:solidwhite", 1, 1, solidwhitetexels, TEX_ALPHA | TEX_NOSCALE, 4);
	solidblack_texture = R_LoadTexture("billboard:solidblack", 1, 1, solidblacktexels, TEX_ALPHA | TEX_NOSCALE, 4);
	transparent_texture = R_LoadTexture("billboard:transparent", 1, 1, transparenttexels, TEX_ALPHA | TEX_NOSCALE, 4);
}

void R_InitTextures(void)
{
	int x, y, m;
	byte *dest;

	if (r_notexture_mip) {
		return; // FIXME: may be do not Hunk_AllocName but made other stuff ???
	}

	// create a simple checkerboard texture for the default
	r_notexture_mip = (texture_t *)Hunk_AllocName(sizeof(texture_t) + 16 * 16 + 8 * 8 + 4 * 4 + 2 * 2, "notexture");

	strlcpy(r_notexture_mip->name, "notexture", sizeof(r_notexture_mip->name));
	r_notexture_mip->width = r_notexture_mip->height = 16;
	r_notexture_mip->offsets[0] = sizeof(texture_t);
	r_notexture_mip->offsets[1] = r_notexture_mip->offsets[0] + 16 * 16;
	r_notexture_mip->offsets[2] = r_notexture_mip->offsets[1] + 8 * 8;
	r_notexture_mip->offsets[3] = r_notexture_mip->offsets[2] + 4 * 4;

	for (m = 0; m < 4; m++) {
		dest = (byte *)r_notexture_mip + r_notexture_mip->offsets[m];
		for (y = 0; y < (16 >> m); y++) {
			for (x = 0; x < (16 >> m); x++) {
				if ((y < (8 >> m)) ^ (x < (8 >> m)))
					*dest++ = 0;
				else
					*dest++ = 0x0e;
			}
		}
	}
}

// Called after models have been downloaded but before they've been loaded into memory
void R_NewMapPreLoad(void)
{
	R_ClearSkyTextures();

	// Set this here so lightmaps & textures both use the same setting...
	lightmode = gl_lightmode.integer ? 2 : 0;
}

static qbool R_ParseWorldspawn(const char* entstring, worldspawn_info_t* worldspawn)
{
	char key[256];
	const char* data;

	memset(worldspawn, 0, sizeof(*worldspawn));
	worldspawn->wateralpha = -1;
	worldspawn->telealpha = -1;
	worldspawn->slimealpha = -1;
	worldspawn->lavaalpha = -1;
	worldspawn->fog_sky = -1;

	// parse the opening brace
	data = COM_Parse(entstring);
	if (!data) {
		return false;
	}
	if (com_token[0] != '{') {
		Con_Printf("R_ParseWorldSpawn: found %s when expecting {", com_token);
		return false;
	}

	while (1) {
		data = COM_Parse(data);
		if (!data) {
			return false; // error
		}
		if (com_token[0] == '}') {
			return true; // end of object: ignore other entities for now
		}
		if (com_token[0] == '_') {
			strlcpy(key, com_token + 1, sizeof(key));
		}
		else {
			strlcpy(key, com_token, sizeof(key));
		}

		data = COM_Parse(data);
		if (!data) {
			return false; // error
		}

		if (!strcmp("sky", key)) {
			strlcpy(worldspawn->skybox_name, com_token, sizeof(worldspawn->skybox_name));
		}
		else if (!strcmp("wateralpha", key)) {
			worldspawn->wateralpha = atof(com_token);
			worldspawn->wateralpha = bound(0, worldspawn->wateralpha, 1);
		}
		else if (!strcmp("lavaalpha", key)) {
			worldspawn->lavaalpha = atof(com_token);
			worldspawn->lavaalpha = bound(0, worldspawn->lavaalpha, 1);
		}
		else if (!strcmp("telealpha", key)) {
			worldspawn->telealpha = atof(com_token);
			worldspawn->telealpha = bound(0, worldspawn->telealpha, 1);
		}
		else if (!strcmp("slimealpha", key)) {
			worldspawn->slimealpha = atof(com_token);
			worldspawn->slimealpha = bound(0, worldspawn->slimealpha, 1);
		}
		else if (!strcmp("fog", key)) {
			// <density> <r> <g> <b>
			tokenizecontext_t fog;
			char temp[MAX_COM_TOKEN];

			// TokenizeString uses com_token unfortunately...
			strlcpy(temp, com_token, sizeof(temp));
			Cmd_TokenizeStringEx(&fog, temp);
			if (Cmd_ArgcEx(&fog) == 4) {
				worldspawn->fog_density = atof(Cmd_ArgvEx(&fog, 0));
				worldspawn->fog_color[0] = atof(Cmd_ArgvEx(&fog, 1));
				worldspawn->fog_color[1] = atof(Cmd_ArgvEx(&fog, 2));
				worldspawn->fog_color[2] = atof(Cmd_ArgvEx(&fog, 3));

				worldspawn->fog_density = bound(0, worldspawn->fog_density, 1);
				worldspawn->fog_color[0] = bound(0, worldspawn->fog_color[0], 1);
				worldspawn->fog_color[1] = bound(0, worldspawn->fog_color[1], 1);
				worldspawn->fog_color[2] = bound(0, worldspawn->fog_color[2], 1);
			}
		}
		else if (!strcmp("skyfog", key) || !strcmp("r_skyfog", key)) {
			worldspawn->fog_sky = atof(com_token);
			worldspawn->fog_sky = bound(0, worldspawn->fog_sky, 1);
		}
		else if (!strncmp("texpart_", key, 8)) {
			// FTE's "_texpart_<texture>" "<effect>": surfaces with the texture emit the effect
			PScript_SetTextureEffect(key + 8, com_token);
		}
	}

	return false;
}

void R_NewMap(qbool vid_restart)
{
	worldspawn_info_t worldspawn;
	int	i;

	extern int R_SetSky(char *skyname);
	extern void HUD_NewRadarMap(void); // hud_common.c

	// R_ParseWorldspawn adds this map's texpart_ keys
	PScript_ClearTextureEffects();
	cl.map_wateralpha = cl.map_slimealpha = cl.map_lavaalpha = cl.map_telealpha = -1;
	if (R_ParseWorldspawn(CM_EntityString(), &worldspawn)) {
		// load skybox specified
		if (r_skyname.string[0] == 0 && worldspawn.skybox_name[0]) {
			R_SetSky(worldspawn.skybox_name);
		}
		else {
			R_SetSky(r_skyname.string);
		}

		// set fog controls, if specified
		if (worldspawn.fog_density > 0) {
			VectorCopy(worldspawn.fog_color, cl.map_fog_color);
			cl.map_fog_density = worldspawn.fog_density / 64.0f;
			cl.map_fog_enabled = true;
		}

		if (worldspawn.fog_sky >= 0) {
			cl.map_fog_sky = worldspawn.fog_sky;
		}

		// lava, slime and teleporters use 0 for no value of their own
		cl.map_wateralpha = worldspawn.wateralpha;
		cl.map_slimealpha = worldspawn.slimealpha > 0 ? worldspawn.slimealpha : -1;
		cl.map_lavaalpha = worldspawn.lavaalpha > 0 ? worldspawn.lavaalpha : -1;
		cl.map_telealpha = worldspawn.telealpha > 0 ? worldspawn.telealpha : -1;
	}
	else {
		R_SetSky(r_skyname.string);
	}

	if (!vid_restart) {
		for (i = 0; i < 256; i++) {
			// normal light value
			d_lightstylevalue[i] = 264;
		}
    
		memset (&r_worldentity, 0, sizeof(r_worldentity));
		r_worldentity.model = cl.worldmodel;
    
		// clear out efrags in case the level hasn't been reloaded
		// FIXME: is this one short?
		for (i = 0; i < cl.worldmodel->numleafs; i++) {
			cl.worldmodel->leafs[i].efrags = NULL;
		}

		r_viewleaf = NULL;
		R_ClearParticles ();
	}
	else {
		Mod_ReloadModelsTextures(); // reload textures for brush models
#if defined(WITH_PNG)
		HUD_NewRadarMap();			// Need to reload the radar picture.
#endif
	}

	Mod_ReloadModels(vid_restart);
	R_NewMapPrepare(vid_restart);

	if (!vid_restart) {
		// identify sky texture
		for (i = 0; i < cl.worldmodel->numtextures; i++) {
			if (!cl.worldmodel->textures[i]) {
				continue;
			}
			cl.worldmodel->textures[i]->texturechain = NULL;
			cl.worldmodel->textures[i]->texturechain_tail = &cl.worldmodel->textures[i]->texturechain;
		}

		//VULT CORONAS
		InitCoronas();
		//VULT NAMES
		VX_TrackerClear();

		PScript_NewMap();
	}
}

void R_TimeRefresh_f(void)
{
	if (cls.state != ca_active) {
		return;
	}

	if (!Rulesets_AllowTimerefresh()) {
		Com_Printf("Timerefresh is disabled during match\n");
		return;
	}

	renderer.TimeRefresh();
}
