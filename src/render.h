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

// refresh.h -- public interface to refresh functions

#define	TOP_RANGE		16			// soldier uniform colors
#define	BOTTOM_RANGE	96

//=============================================================================

typedef struct efrag_s {
	struct mleaf_s		*leaf;
	struct efrag_s		*leafnext;
	struct entity_s		*entity;
	struct efrag_s		*entnext;
} efrag_t;

#define RF_WEAPONMODEL       1
#define RF_NOSHADOW          2
#define RF_LIMITLERP         4
#define RF_PLAYERMODEL       8
#define RF_NORMALENT        16
#define RF_CAUSTICS         32
#define RF_ALPHABLEND       64   // bit of a hack - always enable blending (used for 2nd pass when multi-texturing disabled)
#define RF_ADDITIVEBLEND   128
#define RF_ROCKETPACK      256
#define RF_LGPACK          512
#define RF_BEHINDWALL     1024
#define RF_VWEPMODEL      2048
#define RF_FORCECOLOURMOD 4096

#define RF_BACKPACK_FLAGS (RF_ROCKETPACK | RF_LGPACK)

typedef struct custom_model_color_s {
	cvar_t color_cvar;
	cvar_t fullbright_cvar;
	cvar_t* amf_cvar;
	int model_hint;
	int renderfx;
	qbool disable_texturing;
} custom_model_color_t;

typedef struct entity_s {
	vec3_t					origin;
	vec3_t					angles;	
	struct model_s			*model;			// NULL = no model
	byte					*colormap;
	int						skinnum;		// for Alias models
	struct player_info_s	*scoreboard;	// identify player
	int						renderfx;		// RF_ bit mask
	int						effects;		// EF_ flags like EF_BLUE and etc, atm this used for powerup shells

	int						oldframe;
	int						frame;
	float					framelerp;

	struct efrag_s			*efrag;			// linked list of efrags (FIXME)
	int						visframe;		// last frame this entity was found in an active leaf. only used for static objects

	//int						dlightframe;	// dynamic lighting
	//int						dlightbits;

	//VULT MOTION TRAILS
	float alpha;

	// uniform model scale, 0 = unset (unscaled)
	float scale;

	// FIXME: could turn these into a union
	struct mnode_s			*topnode;		// for bmodels, first world node that splits bmodel, or NULL if not split

	qbool     full_light;

	float     r_modelcolor[3];
	float     r_modelalpha;
	float     shadelight;
	float     ambientlight;
	custom_model_color_t* custom_model;
	vec3_t    lightcolor; // LordHavoc: used by model rendering
	vec3_t    lightspot;  // used for shadows

	// vertex lighting only
	int       bestlight;
	int       entity_id;
	int       corona_id;
	double    particle_time;

	// outlining
	float     outlineScale;
} entity_t;

// entity_t.scale with the unset value (0) mapped to 1
static inline float R_EntityScale(const entity_t* ent)
{
	return ent->scale ? ent->scale : 1.0f;
}

// !!! if this is changed, it must be changed in asm_draw.h too !!!
typedef struct {
	vrect_t		vrect;				// subwindow in video for refresh
									// FIXME: not need vrect next field here?
	vrect_t		aliasvrect;			// scaled Alias version
	int			vrectright, vrectbottom;	// right & bottom screen coords
	int			aliasvrectright, aliasvrectbottom;	// scaled Alias versions
	float		vrectrightedge;			// rightmost right edge we care about,
										//  for use in edge list
	float		fvrectx, fvrecty;		// for floating-point compares
	float		fvrectx_adj, fvrecty_adj; // left and top edges, for clamping
	int			vrect_x_adj_shift20;	// (vrect.x + 0.5 - epsilon) << 20
	int			vrectright_adj_shift20;	// (vrectright + 0.5 - epsilon) << 20
	float		fvrectright_adj, fvrectbottom_adj;
										// right and bottom edges, for clamping
	float		fvrectright;			// rightmost edge, for Alias clamping
	float		fvrectbottom;			// bottommost edge, for Alias clamping
	float		horizontalFieldOfView;	// at Z = 1.0, this many X is visible 
										// 2.0 = 90 degrees
	float		xOrigin;			// should probably always be 0.5
	float		yOrigin;			// between be around 0.3 to 0.5

	vec3_t		vieworg;
	vec3_t		viewangles;
	int         viewheight_test;

	float		fov_x, fov_y;
	
	int			ambientlight;

	qbool		noworld;			// an entity scene, which has no world
} refdef_t;

typedef enum {
	fogcalc_none,
	fogcalc_linear,
	fogcalc_exp,
	fogcalc_exp2
} fogcalc_t;

// eye position, enitity list, etc - filled in before calling R_RenderView (TODO: port from ZQuake)
typedef struct {
	double			time;
	qbool			allow_cheats;
	qbool			allow_lumas;
	float			max_watervis;	// how much water transparency we allow: 0..1 (reverse of alpha)
	float			max_fbskins;	// max player skin brightness 0..1
//	int				viewplayernum;  // don't draw own glow when gl_flashblend 1

//	lightstyle_t    *lightstyles;
	qbool           fog_enabled;    // fog is enabled (glsl programs etc should have fog enabled)
	qbool           fog_render;     // fog should be rendered
	fogcalc_t       fog_calculation;
	float           fog_linear_start;
	float           fog_linear_end;
	float           fog_density;    // 0+
	float           fog_color[4];
	float           fog_skycolor[4];// 
	float           fog_sky;        // 0..1 - how much sky is affected by fog

	float           cos_time;
	float           sin_time;

	float           wateralpha;     // water and other liquids, every liquid in the classic renderer
	float           slimealpha;
	float           lavaalpha;
	float           telealpha;
	qbool           drawFlatFloors;
	qbool           drawFlatWalls;
	qbool           drawCaustics;
	qbool           drawWorldOutlines;
	float           distanceScale;

	vec3_t          outline_vpn;
	float           outlineBase;

	float           powerup_scroll_params[4];

	qbool           map_only;       // a menu's view of the map: nothing that a player could look for
	qbool           map_no_hud;     // and without the player's HUD
} refdef2_t;

// A view of the map that a menu asks for in place of the player's, over the whole screen.
typedef struct mapview_s {
	vec3_t          origin, angles;
	float           fov_y;
	qbool           hud;
} mapview_t;


// refresh

extern refdef_t	r_refdef;
extern refdef2_t r_refdef2;
extern vec3_t r_origin, vpn, vright, vup;
extern vec3_t vright_noroll, vup_noroll;

extern struct texture_s	*r_notexture_mip;

extern entity_t r_worldentity;

void R_Init(void);
void R_InitTextures(void);
void R_PostProcessScene(void);
void R_RenderView(void);		// must set r_refdef first

void R_Init_EFrags (void);
void R_AddEfrags(entity_t *ent);
void R_RunStaticEmitters(void);

void R_CSQC_BeginCull(void);
void R_CSQC_ResetCull(void);
qbool R_CSQC_EntityVisible(entity_t *ent);
void R_CSQC_ApplyModuleView(void);
void R_NewMap(qbool vid_restart);
void R_NewMapPreLoad(void);

// Alias models loaded outside the map's model lists, kept in the alias model buffers (r_aliasmodel_mesh.c)
typedef enum {
	r_alias_keeper_csqc = 1,
	r_alias_keeper_menu = 2
} r_alias_keeper_t;
qbool R_KeepAliasModel(struct model_s *mod, r_alias_keeper_t keeper);
void R_ReleaseAliasModels(r_alias_keeper_t keeper);
int R_KeptAliasModelCount(void);
struct model_s *R_KeptAliasModel(int i);
void R_AliasModelListedLate(struct model_s *mod);
qbool R_AliasModelInBuffers(struct model_s *mod);
void R_AliasModelBuffersFrame(void);

// Alias model entities seen from a camera of their own, drawn into a rectangle among 2D drawing
typedef struct r_entity_scene_s {
	float x, y, width, height; // in 2D drawing units
	vec3_t origin;
	vec3_t angles;
	float fov_x, fov_y;        // degrees, or the view's width and height in units when orthographic
	float near_clip, far_clip; // far_clip 0 means the renderer's far plane
	qbool orthographic;
	double time;
	entity_t *entities;
	texture_ref *skins;        // per entity, drawn in place of the model's skin when valid; may be NULL
	int count;
} r_entity_scene_t;

void R_RenderEntityScene(const r_entity_scene_t *scene);

// Skins of alias models in other colours for entity scenes (r_aliasmodel_skins.c)
texture_ref R_SceneSkin(struct model_s *mod, int skinnum, int top, int bottom);
void R_SceneSkinsClear(void);

void R_PushDlights(void);
