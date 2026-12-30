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
 * $Id: vfs.h,v 1.13 2007-10-13 16:24:50 dkure Exp $
 *             
 */

#ifndef __VFS_H__
#define __VFS_H__

#include "hash.h"

int64_t VFS_SeekPosition(int64_t current, int64_t length, int64_t offset, int whence);

//=================================
// Quake filesystem
//=================================
// The index copies the name and borrows the VFS lookup handle.
void FS_IndexFile(char *name, void *lookup);
void FS_IndexIncomplete(void);

typedef struct {
	struct searchpath_s *search;
	int             index;
	char            rawname[MAX_OSPATH];
	int64_t         offset;
	int64_t         len;
} flocation_t;

typedef struct {
	void	(*PrintPath)(void *handle);
	void	(*ClosePath)(void *handle);
	void	(*BuildHash)(void *handle);
	// Returns true if found. hashedresult may be NULL.
	qbool	(*FindFile)(void *handle, flocation_t *loc, const char *name, void *hashedresult);
	int		(*EnumerateFiles)(void *handle, char *match, sys_enum_cb_t func, void *parm);

	// Returns a handle to a new pak or path.
	void	*(*OpenNew)(vfsfile_t *file, const char *desc);

	vfsfile_t *(*OpenVFS)(void *handle, flocation_t *loc, char *mode);
} searchpathfuncs_t;

typedef struct searchpath_s
{
	searchpathfuncs_t *funcs;
	qbool index_incomplete;	// Probe this root by name even on an index miss.
	qbool copyprotected;	// don't allow downloads from here.
	unsigned int mount;		// differs for every directory or archive mounted
	void *handle;
	struct searchpath_s *next;
} searchpath_t;

extern searchpath_t *fs_searchpaths;


//=================================
// STDIO Files (OS)
//=================================
typedef struct {
	vfsfile_t funcs; // <= must be at top/begining of struct

	FILE *handle;

} vfsosfile_t;

// Size and times of an open file, the times in seconds as time() gives them
typedef struct {
	int64_t size;
	int64_t mtime;
	int64_t ctime; // last status change, or the creation time on Windows
} vfsosstate_t;

vfsfile_t *FS_OpenTemp(void);
vfsfile_t *VFSOS_Open(const char *osname, char *mode);
qbool VFSOS_GetState(vfsfile_t *file, vfsosstate_t *state);

extern searchpathfuncs_t osfilefuncs;

//====================
// PACK (*pak) Support
//====================

// in memory
// VFS-FIXME: This is a bad name, it really is just a filename + offset....
typedef struct
{
	char	name[MAX_QPATH];
	int64_t	filepos, filelen;
} packfile_t;

extern searchpathfuncs_t packfilefuncs;

//===========================
// ZIP (*.zip, *.pk3) Support
//===========================
#ifdef WITH_ZIP
extern searchpathfuncs_t zipfilefuncs;
void *FSZIP_LoadFromVFS(vfsfile_t *file, const char *desc, int64_t floor, qbool (*accept)(const char *name, int64_t size));
#endif // WITH_ZIP

//=====================
// Memory Mapped files
//=====================
vfsfile_t *FSMMAP_OpenVFS(void *buf, size_t buf_len);
qbool FSMMAP_IsMemoryMapped(vfsfile_t* file);

void FS_FlushFSHash(void);
qbool FS_FLocateFile(const char *filename, flocation_t *loc);
qbool FS_FileInGameDir(const char *filename);
qbool FS_GameDirFromGameParm(void);

#endif /* __VFS_H__ */
