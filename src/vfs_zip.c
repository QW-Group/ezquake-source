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
 * $Id: vfs_zip.c,v 1.12 2007-10-13 16:02:51 dkure Exp $
 *
 */

#ifdef WITH_ZIP

#include <inttypes.h>
#include <limits.h>

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "quakedef.h"
#endif
#include "hash.h"
#include "common.h"
#include "fs.h"
#include "vfs.h"
#include "unzip.h"

//===========================
// Unzip library interfacing
//===========================
// These functions provide IO support for the unzip library using our VFS layer

// The opaque pointer is the archive's vfsfile_t, which minizip then passes
// back as the stream to every other callback.
static void *FSZIP_ZOpenFile(void *fin, const char *filename, int mode) {
	if ((mode & ZLIB_FILEFUNC_MODE_READWRITEFILTER) != ZLIB_FILEFUNC_MODE_READ) {
		return NULL;
	}

	return fin;
}

static unsigned long FSZIP_ZReadFile(void *fin, void *stream, void *buf, unsigned long size) {
	vfsfile_t *vfs_fin = (vfsfile_t *)stream;
	int r;

	if (size > INT_MAX) {
		return 0;
	}

	r = VFS_READ(vfs_fin, buf, (int)size, NULL);
	return r > 0 ? r : 0;
}

static unsigned long FSZIP_ZWriteFile(void *fin, void *stream, const void *buf, unsigned long size) {
	return 0; // read-only
}

static long FSZIP_ZTellFile(void *fin, void *stream) {
	vfsfile_t *vfs_fin = (vfsfile_t *)stream;
	int64_t pos = VFS_TELL(vfs_fin);
	return pos < 0 || pos > LONG_MAX ? -1 : (long)pos;
}

static long FSZIP_ZSeekFile(void *fin, void *stream, unsigned long offset, int origin) {
	vfsfile_t *vfs_fin = (vfsfile_t *)stream;
	int fseek_origin;
	int r;

	switch (origin)
	{
	case ZLIB_FILEFUNC_SEEK_CUR: fseek_origin = SEEK_CUR; break;
	case ZLIB_FILEFUNC_SEEK_END: fseek_origin = SEEK_END; break;
	case ZLIB_FILEFUNC_SEEK_SET: fseek_origin = SEEK_SET; break;
	default:
		return -1;
	}

	r = offset > INT64_MAX ? -1 : VFS_SEEK(vfs_fin, (int64_t)offset, fseek_origin);

	return r;
}

// Minizip borrows the stream. Its owner closes it after unzClose.
static int FSZIP_ZCloseFile(void *fin, void *stream) {
	return 0;
}

static int FSZIP_ZErrorFile(void *fin, void *stream) {
	return 0;
}

static unzFile FSZIP_OpenArchive(const char *name, vfsfile_t *file)
{
	zlib_filefunc_def funcs;

	if (!file) {
		return unzOpen(name);
	}

	funcs.zopen_file  = FSZIP_ZOpenFile;
	funcs.zread_file  = FSZIP_ZReadFile;
	funcs.zwrite_file = FSZIP_ZWriteFile;
	funcs.ztell_file  = FSZIP_ZTellFile;
	funcs.zseek_file  = FSZIP_ZSeekFile;
	funcs.zclose_file = FSZIP_ZCloseFile;
	funcs.zerror_file = FSZIP_ZErrorFile;
	funcs.opaque = file;
	return unzOpen2(name, &funcs);
}

#ifndef SERVERONLY
// Standalone demo archives do not need the mounted package index.
struct fs_zip_s {
	unzFile handle;
};

qbool FS_IsArchive(const char *path)
{
	return !strcasecmp(COM_FileExtension(path), "zip");
}

fs_zip_t *FS_ZipOpen(const char *name, vfsfile_t *file)
{
	fs_zip_t *zip;
	unzFile handle = FSZIP_OpenArchive(name, file);

	if (!handle) {
		return NULL;
	}

	zip = Q_malloc(sizeof(*zip));
	zip->handle = handle;
	return zip;
}

void FS_ZipClose(fs_zip_t *zip)
{
	if (zip) {
		unzClose(zip->handle);
		Q_free(zip);
	}
}

void *FS_ZipUnpackOneFileToMemory(fs_zip_t *zip, const char *filename_inzip, size_t *unpacked_length)
{
	unzFile zip_file = zip ? zip->handle : NULL;
	unz_file_info	file_info;
	byte*           extracted_file = NULL;
	unsigned int    position = 0;

	if (filename_inzip == NULL || zip_file == NULL) {
		return NULL;
	}

	// Locate the file.
	if (unzLocateFile(zip_file, filename_inzip, 0) != UNZ_OK) {
		return NULL;
	}

	// unzLocateFile has set the current file
	if (unzGetCurrentFileInfo(zip_file, &file_info, NULL, 0, NULL, 0, NULL, 0) != UNZ_OK) {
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
		int	bytes_read = 0;

		if (unzOpenCurrentFile(zip_file) != UNZ_OK) {
			Q_free(extracted_file);
			return NULL;
		}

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

static int FS_ZipReadEntry(unzFile zip, sys_dirent *ent, int status)
{
	while (status == UNZ_OK) {
		unz_file_info64 info;

		if (unzGetCurrentFileInfo64(zip, &info, ent->fname, sizeof(ent->fname), NULL, 0, NULL, 0) != UNZ_OK) {
			return -1;
		}
		// minizip may fill the entire buffer without a terminator.
		if (info.size_filename >= sizeof(ent->fname) || info.uncompressed_size > INT64_MAX) {
			status = unzGoToNextFile(zip);
			continue;
		}

		ent->fname[info.size_filename] = '\0';
		ent->size = (int64_t)info.uncompressed_size;
		ent->directory = ent->hidden = false;
		memset(&ent->time, 0, sizeof(ent->time));
		ent->time.wYear = info.tmu_date.tm_year;
		ent->time.wMonth = info.tmu_date.tm_mon + 1;
		ent->time.wDay = info.tmu_date.tm_mday;
		ent->time.wHour = info.tmu_date.tm_hour;
		ent->time.wMinute = info.tmu_date.tm_min;
		return 1;
	}
	return status == UNZ_END_OF_LIST_OF_FILE ? 0 : -1;
}

int FS_ZipGetFirst(fs_zip_t *zip, sys_dirent *ent)
{
	return FS_ZipReadEntry(zip->handle, ent, unzGoToFirstFile(zip->handle));
}

int FS_ZipGetNextFile(fs_zip_t *zip, sys_dirent *ent)
{
	return FS_ZipReadEntry(zip->handle, ent, unzGoToNextFile(zip->handle));
}

#endif // !SERVERONLY

//==========================================
// ZIP file  (*.zip, *.pk3) - VFS Functions
//==========================================
typedef struct zipfile_s
{
	char filename[MAX_OSPATH];
	unzFile handle;
	int		numfiles;
	packfile_t	*files;

	vfsfile_t *raw;
	vfsfile_t *currentfile;	//our unzip.c can only handle one active file at any one time
							//so we have to keep closing and switching.
							//slow, but it works. most of the time we'll only have a single file open anyway.
	int references;	//and a reference count
} zipfile_t;

typedef struct {
	vfsfile_t funcs;

	vfsfile_t *defer;

	//in case we're forced away.
	zipfile_t *parent;
	int pos;
	int length;	//try and optimise some things
	int startpos;
} vfszip_t;

// Returns false if the entry can't be opened or ends before the position it is
// resumed at, e.g. when it is corrupt.
static qbool VFSZIP_MakeActive(vfszip_t *vfsz)
{
	int left, chunk;
	char buffer[8192];	//must be power of two

	if ((vfszip_t*)vfsz->parent->currentfile == vfsz)
		return true; //already us
	if (vfsz->parent->currentfile) {
		unzCloseCurrentFile(vfsz->parent->handle);
		vfsz->parent->currentfile = NULL;
	}

	if (unzSetOffset(vfsz->parent->handle, vfsz->startpos) != UNZ_OK || unzOpenCurrentFile(vfsz->parent->handle) != UNZ_OK) {
		return false;
	}

	if (vfsz->pos > 0)
	{
		Com_DPrintf("VFSZIP_MakeActive: Shockingly inefficient\n");

		//now we need to seek up to where we had previously gotten to.
		for (left = vfsz->pos; left > 0; left -= chunk) {
			chunk = min(left, (int)sizeof(buffer));
			if (unzReadCurrentFile(vfsz->parent->handle, buffer, chunk) != chunk) {
				unzCloseCurrentFile(vfsz->parent->handle);
				return false;
			}
		}
	}

	vfsz->parent->currentfile = (vfsfile_t*)vfsz;
	return true;
}

static int VFSZIP_ReadBytes (struct vfsfile_s *file, void *buffer, int bytestoread, vfserrno_t *err)
{
	int read = 0;
	vfszip_t *vfsz = (vfszip_t*)file;

	if (vfsz->defer)
		return VFS_READ(vfsz->defer, buffer, bytestoread, err);

	// minizip takes the count as unsigned and returns errors as negative
	// counts; a failed read reads nothing and reports EOF
	if (bytestoread > 0 && VFSZIP_MakeActive(vfsz)) {
		read = unzReadCurrentFile(vfsz->parent->handle, buffer, bytestoread);
		if (read < 0) {
			read = 0;
		}
	}

	if (err)
		*err = ((read || bytestoread <= 0) ? VFSERR_NONE : VFSERR_EOF);

	vfsz->pos += read;
	return read;
}

static int VFSZIP_Seek (struct vfsfile_s *file, int64_t offset, int whence)
{
	vfszip_t *vfsz = (vfszip_t*)file;
	int64_t current = vfsz->defer ? VFS_TELL(vfsz->defer) : vfsz->pos;
	int64_t pos = VFS_SeekPosition(current, vfsz->length, offset, whence);

	if (pos < 0) {
		return -1;
	}
	if (vfsz->defer) {
		return VFS_SEEK(vfsz->defer, pos, SEEK_SET);
	}

	// Cache an active entry to avoid decompressing it again on every seek.
	if (vfsz->parent->currentfile == file) {
		vfsfile_t *temp = FS_OpenTemp();
		unzCloseCurrentFile(vfsz->parent->handle);
		vfsz->parent->currentfile = NULL;
		if (temp) {
			char buffer[8192];
			int left = vfsz->length;

			vfsz->pos = 0;
			if (VFSZIP_MakeActive(vfsz)) {
				while (left > 0) {
					int chunk = min(left, (int)sizeof(buffer));
					if (unzReadCurrentFile(vfsz->parent->handle, buffer, chunk) != chunk ||
						VFS_WRITE(temp, buffer, chunk) != chunk) {
						break;
					}
					left -= chunk;
				}
				unzCloseCurrentFile(vfsz->parent->handle);
				vfsz->parent->currentfile = NULL;
			}
			if (left || VFS_SEEK(temp, pos, SEEK_SET)) {
				VFS_CLOSE(temp);
				vfsz->pos = (int)current;
				return -1;
			}
			vfsz->defer = temp;
			return 0;
		}
	}

	vfsz->pos = (int)pos;
	return 0;
}

static int64_t VFSZIP_Tell (struct vfsfile_s *file)
{
	vfszip_t *vfsz = (vfszip_t*)file;

	if (vfsz->defer)
		return VFS_TELL(vfsz->defer);

	return vfsz->pos;
}

static int64_t VFSZIP_GetLen (struct vfsfile_s *file)
{
	vfszip_t *vfsz = (vfszip_t*)file;
	return vfsz->length;
}

static void FSZIP_ClosePath(void *handle);
static qbool VFSZIP_Close (struct vfsfile_s *file)
{
	vfszip_t *vfsz = (vfszip_t*)file;
	qbool ok = true;

	if (vfsz->parent->currentfile == file)
		vfsz->parent->currentfile = NULL;	//make it not us

	if (vfsz->defer)
		ok = VFS_CLOSE(vfsz->defer);

	FSZIP_ClosePath(vfsz->parent);
	Q_free(vfsz);
	return ok;
}

static vfsfile_t *FSZIP_OpenVFS(void *handle, flocation_t *loc, char *mode)
{
	zipfile_t *zip = handle;
	vfszip_t *vfsz;

	if (strcmp(mode, "rb"))
		return NULL; //urm, unable to write/append

	vfsz = Q_calloc(1, sizeof(vfszip_t));

	vfsz->parent = zip;
	// FSZIP_Open only indexes offsets and lengths that fit in int.
	vfsz->startpos = (int)zip->files[loc->index].filepos;
	vfsz->length = (int)zip->files[loc->index].filelen;

	vfsz->funcs.ReadBytes  = VFSZIP_ReadBytes;
	vfsz->funcs.Seek       = VFSZIP_Seek;
	vfsz->funcs.seekingisabadplan = true;
	vfsz->funcs.Tell       = VFSZIP_Tell;
	vfsz->funcs.GetLen     = VFSZIP_GetLen;
	vfsz->funcs.Close      = VFSZIP_Close;
	if (loc->search)
		vfsz->funcs.copyprotected = loc->search->copyprotected;

	zip->references++;

	return (vfsfile_t*)vfsz;
}

//=============================================
// ZIP file  (*.zip, *.pk3) - Search Functions
//=============================================
static void FSZIP_PrintPath(void *handle)
{
	zipfile_t *zip = handle;

	if (zip->references != 1)
		Com_Printf("%s (%i)\n", zip->filename, zip->references-1);
	else
		Com_Printf("%s\n", zip->filename);
}

static void FSZIP_ClosePath(void *handle)
{
	zipfile_t *zip = handle;

	if (--zip->references > 0)
		return;	//not yet time

	unzClose(zip->handle);
	VFS_CLOSE(zip->raw);
	if (zip->files)
		Q_free(zip->files);
	Q_free(zip);
}
static void FSZIP_BuildHash(void *handle)
{
	zipfile_t *zip = handle;
	int i;

	for (i = 0; i < zip->numfiles; i++)
	{
		FS_IndexFile(zip->files[i].name, &zip->files[i]);
	}
}

static qbool FSZIP_FLocate(void *handle, flocation_t *loc, const char *filename, void *hashedresult)
{
	packfile_t *pf  = (packfile_t *) hashedresult;
	zipfile_t  *zip = (zipfile_t  *) handle;
	int i;

// look through all the pak file elements

	if (pf)
	{	//is this a pointer to a file in this pak?
		if (pf < zip->files || pf >= zip->files + zip->numfiles)
			return false;	//was found in a different path
	}
	else
	{
		for (i=0 ; i<zip->numfiles ; i++)	//look for the file
		{
			if (!strcasecmp (zip->files[i].name, filename))
			{
				pf = &zip->files[i];
				break;
			}
		}
	}

	if (pf)
	{
		if (loc)
		{
			loc->index = pf - zip->files;
			strlcpy (loc->rawname, zip->filename, sizeof (loc->rawname));
			loc->offset = pf->filepos;
			loc->len = pf->filelen;
			loc->search = NULL;
		}
		return true;
	}
	return false;
}

static int FSZIP_EnumerateFiles (void *handle, char *match, sys_enum_cb_t func, void *parm)
{
	zipfile_t *zip = handle;
	int		num;

	for (num = 0; num < zip->numfiles; num++)
	{
		// Keep legacy lowercase enumeration without changing the indexed spelling.
		char name[MAX_QPATH];

		strlcpy(name, zip->files[num].name, sizeof(name));
		Q_strlwr(name);
		if (wildcmp(match, name))
		{
			if (!func(name, zip->files[num].filelen, parm))
				return false;
		}
	}

	return true;
}

// A map package has no use for zip64, so archives opened through a VFS handle
// are held to the classic zip limit, which also bounds their file table.
#define FSZIP_MAX_VFS_ENTRIES 65535

// A central directory entry takes at least this many bytes of the archive.
#define FSZIP_MIN_CENTRAL_ENTRY_SIZE 46

// Returns a handle that owns raw, or NULL, leaving raw to the caller. With
// through_vfs minizip reads the archive through raw, else it opens desc by path.
static void *FSZIP_Open(vfsfile_t *raw, const char *desc, qbool through_vfs, qbool (*accept)(const char *name, unsigned long size))
{
	int i, r, numentries;
	int64_t length = VFS_GETLEN(raw);

	zipfile_t *zip;
	packfile_t *pf;
	unz_global_info64 info;

	zip   = (zipfile_t *) Q_calloc(1, sizeof(*zip));
	strlcpy (zip->filename, desc, sizeof (zip->filename));
	zip->raw = raw;
	zip->handle = FSZIP_OpenArchive(desc, through_vfs ? raw : NULL);
	if (!zip->handle) {
		goto fail;
	}

	if (unzGetGlobalInfo64(zip->handle, &info) != UNZ_OK) {
		goto fail;
	}
	if (through_vfs && info.number_entry > FSZIP_MAX_VFS_ENTRIES) {
		goto fail;
	}
	// the second bound keeps the file table's size in an int, so it can't
	// wrap a 32-bit size_t either
	if (length < 0 ||
		info.number_entry > (uint64_t)length / FSZIP_MIN_CENTRAL_ENTRY_SIZE ||
		info.number_entry > INT_MAX / sizeof(packfile_t)) {
		Com_Printf("%s: corrupt zip archive with %" PRIu64 " entries\n", desc, (uint64_t)info.number_entry);
		goto fail;
	}
	numentries = (int)info.number_entry;

	zip->files = Q_malloc(numentries * sizeof(packfile_t));
	if (unzGoToFirstFile(zip->handle) != UNZ_OK) {
		goto fail;
	}
	for (i = 0; i < numentries; i++) {
		unz_file_info64 file_info;

		pf = &zip->files[zip->numfiles];
		if (unzGetCurrentFileInfo64(zip->handle, &file_info, pf->name, sizeof(pf->name), NULL, 0, NULL, 0) != UNZ_OK)
			goto fail;

		// minizip leaves a name that doesn't fit unterminated
		if (file_info.size_filename < sizeof(pf->name) && file_info.uncompressed_size <= INT_MAX) {
			// Restricted map packages are filtered and mounted in lowercase.
			if (accept) {
				Q_strlwr(pf->name);
			}
			if (!accept || accept(pf->name, (unsigned long)file_info.uncompressed_size)) {
				ZPOS64_T offset;

				pf->filelen = (int64_t)file_info.uncompressed_size;
				// The offset is relative to the archive, excluding any prefix.
				offset = unzGetOffset64(zip->handle);
				if (offset > INT_MAX) {
					goto fail;
				}
				pf->filepos = (int64_t)offset;
				zip->numfiles++;
			}
		}

		r = unzGoToNextFile (zip->handle);
		if (r == UNZ_END_OF_LIST_OF_FILE) {
			break;
		} else if (r != UNZ_OK) {
			goto fail;
		}
	}

	zip->references = 1;
	zip->currentfile = NULL;

	return zip;

fail:
	if (zip->handle)
		unzClose(zip->handle);
	Q_free(zip->files);
	Q_free(zip);
	return NULL;
}

// The OpenNew slot for pk3 and pk4 files, which minizip opens again by path.
static void *FSZIP_LoadZipFile(vfsfile_t *packhandle, const char *desc)
{
	return FSZIP_Open(packhandle, desc, false, NULL);
}

// Opens the zip read through file, which may have other data in front of it.
// accept, if set, gets each entry's lowercased name and size, false drops it.
// Returns a zipfilefuncs handle that owns file, or NULL, leaving file to the caller.
void *FSZIP_LoadFromVFS(vfsfile_t *file, const char *desc, qbool (*accept)(const char *name, unsigned long size))
{
	return FSZIP_Open(file, desc, true, accept);
}

searchpathfuncs_t zipfilefuncs = {
	FSZIP_PrintPath,
	FSZIP_ClosePath,
	FSZIP_BuildHash,
	FSZIP_FLocate,
	FSZIP_EnumerateFiles,
	FSZIP_LoadZipFile,
	FSZIP_OpenVFS
};

#endif // WITH_ZIP
