/*
menuqc.c -- menu.dat on its own client VM

Loads the menu module the user installed in the game directory and calls its
entry points. A runtime error never reaches the connection: it unloads the
module and the built-in menu stays in use.
*/

#include "quakedef.h"
#include "tr_types.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "menuqc.h"

#define MENUQC_PROGS "menu.dat"
#define MENUQC_LABEL "MenuQC: menu.dat"
#define MENUQC_CRC 10020
// System definitions compiled in the wrong order; accepted with a warning.
#define MENUQC_CRC_MISORDERED 12776
// Different limit messages remembered as printed; past that they repeat.
#define MENUQC_LIMIT_MESSAGES 32

typedef struct menuqc_s {
	pr1vm_t vm;
	csqc_strpool_t strpool;
	byte *module_data; // the VM's lumps point into it
	float *globals_owned; // numglobals plus two zero words
	byte *world_fields;
	edict_t world;

	qbool loaded;
	qbool failed; // a runtime error ended the current call
	qbool executing;
	qbool drawing; // m_draw is running

	// Function numbers, 0 when the module has none.
	int func_init;
	int func_shutdown;
	int func_draw;
	int func_keydown;
	int func_keyup;
	int func_toggle;
	int func_consolecommand;
	int func_inputevent;
	int func_rendererrestarted;
	qbool draw_pixel_sizes; // m_draw takes two one-word parameters

	// Global offsets, -1 when the module has none.
	int global_time;
	int global_frametime;
	int global_self;
	int global_drawfontscale;

	const char *limits_told[MENUQC_LIMIT_MESSAGES]; // formats MenuQC_LimitMessage printed
	int numlimits_told;
} menuqc_t;

static menuqc_t s_menu;

// What the last load found, for the check after a game directory change.
static qbool s_found;
static int s_found_size;
static byte s_found_digest[16];
static qbool s_gamedir_changed;

static cvar_t forceqmenu = { "forceqmenu", "0", CVAR_NOTFROMSERVER };

static void MenuQC_HostPrint(pr1vm_t *vm, const char *msg)
{
	(void)vm;
	Con_Printf("%s\n", msg);
}

static void MenuQC_HostError(pr1vm_t *vm, const char *msg)
{
	Con_Printf("MenuQC program error: %s\n", msg);
	s_menu.failed = true;
	// Unwind to the outermost call; the call path unloads the module.
	if (vm && vm->abortbuf_valid && vm->abortbuf) {
		longjmp(*vm->abortbuf, 1);
	}
}

static const csqcvm_rules_t s_menu_rules = { "MenuQC" };

// Without entities there are no state frames: fail as on an unknown opcode.
static void MenuQC_StateOp(pr1vm_t *vm, float frame, func_t func)
{
	(void)vm;
	(void)frame;
	(void)func;
	PR_RunError("Bad opcode %i", OP_STATE);
}

static void MenuQC_MarkWorld(pr1vm_t *vm, csqc_strpool_t *pool)
{
	if (s_menu.world_fields && vm->edict_size > 0) {
		CSQC_Client_MarkWords(pool, (const int *)s_menu.world_fields, (size_t)vm->edict_size / sizeof(int));
	}
}

static void MenuQC_PostCall(pr1vm_t *vm)
{
	CSQC_Client_CollectTemp(vm, MenuQC_MarkWorld);
}

static void MenuQC_Free(void)
{
	PR1VM_UnLoad(&s_menu.vm);
	CSQC_Client_FreeTempStrings(&s_menu.strpool);
	Q_free(s_menu.globals_owned);
	Q_free(s_menu.world_fields);
	Q_free(s_menu.module_data);
	memset(&s_menu, 0, sizeof(s_menu));
	// The next module in this VM has its drawfontscale elsewhere.
	CSQC_Client_DrawFontScaleReset();
}

void MenuQC_LimitMessage(const char *fmt, ...)
{
	char msg[1024];
	va_list args;
	int i;

	for (i = 0; i < s_menu.numlimits_told; i++) {
		if (s_menu.limits_told[i] == fmt) {
			return;
		}
	}
	if (s_menu.numlimits_told < MENUQC_LIMIT_MESSAGES) {
		s_menu.limits_told[s_menu.numlimits_told++] = fmt;
	}
	va_start(args, fmt);
	vsnprintf(msg, sizeof(msg), fmt, args);
	va_end(args);
	Con_Printf("%s", msg);
}

static qbool MenuQC_Call(int fnum, float *ret);

// Runs m_shutdown unless the module failed or is running, then frees it.
static void MenuQC_Unload(void)
{
	int fnum;

	if (!s_menu.loaded) {
		return;
	}
	fnum = s_menu.func_shutdown;
	s_menu.func_shutdown = 0;
	if (fnum && !s_menu.failed && !s_menu.executing) {
		MenuQC_Call(fnum, NULL);
		if (!s_menu.loaded) {
			return; // m_shutdown failed and the error path freed the module
		}
	}
	MenuQC_Free();
}

/*
 The one way into the module: refused while it is not loaded, after an error and
 while it runs. ret, when given, receives the float result. A runtime error
 unloads the module without m_shutdown.
*/
static qbool MenuQC_Call(int fnum, float *ret)
{
	pr1vm_t *vm = &s_menu.vm;

	if (!s_menu.loaded || s_menu.failed || s_menu.executing) {
		return false;
	}
	if (fnum <= 0 || fnum >= vm->progs->numfunctions) {
		return false;
	}
	if (s_menu.global_time >= 0) {
		vm->globals[s_menu.global_time] = (float)Sys_DoubleTime();
	}
	if (s_menu.global_frametime >= 0) {
		vm->globals[s_menu.global_frametime] = (float)cls.trueframetime;
	}

	s_menu.executing = true;
	PR1VM_ExecuteProgram(vm, (func_t)fnum);
	s_menu.executing = false;

	if (s_menu.failed) {
		MenuQC_Unload();
		Con_Printf("MenuQC: menu.dat unloaded, using the built-in menu\n");
		return false;
	}
	if (ret) {
		*ret = vm->globals[OFS_RETURN];
	}
	return true;
}

static int MenuQC_FindFunction(const char *name)
{
	dfunction_t *f = PR1VM_FindFunction(&s_menu.vm, name);

	return f ? (int)(f - s_menu.vm.functions) : 0;
}

// Takes data, a module read by FS_LoadInstalledGameFile.
static void MenuQC_LoadData(byte *data, int size)
{
	pr1vm_t *vm = &s_menu.vm;
	dfunction_t *draw;
	int numglobals;

	memset(&s_menu, 0, sizeof(s_menu));
	s_menu.module_data = data;
	vm->host_error = MenuQC_HostError;
	vm->host_print = MenuQC_HostPrint;
	vm->abortbuf_valid = true;
	vm->get_string = CSQC_Client_GetString;
	vm->stateop = MenuQC_StateOp;
	vm->host_postcall = MenuQC_PostCall;

	if (!PR1VM_LoadClientV6(vm, data, size, MENUQC_LABEL, true, &menuqc_named_builtins)) {
		MenuQC_Free();
		return;
	}

	if (vm->progs->crc != MENUQC_CRC) {
		if (vm->progs->crc != MENUQC_CRC_MISORDERED) {
			Con_Printf("MenuQC: menu.dat refused, progs crc %d instead of %d\n", vm->progs->crc, MENUQC_CRC);
			MenuQC_Free();
			return;
		}
		Con_Printf("MenuQC: menu.dat has progs crc %d, its system definitions are out of order\n", vm->progs->crc);
	}

	numglobals = vm->progs->numglobals;
	s_menu.globals_owned = (float *)Q_malloc((size_t)(numglobals + 2) * sizeof(float));
	memcpy(s_menu.globals_owned, vm->globals, (size_t)numglobals * sizeof(float));
	vm->globals = s_menu.globals_owned;
	vm->global_struct = (globalvars_t *)s_menu.globals_owned;

	s_menu.strpool.rules = &s_menu_rules;
	CSQC_Client_BindStringPool(vm, &s_menu.strpool);
	MenuQC_RegisterBuiltins(vm);

	// World is the only entity; a module without fields has no storage for it.
	s_menu.world_fields = (byte *)Q_malloc(vm->edict_size > 0 ? (size_t)vm->edict_size : sizeof(int));
	s_menu.world.v = (entvars_t *)s_menu.world_fields;
	vm->edicts = &s_menu.world;
	vm->game_edicts = s_menu.world_fields;
	vm->num_edicts = 1;
	vm->max_edicts = 1;

	s_menu.func_init = MenuQC_FindFunction("m_init");
	s_menu.func_shutdown = MenuQC_FindFunction("m_shutdown");
	s_menu.func_draw = MenuQC_FindFunction("m_draw");
	s_menu.func_keydown = MenuQC_FindFunction("m_keydown");
	s_menu.func_keyup = MenuQC_FindFunction("m_keyup");
	s_menu.func_toggle = MenuQC_FindFunction("m_toggle");
	s_menu.func_consolecommand = MenuQC_FindFunction("m_consolecommand");
	s_menu.func_inputevent = MenuQC_FindFunction("Menu_InputEvent");
	s_menu.func_rendererrestarted = MenuQC_FindFunction("Menu_RendererRestarted");
	if (s_menu.func_draw) {
		draw = &vm->functions[s_menu.func_draw];
		s_menu.draw_pixel_sizes = draw->numparms == 2 && draw->parm_size[0] == 1 && draw->parm_size[1] == 1;
	}

	s_menu.global_time = PR1VM_FindGlobal(vm, "time");
	s_menu.global_frametime = PR1VM_FindGlobal(vm, "frametime");
	s_menu.global_self = PR1VM_FindGlobal(vm, "self");
	s_menu.global_drawfontscale = PR1VM_FindGlobal(vm, "drawfontscale");

	s_menu.loaded = true;

	// World takes its initial values in m_init and is read-only afterwards.
	vm->world_writable = true;
	MenuQC_Call(s_menu.func_init, NULL);
	s_menu.vm.world_writable = false;
}

static void MenuQC_NoteFound(const byte *data, int size)
{
	s_found = data != NULL;
	s_found_size = data ? size : 0;
	memset(s_found_digest, 0, sizeof(s_found_digest));
	if (data) {
		Com_BlockFullChecksum((void *)data, size, s_found_digest);
	}
}

static qbool MenuQC_SameAsFound(const byte *data, int size)
{
	byte digest[16];

	if (!data || !s_found) {
		return !data && !s_found;
	}
	if (size != s_found_size) {
		return false;
	}
	Com_BlockFullChecksum((void *)data, size, digest);
	return !memcmp(digest, s_found_digest, sizeof(digest));
}

void MenuQC_Load(void)
{
	byte *data;
	int size = 0;
	qbool refused = false;

	if (s_menu.loaded) {
		return;
	}
	s_gamedir_changed = false;
	MenuQC_NoteFound(NULL, 0);
	if (forceqmenu.value) {
		Con_DPrintf("MenuQC: menu.dat disabled by forceqmenu\n");
		return;
	}

	data = FS_LoadInstalledGameFile(MENUQC_PROGS, &size, &refused);
	if (!data) {
		if (refused) {
			Con_Printf("MenuQC: menu.dat is only in a map package, not loading it\n");
		}
		return;
	}
	MenuQC_NoteFound(data, size);
	MenuQC_LoadData(data, size);
}

void MenuQC_Shutdown(void)
{
	MenuQC_Unload();
}

void MenuQC_HostErrorInCall(const char *msg)
{
	pr1vm_t *vm = &s_menu.vm;

	// Raised by a builtin the module called: it unwinds to the call as a runtime error does.
	if (s_menu.executing && PR1VM_Active() == vm) {
		MenuQC_HostError(vm, msg);
	}
}

void MenuQC_GamedirChanged(void)
{
	s_gamedir_changed = true;
}

void MenuQC_Frame(void)
{
	byte *data;
	int size = 0;
	qbool same;

	if (!s_gamedir_changed) {
		return;
	}
	s_gamedir_changed = false;
	data = FS_LoadInstalledGameFile(MENUQC_PROGS, &size, NULL);
	same = MenuQC_SameAsFound(data, size);
	Q_free(data);
	if (!same) {
		MenuQC_Unload();
		MenuQC_Load();
	}
}

void MenuQC_Draw(void)
{
	pr1vm_t *vm = &s_menu.vm;
	csqc_cliparea_t clip;

	if (!s_menu.loaded || s_menu.failed || s_menu.executing || !s_menu.func_draw) {
		return;
	}
	if (s_menu.draw_pixel_sizes) {
		vm->globals[OFS_PARM0 + 0] = glConfig.vidWidth;
		vm->globals[OFS_PARM0 + 1] = 0;
		vm->globals[OFS_PARM0 + 2] = 0;
		vm->globals[OFS_PARM1 + 0] = glConfig.vidHeight;
		vm->globals[OFS_PARM1 + 1] = 0;
		vm->globals[OFS_PARM1 + 2] = 0;
	}
	else {
		vm->globals[OFS_PARM0 + 0] = vid.width;
		vm->globals[OFS_PARM0 + 1] = vid.height;
		vm->globals[OFS_PARM0 + 2] = 0;
		vm->globals[OFS_PARM1 + 0] = glConfig.vidWidth;
		vm->globals[OFS_PARM1 + 1] = glConfig.vidHeight;
		vm->globals[OFS_PARM1 + 2] = 0;
	}

	// m_draw starts without a clip area, and the one it leaves is dropped.
	memset(&clip, 0, sizeof(clip));
	CSQC_Client_SwapClipArea(&clip);
	s_menu.drawing = true;
	MenuQC_Call(s_menu.func_draw, NULL);
	s_menu.drawing = false;
	CSQC_Client_SwapClipArea(&clip);
}

void MenuQC_RendererRestarted(const char *description)
{
	pr1vm_t *vm = &s_menu.vm;

	if (!s_menu.loaded || s_menu.failed || s_menu.executing || !s_menu.func_rendererrestarted) {
		return;
	}
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM0], (char *)(description ? description : ""));
	MenuQC_Call(s_menu.func_rendererrestarted, NULL);
}

qbool MenuQC_DrawBlocked(void)
{
	return PR1VM_Active() == &s_menu.vm && !s_menu.drawing;
}

static void MenuQC_Restart_f(void)
{
	// Freeing the module under a running call would leave the interpreter on freed memory.
	// A server may not restart or unload the module.
	if (s_menu.executing || cbuf_current == &cbuf_svc) {
		return;
	}
	MenuQC_Unload();
	MenuQC_Load();
}

// menu_cmd <text>: GameCommand(text), looked up at call time.
static void MenuQC_Cmd_f(void)
{
	pr1vm_t *vm = &s_menu.vm;
	int fnum;

	if (!s_menu.loaded || s_menu.failed || s_menu.executing || cbuf_current == &cbuf_svc) {
		return;
	}
	fnum = MenuQC_FindFunction("GameCommand");
	if (!fnum) {
		return;
	}
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM0], Cmd_Args());
	MenuQC_Call(fnum, NULL);
}

void MenuQC_Init(void)
{
	Cvar_SetCurrentGroup(CVAR_GROUP_MENU);
	Cvar_Register(&forceqmenu);
	Cvar_ResetCurrentGroup();

	Cmd_AddCommand("menu_restart", MenuQC_Restart_f);
	Cmd_AddCommand("menu_cmd", MenuQC_Cmd_f);
}
