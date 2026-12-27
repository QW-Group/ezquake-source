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
	int             offset;
	int             len;
} flocation_t;

typedef struct {
	void	(*PrintPath)(void *handle);
	void	(*ClosePath)(void *handle);
	void	(*BuildHash)(void *handle);
	// Returns true if found. hashedresult may be NULL.
	qbool	(*FindFile)(void *handle, flocation_t *loc, const char *name, void *hashedresult);
	// Reads the entire file.
	void	(*ReadFile)(void *handle, flocation_t *loc, char *buffer);
	int		(*EnumerateFiles)(void *handle, char *match, int (*func)(char *, int, void *), void *parm);

	// Returns a handle to a new pak or path.
	void	*(*OpenNew)(vfsfile_t *file, const char *desc);

	vfsfile_t *(*OpenVFS)(void *handle, flocation_t *loc, char *mode);
} searchpathfuncs_t;

typedef struct searchpath_s
{
	searchpathfuncs_t *funcs;
	qbool copyprotected;	// don't allow downloads from here.
	qbool istemporary;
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
	long long size;
	long long mtime;
	long long ctime; // last status change, or the creation time on Windows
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
	int		filepos, filelen;
} packfile_t;

extern searchpathfuncs_t packfilefuncs;

//===========================
// ZIP (*.zip, *.pk3) Support
//===========================
#ifdef WITH_ZIP
extern searchpathfuncs_t zipfilefuncs;
void *FSZIP_LoadFromVFS(vfsfile_t *file, const char *desc, qbool (*accept)(const char *name, unsigned long size));
#endif // WITH_ZIP

//=============================
// TCP Support - VFS Functions
//=============================
int VFSTCP_ReadBytes (struct vfsfile_s *file, void *buffer, int bytestoread, vfserrno_t *err);
int VFSTCP_WriteBytes (struct vfsfile_s *file, const void *buffer, int bytestowrite);
int VFSTCP_Seek (struct vfsfile_s *file, int64_t pos, int whence);
int64_t VFSTCP_Tell (struct vfsfile_s *file);
int64_t VFSTCP_GetLen (struct vfsfile_s *file);
void VFSTCP_Close (struct vfsfile_s *file);
void VFSTCP_Tick(void);
vfsfile_t *FS_OpenTCP(char *name);

//=====================
// GZIP (*.gz) Support
//=====================
#ifdef WITH_ZLIB
extern searchpathfuncs_t gzipfilefuncs;
#endif // WITH_ZLIB

//=====================
// TAR (*.tar) Support
//=====================
extern searchpathfuncs_t tarfilefuncs;

//=====================
// Memory Mapped files
//=====================
vfsfile_t *FSMMAP_OpenVFS(void *buf, size_t buf_len);
qbool FSMMAP_IsMemoryMapped(vfsfile_t* file);

//=====================
// Doomwad Support
//=====================
#ifdef DOOMWADS
extern searchpathfuncs_t doomwadfilefuncs;
#endif //DOOMWADS

// FS_FLocateFile return type.
typedef enum
{
	FSLFRT_IFFOUND,			// return true if file found, false if not found.
	FSLFRT_LENGTH,			// return file length if found, -1 if not found.
	FSLFRT_DEPTH_OSONLY,	// return depth (no paks), 0x7fffffff if not found.
	FSLFRT_DEPTH_ANYPATH	// return depth, 0x7fffffff if not found.
} FSLF_ReturnType_e;

void FS_FlushFSHash(void);
int FS_FLocateFile(const char *filename, FSLF_ReturnType_e returntype, flocation_t *loc);
qbool FS_FileInGameDir(const char *filename);
qbool FS_GameDirFromGameParm(void);

#endif /* __VFS_H__ */
