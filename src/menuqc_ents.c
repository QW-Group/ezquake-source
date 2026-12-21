/*
menuqc_ents.c -- entities of menu.dat

Entity 0 is the world. A removed entity keeps its fields until spawn reuses its
slot. The fields the engine reads by name are added after the module's own when
the module does not declare them.
*/

#include "quakedef.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "menuqc.h"

// Our limit, the world included.
#define MENUQC_MAX_EDICTS 8192
#define MENUQC_FIRST_EDICTS 64

static struct {
	pr1vm_t *vm;
	csqcvm_ents_t table;
	int field_chain;
	int field_origin;
	int global_self;
} s_ents;

static const struct {
	const char *name;
	int type;
	const char *parts[3];
} menuqc_engine_fields[] = {
	{ "model", ev_string, { NULL, NULL, NULL } },
	{ "origin", ev_vector, { "origin_x", "origin_y", "origin_z" } },
	{ "skinobject", ev_float, { NULL, NULL, NULL } },
};

#define MENUQC_ENGINE_FIELDS 6 // the entries above, a vector's components included

static int *MenuQC_EntWords(int e)
{
	return (int *)(s_ents.table.data + (size_t)e * s_ents.vm->edict_size);
}

static int MenuQC_EntFieldIndex(const char *name)
{
	int i;

	for (i = 0; i < s_ents.table.numfields; i++) {
		if (!strcmp(s_ents.table.fields[i].name, name)) {
			return i;
		}
	}
	return -1;
}

int MenuQC_EntFieldOfs(const char *name, int type)
{
	int i = MenuQC_EntFieldIndex(name);

	if (i < 0 || (type != ev_void && s_ents.table.fields[i].type != type)) {
		return -1;
	}
	return s_ents.table.fields[i].ofs;
}

static void MenuQC_EntAddField(const char *name, int type, int ofs)
{
	csqcvm_entfield_t *f = &s_ents.table.fields[s_ents.table.numfields++];

	f->name = name;
	f->type = type;
	f->ofs = ofs;
}

// A field of this name and type, or a vector for a float, serves the engine.
static qbool MenuQC_EntDeclared(const char *name, int type)
{
	qbool other = false;
	int i;

	for (i = 0; i < s_ents.table.numfields; i++) {
		if (strcmp(s_ents.table.fields[i].name, name)) {
			continue;
		}
		if (s_ents.table.fields[i].type == type || (s_ents.table.fields[i].type == ev_vector && type == ev_float)) {
			return true;
		}
		other = true;
	}
	if (other) {
		Con_DPrintf("MenuQC: field %s has another type, the engine adds its own\n", name);
	}
	return false;
}

void MenuQC_InitEnts(pr1vm_t *vm)
{
	const char *name;
	int words = max(vm->progs->entityfields, 1); // word 0 is the unnamed field's
	int i, j;

	memset(&s_ents, 0, sizeof(s_ents));
	s_ents.vm = vm;
	CSQCVM_InitEntFields(vm, &s_ents.table);
	s_ents.table.fields = (csqcvm_entfield_t *)Q_realloc(s_ents.table.fields, (size_t)(s_ents.table.numfields + MENUQC_ENGINE_FIELDS) * sizeof(csqcvm_entfield_t));
	for (i = 0; i < (int)(sizeof(menuqc_engine_fields) / sizeof(menuqc_engine_fields[0])); i++) {
		if (MenuQC_EntDeclared(menuqc_engine_fields[i].name, menuqc_engine_fields[i].type)) {
			continue;
		}
		MenuQC_EntAddField(menuqc_engine_fields[i].name, menuqc_engine_fields[i].type, words);
		for (j = 0; j < 3; j++) {
			name = menuqc_engine_fields[i].parts[j];
			if (name && !MenuQC_EntDeclared(name, ev_float)) {
				MenuQC_EntAddField(name, ev_float, words + j);
			}
		}
		words += menuqc_engine_fields[i].type == ev_vector ? 3 : 1;
	}
	vm->edict_size = words * (int)sizeof(int);
	// Menu time is no game time: the delay before a number is used again is real time.
	CSQCVM_InitEnts(vm, &s_ents.table, MENUQC_FIRST_EDICTS, MENUQC_MAX_EDICTS, Sys_DoubleTime);

	s_ents.field_chain = MenuQC_EntFieldOfs("chain", ev_entity);
	s_ents.field_origin = MenuQC_EntFieldOfs("origin", ev_vector);
	s_ents.global_self = PR1VM_FindGlobal(vm, "self");
}

void MenuQC_FreeEnts(void)
{
	CSQCVM_FreeEnts(&s_ents.table);
	memset(&s_ents, 0, sizeof(s_ents));
}

qbool MenuQC_EntIsFree(int e)
{
	return !CSQCVM_EntUsed(s_ents.vm, e);
}

float *MenuQC_EntFields(int e)
{
	return (e >= 0 && e < s_ents.table.count) ? (float *)MenuQC_EntWords(e) : NULL;
}

int MenuQC_EntOf(int ofs)
{
	return s_ents.vm ? CSQC_Client_EntNum(s_ents.vm, *(int *)&s_ents.vm->globals[ofs]) : 0;
}

static void MenuQC_EntReturn(int e)
{
	*(int *)&s_ents.vm->globals[OFS_RETURN] = e * s_ents.vm->edict_size;
}

static void MenuQC_EntFree(int e, qbool instant)
{
	if (!CSQCVM_EntFree(s_ents.vm, e, instant)) {
		Con_DPrintf("Tried removing %s\n", e ? "free entity" : "the world");
	}
}

/*
 void(string e, ...) objerror = #3
 Not fatal: prints self and removes it, unless developer is set.
*/
static void MenuQC_Objerror(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *s = CSQCVM_VarString(0);
	int self;

	if (vm && s_ents.global_self >= 0) {
		self = MenuQC_EntOf(s_ents.global_self);
		if (self > 0) {
			CSQCVM_EntPrint(vm, self);
			if (!developer.integer) {
				MenuQC_EntFree(self, false);
			}
		}
	}
	Con_Printf("======OBJECT ERROR======\n%s\n", s);
}

/*
 entity() spawn = #22
 A full table is a module error.
*/
static void MenuQC_Spawn(void)
{
	int e = CSQCVM_EntAlloc(s_ents.vm);

	if (!e) {
		PR_RunError("spawn: no free entity, the limit is %d", MENUQC_MAX_EDICTS);
	}
	MenuQC_EntReturn(e);
}

/*
 void(entity e) remove = #23
 The world and a free entity stay as they are.
*/
static void MenuQC_Remove(void)
{
	MenuQC_EntFree(MenuQC_EntOf(OFS_PARM0), false);
}

/* void(entity e) removeinstant = #0, its slot may be reused at once */
static void MenuQC_Removeinstant(void)
{
	MenuQC_EntFree(MenuQC_EntOf(OFS_PARM0), true);
}

static void MenuQC_EntChain(int e, int next)
{
	if (s_ents.field_chain >= 0) {
		MenuQC_EntWords(e)[s_ents.field_chain] = next * s_ents.vm->edict_size;
	}
}

/*
 entity(.string field, string match) findchain = #26
 Links the matches through .chain, the last match first; without .chain only the head.
*/
static void MenuQC_Findchain(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int f = CSQCVM_ArgField(OFS_PARM0, "findchain"), chain = 0, e, t;
	const char *s = CSQCVM_Str(OFS_PARM1), *str;

	if (!s) {
		s = "";
	}
	for (e = CSQCVM_EntNext(vm, 0); e; e = CSQCVM_EntNext(vm, e)) {
		t = MenuQC_EntWords(e)[f];
		if (!t) {
			continue;
		}
		str = CSQC_Client_GetString(vm, t);
		if (strcmp(str ? str : "", s)) {
			continue;
		}
		MenuQC_EntChain(e, chain);
		chain = e;
	}
	MenuQC_EntReturn(chain);
}

/* entity(.float field, float match) findchainfloat = #27 */
static void MenuQC_Findchainfloat(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int f = CSQCVM_ArgField(OFS_PARM0, "findchainfloat"), chain = 0, e;
	float match = vm->globals[OFS_PARM1];

	for (e = CSQCVM_EntNext(vm, 0); e; e = CSQCVM_EntNext(vm, e)) {
		if (((float *)MenuQC_EntWords(e))[f] != match) {
			continue;
		}
		MenuQC_EntChain(e, chain);
		chain = e;
	}
	MenuQC_EntReturn(chain);
}

/* entity(.float field, float match) findchainflags = #88, the entities with any of the bits */
static void MenuQC_Findchainflags(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int f = CSQCVM_ArgField(OFS_PARM0, "findchainflags"), chain = 0, e;
	int match = Q_ftoi(vm->globals[OFS_PARM1]);

	for (e = CSQCVM_EntNext(vm, 0); e; e = CSQCVM_EntNext(vm, e)) {
		if (!(Q_ftoi(((float *)MenuQC_EntWords(e))[f]) & match)) {
			continue;
		}
		MenuQC_EntChain(e, chain);
		chain = e;
	}
	MenuQC_EntReturn(chain);
}

/*
 void(entity from, entity to) copyentity = #47
 Every field, also of free entities and the world.
*/
static void MenuQC_Copyentity(void)
{
	int from = MenuQC_EntOf(OFS_PARM0), to = MenuQC_EntOf(OFS_PARM0 + 3);

	memmove(MenuQC_EntWords(to), MenuQC_EntWords(from), (size_t)s_ents.vm->edict_size);
}

/*
 entity(float num) ftoe = #80
 The world for a number past the last entity.
*/
static void MenuQC_Ftoe(void)
{
	int e = Q_ftoi(s_ents.vm->globals[OFS_PARM0]);

	MenuQC_EntReturn(e > 0 && e < s_ents.table.count ? e : 0);
}

/* void(entity e, vector org) setorigin = #92 */
static void MenuQC_Setorigin(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int e = MenuQC_EntOf(OFS_PARM0);
	float *org;

	if (s_ents.field_origin < 0) {
		Con_Printf("setorigin: no origin field\n");
		return;
	}
	org = (float *)MenuQC_EntWords(e) + s_ents.field_origin;
	VectorCopy(&vm->globals[OFS_PARM1], org);
}

/* float(string name) findentityfield = #0, 0 when there is none */
static void MenuQC_Findentityfield(void)
{
	const char *name = CSQCVM_Str(OFS_PARM0);
	int i = MenuQC_EntFieldIndex(name ? name : "");

	s_ents.vm->globals[OFS_RETURN] = max(i, 0);
}

/* int(float fieldnum) entityfieldref = #0, the field as a field value */
static void MenuQC_Entityfieldref(void)
{
	unsigned int i = (unsigned int)Q_ftoi(s_ents.vm->globals[OFS_PARM0]);

	*(int *)&s_ents.vm->globals[OFS_RETURN] = i < (unsigned int)s_ents.table.numfields ? s_ents.table.fields[i].ofs : 0;
}

void MenuQC_RegisterEntBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, 3, (builtin_t)MenuQC_Objerror); // #3 void(string e, ...) objerror
	PR1VM_RegisterBuiltin(vm, 22, (builtin_t)MenuQC_Spawn); // #22 entity() spawn
	PR1VM_RegisterBuiltin(vm, 23, (builtin_t)MenuQC_Remove); // #23 void(entity e) remove
	PR1VM_RegisterBuiltin(vm, 26, (builtin_t)MenuQC_Findchain); // #26 entity(.string field, string match) findchain
	PR1VM_RegisterBuiltin(vm, 27, (builtin_t)MenuQC_Findchainfloat); // #27 entity(.float field, float match) findchainfloat
	PR1VM_RegisterBuiltin(vm, 47, (builtin_t)MenuQC_Copyentity); // #47 void(entity from, entity to) copyentity
	PR1VM_RegisterBuiltin(vm, 80, (builtin_t)MenuQC_Ftoe); // #80 entity(float num) ftoe
	PR1VM_RegisterBuiltin(vm, 88, (builtin_t)MenuQC_Findchainflags); // #88 entity(.float field, float match) findchainflags
	PR1VM_RegisterBuiltin(vm, 92, (builtin_t)MenuQC_Setorigin); // #92 void(entity e, vector org) setorigin
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_REMOVEINSTANT, (builtin_t)MenuQC_Removeinstant); // #0 void(entity e) removeinstant
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_FINDENTITYFIELD, (builtin_t)MenuQC_Findentityfield); // #0 float(string name) findentityfield
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_ENTITYFIELDREF, (builtin_t)MenuQC_Entityfieldref); // #0 int(float fieldnum) entityfieldref
}
