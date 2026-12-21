/*
menuqc_scene.c -- models of menu.dat

The module names models: precache_model, setmodel and getmodelindex number them
in the order they were first named, names that can't be loaded included. The
alias models among them are kept in the renderer's buffers.
*/

#include "quakedef.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "gl_model.h"
#include "menuqc.h"

// Our limit on the model names of one module.
#define MENUQC_MAX_MODELS 256

// setmodel gives a model that can't be loaded these bounds on each axis.
#define MENUQC_NOMODEL_HALFSIZE 16

typedef struct menuqc_model_s {
	char name[MAX_QPATH];
	model_t *model; // NULL when it can't be loaded
} menuqc_model_t;

static struct {
	menuqc_model_t models[MENUQC_MAX_MODELS];
	int nummodels;
	qbool models_full; // reported once

	// Word offsets of the fields the builtins use, -1 when the module has none.
	int field_model;
	int field_modelindex;
	int field_mins;
	int field_maxs;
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

void MenuQC_InitScene(void)
{
	R_ReleaseAliasModels(r_alias_keeper_menu);
	memset(&s_scene, 0, sizeof(s_scene));
	s_scene.field_model = MenuQC_EntFieldOfs("model", ev_string);
	s_scene.field_modelindex = MenuQC_EntFieldOfs("modelindex", ev_float);
	s_scene.field_mins = MenuQC_EntFieldOfs("mins", ev_vector);
	s_scene.field_maxs = MenuQC_EntFieldOfs("maxs", ev_vector);
}

void MenuQC_FreeScene(void)
{
	R_ReleaseAliasModels(r_alias_keeper_menu);
	memset(&s_scene, 0, sizeof(s_scene));
}

void MenuQC_RegisterSceneBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, 90, (builtin_t)MenuQC_Setmodel); // #90 void(entity e, string m) setmodel
	PR1VM_RegisterBuiltin(vm, 91, (builtin_t)MenuQC_Precache_Model); // #91 void(string m) precache_model
	PR1VM_RegisterBuiltin(vm, 200, (builtin_t)MenuQC_Getmodelindex); // #200 float(string m) getmodelindex
}
