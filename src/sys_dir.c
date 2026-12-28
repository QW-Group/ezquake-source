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

#include "common.h"
#include <pcre2.h>
#include <string.h>

static dir_t Sys_ListDir(const char *path, const char *ext, int sort_type, qbool read_metadata)
{
	static file_t list[MAX_DIRFILES];
	dir_t result = { 0 };
	sys_dir_t *dir;
	const char *name;
	pcre2_code *pattern = NULL;
	pcre2_match_data *data = NULL;
	int status;

	result.files = list;
	memset(list, 0, sizeof(list));
	if (strcmp(ext, ".*")) {
		int error;
		PCRE2_SIZE offset;

		pattern = pcre2_compile((PCRE2_SPTR)ext, PCRE2_ZERO_TERMINATED, PCRE2_CASELESS, &error, &offset, NULL);
		if (!pattern) {
			PCRE2_UCHAR message[256];
			pcre2_get_error_message(error, message, sizeof(message));
			Com_Printf("Sys_listdir: pcre2_compile(%s) error: %s at offset %zu\n", ext, message, (size_t)offset);
			result.incomplete = result.names_incomplete = true;
			return result;
		}
		data = pcre2_match_data_create_from_pattern(pattern, NULL);
		if (!data) {
			pcre2_code_free(pattern);
			result.incomplete = result.names_incomplete = true;
			return result;
		}
	}

	status = Sys_DirOpen(path, &dir);
	if (status > 0) {
		while ((status = Sys_DirNext(dir, &name)) > 0) {
			file_t *file = &list[result.numfiles];

			if (!strcmp(name, ".") || !strcmp(name, "..")) {
				continue;
			}
			if (pattern) {
				int match = pcre2_match(pattern, (PCRE2_SPTR)name, strlen(name), 0, 0, data, NULL);
				if (match == PCRE2_ERROR_NOMATCH) {
					continue;
				}
				if (match < 0) {
					Com_Printf("Sys_listdir: pcre2_match(%s, %s) error code: %d\n", ext, name, match);
					result.names_incomplete = true;
					continue;
				}
			}
			result.matched = true;
			// Leave room for the sentinel. Never return a truncated name:
			// callers may use this list to remove files.
			if (result.numfiles == MAX_DIRFILES - 1) {
				result.names_incomplete = true;
				break;
			}
			if (strlen(name) >= sizeof(file->name)) {
				result.names_incomplete = true;
				continue;
			}
			if (read_metadata) {
				sys_dirinfo_t info;

				if (!Sys_DirInfo(dir, &info)) {
					// Keep unresolved links in the legacy list and its demo numbering.
					// Their targets cannot be included in the directory quota.
					if (!Sys_DirIsSymlink(dir)) {
						result.names_incomplete = true;
						continue;
					}
					result.incomplete = true;
					info.directory = false;
					info.mtime = (time_t)-1;
					info.size = 0;
				}
				file->isdir = info.directory;
				if (file->isdir) {
					++result.numdirs;
				}
				else {
					file->time = (int)info.mtime;
					file->size = info.size;
					if (info.size > INT64_MAX - result.size) {
						result.incomplete = true;
					}
					else {
						result.size += info.size;
					}
				}
			}
			strlcpy(file->name, name, sizeof(file->name));
			++result.numfiles;
		}
		Sys_DirClose(dir);
	}
	if (status < 0) {
		result.names_incomplete = true;
	}
	result.incomplete = result.incomplete || result.names_incomplete;
	pcre2_match_data_free(data);
	pcre2_code_free(pattern);

#ifndef CLIENTONLY
	if (sort_type == SORT_BY_DATE || sort_type == SORT_BY_NAME) {
		qsort(list, result.numfiles, sizeof(*list), sort_type == SORT_BY_DATE ? Sys_compare_by_date : Sys_compare_by_name);
	}
#endif
	return result;
}

dir_t Sys_listdir(const char *path, const char *ext, int sort_type)
{
	return Sys_ListDir(path, ext, sort_type, true);
}

dir_t Sys_listdir_no_metadata(const char *path, const char *ext)
{
	return Sys_ListDir(path, ext, SORT_NO, false);
}

int Sys_EnumerateFiles(const char *gpath, const char *match, sys_enum_cb_t func, void *parm)
{
	const char *slash = strrchr(match, '/');
	size_t prefix = slash ? (size_t)(slash + 1 - match) : 0;
	const char *name;
	sys_dir_t *dir;
	char path[MAX_OSPATH];
	int status, result = true;

	if (prefix >= sizeof(path) ||
		!FS_FormatOSPath(path, sizeof(path), "%s/%.*s", gpath, (int)prefix, match)) {
		return SYS_ENUM_INCOMPLETE;
	}
	status = Sys_DirOpen(path, &dir);
	if (status <= 0) {
		// Missing optional roots have no files. An unreadable directory
		// may still allow opening a file by name.
		return status == 0 ? true : SYS_ENUM_INCOMPLETE;
	}

	while ((status = Sys_DirNext(dir, &name)) > 0) {
		sys_dirinfo_t info;
		char file[MAX_OSPATH];

		if (*name == '.' || !wildcmp(match + prefix, name)) {
			continue;
		}
		if (!Sys_DirInfo(dir, &info) ||
			!FS_FormatOSPath(file, sizeof(file), "%.*s%s%s", (int)prefix, match, name, info.directory ? "/" : "")) {
			result = SYS_ENUM_INCOMPLETE;
			continue;
		}
		if (!func(file, info.size, parm)) {
			result = false;
			break;
		}
	}
	Sys_DirClose(dir);
	return status < 0 ? SYS_ENUM_INCOMPLETE : result;
}
