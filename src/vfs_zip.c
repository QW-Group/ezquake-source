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
#include <errno.h>
#include <zip.h>

// libzip borrows a seekable range. The archive owner closes the VFS file.
typedef struct {
	vfsfile_t *file;
	int64_t base, length;
	zip_error_t error;
} zip_source_vfs_t;

static zip_int64_t FSZIP_Source(void *opaque, void *data, zip_uint64_t size, zip_source_cmd_t cmd)
{
	zip_source_vfs_t *src = opaque;
	zip_stat_t *info = data;
	int64_t pos;
	int count;

	switch (cmd) {
	case ZIP_SOURCE_SUPPORTS:
		return ZIP_SOURCE_SUPPORTS_SEEKABLE;
	case ZIP_SOURCE_STAT:
		if (size < sizeof(*info)) {
			break;
		}
		zip_stat_init(info);
		info->valid = ZIP_STAT_SIZE;
		info->size = src->length;
		return sizeof(*info);
	case ZIP_SOURCE_OPEN:
	case ZIP_SOURCE_SEEK:
		pos = 0;
		if (cmd == ZIP_SOURCE_SEEK) {
			pos = VFS_TELL(src->file);
			if (pos < src->base) {
				break;
			}
			pos = zip_source_seek_compute_offset(pos - src->base, src->length, data, size, &src->error);
			if (pos < 0) {
				return -1;
			}
		}
		if (VFS_SEEK(src->file, src->base + pos, SEEK_SET)) {
			zip_error_set(&src->error, ZIP_ER_SEEK, EIO);
			return -1;
		}
		return 0;
	case ZIP_SOURCE_TELL:
		pos = VFS_TELL(src->file);
		if (pos >= src->base) {
			return pos - src->base;
		}
		break;
	case ZIP_SOURCE_READ:
		pos = VFS_TELL(src->file);
		if (pos < src->base || pos - src->base > src->length) {
			break;
		}
		size = min(size, (zip_uint64_t)(src->length - (pos - src->base)));
		if (!size) {
			return 0;
		}
		count = VFS_READ(src->file, data, (int)min(size, (zip_uint64_t)INT_MAX), NULL);
		if (count > 0) {
			return count;
		}
		break;
	case ZIP_SOURCE_ERROR:
		return zip_error_to_data(&src->error, data, size);
	case ZIP_SOURCE_CLOSE:
		return 0;
	case ZIP_SOURCE_FREE:
		zip_error_fini(&src->error);
		Q_free(src);
		return 0;
	default:
		zip_error_set(&src->error, ZIP_ER_OPNOTSUPP, 0);
		return -1;
	}

	zip_error_set(&src->error, ZIP_ER_READ, EIO);
	return -1;
}

static zip_t *FSZIP_OpenRange(vfsfile_t *file, int64_t base, int64_t length)
{
	zip_source_vfs_t *src = Q_malloc(sizeof(*src));
	zip_source_t *source;
	zip_t *archive;

	src->file = file;
	src->base = base;
	src->length = length - base;
	zip_error_init(&src->error);
	source = zip_source_function_create(FSZIP_Source, src, NULL);
	if (!source) {
		FSZIP_Source(src, NULL, 0, ZIP_SOURCE_FREE);
		return NULL;
	}
	archive = zip_open_from_source(source, ZIP_RDONLY, NULL);
	if (!archive) {
		zip_source_free(source);
	}
	return archive;
}

#define FSZIP_MIN_CENTRAL_ENTRY_SIZE 46
#define FSZIP_MAX_VFS_ENTRIES 65535

static uint64_t FSZIP_ReadLE(const byte *p, int bytes)
{
	uint64_t value = 0;

	while (bytes) {
		value = (value << 8) | p[--bytes];
	}
	return value;
}

// Offsets can be relative to the ZIP or to the whole BSP/demo. Derive their
// origin from the central directory, even when there is padding before the ZIP.
static int64_t FSZIP_FindBase(vfsfile_t *file, int64_t floor, int64_t length, int64_t *entries)
{
	// Maximum comment, end record, ZIP64 locator and minimum ZIP64 end record.
	int size = (int)min(length - floor, 65535 + 22 + 20 + 56);
	byte *tail = Q_malloc(size);
	int64_t result = -1;
	int i;

	if (VFS_SEEK(file, length - size, SEEK_SET) || !VFS_ReadExact(file, tail, size)) {
		goto done;
	}

	for (i = size - 22; i >= 0; --i) {
		const byte *end = tail + i;
		int64_t at = length - size + i;
		uint64_t count, bytes, offset;
		int64_t directory, base;
		qbool zip64;

		if (memcmp(end, "PK\005\006", 4) || FSZIP_ReadLE(end + 20, 2) > (uint64_t)(size - i - 22)) {
			continue;
		}
		zip64 = i >= 20 && !memcmp(end - 20, "PK\006\007", 4);
		if (zip64) {
			// The variable-length ZIP64 end record ends at the locator.
			int j = i - 20 - 56;
			byte header[56];
			const byte *record;

			if (at - floor < 20 + 56 || FSZIP_ReadLE(end - 16, 4) || FSZIP_ReadLE(end - 4, 4) != 1) {
				continue;
			}
			for (; j >= 0; --j) {
				if (!memcmp(tail + j, "PK\006\006", 4) && FSZIP_ReadLE(tail + j + 4, 8) == (uint64_t)(i - 20 - j - 12)) {
					break;
				}
			}
			if (j >= 0) {
				record = tail + j;
				at = length - size + j;
			}
			else {
				// A long comment can push the record outside the tail.
				// An absolute locator still gives us its exact address.
				uint64_t address = FSZIP_ReadLE(end - 12, 8);

				if (address < (uint64_t)floor || address > (uint64_t)(at - 20 - 56) ||
				    address >= (uint64_t)(length - size) ||
				    VFS_SEEK(file, (int64_t)address, SEEK_SET) || !VFS_ReadExact(file, header, sizeof(header)) ||
				    memcmp(header, "PK\006\006", 4) || FSZIP_ReadLE(header + 4, 8) != (uint64_t)(at - 20 - 12) - address) {
					continue;
				}
				record = header;
				at = (int64_t)address;
			}
			count = FSZIP_ReadLE(record + 32, 8);
			if (FSZIP_ReadLE(record + 16, 8) || FSZIP_ReadLE(record + 24, 8) != count) {
				continue;
			}
			bytes = FSZIP_ReadLE(record + 40, 8);
			offset = FSZIP_ReadLE(record + 48, 8);
		}
		else {
			count = FSZIP_ReadLE(end + 10, 2);
			if (FSZIP_ReadLE(end + 4, 4) || FSZIP_ReadLE(end + 8, 2) != count) {
				continue; // multi-disk
			}
			bytes = FSZIP_ReadLE(end + 12, 4);
			offset = FSZIP_ReadLE(end + 16, 4);
		}
		if (!count || count > bytes / FSZIP_MIN_CENTRAL_ENTRY_SIZE || bytes > (uint64_t)(at - floor)) {
			continue;
		}
		directory = at - (int64_t)bytes;
		if (offset > (uint64_t)directory) {
			continue;
		}
		base = directory - (int64_t)offset;
		if ((base && base < floor) || (zip64 && FSZIP_ReadLE(end - 12, 8) != (uint64_t)(at - base))) {
			continue;
		}
		*entries = (int64_t)count;
		result = base;
		break;
	}
done:
	Q_free(tail);
	return result;
}

// A negative floor denotes a standalone archive. Try the entire file first,
// then retry with a slice for prefixed packages using ZIP-relative offsets.
static zip_t *FSZIP_OpenArchive(vfsfile_t *file, int64_t floor)
{
	int64_t length = VFS_GETLEN(file);
	int64_t base, entries;
	zip_t *archive;

	if (length <= 22 || floor > length - 22) {
		return NULL;
	}
	if (floor < 0) {
		archive = FSZIP_OpenRange(file, 0, length);
		if (archive) {
			return archive;
		}
	}
	base = FSZIP_FindBase(file, max(floor, 0), length, &entries);
	if (base < 0 || (!base && floor < 0) || (floor > 0 && entries > FSZIP_MAX_VFS_ENTRIES)) {
		return NULL;
	}
	archive = FSZIP_OpenRange(file, base, length);
	if (archive && zip_get_num_entries(archive, 0) != entries) {
		zip_discard(archive);
		return NULL;
	}
	return archive;
}

// A full read must reach EOF so libzip can finish checking the CRC.
// With neither destination, just advance a newly opened reader.
static qbool FSZIP_Read(zip_file_t *reader, int64_t left, byte *data, vfsfile_t *temp)
{
	byte buffer[8192];

	while (left > 0) {
		int wanted = (int)min(left, data ? INT_MAX : (int64_t)sizeof(buffer));
		zip_int64_t got = zip_fread(reader, data ? data : buffer, wanted);

		if (got <= 0 || got > wanted || (temp && !VFS_WriteExact(temp, buffer, (size_t)got))) {
			return false;
		}
		if (data) {
			data += got;
		}
		left -= got;
	}
	return (!data && !temp) || zip_fread(reader, buffer, 1) == 0;
}

static zip_file_t *FSZIP_OpenEntry(zip_t *archive, zip_uint64_t index, zip_stat_t *info)
{
	if (zip_stat_index(archive, index, ZIP_FL_ENC_RAW, info) ||
	    !(info->valid & ZIP_STAT_ENCRYPTION_METHOD) || info->encryption_method != ZIP_EM_NONE ||
	    !(info->valid & ZIP_STAT_COMP_METHOD) ||
	    (info->comp_method != ZIP_CM_STORE && info->comp_method != ZIP_CM_DEFLATE)) {
		return NULL;
	}
	return zip_fopen_index(archive, index, 0);
}

#ifndef SERVERONLY
// Standalone demo archives do not need the mounted package index.
struct fs_zip_s {
	zip_t *handle;
	vfsfile_t *owned;
	zip_int64_t next, count;
};

qbool FS_IsArchive(const char *path)
{
	return !strcasecmp(COM_FileExtension(path), "zip");
}

fs_zip_t *FS_ZipOpen(const char *name, vfsfile_t *file)
{
	vfsfile_t *raw = file ? file : VFSOS_Open(name, "rb");
	zip_t *handle = raw ? FSZIP_OpenArchive(raw, file ? 0 : -1) : NULL;
	fs_zip_t *zip;

	if (!handle) {
		if (!file && raw) {
			VFS_CLOSE(raw);
		}
		return NULL;
	}

	zip = Q_malloc(sizeof(*zip));
	zip->handle = handle;
	zip->owned = file ? NULL : raw;
	zip->count = zip_get_num_entries(handle, 0);
	zip->next = 0;
	return zip;
}

void FS_ZipClose(fs_zip_t *zip)
{
	if (zip) {
		zip_discard(zip->handle);
		if (zip->owned) {
			VFS_CLOSE(zip->owned);
		}
		Q_free(zip);
	}
}

void *FS_ZipUnpackOneFileToMemory(fs_zip_t *zip, const char *name, size_t limit, size_t *unpacked_length)
{
	zip_int64_t i;

	if (!zip || !name) {
		return NULL;
	}
	for (i = 0; i < zip->count; ++i) {
		const char *entry = zip_get_name(zip->handle, i, ZIP_FL_ENC_RAW);
		zip_stat_t info;
		zip_file_t *reader;
		byte *data;
		size_t size;
		qbool ok;

		// Preserve the platform's historical first-match rule.
#if (defined(__unix__) || defined(__unix)) && !defined(__CYGWIN__)
		if (!entry || strcmp(entry, name)) {
#else
		if (!entry || strcasecmp(entry, name)) {
#endif
			continue;
		}
		reader = FSZIP_OpenEntry(zip->handle, i, &info);
		if (!reader) {
			return NULL;
		}
		if (!(info.valid & ZIP_STAT_SIZE) || info.size > PTRDIFF_MAX || info.size > limit) {
			zip_fclose(reader);
			return NULL;
		}
		size = (size_t)info.size;
		data = Q_tryrealloc(NULL, size ? size : 1);
		ok = data && FSZIP_Read(reader, size, data, NULL);
		if (zip_fclose(reader) || !ok) {
			Q_free(data);
			return NULL;
		}
		*unpacked_length = size;
		return data;
	}
	return NULL;
}

int FS_ZipGetNextFile(fs_zip_t *zip, sys_dirent *ent)
{
	while (zip->next < zip->count) {
		zip_stat_t info;
		struct tm *modified;

		if (zip_stat_index(zip->handle, zip->next++, ZIP_FL_ENC_RAW, &info) ||
		    !(info.valid & ZIP_STAT_NAME) || !(info.valid & ZIP_STAT_SIZE)) {
			return -1;
		}
		if (strlen(info.name) >= sizeof(ent->fname) || info.size > INT64_MAX) {
			continue;
		}

		strlcpy(ent->fname, info.name, sizeof(ent->fname));
		ent->size = (int64_t)info.size;
		ent->directory = ent->hidden = false;
		memset(&ent->time, 0, sizeof(ent->time));
		if ((info.valid & ZIP_STAT_MTIME) && (modified = localtime(&info.mtime))) {
			UnixtimeToWintime(&ent->time, modified);
		}
		return 1;
	}
	return 0;
}

int FS_ZipGetFirst(fs_zip_t *zip, sys_dirent *ent)
{
	zip->next = 0;
	return FS_ZipGetNextFile(zip, ent);
}

#endif // !SERVERONLY

//==========================================
// ZIP file (*.zip, *.pk3) - VFS Functions
//==========================================
typedef struct {
	char filename[MAX_OSPATH];
	zip_t *handle;
	int numfiles;
	packfile_t *files;
	vfsfile_t *raw;
	int references;
} zipfile_t;

typedef struct {
	vfsfile_t funcs;
	zipfile_t *parent;
	zip_uint64_t index;
	zip_file_t *reader;
	vfsfile_t *temp;
	int64_t pos, length;
	qbool stored;
	qbool failed;
} vfszip_t;

static int VFSZIP_ReadBytes(vfsfile_t *file, void *buffer, int count, vfserrno_t *err)
{
	vfszip_t *vfsz = (vfszip_t *)file;
	zip_int64_t got = 0;

	if (vfsz->temp) {
		return VFS_READ(vfsz->temp, buffer, count, err);
	}
	if (count > 0 && !vfsz->failed) {
		got = zip_fread(vfsz->reader, buffer, count);
		if (got < 0 || got > vfsz->length - vfsz->pos || (!got && vfsz->pos < vfsz->length)) {
			vfsz->failed = true;
			got = 0;
		}
		vfsz->pos += got;
	}
	if (err) {
		*err = (got || count <= 0) ? VFSERR_NONE : VFSERR_EOF;
	}
	return (int)got;
}

static int64_t VFSZIP_Tell(vfsfile_t *file)
{
	vfszip_t *vfsz = (vfszip_t *)file;

	return vfsz->temp ? VFS_TELL(vfsz->temp) : vfsz->pos;
}

static int VFSZIP_Seek(vfsfile_t *file, int64_t offset, int whence)
{
	vfszip_t *vfsz = (vfszip_t *)file;
	int64_t current = VFSZIP_Tell(file);
	int64_t pos = VFS_SeekPosition(current, vfsz->length, offset, whence);
	zip_file_t *reader;
	vfsfile_t *temp;

	if (pos < 0 || vfsz->failed) {
		return -1;
	}
	if (pos == current) {
		return 0;
	}
	if (vfsz->temp) {
		return VFS_SEEK(vfsz->temp, pos, SEEK_SET);
	}

	if (vfsz->stored) {
		if (zip_fseek(vfsz->reader, pos, SEEK_SET)) {
			return -1;
		}
		vfsz->pos = pos;
		return 0;
	}

	// Keep the original stream intact until the replacement is ready.
	reader = zip_fopen_index(vfsz->parent->handle, vfsz->index, 0);
	if (!reader) {
		return -1;
	}
	// Reopening a deflated entry already positions it at the start.
	temp = pos ? FS_OpenTemp() : NULL;
	if (temp) {
		qbool ok = FSZIP_Read(reader, vfsz->length, NULL, temp);

		if (zip_fclose(reader) || !ok || VFS_SEEK(temp, pos, SEEK_SET)) {
			VFS_CLOSE(temp);
			return -1;
		}
		reader = NULL;
	}
	else if (pos && !FSZIP_Read(reader, pos, NULL, NULL)) {
		zip_fclose(reader);
		return -1;
	}

	if (zip_fclose(vfsz->reader)) {
		vfsz->failed = true;
	}
	vfsz->reader = reader;
	vfsz->temp = temp;
	vfsz->pos = pos;
	return vfsz->failed ? -1 : 0;
}

static int64_t VFSZIP_GetLen (struct vfsfile_s *file)
{
	vfszip_t *vfsz = (vfszip_t*)file;
	return vfsz->length;
}

static void FSZIP_ClosePath(void *handle);
static qbool VFSZIP_Close(vfsfile_t *file)
{
	vfszip_t *vfsz = (vfszip_t *)file;
	qbool ok = vfsz->temp ? VFS_CLOSE(vfsz->temp) : zip_fclose(vfsz->reader) == 0;

	ok = ok && !vfsz->failed;
	FSZIP_ClosePath(vfsz->parent);
	Q_free(vfsz);
	return ok;
}

static vfsfile_t *FSZIP_OpenVFS(void *handle, flocation_t *loc, char *mode)
{
	zipfile_t *zip = handle;
	packfile_t *pf = &zip->files[loc->index];
	vfszip_t *vfsz;
	zip_stat_t info;
	zip_file_t *reader;

	if (strcmp(mode, "rb")) {
		return NULL;
	}
	reader = FSZIP_OpenEntry(zip->handle, pf->filepos, &info);
	if (!reader) {
		return NULL;
	}
	vfsz = Q_calloc(1, sizeof(*vfsz));
	vfsz->parent = zip;
	vfsz->reader = reader;
	vfsz->index = pf->filepos;
	vfsz->length = pf->filelen;
	vfsz->stored = info.comp_method == ZIP_CM_STORE;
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

	zip_discard(zip->handle);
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
			loc->offset = 0;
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

// The caller retains ownership of raw if mounting fails.
static void *FSZIP_Open(vfsfile_t *raw, const char *desc, int64_t floor, qbool (*accept)(const char *name, int64_t size))
{
	zip_t *archive = FSZIP_OpenArchive(raw, floor);
	zip_int64_t count;
	zipfile_t *zip;
	int i;

	if (!archive) {
		return NULL;
	}
	count = zip_get_num_entries(archive, 0);
	if (count <= 0 || count > VFS_GETLEN(raw) / FSZIP_MIN_CENTRAL_ENTRY_SIZE ||
	    count > (int64_t)(INT_MAX / sizeof(packfile_t)) || (floor >= 0 && count > FSZIP_MAX_VFS_ENTRIES)) {
		zip_discard(archive);
		return NULL;
	}

	zip = Q_calloc(1, sizeof(*zip));
	strlcpy(zip->filename, desc, sizeof(zip->filename));
	zip->handle = archive;
	zip->raw = raw;
	zip->references = 1;
	zip->files = Q_malloc((size_t)count * sizeof(packfile_t));
	for (i = 0; i < count; ++i) {
		packfile_t *pf = &zip->files[zip->numfiles];
		zip_stat_t info;

		if (zip_stat_index(archive, i, ZIP_FL_ENC_RAW, &info) ||
		    !(info.valid & ZIP_STAT_NAME) || !(info.valid & ZIP_STAT_SIZE)) {
			zip_discard(archive);
			Q_free(zip->files);
			Q_free(zip);
			return NULL;
		}
		if (strlen(info.name) >= sizeof(pf->name) || info.size > INT64_MAX) {
			continue;
		}
		strlcpy(pf->name, info.name, sizeof(pf->name));
		pf->filelen = (int64_t)info.size;
		if (accept) {
			Q_strlwr(pf->name);
			if (!accept(pf->name, pf->filelen)) {
				continue;
			}
		}
		// Filtering changes the table index. Keep the original libzip index.
		pf->filepos = i;
		++zip->numfiles;
	}
	return zip;
}

static void *FSZIP_LoadZipFile(vfsfile_t *packhandle, const char *desc)
{
	return FSZIP_Open(packhandle, desc, -1, NULL);
}

void *FSZIP_LoadFromVFS(vfsfile_t *file, const char *desc, int64_t floor, qbool (*accept)(const char *name, int64_t size))
{
	return FSZIP_Open(file, desc, floor, accept);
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
