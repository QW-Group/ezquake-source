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

	$Id: fs.c,v 1.60 2007-10-25 14:06:20 dkure Exp $
*/

/**
  File System related code
  - old Quake FS - declarations in common.h
  - Virtual Quake System - vfs.h
  - GZIP/ZIP support - fs.h
*/

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "quakedef.h"
#include "utils.h"
#include "fmod.h"
#include "r_texture.h"
#include "rulesets.h"
#include "sha1.h"
#include "menuqc.h"
#endif
#include "common.h"
#include "hash.h"
#include "fs.h"
#include "vfs.h"
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <errno.h>
#else
#include <unistd.h>
#include <strings.h>
#if defined(__APPLE__)
#include <libproc.h>
#elif defined(__FreeBSD__)
#include <sys/sysctl.h>
#endif
#endif

#ifdef EZQUAKE_CMDLINE_PARAMS_H
#define FS_BASEDIR_ARGUMENT cmdline_param_filesystem_basedir
#define FS_GAME_ARGUMENT cmdline_param_filesystem_game
#else
#define FS_BASEDIR_ARGUMENT "-basedir"
#define FS_GAME_ARGUMENT "-game"
#endif

static void FS_RebuildFSHash(void);
static qbool FS_HasSafePathComponents(const char *path);
static void FS_RefreshFSCache_f(void);
static void OnChange_fs_cache(cvar_t *var, char *value, qbool *cancel);
#ifdef SERVERONLY
static const char *FS_GetCleanPath(const char *pattern, char *outbuf, int outlen);
#endif
char *com_filesearchpath;

/*
=============================================================================
                        QUAKE FILESYSTEM
=============================================================================
*/

int		fs_filepos;

// WARNING: if u add some FS related global variable then made appropriate change to FS_ShutDown() too, if required.

char	com_gamedirfile[MAX_QPATH]; // qw tf ctf and etc. In other words single dir name without path
char	com_gamedir[MAX_OSPATH];    // c:/quake/qw
char	com_basedir[MAX_OSPATH];	// c:/quake
#ifdef SERVERONLY
static const char com_homedir[] = "";
static const char com_userdir[] = "";
#else
char	com_homedir[MAX_PATH];		// /home/ivan/.ezquake
char	userdirfile[MAX_OSPATH] = {0};
char	com_userdir[MAX_OSPATH] = {0};
int		userdir_type = -1;
#endif

searchpath_t	*fs_searchpaths = NULL;
searchpath_t	*fs_base_searchpaths = NULL;	// without gamedirs
static unsigned int fs_mounts;	// search paths added so far

static int FS_AddPak(char *pathto, char *pakname, searchpath_t *search, searchpathfuncs_t *funcs);
#ifdef EZQUAKE_CMDLINE_PARAMS_H
static qbool FS_RemovePak (const char *pakfile);
#endif

//============================================================================

#ifndef CLIENTONLY
#include "server.h"
#endif // CLIENTONLY

// To include pak3 support add this define
//#define WITH_PK3

// Only filesystemhash stores extended buckets. The hash table owns the
// allocation and frees it through the address of the first member.
typedef struct {
	bucket_t bucket;
	unsigned int flags;
} fs_bucket_t;

static hashtable_t *filesystemhash;
static hashtable_t *fs_case_variants;
qbool filesystemchanged = true;
static int fs_hash_dups;
static int fs_hash_files;

cvar_t fs_cache = {"fs_cache", "1", 0, OnChange_fs_cache};
#ifndef SERVERONLY
static cvar_t fs_savegame_home = { "fs_savegame_home", "1" };
#endif

static void FS_CreatePathRelative(const char *pname, int relativeto);
static int FS_LocateFile(const char *filename, FSLF_ReturnType_e returntype, flocation_t *loc, qbool use_cache, qbool regular_only, const fs_bucket_t *known_entry);
static vfsfile_t *FS_OpenVFSInternal(const char *filename, char *mode, relativeto_t relativeto,
                                   qbool use_cache, const char **search_path, fs_location_t *location);
static const char *FS_SearchPathName(const searchpath_t *path);
void FS_EnumerateFiles (char *match, int (*func)(char *, int, void *), void *parm);
void FS_ReloadPackFiles_f(void);
void FS_ListFiles_f(void);
void FS_FlushFSHash(void);

static void FS_AddDataFiles(char *pathto, searchpath_t *search, char *extension, searchpathfuncs_t *funcs);
static void FS_AddGameSearchPath(const char *dir, FS_Load_File_Types loadstuff);
static searchpath_t *FS_AddPathHandle(char *probablepath, searchpathfuncs_t *funcs, void *handle, qbool copyprotect, qbool istemporary, FS_Load_File_Types loadstuff);

void FS_Dir_f (void);
void FS_Locate_f (void);

#ifdef EZQUAKE_CMDLINE_PARAMS_H
// Debug command for comparing files.
static void FS_DiffFile_f(void);
#endif


//============================================================================

int FS_FileSeek(FILE *f, int64_t offset, int whence)
{
#ifdef _WIN32
	return _fseeki64(f, offset, whence) == 0 ? 0 : -1;
#else
	return fseeko(f, offset, whence) == 0 ? 0 : -1;
#endif
}

int64_t FS_FileTell(FILE *f)
{
#ifdef _WIN32
	return _ftelli64(f);
#else
	return ftello(f);
#endif
}

int64_t FS_FileLength(FILE *f)
{
	int64_t pos = FS_FileTell(f);
	int64_t end = -1;

	if (pos < 0) {
		return -1;
	}
	if (FS_FileSeek(f, 0, SEEK_END) == 0) {
		end = FS_FileTell(f);
	}
	return FS_FileSeek(f, pos, SEEK_SET) == 0 ? end : -1;
}

int64_t FS_FileOpenRead(const char *path, FILE **hndl)
{
	FILE *f = fopen(path, "rb");
	int64_t length;

	*hndl = NULL;
	if (!f) {
		return -1;
	}

	length = FS_FileLength(f);
	if (length < 0) {
		fclose(f);
		return -1;
	}

	*hndl = f;
	return length;
}

/*
============
FS_Path_f
============
*/
void FS_Path_f (void)
{
	searchpath_t	*search;

	Com_Printf ("Current search path:\n");
	for (search=fs_searchpaths ; search ; search=search->next)
	{
		if (search == fs_base_searchpaths)
			Com_Printf ("----------\n");

		search->funcs->PrintPath(search->handle);
	}
}


// VFS-FIXME: D-Kure This removes a sanity check
int FS_FCreateFile (char *filename, FILE **file, char *path, char *mode)
{
	char fullpath[MAX_OSPATH];

	if (path == NULL)
		path = com_gamedir;

	if (mode == NULL)
		mode = "wb";

	// try to create
	snprintf(fullpath, sizeof(fullpath), "%s/%s/%s", com_basedir, path, filename);
	FS_CreatePath(fullpath);
	*file = fopen(fullpath, mode);

	if (*file == NULL) {
		// no Sys_Error, quake can be run from read-only media like cd-rom
		return 0;
	}

	Sys_Printf ("FCreateFile: %s\n", filename);

	return 1;
}

static qbool FS_WriteFileRelative(const char *filename, const void *data, int len, int relativeto)
{
	vfsfile_t *f;

	FS_CreatePathRelative(filename, relativeto);
	f = FS_OpenVFS(filename, "wb", relativeto);
	if (f)
	{
		VFS_WRITE(f, data, len);
		VFS_CLOSE(f);
	} else {
		return false;
	}

	return true;
}


/*
============
FS_WriteFile

Write a loose file using the game directory paths.
============
*/
qbool FS_WriteFile(const char *filename, const void *data, int len)
{
	Sys_Printf ("FS_WriteFile: %s\n", filename);
	return FS_WriteFileRelative(filename, data, len, FS_GAME_OS);
}

//The filename used as is
qbool FS_WriteFile_2(const char *filename, const void *data, int len)
{
	Sys_Printf ("FS_WriteFile_2: %s\n", filename);
	return FS_WriteFileRelative(filename, data, len, FS_NONE_OS);
}

#if 0
FILE *FS_WriteFileOpen (char *filename)	//like fopen, but based around quake's paths.
{
	FILE	*f;
	char	name[MAX_OSPATH];

	snprintf (name, sizeof (name), "%s/%s", com_gamedir, filename);

	FS_CreatePath(name);

	f = fopen (name, "wb");

	return f;
}
#endif

/*
============
FS_CreatePath

Create the parent directories for a file path.
============
*/
void FS_CreatePath(char *path)
{
	char *s, save;

	if (!*path)
		return;

	for (s = path + 1; *s; s++) {
#ifdef _WIN32
		if (*s == '/' || *s == '\\') {
#else
		if (*s == '/') {
#endif
			save = *s;
			*s = 0;
			Sys_mkdir(path);
			*s = save;
		}
	}
}

int64_t FS_FOpenPathFile(const char *filename, FILE **file)
{
	int64_t length;

	fs_filepos = 0;
	length = FS_FileOpenRead(filename, file);
	if (developer.value) {
		Sys_Printf(length < 0 ? "FindFile: can't find %s\n" : "FindFile: %s\n", filename);
	}
	return length;
}

static void FS_NormalizeSlashes(char *path)
{
	for (; *path; ++path) {
		if (*path == '\\') {
			*path = '/';
		}
	}
}

// Copy only when a caller's path needs normalization.
static char *FS_CopyPathWithForwardSlashes(const char *path)
{
	char *copy;

	if (!strchr(path, '\\')) {
		return NULL;
	}

	copy = Q_strdup(path);
	FS_NormalizeSlashes(copy);
	return copy;
}

typedef enum {
	FS_LOAD_HUNK,
	FS_LOAD_TEMP,
	FS_LOAD_HEAP,
} fs_load_memory_t;

// Read and close an open file, appending a zero byte to the data.
static byte *FS_LoadFile(vfsfile_t *f, const char *path, fs_load_memory_t memory, int *file_length)
{
	vfserrno_t err;
	byte *buf;
	char base[32];
	int len;

	if (!f)
		return NULL;
	len = VFS_GETLEN(f);
	if(len == -1) {
		VFS_CLOSE(f);
		return NULL;
	}
	if (file_length)
		*file_length = len;

	// Extract the filename base name for hunk tag.
	COM_FileBase (path, base);

	if (memory == FS_LOAD_HUNK)
	{
		buf = (byte *) Hunk_AllocName (len + 1, base);
	}
	else if (memory == FS_LOAD_TEMP)
	{
		buf = (byte *) Hunk_TempAlloc (len + 1);
	}
	else if (memory == FS_LOAD_HEAP)
	{
		buf = Q_malloc_named(len + 1, path);
	}
	else
	{
		Sys_Error ("FS_LoadFile: bad usehunk\n");
		return NULL;
	}

	if (!buf) {
		Sys_Error ("FS_LoadFile: not enough space for %s\n", path);
		return NULL;
	}

	((byte *)buf)[len] = 0;

#ifndef SERVERONLY
	Draw_BeginDisc ();
#endif

	VFS_READ(f, buf, len, &err);
	VFS_CLOSE(f);

#ifndef SERVERONLY
	Draw_EndDisc ();
#endif

	return buf;
}

#ifndef SERVERONLY
vfsfile_t *FS_OpenAssetWithDefaultChecksums(const char *path)
{
	const default_asset_t *asset;
	searchpath_t *search;
	flocation_t loc;
	SHA1_CTX context;
	byte digest[DIGEST_SIZE];
	int expected[5], i;

	if (FS_UnsafeFilename(path) || FS_HasAmbiguousWindowsPath(path)) {
		return NULL;
	}
	asset = FMod_FindDefaultAsset(path);
	if (!asset) {
		return FS_OpenVFS(path, "rb", FS_GAME);
	}

	// fmod stores each SHA-1 as five little-endian words.
	for (i = 0; i < 5; ++i) {
		expected[i] = LittleLong(asset->sha1[i]);
	}

	// Try each copy of the stock asset in normal search order.
	for (search = fs_searchpaths; search; search = search->next) {
		vfsfile_t *file;
		byte *data;
		int count;

		if (!search->funcs->FindFile(search->handle, &loc, asset->path, NULL) || loc.len != asset->length) {
			continue;
		}

		loc.search = search;
		file = search->funcs->OpenVFS(search->handle, &loc, "rb");
		if (!file) {
			continue;
		}

		if (VFS_GETLEN(file) != asset->length) {
			VFS_CLOSE(file);
			continue;
		}

		data = Q_malloc(asset->length);
		count = VFS_READ(file, data, asset->length, NULL);
		VFS_CLOSE(file);

		if (count == asset->length) {
			SHA1Init(&context);
			SHA1Update(&context, data, count);
			SHA1Final(digest, &context);

			if (!memcmp(digest, expected, sizeof(digest))) {
				file = FSMMAP_OpenVFS(data, count);
				file->copyprotected = search->copyprotected;
				return file;
			}
		}

		Q_free(data);
	}

	return NULL;
}
#endif

static vfsfile_t *FS_OpenGameAsset(const char *path)
{
#ifndef SERVERONLY
	if (Rulesets_IsConservative()) {
		return FS_OpenAssetWithDefaultChecksums(path);
	}
#endif

	return FS_OpenVFS(path, "rb", FS_GAME);
}

byte *FS_LoadGameHeapFile(const char *path, int *len)
{
	return FS_LoadFile(FS_OpenGameAsset(path), path, FS_LOAD_HEAP, len);
}

// refused, when given, is set when the only copy found is in a map package.
vfsfile_t *FS_OpenInstalledGameFile(const char *path, const char **search_path, qbool *refused)
{
	const char *found = NULL;
	// Configs may be added outside the engine while the file cache is active.
	vfsfile_t *vf = FS_OpenVFSInternal(path, "rb", FS_GAME, false, &found, NULL);

	if (refused) {
		*refused = false;
	}

#ifndef SERVERONLY
	// A map package comes from the server and is searched last, so a config
	// found in it is installed nowhere and must not be executed.
	if (vf && FS_MapPackage_IsHandle(found)) {
		VFS_CLOSE(vf);
		if (refused) {
			*refused = true;
		}
		return NULL;
	}
#endif

	if (vf && search_path) {
		*search_path = found;
	}
	return vf;
}

vfsfile_t *FS_OpenGameConfig(const char *path, const char **search_path)
{
	return FS_OpenInstalledGameFile(path, search_path, NULL);
}

byte *FS_LoadGameConfig(const char *path, const char **search_path)
{
	return FS_LoadFile(FS_OpenGameConfig(path, search_path), path, FS_LOAD_HEAP, NULL);
}

byte *FS_LoadInstalledGameFile(const char *path, int *len, qbool *refused)
{
	return FS_LoadFile(FS_OpenInstalledGameFile(path, NULL, refused), path, FS_LOAD_HEAP, len);
}

byte *FS_LoadGameHunkFile(const char *path, int *len)
{
	return FS_LoadFile(FS_OpenGameAsset(path), path, FS_LOAD_HUNK, len);
}

byte *FS_LoadGameTempFile(const char *path, int *len)
{
	return FS_LoadFile(FS_OpenGameAsset(path), path, FS_LOAD_TEMP, len);
}

byte *FS_LoadOSPathHeapFile(const char *path, int *len)
{
	return FS_LoadFile(FS_OpenVFS(path, "rb", FS_NONE_OS), path, FS_LOAD_HEAP, len);
}

byte *FS_LoadOSPathTempFile(char *path, int *len)
{
	return FS_LoadFile(FS_OpenVFS(path, "rb", FS_NONE_OS), path, FS_LOAD_TEMP, len);
}

#ifndef SERVERONLY
// QW262 -->
/*
================
FS_SetUserDirectory
================
*/
void FS_SetUserDirectory (char *dir, char *type) {
	char tmp[sizeof(com_gamedirfile)];

	if (strstr(dir, "..") || strchr(dir, '/')
	        || strchr(dir, '\\') || strchr(dir, ':') ) {
		Com_Printf ("Userdir should be a single filename, not a path\n");
		return;
	}
	strlcpy(userdirfile, dir, sizeof(userdirfile));
	userdir_type = Q_atoi(type);

	strlcpy(tmp, com_gamedirfile, sizeof(tmp)); // save
	com_gamedirfile[0]='\0'; // force reread
	FS_SetGamedir(tmp, false); // restore
}
#endif

// ==========
// FS_AddPak
// ==========
// Return Value:
// 0  - Pak added succesfully
// 1  - File does not exsist
// -1 - Error loading file

static int FS_AddPak(char *pathto, char *pakname, searchpath_t *search, searchpathfuncs_t *funcs)
{
	vfsfile_t 		*vfs;
	flocation_t 	loc = {0};
	char 			pakfile[MAX_OSPATH];
	void			*handle;
	char 			*ext;

	ext = COM_FileExtension(pakname);
	if (!funcs) {
		if (strcasecmp(ext, "pak") == 0)
			funcs = &packfilefuncs;
#ifdef WITH_ZIP
		else if (strcasecmp(ext, "pk3") == 0)
			funcs = &zipfilefuncs;
		else if (strcasecmp(ext, "pk4") == 0)
			funcs = &zipfilefuncs;
#endif	// WITH_ZIP
#ifdef DOOMWADS
		else if (strcasecmp(ext, "wad") == 0)
			funcs = &doomwadfilefuncs;
#endif
		else
		{
			Com_Printf("Unknown pak file type");
			return -1;
		}
	}

	/* Check the pak exists */
	if (!search->funcs->FindFile(search->handle, &loc, pakname, NULL))
		return 1;	//not found..

	/* Load the pak file */
	snprintf(pakfile, sizeof(pakfile), "%s%s", pathto, pakname);
	vfs = search->funcs->OpenVFS(search->handle, &loc, "rb");
	if (!vfs)
		return -1;
	handle = funcs->OpenNew(vfs, pakfile);
	if (!handle) {
		VFS_CLOSE(vfs);
		return -1;
	}
	snprintf (pakfile, sizeof(pakfile), "%s%s/", pathto, pakname);
	FS_AddPathHandle(pakfile, funcs, handle, true, false, FS_LOAD_FILE_ALL);

	return 0;
}

#ifdef EZQUAKE_CMDLINE_PARAMS_H
static qbool FS_RemovePak (const char *pakfile) {
	searchpath_t *cur = fs_searchpaths;
	qbool ret = false;

	while (cur) {
		cur = cur->next;
	}

	return ret;
}
#endif

// ==============
// FS_AddUserPaks
// ==============
// Reads the pak.lst from the give directory
// and adds the given paks

static void FS_AddUserPaks(char *dir, searchpath_t *parent, FS_Load_File_Types loadstuff)
{
	FILE	*f;
	char	pakfile[MAX_OSPATH];
	char	userpak[MAX_OSPATH];

	// add paks listed in paks.lst
	snprintf (pakfile, sizeof (pakfile), "%s/pak.lst", dir);
	f = fopen(pakfile, "r");
	if (f) {
		int len;
		while (1) {
			if (!fgets(userpak, MAX_OSPATH, f))
				break;
			len = strlen(userpak);
			while (len && (userpak[len - 1] == '\n' || userpak[len - 1] == '\r')) {
				userpak[--len] = '\0';
			}
			if (len < 5)
				continue;
			if (!strncasecmp(userpak,"soft",4))
				continue;
			FS_AddPak(dir, userpak, parent, NULL);
		}
		fclose(f);
	}
#ifndef SERVERONLY
	// add userdir.pak
	if (UserdirSet) {
		snprintf (pakfile, sizeof (pakfile), "%s.pak", userdirfile);
		FS_AddPak(dir, pakfile, parent, NULL);
#ifdef WITH_ZIP
		snprintf (pakfile, sizeof (pakfile), "%s.pk3", userdirfile);
		FS_AddPak(dir, pakfile, parent, NULL);
#endif // WITH_ZIP
	}
#endif
}


// <-- QW262

// Directory handles have no trailing slash. Archive descriptors need one
// because FS_AddPak appends the archive name directly.
static void FS_MountDirectory(const char *dir, FS_Load_File_Types loadstuff)
{
	char prefix[MAX_OSPATH];

	if (*dir && FS_FormatOSPath(prefix, sizeof(prefix), "%s/", dir)) {
		FS_AddPathHandle(prefix, &osfilefuncs, Q_strdup(dir), false, false, loadstuff);
	}
}

#ifndef SERVERONLY
void FS_AddUserDirectory(char *dir)
{
	if (!UserdirSet) {
		return;
	}

	switch (userdir_type) {
	case 0:	snprintf(com_userdir, sizeof(com_userdir), "%s/%s", com_gamedir, userdirfile); break;
	case 1:	snprintf(com_userdir, sizeof(com_userdir), "%s/%s/%s", com_basedir, userdirfile, dir); break;
	case 2: snprintf(com_userdir, sizeof(com_userdir), "%s/qw/%s/%s", com_basedir, userdirfile, dir); break;
	case 3: snprintf(com_userdir, sizeof(com_userdir), "%s/qw/%s", com_basedir, userdirfile); break;
	case 4: snprintf(com_userdir, sizeof(com_userdir), "%s/%s", com_basedir, userdirfile); break;
	case 5: {
		const char* homedir = Sys_HomeDirectory();
		if (homedir && homedir[0]) {
			snprintf(com_userdir, sizeof(com_userdir), "%s/qw/%s", homedir, userdirfile);
		}
		break;
	}
	default:
		return;
	}

	FS_MountDirectory(com_userdir, FS_LOAD_FILE_ALL);
}
#endif

static void FS_AddHomeGameDirectory(void)
{
	char path[MAX_OSPATH];
	int length;

	if (!*com_homedir) {
		return;
	}

	length = snprintf(path, sizeof(path), "%s/%s", com_homedir, com_gamedirfile);
	// FS_AddGameSearchPath appends a slash when mounting the directory.
	if (length >= 0 && length < (int)sizeof(path) - 1) {
		FS_AddGameSearchPath(path, FS_LOAD_FILE_ALL);
	}
}

// Sets the gamedir and path to a different directory.
qbool FS_SetGamedir(char* dir, qbool force)
{
	searchpath_t* next;
	char path[MAX_OSPATH];
	int length;

	if (dir == NULL || !dir[0]) {
		dir = "qw";
	}

	if (strlen(dir) >= sizeof(com_gamedirfile)) {
		Com_Printf("Gamedir name too long (maximum %d bytes)\n", (int)sizeof(com_gamedirfile) - 1);
		return false;
	}

	if (strstr(dir, "..") || strchr(dir, '/') || strchr(dir, '\\') || strchr(dir, ':')) {
		Com_Printf("Gamedir should be a single filename, not a path\n");
		return false;
	}

	if (!force && !strcmp(com_gamedirfile, dir)) {
		// Still the same
		return true;
	}

	length = snprintf(path, sizeof(path), "%s/%s", com_basedir, dir);
	// FS_AddGameSearchPath needs room for a trailing slash.
	if (length < 0 || length >= (int)sizeof(path) - 1) {
		Com_Printf("Gamedir path too long: %s/%s\n", com_basedir, dir);
		return false;
	}

	// Free up any current game dir info.
	FS_FlushFSHash();

	// free up any current game dir info
	while (fs_searchpaths != fs_base_searchpaths)
	{
		fs_searchpaths->funcs->ClosePath(fs_searchpaths->handle);
		next = fs_searchpaths->next;
		Q_free(fs_searchpaths);
		fs_searchpaths = next;
	}

	filesystemchanged = true;

	// Flush all data, so it will be forced to reload.
	Cache_Flush();

	FS_AddGameDirectory(path, FS_LOAD_FILE_ALL);
	FS_AddHomeGameDirectory();

#ifndef SERVERONLY
	// Conback is reloaded immediately and must see the selected profile.
	com_userdir[0] = 0;
	FS_AddUserDirectory(dir);
	Draw_InitConback();
	MenuQC_GamedirChanged();
#endif
	return true;
}

char *FS_NextPath (char *prevpath)
{
	searchpath_t	*s;
	char			*prev;

	if (!prevpath)
		return com_gamedir;

	prev = com_gamedir;
	for (s=fs_searchpaths ; s ; s=s->next)
	{
		if (s->funcs != &osfilefuncs)
			continue;

		if (prevpath == prev)
			return s->handle;
		prev = s->handle;
	}

	return NULL;
}

void FS_ShutDown( void ) {

	FS_Shutdown();

	// flush all data, so it will be forced to reload
	Cache_Flush ();

	// reset globals
	com_gamedirfile[0]	= 0;
	com_gamedir[0]		= 0;
	com_basedir[0]		= 0;

#ifndef SERVERONLY
	com_homedir[0]		= 0;
	userdirfile[0]		= 0;
	com_userdir[0]		= 0;
	userdir_type		= -1;
#endif
}

void SysLibrarySupportDir(char *basedir, int length);

void FS_InitFilesystemEx( qbool guess_cwd ) {
	struct stat id1_stat;
	int i;
	char tmp_path[MAX_OSPATH];

	FS_ShutDown();

#ifndef SERVERONLY
	if (guess_cwd) { // so, com_basedir directory will be where ezquake*.exe located
#ifndef __APPLE__
		char *e;
#endif

#if defined(_WIN32)
		if(!(i = GetModuleFileName(NULL, com_basedir, sizeof(com_basedir)-1)))
			Sys_Error("FS_InitFilesystemEx: GetModuleFileName failed");
		com_basedir[i] = 0; // ensure null terminator
#elif defined(__linux__)
		if (!Sys_fullpath(com_basedir, "/proc/self/exe", sizeof(com_basedir)))
			Sys_Error("FS_InitFilesystemEx: Sys_fullpath failed");
#elif defined(__APPLE__)
		SysLibrarySupportDir(com_basedir, MAX_OSPATH);
#elif defined(__FreeBSD__)
		int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
		size_t com_basedirlen = sizeof(com_basedir);
		if (sysctl(mib, 4, com_basedir, &com_basedirlen, NULL, 0) < 0)
			Sys_Error("FS_InitFilesystemEx: sysctl failed");
#else
		com_basedir[0] = 0; // FIXME: others
#endif

#ifndef __APPLE__
		// strip ezquake*.exe, we need only path
		for (e = com_basedir+strlen(com_basedir)-1; e >= com_basedir; e--)
			if (*e == '/' || *e == '\\')
			{
				*e = 0;
				break;
			}
#endif
	}
	else
#endif
	if ((i = COM_CheckParm(FS_BASEDIR_ARGUMENT)) && i < COM_Argc() - 1) {
		// -basedir <path>
		// Overrides the system supplied base directory (under id1)
		strlcpy (com_basedir, COM_Argv(i + 1), sizeof(com_basedir));
	}
	else {
#ifdef EZQUAKE_CMDLINE_PARAMS_H
		Sys_getcwd(com_basedir, sizeof(com_basedir) - 1);
#else
		strlcpy(com_basedir, ".", sizeof(com_basedir));
#endif
	}

	for (i = 0; i < (int) strlen(com_basedir); i++)
		if (com_basedir[i] == '\\')
			com_basedir[i] = '/';

	i = strlen(com_basedir) - 1;
	if (i >= 0 && com_basedir[i] == '/')
		com_basedir[i] = 0;

#ifndef SERVERONLY
	strlcpy(com_homedir, Sys_HomeDirectory(), sizeof(com_homedir));

	if (COM_CheckParm(cmdline_param_filesystem_nohome)) {
		com_homedir[0] = 0;
	}

	if (com_homedir[0])
	{
#ifdef _WIN32
		strlcat(com_homedir, "/ezQuake", sizeof(com_homedir));
#else
		strlcat(com_homedir, "/.ezquake", sizeof(com_homedir));
#endif
		Com_Printf("Using home directory \"%s\"\n", com_homedir);
	}
#endif

	// Original installs can use either spelling for the base game directory.
	if (FS_FormatOSPath(tmp_path, sizeof(tmp_path), "%s/id1", com_basedir)) {
		if (stat(tmp_path, &id1_stat) != 0 || (id1_stat.st_mode & S_IFMT) != S_IFDIR) {
			FS_FormatOSPath(tmp_path, sizeof(tmp_path), "%s/ID1", com_basedir);
		}
		FS_AddGameDirectory(tmp_path, FS_LOAD_FILE_ALL);
	}
#ifndef SERVERONLY
	snprintf(&tmp_path[0], sizeof(tmp_path), "%s/%s", com_basedir, "ezquake");
	FS_AddGameDirectory(tmp_path, FS_LOAD_FILE_ALL);
#endif
	snprintf(&tmp_path[0], sizeof(tmp_path), "%s/%s", com_basedir, "qw");
	FS_AddGameDirectory(tmp_path, FS_LOAD_FILE_ALL);
	if (*com_homedir) {
		FS_AddGameSearchPath(com_homedir, FS_LOAD_FILE_ALL);
	}

#ifndef SERVERONLY
	// Keep data directories in the search path when the active game changes.
	for (i = 1; (i = COM_CheckParmOffset(cmdline_param_filesystem_data, i)) && i < COM_Argc() - 1; i++) {
		const char *directory = COM_Argv(i + 1);
		int length;

		// A leading separator used to be required when joining this path to basedir.
		directory += strspn(directory, "/\\");
		if (!*directory) {
			continue;
		}
		length = snprintf(tmp_path, sizeof(tmp_path), "%s/%s", com_basedir, directory);
		if (length < 0 || length >= (int)sizeof(tmp_path)) {
			continue;
		}
		FS_NormalizeSlashes(tmp_path);
		while (tmp_path[length - 1] == '/') {
			tmp_path[--length] = '\0';
		}
		FS_AddGameSearchPath(tmp_path, FS_LOAD_FILE_ALL);
	}
#endif

	// any set gamedirs will be freed up to here
	fs_base_searchpaths = fs_searchpaths;

#ifndef SERVERONLY
	if ((i = COM_CheckParm(cmdline_param_filesystem_userdir)) && i < COM_Argc() - 2)
		FS_SetUserDirectory(COM_Argv(i+1), COM_Argv(i+2));
#endif

	// the user might want to override default game directory
	if (!(i = COM_CheckParm(FS_GAME_ARGUMENT))) {
		i = COM_FindParm("+gamedir");
	}
	if (i && i < COM_Argc() - 1 && !FS_SetGamedir(COM_Argv(i + 1), true)) {
		Sys_Error("Invalid game directory for %s: %s", COM_Argv(i), COM_Argv(i + 1));
	}

	// Mount the default qw home directory even when no gamedir switch occurs.
	FS_AddHomeGameDirectory();
}

void FS_InitFilesystem( void ) {
#ifndef SERVERONLY
	vfsfile_t *vfs;
#endif

	FS_InitModuleFS();
	FS_InitFilesystemEx(false);

#ifndef SERVERONLY
	// Accept this basedir only if the renderer can load its startup WAD.
	vfs = FS_OpenVFS("gfx.wad", "rb", FS_GAME);
	if (vfs) {
		VFS_CLOSE(vfs);
		return;
	}

	FS_InitFilesystemEx( true );  // second attempt
#endif
}

#ifndef SERVERONLY
// allow user select differet "style" how/where open/save different media files.
// so user select media_dir is relative to quake base dir or some system HOME dir or may be full path
// NOTE: using static buffer, use with care
char *FS_LegacyDir(char *media_dir)
{
	static char dir[MAX_PATH];

	// dir empty, return gamedir
	if (!media_dir || !media_dir[0]) {
		strlcpy(dir, cls.gamedir, sizeof(dir));
		return dir;
	}

	switch (cl_mediaroot.integer) {
		case 1:  //			/home/qqshka/ezquake/<demo_dir>
			while(media_dir[0] == '/' || media_dir[0] == '\\')
				media_dir++; // skip precending / probably smart

			snprintf(dir, sizeof(dir), "%s/%s", com_homedir, media_dir);
			return dir;
		case 2:  //			/fullpath
		  snprintf(dir, sizeof(dir), "%s", media_dir);
			return dir;

		default: //     /basedir/<demo_dir>
			while(media_dir[0] == '/' || media_dir[0] == '\\')
				media_dir++; // skip precending / probably smart

		  snprintf(dir, sizeof(dir), "%s/%s", com_basedir, media_dir);
			return dir;
	}
}
#endif


//=============================================================================
// VFS

void VFS_CHECKCALL (struct vfsfile_s *vf, void *fld, char *emsg) {
	if (!fld)
		Sys_Error("%s", emsg);
}

void VFS_CLOSE (struct vfsfile_s *vf) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->Close, "VFS_CLOSE");
	vf->Close(vf);
}

// Calculate a position within a bounded stream without overflowing on addition.
int64_t VFS_SeekPosition(int64_t current, int64_t length, int64_t offset, int whence)
{
	int64_t base;

	switch (whence) {
		case SEEK_SET: base = 0; break;
		case SEEK_CUR: base = current; break;
		case SEEK_END: base = length; break;
		default: return -1;
	}

	if (base < 0 || base > length || offset < -base || offset > length - base) {
		return -1;
	}
	return base + offset;
}

int64_t VFS_TELL (struct vfsfile_s *vf) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->Tell, "VFS_TELL");
	return vf->Tell(vf);
}

int64_t VFS_GETLEN (struct vfsfile_s *vf) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->GetLen, "VFS_GETLEN");
	return vf->GetLen(vf);
}

/**
 * VFS_SEEK() reposition a stream
 * If whence is set to SEEK_SET, SEEK_CUR, or SEEK_END, the offset  is
 * relative to the  start of the file, the current position indicator, or
 * end-of-file, respectively.
 * Return Value
 * Upon successful completion, VFS_SEEK(), returns 0.
 * Otherwise, -1 is returned
 */
int VFS_SEEK (struct vfsfile_s *vf, int64_t pos, int whence) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->Seek, "VFS_SEEK");
	return vf->Seek(vf, pos, whence);
}

int VFS_READ (struct vfsfile_s *vf, void *buffer, int bytestoread, vfserrno_t *err) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->ReadBytes, "VFS_READ");
	return vf->ReadBytes(vf, buffer, bytestoread, err);
}

// FIXME: bytestowrite should be size_t
int VFS_WRITE (struct vfsfile_s *vf, const void *buffer, int bytestowrite) {
	assert(vf);
	VFS_CHECKCALL(vf, vf->WriteBytes, "VFS_WRITE");
	return vf->WriteBytes(vf, buffer, bytestowrite);
}

void VFS_FLUSH (struct vfsfile_s *vf) {
	assert(vf);
	if(vf->Flush)
		vf->Flush(vf);
}

// return null terminated string
char *VFS_GETS(struct vfsfile_s *vf, char *buffer, int buflen)
{
	char in;
	char *out = buffer;
	int len = buflen-1;

	assert(vf);
	VFS_CHECKCALL(vf, vf->ReadBytes, "VFS_GETS");

//	if (len == 0)
//		return NULL;

// FIXME: I am not sure how to handle this better
	if (len <= 0)
		Sys_Error("VFS_GETS: len <= 0");

	while (len > 0)
	{
		if (!VFS_READ(vf, &in, 1, NULL))
		{
			if (len == buflen-1)
				return NULL;
			*out = '\0';
			return buffer;
		}
		if (in == '\n')
			break;
		*out++ = in;
		len--;
	}
	*out = '\0';

	return buffer;
}

qbool VFS_COPYPROTECTED(struct vfsfile_s *vf) {
	assert(vf);
	return vf->copyprotected;
}

static qbool FS_WriteTargetIsIndexed(const char *fullname, const char *filename)
{
	const bucket_t *entry;
	searchpath_t *search;
	size_t directory_length;

	if (!fs_cache.value || filesystemchanged || !filesystemhash) {
		return false;
	}

	// A case-insensitive match can still be a different file on disk.
	entry = Hash_GetInsensitiveBucket(filesystemhash, filename);
	if (!entry || strcmp(entry->keystring, filename)) {
		return false;
	}

	// fullname was formed by joining the write directory and filename with a slash.
	directory_length = strlen(fullname) - strlen(filename) - 1;
	for (search = fs_searchpaths; search; search = search->next) {
		if (search->funcs == &osfilefuncs && search->handle == entry->data) {
			const char *directory = search->handle;
			size_t length = strlen(directory);

			if (length && directory[length - 1] == '/') {
				length--;
			}
			return length == directory_length && !strncmp(directory, fullname, length);
		}
	}
	return false;
}

static vfsfile_t *FS_OpenGameOSPath(const char *root, const char *gamedir, const char *filename, char *mode, qbool create_path)
{
	char fullname[MAX_OSPATH];
	qbool fits;
	vfsfile_t *vfs;

	if (gamedir) {
		fits = FS_FormatOSPath(fullname, sizeof(fullname), "%s/%s/%s", root, gamedir, filename);
	} else {
		fits = FS_FormatOSPath(fullname, sizeof(fullname), "%s/%s", root, filename);
	}
	if (!fits) {
		return NULL;
	}
	if (create_path) {
		FS_CreatePath(fullname);
	}
	vfs = VFSOS_Open(fullname, mode);
	if (vfs && mode[0] != 'r' && (create_path || !FS_WriteTargetIsIndexed(fullname, filename))) {
		// Include newly created files in the next game search.
		filesystemchanged = true;
	}
	return vfs;
}

enum {
	FS_HAS_HOME_FILE = 1u << 0,
	FS_HAS_USER_FILE = 1u << 1,
	FS_HAS_HOME_GAME_FILE = 1u << 2,
	FS_HAS_GAME_FILE = 1u << 3,
	FS_OVERRIDE_MASK = FS_HAS_HOME_FILE | FS_HAS_USER_FILE | FS_HAS_HOME_GAME_FILE | FS_HAS_GAME_FILE
};

// BuildHash reports every name synchronously through FS_IndexFile.
static unsigned int fs_indexing_flags;
static unsigned int fs_unindexed_override_roots;

// Directory permissions can allow opening a known path without listing it.
void FS_IndexIncomplete(void)
{
	fs_unindexed_override_roots |= fs_indexing_flags;
}

static unsigned int FS_OverrideFlags(const searchpath_t *search)
{
	char home[MAX_OSPATH];
	const char *dir = search->handle;
	unsigned int flags = 0;

	if (search->funcs != &osfilefuncs) {
		return 0;
	}
	if (*com_homedir) {
		if (!strcmp(dir, com_homedir)) {
			flags |= FS_HAS_HOME_FILE;
		}
		if (FS_FormatOSPath(home, sizeof(home), "%s/%s", com_homedir, com_gamedirfile) && !strcmp(dir, home)) {
			flags |= FS_HAS_HOME_GAME_FILE;
		}
	}
	if (*com_userdir && !strcmp(dir, com_userdir)) {
		flags |= FS_HAS_USER_FILE;
	}
	if (!strcmp(dir, com_gamedir)) {
		flags |= FS_HAS_GAME_FILE;
	}
	return flags;
}

// The index skips dot names, uses single separators and compares bytes.
// An OS may also match a different Unicode spelling of the same name.
static qbool FS_CanIndexOverrideName(const char *name)
{
	const char *p;
	for (p = name; *p; ++p) {
		if ((unsigned char)*p >= 0x80 || (*p == '/' && p[1] == '/')
			|| (*p == '.' && (p == name || p[-1] == '/'))) {
			return false;
		}
	}
	return true;
}

static fs_bucket_t *FS_GetFileBucket(const char *name)
{
	return (fs_bucket_t *)Hash_GetInsensitiveBucket(filesystemhash, name);
}

static unsigned int FS_OverrideMask(const char *filename, qbool *use_cache, const fs_bucket_t **entry)
{
	*use_cache = *use_cache && fs_cache.value && FS_CanIndexOverrideName(filename);
	if (!*use_cache) {
		return FS_OVERRIDE_MASK;
	}
	if (filesystemchanged) {
		FS_RebuildFSHash();
	}
	*entry = FS_GetFileBucket(filename);
	return fs_unindexed_override_roots | (*entry ? (*entry)->flags & FS_OVERRIDE_MASK : 0);
}

enum {
	FS_OVERRIDE_DIR_COUNT = 4
};

typedef struct {
	char home_game[MAX_OSPATH];
	const char *dirs[FS_OVERRIDE_DIR_COUNT];
	int count;
} fs_override_dirs_t;

// Both the loader and fs_search use the old FS_ANY order without the working directory.
static void FS_OverrideDirectories(unsigned int mask, fs_override_dirs_t *list)
{
	list->count = 0;
	if ((mask & FS_HAS_HOME_FILE) && *com_homedir) {
		list->dirs[list->count++] = com_homedir;
	}
	if ((mask & FS_HAS_USER_FILE) && *com_userdir) {
		list->dirs[list->count++] = com_userdir;
	}
	if ((mask & FS_HAS_HOME_GAME_FILE) && *com_homedir && FS_FormatOSPath(list->home_game, sizeof(list->home_game), "%s/%s", com_homedir, com_gamedirfile)) {
		list->dirs[list->count++] = list->home_game;
	}
	if ((mask & FS_HAS_GAME_FILE) && *com_gamedir) {
		list->dirs[list->count++] = com_gamedir;
	}
}

// Leaves the id empty when the file's state can't be read, and while the file is
// so new that another change could leave it with the same times.
static void FS_LocateLooseFile(vfsfile_t *file, const char *dir, const char *filename, fs_location_t *location)
{
	long long newest = (long long)time(NULL) - 2;
	vfsosstate_t state;

	if (!VFSOS_GetState(file, &state) || state.mtime > newest || state.ctime > newest ||
		!FS_FormatOSPath(location->id, sizeof(location->id), "file %lld %lld %lld %s/%s", state.mtime, state.ctime, state.size, dir, filename)) {
		location->id[0] = '\0';
	}
}

// The mount number tells apart archives that took turns at the same path.
static void FS_LocateArchiveEntry(const flocation_t *loc, fs_location_t *location)
{
	const char *archive = FS_SearchPathName(loc->search);
	struct stat st;
	long long mtime = stat(archive, &st) == 0 ? (long long)st.st_mtime : 0;

	if (!FS_FormatOSPath(location->id, sizeof(location->id), "pack %u %lld %d %d %s", loc->search->mount, mtime, loc->index, loc->len, archive)) {
		location->id[0] = '\0';
	}
}

static vfsfile_t *FS_OpenLooseOverride(const char *filename, unsigned int mask, fs_location_t *location)
{
	fs_override_dirs_t list;
	int i;

	if (!mask) {
		return NULL;
	}
	FS_OverrideDirectories(mask, &list);
	for (i = 0; i < list.count; ++i) {
		vfsfile_t *file = FS_OpenGameOSPath(list.dirs[i], NULL, filename, "rb", false);
		if (file) {
			if (location) {
				FS_LocateLooseFile(file, list.dirs[i], filename, location);
			}
			return file;
		}
	}
	return NULL;
}

static vfsfile_t *FS_OpenGameOS(const char *filename, char *mode)
{
	qbool create_path;
	vfsfile_t *vfs;

	// Retry writes with directory creation only after every normal open fails.
	for (create_path = false; ; create_path = true) {
		if (*com_userdir) {
			vfs = FS_OpenGameOSPath(com_userdir, NULL, filename, mode, create_path);
			if (vfs) {
				return vfs;
			}
		}
		if (*com_homedir) {
			vfs = FS_OpenGameOSPath(com_homedir, com_gamedirfile, filename, mode, create_path);
			if (vfs) {
				return vfs;
			}
		}
		vfs = FS_OpenGameOSPath(com_basedir, com_gamedirfile, filename, mode, create_path);
		if (vfs || create_path || mode[0] == 'r' || FS_UnsafeFilename(filename)) {
			return vfs;
		}
	}
}

//
// some general function to open VFS file, except VFSTCP
//

/*
 * Formats a path to open into out, which holds size bytes, and returns false
 * if the path doesn't fit. A path cut to fit names another file than the one
 * asked for, so it must not be opened.
 */
qbool FS_FormatOSPath(char *out, size_t size, const char *format, ...)
{
	va_list args;
	int len;

	va_start(args, format);
	len = vsnprintf(out, size, format, args);
	va_end(args);

	// where vsnprintf is _vsnprintf, a path that doesn't fit gives -1
	return len >= 0 && (size_t)len < size;
}

/* ================
 * FS_OpenVFS
 * ================
 * Open a file using the lookup rules for relativeto. Return NULL on failure.
 */
static vfsfile_t *FS_OpenVFSInternal(const char *filename, char *mode, relativeto_t relativeto,
                                   qbool use_cache, const char **search_path, fs_location_t *location)
{
#ifdef SERVERONLY
	char cleanpath[MAX_OSPATH];
#endif
	char *normalized;
	const fs_bucket_t *entry = NULL;
	flocation_t loc;
	vfsfile_t *vfs = NULL;

	if (strcmp(mode, "rb") && strcmp(mode, "wb") && strcmp(mode, "ab")) {
		return NULL; //urm, unable to write/append
	}

	normalized = relativeto == FS_NONE_OS ? NULL : FS_CopyPathWithForwardSlashes(filename);
	if (normalized) {
		vfs = FS_OpenVFSInternal(normalized, mode, relativeto, use_cache, search_path, location);
		Q_free(normalized);
		return vfs;
	}

#ifdef SERVERONLY
	// Direct reads bypass the server path check in FS_LocateFile.
	if (relativeto == FS_GAME_OS || relativeto == FS_GAME_OVERRIDE) {
		filename = FS_GetCleanPath(filename, cleanpath, sizeof(cleanpath));
		if (!filename) {
			return NULL;
		}
	}
#endif

	/* General opening of files */
	switch (relativeto)
	{
	case FS_NONE_OS:
		return VFSOS_Open(filename, mode);

	case FS_GAME_OS:	//OS access only, no paks
		return FS_OpenGameOS(filename, mode);

	case FS_GAME_OVERRIDE:
		if (mode[0] != 'r') {
			return NULL;
		}
		if (!FS_UnsafeFilename(filename) && !FS_HasAmbiguousWindowsPath(filename)) {
			unsigned int mask = FS_OverrideMask(filename, &use_cache, &entry);
			vfs = FS_OpenLooseOverride(filename, mask, location);
			if (vfs || (use_cache && !entry)) {
				return vfs;
			}
		}
		// Fall through to the normal game search.
	case FS_GAME:
		if (mode[0] != 'r') {
			return FS_OpenVFS(filename, mode, FS_GAME_OS);
		}
		if (!FS_LocateFile(filename, FSLFRT_IFFOUND, &loc, use_cache, false, entry)) {
			return NULL;
		}
		vfs = loc.search->funcs->OpenVFS(loc.search->handle, &loc, mode);
		if (vfs && search_path) {
			*search_path = loc.search->handle;
		}
		if (vfs && location) {
			if (loc.search->funcs == &osfilefuncs) {
				FS_LocateLooseFile(vfs, loc.search->handle, loc.rawname, location);
			}
			else {
				FS_LocateArchiveEntry(&loc, location);
			}
		}
		return vfs;

	default:
		Sys_Error("FS_OpenVFS: Bad relative path (%i)", relativeto);
		return NULL;
	}
}

vfsfile_t *FS_OpenVFS(const char *filename, char *mode, relativeto_t relativeto)
{
	return FS_OpenVFSInternal(filename, mode, relativeto, true, NULL, NULL);
}

// Opens a file for reading as FS_OpenVFS does. The id of location is empty
// when it is not known which copy was opened, as with FS_NONE_OS and FS_GAME_OS,
// and for a loose file that changed within the last second or so.
vfsfile_t *FS_OpenVFSLocated(const char *filename, relativeto_t relativeto, fs_location_t *location)
{
	location->id[0] = '\0';
	return FS_OpenVFSInternal(filename, "rb", relativeto, true, NULL, location);
}



// VFS
//======================================================================================================

#ifdef EZQUAKE_CMDLINE_PARAMS_H
typedef enum { PAKOP_ADD, PAKOP_REM } pak_operation_t;

static qbool FS_PakOperation(char* pakfile, pak_operation_t op)
{
	switch (op) {
	case PAKOP_REM: return FS_RemovePak(pakfile);
	case PAKOP_ADD: return false; // VFS-FIXME: return FS_AddPak(pakfile);
	}

	return false;
}

static qbool FS_PakOper_NoPath(char* pakfile, pak_operation_t op)
{
	char pathbuf[MAX_OSPATH];

	if (op != PAKOP_REM) // do not allow removing e.g. "pak"
		if (FS_PakOperation(pakfile, op)) return true;

	// This is nonstandard, therefore should be discussed first
	// snprintf(pathbuf, sizeof(pathbuf), "addons/%s.pak", pakfile);
	// if (FS_PakOperation(pathbuf, op)) return true;

	snprintf(pathbuf, sizeof(pathbuf), "ezquake/%s.pak", pakfile);
	if (FS_PakOperation(pathbuf, op)) return true;

	snprintf(pathbuf, sizeof(pathbuf), "qw/%s.pak", pakfile);
	if (FS_PakOperation(pathbuf, op)) return true;

	snprintf(pathbuf, sizeof(pathbuf), "id1/%s.pak", pakfile);
	if (FS_PakOperation(pathbuf, op)) return true;

	return false;
}

static void FS_PakOper_Process(pak_operation_t op)
{
	int i;
	int c = Cmd_Argc();

#ifndef SERVERONLY
	if (cls.state != ca_disconnected && !cls.demoplayback && !cls.mvdplayback) {
		Com_Printf("This command cannot be used while connected\n");
		return;
	}
#endif
	if (c < 2) {
		Com_Printf("Usage: %s <pakname> [<pakname> [<pakname> ...]\n", Cmd_Argv(0));
		return;
	}

	for (i = 1; i < c; i++)
	{
		if (FS_PakOper_NoPath(Cmd_Argv(i), op)) {
			Com_Printf("Pak %s has been %s\n", Cmd_Argv(i), op == PAKOP_ADD ? "added" : "removed");
			Cache_Flush();
		}
		else Com_Printf("Pak not %s\n", op == PAKOP_ADD ? "added" : "removed");
	}
}

void FS_PakAdd_f(void) { FS_PakOper_Process(PAKOP_ADD); }
void FS_PakRem_f(void) { FS_PakOper_Process(PAKOP_REM); }

#define CHUNK 16384
#endif

#if defined(WITH_ZLIB) && !defined(SERVERONLY)

int FS_GZipPack (char *source_path,
				  char *destination_path,
				  qbool overwrite)
{
	FILE *source			= NULL;
	gzFile gzip_destination = NULL;

	// Open source file.
	source = fopen (source_path, "rb");

	// Failed to open source.
	if (!source_path)
	{
		return 0;
	}

	// Check if the destination file exists and
	// if we're allowed to overwrite it.
	if (COM_FileExists (destination_path) && !overwrite)
	{
		return 0;
	}

	// Create the path for the destination.
	FS_CreatePath (COM_SkipPathWritable (destination_path));

	// Open destination file.
	gzip_destination = gzopen (destination_path, "wb");

	// Failed to open destination.
	if (!gzip_destination)
	{
		return 0;
	}

	// Pack.
	{
		unsigned char inbuf[CHUNK];
		int bytes_read = 0;

		while ((bytes_read = (int)fread (inbuf, 1, (int)sizeof(inbuf), source)) > 0)
		{
			gzwrite (gzip_destination, inbuf, bytes_read);
		}

		fclose (source);
		gzclose (gzip_destination);
	}

	return 1;
}

//
// Unpack a .gz file.
//
int FS_GZipUnpack (char *source_path,		// The path to the compressed source file.
					char *destination_path, // The destination file path.
					qbool overwrite)		// Overwrite the destination file if it exists?
{
	FILE *dest		= NULL;
	int retval		= 0;

	// Check if the destination file exists and
	// if we're allowed to overwrite it.
	if (COM_FileExists(destination_path) && !overwrite) {
		return 0;
	}

	// Create the path for the destination.
	FS_CreatePath(COM_SkipPathWritable(destination_path));

	// Open destination.
	dest = fopen(destination_path, "wb");

	// Failed to open the file for writing.
	if (!dest) {
		return 0;
	}

	// Unpack.
	{
		unsigned char out[CHUNK];
		gzFile gzip_file = gzopen (source_path, "rb");
		if (gzip_file == NULL) {
			fclose(dest);
			Sys_remove(destination_path);
			return 0;
		}

		while ((retval = gzread (gzip_file, out, CHUNK)) > 0) {
			fwrite (out, 1, retval, dest);
		}

		gzclose (gzip_file);
		fclose (dest);
	}

	return 1;
}

#define GZIP_MEMORY_DEFAULT   (4 * 1024 * 1024)
#define GZIP_MEMORY_INCREMENT (2 * 1024 * 1024)

void* FS_GZipUnpackToMemory(char* source_path, size_t* unpacked_length)
{
	byte* memory = NULL;
	size_t actual_length = 0;
	size_t allocated_length = 0;
	gzFile gzip_file;

	gzip_file = gzopen(source_path, "rb");
	if (gzip_file == NULL) {
		return NULL;
	}

	// Unpack.
	memory = Q_malloc_named(GZIP_MEMORY_DEFAULT, source_path);
	allocated_length = GZIP_MEMORY_DEFAULT;
	{
		unsigned char out[CHUNK];
		int retval; // bytes output

		while ((retval = gzread(gzip_file, out, CHUNK)) > 0) {
			if (actual_length + retval > allocated_length) {
				// Need to increase memory buffer
				byte* new_memory = Q_realloc_named(memory, allocated_length + GZIP_MEMORY_INCREMENT, source_path);

				// Failed to reallocate, clean-up and error
				if (new_memory == NULL) {
					gzclose(gzip_file);
					Q_free(memory);
					return NULL;
				}

				// Carry on
				memory = new_memory;
				allocated_length = allocated_length + GZIP_MEMORY_INCREMENT;
			}
			memcpy(memory + actual_length, out, retval);
			actual_length += retval;
		}

		gzclose(gzip_file);

		if (unpacked_length) {
			*unpacked_length = actual_length;
		}
		return memory;
	}
}

//
// Inflates source file into the dest file. (Stolen from a zlib example :D) ... NOT the same as gzip!
//
int FS_ZlibInflate(FILE *source, FILE *dest)
{
	int ret = 0;
	unsigned have = 0;
	z_stream strm;
	unsigned char in[CHUNK];
	unsigned char out[CHUNK];

	// Allocate inflate state.
	strm.zalloc		= Z_NULL;
	strm.zfree		= Z_NULL;
	strm.opaque		= Z_NULL;
	strm.avail_in	= 0;
	strm.next_in	= Z_NULL;
	ret				= inflateInit(&strm);

	if (ret != Z_OK)
	{
		return ret;
	}

	// Decompress until deflate stream ends or end of file.
	do
	{
		strm.avail_in = (int)fread(in, 1, CHUNK, source);

		if (ferror(source))
		{
			(void)inflateEnd(&strm);
			return Z_ERRNO;
		}

		if (strm.avail_in == 0)
		{
			break;
		}

		strm.next_in = in;

		// Run inflate() on input until output buffer not full.
		do
		{
			strm.avail_out = CHUNK;
			strm.next_out = out;
			ret = inflate(&strm, Z_NO_FLUSH);

			// State not clobbered.
			assert(ret != Z_STREAM_ERROR);

			switch (ret)
			{
				case Z_NEED_DICT:
					ret = Z_DATA_ERROR; // Fall through.
				case Z_DATA_ERROR:
				case Z_MEM_ERROR:
					(void)inflateEnd(&strm);
					return ret;
			}

			have = CHUNK - strm.avail_out;

			if (fwrite(out, 1, have, dest) != have || ferror(dest))
			{
				(void)inflateEnd(&strm);
				return Z_ERRNO;
			}
		} while (strm.avail_out == 0);

		// Done when inflate() says it's done
	} while (ret != Z_STREAM_END);

	// Clean up and return.
	(void)inflateEnd(&strm);

	return (ret == Z_STREAM_END) ? Z_OK : Z_DATA_ERROR;
}

//
// Unpack a zlib file. ... NOT the same as gzip!
//
int FS_ZlibUnpack (char *source_path,		// The path to the compressed source file.
					char *destination_path, // The destination file path.
					qbool overwrite)		// Overwrite the destination file if it exists?
{
	FILE *source	= NULL;
	FILE *dest		= NULL;
	int retval		= 0;

	// Open source.
	if (FS_FOpenPathFile (source_path, &source) < 0 || !source)
	{
		return 0;
	}

	// Check if the destination file exists and
	// if we're allowed to overwrite it.
	if (COM_FileExists (destination_path) && !overwrite)
	{
		fclose (source);
		return 0;
	}

	// Create the path for the destination.
	FS_CreatePath (COM_SkipPathWritable (destination_path));

	// Open destination.
	dest = fopen (destination_path, "wb");

	// Failed to open the file for writing.
	if (!dest)
	{
		return 0;
	}

	// Unpack.
	retval = FS_ZlibInflate (source, dest);

	fclose (source);
	fclose (dest);

	return (retval != Z_OK) ? 0 : 1;
}

/*
//
// Unpack a zlib file to a temp file... NOT the same as gzip!
//
int FS_ZlibUnpackToTemp (char *source_path,		// The compressed source file.
						  char *unpack_path,		// A buffer that will contain the path to the unpacked file.
						  int unpack_path_size,		// The size of the buffer.
						  char *append_extension)	// The extension if any that should be appended to the filename.
{
	int retval;
	// Get a unique temp filename.
	if (COM_GetUniqueTempFilename (NULL, unpack_path, unpack_path_size, true) < 0)
	{
		return 0;
	}

	// Delete the existing temp file (it is created when the filename is received above).
	retval = unlink (unpack_path);
	if (retval == -1 && qerrno != ENOENT)
	{
		unpack_path[0] = 0;
		return 0;
	}

	// Append the extension if any.
	if (append_extension != NULL)
	{
		char tmp_path[MAX_OSPATH];
		snprintf(&tmp_path[0], sizeof(tmp_path), "%s%s", unpack_path, append_extension);
		strlcpy (unpack_path, tmp_path, unpack_path_size);
	}

	// Unpack the file.
	if (!FS_ZlibUnpack (source_path, unpack_path, true))
	{
		unpack_path[0] = 0;
		return 0;
	}

	return 1;
}
*/

#endif // WITH_ZLIB

#if defined(WITH_ZIP) && !defined(SERVERONLY)

#define ZIP_WRITEBUFFERSIZE (8192)

void* FS_ZipUnpackOneFileToMemory(
	unzFile zip_file,
	const char *filename_inzip,
	qbool case_sensitive,
	qbool keep_path,
	const char *password,
	size_t* unpacked_length
)
{
	char			filename[MAX_PATH_LENGTH];
	unz_file_info	file_info;
	byte*           extracted_file = NULL;
	unsigned int    position = 0;

	if (filename_inzip == NULL || zip_file == NULL) {
		return NULL;
	}

	// Locate the file.
	if (unzLocateFile(zip_file, filename_inzip, case_sensitive) != UNZ_OK) {
		return NULL;
	}

	// unzLocateFile has set the current file
	if (unzGetCurrentFileInfo(zip_file, &file_info, filename, sizeof(filename), NULL, 0, NULL, 0) != UNZ_OK) {
		return NULL;
	}

	extracted_file = Q_malloc(file_info.uncompressed_size);
	if (extracted_file == NULL) {
		return NULL;
	}
	*unpacked_length = file_info.uncompressed_size;

	//
	// Extract the file.
	//
	{
#define	EXPECTED_BYTES_READ	1
		int	bytes_read = 0;

		//
		// Open the zip file.
		//
		if (unzOpenCurrentFilePassword(zip_file, password) != UNZ_OK) {
			return NULL;
		}

		//
		// Write the decompressed file to the destination.
		//
		do
		{
			if (position >= file_info.uncompressed_size) {
				break;
			}

			// Read the decompressed data from the zip file.
			bytes_read = unzReadCurrentFile(zip_file, extracted_file + position, file_info.uncompressed_size - position);

			if (bytes_read > 0) {
				position += bytes_read;
			}
		} while (bytes_read > 0);

		//
		// Close the zip file
		//
		unzCloseCurrentFile(zip_file);
	}

	return extracted_file;
}

int FS_ZipBreakupArchivePath (char *archive_extension,			// The extension of the archive type we're looking fore "zip" for example.
							   char *path,						// The path that should be broken up into parts.
							   char *archive_path,				// The buffer that should contain the archive path after the breakup.
							   int archive_path_size,			// The size of the archive path buffer.
							   char *inzip_path,				// The buffer that should contain the inzip path after the breakup.
							   int inzip_path_size)				// The size of the inzip path buffer.
{
	char *archive_path_found = NULL;
	char *inzip_path_found = NULL;
	char regexp[MAX_PATH];
	size_t result_length = 0;

	snprintf(regexp, sizeof(regexp), "(.*?\\.%s)(\\\\|/)(.*)", archive_extension);

	// Get the archive path.
	if (Utils_RegExpGetGroup (regexp, path, (const char **) &archive_path_found, &result_length, 1))
	{
		strlcpy (archive_path, archive_path_found, archive_path_size);

		// Get the path of the demo in the zip.
		if (Utils_RegExpGetGroup (regexp, path, (const char **) &inzip_path_found, &result_length, 3))
		{
			strlcpy (inzip_path, inzip_path_found, inzip_path_size);
			Utils_RegExpFreeSubstring(archive_path_found);
			Utils_RegExpFreeSubstring(inzip_path_found);
			return 1;
		}
	}

	Utils_RegExpFreeSubstring(archive_path_found);
	Utils_RegExpFreeSubstring(inzip_path_found);

	return -1;
}

//
// Does the given path point to a zip file?
//
qbool FS_IsArchive (char *zip_path)
{
	return (!strcasecmp(COM_FileExtension (zip_path), "zip"));
}

unzFile FS_ZipUnpackOpenFile (const char *zip_path)
{
	return unzOpen (zip_path);
}

int FS_ZipUnpackCloseFile (unzFile zip_file)
{
	if (zip_file == NULL)
	{
		return UNZ_OK;
	}

	return unzClose (zip_file);
}

//
// Creates a directory entry from a unzip fileinfo struct.
//
static void FS_ZipMakeDirent (sys_dirent *ent, char *filename_inzip, unz_file_info *unzip_fileinfo)
{
	// Save the name.
    strlcpy(ent->fname, filename_inzip, sizeof(ent->fname));
    ent->fname[MAX_PATH_LENGTH-1] = 0;

	// TODO : Zip size is unsigned long, dir entry unsigned int, data loss possible for really large files.
	ent->size = (unsigned int)unzip_fileinfo->uncompressed_size;

    // Get the filetime.
	ent->time.wYear = unzip_fileinfo->tmu_date.tm_year;
	ent->time.wMonth = unzip_fileinfo->tmu_date.tm_mon + 1;
	ent->time.wDay = unzip_fileinfo->tmu_date.tm_mday;
	ent->time.wHour = unzip_fileinfo->tmu_date.tm_hour;
	ent->time.wMinute = unzip_fileinfo->tmu_date.tm_min;

	// FIXME: There is no directory structure inside of zip files, but the files are named as if there is.
	// that is, if the file is in the root it will be named "file" in the zip file info. If it's in a directory
	// it will be named "dir/file". So we could find out if it's a directory or not by checking the filename here.
	ent->directory = 0;
	ent->hidden = 0;
}

int FS_ZipUnpack(
	unzFile zip_file,
	char *destination_path,
	qbool case_sensitive,
	qbool keep_path,
	qbool overwrite,
	const char *password
)
{
	int error = UNZ_OK;
	unsigned long file_num = 0;
	unz_global_info global_info;

	// Get the number of files in the zip archive.
	error = unzGetGlobalInfo (zip_file, &global_info);

	if (error != UNZ_OK)
	{
		return error;
	}

	for (file_num = 0; file_num < global_info.number_entry; file_num++)
	{
		if (FS_ZipUnpackCurrentFile (zip_file, destination_path, case_sensitive, keep_path, overwrite, password) != UNZ_OK)
		{
			// We failed to extract a file, so there must be something wrong.
			break;
		}

		if ((file_num + 1) < global_info.number_entry)
		{
			error = unzGoToNextFile (zip_file);

			if (error != UNZ_OK)
			{
				// Either we're at the end or something went wrong.
				break;
			}
		}
	}

	return error;
}

int FS_ZipUnpackOneFile (unzFile zip_file,				// The zip file opened with FS_ZipUnpackOpenFile(..)
						  const char *filename_inzip,	// The name of the file to unpack inside the zip.
						  const char *destination_path, // The destination path where to extract the file to.
						  qbool case_sensitive,			// Should we look for the filename case sensitivly?
						  qbool keep_path,				// Should the path inside the zip be preserved when unpacking?
						  qbool overwrite,				// Overwrite any existing file with the same name when unpacking?
						  const char *password)			// The password to use when extracting the file.
{
	int	retval = UNZ_OK;

	if (filename_inzip == NULL || zip_file == NULL)
	{
		return UNZ_ERRNO;
	}

	// Locate the file.
	retval = unzLocateFile (zip_file, filename_inzip, case_sensitive);

	if (retval == UNZ_END_OF_LIST_OF_FILE || retval != UNZ_OK)
	{
		return retval;
	}

	// Unpack the file.
	FS_ZipUnpackCurrentFile (zip_file, destination_path, case_sensitive, keep_path, overwrite, password);

	return retval;
}

int FS_ZipUnpackCurrentFile (unzFile zip_file,
							  const char *destination_path,
							  qbool case_sensitive,
							  qbool keep_path,
							  qbool overwrite,
							  const char *password)
{
	int				error = UNZ_OK;
	void			*buf = NULL;
	unsigned int	size_buf = ZIP_WRITEBUFFERSIZE;
	char			filename[MAX_PATH_LENGTH];
	unz_file_info	file_info;

	// Nothing to extract from.
	if (zip_file == NULL)
	{
		return UNZ_ERRNO;
	}

	// Get the file info (including the filename).
	error = unzGetCurrentFileInfo (zip_file, &file_info, filename, sizeof(filename), NULL, 0, NULL, 0);

	if (error != UNZ_OK)
	{
		goto finish;
	}

	// Should the path in the zip file be preserved when extracting or not?
	if (!keep_path)
	{
		// Only keep the filename.
		strlcpy (filename, COM_SkipPath (filename), sizeof(filename));
	}

	//
	// Check if the file already exists and create the path if needed.
	//
	{
		char tmp_path[MAX_OSPATH];
		snprintf(&tmp_path[0], sizeof(tmp_path), "%s/%s", destination_path, filename);

		// Check if the file exists.
		if (COM_FileExists(tmp_path) && !overwrite) {
			error = UNZ_ERRNO;
			goto finish;
		}

		// Create the destination dir if it doesn't already exist.
		snprintf(&tmp_path[0], sizeof(tmp_path), "%s%s", destination_path, PATH_SEPARATOR);
		FS_CreatePath(tmp_path);

		// Create the relative path before extracting.
		if (keep_path) {
			snprintf(&tmp_path[0], sizeof(tmp_path), "%s%s%s", destination_path, PATH_SEPARATOR, filename);
			FS_CreatePath(tmp_path);
		}
	}

	//
	// Extract the file.
	//
	{
		#define	EXPECTED_BYTES_READ	1
		int	bytes_read	= 0;
		FILE *fout		= NULL;

		error = UNZ_OK;

		//
		// Open the zip file.
		//
		{
			error = unzOpenCurrentFilePassword (zip_file, password);

			// Failed opening the zip file.
			if (error != UNZ_OK)
			{
				goto finish;
			}
		}

		//
		// Open the destination file for writing.
		//
		{
			char tmp_path[MAX_OSPATH];
			snprintf(&tmp_path[0], sizeof(tmp_path), "%s/%s", destination_path, filename);
			fout = fopen(tmp_path, "wb");

			// Failure.
			if (fout == NULL)
			{
				error = UNZ_ERRNO;
				goto finish;
			}
		}

		//
		// Write the decompressed file to the destination.
		//
		buf = Q_malloc (size_buf);
		do
		{
			// Read the decompressed data from the zip file.
			bytes_read = unzReadCurrentFile (zip_file, buf, size_buf);

			if (bytes_read > 0)
			{
				// Write the decompressed data to the destination file.
				if (fwrite (buf, bytes_read, EXPECTED_BYTES_READ, fout) != EXPECTED_BYTES_READ)
				{
					// We failed to write the specified number of bytes.
					error = UNZ_ERRNO;
					fclose (fout);
					unzCloseCurrentFile (zip_file);
					goto finish;
				}
			}
		}
		while (bytes_read > 0);

		//
		// Close the zip file + destination file.
		//
		{
			if (fout)
			{
				fclose (fout);
			}

			unzCloseCurrentFile (zip_file);
		}

		// TODO : Change file date for the file.
	}

finish:
	Q_free (buf);

	return error;
}

// Gets the details about the file and save them in the sys_dirent struct.
static int FS_ZipGetDetails (unzFile zip_file, sys_dirent *ent)
{
	int error = UNZ_OK;
	char filename_inzip[MAX_PATH_LENGTH];
	unz_file_info unzip_fileinfo;

	error = unzGetCurrentFileInfo (zip_file,
		&unzip_fileinfo,						// File info.
		filename_inzip, sizeof(filename_inzip), // The files name will be copied to this.
		NULL, 0, NULL, 0);						// Extras + comment stuff. We don't care about this.

	if (error != UNZ_OK)
	{
		return error;
	}

	// Populate the directory entry object.
	FS_ZipMakeDirent (ent, filename_inzip, &unzip_fileinfo);

	return error;
}

int FS_ZipGetFirst (unzFile zip_file, sys_dirent *ent)
{
	int error = UNZ_OK;

	// Go to the first file in the zip.
	if ((error = unzGoToFirstFile (zip_file)) != UNZ_OK)
	{
		return error;
	}

	// Get details.
	if ((error = FS_ZipGetDetails(zip_file, ent)) != UNZ_OK)
	{
		return error;
	}

	return 1;
}

int FS_ZipGetNextFile (unzFile zip_file, sys_dirent *ent)
{
	int error = UNZ_OK;

	// Get the next file.
	error = unzGoToNextFile (zip_file);

	if (error == UNZ_END_OF_LIST_OF_FILE || error != UNZ_OK)
	{
		return error;
	}

	// Get details.
	if ((error = FS_ZipGetDetails(zip_file, ent)) != UNZ_OK)
	{
		return error;
	}

	return 1;
}

#endif // WITH_ZIP

//============================================================================

void FS_InitModuleFS (void)
{
	Cmd_AddCommand("fs_path", FS_Path_f);
	Cmd_AddCommand("fs_restart", FS_ReloadPackFiles_f);
	Cmd_AddCommand("fs_flush", FS_RefreshFSCache_f);
	Cmd_AddCommand("fs_dir", FS_Dir_f);
	Cmd_AddCommand("fs_locate", FS_Locate_f);
	Cmd_AddCommand("fs_search", FS_ListFiles_f);
#ifdef EZQUAKE_CMDLINE_PARAMS_H
	Cmd_AddCommand("fs_loadpak", FS_PakAdd_f);
	Cmd_AddCommand("fs_removepak", FS_PakRem_f);
	Cmd_AddCommand("fs_diff", FS_DiffFile_f);
	Cmd_AddLegacyCommand("loadpak", "fs_loadpak");
	Cmd_AddLegacyCommand("removepak", "fs_removepak");
	Cmd_AddLegacyCommand("path", "fs_path");
	Cmd_AddLegacyCommand("dir", "fs_dir");
	Cmd_AddLegacyCommand("locate", "fs_locate");
#else
	Cmd_AddCommand("path", FS_Path_f);
	Cmd_AddCommand("dir", FS_Dir_f);
	Cmd_AddCommand("locate", FS_Locate_f);
#endif

	Cvar_SetCurrentGroup(CVAR_GROUP_FILESYSTEM);
	Cvar_Register(&fs_cache);
#ifndef SERVERONLY
	Cvar_Register(&mod_loadmappackages);
	Cvar_Register(&fs_savegame_home);
#endif
	Cvar_ResetCurrentGroup();

	Com_Printf("Initialising quake VFS filesystem\n");
}


/******************************************************************************
 *     TODO:
 ****************************
 * 2) Need to check all the VFS-FIXME's
 * 		D-Kure: I have made comment on the ones I unsure of,
 * 		        others just need the time to do what the comment says.
 *
 * 3) Need to add Sys_EnumerateFiles for sys_mac.c
 * 		D-Kure: I have noooo idea what the mac eqivalent functions are.
 *
 * 4) Replace some of the functions (marked with VFS-XXX) with the ezquake equivlant
 * 		D-Kure: This functions seem to be in common.c and are marked
 * 		        FS_* instead of COM_*.
 *
 * 9) Renaming of lots of the COM_* functions to FS_*
 *
 ****************************
 *     No particular order
 ****************************
 *  - Add tar.gz support
 *  - Replace zipped/tar/tar.gz demo opening with VFS calls
 *
 *****************************************************************************/

static searchpath_t *FS_AddPathHandle(char *probablepath, searchpathfuncs_t *funcs, void *handle, qbool copyprotect, qbool istemporary, FS_Load_File_Types loadstuff)
{
	searchpath_t *search;

	search = (searchpath_t*)Q_malloc (sizeof(searchpath_t));
	search->mount = ++fs_mounts;
	search->copyprotected = copyprotect;
	search->istemporary = istemporary;
	search->handle = handle;
	search->funcs = funcs;

	search->next = fs_searchpaths;
	fs_searchpaths = search;

	filesystemchanged = true;

	//add any data files too
	if (loadstuff & FS_LOAD_FILE_PAK)
		FS_AddDataFiles(probablepath, search, "pak", &packfilefuncs);//q1/hl/h2/q2
	//pk2s never existed.
#ifdef WITH_ZIP
	if (loadstuff & FS_LOAD_FILE_PK3)
		FS_AddDataFiles(probablepath, search, "pk3", &zipfilefuncs);	//q3 + offspring
	if (loadstuff & FS_LOAD_FILE_PK4)
		FS_AddDataFiles(probablepath, search, "pk4", &zipfilefuncs);	//q4
	//we could easily add zip, but it's friendlier not to
#endif

#ifdef DOOMWADS
	if (loadstuff & FS_LOAD_FILE_DOOMWAD)
		FS_AddDataFiles(probablepath, search, "wad", &doomwadfilefuncs);	//q4
#endif
	if (loadstuff & FS_LOAD_FROM_PAKLST)
		FS_AddUserPaks(probablepath, search, loadstuff);

	return search;
}

/*
============
FS_Dir_f
============
*/
#define FS_DIR_HIDE_DIRECTORY 1
#define FS_DIR_HIDE_EXTENSION 2
#define FS_DIR_HIDE_SIZE      4

static int FS_Dir_List(char *name, int size, void *parm)
{
	char filename[MAX_QPATH];
	int options = (int)(intptr_t)parm;

	if (options & FS_DIR_HIDE_DIRECTORY) {
		name = COM_SkipPathWritable(name);
	}

	if (options & FS_DIR_HIDE_EXTENSION) {
		COM_StripExtension(name, filename, sizeof(filename));
		name = filename;
	}

	if (name && name[0]) {
		if (options & FS_DIR_HIDE_SIZE) {
			Com_Printf("%s\n", name);
		}
		else {
			Com_Printf("%s  (%i)\n", name, size);
		}
	}
	return 1;
}

void FS_Dir_f(void)
{
	char match[MAX_QPATH];
	int options = 0;

	if (Cmd_Argc() == 1) {
		Com_Printf("Usage: %s [directory [file_suffix [options]]]\n", Cmd_Argv(0));
		Com_Printf("Options: hideext, hidedir, hidesize\n");
		return;
	}

	strlcpy(match, Cmd_Argv(1), sizeof(match));

	if (Cmd_Argc() > 2 && Cmd_Argv(2)[0]) {
		strlcat(match, "/*.", sizeof(match));
		strlcat(match, Cmd_Argv(2), sizeof(match));
	}
	else {
		strlcat(match, "/*", sizeof(match));
	}

	if (Cmd_Argc() > 3) {
		int i;
		for (i = 3; i < Cmd_Argc(); ++i) {
			if (!strcmp(Cmd_Argv(i), "hidedir")) {
				options |= FS_DIR_HIDE_DIRECTORY;
			}
			else if (!strcmp(Cmd_Argv(i), "hideext")) {
				options |= FS_DIR_HIDE_EXTENSION;
			}
			else if (!strcmp(Cmd_Argv(i), "hidesize")) {
				options |= FS_DIR_HIDE_SIZE;
			}
		}
	}

	FS_EnumerateFiles(match, FS_Dir_List, (void*)(intptr_t)options);
}

/*
============
FS_Locate_f
============
*/
void FS_Locate_f (void)
{
	flocation_t loc;
	if (Cmd_Argc() != 2) {
		Com_Printf("Usage: %s filename\n", Cmd_Argv(0));
		return;
	}

	if (FS_FLocateFile(Cmd_Argv(1), FSLFRT_LENGTH, &loc)>=0)
	{
		if (!*loc.rawname)
		{
			Com_Printf("File is compressed inside ");
			loc.search->funcs->PrintPath(loc.search->handle);
		}
		else
		{
			Com_Printf("Inside %s\n", loc.rawname);
			loc.search->funcs->PrintPath(loc.search->handle);
		}
	}
	else
		Com_Printf("Not found\n");
}

void FS_IndexFile(char *name, void *lookup)
{
	fs_bucket_t *entry = FS_GetFileBucket(name);

	if (!entry) {
		entry = Q_malloc(sizeof(*entry));
		entry->flags = 0;
		Hash_AddInsensitive(filesystemhash, name, lookup, &entry->bucket);
		++fs_hash_files;
	}
	else {
		++fs_hash_dups;
		// On case-sensitive systems a different spelling may bypass a loose file
		// and resolve to an archive. Keep the original lookup priority intact.
		if (strcmp(entry->bucket.keystring, name)) {
			if (!fs_case_variants) {
				fs_case_variants = Hash_InitTable(64);
			}
			if (!Hash_Get(fs_case_variants, name)) {
				Hash_Add(fs_case_variants, name, lookup, NULL);
			}
		}
	}
	// A shadowed loose copy matters to overrides. Keep the normal winner.
	entry->flags |= fs_indexing_flags;
}

void FS_FlushFSHash(void)
{
	Hash_ShutdownTable(fs_case_variants);
	fs_case_variants = NULL;
	if (filesystemhash)
	{
		Hash_Flush(filesystemhash);
	}

	filesystemchanged = true;
}

static void FS_RefreshFSCache_f(void)
{
	filesystemchanged = true;
}

static void OnChange_fs_cache(cvar_t *var, char *value, qbool *cancel)
{
	if (!var->value && Q_atof(value)) {
		filesystemchanged = true;
	}
}

void FS_RebuildFSHash(void)
{
	searchpath_t	*search;
	if (!filesystemhash)
	{
		filesystemhash = Hash_InitTable(4096);
	}
	else
	{
		FS_FlushFSHash();
	}

	fs_hash_dups = 0;
	fs_hash_files = 0;

	// Mount deduplication ignores case. A different spelling can name
	// a separate directory, so probe any root without an exact mount.
	fs_unindexed_override_roots = (*com_gamedir ? FS_HAS_GAME_FILE : 0)
		| (*com_userdir ? FS_HAS_USER_FILE : 0)
		| (*com_homedir ? FS_HAS_HOME_FILE | FS_HAS_HOME_GAME_FILE : 0);
	for (search = fs_searchpaths ; search ; search = search->next)
	{
		fs_indexing_flags = FS_OverrideFlags(search);
		fs_unindexed_override_roots &= ~fs_indexing_flags;
		search->funcs->BuildHash(search->handle);
		fs_indexing_flags = 0;
	}

	filesystemchanged = false;

	Com_DPrintf("%i unique files, %i duplicates\n", fs_hash_files, fs_hash_dups);
}

// A directory handle is its path. Every archive handle starts with its filename.
static const char *FS_SearchPathName(const searchpath_t *path)
{
	return path->handle;
}

static qbool FS_RegularFile(const char *dir, const char *name)
{
	char file[MAX_OSPATH];
	struct stat st;

	return FS_FormatOSPath(file, sizeof(file), "%s/%s", dir, name) &&
		stat(file, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

/*
============
FS_LocateFile

Finds a file in the search path, optionally using the cache.
FSLF_ReturnType_e selects how the result is returned.
============
*/
static int FS_LocateFile(const char *filename, FSLF_ReturnType_e returntype, flocation_t *loc, qbool use_cache, qbool regular_only, const fs_bucket_t *known_entry)
{
	int             depth = 0;
	int             len;
	searchpath_t    *search;
#ifdef SERVERONLY
	char            cleanpath[MAX_OSPATH];
#endif
	void            *pf = NULL;

#ifdef SERVERONLY
	filename = FS_GetCleanPath(filename, cleanpath, sizeof(cleanpath));
	if (!filename) {
		goto fail;
	}
#endif

	if (known_entry) {
		pf = known_entry->bucket.data;
	}
	else if (use_cache && fs_cache.value) {
		if (filesystemchanged) {
			FS_RebuildFSHash();
		}
		pf = Hash_GetInsensitive(filesystemhash, filename);
		if (!pf) {
			goto fail;
		}
	}

	//
	// search through the path, one element at a time.
	//
	for (search = fs_searchpaths; search; search = search->next) {
		// Directory enumeration can include pipes. Avoid opening those during fs_search.
		qbool probe = !regular_only || search->funcs != &osfilefuncs ||
			((!pf || pf == search->handle) && FS_RegularFile(search->handle, filename));

		if (probe && search->funcs->FindFile(search->handle, loc, filename, pf)) {
			if (loc) {
				loc->search = search;
				len = loc->len;
			}
			else {
				len = 0;
			}

			goto out;
		}

		// The indexed directory may contain the name with different case.
		// Search the remaining paths using the original spelling.
		if (pf == search->handle && search->funcs == &osfilefuncs) {
			pf = NULL;
		}

		depth += (search->funcs == &osfilefuncs || returntype == FSLFRT_DEPTH_ANYPATH);
	}

fail:
	if (loc)
		loc->search = NULL;
	depth = 0x7fffffff; // NOTE: weird, we return it on fail in some cases, may cause mistakes by user.
	len = -1;

out:
	if (returntype == FSLFRT_IFFOUND) {
		return len != -1;
	}
	else if (returntype == FSLFRT_LENGTH) {
		return len;
	}
	else {
		return depth;
	}
}

int FS_FLocateFile(const char *filename, FSLF_ReturnType_e returntype, flocation_t *loc)
{
	return FS_LocateFile(filename, returntype, loc, true, false, NULL);
}

// True when the copy of filename that FS_GAME opens comes from the game
// directory, not from the base directories that every game shares.
qbool FS_FileInGameDir(const char *filename)
{
	flocation_t loc;
	searchpath_t *search;

	if (!FS_FLocateFile(filename, FSLFRT_IFFOUND, &loc)) {
		return false;
	}
	for (search = fs_searchpaths; search && search != fs_base_searchpaths; search = search->next) {
		if (search == loc.search) {
			return true;
		}
	}
	return false;
}

// True when the game directory was named with -game on the command line.
qbool FS_GameDirFromGameParm(void)
{
	return COM_CheckParm(FS_GAME_ARGUMENT) != 0;
}

#ifndef SERVERONLY
// A map package is a zip archive appended to a .bsp, mounted as the last search
// path so that installed files always win.

cvar_t mod_loadmappackages = { "mod_loadmappackages", "1" };

static searchpath_t *map_package;
static char map_package_bsp[MAX_QPATH];
// Cleared only by FS_MapPackage_Unmount, so a package closed any other way is
// still reported to the caller that drops data cached from it.
static qbool map_package_unreported;

qbool FS_MapPackage_IsHandle(const void *handle)
{
	return map_package && map_package->handle == handle;
}

// The tail is searched last and lies past the base paths, which FS_SetGamedir
// doesn't free.
static void FS_MapPackage_Link(void)
{
	searchpath_t **link = &fs_searchpaths;

	while (*link) {
		link = &(*link)->next;
	}
	*link = map_package;

	// a valid hash keeps the first provider of a name and a dirty one is
	// rebuilt in search path order, so either way the package comes last
	if (filesystemhash && !filesystemchanged) {
		map_package->funcs->BuildHash(map_package->handle);
	}
}

// The hash may point into the package's file table, so it is flushed as well.
static void FS_MapPackage_Unlink(void)
{
	searchpath_t **link = &fs_searchpaths;

	while (*link && *link != map_package) {
		link = &(*link)->next;
	}
	if (*link) {
		*link = map_package->next;
	}
	map_package->next = NULL;

	FS_FlushFSHash();
}

static void FS_MapPackage_Close(void)
{
	if (!map_package) {
		return;
	}

	FS_MapPackage_Unlink();
	map_package->funcs->ClosePath(map_package->handle);
	Q_free(map_package);
	map_package_bsp[0] = '\0';
}

#ifdef WITH_ZIP
// A zip archive ends with a 22-byte end of central directory record, so a map
// followed by no more than that carries no package.
#define ZIP_END_RECORD_SIZE 22

// The largest image the loaders take: 4096x4096 (IMAGE_MAX_DIMENSIONS) stored
// as uncompressed RGBA, plus 64 KiB of file headers.
#define MAP_PACKAGE_MAX_IMAGE_SIZE (4096 * 4096 * 4 + 65536)

// Models, .lit files and sounds are read whole into the hunk, where running out
// is fatal; a sixteenth of its 256 MiB default leaves room for the map.
// .loc files go to the heap but get the same cap.
#define MAP_PACKAGE_MAX_HUNK_FILE_SIZE (16 * 1024 * 1024)

static const char *map_package_image_exts[] = { "tga", "png", "jpg", "pcx", NULL };
static const char *map_package_model_exts[] = { "mdl", "md3", "spr", "bsp", NULL };

static int map_package_seen, map_package_accepted;

static qbool FS_MapPackage_HasExtension(const char *ext, const char **exts)
{
	for (; *exts; exts++) {
		if (!strcmp(ext, *exts)) {
			return true;
		}
	}
	return false;
}

static qbool FS_MapPackage_IsImagePath(const char *name)
{
	static const char *ui_dirs[] = { "charsets/", "wad/", "scoreboard/", "tracker/", "scrollbars/", "levelshots/", NULL };
	const char **dir;

	if (Q_has_prefix(name, "textures/")) {
		for (dir = ui_dirs; *dir; dir++) {
			if (Q_has_prefix(name + sizeof("textures/") - 1, *dir)) {
				return false;
			}
		}
		return true;
	}
	return Q_has_prefix(name, "gfx/env/");
}

static qbool FS_MapPackage_IsInstalled(const char *name, const char **exts)
{
	char path[MAX_QPATH];

	for (; *exts; exts++) {
		COM_StripExtension(name, path, sizeof(path));
		strlcat(path, ".", sizeof(path));
		strlcat(path, *exts, sizeof(path));
		if (FS_FLocateFile(path, FSLFRT_IFFOUND, NULL)) {
			return true;
		}
	}
	return false;
}

// Directly in maps/, the second of the places a .lit is looked for, so one
// installed under lits/ would be found only after the package's.
static qbool FS_MapPackage_IsLitPath(const char *name)
{
	if (!Q_has_prefix(name, "maps/") || strchr(name + 5, '/')) {
		return false;
	}
	return !FS_FLocateFile(va("lits/%s", name + 5), FSLFRT_IFFOUND, NULL);
}

// The server supplies the archive, so it may add map content only, and an image
// or model only where no format of it is installed, as the loaders take the
// first format they find. Must run before the package is linked.
static qbool FS_MapPackage_Accept(const char *name, unsigned long size)
{
	const char *ext;

	map_package_seen++;

	if (!FS_IsSafeRelativePath(name) || strchr(name, '\\')) {
		return false;
	}

	ext = COM_FileExtension(name);
	if (FS_MapPackage_HasExtension(ext, map_package_image_exts)) {
		if (size > MAP_PACKAGE_MAX_IMAGE_SIZE || !FS_MapPackage_IsImagePath(name) ||
			FS_MapPackage_IsInstalled(name, map_package_image_exts)) {
			return false;
		}
	}
	else if (size > MAP_PACKAGE_MAX_HUNK_FILE_SIZE) {
		return false;
	}
	else if (FS_MapPackage_HasExtension(ext, map_package_model_exts)) {
		if (!Q_has_prefix(name, strcmp(ext, "bsp") ? "progs/" : "maps/") ||
			FS_MapPackage_IsInstalled(name, map_package_model_exts)) {
			return false;
		}
	}
	else if (!strcmp(ext, "wav")) {
		if (!Q_has_prefix(name, "sound/")) {
			return false;
		}
	}
	else if (!strcmp(ext, "lit")) {
		if (!FS_MapPackage_IsLitPath(name)) {
			return false;
		}
	}
	else if (!strcmp(ext, "loc")) {
		if (!Q_has_prefix(name, "locs/")) {
			return false;
		}
	}
	// Particle sets and a skybox's wind settings, which are parsed and never
	// executed.
	else if (!strcmp(ext, "cfg")) {
		size_t len = strlen(name);
		qbool wind = Q_has_prefix(name, "gfx/env/") && len >= sizeof("_wind.cfg") - 1 &&
			!strcmp(name + len - (sizeof("_wind.cfg") - 1), "_wind.cfg");

		if (!wind && !Q_has_prefix(name, "particles/")) {
			return false;
		}
	}
	else {
		return false;
	}

	map_package_accepted++;
	return true;
}

// Opens the map as CM_OpenMap does. A map in a pk3 is skipped, as each seek in
// an entry inflates it again; an ordinary map costs one header read.
static void FS_MapPackage_Open(const char *bspname)
{
	searchpath_t *search;
	vfsfile_t *vf;
	void *handle;
	int end;

	if (!(vf = FS_OpenVFS(bspname, "rb", FS_GAME))) {
		return;
	}

	end = vf->seekingisabadplan ? -1 : Mod_BSPX_FindDataEnd(vf);
	if (end < 0 || VFS_GETLEN(vf) <= (int64_t)end + ZIP_END_RECORD_SIZE) {
		VFS_CLOSE(vf);
		return;
	}

	map_package_seen = map_package_accepted = 0;
	if (!(handle = FSZIP_LoadFromVFS(vf, bspname, FS_MapPackage_Accept))) {
		Com_DPrintf("%s: the data after the map is not a usable zip archive\n", bspname);
		VFS_CLOSE(vf);
		return;
	}

	Com_DPrintf("%s: mounting %d of %d map package entries\n", bspname, map_package_accepted, map_package_seen);
	if (!map_package_accepted) {
		zipfilefuncs.ClosePath(handle);
		return;
	}

	search = Q_calloc(1, sizeof(*search));
	search->funcs = &zipfilefuncs;
	search->handle = handle;
	search->copyprotected = true;
	search->istemporary = true;
	search->mount = ++fs_mounts;

	map_package = search;
	strlcpy(map_package_bsp, bspname, sizeof(map_package_bsp));
	map_package_unreported = true;
	FS_MapPackage_Link();
}
#endif // WITH_ZIP

// Mounts the package of bspname, if mod_loadmappackages is set, until
// FS_MapPackage_Unmount; a package of another map is closed first.
void FS_MapPackage_Mount(const char *bspname)
{
	if (map_package && !strcmp(map_package_bsp, bspname)) {
		return;
	}
	FS_MapPackage_Close();

#ifdef WITH_ZIP
	if (mod_loadmappackages.integer) {
		FS_MapPackage_Open(bspname);
	}
#endif
}

// Returns true if a package has been mounted since the last call that returned
// true, mounted still or not: data read from it may be cached by name.
qbool FS_MapPackage_Unmount(void)
{
	qbool unreported = map_package_unreported;

	FS_MapPackage_Close();
	map_package_unreported = false;

	return unreported;
}
#endif // !SERVERONLY

#ifdef WITH_ZIP
typedef struct {
	unsigned char ident1;
	unsigned char ident2;
	unsigned char cm;
	unsigned char flags;
	unsigned int mtime;
	unsigned char xflags;
	unsigned char os;
} gzheader_t;
#define sizeofgzheader_t 10

#define	GZ_FTEXT	1
#define	GZ_FHCRC	2
#define GZ_FEXTRA	4
#define GZ_FNAME	8
#define GZ_FCOMMENT	16
#define GZ_RESERVED (32|64|128)

#include <zlib.h>

vfsfile_t *FS_DecompressGZip(vfsfile_t *infile, gzheader_t *header)
{
	char inchar;
	unsigned short inshort;
	vfsfile_t *temp;
	vfserrno_t err;

	if (header->flags & GZ_RESERVED)
	{	//reserved bits should be 0
		//this is probably static, so it's not a gz. doh.
		VFS_SEEK(infile, 0, SEEK_SET);
		return infile;
	}

	if (header->flags & GZ_FEXTRA)
	{
		VFS_READ(infile, &inshort, sizeof(inshort), &err);
		inshort = LittleShort(inshort);
		VFS_SEEK(infile, inshort, SEEK_CUR);
	}

	if (header->flags & GZ_FNAME)
	{
		Com_Printf("gzipped file name: ");
		do {
			if (VFS_READ(infile, &inchar, sizeof(inchar), &err) != 1)
				break;
			Com_Printf("%c", inchar);
		} while(inchar);
		Com_Printf("\n");
	}

	if (header->flags & GZ_FCOMMENT)
	{
		Com_Printf("gzipped file comment: ");
		do {
			if (VFS_READ(infile, &inchar, sizeof(inchar), &err) != 1)
				break;
			Com_Printf("%c", inchar);
		} while(inchar);
		Com_Printf("\n");
	}

	if (header->flags & GZ_FHCRC)
	{
		VFS_READ(infile, &inshort, sizeof(inshort), &err);
	}



	temp = FS_OpenTemp();
	if (!temp)
	{
		VFS_SEEK(infile, 0, SEEK_SET);	//doh
		return infile;
	}


	{
		Bytef inbuffer[16384];
		Bytef outbuffer[16384];
		int ret;

		z_stream strm = {
			inbuffer,
			0,
			0,

			outbuffer,
			sizeof(outbuffer),
			0,

			NULL,
			NULL,

			NULL,
			NULL,
			NULL,

			Z_UNKNOWN,
			0,
			0
		};

		strm.avail_in = VFS_READ(infile, inbuffer, sizeof(inbuffer), &err);
		strm.next_in = inbuffer;

		inflateInit2(&strm, -MAX_WBITS);

		while ((ret=inflate(&strm, Z_SYNC_FLUSH)) != Z_STREAM_END)
		{
			if (strm.avail_in == 0 || strm.avail_out == 0)
			{
				if (strm.avail_in == 0)
				{
					strm.avail_in = VFS_READ(infile, inbuffer, sizeof(inbuffer), &err);
					strm.next_in = inbuffer;
				}

				if (strm.avail_out == 0)
				{
					strm.next_out = outbuffer;
					VFS_WRITE(temp, outbuffer, strm.total_out);
					strm.total_out = 0;
					strm.avail_out = sizeof(outbuffer);
				}
				continue;
			}

			//doh, it terminated for no reason
			inflateEnd(&strm);
			if (ret != Z_STREAM_END)
			{
				Com_Printf("Couldn't decompress gz file\n");
				VFS_CLOSE(temp);
				VFS_CLOSE(infile);
				return NULL;
			}
		}
		//we got to the end
		VFS_WRITE(temp, outbuffer, strm.total_out);

		inflateEnd(&strm);

		VFS_SEEK(temp, 0, SEEK_SET);
	}
	VFS_CLOSE(infile);

	return temp;
}
#endif

vfsfile_t *VFS_Filter(const char *filename, vfsfile_t *handle)
{
#ifdef WITH_ZIP
	vfserrno_t err;
	char *ext;

	if (!handle || handle->WriteBytes || handle->seekingisabadplan)	//only on readonly files
		return handle;

	ext = COM_FileExtension(filename);
	if (!strcasecmp(ext, "gz"))
	{
		gzheader_t gzh;
		if (VFS_READ(handle, &gzh, sizeofgzheader_t, &err) == sizeofgzheader_t)
		{
			if (gzh.ident1 == 0x1f && gzh.ident2 == 0x8b && gzh.cm == 8)
			{	//it'll do
				return FS_DecompressGZip(handle, &gzh);
			}
		}
		VFS_SEEK(handle, 0, SEEK_SET);
	}
#endif
	return handle;
}

static void FS_CreatePathRelative(const char *pname, int relativeto)
{
	char fullname[MAX_OSPATH];
	switch (relativeto)
	{
	case FS_NONE_OS:
		snprintf(fullname, sizeof(fullname), "%s", pname);
		break;

	case FS_GAME_OS:
#ifdef SERVERONLY
		// FS_OpenGameOS creates parent directories after validating the path.
		return;
#else
		snprintf(fullname, sizeof(fullname), "%s/%s", com_gamedir, pname);
		break;
#endif

/*	case FS_SKINS:
		if (*com_homedir)
			snprintf(fullname, sizeof(fullname), "%s/qw/skins/%s", com_homedir, pname);
		else
			snprintf(fullname, sizeof(fullname), "%sqw/skins/%s", com_basedir, pname);
		break;
	case FS_CONFIGONLY:
		if (*com_homedir)
			snprintf(fullname, sizeof(fullname), "%s/fte/%s", com_homedir, pname);
		else
			snprintf(fullname, sizeof(fullname), "%sfte/%s", com_basedir, pname);
		break;*/
	default:
		Sys_Error("FS_CreatePathRelative: Bad relative path (%i)", relativeto);
		break;
	}
	FS_CreatePath(fullname);
}

// Compile this part of code for all wildcard searching
// for pak files to be opened

typedef struct {
	searchpathfuncs_t *funcs;
	searchpath_t *parentpath;
	char *parentdesc;
} wildpaks_t;

static int FS_AddWildDataFiles (char *descriptor, int size, void *vparam)
{
	wildpaks_t *param = vparam;
	vfsfile_t *vfs;
	searchpathfuncs_t *funcs = param->funcs;
	searchpath_t	*search;
	void 			*pak;
	char			pakfile[MAX_OSPATH];
	flocation_t loc = {0};

	snprintf (pakfile, sizeof (pakfile), "%s%s", param->parentdesc, descriptor);

	// Include the parent so a truncated nested descriptor cannot alias it.
	// Older mounts may have case-distinct paths with their own archives.
	for (search = fs_searchpaths; search && search != param->parentpath->next; search = search->next)
	{
		if (search->funcs == funcs && !strcasecmp(FS_SearchPathName(search), pakfile))
			return true;
	}

	search = param->parentpath;

	if (!search->funcs->FindFile(search->handle, &loc, descriptor, NULL))
		return true;	//not found..
	vfs = search->funcs->OpenVFS(search->handle, &loc, "rb");
	if (!vfs)
		return true;
	pak = funcs->OpenNew (vfs, pakfile);
	if (!pak) {
		VFS_CLOSE(vfs);
		return true;
	}

	snprintf (pakfile, sizeof (pakfile), "%s%s/", param->parentdesc, descriptor);
	FS_AddPathHandle(pakfile, funcs, pak, true, false, FS_LOAD_FILE_ALL);

	return true;
}

static void FS_AddDataFiles(char *pathto, searchpath_t *parent, char *extension, searchpathfuncs_t *funcs)
{
	int				i;
	char			pakfile[MAX_OSPATH];
	wildpaks_t wp;
	FILE *pak_lst;

	for (i = 0; ; i++)
	{
		// try lower-case first
		snprintf (pakfile, sizeof(pakfile), "pak%i.%s", i, extension);
		if (FS_AddPak(pathto, pakfile, parent, funcs)) {
			// originals might be PAK0.PAK, try again
			Q_strupr(pakfile);
			if (FS_AddPak(pathto, pakfile, parent, funcs)) {
				break;
			}
		}
	}

	/* VFS-FIXME: Sure there is a better way to do this.... */
	snprintf (pakfile, sizeof (pakfile), "%s/pak.lst", pathto);
	pak_lst = fopen(pakfile, "r");
	if (!pak_lst) {
		snprintf (pakfile, sizeof (pakfile), "*.%s", extension);
		wp.funcs = funcs;
		wp.parentdesc = pathto;
		wp.parentpath = parent;
		parent->funcs->EnumerateFiles(parent->handle, pakfile, FS_AddWildDataFiles, &wp);
	} else {
		fclose(pak_lst);
	}
}

/*
================
FS_AddGameDirectory

Sets com_gamedir, adds the directory to the head of the path,
then loads and adds pak1.pak pak2.pak ...
================
*/
void FS_AddGameDirectory (char *dir, FS_Load_File_Types loadstuff)
{
	char *p;

	if ((p = strrchr(dir, '/')) != NULL)
		strlcpy (com_gamedirfile, ++p, sizeof (com_gamedirfile));
	else
		strlcpy (com_gamedirfile, dir, sizeof (com_gamedirfile));

	if (com_gamedir != dir) strlcpy (com_gamedir, dir, sizeof (com_gamedir));

	FS_AddGameSearchPath(dir, loadstuff);
}

static void FS_AddGameSearchPath(const char *dir, FS_Load_File_Types loadstuff)
{
	searchpath_t *search;

	for (search = fs_searchpaths; search; search = search->next)
	{
		if (search->funcs != &osfilefuncs)
			continue;

		if (!strcasecmp(search->handle, dir))
			return; //already loaded (base paths?)
	}

	FS_MountDirectory(dir, loadstuff);
}

/*
================
FS_ReloadPackFiles
================

Called when the client has downloaded a new pak/pk3 file
*/
void FS_ReloadPackFilesFlags(FS_Load_File_Types reloadflags)
{
	searchpath_t	*oldpaths;
	searchpath_t	*oldbase;
	searchpath_t	*next;
	searchpath_t	*reversed = NULL;

#ifndef SERVERONLY
	if (cls.state)
	{
		qbool local_server = com_serveractive;

#ifndef CLIENTONLY
		// ending the game shuts a local server down, leaving nothing to
		// reconnect to: start its map again, which runs after the reload
		if (local_server) {
			Cbuf_AddText(va("map \"%s\"\n", sv.mapname));
		}
#endif
		CL_Disconnect_f();
		if (!local_server) {
			CL_Reconnect_f();
		}
	}
#endif

#ifndef SERVERONLY
	// the client may still hold the map the package belongs to, so it is kept
	// out of the paths rebuilt here and appended to them again afterwards
	if (map_package) {
		FS_MapPackage_Unlink();
	}
#endif

	FS_FlushFSHash();

	oldpaths = fs_searchpaths;
	fs_searchpaths = NULL;
	oldbase = fs_base_searchpaths;
	fs_base_searchpaths = NULL;

	// New paths are prepended, so rebuild from lowest to highest priority.
	while (oldpaths) {
		next = oldpaths->next;
		oldpaths->next = reversed;
		reversed = oldpaths;
		oldpaths = next;
	}
	oldpaths = reversed;

	while (oldpaths) {
		next = oldpaths->next;

		if (oldpaths->funcs == &osfilefuncs) {
			// Replay accepted mounts in order. Deduplicating again can drop
			// an explicit user directory whose name differs only in case.
			FS_MountDirectory(oldpaths->handle, reloadflags);
		}
		// The last base path must already be in the rebuilt list.
		if (oldbase == oldpaths) {
			fs_base_searchpaths = fs_searchpaths;
		}

		oldpaths->funcs->ClosePath(oldpaths->handle);
		Q_free(oldpaths);
		oldpaths = next;
	}

	if (!fs_base_searchpaths)
		fs_base_searchpaths = fs_searchpaths;

#ifndef SERVERONLY
	if (map_package) {
		FS_MapPackage_Link();
	}
#endif
}

void FS_UnloadPackFiles(void)
{
	FS_ReloadPackFilesFlags(FS_LOAD_NONE);
}

void FS_ReloadPackFiles(void)
{
	FS_ReloadPackFilesFlags(FS_LOAD_FILE_ALL);
}

void FS_ReloadPackFiles_f(void)
{
	if (Cmd_Argc() > 2) {
		Com_Printf("Usage: %s [reload flags]\n", Cmd_Argv(0));
		return;
	}
	if (atoi(Cmd_Argv(1))) {
		FS_ReloadPackFilesFlags(atoi(Cmd_Argv(1)));
	}
	else {
		FS_ReloadPackFilesFlags(FS_LOAD_FILE_ALL);
	}
	FS_Path_f();
}

typedef struct {
	searchpath_t *path;
	const char *query;
	const char *normalized_query;
	hashtable_t *matches;
} fs_search_source_t;

typedef struct {
	fs_search_source_t *sources;
	int count;
} fs_search_t;

static qbool FS_IsSearchPath(const char *name)
{
	// POSIX clients can open names containing a colon.
#ifdef SERVERONLY
	if (strchr(name, ':')) {
		return false;
	}
#endif
	return FS_HasSafePathComponents(name) && !FS_HasAmbiguousWindowsPath(name);
}

static const char *FS_SearchRelativePath(const char *path, const char *root)
{
	size_t len = strlen(root);

	if (!len || strncmp(path, root, len)) {
		return NULL;
	}
	if (!path[len]) {
		return ".";
	}
	if (path[len] != '/' || !FS_IsSearchPath(path + len + 1)) {
		return NULL;
	}
	return path + len + 1;
}

// The game index drops shadowed copies. Visit each archive once per command
// rather than performing a linear scan for each matching file.
static int FS_SearchArchiveFile(char *name, int size, void *data)
{
	fs_search_source_t *source = data;

	if (strstri(name, source->query) || (source->normalized_query && strstri(name, source->normalized_query))) {
		if (!source->matches) {
			source->matches = Hash_InitTable(256);
		}
		Hash_AddInsensitive(source->matches, name, source->path, NULL);
	}
	return true;
}

static void FS_PrintSearchSource(const char *path, qbool active)
{
	const char *base = FS_SearchRelativePath(path, com_basedir);
	const char *home = FS_SearchRelativePath(path, com_homedir);
	const char *prefix = "";

	// Prefer the more specific nested root.
	if (home && (!base || strlen(com_homedir) > strlen(com_basedir))) {
		prefix = "[home] ";
		path = home;
	}
	else if (base) {
		prefix = "[base] ";
		path = base;
	}

	if (!active) {
		Com_Printf("    %s%s\n", prefix, path);
		return;
	}
#ifdef SERVERONLY
	Com_Printf("  * %s%s\n", prefix, path);
#else
	// Only the marker uses color codes. Print the path literally.
	Print_flags[Print_current] &= ~PR_LITERAL;
	Com_Printf("  &c0f0*&r ");
	Print_flags[Print_current] |= PR_LITERAL;
	Com_Printf("%s%s\n", prefix, path);
#endif
}

#ifndef SERVERONLY
static qbool FS_SearchUsesOverride(const char *name)
{
	const char *extension = COM_FileExtension(name);

	return !strcasecmp(name, "crosshairs/crosshair.txt") || !strcasecmp(extension, "link") || R_IsImageExtension(extension);
}
#endif

// Compare path spellings exactly. QW and qw can be distinct directories.
static qbool FS_DirectoryListed(const char *const *dirs, int count, const char *dir)
{
	int i;

	for (i = 0; i < count; ++i) {
		if (!strcmp(dirs[i], dir)) {
			return true;
		}
	}
	return false;
}

// Only probe regular files. Opening a pipe here could block the console.
static qbool FS_SearchReadable(const char *dir, const char *name)
{
	return FS_RegularFile(dir, name) && osfilefuncs.FindFile((void *)dir, NULL, name, NULL);
}

static void FS_PrintSearchHeader(const char *name, qbool first)
{
	if (first) {
		if (*com_basedir) {
			Com_Printf("[base] %s\n", com_basedir);
		}
		if (*com_homedir && strcmp(com_basedir, com_homedir)) {
			Com_Printf("[home] %s\n", com_homedir);
		}
	}
	Com_Printf("%s\n", name);
}

static qbool FS_PrintSearchMatch(const char *name, const fs_search_t *search, qbool first)
{
	const fs_bucket_t *entry = NULL;
	qbool use_cache = true;
	const char *lookup = name;
	char *normalized = NULL;
	fs_override_dirs_t overrides;
	const char *selected = NULL;
	int i;

	if (!FS_IsSearchPath(name)) {
		return false;
	}
	overrides.count = 0;
#ifndef SERVERONLY
	// Keep the spelling from the index for display, but look up image paths
	// with the same separators as FS_OpenVFS. A pack can contain backslashes.
	normalized = FS_CopyPathWithForwardSlashes(name);
	if (FS_SearchUsesOverride(normalized ? normalized : name) && !FS_UnsafeFilename(name)) {
		unsigned int mask;

		lookup = normalized ? normalized : name;
		mask = FS_OverrideMask(lookup, &use_cache, &entry);
		FS_OverrideDirectories(mask, &overrides);
		for (i = 0; i < overrides.count; ++i) {
			const char *dir = overrides.dirs[i];
			qbool active = !selected;

			if (FS_DirectoryListed(overrides.dirs, i, dir) || !FS_SearchReadable(dir, lookup)) {
				continue;
			}
			if (active) {
				FS_PrintSearchHeader(name, first);
				selected = dir;
			}
			FS_PrintSearchSource(dir, active);
		}
	}
#endif
	if (!selected) {
		flocation_t loc;

		if (FS_LocateFile(lookup, FSLFRT_LENGTH, &loc, use_cache, true, entry) < 0) {
			Q_free(normalized);
			return false;
		}
		selected = FS_SearchPathName(loc.search);
		FS_PrintSearchHeader(name, first);
		FS_PrintSearchSource(selected, true);
	}
	// List the remaining sources in the normal game search order.
	for (i = 0; i < search->count; ++i) {
		const fs_search_source_t *source = &search->sources[i];
		const searchpath_t *path = source->path;

		if (!strcmp(FS_SearchPathName(path), selected)) {
			continue;
		}
		if (path->funcs == &osfilefuncs) {
			if (FS_DirectoryListed(overrides.dirs, overrides.count, path->handle) || !FS_SearchReadable(path->handle, lookup)) {
				continue;
			}
		}
		else if (!source->matches || !Hash_GetInsensitive(source->matches, lookup)) {
			continue;
		}
		FS_PrintSearchSource(FS_SearchPathName(path), false);
	}
	Q_free(normalized);
	return true;
}

static qbool FS_SearchNames(const hashtable_t *names, const char *query, const fs_search_t *search, qbool found)
{
	int i;

	for (i = 0; i < names->numbuckets; ++i) {
		const bucket_t *entry;

		for (entry = names->bucket[i]; entry; entry = entry->next) {
			if (strstri(entry->keystring, query)) {
				found |= FS_PrintSearchMatch(entry->keystring, search, !found);
			}
		}
	}
	return found;
}

void FS_ListFiles_f(void)
{
	const char *query = Cmd_Argv(1);
	fs_search_t search;
	char *normalized_query;
	searchpath_t *path;
	unsigned flags = Print_flags[Print_current];
	qbool found;
	int i;

	if (Cmd_Argc() != 2 || !*query) {
		Com_Printf("Usage: fs_search <text>\nSearch file names and paths ignoring case. The selected source comes first, marked with *.\n");
#ifndef SERVERONLY
		Com_Printf("Images, image links, skins and crosshairs/crosshair.txt prefer loose files.\n");
#endif
		return;
	}
	if (!fs_cache.value) {
		Com_Printf("Can't search, fs_cache must be turned on\n");
		return;
	}
	if (filesystemchanged) {
		FS_RebuildFSHash();
	}

	search.count = 0;
	for (path = fs_searchpaths; path; path = path->next) {
		++search.count;
	}
	search.sources = Q_calloc(search.count, sizeof(*search.sources));
	normalized_query = FS_CopyPathWithForwardSlashes(query);
	search.count = 0;
	for (path = fs_searchpaths; path; path = path->next) {
		fs_search_source_t *source;

		// The profile can mount the game directory and its packs a second time.
		for (i = 0; i < search.count; ++i) {
			if (!strcmp(FS_SearchPathName(search.sources[i].path), FS_SearchPathName(path))) {
				break;
			}
		}
		if (i < search.count) {
			continue;
		}
		source = &search.sources[search.count++];
		source->path = path;
		source->query = query;
		source->normalized_query = normalized_query;
		if (path->funcs != &osfilefuncs) {
			path->funcs->EnumerateFiles(path->handle, "*", FS_SearchArchiveFile, source);
		}
	}

	// Do not run console triggers while borrowing the query and the index.
	Print_flags[Print_current] |= PR_TR_SKIP | PR_NORESET | PR_LITERAL;
	found = FS_SearchNames(filesystemhash, query, &search, false);
	if (fs_case_variants) {
		found = FS_SearchNames(fs_case_variants, query, &search, found);
	}
	if (!found) {
		Com_Printf("No matches for \"%s\"\n", query);
	}
	Print_flags[Print_current] = flags;
	for (i = 0; i < search.count; ++i) {
		Hash_ShutdownTable(search.sources[i].matches);
	}
	Q_free(search.sources);
	Q_free(normalized_query);
}

void FS_EnumerateFiles (char *match, int (*func)(char *, int, void *), void *parm)
{
	searchpath_t *search;
	for (search = fs_searchpaths; search ; search = search->next)
		if (!search->funcs->EnumerateFiles (search->handle, match, func, parm)) // is the element a pak file?
			break;
}

#ifdef EZQUAKE_CMDLINE_PARAMS_H
// DEBUG FUNCTION
// ===============
// FS_DiffFile_f
// ===============
// Premitive compare of two files
// This allows verifing of the VFS
// just use at a quake conosle fs_diff <file1> <file2>
// where file1 is a OS based file & file2 is a file
// placed in a zip, gzip, pak, pk3 etc
static void FS_DiffFile_f(void)
{
	char buf1[CHUNK], buf2[CHUNK];
	char *filename1, *filename2;
	vfsfile_t *file1, *file2;
	vfserrno_t err1, err2;
	int differences = 0;
	int bytes_read1, bytes_read2, bytes_total = 0;

	if (Cmd_Argc() != 3) {
		Com_Printf("Usage: %s filename1 filename2\n", Cmd_Argv(0));
		return;
	}

	filename1 = Cmd_Argv(1);
	filename2 = Cmd_Argv(2);

	file1 = FS_OpenVFS(filename1, "rb", FS_NONE_OS);
	if (file1 == NULL) {
		Com_Printf("Unable to open %s\n", filename1);
		return;
	}
	file2 = FS_OpenVFS(filename2, "rb", FS_NONE_OS);
	if (file2 == NULL) {
		Com_Printf("Unable to open %s\n", filename2);
		return;
	}

	do {
		int i;
		bytes_read1 = VFS_READ(file1, buf1, sizeof(buf1), &err1);
		bytes_read2 = VFS_READ(file2, buf2, sizeof(buf2), &err2);

		if (bytes_read1 != bytes_read2) {
			Com_Printf("%s: Filesizes seem different, assuming files differ\n", Cmd_Argv(0));
			differences = 1;
			goto end;
		}

		/* Check the bytes read */
		for (i = 0; i < bytes_read1; i++, bytes_total++) {
			if (buf1[i] != buf2[i]) {
				differences = 1;
				goto end;
			}
		}
	} while (err1 != VFSERR_EOF && err2 != VFSERR_EOF);

	if (err1 != err2) {
		differences = 1;
	}

end:
	if (!differences) {
		Com_Printf("%s & %s match\n", filename1, filename2);
	} else {
		Com_Printf("%s & %s differ on byte %d\n", filename1, filename2, bytes_total);
	}
	VFS_CLOSE(file1);
	VFS_CLOSE(file2);
}

#endif

#ifdef SERVERONLY
/*
================
FS_GetCleanPath

================
*/
static const char *FS_GetCleanPath(const char *pattern, char *outbuf, int outlen)
{
	if (strchr(pattern, '\\')) {
		if (strlcpy(outbuf, pattern, outlen) >= (size_t)outlen) {
			return NULL;
		}
		Con_Printf("Warning: \\ characters in filename %s\n", pattern);
		FS_NormalizeSlashes(outbuf);
		pattern = outbuf;
	}

	if (*pattern == '/' || strstr(pattern, "..") || strstr(pattern, ":"))
		Con_Printf("Error: absolute path in filename %s\n", pattern);
	else
		return pattern;

	return NULL;
}
#endif

/*
===========
FS_UnsafeFilename

Returns true if user-specified path is unsafe
===========
*/
qbool FS_UnsafeFilename(const char* fileName)
{
	return !fileName ||
		!*fileName || // invalid name.
		fileName[1] == ':' ||	// dos filename absolute path specified - reject.
		*fileName == '\\' ||
		*fileName == '/' ||	// absolute path was given - reject.
		strstr(fileName, "..");
}

/* Win32 can open a different name after trimming path components or parsing an NTFS stream. */
qbool FS_HasAmbiguousWindowsPath(const char* name)
{
#ifdef _WIN32
	while (*name) {
		size_t length = strcspn(name, "/\\:");
		const char* end = name + length;

		if (*end == ':' || (length && end[-1] == ' ') || (length > 1 && end[-1] == '.')) {
			return true;
		}
		if (!*end) {
			break;
		}
		name = end + 1;
	}
#else
	(void)name;
#endif
	return false;
}

// True if path can't leave the directory it is resolved against: no leading
// separator, no ':', and no empty, "." or ".." component between '/' or '\'.
qbool FS_IsSafeRelativePath(const char *path)
{
	return !strchr(path, ':') && FS_HasSafePathComponents(path);
}

static qbool FS_HasSafePathComponents(const char *path)
{
	const char *segment = path;
	for (;;) {
		size_t len;
		const char *slash = strpbrk(segment, "/\\");

		len = slash ? (size_t)(slash - segment) : strlen(segment);
		if (!len || (len == 1 && segment[0] == '.') ||
			(len == 2 && segment[0] == '.' && segment[1] == '.')) {
			return false;
		}

		if (!slash) {
			break;
		}
		segment = slash + 1;
	}

	return true;
}

void FS_Shutdown(void)
{
	searchpath_t* path;
	searchpath_t* next;

#ifndef SERVERONLY
	FS_MapPackage_Close();
#endif

	Hash_ShutdownTable(fs_case_variants);
	fs_case_variants = NULL;
	Hash_ShutdownTable(filesystemhash);
	filesystemhash = NULL;

	for (path = fs_searchpaths; path; path = next) {
		path->funcs->ClosePath(path->handle);
		next = path->next;
		Q_free(path);
	}

	fs_base_searchpaths = fs_searchpaths = NULL;
	filesystemchanged = true;
}

#ifndef SERVERONLY
void FS_SaveGameDirectory(char* buffer, int buffer_size)
{
	if (fs_savegame_home.integer) {
		snprintf(buffer, buffer_size, "%s/%s/save/", com_homedir, com_gamedirfile);
	}
	else {
		snprintf(buffer, buffer_size, "%s/save/", com_gamedir);
	}
}
#endif
