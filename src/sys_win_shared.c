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
*/
// Windows filesystem and dynamic library helpers.

#include "common.h"
#include <direct.h>
#include <errno.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <shlobj.h>

uint64_t Sys_TimestampMilliseconds(void)
{
	FILETIME time;
	ULARGE_INTEGER ticks;

	GetSystemTimeAsFileTime(&time);
	ticks.LowPart = time.dwLowDateTime;
	ticks.HighPart = time.dwHighDateTime;

	return (ticks.QuadPart - 116444736000000000ULL) / 10000ULL;
}

void Sys_mkdir (const char *path)
{
	_mkdir (path);
}

int Sys_remove (char *path)
{
	return remove(path);
}

FILE *Sys_FOpenRegular(const char *path)
{
	FILE *file = NULL;
	struct _stat st;
	int fd;

	// Reject device and pipe paths before a CRT open can wait for them.
	if (_stat(path, &st))
		return NULL;
	if ((st.st_mode & _S_IFMT) != _S_IFREG) {
		errno = EINVAL;
		return NULL;
	}
	fd = _open(path, _O_RDONLY | _O_BINARY | _O_NOINHERIT);
	if (fd < 0) {
		return NULL;
	}
	if (_fstat(fd, &st) == 0) {
		if ((st.st_mode & _S_IFMT) == _S_IFREG)
			file = _fdopen(fd, "rb");
		else
			errno = EINVAL;
	}
	if (!file) {
		int error = errno;

		_close(fd);
		errno = error;
	}
	return file;
}

FILE *Sys_FOpenExclusive(const char *path)
{
	// Legacy MSVCRT does not support the exclusive "x" mode in fopen.
	int fd = _open(path, _O_WRONLY | _O_BINARY | _O_CREAT | _O_EXCL, _S_IREAD | _S_IWRITE);
	FILE *file;

	if (fd < 0) {
		return NULL;
	}
	file = _fdopen(fd, "wb");
	if (!file) {
		int error = errno;
		_close(fd);
		_unlink(path);
		errno = error;
	}
	return file;
}

int Sys_RenameNoReplace(const char *source, const char *destination)
{
	DWORD error;

	if (MoveFileA(source, destination)) {
		return 0;
	}
	error = GetLastError();
	return (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) ? EEXIST : EIO;
}

int Sys_rmdir (const char *path)
{
	return _rmdir(path);
}

// D-Kure: This is added for FTE vfs
int Sys_EnumerateFiles (char *gpath, char *match, int (*func)(char *, int, void *), void *parm)
{
	HANDLE r;
	WIN32_FIND_DATA fd;
	char apath[MAX_OSPATH];
	char apath2[MAX_OSPATH];
	char file[MAX_OSPATH];
	char *s;
	int go;
	if (!gpath)
		return 0;

	snprintf(apath, sizeof(apath), "%s/%s", gpath, match);
	for (s = apath+strlen(apath)-1; s> apath; s--)
	{
		if (*s == '/')
			break;
	}
	*s = '\0';

	// This is what we ask windows for.
	snprintf(file, sizeof(file), "%s/*.*", apath);

	// Keep the directory from match so the callback receives paths relative to gpath.
	strlcpy(apath2, match, sizeof(apath));
	match = s+1;
	for (s = apath2+strlen(apath2)-1; s> apath2; s--)
	{
		if (*s == '/')
			break;
	}
	*s = '\0';
	if (s != apath2)
		strlcat (apath2, "/", sizeof (apath2));

	r = FindFirstFile(file, &fd);
	if (r == INVALID_HANDLE_VALUE) {
		DWORD error = GetLastError();
		return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? true : SYS_ENUM_INCOMPLETE;
	}
	go = true;
	do
	{
		if (*fd.cFileName == '.');  // Don't ever find files with a name starting with '.'
		else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)    //is a directory
		{
			if (wildcmp(match, fd.cFileName))
			{
				snprintf(file, sizeof(file), "%s%s/", apath2, fd.cFileName);
				go = func(file, fd.nFileSizeLow, parm);
			}
		}
		else
		{
			if (wildcmp(match, fd.cFileName))
			{
				snprintf(file, sizeof(file), "%s%s", apath2, fd.cFileName);
				go = func(file, fd.nFileSizeLow, parm);
			}
		}
	}
	while (go && FindNextFile(r, &fd));
	if (go && GetLastError() != ERROR_NO_MORE_FILES) {
		go = SYS_ENUM_INCOMPLETE;
	}
	FindClose(r);

	return go;
}

struct sys_dir_s {
	HANDLE handle;
	WIN32_FIND_DATAA data;
	qbool first;
};

int Sys_DirOpen(const char *path, sys_dir_t **out)
{
	char pattern[MAX_PATH], absolute[MAX_PATH];
	DWORD length;
	size_t len = strlen(path);
	const char *last;
	HANDLE handle;
	WIN32_FIND_DATAA data;

	*out = NULL;
	if (!len) {
		return 0;
	}
	// A backslash byte can also end a multibyte character.
	last = CharPrevExA((WORD)GetACP(), path, path + len, 0);
	if (!FS_FormatOSPath(pattern, sizeof(pattern), "%s%s", path,
		*last == '/' || *last == '\\' ? "*" : "/*")) {
		return -1;
	}
	// Win32 may report a missing directory for a search mask that is
	// too long once resolved against the current directory.
	length = GetFullPathNameA(pattern, sizeof(absolute), absolute, NULL);
	if (!length || length >= sizeof(absolute)) {
		return -1;
	}
	handle = FindFirstFileA(absolute, &data);
	if (handle == INVALID_HANDLE_VALUE) {
		DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND) {
			DWORD attributes = GetFileAttributesA(path);
			if (attributes == INVALID_FILE_ATTRIBUTES) {
				error = GetLastError();
			}
			else if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
				// Empty directory. Next will immediately report EOF.
				error = ERROR_SUCCESS;
			}
		}
		if (error != ERROR_SUCCESS) {
			return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND || error == ERROR_DIRECTORY ? 0 : -1;
		}
	}

	*out = Q_malloc(sizeof(**out));
	(*out)->handle = handle;
	(*out)->first = handle != INVALID_HANDLE_VALUE;
	if ((*out)->first) {
		(*out)->data = data;
	}
	return 1;
}

int Sys_DirNext(sys_dir_t *dir, const char **name)
{
	if (dir->handle == INVALID_HANDLE_VALUE) {
		return 0;
	}
	if (!dir->first && !FindNextFileA(dir->handle, &dir->data)) {
		return GetLastError() == ERROR_NO_MORE_FILES ? 0 : -1;
	}
	dir->first = false;
	*name = dir->data.cFileName;
	return 1;
}

qbool Sys_DirInfo(sys_dir_t *dir, sys_dirinfo_t *info)
{
	const WIN32_FIND_DATAA *data = &dir->data;
	uint64_t length = ((uint64_t)data->nFileSizeHigh << 32) | data->nFileSizeLow;
	ULARGE_INTEGER modified;

	modified.LowPart = data->ftLastWriteTime.dwLowDateTime;
	modified.HighPart = data->ftLastWriteTime.dwHighDateTime;
	info->mtime = (time_t)((int64_t)(modified.QuadPart / 10000000) - 11644473600LL);
	info->directory = (data->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	info->hidden = (data->dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) != 0;
	if (!info->directory && length > INT64_MAX) {
		return false;
	}
	info->size = info->directory ? 0 : (int64_t)length;
	return true;
}

void Sys_DirClose(sys_dir_t *dir)
{
	if (dir->handle != INVALID_HANDLE_VALUE) {
		FindClose(dir->handle);
	}
	Q_free(dir);
}

static void MakeDirent(sys_dirent *ent, WIN32_FIND_DATA *data)
{
    FILETIME ft1;

    strlcpy (ent->fname, data->cFileName, min(strlen(data->cFileName)+1, MAX_PATH_LENGTH));

	ent->size = (data->nFileSizeHigh > 0) ? 0xffffffff : data->nFileSizeLow;

    FileTimeToLocalFileTime(&data->ftLastWriteTime, &ft1);
    FileTimeToSystemTime(&ft1, &ent->time);

	ent->directory = (data->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
	ent->hidden = (data->dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) ? 1 : 0;
}

SysDirEnumHandle Sys_ReadDirFirst(sys_dirent *ent)
{
    HANDLE search;
    WIN32_FIND_DATA data;

    search = FindFirstFile("*", &data);

    if (search == (HANDLE)ERROR_INVALID_HANDLE)
        return 0;

    MakeDirent(ent, &data);

    return (SysDirEnumHandle) search;
}

int Sys_ReadDirNext(SysDirEnumHandle search, sys_dirent *ent)
{
    WIN32_FIND_DATA data;
    if (!FindNextFile((HANDLE)search, &data))
        return 0;

    MakeDirent(ent, &data);
    return 1;
}

void Sys_ReadDirClose(SysDirEnumHandle search)
{
    FindClose((HANDLE)search);
}

int Sys_chdir (const char *path)
{
    if (SetCurrentDirectory(path))
        return 1;
    else
        return 0;
}

char * Sys_getcwd (char *buf, int bufsize)
{
    if (GetCurrentDirectory(bufsize, buf))
        return buf;
    else
        return NULL;
}

qbool Sys_AbsolutePath(const char *path, char *absolute, size_t size)
{
	return *path && _fullpath(absolute, path, size) != NULL;
}

char *Sys_fullpath(char *absPath, const char *relPath, int maxLength)
{
    return _fullpath(absPath, relPath, maxLength);
}

DL_t Sys_DLOpen (const char *path)
{
	return LoadLibrary (path);
}

qbool Sys_DLClose (DL_t dl)
{
	return FreeLibrary (dl);
}

void *Sys_DLProc (DL_t dl, const char *name)
{
	return (void *) GetProcAddress (dl, name);
}

//===========================================================================

void Sys_CloseLibrary(dllhandle_t *lib)
{
	FreeLibrary((HMODULE)lib);
}

dllhandle_t *Sys_LoadLibrary(const char *name, dllfunction_t *funcs)
{
	int i;
	HMODULE lib;

	lib = LoadLibrary(name);
	if (!lib)
		return NULL;

	for (i = 0; funcs[i].name; i++)
	{
		*funcs[i].funcptr = GetProcAddress(lib, funcs[i].name);
		if (!*funcs[i].funcptr)
			break;
	}
	if (funcs[i].name)
	{
		Sys_CloseLibrary((dllhandle_t*)lib);
		lib = NULL;
	}

	return (dllhandle_t*)lib;
}

void *Sys_GetAddressForName(dllhandle_t *module, const char *exportname)
{
	if (!module)
		return NULL;
	return GetProcAddress((HINSTANCE)module, exportname);
}

const char* Sys_HomeDirectory(void)
{
	static char path[MAX_OSPATH];

	// Use the system path to the user's Documents folder.
	if (!SHGetSpecialFolderPath(0, path, CSIDL_PERSONAL, 0)) {
		path[0] = 0;
	}

	return path;
}
