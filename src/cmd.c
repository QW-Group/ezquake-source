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

    $Id: cmd.c,v 1.92 2007-10-28 02:45:19 qqshka Exp $
*/

#ifndef _WIN32
#include <strings.h>
#endif

#include "quakedef.h"
#include "gl_model.h"
#include "teamplay.h"
#include "rulesets.h"
#include "tp_triggers.h"
#include "parser.h"
#include "utils.h"
#include "keys.h"
#include "hash.h"
#include "menuqc.h"
#include <pcre2.h>

typedef struct {
	char name[MAX_MACRO_NAME];
	char *(*func) (void);
	int teamplay;
} macro_command_t;

#define MACRO_DEF(x) { #x, NULL, 0 }

static macro_command_t macro_commands[num_macros] = {
#include "macro_ids.h"
};

#undef MACRO_DEF

qbool CL_CheckServerCommand (void);

#ifdef FTE_PEXT_CSQC
// Returns true if the module's CSQC_ConsoleCommand handled the line.
qbool CSQC_Client_ConsoleCommand(const char *line);
#endif

#ifdef SERVERONLY
// Returns true if the ConsoleCmd function of QuakeC progs handled the line.
qbool PR_ConsoleCmd(const char *line);
#endif

static void Cmd_ExecuteStringEx (cbuf_t *context, char *text);
static int gtf = 0; // global trigger flag

cvar_t cl_warncmd = {"cl_warncmd", "1"};

cvar_t cl_warnexec = {"cl_warnexec", "1"};
cvar_t cl_curlybraces = {"cl_curlybraces", "0"};

#define REMOTE_CAPABILITIES "+attack,-attack,alias,bf,changing,cmd,color,download,exec,fullserverinfo," \
				"impulse,infoset,ktx_infoset,ktx_sinfoset,nextul,on_admin,on_connect," \
				"on_connect_ctf,on_connect_ffa,on_enter,on_enter_ctf,on_enter_ffa,on_matchend," \
				"on_matchstart,on_observe,on_observe_ctf,on_observe_ffa,on_spec_enter," \
				"on_spec_enter_ctf,on_spec_enter_ffa,on_spec_matchend,on_spec_matchstart," \
				"on_unadmin,packet,play,rate,reconnect,say,sinfoset,skin,skins,team,tempalias," \
				"track,v_cshift,wait"

#ifndef SERVERONLY
static void OnChange_remote_capabilities(cvar_t *var, char *string, qbool *cancel);
cvar_t cl_remote_capabilities = {"cl_remote_capabilities", REMOTE_CAPABILITIES, CVAR_NOTFROMSERVER,
				   OnChange_remote_capabilities};
static hashtable_t *rc_hash;
static hashtable_t *rc_warned;
#endif

cvar_t cl_allow_downloads = {"cl_allow_downloads", "bsp,lmp,loc,mdl,mvd,pcx,spr,wad,wav", CVAR_NOTFROMSERVER};
cvar_t cl_allow_uploads = {"cl_allow_uploads", "0", CVAR_NOTFROMSERVER};

cbuf_t cbuf_main;
cbuf_t cbuf_svc;
cbuf_t cbuf_safe, cbuf_formatted_comms;
cbuf_t cbuf_server;
cbuf_t cbuf_demo_extension;

cbuf_t *cbuf_current = NULL;

#ifndef SERVERONLY
static void OnChange_remote_capabilities(cvar_t *var, char *string, qbool *cancel)
{
	char *cmd, *tmp;

	if (cls.state != ca_disconnected) {
		Com_Printf("You cannot change remote capabilities unless you are disconnected\n");
		*cancel = true;
		return;
	}

	if (!rc_hash) {
		rc_hash = Hash_InitTable(512);
	}
	else {
		Hash_Flush(rc_hash);
	}

	tmp = Q_strdup(string);
	for (cmd = strtok(tmp, ","); cmd; cmd = strtok(NULL, ",")) {
		Com_DPrintf("Adding %s to capabilities\n", cmd);

		if (!Hash_Get(rc_hash, cmd)) {
			// Like rc_warned, the table itself marks each name as present.
			Hash_Add(rc_hash, cmd, rc_hash, NULL);
		}
	}
	Q_free(tmp);

	Cmd_ResetRemoteWarnings();
}

/*
Allowlist check for commands/cvars executed from a remote source (server
svc_stufftext -> cbuf_svc) or from the CSQC module (setkeybind/localcmd).
*/
qbool Cmd_RemoteAllowed(const char *name)
{
	// NetQuake game code on the client's own server is the user's own and may run anything.
	if (CL_LocalNQGame()) {
		return true;
	}

	if (Hash_Get(rc_hash, name)) {
		return true;
	}

	return false;
}

/*
 * Returns true, after a warning, if a server must not run name. Each name is
 * warned about once per connection, later refusals go to the developer print.
 */
static qbool Cmd_RefuseRemote(const char *name)
{
	if (Cmd_RemoteAllowed(name)) {
		return false;
	}
	if (!rc_warned) {
		rc_warned = Hash_InitTable(64);
	}
	if (Hash_Get(rc_warned, name)) {
		Com_DPrintf("Blocked %s: not in cl_remote_capabilities\n", name);
		return true;
	}
	// The table itself marks a name, as Hash_Flush frees no data.
	Hash_Add(rc_warned, name, rc_warned, NULL);
	Com_Printf("Blocked %s: not in cl_remote_capabilities\n", name);
	return true;
}

// Refused names are reported again after this.
void Cmd_ResetRemoteWarnings(void)
{
	if (rc_warned) {
		Hash_Flush(rc_warned);
	}
}
#endif

static qbool Cmd_IsListedDownloadExtension(const char *ext, qbool ignore_case)
{
	qbool is_allowed = false;
	char *str, *tmp;

	str = Q_strdup(cl_allow_downloads.string);
	tmp = strtok(str, ",");
	while (tmp != NULL) {
		if ((ignore_case ? strcasecmp(ext, tmp) : strcmp(ext, tmp)) == 0) {
			is_allowed = true;
			break;
		}

		tmp = strtok(NULL, ",");
	}
	Q_free(str);

	return is_allowed;
}

qbool CL_IsDownloadableFileExtension(const char *filename)
{
	return Cmd_IsListedDownloadExtension(COM_FileExtension(filename), false);
}

/*
 * Returns true, after a warning, if exec must not read name because servers
 * may download files of its type, or because it is a .tmp file, which a
 * download is written to until it is complete and which an interrupted one
 * leaves behind. Windows and macOS match names without case,
 * and Windows also opens x.loc for "x.loc.", "x.loc ", "x.loc::$DATA" and
 * "x.loc/zz/..", as it drops trailing dots and spaces, reads a stream suffix
 * and resolves "." and ".." by the text of the path. Every component of name
 * is therefore checked, without case and without those suffixes.
 */
static qbool Cmd_RefuseDownloadableExec(const char *name)
{
	char part[MAX_OSPATH], *ext;
	const char *s;
	size_t partlen, len;

	for (s = name; *s; s += partlen + (s[partlen] != 0)) {
		partlen = strcspn(s, "/\\");
		strlcpy(part, s, min(partlen + 1, sizeof(part)));
		part[strcspn(part, ":")] = 0;
		len = strlen(part);
		while (len > 0 && (part[len - 1] == '.' || part[len - 1] == ' ')) {
			part[--len] = 0;
		}

		ext = COM_FileExtension(part);
		if (!strcasecmp(ext, "tmp")) {
			Com_Printf("Warning: \"%s\" is not allowed to be executed, as downloads are written to .tmp files\n", name);
			return true;
		}
		if (Cmd_IsListedDownloadExtension(ext, true)) {
			Com_Printf("Warning: \"%s\" is not allowed to be executed. Remove \"%s\" from cl_allow_downloads to allow execution\n", name, ext);
			return true;
		}
	}

	return false;
}

#ifndef SERVERONLY
static qbool Cmd_IsCommandAllowedInDemoExtension(const char *cmd)
{
	return !strcasecmp(cmd, "demo_voice_load");
}
#endif

//=============================================================================

//Causes execution of the remainder of the command buffer to be delayed until next frame.
//This allows commands like: bind g "impulse 5 ; +attack ; wait ; -attack ; impulse 2"
void Cmd_Wait_f (void)
{
	if (cbuf_current)
		cbuf_current->wait = true;

	return;
}

#ifndef SERVERONLY
// copies the first argument to clipboard
void Cmd_Clipboard_f(void) {
	CopyToClipboard(Cmd_Args());
}
#endif

/*
=============================================================================
						COMMAND BUFFER
=============================================================================
*/

void Cbuf_AddText (const char *text)
{
	Cbuf_AddTextEx (&cbuf_main, text);
}

void Cbuf_InsertText (const char *text)
{
	Cbuf_InsertTextEx (&cbuf_main, text);
}

// Empties the main buffer and returns a Q_malloc'ed copy of the text it held, NULL when it was empty.
char *Cbuf_TakeText(void)
{
	size_t len = cbuf_main.text_end - cbuf_main.text_start;
	char *text;

	if (!len) {
		return NULL;
	}
	text = (char *)Q_malloc(len + 1);
	memcpy(text, cbuf_main.text_buf + cbuf_main.text_start, len);
	text[len] = 0;
	cbuf_main.text_start = cbuf_main.text_end = (cbuf_main.maxsize >> 1);
	return text;
}

void Cbuf_Execute (void)
{
	Cbuf_ExecuteEx (&cbuf_main);
	Cbuf_ExecuteEx (&cbuf_safe);
	Cbuf_ExecuteEx (&cbuf_formatted_comms);
	Cbuf_ExecuteEx (&cbuf_server);
	Cbuf_ExecuteEx (&cbuf_demo_extension);
}

void Cbuf_Flush(cbuf_t* cbuf)
{
	while (cbuf->text_end > cbuf->text_start)
		Cbuf_ExecuteEx(cbuf);
}

// Drops the text waiting in the buffer without running it.
void Cbuf_Clear(cbuf_t *cbuf)
{
	cbuf->text_start = cbuf->text_end = (cbuf->maxsize >> 1);
	cbuf->wait = false;
	cbuf->waitCount = 0;
	cbuf->runAwayLoop = 0;
}

//fuh : ideally we should have 'cbuf_t *Cbuf_Register(int maxsize, int flags, qbool (*blockcmd)(void))
//fuh : so that cbuf_svc and cbuf_safe can be registered outside cmd.c in cl_* .c
//fuh : flags can be used to deal with newline termination etc for cbuf_svc, and *blockcmd can be used for blocking cmd's for cbuf_svc
//fuh : this way cmd.c would be independant of '#ifdef CLIENTONLY's'.
//fuh : I'll take care of that one day.
static void Cbuf_Register (cbuf_t *cbuf, int maxsize)
{
	assert (!host_initialized);
	cbuf->maxsize = maxsize;
	cbuf->text_buf = (char *) Hunk_AllocName(maxsize, "cbuf");
	cbuf->text_start = cbuf->text_end = (cbuf->maxsize >> 1);
	cbuf->wait = false;
	cbuf->waitCount = 0;
}

void Cbuf_Init (void)
{
	Cbuf_Register (&cbuf_main, CBUF_MAIN_SIZE);
	Cbuf_Register (&cbuf_svc, 1 << 13); // 8kb
	Cbuf_Register (&cbuf_safe, 1 << 11); // 2kb
	Cbuf_Register (&cbuf_formatted_comms, 1 << 11); // 2kb
	Cbuf_Register (&cbuf_server, 1 << 18); // 256kb
	Cbuf_Register (&cbuf_demo_extension, 1 << 13); // 8kb
}

//Adds command text at the end of the buffer
void Cbuf_AddTextEx (cbuf_t *cbuf, const char *text)
{
	size_t new_start, new_bufsize;
	size_t len;

	len = strlen (text);

	if (cbuf->text_end + len <= cbuf->maxsize) {
		// A staged config can overlap its destination.
		memmove(cbuf->text_buf + cbuf->text_end, text, len);
		cbuf->text_end += len;
		return;
	}

	new_bufsize = cbuf->text_end-cbuf->text_start+len;
	if (new_bufsize > cbuf->maxsize) {
		Com_Printf ("Cbuf_AddText: overflow\n");
		return;
	}

	// Calculate optimal position of text in buffer
	new_start = ((cbuf->maxsize - new_bufsize) >> 1);

	memmove(cbuf->text_buf + new_start, cbuf->text_buf + cbuf->text_start, cbuf->text_end - cbuf->text_start);
	memcpy (cbuf->text_buf + new_start + cbuf->text_end-cbuf->text_start, text, len);
	cbuf->text_start = new_start;
	cbuf->text_end = cbuf->text_start + new_bufsize;
}

//Adds command text at the beginning of the buffer
void Cbuf_InsertTextEx (cbuf_t *cbuf, const char *text)
{
	size_t new_start, new_bufsize;
	size_t len;

	len = strlen (text);

	if (len <= cbuf->text_start) {
		memcpy (cbuf->text_buf + (cbuf->text_start - len), text, len);
		cbuf->text_start -= len;
		return;
	}

	new_bufsize = cbuf->text_end - cbuf->text_start + len;
	if (new_bufsize > cbuf->maxsize) {
		Com_Printf ("Cbuf_InsertText: overflow\n");
		return;
	}

	// Calculate optimal position of text in buffer
	new_start = ((cbuf->maxsize - new_bufsize) >> 1);

	memmove (cbuf->text_buf + (new_start + len), cbuf->text_buf + cbuf->text_start, cbuf->text_end - cbuf->text_start);
	memcpy (cbuf->text_buf + new_start, text, len);
	cbuf->text_start = new_start;
	cbuf->text_end = cbuf->text_start + new_bufsize;
}

#define MAX_RUNAWAYLOOP 1000

void Cbuf_ExecuteEx (cbuf_t *cbuf)
{
	size_t i, j;
	size_t cursize, nextsize;
	char *text, line[1024], *src, *dest;
	qbool comment;
	int quotes;

	if (cbuf == &cbuf_safe)
		gtf++;

	nextsize = cbuf->text_end - cbuf->text_start;

	while (cbuf->text_end > cbuf->text_start)
	{
		// find a \n or ; line break
		text = (char *) cbuf->text_buf + cbuf->text_start;

		cursize = cbuf->text_end - cbuf->text_start;
		comment = false;
		quotes = 0;

		for (i = 0; i < cursize; i++)
		{
			if (cl_curlybraces.integer)
			{
				if (text[i] == '\\')
				{
					if (i + 1 < cursize && text[i+1] == '\n')
					{ // escaped endline
						text[i] = text[i+1] = '\r'; // '\r' removed later during copying
						i++;
						continue;
					}
					else if (i + 2 < cursize && text[i+1] == '\r' && text[i+2] == '\n')
					{ // escaped dos endline
						text[i] = text[i+2] = '\r';
						i+=2;
						continue;
					}
				}
			}

			if (text[i] == '\n')
				break;

			if (text[i] == '"' && quotes <= 0)
			{
				if (!quotes)
					quotes = -1;
				else
					quotes = 0;
			}
			else if (quotes >= 0)
			{
				if (cl_curlybraces.integer)
				{
					if (text[i] == '{')
						quotes++;
					else if (text[i] == '}')
						quotes--;
				}
			}

			if (comment || quotes)
				continue;

			if (text[i] == '/' && i + 1 < cursize && text[i + 1] == '/')
				comment = true;
			else if (text[i] == ';' && !quotes)
				break;
		}

		if ((cursize - i) < nextsize) // have we reached the next command?
			nextsize = cursize - i;

		// don't execute lines without ending \n; this fixes problems with
		// partially stuffed aliases not being executed properly

		if (cbuf == &cbuf_svc && i == cursize)
			break;

		// Copy text to line, skipping carriage return chars
		src = text;
		dest = line;
		j = min (i, sizeof (line) - 1);
		for ( ; j; j--, src++)
		{
			if (*src != '\r')
				*dest++ = *src;
		}
		*dest = 0;

		// delete the text from the command buffer and move remaining commands down  This is necessary
		// because commands (exec, alias) can insert data at the beginning of the text buffer
		if (i == cursize)
		{
			cbuf->text_start = cbuf->text_end = (cbuf->maxsize >> 1);
		}
		else
		{
			i++;
			cbuf->text_start += i;
		}

		cursize = cbuf->text_end - cbuf->text_start;

#ifndef SERVERONLY
		// TODO: make it in a more right way
		// since, hud262_add can not correctly create hud elements during normal start
		// (some cvars are not created/initialized at the time when we want to use them in hud262)
		// we should save these commands to buffer and execute it when all
		// cvars will be created
		if (!host_initialized) {
			Hud_262CatchStringsOnLoad(line);
		}
#endif

		Cmd_ExecuteStringEx (cbuf, line);	// execute the command line

		if (cbuf->text_end - cbuf->text_start > cursize)
			cbuf->runAwayLoop++;

		if (cbuf->runAwayLoop > MAX_RUNAWAYLOOP)
		{
			Com_Printf("\x02" "A recursive alias has caused an infinite loop.");
			Com_Printf("\x02" " Clearing execution buffer to prevent lockup.\n");
			cbuf->text_start = cbuf->text_end = (cbuf->maxsize >> 1);
			cbuf->runAwayLoop = 0;
		}

#ifndef SERVERONLY
		if (cbuf->wait && cbuf->waitCount >= Rulesets_MaxSequentialWaitCommands())
		{
			Com_Printf("\x02" "Max number of wait commands detected.\n");
			cbuf->text_start = cbuf->text_end = (cbuf->maxsize >> 1);
			cbuf->wait = false;
			cbuf->waitCount = 0;
		}
#endif

		if (cbuf->wait)
		{
			// skip out while text still remains in buffer, leaving it for next frame
			cbuf->wait = false;
			++cbuf->waitCount;

#ifndef SERVERONLY
			cbuf->runAwayLoop += Q_rint (0.5 * cls.frametime * MAX_RUNAWAYLOOP);
#endif

			if (cbuf == &cbuf_safe)
				gtf--;
			return;
		}
	}

	if (cbuf == &cbuf_safe)
		gtf--;

	cbuf->runAwayLoop = 0;
	cbuf->waitCount = 0;

	return;
}

/*
==============================================================================
						SCRIPT COMMANDS
==============================================================================
*/

qbool Cmd_IsAllowedStuffCmdsCommand(const char *str)
{
	char*	banned_list[] = {"set ", "cfg_load ", NULL};
	char**	banned_cmd = banned_list;

	while(*banned_cmd)
	{
		if(strncasecmp(str, *banned_cmd, strlen(*banned_cmd)) == 0)
		{
			// +set is queued from argv directly. The client handles +cfg_load in Host_Init.
			if((strncasecmp(str, "set ", 4) != 0) && (strncasecmp(str, "cfg_load ", 9) != 0))
			{
				Com_Printf("+%s is not allowed in cmdline or obsolete.\n", *banned_cmd);
			}
			return false;
		}
		banned_cmd++;
	}
	return true;
}

/*
Adds command line parameters as script statements
Commands lead with a +, and continue until a - or another +
quake +prog jctest.qp +cmd amlev1
quake -nosound +cmd amlev1
*/
static void Cmd_QueueCommandLineRange(int first, int end)
{
	int k, len = 0;
	char *s, *text, *token;

	// build the combined string to parse from
	for (k = first; k < end; k++)
		len += strlen (COM_Argv(k)) + 1;

	if (!len)
		return;

	text = (char *) Q_malloc(len + 1);
	text[0] = '\0';
	for (k = first; k < end; k++) {
		strlcat (text, COM_Argv(k), len + 1);
		if (k != end - 1)
			strlcat (text, " ", len + 1);
	}

	// pull out the commands
	token = (char *) Q_malloc(len + 1);

	s = text;
	while (*s) {
		if (*s == '+')	{
			k = 0;
			for (s = s + 1; s[0] && (s[0] != ' ' || (s[1] != '-' && s[1] != '+')); s++)
				token[k++] = s[0];
			token[k++] = '\n';
			token[k] = 0;
			if(Cmd_IsAllowedStuffCmdsCommand(token))
				Cbuf_AddText (token);
		} else if (*s == '-') {
			for (s = s + 1; s[0] && s[0] != ' '; s++)
				;
		} else {
			s++;
		}
	}

	Q_free(text);
	Q_free (token);
}

// A +set consumes two argv entries, even when its value starts with '-' or '+'.
static void Cmd_QueueStartupArgs(qbool sets_only)
{
	int first = 1;
	int i;

	for (i = first; i + 2 < COM_Argc(); i++) {
		if (strcasecmp(COM_Argv(i), "+set")) {
			continue;
		}
		if (!sets_only) {
			Cmd_QueueCommandLineRange(first, i);
		}
		Cbuf_AddText(va("set %s %s\n", COM_Argv(i + 1), COM_Argv(i + 2)));
		i += 2;
		first = i + 1;
	}
	if (!sets_only) {
		Cmd_QueueCommandLineRange(first, COM_Argc());
	}
}

#ifndef SERVERONLY
void Cbuf_AddEarlyCommands(void)
{
	Cmd_QueueStartupArgs(true);
}
#endif

void Cmd_StuffCmds_f(void)
{
#ifdef SERVERONLY
	Cmd_QueueStartupArgs(false);
#else
	Cmd_QueueCommandLineRange(1, COM_Argc());
#endif
}

static qbool Cmd_ConfigIsOSPath(const char *path)
{
#ifndef SERVERONLY
	return COM_IsExplicitOSPath(path);
#else
	(void)path;
	return false;
#endif
}

static char *Cmd_LoadConfig(const char *path, const char **search_path)
{
	char *text = (char *)(Cmd_ConfigIsOSPath(path) ? FS_LoadOSPathHeapFile(path, NULL) : FS_LoadGameConfig(path, search_path));
	const char *separator = "\n";
	size_t len, end, separator_size;
	qbool has_newline, trailing_backslash;

	if (!text || !*text) {
		return text;
	}

	// Give the script its own command separator so its last line cannot
	// consume a following command such as the con_bindphysical reset.
	len = strlen(text);
	has_newline = text[len - 1] == '\n';
	end = len - has_newline;

	// The config can enable cl_curlybraces before its last line,
	// allowing a backslash to escape LF or CRLF.
	if (end && text[end - 1] == '\r') {
		--end;
	}
	trailing_backslash = end && text[end - 1] == '\\';
	if (has_newline && !trailing_backslash) {
		return text;
	}

	if (!has_newline && trailing_backslash) {
		// The parser strips both CRs. Two CRs preserve a literal
		// backslash at EOF and leave the LF as the command separator.
		separator = "\r\r\n";
	}
	separator_size = strlen(separator) + 1;
	text = Q_realloc(text, len + separator_size);
	memcpy(text + len, separator, separator_size);
	return text;
}

#ifndef SERVERONLY
/*
 * Returns true, after a warning, if a server must not have name executed. The
 * commands of an executed file are not checked against cl_remote_capabilities,
 * so a server gets only the configs of the game directories. Any other file may
 * hold text that the server put there, as a console log or a demo does. name gets
 * the default extension first, as a file without one is not a config either.
 */
static qbool Cmd_RefuseRemoteExec(char *name, size_t size)
{
	if (!strchr(COM_SkipPath(name), '.')) {
		strlcat(name, ".cfg", size);
	}
	if (!COM_IsExplicitOSPath(name) && !strstr(name, "..") && !strchr(name, ':') && !strcasecmp(COM_FileExtension(name), "cfg")) {
		return false;
	}
	Com_Printf("Blocked exec of %s: a server can only run .cfg files of the game directories\n", name);
	return true;
}
#endif

#ifdef SERVERONLY
static void Cmd_QueueConfig(char *text)
{
	Cbuf_InsertTextEx(cbuf_current ? cbuf_current : &cbuf_main, text);
}

static void Cmd_PrintEcho(char *text)
{
	Com_Printf("%s\n", text);
}
#else
static void Cmd_QueueConfig(char *text)
{
	char reset_bindphysical[128];

	// Config files default to physical key bindings and can override that setting.
	sprintf(reset_bindphysical, "con_bindphysical %d\n", con_bindphysical.integer);
	if (cbuf_current == &cbuf_svc) {
		Cbuf_AddTextEx(&cbuf_main, "con_bindphysical 1\n");
		Cbuf_AddTextEx(&cbuf_main, text);
		Cbuf_AddTextEx(&cbuf_main, reset_bindphysical);
	}
#ifndef CLIENTONLY
	else if (cbuf_current == &cbuf_server || !strcmp(Cmd_Argv(0), "serverexec")) {
		Cbuf_AddTextEx(&cbuf_server, text);
	}
#endif
	else {
		Cbuf_InsertTextEx(&cbuf_main, reset_bindphysical);
		Cbuf_InsertTextEx(&cbuf_main, text);
		Cbuf_InsertTextEx(&cbuf_main, "con_bindphysical 1\n");
	}
}

static void Cmd_PrintEcho(char *text)
{
	char buf[MAX_MACRO_STRING];
	char *str = TP_ParseMacroString(text);

	str = TP_ParseFunChars(str, false);
	strlcpy(buf, str, sizeof(buf));
	CL_SearchForReTriggers(buf, RE_PRINT_ECHO);
	Print_flags[Print_current] |= PR_TR_SKIP;
	Com_Printf("%s\n", buf);
}
#endif

void Cmd_Exec_f (void)
{
	char *f, name[MAX_OSPATH];
	const char *search_path = NULL;

#ifndef SERVERONLY
	if (Rulesets_RestrictExec()) {
		Com_Printf("The use of exec is not allowed during matches\n");
		return;
	}
#endif

	if (Cmd_Argc () != 2) {
		Com_Printf ("%s <filename> : execute a script file\n", Cmd_Argv(0));
		return;
	}

	strlcpy(name, Cmd_Argv(1), sizeof(name) - 4);
#ifndef SERVERONLY
	if (cbuf_current == &cbuf_svc && Cmd_RefuseRemoteExec(name, sizeof(name))) {
		return;
	}
#endif
	if (Cmd_RefuseDownloadableExec(name)) {
		return;
	}
	if (!(f = Cmd_LoadConfig(name, &search_path))) {
		const char *p;
		p = COM_SkipPath (name);
		if (!strchr (p, '.')) {
			// no extension, so try the default (.cfg)
			strlcat (name, ".cfg", sizeof (name));
			if (Cmd_RefuseDownloadableExec(name)) {
				return;
			}
			f = Cmd_LoadConfig(name, &search_path);
		}
		if (!f) {
			Com_Printf ("couldn't exec %s\n", Cmd_Argv(1));
			return;
		}
	}
	if (cl_warnexec.integer || developer.integer) {
		if (search_path) {
			Com_Printf("execing %s/%s\n", search_path, name);
		}
		else {
			Com_Printf("execing %s\n", name);
		}
	}

	Cmd_QueueConfig(f);
	Q_free(f);
}

//Just prints the rest of the line to the console
/*void Cmd_Echo_f (void) {
	int i;

	for (i = 1; i < Cmd_Argc(); i++)
		Com_Printf ("%s ", Cmd_Argv(i));
	Com_Printf ("\n");
}*/
void Cmd_Echo_f (void)
{
	int	i;
	char args[MAX_MACRO_STRING];

	memset (args, 0, MAX_MACRO_STRING);

	snprintf (args, MAX_MACRO_STRING, "%s", Cmd_Argv(1));

	for (i = 2; i < Cmd_Argc(); i++) {
		strlcat (args, " ", MAX_MACRO_STRING);
		strlcat (args, Cmd_Argv(i), MAX_MACRO_STRING);
	}

	Cmd_PrintEcho(args);
}

/*
=============================================================================
								ALIASES
=============================================================================
*/
#define ALIAS_HASHPOOL_SIZE 256
cmd_alias_t *cmd_alias_hash[ALIAS_HASHPOOL_SIZE];
cmd_alias_t	*cmd_alias;

cmd_alias_t *Cmd_FindAlias (const char *name)
{
	int key;
	cmd_alias_t *alias;

	key = Com_HashKey (name) % ALIAS_HASHPOOL_SIZE;
	for (alias = cmd_alias_hash[key]; alias; alias = alias->hash_next) {
		if (!strcasecmp(name, alias->name))
			return alias;
	}
	return NULL;
}

char *Cmd_AliasString (char *name)
{
	int key;
	cmd_alias_t *alias;

	key = Com_HashKey (name) % ALIAS_HASHPOOL_SIZE;
	for (alias = cmd_alias_hash[key]; alias; alias = alias->hash_next) {
		if (!strcasecmp(name, alias->name)) {
			return alias->value;
		}
	}
	return NULL;
}

void Cmd_Viewalias_f (void)
{
	cmd_alias_t	*alias;
	char		*name;
	int		i,m;

	if (Cmd_Argc() < 2) {
		Com_Printf ("viewalias <cvar> [<cvar2>..] : view body of alias\n");
		return;
	}

	for (i=1; i<Cmd_Argc(); i++) {
		name = Cmd_Argv(i);

		if (IsRegexp(name)) {
			if (!ReSearchInitEx(name, false)) {
				return;
			}
			Com_Printf ("Current alias commands:\n");

			for (alias = cmd_alias, i = m = 0; alias; alias = alias->next, i++) {
				if (ReSearchMatch(alias->name)) {
					Com_Printf("%s : %s\n", alias->name, alias->value);
					m++;
				}
			}

			Com_Printf ("------------\n%i/%i aliases\n", m, i);
			ReSearchDone();
		}
		else if ((alias = Cmd_FindAlias(name))) {
			Com_Printf("%s : \"%s\"\n", Cmd_Argv(i), alias->value);
		}
		else {
			Com_Printf("No such alias: %s\n", Cmd_Argv(i));
		}
	}
}


int Cmd_AliasCompare (const void *p1, const void *p2)
{
	cmd_alias_t *a1, *a2;

	a1 = *((cmd_alias_t **) p1);
	a2 = *((cmd_alias_t **) p2);

	if (a1->name[0] == '+') {
		if (a2->name[0] == '+')
			return strcasecmp(a1->name + 1, a2->name + 1);
		else
			return -1;
	} else if (a1->name[0] == '-') {
		if (a2->name[0] == '+')
			return 1;
		else if (a2->name[0] == '-')
			return strcasecmp(a1->name + 1, a2->name + 1);
		else
			return -1;
	} else if (a2->name[0] == '+' || a2->name[0] == '-') {
		return 1;
	} else {
		return strcasecmp(a1->name, a2->name);
	}
}

void Cmd_AliasList_f (void)
{
	cmd_alias_t *a;
	int i, c, m = 0;
	static int count;
	static cmd_alias_t *sorted_aliases[4096];

#define MAX_SORTED_ALIASES (sizeof(sorted_aliases) / sizeof(sorted_aliases[0]))

	for (a = cmd_alias, count = 0; a && count < MAX_SORTED_ALIASES; a = a->next, count++)
		sorted_aliases[count] = a;
	qsort(sorted_aliases, count, sizeof (cmd_alias_t *), Cmd_AliasCompare);

	if (count == MAX_SORTED_ALIASES)
		assert(!"count == MAX_SORTED_ALIASES");

	c = Cmd_Argc();
	if (c > 1 && !ReSearchInitEx(Cmd_Argv(1), false)) {
		return;
	}

	Com_Printf ("List of aliases:\n");
	for (i = 0; i < count; i++) {
		a = sorted_aliases[i];
		if (c==1 || ReSearchMatch(a->name)) {
			Com_Printf ("\x02%s :", sorted_aliases[i]->name);
			Com_Printf (" %s\n", sorted_aliases[i]->value);
			m++;
		}
	}

	if (c>1)
		ReSearchDone();
	Com_Printf ("------------\n%i/%i aliases\n", m, count);
}

#ifndef SERVERONLY
void Cmd_AliasEdit_f (void)
{
	cmd_alias_t	*a;
	char *s, *v, final_string[MAXCMDLINE - 1];
	int c;

	c = Cmd_Argc();
	if (c == 1)	{
		Com_Printf ("%s <name> : modify an alias\n", Cmd_Argv(0));
		Com_Printf ("aliaslist : list all aliases\n");
		return;
	}

	s = Cmd_Argv(1);
	if (s[0] == '\0') {
		Com_Printf("Alias name must be specified\n");
		return;
	} else if(strlen(s) >= MAX_ALIAS_NAME) {
		Com_Printf("Alias name is too long\n");
		return;
	}

	a = Cmd_FindAlias(s);
	v = (a ? a->value : "");

	strlcpy(final_string, "/alias \"", sizeof(final_string));
	strlcat(final_string, s, sizeof(final_string));
	strlcat(final_string, "\" \"", sizeof(final_string));
	strlcat(final_string, v, sizeof(final_string));
	strlcat(final_string, "\"", sizeof(final_string));
	Key_ClearTyping();
	key_linepos = 9 + (int)strlen(s) + 3; // move to where the commands are in the alias
	memcpy(key_lines[edit_line]+1, str2wcs(final_string), (strlen(final_string) + 1) * sizeof(wchar));
}
#endif

static cmd_alias_t* Cmd_AliasCreate (char* name)
{
	cmd_alias_t	*a;
	int key;

	key = Com_HashKey(name) % ALIAS_HASHPOOL_SIZE;

	a = (cmd_alias_t *) Q_malloc(sizeof(cmd_alias_t));
	a->next = cmd_alias;
	cmd_alias = a;
	a->hash_next = cmd_alias_hash[key];
	cmd_alias_hash[key] = a;

	strlcpy (a->name, name, sizeof (a->name));
	return a;
}

//Creates a new command that executes a command string (possibly ; separated)
void Cmd_Alias_f (void)
{
	cmd_alias_t	*a;
	char *s;
	int c, key;

	c = Cmd_Argc();
	if (c == 1)	{
		Com_Printf("%s <name> : show alias content\n", Cmd_Argv(0));
		Com_Printf("%s <name> <command> : create or modify an alias\n", Cmd_Argv(0));
		Com_Printf("use aliaslist to search for aliases\n");
		return;
	}

	s = Cmd_Argv(1);
	if (strlen(s) >= MAX_ALIAS_NAME) {
		Com_Printf ("Alias name is too long\n");
		return;
	}
	else if (s[0] == '\0') {
		Com_Printf("Alias name must be specified\n");
		return;
	}

	key = Com_HashKey(s) % ALIAS_HASHPOOL_SIZE;

	// if the alias already exists, reuse it
	for (a = cmd_alias_hash[key]; a; a = a->hash_next) {
		if (!strcasecmp(a->name, s)) {
			if (Cmd_Argc() == 2) {
				Com_Printf("\x02%s :", a->name);
				Com_Printf(" %s\n", a->value);
				return;
			}
			Q_free(a->value);
			break;
		}
	}

	if (!a)	{
		a = (cmd_alias_t *) Q_malloc(sizeof(cmd_alias_t));
		a->next = cmd_alias;
		cmd_alias = a;
		a->hash_next = cmd_alias_hash[key];
		cmd_alias_hash[key] = a;
	}

	strlcpy (a->name, s, sizeof (a->name));

	a->flags = 0;
	// QW262 -->
	s=Cmd_MakeArgs(2);
	while (*s) {
		if (*s == '%') {
			a->flags |= ALIAS_HAS_PARAMETERS;
			break;
		}
		++s;
	}
	// <-- QW262

	if (cbuf_current == &cbuf_svc)
		a->flags |= ALIAS_SERVER;
	if (!strcasecmp(Cmd_Argv(0), "tempalias"))
		a->flags |= ALIAS_TEMP;

	// copy the rest of the command line
	a->value = Q_strdup(Cmd_MakeArgs(2));
}

qbool Cmd_DeleteAlias (char *name)
{
	cmd_alias_t *a, *prev;
	int key;

	key = Com_HashKey (name) % ALIAS_HASHPOOL_SIZE;

	prev = NULL;
	for (a = cmd_alias_hash[key]; a; a = a->hash_next) {
		if (!strcasecmp(a->name, name)) {
			// unlink from hash
			if (prev)
				prev->hash_next = a->hash_next;
			else
				cmd_alias_hash[key] = a->hash_next;
			break;
		}
		prev = a;
	}

	if (!a)
		return false;	// not found

	prev = NULL;
	for (a = cmd_alias; a; a = a->next) {
		if (!strcasecmp(a->name, name)) {
			// unlink from alias list
			if (prev)
				prev->next = a->next;
			else
				cmd_alias = a->next;

			// free
			Q_free(a->value);
			Q_free(a);
			return true;
		}
		prev = a;
	}

	assert(!"Cmd_DeleteAlias: alias list broken");
	return false; // shut up compiler
}

void Cmd_UnAlias (qbool use_regex)
{
	int 		i;
	char		*name;
	cmd_alias_t	*a, *next;
	qbool		re_search = false;

	if (Cmd_Argc() < 2) {
		Com_Printf ("unalias <cvar> [<cvar2>..]: erase an existing alias\n");
		return;
	}

	for (i=1; i<Cmd_Argc(); i++) {
		name = Cmd_Argv(i);

		if (use_regex && (re_search = IsRegexp(name))) {
			if (!ReSearchInitEx(name, false)) {
				continue;
			}
		}

		if (strlen(name) >= MAX_ALIAS_NAME) {
			Com_Printf ("Alias name is too long: \"%s\"\n", Cmd_Argv(i));
			continue;
		}

		if (use_regex && re_search) {
			for (a = cmd_alias; a; a = next) {
				next = a->next;

				if (ReSearchMatch(a->name))
					Cmd_DeleteAlias(a->name);
			}
		} else {
			if (!Cmd_DeleteAlias(Cmd_Argv(i)))
				Com_Printf ("unalias: unknown alias \"%s\"\n", Cmd_Argv(i));
		}

		if (use_regex && re_search)
			ReSearchDone();

	}
}

void Cmd_UnAlias_f (void)
{
	Cmd_UnAlias(false);
}

void Cmd_UnAlias_re_f (void)
{
	Cmd_UnAlias(true);
}

/* 
 * Remove all aliases unless connected, then remove
 * all aliases except the server created aliases
 */
void Cmd_UnAliasAll_f (void)
{
	cmd_alias_t	*a, *next;

/* FIXME: Optimize this, its n^2 slow atm since Cmd_DeleteAlias will loop through
 * the list again for each entry
 */
#ifndef SERVERONLY
	if (cls.state >= ca_connected) {
		Com_Printf("Connected to a server, will not remove server aliases\n");
		for (a = cmd_alias; a; a = next) {
			next = a->next;
			if ((a->flags & ALIAS_SERVER) == 0) {
				Cmd_DeleteAlias(a->name);
			}
		}
	} else
#endif
	{
		for (a = cmd_alias; a ; a = next) {
			next = a->next;
			Q_free(a->value);
			Q_free(a);
		}
		cmd_alias = NULL;

		// clear hash
		memset (cmd_alias_hash, 0, sizeof(cmd_alias_t*) * ALIAS_HASHPOOL_SIZE);
	}
}

void DeleteServerAliases(void)
{
	cmd_alias_t *a, *next;

	for (a = cmd_alias; a; a = next) {
		next = a->next;

		if (a->flags & ALIAS_SERVER)
			Cmd_DeleteAlias (a->name);
	}
}

/*
=============================================================================
					LEGACY COMMANDS
=============================================================================
*/

legacycmd_t *legacycmds = NULL;

void Cmd_AddLegacyCommand(char *oldname, char *newname)
{
	legacycmd_t *cmd;
	cmd = (legacycmd_t *) Q_malloc(sizeof(legacycmd_t));
	cmd->next = legacycmds;
	legacycmds = cmd;

	cmd->oldname = oldname;
	cmd->newname = newname;
	cmd->dummy_cmd.name = oldname;
}

qbool Cmd_IsLegacyCommand (char *oldname)
{
	legacycmd_t *cmd;

	for (cmd = legacycmds; cmd; cmd = cmd->next) {
		if (!strcasecmp(cmd->oldname, oldname))
			return true;
	}
	return false;
}

static qbool Cmd_LegacyCommand (void)
{
	static qbool recursive = false;
	legacycmd_t *cmd;
	char text[1024];

	for (cmd = legacycmds; cmd; cmd = cmd->next) {
		if (!strcasecmp(cmd->oldname, Cmd_Argv(0)))
			break;
	}
	if (!cmd)
		return false;

	if (!cmd->newname[0])
		return true;		// just ignore this command

	// build new command string
	strlcpy(text, cmd->newname, sizeof(text));
	strlcat(text, " ", sizeof(text));
	strlcat(text, Cmd_Args(), sizeof(text));

	if (recursive) {
		Com_Printf("error: recursive legacy command, aborting");
		recursive = false;
		return false;
	}

	recursive = true;
	// In the buffer of the old name, so that the new one gets the checks of that buffer.
	Cmd_ExecuteStringEx(cbuf_current, text);
	recursive = false;

	return true;
}

/*
=============================================================================
					COMMAND EXECUTION
=============================================================================
*/

#define CMD_HASHPOOL_SIZE 512
cmd_function_t	*cmd_hash_array[CMD_HASHPOOL_SIZE];
/*static*/ cmd_function_t	*cmd_functions;		// possible commands to execute

static  tokenizecontext_t cmd_tokenizecontext;

static	char	*cmd_null_string = "";

int Cmd_ArgcEx (tokenizecontext_t *ctx)
{
	return ctx->cmd_argc;
}

char *Cmd_ArgvEx (tokenizecontext_t *ctx, int arg)
{
	if (arg >= ctx->cmd_argc || arg < 0)
		return cmd_null_string;

	return ctx->cmd_argv[arg];
}

// Returns a single string containing argv(1) to argv(argc() - 1)
char *Cmd_ArgsEx (tokenizecontext_t *ctx)
{
	return ctx->cmd_args;
}

// Returns a single string containing argv(start) to argv(argc() - 1)
// Unlike Cmd_Args, shrinks spaces between argvs
char *Cmd_MakeArgsEx (tokenizecontext_t *ctx, int start)
{
	int i, c;

	ctx->text[0] = 0;
	c = Cmd_ArgcEx(ctx);

	for (i = start; i < c; i++)
	{
		if (i > start)
			strlcat (ctx->text, " ", sizeof (ctx->text) - strlen (ctx->text));

		strlcat (ctx->text, Cmd_ArgvEx(ctx, i), sizeof (ctx->text) - strlen (ctx->text));
	}

	return ctx->text;
}

// Parses the given string into command line tokens.
void Cmd_TokenizeStringEx2(tokenizecontext_t *ctx, const char *text, qbool curlybraces)
{
	int idx = 0, token_len;

	memset(ctx, 0, sizeof(*ctx));

	while (1)
	{
		// skip whitespace
		while (*text == ' ' || *text == '\t' || *text == '\r')
			text++;

		// a newline separates commands in the buffer
		if (*text == '\n')
			return;

		if (!*text)
			return;

		if (ctx->cmd_argc == 1)
			strlcpy(ctx->cmd_args, text, sizeof(ctx->cmd_args));

		text = COM_ParseEx(text, curlybraces);
		if (!text)
			return;

		if (ctx->cmd_argc >= MAX_ARGS)
			return;

		token_len = strlen(com_token);

		// ouch ouch, no more space
		if (idx + token_len + 1 > sizeof(ctx->argv_buf))
			return;

		ctx->cmd_argv[ctx->cmd_argc] = ctx->argv_buf + idx;
		strcpy (ctx->cmd_argv[ctx->cmd_argc], com_token);
		ctx->cmd_argc++;

		idx += token_len + 1;
	}
}

void Cmd_TokenizeStringEx(tokenizecontext_t* ctx, const char* text)
{
	Cmd_TokenizeStringEx2(ctx, text, false);
}

// and wrappers for backward compatibility

int Cmd_Argc (void)
{
	return Cmd_ArgcEx(&cmd_tokenizecontext);
}

char *Cmd_Argv (int arg)
{
	return Cmd_ArgvEx(&cmd_tokenizecontext, arg);
}

//Returns a single string containing argv(1) to argv(argc() - 1)
char *Cmd_Args (void)
{
	return Cmd_ArgsEx(&cmd_tokenizecontext);
}

//Returns a single string containing argv(start) to argv(argc() - 1)
//Unlike Cmd_Args, shrinks spaces between argvs
char *Cmd_MakeArgs (int start)
{
	return Cmd_MakeArgsEx(&cmd_tokenizecontext, start);
}

//Parses the given string into command line tokens.
void Cmd_TokenizeString (const char *text)
{
	Cmd_TokenizeStringEx(&cmd_tokenizecontext, text);
}

#ifdef SV_HAS_CSQC
void Cmd_SetRawArgv0 (const char *text)
{
	memset(&cmd_tokenizecontext, 0, sizeof(cmd_tokenizecontext));
	strlcpy(cmd_tokenizecontext.argv_buf, text, sizeof(cmd_tokenizecontext.argv_buf));
	cmd_tokenizecontext.cmd_argc = 1;
	cmd_tokenizecontext.cmd_argv[0] = cmd_tokenizecontext.argv_buf;
}
#endif

// save cmd_tokenizecontext struct to ctx
void Cmd_SaveContext(tokenizecontext_t *ctx)
{
	ctx[0] = cmd_tokenizecontext;
}

// restore cmd_tokenizecontext struct from ctx
void Cmd_RestoreContext(tokenizecontext_t *ctx)
{
	cmd_tokenizecontext = ctx[0];
}

void Cmd_AddCommand (char *cmd_name, xcommand_t function)
{
	cmd_function_t *cmd;
	int	key;

	/* commented out when vid_restart was added
	if (host_initialized)	// because hunk allocation would get stomped
		assert (!"Cmd_AddCommand after host_initialized");
	*/

/*	// fail if the command is a variable name
	if (Cvar_Find(cmd_name)) {
		Com_Printf ("Cmd_AddCommand: %s already defined as a var\n", cmd_name);
		return;
	} */

	key = Com_HashKey (cmd_name) % CMD_HASHPOOL_SIZE;

	// fail if the command already exists
	for (cmd = cmd_hash_array[key]; cmd; cmd=cmd->hash_next) {
		if (!strcasecmp (cmd_name, cmd->name)) {
			Com_Printf ("Cmd_AddCommand: %s already defined\n", cmd_name);
			return;
		}
	}

	cmd = (cmd_function_t *) Hunk_AllocName (sizeof(cmd_function_t), "cmd");
	cmd->name = cmd_name;
	cmd->function = function;
	cmd->zmalloced = false;
	cmd->next = cmd_functions;
	cmd_functions = cmd;
	cmd->hash_next = cmd_hash_array[key];
	cmd_hash_array[key] = cmd;
}

qbool Cmd_AddRemCommand (char *cmd_name, xcommand_t function)
{
	cmd_function_t *cmd;
	int	key;

	key = Com_HashKey (cmd_name) % CMD_HASHPOOL_SIZE;

	// fail if the command already exists
	for (cmd = cmd_hash_array[key]; cmd; cmd=cmd->hash_next) {
		if (!strcasecmp (cmd_name, cmd->name)) {
			Com_Printf ("Cmd_AddCommand: %s already defined\n", cmd_name);
			return false;
		}
	}

	cmd = (cmd_function_t*)Q_malloc(sizeof(cmd_function_t)+strlen(cmd_name)+1);
	cmd->name = (char*)(cmd+1); // points to extra space created after the structure
	strcpy(cmd->name, cmd_name);
	cmd->function = function;
	cmd->zmalloced = true;
	cmd->next = cmd_functions;
	cmd_functions = cmd;
	cmd->hash_next = cmd_hash_array[key];
	cmd_hash_array[key] = cmd;

	return true;
}

// removes command from the hash map of the commands
cmd_function_t *Cmd_RemoveCommand_Hash(char *cmd_name)
{
	int key = Com_HashKey (cmd_name) % CMD_HASHPOOL_SIZE;
	cmd_function_t *cmd = cmd_hash_array[key];
	cmd_function_t *prev = NULL;

	while (cmd)
	{
		if (strcasecmp(cmd_name, cmd->name) == 0) {
			if (prev) {
				prev->hash_next = cmd->hash_next;
			}
			else {
				cmd_hash_array[key] = cmd->hash_next;
			}
			return cmd;
		}
		prev = cmd;
		cmd = cmd->hash_next;
	}

	return NULL;
}

// removes command from the linked list of all commands
cmd_function_t *Cmd_RemoveCommand_List (char *cmd_name)
{
	cmd_function_t	*cmd, **back;

	back = &cmd_functions;
	while (1)
	{
		cmd = *back;
		if (!cmd)
		{
			return NULL;
		}
		if (!strcasecmp(cmd_name, cmd->name))
		{
			*back = cmd->next;
			return cmd;
		}
		back = &cmd->next;
	}
}

// removes command from all structures and deallocates it
void Cmd_RemoveCommand (char *cmd_name)
{
	cmd_function_t *cmd = Cmd_FindCommand(cmd_name);

	if (!cmd) {
		return;
	}

	if (!cmd->zmalloced) {
		Con_Printf("Cmd_RemoveCommand: %s was not added dynamically\n", cmd_name);
		return;
	}

	// Unlink from both containers before freeing: the hash bucket and the flat
	// command list are independent, so a node left in either would dangle.
	Cmd_RemoveCommand_Hash(cmd_name);
	Cmd_RemoveCommand_List(cmd_name);
	Q_free(cmd);
}

qbool Cmd_Exists (char *cmd_name)
{
	int	key;
	cmd_function_t	*cmd;

	key = Com_HashKey (cmd_name) % CMD_HASHPOOL_SIZE;
	for (cmd=cmd_hash_array[key]; cmd; cmd = cmd->hash_next) {
		if (!strcasecmp (cmd_name, cmd->name))
			return true;
	}
	return false;
}

cmd_function_t *Cmd_FindCommand (const char *cmd_name)
{
	int	key;
	cmd_function_t *cmd;

	key = Com_HashKey (cmd_name) % CMD_HASHPOOL_SIZE;
	for (cmd = cmd_hash_array[key]; cmd; cmd = cmd->hash_next) {
		if (!strcasecmp (cmd_name, cmd->name))
			return cmd;
	}
	return NULL;
}

char *Cmd_CompleteCommand (char *partial)
{
	cmd_function_t *cmd;
	int len;
	cmd_alias_t *alias;
	legacycmd_t* legacy_cmd;

	len = strlen(partial);

	if (!len)
		return NULL;

	// check for exact match
	for (cmd = cmd_functions; cmd; cmd = cmd->next)
		if (!strcasecmp (partial, cmd->name))
			return cmd->name;
	for (alias = cmd_alias; alias; alias = alias->next)
		if (!strcasecmp (partial, alias->name))
			return alias->name;
	for (legacy_cmd = legacycmds; legacy_cmd; legacy_cmd = legacy_cmd->next) {
		if (!strcasecmp(partial, legacy_cmd->oldname)) {
			return legacy_cmd->oldname;
		}
	}

	// check for partial match
	for (cmd = cmd_functions; cmd; cmd = cmd->next)
		if (!strncasecmp (partial, cmd->name, len))
			return cmd->name;
	for (alias = cmd_alias; alias; alias = alias->next)
		if (!strncasecmp (partial, alias->name, len))
			return alias->name;
	for (legacy_cmd = legacycmds; legacy_cmd; legacy_cmd = legacy_cmd->next) {
		if (!strncasecmp(partial, legacy_cmd->oldname, len)) {
			return legacy_cmd->oldname;
		}
	}

	return NULL;
}

int Cmd_CompleteCountPossible (char *partial)
{
	cmd_function_t *cmd;
	legacycmd_t* legacy_cmd;
	int len, c = 0;

	len = strlen(partial);
	if (!len)
		return 0;

	for (cmd = cmd_functions; cmd; cmd = cmd->next) {
		if (!strncasecmp(partial, cmd->name, len)) {
			c++;
		}
	}

	// Also check legacy commands
	for (legacy_cmd = legacycmds; legacy_cmd; legacy_cmd = legacy_cmd->next) {
		if (!strncasecmp(partial, legacy_cmd->oldname, len)) {
			++c;
		}
	}

	return c;
}

int Cmd_AliasCompleteCountPossible (char *partial)
{
	cmd_alias_t *alias;
	int len, c = 0;

	len = strlen(partial);
	if (!len)
		return 0;

	for (alias = cmd_alias; alias; alias = alias->next)
		if (!strncasecmp (partial, alias->name, len))
			c++;

	return c;
}

int Cmd_CommandCompare (const void *p1, const void *p2)
{
	return strcmp((*((cmd_function_t **) p1))->name, (*((cmd_function_t **) p2))->name);
}

void Cmd_CmdList (qbool use_regex)
{
	static cmd_function_t *sorted_cmds[1024];
	int i, c, m = 0, count;
	cmd_function_t *cmd;
	char *pattern;

#define MAX_SORTED_CMDS (sizeof (sorted_cmds) / sizeof (sorted_cmds[0]))

	for (cmd = cmd_functions, count = 0; cmd && count < MAX_SORTED_CMDS; cmd = cmd->next, count++)
		sorted_cmds[count] = cmd;
	qsort (sorted_cmds, count, sizeof (cmd_function_t *), Cmd_CommandCompare);

	if (count == MAX_SORTED_CMDS)
		assert(!"count == MAX_SORTED_CMDS");

	pattern = (Cmd_Argc() > 1) ? Cmd_Argv(1) : NULL;

	if (((c = Cmd_Argc()) > 1) && use_regex) {
		if (!ReSearchInitEx(Cmd_Argv(1), false)) {
			return;
		}
	}

	Com_Printf ("List of commands:\n");
	for (i = 0; i < count; i++) {
		cmd = sorted_cmds[i];
		if (use_regex) {
			if (!(c == 1 || ReSearchMatch (cmd->name)))
				continue;
		} else {
			if (pattern && !Q_glob_match (pattern, cmd->name))
				continue;
		}

		Com_Printf ("%s\n", cmd->name);
		m++;
	}

	if (use_regex && (c > 1))
		ReSearchDone ();

	Com_Printf ("------------\n%i/%i commands\n", m,count);
}

void Cmd_CmdList_f (void)
{
	Cmd_CmdList (false);
}

void Cmd_CmdList_re_f (void)
{
	Cmd_CmdList (true);
}

#ifndef SERVERONLY
void Cmd_ReInitAllMacro(void)
{
	int i;
	int teamplay = (int)Rulesets_RestrictTriggers();

	for (i = 0; i < num_macros; i++) {
		if (macro_commands[i].teamplay != MACRO_NORULES) {
			macro_commands[i].teamplay = teamplay;
		}
	}
}
#endif

void Cmd_AddMacroEx(macro_id id, char *(*f) (void), int teamplay)
{
	if (id < 0 || id >= num_macros) {
		return;
	}

	macro_commands[id].func = f;
	macro_commands[id].teamplay = teamplay;
}

void Cmd_AddMacro (macro_id id, char *(*f) (void))
{
	Cmd_AddMacroEx(id, f, MACRO_NORULES);
}

char *Cmd_MacroString (const char* s, int *macro_length)
{
	int i;
	macro_command_t	*macro;
	int best = -1;
	int best_length = -1;

	*macro_length = 0;
	for (i = 0; i < num_macros; i++) {
		macro = &macro_commands[i];
		if (macro->func) {
			int name_length = strlen(macro->name);
			if (!strncasecmp(s, macro->name, name_length)) {
				if (best_length == -1 || best_length < name_length) {
					best = i;
					best_length = name_length;
				}
			}
		}
	}

	if (best >= 0) {
		if (cbuf_current == &cbuf_main && (macro_commands[best].teamplay == MACRO_DISALLOWED)) {
			cbuf_current = &cbuf_formatted_comms;
		}
		*macro_length = best_length;
		return macro_commands[best].func();
	}

	return NULL;
}

static int Cmd_MacroCompare (const void *p1, const void *p2)
{
	return strcmp ((*((macro_command_t **) p1))->name, (*((macro_command_t **) p2))->name);
}

const char* Cmd_MacroName(macro_id id)
{
	return macro_commands[id].name;
}

qbool Cmd_MacroTeamplayRestricted(macro_id id)
{
	return macro_commands[id].teamplay;
}

void Cmd_MacroList_f (void)
{
	int i, c, m = 0;
	static macro_command_t* sorted_macros[num_macros];

	for (i = 0; i < num_macros; i++) {
		sorted_macros[i] = &macro_commands[i];
	}
	qsort(sorted_macros, num_macros, sizeof (macro_command_t *), Cmd_MacroCompare);

	c = Cmd_Argc();
	if (c > 1 && !ReSearchInitEx(Cmd_Argv(1), false)) {
		return;
	}

	Com_Printf ("List of macros:\n");
	for (i = 0; i < num_macros; i++) {
		if (c==1 || ReSearchMatch (sorted_macros[i]->name)) {
			Com_Printf ("$%s\n", sorted_macros[i]->name);
			m++;
		}
	}

	if (c > 1) {
		ReSearchDone();
	}

	Com_Printf ("------------\n%i/%i macros\n", m, num_macros);
}

void TP_SetDefaultMacroFormat(char* cvar_lookup, int* fixed_width, int* alignment);
char* TP_AlignMacroText(char* text, int fixed_width, int alignment);

//Expands all $cvar expressions to cvar values
//Also expands $macro expressions
//Note: dest must point to a 1024 byte buffer
static void Cmd_ExpandStringEx (const char *data, char *dest, qbool untrusted)
{
	unsigned int c;
	char buf[255], *str;
	int i, len = 0, quotes = 0, name_length = 0;
	cvar_t *var, *bestvar;
	int macro_length;

	while ((c = *data)) {
		if (c == '"')
			quotes++;

		if (c == '$' && !(quotes & 1)) {
			data++;

			// Copy the text after '$' to a temp buffer
			i = 0;
			buf[0] = 0;
			bestvar = NULL;
			while ((c = *data) > 32) {
				if (c == '$')
					break;

				data++;
				buf[i++] = c;
				buf[i] = 0;

				if ((var = Cvar_Find(buf)) && !Cvar_HiddenFromServer(var) &&
					!(untrusted && (var->flags & CVAR_NOUNSAFEEXPAND)))
					bestvar = var;

				if (i >= (int) sizeof (buf) - 1)
					break; // there no more space in buf
			}

			str = Cmd_MacroString (buf, &macro_length);
			name_length = macro_length;

			if (bestvar && (!str || (strlen (bestvar->name) > macro_length))) {
				str = bestvar->string;
				name_length = strlen(bestvar->name);
#ifndef SERVERONLY
				// Text from a server, gamecode or a demo keeps its own buffer and
				// checks; moved, its later $names would no longer be hidden.
				if (bestvar->teamplay && cbuf_current != &cbuf_svc &&
				        cbuf_current != &cbuf_server && cbuf_current != &cbuf_demo_extension)
					cbuf_current = &cbuf_formatted_comms;
#endif
			}

			if (str) {
#ifndef SERVERONLY
				int fixed_width = 0;
				int alignment = 0;

				TP_SetDefaultMacroFormat(buf, &fixed_width, &alignment);
				if (fixed_width != 0)
					str = TP_AlignMacroText(str, fixed_width, alignment);

				// Skip one space when an empty item report would leave two.
				if (str[0] == '\0' && !strcasecmp(buf, Cmd_MacroName(macro_bestweaponammo))) {
					if (len > 0 && dest[len - 1] == ' ' && *data == ' ') {
						data++;
					}
				}
#endif

				// check buffer size
				if (len + strlen (str) >= 1024 - 1)
					break;

				strcpy (&dest[len], str);
				len += strlen (str);
				i = name_length;
				while (buf[i])
					dest[len++] = buf[i++];
			} else {
				// no matching cvar or macro
				dest[len++] = '$';
				if (len + strlen (buf) >= 1024 - 1)
					break;

				strcpy (&dest[len], buf);
				len += strlen (buf);
			}
		} else {
			dest[len] = c;
			data++;
			len++;
			if (len >= 1024 - 1)
				break;
		}
	}

	dest[len] = 0;
}

void Cmd_ExpandString (const char *data, char *dest)
{
	Cmd_ExpandStringEx(data, dest, false);
}

void Cmd_ExpandUntrustedString (const char *data, char *dest)
{
	Cmd_ExpandStringEx(data, dest, true);
}

int Commands_Compare_Func (const void * arg1, const void * arg2)
{
	return strcasecmp (*(char**) arg1, *(char**) arg2);
}

char *msgtrigger_commands[] = {
	"play", "playvol", "stopsound", "stopsound_script", "set", "echo", "say", "say_team",
	"alias", "unalias", "msg_trigger", "inc", "bind", "unbind", "record",
	"easyrecord", "stop", "if", "if_exists", "wait", "log", "match_forcestart",
	"dns", "addserver", "connect", "join", "observe",
	"tcl_proc", "tcl_exec", "tcl_eval", "exec",
	"set_ex", "set_alias_str", "set_bind_str","unset", "unset_re" ,
	"toggle", "toggle_re", "set_calc", "rcon", "user", "users",
	"unalias", "unalias_re",
	"re_trigger", "re_trigger_options", "re_trigger_delete",
	"re_trigger_enable","re_trigger_disable", "re_trigger_match",
	"hud262_add","hud262_remove","hud262_position","hud262_bg",
	"hud262_move","hud262_width","hud262_alpha","hud262_blink",
	"hud262_disable","hud262_enable","hud262_list","hud262_bringtofront",
	"hud_262font","hud262_hover","hud262_button",
	"alias_in", "alias_out", "cvar_in", "cvar_out"
	// ,NULL
};

char *formatted_comms_commands[] = {
	"if", "wait", "echo", "say", "say_team", "set_tp",
	"tp_point", "tp_pickup", "tp_took",
	"tp_msgreport", "tp_msgcoming", "tp_msglost", "tp_msgenemypwr",
	"tp_msgquaddead", "tp_msgsafe", "tp_msgkillme", "tp_msghelp",
	"tp_msggetquad", "tp_msggetpent", "tp_msgpoint", "tp_msgtook",
	"tp_msgtrick", "tp_msgreplace", "tp_msgneed", "tp_msgyesok",
	"tp_msgnocancel", "tp_msgutake", "tp_msgitemsoon", "tp_msgwaiting",
	"tp_msgslipped",
    NULL
};

#ifndef SERVERONLY
float	impulse_time = -9999;
int		impulse_counter;

qbool AllowedImpulse(int imp)
{

	static int Allowed_TF_Impulses[] = {
	                                   135, 99, 101, 102, 103, 104, 105, 106, 107, 108, 109, 23, 144, 145,
	                                   159, 160, 161, 162, 163, 164, 165, 166, 167
	                               };

	int i;

	if (!cl.teamfortress) return false;
	for (i=0; i<sizeof(Allowed_TF_Impulses)/sizeof(Allowed_TF_Impulses[0]); i++) {
		if (Allowed_TF_Impulses[i] == imp) {
			if(++impulse_counter >= 30) {
				if (cls.realtime < impulse_time + 5 && !cls.demoplayback) {
					return false;
				}
				impulse_time = cls.realtime;
				impulse_counter = 0;
			}
			return true;
		}
	}
	return false;
}

static qbool Cmd_IsCommandAllowedInMessageTrigger( const char *command )
{
	if( !strcasecmp( command, "impulse") )
		return AllowedImpulse(Q_atoi(Cmd_Argv(1)));

	return 	  bsearch( &(command), msgtrigger_commands,
	                   sizeof(msgtrigger_commands)/sizeof(msgtrigger_commands[0]),
	                   sizeof(msgtrigger_commands[0]),Commands_Compare_Func) != NULL;
}

static qbool Cmd_IsCommandAllowedInTeamPlayMacros( const char *command )
{
	char **s;
	for (s = formatted_comms_commands; *s; s++) {
		if (!strcasecmp(command, *s))
			break;
	}
	return *s != NULL;
}
#endif

qbool Cmd_LineConfined(void)
{
	return gtf || cbuf_current == &cbuf_safe || cbuf_current == &cbuf_formatted_comms ||
		cbuf_current == &cbuf_demo_extension || cbuf_current == &cbuf_svc;
}

//A complete command line has been parsed, so try to execute it
static void Cmd_ExecuteStringEx (cbuf_t *context, char *text)
{
	cvar_t *v;
	cmd_function_t *cmd;
	cmd_alias_t *a;
	static char buf[1024];
	cbuf_t *inserttarget, *oldcontext;
	char *p, *n, *s;
	char text_exp[1024];
	qbool is_server_alias = false;

	oldcontext = cbuf_current;
	cbuf_current = context;

#ifndef SERVERONLY
	tp_cancel_team_message = false;
#endif
	Cmd_ExpandString(text, text_exp);
	Cmd_TokenizeStringEx2(&cmd_tokenizecontext, text_exp, cl_curlybraces.integer);

	if (!Cmd_Argc())
		goto done; // no tokens

#ifndef SERVERONLY
	if (cbuf_current == &cbuf_svc) {
		if (CL_CheckServerCommand())
			goto done;
	}
#endif

#ifndef CLIENTONLY
	// 'status' on remote ktx servers..
	if (!strcmp(Cmd_Argv(0), "status") && Cmd_Argc() == 1 && Cmd_FindAlias("status")) {
		goto checkaliases;
	}
#endif

	// check functions
	if ((cmd = Cmd_FindCommand(Cmd_Argv(0)))) {
#ifndef SERVERONLY
		if (gtf || cbuf_current == &cbuf_safe) {
			if (!Cmd_IsCommandAllowedInMessageTrigger(Cmd_Argv(0))) {
				Com_Printf ("\"%s\" cannot be used in message triggers\n", Cmd_Argv(0));
				goto done;
			}
		} else if (cbuf_current == &cbuf_formatted_comms) {
			if (!Cmd_IsCommandAllowedInTeamPlayMacros(Cmd_Argv(0))) {
				Com_Printf ("\"%s\" cannot be used in combination with teamplay $macros\n", Cmd_Argv(0));
				goto done;
			}
		} else if (cbuf_current == &cbuf_demo_extension) {
			if (!Cmd_IsCommandAllowedInDemoExtension(Cmd_Argv(0))) {
				Com_Printf ("Blocked %s: not allowed in demo extension\n",
					Cmd_Argv(0));
				goto done;
			}
		}
#endif
		if (cmd->function) {
#ifndef SERVERONLY
			if (cbuf_current == &cbuf_svc && Cmd_RefuseRemote(cmd->name)) {
				goto done;
			}
#endif
			cmd->function();
		}
#ifndef SERVERONLY
		else {
			Cmd_ForwardToServer ();
		}
#endif
		goto done;
	}

	// some bright guy decided to use "skill" as a mod command in Custom TF, sigh
	if (!strcmp(Cmd_Argv(0), "skill") && Cmd_Argc() == 1 && Cmd_FindAlias("skill"))
		goto checkaliases;

	// check cvars
	if ((v = Cvar_Find(Cmd_Argv(0)))) {
#ifndef SERVERONLY
		if (cbuf_current == &cbuf_svc && Cmd_RefuseRemote(v->name)) {
			goto done;
		}
#endif

		if (cbuf_current == &cbuf_formatted_comms) {
			Com_Printf ("\"%s\" cannot be used in combination with teamplay $macros\n", Cmd_Argv(0));
			goto done;
		}
		if (cbuf_current == &cbuf_demo_extension) {
			Com_Printf ("Blocked %s: not allowed in demo extension\n", v->name);
			goto done;
		}
		if (Cvar_Command())
			goto done;
	}

	// check aliases
checkaliases:
	if (cbuf_current == &cbuf_demo_extension) {
		Com_Printf ("Blocked %s: aliases are not allowed in demo extension\n",
			Cmd_Argv(0));
		goto done;
	}

	if ((a = Cmd_FindAlias(Cmd_Argv(0)))) {
		is_server_alias = a->flags & ALIAS_SERVER;

		// QW262 -->
		if (a->value[0] == '\0') {
			goto done; // alias is empty.
		}

		if(a->flags & ALIAS_HAS_PARAMETERS) { // %parameters are given in alias definition
			s=a->value;
			buf[0] = '\0';
			do {
				n = strchr(s, '%');
				if(n) {
					if(*++n >= '1' && *n <= '9') {
						n[-1] = 0;
						strlcat(buf, s, sizeof(buf));
						n[-1] = '%';
						// insert numbered parameter
						strlcat(buf,Cmd_Argv(*n-'0'), sizeof(buf));
					} else if (*n == '0') {
						n[-1] = 0;
						strlcat(buf, s, sizeof(buf));
						n[-1] = '%';
						// insert all parameters
						strlcat(buf, Cmd_Args(), sizeof(buf));
					} else if (*n == '%') {
						n[0] = 0;
						strlcat(buf, s, sizeof(buf));
						n[0] = '%';
					} else {
						if (*n) {
							char tmp = n[1];
							n[1] = 0;
							strlcat(buf, s, sizeof(buf));
							n[1] = tmp;
						} else
							strlcat(buf, s, sizeof(buf));
					}
					s = n;
					if (!*s) {
						break;
					}
					++s;
				}
			} while(n);
			strlcat(buf, s, sizeof(buf));
			p = buf;

		} else  // alias has no parameters
			p = a->value;
		// <-- QW262

		if (cbuf_current == &cbuf_svc)
		{
			inserttarget = is_server_alias ? &cbuf_svc : &cbuf_main;
			Cbuf_AddTextEx (inserttarget, p);
			Cbuf_AddTextEx (inserttarget, "\n");
		} else
		{
			if (is_server_alias)
				inserttarget = &cbuf_svc;
			else
				inserttarget = cbuf_current ? cbuf_current : &cbuf_main;

			Cbuf_InsertTextEx (inserttarget, "\n");

			// if the alias value is a command or cvar and
			// the alias is called with parameters, add them
			if (Cmd_Argc() > 1 && !strchr(p, ' ') && !strchr(p, '\t') &&
			        (Cvar_Find(p) || (Cmd_FindCommand(p) && p[0] != '+' && p[0] != '-'))
			   ) {
				Cbuf_InsertTextEx (inserttarget, Cmd_Args());
				Cbuf_InsertTextEx (inserttarget, " ");
			}
			Cbuf_InsertTextEx (inserttarget, p);
		}
		goto done;
	}

	if (Cmd_LegacyCommand())
		goto done;

#ifndef SERVERONLY
	if (!host_initialized && Cmd_Argc() > 1) {
		if (Cvar_CreateTempVar())
			goto done;
	}
#endif

#if defined(FTE_PEXT_CSQC) && !defined(SERVERONLY)
	// An unknown command, including a server stuffcmd, is offered to the module's
	// CSQC_ConsoleCommand, then, unless a server sent it, to menu.dat's
	// m_consolecommand; if handled, the "Unknown command" message below is not
	// printed. Without a loaded module the helpers return false.
	{
		// Sized to the command so long stufftext/alias lines are not truncated.
		size_t len = strlen(Cmd_Argv(0)) + 1;
		char *line;

		if (Cmd_Argc() > 1) {
			len += strlen(Cmd_Args()) + 1;
		}
		line = (char *)Q_malloc(len);
		if (line) {
			if (Cmd_Argc() > 1) {
				snprintf(line, len, "%s %s", Cmd_Argv(0), Cmd_Args());
			}
			else {
				snprintf(line, len, "%s", Cmd_Argv(0));
			}
			{
				qbool handled = CSQC_Client_ConsoleCommand(line) || MenuQC_ConsoleCommand(line);
				Q_free(line);
				if (handled) {
					goto done;
				}
			}
		}
	}
#endif

#ifdef SERVERONLY
	// As in MVDSV, a command the server does not know is offered to the ConsoleCmd
	// function of QuakeC progs; if handled, the "Unknown command" message below is
	// not printed. Without such a function the helper returns false.
	if (PR_ConsoleCmd(text_exp))
		goto done;
#else
	if (!cl_warncmd.integer && !developer.integer)
		goto done;
#endif
	if (cbuf_current != &cbuf_svc)
		Com_Printf ("Unknown command \"%s\"\n", Cmd_Argv(0));

done:
	cbuf_current = oldcontext;
}

void Cmd_ExecuteString (char *text)
{
	Cmd_ExecuteStringEx (NULL, text);
}

static qbool is_numeric (char *c)
{
	return ( isdigit((int)(unsigned char)*c) ||
	         ((*c == '-' || *c == '+') && (c[1] == '.' || isdigit((int)(unsigned char)c[1]))) ||
	         (*c == '.' && isdigit((int)(unsigned char)c[1])) );
}

#ifndef SERVERONLY
void Re_Trigger_Copy_Subpatterns (const char *s, size_t* offsets, int num, cvar_t *re_sub); // QW262
extern cvar_t re_sub[10]; // QW262

void Cmd_CatchTriggerSubpatterns(const char *s, size_t* offsets, int num)
{
	Re_Trigger_Copy_Subpatterns(s, offsets, min(num, 10), re_sub);
}
#endif

// this is a test replacement of the "if" command
void Cmd_If_New(void)
{
	// syntax of this command has two possibilities:
	// if (<expr>) then <cmd1> [else <cmd2>]
	// if o1 o2 o3 [then] <cmd1> [else <cmd2>]
	// the second one is for backward compatibility
	parser_extra pars_ex;
	int c;
	int then_pos = 0;
	qbool then_found = false, else_found = false;
	int i, clen;
	size_t expr_len = 0;
	char* expr, * curarg;
	int result, error;
	char buf[1024];

#ifdef SERVERONLY
	pars_ex.subpatt_fnc = NULL;
#else
	pars_ex.subpatt_fnc = Cmd_CatchTriggerSubpatterns;
#endif
	pars_ex.var2val_fnc = NULL;

	c = Cmd_Argc();

	// 0  1 2    3
	// if e then c
	if (c < 4) {
		Com_Printf("Usage: if <expr> then <cmds> [else <cmds>]\n");
		return;
	}

	for (i = 2; i < c; i++) {
		if (!strcmp(Cmd_Argv(i), "then")) {
			then_pos = i; then_found = true; break;
		}
	}

	if (!then_found) {
		Com_Printf("if command: \"then\" not found\n");
		return;
	}

	for (i = 1; i < then_pos; i++) {
		clen = strlen(Cmd_Argv(i));
		expr_len += clen ? clen + 1 : 3; // we will take '' as a representation of an empty string
	}

	expr = (char *) Q_malloc(expr_len + 1);
	expr[0] = '\0';

	for (i = 1; i < then_pos; i++) {
		if (i > 1)
			strlcat(expr, " ", expr_len + 1);

		curarg = Cmd_Argv(i);

		if (*curarg)
			strlcat(expr, curarg, expr_len + 1);
		else
			strlcat(expr, "''", expr_len + 1);
	}

	error = Expr_Eval_Bool(expr, &pars_ex, &result);
	if (error != EXPR_EVAL_SUCCESS) {
		Com_Printf("Error in condition: %s (\"%s\")\n", Parser_Error_Description(error), expr);
		Q_free(expr);
		return;
	}

	Q_free(expr);

	then_pos++;	// skip "then"

	buf[0] = '\0';
	if (result)	// true case
	{
		for (i = then_pos; i < c; i++) {
			if (!else_found && !strcmp(Cmd_Argv(i), "else"))
				break;

			if (buf[0])
				strlcat (buf, " ", sizeof(buf));

			strlcat (buf, Cmd_Argv(i), sizeof(buf));
		}
	}
	else // result = false
	{
		for (i = then_pos; i < c; i++) {
			if (else_found) {
				if (buf[0])
					strlcat (buf, " ", sizeof(buf));
				strlcat (buf, Cmd_Argv(i), sizeof(buf));
			}
			if (!else_found && !strcmp(Cmd_Argv(i), "else")) else_found = true;
		}
	}

	strlcat (buf, "\n", sizeof(buf));
	Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main, buf);
}

void Cmd_If_Old (void)
{
	int	i, c;
	char *op, buf[1024] = {0};
	qbool result;

	if ((c = Cmd_Argc()) < 5) {
		Com_Printf ("Usage: if <expr1> <op> <expr2> <command> [else <command>]\n");
		return;
	}

	op = Cmd_Argv(2);
	if (!strcmp(op, "==") || !strcmp(op, "=") || !strcmp(op, "!=") || !strcmp(op, "<>")) {
		if (is_numeric(Cmd_Argv(1)) && is_numeric(Cmd_Argv(3)))
			result = Q_atof(Cmd_Argv(1)) == Q_atof(Cmd_Argv(3));
		else
			result = !strcmp(Cmd_Argv(1), Cmd_Argv(3));

		if (op[0] != '=')
			result = !result;
	} else if (!strcmp(op, ">")) {
		result = Q_atof(Cmd_Argv(1)) > Q_atof(Cmd_Argv(3));
	} else if (!strcmp(op, "<")) {
		result = Q_atof(Cmd_Argv(1)) < Q_atof(Cmd_Argv(3));
	} else if (!strcmp(op, ">=")) {
		result = Q_atof(Cmd_Argv(1)) >= Q_atof(Cmd_Argv(3));
	} else if (!strcmp(op, "<=")) {
		result = Q_atof(Cmd_Argv(1)) <= Q_atof(Cmd_Argv(3));

	} else if (!strcmp(op, "isin")) {
		result = (strstr(Cmd_Argv(3), Cmd_Argv(1)) ? 1 : 0);
	} else if (!strcmp(op, "!isin")) {
		result = (strstr(Cmd_Argv(3), Cmd_Argv(1)) ? 0 : 1);

	} else if (!strcmp(op, "=~") || !strcmp(op, "!~")) {
		pcre2_code       *regexp;
		int              error;
		PCRE2_SIZE       error_offset;
		pcre2_match_data *match_data = NULL;
		int              rc;

		regexp = pcre2_compile ((PCRE2_SPTR)Cmd_Argv(3), PCRE2_ZERO_TERMINATED, 0, &error, &error_offset, NULL);
		if (!regexp) {
			PCRE2_UCHAR error_str[256];
			pcre2_get_error_message(error, error_str, sizeof(error_str));
			Com_Printf ("Error in regexp: %s\n", error_str);
			return;
		}
		match_data = pcre2_match_data_create_from_pattern(regexp, NULL);
		rc = pcre2_match (regexp, (PCRE2_SPTR)Cmd_Argv(1), strlen(Cmd_Argv(1)),
		                0, 0, match_data, NULL);
		if (rc >= 0) {
#ifndef SERVERONLY
			PCRE2_SIZE *offsets = pcre2_get_ovector_pointer(match_data);
			Re_Trigger_Copy_Subpatterns (Cmd_Argv(1), offsets, min(rc, 10), re_sub);
#endif
			result = true;
		} else
			result = false;

		if (op[0] != '=')
			result = !result;

		pcre2_match_data_free (match_data);
		pcre2_code_free (regexp);
	} else {
		Com_Printf ("unknown operator: %s\n", op);
		Com_Printf ("valid operators are ==, =, !=, <>, >, <, >=, <=, isin, !isin, =~, !~\n");
		return;
	}

	if (result)	{
		for (i = 4; i < c; i++) {
			if ((i == 4) && !strcasecmp(Cmd_Argv(i), "then"))
				continue;
			if (!strcasecmp(Cmd_Argv(i), "else"))
				break;
			if (buf[0])
				strlcat (buf, " ", sizeof (buf) - strlen (buf) - 1);

			strlcat (buf, Cmd_Argv(i), sizeof (buf) - strlen (buf) - 1);
		}
	} else {
		for (i = 4; i < c ; i++) {
			if (!strcasecmp(Cmd_Argv(i), "else"))
				break;
		}
		if (i == c)
			return;
		for (i++; i < c; i++) {
			if (buf[0])
				strlcat (buf, " ", sizeof (buf) - strlen (buf) - 1);

			strlcat (buf, Cmd_Argv(i), sizeof (buf) - strlen (buf) - 1);
		}
	}

	strlcat (buf, "\n", sizeof (buf) - strlen (buf));
	Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main, buf);
}

void Cmd_If_f(void) {
#ifndef SERVERONLY
	if (Rulesets_RestrictIf()) {
		Com_Printf("The use of if is not allowed\n");
		return;
	}
#endif
	if (Cmd_Argc() > 2 && Cmd_Argv(1)[0] == '(')
		 // new "if" requires parentheses around the condition
		 // while the original "if" wouldn't work with these so it's safe
		 // to presume noone used it there
		 Cmd_If_New();
	else Cmd_If_Old();
}

void Cmd_If_Exists_f(void)
{
	int	argc;
	char	*type;
	char	*name;
	qbool	exists;
	qbool	iscvar, isalias;
#ifndef SERVERONLY
	qbool	istrigger, ishud;

	if (Rulesets_RestrictIf()) {
		Com_Printf("The use of if_exists is not allowed\n");
		return;
	}
#endif

	argc = Cmd_Argc();
	if ( argc < 4 || argc > 5) {
		Com_Printf ("if_exists <type> <name> <cmd1> [<cmd2>] - conditional execution\n");
		return;
	}

	type = Cmd_Argv(1);
	name = Cmd_Argv(2);
	if ( ( (iscvar = !strcmp(type, "cvar")) && Cvar_Find(name) )			||
	        ( (isalias = !strcmp(type, "alias")) && Cmd_FindAlias (name) )
#ifndef SERVERONLY
	        || ( (istrigger = !strcmp(type, "trigger")) && CL_FindReTrigger (name) )	||
	        ( (ishud = !strcmp(type, "hud")) && Hud_ElementExists (name) )
#endif
	   )
		exists = true;
	else {
		exists = false;
#ifdef SERVERONLY
		if (!(iscvar || isalias)) {
			Com_Printf("if_exists: <type> can be cvar or alias\n");
			return;
		}
#else
		if (!(iscvar || isalias || istrigger || ishud)) {
			Com_Printf("if_exists: <type> can be cvar, alias, trigger, hud\n");
			return;
		}
#endif
	}

	if (exists) {
		Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main,"\n");
		Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main,Cmd_Argv(3));
	} else if (argc == 5) {
		Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main,"\n");
		Cbuf_InsertTextEx (cbuf_current ? cbuf_current : &cbuf_main,Cmd_Argv(4));
	} else
		return;
}

void Cmd_Eval_f(void)
{
	int errn;
	expr_val value;

	if (Cmd_Argc() != 2) {
		Com_Printf("Usage: eval <expression>\n"
			"Prints the value of given expression after evaluation in the internal parser\n");
		return;
	}

	value = Expr_Eval(Cmd_Argv(1), NULL, &errn);

	if (errn != EXPR_EVAL_SUCCESS)
	{
		Com_Printf("Error occured: %s\n", Parser_Error_Description(errn));
		return;
	}
	else
	{
		switch (value.type) {
		case ET_INT:  Com_Printf("Result: %i (integer)\n", value.i_val); break;
		case ET_DBL:  Com_Printf("Result: %f (double)\n",  value.d_val); break;
		case ET_BOOL: Com_Printf("Result: %s (bool)\n", value.b_val ? "true" : "false"); break;
		case ET_STR:  Com_Printf("Result: (string)\n\"%s\"\n", value.s_val); Q_free(value.s_val); break;
		default:      Com_Printf("Error: Unknown value type\n"); break;
		}
	}
}

// QW262 -->
static qbool do_in(char *buf, char *orig, char *str, int options)
{
	if ((options & 2) && strstr(orig, str))
		return false;

	if (options & 1) { // buf size is 1024 both in Cmd_Alias_In_f and Cmd_Cvar_In_f
		strlcpy(buf, orig, 1024);
		strlcat(buf, str, 1024);
	} else {
		strlcpy(buf, str, 1024);
		strlcat(buf, orig, 1024);
	}
	return true;
}

static qbool do_out(char *orig, char *str, int options)
{
	char	*p;
	int		len = strlen(str);

	if (!(p=strstr(orig, str)))
		return false;

	if (!(options & 1))
		memmove(p, p+len, strlen(p)+1);
	return true;
}

void Cmd_Alias_In_f (void)
{
	cmd_alias_t	*alias;
	cvar_t		*var;
	char		buf[1024];
	char		*alias_name;
	int			options;

	if (Cmd_Argc() < 3 || Cmd_Argc() > 4) {
		Com_Printf ("alias_in <alias> <cvar> [<options>]\n");
		return;
	}

	alias_name = Cmd_Argv(1);
	alias = Cmd_FindAlias(alias_name);
	options = atoi(Cmd_Argv(3));

	if (!alias) {
		if ((options & 8)) {
			alias = Cmd_AliasCreate(alias_name);
			if (!alias)
				return;
			alias->value = Q_strdup("");
		} else {
			Com_Printf ("alias_in: unknown alias \"%s\"\n", alias_name);
			return;
		}
	}

	var = Cvar_Find(Cmd_Argv(2));
	if (!var || Cvar_HiddenFromServer(var)) {
		Com_Printf ("alias_in: unknown cvar \"%s\"\n", Cmd_Argv(2));
		return;
	}

	if (!do_in (buf, alias->value, var->string, options)) {
		if (options & 4)
			Com_Printf ("alias_in: already inserted\n");
		return;
	}

	Q_free(alias->value);
	alias->value = Q_strdup(buf);
	if (strchr(buf, '%'))
		alias->flags |= ALIAS_HAS_PARAMETERS;
}

void Cmd_Alias_Out_f (void)
{
	cmd_alias_t	*alias;
	cvar_t		*var;
	int			options;

	if (Cmd_Argc() < 3 || Cmd_Argc() > 4) {
		Com_Printf ("alias_out <alias> <cvar> [options]\n");
		return;
	}

	options = atoi(Cmd_Argv(3));

	alias = Cmd_FindAlias(Cmd_Argv(1));
	if (!alias) {
		Com_Printf ("alias_out: unknown alias \"%s\"\n", Cmd_Argv(1));
		return;
	}

	var = Cvar_Find(Cmd_Argv(2));
	if (!var || Cvar_HiddenFromServer(var)) {
		Com_Printf ("alias_out: unknown cvar \"%s\"\n", Cmd_Argv(2));
		return;
	}

	if (!do_out (alias->value, var->string, options)) {
		if (!(options & 2))
			Com_Printf ("alias_out: not found\n");
		return;
	}
}

void Cmd_Cvar_In_f (void)
{
	cvar_t		*var1;
	cvar_t		*var2;
	char		buf[1024];
	char		*var_name;
	int			options;

	if (Cmd_Argc() < 3 || Cmd_Argc() > 4) {
		Com_Printf ("cvar_in <cvar1> <cvar2> [<options>]\n");
		return;
	}

	var_name = Cmd_Argv(1);
	options = atoi(Cmd_Argv(3));

	var1 = Cvar_Find(var_name);
	if (!var1) {
		if ((options & 8)) {
			var1 = Cvar_Create (var_name, "", 0);
		} else {
			Com_Printf ("cvar_in: unknown cvar \"%s\"\n", var_name);
			return;
		}
	}

	var2 = Cvar_Find(Cmd_Argv(2));
	if (!var2 || Cvar_HiddenFromServer(var2)) {
		Com_Printf ("cvar_in: unknown cvar \"%s\"\n", Cmd_Argv(2));
		return;
	}

	if (Cvar_BlockedFromServer(var1)) {
		return;
	}

	if (!do_in (buf, var1->string, var2->string, options)) {
		if (options & 4)
			Com_Printf ("cvar_in: already inserted\n");
		return;
	}

	Cvar_Set (var1, buf);
}

void Cmd_Cvar_Out_f (void)
{
	cvar_t		*var1;
	cvar_t		*var2;
	char		buf[1024];
	int			options;

	if (Cmd_Argc()<3 || Cmd_Argc()>4){
		Com_Printf ("cvar_out <cvar1> <cvar2> [<options>]\n");
		return;
	}

	options = atoi(Cmd_Argv(3));
	var1 = Cvar_Find(Cmd_Argv(1));
	if (!var1) {
		Com_Printf ("cvar_out: unknown cvar \"%s\"\n", Cmd_Argv(1));
		return;
	}

	var2 = Cvar_Find(Cmd_Argv(2));
	if (!var2 || Cvar_HiddenFromServer(var2)) {
		Com_Printf ("cvar_out: unknown cvar \"%s\"\n", Cmd_Argv(2));
		return;
	}

	if (Cvar_BlockedFromServer(var1)) {
		return;
	}

	strcpy (buf, var1->string);
	if (!do_out (buf, var2->string, options)) {
		if (!(options & 2))
			Com_Printf ("cvar_out: not found\n");
		return;
	}

	Cvar_Set (var1, buf);
}
// <-- QW262


void Cmd_Init (void)
{
	// register our commands
	Cmd_AddCommand ("exec", Cmd_Exec_f);
#ifndef SERVERONLY
	Cmd_AddCommand ("serverexec", Cmd_Exec_f);
#endif
	Cmd_AddCommand ("echo", Cmd_Echo_f);
	Cmd_AddCommand ("aliaslist", Cmd_AliasList_f);
#ifndef SERVERONLY
	Cmd_AddCommand ("aliasedit", Cmd_AliasEdit_f);
#endif
	Cmd_AddCommand ("alias", Cmd_Alias_f);
	Cmd_AddCommand ("tempalias", Cmd_Alias_f);
	Cmd_AddCommand ("viewalias", Cmd_Viewalias_f);
	Cmd_AddCommand ("unaliasall", Cmd_UnAliasAll_f);
	Cmd_AddCommand ("unalias", Cmd_UnAlias_f);
	Cmd_AddCommand ("unalias_re", Cmd_UnAlias_re_f);
	Cmd_AddCommand ("wait", Cmd_Wait_f);
	Cmd_AddCommand ("cmdlist", Cmd_CmdList_f);
	Cmd_AddCommand ("cmdlist_re", Cmd_CmdList_re_f);
	Cmd_AddCommand ("if", Cmd_If_f);
	Cmd_AddCommand ("if_exists", Cmd_If_Exists_f);
	Cmd_AddCommand ("eval", Cmd_Eval_f);
#ifndef SERVERONLY
	Cmd_AddCommand ("clipboard", Cmd_Clipboard_f);
#endif
// QW262 -->
	Cmd_AddCommand ("alias_in", Cmd_Alias_In_f);
	Cmd_AddCommand ("alias_out", Cmd_Alias_Out_f);
	Cmd_AddCommand ("cvar_in", Cmd_Cvar_In_f);
	Cmd_AddCommand ("cvar_out", Cmd_Cvar_Out_f);
// <-- QW262

	Cvar_Register(&cl_curlybraces);
	Cvar_Register(&cl_warnexec);
#ifndef SERVERONLY
	Cvar_Register(&cl_remote_capabilities);
	qsort(msgtrigger_commands,
	      sizeof(msgtrigger_commands)/sizeof(msgtrigger_commands[0]),
	      sizeof(msgtrigger_commands[0]),Commands_Compare_Func);
#endif
	Cvar_Register(&cl_allow_downloads);
	Cvar_Register(&cl_allow_uploads);

	Cmd_AddCommand ("macrolist", Cmd_MacroList_f);
}

void Cmd_Shutdown(void)
{
	int i;
	cmd_alias_t* alias;
	cmd_alias_t* next_alias;
	cmd_function_t* cmd;
	cmd_function_t* next_cmd;
	legacycmd_t* legacycmd;
	legacycmd_t* next_legacycmd;

	Sys_Printf("Cmd_Shutdown(aliases)\n");
	for (i = 0; i < sizeof(cmd_alias_hash) / sizeof(cmd_alias_hash[0]); ++i) {
		cmd_alias_hash[i] = NULL;
	}

	for (alias = cmd_alias; alias; alias = next_alias) {
		next_alias = alias->next;
		Q_free(alias->value);
		Q_free(alias);
	}
	cmd_alias = NULL;

	Sys_Printf("Cmd_Shutdown(functions)\n");
	for (cmd = cmd_functions; cmd; cmd = next_cmd) {
		next_cmd = cmd->next;

		if (cmd->zmalloced) {
			Q_free(cmd);
		}
	}
	cmd_functions = NULL;

	Sys_Printf("Cmd_Shutdown(legacy)\n");
	for (legacycmd = legacycmds; legacycmd; legacycmd = next_legacycmd) {
		next_legacycmd = legacycmd->next;
		Q_free(legacycmd);
	}
}
