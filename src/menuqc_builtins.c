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
#include "keys.h"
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
	{ "findkeysforcommandex", CSQCVM_BUILTIN_FINDKEYSFORCOMMANDEX },
	{ "clipboard_set", MENUQC_BUILTIN_CLIPBOARD_SET },
	{ "search_getfilesize", MENUQC_BUILTIN_SEARCH_GETFILESIZE },
	{ "search_getfilemtime", MENUQC_BUILTIN_SEARCH_GETFILEMTIME },
	{ "clipboard_get", MENUQC_BUILTIN_CLIPBOARD_GET },
	{ "json_parse", MENUQC_BUILTIN_JSON_PARSE },
	{ "json_free", MENUQC_BUILTIN_JSON_FREE },
	{ "json_get_value_type", MENUQC_BUILTIN_JSON_GET_VALUE_TYPE },
	{ "json_get_integer", MENUQC_BUILTIN_JSON_GET_INTEGER },
	{ "json_get_float", MENUQC_BUILTIN_JSON_GET_FLOAT },
	{ "json_get_string", MENUQC_BUILTIN_JSON_GET_STRING },
	{ "json_find_object_child", MENUQC_BUILTIN_JSON_FIND_OBJECT_CHILD },
	{ "json_get_length", MENUQC_BUILTIN_JSON_GET_LENGTH },
	{ "json_get_child_at_index", MENUQC_BUILTIN_JSON_GET_CHILD_AT_INDEX },
	{ "json_get_name", MENUQC_BUILTIN_JSON_GET_NAME },
	{ "itof", CSQCVM_BUILTIN_ITOF },
	{ "ftoi", CSQCVM_BUILTIN_FTOI },
	{ "fwrite", MENUQC_BUILTIN_FWRITE },
	{ "removeinstant", MENUQC_BUILTIN_REMOVEINSTANT },
	{ "findentityfield", MENUQC_BUILTIN_FINDENTITYFIELD },
	{ "entityfieldref", MENUQC_BUILTIN_ENTITYFIELDREF },
	{ "openurl", MENUQC_BUILTIN_OPENURL },
	{ NULL, 0 }
};

// Cvars the loaded module made. They outlive it, as a setting the user saves has to.
static int menuqc_new_cvars;

const csqcvm_namedbuiltins_t menuqc_named_builtins = { menuqc_names, CSQCVM_BUILTIN_NAMED_UNKNOWN, "menu" };

extern double connect_time;
extern void IN_DeactivateMouse(void);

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

// An altstr is a list of quoted strings: "'first' 'second'".
static const char *MenuQC_AltstrArg(int ofs)
{
	const char *s = CSQCVM_Str(ofs);

	return s ? s : "";
}

// Moves into quoted string n and copies what it passes to *out, without the
// backslashes. An escaped quote counts as a quote here.
static const char *MenuQC_AltstrSeek(const char *s, int n, char **out)
{
	unsigned int quotes = (unsigned int)n * 2 + 1;

	for (; *s && quotes; s++) {
		if (*s == '\\' && !*++s) {
			break;
		}
		if (*s == '\'') {
			quotes--;
		}
		if (out) {
			*(*out)++ = *s;
		}
	}
	return s;
}

/* float(string altstr) altstr_count = #82 */
static void MenuQC_Altstr_Count(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *s;
	int quotes = 0;

	if (!vm) {
		return;
	}
	for (s = MenuQC_AltstrArg(OFS_PARM0); *s; s++) {
		if (*s == '\\') {
			if (!*++s) {
				break;
			}
		}
		else if (*s == '\'') {
			quotes++;
		}
	}
	vm->globals[OFS_RETURN] = quotes / 2;
}

/* string(string s) altstr_prepare = #83 - s with its quotes escaped */
static void MenuQC_Altstr_Prepare(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *s;
	char *text, *out;

	if (!vm) {
		return;
	}
	s = MenuQC_AltstrArg(OFS_PARM0);
	text = out = (char *)Q_malloc(strlen(s) * 2 + 1);
	for (; *s; s++) {
		if (*s == '\'') {
			*out++ = '\\';
		}
		*out++ = *s;
	}
	*out = 0;
	PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], text);
	Q_free(text);
}

/* string(string altstr, float n) altstr_get = #84 - string n without its escapes, "" past the last */
static void MenuQC_Altstr_Get(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *s;
	char *text, *out;

	if (!vm) {
		return;
	}
	s = MenuQC_AltstrSeek(MenuQC_AltstrArg(OFS_PARM0), Q_ftoi(vm->globals[OFS_PARM1]), NULL);
	text = out = (char *)Q_malloc(strlen(s) + 1);
	for (; *s && *s != '\''; s++) {
		if (*s == '\\' && !*++s) {
			break;
		}
		*out++ = *s;
	}
	*out = 0;
	PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], text);
	Q_free(text);
}

/*
 string(string altstr, float n, string value) altstr_set = #85
 altstr with string n replaced; past the last, value goes at the end without quotes.
*/
static void MenuQC_Altstr_Set(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *s, *value;
	char *text, *out;
	size_t size;

	if (!vm) {
		return;
	}
	s = MenuQC_AltstrArg(OFS_PARM0);
	value = MenuQC_AltstrArg(OFS_PARM2);
	size = strlen(s) + strlen(value) + 1;
	text = out = (char *)Q_malloc(size);
	s = MenuQC_AltstrSeek(s, Q_ftoi(vm->globals[OFS_PARM1]), &out);
	for (; *s && *s != '\''; s++) {
		if (*s == '\\' && !*++s) {
			break;
		}
	}
	*out = 0;
	strlcat(text, value, size);
	strlcat(text, s, size);
	PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], text);
	Q_free(text);
}

/*
 void(string cmd, ...) localcmd = #13
 Appended to the command buffer as given, run after the module returns.
*/
static void MenuQC_Localcmd(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *s, *text;
	size_t len = 0, n;
	int i;

	if (!vm) {
		return;
	}
	if (vm->argc == 1) {
		s = CSQCVM_Str(OFS_PARM0);
		if (s) {
			Cbuf_AddText(s);
		}
		return;
	}
	// One piece, so a line too long for the buffer is dropped whole.
	for (i = 0; i < vm->argc; i++) {
		s = CSQCVM_Str(OFS_PARM0 + i * 3);
		len += s ? strlen(s) : 0;
	}
	text = (char *)Q_malloc(len + 1);
	len = 0;
	for (i = 0; i < vm->argc; i++) {
		s = CSQCVM_Str(OFS_PARM0 + i * 3);
		n = s ? strlen(s) : 0;
		if (n) {
			memcpy(text + len, s, n);
			len += n;
		}
	}
	text[len] = 0;
	Cbuf_AddText(text);
	Q_free(text);
}

// NULL for a missing or read-guarded cvar; a set_tp one is kept for team messages.
static cvar_t *MenuQC_ReadableCvar(const char *name)
{
	cvar_t *v = name && name[0] ? Cvar_Find(name) : NULL;

	return v && !(v->flags & CVAR_NOUNSAFEEXPAND) && !v->teamplay ? v : NULL;
}

// A latched cvar reads as the value it is waiting for.
static char *MenuQC_CvarString(cvar_t *v)
{
	return v->latchedString ? v->latchedString : v->string;
}

/*
 float(string name) cvar = #14
 0 for unknown and read-guarded cvars; the vid_ names report the screen size.
*/
static void MenuQC_Cvar(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *name;
	cvar_t *v;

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
		v = MenuQC_ReadableCvar(name);
		vm->globals[OFS_RETURN] = v ? Q_atof(MenuQC_CvarString(v)) : 0;
	}
}

// A cvar the module makes: refused for names a command or the config cannot use.
static cvar_t *MenuQC_CreateCvar(const char *name, const char *value, int flags)
{
	if (!CSQCVM_ValidName(name) || Cmd_Exists((char *)name)) {
		return NULL;
	}
	if (menuqc_new_cvars >= CSQCVM_MAX_CVARS) {
		MenuQC_LimitMessage("MenuQC: more than %d new cvars, %s not made\n", CSQCVM_MAX_CVARS, name);
		return NULL;
	}
	menuqc_new_cvars++;
	return Cvar_Create(name, value, flags);
}

// Cvars the server and game code cannot set stay the user's.
static qbool MenuQC_CvarSetRefused(cvar_t *v)
{
	if (!(v->flags & CVAR_NOTFROMSERVER)) {
		return false;
	}
	Con_DPrintf("MenuQC: cvar_set %s refused\n", v->name);
	return true;
}

cvar_t *MenuQC_CreateModCvar(const char *name, const char *value)
{
	return MenuQC_CreateCvar(name, value, CVAR_MOD_CREATED);
}

/*
 void(string name, string value) cvar_set = #15
 A missing cvar is made, not saved in the config.
*/
static void MenuQC_Cvar_Set(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *name, *value;
	cvar_t *v;

	if (!vm) {
		return;
	}
	name = CSQCVM_Str(OFS_PARM0);
	value = CSQCVM_Str(OFS_PARM1);
	v = name ? Cvar_Find(name) : NULL;
	if (!v) {
		v = MenuQC_CreateModCvar(name, "");
	}
	if (v && !MenuQC_CvarSetRefused(v)) {
		Cvar_Set(v, value ? value : "");
	}
}

/*
 float(string name, string value, float flags) registercvar = #42
 1 when made; value and flags count only with all three arguments. Flag 32 saves
 the cvar in the config and 2048 guards reads; other flags are not supported.
*/
static void MenuQC_Registercvar(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *name, *value = NULL;
	cvar_t *v;
	int flags = 0, cvarflags = CVAR_MOD_CREATED;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = 0;
	name = CSQCVM_Str(OFS_PARM0);
	if (vm->argc > 2) {
		value = CSQCVM_Str(OFS_PARM1);
		flags = Q_ftoi(vm->globals[OFS_PARM2]);
	}
	if (flags & 32) {
		flags &= ~32;
		cvarflags = CVAR_NONE;
	}
	if (flags & 2048) {
		flags &= ~2048;
		cvarflags |= CVAR_NOUNSAFEEXPAND;
	}
	if (flags) {
		Con_Printf("MenuQC: registercvar %s: flags %x not supported\n", name ? name : "", flags);
	}
	if (!name) {
		return;
	}
	v = Cvar_Find(name);
	if (v) {
		v->flags &= ~CVAR_TEMP; // a value from the config, still in use after start-up
		return;
	}
	if (MenuQC_CreateCvar(name, value ? value : "", cvarflags)) {
		vm->globals[OFS_RETURN] = 1;
	}
}

/* string(string name) cvar_string = #71 - null for unknown and read-guarded cvars */
static void MenuQC_Cvar_String(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	cvar_t *v;

	if (!vm) {
		return;
	}
	v = MenuQC_ReadableCvar(CSQCVM_Str(OFS_PARM0));
	if (v) {
		CSQCVM_SetRetStr(MenuQC_CvarString(v));
	}
	else {
		*(int *)&vm->globals[OFS_RETURN] = 0;
	}
}

/* void(string name, optional string description) registercommand = #352 - the description is not kept */
static void MenuQC_Registercommand(void)
{
	if (CSQCVM_Active()) {
		MenuQC_RegisterCommand(CSQCVM_Str(OFS_PARM0));
	}
}

/* void(float cliptype, string text) clipboard_set = #0 - type 1 is the primary selection */
static void MenuQC_Clipboard_Set(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *text;

	if (!vm) {
		return;
	}
	text = CSQCVM_Str(OFS_PARM1);
	if (Q_ftoi(vm->globals[OFS_PARM0]) == 1) {
		SDL_SetPrimarySelectionText(text ? text : "");
	}
	else {
		Sys_CopyToClipboard(text ? text : "");
	}
}

/* void(float cliptype) clipboard_get = #0 - the text comes as paste events */
static void MenuQC_Clipboard_Get(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char *text;

	if (!vm) {
		return;
	}
	text = Q_ftoi(vm->globals[OFS_PARM0]) == 1 ? SDL_GetPrimarySelectionText() : SDL_GetClipboardText();
	MenuQC_QueuePaste(text);
	SDL_free(text);
}

// The system opens files and programs by address too, so only the web, and only the
// characters an address may have.
static qbool MenuQC_IsWebAddress(const char *url)
{
	const char *host;

	if (!strncasecmp(url, "https://", 8)) {
		host = url + 8;
	}
	else if (!strncasecmp(url, "http://", 7)) {
		host = url + 7;
	}
	else {
		return false;
	}
	if (!isalnum((byte)*host) && *host != '[') {
		return false;
	}
	// A name before the host makes one site look like another: https://a.example@b.example
	if (host[strcspn(host, "/?#@")] == '@') {
		return false;
	}
	for (; *url; url++) {
		if (*url <= ' ' || *url > '~' || strchr("\"<>\\^`{|}", *url)) {
			return false;
		}
	}
	return true;
}

// Keep the caller waiting for the answer so openurl still reports SDL_OpenURL's result.
// SDL's X11 dialog does not wrap long lines. Never offer to open a truncated address.
static qbool MenuQC_ConfirmURL(const char *url)
{
	enum {
		URL_CANCEL,
		URL_OPEN,
		WIDTH = 64,
		MAX_URL = 1024
	};
	static const SDL_MessageBoxButtonData buttons[] = {
		{ SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, URL_CANCEL, "Cancel" },
		{ 0, URL_OPEN, "Open in browser" }
	};
	char message[MAX_URL + MAX_URL / WIDTH + 1];
	SDL_MessageBoxData box = { SDL_MESSAGEBOX_INFORMATION, SDL_GetKeyboardFocus(), "ezQuake - Open external link?", message, SDL_arraysize(buttons), buttons, NULL };
	int choice = URL_CANCEL;
	size_t i, n = 0;

	if (strlen(url) > MAX_URL) {
		Con_Printf("openurl: address too long to display\n");
		return false;
	}
	for (i = 0; url[i]; i++) {
		if (i && i % WIDTH == 0) {
			message[n++] = '\n';
		}
		message[n++] = url[i];
	}
	message[n] = 0;
	// Release the input grab for the dialog. IN_Frame restores it if needed.
	IN_DeactivateMouse();
	if (!SDL_ShowMessageBox(&box, &choice)) {
		Con_Printf("openurl: %s\n", SDL_GetError());
		return false;
	}
	return choice == URL_OPEN;
}

/*
 float(string url) openurl = #0
 Asks before opening an http or https address in the browser. Only once while the
 module is told of a key or click. False on cancel or failure. True when the system
 took the address, which doesn't tell that the page loaded.
*/
static void MenuQC_Openurl(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *url;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = 0;
	url = CSQCVM_Str(OFS_PARM0);
	if (!url || !MenuQC_IsWebAddress(url)) {
		Con_DPrintf("openurl: not a web address\n");
		return;
	}
	if (!MenuQC_TakeKeyPress()) {
		Con_DPrintf("openurl: only for a key or a click\n");
		return;
	}
	if (!MenuQC_ConfirmURL(url)) {
		return;
	}
	if (!SDL_OpenURL(url)) {
		Con_Printf("openurl: %s\n", SDL_GetError());
		return;
	}
	vm->globals[OFS_RETURN] = 1;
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
	menuqc_new_cvars = 0;
	CSQCVM_RegisterMenuBuiltins(vm);

	PR1VM_RegisterBuiltin(vm, 1, (builtin_t)MenuQC_Checkextension); // #1 float(string ext) checkextension
	PR1VM_RegisterBuiltin(vm, 5, (builtin_t)MenuQC_Bprint); // #5 void(string s, ...) bprint
	PR1VM_RegisterBuiltin(vm, 6, (builtin_t)MenuQC_Msprint); // #6 void(float clientnum, string s, ...) msprint
	PR1VM_RegisterBuiltin(vm, 13, (builtin_t)MenuQC_Localcmd); // #13 void(string cmd, ...) localcmd
	PR1VM_RegisterBuiltin(vm, 14, (builtin_t)MenuQC_Cvar); // #14 float(string name) cvar
	PR1VM_RegisterBuiltin(vm, 15, (builtin_t)MenuQC_Cvar_Set); // #15 void(string name, string value) cvar_set
	PR1VM_RegisterBuiltin(vm, 28, (builtin_t)MenuQC_Precache_File); // #28 string(string name) precache_file
	PR1VM_RegisterBuiltin(vm, 29, (builtin_t)MenuQC_Precache_Sound); // #29 string(string sample) precache_sound
	PR1VM_RegisterBuiltin(vm, 42, (builtin_t)MenuQC_Registercvar); // #42 float(string name, string value, float flags) registercvar
	PR1VM_RegisterBuiltin(vm, 62, (builtin_t)MenuQC_Clientstate); // #62 float() clientstate
	PR1VM_RegisterBuiltin(vm, 71, (builtin_t)MenuQC_Cvar_String); // #71 string(string name) cvar_string
	PR1VM_RegisterBuiltin(vm, 81, (builtin_t)MenuQC_Validstring); // #81 float(string s) validstring
	PR1VM_RegisterBuiltin(vm, 82, (builtin_t)MenuQC_Altstr_Count); // #82 float(string altstr) altstr_count
	PR1VM_RegisterBuiltin(vm, 83, (builtin_t)MenuQC_Altstr_Prepare); // #83 string(string s) altstr_prepare
	PR1VM_RegisterBuiltin(vm, 84, (builtin_t)MenuQC_Altstr_Get); // #84 string(string altstr, float n) altstr_get
	PR1VM_RegisterBuiltin(vm, 85, (builtin_t)MenuQC_Altstr_Set); // #85 string(string altstr, float n, string value) altstr_set
	PR1VM_RegisterBuiltin(vm, 349, (builtin_t)MenuQC_Isdemo); // #349 float() isdemo
	PR1VM_RegisterBuiltin(vm, 352, (builtin_t)MenuQC_Registercommand); // #352 void(string name, optional string description) registercommand
	PR1VM_RegisterBuiltin(vm, 601, (builtin_t)MenuQC_Setkeydest); // #601 void(float dest) setkeydest
	PR1VM_RegisterBuiltin(vm, 602, (builtin_t)MenuQC_Getkeydest); // #602 float() getkeydest
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_CLIPBOARD_SET, (builtin_t)MenuQC_Clipboard_Set); // #0 void(float cliptype, string text) clipboard_set
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_CLIPBOARD_GET, (builtin_t)MenuQC_Clipboard_Get); // #0 void(float cliptype) clipboard_get
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_OPENURL, (builtin_t)MenuQC_Openurl); // #0 float(string url) openurl
	MenuQC_RegisterFileBuiltins(vm);
	MenuQC_RegisterServerListBuiltins(vm);
	MenuQC_RegisterWebBuiltins(vm);
	MenuQC_RegisterJsonBuiltins(vm);
	MenuQC_RegisterEntBuiltins(vm);
	MenuQC_RegisterSceneBuiltins(vm);
}
