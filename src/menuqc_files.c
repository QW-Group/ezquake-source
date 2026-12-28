/*
menuqc_files.c -- file and file search builtins of menu.dat

Reads and searches go through the game's search path, data/ first, map packages
left out. Writes are kept in memory and land below data/ in the game directory
when the module closes the file or is unloaded, unless data/ or a directory in
it is in the search path. None of this is offered to csprogs.dat.
*/

#include <time.h>
#ifndef _WIN32
#include <dirent.h>
#include <sys/stat.h>
#endif

#include "quakedef.h"
#include "vfs.h"
#include "hash.h"
#include "pr1vm.h"
#include "csqc_vm.h"
#include "menuqc.h"

#define MENUQC_FILES 256
#define MENUQC_FILE_FIRST 1000

// Longest name, data/ prefix included, and longest search pattern piece, plus one.
#define MENUQC_PATH_MAX 128

// fgets returns at most this many bytes, the rest of a longer line comes next.
#define MENUQC_LINE_MAX 4095
#define MENUQC_READ_CHUNK 4096

// Our limit on what all open files hold in memory: writes and whole-file reads.
#define MENUQC_FILE_MEMORY (64 << 20)

#define MENUQC_FILE_READ 0
#define MENUQC_FILE_APPEND 1
#define MENUQC_FILE_WRITE 2
#define MENUQC_FILE_INVALID 3
#define MENUQC_FILE_READNL 4
#define MENUQC_FILE_MMAP_READ 5
#define MENUQC_FILE_MMAP_RW 6
#define MENUQC_FILE_READ_DELAY 7

// Our limits on the memory of all open searches and the names one search looks at.
#define MENUQC_SEARCH_MEMORY (32 << 20)
#define MENUQC_SEARCH_VISITS (1 << 20)

#define MENUQC_SEARCH_FULLPACKAGE 2
#define MENUQC_SEARCH_ALLOWDUPES 4
#define MENUQC_SEARCH_FORCESEARCH 8
#define MENUQC_SEARCH_MULTISEARCH 16
#define MENUQC_SEARCH_NAMESORT 32

typedef struct {
	qbool used;
	int mode; // READ, READNL, WRITE (append too) or INVALID
	vfsfile_t *vf; // READ until the end of the file
	char *buf; // READ: the current chunk; READNL and WRITE: the whole file
	size_t len, ofs;
	size_t cap; // counted against MENUQC_FILE_MEMORY
	qbool overflow; // WRITE: over the memory limit, later writes are dropped
	char name[MENUQC_PATH_MAX];
	char path[MAX_OSPATH]; // WRITE: where the file goes
	size_t datadir; // WRITE: offset of data/ in path
} menuqc_file_t;

typedef struct {
	char *name;
	double size;
	time_t mtime;
} menuqc_found_t;

typedef struct {
	qbool used;
	int count;
	size_t bytes;
	menuqc_found_t *found;
} menuqc_search_t;

typedef struct {
	menuqc_search_t *s;
	hashtable_t *seen; // NULL when duplicates are allowed
	int cap;
	int visits; // left to look at
	qbool stop;
	const char *root; // directory search path
	const char *piece; // pattern for an archive
} menuqc_searchctx_t;

typedef struct {
	const char *name;
	qbool dir;
	double size;
	time_t mtime;
} menuqc_dirent_t;

typedef struct {
	menuqc_searchctx_t *ctx;
	const char *rel; // listed directory below the root, "" for the root
	const char *rest; // pattern below the listed entries, NULL for the last part
} menuqc_level_t;

static menuqc_file_t menuqc_files[MENUQC_FILES];
static size_t menuqc_file_memory;
static qbool menuqc_data_searched_told;
static menuqc_search_t *menuqc_searches;
static int menuqc_numsearches; // slots allocated
static size_t menuqc_search_memory;

static int MenuQC_Lower(int c)
{
	return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

// Ignores ASCII case; * and ? never match a slash.
static qbool MenuQC_WildMatch(const char *wild, const char *s)
{
	const char *star = NULL, *resume = NULL;

	while (*s) {
		if (*wild == '*') {
			while (*wild == '*') {
				wild++;
			}
			star = wild;
			resume = s;
		}
		else if (*wild == '?' ? *s != '/' && *s != '\\' : MenuQC_Lower((byte)*wild) == MenuQC_Lower((byte)*s)) {
			wild++;
			s++;
		}
		else if (star && *resume != '/' && *resume != '\\') {
			wild = star;
			s = ++resume;
		}
		else {
			return false;
		}
	}
	while (*wild == '*') {
		wild++;
	}
	return !*wild;
}

// Device names Windows reserves in every directory, with or without an extension.
static qbool MenuQC_ReservedName(const char *seg)
{
	static const char *const devices[] = { "conin$", "conout$", "con", "prn", "aux", "nul", NULL };
	const byte *end = NULL;
	int i;

	for (i = 0; devices[i] && !end; i++) {
		if (!strncasecmp(seg, devices[i], strlen(devices[i]))) {
			end = (const byte *)seg + strlen(devices[i]);
		}
	}
	if (!end && (!strncasecmp(seg, "com", 3) || !strncasecmp(seg, "lpt", 3))) {
		end = (const byte *)seg + 3;
		if (end[0] >= '0' && end[0] <= '9') {
			end++;
		}
		// Superscript one to three, in UTF-8 and in the Windows code page.
		else if (end[0] == 0xc2 && (end[1] == 0xb2 || end[1] == 0xb3 || end[1] == 0xb9)) {
			end += 2;
		}
		else if (end[0] == 0xb2 || end[0] == 0xb3 || end[0] == 0xb9) {
			end++;
		}
		else {
			return false;
		}
	}
	return end && (!*end || *end == '/' || *end == '.' || *end == ' ');
}

/*
 Appends in[0..len) to the o bytes already in out and checks the whole path: no
 absolute path, no hidden, parent or reserved names, no name Windows would trim
 or a file system cannot hold. Empty directory names are dropped.
*/
static qbool MenuQC_CleanPath(char *out, size_t o, const char *in, size_t len, qbool pattern)
{
	const char *bad = pattern ? "\"<>|:" : "\"<>|:\\*?";
	char *seg, *end;
	size_t i;
	int c;

	if (!len || in[0] == '/' || in[0] == '\\') {
		return false;
	}
	for (i = 0; i < len; i++) {
		c = (byte)in[i];
		if (c == '\\' && pattern) {
			c = '/';
		}
		if (c < ' ' || c == 127 || strchr(bad, c)) {
			return false;
		}
		if (c == '/' && o && out[o - 1] == '/') {
			continue;
		}
		if (o + 1 >= MENUQC_PATH_MAX) {
			return false;
		}
		out[o++] = (char)c;
	}
	out[o] = 0;
	if (out[o - 1] == '/') {
		return false;
	}
	for (seg = out; *seg; seg = *end ? end + 1 : end) {
		if (!(end = strchr(seg, '/'))) {
			end = seg + strlen(seg);
		}
		while (*seg == ' ') {
			seg++;
		}
		if (seg >= end || *seg == '.' || end[-1] == '.' || end[-1] == ' ' || MenuQC_ReservedName(seg)) {
			return false;
		}
	}
	return true;
}

// Configs may hold passwords wherever the search path finds them: data/ only.
static qbool MenuQC_Sandboxed(const char *name)
{
	size_t len = strlen(name);

	return len >= 4 && !strcasecmp(name + len - 4, ".cfg");
}

/*
 rel gets the name below data/, fallback the name to read when that file is
 missing, or NULL.
*/
static qbool MenuQC_FileName(const char *name, char *rel, const char **fallback)
{
	size_t o = 0;

	if (strncmp(name, "data/", 5)) {
		memcpy(rel, "data/", 5);
		o = 5;
	}
	if (strstr(name, "..") || !MenuQC_CleanPath(rel, o, name, strlen(name), false)) {
		return false;
	}
	*fallback = o && !MenuQC_Sandboxed(rel + 5) ? rel + 5 : NULL;
	return true;
}

static qbool MenuQC_IsSeparator(int c)
{
	return c == '/' || c == '\\';
}

// True when dir is base[0..len) or lies below it, ignoring case and repeated separators.
static qbool MenuQC_PathWithin(const char *dir, const char *base, size_t len)
{
	const char *end = base + len;

	while (base < end) {
		if (MenuQC_IsSeparator(*base)) {
			if (!MenuQC_IsSeparator(*dir)) {
				return false;
			}
			while (base < end && MenuQC_IsSeparator(*base)) {
				base++;
			}
			while (MenuQC_IsSeparator(*dir)) {
				dir++;
			}
		}
		else if (MenuQC_Lower((byte)*base++) != MenuQC_Lower((byte)*dir++)) {
			return false;
		}
	}
	return !*dir || MenuQC_IsSeparator(*dir);
}

// The client loads files from its search path, so none of it may lie at or below data/.
static qbool MenuQC_DataSearched(const char *path, size_t datadir)
{
	searchpath_t *search;
	size_t len = datadir + 4; // path[0..len) is data/

	for (search = fs_searchpaths; search; search = search->next) {
		if (search->funcs == &osfilefuncs && MenuQC_PathWithin(search->handle, path, len)) {
			if (!menuqc_data_searched_told) {
				Con_Printf("MenuQC: %s is in the search path, writes are refused\n", (const char *)search->handle);
				menuqc_data_searched_told = true;
			}
			return true;
		}
	}
	return false;
}

static qbool MenuQC_IsLink(const char *path)
{
#ifdef _WIN32
	WIN32_FIND_DATAA fd;
	HANDLE h;
	DWORD attr = GetFileAttributesA(path);

	if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
		return false;
	}
	// Cloud sync marks files and folders with reparse points of its own: only a tag that
	// names another place leads elsewhere.
	if ((h = FindFirstFileA(path, &fd)) == INVALID_HANDLE_VALUE) {
		return true;
	}
	FindClose(h);
	return IsReparseTagNameSurrogate(fd.dwReserved0) != 0;
#else
	struct stat st;

	return !lstat(path, &st) && S_ISLNK(st.st_mode);
#endif
}

// A write may not go through a link out of data/.
static qbool MenuQC_WriteAllowed(char *path, size_t datadir)
{
	char *s, save;
	qbool link;

	for (s = path + datadir;; s++) {
		if (*s && *s != '/') {
			continue;
		}
		save = *s;
		*s = 0;
		link = MenuQC_IsLink(path);
		*s = save;
		if (link) {
			return false;
		}
		if (!save) {
			return true;
		}
	}
}

static void MenuQC_FileWrite(menuqc_file_t *f)
{
	FILE *out;
	qbool ok;

	if (MenuQC_DataSearched(f->path, f->datadir) || !MenuQC_WriteAllowed(f->path, f->datadir)) {
		Con_Printf("MenuQC: %s not written, access denied\n", f->name);
		return;
	}
	FS_CreatePath(f->path);
	if (!(out = fopen(f->path, "wb"))) {
		Con_Printf("MenuQC: could not write %s\n", f->path);
		return;
	}
	ok = !f->len || fwrite(f->buf, 1, f->len, out) == f->len;
	if (fclose(out) || !ok) {
		Con_Printf("MenuQC: could not write all of %s\n", f->path);
	}
	filesystemchanged = true;
}

static void MenuQC_FileClose(menuqc_file_t *f)
{
	if (f->mode == MENUQC_FILE_WRITE) {
		MenuQC_FileWrite(f);
	}
	if (f->vf) {
		VFS_CLOSE(f->vf);
	}
	Q_free(f->buf);
	menuqc_file_memory -= f->cap;
	memset(f, 0, sizeof(*f));
}

// Reads all of vf, which it closes, within the memory limit.
static qbool MenuQC_FileLoad(menuqc_file_t *f, vfsfile_t *vf)
{
	int64_t size = VFS_GETLEN(vf);
	vfserrno_t err;
	int got = 0;

	if (size < 0 || (uint64_t)size >= MENUQC_FILE_MEMORY - menuqc_file_memory) {
		VFS_CLOSE(vf);
		MenuQC_LimitMessage("MenuQC: open files are limited to %d MB together, %s not opened\n", MENUQC_FILE_MEMORY >> 20, f->name);
		return false;
	}
	f->cap = (size_t)size + 1;
	f->buf = Q_malloc(f->cap);
	menuqc_file_memory += f->cap;
	if (size) {
		got = VFS_READ(vf, f->buf, (int)size, &err);
	}
	f->len = got > 0 ? (size_t)got : 0;
	f->buf[f->len] = 0;
	VFS_CLOSE(vf);
	return true;
}

// A map package comes from the server, so nothing is read from it.
static vfsfile_t *MenuQC_FileOpenRead(menuqc_file_t *f, const char *fallback)
{
	vfsfile_t *vf = FS_OpenInstalledGameFile(f->name, NULL, NULL);

	if (!vf && fallback) {
		memmove(f->name, fallback, strlen(fallback) + 1);
		vf = FS_OpenInstalledGameFile(f->name, NULL, NULL);
	}
	return vf;
}

static menuqc_file_t *MenuQC_FileHandle(float h, const char *func)
{
	menuqc_file_t *f;

	if (!(h >= MENUQC_FILE_FIRST && h < MENUQC_FILE_FIRST + MENUQC_FILES)) {
		Con_DPrintf("MenuQC: %s: file out of range (%g)\n", func, h);
		return NULL;
	}
	f = &menuqc_files[(int)h - MENUQC_FILE_FIRST];
	if (!f->used) {
		Con_DPrintf("MenuQC: %s: file is not open\n", func);
		return NULL;
	}
	return f;
}

/* float(string filename, float mode, optional float mmapminsize) fopen = #48 */
static void MenuQC_Fopen(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const char *name, *fallback;
	menuqc_file_t *f;
	vfsfile_t *vf;
	float fmode;
	int i, mode;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = -1;
	if (!(name = CSQCVM_Str(OFS_PARM0))) {
		name = "";
	}
	fmode = vm->argc > 1 ? vm->globals[OFS_PARM1] : -1;
	mode = fmode > -1 && fmode < MENUQC_FILE_READ_DELAY + 1 ? (int)fmode : -1;

	for (i = 0; i < MENUQC_FILES && menuqc_files[i].used; i++) {
		;
	}
	if (i == MENUQC_FILES) {
		MenuQC_LimitMessage("MenuQC: %d files open already, %s not opened\n", MENUQC_FILES, name);
		return;
	}
	f = &menuqc_files[i];
	if (!MenuQC_FileName(name, f->name, &fallback)) {
		Con_DPrintf("MenuQC: fopen(\"%s\"): access denied\n", name);
		return;
	}

	switch (mode) {
		case MENUQC_FILE_READ:
		case MENUQC_FILE_READ_DELAY:
			if (!(f->vf = MenuQC_FileOpenRead(f, fallback))) {
				return;
			}
			f->mode = MENUQC_FILE_READ;
			break;
		case MENUQC_FILE_READNL:
			if (!(vf = MenuQC_FileOpenRead(f, fallback)) || !MenuQC_FileLoad(f, vf)) {
				return;
			}
			f->mode = MENUQC_FILE_READNL;
			break;
		case MENUQC_FILE_APPEND:
		case MENUQC_FILE_WRITE:
			f->datadir = strlen(com_gamedir) + 1;
			if (!FS_FormatOSPath(f->path, sizeof(f->path), "%s/%s", com_gamedir, f->name) || MenuQC_DataSearched(f->path, f->datadir) ||
				!MenuQC_WriteAllowed(f->path, f->datadir)) {
				Con_DPrintf("MenuQC: fopen(\"%s\"): access denied\n", name);
				return;
			}
			// Appending keeps what the search path has, the file is written to data/ either way.
			if (mode == MENUQC_FILE_APPEND && (vf = MenuQC_FileOpenRead(f, NULL)) && !MenuQC_FileLoad(f, vf)) {
				return;
			}
			f->mode = MENUQC_FILE_WRITE;
			break;
		case MENUQC_FILE_INVALID:
			f->mode = MENUQC_FILE_INVALID;
			break;
		case MENUQC_FILE_MMAP_READ:
		case MENUQC_FILE_MMAP_RW:
			MenuQC_LimitMessage("MenuQC: fopen modes 5 and 6, a file mapped into memory, are not supported\n");
			return;
		default:
			return;
	}
	f->used = true;
	vm->globals[OFS_RETURN] = MENUQC_FILE_FIRST + i;
}

/* void(float fhandle) fclose = #49 */
static void MenuQC_Fclose(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_file_t *f;

	if (vm && (f = MenuQC_FileHandle(vm->globals[OFS_PARM0], "fclose"))) {
		MenuQC_FileClose(f);
	}
}

static qbool MenuQC_FileByte(menuqc_file_t *f, int *c)
{
	vfserrno_t err;
	int got;

	if (f->ofs == f->len) {
		if (!f->vf) {
			return false;
		}
		if (!f->buf) {
			f->buf = Q_malloc(MENUQC_READ_CHUNK);
		}
		if ((got = VFS_READ(f->vf, f->buf, MENUQC_READ_CHUNK, &err)) <= 0) {
			VFS_CLOSE(f->vf);
			f->vf = NULL;
			return false;
		}
		f->len = (size_t)got;
		f->ofs = 0;
	}
	*c = (byte)f->buf[f->ofs++];
	return true;
}

/*
 string(float fhandle) fgets = #50
 A line without its \r and \n, a NUL byte as C0 80; null at the end of the file,
 an empty line is a non-null "".
*/
static void MenuQC_Fgets(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char line[MENUQC_LINE_MAX + 1];
	menuqc_file_t *f;
	size_t o = 0;
	int c;

	if (!vm) {
		return;
	}
	CSQCVM_SetRetStr(NULL);
	if (!(f = MenuQC_FileHandle(vm->globals[OFS_PARM0], "fgets"))) {
		return;
	}
	if (f->mode == MENUQC_FILE_READNL) {
		if (f->len) {
			PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], f->buf);
		}
		return;
	}
	if (f->mode != MENUQC_FILE_READ || !MenuQC_FileByte(f, &c)) {
		return;
	}
	do {
		if (c == '\n') {
			break;
		}
		if (c == '\r') {
			continue;
		}
		// The byte that does not fit starts the next call.
		if (o + (c ? 1 : 2) > MENUQC_LINE_MAX) {
			f->ofs--;
			break;
		}
		if (c) {
			line[o++] = (char)c;
		}
		else {
			line[o++] = (char)0xc0;
			line[o++] = (char)0x80;
		}
	} while (MenuQC_FileByte(f, &c));
	line[o] = 0;
	PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], line);
}

// Appends to a file open for writing; false when it is or goes over the memory limit.
static qbool MenuQC_FileAppend(menuqc_file_t *f, const char *s, size_t len)
{
	size_t need, cap, room;

	if (f->overflow) {
		return false;
	}
	if (!len) {
		return true;
	}
	need = f->len + len;
	if (need > f->cap) {
		// Near the limit the buffer takes all that is left, so it is not resized per call.
		room = MENUQC_FILE_MEMORY - menuqc_file_memory;
		cap = need * 2 + 1024;
		if (cap - f->cap > room) {
			cap = f->cap + room;
		}
		if (cap < need) {
			Con_Printf("MenuQC: %s: over the memory limit of open files, later writes are dropped\n", f->name);
			f->overflow = true;
			return false;
		}
		f->buf = Q_realloc(f->buf, cap);
		menuqc_file_memory += cap - f->cap;
		f->cap = cap;
	}
	memcpy(f->buf + f->len, s, len);
	f->len = need;
	return true;
}

/* void(float fhandle, string s, optional string s2, ...) fputs = #51 */
static void MenuQC_Fputs(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_file_t *f;
	const char *s;
	int i;

	if (!vm || !(f = MenuQC_FileHandle(vm->globals[OFS_PARM0], "fputs")) || f->mode != MENUQC_FILE_WRITE) {
		return;
	}
	for (i = 1; i < vm->argc; i++) {
		if ((s = CSQCVM_Str(OFS_PARM0 + i * 3)) && !MenuQC_FileAppend(f, s, strlen(s))) {
			break;
		}
	}
}

/*
 int(float fhandle, string data, int size, optional int offset) fwrite = #0:fwrite
 Writes size bytes of data from offset on, NULs included, and returns the count.
 They must lie inside a temp string's padded size or inside the string area.
*/
static void MenuQC_Fwrite(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_file_t *f;
	const char *data;
	size_t count = 0;
	int word, size, offset;
	qbool valid;

	if (!vm) {
		return;
	}
	*(int *)&vm->globals[OFS_RETURN] = 0;
	word = *(int *)&vm->globals[OFS_PARM1];
	size = *(int *)&vm->globals[OFS_PARM2];
	offset = vm->argc > 3 ? *(int *)&vm->globals[OFS_PARM3] : 0;
	data = CSQC_Client_GetStringBytes(vm, word, &count);
	valid = data && size >= 0 && offset >= 0 && (size_t)size <= count && (size_t)offset < count - (size_t)size;
	// The null string allows an empty or one-byte write at its start.
	if (!word && !offset && (size == 0 || size == 1)) {
		data = "";
		valid = true;
	}
	if (!valid) {
		PR_RunError("fwrite: invalid string, size %d or offset %d", size, offset);
		return;
	}
	if (!(f = MenuQC_FileHandle(vm->globals[OFS_PARM0], "fwrite")) || f->mode != MENUQC_FILE_WRITE) {
		return;
	}
	if (MenuQC_FileAppend(f, data + offset, (size_t)size)) {
		*(int *)&vm->globals[OFS_RETURN] = size;
	}
}

static void MenuQC_SearchFree(menuqc_search_t *s)
{
	int i;

	for (i = 0; i < s->count; i++) {
		Q_free(s->found[i].name);
	}
	Q_free(s->found);
	menuqc_search_memory -= s->bytes;
	memset(s, 0, sizeof(*s));
}

static qbool MenuQC_SearchAdd(menuqc_searchctx_t *ctx, const char *name, double size, time_t mtime)
{
	menuqc_search_t *s = ctx->s;
	menuqc_found_t *found;
	size_t bytes = sizeof(*found) + strlen(name) + 1;

	if (ctx->seen && Hash_GetInsensitive(ctx->seen, name)) {
		return true;
	}
	if (bytes > MENUQC_SEARCH_MEMORY - menuqc_search_memory) {
		MenuQC_LimitMessage("MenuQC: open searches are limited to %d MB together, a search ends early\n", MENUQC_SEARCH_MEMORY >> 20);
		ctx->stop = true;
		return false;
	}
	if (s->count == ctx->cap) {
		ctx->cap = ctx->cap ? ctx->cap * 2 : 64;
		s->found = Q_realloc(s->found, (size_t)ctx->cap * sizeof(*s->found));
	}
	found = &s->found[s->count++];
	found->name = Q_strdup(name);
	found->size = size;
#ifdef _WIN32
	// Preserve the unavailable timestamp for dates the CRT cannot format.
	found->mtime = mtime > 0 ? mtime : 0;
#else
	found->mtime = mtime;
#endif
	s->bytes += bytes;
	menuqc_search_memory += bytes;
	if (ctx->seen) {
		Hash_AddInsensitive(ctx->seen, name, found->name, NULL);
	}
	return true;
}

// Counts a name the search looks at; false when it has looked at too many.
static qbool MenuQC_SearchVisit(menuqc_searchctx_t *ctx)
{
	if (--ctx->visits < 0) {
		MenuQC_LimitMessage("MenuQC: a search looks at %d names at most and ends early\n", MENUQC_SEARCH_VISITS);
		ctx->stop = true;
	}
	return !ctx->stop;
}

// Calls func for the entries of dir that match, names starting with a dot left out.
static void MenuQC_ListDir(const char *dir, const char *match, menuqc_searchctx_t *ctx, qbool (*func)(const menuqc_dirent_t *ent, void *parm), void *parm)
{
	menuqc_dirent_t ent;
#ifdef _WIN32
	char spec[MAX_OSPATH];
	WIN32_FIND_DATAA fd;
	HANDLE h;
	double t;

	if (!FS_FormatOSPath(spec, sizeof(spec), "%s/*", dir) || (h = FindFirstFileA(spec, &fd)) == INVALID_HANDLE_VALUE) {
		return;
	}
	do {
		if (!MenuQC_SearchVisit(ctx)) {
			break;
		}
		if (fd.cFileName[0] == '.' || !MenuQC_WildMatch(match, fd.cFileName)) {
			continue;
		}
		ent.name = fd.cFileName;
		ent.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		ent.size = ent.dir ? 0 : fd.nFileSizeHigh * 4294967296.0 + fd.nFileSizeLow;
		// 100 ns steps since 1601.
		t = (fd.ftLastWriteTime.dwHighDateTime * 4294967296.0 + fd.ftLastWriteTime.dwLowDateTime) / 1e7 - 11644473600.0;
		ent.mtime = t > 0 ? (time_t)t : 0;
		if (!func(&ent, parm)) {
			break;
		}
	} while (FindNextFileA(h, &fd));
	FindClose(h);
#else
	char path[MAX_OSPATH];
	struct dirent *de;
	struct stat st;
	DIR *d;

	if (!(d = opendir(dir))) {
		return;
	}
	while ((de = readdir(d))) {
		if (!MenuQC_SearchVisit(ctx)) {
			break;
		}
		if (de->d_name[0] == '.' || !MenuQC_WildMatch(match, de->d_name) || !FS_FormatOSPath(path, sizeof(path), "%s/%s", dir, de->d_name) || stat(path, &st)) {
			continue;
		}
		ent.name = de->d_name;
		ent.dir = S_ISDIR(st.st_mode);
		ent.size = ent.dir ? 0 : (double)st.st_size;
		ent.mtime = st.st_mtime;
		if (!func(&ent, parm)) {
			break;
		}
	}
	closedir(d);
#endif
}

static void MenuQC_SearchDir(menuqc_searchctx_t *ctx, const char *rel, const char *pattern);

static qbool MenuQC_SearchDirEntry(const menuqc_dirent_t *ent, void *parm)
{
	menuqc_level_t *level = parm;
	char name[MAX_OSPATH];

	if (level->rest) {
		if (ent->dir && FS_FormatOSPath(name, sizeof(name), "%s%s%s", level->rel, *level->rel ? "/" : "", ent->name)) {
			MenuQC_SearchDir(level->ctx, name, level->rest);
		}
		return !level->ctx->stop;
	}
	return !FS_FormatOSPath(name, sizeof(name), "%s%s%s%s", level->rel, *level->rel ? "/" : "", ent->name, ent->dir ? "/" : "") || MenuQC_SearchAdd(level->ctx, name, ent->size, ent->mtime);
}

// Adds the matches of pattern below rel, a directory relative to the search path.
static void MenuQC_SearchDir(menuqc_searchctx_t *ctx, const char *rel, const char *pattern)
{
	const char *slash = strchr(pattern, '/');
	size_t len = slash ? (size_t)(slash - pattern) : strlen(pattern);
	char part[MENUQC_PATH_MAX], path[MAX_OSPATH];
	menuqc_level_t level;

	memcpy(part, pattern, len);
	part[len] = 0;
	if (slash && !strpbrk(part, "*?")) {
		if (FS_FormatOSPath(path, sizeof(path), "%s%s%s", rel, *rel ? "/" : "", part)) {
			MenuQC_SearchDir(ctx, path, slash + 1);
		}
		return;
	}
	if (!FS_FormatOSPath(path, sizeof(path), "%s%s%s", ctx->root, *rel ? "/" : "", rel)) {
		return;
	}
	level.ctx = ctx;
	level.rel = rel;
	level.rest = slash ? slash + 1 : NULL;
	MenuQC_ListDir(path, part, ctx, MenuQC_SearchDirEntry, &level);
}

static int MenuQC_SearchArchiveEntry(char *name, int64_t size, void *parm)
{
	menuqc_searchctx_t *ctx = parm;

	if (!MenuQC_SearchVisit(ctx)) {
		return false;
	}
	return !MenuQC_WildMatch(ctx->piece, name) || MenuQC_SearchAdd(ctx, name, size, 0);
}

static int MenuQC_SearchSort(const void *a, const void *b)
{
	return strcmp(((const menuqc_found_t *)a)->name, ((const menuqc_found_t *)b)->name);
}

// Cleans the first of the patterns at p, separated by colons, into piece, "" when it is no
// valid path. Returns the next one, NULL after the last.
static const char *MenuQC_SearchPiece(const char *p, char piece[MENUQC_PATH_MAX])
{
	const char *sep = strchr(p, ':');

	piece[0] = 0;
	if (!strncmp(p, "file:", 5)) {
		return strchr(p + 5, ':');
	}
	if (!MenuQC_CleanPath(piece, 0, p, sep ? (size_t)(sep - p) : strlen(p), true)) {
		piece[0] = 0;
	}
	return sep ? sep + 1 : NULL;
}

// Search paths are named by game directory and archive: "qw", "qw/pak0.pak". Without full,
// package is the archive's name alone, and archives inside archives have none.
static qbool MenuQC_IsPackage(const searchpath_t *search, const char *package, qbool full)
{
	const char *const roots[] = { com_basedir, com_homedir };
	const char *path = search->handle; // every kind of handle starts with the path
	const char *name;
	size_t i, len;

	for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
		len = strlen(roots[i]);
		if (strncmp(path, roots[i], len) || path[len] != '/') {
			continue;
		}
		name = path + len + 1;
		if (!full && (!(name = strchr(name, '/')) || strchr(++name, '/'))) {
			continue;
		}
		if (!strcmp(name, package)) {
			return true;
		}
	}
	return false;
}

/*
 searchhandle(string pattern, float flags, float quiet, optional string package) search_begin = #74
 Pieces that are no valid path find nothing. With a package only that one is searched.
*/
static void MenuQC_Search_Begin(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	char piece[MENUQC_PATH_MAX];
	static char all[] = "*";
	const char *pattern, *p, *package = NULL;
	menuqc_searchctx_t ctx;
	searchpath_t *search;
	unsigned int flags;
	qbool full, found = false;
	int i, slots;

	if (!vm) {
		return;
	}
	vm->globals[OFS_RETURN] = -1;
	if (!(pattern = CSQCVM_Str(OFS_PARM0))) {
		pattern = "";
	}
	flags = (unsigned int)Q_ftoi(vm->globals[OFS_PARM1]);
	if (!*pattern || (pattern[0] == '.' && pattern[1] == '.') || *pattern == '/' || *pattern == '\\' || (!(flags & MENUQC_SEARCH_MULTISEARCH) && strchr(pattern, ':'))) {
		Con_DPrintf("MenuQC: search_begin: bad search pattern \"%s\"\n", pattern);
		return;
	}
	for (i = 0; i < menuqc_numsearches && menuqc_searches[i].used; i++) {
		;
	}
	if (i == menuqc_numsearches) {
		slots = i ? i * 2 : 16;
		menuqc_searches = Q_realloc(menuqc_searches, (size_t)slots * sizeof(*menuqc_searches));
		memset(menuqc_searches + i, 0, (size_t)(slots - i) * sizeof(*menuqc_searches));
		menuqc_numsearches = slots;
	}

	memset(&ctx, 0, sizeof(ctx));
	ctx.s = &menuqc_searches[i];
	ctx.s->used = true;
	ctx.visits = MENUQC_SEARCH_VISITS;
	if (!(flags & MENUQC_SEARCH_ALLOWDUPES)) {
		ctx.seen = Hash_InitTable(1024);
	}
	if (vm->argc > 3 && !(package = CSQCVM_Str(OFS_PARM3))) {
		package = "";
	}
	full = (flags & MENUQC_SEARCH_FULLPACKAGE) != 0;
	for (search = fs_searchpaths; search && !ctx.stop; search = search->next) {
		if (FS_MapPackage_IsHandle(search->handle) || (package && !MenuQC_IsPackage(search, package, full))) {
			continue;
		}
		found = true;
		for (p = pattern; p && !ctx.stop;) {
			p = MenuQC_SearchPiece(p, piece);
			if (!piece[0]) {
				continue;
			}
			if (search->funcs == &osfilefuncs) {
				ctx.root = search->handle;
				MenuQC_SearchDir(&ctx, "", piece);
			}
			else {
				ctx.piece = piece;
				search->funcs->EnumerateFiles(search->handle, all, MenuQC_SearchArchiveEntry, &ctx);
			}
		}
	}
	if (package && !found && full && (flags & MENUQC_SEARCH_FORCESEARCH)) {
		MenuQC_LimitMessage("MenuQC: search_begin: %s is not in the search path, searching it anyway is not supported\n", package);
	}
	if (ctx.seen) {
		Hash_ShutdownTable(ctx.seen);
	}
	if (ctx.stop) {
		Con_DPrintf("MenuQC: search_begin(\"%s\"): stopped at %d files\n", pattern, ctx.s->count);
	}
	if ((flags & MENUQC_SEARCH_NAMESORT) && ctx.s->count > 1) {
		qsort(ctx.s->found, (size_t)ctx.s->count, sizeof(*ctx.s->found), MenuQC_SearchSort);
	}
	vm->globals[OFS_RETURN] = i;
}

static menuqc_search_t *MenuQC_SearchHandle(float h, const char *func)
{
	if (!(h >= 0 && h < menuqc_numsearches) || !menuqc_searches[(int)h].used) {
		Con_DPrintf("MenuQC: %s: invalid search handle %g\n", func, h);
		return NULL;
	}
	return &menuqc_searches[(int)h];
}

static menuqc_found_t *MenuQC_SearchFound(const char *func)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_search_t *s;
	float num;

	if (!vm || !(s = MenuQC_SearchHandle(vm->globals[OFS_PARM0], func))) {
		return NULL;
	}
	num = vm->globals[OFS_PARM1];
	return num >= 0 && num < s->count ? &s->found[(int)num] : NULL;
}

/* void(searchhandle handle) search_end = #75 */
static void MenuQC_Search_End(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_search_t *s;

	if (vm && (s = MenuQC_SearchHandle(vm->globals[OFS_PARM0], "search_end"))) {
		MenuQC_SearchFree(s);
	}
}

/* float(searchhandle handle) search_getsize = #76 */
static void MenuQC_Search_Getsize(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_search_t *s;

	if (!vm) {
		return;
	}
	s = MenuQC_SearchHandle(vm->globals[OFS_PARM0], "search_getsize");
	vm->globals[OFS_RETURN] = s ? s->count : 0;
}

/* string(searchhandle handle, float num) search_getfilename = #77 */
static void MenuQC_Search_Getfilename(void)
{
	menuqc_found_t *found = MenuQC_SearchFound("search_getfilename");

	CSQCVM_SetRetStr(found ? found->name : NULL);
}

/* float(searchhandle handle, float num) search_getfilesize = #0 */
static void MenuQC_Search_Getfilesize(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_found_t *found = MenuQC_SearchFound("search_getfilesize");

	if (vm) {
		vm->globals[OFS_RETURN] = found ? (float)found->size : 0;
	}
}

/*
 string(searchhandle handle, float num) search_getfilemtime = #0
 Local time as "YYYY-MM-DD hh:mm:ss"; null for a file in an archive.
*/
static void MenuQC_Search_Getfilemtime(void)
{
	menuqc_found_t *found = MenuQC_SearchFound("search_getfilemtime");
	char buf[64];
	struct tm *tm;

	if (!found || !found->mtime || !(tm = localtime(&found->mtime)) || !strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", tm)) {
		CSQCVM_SetRetStr(NULL);
		return;
	}
	CSQCVM_SetRetStr(buf);
}

void MenuQC_CloseFiles(void)
{
	int i;

	for (i = 0; i < MENUQC_FILES; i++) {
		if (!menuqc_files[i].used) {
			continue;
		}
		if (menuqc_files[i].mode == MENUQC_FILE_WRITE) {
			Con_Printf("MenuQC: %s was still open\n", menuqc_files[i].name);
		}
		else {
			Con_DPrintf("MenuQC: %s was still open\n", menuqc_files[i].name);
		}
		MenuQC_FileClose(&menuqc_files[i]);
	}
	for (i = 0; i < menuqc_numsearches; i++) {
		if (menuqc_searches[i].used) {
			Con_DPrintf("MenuQC: search %d was still open\n", i);
			MenuQC_SearchFree(&menuqc_searches[i]);
		}
	}
	Q_free(menuqc_searches);
	menuqc_numsearches = 0;
	menuqc_data_searched_told = false;
}

void MenuQC_RegisterFileBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, 48, (builtin_t)MenuQC_Fopen); // #48 float(string filename, float mode, optional float mmapminsize) fopen
	PR1VM_RegisterBuiltin(vm, 49, (builtin_t)MenuQC_Fclose); // #49 void(float fhandle) fclose
	PR1VM_RegisterBuiltin(vm, 50, (builtin_t)MenuQC_Fgets); // #50 string(float fhandle) fgets
	PR1VM_RegisterBuiltin(vm, 51, (builtin_t)MenuQC_Fputs); // #51 void(float fhandle, string s, optional string s2, ...) fputs
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_FWRITE, (builtin_t)MenuQC_Fwrite); // #0 int(float fhandle, string data, int size, optional int offset) fwrite
	PR1VM_RegisterBuiltin(vm, 74, (builtin_t)MenuQC_Search_Begin); // #74 searchhandle(string pattern, float flags, float quiet, optional string package) search_begin
	PR1VM_RegisterBuiltin(vm, 75, (builtin_t)MenuQC_Search_End); // #75 void(searchhandle handle) search_end
	PR1VM_RegisterBuiltin(vm, 76, (builtin_t)MenuQC_Search_Getsize); // #76 float(searchhandle handle) search_getsize
	PR1VM_RegisterBuiltin(vm, 77, (builtin_t)MenuQC_Search_Getfilename); // #77 string(searchhandle handle, float num) search_getfilename
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_SEARCH_GETFILESIZE, (builtin_t)MenuQC_Search_Getfilesize); // #0 float(searchhandle handle, float num) search_getfilesize
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_SEARCH_GETFILEMTIME, (builtin_t)MenuQC_Search_Getfilemtime); // #0 string(searchhandle handle, float num) search_getfilemtime
}
