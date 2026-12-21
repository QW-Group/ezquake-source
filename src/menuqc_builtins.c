/*
menuqc_builtins.c -- builtins of menu.dat

Numbers are the menu module's own. The bodies shared with csprogs.dat are
registered by CSQCVM_RegisterMenuBuiltins; `#0` names get the slots of
menuqc_named_builtins.
*/

#include "quakedef.h"
#ifndef CLIENTONLY
#include "server.h"
#endif
#include "tr_types.h"
#include "qsound.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "menuqc.h"

static const csqcvm_builtinname_t menuqc_names[] = {
	{ "checkbuiltin", CSQCVM_BUILTIN_CHECKBUILTIN },
	{ "logarithm", CSQCVM_BUILTIN_LOGARITHM },
	{ "stoi", CSQCVM_BUILTIN_STOI },
	{ "itos", CSQCVM_BUILTIN_ITOS },
	{ "stoh", CSQCVM_BUILTIN_STOH },
	{ "htos", CSQCVM_BUILTIN_HTOS },
	{ "getcursormode", CSQCVM_BUILTIN_GETCURSORMODE },
	{ NULL, 0 }
};

const csqcvm_namedbuiltins_t menuqc_named_builtins = { menuqc_names, CSQCVM_BUILTIN_NAMED_UNKNOWN, "menu" };

extern double connect_time;

/* float(string ext) checkextension = #1 */
static void MenuQC_Checkextension(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *ext;

	if (!vm) {
		return;
	}
	ext = CSQCVM_Str(OFS_PARM0);
	vm->globals[OFS_RETURN] = ext && CSQCVM_HasExtension(vm, ext, true);
}

/* void(string s, ...) bprint = #5 - to the clients of the built-in server */
static void MenuQC_Bprint(void)
{
#ifndef CLIENTONLY
	if (CSQCVM_Active() && sv.state == ss_active) {
		SV_BroadcastPrintf(PRINT_HIGH, "%s", CSQCVM_VarString(0));
	}
#endif
}

/* void(float clientnum, string s, ...) msprint = #6 - to one client of the built-in server */
static void MenuQC_Msprint(void)
{
#ifndef CLIENTONLY
	pr1vm_t *vm = CSQCVM_Active();
	int num;

	if (!vm || sv.state != ss_active) {
		return;
	}
	num = Q_ftoi(vm->globals[OFS_PARM0]);
	if (num >= 0 && num < MAX_CLIENTS && svs.clients[num].state >= cs_connected) {
		SV_ClientPrintf2(&svs.clients[num], PRINT_HIGH, "%s", CSQCVM_VarString(1));
	}
#endif
}

/* string(string name) precache_file = #28 - returns the name */
static void MenuQC_Precache_File(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (vm) {
		*(int *)&vm->globals[OFS_RETURN] = *(int *)&vm->globals[OFS_PARM0];
	}
}

/* float(string s) validstring = #81 - 0 for a null string only */
static void MenuQC_Validstring(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (vm) {
		vm->globals[OFS_RETURN] = *(int *)&vm->globals[OFS_PARM0] != 0;
	}
}

/*
 void(string e, ...) objerror = #3
 Not fatal; self can only be world, which is never freed.
*/
static void MenuQC_Objerror(void)
{
	Con_Printf("======OBJECT ERROR======\n%s\n", CSQCVM_VarString(0));
}

/*
 float(string name) cvar = #14
 0 for unknown and read-guarded cvars; the vid_ names report the screen size.
*/
static void MenuQC_Cvar(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *name;

	if (!vm) {
		return;
	}
	name = CSQCVM_Str(OFS_PARM0);
	if (!name || !name[0] || CSQC_CvarReadDenied(name)) {
		vm->globals[OFS_RETURN] = 0;
	}
	else if (!strcmp(name, "vid_conwidth")) {
		vm->globals[OFS_RETURN] = vid.width;
	}
	else if (!strcmp(name, "vid_conheight")) {
		vm->globals[OFS_RETURN] = vid.height;
	}
	else if (!strcmp(name, "vid_pixwidth")) {
		vm->globals[OFS_RETURN] = glConfig.vidWidth;
	}
	else if (!strcmp(name, "vid_pixheight")) {
		vm->globals[OFS_RETURN] = glConfig.vidHeight;
	}
	else {
		vm->globals[OFS_RETURN] = Cvar_Value(name);
	}
}

/*
 string(string sample) precache_sound = #29
 Loads the sound from the game's search path, which includes the sounds of a mounted
 map package. The name, or null when the sound system cannot take it.
*/
static void MenuQC_Precache_Sound(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *name;

	if (!vm) {
		return;
	}
	name = CSQCVM_Str(OFS_PARM0);
	if (name && S_PrecacheSound(name)) {
		*(int *)&vm->globals[OFS_RETURN] = *(int *)&vm->globals[OFS_PARM0];
	}
	else {
		*(int *)&vm->globals[OFS_RETURN] = 0;
	}
}

/* float() clientstate = #62 - 2 when connected, connecting or a local map loads, else 1 */
static void MenuQC_Clientstate(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	qbool busy;

	if (!vm) {
		return;
	}
	busy = cls.state >= ca_connected || (cls.state == ca_disconnected && connect_time != 0);
#ifndef CLIENTONLY
	busy = busy || sv.state != ss_dead;
#endif
	vm->globals[OFS_RETURN] = busy ? 2 : 1;
}

/* float() isdemo = #349 */
static void MenuQC_Isdemo(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (vm) {
		vm->globals[OFS_RETURN] = cls.demoplayback ? 1 : 0;
	}
}

/* void(float dest) setkeydest = #601 - 2 takes the keys, 0 gives them up */
static void MenuQC_Setkeydest(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	float dest;

	if (!vm) {
		return;
	}
	dest = vm->globals[OFS_PARM0];
	if (dest > -1 && dest < 1) {
		MenuQC_SetKeyDest(false);
	}
	else if (dest >= 2 && dest < 3) {
		MenuQC_SetKeyDest(true);
	}
	else {
		PR_RunError("setkeydest: wrong destination %g", dest);
	}
}

/* float() getkeydest = #602 - 2 while the module or a built-in page has the menu, else 0 */
static void MenuQC_Getkeydest(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (vm) {
		vm->globals[OFS_RETURN] = MenuQC_KeyDestMenu() ? 2 : 0;
	}
}

void MenuQC_RegisterBuiltins(pr1vm_t *vm)
{
	CSQCVM_RegisterMenuBuiltins(vm);

	PR1VM_RegisterBuiltin(vm, 1, (builtin_t)MenuQC_Checkextension); // #1 float(string ext) checkextension
	PR1VM_RegisterBuiltin(vm, 5, (builtin_t)MenuQC_Bprint); // #5 void(string s, ...) bprint
	PR1VM_RegisterBuiltin(vm, 6, (builtin_t)MenuQC_Msprint); // #6 void(float clientnum, string s, ...) msprint
	PR1VM_RegisterBuiltin(vm, 3, (builtin_t)MenuQC_Objerror); // #3 void(string e, ...) objerror
	PR1VM_RegisterBuiltin(vm, 14, (builtin_t)MenuQC_Cvar); // #14 float(string name) cvar
	PR1VM_RegisterBuiltin(vm, 28, (builtin_t)MenuQC_Precache_File); // #28 string(string name) precache_file
	PR1VM_RegisterBuiltin(vm, 29, (builtin_t)MenuQC_Precache_Sound); // #29 string(string sample) precache_sound
	PR1VM_RegisterBuiltin(vm, 62, (builtin_t)MenuQC_Clientstate); // #62 float() clientstate
	PR1VM_RegisterBuiltin(vm, 81, (builtin_t)MenuQC_Validstring); // #81 float(string s) validstring
	PR1VM_RegisterBuiltin(vm, 349, (builtin_t)MenuQC_Isdemo); // #349 float() isdemo
	PR1VM_RegisterBuiltin(vm, 601, (builtin_t)MenuQC_Setkeydest); // #601 void(float dest) setkeydest
	PR1VM_RegisterBuiltin(vm, 602, (builtin_t)MenuQC_Getkeydest); // #602 float() getkeydest
}
