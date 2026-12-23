/*
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 *     
 * $Id: vfs_os.c,v 1.11 2007/10/10 17:30:43 dkure Exp $
 *             
 */

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "quakedef.h"
#endif

#include "hash.h"
#include "common.h"
#include "fs.h"
#include "vfs.h"
#include <limits.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#endif

//==================================
// STDIO files (OS) - VFS Functions
//==================================
static int VFSOS_ReadBytes (struct vfsfile_s *file, void *buffer, int bytestoread, vfserrno_t *err)
{
	size_t r;
	vfsosfile_t *intfile = (vfsosfile_t*)file;

	if (bytestoread < 0)
		Sys_Error("VFSOS_ReadBytes: bytestoread < 0"); // ffs

	r = fread(buffer, 1, bytestoread, intfile->handle);

	if (err) // if bytestoread <= 0 it will be treated as non error even we read zero bytes
		*err = ((r || bytestoread <= 0) ? VFSERR_NONE : VFSERR_EOF);

	return (int)r;
}

static int VFSOS_WriteBytes (struct vfsfile_s *file, const void *buffer, int bytestowrite)
{
	vfsosfile_t *intfile = (vfsosfile_t*)file;
	return (int)fwrite(buffer, 1, bytestowrite, intfile->handle);
}

static int VFSOS_Seek (struct vfsfile_s *file, unsigned long pos, int whence)
{
	vfsosfile_t *intfile = (vfsosfile_t*)file;
	return (int)fseek(intfile->handle, pos, whence);
}

static unsigned long VFSOS_Tell (struct vfsfile_s *file)
{
	vfsosfile_t *intfile = (vfsosfile_t*)file;
	return ftell(intfile->handle);
}

static unsigned long VFSOS_GetSize (struct vfsfile_s *file)
{
	vfsosfile_t *intfile = (vfsosfile_t*)file;

	unsigned long curpos, maxlen;

	// FIXME: add error checks here?

	curpos = ftell(intfile->handle);
	fseek(intfile->handle, 0, SEEK_END);
	maxlen = ftell(intfile->handle);
	fseek(intfile->handle, curpos, SEEK_SET);

	return maxlen;
}

static void VFSOS_Close(vfsfile_t *file)
{
	vfsosfile_t *intfile = (vfsosfile_t*)file;
	fclose(intfile->handle);
	Q_free(file);
}

vfsfile_t *FS_OpenTemp(void)
{
	FILE *f;
	vfsosfile_t *file;

	f = tmpfile();
	if (!f)
		return NULL;

	file = Q_calloc(1, sizeof(vfsosfile_t));

	file->funcs.ReadBytes	= VFSOS_ReadBytes;
	file->funcs.WriteBytes	= VFSOS_WriteBytes;
	file->funcs.Seek		= VFSOS_Seek;
	file->funcs.Tell		= VFSOS_Tell;
	file->funcs.GetLen		= VFSOS_GetSize;
	file->funcs.Close		= VFSOS_Close;

	file->handle = f;

	return (vfsfile_t*)file;
}

#ifdef _WIN32
typedef struct _stat64 vfsosstat_t;
#else
typedef struct stat vfsosstat_t;
#endif

static qbool VFSOS_Stat(FILE *f, vfsosstat_t *st)
{
#ifdef _WIN32
	return _fstat64(_fileno(f), st) == 0;
#else
	return fstat(fileno(f), st) == 0;
#endif
}

// The file must come from VFSOS_Open.
qbool VFSOS_GetState(vfsfile_t *file, vfsosstate_t *state)
{
	vfsosstat_t st;

	if (!VFSOS_Stat(((vfsosfile_t *)file)->handle, &st)) {
		return false;
	}
	state->size = st.st_size;
	state->mtime = st.st_mtime;
	state->ctime = st.st_ctime;
	return true;
}

// On some systems fopen succeeds on directories. Check the opened file
// so a directory cannot hide a file further down the search path.
static FILE *VFSOS_OpenRead(const char *path, const char *mode, int *length)
{
	FILE *f = fopen(path, mode);
	vfsosstat_t st;

	if (!f) {
		return NULL;
	}

	if (!VFSOS_Stat(f, &st) || (st.st_mode & S_IFMT) == S_IFDIR) {
		fclose(f);
		return NULL;
	}

	if (length) {
		if ((st.st_mode & S_IFMT) == S_IFREG && st.st_size >= 0 && st.st_size <= INT_MAX) {
			*length = (int)st.st_size;
		}
		else {
			fseek(f, 0, SEEK_END);
			*length = ftell(f);
		}
	}
	return f;
}

// VFS-XXX: This is slightly different to fs.c version in that we don't take in a FILE *f
vfsfile_t *VFSOS_Open(const char *osname, char *mode)
{
	FILE *f;
	vfsosfile_t *file;
	qbool read   = !!strchr(mode, 'r');
	qbool write  = !!strchr(mode, 'w');
	qbool append = !!strchr(mode, 'a');
	qbool text   = !!strchr(mode, 't');
	char newmode[10];
	int modec = 0;

	if (read)
		newmode[modec++] = 'r';
	if (write)
		newmode[modec++] = 'w';
	if (append)
		newmode[modec++] = 'a';
	if (text)
		newmode[modec++] = 't';
	else
		newmode[modec++] = 'b';
	newmode[modec++] = '\0';

	f = read ? VFSOS_OpenRead(osname, newmode, NULL) : fopen(osname, newmode);
	if (!f)
		return NULL;

	file = Q_calloc_named(1, sizeof(vfsosfile_t), osname);

	file->funcs.ReadBytes  = ( strchr(mode, 'r')                      ? VFSOS_ReadBytes  : NULL);
	file->funcs.WriteBytes = ((strchr(mode, 'w') || strchr(mode, 'a'))? VFSOS_WriteBytes : NULL);
	file->funcs.Seek       = VFSOS_Seek;
	file->funcs.Tell       = VFSOS_Tell;
	file->funcs.GetLen     = VFSOS_GetSize;
	file->funcs.Close      = VFSOS_Close;

	file->handle = f;

	return (vfsfile_t*)file;
}

//==================================
// STDIO files (OS) - Search functions
//==================================
vfsfile_t *FSOS_OpenVFS(void *handle, flocation_t *loc, char *mode)
{
	char diskname[MAX_OSPATH];

	if (!FS_FormatOSPath(diskname, sizeof(diskname), "%s/%s", (char *)handle, loc->rawname))
		return NULL;

	return VFSOS_Open(diskname, mode);
}

static void FSOS_PrintPath(void *handle)
{
	Con_Printf("%s\n", handle);
}

static void FSOS_ClosePath(void *handle)
{
	Q_free(handle);
}

static int FSOS_RebuildFSHash(char *filename, int filesize, void *data);

static void FSOS_IndexDirectory(void *handle, char *match)
{
	if (Sys_EnumerateFiles(handle, match, FSOS_RebuildFSHash, handle) == SYS_ENUM_INCOMPLETE) {
		FS_IndexIncomplete();
	}
}

static int FSOS_RebuildFSHash(char *filename, int filesize, void *data)
{
	if (filename[strlen(filename)-1] == '/')
	{	//this is actually a directory

		char childpath[256];
		snprintf(childpath, sizeof (childpath), "%s*", filename);
		FSOS_IndexDirectory(data, childpath);
		return true;
	}
	FS_IndexFile(filename, data);
	return true;
}

static void FSOS_BuildHash(void *handle)
{
	FSOS_IndexDirectory(handle, "*");
}

static qbool FSOS_FLocate(void *handle, flocation_t *loc, const char *filename, void *hashedresult)
{
	FILE *f;
	char netpath[MAX_OSPATH];

	if (hashedresult && (void *)hashedresult != handle)
		return false;

/*
	if (!static_registered)
	{	// if not a registered version, don't ever go beyond base
		if ( strchr (filename, '/') || strchr (filename,'\\'))
			continue;
	}
*/

// check a file in the directory tree
	if (!FS_FormatOSPath(netpath, sizeof(netpath), "%s/%s", (char *)handle, filename))
		return false;

	// VFS-FIXME: This could be optimised to only do this once and save the result!
	f = VFSOS_OpenRead(netpath, "rb", loc ? &loc->len : NULL);
	if (!f)
		return false;

	fclose(f);
	if (loc)
	{
		loc->offset = 0;
		loc->index = 0;
		strlcpy (loc->rawname, filename, sizeof (loc->rawname));
	}

	return true;
}

void FSOS_ReadFile(void *handle, flocation_t *loc, char *buffer)
{
	FILE *f;
	int read;

	f = fopen(loc->rawname, "rb");
	if (!f)	//err...
		return;
	fseek(f, loc->offset, SEEK_SET);
	read = (int)fread(buffer, 1, loc->len, f);
	if (read != loc->len) {
		Con_Printf ("Can't read file \"%s\" (%d bytes, expected %d)\n", loc->rawname, read, loc->len);
	}
	fclose(f);
}

static int FSOS_EnumerateFiles (void *handle, char *match, int (*func)(char *, int, void *), void *parm)
{
	return Sys_EnumerateFiles(handle, match, func, parm) != 0;
}

searchpathfuncs_t osfilefuncs = {
	FSOS_PrintPath,
	FSOS_ClosePath,
	FSOS_BuildHash,
	FSOS_FLocate,
	FSOS_ReadFile,
	FSOS_EnumerateFiles,
	NULL,
	FSOS_OpenVFS
};
