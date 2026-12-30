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

$Id: gl_draw.c,v 1.104 2007-10-18 05:28:23 dkure Exp $
*/

#include "quakedef.h"
#include "gl_model.h"
#include "rulesets.h"
#include "wad.h"
#include "stats_grid.h"
#include "utils.h"
#include "sbar.h"
#include "common_draw.h"
#include "tr_types.h"
#include "gl_framebuffer.h"
#include "r_texture.h"
#include "r_matrix.h"
#include "r_local.h"
#include "r_draw.h"
#include "r_state.h"
#include "r_trace.h"
#include "r_renderer.h"
#include "vfs.h"

void CachePics_Init(void);
void Draw_InitCharset(void);
void CachePics_LoadAmmoPics(mpic_t* ibar);
void Draw_SetCrosshairTextMode(qbool enabled);
static void Draw_LoadConback(const char *picture);
static mpic_t *Draw_CachePicInternal(const char *path, qbool crash, qbool only24bit, int flags);

void GLC_DrawDisc(void);

extern cvar_t crosshair, cl_crossx, cl_crossy, crosshaircolor, crosshairsize;
extern cvar_t con_shift, hud_faderankings;

enum { CONBACK_PICTURE, CONBACK_MAP_ON_LOAD, CONBACK_MAP_ALWAYS, CONBACK_SOLID };

cvar_t	scr_conalpha		= {"scr_conalpha", "0.8"};
cvar_t	scr_conback			= {"scr_conback", "1"};
cvar_t	scr_concolor		= {"scr_concolor", "0 0 0", CVAR_COLOR};
void OnChange_scr_conpicture(cvar_t *, char *, qbool *);
cvar_t  scr_conpicture      = {"scr_conpicture", "conback", 0, OnChange_scr_conpicture};
cvar_t	scr_menualpha		= {"scr_menualpha", "0.7"};
cvar_t	scr_menudrawhud		= {"scr_menudrawhud", "0"};

cvar_t  r_smoothtext        = { "r_smoothtext",      "1" };
cvar_t  r_smoothcrosshair   = { "r_smoothcrosshair", "1" };
cvar_t  r_smoothimages      = { "r_smoothimages",    "1" };
cvar_t  r_smoothalphahack   = { "r_smoothalphahack", "0" };

void OnChange_crosshairimage(cvar_t *, char *, qbool *);
static cvar_t crosshairimage          = {"crosshairimage", "", 0, OnChange_crosshairimage};

cvar_t crosshairalpha                 = {"crosshairalpha", "1"};

static cvar_t crosshairscalemethod         = {"crosshairscalemethod", "0"};
static cvar_t crosshairscale               = {"crosshairscale", "0"};
static int    current_crosshair_pixel_size = 0;

mpic_t			*draw_disc;
static mpic_t	*draw_backtile;

static mpic_t	conback;

mpic_t      crosshairtexture_txt;
mpic_t      crosshairpic;
mpic_t      crosshairs_builtin[NUMCROSSHAIRS];

static byte customcrosshairdata[64];

#define CROSSHAIR_NONE	0
#define CROSSHAIR_TXT	1
#define CROSSHAIR_IMAGE	2
static int customcrosshair_loaded = CROSSHAIR_NONE;

#define CH_POINT(x,y,size) ((x) + (y) * size)

static void CreateBuiltinCrosshair(byte* data, int size, int format)
{
	int i = 0;
	int middle = (size / 2) - 1;

	memset(data, 0xff, size * size);

	switch (format) {
	case 2:
		// simple cross, alternating stipple effect
		for (i = 0; i < size; i += 2) {
			// vertical
			data[CH_POINT(middle, i, size)] = 0xfe;

			// horizontal
			data[CH_POINT(i, middle, size)] = 0xfe;
		}
		break;
	case 3:
		// small cross in center
		{
			int length = max(0, size / 8);

			data[CH_POINT(middle, middle, size)] = 0xfe;
			for (i = 1; i <= length; ++i) {
				int p1 = CH_POINT(middle - i, middle, size);
				int p2 = CH_POINT(middle + i, middle, size);
				int p3 = CH_POINT(middle, middle - i, size);
				int p4 = CH_POINT(middle, middle + i, size);

				data[p1] = 0xfe;
				data[p2] = 0xfe;
				data[p3] = 0xfe;
				data[p4] = 0xfe;
			}
		}
		break;
	case 4:
		// just a dot (scale to make square then circle?)
		data[CH_POINT(middle, middle, size)] = 0xfe;
		break;
	case 5:
		// diagonals (middle missing)
		for (i = 0; i < size; ++i) {
			if (i >= middle - 1 && i <= middle + 1) {
				continue;
			}
			data[CH_POINT(i, i, size)] = 0xfe;
			data[CH_POINT(size - 1 - i, i, size)] = 0xfe;
		}
		break;
	case 6:
		// Supposed to be a smiley face, not converting that...
	case 7:
		// Square with dot in centre
		data[CH_POINT(middle, middle, size)] = 0xfe;
		for (i = 2; i <= size - 4; ++i) {
			data[CH_POINT(i, 0, size)] = 0xfe;
			data[CH_POINT(0, i, size)] = 0xfe;
			data[CH_POINT(i, size - 2, size)] = 0xfe;
			data[CH_POINT(size - 2, i, size)] = 0xfe;
		}
		break;
	}
}

/*
* Draw_CopyMPICKeepSize
* Copy data from src to dst but keep unchanged dst->width and dst->height
*/
static void Draw_CopyMPICKeepSize(mpic_t *dst, mpic_t *src)
{
	byte width[sizeof(dst->width)];
	byte height[sizeof(dst->height)];

	// remember particular fields
	memcpy(width, (byte*)&dst->width, sizeof(width));
	memcpy(height, (byte*)&dst->height, sizeof(height));

	// bit by bit copy
	*dst = *src;

	// restore fields
	memcpy((byte*)&dst->width, width, sizeof(width));
	memcpy((byte*)&dst->height, height, sizeof(height));
}

// A lmp that a mod brings is not replaced by an image that was made for the base game's lmp.
// Only the default picture name means that replacement; another name is the user's choice.
static qbool Draw_ConbackLmpOnly(const char *picture)
{
	return strcmp(com_gamedirfile, "qw") && !strcasecmp(picture, "conback") && FS_FileInGameDir("gfx/conback.lmp") && !R_ImageInGameDir("gfx/conback");
}

void OnChange_scr_conpicture(cvar_t *v, char *s, qbool *cancel)
{
	mpic_t *pic_24bit;

	if (scr_conback.value == CONBACK_SOLID) {
		// Defer picture changes until an image background is requested.
		R_TextureReferenceInvalidate(conback.texnum);
		return;
	}

	if (!s[0])
		return;

	// Load the mod's lmp again, as another picture may be shown now.
	if (Draw_ConbackLmpOnly(s) || (Rulesets_IsConservative() && !strcasecmp(s, "conback")))
	{
		Draw_LoadConback(s);
		return;
	}

	if (!(pic_24bit = R_LoadPicImage(va("gfx/%s", s), "conback", 0, 0, TEX_CONSERVATIVE_ALLOW)))
	{
		Com_Printf("Couldn't load image gfx/%s\n", s);
		return;
	}

	Draw_CopyMPICKeepSize(&conback, pic_24bit);
	Draw_AdjustConback();
}

void OnChange_crosshairimage(cvar_t *v, char *s, qbool *cancel)
{
	mpic_t *pic;

	customcrosshair_loaded &= ~CROSSHAIR_IMAGE;

	if (!s[0])
		return;

	if (!(pic = Draw_CachePicInternal(va("crosshairs/%s", s), false, true, TEX_CONSERVATIVE_ALLOW)))
	{
		Com_Printf("Couldn't load image %s\n", s);
		return;
	}

	crosshairpic = *pic;
	customcrosshair_loaded |= CROSSHAIR_IMAGE;
	CachePics_MarkAtlasDirty();
}

void customCrosshair_Init(void)
{
	char ch;
	vfsfile_t *f;
	int i = 0, c;

	customcrosshair_loaded = CROSSHAIR_NONE;
	R_TextureReferenceInvalidate(crosshairtexture_txt.texnum);

	if (!(f = FS_OpenVFS("crosshairs/crosshair.txt", "rb", FS_GAME_OVERRIDE))) {
		return;
	}

	while (i < 64) {
		if (VFS_READ(f, &ch, 1, NULL) != 1) {
			Com_Printf("Invalid format in crosshair.txt (Need 64 X's and O's)\n");
			VFS_CLOSE(f);
			return;
		}
		c = ch;

		if (isspace(c))
			continue;

		if (tolower(c) != 'x' && tolower(c) != 'o') {
			Com_Printf("Invalid format in crosshair.txt (Only X's and O's and whitespace permitted)\n");
			VFS_CLOSE(f);
			return;
		}
		customcrosshairdata[i++] = (c == 'x' || c == 'X') ? 0xfe : 0xff;
	}

	VFS_CLOSE(f);
	crosshairtexture_txt.texnum = R_LoadTexture("cross:custom", 8, 8, customcrosshairdata, TEX_ALPHA, 1);
	crosshairtexture_txt.sl = crosshairtexture_txt.tl = 0;
	crosshairtexture_txt.sh = crosshairtexture_txt.th = 1;
	customcrosshair_loaded |= CROSSHAIR_TXT;
	CachePics_MarkAtlasDirty();
}

static int CrosshairPixelSize(void)
{
	// 0 = 8, 1 = 16 etc
	return pow(2, 3 + (int)bound(0, crosshairscale.integer, 5));
}

static void BuildBuiltinCrosshairs(void)
{
	int i;
	char str[256] = {0};
	int crosshair_size = CrosshairPixelSize();
	byte* crosshair_buffer = (byte*)Q_malloc(crosshair_size * crosshair_size);

	if (!(customcrosshair_loaded & CROSSHAIR_IMAGE)) {
		memset(&crosshairpic, 0, sizeof(crosshairpic));
	}
	for (i = 0; i < NUMCROSSHAIRS; i++) {
		snprintf(str, sizeof(str), "cross:hardcoded%d", i);
		CreateBuiltinCrosshair(crosshair_buffer, crosshair_size, i + 2);
		crosshairs_builtin[i].texnum = R_LoadTexture (str, crosshair_size, crosshair_size, crosshair_buffer, TEX_ALPHA, 1);
		crosshairs_builtin[i].sl = crosshairs_builtin[i].tl = 0;
		crosshairs_builtin[i].sh = crosshairs_builtin[i].th = 1;
		crosshairs_builtin[i].height = crosshairs_builtin[i].width = 16;

		renderer.TextureWrapModeClamp(crosshairs_builtin[i].texnum);
	}
	Q_free(crosshair_buffer);
	current_crosshair_pixel_size = crosshair_size;
	CachePics_MarkAtlasDirty();
}

void Draw_InitCrosshairs(void)
{
	char str[256] = {0};

	BuildBuiltinCrosshairs();
	customCrosshair_Init(); // safe re-init

	snprintf(str, sizeof(str), "%s", crosshairimage.string);
	Cvar_Set(&crosshairimage, str);
}

float overall_alpha = 1.0;

void Draw_SetOverallAlpha(float alpha)
{
	clamp(alpha, 0.0, 1.0);
	overall_alpha = alpha;
}

float Draw_MultiplyOverallAlpha(float alpha)
{
	float old = overall_alpha;

	overall_alpha *= alpha;

	return old;
}

qbool draw_additive = false;

// Images and fills drawn while this is set are added to what is under them.
void Draw_SetAdditive(qbool additive)
{
	draw_additive = additive;
}

void Draw_EnableScissorRectangle(float x, float y, float width, float height)
{
	float resdif_w = (glwidth / (float)vid.conwidth);
	float resdif_h = (glheight / (float)vid.conheight);

	R_EnableScissorTest(
		Q_rint(x * resdif_w),
		Q_rint((vid.conheight - (y + height)) * resdif_h),
		Q_rint(width * resdif_w),
		Q_rint(height * resdif_h)
	);
}

void Draw_EnableScissor(float left, float right, float top, float bottom)
{
	Draw_EnableScissorRectangle(left, top, (right - left), (bottom - top));
}

void Draw_DisableScissor(void)
{
	R_DisableScissorTest();
}

//=============================================================================
// Support Routines
wadpic_t wad_pictures[WADPIC_PIC_COUNT];

mpic_t *Draw_CacheWadPic(char *name, int code)
{
	static mpic_t optional_faces[3];
	qbool optional_face = code == WADPIC_FACE_QUADINVU ||
		code == WADPIC_FACE_QUADINVI || code == WADPIC_FACE_QUADINVUI;
	qbool missing_optional_lump = true;
	const int flags = TEX_ALPHA | TEX_CONSERVATIVE_ALLOW;
	qpic_t *p;
	mpic_t *pic, *pic_24bit;
	wadpic_t* wadpic = NULL;

	if (code >= 0 && code < WADPIC_PIC_COUNT) {
		wadpic = &wad_pictures[code];
	}

	if (optional_face) {
		p = W_LumpExists(name) ? W_GetLumpName(name) : NULL;
	} else {
		p = W_GetLumpName(name);
	}
	missing_optional_lump = optional_face && !p;

	pic = (mpic_t *)p;
	if (wadpic) {
		strlcpy(wadpic->name, name, sizeof(wadpic->name));
		wadpic->pic = pic;
	}

	if ((pic_24bit = R_LoadPicImage(va("textures/wad/%s", name), name, 0, 0, flags)) ||
		(pic_24bit = R_LoadPicImage(va("gfx/%s", name), name, 0, 0, flags)))
	{
		if (missing_optional_lump) {
			pic = &optional_faces[code - WADPIC_FACE_QUADINVU];
			memset(pic, 0, sizeof(*pic));
			pic->width = 24;
			pic->height = 24;
			wadpic->pic = pic;
		}
		// Only keep the size info from the lump. The other stuff is copied from the 24 bit image.
		pic->sh		= pic_24bit->sh;
		pic->sl		= pic_24bit->sl;
		pic->texnum = pic_24bit->texnum;
		pic->th		= pic_24bit->th;
		pic->tl		= pic_24bit->tl;

		if (code == WADPIC_SB_IBAR) {
			CachePics_LoadAmmoPics(pic);
		}

		return pic;
	}

	if (missing_optional_lump) {
		return NULL;
	}

	R_LoadPicTexture(name, pic, p->data);

	if (code == WADPIC_SB_IBAR) {
		CachePics_LoadAmmoPics(pic);
	}

	return pic;
}

//
// Loads an image into the cache.
// Variables:
//		crash - Crash the client if loading fails.
//		only24bit - Don't fall back to loading the normal 8-bit texture if
//					loading the 24-bit version fails.
//
static mpic_t *Draw_CachePicInternal(const char *path, qbool crash, qbool only24bit, int flags)
{
	char stripped_path[MAX_PATH];
	char lmp_path[MAX_PATH];
	mpic_t *fpic;
	mpic_t *pic_24bit;
	qpic_t *dat;
	int lmp_len = 0;
	qbool lmp_only;

	// Check if the picture was already cached, if so inc refcount.
	if ((fpic = CachePic_Find(path, true))) {
		return fpic;
	}

	// Get the filename without extension.
	COM_StripExtension(path, stripped_path, sizeof(stripped_path));
	snprintf(lmp_path, MAX_PATH, "%s.lmp", stripped_path);

	// Try loading the pic from disk.

	// Only load the 24-bit version of the picture.
	if (only24bit) {
		if (!(pic_24bit = R_LoadPicImage(path, NULL, 0, 0, TEX_ALPHA | flags))) {
			if(crash) {
				Sys_Error ("Draw_CachePicSafe: failed to load %s", path);
			}
			return NULL;
		}

		/* This will make a copy of the pic struct */
		return CachePic_Add(path, pic_24bit);
	}

	// Load the ".lmp" file.
	dat = (qpic_t *)FS_LoadGameTempFile(lmp_path, &lmp_len);
	if (dat && lmp_len < 8) {
		dat = NULL;
	}
	if (dat) {
		SwapPic (dat);
		// Ignore a lmp whose header claims more pixels than the file holds.
		if (dat->width <= 0 || dat->height <= 0 || (long long)dat->width * dat->height > lmp_len - 8) {
			dat = NULL;
		}
	}

	// A lmp that a mod brings is not replaced by an image that was made for the base game's lmp.
	lmp_only = dat && strcmp(com_gamedirfile, "qw") && FS_FileInGameDir(lmp_path) && !R_ImageInGameDir(path);

	// Try loading the 24-bit picture.
	// If that fails load the data for the lmp instead.
	if (!lmp_only && (pic_24bit = R_LoadPicImage(path, NULL, 0, 0, TEX_ALPHA))) {
		// Only use the lmp-data if there was one.
		if (dat) {
			pic_24bit->width = dat->width;
			pic_24bit->height = dat->height;
		}
		return CachePic_Add(path, pic_24bit);
	}
	else if (dat) {
		mpic_t tmp = {0};
		tmp.width = dat->width;
		tmp.height = dat->height;
		R_LoadPicTexture(path, &tmp, dat->data);
		return CachePic_Add(path, &tmp);
	}
	else {
		if(crash) {
			Sys_Error ("Draw_CachePicSafe: failed to load %s", path);
		}
		return NULL;
	}
}

mpic_t *Draw_CachePicSafe(const char *path, qbool crash, qbool only24bit)
{
	return Draw_CachePicInternal(path, crash, only24bit, 0);
}

static const char* cache_pic_paths[] = {
	"gfx/pause.lmp",
	"gfx/loading.lmp",
	"gfx/box_tl.lmp",
	"gfx/box_ml.lmp",
	"gfx/box_bl.lmp",
	"gfx/box_tm.lmp",
	"gfx/box_mm.lmp",
	"gfx/box_mm2.lmp",
	"gfx/box_bm.lmp",
	"gfx/box_tr.lmp",
	"gfx/box_mr.lmp",
	"gfx/box_br.lmp",
	"gfx/ttl_main.lmp",
	"gfx/mainmenu.lmp",
	"gfx/menudot1.lmp",
	"gfx/menudot2.lmp",
	"gfx/menudot3.lmp",
	"gfx/menudot4.lmp",
	"gfx/menudot5.lmp",
	"gfx/menudot6.lmp",
	"gfx/ttl_sgl.lmp",
	"gfx/qplaque.lmp",
	"gfx/sp_menu.lmp",
	"gfx/p_load.lmp",
	"gfx/p_save.lmp",
	"gfx/p_multi.lmp",
	"gfx/ranking.lmp",
	"gfx/complete.lmp",
	"gfx/inter.lmp",
	"gfx/finale.lmp"
};

static qbool Draw_HasConservativeAsset(const char *path)
{
	vfsfile_t *file = FS_OpenAssetWithDefaultChecksums(path);
	if (!file) {
		Com_Printf("conservative needs an original copy of %s in the game search path.\n", path);
		return false;
	}
	VFS_CLOSE(file);
	return true;
}

// These are the graphics that client startup and Draw_Precache require.
qbool Draw_CheckConservativeAssets(void)
{
	int i;
	if (!Draw_HasConservativeAsset("gfx/palette.lmp") || !Draw_HasConservativeAsset("gfx/colormap.lmp")) {
		return false;
	}
	for (i = 0; i < CACHEPIC_NUM_OF_PICS; ++i) {
		if (!Draw_HasConservativeAsset(cache_pic_paths[i])) {
			return false;
		}
	}
	return true;
}

qbool Draw_KeepOffAtlas(const char* path)
{
	int i;
	qbool result = false;

	// Tiled backgrounds: atlas not suitable for tiling, so keep off atlas
	for (i = CACHEPIC_BOX_TL; i <= CACHEPIC_BOX_BR && !result; ++i) {
		result |= !strcmp(path, cache_pic_paths[i]);
	}

	// Single-player & main menu items - take up too much space for no high-performance path
	for (i = CACHEPIC_TTL_MAIN; i <= CACHEPIC_P_MULTI && !result; ++i) {
		result |= !strcmp(path, cache_pic_paths[i]);
	}

	// Single-player intermission titles
	for (i = CACHEPIC_COMPLETE; i <= CACHEPIC_FINALE && !result; ++i) {
		result |= !strcmp(path, cache_pic_paths[i]);
	}

	R_TraceAPI("Draw_KeepOffAtlas(%s) = %s\n", path, result ? "true" : "false");
	return result;
}

mpic_t *Draw_CachePic(cache_pic_id_t id)
{
	if (id < 0 || id >= CACHEPIC_NUM_OF_PICS) {
		Sys_Error("Draw_CachePic(%d) - out of range", id);
	}

	return Draw_CachePicSafe(cache_pic_paths[id], true, false);
}

static void Draw_Precache(void)
{
	int i;
	for (i = 0; i < CACHEPIC_NUM_OF_PICS; ++i) {
		Draw_CachePic(i);
	}
}

void Draw_Shutdown(void)
{
	W_FreeWadFile();
}

void Draw_Init (void)
{
	extern void HUD_Common_Reset_Group_Pics(void);
	extern void Draw_Charset_Init(void);

	Draw_Charset_Init();

	if (!host_initialized) {
		Cvar_SetCurrentGroup(CVAR_GROUP_CONSOLE);
		Cvar_Register(&scr_conalpha);
		Cvar_Register(&scr_conback);
		Cvar_Register(&scr_concolor);
		Cvar_Register(&scr_conpicture);
		Cvar_Register(&r_smoothtext);

		Cvar_SetCurrentGroup(CVAR_GROUP_SCREEN);
		Cvar_Register(&scr_menualpha);
		Cvar_Register(&scr_menudrawhud);
		Cvar_Register(&r_smoothimages);
		Cvar_Register(&r_smoothalphahack);

		Cvar_SetCurrentGroup(CVAR_GROUP_CROSSHAIR);
		Cvar_Register(&crosshairimage);
		Cvar_Register(&crosshairalpha);
		Cvar_Register(&crosshairscale);
		Cvar_Register(&crosshairscalemethod);
		Cvar_Register(&r_smoothcrosshair);

		Cvar_ResetCurrentGroup();
	}

	draw_disc = draw_backtile = NULL;

	W_LoadWadFile("gfx.wad"); // Safe re-init.
	CachePics_Shutdown();
	HUD_Common_Reset_Group_Pics();

	R_Texture_Init();  // Probably safe to re-init now.

	// Clear the scrap, should be called ASAP after textures initialization
	CachePics_Init();

	// Load the console background and the charset by hand, because we need to write the version
	// string into the background before turning it into a texture.
	Draw_InitCharset(); // Safe re-init.
	Draw_InitConback(); // Safe re-init.

	// Load the crosshair pics
	Draw_InitCrosshairs();

	// Get the other pics we need.
	draw_disc     = Draw_CacheWadPic("disc", WADPIC_DISC);
	draw_backtile = Draw_CacheWadPic("backtile", WADPIC_BACKTILE);

	Draw_Precache();
}

qbool CL_MultiviewGetCrosshairCoordinates(qbool use_screen_coords, float* cross_x, float* cross_y, qbool* half_size);

void Draw_Crosshair (void)
{
	float x = 0.0, y = 0.0, ofs1, ofs2, sh, th, sl, tl;
	byte col[4];
	extern vrect_t scr_vrect;
	float crosshair_scale = (crosshairscalemethod.integer ? 1 : ((float)glwidth / 320));
	int crosshair_pixel_size = CrosshairPixelSize();
	qbool half_size = false;

	if (current_crosshair_pixel_size != crosshair_pixel_size) {
		BuildBuiltinCrosshairs();
	}

	if ((crosshair.value >= 2 && crosshair.value <= NUMCROSSHAIRS + 1) ||
		((customcrosshair_loaded & CROSSHAIR_TXT) && crosshair.value == 1) ||
		(customcrosshair_loaded & CROSSHAIR_IMAGE)) {
		texture_ref texnum;
		int width2d = VID_RenderWidth2D();
		int height2d = VID_RenderHeight2D();

		if (!crosshairalpha.value) {
			return;
		}

		if (!CL_MultiviewGetCrosshairCoordinates(true, &x, &y, &half_size)) {
			return;
		}

		R_OrthographicProjection(0, width2d, height2d, 0, -99999, 99999);

		x += (crosshairscalemethod.integer ? 1 : (float)width2d / vid.width) * cl_crossx.value;
		y += (crosshairscalemethod.integer ? 1 : (float)height2d / vid.height) * cl_crossy.value;

		col[0] = crosshaircolor.color[0];
		col[1] = crosshaircolor.color[1];
		col[2] = crosshaircolor.color[2];
		col[3] = bound(0, crosshairalpha.value, 1) * 255;

		if (customcrosshair_loaded & CROSSHAIR_IMAGE) {
			texnum = crosshairpic.texnum;
			ofs1 = (crosshairpic.width * 0.5f - 0.5f) * bound(0, crosshairsize.value, 20);
			ofs2 = (crosshairpic.height * 0.5f + 0.5f) * bound(0, crosshairsize.value, 20);

			sh = crosshairpic.sh;
			sl = crosshairpic.sl;
			th = crosshairpic.th;
			tl = crosshairpic.tl;
		}
		else {
			mpic_t* pic = ((crosshair.value >= 2) ? &crosshairs_builtin[(int)crosshair.value - 2] : &crosshairtexture_txt);

			texnum = pic->texnum;
			ofs1 = (crosshair_pixel_size * 0.5f - 0.5f) * crosshair_scale * bound(0, crosshairsize.value, 20);
			ofs2 = (crosshair_pixel_size * 0.5f + 0.5f) * crosshair_scale * bound(0, crosshairsize.value, 20);

			sh = pic->sh;
			sl = pic->sl;
			th = pic->th;
			tl = pic->tl;
		}

		if (half_size) {
			ofs1 *= 0.5f;
			ofs2 *= 0.5f;
		}

		R_DrawImage(x - ofs1, y - ofs1, ofs1 + ofs2, ofs1 + ofs2, sl, tl, sh - sl, th - tl, col, false, texnum, false, true);

		R_OrthographicProjection(0, vid.width, vid.height, 0, -99999, 99999);
	}
	else if (crosshair.value) {
		// Multiview
		Draw_SetCrosshairTextMode(true);
		if (CL_MultiviewInsetEnabled()) {
			if (CL_MultiviewInsetView()) {
				int width2d = VID_RenderWidth2D();
				int height2d = VID_RenderHeight2D();

				if (!CL_MultiviewGetCrosshairCoordinates(true, &x, &y, &half_size)) {
					return;
				}

				// convert from 3d to 2d
				x = (x * vid.width) / width2d;
				y = (y * vid.height) / height2d;

				// x = vid.width - (vid.width / 3) / 2 - 4
				// y = (vid.height / 3) / 2 - 2,
				Draw_Character(x - 4, y - 4, '+');
			}
			else {
				Draw_Character(scr_vrect.x + scr_vrect.width / 2 - 4 + cl_crossx.value, scr_vrect.y + scr_vrect.height / 2 - 4 + cl_crossy.value, '+');
			}
		}
		else if (CL_MultiviewActiveViews() == 2) {
			Draw_Character(vid.width / 2 - 4, vid.height * 3 / 4 - 2, '+');
			Draw_Character(vid.width / 2 - 4, vid.height / 4 - 2, '+');
		}
		else if (CL_MultiviewActiveViews() == 3) {
			Draw_Character(vid.width / 2 - 4, vid.height / 4 - 2, '+');
			Draw_Character(vid.width / 4 - 4, vid.height / 2 + vid.height / 4 - 2, '+');
			Draw_Character(vid.width / 2 + vid.width / 4 - 4, vid.height / 2 + vid.height / 4 - 2, '+');
		}
		else if (CL_MultiviewActiveViews() == 4) {
			Draw_Character(vid.width / 4 - 4, vid.height / 4 - 2, '+');
			Draw_Character(vid.width / 2 + vid.width / 4 - 4, vid.height / 4 - 2, '+');
			Draw_Character(vid.width / 4 - 4, vid.height / 2 + vid.height / 4 - 2, '+');
			Draw_Character(vid.width / 2 + vid.width / 4 - 4, vid.height / 2 + vid.height / 4 - 2, '+');
		}
		else {
			Draw_Character(scr_vrect.x + scr_vrect.width / 2 - 4 + cl_crossx.value, scr_vrect.y + scr_vrect.height / 2 - 4 + cl_crossy.value, '+');
		}
		Draw_SetCrosshairTextMode(false);
	}
}

void Draw_TextBox(float x, float y, int width, int lines)
{
	mpic_t *p;
	int cx, cy, n;

	// draw left side
	cx = x;
	cy = y;
	p = Draw_CachePic (CACHEPIC_BOX_TL);
	Draw_TransPic (cx, cy, p);
	p = Draw_CachePic (CACHEPIC_BOX_ML);
	for (n = 0; n < lines; n++)
	{
		cy += 8;
		Draw_TransPic (cx, cy, p);
	}

	p = Draw_CachePic (CACHEPIC_BOX_BL);
	Draw_TransPic (cx, cy+8, p);

	// Draw middle.
	cx += 8;
	while (width > 0)
	{
		cy = y;
		p = Draw_CachePic (CACHEPIC_BOX_TM);
		Draw_TransPic (cx, cy, p);
		p = Draw_CachePic (CACHEPIC_BOX_MM);

		for (n = 0; n < lines; n++)
		{
			cy += 8;
			if (n == 1)
				p = Draw_CachePic (CACHEPIC_BOX_MM2);
			Draw_TransPic (cx, cy, p);
		}

		p = Draw_CachePic (CACHEPIC_BOX_BM);
		Draw_TransPic (cx, cy+8, p);
		width -= 2;
		cx += 16;
	}

	// Draw right side.
	cy = y;
	p = Draw_CachePic (CACHEPIC_BOX_TR);
	Draw_TransPic (cx, cy, p);
	p = Draw_CachePic (CACHEPIC_BOX_MR);

	for (n = 0; n < lines; n++)
	{
		cy += 8;
		Draw_TransPic (cx, cy, p);
	}

	p = Draw_CachePic (CACHEPIC_BOX_BR);
	Draw_TransPic (cx, cy+8, p);
}

// This repeats a 64 * 64 tile graphic to fill the screen around a sized down refresh window.
void Draw_TileClear(int x, int y, int w, int h)
{
	byte white[4] = { 255, 255, 255, 255 };

	R_DrawImage(x, y, w, h, x / 64.0, y / 64.0, w / 64.0, h / 64.0, white, false, draw_backtile->texnum, false, false);
}

void Draw_AlphaRectangleRGB(float x, float y, float w, float h, float thickness, qbool fill, color_t color)
{
	byte bytecolor[4];

	// Is alpha 0?
	if ((byte)(color >> 24 & 0xFF) == 0) {
		return;
	}

	COLOR_TO_RGBA(color, bytecolor);
	thickness = max(0, thickness);

	R_DrawAlphaRectangleRGB(x, y, w, h, thickness, fill, bytecolor);
}

void Draw_AlphaRectangle (int x, int y, int w, int h, byte c, float thickness, qbool fill, float alpha)
{
	Draw_AlphaRectangleRGB(x, y, w, h, thickness, fill,
		RGBA_TO_COLOR(host_basepal[c * 3], host_basepal[c * 3 + 1], host_basepal[c * 3 + 2], (byte)(alpha * 255)));
}

void Draw_AlphaFillRGB(float x, float y, float w, float h, color_t color)
{
	Draw_AlphaRectangleRGB(x, y, w, h, 1, true, color);
}

// Unlike Draw_AlphaFillRGB, keeps the fractions of the position and size.
void Draw_AlphaFillRGBFloat(float x, float y, float w, float h, color_t color)
{
	byte bytecolor[4];

	if ((byte)(color >> 24 & 0xFF) == 0) {
		return;
	}

	COLOR_TO_RGBA(color, bytecolor);
	R_DrawRectangle(x, y, w, h, bytecolor);
}

void Draw_AlphaFill(float x, float y, float w, float h, byte c, float alpha)
{
	Draw_AlphaRectangle(x, y, w, h, c, 1, true, alpha);
}

void Draw_Fill (int x, int y, int w, int h, byte c)
{
	Draw_AlphaFill(x, y, w, h, c, 1);
}

void Draw_AlphaLineRGB (float x_start, float y_start, float x_end, float y_end, float thickness, color_t color)
{
	byte bytecolor[4];

	COLOR_TO_RGBA_PREMULT(color, bytecolor);

	R_Draw_LineRGB(thickness, bytecolor, x_start, y_start, x_end, y_end);
}

void Draw_AlphaLine (float x_start, float y_start, float x_end, float y_end, float thickness, byte c, float alpha)
{
	Draw_AlphaLineRGB (x_start, y_start, x_end, y_end, thickness,
		RGBA_TO_COLOR(host_basepal[c * 3], host_basepal[c * 3 + 1], host_basepal[c * 3 + 2], 255));
}

void Draw_Polygon(int x, int y, vec3_t *vertices, int num_vertices, color_t color)
{
	R_Draw_Polygon(x, y, vertices, num_vertices, color);
}

static void Draw_AlphaPieSliceRGB (int x, int y, float radius, float startangle, float endangle, float thickness, qbool fill, color_t color)
{
	R_Draw_AlphaPieSliceRGB(x, y, radius, startangle, endangle, thickness, fill, color);
}

void Draw_AlphaPieSlice (int x, int y, float radius, float startangle, float endangle, float thickness, qbool fill, byte c, float alpha)
{
	Draw_AlphaPieSliceRGB (x, y, radius, startangle, endangle, thickness, fill,
		RGBA_TO_COLOR(host_basepal[c * 3], host_basepal[c * 3 + 1], host_basepal[c * 3 + 2], (byte)Q_rint(255 * alpha)));
}

void Draw_AlphaCircleRGB(float x, float y, float radius, float thickness, qbool fill, color_t color)
{
	Draw_AlphaPieSliceRGB (x, y, radius, 0, 2 * M_PI, thickness, fill, color);
}

void Draw_AlphaCircle(float x, float y, float radius, float thickness, qbool fill, byte c, float alpha)
{
	Draw_AlphaPieSlice (x, y, radius, 0, 2 * M_PI, thickness, fill, c, alpha);
}

void Draw_AlphaCircleOutlineRGB(float x, float y, float radius, float thickness, color_t color)
{
	Draw_AlphaCircleRGB(x, y, radius, thickness, false, color);
}

void Draw_AlphaCircleOutline(float x, float y, float radius, float thickness, byte color, float alpha)
{
	Draw_AlphaCircle(x, y, radius, thickness, false, color, alpha);
}

void Draw_AlphaCircleFillRGB(float x, float y, float radius, color_t color)
{
	Draw_AlphaCircleRGB(x, y, radius, 1.0, true, color);
}

void Draw_AlphaCircleFill(float x, float y, float radius, byte color, float alpha)
{
	Draw_AlphaCircle(x, y, radius, 1.0, true, color, alpha);
}

//
// SCALE versions of some functions
//

//=============================================================================
// Draw picture functions
//=============================================================================
void Draw_SAlphaSubPic2(float x, float y, mpic_t *pic, int src_x, int src_y, int src_width, int src_height, float scale_x, float scale_y, float alpha)
{
	float newsl, newtl, newsh, newth;
    float oldglwidth, oldglheight;

    oldglwidth = pic->sh - pic->sl;
    oldglheight = pic->th - pic->tl;

    newsl = pic->sl + (src_x * oldglwidth) / (float)pic->width;
    newsh = newsl + (src_width * oldglwidth) / (float)pic->width;

    newtl = pic->tl + (src_y * oldglheight) / (float)pic->height;
    newth = newtl + (src_height * oldglheight) / (float)pic->height;

	alpha *= overall_alpha;

	R_Draw_SAlphaSubPic2(x, y, pic, src_width, src_height, newsl, newtl, newsh, newth, scale_x, scale_y, alpha);
}

void Draw_SColoredSubPic2(float x, float y, mpic_t *pic, int src_x, int src_y, int src_width, int src_height, float scale_x, float scale_y, int r, int g, int b, float alpha)
{
	float newsl, newtl, newsh, newth;
	float oldglwidth, oldglheight;

	oldglwidth = pic->sh - pic->sl;
	oldglheight = pic->th - pic->tl;

	newsl = pic->sl + (src_x * oldglwidth) / (float)pic->width;
	newsh = newsl + (src_width * oldglwidth) / (float)pic->width;

	newtl = pic->tl + (src_y * oldglheight) / (float)pic->height;
	newth = newtl + (src_height * oldglheight) / (float)pic->height;

	alpha *= overall_alpha;

	R_Draw_SColoredSubPic2(x, y, pic, src_width, src_height, newsl, newtl, newsh, newth,
		scale_x, scale_y, bound(0, r, 255) / 255.0f, bound(0, g, 255) / 255.0f,
		bound(0, b, 255) / 255.0f, alpha);
}

// Unlike Draw_SColoredSubPic2, the source rectangle may start and end inside a texel.
void Draw_SColoredSubPicFloat(float x, float y, mpic_t *pic, float src_x, float src_y, float src_width, float src_height, float scale_x, float scale_y, int r, int g, int b, float alpha)
{
	float oldglwidth = pic->sh - pic->sl;
	float oldglheight = pic->th - pic->tl;
	float newsl = pic->sl + (src_x * oldglwidth) / (float)pic->width;
	float newsh = newsl + (src_width * oldglwidth) / (float)pic->width;
	float newtl = pic->tl + (src_y * oldglheight) / (float)pic->height;
	float newth = newtl + (src_height * oldglheight) / (float)pic->height;
	byte color[4];

	alpha *= overall_alpha;
	color[0] = (byte)(bound(0, r, 255) / 255.0f * 255);
	color[1] = (byte)(bound(0, g, 255) / 255.0f * 255);
	color[2] = (byte)(bound(0, b, 255) / 255.0f * 255);
	color[3] = (byte)(alpha * 255);

	R_DrawImage(x, y, scale_x * src_width, scale_y * src_height, newsl, newtl, newsh - newsl, newth - newtl, color, false, pic->texnum, false, false);
}

void Draw_SAlphaSubPic(float x, float y, mpic_t *pic, int src_x, int src_y, int src_width, int src_height, float scale, float alpha)
{
	Draw_SAlphaSubPic2(x, y, pic, src_x, src_y, src_width, src_height, scale, scale, alpha);
}

void Draw_SSubPic(float x, float y, mpic_t *gl, int srcx, int srcy, int width, int height, float scale)
{
	Draw_SAlphaSubPic(x, y, gl, srcx, srcy, width, height, scale, 1);
}

void Draw_AlphaSubPic(float x, float y, mpic_t *pic, int srcx, int srcy, int width, int height, float alpha)
{
	Draw_SAlphaSubPic(x, y, pic, srcx, srcy, width, height, 1, alpha);
}

void Draw_SubPic(float x, float y, mpic_t *pic, int srcx, int srcy, int width, int height)
{
	Draw_SAlphaSubPic(x, y, pic, srcx, srcy, width, height, 1, 1);
}

void Draw_AlphaPic(float x, float y, mpic_t *pic, float alpha)
{
	Draw_SAlphaSubPic(x , y, pic, 0, 0, pic->width, pic->height, 1, alpha);
}

void Draw_SAlphaPic(float x, float y, mpic_t *gl, float alpha, float scale)
{
	Draw_SAlphaSubPic(x ,y , gl, 0, 0, gl->width, gl->height, scale, alpha);
}

void Draw_SPic(float x, float y, mpic_t *gl, float scale)
{
	Draw_SAlphaSubPic (x, y, gl, 0, 0, gl->width, gl->height, scale, 1.0);
}

void Draw_FitPic(float x, float y, int fit_width, int fit_height, mpic_t *gl)
{
    float sw, sh;
    sw = (float) fit_width / (float) gl->width;
    sh = (float) fit_height / (float) gl->height;
    Draw_SPic(x, y, gl, min(sw, sh));
}

void Draw_FitPicAlpha(float x, float y, int fit_width, int fit_height, mpic_t *gl, float alpha)
{
	float sw, sh;
	sw = (float) fit_width / (float) gl->width;
	sh = (float) fit_height / (float) gl->height;
	Draw_SAlphaPic(x, y, gl, alpha, min(sw, sh));
}

void Draw_FitPicAlphaCenter(float x, float y, int fit_width, int fit_height, mpic_t* gl, float alpha)
{
	float sw, sh, scale;
	sw = (float)fit_width / (float)gl->width;
	sh = (float)fit_height / (float)gl->height;
	scale = min(sw, sh);
	Draw_SAlphaPic(x + (fit_width - scale * gl->width) / 2.0f, y + (fit_height - scale * gl->height) / 2.0f, gl, alpha, scale);
}

void Draw_STransPic(float x, float y, mpic_t *pic, float scale)
{
    Draw_SPic(x, y, pic, scale);
}

void Draw_Pic(float x, float y, mpic_t *pic)
{
	Draw_SAlphaSubPic(x, y, pic, 0, 0, pic->width, pic->height, 1, 1);
}

void Draw_TransPic(float x, float y, mpic_t *pic)
{
	Draw_Pic(x, y, pic);
}

static char last_mapname[MAX_QPATH] = {0};
static mpic_t *last_lvlshot = NULL;

// If conwidth or conheight changes, adjust conback sizes too.
void Draw_AdjustConback(void)
{
	conback.width  = vid.conwidth;
	conback.height = vid.conheight;

	if (last_lvlshot) {
		// Resize.
		last_lvlshot->width = conback.width;
		last_lvlshot->height = conback.height;
	}
}

static void Draw_DeleteOldLevelshot(mpic_t* pic)
{
	if (pic && R_TextureReferenceIsValid(pic->texnum)) {
		R_DeleteTexture(&pic->texnum);
		if (!CachePic_RemoveByPic(pic)) {
			R_TextureReferenceInvalidate(pic->texnum);
		}
	}
}

void Draw_ClearConback(void)
{
	R_TextureReferenceInvalidate(conback.texnum);
	last_lvlshot = NULL;
	last_mapname[0] = 0;
}

static void Draw_LoadConback(const char *picture)
{
	qpic_t *cb;
	mpic_t *pic_24bit;
	int len;

	if (!glConfig.initialized) {
		return;
	}

	if (Rulesets_IsConservative() && !Draw_ConbackLmpOnly(picture) && (pic_24bit = R_LoadPicImage(va("gfx/%s", picture), "conback", 0, 0, TEX_ALPHA | TEX_CONSERVATIVE_ALLOW))) {
		Draw_CopyMPICKeepSize(&conback, pic_24bit);
		Draw_AdjustConback();
		return;
	}

	if (!(cb = (qpic_t *)FS_LoadGameHeapFile("gfx/conback.lmp", &len))) {
		Sys_Error("Couldn't load gfx/conback.lmp");
		return;
	}
	if (len < 8) {
		Sys_Error("Draw_LoadConback: gfx/conback.lmp is %d bytes, shorter than its 8-byte header", len);
	}
	SwapPic (cb);

	// Any size is accepted, as long as the header does not claim more pixels than the file holds.
	if (cb->width <= 0 || cb->height <= 0) {
		Sys_Error("Draw_LoadConback: gfx/conback.lmp has an invalid size of %dx%d", cb->width, cb->height);
	}
	if ((long long)cb->width * cb->height > len - 8) {
		Sys_Error("Draw_LoadConback: gfx/conback.lmp claims %dx%d pixels but holds only %d bytes of them", cb->width, cb->height, len - 8);
	}

	if (!Draw_ConbackLmpOnly(picture) && (pic_24bit = R_LoadPicImage(va("gfx/%s", picture), "conback", 0, 0, TEX_ALPHA))) {
		Draw_CopyMPICKeepSize(&conback, pic_24bit);
	}
	else {
		conback.width = cb->width;
		conback.height = cb->height;
		R_LoadPicTexture("conback", &conback, cb->data);
	}

	Draw_AdjustConback();

	// Free loaded console.
	Q_free(cb);
}

void Draw_InitConback(void)
{
	// Level shots init. It's cache based so don't free!
	// Expect the cache to be wiped thus render the old data invalid
	Draw_DeleteOldLevelshot(last_lvlshot);
	Draw_ClearConback();

	if (scr_conback.value != CONBACK_SOLID) {
		Draw_LoadConback(scr_conpicture.string);
	}
}

void Draw_ConsoleBackground(int lines)
{
	mpic_t *lvlshot = NULL;
	float alpha = SCR_NEED_CONSOLE_BACKGROUND ? 1 : bound(0, scr_conalpha.value, 1);
	int y = lines - vid.height + (cls.state == ca_active ? (int)con_shift.value : 0);

	if (scr_conback.value == CONBACK_SOLID) {
		const byte *rgb = scr_concolor.color;

		Draw_AlphaFillRGB(0, y, vid.width, vid.height, RGBA_TO_COLOR(rgb[0], rgb[1], rgb[2], (byte)(alpha * 255)));
		return;
	}

	if (!R_TextureReferenceIsValid(conback.texnum)) {
		Draw_LoadConback(scr_conpicture.string);
	}

	if (host_mapname.string[0] && (scr_conback.value == CONBACK_MAP_ALWAYS ||
	    (scr_conback.value == CONBACK_MAP_ON_LOAD && SCR_NEED_CONSOLE_BACKGROUND)))
	{
		// Here we limit the levelshot lookup to once per level,
		// as a missing image would otherwise be looked up every frame.
		if (strncmp(host_mapname.string, last_mapname, sizeof(last_mapname))) {
			char name[MAX_QPATH];
			mpic_t* old_levelshot = last_lvlshot;

			snprintf(name, sizeof(name), "textures/levelshots/%s.xxx", host_mapname.string);
			if ((last_lvlshot = Draw_CachePicInternal(name, false, true, TEX_CONSERVATIVE_ALLOW))) {
				// Resize.
				last_lvlshot->width  = conback.width;
				last_lvlshot->height = conback.height;
			}
			if (last_lvlshot != old_levelshot) {
				Draw_DeleteOldLevelshot(old_levelshot);
			}

			strlcpy(last_mapname, host_mapname.string, sizeof(last_mapname)); // Save.
		}

		lvlshot = last_lvlshot;
	}

	if (alpha) {
		Draw_AlphaPic(0, y, lvlshot ? lvlshot : &conback, alpha * overall_alpha);
	}
}

void Draw_FadeScreen(float alpha)
{
	alpha = bound(0, alpha, 1) * overall_alpha;
	if (!alpha) {
		return;
	}

	R_Draw_FadeScreen(alpha);

	Sbar_Changed();
}

//=============================================================================
// Draws the little blue disc in the corner of the screen.
// Call before beginning any disc IO.
void Draw_BeginDisc (void)
{
	extern cvar_t r_drawdisc;

	if (!draw_disc || !r_drawdisc.integer) {
		return;
	}

	// Intel cards, most notably Intel 915GM/910GML has problems with
	// writing directly to the front buffer and then flipping the back buffer,
	// so don't draw the I/O disc on those cards, it will cause the console
	// to flicker.
	//
	// From Intels dev network:
	// "Using two dimensional data within a 3D scene is sometimes used to render
	// objects like scoreboards and road signs. When that blit request is sent 
	// to or from a buffer, the data contained within must be updated, causing 
	// a pipeline flush and disabling Zone Rendering. One easy way to generate 
	// the same effect is to use a quad or a billboard that is aligned to the 
	// view frustrum. Similarly, a flip operation while rendering to a back buffer 
	// will cause serialization. Be sure you are done altering the back buffer
	// before you flip.
#ifndef __APPLE__
	if (glConfig.hardwareType == GLHW_INTEL) {
		return;
	}
#endif

	renderer.DrawDisc();
}

// Erases the disc icon.
// Call after completing any disc IO
void Draw_EndDisc(void)
{
}

//
// Changes the projection to orthogonal (2D drawing).
//
void R_Set2D(void)
{
	renderer.Begin2DRendering();
	R_IdentityModelView();
	R_OrthographicProjection(0, vid.width, vid.height, 0, -99999, 99999);
	R_TraceResetRegion(false);
}

void Draw_2dAlphaTexture(float x, float y, float width, float height, texture_ref texture_num, float alpha)
{
	mpic_t pic;

	pic.height = height;
	pic.width = width;
	pic.th = 1;
	pic.tl = 0;
	pic.sh = 1;
	pic.sl = 0;
	pic.texnum = texture_num;

	Draw_AlphaPic(x, y, &pic, alpha);
}

qbool Draw_IsConsoleBackground(mpic_t* pic)
{
	return pic == &conback || pic == last_lvlshot;
}
