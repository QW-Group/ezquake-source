/*
This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the included (GNU.txt) GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

    
*/

// sv_demo.c - mvd demo related code

#ifndef CLIENTONLY
#include "qwsvdef.h"
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#ifdef _WIN32
#include <windows.h>
#endif

// minimal cache which can be used for demos, must be few times greater than DEMO_FLUSH_CACHE_IF_LESS_THAN_THIS
#define DEMO_CACHE_MIN_SIZE 0x1000000

// flush demo cache if we have less than this free bytes
#define DEMO_FLUSH_CACHE_IF_LESS_THAN_THIS	65536
#define DEMO_STAGING_DIR ".recording"

/* This slot has no valid player state to use as a delta base. Frame zero is valid. */
#define MVD_NO_PLAYER_FRAME (-1)

static void sv_demoDir_OnChange(cvar_t *cvar, char *value, qbool *cancel);
static void SV_DemoClearOldOnChange(cvar_t *var, char *value, qbool *cancel);
static void OnChange_demo_format(cvar_t *var, char *value, qbool *cancel);
static void OnChange_qtv_stream_max_queue_size(cvar_t *var, char *value, qbool *cancel);

// Maximum queued bytes per QTV stream, configured in KiB.
cvar_t qtv_stream_max_queue_size = {"qtv_stream_max_queue_size", "16384", CVAR_NONE, OnChange_qtv_stream_max_queue_size};

cvar_t  sv_demoUseCache     = {"sv_demoUseCache",   "0"};
cvar_t  sv_demoCacheSize    = {"sv_demoCacheSize",  "0", CVAR_ROM};
cvar_t  sv_demoMaxDirSize   = {"sv_demoMaxDirSize", "524288", 0, SV_SizeLimitOnChange};
#ifdef SERVERONLY
cvar_t  sv_demoClearOld     = {"sv_demoClearOld",   "5", 0, SV_DemoClearOldOnChange};
#else
// The client may store its own recordings in the server demo directory.
cvar_t  sv_demoClearOld     = {"sv_demoClearOld",   "0", 0, SV_DemoClearOldOnChange};
#endif
cvar_t  sv_demoDir          = {"sv_demoDir",        "demos", 0, sv_demoDir_OnChange};
cvar_t  sv_demoDirAlt       = {"sv_demoDirAlt",     "", 0, sv_demoDir_OnChange };
cvar_t  sv_demofps          = {"sv_demofps",        "77"};
cvar_t  sv_demoIdlefps      = {"sv_demoIdlefps",    "10"};
cvar_t  sv_demoPings        = {"sv_demopings",      "3"};
cvar_t  sv_demoMaxSize      = {"sv_demoMaxSize",    "20480", 0, SV_SizeLimitOnChange};
cvar_t  sv_demoExtraNames   = {"sv_demoExtraNames", "0"};
cvar_t sv_demo_format = {"sv_demo_format", "auto", CVAR_NONE, OnChange_demo_format};
cvar_t sv_demo_rd_predinfo = {"sv_demo_rd_predinfo", "0"};

cvar_t	sv_demoPrefix		= {"sv_demoPrefix",		""};
cvar_t	sv_demoSuffix		= {"sv_demoSuffix",		""};
cvar_t	sv_demotxt			= {"sv_demotxt",		"1"};
cvar_t	sv_onrecordfinish	= {"sv_onRecordFinish", "", CVAR_NOTFROMSERVER};

cvar_t	sv_ondemoremove		= {"sv_onDemoRemove",	"", CVAR_NOTFROMSERVER};
cvar_t	sv_demoRegexp		= {"sv_demoRegexp",		"\\.mvd(\\.(gz|bz2|rar|zip))?$"};

cvar_t	sv_silentrecord		= {"sv_silentrecord",   "0"};
// opt-in: record the CSQC stream (svc 76/83, stats 32..255) into MVD/QTV. Off
// by default because stock ezQuake/QTV cannot parse it.
#ifdef SV_HAS_CSQC
cvar_t	sv_mvd_csqc			= {"sv_mvd_csqc",		"0"};
#endif

cvar_t	extralogname		= {"extralogname",		"unset"}; // no sv_ prefix? WTF!

mvddest_t			*singledest;

static qbool SV_DemoDirUsesBasedir(const char *directory)
{
	return !strncmp(directory, "../", 3);
}

// The separators of the system the server runs on. Off Windows a backslash
// is an ordinary character of a file name.
#ifdef _WIN32
#define SV_DEMO_PATH_SEPARATORS "/\\"
#else
#define SV_DEMO_PATH_SEPARATORS "/"
#endif

static qbool SV_DemoPathHasParent(const char *path, const char *separators)
{
	const char *component = path;
	size_t length;

	while (*component) {
		length = strcspn(component, separators);
		if (length == 2 && component[0] == '.' && component[1] == '.') {
			return true;
		}
		component += length;
		if (*component) {
			++component;
		}
	}
	return false;
}

static qbool SV_DemoPathIsRelative(const char *path)
{
	if (*path == '/' || *path == '\\' || strchr(path, ':')) {
		return false;
	}
	return !SV_DemoPathHasParent(path, "/\\");
}

const char *SV_DemoPathRoot(const char **directory)
{
	// Interpret the legacy prefix as a root selector. Do not traverse from
	// the game directory, which may itself be a symbolic link.
	if (SV_DemoDirUsesBasedir(*directory)) {
		*directory += 3;
		return com_basedir;
	}
	return fs_gamedir;
}

char *SV_DemoDirPath(void)
{
	const char *directory = sv_demoDir.string;
	const char *root = SV_DemoPathRoot(&directory);
	return va("%s/%s", root, directory);
}

qbool SV_FormatDemoPath(char *path, size_t size, const char *directory, const char *filename)
{
	const char *root;

	// A parent component in the name leaves the demo directory whichever
	// root is in use. The other tests keep to the basedir root.
	if (!filename || SV_DemoPathHasParent(filename, SV_DEMO_PATH_SEPARATORS)
		|| FS_HasAmbiguousWindowsPath(filename)
		|| (SV_DemoDirUsesBasedir(directory) && !SV_DemoPathIsRelative(filename))) {
		return false;
	}
	root = SV_DemoPathRoot(&directory);
	return FS_FormatOSPath(path, size, "%s/%s/%s", root, directory, filename);
}

static void SV_DemoClearOldOnChange(cvar_t *var, char *value, qbool *cancel)
{
	if (Q_atof(value) > MAX_DEMO_CLEAR_OLD) {
		Con_Printf("%s limited to %d\n", var->name, MAX_DEMO_CLEAR_OLD);
		Cvar_SetValue(var, MAX_DEMO_CLEAR_OLD);
		*cancel = true;
	}
}

static void sv_demoDir_OnChange(cvar_t *cvar, char *value, qbool *cancel)
{
	const char *relative = value;
	qbool from_basedir = SV_DemoDirUsesBasedir(value);

	if (from_basedir) {
		relative += 3;
	}
	if ((cvar == &sv_demoDir && !*relative) || !SV_DemoPathIsRelative(relative)
		|| (from_basedir && (!*relative || FS_HasAmbiguousWindowsPath(relative)
			|| (relative[0] == '.' && (!relative[1] || relative[1] == '/' || relative[1] == '\\'))))) {
		*cancel = true;
		Con_Printf("%s requires a relative demo directory.\n", cvar->name);
	}
}

// Directory listings omit redundant separators and "./" in a demo prefix.
static const char *SV_DemoNextPart(const char *path)
{
	while (*path == '/' || *path == '\\') {
		path++;
		if (*path == '.' && (path[1] == '/' || path[1] == '\\'))
			path++;
	}
	return path;
}

// Compare whole path components, ignoring case and accepting either separator.
static qbool SV_DemoTargetsPath(const mvddest_t *d, const char *path)
{
	const char *target = d->final_path;

	if (!target)
		return false;
	while (*target) {
		size_t len = strcspn(target, "/\\");

		if (len != strcspn(path, "/\\") || strncasecmp(path, target, len))
			return false;
		target = SV_DemoNextPart(target + len);
		path = SV_DemoNextPart(path + len);
	}
	return !*path;
}

// Do not offer files below dot directories, including Windows short names.
qbool SV_DemoIsHiddenName(const char *name)
{
	const char *segment = name;

	if (FS_HasAmbiguousWindowsPath(name))
		return true;
	for (;;) {
		size_t length = strcspn(segment, "/\\");

		if (!segment[length]) // the file name itself
			break;
		if (!length || segment[0] == '.')
			return true;
#ifdef _WIN32
		if (memchr(segment, '~', length))
			return true;
#endif
		segment += length + 1;
	}
	return false;
}

// { MVD writing functions, just wrappers

void MVD_MSG_WriteChar (const int c)
{
	MSG_WriteChar (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, c);
}

void MVD_MSG_WriteByte (const int c)
{
	MSG_WriteByte (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, c);
}

void MVD_MSG_WriteShort (const int c)
{
	MSG_WriteShort (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, c);
}

void MVD_MSG_WriteLong (const int c)
{
	MSG_WriteLong (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, c);
}

void MVD_MSG_WriteFloat (const float f)
{
	MSG_WriteFloat (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, f);
}

void MVD_MSG_WriteString (const char *s)
{
	MSG_WriteString (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, s);
}

void MVD_MSG_WriteCoord (const float f)
{
	MSG_WriteCoord (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, f);
}

void MVD_MSG_WriteAngle (const float f)
{
	MSG_WriteAngle (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, f);
}

void MVD_SZ_Write (const void *data, int length)
{
	SZ_Write (&demo.frames[demo.parsecount&UPDATE_MASK]._buf_, data, length);
}

// }

static char *SV_RecordTxtPath(const char *mvd_path)
{
	return va("%.*s.txt", (int)strlen(mvd_path) - 4, mvd_path);
}

static qbool SV_WriteRecordTxt(const char *record_path)
{
	FILE *file = fopen(SV_RecordTxtPath(record_path), sv_demotxt.value == 2 ? "a+t" : "w+t");
	qbool success;

	if (!file)
		return false;

	success = sv_demotxt.value == 2 || fputs(SV_PrintTeams(), file) >= 0;
	return fclose(file) == 0 && success;
}

static qbool SV_CloseRecordFile(mvddest_t *d)
{
	qbool failed = ferror(d->file) != 0;

	if (fclose(d->file) != 0)
		failed = true;
	d->file = NULL;
	if (failed)
		Con_Printf("Couldn't close %s cleanly\n", d->record_path);
	return !failed;
}

// QTV can keep the recorder alive after the last file has been dropped.
static void SV_UpdateServerDemo(void)
{
	const char *name = SV_MVDDemoName();
	char advertised_name[MAX_INFO_KEY];

	strlcpy(advertised_name, name ? name : "", sizeof(advertised_name));
	Cvar_SetROM(&serverdemo, advertised_name);
}

qbool DestClose (mvddest_t *d, qbool destroyfiles)
{
	qbool success = true;

	if (d->cache)
		Q_free(d->cache);
	if (d->file)
		SV_CloseRecordFile(d);
	if (d->desttype == DEST_STREAM)
		closesocket(d->socket);
	if (d->qtvuserlist)
		QTVsv_FreeUserList(d);

	if (destroyfiles && d->record_path)
	{
		if (Sys_remove(d->record_path) != 0) {
			Con_Printf("Couldn't remove %s: %s\n", d->record_path, strerror(errno));
			success = false;
		}
		else {
			char *txt_path = SV_RecordTxtPath(d->record_path);
			if (Sys_remove(txt_path) != 0 && errno != ENOENT) {
				Con_Printf("Couldn't remove %s: %s\n", txt_path, strerror(errno));
			}
		}

		// force cache rebuild.
		FS_FlushFSHash();
	}

	if (d->record_path)
		SV_UpdateServerDemo();
	Q_free(d->record_path);
	Q_free(d->record_relpath);
	Q_free(d->final_path);
	Q_free(d);
	return success;
}

// Cancel only the named file, keeping other recordings and QTV streams alive.
qbool SV_CancelRecording(const char *path)
{
	mvddest_t **link;

	for (link = &demo.dest; *link; link = &(*link)->nextdest) {
		mvddest_t *d = *link;

		if (!SV_DemoTargetsPath(d, path))
			continue;
		if (demo.dest == d && !d->nextdest)
			return SV_MVDStop(MVD_CANCEL, true) > 0;
		*link = d->nextdest;
		return DestClose(d, true);
	}
	return false;
}

static qbool SV_RenameRecordFile(char *from, char *to)
{
	FS_CreatePath(to);
	if (rename(from, to) == 0)
		return true;
#ifdef _WIN32
	// Replace an existing recording without first deleting the destination.
	if (errno == EEXIST || errno == EACCES)
		return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) != 0;
#endif
	return false;
}

/* The .mvd rename is the point at which directory readers can see the demo. */
static qbool SV_FinishRecordFile(mvddest_t *d)
{
	char from[MAX_OSPATH * 7], to[MAX_OSPATH * 7];
	qbool moved_txt;

	if (!d->file || d->error || !SV_CloseRecordFile(d))
		return false;

	// The .txt is extra, as before: a demo is published without it.
	// sv_demotxt 1 replaces the whole .txt here.
	if ((int)sv_demotxt.value && !SV_WriteRecordTxt(d->record_path))
		Con_Printf("Couldn't write demo info for %s\n", d->record_path);

	strlcpy(from, SV_RecordTxtPath(d->record_path), sizeof(from));
	strlcpy(to, SV_RecordTxtPath(d->final_path), sizeof(to));
	moved_txt = SV_RenameRecordFile(from, to);
	if (!moved_txt && errno != ENOENT)
		Con_Printf("Couldn't move %s to %s: %s\n", from, to, strerror(errno));

	if (!SV_RenameRecordFile(d->record_path, d->final_path)) {
		Con_Printf("Couldn't move %s to %s: %s\n", d->record_path, d->final_path, strerror(errno));
		if (moved_txt && !SV_RenameRecordFile(to, from))
			Con_Printf("Couldn't restore %s: %s\n", from, strerror(errno));
		return false;
	}
	if (!moved_txt)
		Sys_remove(to);
	return true;
}

// SV_MVDStop flushes, closes and reports every output itself.
static qbool mvd_stopping;

static qbool DestOverMaxSize(const mvddest_t *d)
{
	int64_t limit;

	if (d->desttype == DEST_STREAM) {
		return false;
	}
	limit = SV_SizeLimit(&sv_demoMaxSize);
	return limit && d->totalsize > limit;
}

// A dropped file is never published. Count it to tell the players why.
static void DestDrop(mvddest_t *d, int *capped, int *lost)
{
	if (d->record_path && !mvd_stopping) {
		if (DestOverMaxSize(d))
			(*capped)++;
		else
			(*lost)++;
	}
	DestClose(d, false);
}

// Broadcast only once the destination list is consistent again.
static void DestReportDropped(int capped, int lost)
{
	if (capped)
		SV_BroadcastPrintf(PRINT_CHAT, "Server recording stopped\nMax demo size exceeded\n");
	if (lost)
		SV_BroadcastPrintf(PRINT_CHAT, "Error in MVD recording, demo not saved\n");
}

//
// complete - just force flush for cached dests (dest->desttype == DEST_BUFFEREDFILE)
//
void DestFlush (qbool complete)
{
	int len, capped = 0, lost = 0;
	double now;
	mvddest_t *d, *t;

	if (!demo.dest)
		return;

	while (demo.dest->error)
	{
		mvd_stop_t reason = demo.dest->desttype == DEST_STREAM ? MVD_DISCONNECTED : MVD_FINISH;

		d = demo.dest;
		demo.dest = d->nextdest;

		DestDrop(d, &capped, &lost);

		if (!demo.dest)
		{
			DestReportDropped(capped, lost);
			if (!mvd_stopping)
				SV_MVDStop(reason, false);
			return;
		}
	}

	for (d = demo.dest; d; d = d->nextdest)
	{
		// Check if demo total size is exceeded, stream dests are not limited.
		qbool total_size_check = DestOverMaxSize(d);

		switch(d->desttype)
		{
		case DEST_FILE:
			if (fflush(d->file) != 0 || ferror(d->file)) {
				Sys_Printf("DestFlush: fflush() error\n");
				d->error = true;
			}
			break;

		case DEST_BUFFEREDFILE:
			if (d->cacheused + DEMO_FLUSH_CACHE_IF_LESS_THAN_THIS > d->maxcachesize || complete || total_size_check)
			{
				len = (int)fwrite(d->cache, 1, d->cacheused, d->file);
				if (len != d->cacheused || fflush(d->file) != 0 || ferror(d->file))
				{
					Sys_Printf("DestFlush: error flushing demo cache\n");
					d->error = true;
				}

				d->cacheused = 0;
			}
			break;

		case DEST_STREAM:
			now = Sys_DoubleTime();
			if (d->cacheused && !d->prefix_bytes) {
				d->prefix_bytes = d->cacheused;
				d->prefix_time = now;
			}
			if (d->io_time + qtv_streamtimeout.value <= now)
			{
				// problem what send() have internal buffer, so send() success some time even peer side does't read,
				// this may take some time before internal buffer overflow and timeout trigger, depends of buffer size.
				Sys_Printf("DestFlush: stream timeout\n");
				d->error = true;
			}

			/* Temporary workaround for QTV rebuffering, particularly older versions.
			 * Fix QTV rather than increase this timeout multiplier. */
			if (!d->error && d->prefix_bytes && d->prefix_time + 2.0 * qtv_streamtimeout.value <= now) {
				Sys_Printf("DestFlush: stream queue timeout\n");
				d->error = true;
			}

			if (d->cacheused && !d->error)
			{
				len = send(d->socket, d->cache, d->cacheused, 0);

				if (len == 0) //client died
				{
//					d->error = true;
					// man says: The calls return the number of characters sent, or -1 if an error occurred.   
					// so 0 is legal or what?
				}
				else if (len > 0) //we put some data through
				{ //move up the buffer
					if (len >= d->prefix_bytes) {
						d->prefix_bytes = 0;
					}
					else {
						d->prefix_bytes -= len;
					}
					d->cacheused -= len;
					memmove(d->cache, d->cache+len, d->cacheused);

					d->io_time = Sys_DoubleTime(); // update IO activity
				}
				else
				{ //error of some kind. would block or something
					if (qerrno != EWOULDBLOCK && qerrno != EAGAIN)
					{
						Sys_Printf("DestFlush: error on stream\n");
						d->error = true;
					}
				}
			}
			break;

		case DEST_NONE:
		default:
			Sys_Error("DestFlush: encountered bad dest.");
		}

		// Keep in mind that stream dests are not limited by this check.
		if (total_size_check)
		{
			Sys_Printf("DestFlush: sv_demoMaxSize = %" PRId64 "KiB trigger for dest\n", SV_SizeLimit(&sv_demoMaxSize) / 1024);
			d->error = true;
		}

		while (d->nextdest && d->nextdest->error)
		{
			t = d->nextdest;
			d->nextdest = t->nextdest;

			DestDrop(t, &capped, &lost);
		}
	}

	DestReportDropped(capped, lost);
}

static void SV_AddLastDemo(const char *name);

static int DestCloseAllFlush(mvd_stop_t reason, qbool mvdonly, qbool ended)
{
	int count = 0;
	mvddest_t **link = &demo.dest;

	// On cancel, remove files before DestFlush can drop a failed or capped
	// recording. Only the surviving QTV streams need flushing then.
	if (reason != MVD_CANCEL)
		DestFlush(true);
	while (*link) {
		mvddest_t *d = *link;

		if (mvdonly && d->desttype == DEST_STREAM) {
			link = &d->nextdest;
			continue;
		}

		*link = d->nextdest;
		if (reason == MVD_CANCEL) {
			if (DestClose(d, true))
				count++;
			continue;
		}
		if (ended && SV_FinishRecordFile(d)) {
			if (!count)
				SV_AddLastDemo(d->name);
			SV_RunOnRecordFinish(d->record_relpath);
			count++;
		}
		DestClose(d, false);
	}
	if (reason == MVD_CANCEL)
		DestFlush(true);
	return count;
}

/* Apply live queue limits without disturbing other destinations or queued bytes. */
static void OnChange_qtv_stream_max_queue_size(cvar_t *var, char *value, qbool *cancel)
{
	char *end;
	long size_kib = strtol(value, &end, 10);
	int limit;
	mvddest_t *d;

	if (end == value || *end || size_kib < 1 || size_kib > INT_MAX / 1024) {
		Con_Printf("%s must be an integer from 1 to %d KiB.\n", var->name, INT_MAX / 1024);
		*cancel = true;
		return;
	}
	limit = (int)size_kib * 1024;
	for (d = demo.dest; d; d = d->nextdest) {
		if (d->desttype != DEST_STREAM || d->error) {
			continue;
		}
		d->maxcachesize = limit;
		if (d->cacheused > limit) {
			Sys_Printf("QTV stream %d: queue exceeds new limit (%d > %d bytes)\n", d->id, d->cacheused, limit);
			d->error = true;
			continue;
		}
		if (d->cachesize > limit) {
			char *cache = Q_tryrealloc(d->cache, limit);
			if (!cache) {
				Sys_Printf("QTV stream %d: could not resize queue to %d bytes\n", d->id, limit);
				d->error = true;
				continue;
			}
			d->cache = cache;
			d->cachesize = limit;
		}
	}
}

/* Grow backing storage without changing the destination's queue limit. */
static qbool DemoGrowCache(mvddest_t *d, int needed)
{
	int capacity = d->cachesize;
	char *cache;

	if (needed <= capacity) {
		return true;
	}
	while (capacity < needed) {
		if (capacity > d->maxcachesize / 2) {
			capacity = d->maxcachesize;
		}
		else {
			capacity *= 2;
		}
	}
	cache = Q_tryrealloc(d->cache, capacity);
	if (!cache) {
		return false;
	}
	d->cache = cache;
	d->cachesize = capacity;
	return true;
}

/* Trim stream backing after startup, preserving queued data and its limit. */
static void DemoTrimCache(mvddest_t *d)
{
	int capacity = 65536;
	char *cache;

	if (d->desttype != DEST_STREAM || d->error || d->cacheused > d->cachesize / 2) {
		return;
	}
	while (capacity < d->cacheused) {
		capacity *= 2;
	}
	if (capacity > d->cachesize / 2) {
		return;
	}
	cache = Q_tryrealloc(d->cache, capacity);
	if (cache) {
		d->cache = cache;
		d->cachesize = capacity;
	}
}

int DemoWriteDest (void *data, int len, mvddest_t *d)
{
	int ret;

	if (d->error)
		return 0;

	if (len < 0 || d->totalsize > INT64_MAX - len) {
		d->error = true;
		return 0;
	}
	d->totalsize += len;

	switch(d->desttype)
	{
		case DEST_FILE:
			ret = (int)fwrite(data, 1, len, d->file);
			if (ret != len)
			{
				Sys_Printf("DemoWriteDest: fwrite() error\n");
				d->error = true;
				return 0;
			}

			break;
		case DEST_BUFFEREDFILE:	//these write to a cache, which is flushed later
		case DEST_STREAM:
			if ((size_t)d->cacheused + len > (size_t)d->maxcachesize)
			{
				Sys_Printf("DemoWriteDest: cache overflow %zu > %d\n", (size_t)d->cacheused + len, d->maxcachesize);
				d->error = true;
				return 0;
			}
			if (!DemoGrowCache(d, d->cacheused + len)) {
				Sys_Printf("DemoWriteDest: could not grow cache for destination %d\n", d->id);
				d->error = true;
				return 0;
			}
			memcpy(d->cache + d->cacheused, data, len);
			d->cacheused += len;

			break;
		case DEST_NONE:
		default:
			Sys_Error("DemoWriteDest: encountered bad dest.");
	}
	return len;
}

static void DemoWrite (void *data, int len) //broadcast to all proxies/mvds
{
	mvddest_t *d;
	for (d = demo.dest; d; d = d->nextdest)
	{
		if (singledest && singledest != d)
			continue;

		DemoWriteDest(data, len, d);
	}
}

/*
====================
MVDWrite_Begin
====================
*/

static qbool MVDWrite_BeginEx (byte type, int to, int size)
{
	qbool new_mvd_msg;

	if (!sv.mvdrecording)
		return false;

	// we alredy overflowed, sorry but it no go
	if (demo.frames[demo.parsecount&UPDATE_MASK]._buf_.overflowed)
		return false; // ERROR

	if (size > MAX_MVD_SIZE)
	{
		Sys_Printf("MVDWrite_Begin: bad demo message size: %d > MAX_MVD_SIZE\n", size);
		return false; // ERROR
	}

	// check we have proper demo message type
	switch (type)
	{
	case dem_all: case dem_multiple: case dem_single: case dem_stats:
		break;
	default:
		Sys_Printf("MVDWrite_Begin: bad demo message type: %d\n", type);
		return false; // ERROR
	}

	new_mvd_msg =    demo.frames[demo.parsecount&UPDATE_MASK].lasttype != type
				  || demo.frames[demo.parsecount&UPDATE_MASK].lastto   != to
				  || demo.frames[demo.parsecount&UPDATE_MASK].lastsize + size > MAX_MVD_SIZE;

	if (new_mvd_msg)
	{
		// we need add mvd header for next message since "type" or "to" differ from previous message,
		// or it first message in this frame.

		MVD_MSG_WriteByte(0); // 0 milliseconds

		demo.frames[demo.parsecount&UPDATE_MASK].lasttype = type;
		demo.frames[demo.parsecount&UPDATE_MASK].lastto   = to;
		demo.frames[demo.parsecount&UPDATE_MASK].lastsize = size; // set initial size

		switch (type)
		{
		case dem_all:
			MVD_MSG_WriteByte(dem_all);
			break;
		case dem_multiple:
			MVD_MSG_WriteByte(dem_multiple);
			MVD_MSG_WriteLong(to);
			break;
		case dem_single:
		case dem_stats:
			MVD_MSG_WriteByte(type | (to << 3)); // msg "type" and "to" incapsulated in one byte
			break;
		default:
			return false; // ERROR: wrong type
		}

		MVD_MSG_WriteLong(size); // msg size

		if (demo.frames[demo.parsecount&UPDATE_MASK]._buf_.overflowed)
			return false; // ERROR: overflow

		// THIS IS TRICKY, SORRY.
		// remember size offset, so latter we can access it
		demo.frames[demo.parsecount&UPDATE_MASK].lastsize_offset = demo.frames[demo.parsecount&UPDATE_MASK]._buf_.cursize - 4;
	}
	else
	{
		// we must alredy have mvd header here of previous message, so just change size in header
		byte *buf;
		int lastsize;

		demo.frames[demo.parsecount&UPDATE_MASK].lastsize += size;

		// THIS IS TRICKY, SORRY.
		// and here we use size offset
		lastsize = demo.frames[demo.parsecount&UPDATE_MASK].lastsize;

		buf = demo.frames[demo.parsecount&UPDATE_MASK]._buf_.data + demo.frames[demo.parsecount&UPDATE_MASK].lastsize_offset;

		buf[0] = lastsize&0xff;
		buf[1] = (lastsize>> 8)&0xff;
		buf[2] = (lastsize>>16)&0xff;
		buf[3] = (lastsize>>24)&0xff;
	}

	return (sv.mvdrecording ? true : false);
}

qbool MVDWrite_Begin (byte type, int to, int size)
{
	if (!sv.mvdrecording)
		return false;

	if (!MVDWrite_BeginEx(type, to, size))
	{
		Con_DPrintf("MVDWrite_Begin: error\n");

		if (sv.mvdrecording)
			SV_MVDStop(MVD_ERROR, false); // stop all mvd recording

		return false;
	}

	return (sv.mvdrecording ? true : false);
}

qbool MVDWrite_HiddenBlockBegin(int length)
{
	return MVDWrite_Begin(dem_multiple, 0, length);
}

qbool MVDWrite_HiddenBlock(const void* data, int length)
{
	if (MVDWrite_HiddenBlockBegin(length)) {
		MVD_SZ_Write(data, length);
		return true;
	}
	return false;
}

/*
====================
MVD_FrameDeltaTime

Get frame time mark (delta between two demo frames).

Also advance demo.prevtime.

====================
*/
static byte MVD_FrameDeltaTime (double time1)
{
	int	msec;

	if (!sv.mvdrecording)
		return 0;

	msec = (time1 - demo.prevtime) * 1000;
	demo.prevtime += 0.001 * msec;

	if (msec > 255)
		msec = 255;
	if (msec < 2)
		msec = 0; // uh, why 0 but not 2? 

	return (byte)msec;
}

/*
====================
MVD_WriteMessage
====================
*/
static qbool MVD_WriteMessage (sizebuf_t *msg, byte msec)
{
	int		len;
	byte	c;

	if (!sv.mvdrecording)
		return false;

	if (msg && msg->overflowed)
		return false; // ERROR

	c = msec;
	DemoWrite(&c, sizeof(c));

	c = dem_all;
	DemoWrite (&c, sizeof(c));

	if (msg && msg->cursize)
	{
		len = LittleLong (msg->cursize);
		DemoWrite (&len, 4);
		DemoWrite (msg->data, msg->cursize);
	}
	else
	{
		len = LittleLong (0);
		DemoWrite (&len, 4);
	}

	return (sv.mvdrecording ? true : false);
}

static void SV_MVDWritePausedTime(demo_frame_t *frame)
{
	mvddest_t *d;
	sizebuf_t msg;
	byte msg_buffer[17];

	if (!frame->paused) {
		return;
	}

	SZ_Init(&msg, msg_buffer, sizeof(msg_buffer));
	MSG_WriteByte(&msg, 0);
	MSG_WriteByte(&msg, dem_multiple);
	MSG_WriteLong(&msg, 0); // dem_multiple with no recipients is a hidden packet
	MSG_WriteLong(&msg, sizeof_mvdhidden_block_header_t_range0 + sizeof(byte));
	MSG_WriteLong(&msg, sizeof(byte));
	MSG_WriteShort(&msg, mvdhidden_paused_duration);
	MSG_WriteByte(&msg, frame->pause_duration);

	for (d = demo.dest; d; d = d->nextdest) {
		DemoWriteDest(msg.data, msg.cursize, d);
	}
}

static const int mvd_full_player_fields =
	(DF_ORIGIN << 0) | (DF_ORIGIN << 1) | (DF_ORIGIN << 2)
	| (DF_ANGLES << 0) | (DF_ANGLES << 1) | (DF_ANGLES << 2)
	| DF_EFFECTS | DF_SKINNUM | DF_WEAPONFRAME | DF_MODEL;

/* After a gap the client may have discarded the previous player state. */
static qbool SV_MVD_HasPlayerBase(int slot, int frame)
{
	return frame > 0 && demo.clients[slot].parsecount == frame - 1;
}

/*
====================
SV_MVDWritePackets

Interpolates to get exact players position for current frame
and writes packets to the disk/memory
====================
*/
static qbool SV_MVDWritePacketsEx (int num)
{
	demo_frame_t	*frame, *nextframe;
	demo_client_t	*cl, *nextcl = NULL, *last_cl;
	int				i, j, flags;
	qbool			valid;
	double			time1, playertime, nexttime;
	vec3_t			origin, angles;
	sizebuf_t		msg;
	byte			msg_buf[MAX_MVD_SIZE]; // data without mvd header
	byte			msec;

	if (!sv.mvdrecording)
		return false;

	// allow overflow, but cancel demo recording in case of overflow
	SZ_InitEx(&msg, msg_buf, sizeof(msg_buf), true);

	if (num > demo.parsecount - demo.lastwritten + 1)
		num = demo.parsecount - demo.lastwritten + 1;

	// 'num' frames to write
	for ( ; num; num--, demo.lastwritten++)
	{
		SZ_Clear(&msg);

		frame = &demo.frames[demo.lastwritten&UPDATE_MASK];
		time1 = frame->time;
		nextframe = frame;

		SV_MVDWritePausedTime(frame);

		// find two frames
		// one before the exact time (time - msec) and one after,
		// then we can interpolte exact position for current frame
		for (i = 0, cl = frame->clients, last_cl = demo.clients; !SV_MVD_UsesRD() && i < MAX_CLIENTS; i++, cl++, last_cl++)
		{
			if (cl->parsecount != demo.lastwritten)
				continue; // not valid

			nexttime = playertime = time1 - cl->sec;

			valid = false;

			for (j = demo.lastwritten+1; nexttime < time1 && j < demo.parsecount; j++)
			{
				nextframe = &demo.frames[j&UPDATE_MASK];
				nextcl = &nextframe->clients[i];

				if (nextcl->parsecount != j)
					break; // disconnected?
				if (nextcl->fixangle)
					break; // respawned, or walked into teleport, do not interpolate!
				if (!(nextcl->flags & DF_DEAD) && (cl->flags & DF_DEAD))
					break; // respawned, do not interpolate

				nexttime = nextframe->time - nextcl->sec;

				if (nexttime >= time1)
				{
					// good, found what we were looking for
					valid = true;
					break;
				}
			}

			if (valid)
			{
				float f = 0;
				float z = nexttime - playertime;

				if ( z )
					f = (time1 - nexttime) / z;

				for (j = 0; j < 3; j++)
				{
					angles[j] = AdjustAngle(cl->angles[j], nextcl->angles[j], 1.0 + f);
					origin[j] = nextcl->origin[j] + f * (nextcl->origin[j] - cl->origin[j]);
				}
			}
			else
			{
				VectorCopy(cl->origin, origin);
				VectorCopy(cl->angles, angles);
			}

			// now write it to buf
			flags = cl->flags;
			if (!SV_MVD_HasPlayerBase(i, demo.lastwritten))
				flags |= mvd_full_player_fields;

			for (j = 0; j < 3; j++)
				if (origin[j] != last_cl->origin[j])
					flags |= DF_ORIGIN << j;

			for (j = 0; j < 3; j++)
				if (angles[j] != last_cl->angles[j])
					flags |= DF_ANGLES << j;

			if (cl->model != last_cl->model)
				flags |= DF_MODEL;
			if (cl->effects != last_cl->effects)
				flags |= DF_EFFECTS;
			if (cl->skinnum != last_cl->skinnum)
				flags |= DF_SKINNUM;
			if (cl->weaponframe != last_cl->weaponframe)
				flags |= DF_WEAPONFRAME;

			MSG_WriteByte (&msg, svc_playerinfo);
			MSG_WriteByte (&msg, i);
			MSG_WriteShort (&msg, flags);

			MSG_WriteByte (&msg, cl->frame);

			for (j = 0 ; j < 3 ; j++)
				if (flags & (DF_ORIGIN << j))
					MSG_WriteCoord (&msg, origin[j]);

			for (j = 0 ; j < 3 ; j++)
				if (flags & (DF_ANGLES << j))
					MSG_WriteAngle16 (&msg, angles[j]);

			if (flags & DF_MODEL)
				MSG_WriteByte (&msg, cl->model);

			if (flags & DF_SKINNUM)
				MSG_WriteByte (&msg, cl->skinnum);

			if (flags & DF_EFFECTS)
				MSG_WriteByte (&msg, cl->effects);

			if (flags & DF_WEAPONFRAME)
				MSG_WriteByte (&msg, cl->weaponframe);

			cl->flags = flags;

			// save in last_cl what we wrote to msg so later we can delta from it
			*last_cl = *cl; // struct copy
		}

		// get frame time mark (delta between two frames)
		msec = MVD_FrameDeltaTime(time1);

		if (demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.overflowed)
		{
			Con_DPrintf("SV_MVDWritePackets: error: in _buf_.overflowed\n");
			return false; // ERROR
		}

		// write cumulative data from different sources
		if (demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.cursize)
		{
			// well, first byte must be milliseconds, set it then
			demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.data[0] = msec;
			DemoWrite(demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.data, demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.cursize);

			msec = 0; // That matter, we wrote time mark, so next data(if any) in this frame follow with zero milliseconds offset, since it same frame.
					  // NOTE: demo.frames[demo.lastwritten&UPDATE_MASK]._buf_.cursize possible to be zero, in this case we wrote msec below...
		}

		// Write data about players, if we have data.
		// also if we does't have data and did't wrote msec above, we wrote it here, even packet will be empty, this will break fuh,
		// but I think I correct, also it doubtfull what we did't wrote msec above.
		if (msg.cursize || msec)
		{
			if (!MVD_WriteMessage(&msg, msec))
			{
				Con_DPrintf("SV_MVDWritePackets: error: in msg\n");
				return false; // ERROR
			}
		}

		// { reset frame for future usage
		SZ_Clear(&demo.frames[demo.lastwritten&UPDATE_MASK]._buf_);

		demo.frames[demo.lastwritten&UPDATE_MASK].lastto = 0;
		demo.frames[demo.lastwritten&UPDATE_MASK].lasttype = 0;
		demo.frames[demo.lastwritten&UPDATE_MASK].lastsize = 0;
		demo.frames[demo.lastwritten&UPDATE_MASK].lastsize_offset = 0;
		// }

		if (!sv.mvdrecording)
		{
			Con_DPrintf("SV_MVDWritePackets: error: in sv.mvdrecording\n");
			return false; // ERROR
		}
	}

	if (!sv.mvdrecording)
		return false; // ERROR

	if (demo.lastwritten > demo.parsecount)
		demo.lastwritten = demo.parsecount;

	return true;
}

qbool SV_MVDWritePackets (int num)
{
	if (!sv.mvdrecording)
		return false;

	if (!SV_MVDWritePacketsEx(num))
	{
		Con_DPrintf("SV_MVDWritePackets: error\n");

		if (sv.mvdrecording)
			SV_MVDStop(MVD_ERROR, false); // stop all mvd recording

		return false;
	}

	return (sv.mvdrecording ? true : false);
}

/* Selection depends on the allowed map capacity, never current occupancy. */
static int SV_MVD_SelectFormat(const char *option, int capacity)
{
	if (!strcasecmp(option, "auto")) {
		return capacity > MAX_LEGACY_EDICTS;
	}
	if (!strcasecmp(option, "rd")) {
		return 1;
	}
	if (!strcasecmp(option, "legacy")) {
		return capacity <= MAX_LEGACY_EDICTS ? 0 : -1;
	}
	return -1;
}

/* Reject spelling errors without disturbing the current recording epoch. */
static void OnChange_demo_format(cvar_t *var, char *value, qbool *cancel)
{
	if (SV_MVD_SelectFormat(value, MAX_LEGACY_EDICTS) < 0) {
		Con_Printf("sv_demo_format must be auto, legacy or rd\n");
		*cancel = true;
	}
}

/* Buffered output uses the format declared by its current recording epoch. */
qbool SV_MVD_UsesRD(void)
{
	return (demo.recorder.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) != 0;
}

/* Flush queued metadata at the current clock without replaying pause time. */
void SV_MVD_FlushCurrentFrame(void)
{
	demo_frame_t *frame = &demo.frames[demo.parsecount & UPDATE_MASK];

	frame->time = sv.time;
	frame->pause_duration = (int)bound(0, (curtime - demo.curtime) * 1000.0f, 255);
	frame->paused = sv.paused && frame->pause_duration > 0;
	SV_MVDWritePackets(demo.parsecount - demo.lastwritten + 1);
	frame->paused = false;
	frame->pause_duration = 0;
	/* SV_SendDemoMessage schedules frames from demo.curtime. Resetting it on a
	 * classic late join would delay the next world update for everyone.
	 * RD sends a snapshot immediately on join. During a pause, advance the
	 * clock so the next flush won't count the same pause interval twice. */
	if (sv.paused || SV_MVD_UsesRD())
		demo.curtime = curtime;
	demo.time = sv.time;
}

/* Drain the old epoch before map memory, times or coordinate settings change. */
void SV_MVD_FinishMap(void)
{
	if (sv.mvdrecording) {
		SV_MVD_FlushCurrentFrame();
		DestFlush(true);
	}
	SV_MVD_ClearRD();
	SV_ClearEntityHistory(&demo.recorder);
}

/* Latch once after the game's map capacity is finalized. */
void SV_MVD_ConfigureMap(void)
{
	mvddest_t **link = &demo.dest;
	const char *format = sv_demo_format.string;

	/* A user-created cvar can predate registration and bypass OnChange. */
	if (SV_MVD_SelectFormat(format, MAX_LEGACY_EDICTS) < 0) {
		Con_Printf("Invalid sv_demo_format; using auto for this map.\n");
		format = "auto";
	}
	sv.demo_format = SV_MVD_SelectFormat(format, sv.max_edicts);
	sv.demo_rd_predinfo = sv_demo_rd_predinfo.value != 0;
	while (*link) {
		mvddest_t *dest = *link;
		if (sv.demo_format < 0) {
			Con_Printf("Closing recording output: selected MVD format is unsupported.\n");
			*link = dest->nextdest;
			DestClose(dest, false);
		}
		else {
			link = &dest->nextdest;
		}
	}
}

/*
====================
SV_InitRecord
====================
*/
static mvddest_t *SV_InitRecordFile (char *name, const char *filename, const char *final_name)
{
	mvddest_t *dst, *d;
	FILE *file;

	Con_DPrintf("SV_InitRecordFile: Demo name: \"%s\"\n", name);
	// a file left there by a recording that never finished is overwritten,
	// but two recordings never share a file or the demo they publish
	for (d = demo.dest; d; d = d->nextdest) {
		if (SV_DemoTargetsPath(d, final_name)) {
			Con_Printf("ERROR: \"%s\" is being recorded already\n", final_name);
			return NULL;
		}
	}
	FS_CreatePath(name);
	file = fopen(name, "wb");
	if (!file)
	{
		Con_Printf ("ERROR: couldn't open \"%s\"\n", name);
		return NULL;
	}

	dst = (mvddest_t*) Q_malloc (sizeof(mvddest_t));
	dst->record_path = Q_strdup(name);
	dst->record_relpath = Q_strdup_printf("%s/%s", sv_demoDir.string, filename);
	dst->final_path = Q_strdup(final_name);
	dst->name = strrchr(dst->record_path, '/') + 1;

	if (!(int)sv_demoUseCache.value)
	{
		dst->desttype = DEST_FILE;
		dst->file = file;
		dst->maxcachesize = 0;
	}
	else
	{
		dst->desttype = DEST_BUFFEREDFILE;
		dst->file = file;
		dst->maxcachesize = 1024 * (int) sv_demoCacheSize.value;
		dst->cachesize = dst->maxcachesize;
		dst->cache = (char *) Q_malloc (dst->cachesize);
	}

	if ( !sv_silentrecord.value )
		SV_BroadcastPrintf (PRINT_CHAT, "Server starts recording (%s):\n%s\n",
		                    (dst->desttype == DEST_BUFFEREDFILE) ? "memory" : "disk", dst->name);

	Sys_remove(SV_RecordTxtPath(dst->record_path));
	if ((int)sv_demotxt.value)
		SV_WriteRecordTxt(dst->record_path);

	// force cache rebuild.
	FS_FlushFSHash();

	return dst;
}

static void SV_AddLastDemo(const char *name)
{
	demo.lastdemospos = (demo.lastdemospos + 1) & 0xF;
	Q_free(demo.lastdemosname[demo.lastdemospos]);
	demo.lastdemosname[demo.lastdemospos] = Q_strdup(name);
	Con_DPrintf("SV_MVDStop: Demo name for 'cmd dl .': \"%s\"\n", name);
}

/*
====================
SV_MVD_FreeRecorderCSQC

Frees the recorder's CSQC delta state (pendingcsqcbits) without touching
demo.dest - used by SV_MVDStop when the recorder really goes away and by
SV_MVD_Record before it partial-memsets the demo struct on a fresh start.
====================
*/
static void SV_MVD_FreeRecorderCSQC (void)
{
#ifdef SV_HAS_CSQC
	int i, j;
	if (demo.recorder.pendingcsqcbits)
	{
		Q_free(demo.recorder.pendingcsqcbits);
		demo.recorder.pendingcsqcbits = NULL;
	}
	demo.recorder.max_net_ents = 0;
	demo.recorder.csqcactive = false;
	// free the recorder's cached string stats (host copies)
	for (i = 0; i < MAX_CLIENTS; i++)
		for (j = 0; j < MAX_SV_STATS; j++)
			Q_free(demo.statss[i][j]);
#endif
}

/*
====================
SV_MVDStop

stop recording a demo
====================
*/
int SV_MVDStop (mvd_stop_t reason, qbool mvdonly)
{
	int numclosed = 0, numfiles = 0;
	qbool ended = false;
	mvddest_t *d;

	if (mvd_stopping)
	{
		Con_Printf("SV_MVDStop: recursion\n");
		return 0;
	}

	if (!sv.mvdrecording)
	{
		Con_Printf ("Not recording a demo.\n");
		goto out;
	}

	mvd_stopping = true; // SET TO TRUE, DON'T FORGET SET TO FALSE ON RETURN

	for (d = demo.dest; d; d = d->nextdest) {
		if (d->record_path)
			numfiles++;
	}

	// Use the checked writes directly: the recursion guard suppresses nested
	// stops. Kept QTV streams also receive the end marker on a map change.
	if (reason == MVD_FINISH && demo.dest) {
		ended = MVDWrite_BeginEx(dem_all, 0, 2 + strlen("EndOfDemo"));
		if (ended) {
			MVD_MSG_WriteByte(svc_disconnect);
			MVD_MSG_WriteString("EndOfDemo");
			ended = SV_MVDWritePacketsEx(demo.parsecount - demo.lastwritten + 1);
		}
	}
	if (reason == MVD_ERROR)
		mvdonly = false;

	numclosed = DestCloseAllFlush(reason, mvdonly, ended);
	if (!demo.dest) {
		sv.mvdrecording = false;
		SV_MVD_ClearRD();
	}

	if (reason == MVD_ERROR)
		SV_BroadcastPrintf(PRINT_CHAT, "Error in MVD/QTV recording, recording stopped\n");
	else if (reason == MVD_DISCONNECTED)
		SV_BroadcastPrintf(PRINT_CHAT, "QTV disconnected\n");
	else if (reason == MVD_CANCEL && !sv_silentrecord.value)
		SV_BroadcastPrintf(PRINT_CHAT, "Server recording canceled%s\n", numclosed > 0 ? ", demo removed" : "");
	else if (reason == MVD_FINISH && numclosed < numfiles)
		SV_BroadcastPrintf(PRINT_CHAT, "Server recording stopped, demo not saved\n");
	else if (reason == MVD_FINISH && numclosed && !sv_silentrecord.value)
		SV_BroadcastPrintf(PRINT_CHAT, "Server recording completed\n");

	mvd_stopping = false;

out:
	// Free the recorder's CSQC delta state only when the recorder is really
	// gone. A file-only stop keeps DEST_STREAM (QTV) destinations alive, so
	// sv.mvdrecording stays true and the stream still needs csqcactive +
	// pendingcsqcbits to keep emitting CSQC entities. Clearing them here left
	// a live QTV stream without CSQC (entities fell back to packetentities and
	// viewers kept stale state) with no way to re-arm, since
	// SV_MVD_SendInitialGamestate is only called from SV_MVD_Record. On the
	// next fresh record start the struct is memset anyway.
	if (!sv.mvdrecording) {
		SV_ClearEntityHistory(&demo.recorder);
		SV_ClearServerinfoQueue(&demo.recorder.serverinfo_queue);
		SV_MVD_FreeRecorderCSQC();
	}
#ifdef SV_HAS_BROADCAST
	if (reason != MVD_DISCONNECTED)
		SV_BroadcastPrintCache();
#endif
	return numclosed;
}

/*
====================
SV_MVDStop_f
====================
*/
void SV_MVDStop_f (void)
{
	SV_MVDStop(MVD_FINISH, true);
}

/*
====================
SV_MVD_Cancel_f

Stops recording, and removes the demo
====================
*/
void SV_MVD_Cancel_f (void)
{
	SV_MVDStop(MVD_CANCEL, true);
}

/*
====================
SV_WriteRecordMVDMessage
====================
*/
static void SV_WriteRecordMVDMessage (sizebuf_t *msg)
{
	int len;
	byte c;

	if (!sv.mvdrecording)
		return;

	if (!msg->cursize)
		return;

	c = 0;
	DemoWrite (&c, sizeof(c));

	c = dem_all;
	DemoWrite (&c, sizeof(c));

	len = LittleLong (msg->cursize);
	DemoWrite (&len, 4);

	DemoWrite (msg->data, msg->cursize);
}

/* RD chunks bypass the bounded legacy frame accumulator after its metadata
 * has been flushed. Initial messages respect the existing singledest scope. */
qbool SV_MVD_WriteRDMessage(sizebuf_t *msg, qbool initial)
{
	if (initial) {
		SV_WriteRecordMVDMessage(msg);
		return sv.mvdrecording;
	}
	return MVD_WriteMessage(msg, 0);
}

/*
====================
SV_WriteRecordMVDStatsMessage
====================
*/
static void SV_WriteRecordMVDStatsMessage (sizebuf_t *msg, int client)
{
	int len;
	byte c;

	if (!sv.mvdrecording)
		return;

	if (!msg->cursize)
		return;

	if (client < 0 || client >= MAX_CLIENTS)
		return;

	c = 0;
	DemoWrite (&c, sizeof(c));

	c = dem_stats | (client << 3) ; // msg "type" and "to" incapsulated in one byte
	DemoWrite (&c, sizeof(c));

	len = LittleLong (msg->cursize);
	DemoWrite (&len, 4);

	DemoWrite (msg->data, msg->cursize);
}


/*
static void SV_WriteSetMVDMessage (void)
{
	int len;
	byte c;

	if (!sv.mvdrecording)
		return;

	c = 0;
	DemoWrite (&c, sizeof(c));

	c = dem_set;
	DemoWrite (&c, sizeof(c));


	len = LittleLong(0);
	DemoWrite (&len, 4);
	len = LittleLong(0);
	DemoWrite (&len, 4);
}
*/

/* Refresh the model and HUD when a slot changes occupants or roles.
 * Viewers may have joined the recording while the slot had no player. */
void MVD_PlayerReset(int player)
{
	if (player < 0 || player >= MAX_CLIENTS) { // protect from lamers
		Con_Printf("MVD_PlayerReset: wrong player num %d\n", player);
		return;
	}

	demo.clients[player].parsecount = MVD_NO_PLAYER_FRAME;
	demo.resend_player_stats[player] = true;
}

qbool SV_MVD_Record (mvddest_t *dest, qbool mapchange)
{
	const qbool joining = dest && sv.mvdrecording;
	int i;

	if (sv.demo_format < 0) {
		Con_Printf("Cannot record: selected MVD format is unsupported for this output.\n");
		return false;
	}
	/* A map change reuses existing destinations. Only a new recording supplies one. */
	if (mapchange != (dest == NULL))
		return false;

	if (joining && SV_MVD_UsesRD()) {
		/* Bring old outputs to the new destination's snapshot base first. */
		SV_MVD_FlushCurrentFrame();
		if (!SV_MVD_WriteRDEntities(false)) {
			SV_MVDStop(MVD_ERROR, false);
			return false;
		}
		DestFlush(true);
	}
	else if (joining) {
		/* Drain completed frames separately so the backlog fits in the output caches. */
		while (sv.mvdrecording && demo.lastwritten < demo.parsecount) {
			if (!SV_MVDWritePackets(1))
				return false;
			DestFlush(false);
		}
		/* DestFlush can drop the last output. In that case start fresh below. */
		if (sv.mvdrecording) {
			SV_MVD_FlushCurrentFrame();
			/* Classic signon has no packetentities. Send a full frame next. */
			demo.recorder.delta_sequence = -1;
		}
	}

	// If we initialize MVD recording, then reset some data structs
	if (!sv.mvdrecording)
	{
		// this is either mapchange and we have QTV connected
		// or we just use /record or whatever command first time and here no recording yet

		// Release the recorder's CSQC bitset before the partial memset below.
		// A QTV stream can keep it alive across a file-only stop.
		SV_MVD_FreeRecorderCSQC();

    	// and here we memset() not whole demo_t struct, but part,
    	// so demo.dest and demo.pendingdest is not overwriten
		SV_MVD_ClearRD();
		SV_ClearEntityHistory(&demo.recorder);
		SV_ClearServerinfoQueue(&demo.recorder.serverinfo_queue);
		memset(&demo, 0, offsetof(demo_t, mem_set_point));
		/* Frame zero is valid. Empty slots must not look like sampled players. */
		for (i = 0; i < MAX_CLIENTS; i++) {
			demo.frames[0].clients[i].parsecount = MVD_NO_PLAYER_FRAME;
			demo.clients[i].parsecount = MVD_NO_PLAYER_FRAME;
		}
		if (sv.demo_format == 1) {
			demo.prevtime = sv.time;
			demo.curtime = curtime;
		}

		for (i = 0; i < UPDATE_BACKUP; i++)
		{
			// set up buffer for record in each frame
			SZ_InitEx(&demo.frames[i]._buf_, demo.frames[i]._buf__data, sizeof(demo.frames[0]._buf__data), true);
		}

		// set up buffer for non releable data
		SZ_InitEx(&demo.datagram, demo.datagram_data, sizeof(demo.datagram_data), true);
		/* RD flash events follow the recorder's entity snapshot. */
		SZ_InitEx(&demo.recorder.datagram, demo.recorder.datagram_buf, sizeof(demo.recorder.datagram_buf), true);
	}

	if (mapchange)
	{
		//
		// map change, sent initial stats to all dests
		//
		SV_MVD_SendInitialGamestate(NULL);
	}
	else
	{
		//
		// seems we initializing new dest, sent initial stats only to this dest
		//
		dest->nextdest = demo.dest;
		demo.dest = dest;
		if (dest->record_path)
			SV_UpdateServerDemo();

		SV_MVD_SendInitialGamestate(dest);
	}

	// done
	return true;
}

/* Admit file recording before allocating its file/cache; own failed starts. */
static void SV_MVD_StartFile(const char *filename)
{
	char name[MAX_OSPATH * 7], final_name[MAX_OSPATH * 7];
	mvddest_t *dest;

	if (sv.demo_format < 0) {
		Con_Printf("Cannot record: selected MVD format is unsupported.\n");
		return;
	}
	if (!SV_FormatDemoPath(final_name, sizeof(final_name), sv_demoDir.string, filename)
		|| !SV_FormatDemoPath(name, sizeof(name), sv_demoDir.string,
			va(DEMO_STAGING_DIR "/%d/%s", NET_UDPSVPort(), filename))) {
		Con_Printf("Invalid or too long demo recording path\n");
		return;
	}
	dest = SV_InitRecordFile(name, filename, final_name);
	if (dest && !SV_MVD_Record(dest, false))
		DestClose(dest, true);
}

// Writes as svc_serverinfo the pairs that the fullserverinfo string first left out.
static void SV_MVDWriteServerinfoKeys(sizebuf_t *buf, char *first)
{
	char key[MAX_INFO_VALUE], value[MAX_INFO_VALUE];
	const char *s;
	int size;

	for (s = svs.info; (s = Info_NextPair(s, key, value));) {
		if (!strcmp(value, Info_ValueForKey(first, key))) {
			continue;
		}
		size = 1 + (int)strlen(key) + 1 + (int)strlen(value) + 1;
		if (buf->cursize && buf->cursize + size > MAX_MSGLEN / 2) {
			SV_WriteRecordMVDMessage(buf);
			SZ_Clear(buf);
		}
		MSG_WriteByte(buf, svc_serverinfo);
		MSG_WriteString(buf, key);
		MSG_WriteString(buf, value);
	}
	if (buf->cursize) {
		SV_WriteRecordMVDMessage(buf);
		SZ_Clear(buf);
	}
}

void SV_MVD_SendInitialGamestate(mvddest_t* dest)
{
	sizebuf_t	buf;
	unsigned char buf_data[MAX_MSGLEN];
	unsigned int n;
	char* s, info[MAX_EXT_INFO_STRING];
	char first[MAX_FULLSERVERINFO_STRING];
	char epoch[21];

	mvddest_t *d;
	client_t* player;
	edict_t* ent;
	int i;
	int sound_count = SV_SoundPrecacheCount(sv.sound_precache, MAX_SOUNDS);
	int sound_cursor = 0, next_sound;

	if (!demo.dest)
		return;

	sv.mvdrecording = true; // NOTE:  afaik set to false on map change, so restore it here
	demo.pingtime = demo.time = sv.time;
	singledest = dest;

#ifdef SV_HAS_CSQC
	// A new dest joins mid-stream (QTV attach) or the map changed: the recorder
	// shares its CSQC delta bitset across all dests, so re-arm the PRESENT
	// entities for a full resend, otherwise the joining dest never receives the
	// CSQC entities it missed (FTE parity, sv_mvd.c:1708). No-op unless the
	// recorder was explicitly armed for CSQC (sv_mvd_csqc).
	if (demo.recorder.csqcactive && demo.recorder.pendingcsqcbits)
	{
		int e;
		for (e = 1; e < demo.recorder.max_net_ents; e++)
			if (demo.recorder.pendingcsqcbits[e] & SENDFLAGS_PRESENT)
				demo.recorder.pendingcsqcbits[e] |= SENDFLAGS_USABLE;
	}
#endif

	/*-------------------------------------------------*/

	// serverdata
	// send the info about the new client to all connected clients
	SZ_Init(&buf, buf_data, sizeof(buf_data));

	// send the serverdata

	MSG_WriteByte(&buf, svc_serverdata);

#ifdef FTE_PEXT_256PACKETENTITIES
	demo.recorder.fteprotocolextensions |= FTE_PEXT_256PACKETENTITIES;
#endif
#ifdef FTE_PEXT_MODELDBL
	demo.recorder.fteprotocolextensions |= FTE_PEXT_MODELDBL;
#endif
#ifdef FTE_PEXT_SOUNDDBL
	if (sound_count >= MAX_SOUNDS_LEGACY) {
		demo.recorder.fteprotocolextensions |= FTE_PEXT_SOUNDDBL;
	}
	else {
		demo.recorder.fteprotocolextensions &= ~FTE_PEXT_SOUNDDBL;
	}
#endif
#ifdef FTE_PEXT_ENTITYDBL
	demo.recorder.fteprotocolextensions |= FTE_PEXT_ENTITYDBL;
#endif
#ifdef FTE_PEXT_ENTITYDBL2
	demo.recorder.fteprotocolextensions |= FTE_PEXT_ENTITYDBL2;
#endif
#ifdef FTE_PEXT_SPAWNSTATIC2
	demo.recorder.fteprotocolextensions |= FTE_PEXT_SPAWNSTATIC2;
#endif
#ifdef FTE_PEXT_TRANS
	demo.recorder.fteprotocolextensions |= FTE_PEXT_TRANS;
#endif
#ifdef FTE_PEXT_COLOURMOD
	demo.recorder.fteprotocolextensions |= FTE_PEXT_COLOURMOD;
#endif
#ifdef SV_HAS_CSQC
	// Only arm the recorder for CSQC when explicitly opted in: by default the
	// MVD/QTV stream must stay parseable by stock ezQuake/QTV.
	if (SV_CSQCActive() && (int)sv_mvd_csqc.value)
	{
		demo.recorder.fteprotocolextensions |= FTE_PEXT_CSQC;
		demo.recorder.csqcactive = true;
		// lazily allocate the recorder's CSQC delta bitset
		if (!demo.recorder.pendingcsqcbits && sv.max_edicts > 0)
		{
			demo.recorder.pendingcsqcbits = Q_calloc(sv.max_edicts, sizeof(uint64_t));
			demo.recorder.max_net_ents = sv.max_edicts;
		}
	}
#endif
#ifdef FTE_PEXT2_VOICECHAT
	demo.recorder.fteprotocolextensions2 |= FTE_PEXT2_VOICECHAT;
#endif

#ifdef FTE_PEXT_FLOATCOORDS
	//fix up extensions to match sv_bigcoords correctly. sorry for old clients not working.
	if (msg_coordsize == 4)
		demo.recorder.fteprotocolextensions |= FTE_PEXT_FLOATCOORDS;
	else
		demo.recorder.fteprotocolextensions &= ~FTE_PEXT_FLOATCOORDS;
#endif

#if defined(FTE_PEXT_TE_BULLET) && defined(FTE_PEXT2_REPLACEMENTDELTAS)
	/* Select both profile bits before writing either extension family. */
	if (sv.demo_format == 1) {
		demo.recorder.fteprotocolextensions |= FTE_PEXT_TE_BULLET;
		demo.recorder.fteprotocolextensions2 |= FTE_PEXT2_REPLACEMENTDELTAS;
	} else {
		demo.recorder.fteprotocolextensions &= ~FTE_PEXT_TE_BULLET;
		demo.recorder.fteprotocolextensions2 &= ~FTE_PEXT2_REPLACEMENTDELTAS;
	}
#elif defined(FTE_PEXT_TE_BULLET)
	demo.recorder.fteprotocolextensions &= ~FTE_PEXT_TE_BULLET;
#elif defined(FTE_PEXT2_REPLACEMENTDELTAS)
	demo.recorder.fteprotocolextensions2 &= ~FTE_PEXT2_REPLACEMENTDELTAS;
#endif

#ifdef PROTOCOL_VERSION_FTE
	if (demo.recorder.fteprotocolextensions)
	{
		MSG_WriteLong(&buf, PROTOCOL_VERSION_FTE);
		MSG_WriteLong(&buf, demo.recorder.fteprotocolextensions);
	}
#endif

#ifdef PROTOCOL_VERSION_FTE2
	if (demo.recorder.fteprotocolextensions2)
	{
		MSG_WriteLong(&buf, PROTOCOL_VERSION_FTE2);
		MSG_WriteLong(&buf, demo.recorder.fteprotocolextensions2);
	}
#endif

#ifdef PROTOCOL_VERSION_MVD1
	demo.recorder.mvdprotocolextensions1 |= MVD_PEXT1_HIDDEN_MESSAGES;
	if (demo.recorder.mvdprotocolextensions1)
	{
		MSG_WriteLong(&buf, PROTOCOL_VERSION_MVD1);
		MSG_WriteLong(&buf, demo.recorder.mvdprotocolextensions1);
	}
#endif

	MSG_WriteLong (&buf, PROTOCOL_VERSION);
	MSG_WriteLong (&buf, svs.spawncount);
	MSG_WriteString (&buf, SV_GetAdvertisedGamedir());


	MSG_WriteFloat (&buf, sv.time);

	// send full levelname
	MSG_WriteString (&buf, PR_GetEntityString(sv.edicts->v->message));

	// send the movevars
	MSG_WriteFloat(&buf, movevars.gravity);
	MSG_WriteFloat(&buf, movevars.stopspeed);
	MSG_WriteFloat(&buf, movevars.maxspeed);
	MSG_WriteFloat(&buf, movevars.spectatormaxspeed);
	MSG_WriteFloat(&buf, movevars.accelerate);
	MSG_WriteFloat(&buf, movevars.airaccelerate);
	MSG_WriteFloat(&buf, movevars.wateraccelerate);
	MSG_WriteFloat(&buf, movevars.friction);
	MSG_WriteFloat(&buf, movevars.waterfriction);
	MSG_WriteFloat(&buf, movevars.entgravity);

	// send music
	MSG_WriteByte (&buf, svc_cdtrack);
	MSG_WriteByte (&buf, 0); // none in demos

	//set start time
	snprintf(epoch, sizeof(epoch), "%lu", (unsigned long)time(NULL));
	Info_SetValueForKey (svs.info, "epoch", epoch, svs.info_size);

	// send server info string, as much as older clients take and as fits in buf
	SV_WriteFullServerinfo (&buf, first, sizeof(first), 0);

	// flush packet
	SV_WriteRecordMVDMessage (&buf);
	SZ_Clear (&buf);
	SV_MVDEmbedStartTimestamp();

	// then the serverinfo keys the string left out
	SV_MVDWriteServerinfoKeys (&buf, first);

	// soundlist
	do {
		if (!MSG_WriteSoundListChunk(&buf, sv.sound_precache, sound_count,
		                            sound_cursor, MAX_MSGLEN / 2, &next_sound)) {
			SV_Error("Unable to write MVD soundlist chunk");
		}
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
		sound_cursor = next_sound;
	} while (sound_cursor);

	// modellist
	MSG_WriteByte (&buf, svc_modellist);
	MSG_WriteByte (&buf, 0);

	n = 0;
	while (n + 1 < MAX_MODELS && (s = sv.model_precache[n+1]))
	{
		MSG_WriteString (&buf, s);
		if (buf.cursize > MAX_MSGLEN/2 && n & 0xff)
		{
			// partial flush as long as not at a zero boundary
			MSG_WriteByte (&buf, 0);
			MSG_WriteByte (&buf, n);
			SV_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
			if (n + 1 > 0xff)
			{
				MSG_WriteByte (&buf, svc_fte_modellistshort);
				MSG_WriteShort (&buf, n + 1);
			} else
			{
				MSG_WriteByte (&buf, svc_modellist);
				MSG_WriteByte (&buf, n + 1);
			}
		}
		n++;
	}

	if (buf.cursize)
	{
		MSG_WriteByte (&buf, 0);
		MSG_WriteByte (&buf, 0);
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	// static entities
	{
		int i, j;
		entity_state_t from = { 0 };

		for (i = 0; i < sv.static_entity_count; ++i) {
			entity_state_t* s = &sv.static_entities[i];

			if (buf.cursize >= MAX_MSGLEN/2) {
				SV_WriteRecordMVDMessage (&buf);
				SZ_Clear (&buf);
			}

			if (i >= MAX_LEGACY_STATIC_ENTITIES && !SV_MVD_UsesRD()) {
				// Older players stop with "Too many static entities".
				break;
			}
			if (SV_MVD_UsesRD()) {
				rd_entity_state_t rd;
				SV_RD_FromLegacy(&rd, s);
				MSG_WriteByte(&buf, svc_fte_spawnstatic2);
				if (!MSG_RD_WriteBaseline(&buf, &rd, false, (demo.recorder.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0))
					SV_Error("RD MVD static record does not fit");
			}
			else if (demo.recorder.fteprotocolextensions & FTE_PEXT_SPAWNSTATIC2) {
				MSG_WriteByte(&buf, svc_fte_spawnstatic2);
				SV_WriteDelta(&demo.recorder, &from, s, &buf, true);
			}
			else if (s->modelindex < 256) {
				MSG_WriteByte(&buf, svc_spawnstatic);
				MSG_WriteByte(&buf, s->modelindex);
				MSG_WriteByte(&buf, s->frame);
				MSG_WriteByte(&buf, s->colormap);
				MSG_WriteByte(&buf, s->skinnum);
				for (j = 0; j < 3; ++j) {
					MSG_WriteCoord(&buf, s->origin[j]);
					MSG_WriteAngle(&buf, s->angles[j]);
				}
			}
		}
	}

	// entity baselines
	{
		static entity_state_t empty_baseline = { 0 };
		int i, j;

		for (i = 0; i < sv.num_baseline_edicts; ++i) {
			edict_t* svent = EDICT_NUM(i);
			entity_state_t* s = &svent->e.baseline;

			if (buf.cursize >= MAX_MSGLEN/2) {
				SV_WriteRecordMVDMessage (&buf);
				SZ_Clear (&buf);
			}

			if (!s->number || !s->modelindex || !memcmp(s, &empty_baseline, sizeof(empty_baseline))) {
				continue;
			}

			if (SV_MVD_UsesRD()) {
				rd_entity_state_t rd;
				SV_RD_FromLegacy(&rd, s);
				MSG_WriteByte(&buf, svc_fte_spawnbaseline2);
				if (!MSG_RD_WriteBaseline(&buf, &rd, true, (demo.recorder.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0))
					SV_Error("RD MVD baseline record does not fit");
			}
			else if (demo.recorder.fteprotocolextensions & FTE_PEXT_SPAWNSTATIC2) {
				MSG_WriteByte(&buf, svc_fte_spawnbaseline2);
				SV_WriteDelta(&demo.recorder, &empty_baseline, s, &buf, true);
			}
			else if (s->modelindex < 256) {
				MSG_WriteByte(&buf, svc_spawnbaseline);
				MSG_WriteShort(&buf, i);
				MSG_WriteByte(&buf, s->modelindex);
				MSG_WriteByte(&buf, s->frame);
				MSG_WriteByte(&buf, s->colormap);
				MSG_WriteByte(&buf, s->skinnum);
				for (j = 0; j < 3; j++) {
					MSG_WriteCoord(&buf, s->origin[j]);
					MSG_WriteAngle(&buf, s->angles[j]);
				}
			}
		}
	}

	// prespawn
	for (n = 0; n < sv.num_signon_buffers; n++)
	{
		if (buf.cursize+sv.signon_buffer_size[n] > MAX_MSGLEN/2)
		{
			SV_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
		SZ_Write (&buf,
		          sv.signon_buffers[n],
		          sv.signon_buffer_size[n]);
	}

#ifdef SV_HAS_CSQC
	// the particle effect names, for a stream that takes the messages that use them
	if (SV_WantsQCStats (&demo.recorder))
	{
		for (i = 1; i <= sv.particle_precache_count; i++)
		{
			if (buf.cursize > MAX_MSGLEN/2)
			{
				SV_WriteRecordMVDMessage (&buf);
				SZ_Clear (&buf);
			}
			MSG_WriteByte (&buf, svc_fte_precache);
			MSG_WriteShort (&buf, i | FTEPC_PARTICLE);
			MSG_WriteString (&buf, sv.particle_precache[i]);
		}
	}
#endif

	if (buf.cursize > MAX_MSGLEN/2)
	{
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("cmd spawn %i 0\n",svs.spawncount) );

	if (buf.cursize)
	{
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	// send current status of all other players

	for (i = 0; i < MAX_CLIENTS; i++)
	{
		player = svs.clients + i;

		// there spectators NOT ignored, since this info required, at least userinfo

		MSG_WriteByte (&buf, svc_updatefrags);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, player->old_frags);

		MSG_WriteByte (&buf, svc_updateping);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, SV_CalcPing(player));

		MSG_WriteByte (&buf, svc_updatepl);
		MSG_WriteByte (&buf, i);
		MSG_WriteByte (&buf, player->lossage);

		MSG_WriteByte (&buf, svc_updateentertime);
		MSG_WriteByte (&buf, i);
		MSG_WriteFloat (&buf, SV_ClientGameTime(player));

		Info_ReverseConvert(&player->_userinfoshort_ctx_, info, sizeof(info));
		Info_RemovePrefixedKeys (info, '_');	// server passwords, etc

		MSG_WriteByte (&buf, svc_updateuserinfo);
		MSG_WriteByte (&buf, i);
		MSG_WriteLong (&buf, player->userid);
		MSG_WriteString (&buf, info);

		if (buf.cursize > MAX_MSGLEN/2)
		{
			SV_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	if (buf.cursize)
	{
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	// Send complete player states, including fields omitted by the last delta.
	for (i = 0; !SV_MVD_UsesRD() && i < MAX_CLIENTS; i++)
	{
		demo_client_t state;
		int j, flags;

		/* Draining queued frames may have restored the previous occupant's state. */
		if (demo.resend_player_stats[i])
			demo.clients[i].parsecount = MVD_NO_PLAYER_FRAME;

		player = svs.clients + i;
		if (player->state != cs_spawned || player->spectator)
			continue;

		if (SV_MVD_HasPlayerBase(i, demo.parsecount)) {
			state = demo.clients[i];
		}
		else {
			/* Live HUD values can fall to zero before the first sample. */
			demo.resend_player_stats[i] = true;
			ent = player->edict;
			VectorCopy(ent->v->origin, state.origin);
			VectorCopy(ent->v->angles, state.angles);
			state.angles[0] *= -3;
#ifdef USE_PR2
			if (player->isBot)
				VectorCopy(ent->v->v_angle, state.angles);
#endif
			state.angles[2] = 0;
			if (ent->v->health <= 0) {
				state.angles[0] = 0;
				state.angles[1] = ent->v->angles[1];
			}
			state.flags = (ent->v->health <= 0 ? DF_DEAD : 0) | (ent->v->mins[2] != -24 ? DF_GIB : 0);
			state.frame = ent->v->frame;
			state.model = ent->v->modelindex;
			state.skinnum = ent->v->skin;
			state.effects = ent->v->effects;
			state.weaponframe = ent->v->weaponframe;
		}

		flags = mvd_full_player_fields | (state.flags & (DF_DEAD | DF_GIB));

		MSG_WriteByte (&buf, svc_playerinfo);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, flags);
		MSG_WriteByte (&buf, state.frame);

		for (j = 0; j < 3; j++)
			MSG_WriteCoord (&buf, state.origin[j]);
		for (j = 0; j < 3; j++)
			MSG_WriteAngle16 (&buf, state.angles[j]);

		MSG_WriteByte (&buf, state.model);
		MSG_WriteByte (&buf, state.skinnum);
		MSG_WriteByte (&buf, state.effects);
		MSG_WriteByte (&buf, state.weaponframe);

		if (buf.cursize > MAX_MSGLEN/2)
		{
			SV_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	// we really need clear buffer before sending stats
	if (buf.cursize)
	{
		SV_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	// send stats
	for (i = 0; i < MAX_CLIENTS; i++)
	{
		int		statsi[MAX_SV_STATS];
		int		j;
		int		n;
#ifdef SV_HAS_CSQC
		float	statsf[MAX_SV_STATS];
		const char *statss[MAX_SV_STATS];
#endif

		player = svs.clients + i;
		ent = player->edict;

		if (player->state != cs_spawned)
			continue;

		if (player->spectator)
			continue;

		if (!SV_MVD_UsesRD() && SV_MVD_HasPlayerBase(i, demo.parsecount)) {
			memcpy(statsi, demo.stats[i], sizeof(statsi));
#ifdef SV_HAS_CSQC
			memcpy(statsf, demo.statsf[i], sizeof(statsf));
			memcpy((void *)statss, demo.statss[i], sizeof(statss));
#endif
		}
		else {
			memset(statsi, 0, sizeof(statsi));
#ifdef SV_HAS_CSQC
			memset(statsf, 0, sizeof(statsf));
			memset((void *)statss, 0, sizeof(statss));
#endif

			statsi[STAT_HEALTH]       = ent->v->health;
			statsi[STAT_WEAPON]       = SV_ModelIndex(PR_GetEntityString(ent->v->weaponmodel));
			statsi[STAT_AMMO]         = ent->v->currentammo;
			statsi[STAT_ARMOR]        = ent->v->armorvalue;
			statsi[STAT_SHELLS]       = ent->v->ammo_shells;
			statsi[STAT_NAILS]        = ent->v->ammo_nails;
			statsi[STAT_ROCKETS]      = ent->v->ammo_rockets;
			statsi[STAT_CELLS]        = ent->v->ammo_cells;
			statsi[STAT_ACTIVEWEAPON] = ent->v->weapon;

			/* RD carries corpse/gib viewheight explicitly instead of legacy flags. */
			if (ent->v->health > 0 || SV_MVD_UsesRD()) {
				statsi[STAT_VIEWHEIGHT] = ent->v->view_ofs[2];
			}

			statsi[STAT_ITEMS] = SV_ItemsStat(ent);

#ifdef SV_HAS_CSQC
			// clientstat/pointerstat registered stats (32..255) for the recorder.
			if (SV_WantsQCStats (&demo.recorder))
				SV_UpdateQCStats (ent, statsi, statsf, statss);
#endif
		}

		// legacy 32 stats unless the recorder is explicitly CSQC
#ifdef SV_HAS_CSQC
		n = SV_WantsQCStats (&demo.recorder) ? MAX_SV_STATS : MAX_WIRE_STATS;
#else
		n = MAX_WIRE_STATS;
#endif

		for (j = 0; j < n; j++)
		{
#ifdef SV_HAS_CSQC
			// float/string stats use their own wire opcodes
			if (SV_QCStatKind(j) == QCSTAT_KIND_FLOAT)
			{
				if (statsf[j] && statsf[j] != (float)(int)statsf[j])
				{
					MSG_WriteByte(&buf, svc_fte_updatestatfloat);
					MSG_WriteByte(&buf, j);
					MSG_WriteFloat(&buf, statsf[j]);
				}
				else if ((int)statsf[j] >= 0 && (int)statsf[j] <= 255)
				{
					MSG_WriteByte(&buf, svc_updatestat);
					MSG_WriteByte(&buf, j);
					MSG_WriteByte(&buf, (int)statsf[j]);
				}
				else
				{
					MSG_WriteByte(&buf, svc_updatestatlong);
					MSG_WriteByte(&buf, j);
					MSG_WriteLong(&buf, (int)statsf[j]);
				}
				continue;
			}
			if (SV_QCStatKind(j) == QCSTAT_KIND_STRING)
			{
				MSG_WriteByte(&buf, svc_fte_updatestatstring);
				MSG_WriteByte(&buf, j);
				MSG_WriteString(&buf, (char *)(statss[j] ? statss[j] : ""));
				continue;
			}
#endif
			if (statsi[j] >= 0 && statsi[j] <= 255)
			{
				MSG_WriteByte(&buf, svc_updatestat);
				MSG_WriteByte(&buf, j);
				MSG_WriteByte(&buf, statsi[j]);
			}
			else
			{
				MSG_WriteByte(&buf, svc_updatestatlong);
				MSG_WriteByte(&buf, j);
				MSG_WriteLong(&buf, statsi[j]);
			}
		}

		if (buf.cursize)
		{
			SV_WriteRecordMVDStatsMessage(&buf, i);
			SZ_Clear (&buf);
		}
	}

	// above stats writing must clear buffer
	if (buf.cursize)
	{
		Sys_Error("SV_MVD_SendInitialGamestate: buf.cursize %d", buf.cursize);
	}

	if (SV_MVD_UsesRD() && !SV_MVD_WriteRDEntities(true))
		SV_Error("Could not write RD MVD initial state");

	// send all current light styles
	for (i=0 ; i<MAX_LIGHTSTYLES ; i++)
	{
		MSG_WriteByte (&buf, svc_lightstyle);
		MSG_WriteByte (&buf, (char)i);
		MSG_WriteString (&buf, sv.lightstyles[i]);
	}

	// get the client to check and download skins
	// when that is completed, a begin command will be issued
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, "skins\n");

	SV_WriteRecordMVDMessage (&buf);

	/* Like QTV, advance only the joining viewer past frame zero. Otherwise
	 * a same-tick player delta can discard the player state from signon. */
	if (dest && dest->nextdest && !SV_MVD_UsesRD())
		MVD_WriteMessage(NULL, 5);

//	SV_WriteSetMVDMessage();

	for (d = demo.dest; d; d = d->nextdest) {
		if (!dest || dest == d) {
			DemoTrimCache(d);
		}
	}
	singledest = NULL;
}

/*
====================
SV_MVD_Record_f

record <demoname>
====================
*/
void SV_MVD_Record_f (void)
{
	char newname[MAX_DEMO_NAME];

	if (Cmd_Argc() != 2)
	{
		Con_Printf ("record <demoname>\n");
		return;
	}

	if (sv.state != ss_active)
	{
		Con_Printf ("Not active yet.\n");
		return;
	}

	// clear old demos
	if (!SV_DirSizeCheck())
		return;

	strlcpy(newname, va("%s%s%s", sv_demoPrefix.string, SV_CleanName((unsigned char*)Cmd_Argv(1)),
						sv_demoSuffix.string), sizeof(newname) - 4);

	if (strcmp(COM_FileExtension(newname), "mvd"))
		strlcat(newname, ".mvd", sizeof(newname));

	//
	// open the demo file and start recording
	//
	SV_MVD_StartFile(newname);
}

/*
====================
SV_MVDEasyRecord_f

easyrecord [demoname]
====================
*/

// Include each port's staging directory and any subdirectory in sv_demoPrefix.
static qbool SV_DemoNameTaken(const char *name)
{
	const char *base = strrchr(name, '/');
	int sub = base ? (int)(base - name + 1) : 0;
	char *quoted = quote((char *)(base ? base + 1 : name));
	char pattern[MAX_OSPATH * 7];
	dir_t dir;
	int i, count, *ports;
	qbool taken = false;

	if (!quoted)
		return true;
	snprintf(pattern, sizeof(pattern), "^%s%s", quoted, sv_demoRegexp.string);
	Q_free(quoted);

	// Sys_listdir reuses its list. Save the port numbers before looking inside.
	dir = Sys_listdir_no_metadata(va("%s/" DEMO_STAGING_DIR, SV_DemoDirPath()), "^[0-9]{1,5}$");
	count = dir.numfiles;
	if (count) {
		ports = Q_malloc(count * sizeof(*ports));
		for (i = 0; i < count; i++)
			ports[i] = Q_atoi(dir.files[i].name);
		for (i = 0; i < count && !taken; i++) {
			const char *path = va("%s/" DEMO_STAGING_DIR "/%d/%.*s", SV_DemoDirPath(), ports[i], sub, name);
			taken = Sys_listdir_no_metadata(path, pattern).matched;
		}
		Q_free(ports);
	}
	return taken || Sys_listdir_no_metadata(va("%s/%.*s", SV_DemoDirPath(), sub, name), pattern).matched;
}

void SV_MVDEasyRecord_f (void)
{
	int		c;
	char	name[MAX_DEMO_NAME];
	char	name2[MAX_OSPATH*7]; // scream
	char	name4[MAX_OSPATH*7]; // scream

	int		i;

	c = Cmd_Argc();
	if (c > 2)
	{
		Con_Printf ("easyrecord [demoname]\n");
		return;
	}

	if (!SV_DirSizeCheck()) // clear old demos
		return;

	if (c == 2)
		strlcpy (name, Cmd_Argv(1), sizeof(name));
	else
	{
		i = Dem_CountPlayers();
		if ((int)teamplay.value >= 1 && i > 2)
		{
			// Teamplay
			snprintf (name, sizeof(name), "%don%d_", Dem_CountTeamPlayers(Dem_Team(1)), Dem_CountTeamPlayers(Dem_Team(2)));
			if ((int)sv_demoExtraNames.value > 0)
			{
				strlcat (name, va("[%s]_%s_vs_[%s]_%s_%s",
				                  Dem_Team(1), Dem_PlayerNameTeam(Dem_Team(1)),
				                  Dem_Team(2), Dem_PlayerNameTeam(Dem_Team(2)),
				                  sv.mapname), sizeof(name));
			}
			else
				strlcat (name, va("%s_vs_%s_%s", Dem_Team(1), Dem_Team(2), sv.mapname), sizeof(name));
		}
		else
		{
			if (i == 2)
			{
				// Duel
				snprintf (name, sizeof(name), "duel_%s_vs_%s_%s",
				          Dem_PlayerName(1),
				          Dem_PlayerName(2),
				          sv.mapname);
			}
			else
			{
				// FFA
				snprintf (name, sizeof(name), "ffa_%s(%d)", sv.mapname, i);
			}
		}
	}

	// <-

	// Make sure the filename doesn't contain illegal characters
	strlcpy(name, va("%s%s%s", sv_demoPrefix.string,
			 SV_CleanName((unsigned char*)name), sv_demoSuffix.string), MAX_DEMO_NAME - 8);
	strlcpy(name2, name, sizeof(name2));

	// FIXME: very SLOW
	for (i = 1; SV_DemoNameTaken(name2); )
		snprintf(name2, sizeof(name2), "%s_%02i", name, i++);

	strlcpy(name4, name2, sizeof(name4));
	strlcat(name2, ".mvd", sizeof(name2));
	snprintf(name4, sizeof(name4), "%s", va("%s/%s.xml", sv_demoDir.string, name4));
	Cvar_Set(&extralogname, name4);

	SV_MVD_StartFile(name2);
}

//============================================================

static void MVD_Init (void)
{
	int p, size = DEMO_CACHE_MIN_SIZE;

	memset(&demo, 0, sizeof(demo)); // clear whole demo struct at least once
	
	Cvar_Register (&sv_demo_format);
	Cvar_Register (&sv_demo_rd_predinfo);
	Cvar_Register (&sv_demofps);
	Cvar_Register (&sv_demoIdlefps);
	Cvar_Register (&sv_demoPings);
	Cvar_Register (&sv_demoUseCache);
	Cvar_Register (&sv_demoCacheSize);
	Cvar_Register (&sv_demoMaxSize);
	Cvar_Register (&sv_demoMaxDirSize);
	Cvar_Register (&sv_demoClearOld); //bliP: 24/9 clear old demos
	Cvar_Register (&sv_demoDir);
	Cvar_Register (&sv_demoDirAlt);
	Cvar_Register (&sv_demoPrefix);
	Cvar_Register (&sv_demoSuffix);
	Cvar_Register (&sv_onrecordfinish);
	Cvar_Register (&sv_ondemoremove);
	Cvar_Register (&sv_demotxt);
	Cvar_Register (&sv_demoExtraNames);
	Cvar_Register (&sv_demoRegexp);
	Cvar_Register (&sv_silentrecord);
#ifdef SV_HAS_CSQC
	Cvar_Register (&sv_mvd_csqc);
#endif

	Cvar_Register (&extralogname);

	p = COM_CheckParm(cmdline_param_server_democache_kb);
	if (p)
	{
		if (p < COM_Argc()-1)
			size = Q_atoi (COM_Argv(p+1)) * 1024;
		else
			Sys_Error ("MVD_Init: you must specify a size in KB after -democache");
	}

	if (size < DEMO_CACHE_MIN_SIZE)
	{
		Con_Printf("Minimum memory size for demo cache is %dk\n", DEMO_CACHE_MIN_SIZE / 1024);
		size = DEMO_CACHE_MIN_SIZE;
	}

	Cvar_SetROM(&sv_demoCacheSize, va("%d", size/1024));
	CleanName_Init();
}

void SV_UserCmdTrace_f(void)
{
	const char* user = Cmd_Argv(1);
	const char* option_ = Cmd_Argv(2);
	qbool option = false;
	int uid, i;

	if (Cmd_Argc() != 3) {
		Con_Printf("Usage: %s userid (on | off)\n", Cmd_Argv(0));
		return;
	}

	if (!strcmp(option_, "on")) {
		option = true;
	}
	else if (strcmp(option_, "off")) {
		Con_Printf("Usage: %s userid (on | off)\n", Cmd_Argv(0));
		return;
	}

	uid = atoi(user);
	if (!uid) {
		Con_Printf("Usage: %s userid (on | off)\n", Cmd_Argv(0));
		return;
	}

	for (i = 0; i < MAX_CLIENTS; i++) {
		if (!svs.clients[i].state) {
			continue;
		}
		if (svs.clients[i].userid == uid) {
			svs.clients[i].mvd_write_usercmds = option;
			return;
		}
	}

	Con_Printf("Couldn't find userid %d\n", uid);
	return;
}

void SV_MVDInit(void)
{
	MVD_Init();

#ifdef SERVERONLY
	// name clashes with client.
	// would be nice to prefix it with sv_demo*,
	// but mods use it like that already, so we keep it for backward compatibility.
	Cmd_AddCommand ("record",			SV_MVD_Record_f);
	Cmd_AddCommand ("easyrecord",		SV_MVDEasyRecord_f);
	Cmd_AddCommand ("stop",				SV_MVDStop_f);
#endif
	// that how thouse commands should be called.
	Cmd_AddCommand ("sv_demorecord",	SV_MVD_Record_f);
	Cmd_AddCommand ("sv_demoeasyrecord",SV_MVDEasyRecord_f);
	Cmd_AddCommand ("sv_demostop",		SV_MVDStop_f);

	// that one does not clashes with client, but keep name for backward compatibility.
	Cmd_AddCommand ("cancel",			SV_MVD_Cancel_f);
	// that how thouse commands should be called.
	Cmd_AddCommand ("sv_democancel",	SV_MVD_Cancel_f);
	// this ones prefixed OK.
	Cmd_AddCommand ("sv_lastscores",	SV_LastScores_f);
	Cmd_AddCommand ("sv_demolist",		SV_DemoList_f);
	Cmd_AddCommand ("sv_demolistr",		SV_DemoListRegex_f);
	Cmd_AddCommand ("sv_demolistregex",	SV_DemoListRegex_f);
	Cmd_AddCommand ("sv_demoremove",	SV_MVDRemove_f);
	Cmd_AddCommand ("sv_demonumremove",	SV_MVDRemoveNum_f);
	Cmd_AddCommand ("sv_demoinfoadd",	SV_MVDInfoAdd_f);
	Cmd_AddCommand ("sv_demoinforemove",SV_MVDInfoRemove_f);
	Cmd_AddCommand ("sv_demoinfo",		SV_MVDInfo_f);
	Cmd_AddCommand ("sv_demoembedinfo", SV_MVDEmbedInfo_f);
	// not prefixed.
#ifdef SERVERONLY
	Cmd_AddCommand ("script",			SV_Script_f);
#endif

	Cmd_AddCommand ("sv_usercmdtrace",  SV_UserCmdTrace_f);

	SV_QTV_Init();
}

static const mvddest_t *SV_MVDActiveFile(void)
{
	const mvddest_t *d;

	for (d = demo.dest; d; d = d->nextdest) {
		if (d->record_path) {
			return d;
		}
	}

	return NULL;
}

const char* SV_MVDDemoName(void)
{
	const mvddest_t *d = SV_MVDActiveFile();

	return d ? d->name : NULL;
}

qbool SV_FormatActiveDemoTxtPath(char *path, size_t size)
{
	const mvddest_t *d = SV_MVDActiveFile();
	const char *relative;

	if (!d)
		return false;

	// The recorder already resolved this prefix against basedir.
	relative = d->record_relpath;
	if (SV_DemoDirUsesBasedir(relative))
		relative += 3;
	if (FS_UnsafeFilename(relative) || FS_HasAmbiguousWindowsPath(relative))
		return false;

	return strlcpy(path, SV_RecordTxtPath(d->record_path), size) < size;
}

// The .txt of the demo being recorded, wherever the recorder opened it. The
// server chose that path itself, so a demo name with ".." in it works too.
qbool SV_FormatRecordingTxtPath(char *path, size_t size)
{
	const mvddest_t *d = SV_MVDActiveFile();

	return d && strlcpy(path, SV_RecordTxtPath(d->record_path), size) < size;
}

#endif // !CLIENTONLY
