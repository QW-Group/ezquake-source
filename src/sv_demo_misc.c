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

// sv_demo_misc.c - misc demo related stuff, helpers

#ifndef CLIENTONLY
#include "qwsvdef.h"
#include <inttypes.h>
#ifdef PCRE2_CODE_UNIT_WIDTH
#include <pcre2.h>
#endif

#define MAX_DEMOINFO_SIZE (1024 * 200)
static char chartbl[256];

void SV_MVDEmbedStartTimestamp(void)
{
	mvdhidden_block_header_t header;
	uint64_t v;
	byte buf[10];
	int len = 0;

	if (!sv.mvdrecording) {
		return;
	}

	// ULE128-encode the millisecond timestamp: 7 data bits per byte, MSB set
	// on every byte except the last. Aligns with the remaster's variable-length
	// int convention and extends gracefully past 64 bits.
	v = Sys_TimestampMilliseconds();
	while (v >= 0x80) {
		buf[len++] = (byte)((v & 0x7F) | 0x80);
		v >>= 7;
	}
	buf[len++] = (byte)v;

	header.length = LittleLong(len);
	header.type_id = LittleShort(mvdhidden_demo_start_timestamp_ms);

	if (!MVDWrite_HiddenBlockBegin(sizeof(header.length) + sizeof(header.type_id) + len)) {
		return;
	}

	MVD_SZ_Write(&header.length, sizeof(header.length));
	MVD_SZ_Write(&header.type_id, sizeof(header.type_id));
	MVD_SZ_Write(buf, len);
}

/*
====================
CleanName_Init

sets chararcter table for quake text->filename translation
====================
*/
void CleanName_Init (void)
{
	int i;

	for (i = 0; i < 256; i++)
		chartbl[i] = (((i&127) < 'a' || (i&127) > 'z') && ((i&127) < '0' || (i&127) > '9')) ? '_' : (i&127);

	// special cases

	// numbers
	for (i = 18; i < 29; i++)
		chartbl[i] = chartbl[i + 128] = i + 30;

	// allow lowercase only
	for (i = 'A'; i <= 'Z'; i++)
		chartbl[i] = chartbl[i+128] = i + 'a' - 'A';

	// brackets
	chartbl[29] = chartbl[29+128] = chartbl[128] = '(';
	chartbl[31] = chartbl[31+128] = chartbl[130] = ')';
	chartbl[16] = chartbl[16 + 128]= '[';
	chartbl[17] = chartbl[17 + 128] = ']';

	// dot
	chartbl[5] = chartbl[14] = chartbl[15] = chartbl[28] = chartbl[46] = '.';
	chartbl[5 + 128] = chartbl[14 + 128] = chartbl[15 + 128] = chartbl[28 + 128] = chartbl[46 + 128] = '.';

	// !
	chartbl[33] = chartbl[33 + 128] = '!';

	// #
	// chartbl[35] = chartbl[35 + 128] = '#';

	// %
	// chartbl[37] = chartbl[37 + 128] = '%';

	// &
	// chartbl[38] = chartbl[38 + 128] = '&';

	// '
	chartbl[39] = chartbl[39 + 128] = '\'';

	// (
	chartbl[40] = chartbl[40 + 128] = '(';

	// )
	chartbl[41] = chartbl[41 + 128] = ')';

	// +
	chartbl[43] = chartbl[43 + 128] = '+';

	// -
	chartbl[45] = chartbl[45 + 128] = '-';

	// @
	chartbl[64] = chartbl[64 + 128] = '@';

	// ^
	//	chartbl[94] = chartbl[94 + 128] = '^';


	chartbl[91] = chartbl[91 + 128] = '[';
	chartbl[93] = chartbl[93 + 128] = ']';

	chartbl[16] = chartbl[16 + 128] = '[';
	chartbl[17] = chartbl[17 + 128] = ']';

	chartbl[123] = chartbl[123 + 128] = '{';
	chartbl[125] = chartbl[125 + 128] = '}';
}

/*
====================
SV_CleanName

Cleans the demo name, removes restricted chars, makes name lowercase
====================
*/
char *SV_CleanName (unsigned char *name)
{
	static char text[1024];
	char *out = text;

	if (!name || !*name)
	{
		*out = '\0';
		return text;
	}

	*out = chartbl[*name++];

	while (*name && ((out - text) < (int) sizeof(text)))
		if (*out == '_' && chartbl[*name] == '_')
			name++;
		else *++out = chartbl[*name++];

	*++out = 0;
	return text;
}

typedef struct {
	char *path;
	int64_t size;
	time_t mtime;
} demo_cleanup_file_t;

typedef struct {
	int count, limit;
	demo_cleanup_file_t files[2 * MAX_DEMO_CLEAR_OLD];
} demo_cleanup_t;

// Keep only the oldest files, in removal order. Leave equal dates in scan order.
static void SV_ConsiderDemoCleanup(demo_cleanup_t *cleanup, const char *name, const sys_dirinfo_t *info)
{
	demo_cleanup_file_t *files = cleanup->files;
	char path[MAX_OSPATH * 7];
	int i = cleanup->count;

	if (!cleanup->limit || (i == cleanup->limit && info->mtime >= files[i - 1].mtime)) {
		return;
	}
	if (!SV_FormatDemoPath(path, sizeof(path), sv_demoDir.string, name)) {
		return;
	}
	if (i == cleanup->limit) {
		--i;
		Q_free(files[i].path);
	}
	else {
		++cleanup->count;
	}
	while (i > 0 && info->mtime < files[i - 1].mtime) {
		files[i] = files[i - 1];
		--i;
	}
	files[i].path = Q_strdup(path);
	files[i].size = info->size;
	files[i].mtime = info->mtime;
}

// The quota includes non-demo files and is independent of the demo list limits.
static int64_t SV_DemoDirectorySize(demo_cleanup_t *cleanup)
{
	sys_dir_t *dir;
	const char *name;
	int64_t size = 0;
	int status = Sys_DirOpen(SV_DemoDirPath(), &dir);

	if (status <= 0) {
		return status; // A missing directory is empty before the first recording.
	}
	while ((status = Sys_DirNext(dir, &name)) > 0) {
		sys_dirinfo_t info;

		if (!strcmp(name, ".") || !strcmp(name, "..")) {
			continue;
		}
		if (!Sys_DirInfo(dir, &info) || info.size > INT64_MAX - size) {
			status = -1;
			break;
		}
		if (info.directory) {
			continue;
		}
		size += info.size;
		if (cleanup) {
			SV_ConsiderDemoCleanup(cleanup, name, &info);
		}
	}
	Sys_DirClose(dir);
	return status < 0 ? -1 : size;
}

qbool SV_DirSizeCheck(void)
{
	int64_t limit = SV_SizeLimit(&sv_demoMaxDirSize);
	enum { MAX_CLEANUP_BATCHES = 10, MAX_CLEANUP_FILES = 1000 };
	demo_cleanup_t cleanup = { 0 };
	int batch_size = 0, removed = 0, batches = 0;
	int64_t size;
	qbool capped, failed = false;

	if (!limit) {
		return true;
	}
	if (sv_demoClearOld.value >= 1) {
		// Registration can bypass OnChange for a pre-existing cvar.
		batch_size = (int)min(sv_demoClearOld.value, MAX_DEMO_CLEAR_OLD);
		if ((int)sv_demotxt.value) {
			batch_size *= 2;
		}
	}

	for (;;) {
		int i, count;

		// Recheck actual usage and select the next batch in the same scan.
		capped = batches == MAX_CLEANUP_BATCHES || removed == MAX_CLEANUP_FILES;
		cleanup.limit = capped ? 0 : min(batch_size, MAX_CLEANUP_FILES - removed);
		cleanup.count = 0;
		size = SV_DemoDirectorySize(cleanup.limit ? &cleanup : NULL);
		for (count = 0; count < cleanup.count && size > limit; ++count) {
			demo_cleanup_file_t *file = &cleanup.files[count];

			if (Sys_remove(file->path) != 0) {
				Con_Printf("Cannot remove %s, recording refused\n", file->path);
				failed = true;
				break;
			}
			size -= file->size;
		}
		for (i = 0; i < cleanup.count; ++i) {
			Q_free(cleanup.files[i].path);
		}
		removed += count;
		if (failed || !count) {
			break;
		}
		++batches;
	}

	if (removed) {
		FS_FlushFSHash();
		Con_Printf("Cleared %d old file%s\n", removed, removed == 1 ? "" : "s");
	}
	if (failed) {
		return false;
	}
	if (size < 0) {
		Con_Printf("Cannot determine demo directory size, recording refused\n");
		return false;
	}
	if (size > limit && capped) {
		Con_Printf("Demo cleanup reached a safety limit (%d/%d batches, %d/%d files removed), recording refused.\n"
			"Directory size %" PRId64 " bytes, quota %" PRId64 " bytes. "
			"Move files out of the demo directory or increase sv_demoMaxDirSize.\n",
			batches, MAX_CLEANUP_BATCHES, removed, MAX_CLEANUP_FILES, size, limit);
		return false;
	}
	if (size > limit) {
		Con_Printf("Insufficient directory space, increase sv_demoMaxDirSize\n");
		return false;
	}
	return true;
}

// Append a quoted file argument followed by a space. Allow two bytes per input byte.
static char *SV_AppendRecordArg(char *out, const char *value)
{
	const char *p = value;

	*out++ = '"';
	while (*p) {
#ifndef _WIN32
		// Sys_Script passes these arguments through the POSIX shell.
		if (strchr("\\\"$`", *p)) {
			*out++ = '\\';
		}
#endif
		*out++ = *p++;
	}
#ifdef _WIN32
	// A trailing backslash must not escape the closing quote in the Windows command line.
	while (p > value && p[-1] == '\\') {
		*out++ = '\\';
		--p;
	}
#endif
	*out++ = '"';
	*out++ = ' ';
	return out;
}

void SV_RunOnRecordFinish(char *relpath)
{
	if (sv_onrecordfinish.string[0])
	{
		extern redirect_t sv_redirected;
		redirect_t old = sv_redirected;
		char *name = strrchr(relpath, '/');
		char *args, *out, *extension;

		*name++ = '\0';
		extension = strrchr(name, '.');

		if (extension) {
			*extension = '\0';
		}
		args = Q_malloc(2 * (strlen(relpath) + strlen(name)) + sizeof("\"\" \"\" "));
		out = SV_AppendRecordArg(args, relpath);
		out = SV_AppendRecordArg(out, name);
		*out = '\0';

		// Only the configured script and its extra arguments use the command parser.
		Cmd_TokenizeString(va("script %s", sv_onrecordfinish.string));
		sv_redirected = RD_NONE;
		SV_RunScript(args);
		sv_redirected = old;
		Q_free(args);
	}

	// force cache rebuild.
	FS_FlushFSHash();
}

char *SV_PrintTeams (void)
{
	char			*teams[MAX_CLIENTS];
	int				i, j, numcl = 0, numt = 0, scores;
	client_t		*clients[MAX_CLIENTS];
	char			buf[2048];
	static char		lastscores[2048];
	extern cvar_t	teamplay;
	date_t			date;
	SV_TimeOfDay(&date, "%a %b %d, %H:%M:%S %Y");

	// count teams and players
	for (i=0; i < MAX_CLIENTS; i++)
	{
		if (svs.clients[i].state != cs_spawned)
			continue;
		if (svs.clients[i].spectator)
			continue;

		clients[numcl++] = &svs.clients[i];
		for (j = 0; j < numt; j++)
			if (!strcmp(svs.clients[i].team, teams[j]))
				break;
		if (j != numt)
			continue;

		teams[numt++] = svs.clients[i].team;
	}

	// create output
	lastscores[0] = 0;
	snprintf(buf, sizeof(buf),
		"date %s\nmap %s\nteamplay %d\ndeathmatch %d\ntimelimit %d\n",
		date.str, sv.mapname, (int)teamplay.value, (int)deathmatch.value,
		(int)timelimit.value);
	if (numcl == 2) // duel
	{
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf),
			"player1: %s (%i)\nplayer2: %s (%i)\n",
			clients[0]->name, clients[0]->old_frags,
			clients[1]->name, clients[1]->old_frags);
		snprintf(lastscores, sizeof(lastscores), "duel: %s vs %s @ %s - %i:%i\n",
			clients[0]->name, clients[1]->name, sv.mapname,
			clients[0]->old_frags, clients[1]->old_frags);
	}
	else if (!(int)teamplay.value) // ffa
	{
		snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "players:\n");
		snprintf(lastscores, sizeof(lastscores), "ffa:");
		for (i = 0; i < numcl; i++)
		{
			snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf),
				"  %s (%i)\n", clients[i]->name, clients[i]->old_frags);
			snprintf(lastscores + strlen(lastscores), sizeof(lastscores) - strlen(lastscores),
				"  %s(%i)", clients[i]->name, clients[i]->old_frags);
		}
		snprintf(lastscores + strlen(lastscores),
			sizeof(lastscores) - strlen(lastscores), " @ %s\n", sv.mapname);
	}
	else
	{ // teamplay
		snprintf(lastscores, sizeof(lastscores), "tp:");
		for (j = 0; j < numt; j++)
		{
			snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf),
				"team[%i] %s:\n", j, teams[j]);
			snprintf(lastscores + strlen(lastscores), sizeof(lastscores) - strlen(lastscores),
				"%s[", teams[j]);
			scores = 0;
			for (i = 0; i < numcl; i++)
				if (!strcmp(clients[i]->team, teams[j]))
				{
					snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf),
						"  %s (%i)\n", clients[i]->name, clients[i]->old_frags);
					snprintf(lastscores + strlen(lastscores), sizeof(lastscores) - strlen(lastscores),
						" %s(%i) ", clients[i]->name, clients[i]->old_frags);
					scores += clients[i]->old_frags;
				}
			snprintf(lastscores + strlen(lastscores), sizeof(lastscores) - strlen(lastscores),
				"](%i)  ", scores);

		}
		snprintf(lastscores + strlen(lastscores),
			sizeof(lastscores) - strlen(lastscores), "@ %s\n", sv.mapname);
	}

	Q_normalizetext(buf);
	Q_normalizetext(lastscores);
	strlcat(lastscores, buf, sizeof(lastscores));
	return lastscores;
}


void SV_DemoList (qbool use_regex)
{
	mvddest_t *d;
	dir_t	dir;
	file_t	*list;
	int64_t size, limit;
	int		i, j, n;
	int		files[MAX_DIRFILES + 1];

#ifdef PCRE2_CODE_UNIT_WIDTH
	PCRE2_SIZE	error_offset;
	pcre2_code	*preg;
	pcre2_match_data *match_data = NULL;
	int error;
#else
	int	r;
	pcre	*preg;
	const char	*errbuf;
#endif

	memset(files, 0, sizeof(files));

	Con_Printf("Listing content of %s/%s\n", SV_DemoDirPath(), sv_demoRegexp.string);
	dir = Sys_listdir(SV_DemoDirPath(), sv_demoRegexp.string, SORT_BY_DATE);
	list = dir.files;
	if (!list->name[0] && !dir.incomplete)
	{
		Con_Printf("no demos\n");
	}

	for (i = 1, n = 0; list->name[0]; list++, i++)
	{
		for (j = 1; j < Cmd_Argc(); j++)
		{
			if (use_regex)
			{
#ifdef PCRE2_CODE_UNIT_WIDTH
				if (!(preg = pcre2_compile((PCRE2_SPTR)Q_normalizetext(Cmd_Argv(j)), PCRE2_ZERO_TERMINATED, PCRE2_CASELESS, &error, &error_offset, NULL)))
				{
					PCRE2_UCHAR error_str[256];
					pcre2_get_error_message(error, error_str, sizeof(error_str));
					Con_Printf("SV_DemoList: pcre2_compile(%s) error: %s at offset %zu\n",
					           Cmd_Argv(j), error_str, (size_t)error_offset);
					pcre2_code_free(preg);
					break;
				}
				match_data = pcre2_match_data_create_from_pattern(preg, NULL);
				error = pcre2_match(preg, (PCRE2_SPTR)list->name, strlen(list->name), 0, 0, match_data, NULL);
				pcre2_match_data_free(match_data);
				pcre2_code_free(preg);
				if (error < 0)
				{
					if (error != PCRE2_ERROR_NOMATCH) {
						Con_Printf("SV_DemoList: pcre2_match(%s, %s) error code: %d\n",
							Cmd_Argv(j), list->name, error);
					}
					break;
				}
#else
				if (!(preg = pcre_compile(Q_normalizetext(Cmd_Argv(j)),	PCRE_CASELESS, &errbuf, &r, NULL)))
				{
					Con_Printf("Sys_listdir: pcre_compile(%s) error: %s at offset %d\n",
					           Cmd_Argv(j), errbuf, r);
					pcre_free(preg);
					break;
				}
				switch (r = pcre_exec(preg, NULL, list->name,
				                      strlen(list->name), 0, 0, NULL, 0))
				{
				case 0:
					pcre_free(preg);
					continue;
				case PCRE_ERROR_NOMATCH:
					break;
				default:
					Con_Printf("Sys_listdir: pcre_exec(%s, %s) error code: %d\n",
					           Cmd_Argv(j), list->name, r);
				}
				pcre_free(preg);
				break;
#endif
			}
			else
			{
				if (strstr(list->name, Cmd_Argv(j)) == NULL)
					break;
			}
		}

		if (Cmd_Argc() == j)
		{
			files[n++] = i;
		}
	}

	list = dir.files;
	for (j = (GameStarted() && n > 100) ? n - 100 : 0; files[j]; j++)
	{
		i = files[j];

		Con_Printf("%4d: %s (%" PRId64 "k)\n", i, list[i - 1].name, list[i - 1].size / 1024);
	}

	for (d = demo.dest; d; d = d->nextdest)
	{
		if (d->record_path)
			Con_Printf("*rec: %s (%" PRId64 "k)\n", d->name, d->totalsize / 1024);
	}

	if (dir.incomplete) {
		Con_Printf("\nDemo list is incomplete\n");
	}

	size = SV_DemoDirectorySize(NULL);
	if (size < 0) {
		Con_Printf("\nDemo directory size unknown\n");
		return;
	}
	Con_Printf("\ndirectory size: %.1fMB\n", (double)size / (1024 * 1024));
	limit = SV_SizeLimit(&sv_demoMaxDirSize);
	if (limit) {
		int64_t free_space = limit > size ? limit - size : 0;
		Con_Printf("space available: %.1fMB\n", (double)free_space / (1024 * 1024));
	}
}

void SV_DemoList_f (void)
{
	SV_DemoList (false);
}

void SV_DemoListRegex_f (void)
{
	SV_DemoList (true);
}

char *SV_MVDNum (int num)
{
	file_t	*list;
	dir_t	dir;

	if (!num)
		return NULL;

	// last recorded demo's names for command "cmd dl . .." (maximum 15 dots)
	if (num & 0xFF000000)
	{
		char *name = demo.lastdemosname[(demo.lastdemospos - (num >> 24) + 1) & 0xF];
		char *name2;
		int c;

		if (!(name2 = quote(name)))
			return NULL;
		if ((c = strlen(name2)) > 5)
			name2[c - 5] = '\0'; // crop quoted extension '\.mvd'

		dir = Sys_listdir(SV_DemoDirPath(),
						  va("^%s%s", name2, sv_demoRegexp.string), SORT_NO);
		list = dir.files;
		if (dir.numfiles > 1)
		{
			Con_Printf("SV_MVDNum: where are %d demos with name: %s%s\n",
						dir.numfiles, name2, sv_demoRegexp.string);
		}
		if (!dir.numfiles)
		{
			Con_Printf("SV_MVDNum: where are no demos with name: %s%s\n",
						name2, sv_demoRegexp.string);
			return NULL;
		}
		Q_free(name2);
		//Con_Printf("%s", dir.files[0].name);
		return dir.files[0].name;
	}

	dir = Sys_listdir(SV_DemoDirPath(), sv_demoRegexp.string, SORT_BY_DATE);
	list = dir.files;

	if (num & 0x00800000)
	{
		num |= 0xFF000000;
		num += dir.numfiles;
	}
	else
	{
		--num;
	}

	if (num > dir.numfiles)
		return NULL;

	while (list->name[0] && num)
	{
		list++;
		num--;
	}

	return list->name[0] ? list->name : NULL;
}

#define OVECCOUNT 3
#ifdef PCRE2_CODE_UNIT_WIDTH
char *SV_MVDName2Txt (const char *name)
{
	char	s[MAX_OSPATH];
	size_t	len;

	PCRE2_SIZE	error_offset;
	pcre2_code	*preg;
	int error;
	pcre2_match_data *match_data = NULL;

	if (!name)
		return NULL;

	if (!*name)
		return NULL;

	strlcpy(s, name, MAX_OSPATH);
	len = strlen(s);

	if (!(preg = pcre2_compile((PCRE2_SPTR)sv_demoRegexp.string, PCRE2_ZERO_TERMINATED, PCRE2_CASELESS, &error, &error_offset, NULL)))
	{
		PCRE2_UCHAR error_str[256];
		pcre2_get_error_message(error, error_str, sizeof(error_str));
		Con_Printf("SV_MVDName2Txt: pcre2_compile(%s) error: %s at offset %zu\n",
					sv_demoRegexp.string, error_str, (size_t)error_offset);
		pcre2_code_free(preg);
		return NULL;
	}
	match_data = pcre2_match_data_create_from_pattern(preg, NULL);
	error = pcre2_match(preg, (PCRE2_SPTR)s, len, 0, 0, match_data, NULL);

	if (error < 0)
	{
		pcre2_match_data_free(match_data);
		pcre2_code_free(preg);

		switch (error)
		{
		case PCRE2_ERROR_NOMATCH:
			return NULL;
		default:
			Con_Printf("SV_MVDName2Txt: pcre2_match(%s, %s) error code: %d\n",
						sv_demoRegexp.string, s, error);
			return NULL;
		}
	}
	else
	{
		PCRE2_SIZE *ovector = pcre2_get_ovector_pointer(match_data);

		if (ovector[0] + 5 > MAX_OSPATH)
			len = MAX_OSPATH - 5;
		else
			len = ovector[0];
	}
	s[len++] = '.';
	s[len++] = 't';
	s[len++] = 'x';
	s[len++] = 't';
	s[len]   = '\0';

	pcre2_match_data_free(match_data);
	pcre2_code_free(preg);

	//Con_Printf("%d) %s, %s\n", r, name, s);
	return va("%s", s);
}
#else
char *SV_MVDName2Txt (const char *name)
{
	char	s[MAX_OSPATH];
	int		len;

	int		r, ovector[OVECCOUNT];
	pcre	*preg;
	const char	*errbuf;

	if (!name)
		return NULL;

	if (!*name)
		return NULL;

	strlcpy(s, name, MAX_OSPATH);
	len = strlen(s);

	if (!(preg = pcre_compile(sv_demoRegexp.string, PCRE_CASELESS, &errbuf, &r, NULL)))
	{
		Con_Printf("SV_MVDName2Txt: pcre_compile(%s) error: %s at offset %d\n",
					sv_demoRegexp.string, errbuf, r);
		pcre_free(preg);
		return NULL;
	}
	r = pcre_exec(preg, NULL, s, len, 0, 0, ovector, OVECCOUNT);
	pcre_free(preg);
	if (r < 0)
	{
		switch (r)
		{
		case PCRE_ERROR_NOMATCH:
			return NULL;
		default:
			Con_Printf("SV_MVDName2Txt: pcre_exec(%s, %s) error code: %d\n",
						sv_demoRegexp.string, s, r);
			return NULL;
		}
	}
	else
	{
		if (ovector[0] + 5 > MAX_OSPATH)
			len = MAX_OSPATH - 5;
		else
			len = ovector[0];
	}
	s[len++] = '.';
	s[len++] = 't';
	s[len++] = 'x';
	s[len++] = 't';
	s[len]   = '\0';

	//Con_Printf("%d) %s, %s\n", r, name, s);
	return va("%s", s);
}
#endif

static char *SV_MVDTxTNum (int num)
{
	return SV_MVDName2Txt (SV_MVDNum(num));
}


static void SV_RunOnDemoRemove(const char *name)
{
	if (*sv_ondemoremove.string)
	{
		extern redirect_t sv_redirected;
		redirect_t old = sv_redirected;

		sv_redirected = RD_NONE; // this script is called always from the console
		Cmd_TokenizeString(va("script %s \"%s\" \"%s\"", sv_ondemoremove.string, sv_demoDir.string, name));
		SV_Script_f();

		sv_redirected = old;
	}
}

typedef enum { REMOVE_BY_NAME, REMOVE_BY_NUMBER, REMOVE_WILDCARD } demo_remove_t;

// Only an explicit name can cancel a staged recording. A published demo
// of that name takes precedence. Wildcards never run the removal hook.
static qbool SV_RemoveDemo(const char *name, demo_remove_t mode)
{
	char path[MAX_OSPATH * 7];
	qbool removed, published;

	if (!SV_FormatDemoPath(path, sizeof(path), sv_demoDir.string, name)) {
		Con_Printf("Invalid or too long demo path\n");
		return false;
	}
	if (mode == REMOVE_BY_NAME && SV_DemoIsHiddenName(name)) {
		Con_Printf("%s is not a finished demo\n", name);
		return false;
	}

	published = Sys_remove(path) == 0;
	removed = published;
	if (published) {
		char *txt = SV_MVDName2Txt(path);
		if (txt)
			Sys_remove(txt);
	}
	else if (mode == REMOVE_BY_NAME && errno == ENOENT) {
		removed = SV_CancelRecording(path);
	}
	if (mode != REMOVE_WILDCARD) {
		Con_Printf(removed ? "demo %s successfully removed\n" : "unable to remove demo %s\n", name);
		if (published)
			SV_RunOnDemoRemove(name);
		FS_FlushFSHash();
	}
	return removed;
}

void SV_MVDRemove_f (void)
{
	char name[MAX_OSPATH * 2], *ptr;
	int i;

	if (Cmd_Argc() != 2)
	{
		Con_Printf("rmdemo <demoname> - removes the demo\nrmdemo *<token>   - removes demo with <token> in the name\nrmdemo *          - removes all demos\n");
		return;
	}

	ptr = Cmd_Argv(1);
	if (*ptr == '*')
	{
		dir_t dir;
		file_t *list;
		int failed = 0;

		// Keep the token independent of the command parser.
		strlcpy(name, ptr + 1, sizeof(name));

		dir = Sys_listdir(SV_DemoDirPath(), sv_demoRegexp.string, SORT_BY_DATE);
		if (dir.names_incomplete) {
			Con_Printf("Demo list is incomplete\n");
		}
		list = dir.files;
		for (i = 0; list->name[0]; list++)
		{
			if (!strstr(list->name, name))
				continue;
			if (SV_RemoveDemo(list->name, REMOVE_WILDCARD))
			{
				Con_Printf("removing %s...\n", list->name);
				i++;
			}
			else
				failed++;
		}

		if (i)
		{
			Con_Printf("%d demos removed\n", i);
		}
		if (failed)
		{
			Con_Printf("Failed to remove %d demo%s\n", failed, failed == 1 ? "" : "s");
		}
		else if (!i && !dir.names_incomplete)
		{
			Con_Printf("no match found\n");
		}

		// force cache rebuild.
		FS_FlushFSHash();

		return;
	}

	strlcpy(name, Cmd_Argv(1), sizeof(name));
	COM_DefaultExtension(name, ".mvd", sizeof(name));
	SV_RemoveDemo(name, REMOVE_BY_NAME);
}

void SV_MVDRemoveNum_f (void)
{
	int		num;
	char	*val, *name;

	if (Cmd_Argc() != 2)
	{
		Con_Printf("rmdemonum <#>\n");
		return;
	}

	val = Cmd_Argv(1);
	if ((num = Q_atoi(val)) == 0 && val[0] != '0')
	{
		Con_Printf("rmdemonum <#>\n");
		return;
	}

	name = SV_MVDNum(num);

	if (name != NULL)
		SV_RemoveDemo(name, REMOVE_BY_NUMBER);
	else
		Con_Printf("invalid demo num\n");
}

// Format the path of a file in the game directory that a demo command reads.
// The content reaches the demo, and through sv_demoinfo an rcon user, so the
// name has to stay in the game directory and cannot be a config file. Look
// for ".cfg" anywhere in it, as sv_web_postfile does: server.cfg.bak is a
// config file too, and the extension of server.cfg/. is empty.
static qbool SV_MVDSourcePath(char *path, size_t size, const char *name)
{
	if (FS_UnsafeFilename(name) || FS_HasAmbiguousWindowsPath(name) || strstri(name, ".cfg")) {
		return false;
	}

	return FS_FormatOSPath(path, size, "%s/%s", fs_gamedir, name);
}

/* Resolve <demonum> of the demoinfo commands. The demo being recorded keeps
 * its .txt next to it until the recording completes. */
static qbool SV_DemoInfoTxtPath(const char *demonum, qbool active, char *path, size_t size)
{
	char *name;

	if (active) {
		if (!sv.mvdrecording || !SV_MVDDemoName()) {
			Con_Printf("Not recording demo!\n");
			return false;
		}
		if (!SV_FormatRecordingTxtPath(path, size)) {
			Con_Printf("Invalid or too long demo path\n");
			return false;
		}
		return true;
	}

	if (!(name = SV_MVDTxTNum(Q_atoi(demonum)))) {
		Con_Printf("invalid demo num\n");
		return false;
	}
	if (!SV_FormatDemoPath(path, size, sv_demoDir.string, name)) {
		Con_Printf("Invalid or too long demo path\n");
		return false;
	}
	return true;
}

void SV_MVDInfoAdd_f (void)
{
	char *args, path[MAX_OSPATH * 7], source[MAX_OSPATH];
	FILE *f;

	if (Cmd_Argc() < 3)
	{
		Con_Printf("usage:demoInfoAdd <demonum> <info string>\n<demonum> = * for currently recorded demo\n");
		return;
	}

	if (!strcmp(Cmd_Argv(1), "**") && !SV_MVDSourcePath(source, sizeof(source), Cmd_Argv(2))) {
		Con_Printf("Unsafe filename detected - cancelled\n");
		return;
	}

	if (!SV_DemoInfoTxtPath(Cmd_Argv(1), !strcmp(Cmd_Argv(1), "*") || !strcmp(Cmd_Argv(1), "**"),
		path, sizeof(path))) {
		return;
	}

	if ((f = fopen(path, !strcmp(Cmd_Argv(1), "**") ? "a+b" : "a+t")) == NULL)
	{
		Con_Printf("failed to open the file\n");
		return;
	}

	if (!strcmp(Cmd_Argv(1), "**"))
	{
		// put content of one file to another
		FILE *src;

		if ((src = fopen(source, "rb")) == NULL) // open src
		{
			Con_Printf("failed to open input file\n");
		}
		else
		{
			byte buf[1024 * 200] = { 0 }; // 200 kb
			size_t sz = fread((void*)buf, 1, sizeof(buf), src); // read from src

			if (sz <= 0) {
				Con_Printf("failed to read or empty input file\n");
			}
			else {
				// write to f
				if (sz != fwrite((void*)buf, 1, sz, f)) {
					Con_Printf("failed write to file\n");
				}
			}

			fclose(src); // close src
		}
	}
	else
	{
		// skip demonum
		args = Cmd_Args();

		while (*args > 32) args++;
		while (*args && *args <= 32) args++;

		fwrite(args, strlen(args), 1, f);
		fwrite("\n", 1, 1, f);
	}

	fflush(f);
	fclose(f);

	// force cache rebuild.
	FS_FlushFSHash();
}

// Put content of one file into .mvd
void SV_MVDEmbedInfo_f(void)
{
	// put content of one file to another
	FILE* src;
	byte* buf;
	size_t sz;
	char path[MAX_OSPATH];

	if (Cmd_Argc() == 1) {
		Con_Printf("Embeds contents of a file into mvd/qtv stream\n");
		Con_Printf("Usage: %s <filename>\n", Cmd_Argv(0));
		return;
	}

	if (!SV_MVDSourcePath(path, sizeof(path), Cmd_Argv(1))) {
		Con_Printf("Unsafe filename detected - cancelled\n");
		return;
	}

	if ((src = fopen(path, "rb")) == NULL) {
		Con_Printf("failed to open input file\n");
		return;
	}

	buf = Q_malloc(MAX_DEMOINFO_SIZE);
	sz = fread((void*)buf, 1, MAX_DEMOINFO_SIZE, src);
	fclose(src);
	if (sz <= 0) {
		Con_Printf("failed to read or empty input file\n");
		Q_free(buf);
		return;
	}

	Con_Printf("Embedding (%s):\n", path);

	// embed in .mvd/qtv (sanity check limits)
	if (sz < 2 * 1024 * 1024) {
		mvdhidden_block_header_t header;
		byte* data = buf;
		short block_number = 1;
		sizebuf_t *frame = &demo.frames[demo.parsecount & UPDATE_MASK]._buf_;

		while (sz > 0) {
			int prefix_length = sizeof_mvdhidden_block_header_t_range0 + sizeof(block_number);
			int length = (int)min(sz + prefix_length, MAX_MVD_SIZE);

			// The frame holds four full messages. Leave room for this block
			// and the messages still to come, including EndOfDemo.
			if (sv.mvdrecording && frame->cursize >= frame->maxsize / 2) {
				// A large stats file can also fill a cached destination between ticks.
				DestFlush(true);
				SV_MVD_FlushCurrentFrame();
			}

			if (MVDWrite_HiddenBlockBegin(length)) {
				length -= prefix_length;

				sz -= length;
				if (sz == 0) {
					block_number = 0;
				}

				header.length = LittleLong(length + sizeof(short));
				header.type_id = LittleShort(mvdhidden_demoinfo);
				MVD_SZ_Write(&header.length, sizeof(header.length));
				MVD_SZ_Write(&header.type_id, sizeof(header.type_id));
				MVD_SZ_Write(&block_number, sizeof(block_number));
				MVD_SZ_Write(data, length);

				data += length;
				++block_number;
			}
			else {
				Con_Printf("failed write to mvd/qtv\n");
				Q_free(buf);
				break;
			}
		}
	}

	Q_free(buf);
}

void SV_MVDInfoRemove_f (void)
{
	char path[MAX_OSPATH * 7];

	if (Cmd_Argc() < 2)
	{
		Con_Printf("usage:demoInfoRemove <demonum>\n<demonum> = * for currently recorded demo\n");
		return;
	}

	if (!SV_DemoInfoTxtPath(Cmd_Argv(1), !strcmp(Cmd_Argv(1), "*"), path, sizeof(path)))
		return;

	if (Sys_remove(path))
		Con_Printf("failed to remove the file %s\n", path);
	else
		Con_Printf("file %s removed\n", path);

	// force cache rebuild.
	FS_FlushFSHash();
}

void SV_MVDInfo_f (void)
{
	unsigned char buf[512];
	FILE *f = NULL;
	char path[MAX_OSPATH * 7];

	if (Cmd_Argc() < 2)
	{
		Con_Printf("usage: demoinfo <demonum>\n<demonum> = * for currently recorded demo\n");
		return;
	}

	if (!SV_DemoInfoTxtPath(Cmd_Argv(1), !strcmp(Cmd_Argv(1), "*"), path, sizeof(path)))
		return;

	if ((f = fopen(path, "rt")) == NULL)
	{
		Con_Printf("(empty)\n");
		return;
	}

	while (!feof(f))
	{
		buf[fread (buf, 1, sizeof(buf) - 1, f)] = 0;
		Con_Printf("%s", Q_yelltext(buf));
	}

	fclose(f);
}

#define MAXDEMOS			10
#define MAXDEMOS_RD_PACKET	100
void SV_LastScores_f (void)
{
	int		demos = MAXDEMOS, i;
	char	buf[512];
	FILE	*f = NULL;
	char	path[MAX_OSPATH];
	dir_t	dir;
	extern redirect_t sv_redirected;

	if (Cmd_Argc() > 2)
	{
		Con_Printf("usage: lastscores [<numlastdemos>]\n<numlastdemos> = '0' for all demos\n<numlastdemos> = '' for last %i demos\n", MAXDEMOS);
		return;
	}

	if (Cmd_Argc() == 2)
		if ((demos = Q_atoi(Cmd_Argv(1))) <= 0)
			demos = MAXDEMOS;

	dir = Sys_listdir(SV_DemoDirPath(),
	                  sv_demoRegexp.string, SORT_BY_DATE);
	if (!dir.numfiles)
	{
		Con_Printf("No demos.\n");
		return;
	}

	if (demos > dir.numfiles)
		demos = dir.numfiles;

	if (demos > MAXDEMOS && GameStarted())
		Con_Printf("<numlastdemos> was decreased to %i: match is in progress.\n",
					demos = MAXDEMOS);

	if (demos > MAXDEMOS_RD_PACKET && sv_redirected == RD_PACKET)
		Con_Printf("<numlastdemos> was decreased to %i: command from connectionless packet.\n",
					demos = MAXDEMOS_RD_PACKET);

	Con_Printf("List of %d last demos:\n", demos);

	for (i = dir.numfiles - demos; i < dir.numfiles; )
	{
		if (!SV_FormatDemoPath(path, sizeof(path), sv_demoDir.string, SV_MVDName2Txt(dir.files[i].name))) {
			++i;
			continue;
		}

		Con_Printf("%i. ", ++i);
		if ((f = fopen(path, "rt")) == NULL)
			Con_Printf("(empty)\n");
		else
		{
			if (!feof(f))
			{
				char *nl;

				buf[fread (buf, 1, sizeof(buf) - 1, f)] = 0;
				if ((nl = strchr(buf, '\n')))
					nl[0] = 0;
				Con_Printf("%s\n", Q_yelltext((unsigned char*)buf));
			}
			else
				Con_Printf("(empty)\n");
			fclose(f);
		}
	}
}

#define STATS_LIMIT_DEFAULT 10
#define STATS_LIMIT_MAX     50
void SV_LastStats_f (void)
{
	int limit = STATS_LIMIT_DEFAULT;
	int i;
	char buf[512];
	FILE *f = NULL;
	char path[MAX_OSPATH];
	dir_t dir;
	extern redirect_t sv_redirected;

	if (sv_redirected != RD_PACKET)
	{
		return;
	}

	if (Cmd_Argc() > 2)
	{
		Con_Printf("usage: laststats [<limit>]\n<limit> = '0' for last %i stats\n<limit> = 'n' for last n stats (max %i)\n<limit> = '' (empty) for last %i stats\n", STATS_LIMIT_MAX, STATS_LIMIT_MAX, STATS_LIMIT_DEFAULT);
		return;
	}
	else if (Cmd_Argc() == 2)
	{
		limit = Q_atoi(Cmd_Argv(1));

		if (limit <= 0 || limit > STATS_LIMIT_MAX)
		{
			limit = STATS_LIMIT_MAX;
		}
	}

	dir = Sys_listdir(SV_DemoDirPath(), sv_demoRegexp.string,
			SORT_BY_DATE);

	if (!dir.numfiles)
	{
		Con_Printf("laststats 0:\n");
		Con_Printf("[]\n");
		return;
	}

	if (limit > dir.numfiles)
	{
		limit = dir.numfiles;
	}

	Con_Printf("laststats %i\n", limit);
	Con_Printf("[\n");

	for (i = dir.numfiles - limit; i < dir.numfiles; i++)
	{
		if (!SV_FormatDemoPath(path, sizeof(path), sv_demoDir.string, SV_MVDName2Txt(dir.files[i].name)))
			continue;

		if ((f = fopen(path, "rt")) != NULL)
		{
			if (FS_FileLength(f) == 0) {
				fclose(f);
				continue;
			}

			if (i != dir.numfiles - limit)
			{
				Con_Printf(",\n");
			}

			while (fread(buf, 1, sizeof(buf)-1, f))
			{
				Con_Printf("%s", (unsigned char*)buf);
				memset(buf, 0, sizeof(buf));
			}
			fclose(f);
		}
	}

	Con_Printf("\n]\n");
}

// easyrecord helpers

int Dem_CountPlayers (void)
{
	int	i, count;

	count = 0;
	for (i = 0; i < MAX_CLIENTS ; i++)
	{
		if (svs.clients[i].name[0] && !svs.clients[i].spectator)
			count++;
	}

	return count;
}

char *Dem_Team (int num)
{
	int i;
	static char *lastteam[2];
	qbool first = true;
	client_t *client;
	static int index1 = 0;

	index1 = 1 - index1;

	for (i = 0, client = svs.clients; num && i < MAX_CLIENTS; i++, client++)
	{
		if (!client->name[0] || client->spectator)
			continue;

		if (first || strcmp(lastteam[index1], client->team))
		{
			first = false;
			num--;
			lastteam[index1] = client->team;
		}
	}

	if (num)
		return "";

	return lastteam[index1];
}

char *Dem_PlayerName (int num)
{
	int i;
	client_t *client;

	for (i = 0, client = svs.clients; i < MAX_CLIENTS; i++, client++)
	{
		if (!client->name[0] || client->spectator)
			continue;

		if (!--num)
			return client->name;
	}

	return "";
}

char *Dem_PlayerNameTeam (char *t)
{
	int	i;
	client_t *client;
	static char	n[1024];
	int	sep;

	n[0] = 0;

	sep = 0;

	for (i = 0, client = svs.clients; i < MAX_CLIENTS; i++, client++)
	{
		if (!client->name[0] || client->spectator)
			continue;

		if (strcmp(t, client->team)==0)
		{
			if (sep >= 1)
				strlcat (n, "_", sizeof(n));
			//				snprintf (n, sizeof(n), "%s_", n);
			strlcat (n, client->name, sizeof(n));
			//			snprintf (n, sizeof(n),"%s%s", n, client->name);
			sep++;
		}
	}

	return n;
}

int Dem_CountTeamPlayers (char *t)
{
	int	i, count;

	count = 0;
	for (i = 0; i < MAX_CLIENTS ; i++)
	{
		if (svs.clients[i].name[0] && !svs.clients[i].spectator)
			if (strcmp(&svs.clients[i].team[0], t)==0)
				count++;
	}

	return count;
}

char *quote (char *str)
{
	char *out, *s;
	if (!str)
		return NULL;
	if (!*str)
		return NULL;

	s = out = (char *) Q_malloc (strlen(str) * 2 + 1);
	while (*str)
	{
		if (!isdigit(*str) && !isalpha(*str))
			*s++ = '\\';
		*s++ = *str++;
	}
	*s = '\0';
	return out;
}

#endif // !CLIENTONLY
