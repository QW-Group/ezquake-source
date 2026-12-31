/*
menuqc_scene.c -- models and entity scenes of menu.dat

The module names models: precache_model, setmodel and getmodelindex number them
in the order they were first named, names that can't be loaded included. The
alias models among them are kept in the renderer's buffers. A scene is drawn
where renderscene is called in m_draw, among the module's 2D drawing.
*/

#include "quakedef.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "tr_types.h"
#include "gl_model.h"
#include "menuqc.h"

// Our limit on the model names of one module.
#define MENUQC_MAX_MODELS 256

// setmodel gives a model that can't be loaded these bounds on each axis.
#define MENUQC_NOMODEL_HALFSIZE 16

// The first size of the scene's entity table, which doubles when full.
#define MENUQC_SCENE_ENTITIES 256

// The far plane of an orthographic scene without a MAXDIST.
#define MENUQC_ORTHO_MAXDIST 9999

// After clearscene the camera is a sixteenth of a unit off the origin on each axis.
#define MENUQC_VIEW_ORIGIN 0.0625f

// Colormap values from this one up are 1024 + top * 16 + bottom.
#define MENUQC_COLORMAP_PACKED 1024

typedef struct menuqc_view_s {
	float min[2], size[2]; // the viewport, in m_draw's units
	float fov[2]; // when either is 0, renderscene works both out from afov
	float afov; // 0 for the fov cvar
	vec3_t origin, angles;
	float mindist, maxdist;
	qbool drawworld, enginesbar;
	int drawcrosshair;
	int perspective; // 0 for orthographic, fov then the view's size in world units
} menuqc_view_t;

typedef struct menuqc_model_s {
	char name[MAX_QPATH];
	model_t *model; // NULL when it can't be loaded
	qbool undrawn_reported;
} menuqc_model_t;

static struct {
	menuqc_model_t models[MENUQC_MAX_MODELS];
	int nummodels;
	qbool models_full; // reported once

	// Kept from clearscene to clearscene, renderscene leaves its results in it.
	menuqc_view_t view;
	entity_t *entities;
	int *colors; // top * 16 + bottom, -1 for the model's own skin
	texture_ref *skins;
	int numentities;
	int maxentities; // room in the three arrays
	qbool cleared; // clearscene was called
	mapview_t map; // the map behind the menu, drawn with the next frame
	qbool map_wanted;
	qbool one_argument_warned;

	// Word offsets of the fields the builtins use, -1 when the module has none.
	int field_model;
	int field_modelindex;
	int field_mins;
	int field_maxs;
	int field_origin;
	int field_angles;
	int field_skin;
	int field_frame;
	int field_frame2;
	int field_lerpfrac;
	int field_colormap;
	int field_alpha;
	int field_colormod;
	int field_renderflags;
} s_scene;

/*
 A model by name, with its number from 1 up, or 0 past our limit. A name that
 can't be loaded is numbered too and gives NULL. The tolerant loader makes a
 file that is not a model one that draws nothing.
*/
static model_t *MenuQC_ModelForName(const char *name, int *index)
{
	menuqc_model_t *m;
	int i;

	*index = 0;
	for (i = 0; i < s_scene.nummodels; i++) {
		if (!strcmp(s_scene.models[i].name, name)) {
			*index = i + 1;
			return s_scene.models[i].model;
		}
	}
	if (strlen(name) >= sizeof(m->name)) {
		Con_DPrintf("MenuQC: model name too long: %s\n", name);
		return NULL;
	}
	if (s_scene.nummodels == MENUQC_MAX_MODELS) {
		if (!s_scene.models_full) {
			Con_Printf("MenuQC: more than %d model names, %s not loaded\n", MENUQC_MAX_MODELS, name);
			s_scene.models_full = true;
		}
		return NULL;
	}

	m = &s_scene.models[s_scene.nummodels++];
	strlcpy(m->name, name, sizeof(m->name));
	m->model = name[0] ? Mod_ForNameTolerant(name, false) : NULL;
	if (name[0] && !m->model) {
		Con_Printf("Unable to load %s\n", name);
	}
	R_KeepAliasModel(m->model, r_alias_keeper_menu);
	*index = s_scene.nummodels;
	return m->model;
}

static model_t *MenuQC_ModelArg(int ofs, int *index)
{
	const char *name = CSQCVM_Str(ofs);

	return MenuQC_ModelForName(name ? name : "", index);
}

/* void(string m) precache_model = #91 */
static void MenuQC_Precache_Model(void)
{
	int index;

	MenuQC_ModelArg(OFS_PARM0, &index);
}

/*
 void(entity e, string m) setmodel = #90
 The entity keeps the string it was given, a temporary one included.
*/
static void MenuQC_Setmodel(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	float *fields = MenuQC_EntFields(MenuQC_EntOf(OFS_PARM0));
	model_t *mod;
	int index, i;

	mod = MenuQC_ModelArg(OFS_PARM1, &index);
	if (!vm || !fields) {
		return;
	}
	if (s_scene.field_model >= 0) {
		((int *)fields)[s_scene.field_model] = ((int *)vm->globals)[OFS_PARM1];
	}
	if (s_scene.field_modelindex >= 0) {
		fields[s_scene.field_modelindex] = index;
	}
	for (i = 0; i < 3; i++) {
		if (s_scene.field_mins >= 0) {
			fields[s_scene.field_mins + i] = mod ? mod->mins[i] : -MENUQC_NOMODEL_HALFSIZE;
		}
		if (s_scene.field_maxs >= 0) {
			fields[s_scene.field_maxs + i] = mod ? mod->maxs[i] : MENUQC_NOMODEL_HALFSIZE;
		}
	}
}

/* float(string m) getmodelindex = #200 */
static void MenuQC_Getmodelindex(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int index;

	MenuQC_ModelArg(OFS_PARM0, &index);
	if (vm) {
		vm->globals[OFS_RETURN] = index;
	}
}

/* void() clearscene = #300 */
static void MenuQC_Clearscene(void)
{
	extern cvar_t scr_fov;
	menuqc_view_t *v = &s_scene.view;

	s_scene.numentities = 0;
	s_scene.cleared = true;
	memset(v, 0, sizeof(*v));
	v->size[0] = vid.width;
	v->size[1] = vid.height;
	v->afov = scr_fov.value;
	VectorSet(v->origin, MENUQC_VIEW_ORIGIN, MENUQC_VIEW_ORIGIN, MENUQC_VIEW_ORIGIN);
	v->mindist = 1;
	v->perspective = 1;
}

static float MenuQC_SceneField(const float *fields, int ofs)
{
	return ofs >= 0 ? fields[ofs] : 0;
}

// A frame past the model's last wraps around; -1 for a negative one.
static int MenuQC_SceneFrame(float frame, int numframes)
{
	int f = Q_ftoi(frame);

	if (f < 0) {
		return -1;
	}
	return numframes > 0 ? f % numframes : 0;
}

// Reports once a model of a kind that scenes don't draw.
static void MenuQC_ReportUndrawnModel(menuqc_model_t *m)
{
	const char *kind;

	switch (m->model->type) {
		case mod_sprite:
			kind = "sprites";
			break;
		case mod_brush:
			kind = "brush models";
			break;
		case mod_alias3:
			kind = "MD3 models";
			break;
		default:
			return;
	}
	if (!m->undrawn_reported) {
		Con_Printf("MenuQC: %s not drawn, menu scenes don't draw %s\n", m->name, kind);
		m->undrawn_reported = true;
	}
}

static void MenuQC_GrowScene(void)
{
	int size = max(s_scene.maxentities * 2, MENUQC_SCENE_ENTITIES);

	s_scene.entities = Q_realloc(s_scene.entities, size * sizeof(*s_scene.entities));
	s_scene.colors = Q_realloc(s_scene.colors, size * sizeof(*s_scene.colors));
	s_scene.skins = Q_realloc(s_scene.skins, size * sizeof(*s_scene.skins));
	s_scene.maxentities = size;
}

/*
 void(entity e) addentity = #302
 Copies the entity's fields as they are at the call. The model comes from the
 .model string, so a model set without setmodel draws too.
*/
static void MenuQC_Addentity(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int e = MenuQC_EntOf(OFS_PARM0), index, i, frame1, frame2, colormap;
	float *fields, lerp, alpha;
	const char *name = NULL;
	entity_t *ent;
	model_t *mod;

	if (!vm || !e || MenuQC_EntIsFree(e)) {
		Con_Printf("addentity: tried drawing a free, removed or world entity\n");
		return;
	}
	fields = MenuQC_EntFields(e);
	if (s_scene.field_model >= 0 && ((int *)fields)[s_scene.field_model]) {
		name = CSQC_Client_GetString(vm, ((int *)fields)[s_scene.field_model]);
	}
	if (!(mod = MenuQC_ModelForName(name ? name : "", &index))) {
		return;
	}
	MenuQC_ReportUndrawnModel(&s_scene.models[index - 1]);
	if (s_scene.numentities == s_scene.maxentities) {
		MenuQC_GrowScene();
	}

	i = s_scene.numentities++;
	ent = &s_scene.entities[i];
	memset(ent, 0, sizeof(*ent));
	ent->model = mod;
	if (s_scene.field_origin >= 0) {
		VectorCopy(fields + s_scene.field_origin, ent->origin);
	}
	if (s_scene.field_angles >= 0) {
		VectorCopy(fields + s_scene.field_angles, ent->angles);
	}
	// A positive pitch tips the model's front down.
	ent->angles[PITCH] = -ent->angles[PITCH];
	ent->skinnum = Q_ftoi(MenuQC_SceneField(fields, s_scene.field_skin));

	// lerpfrac is the weight of frame2
	frame1 = max(0, MenuQC_SceneFrame(MenuQC_SceneField(fields, s_scene.field_frame), mod->numframes));
	frame2 = MenuQC_SceneFrame(MenuQC_SceneField(fields, s_scene.field_frame2), mod->numframes);
	frame2 = (frame2 < 0 ? frame1 : frame2);
	lerp = MenuQC_SceneField(fields, s_scene.field_lerpfrac);
	if (!(lerp > 0)) {
		frame2 = frame1;
	}
	else if (lerp >= 1) {
		frame1 = frame2;
	}
	ent->oldframe = frame1;
	ent->frame = frame2;
	ent->framelerp = (frame1 == frame2 ? 1 : lerp);

	// 0 and 1 are opaque
	alpha = MenuQC_SceneField(fields, s_scene.field_alpha);
	ent->alpha = (alpha > 0 && alpha < 1 ? alpha : 0);
	if (s_scene.field_colormod >= 0 && !VectorCompare(fields + s_scene.field_colormod, vec3_origin)) {
		ent->renderfx |= RF_FORCECOLOURMOD;
		VectorCopy(fields + s_scene.field_colormod, ent->r_modelcolor);
	}
	if (Q_ftoi(MenuQC_SceneField(fields, s_scene.field_renderflags)) & CSQCRF_ADDITIVE) {
		ent->renderfx |= RF_ADDITIVEBLEND;
	}
	colormap = Q_ftoi(MenuQC_SceneField(fields, s_scene.field_colormap));
	s_scene.colors[i] = (colormap >= MENUQC_COLORMAP_PACKED ? colormap & 0xff : -1);
}

static float MenuQC_CalcFov(float fov, float width, float height)
{
	return atan(height / (width / tan(fov * M_PI / 360))) * 360 / M_PI;
}

// Both fovs from the approximate one: the vertical one of a 4:3 view of that
// horizontal fov, or the vertical one itself for a view narrower than 4:3.
// The aspect is the viewport's in pixels.
static void MenuQC_ViewFov(menuqc_view_t *v)
{
	extern cvar_t scr_fov;
	float afov = bound(0.001f, v->afov ? v->afov : scr_fov.value, 170);
	float w = v->size[0] * glConfig.vidWidth / vid.width, h = v->size[1] * glConfig.vidHeight / vid.height;

	if (w <= 0 || h <= 0) {
		return;
	}
	if (w / 4 < h / 3) {
		v->fov[0] = MenuQC_CalcFov(afov, h, w);
		v->fov[1] = afov;
		if (v->fov[0] > 170) {
			v->fov[0] = 170;
			v->fov[1] = MenuQC_CalcFov(afov, w, h);
		}
	}
	else {
		v->fov[0] = atan(tan(afov * M_PI / 360) * 0.75 * w / h) * 360 / M_PI;
		v->fov[1] = atan(tan(afov * M_PI / 360) * 0.75) * 360 / M_PI;
	}
}

// Far outside any map.
#define MENUQC_MAX_MAP_ORIGIN 1000000

/*
 The 3D view is drawn before m_draw, so the map comes with the next frame. The camera is
 free of the player's, so only the map itself is drawn, see SCR_RenderMapView.
*/
static qbool MenuQC_WantMap(const menuqc_view_t *v)
{
	int i;

	if (!s_scene.cleared || !v->drawworld || !v->perspective || MenuQC_DrawBlocked()) {
		return false;
	}
	if (cls.state != ca_active || !cl.worldmodel || CL_MultiviewEnabled() || !isfinite(v->fov[1])) {
		return false;
	}
	for (i = 0; i < 3; i++) {
		// not a number fails it too
		if (!(fabs(v->origin[i]) <= MENUQC_MAX_MAP_ORIGIN) || !isfinite(v->angles[i])) {
			return false;
		}
	}
	for (i = 0; i < 3; i++) {
		s_scene.map.origin[i] = v->origin[i];
		s_scene.map.angles[i] = fmod(v->angles[i], 360);
	}
	s_scene.map.fov_y = v->fov[1];
	s_scene.map.hud = v->enginesbar;
	s_scene.map_wanted = true;
	return true;
}

const mapview_t *MenuQC_TakeMapView(void)
{
	qbool wanted = s_scene.map_wanted;

	s_scene.map_wanted = false;
	return wanted && !CL_MultiviewEnabled() ? &s_scene.map : NULL;
}

/*
 void() renderscene = #304
 Draws the entities added since clearscene, outside m_draw nothing. The view
 keeps what renderscene worked out: the fovs and the distances. With
 VF_DRAWWORLD set the map the player is on is drawn behind the menu from this
 camera, over the whole screen, and without the player's HUD unless
 VF_DRAWENGINESBAR is set too. The view is as high as VF_FOVY, its width follows
 from the screen. VF_DRAWWORLD then reads 0 if the map can't be drawn.
*/
static void MenuQC_Renderscene(void)
{
	menuqc_view_t *v = &s_scene.view;
	r_entity_scene_t scene;
	int i;

	if (!v->fov[0] || !v->fov[1]) {
		MenuQC_ViewFov(v);
	}
	if (v->perspective) {
		v->mindist = max(v->mindist, 1);
		// a far plane this close means none
		if (v->maxdist && v->maxdist < 100) {
			v->maxdist = 0;
		}
	}
	v->drawworld = MenuQC_WantMap(v);

	if (MenuQC_DrawBlocked() || !s_scene.numentities) {
		return;
	}
	for (i = 0; i < s_scene.numentities; i++) {
		s_scene.skins[i] = null_texture_reference;
		if (s_scene.colors[i] >= 0) {
			s_scene.skins[i] = R_SceneSkin(s_scene.entities[i].model, s_scene.entities[i].skinnum, s_scene.colors[i] >> 4, s_scene.colors[i] & 15);
		}
	}

	memset(&scene, 0, sizeof(scene));
	scene.x = v->min[0];
	scene.y = v->min[1];
	scene.width = v->size[0];
	scene.height = v->size[1];
	VectorCopy(v->origin, scene.origin);
	VectorCopy(v->angles, scene.angles);
	scene.fov_x = v->fov[0];
	scene.fov_y = v->fov[1];
	scene.orthographic = !v->perspective;
	scene.near_clip = v->mindist;
	scene.far_clip = (v->maxdist || v->perspective ? v->maxdist : MENUQC_ORTHO_MAXDIST);
	// frame groups and skin groups show their first frame
	scene.time = 0;
	scene.entities = s_scene.entities;
	scene.skins = s_scene.skins;
	scene.count = s_scene.numentities;
	R_RenderEntityScene(&scene);
}

/*
 vector(float property) getproperty = #309
 A float property is the first component. A menu has no player, so the
 properties of one read 0.
*/
static void MenuQC_Getproperty(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_view_t *v = &s_scene.view;
	int prop;
	float *r;

	if (!vm) {
		return;
	}
	prop = Q_ftoi(vm->globals[OFS_PARM0]);
	r = &vm->globals[OFS_RETURN];
	VectorClear(r);
	switch (prop) {
		case VF_MIN:
			r[0] = v->min[0];
			r[1] = v->min[1];
			break;
		case VF_MIN_X:
		case VF_MIN_Y:
			r[0] = v->min[prop - VF_MIN_X];
			break;
		case VF_SIZE:
		case VF_VIEWPORT:
			r[0] = v->size[0];
			r[1] = v->size[1];
			break;
		case VF_SIZE_X:
		case VF_SIZE_Y:
			r[0] = v->size[prop - VF_SIZE_X];
			break;
		case VF_FOV:
			r[0] = v->fov[0];
			r[1] = v->fov[1];
			break;
		case VF_FOV_X:
		case VF_FOV_Y:
			r[0] = v->fov[prop - VF_FOV_X];
			break;
		case VF_AFOV:
			r[0] = v->afov;
			break;
		case VF_ORIGIN:
			VectorCopy(v->origin, r);
			break;
		case VF_ORIGIN_X:
		case VF_ORIGIN_Y:
		case VF_ORIGIN_Z:
			r[0] = v->origin[prop - VF_ORIGIN_X];
			break;
		case VF_ANGLES:
			VectorCopy(v->angles, r);
			break;
		case VF_ANGLES_X:
		case VF_ANGLES_Y:
		case VF_ANGLES_Z:
			r[0] = v->angles[prop - VF_ANGLES_X];
			break;
		case VF_DRAWWORLD:
			r[0] = v->drawworld;
			break;
		case VF_DRAWENGINESBAR:
			r[0] = v->enginesbar;
			break;
		case VF_DRAWCROSSHAIR:
			r[0] = v->drawcrosshair;
			break;
		case VF_CARTESIAN_ANGLES:
			Con_Printf("getproperty: cartesian angles are not supported\n");
			break;
		case VF_MINDIST:
			r[0] = v->mindist;
			break;
		case VF_MAXDIST:
			r[0] = v->maxdist;
			break;
		case VF_PERSPECTIVE:
			r[0] = v->perspective;
			break;
		case VF_SCREENVSIZE:
			r[0] = vid.width;
			r[1] = vid.height;
			break;
		case VF_SCREENPSIZE:
			r[0] = glConfig.vidWidth;
			r[1] = glConfig.vidHeight;
			break;
		case VF_CL_VIEWANGLES:
		case VF_CL_VIEWANGLES_X:
		case VF_CL_VIEWANGLES_Y:
		case VF_CL_VIEWANGLES_Z:
		case VF_ACTIVESEAT:
			break;
		default:
			Con_DPrintf("getproperty: %d not recognised\n", prop);
			break;
	}
}

/*
 float(float property, ...) setproperty = #303
 1 for a property it knows, 0 otherwise. The properties of a player are
 accepted and do nothing. With one argument it reads the property instead.
*/
static void MenuQC_Setproperty(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_view_t *v = &s_scene.view;
	float *p, *q;
	int prop;

	if (!vm) {
		return;
	}
	if (vm->argc < 2) {
		if (!s_scene.one_argument_warned) {
			Con_Printf("setproperty: one argument, read as getproperty\n");
			s_scene.one_argument_warned = true;
		}
		MenuQC_Getproperty();
		return;
	}
	prop = Q_ftoi(vm->globals[OFS_PARM0]);
	p = &vm->globals[OFS_PARM1];
	q = &vm->globals[OFS_PARM2];
	vm->globals[OFS_RETURN] = 1;
	switch (prop) {
		case VF_MIN:
			v->min[0] = p[0];
			v->min[1] = p[1];
			break;
		case VF_MIN_X:
		case VF_MIN_Y:
			v->min[prop - VF_MIN_X] = p[0];
			break;
		case VF_SIZE:
			v->size[0] = p[0];
			v->size[1] = p[1];
			break;
		case VF_SIZE_X:
		case VF_SIZE_Y:
			v->size[prop - VF_SIZE_X] = p[0];
			break;
		case VF_VIEWPORT:
			v->min[0] = p[0];
			v->min[1] = p[1];
			v->size[0] = q[0];
			v->size[1] = q[1];
			break;
		case VF_FOV:
			v->afov = 0;
			v->fov[0] = p[0];
			v->fov[1] = p[1];
			break;
		case VF_FOV_X:
		case VF_FOV_Y:
			v->afov = 0;
			v->fov[prop - VF_FOV_X] = p[0];
			break;
		case VF_AFOV:
			v->afov = p[0];
			v->fov[0] = v->fov[1] = 0;
			break;
		case VF_ORIGIN:
			VectorCopy(p, v->origin);
			break;
		case VF_ORIGIN_X:
		case VF_ORIGIN_Y:
		case VF_ORIGIN_Z:
			v->origin[prop - VF_ORIGIN_X] = p[0];
			break;
		case VF_ANGLES:
			VectorCopy(p, v->angles);
			break;
		case VF_ANGLES_X:
		case VF_ANGLES_Y:
		case VF_ANGLES_Z:
			v->angles[prop - VF_ANGLES_X] = p[0];
			break;
		case VF_DRAWWORLD:
			v->drawworld = (p[0] != 0);
			break;
		case VF_DRAWENGINESBAR:
			v->enginesbar = (p[0] != 0);
			break;
		case VF_DRAWCROSSHAIR:
			v->drawcrosshair = Q_ftoi(p[0]);
			break;
		case VF_CARTESIAN_ANGLES:
			Con_Printf("setproperty: cartesian angles are not supported\n");
			break;
		case VF_MINDIST:
			v->mindist = p[0];
			break;
		case VF_MAXDIST:
			v->maxdist = p[0];
			break;
		case VF_PERSPECTIVE:
			v->perspective = Q_ftoi(p[0]);
			break;
		case VF_CL_VIEWANGLES:
		case VF_CL_VIEWANGLES_X:
		case VF_CL_VIEWANGLES_Y:
		case VF_CL_VIEWANGLES_Z:
		case VF_ACTIVESEAT:
		case VF_VIEWENTITY:
			break;
		default:
			Con_DPrintf("setproperty: %d not recognised\n", prop);
			vm->globals[OFS_RETURN] = 0;
			break;
	}
}

void MenuQC_FreeScene(void)
{
	R_ReleaseAliasModels(r_alias_keeper_menu);
	Q_free(s_scene.entities);
	Q_free(s_scene.colors);
	Q_free(s_scene.skins);
	memset(&s_scene, 0, sizeof(s_scene));
}

void MenuQC_InitScene(void)
{
	MenuQC_FreeScene();
	// Before the first clearscene only the world is asked for.
	s_scene.view.drawworld = true;
	s_scene.field_model = MenuQC_EntFieldOfs("model", ev_string);
	s_scene.field_modelindex = MenuQC_EntFieldOfs("modelindex", ev_float);
	s_scene.field_mins = MenuQC_EntFieldOfs("mins", ev_vector);
	s_scene.field_maxs = MenuQC_EntFieldOfs("maxs", ev_vector);
	s_scene.field_origin = MenuQC_EntFieldOfs("origin", ev_vector);
	s_scene.field_angles = MenuQC_EntFieldOfs("angles", ev_vector);
	s_scene.field_skin = MenuQC_EntFieldOfs("skin", ev_float);
	s_scene.field_frame = MenuQC_EntFieldOfs("frame", ev_float);
	s_scene.field_frame2 = MenuQC_EntFieldOfs("frame2", ev_float);
	s_scene.field_lerpfrac = MenuQC_EntFieldOfs("lerpfrac", ev_float);
	s_scene.field_colormap = MenuQC_EntFieldOfs("colormap", ev_float);
	s_scene.field_alpha = MenuQC_EntFieldOfs("alpha", ev_float);
	s_scene.field_colormod = MenuQC_EntFieldOfs("colormod", ev_vector);
	s_scene.field_renderflags = MenuQC_EntFieldOfs("renderflags", ev_float);
}

void MenuQC_RegisterSceneBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, 90, (builtin_t)MenuQC_Setmodel); // #90 void(entity e, string m) setmodel
	PR1VM_RegisterBuiltin(vm, 91, (builtin_t)MenuQC_Precache_Model); // #91 void(string m) precache_model
	PR1VM_RegisterBuiltin(vm, 200, (builtin_t)MenuQC_Getmodelindex); // #200 float(string m) getmodelindex
	PR1VM_RegisterBuiltin(vm, 300, (builtin_t)MenuQC_Clearscene); // #300 void() clearscene
	PR1VM_RegisterBuiltin(vm, 302, (builtin_t)MenuQC_Addentity); // #302 void(entity e) addentity
	PR1VM_RegisterBuiltin(vm, 303, (builtin_t)MenuQC_Setproperty); // #303 float(float property, ...) setproperty
	PR1VM_RegisterBuiltin(vm, 304, (builtin_t)MenuQC_Renderscene); // #304 void() renderscene
	PR1VM_RegisterBuiltin(vm, 309, (builtin_t)MenuQC_Getproperty); // #309 vector(float property) getproperty
}
