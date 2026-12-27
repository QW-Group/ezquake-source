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
#include "menu.h"
#include "menuqc.h"
#include "rulesets.h"

#define MENUQC_PROGS "menu.dat"
#define MENUQC_LABEL "MenuQC: menu.dat"
#define MENUQC_CRC 10020
// System definitions compiled in the wrong order; accepted with a warning.
#define MENUQC_CRC_MISORDERED 12776
// Different limit messages remembered as printed; past that they repeat.
#define MENUQC_LIMIT_MESSAGES 32
#define MENUQC_RULESET_RELOADS 4

// Our limit on clipboard text waiting for its paste events; the rest is dropped.
#define MENUQC_PASTE_MAX (64 * 1024)

typedef struct menuqc_s {
	pr1vm_t vm;
	csqc_strpool_t strpool;
	byte *module_data; // the VM's lumps point into it
	float *globals_owned; // numglobals plus two zero words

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

	qbool linked; // took the menu with setkeydest(2)
	byte keysdown[256]; // engine keys whose key-down the module got
	qbool keypress; // inside such a call, until MenuQC_TakeKeyPress
	float mouse_last_x, mouse_last_y; // pointer at the last frame

	char *commands[CSQCVM_MAX_COMMANDS]; // registered by the module
	int numcommands;

	int ruleset_reloads; // after calls in this frame

	char *paste; // clipboard text for the next frame, UTF-8
	size_t paste_len;
} menuqc_t;

static menuqc_t s_menu;

typedef struct menuqc_page_s {
	char *name;
	xcommand_t open;
	struct menuqc_page_s *next;
} menuqc_page_t;

static menuqc_page_t *s_pages; // built-in menu commands

// What the last load found, for the check after a game directory change.
static qbool s_found;
static int s_found_size;
static byte s_found_digest[16];
static qbool s_gamedir_changed;

static cvar_t forceqmenu = { "forceqmenu", "0", CVAR_NOTFROMSERVER };
cvar_t pr_enable_uriget = { "pr_enable_uriget", "1", CVAR_NOTFROMSERVER };

extern cvar_t in_builtinkeymap;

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

// Not for a key without a name ("<UNKNOWN KEYNUM>"): a saved config could not bind it.
static void MenuQC_SetBind(int key, const char *binding)
{
	const char *name = Key_KeynumToString(key);

	if (name[0] != '<' || !name[1]) {
		Key_SetBinding(key, binding);
	}
}

// The user installed the module: it sees and sets their binds, not one csprogs.dat put over them.
static const csqcvm_rules_t s_menu_rules = {
	"MenuQC", MenuQC_CreateModCvar, NULL, true, Key_UserBinding, MenuQC_SetBind, MenuQC_LimitMessage,
	NULL, MenuQC_CreateModCvar
};

// The menu has no state frames: fail as on an unknown opcode.
static void MenuQC_StateOp(pr1vm_t *vm, float frame, func_t func)
{
	(void)vm;
	(void)frame;
	(void)func;
	PR_RunError("Bad opcode %i", OP_STATE);
}

static void MenuQC_PostCall(pr1vm_t *vm)
{
	CSQC_Client_CollectTemp(vm, CSQCVM_MarkEnts);
}

static void MenuQC_ModuleCommand_f(void);

static void MenuQC_RemoveCommands(void)
{
	cmd_function_t *cmd;
	int i;

	for (i = 0; i < s_menu.numcommands; i++) {
		cmd = Cmd_FindCommand(s_menu.commands[i]);
		if (cmd && cmd->function == MenuQC_ModuleCommand_f) {
			Cmd_RemoveCommand(s_menu.commands[i]);
		}
		Q_free(s_menu.commands[i]);
	}
	s_menu.numcommands = 0;
}

static void MenuQC_Free(void)
{
	MenuQC_CloseFiles();
	MenuQC_ClearServerList();
	MenuQC_CancelRequests();
	MenuQC_CloseJson();
	MenuQC_RemoveCommands();
	CSQCVM_ClearAutocvars(&s_menu.strpool);
	PR1VM_UnLoad(&s_menu.vm);
	CSQC_Client_FreeTempStrings(&s_menu.strpool);
	CSQC_Client_BufReset(&s_menu.strpool);
	Q_free(s_menu.globals_owned);
	MenuQC_FreeScene();
	MenuQC_FreeEnts();
	Q_free(s_menu.module_data);
	Q_free(s_menu.paste);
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

static qbool MenuQC_Run(int fnum, float *ret);

static void MenuQC_Unlink(void)
{
	s_menu.linked = false;
	s_menu.strpool.mouse.absolute = false;
	memset(s_menu.keysdown, 0, sizeof(s_menu.keysdown));
}

// Without a built-in page only the module can serve key_menu: send those keys where
// M_LeaveMenus does, also for a console or chat line open over it.
static void MenuQC_ReleaseKeys(void)
{
	if (m_state != m_none) {
		return;
	}
	if (key_dest == key_menu) {
		M_LeaveMenus();
	}
	if (key_dest_beforecon == key_menu) {
		key_dest_beforecon = key_game;
	}
	if (key_dest_beforemm == key_menu) {
		key_dest_beforemm = key_game;
	}
}

// Hides the console as opening a built-in menu does, and leaves any built-in page.
static void MenuQC_TakeKeys(void)
{
	if ((key_dest == key_menu && m_state == m_none) || key_dest == key_hudeditor || key_dest == key_demo_controls) {
		return; // the HUD editor and demo controls hand the keys back when they close
	}
	if (key_dest != key_menu) {
		Con_ClearNotify();
		scr_conlines = 0;
		scr_con_current = 0;
	}
	M_LeaveMenus();
	key_dest = key_menu;
}

static qbool MenuQC_Ready(void)
{
	return s_menu.loaded && !s_menu.failed && !s_menu.executing;
}

qbool MenuQC_HasKeys(void)
{
	return s_menu.loaded && !s_menu.failed && s_menu.linked && key_dest == key_menu && m_state == m_none;
}

// While the module is linked the game never has the keys: they come back to it.
void MenuQC_SyncKeyDest(void)
{
	if (s_menu.linked && key_dest == key_game) {
		key_dest = key_menu;
	}
}

// Runs m_shutdown unless the module failed or is running, then frees it.
static void MenuQC_Unload(void)
{
	int fnum;

	if (!s_menu.loaded) {
		return;
	}
	MenuQC_Unlink();
	fnum = s_menu.func_shutdown;
	s_menu.func_shutdown = 0;
	if (fnum && !s_menu.failed && !s_menu.executing) {
		MenuQC_Run(fnum, NULL);
	}
	// A failed m_shutdown has freed the module already.
	if (s_menu.loaded) {
		MenuQC_Free();
	}
	MenuQC_ReleaseKeys();
}

/*
 The one way into the module: refused while it is not loaded, after an error and
 while it runs. ret, when given, receives the float result. A runtime error
 unloads the module without m_shutdown.
*/
static qbool MenuQC_Run(int fnum, float *ret)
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

// Any call but m_draw and m_shutdown: assets of a ruleset it changed are reloaded before a command
// it queued runs. Menu_RendererRestarted may change it again on each reload, so a frame has a limit.
static qbool MenuQC_Call(int fnum, float *ret)
{
	qbool ok = MenuQC_Run(fnum, ret);

	s_menu.keypress = false; // a reload below calls the module again
	if (Rulesets_ReloadPending() && s_menu.ruleset_reloads < MENUQC_RULESET_RELOADS) {
		s_menu.ruleset_reloads++;
		Rulesets_ReloadCheck();
	}
	return ok;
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
	MenuQC_InitEnts(vm);
	MenuQC_InitScene();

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

	// An absolute pointer without a cursor until the module names an image.
	s_menu.strpool.mouse.absolute = true;
	CSQCVM_SetCursor(&s_menu.strpool.mouse, "none", 0, 0, 1);
	CSQC_Client_GetCursorPos(&s_menu.mouse_last_x, &s_menu.mouse_last_y);

	CSQCVM_FindAutocvars(vm);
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

void MenuQC_CvarChanged(const cvar_t *var)
{
	if (s_menu.strpool.numautocvars) {
		CSQCVM_AutocvarChanged(&s_menu.vm, var);
	}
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

static void MenuQC_SendInput(float evtype, float a, float b)
{
	pr1vm_t *vm = &s_menu.vm;

	vm->globals[OFS_PARM0] = evtype;
	vm->globals[OFS_PARM1] = a;
	vm->globals[OFS_PARM2] = b;
	vm->globals[OFS_PARM3] = 0;
	MenuQC_Call(s_menu.func_inputevent, NULL);
}

static void MenuQC_SendKey(qbool down, int key, int unichar)
{
	pr1vm_t *vm = &s_menu.vm;
	int fnum = down ? s_menu.func_keydown : s_menu.func_keyup;

	if (s_menu.func_inputevent) {
		MenuQC_SendInput(down ? IE_KEYDOWN : IE_KEYUP, CSQC_Client_KeynumToQC(key), unichar);
	}
	else if (fnum) {
		vm->globals[OFS_PARM0] = CSQC_Client_KeynumToQC(key);
		vm->globals[OFS_PARM1] = unichar;
		MenuQC_Call(fnum, NULL);
	}
}

// An absolute position is sent only when the pointer moved.
static void MenuQC_SendPointer(void)
{
	float x, y;
	qbool moved;

	CSQC_Client_GetCursorPos(&x, &y);
	moved = x != s_menu.mouse_last_x || y != s_menu.mouse_last_y;
	s_menu.mouse_last_x = x;
	s_menu.mouse_last_y = y;
	if (moved && s_menu.strpool.mouse.absolute && s_menu.func_inputevent && MenuQC_HasKeys()) {
		MenuQC_SendInput(IE_MOUSEABS, x, y);
	}
}

static void MenuQC_DeliverPaste(void);

void MenuQC_Frame(void)
{
	byte *data;
	int size = 0;
	qbool same;

	s_menu.ruleset_reloads = 0;
	if (s_menu.paste) {
		MenuQC_DeliverPaste();
	}
	MenuQC_WebFrame();
	if (s_gamedir_changed) {
		s_gamedir_changed = false;
		data = FS_LoadInstalledGameFile(MENUQC_PROGS, &size, NULL);
		same = MenuQC_SameAsFound(data, size);
		Q_free(data);
		if (!same) {
			MenuQC_Unload();
			MenuQC_Load();
		}
	}
	if (MenuQC_Ready()) {
		MenuQC_SyncKeyDest();
		MenuQC_SendPointer();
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

	// Disconnected, the console under the module is covered as under a built-in page.
	if (MenuQC_HasKeys() && SCR_NEED_CONSOLE_BACKGROUND) {
		Draw_ConsoleBackground(scr_con_current);
	}

	// m_draw starts without a clip area, and the one it leaves is dropped.
	memset(&clip, 0, sizeof(clip));
	CSQC_Client_SwapClipArea(&clip);
	s_menu.drawing = true;
	MenuQC_Run(s_menu.func_draw, NULL);
	s_menu.drawing = false;
	CSQC_Client_SwapClipArea(&clip);
}

qbool MenuQC_UriGetCallback(float id, float status, char *data, int bytes, int self)
{
	pr1vm_t *vm = &s_menu.vm;
	int fnum, oldself = 0;

	if (!MenuQC_Ready()) {
		return false;
	}
	if (!(fnum = MenuQC_FindFunction("URI_Get_Callback"))) {
		Con_Printf("MenuQC: URI_Get_Callback missing\n");
		return true;
	}
	vm->globals[OFS_PARM0] = id;
	vm->globals[OFS_PARM1] = status;
	if (data) {
		PR1VM_ClientSetTempBytes(vm, (int *)&vm->globals[OFS_PARM2], data, (size_t)bytes);
	}
	else {
		*(int *)&vm->globals[OFS_PARM2] = 0;
	}
	*(int *)&vm->globals[OFS_PARM3] = bytes;
	if (s_menu.global_self >= 0) {
		oldself = *(int *)&vm->globals[s_menu.global_self];
		*(int *)&vm->globals[s_menu.global_self] = self;
	}
	MenuQC_Call(fnum, NULL);
	if (!MenuQC_Ready()) {
		return false;
	}
	if (s_menu.global_self >= 0) {
		*(int *)&vm->globals[s_menu.global_self] = oldself;
	}
	return true;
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

qbool MenuQC_Running(void)
{
	return s_menu.executing;
}

qbool MenuQC_TakeKeyPress(void)
{
	qbool keypress = s_menu.keypress;

	s_menu.keypress = false;
	return keypress;
}

qbool MenuQC_DrawBlocked(void)
{
	if (PR1VM_Active() == &s_menu.vm) {
		return !s_menu.drawing;
	}
	// a menu's view of the map, drawn without the HUD
	return r_refdef2.map_no_hud;
}

static void MenuQC_CallToggle(float mode)
{
	if (s_menu.func_toggle) {
		s_menu.vm.globals[OFS_PARM0] = mode;
		MenuQC_Call(s_menu.func_toggle, NULL);
	}
}

qbool MenuQC_ToggleMenu(void)
{
	if (!s_menu.loaded || s_menu.failed) {
		return false;
	}
	// A built-in page open over the module's menu stays as it is.
	if (key_dest == key_menu && m_state != m_none) {
		return s_menu.linked;
	}
	if (s_menu.executing) {
		return true;
	}
	MenuQC_SyncKeyDest();
	if (MenuQC_HasKeys()) {
		// The module decides what togglemenu does to its menu.
		MenuQC_CallToggle(1);
		return s_menu.loaded;
	}
	if (s_menu.linked) {
		// A console opened over the module stays, unless it fills the screen.
		if (key_dest != key_console || SCR_NEED_CONSOLE_BACKGROUND) {
			MenuQC_TakeKeys();
		}
		return true;
	}
	MenuQC_CallToggle(1);
	if (!s_menu.loaded) {
		return false; // m_toggle failed: the built-in menu opens instead
	}
	// The console closes even when the module does not take the keys.
	if (!s_menu.linked && (key_dest == key_console || KeyDestStartupDemo(key_dest))) {
		key_dest = key_game;
	}
	return true;
}

void MenuQC_Close(qbool force)
{
	if (!MenuQC_Ready()) {
		return;
	}
	if (!force) {
		if (s_menu.linked || key_dest == key_menu) {
			MenuQC_CallToggle(0);
		}
		return;
	}
	if (!s_menu.linked) {
		return;
	}
	MenuQC_Unlink();
	MenuQC_CallToggle(0);
	if (s_menu.linked) {
		Con_Printf("MenuQC: menu.dat kept the keys when told to close, unloading it\n");
		MenuQC_Unload();
		Rulesets_ReloadCheck();
	}
	MenuQC_ReleaseKeys();
}

void MenuQC_SetKeyDest(qbool menu)
{
	if (!s_menu.loaded) {
		return;
	}
	if (!menu) {
		if (s_menu.linked) {
			MenuQC_Unlink();
		}
		// Also inside a forced close, which unlinked the module already.
		MenuQC_ReleaseKeys();
		return;
	}
	if (!s_menu.linked) {
		s_menu.linked = true;
		MenuQC_TakeKeys();
	}
	else if (key_dest == key_message || key_dest == key_game) {
		key_dest = key_menu;
	}
	s_menu.strpool.mouse.absolute = true;
}

qbool MenuQC_KeyDestMenu(void)
{
	return s_menu.linked || key_dest == key_menu;
}

qbool MenuQC_KeyEvent(int key, int unichar, qbool down)
{
	if (!MenuQC_Ready() || key <= 0 || key >= (int)sizeof(s_menu.keysdown)) {
		return false;
	}
	MenuQC_SyncKeyDest();
	if (!down) {
		// Never used up, so the release half of a +command binding still runs.
		if (s_menu.keysdown[key]) {
			s_menu.keysdown[key] = 0;
			MenuQC_SendKey(false, key, 0);
		}
		return false;
	}
	if (!MenuQC_HasKeys() || Key_IsFunctionKey(key)) {
		return false;
	}
	if (Key_IsConsoleToggle(key)) {
		Con_ToggleConsole_f();
		return true;
	}
	// Not for the repeats of a held key, nor for scrolling.
	s_menu.keypress = !keydown[key] && key != K_MWHEELUP && key != K_MWHEELDOWN;
	s_menu.keysdown[key] = 1;
	MenuQC_SendKey(true, key, in_builtinkeymap.value ? unichar : 0);
	s_menu.keypress = false;
	return true;
}

// One code point, 0 for a malformed sequence; never reads past the terminator.
static int MenuQC_DecodeUTF8(const unsigned char **text)
{
	const unsigned char *s = *text;
	int c = *s++, more, min;

	if (c < 0x80) {
		more = 0;
		min = 0;
	}
	else if (c >= 0xc2 && c <= 0xdf) {
		more = 1;
		min = 0x80;
		c &= 0x1f;
	}
	else if (c >= 0xe0 && c <= 0xef) {
		more = 2;
		min = 0x800;
		c &= 0x0f;
	}
	else if (c >= 0xf0 && c <= 0xf4) {
		more = 3;
		min = 0x10000;
		c &= 0x07;
	}
	else {
		*text = s;
		return 0;
	}
	while (more--) {
		if ((*s & 0xc0) != 0x80) {
			*text = s;
			return 0;
		}
		c = (c << 6) | (*s++ & 0x3f);
	}
	*text = s;
	if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) {
		return 0;
	}
	return c;
}

qbool MenuQC_TextInput(const char *text)
{
	const unsigned char *s = (const unsigned char *)text;
	int c;

	if (!MenuQC_HasKeys()) {
		return false;
	}
	// With the built-in keymap the character came with the key-down.
	if (in_builtinkeymap.value) {
		return true;
	}
	while (*s && MenuQC_HasKeys()) {
		c = MenuQC_DecodeUTF8(&s);
		if (c) {
			MenuQC_SendKey(true, 0, c);
			if (s_menu.linked) {
				MenuQC_SendKey(false, 0, c);
			}
		}
	}
	return true;
}

void MenuQC_QueuePaste(const char *text)
{
	size_t start = s_menu.paste_len, o = start;
	const char *s = text;

	if (!s_menu.loaded || !s_menu.func_inputevent || !s || !*s) {
		return;
	}
	if (!s_menu.paste) {
		s_menu.paste = (char *)Q_malloc(MENUQC_PASTE_MAX + 1);
	}
	for (; *s && o < MENUQC_PASTE_MAX; s++) {
		if (s[0] != '\r' || s[1] != '\n') {
			s_menu.paste[o++] = *s;
		}
	}
	if (*s) {
		// The text ends before a sequence the limit cut in two.
		if (((byte)*s & 0xc0) == 0x80) {
			while (o > start && ((byte)s_menu.paste[o - 1] & 0xc0) == 0x80) {
				o--;
			}
			if (o > start && (byte)s_menu.paste[o - 1] >= 0xc0) {
				o--;
			}
		}
		MenuQC_LimitMessage("MenuQC: clipboard text past %d bytes dropped\n", MENUQC_PASTE_MAX);
	}
	s_menu.paste[o] = 0;
	s_menu.paste_len = o;
}

// One pass over the text queued before this frame; text queued meanwhile waits a frame.
static void MenuQC_DeliverPaste(void)
{
	char *text = s_menu.paste;
	const unsigned char *s = (const unsigned char *)text;
	int c;

	s_menu.paste = NULL;
	s_menu.paste_len = 0;
	// An error in the module unloads it and ends the pass.
	while (*s && s_menu.loaded) {
		c = MenuQC_DecodeUTF8(&s);
		MenuQC_SendInput(IE_PASTE, 0, c ? c : 0xfffd);
	}
	Q_free(text);
}

void MenuQC_MouseMove(float dx, float dy)
{
	if (!MenuQC_Ready()) {
		return;
	}
	MenuQC_SyncKeyDest();
	s_menu.strpool.mouse.move_x += dx;
	s_menu.strpool.mouse.move_y += dy;
	if ((dx || dy) && !s_menu.strpool.mouse.absolute && s_menu.func_inputevent && MenuQC_HasKeys()) {
		CSQC_Client_ScaleCursorDelta(&dx, &dy);
		MenuQC_SendInput(IE_MOUSEDELTA, dx, dy);
	}
}

qbool MenuQC_DrawCursor(void)
{
	if (!MenuQC_HasKeys()) {
		return false;
	}
	// An image that does not load falls back to the engine cursor.
	return !s_menu.strpool.mouse.absolute || CSQCVM_DrawCursor(&s_menu.strpool.mouse);
}

qbool MenuQC_MouseAbsolute(void)
{
	return s_menu.strpool.mouse.absolute;
}

qbool MenuQC_ConsoleCommand(const char *line)
{
	pr1vm_t *vm = &s_menu.vm;
	float ret = 0;

	// A confined line is never offered: the module would get what its source may not pass on.
	if (!MenuQC_Ready() || !s_menu.func_consolecommand || Cmd_LineConfined()) {
		return false;
	}
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM0], (char *)line);
	// After a runtime error the line goes on as if the module had declined it.
	return MenuQC_Call(s_menu.func_consolecommand, &ret) && ret != 0;
}

// The running command as one line: argv(0), then the arguments as given.
static char *MenuQC_CommandLine(void)
{
	size_t len = strlen(Cmd_Argv(0)) + 1;
	char *line;

	if (Cmd_Argc() > 1) {
		len += strlen(Cmd_Args()) + 1;
	}
	line = (char *)Q_malloc(len);
	if (Cmd_Argc() > 1) {
		snprintf(line, len, "%s %s", Cmd_Argv(0), Cmd_Args());
	}
	else {
		strlcpy(line, Cmd_Argv(0), len);
	}
	return line;
}

static void MenuQC_PageCommand_f(void)
{
	menuqc_page_t *page = s_pages;
	char *line;
	qbool handled;

	while (page && strcasecmp(page->name, Cmd_Argv(0))) {
		page = page->next;
	}
	if (!page) {
		return;
	}
	line = MenuQC_CommandLine();
	handled = MenuQC_ConsoleCommand(line);
	Q_free(line);
	if (!handled) {
		page->open();
	}
}

void MenuQC_AddMenuCommand(char *name, xcommand_t open)
{
	menuqc_page_t *page = (menuqc_page_t *)Q_malloc(sizeof(*page));

	page->name = name;
	page->open = open;
	page->next = s_pages;
	s_pages = page;
	Cmd_AddCommand(name, MenuQC_PageCommand_f);
}

static void MenuQC_ModuleCommand_f(void)
{
	char *line = MenuQC_CommandLine();

	MenuQC_ConsoleCommand(line);
	Q_free(line);
}

// An existing command keeps its name; a cvar's name would hide the cvar.
void MenuQC_RegisterCommand(const char *name)
{
	char *copy;

	if (!CSQCVM_ValidName(name)) {
		Con_DPrintf("MenuQC: registercommand: not a usable name\n");
		return;
	}
	if (Cmd_Exists((char *)name)) {
		return;
	}
	if (Cvar_Find(name)) {
		Con_DPrintf("MenuQC: registercommand: %s is a cvar\n", name);
		return;
	}
	if (s_menu.numcommands >= CSQCVM_MAX_COMMANDS) {
		MenuQC_LimitMessage("MenuQC: registercommand: more than %d commands, %s not added\n", CSQCVM_MAX_COMMANDS, name);
		return;
	}
	copy = Q_strdup(name);
	if (!Cmd_AddRemCommand(copy, MenuQC_ModuleCommand_f)) {
		Q_free(copy);
		return;
	}
	s_menu.commands[s_menu.numcommands++] = copy;
}

static qbool MenuQC_Linked(void)
{
	return s_menu.loaded && !s_menu.failed && s_menu.linked;
}

int MenuQC_TopMenu(int state, int top)
{
	if (!MenuQC_Linked()) {
		return m_none;
	}
	return m_state == m_none ? state : top;
}

qbool MenuQC_LeavePage(int top)
{
	if (!MenuQC_Linked() || key_dest != key_menu || m_state == m_none || m_state != top) {
		return false;
	}
	// The keys go back to the module on the next sync.
	M_LeaveMenus();
	return true;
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
	Rulesets_ReloadCheck();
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
	Cvar_Register(&pr_enable_uriget);
	Cvar_ResetCurrentGroup();

	Cmd_AddCommand("menu_restart", MenuQC_Restart_f);
	Cmd_AddCommand("menu_cmd", MenuQC_Cmd_f);
}
