#include "quakedef.h"
#include "sb_source_file.h"
#include "vfs.h"
#include <ctype.h>
#include <inttypes.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#define SB_LOCAL_CATALOG "ezquake/sb/sources.txt"
#define SB_SOURCE_CACHE_MAX_ADDRESSES 262144

static const char sb_source_cache_version[] = "EZQUAKE SOURCE CACHE 1";

static int SB_ReadLine(FILE *file, char *line, size_t capacity)
{
	size_t length = 0;
	int c;

	while ((c = fgetc(file)) != EOF && c != '\n') {
		if (c == 0 || length == capacity - 1)
			return -1;
		line[length++] = (char)c;
	}
	line[length] = 0;
	if (ferror(file))
		return -1;
	return c != EOF || length != 0;
}

typedef struct {
	qbool skipped, invalid;
} sb_file_lines_t;

static qbool SB_ParseFileLine(sb_list_input_t *list, sb_file_lines_t *lines, const char *line)
{
	sb_line_result_t result;

	while (isspace((unsigned char)*line))
		++line;
	// The editor serializes addresses only, so it cannot round-trip these lines.
	if (*line == '#' || (line[0] == '/' && line[1] == '/')) {
		lines->skipped = true;
		return true;
	}
	result = SB_ListParseLine(list, line);
	if (result == SB_LINE_INVALID) {
		lines->invalid = true;
		lines->skipped = true;
	}
	return result != SB_LINE_ERROR;
}

static qbool SB_FinishFileList(sb_list_input_t *list, const sb_file_lines_t *lines)
{
	// Empty and comment-only files are valid. A wholly malformed file is not.
	if (lines->invalid && !list->numeric.count && !list->name_count)
		return false;
	SB_ListFinish(list);
	return true;
}

qbool SB_ListFileRead(const char *path, sb_list_input_t *list, qbool *editable)
{
	FILE *file = Sys_FOpenRegular(path);
	sb_file_lines_t lines = { 0 };
	char line[SB_LIST_LINE_SIZE];
	int result;

	if (!file)
		return false;
	while ((result = SB_ReadLine(file, line, sizeof(line))) > 0) {
		if (!SB_ParseFileLine(list, &lines, line)) {
			result = -1;
			break;
		}
	}
	if (editable)
		*editable = !lines.skipped;
	if (fclose(file) != 0 || result < 0)
		return false;
	return SB_FinishFileList(list, &lines);
}

qbool SB_ListReadGameFile(const char *path, sb_list_input_t *list)
{
	vfsfile_t *file = FS_OpenVFS(path, "rb", FS_GAME);
	sb_file_lines_t lines = { 0 };
	char block[4096], line[SB_LIST_LINE_SIZE];
	int64_t remaining;
	size_t length = 0;
	qbool ok = false;

	if (!file)
		return false;
	// VFS_GETS cannot distinguish a truncated archive entry from a final line.
	remaining = VFS_GETLEN(file);
	if (remaining < 0) {
		goto done;
	}
	while (remaining) {
		int wanted = (int)min(remaining, (int)sizeof(block));
		int count = VFS_READ(file, block, wanted, NULL);
		int i;

		if (count <= 0 || count > wanted)
			goto done;
		remaining -= count;
		for (i = 0; i < count; ++i) {
			if (block[i] == '\n') {
				line[length] = 0;
				if (!SB_ParseFileLine(list, &lines, line))
					goto done;
				length = 0;
			} else {
				if (!block[i] || length == sizeof(line) - 1)
					goto done;
				line[length++] = block[i];
			}
		}
	}
	if (length) {
		line[length] = 0;
		if (!SB_ParseFileLine(list, &lines, line))
			goto done;
	}
	ok = SB_FinishFileList(list, &lines);
done:
	VFS_CLOSE(file);
	return ok;
}

// Check each existing directory below basedir before creating parents, then
// require all of them to be real directories before opening the new file.
static qbool SB_ListParents(char *path, qbool allow_missing)
{
	char *slash;

	for (slash = path + strlen(com_basedir) + 1; (slash = strchr(slash, '/')) != NULL; ++slash) {
		qbool ok;
#ifdef _WIN32
		DWORD attributes;

		*slash = 0;
		attributes = GetFileAttributesA(path);
		if (attributes == INVALID_FILE_ATTRIBUTES) {
			DWORD error = GetLastError();

			ok = allow_missing && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
		} else {
			ok = (attributes & FILE_ATTRIBUTE_DIRECTORY) && !(attributes & FILE_ATTRIBUTE_REPARSE_POINT);
		}
#else
		struct stat st;

		*slash = 0;
		ok = !lstat(path, &st) ? S_ISDIR(st.st_mode) : allow_missing && errno == ENOENT;
#endif
		*slash = '/';
		if (!ok)
			return false;
	}
	return true;
}

static qbool SB_EmptyListIdentity(FILE *file, uint64_t *device, uint64_t *id, uint64_t *changed)
{
#ifdef _WIN32
	BY_HANDLE_FILE_INFORMATION info;

	if (!GetFileInformationByHandle((HANDLE)_get_osfhandle(_fileno(file)), &info) ||
	    info.nFileSizeHigh || info.nFileSizeLow || info.nNumberOfLinks != 1)
		return false;
	*changed = ((uint64_t)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime;
	*device = info.dwVolumeSerialNumber;
	*id = ((uint64_t)info.nFileIndexHigh << 32) | info.nFileIndexLow;
#else
	struct stat st;

	if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode) || st.st_size || st.st_nlink != 1)
		return false;
#ifdef __APPLE__
	*changed = (uint64_t)st.st_ctimespec.tv_sec * 1000000000 + st.st_ctimespec.tv_nsec;
#else
	*changed = (uint64_t)st.st_ctim.tv_sec * 1000000000 + st.st_ctim.tv_nsec;
#endif
	*device = st.st_dev;
	*id = st.st_ino;
#endif
	return true;
}

static qbool SB_ListPathRegular(const char *path, qbool allow_missing)
{
#ifdef _WIN32
	DWORD attributes = GetFileAttributesA(path);

	if (attributes == INVALID_FILE_ATTRIBUTES) {
		DWORD error = GetLastError();

		return allow_missing && (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND);
	}
	return !(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
#else
	struct stat st;

	return !lstat(path, &st) ? S_ISREG(st.st_mode) : allow_missing && errno == ENOENT;
#endif
}

qbool SB_NewListNameAllowed(const char *name)
{
	const char *part = name, *end;
	char path[MAX_OSPATH];
	size_t first = strcspn(name, "/");

	if (strpbrk(name, "\\:") || (first == strlen("sources.txt") && !strncasecmp(name, "sources.txt", first)) ||
	    !strncasecmp(name, "sources.txt.", strlen("sources.txt.")) || (first == strlen("source-cache") && !strncasecmp(name, "source-cache", first)))
		return false;
	do {
		size_t length;

		end = strchr(part, '/');
		length = end ? (size_t)(end - part) : strlen(part);
		if (!length || part[length - 1] == '.' || part[length - 1] == ' ')
			return false;
		if (end)
			part = end + 1;
	} while (end);
	return FS_FormatOSPath(path, sizeof(path), "%s/ezquake/sb/%s", com_basedir, name) &&
	       SB_ListParents(path, true) && SB_ListPathRegular(path, true);
}

qbool SB_CreateListFile(const char *name, sb_created_list_t *created)
{
	FILE *file;
	qbool ok;

	if (!FS_FormatOSPath(created->path, sizeof(created->path), "%s/ezquake/sb/%s", com_basedir, name) ||
	    !SB_ListParents(created->path, true))
		return false;
	FS_CreatePath(created->path);
	if (!SB_ListParents(created->path, false))
		return false;
	file = Sys_FOpenExclusive(created->path);
	if (!file)
		return false;
	// Hold a second handle across the catalog write so a removed file's
	// identity cannot be recycled before rollback.
	if (SB_EmptyListIdentity(file, &created->device, &created->id, &created->changed))
		created->guard = Sys_FOpenRegular(created->path);
	ok = fclose(file) == 0;
	if (!created->guard)
		Com_Printf("Cannot verify new list %s, leaving it in place\n", name);
	return ok && created->guard;
}

qbool SB_CreatedListUnchanged(sb_created_list_t *created)
{
	uint64_t device, id, changed;
	FILE *file;
	qbool same;

	if (!created->guard || !SB_ListParents(created->path, false) || !SB_ListPathRegular(created->path, false))
		return false;
	file = Sys_FOpenRegular(created->path);
	if (!file)
		return false;
	same = SB_EmptyListIdentity(file, &device, &id, &changed) &&
	       device == created->device && id == created->id && changed == created->changed;
	return !fclose(file) && same;
}

void SB_FinishListFile(sb_created_list_t *created, qbool saved)
{
	qbool unchanged;

	if (!created->guard)
		return;
	unchanged = !saved && SB_CreatedListUnchanged(created);
	if (fclose(created->guard))
		unchanged = false;
	if (!saved && (!unchanged || Sys_remove(created->path)))
		Com_Printf("Could not safely remove new list %s\n", created->path);
}

static FILE *SB_OpenTemporary(const char *path, char *temporary, size_t capacity)
{
	unsigned int attempt;

	for (attempt = 0; attempt < 100; ++attempt) {
		FILE *file;

		snprintf(temporary, capacity, "%s.ezq-%u.tmp", path, attempt);
		file = Sys_FOpenExclusive(temporary);
		if (file || errno != EEXIST)
			return file;
	}
	return NULL;
}

qbool SB_ReplaceFile(const char *temporary, const char *path)
{
#ifdef _WIN32
	return MoveFileExA(temporary, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
	return rename(temporary, path) == 0;
#endif
}

static qbool SB_FinishWrite(FILE *file, char *temporary, const char *path, qbool ok)
{
	if (fclose(file) != 0)
		ok = false;
	if (ok)
		ok = SB_ReplaceFile(temporary, path);
	if (!ok)
		Sys_remove(temporary);
	return ok;
}

qbool SB_SourceCacheRead(const char *path, const char *location, sb_list_input_t *list, time_t *loaded)
{
	FILE *file = Sys_FOpenRegular(path);
	char line[MAX_OSPATH];
	uintmax_t stamp, count, i;
	char *end;
	qbool ok = false;

	if (!file)
		return false;
	if (SB_ReadLine(file, line, sizeof(line)) != 1 || strcmp(line, sb_source_cache_version) ||
	    SB_ReadLine(file, line, sizeof(line)) != 1 || strcmp(line, location) ||
	    SB_ReadLine(file, line, sizeof(line)) != 1 || feof(file) || !isdigit((unsigned char)line[0]))
		goto done;
	errno = 0;
	stamp = strtoumax(line, &end, 10);
	if (errno || (time_t)stamp <= 0 || (uintmax_t)(time_t)stamp != stamp ||
	    *end != ' ' || !isdigit((unsigned char)end[1]))
		goto done;
	count = strtoumax(end + 1, &end, 10);
	if (errno || *end || count > SB_SOURCE_CACHE_MAX_ADDRESSES)
		goto done;
	for (i = 0; i < count; ++i) {
		netadr_t address;

		if (SB_ReadLine(file, line, sizeof(line)) != 1 || feof(file) || !NET_ParseNumericAdr(line, &address) ||
		    !address.port || !SB_ListAddNumeric(list, &address))
			goto done;
	}
	if (SB_ReadLine(file, line, sizeof(line)) == 0) {
		SB_ListFinish(list);
		*loaded = (time_t)stamp;
		ok = true;
	}
done:
	fclose(file);
	if (!ok)
		SB_ListFree(list);
	return ok;
}

qbool SB_SourceCacheStage(const char *path, const char *location, const sb_addresses_t *list, time_t loaded,
                          char *temporary, size_t capacity)
{
	FILE *file;
	size_t i;
	qbool ok;

	if (loaded <= 0 || list->count > SB_SOURCE_CACHE_MAX_ADDRESSES)
		return false;
	strlcpy(temporary, path, capacity);
	FS_CreatePath(temporary);
	file = SB_OpenTemporary(path, temporary, capacity);
	if (!file)
		return false;
	ok = fprintf(file, "%s\n%s\n%" PRIu64 " %u\n", sb_source_cache_version, location, (uint64_t)loaded,
	             (unsigned int)list->count) >= 0;
	for (i = 0; ok && i < list->count; ++i)
		ok = fprintf(file, "%s\n", NET_AdrToString(list->addresses[i])) >= 0;
	if (fclose(file) != 0)
		ok = false;
	if (!ok)
		Sys_remove(temporary);
	return ok;
}

qbool SB_ListFileWrite(const char *path, const sb_list_input_t *list)
{
	char temporary[MAX_OSPATH + 32];
	FILE *file;
	qbool ok = true;
	size_t i;
#ifndef _WIN32
	struct stat original;

	if (stat(path, &original) || !S_ISREG(original.st_mode))
		return false;
#endif

	file = SB_OpenTemporary(path, temporary, sizeof(temporary));
	if (!file)
		return false;
#ifndef _WIN32
	ok = fchmod(fileno(file), original.st_mode & 0777) == 0;
#endif
	for (i = 0; ok && i < list->numeric.count; ++i)
		ok = fprintf(file, "%s\n", NET_AdrToString(list->numeric.addresses[i])) >= 0;
	for (i = 0; ok && i < list->name_count; ++i) {
		const sb_server_name_t *name = &list->names[i];

		if (name->port)
			ok = fprintf(file, "%s:%u\n", name->host, (unsigned)name->port) >= 0;
		else
			ok = fprintf(file, "%s\n", name->host) >= 0;
	}
	return SB_FinishWrite(file, temporary, path, ok);
}

qbool SB_AbsoluteFile(const char *path)
{
#ifdef _WIN32
	return (((*path >= 'A' && *path <= 'Z') || (*path >= 'a' && *path <= 'z')) &&
	        path[1] == ':' && (path[2] == '/' || path[2] == '\\')) ||
	       !strncmp(path, "\\\\", 2) || !strncmp(path, "//", 2);
#else
	return *path == '/';
#endif
}

static qbool SB_ParseCatalogLine(const char *line, sb_source_definition_t *definition)
{
	tokenizecontext_t tokens;
	const char *type, *name, *location;

	Cmd_TokenizeStringEx(&tokens, line);
	if (Cmd_ArgcEx(&tokens) != 3)
		return false;
	type = Cmd_ArgvEx(&tokens, 0);
	name = Cmd_ArgvEx(&tokens, 1);
	location = Cmd_ArgvEx(&tokens, 2);
	if (!*name || !*location || strpbrk(name, "\r\n") || strpbrk(location, "\r\n") ||
	    strlcpy(definition->name, name, sizeof(definition->name)) >= sizeof(definition->name) ||
	    strlcpy(definition->location, location, sizeof(definition->location)) >= sizeof(definition->location))
		return false;
	definition->relative_file = false;
	if (!strcasecmp(type, "url")) {
		definition->kind = SB_SOURCE_HTTP;
		return !strncasecmp(location, "http://", 7) || !strncasecmp(location, "https://", 8);
	}
	if (!strcasecmp(type, "master")) {
		definition->kind = SB_SOURCE_MASTER;
		return true;
	}
	definition->kind = SB_SOURCE_FILE;
	if (!strcasecmp(type, "file_abs"))
		return SB_AbsoluteFile(location);
	definition->relative_file = true;
	return !strcasecmp(type, "file") && !SB_AbsoluteFile(location);
}

int SB_CatalogLine(const sb_source_definition_t *definition, char line[SB_CATALOG_LINE_SIZE])
{
	sb_source_definition_t parsed;
	const char *type;
	int length, quoted;

	if (strpbrk(definition->name, "\"\r\n") || strpbrk(definition->location, "\"\r\n"))
		return 0;
	switch (definition->kind) {
	case SB_SOURCE_FILE: type = definition->relative_file ? "file" : "file_abs"; break;
	case SB_SOURCE_HTTP: type = "url"; break;
	case SB_SOURCE_MASTER: type = "master"; break;
	default: return 0;
	}
	// Legacy clients read the third token literally, including any quotes.
	for (quoted = !!strpbrk(definition->location, " \t\v\f"); quoted <= 1; ++quoted) {
		const char *quote = quoted ? "\"" : "";

		length = snprintf(line, SB_CATALOG_LINE_SIZE, "%s \"%s\" %s%s%s\n", type, definition->name,
		                  quote, definition->location, quote);
		if (length > 0 && length < SB_CATALOG_LINE_SIZE && SB_ParseCatalogLine(line, &parsed) &&
		    parsed.kind == definition->kind && parsed.relative_file == definition->relative_file &&
		    !strcmp(parsed.name, definition->name) && !strcmp(parsed.location, definition->location))
			return length;
	}
	return 0;
}

static qbool SB_ReadLocalCatalog(const char *path, sb_catalog_t *catalog)
{
	FILE *file = Sys_FOpenRegular(path);
	int64_t length;
	qbool ok = false;

	if (!file)
		return errno == ENOENT;
	length = FS_FileLength(file);
	if (length >= 0 && length < PTRDIFF_MAX) {
		// A non-NULL buffer distinguishes an empty file from an absent one.
		catalog->length = (size_t)length;
		catalog->data = malloc((size_t)length + 1);
		ok = catalog->data && fread(catalog->data, 1, (size_t)length, file) == (size_t)length &&
			fgetc(file) == EOF && !ferror(file);
	}
	if (fclose(file) != 0)
		ok = false;
	if (!ok) {
		free(catalog->data);
		*catalog = (sb_catalog_t){ 0 };
	}
	return ok;
}

static qbool SB_ReadMountedCatalog(char **data, size_t *length)
{
	vfsfile_t *file = FS_OpenVFS("sb/sources.txt", "rb", FS_GAME);
	size_t pos = 0;
	int64_t size;

	if (!file) {
		return !FS_FLocateFile("sb/sources.txt", NULL);
	}
	size = VFS_GETLEN(file);
	if (size < 0 || size > PTRDIFF_MAX) {
		VFS_CLOSE(file);
		return false;
	}
	*length = (size_t)size;
	*data = malloc(*length ? *length : 1);
	while (*data && pos < *length) {
		int wanted = (int)min(*length - pos, 4096);
		int count = VFS_READ(file, *data + pos, wanted, NULL);

		if (count <= 0 || count > wanted)
			break;
		pos += count;
	}
	VFS_CLOSE(file);
	return pos == *length;
}

qbool SB_CatalogRead(sb_catalog_t *catalog, qbool (*accept)(const sb_source_definition_t *, void *), void *context)
{
	char path[MAX_OSPATH], line[SB_CATALOG_LINE_SIZE];
	char *data;
	size_t pos = 0, number = 0, size;

	if (!FS_FormatOSPath(path, sizeof(path), "%s/%s", com_basedir, SB_LOCAL_CATALOG) ||
	    !SB_ReadLocalCatalog(path, catalog))
		return false;
	data = catalog->data;
	size = catalog->length;
	if (!data && !SB_ReadMountedCatalog(&data, &size)) {
		free(data);
		return false;
	}
	while (pos < size) {
		sb_source_definition_t definition;
		const char *start = data + pos;
		const char *end = memchr(start, '\n', size - pos);
		size_t length = end ? (size_t)(end - start) : size - pos;
		qbool valid = length < sizeof(line) && !memchr(start, 0, length);

		++number;
		pos += length + (end != NULL);
		if (valid) {
			memcpy(line, start, length);
			line[length] = 0;
			start = line;
			while (isspace((unsigned char)*start))
				++start;
			if (!*start || *start == '#' || !strncmp(start, "//", 2))
				continue;
			valid = SB_ParseCatalogLine(start, &definition);
		}
		if (!valid)
			Com_Printf("Invalid source in sources.txt on line %zu\n", number);
		if (!valid || !accept(&definition, context))
			catalog->incomplete = true;
	}
	if (!catalog->data)
		free(data);
	if (catalog->incomplete)
		Com_Printf("sources.txt is read-only. Fix the skipped entries and restart ezQuake.\n");
	return true;
}

static qbool SB_CatalogUnchanged(const char *path, const sb_catalog_t *catalog)
{
	sb_catalog_t current = { 0 };
	qbool same;

	if (!SB_ReadLocalCatalog(path, &current))
		return false;
	same = (current.data != NULL) == (catalog->data != NULL) && current.length == catalog->length &&
	       (!current.length || !memcmp(current.data, catalog->data, current.length));
	free(current.data);
	return same;
}

qbool SB_CatalogWrite(sb_catalog_t *catalog, char **data, size_t length)
{
	char path[MAX_OSPATH];
	char temporary[sizeof(path) + 32];
	FILE *file;
	qbool ok = true;
#ifndef _WIN32
	struct stat original;
#endif

	if (catalog->incomplete || !FS_FormatOSPath(path, sizeof(path), "%s/%s", com_basedir, SB_LOCAL_CATALOG))
		return false;

	FS_CreatePath(path);
	file = SB_OpenTemporary(path, temporary, sizeof(temporary));
	if (!file)
		return false;
#ifndef _WIN32
	if (catalog->data && stat(path, &original) == 0)
		ok = S_ISREG(original.st_mode) && fchmod(fileno(file), original.st_mode & 0777) == 0;
#endif
	if (ok && length)
		ok = fwrite(*data, 1, length, file) == length;
	if (fclose(file) != 0)
		ok = false;
	// Compare immediately before replacement. This is not a lock against other writers.
	if (ok && !SB_CatalogUnchanged(path, catalog)) {
		Com_Printf("sources.txt changed or cannot be read. Restart ezQuake to reload it.\n");
		ok = false;
	}
	if (ok)
		ok = catalog->data ? SB_ReplaceFile(temporary, path) : Sys_RenameNoReplace(temporary, path) == 0;
	if (!ok) {
		Sys_remove(temporary);
		return false;
	}
	free(catalog->data);
	catalog->data = *data;
	catalog->length = length;
	*data = NULL;
	return true;
}
