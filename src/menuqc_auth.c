/*
menuqc_auth.c -- HTTP bearer credentials of menu.dat

Based on Shpoike's uri_auth_new and uri_auth_get in FTE (2a517066).
Slots survive menu restarts. Lookup returns the name, HTTPS origin and
user context. The client supplies the token to libcurl.
*/

#include "quakedef.h"
#include <jansson.h>
#include <errno.h>
#ifdef _WIN32
#include <shlobj.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#include "vfs.h"
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "menuqc.h"
#include "cl_http.h"

#define MENUQC_CREDENTIALS 32
#define MENUQC_CRED_BYTES 4096
#define URI_CRED_PERSIST 1

typedef struct {
	json_t *record;
	const char *name, *origin, *context, *token; // owned by record
} menuqc_credential_t;

static menuqc_credential_t credentials[MENUQC_CREDENTIALS];
static int num_credentials;
static qbool credentials_loaded;
static json_t *saved_credentials;

static qbool MenuQC_CredUnder(const char *dir, const char *root)
{
	char resolved[MAX_OSPATH];
	size_t n;

	if (!Sys_fullpath(resolved, root, sizeof(resolved))) {
		return false;
	}
	n = strlen(resolved);
	while (n && (resolved[n - 1] == '/' || resolved[n - 1] == '\\')) {
		n--;
	}
	return !strncasecmp(dir, resolved, n) && (!dir[n] || dir[n] == '/' || dir[n] == '\\');
}

// Never fall back to a game directory when the user directory isn't available.
static qbool MenuQC_CredPath(char *path, size_t size, qbool create)
{
	char dir[MAX_OSPATH];
	searchpath_t *search;
#ifdef _WIN32
	char home[MAX_PATH];
	DWORD attrs;

	if (!SHGetSpecialFolderPathA(NULL, home, CSIDL_LOCAL_APPDATA, FALSE) ||
		!FS_FormatOSPath(dir, sizeof(dir), "%s\\ezQuake-auth", home)) {
		return false;
	}
#else
	char home[MAX_OSPATH];
	const char *user = Sys_HomeDirectory();
	struct stat st;

	if (!user || *user != '/' || !Sys_fullpath(home, user, sizeof(home)) ||
		!FS_FormatOSPath(dir, sizeof(dir), "%s/.ezquake-auth", home)) {
		return false;
	}
#endif
	if (MenuQC_CredUnder(dir, com_basedir)) {
		return false;
	}
	for (search = fs_searchpaths; search; search = search->next) {
		if (search->funcs == &osfilefuncs && MenuQC_CredUnder(dir, search->handle)) {
			return false;
		}
	}
#ifdef _WIN32
	if (create && !CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
		return false;
	}
	attrs = GetFileAttributesA(dir);
	if (attrs == INVALID_FILE_ATTRIBUTES) {
		if (create || GetLastError() != ERROR_FILE_NOT_FOUND) {
			return false;
		}
	}
	else if (!(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
		return false;
	}
#else
	if (create && mkdir(dir, 0700) && errno != EEXIST) {
		return false;
	}
	if (lstat(dir, &st)) {
		if (create || errno != ENOENT) {
			return false;
		}
	}
	else if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) {
		return false;
	}
#endif
	return FS_FormatOSPath(path, size, "%s/credentials.priv", dir);
}

// An absent file means no saved slots. An unreadable file must be left alone.
static json_t *MenuQC_CredRead(const char *path)
{
	FILE *file;
	json_t *records;
#ifdef _WIN32
	DWORD attrs = GetFileAttributesA(path);
	if (attrs == INVALID_FILE_ATTRIBUTES) {
		return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? json_array() : NULL;
	}
	if (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
		return NULL;
	}
	file = Sys_FOpenRegular(path);
#else
	struct stat st;
	int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		return errno == ENOENT ? json_array() : NULL;
	}
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) || !(file = fdopen(fd, "rb"))) {
		close(fd);
		return NULL;
	}
#endif
	if (!file) {
		return NULL;
	}
	records = json_loadf(file, JSON_REJECT_DUPLICATES, NULL);
	fclose(file);
	if (!json_is_array(records) || json_array_size(records) > MENUQC_CREDENTIALS) {
		json_decref(records);
		return NULL;
	}
	return records;
}

// Keep slot numbers stable across restarts. Never write session-only slots.
// The exclusive temporary file serializes writers. Check for changes by
// another client before replacing the previous file.
static qbool MenuQC_CredSave(int slot, json_t *record)
{
	char path[MAX_OSPATH], tmp[MAX_OSPATH];
	json_t *records;
	FILE *file;
	qbool ok;

	if (!saved_credentials || !MenuQC_CredPath(path, sizeof(path), true) ||
		!FS_FormatOSPath(tmp, sizeof(tmp), "%s.tmp", path) || !(file = Sys_FOpenExclusive(tmp))) {
		return false;
	}
	records = MenuQC_CredRead(path);
	ok = records && json_equal(records, saved_credentials);
#ifndef _WIN32
	ok = ok && !fchmod(fileno(file), 0600);
#endif
	while (ok && json_array_size(records) <= (size_t)slot) {
		ok = !json_array_append(records, json_null());
	}
	ok = ok && !json_array_set(records, slot, record ? record : json_null());
	while (ok && json_array_size(records) && json_is_null(json_array_get(records, json_array_size(records) - 1))) {
		json_array_remove(records, json_array_size(records) - 1);
	}
	ok = ok && !json_dumpf(records, file, JSON_COMPACT);
	ok = !fclose(file) && ok;
	if (ok && json_array_size(records)) {
#ifdef _WIN32
		ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
#else
		ok = !rename(tmp, path);
#endif
	}
	else if (ok) {
		ok = !remove(path);
		if (ok) {
			remove(tmp);
		}
	}
	if (!ok) {
		remove(tmp);
		json_decref(records);
		return false;
	}
	json_decref(saved_credentials);
	saved_credentials = records;
	return true;
}

// RFC 6750 bearer token syntax. In particular no whitespace or header delimiters.
static qbool MenuQC_Bearer(const char *token)
{
	size_t n = strspn(token, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~+/");

	return n && !token[n + strspn(token + n, "=")];
}

static qbool MenuQC_CredDecode(menuqc_credential_t *cred, json_t *record)
{
	const char *name, *origin, *context, *token;

	if (!record || json_unpack(record, "{s:s,s:s,s:s,s:s}", "name", &name, "domain", &origin, "context", &context, "bearer", &token) ||
		!CL_HTTP_ValidOrigin(origin) || !MenuQC_Bearer(token)) {
		return false;
	}
	cred->record = record;
	cred->name = name;
	cred->origin = origin;
	cred->context = context;
	cred->token = token;
	return true;
}

static void MenuQC_CredLoad(void)
{
	char path[MAX_OSPATH];
	json_t *record;
	size_t i;

	if (credentials_loaded) {
		return;
	}
	credentials_loaded = true;
	if (!MenuQC_CredPath(path, sizeof(path), false) || !(saved_credentials = MenuQC_CredRead(path))) {
		return;
	}
	json_array_foreach(saved_credentials, i, record)
	{
		if (json_is_null(record)) {
			continue;
		}
		if (!MenuQC_CredDecode(&credentials[i], record)) {
			MenuQC_AuthShutdown();
			credentials_loaded = true;
			return;
		}
		json_incref(record);
		num_credentials = i + 1;
	}
}

/*
 int(string name, string domain, string context, int flags, string token) uri_auth_new = #0
 Returns a slot starting at 0, or -1 on failure. Flag 1 keeps the slot across
 client restarts. Certificate generation is not supported.
*/
static void MenuQC_Uri_Auth_New(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_credential_t cred = { 0 };
	char origin[MENUQC_CRED_BYTES];
	const char *name, *domain, *context, *token;
	int flags, slot;
	size_t n;
	json_t *record;

	if (!vm) {
		return;
	}
	*(int *)&vm->globals[OFS_RETURN] = -1;
	if (vm->argc != 5) {
		return;
	}
	name = CSQCVM_Str(OFS_PARM0);
	domain = CSQCVM_Str(OFS_PARM1);
	context = CSQCVM_Str(OFS_PARM2);
	flags = *(int *)&vm->globals[OFS_PARM3];
	token = CSQCVM_Str(OFS_PARM4);
	if (!name || !domain || !context || !token || (flags & ~URI_CRED_PERSIST) ||
		strlen(name) + strlen(domain) + strlen(context) + strlen(token) > MENUQC_CRED_BYTES ||
		strlcpy(origin, domain, sizeof(origin)) >= sizeof(origin)) {
		return;
	}
	n = strlen(origin);
	while (n && origin[n - 1] == '/') {
		origin[--n] = 0;
	}
	MenuQC_CredLoad();
	for (slot = 0; slot < MENUQC_CREDENTIALS && credentials[slot].record; slot++) {
	}
	if (slot == MENUQC_CREDENTIALS) {
		return;
	}
	record = json_pack("{s:s,s:s,s:s,s:s}", "name", name, "domain", origin, "context", context, "bearer", token);
	if (!MenuQC_CredDecode(&cred, record)) {
		json_decref(record);
		return;
	}
	if ((flags & URI_CRED_PERSIST) && !MenuQC_CredSave(slot, record)) {
		Con_Printf("MenuQC: could not save HTTP credential\n");
		json_decref(record);
		return;
	}
	credentials[slot] = cred;
	if (slot >= num_credentials) {
		num_credentials = slot + 1;
	}
	*(int *)&vm->globals[OFS_RETURN] = slot;
}

/*
 int(int slot, __out string name, __out string domain, __out string context) uri_auth_get = #0
 Returns slot, -1 for an empty slot or -2 past the end.
*/
static void MenuQC_Uri_Auth_Get(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_credential_t *cred;
	int slot;

	if (!vm) {
		return;
	}
	slot = *(int *)&vm->globals[OFS_PARM0];
	*(int *)&vm->globals[OFS_RETURN] = -2;
	*(int *)&vm->globals[OFS_PARM1] = 0;
	*(int *)&vm->globals[OFS_PARM2] = 0;
	*(int *)&vm->globals[OFS_PARM3] = 0;
	MenuQC_CredLoad();
	if (vm->argc < 1 || slot < 0 || slot >= num_credentials) {
		return;
	}
	cred = &credentials[slot];
	if (!cred->record) {
		*(int *)&vm->globals[OFS_RETURN] = -1;
		return;
	}
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM1], (char *)cred->name);
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM2], (char *)cred->origin);
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_PARM3], (char *)cred->context);
	*(int *)&vm->globals[OFS_RETURN] = slot;
}

qbool MenuQC_Authenticate(cl_http_request_t *request, float keyid)
{
	int slot;

	if (keyid == -1) {
		return true;
	}
	MenuQC_CredLoad();
	if (!(keyid >= 0 && keyid < num_credentials)) {
		return false;
	}
	slot = (int)keyid;
	if (slot != keyid || !credentials[slot].record) {
		return false;
	}
	request->auth_origin = credentials[slot].origin;
	request->bearer = credentials[slot].token;
	return true;
}

static void MenuQC_CredList_f(void)
{
	int i;

	if (cbuf_current != &cbuf_main) {
		return;
	}
	MenuQC_CredLoad();
	for (i = 0; i < num_credentials; i++) {
		if (credentials[i].record) {
			Con_Printf("%d  %s\n", i, credentials[i].origin);
		}
	}
}

static void MenuQC_CredDelete_f(void)
{
	const char *arg;
	int slot;
	menuqc_credential_t *cred;

	if (cbuf_current != &cbuf_main) {
		return;
	}
	arg = Cmd_Argv(1);
	if (Cmd_Argc() != 2 || !*arg || strlen(arg) > 2 || arg[strspn(arg, "0123456789")]) {
		Con_Printf("Usage: cl_cred_delete <slot>\n");
		return;
	}
	MenuQC_CredLoad();
	slot = atoi(arg);
	if (slot >= num_credentials || !credentials[slot].record) {
		Con_Printf("No HTTP credential in that slot\n");
		return;
	}
	cred = &credentials[slot];
	if (json_is_object(json_array_get(saved_credentials, slot)) && !MenuQC_CredSave(slot, NULL)) {
		Con_Printf("Could not remove HTTP credential\n");
		return;
	}
	json_decref(cred->record);
	memset(cred, 0, sizeof(*cred));
}

void MenuQC_AuthInit(void)
{
	Cmd_AddCommand("cl_cred_list", MenuQC_CredList_f);
	Cmd_AddCommand("cl_cred_delete", MenuQC_CredDelete_f);
}

void MenuQC_AuthShutdown(void)
{
	int i;

	for (i = 0; i < num_credentials; i++) {
		json_decref(credentials[i].record);
	}
	memset(credentials, 0, sizeof(credentials));
	num_credentials = 0;
	json_decref(saved_credentials);
	saved_credentials = NULL;
	credentials_loaded = false;
}

void MenuQC_RegisterAuthBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_URI_AUTH_NEW, (builtin_t)MenuQC_Uri_Auth_New);
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_URI_AUTH_GET, (builtin_t)MenuQC_Uri_Auth_Get);
}
