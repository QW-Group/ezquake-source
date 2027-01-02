/*
Copyright (C) 1996-1997 Id Software, Inc.
Copyright (C) 2007-2015 ezQuake team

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

#include <errno.h>
#include <limits.h>
#include <time.h>
#include "quakedef.h"
#include "movie.h"
#include "menu_demo.h"
#include "qtv.h"
#include "gl_model.h"
#include "tr_types.h"
#include "teamplay.h"
#include "pmove.h"
#include "fs.h"
#include "hash.h"
#include "vfs.h"
#include "utils.h"
#include "crc.h"
#include "logging.h"
#include "version.h"
#include "demo_controls.h"
#include "demo_extension.h"
#include "mvd_utils.h"
#include "r_trace.h"
#include "r_part_script.h"
#include "sha3.h"
#include "menuqc.h"
#include "qwz.h"
#ifndef CLIENTONLY
#include "server.h"
#endif
#ifndef _WIN32
#include <sys/types.h>
#include <sys/wait.h>
#endif

/* FIXME Move these to a proper header file and included that */
void Cam_Unlock(void);

// TODO: Create states for demo_recording, demo_playback, and so on and put all related vars into these.
// Right now with global vars for everything is a mess. Also renaming some of the time vars to be less
// confusing is probably good. demotime, olddemotime, nextdemotime, prevtime...
/*
typedef struct demo_state_s
{
	float		olddemotime;
	float		nextdemotime;

	double		bufferingtime;

	sizebuf_t	democache;
	qbool		democache_available;

	qbool		qwz_unpacking;
	qbool		qwz_playback;
	qbool		qwz_packing;
	char		tempqwd_name[256];
} demo_state_t;
*/
double olddemotime, nextdemotime; // TODO: Put in a demo struct.

double bufferingtime; // if we stream from QTV, this is non zero when we trying fill our buffer

// playback buffer
vfsfile_t* playbackfile = NULL;           // The demo file used for playback.
float demo_time_length = 0;               // The length of the demo.

unsigned char stream_buffer[1024 * 256];  // Playback buffer (qtv only).
int     stream_buffer_cnt = 0;            // How many bytes we've have in playback buffer.
qbool   stream_buffer_eof = false;        // Have we reached the end of the playback buffer?

typedef enum {
	qwdtools_not_running,
	qwdtools_still_active,
	qwdtools_terminated_ok,
	qwdtools_terminated_unexpected,
	qwdtools_terminated_failure
} qwdtools_status_t;

typedef int (*qwz_fn_t)(const void *, size_t, qwz_buffer_t *);

static qbool CL_Demo_Compress(char* qwdname);
static void CL_DemoStartPlayback(const char* name);

static void		OnChange_demo_format(cvar_t*, char*, qbool*);
cvar_t			demo_format = {"demo_format", "qwd", 0, OnChange_demo_format};

static vfsfile_t *CL_Open_Demo_File(const char *name, qbool searchpaks, char **fullpath);
static void OnChange_demo_dir(cvar_t *var, char *string, qbool *cancel);
cvar_t demo_dir = {"demo_dir", "", CVAR_NOTFROMSERVER, OnChange_demo_dir};
cvar_t demo_benchmarkdumps = {"demo_benchmarkdumps", "1"};
cvar_t cl_startupdemo = {"cl_startupdemo", "", CVAR_NOTFROMSERVER};
cvar_t demo_jump_rewind = { "demo_jump_rewind", "-10" };
cvar_t cl_demo_qwd_delta = { "cl_demo_qwd_delta", "1" };
cvar_t demo_jump_skip_messages = { "demo_jump_skip_messages", "1" };

// Used to save track status when rewinding.
static vec3_t rewind_angle;
static vec3_t rewind_pos;
static double qtv_demospeed = 1;
static int rewind_spec_track = 0;

char Demos_Get_Trackname(void);
static void CL_DemoPlaybackInit(void);
void CL_ProcessUserInfo(int slot, player_info_t *player, char *key);

char *CL_DemoDirectory(void);
void CL_Demo_Jump_Status_Check (void);

//=============================================================================
//								DEMO WRITING
//=============================================================================

static FILE *recordfile = NULL;		// File used for recording demos. // TODO: Put in a demo struct.
static float playback_recordtime;	// Time when in demo playback and recording. // TODO: Put in a demo struct.

#define DEMORECORDTIME	((float) (cls.demoplayback ? playback_recordtime : cls.realtime))
#define DEMOCACHE_MINSIZE	(2 * 1024 * 1024)
#define DEMOCACHE_FLUSHSIZE	(1024 * 1024)

static sizebuf_t democache; // TODO: Put in a demo struct.
static qbool democache_available = false;	// Has the user opted to use a demo cache? // TODO: Put in a demo struct.

//
// Opens a demo for writing.
//
static qbool CL_Demo_Open(char *name)
{
	// Clear the demo cache and open the demo file for writing.
	if (democache_available)
		SZ_Clear(&democache);
	recordfile = fopen (name, "wb");
	return recordfile ? true : false;
}

//
// Closes a demo.
//
static void CL_Demo_Close(void)
{
	// Flush the demo cache and close the demo file.
	if (democache_available)
		fwrite(democache.data, democache.cursize, 1, recordfile);
	fclose(recordfile);
	recordfile = NULL;
}

//
// Writes a chunk of data to the currently opened demo record file.
//
static void CL_Demo_Write(const void *data, int size)
{
	if (democache_available)
	{
		//
		// Write to the demo cache.
		//
		if (size > democache.maxsize)
		{
			// The size of the data to be written is bigger than the demo cache, fatal error.
			Sys_Error("CL_Demo_Write: size > democache.maxsize");
		}
		else if (size > democache.maxsize - democache.cursize)
		{
			//
			// Flushes part of the demo cache (enough to fit the new data) if it has been overflowed.
			//
			int overflow_size = size - (democache.maxsize - democache.cursize);

			Com_Printf("Warning: democache overflow...flushing\n");

			if (overflow_size <= DEMOCACHE_FLUSHSIZE)
				overflow_size = min(DEMOCACHE_FLUSHSIZE, democache.cursize);

			// Write as much data as overflowed from the current
			// contents of the demo cache to the demo file.
			fwrite(democache.data, overflow_size, 1, recordfile);

			// Shift the cache contents (remove what was just written).
			memmove(democache.data, democache.data + overflow_size, democache.cursize - overflow_size);
			democache.cursize -= overflow_size;

			// Write the new data to the demo cache.
			SZ_Write(&democache, data, size);
		}
		else
		{
			// Write to the demo cache.
			SZ_Write(&democache, data, size);
		}
	}
	else
	{
		//
		// Write directly to the file.
		//
		fwrite (data, size, 1, recordfile);
	}
}

//
// Writes a user cmd to the open demo file.
//
void CL_WriteDemoCmd (usercmd_t *pcmd)
{
	int i;
	float fl, t[3];
	byte c;
	usercmd_t cmd;

	// Write the current time.
	fl = LittleFloat(DEMORECORDTIME);
	CL_Demo_Write(&fl, sizeof(fl));

	// Write the message type. A user cmd (movement and such).
	c = dem_cmd;
	CL_Demo_Write(&c, sizeof(c));

	// Correct for byte order, bytes don't matter.
	cmd = *pcmd;

	// Convert the movement angles / vectors to the correct byte order.
	for (i = 0; i < 3; i++)
		cmd.angles[i] = LittleFloat(cmd.angles[i]);
	cmd.forwardmove = LittleShort(cmd.forwardmove);
	cmd.sidemove    = LittleShort(cmd.sidemove);
	cmd.upmove      = LittleShort(cmd.upmove);

	// Write the actual user command to the demo.
	CL_Demo_Write(&cmd, sizeof(cmd));

	// Write the view angles with the correct byte order.
	t[0] = LittleFloat (cl.viewangles[0]);
	t[1] = LittleFloat (cl.viewangles[1]);
	t[2] = LittleFloat (cl.viewangles[2]);
	CL_Demo_Write(t, sizeof(t));
}

//
// Dumps the current net message, prefixed by the length and view angles
//
void CL_WriteDemoMessage (sizebuf_t *msg)
{
	int len;
	float fl;
	byte c;

	// Write time of cmd.
	fl = LittleFloat(DEMORECORDTIME);
	CL_Demo_Write(&fl, sizeof(fl));

	// Write the message type. Net message.
	c = dem_read;
	CL_Demo_Write(&c, sizeof(c));

	// Write the length of the data.
	len = LittleLong (msg->cursize);
	CL_Demo_Write(&len, 4);

	// Write the data.
	CL_Demo_Write(msg->data, msg->cursize);

	// Request pings from the net chan if the user has set it.
    {
        extern void Request_Pings(void);
        extern cvar_t demo_getpings;

        if (demo_getpings.value)
            Request_Pings();
    }
}


//
// Writes the entities list to a demo.
//
void CL_WriteDemoEntities (void)
{
	int ent_index, ent_total;
	entity_state_t *ent;
	
	// Write the ID byte for a delta entity operation to the demo.
	MSG_WriteByte (&cls.demomessage, svc_packetentities);

	// Get the entities list from the frame.
	ent = cl.frames[cls.netchan.incoming_sequence & UPDATE_MASK].packet_entities.entities;
	ent_total = cl.frames[cls.netchan.incoming_sequence & UPDATE_MASK].packet_entities.num_entities;

	// Write all the entity changes since last packet entity message.
	for (ent_index = 0; ent_index < ent_total; ent_index++, ent++) {
		MSG_WriteDeltaEntity(&cl_entities[ent->number].baseline, ent, &cls.demomessage, true, MSG_DELTA_ENTITY,
			cls.fteprotocolextensions, cls.mvdprotocolextensions1);
	}

	// End of packetentities.
	MSG_WriteShort (&cls.demomessage, 0);
}

//
// Writes a startup demo message to the demo being recorded.
//
static void CL_WriteStartupDemoMessage (sizebuf_t *msg, int seq)
{
	int len, i;
	float fl;
	byte c;

	// Don't write, we're not recording.
	if (!cls.demorecording)
		return;

	// Write the time.
	fl = LittleFloat(DEMORECORDTIME);
	CL_Demo_Write(&fl, sizeof(fl));

	// Message type = net message.
	c = dem_read;
	CL_Demo_Write(&c, sizeof(c));

	// Write the length of the message.
	len = LittleLong (msg->cursize + 8);
	CL_Demo_Write(&len, 4);

	// Write the sequence number twice. Why?
	i = LittleLong(seq);
	CL_Demo_Write(&i, 4);
	CL_Demo_Write(&i, 4);

	// Write the actual message data to the demo.
	CL_Demo_Write(msg->data, msg->cursize);
}

//
// Writes a set demo message. The outgoing / incoming sequence at the start of the demo.
// This is only written once at startup.
//
void CL_WriteSetDemoMessage (void)
{
	int len;
	float fl;
	byte c;

	// We're not recording.
	if (!cls.demorecording)
		return;

	// Write the demo time.
	fl = LittleFloat(DEMORECORDTIME);
	CL_Demo_Write(&fl, sizeof(fl));

	// Write the message type.
	c = dem_set;
	CL_Demo_Write(&c, sizeof(c));

	// Write the outgoing / incoming sequence.
	len = LittleLong(cls.netchan.outgoing_sequence);
	CL_Demo_Write(&len, 4);
	len = LittleLong(cls.netchan.incoming_sequence);
	CL_Demo_Write(&len, 4);
}

// FIXME: same as in sv_user.c. Move to common.c?
static char *TrimModelName (const char *full)
{
	static char shortn[MAX_QPATH];
	int len;

	if (!strncmp(full, "progs/", 6) && !strchr(full + 6, '/'))
		strlcpy (shortn, full + 6, sizeof(shortn));		// strip progs/
	else
		strlcpy (shortn, full, sizeof(shortn));

	len = strlen(shortn);
	if (len > 4 && !strcmp(shortn + len - 4, ".mdl")
		&& strchr(shortn, '.') == shortn + len - 4)
	{	// strip .mdl
		shortn[len - 4] = '\0';
	}

	return shortn;
}

/* QWD and MVD startup records must retain extended ambient sound IDs. */
static void CL_WriteStaticSound(sizebuf_t *msg, const static_sound_t *ss)
{
	int i;

	if (ss->sound_num > 255) {
		MSG_WriteByte(msg, svc_fte_spawnstaticsound2);
		MSG_WriteByte(msg, STATIC_SOUND_LARGEINDEX);
	}
	else {
		MSG_WriteByte(msg, svc_spawnstaticsound);
	}
	for (i = 0; i < 3; ++i) {
		MSG_WriteCoord(msg, ss->org[i]);
	}
	if (ss->sound_num > 255) {
		MSG_WriteShort(msg, ss->sound_num);
	}
	else {
		MSG_WriteByte(msg, ss->sound_num);
	}
	MSG_WriteByte(msg, ss->vol);
	MSG_WriteByte(msg, ss->atten);
}

void CL_WriteServerdata (sizebuf_t *msg)
{
	int ignore_extensions;

	MSG_WriteByte (msg, svc_serverdata);

	// Maintain demo compatibility.
	ignore_extensions = 0;
#ifdef FTE_PEXT_CHUNKEDDOWNLOADS
	// this is OK, since download data skipped anyway
	ignore_extensions |= FTE_PEXT_CHUNKEDDOWNLOADS;
#endif
#ifdef FTE_PEXT_256PACKETENTITIES
	// this is probably OK, since engine should ignore more than 64 entities if not supported.
	ignore_extensions |= FTE_PEXT_256PACKETENTITIES;
#endif

	#ifdef PROTOCOL_VERSION_FTE
	if (cls.fteprotocolextensions &~ ignore_extensions)
	{
		MSG_WriteLong (msg, PROTOCOL_VERSION_FTE);
		MSG_WriteLong (msg, cls.fteprotocolextensions);
	}
	#endif // PROTOCOL_VERSION_FTE

	// Maintain demo pseudo-compatibility,
	ignore_extensions = 0;

	#ifdef PROTOCOL_VERSION_FTE2
	if (cls.fteprotocolextensions2 & ~ignore_extensions)
	{
		MSG_WriteLong (msg, PROTOCOL_VERSION_FTE2);
		MSG_WriteLong (msg, cls.fteprotocolextensions2);
	}
	#endif // PROTOCOL_VERSION_FTE2

	// Maintain demo pseudo-compatibility,
	ignore_extensions = 0;

#ifdef PROTOCOL_VERSION_MVD1
	if (cls.mvdprotocolextensions1 & ~ignore_extensions)
	{
		MSG_WriteLong (msg, PROTOCOL_VERSION_MVD1);
		MSG_WriteLong (msg, cls.mvdprotocolextensions1);
	}
#endif // PROTOCOL_VERSION_MVD1

	MSG_WriteLong (msg, PROTOCOL_VERSION);
	MSG_WriteLong (msg, cl.servercount);
	MSG_WriteString (msg, cls.gamedirfile);

	// Write if we're a spectator or not.
	if (cl.spectator)
		MSG_WriteByte (msg, cl.playernum | 128);
	else
		MSG_WriteByte (msg, cl.playernum);

	// Send full levelname.
	MSG_WriteString (msg, cl.levelname);

	// Send the movevars.
	MSG_WriteFloat(msg, movevars.gravity);
	MSG_WriteFloat(msg, movevars.stopspeed);
	MSG_WriteFloat(msg, cl.maxspeed);
	MSG_WriteFloat(msg, movevars.spectatormaxspeed);
	MSG_WriteFloat(msg, movevars.accelerate);
	MSG_WriteFloat(msg, movevars.airaccelerate);
	MSG_WriteFloat(msg, movevars.wateraccelerate);
	MSG_WriteFloat(msg, movevars.friction);
	MSG_WriteFloat(msg, movevars.waterfriction);
	MSG_WriteFloat(msg, cl.entgravity);
}

/* Adapt the client-owned names to the shared signon/demo chunk encoder. */
static int CL_WriteSoundListChunk(sizebuf_t *buf, int cursor)
{
	char *sounds[MAX_SOUNDS];
	int count = 0, next;

	while (count + 1 < MAX_SOUNDS && cl.sound_name[count + 1][0]) {
		++count;
		sounds[count] = cl.sound_name[count];
	}
	if (!MSG_WriteSoundListChunk(buf, sounds, count, cursor, MAX_MSGLEN / 2, &next)) {
		Host_Error("Unable to write demo soundlist chunk");
	}
	return next;
}

static qbool CL_WriteDemoSpawnDelta(sizebuf_t *buf, int command, entity_state_t *state)
{
	msg_delta_mode_t mode = command == svc_fte_spawnstatic2 ? MSG_DELTA_STATIC : MSG_DELTA_ENTITY;
	int start = buf->cursize;

	if (!(cls.fteprotocolextensions & FTE_PEXT_SPAWNSTATIC2)) {
		return false;
	}

	MSG_WriteByte(buf, command);
	MSG_WriteDeltaEntity(&null_entity_state, state, buf, true, mode, cls.fteprotocolextensions, cls.mvdprotocolextensions1);
	// Missing extensions can make the encoder skip the entity. Undo the command too.
	if (buf->cursize == start + 1) {
		buf->cursize = start;
		return false;
	}
	return true;
}

static void CL_WriteDemoStaticEntity(sizebuf_t *buf, const entity_t *ent, int modelindex, int index)
{
	int j;
	qbool has_alpha;
	qbool colourmod = false;

	if (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) {
		const rd_entity_state_t *raw = CL_RD_Static(index);
		if (!raw) {
			Host_Error("Missing RD static startup state");
		}
		MSG_WriteByte(buf, svc_fte_spawnstatic2);
		if (!MSG_RD_WriteBaseline(buf, raw, false, (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0))
			Host_Error("RD static startup record does not fit");
		return;
	}

#ifdef FTE_PEXT_COLOURMOD
	colourmod = (cls.fteprotocolextensions & FTE_PEXT_COLOURMOD) && (ent->renderfx & RF_FORCECOLOURMOD);
#endif
	has_alpha = ent->alpha != 0 || (ent->renderfx & RF_ZEROALPHA);
	if (modelindex > 255 || has_alpha || colourmod) {
		entity_state_t to = null_entity_state;
		to.modelindex = modelindex;
		to.frame = ent->frame;
		to.skinnum = ent->skinnum;
		// Invert CL_SetEntityAlpha, leaving unset alpha at the spawn default.
		if (has_alpha) {
			to.trans = Q_rint(ent->alpha * 254.0f);
		}
#ifdef FTE_PEXT_COLOURMOD
		if (colourmod) {
			for (j = 0; j < 3; ++j) {
				to.colourmod[j] = Q_rint(ent->r_modelcolor[j] * 32);
			}
		}
#endif
		VectorCopy(ent->origin, to.origin);
		VectorCopy(ent->angles, to.angles);
		if (CL_WriteDemoSpawnDelta(buf, svc_fte_spawnstatic2, &to) || modelindex > 255) {
			return;
		}
	}

	MSG_WriteByte(buf, svc_spawnstatic);
	MSG_WriteByte(buf, modelindex);
	MSG_WriteByte(buf, ent->frame);
	MSG_WriteByte(buf, 0);
	MSG_WriteByte(buf, ent->skinnum);
	for (j = 0; j < 3; j++) {
		MSG_WriteCoord(buf, ent->origin[j]);
		MSG_WriteAngle(buf, ent->angles[j]);
	}
}

static qbool CL_HasDemoBaseline(int entity, const entity_state_t *state)
{
	entity_state_t empty;

	if (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) {
		return CL_RD_Baseline(entity) != NULL;
	}

	// CL_ClearState sets the entity number even for unused baselines.
	memcpy(&empty, &null_entity_state, sizeof(empty));
	empty.number = state->number;
	return memcmp(state, &empty, sizeof(empty)) != 0;
}

static void CL_WriteDemoBaseline(sizebuf_t *buf, int entity, const entity_state_t *state)
{
	int j;
	qbool has_alpha = false, colourmod = false;

	if (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) {
		const rd_client_entity_t *raw = CL_RD_Baseline(entity);
		if (!raw) {
			return;
		}
		MSG_WriteByte(buf, svc_fte_spawnbaseline2);
		if (!MSG_RD_WriteBaseline(buf, &raw->state, true, (cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0))
			Host_Error("RD baseline startup record does not fit");
		return;
	}

	if ((unsigned)state->modelindex >= MAX_MODELS)
		return;
	// Packet entities can inherit transparency and colour from the baseline.
#ifdef FTE_PEXT_TRANS
	has_alpha = (cls.fteprotocolextensions & FTE_PEXT_TRANS) && state->trans != null_entity_state.trans;
#endif
#ifdef FTE_PEXT_COLOURMOD
	colourmod = (cls.fteprotocolextensions & FTE_PEXT_COLOURMOD)
		&& !VectorCompare(state->colourmod, null_entity_state.colourmod);
#endif
	if (state->modelindex > 255 || has_alpha || colourmod) {
		entity_state_t to = *state;
		if (!entity) {
			return;
		}
		to.number = entity;
		if (CL_WriteDemoSpawnDelta(buf, svc_fte_spawnbaseline2, &to) || state->modelindex > 255) {
			return;
		}
	}

	MSG_WriteByte(buf, svc_spawnbaseline);
	MSG_WriteShort(buf, entity);
	MSG_WriteByte(buf, state->modelindex);
	MSG_WriteByte(buf, state->frame);
	MSG_WriteByte(buf, state->colormap);
	MSG_WriteByte(buf, state->skinnum);
	for (j = 0; j < 3; j++) {
		MSG_WriteCoord(buf, state->origin[j]);
		MSG_WriteAngle(buf, state->angles[j]);
	}
}

static void CL_WriteRecordMVDMessage(sizebuf_t *msg);

/* Emit accepted state locally; return the next synthetic QWD startup sequence. */
static int CL_WriteRDCurrentState(qbool mvd, int seq)
{
	byte data[MAX_MSGLEN * 2];
	sizebuf_t msg;
	int phase;
	qbool corrections = false;
	if (!CL_RD_Valid()) {
		Host_Error("No accepted RD state for demo startup");
	}
	/* Angle16 preserves precision. Plain-pitch records need an angle8 fixup,
	 * followed by predinfo-only restoration of transient movement fields. */
	for (phase = 0; phase < 3; ++phase) {
		int number = 1;
		qbool first = true;
		if (phase && !corrections) {
			break;
		}
		do {
			int start = number;
			SZ_Init(&msg, data, sizeof(data));
			MSG_WriteByte(&msg, svc_fte_updateentities);
			MSG_WriteFloat(&msg, CL_RD_Time(false));
			if (!phase && first) {
				MSG_RD_WriteRemove(&msg, 0);
			}
			first = false;
			msg.maxsize -= 2;
			for (; number < CL_MAX_EDICTS; ++number) {
				const rd_client_entity_t *entity = CL_RD_Entity(number, false);
				const rd_client_entity_t *baseline = CL_RD_Baseline(number);
				rd_entity_state_t nullstate;
				rd_delta_t delta = {0, 0};
				float pitch;
				qbool plain;
				if (!entity) {
					continue;
				}
				pitch = entity->state.angles[0] * -3;
				pitch = ((int)(pitch * 65536.0f / 360.0f) & 65535) * (360.0f / 65536.0f);
				plain = entity->viewangles[0] != pitch;
				if (phase && !plain) {
					continue;
				}
				if (!phase) {
					corrections |= plain;
					MSG_RD_InitState(&nullstate);
					delta = MSG_RD_SelectDelta(baseline ? &baseline->state : &nullstate, &entity->state, true);
					delta.fields |= UF_RESET | UF_ANGLESXZ | UF_ANGLESY | UF_PREDINFO;
				}
				else {
					delta.fields = phase == 1 ? UF_ANGLESXZ : UF_PREDINFO;
				}
				if (!MSG_RD_WriteEntity(&msg, &entity->state, delta,
										(cls.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0)) {
					break;
				}
			}
			if (number == start) {
				Host_Error("Invalid RD entity %d in demo startup", number);
				return seq;
			}
			msg.maxsize = sizeof(data);
			MSG_WriteShort(&msg, 0);
			if (mvd) {
				CL_WriteRecordMVDMessage(&msg);
			} else {
				CL_WriteStartupDemoMessage(&msg, seq++);
			}
		} while (number < CL_MAX_EDICTS);
	}
	return seq;
}

/* Write a startup message and clear the buffer; return the next QWD startup sequence. */
static int CL_WriteStartupMessage(sizebuf_t *buf, qbool mvd, int seq)
{
	if (mvd) {
		CL_WriteRecordMVDMessage(buf);
	}
	else {
		CL_WriteStartupDemoMessage(buf, seq++);
	}
	SZ_Clear(buf);
	return seq;
}

/* Write as svc_serverinfo each key that the fullserverinfo string first lacks or holds
 * with another value; return the next QWD startup sequence. */
static int CL_WriteStartupServerinfoKeys(sizebuf_t *buf, char *first, qbool mvd, int seq)
{
	char key[MAX_INFO_VALUE], value[MAX_INFO_VALUE];
	const char *s = cl.serverinfo;
	int size;

	while ((s = Info_NextPair(s, key, value))) {
		if (!strcmp(value, Info_ValueForKey(first, key))) {
			continue;
		}
		// a later copy of a key that the first copy hides must not replace it on playback
		if (strcmp(value, Info_ValueForKey(cl.serverinfo, key))) {
			continue;
		}
		size = 1 + (int)strlen(key) + 1 + (int)strlen(value) + 1;
		if (buf->cursize && buf->cursize + size > MAX_MSGLEN / 2) {
			seq = CL_WriteStartupMessage(buf, mvd, seq);
		}
		MSG_WriteByte(buf, svc_serverinfo);
		MSG_WriteString(buf, key);
		MSG_WriteString(buf, value);
	}
	if (buf->cursize) {
		seq = CL_WriteStartupMessage(buf, mvd, seq);
	}
	return seq;
}

//
// Write startup data to demo (called when demo started and cls.state == ca_active)
//
static void CL_WriteStartupData (void)
{
	sizebuf_t buf;
	char buf_data[MAX_MSGLEN * 2], *s;
	char first[MAX_FULLSERVERINFO_STRING];
	int n, i, j, seq = 1;
	entity_t *ent;
	const entity_state_t *es;
	player_info_t *player;

	//
	// Serverdata
	// Send the info about the new client to all connected clients.
	//

	// Init a buffer that we write to before writing to the file.
	SZ_Init (&buf, (byte *) buf_data, sizeof(buf_data));

	//
	// Send the serverdata.
	//
	CL_WriteServerdata (&buf);

	// Send music.
	MSG_WriteByte (&buf, svc_cdtrack);
	MSG_WriteByte (&buf, 0); // None in demos

	// Send server info string, cut to what older clients take.
	Info_PackString (cl.serverinfo, first, sizeof(first), SERVERINFO_PRIORITY);
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("fullserverinfo \"%s\"\n", first));

	// Flush the buffer to the demo file and then clear it.
	CL_WriteStartupDemoMessage (&buf, seq++);
	SZ_Clear (&buf);

	// Then the keys that did not fit.
	seq = CL_WriteStartupServerinfoKeys (&buf, first, false, seq);

	//
	// Write the soundlist.
	//
	n = 0;
	do {
		n = CL_WriteSoundListChunk(&buf, n);
		CL_WriteStartupDemoMessage(&buf, seq++);
		SZ_Clear(&buf);
	} while (n);

	// Vwep modellist
	if (cl.vwep_enabled && cl.vw_model_name[0][0]) 
	{
		// Send VWep precaches
		// pray we don't overflow
		char ss[1024] = "//vwep ";
		for (i = 0; i < MAX_VWEP_MODELS; i++) {
			s = cl.vw_model_name[i];
			if (!*s)
				break;
			if (i > 0)
				strlcat (ss, " ", sizeof(ss));
			strlcat (ss, TrimModelName(s), sizeof(ss));
		}
		strlcat (ss, "\n", sizeof(ss));
		if (strlen(ss) < sizeof(ss)-1)		// Didn't overflow?
		{
			MSG_WriteByte (&buf, svc_stufftext);
			MSG_WriteString (&buf, ss);
		}
	}
	// Don't bother flushing, the vwep list is not that large (I hope).

	//
	// Modellist.
	//
	MSG_WriteByte (&buf, svc_modellist);
	MSG_WriteByte (&buf, 0);

	// Loop through the models
	n = 0;
	while (n + 1 < MAX_MODELS && cl.model_name[n + 1][0])
	{
		s = cl.model_name[n + 1];
		// Write the model name to the buffer.
		MSG_WriteString (&buf, s);

		// If the buffer is half full, flush it.
		if (buf.cursize	> MAX_MSGLEN / 2 && (n & 0xff))
		{
			// End of partial model list.
			MSG_WriteByte (&buf, 0);

			// Write how many models we've written so far.
			MSG_WriteByte (&buf, n);

			// Flush the model list to the demo file and clear the buffer.
			CL_WriteStartupDemoMessage (&buf, seq++);
			SZ_Clear (&buf);

			// Start on a new partial model list and continue.
			if (n + 1 > 0xff) {
				MSG_WriteByte (&buf, svc_fte_modellistshort);
				MSG_WriteShort (&buf, n + 1);
			} else {
				MSG_WriteByte (&buf, svc_modellist);
				MSG_WriteByte (&buf, n + 1);
			}
		}
		n++;
	}

	// Flush the buffer if it's not empty.
	if (buf.cursize)
	{
		MSG_WriteByte (&buf, 0);
		MSG_WriteByte (&buf, 0);
		CL_WriteStartupDemoMessage (&buf, seq++);
		SZ_Clear (&buf);
	}

	//
	// Write static entities.
	//
	for (i = 0; i < cl.num_statics; i++)
	{
		// Get the next static entity.
		ent = cl_static_entities + i;

		// Find if the model is precached or not.
		for (j = 1; j < MAX_MODELS; j++)
		{
			if (ent->model == cl.model_precache[j])
				break;
		}

		CL_WriteDemoStaticEntity(&buf, ent, j == MAX_MODELS ? 0 : j, i);

		// Flush the buffer if it's half full.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteStartupDemoMessage (&buf, seq++);
			SZ_Clear (&buf);
		}
	}

	// spawnstaticsound
	for (i = 0; i < cl.num_static_sounds; i++) 
	{
		static_sound_t *ss = &cl.static_sounds[i];
		CL_WriteStaticSound(&buf, ss);

		if (buf.cursize > MAX_MSGLEN/2) 
		{
			CL_WriteStartupDemoMessage (&buf, seq++);
			SZ_Clear (&buf);
		}
	}

	//
	// Write entity baselines.
	//
	for (i = 0; i < CL_MAX_EDICTS; i++)
	{
		es = &cl_entities[i].baseline;
		if (CL_HasDemoBaseline(i, es))
		{
			CL_WriteDemoBaseline(&buf, i, es);

			// Flush to demo file if buffer is half full.
			if (buf.cursize > MAX_MSGLEN / 2)
			{
				CL_WriteStartupDemoMessage (&buf, seq++);
				SZ_Clear (&buf);
			}
		}
	}

	// Write spawn information into the clients console buffer.
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("cmd spawn %i 0\n", cl.servercount));

	// Flush buffer to demo file.
	if (buf.cursize)
	{
		CL_WriteStartupDemoMessage (&buf, seq++);
		SZ_Clear (&buf);
	}

	//
	// Send current status of all other players.
	//
	for (i = 0; i < MAX_CLIENTS; i++)
	{
		player = cl.players + i;

		// Frags.
		MSG_WriteByte (&buf, svc_updatefrags);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, player->frags);

		// Ping.
		MSG_WriteByte (&buf, svc_updateping);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, player->ping);

		// Packet loss.
		MSG_WriteByte (&buf, svc_updatepl);
		MSG_WriteByte (&buf, i);
		MSG_WriteByte (&buf, player->pl);

		// Entertime.
		MSG_WriteByte (&buf, svc_updateentertime);
		MSG_WriteByte (&buf, i);
		MSG_WriteFloat (&buf, cls.realtime - player->entertime);

		// User ID and user info.
		MSG_WriteByte (&buf, svc_updateuserinfo);
		MSG_WriteByte (&buf, i);
		MSG_WriteLong (&buf, player->userid);
		MSG_WriteString (&buf, player->userinfo);

		// Flush buffer to demo file.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteStartupDemoMessage (&buf, seq++);
			SZ_Clear (&buf);
		}
	}

	// Send all current light styles.
	for (i = 0; i < MAX_LIGHTSTYLES; i++)
	{
		// Don't send empty lightstyle strings.
		if (!cl_lightstyle[i].length)
			continue;

		MSG_WriteByte (&buf, svc_lightstyle);
		MSG_WriteByte (&buf, (char)i);
		MSG_WriteString (&buf, cl_lightstyle[i].map);
	}

	for (i = 0; i < MAX_CL_STATS; i++)
	{
		// No need to send zero values.
		if (!cl.stats[i])
			continue;

		// Write the current players user stats.
		if (cl.stats[i] >= 0 && cl.stats[i] <= 255)
		{
			MSG_WriteByte (&buf, svc_updatestat);
			MSG_WriteByte (&buf, i);
			MSG_WriteByte (&buf, cl.stats[i]);
		}
		else
		{
			MSG_WriteByte (&buf, svc_updatestatlong);
			MSG_WriteByte (&buf, i);
			MSG_WriteLong (&buf, cl.stats[i]);
		}

		// Flush buffer to demo file.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteStartupDemoMessage (&buf, seq++);
			SZ_Clear (&buf);
		}
	}

	// Get the client to check and download skins
	// when that is completed, a begin command will be issued.
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("skins\n"));

	CL_WriteStartupDemoMessage (&buf, seq++);

	if (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS)
		seq = CL_WriteRDCurrentState(false, seq);

	CL_WriteSetDemoMessage();

	for (i = 0; i < sizeof(cl.frames) / sizeof(cl.frames[0]); ++i) {
		cl.frames[i].in_qwd = false;
	}
}

//=========================================================
// MVD demo writing
//=========================================================

static FILE *mvdrecordfile = NULL;
static char mvddemoname[2 * MAX_OSPATH] = {0};

static void CL_MVD_DemoWrite (void *data, int len)
{
	if (!mvdrecordfile)
		return;

	fwrite(data, len, 1, mvdrecordfile);
}

// ====================
// CL_WriteRecordMVDMessage
// ====================
static void CL_WriteRecordMVDMessage (sizebuf_t *msg)
{
	int len;
	byte c;

	if (!cls.mvdrecording)
		return;

	if (!msg->cursize)
		return;

	c = 0;
	CL_MVD_DemoWrite (&c, sizeof(c));

	c = dem_all;
	CL_MVD_DemoWrite (&c, sizeof(c));

	len = LittleLong (msg->cursize);
	CL_MVD_DemoWrite (&len, 4);

	CL_MVD_DemoWrite (msg->data, msg->cursize);
}

// ====================
// CL_WriteRecordMVDStatsMessage
// ====================
static void CL_WriteRecordMVDStatsMessage (sizebuf_t *msg, int client)
{
	int len;
	byte c;

	if (!cls.mvdrecording)
		return;

	if (!msg->cursize)
		return;

	if (client < 0 || client >= MAX_CLIENTS)
		return;

	c = 0;
	CL_MVD_DemoWrite (&c, sizeof(c));

	c = dem_stats | (client << 3) ; // msg "type" and "to" incapsulated in one byte
	CL_MVD_DemoWrite (&c, sizeof(c));

	len = LittleLong (msg->cursize);
	CL_MVD_DemoWrite (&len, 4);

	CL_MVD_DemoWrite (msg->data, msg->cursize);
}

static qbool CL_BuildMVDPacketEntities(sizebuf_t *msg)
{
	const packet_entities_t *packet = &cl.frames[cls.netchan.incoming_sequence & UPDATE_MASK].packet_entities;
	int i;

	MSG_WriteByte(msg, svc_packetentities);
	for (i = 0; i < packet->num_entities; ++i) {
		// The encoder can revert a skipped entity to its baseline. Keep the playback frame intact.
		entity_state_t state = packet->entities[i];
		int start = msg->cursize;

		MSG_WriteDeltaEntity(&cl_entities[state.number].baseline, &state, msg, true, MSG_DELTA_ENTITY,
			cls.fteprotocolextensions, cls.mvdprotocolextensions1);
		if (msg->cursize == start || msg->cursize + 2 > MAX_MVD_SIZE) {
			return false;
		}
	}
	MSG_WriteShort(msg, 0);
	return true;
}

// TODO: Split this up?
static void CL_WriteMVDStartupData(sizebuf_t *entities)
{
	sizebuf_t	buf;
	unsigned char buf_data[MAX_MSGLEN * 4];
	char first[MAX_FULLSERVERINFO_STRING];
	player_info_t *player;
	const entity_state_t *es;
	entity_t *ent;
	int i, j, n;
	char *s;

	// Serverdata
	// send the info about the new client to all connected clients
	SZ_Init (&buf, buf_data, sizeof(buf_data));

	// send the serverdata

	MSG_WriteByte (&buf, svc_serverdata);

	#ifdef PROTOCOL_VERSION_FTE
	if (cls.fteprotocolextensions)
	{
		MSG_WriteLong (&buf, PROTOCOL_VERSION_FTE);
		MSG_WriteLong (&buf, cls.fteprotocolextensions);
	}
	#endif // PROTOCOL_VERSION_FTE

	#ifdef PROTOCOL_VERSION_FTE2
	if (cls.fteprotocolextensions2)
	{
		MSG_WriteLong (&buf, PROTOCOL_VERSION_FTE2);
		MSG_WriteLong (&buf, cls.fteprotocolextensions2);
	}
	#endif // PROTOCOL_VERSION_FTE2

	#ifdef PROTOCOL_VERSION_MVD1
	if (cls.mvdprotocolextensions1)
	{
		MSG_WriteLong (&buf, PROTOCOL_VERSION_MVD1);
		MSG_WriteLong (&buf, cls.mvdprotocolextensions1);
	}
	#endif // PROTOCOL_VERSION_MVD1

	MSG_WriteLong (&buf, PROTOCOL_VERSION);
	MSG_WriteLong (&buf, cl.servercount);

	//
	// Gamedir.
	//

	s = cls.gamedirfile; // FIXME: or do we need to take a look in serverinfo?
	if (!s[0])
		s = "qw"; // If empty use "qw" gamedir

	MSG_WriteString (&buf, s);

	MSG_WriteFloat (&buf, cls.demotime); // FIXME: not sure

	// Send full levelname.
	MSG_WriteString (&buf, cl.levelname);

	// Send the movevars.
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

	// Send music.
	MSG_WriteByte (&buf, svc_cdtrack);
	MSG_WriteByte (&buf, 0); // None in demos.

	// Send server info string, cut to what older clients take.
	Info_PackString (cl.serverinfo, first, sizeof(first), SERVERINFO_PRIORITY);
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("fullserverinfo \"%s\"\n", first));

	// Flush packet.
	CL_WriteRecordMVDMessage (&buf);
	SZ_Clear (&buf);

	// Then the keys that did not fit.
	CL_WriteStartupServerinfoKeys (&buf, first, true, 0);

	//
	// Soundlist.
	//
	n = 0;
	do {
		n = CL_WriteSoundListChunk(&buf, n);
		CL_WriteRecordMVDMessage(&buf);
		SZ_Clear(&buf);
	} while (n);

	//
	// Modellist.
	//
	MSG_WriteByte (&buf, svc_modellist);
	MSG_WriteByte (&buf, 0);

	n = 0;
	while (n + 1 < MAX_MODELS && cl.model_name[n+1][0])
	{
		s = cl.model_name[n+1];
		MSG_WriteString (&buf, s);
		if (buf.cursize > MAX_MSGLEN/2 && (n & 0xff))
		{
			MSG_WriteByte (&buf, 0);
			MSG_WriteByte (&buf, n);
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
			if (n + 1 > 0xff) {
				MSG_WriteByte (&buf, svc_fte_modellistshort);
				MSG_WriteShort (&buf, n + 1);
			} else {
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
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// Write static entities.
	//
	for (i = 0; i < cl.num_statics; i++)
	{
		// Get the next static entity.
		ent = cl_static_entities + i;

		// Find if the model is precached or not.
		for (j = 1; j < MAX_MODELS; j++)
		{
			if (ent->model == cl.model_precache[j])
				break;
		}

		CL_WriteDemoStaticEntity(&buf, ent, j == MAX_MODELS ? 0 : j, i);

		// Flush the buffer if it's half full.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// Write static sounds
	//
	for (i = 0; i < cl.num_static_sounds; i++)
	{
		static_sound_t *ss = &cl.static_sounds[i];
		CL_WriteStaticSound(&buf, ss);

		if (buf.cursize > MAX_MSGLEN/2)
		{
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// Write entity baselines.
	//
	for (i = 0; i < CL_MAX_EDICTS; i++)
	{
		es = &cl_entities[i].baseline;
		if (CL_HasDemoBaseline(i, es))
		{
			CL_WriteDemoBaseline(&buf, i, es);

			// Flush to demo file if buffer is half full.
			if (buf.cursize > MAX_MSGLEN / 2)
			{
				CL_WriteRecordMVDMessage (&buf);
				SZ_Clear (&buf);
			}
		}
	}

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// Send all current light styles.
	//
	for (i = 0; i < MAX_LIGHTSTYLES; i++)
	{
		// Don't send empty lightstyle strings.
		if (!cl_lightstyle[i].length)
			continue;

		MSG_WriteByte (&buf, svc_lightstyle);
		MSG_WriteByte (&buf, (char)i);
		MSG_WriteString (&buf, cl_lightstyle[i].map);

		// Flush to demo file if buffer is half full.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, va("cmd spawn %i 0\n", cl.servercount));

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// Send current status of all other players: frags, ping, pl, enter time, userinfo, player id.
	//
	for (i = 0; i < MAX_CLIENTS; i++)
	{
		player = cl.players + i;

		// Do NOT ignore spectators here, since we need at least userinfo.

		// Frags.
		MSG_WriteByte (&buf, svc_updatefrags);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, player->frags);

		// Ping.
		MSG_WriteByte (&buf, svc_updateping);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, player->ping);

		// Packet loss.
		MSG_WriteByte (&buf, svc_updatepl);
		MSG_WriteByte (&buf, i);
		MSG_WriteByte (&buf, player->pl);

		// Entertime.
		MSG_WriteByte (&buf, svc_updateentertime);
		MSG_WriteByte (&buf, i);
		MSG_WriteFloat (&buf, cls.realtime - player->entertime);

		// User ID and user info.
		MSG_WriteByte (&buf, svc_updateuserinfo);
		MSG_WriteByte (&buf, i);
		MSG_WriteLong (&buf, player->userid);
		MSG_WriteString (&buf, player->userinfo);

		// Flush buffer to demo file.
		if (buf.cursize > MAX_MSGLEN / 2)
		{
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	//
	// This set proper model, origin, angles etc for players.
	//
	for (i = 0; !(cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) && i < MAX_CLIENTS; i++)
	{
		vec3_t origin, angles;
		int j, flags;
		player_state_t *state;

		player = cl.players + i;

		state = cl.frames[cl.validsequence & UPDATE_MASK].playerstate + i;

		if (!player->name[0])
			continue;

		if (player->spectator)
			continue; // Ignore spectators.

		flags =   (DF_ORIGIN << 0) | (DF_ORIGIN << 1) | (DF_ORIGIN << 2)
				| (DF_ANGLES << 0) | (DF_ANGLES << 1) | (DF_ANGLES << 2)
				| DF_EFFECTS | DF_SKINNUM 
				| ((state->flags & PF_DEAD) ? DF_DEAD : 0)
				| ((state->flags & PF_GIB)  ? DF_GIB  : 0)
				| DF_WEAPONFRAME | DF_MODEL;

		VectorCopy(state->origin, origin);
		VectorCopy(state->viewangles, angles);

		MSG_WriteByte (&buf, svc_playerinfo);
		MSG_WriteByte (&buf, i);
		MSG_WriteShort (&buf, flags);

		MSG_WriteByte (&buf, state->frame);

		for (j = 0 ; j < 3 ; j++)
			if (flags & (DF_ORIGIN << j))
				MSG_WriteCoord (&buf, origin[j]);

		for (j = 0 ; j < 3 ; j++)
			if (flags & (DF_ANGLES << j))
				MSG_WriteAngle16 (&buf, angles[j]);

		if (flags & DF_MODEL)
			MSG_WriteByte (&buf, state->modelindex);

		if (flags & DF_SKINNUM)
			MSG_WriteByte (&buf, state->skinnum);

		if (flags & DF_EFFECTS)
			MSG_WriteByte (&buf, state->effects);

		if (flags & DF_WEAPONFRAME)
			MSG_WriteByte (&buf, state->weaponframe);

		if (buf.cursize > MAX_MSGLEN/2)
		{
			CL_WriteRecordMVDMessage (&buf);
			SZ_Clear (&buf);
		}
	}

	// we really need clear buffer before sending stats
	if (buf.cursize)
	{
		CL_WriteRecordMVDMessage (&buf);
		SZ_Clear (&buf);
	}

	// send stats
	for (i = 0; i < MAX_CLIENTS; i++)
	{
		int		*stats;
		int		j;

		player = cl.players + i;

		if (!player->name[0])
			continue;

		if (player->spectator)
			continue; // Ignore spectators.

		stats = cl.players[i].stats;

		for (j = 0; j < MAX_CL_STATS; j++)
		{
			if (stats[j] >= 0 && stats[j] <= 255)
			{
				MSG_WriteByte(&buf, svc_updatestat);
				MSG_WriteByte(&buf, j);
				MSG_WriteByte(&buf, stats[j]);
			}
			else
			{
				MSG_WriteByte(&buf, svc_updatestatlong);
				MSG_WriteByte(&buf, j);
				MSG_WriteLong(&buf, stats[j]);
			}
		}

		if (buf.cursize)
		{
			CL_WriteRecordMVDStatsMessage(&buf, i);
			SZ_Clear (&buf);
		}
	}

	// Above stats writing must clear buffer.
	if (buf.cursize)
	{
		Sys_Error("CL_WriteMVDStartupData: buf.cursize %d", buf.cursize);
	}

	// 
	// Send packetentities.
	//
	if (cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS) {
		CL_WriteRDCurrentState(true, 0);
	}
	else {
		CL_WriteRecordMVDMessage(entities);
	}

	// Get the client to check and download skins
	// when that is completed, a begin command will be issued.
	MSG_WriteByte (&buf, svc_stufftext);
	MSG_WriteString (&buf, "skins\n");

	CL_WriteRecordMVDMessage (&buf);

	// In MVD, dem_read inherits the last explicit recipient. If the first
	// copied record is dem_read, it would inherit dem_all from "skins" above.
	// Write an empty record to restore the recipient from the source stream.
	if (cls.mvdplayback && (cls.lasttype == dem_single || cls.lasttype == dem_stats || cls.lasttype == dem_multiple)) {
		SZ_Clear(&buf);
		MSG_WriteByte(&buf, 0); // No elapsed time.
		if (cls.lasttype == dem_multiple) {
			MSG_WriteByte(&buf, dem_multiple);
			MSG_WriteLong(&buf, cls.lastto);
		}
		else {
			MSG_WriteByte(&buf, cls.lasttype | (cls.lastto << 3));
		}
		MSG_WriteLong(&buf, 0); // No payload.
		CL_MVD_DemoWrite(buf.data, buf.cursize);
	}
}

// ==============
// Commands
// ==============

void CL_StopMvd_f(void)
{
	if (!cls.mvdrecording && !mvdrecordfile)
	{
		Com_Printf ("Not recording a demo\n");
		return;
	}

	if (mvdrecordfile)
	{
		sizebuf_t	buf;
		unsigned char buf_data[MAX_MSGLEN];

		SZ_Init (&buf, buf_data, sizeof(buf_data));

		// Print offensive message.
#ifdef EZ_MVD_SIGNOFF
		MSG_WriteByte(&buf, svc_print);
		MSG_WriteByte(&buf, 2);
		MSG_WriteString(&buf, EZ_MVD_SIGNOFF);
#endif

		// Add disconnect.
		MSG_WriteByte (&buf, svc_disconnect);
		MSG_WriteString (&buf, "EndOfDemo");

		CL_WriteRecordMVDMessage (&buf);

		fclose(mvdrecordfile);
		mvdrecordfile = NULL;

		Com_Printf ("Completed demo\n");
	}
	else
	{
		Com_Printf ("BUG: Demo alredy completed or something\n");
	}

	cls.mvdrecording = false;
}

void CL_RecordMvd_f(void)
{
	char nameext[MAX_OSPATH * 2], name[MAX_OSPATH * 2];

	switch(Cmd_Argc())
	{
		case 1:
		//
		// Just show if anything is being recorded.
		//
		{
			if (cls.mvdrecording)
				Com_Printf("Recording to %s\n", mvddemoname);
			else
				Com_Printf("Not recording\n");
			break;
		}
		case 2:
		//
		// Start recording to the specified demo name.
		//
		{
			byte data[MSG_BUF_SIZE];
			sizebuf_t entities;

			if (cls.state != ca_active && cls.state != ca_disconnected)
			{
				Com_Printf ("Cannot record whilst connecting\n");
				return;
			}

			// Check the full snapshot before stopping a recording or truncating the output file.
			// MSG_BUF_SIZE leaves room for the encoder's space check beyond MAX_MVD_SIZE.
			SZ_Init(&entities, data, sizeof(data));
			if (cls.state == ca_active && !(cls.fteprotocolextensions2 & FTE_PEXT2_REPLACEMENTDELTAS)
				&& !CL_BuildMVDPacketEntities(&entities)) {
				Com_Printf("Cannot record MVD: entity snapshot does not fit in one message\n");
				return;
			}

			// Stop any recording in progress.
			if (cls.mvdrecording)
				CL_StopMvd_f();

			// Make sure the filename doesn't contain any invalid characters.
			if (!Util_Is_Valid_Filename(Cmd_Argv(1)))
			{
				Com_Printf(Util_Invalid_Filename_Msg(Cmd_Argv(1)));
				return;
			}

			// Open the demo file for writing.
			strlcpy(nameext, Cmd_Argv(1), sizeof(nameext));
			COM_ForceExtensionEx (nameext, ".mvd", sizeof (nameext));

			// Get the path for the demo and try opening the file for writing.
			snprintf (name, sizeof(name), "%s/%s", CL_DemoDirectory(), nameext);

			mvdrecordfile = fopen(name, "wb");

			if (!mvdrecordfile)
			{
				Com_Printf ("Error: Couldn't record to %s. Make sure path exists.\n", name);
				return;
			}

			// Demo starting has begun.
			cls.mvdrecording = true;

			// Save the demoname for later use.
			strlcpy(mvddemoname, name, sizeof(mvddemoname));

			// If we're active, write startup data right away.
			if (cls.state == ca_active)
				CL_WriteMVDStartupData(&entities);

			Com_Printf ("Recording to %s\n", nameext);
			break;
		}
		default:
		{
			Com_Printf("Usage: %s [demoname]\n", Cmd_Argv(0));
			break;
		}
	}
}

//=============================================================================
//								DEMO READING
//=============================================================================

//
// Inits the demo playback buffer.
// If we do QTV demo playback, we read data ahead while parsing QTV connection headers,
// so we may have demo data in qtvrequestbuffer[], so we move data from qtvrequestbuffer[] to pb_buf[] with this function.
//
void CL_Demo_PB_Init(void *buf, int buflen)
{
	// The length of the buffer is out of bounds.
	if (FSMMAP_IsMemoryMapped(playbackfile)) {
		stream_buffer_cnt = 0;
		stream_buffer_eof = false;
	}
	else {
		if (buflen < 0 || (size_t)buflen > sizeof(stream_buffer)) {
			Sys_Error("CL_Demo_PB_Init: buflen out of bounds.");
		}

		// Copy the specified init data into the playback buffer.
		memcpy(stream_buffer, buf, buflen);

		// Reset any associated playback buffers.
		stream_buffer_cnt = buflen;
		stream_buffer_eof = false;
	}
}

static int CL_StreamRead(void* buf, int size, qbool peek)
{
	int need = max(0, min(stream_buffer_cnt, size));
	memcpy(buf, stream_buffer, need);

	if (!peek) {
		// We are not peeking, so move along buffer.
		stream_buffer_cnt -= need;
		memmove(stream_buffer, stream_buffer + need, stream_buffer_cnt);
	}

	return need;
}

//
// This is memory reading(not from file or socket), we just copy data from stream buffer to caller buffer,
// if we're not peeking we decrease move data along buffer so next packet is always at position 0
// If using a memory mapped file this is avoided and we just use standard READ/SEEK etc
//
int CL_Demo_Read(void *buf, int size, qbool peek)
{
	int need;

	// Size can't be negative.
	if (size < 0) {
		Host_Error("pb_read: size < 0");
	}

	if (FSMMAP_IsMemoryMapped(playbackfile)) {
		vfserrno_t err;
		int64_t pos = VFS_TELL(playbackfile);

		need = VFS_READ(playbackfile, buf, size, &err);

		if (peek && VFS_SEEK(playbackfile, pos, SEEK_SET)) {
			Host_Error("Could not restore demo position");
		}
	}
	else {
		need = CL_StreamRead(buf, size, peek);
	}

	if (need != size) {
		Host_Error("Unexpected end of demo");
	}

	/* Cuts copy consumed bytes from both mapped demos and buffered streams. */
	if (!peek && need > 0 && cls.mvdplayback && cls.mvdrecording) {
		CL_MVD_DemoWrite(buf, need);
	}

	return need;
}

// A saved QTV stream can contain EndOfDemo between maps. Look for the next
// signon without consuming the timing records or reading an appended ZIP as MVD.
qbool CL_DemoHasNextMap(void)
{
	int64_t pos = VFS_TELL(playbackfile);
	byte header[2], packet[MSG_BUF_SIZE];
	qbool found = false;

	while (VFS_ReadExact(playbackfile, header, sizeof(header))) {
		int type = header[1] & dem_mask;
		int size, offset = 0;

		if (type == dem_set) {
			if (VFS_SEEK(playbackfile, 8, SEEK_CUR)) { // Two sequence numbers.
				break;
			}
			continue;
		}
		if (type != dem_all && type != dem_read) {
			break;
		}
		if (!VFS_ReadExact(playbackfile, &size, sizeof(size))) {
			break;
		}
		size = LittleLong(size);
		if (size < 0 || size > (int)sizeof(packet) || !VFS_ReadExact(playbackfile, packet, size)) {
			break;
		}

		// FTE prefixes svc_serverdata with NUL-terminated metadata commands.
		while (offset < size && packet[offset] == svc_stufftext) {
			const byte *nul = memchr(packet + offset, 0, size - offset);

			if (!nul) {
				goto done;
			}
			offset = (int)(nul - packet) + 1;
		}
		// QTV messages and FTE's final player updates can follow EndOfDemo.
		// Only a new serverdata command with a protocol number starts a map.
		if (size - offset >= 5 && packet[offset] == svc_serverdata) {
			found = true;
			break;
		}
	}

done:
	return !VFS_SEEK(playbackfile, pos, SEEK_SET) && found;
}

// pb_ensure handles memory-mapped demos before reading the stream.
static int pb_raw_read(void *buf, int size)
{
	vfserrno_t err;
	int r = VFS_READ(playbackfile, buf, size, &err);

	// A zero-length read polls the socket without consuming data.
	stream_buffer_eof |= (size > 0 && !r && err == VFSERR_EOF);
	return r;
}

//
// Ensure we have enough data to parse, it not then return false.
// Function was introduced with QTV. If you read a demo from file and you run out of data
// that's critical, but when streaming an MVD using QTV and don't receive enough data from 
// the network it isn't critical, we just freeze the client for some time while filling
// the playback buffer.
//
qbool pb_ensure(void)
{
	// Try to fill the entire buffer with demo data.
	if (FSMMAP_IsMemoryMapped(playbackfile)) {
		return VFS_TELL(playbackfile) < VFS_GETLEN(playbackfile);
	}
	else {
		// Increase internal TCP buffer by faking a read to it.
		pb_raw_read(NULL, 0);

		// Show how much we've read.
		if (cl_shownet.value == 3) {
			Com_Printf(" %d", stream_buffer_cnt);
		}

		stream_buffer_cnt += pb_raw_read(stream_buffer + stream_buffer_cnt, max(0, (int)sizeof(stream_buffer) - stream_buffer_cnt));

		if (stream_buffer_cnt == (int)sizeof(stream_buffer) || stream_buffer_eof) {
			return true; // Return true if we have full buffer or get EOF.
		}

		// Probably not enough data in buffer, check do we have at least one message in buffer.
		if (cls.mvdplayback && stream_buffer_cnt) {
			// Only care if there's a single packet...
			if (ConsistantMVDData((unsigned char*)stream_buffer, stream_buffer_cnt, 1)) {
				return true;
			}
		}
	}

	// Set the buffering time if it hasn't been set already.
	if (cls.mvdplayback == QTV_PLAYBACK && !bufferingtime && !cls.qtv_donotbuffer)
	{
		double prebufferseconds = QTVPREBUFFERTIME;

		bufferingtime = Sys_DoubleTime() + prebufferseconds;

		if (developer.integer >= 2) {
			Com_DPrintf("&cF00" "qtv: not enough buffered, buffering for %.1fs\n" "&r", prebufferseconds); // print some annoying message
		}
	}

	return false;
}

//
// Peeks the demo time.
//
static double CL_PeekDemoTime(void)
{
	double demotime = 0.0;

	if (cls.mvdplayback)
	{
		byte mvd_time = 0; // Number of miliseconds since last frame. Can be between 0-255. MVD Only.

		// Peek inside, but don't read.
		// (Since it might not be time to continue reading in the demo
		// we want to be able to check this again later if that's the case).
		CL_Demo_Read(&mvd_time, sizeof(mvd_time), true);

		// Calculate the demo time.
		// (The time in an MVD is saved as a byte with number of miliseconds since the last cmd
		// so we need to multiply it by 0.001 to get it in seconds like normal quake time).
		demotime = cls.demopackettime + (mvd_time * 0.001);

		if ((cls.demotime - nextdemotime) > 0.001 && (nextdemotime != demotime))
		{
			olddemotime = nextdemotime;
			cls.netchan.incoming_sequence++;
			cls.netchan.incoming_acknowledged++;
			cls.netchan.frame_latency = 0;
			cls.netchan.last_received = cls.demotime; // Make timeout check happy.
			nextdemotime = demotime;
		}
	}
	else 
	{
		float floatTime;

		// Peek inside, but don't read.
		// (Since it might not be time to continue reading in the demo
		// we want to be able to check this again later if that's the case).
		CL_Demo_Read(&floatTime, sizeof(floatTime), true);
		demotime = LittleFloat(floatTime);

		if (demotime < cls.demotime)
		{
			olddemotime = nextdemotime;

			nextdemotime = demotime;
		}
	}

	return demotime;
}

//
// Consume the demo time.
//
static void CL_ConsumeDemoTime(void)
{
	if (cls.mvdplayback)
	{
		byte dummy_newtime;
		CL_Demo_Read(&dummy_newtime, sizeof(dummy_newtime), false);
	}
	else
	{
		float dummy_demotime;
		CL_Demo_Read(&dummy_demotime, sizeof(dummy_demotime), false);
	}
}

//
// Reads a dem_cmd message from an demo.
//
static void CL_DemoReadDemCmd(void)
{			
	// User cmd read.
	extern int cmdtime_msec;

	// Get which frame we should read the cmd into from the demo.
	int i = cls.netchan.outgoing_sequence & UPDATE_MASK;
	int s = cls.netchan.outgoing_sequence & NETWORK_STATS_MASK;
	int j;

	// Read the user cmd from the demo.
	usercmd_t *pcmd = &cl.frames[i].cmd;
	CL_Demo_Read(pcmd, sizeof(*pcmd), false);

	// Convert the angles/movement vectors into the correct byte order.
	for (j = 0; j < 3; j++)
		pcmd->angles[j] = LittleFloat(pcmd->angles[j]);
	pcmd->forwardmove = LittleShort(pcmd->forwardmove);
	pcmd->sidemove = LittleShort(pcmd->sidemove);
	pcmd->upmove = LittleShort(pcmd->upmove);
	cmdtime_msec += pcmd->msec;

	// Set the time time this cmd was sent and increase
	// how many net messages have been sent.
	cl.frames[i].senttime = cls.demopackettime;
	cl.frames[i].receivedtime = -1;		// We haven't gotten a reply yet.
	cl.frames[i].delta_sequence = cl.delta_sequence;
	network_stats[s].senttime = cls.realtime;
	network_stats[s].sentsize = sizeof(*pcmd) + 12; // complete lie, compared to the original
	cls.netchan.outgoing_sequence++;

	// Read the viewangles from the demo and convert them to correct byte order.
	CL_Demo_Read(cl.viewangles, 12, false);
	for (j = 0; j < 3; j++)
		cl.viewangles[j] = LittleFloat (cl.viewangles[j]);

	// Calculate the player fps based on the cmd.
	CL_CalcPlayerFPS(&cl.players[cl.playernum], pcmd->msec);

	// Try locking on to a player.
	if (cl.spectator)
		Cam_TryLock();

	// Write the demo to the record file if we're recording.
	if (cls.demorecording)
		CL_WriteDemoCmd(pcmd);
}

//
// Reads a dem_read message from a demo. Returns true if we should continue reading messages.
//
static qbool CL_DemoReadDemRead(void)
{
	// Read the size of next net message in the demo file
	// and convert it into the correct byte order.
	CL_Demo_Read(&net_message.cursize, 4, false);
	net_message.cursize = LittleLong(net_message.cursize);

	// The message was too big, stop playback.
	if (net_message.cursize > net_message.maxsize)
	{
		Com_DPrintf("CL_GetDemoMessage: net_message.cursize > net_message.maxsize");
		Host_EndGame();
		Host_Abort();
	}

	// Read the net message from the demo.
	CL_Demo_Read(net_message.data, net_message.cursize, false);

	// Skip over any dem_multiple packets sent to no-one
	if (cls.mvdplayback && cls.lasttype == dem_multiple && cls.lastto == 0) {
#ifdef MVD_PEXT1_HIDDEN_MESSAGES
		// Don't skip these if they're in parseable format
		if (cls.mvdprotocolextensions1 & MVD_PEXT1_HIDDEN_MESSAGES) {
			return false;
		}
#endif
		return true;
	}

	return false;
}

//
// Reads a dem_set message from a demo.
//
static void CL_DemoReadDemSet(void)
{
	int i;

	CL_Demo_Read(&i, sizeof(i), false);
	cls.netchan.outgoing_sequence = LittleLong(i);

	CL_Demo_Read(&i, sizeof(i), false);
	cls.netchan.incoming_sequence = LittleLong(i);

	if (cls.mvdplayback)
		cls.netchan.incoming_acknowledged = cls.netchan.incoming_sequence;
	else
		CL_WriteSetDemoMessage();
}

//
// Returns true if it's time to read the next message, false otherwise.
//
static qbool CL_DemoShouldWeReadNextMessage(double demotime)
{
	if (cls.timedemo)
	{
		// Timedemo playback, grab the next message as quickly as possible.

		if (cls.td_lastframe < 0)
		{
			// This is the first frame of the timedemo.
			cls.td_lastframe = demotime;
		}
		else if (demotime > cls.td_lastframe)
		{
			// We've already read this frame's message so skip it.
			cls.td_lastframe = demotime;
			return false;
		}

		// Did we just start the time demo?
		if (!cls.td_starttime && (cls.state == ca_active))
		{
			// Save the start time (real world time) and current frame number
			// so that we will know how long it took to go through it all
			// and calculate the framerate when it's done.
			cls.td_starttime = Sys_DoubleTime();
			cls.td_startframe = cls.framecount;
			R_TraceAPI("[timedemo] first-frame");
			MenuQC_Close(true);
			key_dest = key_game;
		}

		if (cls.timedemo == TIMEDEMO_CLASSIC || (cls.state != ca_active)) {
			// Warp - will render as many frames as there are in the demo
			cl.gametime += (demotime - cls.demotime);
			cls.demotime = demotime;
		}
		else if (nextdemotime >= demotime) {
			// No warping, fixed fps
			return true;
		}
		else {
			return false;
		}
	}
	else if (!(cl.paused & PAUSED_SERVER) && (cls.state == ca_active)) // Always grab until fully connected.
	{
		// Not paused and active.

		if (cls.mvdplayback)
		{
			if (nextdemotime < demotime)
			{
				return false; // Don't need another message yet.
			}
		}
		else
		{
			if (cls.demotime < demotime)
			{
				// Don't need another message yet.

				// Adjust the demotime to match what's read from file.
				if (cls.demotime + 1.0 < demotime)
					cls.demotime = demotime - 1.0;

				return false;
			}
		}
	}
	else
	{
		cls.demotime = demotime; // We're warping.
	}

	return true;
}

//
// When a demo is playing back, all NET_SendMessages are skipped, and NET_GetMessages are read from the demo file.
// Whenever cl.time gets past the last received message, another message is read from the demo file.
//
// Summary:
//
// 1. MVD - Make sure we're not more than 1 second behind the next demo time.
// 2. Get the time of the next demo message by peeking at it.
// 3. Is it time to get the next demo message yet? (Always for timedemo) Return false if not.
// 4. Read the time of the next message from the demo (consume it).
// 5. MVD - Save the current time so we have it for the next frame
//    (we need it to calculate the demo time. Time in MVDs is saved
//     as the number of miliseconds since last frame).
// 6. Read the message type from the demo, only the first 3 bits are significant.
//    There are 3 basic message types used by all demos:
//    dem_set = Only appears once at start of demo. Contains sequence numbers for the netchan.
//    dem_cmd = A user movement cmd.
//    dem_Read = An arbitrary network message.
//
//    MVDs also use:
//    dem_multiple, dem_single, dem_stats and dem_all to direct certain messages to
//    specific clients only, and to update stats.
//
// 7. Parse the specific demo messages.
//
qbool CL_GetDemoMessage (void)
{
	extern qbool host_skipframe;
	double demotime;
	byte c;
	byte message_type;

	// Demo paused, don't read anything.
	if (cl.paused & PAUSED_DEMO) {
		pb_ensure();	// Make sure we keep the QTV connection alive by reading from the socket.
		return false;
	}

	// We're not ready to parse since we're buffering for QTV.
	if (bufferingtime && (bufferingtime > Sys_DoubleTime())) {
		pb_ensure();			// Fill the buffer for QTV.
		host_skipframe = true;	// This will force not update cls.demotime.

		return false;
	}

	bufferingtime = 0;

	// DEMO REWIND.
	if (!cls.mvdplayback || cls.mvdplayback != QTV_PLAYBACK) {
		CL_Demo_Check_For_Rewind(nextdemotime);
	}

	// Adjust the time for MVD playback.
	if (cls.mvdplayback)
	{
		// Reset the previous time.
		if (cls.demopackettime < nextdemotime) {
			cls.demopackettime = nextdemotime;
		}

		// Always be within one second from the next demo time.
		if (cls.demotime + 1.0 < nextdemotime) {
			cls.demotime = nextdemotime - 1.0;
		}
	}

	// Check if we need to get more messages for now and if so read it
	// from the demo file and pass it on to the net channel.
	while (true)
	{
		// Make sure we have enough data in the buffer.
		if (!pb_ensure()) {
 			return false;
		}

		// Read the time of the next message in the demo.
		demotime = CL_PeekDemoTime();

		// Keep gameclock up-to-date if we are seeking
		if (cls.demoseeking && demotime > cls.demopackettime) {
			cl.gametime += demotime - cls.demopackettime;
		}

		// Keep MVD features such as itemsclock up-to-date during seeking
		if (cls.demoseeking && cls.mvdplayback) {
			double tmp = cls.demotime;
			cls.demotime = demotime;
			MVD_Interpolate();
			MVD_Mainhook();
			cls.demotime = tmp;
		}

		if (cls.demoseeking == DST_SEEKING_STATUS) {
			CL_Demo_Jump_Status_Check();
		}

		// If we found demomark, we should stop seeking, so reset time to the proper value.
		if (cls.demoseeking == DST_SEEKING_FOUND || cls.demoseeking == DST_SEEKING_FOUND_NOREWIND) {
			cls.demotime = demotime; // this will trigger seeking stop

			if (cls.demoseeking == DST_SEEKING_FOUND_NOREWIND) {
				// Pause instead of rewinding
				Cvar_SetValue(&cl_demospeed, 0.0f);
			}
			else if (demo_jump_rewind.value < 0) {
				CL_Demo_Jump(-demo_jump_rewind.value, -1, DST_SEEKING_NORMAL);
				// Don't let the next frame advance past the rewind target before we check it.
				if (cls.mvdplayback == MVD_FILE_PLAYBACK)
					host_skipframe = true;
				return false;
			}
		}

		// If we've reached our seek goal, stop seeking.
		if (cls.demoseeking && cls.demotime <= demotime && cls.state >= ca_active)
		{
			cls.demoseeking = DST_SEEKING_NONE;
			// Temp entities were skipped while seeking, so scripted effects
			// still alive, such as long-lived decals, are from before the jump.
			PScript_ClearParticles();

			if (cls.demorewinding)
			{
				CL_Demo_Stop_Rewinding();
			}
		}

		playback_recordtime = demotime;

		// Decide if it is time to grab the next message from the demo yet.
		if (!CL_DemoShouldWeReadNextMessage(demotime)) {
			return false;
		}
		
		// Read the time from the packet (we peaked at it earlier),
		// we're ready to get the next message.
		CL_ConsumeDemoTime();

		// Save the previous time for MVD playback (for the next message),
		// it is needed to calculate the demotime since in mvd's the time is
		// saved as the number of miliseconds since last frame message.
		// This is also used when seeking in qwds to keep the gameclock in time.
		cls.demopackettime = demotime;

		// Get the msg type.
		CL_Demo_Read(&c, sizeof(c), false);
		message_type = (c & 7);

		// QWD Only.
		if (message_type == dem_cmd)
		{
			CL_DemoReadDemCmd();
			
			continue; // Get next message.
		}

		// MVD Only. These message types tells to which players the message is directed to.
		if ((message_type >= dem_multiple) && (message_type <= dem_all))
		{
			switch (message_type)
			{
				case dem_multiple:
				//
				// This message should be sent to more than one player, get which players.
				//
				{
					// Read the player bit mask from the demo and convert to the correct byte order.
					// Each bit in this number represents a player, 32-bits, 32 players.
					int i;
					CL_Demo_Read(&i, 4, false);
					cls.lastto = LittleLong(i);
					cls.lasttype = dem_multiple;
					break;
				}
				case dem_stats:
				//
				// The stats for a player has changed. Get the player number of that player.
				//
				case dem_single:
				//
				// Only a single player should receive this message. Get the player number of that player.
				//
				{
					// The first 3 bits contain the message type (so remove that part), the rest contains
					// a 5-bit number which contains the player number of the affected player.
					cls.lastto = (c >> 3);
					cls.lasttype = message_type;
					break;
				}
				case dem_all:
				//
				// This message is directed to all players.
				//
				{
					cls.lastto = 0;
					cls.lasttype = dem_all;
					break;
				}
				default:
				{
					Host_Error("This can't happen (unknown command type) %c.\n", message_type);
				}
			}

			// Fall through to dem_read after we've gotten the affected players.
			message_type = dem_read;
		}

		// Get the next net message from the demo file.
		if (message_type == dem_read)
		{
			if (CL_DemoReadDemRead())
			{
				continue; // Continue reading messages.
			}
			
			return true; // We just read something.
		}

		// Gets the sequence numbers for the netchan at the start of the demo.
		if (message_type == dem_set)
		{
			CL_DemoReadDemSet();
			
			continue;
		}

		// We should never get this far if the demo is ok.
		Host_Error("Corrupted demo");
		return false;
	}
}

//=============================================================================
//								DEMO RECORDING
//=============================================================================

static char demoname[2 * MAX_OSPATH];
static char fulldemoname[MAX_PATH];
static qbool autorecording = false;
static qbool easyrecording = false;

void CL_AutoRecord_StopMatch(void);
void CL_AutoRecord_CancelMatch(void);

static void OnChange_demo_dir(cvar_t *var, char *string, qbool *cancel)
{
	if (!string[0])
		return;

	// Replace \ with /.
	Util_Process_FilenameEx(string, cl_mediaroot.integer == 2);

	// Make sure the filename doesn't have any invalid chars in it.
	if (!Util_Is_Valid_FilenameEx(string, cl_mediaroot.integer == 2))
	{
		Com_Printf(Util_Invalid_Filename_Msg(var->name));
		*cancel = true;
		return;
	}

	// Change to the new folder in the demo browser.
	if (cl_mediaroot.integer == 2) {
		Menu_Demo_NewHome(string);
	}
	else {
		char buf[MAX_OSPATH];

		strlcpy(buf, com_basedir, sizeof(buf));
		strlcat(buf, "/", sizeof(buf));
		strlcat(buf, string, sizeof(buf));

		Menu_Demo_NewHome(buf);
	}
}

static void OnChange_demo_format(cvar_t *var, char *string, qbool *cancel)
{
	char* allowed_formats[5] = { "qwd", "qwz", "mvd", "mvd.gz", "qwd.gz" };
	int i;

	for (i = 0; i < 5; i++)
		if (!strcmp(allowed_formats[i], string))
			return;

	Com_Printf("Not valid demo format. Allowed values are: ");
	for (i = 0; i < 5; i++)
	{
		if (i)
			Com_Printf(", ");
		Com_Printf(allowed_formats[i]);
	}
	Com_Printf(".\n");

	*cancel = true;
}

//
// Writes a "pimp message" for ezQuake at the end of a demo.
//
static void CL_WriteDemoPimpMessage(void)
{
	byte data[MAX_MSGLEN];
	sizebuf_t msg;
	if (cls.demoplayback) {
		return;
	}

	SZ_Init(&msg, data, sizeof(data));
	MSG_WriteLong(&msg, cls.netchan.incoming_sequence + 1);
	MSG_WriteLong(&msg, cls.netchan.incoming_acknowledged | ((unsigned)cls.netchan.incoming_reliable_acknowledged << 31));
	MSG_WriteByte(&msg, svc_print);
	MSG_WriteByte(&msg, PRINT_HIGH);
	MSG_WriteString(&msg, EZ_QWD_SIGNOFF);
	CL_WriteDemoMessage(&msg);
}

//
// Stop recording a demo.
//
static void CL_StopRecording (void)
{
	byte data[MAX_MSGLEN];
	sizebuf_t msg;
	// Nothing to stop.
	if (!cls.demorecording)
		return;

	// Write a pimp message to the demo.
	CL_WriteDemoPimpMessage();

	// Write a disconnect message to the demo file.
	SZ_Init(&msg, data, sizeof(data));
	MSG_WriteLong (&msg, -1);	// -1 sequence means out of band
	MSG_WriteByte (&msg, svc_disconnect);
	MSG_WriteString (&msg, "EndOfDemo");
	CL_WriteDemoMessage (&msg);

	// Finish up by closing the demo file.
	CL_Demo_Close();
	cls.demorecording = false;
}

//
// Stop recording a demo.
//
void CL_Stop_f (void)
{
#ifndef CLIENTONLY
	if (com_serveractive && strcmp(Cmd_Argv(0), "stop") == 0)
	{
		SV_MVDStop_f();
		return;
	}
#endif

	if (cls.mvdplayback && cls.mvdrecording) {
		CL_StopMvd_f();
		return;
	}

	if (!cls.demorecording)
	{
		Com_Printf ("Not recording a demo\n");
		return;
	}
	if (autorecording)
	{
		CL_AutoRecord_StopMatch();
	}
	else
	{
		CL_StopRecording();
		if (easyrecording && strcmp(demo_format.string, "qwd"))
			CL_Demo_Compress(fulldemoname);
		else
			Com_Printf ("Completed demo\n");
		easyrecording = false;
	}
}

//
// Returns the Demo directory. If the user hasn't set the demo_dir var, the gamedir is returned.
//
extern char *CL_DemoDirectory(void)
{
	static char dir[MAX_PATH];

	strlcpy(dir, FS_LegacyDir(demo_dir.string), sizeof(dir));
	return dir;
}

//
// Start recording a demo.
//
void CL_Record_f (void)
{
	char nameext[MAX_OSPATH * 2], name[MAX_OSPATH * 2];

#ifndef CLIENTONLY
	if (com_serveractive && strcmp(Cmd_Argv(0), "record") == 0)
	{
		SV_MVD_Record_f();
		return;
	}
#endif

	if (cls.mvdplayback) {
		CL_RecordMvd_f();
		return;
	}

#if defined(PROTOCOL_VERSION_FTE) || defined(PROTOCOL_VERSION_FTE2)
	if (cls.fteprotocolextensions &~ (FTE_PEXT_CHUNKEDDOWNLOADS|FTE_PEXT_256PACKETENTITIES))
	{
		extern cvar_t cl_pext_warndemos;

		if (cl_pext_warndemos.value) {
			Com_Printf("WARNING: FTE protocol extensions enabled; this demo most likely will be unplayable in older clients. "
				"Use cl_pext 0 for 100%% compatible demos. But do NOT forget set it to 1 later or you will lack useful features!\n");
		}
	}
#endif

	switch(Cmd_Argc())
	{
		case 1:
		//
		// Just show if anything is being recorded.
		//
		{
			if (autorecording)
				Com_Printf("Auto demo recording is in progress\n");
			else if (cls.demorecording)
				Com_Printf("Recording to %s\n", demoname);
			else
				Com_Printf("Not recording\n");
			break;
		}
		case 2:
		//
		// Start recording to the specified demo name.
		//
		{
			if (cls.state != ca_active && cls.state != ca_disconnected)
			{
				Com_Printf ("Cannot record whilst connecting\n");
				return;
			}

			if (autorecording)
			{
				Com_Printf("Auto demo recording must be stopped first!\n");
				return;
			}

			// Stop any recording in progress.
			if (cls.demorecording) {
				CL_Stop_f();
			}

			// Make sure the filename doesn't contain any invalid characters.
			if (!Util_Is_Valid_Filename(Cmd_Argv(1)))
			{
				Com_Printf(Util_Invalid_Filename_Msg(Cmd_Argv(1)));
				return;
			}

			// Open the demo file for writing.
			strlcpy(nameext, Cmd_Argv(1), sizeof(nameext));
			COM_ForceExtensionEx (nameext, ".qwd", sizeof (nameext));

			// Get the path for the demo and try opening the file for writing.
			snprintf (name, sizeof(name), "%s/%s", CL_DemoDirectory(), nameext);
			if (!CL_Demo_Open(name))
			{
				Com_Printf ("Error: Couldn't record to %s. Make sure path exists.\n", name);
				return;
			}

			// Demo starting has begun.
			cls.demorecording = true;

			// If we're active, write startup data right away.
			if (cls.state == ca_active) {
				CL_WriteStartupData();
			}

			// Save the demoname for later use.
			strlcpy(demoname, nameext, sizeof(demoname));

			Com_Printf ("Recording to %s\n", nameext);

			break;
		}
		default:
		{
			Com_Printf("Usage: %s [demoname]\n", Cmd_Argv(0));
			break;
		}
	}
}

// Build the full path and return the demo name relative to dir.
static const char *CL_MatchDemoPath(char *path, size_t size, const char *dir, const char *name)
{
	char *exts[] = {"qwd", "qwz", "mvd", NULL};
	int num;
	size_t len;

	// Leave room for the numbered suffix when checking for existing demos.
	if (!FS_FormatOSPath(path, size, "%s/%s", dir, name) || strlen(path) + sizeof("_000.qwd") > size) {
		Com_Printf("Error: demo path too long\n");
		return NULL;
	}

	// Find a unique filename in the final location.
	num = Util_Extend_Filename(path, exts);
	if (num == -1) {
		Com_Printf("Error: no available filenames\n");
		return NULL;
	}

	// Get the final full path where we'll save the demo.
	len = strlen(path);
	snprintf(path + len, size - len, "_%03i.qwd", num);
	return path + strlen(dir) + 1;
}

//
// Starts recording a demo using autorecord or easyrecord.
//
static qbool CL_MatchRecordDemo(char *dir, char *name, qbool autorecord)
{
	char fullname[MAX_PATH];
	const char *extendedname = name;

	if (cls.state != ca_active)
	{
		Com_Printf ("You must be connected before using easyrecord\n");
		return false;
	}

	if (cls.mvdplayback)
	{
		Com_Printf ("Cannot record during mvd playback\n");
		return false;
	}

	if (autorecording)
	{
		Com_Printf("Auto demo recording must be stopped first!\n");
		return false;
	}

	// Stop any old recordings.
	if (cls.demorecording)
		CL_Stop_f();

	// Make sure we don't have any invalid chars in the demo name.
	if (!Util_Is_Valid_Filename(name))
	{
		Com_Printf(Util_Invalid_Filename_Msg(name));
		return false;
	}

	// We always record to qwd. If the user has set some other demo format
	// we convert to that later on.
	COM_ForceExtension(name, ".qwd");

	if (autorecord) {
		// Get dir + final demo name.
		if (!FS_FormatOSPath(fullname, sizeof(fullname), "%s/%s", dir, name)) {
			Com_Printf("Error: demo path too long\n");
			return false;
		}
	}
	else {
		// Easy recording, file is saved using match_* settings.
		char strippedname[MAX_PATH];

		// Get rid of the extension again.
		COM_StripExtension(name, strippedname, sizeof(strippedname));

		// Find a unique filename in the specified dir.
		extendedname = CL_MatchDemoPath(fullname, sizeof(fullname), dir, strippedname);
		if (!extendedname) {
			return false;
		}
	}

	// Open the demo file for writing.
	if (!CL_Demo_Open(fullname))
	{
		// Failed to open the file, make sure it exists and try again.
		FS_CreatePath(fullname);
		if (!CL_Demo_Open(fullname))
		{
			Com_Printf("Error: Couldn't open %s\n", fullname);
			return false;
		}
	}

	// Write the demo startup stuff.
	cls.demorecording = true;
	CL_WriteStartupData ();

	// Echo the name of the demo if we're easy recording
	// and save the demo name for later use.
	if (!autorecord)
	{
		Com_Printf ("Recording to %s\n", extendedname);
		strlcpy(demoname, extendedname, sizeof(demoname));		// Just demo name.
		strlcpy(fulldemoname, fullname, sizeof(fulldemoname));  // Demo name including path.
	}

	return true;
}

//
// Starts recording a demo and names it according to your match_ settings.
//
void CL_EasyRecord_f (void)
{
	char *name;

#ifndef CLIENTONLY
	if ( com_serveractive )
	{
		SV_MVDEasyRecord_f();
		return;
	}
#endif

	if (cls.state != ca_active)
	{
		Com_Printf("You must be connected to easyrecord\n");
		return;
	}

	switch(Cmd_Argc())
	{
		case 1:
		{
			// No name specified by the user, get it from match tools instead.
			name = MT_MatchName();
			break;
		}
		case 2:
		{
			// User specified a demo name, use it.
			name = Cmd_Argv(1);
			break;
		}
		default:
		{
			Com_Printf("Usage: %s [demoname]\n", Cmd_Argv(0));
			return;
		}
	}

	easyrecording = CL_MatchRecordDemo(CL_DemoDirectory(), name, false);
}

//=============================================================================
//							DEMO AUTO RECORDING
//=============================================================================

static char	auto_matchname[MAX_PATH];	// Demoname when recording auto match demo.
static char auto_demodir[MAX_PATH];	// Demo directory selected at the start of the match.
// A finished demo can be saved with match_save. A failed save also protects it from replacement.
static enum { TEMP_DEMO_NONE, TEMP_DEMO_READY, TEMP_DEMO_SAVE_FAILED } temp_demo_state;
static float auto_starttime;

extern cvar_t match_auto_record, match_auto_minlength;

#define TEMP_DEMO_NAME "temp/_!_temp_!_.qwd"

#define DEMO_MATCH_NORECORD		0 // No autorecord.
#define DEMO_MATCH_MANUALSAVE	1 // Demo will be recorded but requires manuall saving.
#define DEMO_MATCH_AUTOSAVE		2 // Automatically saves the demo after the match is completed.

//
// Stops auto recording of a match.
//
void CL_AutoRecord_StopMatch(void)
{
	// Not doing anything.
	if (!autorecording)
		return;

	// Stop the recording and write end of demo stuff.
	autorecording = false;
	CL_StopRecording();
	temp_demo_state = TEMP_DEMO_READY;

	// Automatically save the demo after the match is completed.
	if (match_auto_record.value == DEMO_MATCH_AUTOSAVE)
	{
		CL_AutoRecord_SaveMatch();
	}
	else
	{
		Com_Printf ("Auto demo recording completed\n");
	}
}

//
// Cancels the match.
//
void CL_AutoRecord_CancelMatch(void)
{
	// Not recording.
	if (!autorecording)
		return;

	// Stop the recording and write end of demo stuff.
	autorecording = false;
	CL_StopRecording();
	temp_demo_state = TEMP_DEMO_READY;

	if (match_auto_record.value == DEMO_MATCH_AUTOSAVE)
	{
		// Only save the demo if it's longer than the specified minimum length
		if (cls.realtime - auto_starttime > match_auto_minlength.value)
			CL_AutoRecord_SaveMatch();
		else
			Com_Printf("Auto demo recording cancelled\n");
	}
	else
	{
		Com_Printf ("Auto demo recording completed\n");
	}
}

//
// Starts autorecording a match.
//
void CL_AutoRecord_StartMatch(char *demoname)
{
	// No autorecording is set.
	if (!match_auto_record.value)
		return;

	// Don't start autorecording if the
	// user already is recording a demo.
	if (cls.demorecording)
	{
		// We're autorecording since before, it's
		// ok to restart the recording then.
		if (autorecording)
		{
			autorecording = false;
			CL_StopRecording();
		}
		else
		{
			Com_Printf("Auto demo recording skipped (already recording)\n");
			return;
		}
	}

	// Only a failed save protects the previous recording from replacement.
	if (temp_demo_state == TEMP_DEMO_SAVE_FAILED) {
		CL_AutoRecord_SaveMatch();
		if (temp_demo_state == TEMP_DEMO_SAVE_FAILED) {
			Com_Printf("Auto demo recording skipped to keep the previous demo.\n");
			return;
		}
	}

	// Keep the temporary file and its destination together even if demo_dir changes.
	temp_demo_state = TEMP_DEMO_NONE;
	strlcpy(auto_demodir, CL_DemoDirectory(), sizeof(auto_demodir));

	// Save the name of the auto recorded demo for later.
	strlcpy(auto_matchname, demoname, sizeof(auto_matchname));

	// Try starting to record the demo.
	if (!CL_MatchRecordDemo(auto_demodir, TEMP_DEMO_NAME, true))
	{
		Com_Printf ("Auto demo recording failed to start!\n");
		return;
	}

	// We're now in business.
	autorecording = true;
	auto_starttime = cls.realtime;
	Com_Printf ("Auto demo recording commenced\n");
}

//
//
//
qbool CL_AutoRecord_Status(void)
{
	return temp_demo_state != TEMP_DEMO_NONE ? 2 : autorecording ? 1 : 0;
}

//
// Saves an autorecorded demo.
//
void CL_AutoRecord_SaveMatch(void)
{
	//
	// All demos are first recorded in .qwd, and will then be converted to .mvd/.qwz afterwards
	// if those formats are chosen.
	//
	char tempname[MAX_PATH], fullsavedname[MAX_PATH];
	const char *savedname;
	FILE *file;

	// The auto recorded demo hasn't finished recording, can't do this yet.
	if (temp_demo_state == TEMP_DEMO_NONE)
		return;

	// Get the temp name of the file we've recorded.
	if (!FS_FormatOSPath(tempname, sizeof(tempname), "%s/%s", auto_demodir, TEMP_DEMO_NAME)) {
		Com_Printf("Error: demo path too long\n");
		temp_demo_state = TEMP_DEMO_SAVE_FAILED;
		return;
	}

	// Try opening the temp file to make sure we can read it.
	file = Sys_FOpenRegular(tempname);
	if (!file) {
		int error = errno;
		char tempdir[MAX_PATH];
		sys_dir_t *dir;

		// A disconnected volume can also cause ENOENT. Keep the retry in that case.
		if (error == ENOENT &&
			FS_FormatOSPath(tempdir, sizeof(tempdir), "%s/temp", auto_demodir) &&
			Sys_DirOpen(tempdir, &dir) == 1) {
			Sys_DirClose(dir);
			Com_Printf("Temporary demo missing: %s\n", tempname);
			temp_demo_state = TEMP_DEMO_NONE;
			return;
		}
		Com_Printf("Could not open %s: %s\n", tempname, strerror(error));
		goto save_failed;
	}
	fclose(file);

	// Get the final name where we'll save the final product.
	savedname = CL_MatchDemoPath(fullsavedname, sizeof(fullsavedname), auto_demodir, auto_matchname);
	if (!savedname) {
		goto save_failed;
	}

	// Move the temp file to the final location.
	if (rename(tempname, fullsavedname)) {
		// Failed to move, make sure the path exists and try again.
		FS_CreatePath(fullsavedname);
		if (rename(tempname, fullsavedname)) {
			Com_Printf("Could not save %s: %s\n", fullsavedname, strerror(errno));
			goto save_failed;
		}
	}

	temp_demo_state = TEMP_DEMO_NONE;
	if (!strcmp(demo_format.string, "qwz") || !strcmp(demo_format.string, "mvd")) {
		Com_Printf("Converting QWD to %s format.\n", demo_format.string);

		// Convert the file to either MVD or QWZ.
		if (CL_Demo_Compress(fullsavedname)) {
			return;
		}
	}

	Com_Printf("Match demo saved to %s\n", savedname);
	return;

save_failed:
	temp_demo_state = TEMP_DEMO_SAVE_FAILED;
	Com_Printf("Demo kept at %s. Use match_save to retry.\n", tempname);
}

static qbool CL_ConvertQWZ(vfsfile_t *file, qwz_fn_t convert, qwz_buffer_t *out)
{
	int64_t length = VFS_GETLEN(file);
	size_t size;
	byte *data;
	int status;

	if (length <= 0 || length > INT_MAX) {
		Com_Printf("Invalid demo size for QWZ conversion.\n");
		return false;
	}

	size = (size_t)length;
	data = Q_tryrealloc(NULL, size);
	if (!data || !VFS_ReadExact(file, data, size)) {
		Q_free(data);
		Com_Printf("Could not read the demo for QWZ conversion.\n");
		return false;
	}

	status = convert(data, size, out);
	Q_free(data);

	if (status != QWZ_OK) {
		Com_Printf("Couldn't %s QWZ: %s\n",
			convert == qwz_encode ? "encode" : "decode",
			qwz_strerror(status));
		return false;
	}

	return true;
}

static vfsfile_t *CL_DecodeQWZ(vfsfile_t *file)
{
	qwz_buffer_t qwd;
	byte *data;
	size_t size;

	if (!CL_ConvertQWZ(file, qwz_decode, &qwd)) {
		return NULL;
	}

	// FSMMAP takes ownership and releases its buffer with Q_free.
	size = qwd.size;
	data = Q_tryrealloc(NULL, size);
	if (data) {
		memcpy(data, qwd.data, size);
	}
	qwz_free(&qwd);
	return data ? FSMMAP_OpenVFS(data, size) : NULL;
}

static qbool CL_WriteQWZ(char *path, const qwz_buffer_t *qwz)
{
	FILE *file = Sys_FOpenExclusive(path);
	size_t written;

	if (!file) {
		Com_Printf("Couldn't create %s\n", path);
		return false;
	}

	written = fwrite(qwz->data, 1, qwz->size, file);
	if (fclose(file) != 0 || written != qwz->size) {
		Sys_remove(path);
		Com_Printf("Couldn't write %s\n", path);
		return false;
	}

	return true;
}

static qbool CL_EncodeQWZ(char *qwd, char *path)
{
	qwz_buffer_t qwz;
	vfsfile_t *file;
	qbool ok;

	file = FS_OpenVFS(qwd, "rb", FS_NONE_OS);
	if (!file) {
		Com_Printf("Couldn't open %s\n", qwd);
		return false;
	}

	ok = CL_ConvertQWZ(file, qwz_encode, &qwz);
	VFS_CLOSE(file);
	if (!ok) {
		return false;
	}

	ok = CL_WriteQWZ(path, &qwz);
	qwz_free(&qwz);
	if (!ok) {
		return false;
	}

	Com_Printf("Demo saved to %s\n", path);
	Sys_remove(qwd);
	return true;
}

//=============================================================================
//							QWDTOOLS COMPRESSION
//=============================================================================

#ifdef _WIN32
#define QWDTOOLS_EXECUTABLE_NAME    "qwdtools.exe"
static HANDLE hQWDToolsProcess = NULL;
static HANDLE hQWDToolsThread = NULL;

qbool Sys_QWDToolsRunning(void)
{
	return hQWDToolsProcess != NULL;
}

qbool Sys_LaunchExternalDemoProcess(const char* cmdline, const char* path)
{
	STARTUPINFO si;
	PROCESS_INFORMATION	pi;
	char cmdline_[MAX_OSPATH];
	DWORD dwCreationFlags = GetPriorityClass(GetCurrentProcess());

	strlcpy(cmdline_, cmdline, sizeof(cmdline_));

	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	si.wShowWindow = SW_SHOWMINNOACTIVE;
	si.dwFlags = STARTF_USESHOWWINDOW;

	if (!CreateProcess(NULL, cmdline_, NULL, NULL, FALSE, dwCreationFlags, NULL, path, &si, &pi)) {
		return false;
	}

	hQWDToolsProcess = pi.hProcess;
	hQWDToolsThread = pi.hThread;

	return true;
}

qwdtools_status_t Sys_QWDToolsStatus(void)
{
	DWORD ExitCode;
	if (hQWDToolsProcess == NULL) {
		return qwdtools_not_running;
	}

	if (!GetExitCodeProcess(hQWDToolsProcess, &ExitCode)) {
		hQWDToolsProcess = NULL;
		return qwdtools_terminated_unexpected;
	}

	if (ExitCode == STILL_ACTIVE) {
		return qwdtools_still_active;
	}

	CloseHandle(hQWDToolsThread);
	CloseHandle(hQWDToolsProcess);
	hQWDToolsThread = NULL;
	hQWDToolsProcess = NULL;

	if (ExitCode == 0) {
		return qwdtools_terminated_ok;
	}

	return qwdtools_terminated_failure;
}
#elif defined(__linux__)
#define QWDTOOLS_EXECUTABLE_NAME    "qwdtools"

static pid_t qwdtools_process_id = 0;

qbool Sys_QWDToolsRunning(void)
{
	return qwdtools_process_id != 0;
}

static qbool Sys_LaunchExternalDemoProcess(const char* cmdline, const char* path)
{
	int child;

	child = fork();
	if (child == -1) {
		Con_Printf("Failed to create sub-process\n");
		return false;
	}

	if (child == 0) {
		if (chdir(path) != 0) {
			_exit(EXIT_FAILURE);
		}

		// Replace the child so close-on-exec sockets are released while the tool runs.
		execl("/bin/sh", "sh", "-c", cmdline, (char *)NULL);
		_exit(EXIT_FAILURE);
	}

	// parent process, store and check back later
	qwdtools_process_id = child;
	return true;
}

qwdtools_status_t Sys_QWDToolsStatus(void)
{
	int wait_result;
	int status = 0;

	if (qwdtools_process_id == 0) {
		return qwdtools_not_running;
	}

	wait_result = waitpid(qwdtools_process_id, &status, WNOHANG);
	if (wait_result == 0) {
		// child exists but hasn't changed state
		return qwdtools_still_active;
	}
	else if (wait_result < 0) {
		// child no longer exists...
		qwdtools_process_id = 0;
		return qwdtools_terminated_unexpected;
	}
	else {
		// status has changed
		if (WIFSIGNALED(status)) {
			qwdtools_process_id = 0;
			return qwdtools_terminated_failure;
		}
		if (WIFEXITED(status)) {
			qwdtools_process_id = 0;
			return WEXITSTATUS(status) == 0 ? qwdtools_terminated_ok : qwdtools_terminated_failure;
		}
		else {
			Con_Printf("Unknown status: %d\n", status);
			return qwdtools_still_active;
		}
	}
}
#else
// Other operating systems - not supported yet
#define QWDTOOLS_EXECUTABLE_NAME    "qwdtools"

qbool Sys_QWDToolsRunning(void)
{
	return false;
}

static qbool Sys_LaunchExternalDemoProcess(const char* cmdline, const char* path)
{
	Con_Printf("Not supported on this system.");
	return false;
}

qwdtools_status_t Sys_QWDToolsStatus(void)
{
	return qwdtools_not_running;
}
#endif

static qbool CL_CompressExternally(const char* qwdname)
{
	char cmdline[MAX_OSPATH];
	char workingDirectory[MAX_OSPATH];
	extern cvar_t qwdtools_dir;
	const char* appname = NULL;
	const char* shortname = NULL;
	const char* parameters = NULL;
	const char* path = NULL;
	char outputpath[MAX_OSPATH];

	if (!strcmp(demo_format.string, "mvd")) {
		appname = QWDTOOLS_EXECUTABLE_NAME;
		shortname = "qwdtools";
		parameters = "-c -o * -od";
		path = qwdtools_dir.string;
		strlcpy(outputpath, qwdname, COM_SkipPath(qwdname) - qwdname);
	}
	else {
		Com_Printf("%s demo format not yet supported.\n", demo_format.string);
		return false;
	}

	strlcpy(workingDirectory, va("%s/%s", com_basedir, path), sizeof(workingDirectory));
	strlcpy(cmdline, va("\"%s/%s/%s\" %s \"%s\" \"%s\"", com_basedir, path, appname, parameters, outputpath, qwdname), sizeof(cmdline));
	Com_Printf("&cf00%s&r: %s\n", shortname, cmdline);

	return Sys_LaunchExternalDemoProcess(cmdline, workingDirectory);
}

static char tempqwd_name[MAX_PATH];

void CL_CheckQWDToolsCompletion(void)
{
	qwdtools_status_t state = Sys_QWDToolsStatus();
	char mvdname[MAX_PATH];
	FILE *file;

	if (state == qwdtools_not_running || state == qwdtools_still_active) {
		return;
	}

	// QWDTools always writes MVD, even if demo_format changed while it ran.
	if (state == qwdtools_terminated_ok) {
		COM_StripExtension(tempqwd_name, mvdname, sizeof(mvdname));
		strlcat(mvdname, ".mvd", sizeof(mvdname));
		file = Sys_FOpenRegular(mvdname);
		if (file) {
			int64_t length = FS_FileLength(file);
			if (fclose(file) == 0 && length > 0) {
				Com_Printf("Demo saved to %s\n", mvdname);
				Sys_remove(tempqwd_name);
				return;
			}
		}
	}

	Com_Printf("Conversion failed, demo saved as QWD.\n");
}

static qbool CL_Demo_Compress(char* qwdname)
{
	char path[MAX_PATH];

	if (strlen(qwdname) >= sizeof(path) ||
		strcasecmp(COM_FileExtension(qwdname), "qwd")) {
		return false;
	}

	if (!strcmp(demo_format.string, "qwz")) {
		COM_StripExtension(qwdname, path, sizeof(path));
		strlcat(path, ".qwz", sizeof(path));
		return CL_EncodeQWZ(qwdname, path);
	}

	if (Sys_QWDToolsRunning()) {
		Com_Printf("Cannot compress -- QWDTools still running!\n");
		return false;
	}

	if (!CL_CompressExternally(qwdname)) {
		Com_Printf("Failed to compress %s\n", qwdname);
		return false;
	}

	strlcpy(tempqwd_name, qwdname, sizeof(tempqwd_name));
	return true;
}

//=============================================================================
//							DEMO PLAYBACK
//=============================================================================

double		demostarttime;

#ifdef WITH_ZIP
static qbool CL_OpenUnpackedDemo(void *data, size_t length)
{
	playbackfile = FSMMAP_OpenVFS(data, length);
	if (!playbackfile) {
		Q_free(data);
		return false;
	}
	return true;
}

static const char *CL_ZipDemoPath(const char *path, char *archive, size_t size)
{
	const char *p;

	for (p = path; *p; ++p) {
		if ((*p == '/' || *p == '\\') && p - path >= 4 && !strncasecmp(p - 4, ".zip", 4)) {
			size_t length = p - path;
			if (length >= size) {
				return NULL;
			}
			memcpy(archive, path, length);
			archive[length] = '\0';
			return p + 1;
		}
	}
	return NULL;
}

// Return the unpacked name, or the original name to continue the normal search.
// A broken GZIP must not fall back to a different demo with the same base name.
static char *CL_UnpackAndOpenDemo(char *play_path, char *unpacked_path, int unpacked_path_length)
{
	char archive_path[MAX_PATH];
	const char *inzip_path;

	//
	// Is it a GZip file?
	//
	if (!strcmp(COM_FileExtension(play_path), "gz"))
	{
		// Find the file on disk as a plain demo is found, then unpack it to memory
		size_t unpacked_length;
		void *unpacked_bytes;
		char* packed_path;
		vfsfile_t* packed_file = CL_Open_Demo_File(play_path, true, &packed_path);

		if (!packed_file) {
			return play_path;
		}
		VFS_CLOSE(packed_file);
		unpacked_bytes = FS_GZipUnpackToMemory(packed_path, &unpacked_length);
		if (!unpacked_bytes || !CL_OpenUnpackedDemo(unpacked_bytes, unpacked_length)) {
			return NULL;
		}

		COM_StripExtension(play_path, unpacked_path, unpacked_path_length);
		if (!COM_FileExtension(unpacked_path)[0]) {
			COM_ForceExtensionEx(unpacked_path, ".mvd", unpacked_path_length);
		}
		return unpacked_path;
	}

	inzip_path = CL_ZipDemoPath(play_path, archive_path, sizeof(archive_path));
	if (!inzip_path) {
		return play_path;
	}

	{
		size_t unpacked_length;
		fs_zip_t *zip = FS_ZipOpen(archive_path, NULL);
		void *unpacked_bytes = FS_ZipUnpackOneFileToMemory(zip, inzip_path, PTRDIFF_MAX, &unpacked_length);

		FS_ZipClose(zip);
		if (unpacked_bytes && CL_OpenUnpackedDemo(unpacked_bytes, unpacked_length)) {
			strlcpy(unpacked_path, COM_SkipPath(inzip_path), unpacked_path_length);
			return unpacked_path;
		}

		Com_Printf("Failed to unpack the demo file \"%s\" to memory\n", inzip_path);
		return play_path;
	}
}
#endif // WITH_ZIP

void CL_Demo_DumpBenchmarkResult(int frames, float timet)
{
	char logfile[MAX_PATH];
	char datebuf[32];
	FILE* f;
	time_t t = time(&t);
	struct tm *ptm = localtime(&t);
	int width = 0, height = 0; 

	snprintf(logfile, sizeof(logfile), "%s/timedemo.log", FS_LegacyDir(log_dir.string));
	f = fopen(logfile, "a");
	if (!f) {
		Com_Printf("Can't open %s to dump timedemo result\n", logfile);
		return;
	}

	fputs("<timedemo date=\"", f);
	if (ptm)
		strftime (datebuf, sizeof(datebuf) - 1, "%Y-%m-%dT%H:%M:%S", ptm);
	else
		*datebuf = '\0';
	fputs(datebuf, f); fputs("\">\n", f);

	fputs(va("\t<system>\n\t\t<os>%s</os>\n\t\t<hardware>%s</hardware>\n\t</system>\n", QW_PLATFORM, SYSINFO_GetString()), f);

	fputs(va("\t<client>\n\t\t<name>ezQuake</name><version>%s</version>\n"
		"\t\t<configuration>%s</configuration><rendering>%s</rendering>\n\t</client>\n",
		VersionString(), QW_CONFIGURATION, QW_RENDERER), f);
//FIXME width/height doesnt get set, remove vid_mode/r_mode... Is this function used??
	if (width)
		fputs(va("\t<screen width=\"%d\" height=\"%d\"/>\n", width, height), f);

	fputs(va("\t<demo><name>%s</name></demo>\n", cls.demoname), f);

	fputs(va("\t<result frames=\"%i\" time=\"PT%fS\" fps=\"%f\"/>\n", frames, timet, frames/timet), f);
	
	fputs("</timedemo>\n", f);

	fclose(f);
}

//
// Stops demo playback.
//
void CL_StopPlayback(void)
{
	// Nothing to stop.
	if (!cls.demoplayback) {
		return;
	}

	// Capturing to avi/images, stop that.
	if (Movie_IsCapturing()) {
		Movie_Stop(false);
	}

	DemoExtension_StopDemo();

	// Close the playback file.
	if (playbackfile) {
		VFS_CLOSE(playbackfile);
	}

	// Reset demo playback vars.
	playbackfile = NULL;
	cls.mvdplayback = cls.demoplayback = cls.nqdemoplayback = false;
	cl.paused &= ~PAUSED_DEMO;

	cls.qtv_svversion = 0;
	cls.qtv_ezquake_ext = 0;
	cls.qtv_donotbuffer = false;

	//
	// Stop timedemo and show the result.
	//
	if (cls.timedemo)
	{
		int frames, i, frames2, worst_ms_count = 0;
		double stddev = 0;
		double renderTime = 0;
		float time, worst_ms = 0;
		double avg_ms = 0;

		//
		// Calculate the time it took to render the frames.
		//
		R_TraceAPI("[timedemo] finished");
		frames = cls.framecount - cls.td_startframe - 1;
		time = Sys_DoubleTime() - cls.td_starttime;
		if (time <= 0) {
			time = 1;
		}
		if (frames <= 0) {
			frames = 1;
		}
		avg_ms = (time * 1000.0) / frames;
		Com_Printf("%i frames %5.1f seconds %5.1f fps\n", frames, time, frames / time);
		if (cls.timedemo == TIMEDEMO_FIXEDFPS && cls.td_frametime > 0) {
			Com_Printf("  simulated @ %5.1f fps\n", 1.0 / cls.td_frametime);
		}
		if (cls.td_frametime_max) {
			Com_Printf("Worst frametime %dms @ frame %d\n", cls.td_frametime_max, cls.td_frametime_max_frame);
		}

		frames2 = 0;
		for (i = 0; i < sizeof(cls.td_frametime_stats) / sizeof(cls.td_frametime_stats[0]); ++i) {
			if (cls.td_frametime_stats[i]) {
				stddev += cls.td_frametime_stats[i] * (i / 10.0 - avg_ms) * (i / 10.0 - avg_ms);
				worst_ms = i / 10.0;
				worst_ms_count = cls.td_frametime_stats[i];
				frames2 += cls.td_frametime_stats[i];
				renderTime += cls.td_frametime_stats[i] * (i / 10000.0);
			}
		}
		stddev = sqrt(stddev / frames2);
		Com_Printf("... avg frametime %0.3fms, std dev %0.3fms\n", avg_ms, stddev);
		Com_Printf("... %d frames vs %d\n", frames2, frames);
		Com_Printf("... %5.1fs vs %5.1fs\n", renderTime, time);
		Com_Printf("... non-rendering time %5.1fs\n", cls.td_nonrendering);
		if (worst_ms) {
			Com_Printf("... worst frametime %0.3fms, %0.1ffps (%d frames)\n", worst_ms, 1 / (worst_ms / 1000.0f), worst_ms_count);
		}
		// Create bins
		{
#define TIMEDEMO_BIN_COUNT 10
#define TIMEDEMO_BIN_OFFSET (TIMEDEMO_BIN_COUNT - 4)
			double bin_percentages[TIMEDEMO_BIN_COUNT] = { 0.0 };
			unsigned long bin_thresholds[TIMEDEMO_BIN_COUNT] = { 0 };
			double total_samples = 0;
			unsigned long bin_ms[TIMEDEMO_BIN_COUNT] = { 0 };
			int j;

			for (i = 0; i < TIMEDEMO_BIN_COUNT; ++i) {
				bin_percentages[i] = 1.0 - pow(2, TIMEDEMO_BIN_OFFSET - i) * 0.01;
				bin_thresholds[i] = bin_percentages[i] * frames2;
			}
			bin_percentages[TIMEDEMO_BIN_COUNT - 1] = 1.0;

			for (i = 0; i < sizeof(cls.td_frametime_stats) / sizeof(cls.td_frametime_stats[0]); ++i) {
				total_samples += cls.td_frametime_stats[i];

				for (j = 0; j < sizeof(bin_percentages) / sizeof(bin_percentages[0]); ++j) {
					if (total_samples <= bin_thresholds[j]) {
						bin_ms[j] = i;
					}
				}
			}
			bin_ms[TIMEDEMO_BIN_COUNT - 1] = worst_ms * 10.0;

			for (j = 0; j < TIMEDEMO_BIN_COUNT; ++j) {
				Con_Printf("  %7.3f%%: %4.1fms\n", bin_percentages[j] * 100.0, (bin_ms[j] / 10.0));
			}
		}
		cls.timedemo = false;
		if (demo_benchmarkdumps.integer) {
			CL_Demo_DumpBenchmarkResult(frames, time);
		}
	}

	// Go to the next demo in the demo playlist.
	CL_Demo_NextInPlaylist();

	// Reset demoseeking and such.
	cls.demoseeking = DST_SEEKING_NONE;
	cls.demorewinding = false;

	TP_ExecTrigger("f_demoend");
}

//
// Returns the demo length.
//
float CL_GetDemoLength(void)
{
	return demo_time_length;
}

typedef enum demoprobe_parse_type_e
{
	READ_MVD_TIME	= 1,
	READ_QWD_TIME	= 2,
	TRY_READ_MVD	= 3
} demoprobe_parse_type_t;

//
// Validates a demo probe read.
//
#define DEMOPROBE_VALIDATE_READ(bytes_expected, bytes_read, message)		\
	if (bytes_expected != bytes_read)										\
	{																		\
		Com_DPrintf("CL_ProbeDemo: Unexpected end of demo. "message"\n");	\
		abort = true;														\
		break;																\
	}

//
// Seek the specified length and fail/abort if it fails.
//
#define DEMOPROBE_SEEK(file, length, message)								\
	if (VFS_SEEK(file, length, SEEK_CUR) == -1 ||							\
		VFS_TELL(file) > demo_data_size)									\
	{																		\
		Com_DPrintf("CL_ProbeDemo: Unexpected end of demo. "message"\n");	\
		abort = true;														\
		break;																\
	}

//
// Probe a demo in different ways.
//
qbool CL_ProbeDemo(vfsfile_t *demfile, demoprobe_parse_type_t probetype, float *demotime)
{
	#define PARSE_AS_MVD()			((probetype == READ_MVD_TIME) || (probetype == TRY_READ_MVD))
	#define REGARD_AS_MVD_COUNT		4		// Regard this to be an MVD when this count has been reached.

	vfserrno_t err;
	
	float qwd_time				= 0.0;		// QWD Time = Time since start of demo in seconds.
	byte mvd_time				= 0;		// MVD Time = Time in miliseconds since last time stamp.
	unsigned int total_mvd_time = 0;		// Total MVD time in miliseconds.
	
	byte command				= 0;		// Holds the command code.
	unsigned int multiple		= 0;		// Read dem_multiple data into this.
	unsigned int size			= 0;		// The size of the demo packet (follows dem_multiple, _single, _stats, _all and _read).

	int message_count			= 0;		// The total amount of demo messages.
	int len						= 0;		// Length of what's been read
	qbool is_mvd				= false;	// Is this an MVD. (Used when guessing if this is an MVD).
	int mvd_only_count			= 0;		// Try to figure out if this is a MVD by looking for commands only present in MVDs.
	qbool abort					= false;	// Something bad happened when reading the demo.
	int64_t demo_data_size = VFS_GETLEN(demfile);

	if (demo_data_size < 0) {
		return false;
	}

	while (!abort)
	{
		int64_t pos = VFS_TELL(demfile);
		if (pos < 0) {
			break;
		}
		if (pos >= demo_data_size) {
			Com_DPrintf("CL_ProbeDemo: End of demo data. All good!\n");
			break;
		}

		// Read the time.
		if (PARSE_AS_MVD())
		{
			// MVD time.
			len = VFS_READ(demfile, &mvd_time, 1, &err);
		}
		else
		{
			// QWD time.
			len = VFS_READ(demfile, &qwd_time, 4, &err);
			qwd_time = LittleFloat(qwd_time);
		}
		
		// Any well formed demo should only end at an expected time stamp.
		if ((len == 0) || (err == VFSERR_EOF))
		{
			Com_DPrintf("CL_ProbeDemo: End of file. All good!\n");
			break;
		}

		// Read the command.
		len = VFS_READ(demfile, &command, 1, &err);
		DEMOPROBE_VALIDATE_READ(1, len, "when reading command");

		size = 0;

		// The first 3 bits contains the command code.
		// The 5 other bits are:
		// dem_stats, 
		// dem_single	= Player number for the player affected.
		// dem_all		= Nothing, directed to all players.
		// dem_multiple = Nothing.
		switch (command & 0x7)
		{
			case dem_multiple :
			{
				// Only MVD.

				// Read a 32-bit number containing a bitmask for which the affected players are.
				// 32-bits, 32 players.
				len = VFS_READ(demfile, &multiple, 4, &err);

				if (err == VFSERR_EOF)
				{
					Com_Printf("Unexpected end of demo when reading multiple.\n");
					abort = true;
					break;
				}
			}
			case dem_single :		// Only MVD.
			case dem_all :			// Only MVD.
				mvd_only_count++;	// Count the number of MVD-only commands we find to determine if this is an MVD or not.
			case dem_stats : 
			case dem_read :
			{
				// Read the size of the packet, we'll need it to seek past it.
				len = VFS_READ(demfile, &size, 4, &err);
				DEMOPROBE_VALIDATE_READ(4, len, "when reading size");
				size = LittleLong(size);
				break;
			}
			case dem_set :
			{
				DEMOPROBE_SEEK(demfile, 4, "when reading incoming sequence number"); // 32-bit int.
				DEMOPROBE_SEEK(demfile, 4, "when reading outgoing sequence number"); // 32-bit int.
				break;
			}
			case dem_cmd :
			{
				// Only QWD.
				DEMOPROBE_SEEK(demfile, sizeof(usercmd_t), "when reading user movement cmd.");
				DEMOPROBE_SEEK(demfile, 12, "when reading user viewangles cmd."); // 3 * 32-bit floats.
				break;
			}
			default :
			{
				Com_DPrintf("CL_ProbeDemo: Unsupported command type %d!\n", (command & 0x7));
				abort = true;
				break;
			}
		}

		// We're just trying to find out if this is an MVD so break if it is.
		if ((probetype == TRY_READ_MVD) && (mvd_only_count >= REGARD_AS_MVD_COUNT))
		{
			is_mvd = true;
			break;
		}

		if (abort)
			break;

		// Read any specified data if needed.
		DEMOPROBE_SEEK(demfile, size, "when reading size bytes of message");

		// MVD time is saved as the time since last frame,
		// so we need to keep track of the total seperatly.
		if (probetype == READ_MVD_TIME)
		{
			total_mvd_time += mvd_time;
		}

		message_count++;
	}

	// Return to the start of the file.
	if (VFS_SEEK(demfile, 0, SEEK_SET)) {
		return false;
	}

	if (demotime)
	{
		if (probetype == READ_MVD_TIME)
		{
			// Convert mvd time to seconds.
			*demotime = total_mvd_time * 0.001;
		}
		else if (probetype == READ_QWD_TIME)
		{
			*demotime = qwd_time;
		}

		Com_DPrintf("CL_DemoProbe: Time: %f\n", *demotime);
	}

	// Is this a really short MVD, that doesn't contain our threshold of MVD only messages
	// but still enough for it to likely be one.
	if (!is_mvd 
		&& (probetype == TRY_READ_MVD)
		&& (message_count > 0) 
		&& (((float)mvd_only_count / message_count) >= 0.1))
	{
		is_mvd = true;
	}

	return is_mvd;
}

//
// Try to guess if this is an MVD by trying to parse it as one.
//
qbool CL_GetIsMVD(vfsfile_t *demfile)
{
	return CL_ProbeDemo(demfile, TRY_READ_MVD, NULL);
}

//
// Try to calculate the time of a demo.
//
float CL_CalculateDemoTime(vfsfile_t *demfile)
{
	float demotime = 0.0;

	CL_ProbeDemo(demfile, (cls.mvdplayback ? READ_MVD_TIME : READ_QWD_TIME), &demotime);

	return demotime;
}

//
// Returns true if the specified filename has a demo extension.
//
qbool CL_IsDemoExtension(const char *filename)
{
	char *ext = COM_FileExtension(filename);

	return (!strncasecmp(ext, "mvd", sizeof("mvd"))
		 || !strncasecmp(ext, "qwd", sizeof("qwd"))
		 || !strncasecmp(ext, "dem", sizeof("dem"))
		 || !strncasecmp(ext, "qwz", sizeof("qwz")));
}

//
// Resets various states for beginning playback.
//
static void CL_DemoPlaybackInit(void)
{	
	cls.demoplayback	= true;	

	// Set demoplayback vars depending on the demo type.
	// CL_GetIsMVD(playbackfile); 
	// TODO : Add a similar check for QWD also (or DEM), so that we can distinguish if it's a DEM or not playing also
	// TODO : Make a working check if a demo really is an mvd by its contents that also works on short demos.
	cls.mvdplayback		= !strcasecmp(COM_FileExtension(cls.demoname), "mvd"); 
	cls.nqdemoplayback	= !strcasecmp(COM_FileExtension(cls.demoname), "dem");
#ifdef PROTOCOL_VERSION_FTE
	// What the user enables now stands in for the offer a connect would make.
	cls.fteprotocolextensions_offered = CL_SupportedFTEExtensions();
#endif

	 // Init some buffers for reading.
	CL_Demo_PB_Init(NULL, 0);

	// NetQuake demo support.
	if (cls.nqdemoplayback)
	{
		NQD_StartPlayback();
		demo_time_length = -1.0;
	}
	else
	{
		// Calculate the demo time.
		double start = Sys_DoubleTime();
		demo_time_length = CL_CalculateDemoTime(playbackfile);
		Com_DPrintf("Demo probe took %f seconds.\n", Sys_DoubleTime() - start);
	}

	// Setup the netchan and state.
	Netchan_Setup(NS_CLIENT, &cls.netchan, net_from, 0, 0);
	cls.state		= ca_demostart;
	cls.demotime	= 0;
	demostarttime	= -1.0;
	olddemotime		= 0;
	nextdemotime	= 0;
	cls.findtrack	= true;
	bufferingtime	= 0;

	// Used for knowing who messages is directed to in MVD's.
	cls.lastto		= 0;
	cls.lasttype	= 0;

	CL_ClearPredict();

	// Recording not allowed during mvdplayback.
	if (cls.mvdplayback && cls.demorecording) {
		CL_Stop_f();
	}
	MVD_Initialise();
}

char *CL_Macro_DemoName_f (void)
{
	static char macrobuf[128];

	if (cls.demoplayback) {
		COM_StripExtension (COM_SkipPath (cls.demoname), macrobuf, sizeof (macrobuf));
	}
	else {
		macrobuf[0] = '\0';
	}
	return macrobuf;
}

char *CL_Macro_DemoLength_f (void)
{
	static char macrobuf[64];

	snprintf (macrobuf, sizeof (macrobuf), "%d", (cls.demoplayback ? (int) ceil(CL_GetDemoLength()) : 0));

	return macrobuf;
}

// Take ownership of the source and keep an already unpacked demo as is.
static vfsfile_t *CL_LoadDemoIntoMemory(vfsfile_t *file)
{
	int64_t length = VFS_GETLEN(file);
	vfsfile_t *demo = NULL;
	size_t size;
	void *data;

	if (length <= 0 || length > PTRDIFF_MAX) {
		VFS_CLOSE(file);
		return NULL;
	}
	if (FSMMAP_IsMemoryMapped(file)) {
		return file;
	}

	size = (size_t)length;
	data = Q_tryrealloc(NULL, size);
	if (data && VFS_ReadExact(file, data, size)) {
		demo = FSMMAP_OpenVFS(data, size);
	}
	VFS_CLOSE(file);
	if (!demo) {
		Q_free(data);
	}
	return demo;
}

static void CL_StartDemoCommand(void)
{
	keydest_t failure_dest = KeyDestStartupDemo(key_dest) ? key_console : key_dest;

	char *real_name;
	char name[MAX_OSPATH];
#ifdef WITH_ZIP
	char unpacked_path[MAX_OSPATH];
#endif

	if (Cmd_Argc() < 2) {
		return; // internal error
	}

	// Save the name the user specified.
	real_name = Cmd_Argv(1);

	if (strlen(real_name) > MAX_PLAYDEMO_PATH) {
		Com_Printf("Path is too long (%zu characters, max is %d)\n", strlen(real_name), MAX_PLAYDEMO_PATH);
		key_dest = failure_dest;
		return;
	}

	// Disconnect any current game.
	Host_EndGame();

#ifdef WITH_ZIP
	real_name = CL_UnpackAndOpenDemo(real_name, unpacked_path, sizeof(unpacked_path));
	if (!real_name) {
		goto open_failed;
	}
#endif // WITH_ZIP

	strlcpy(name, real_name, sizeof(name));

	//
	// Decompress QWZ demos to QWD before playback.
	//
	if (strlen(name) > 4 && !strcasecmp(COM_FileExtension(name), "qwz"))
	{
		vfsfile_t *file = playbackfile ? playbackfile :
			CL_Open_Demo_File(name, true, NULL);

		if (file) {
			playbackfile = CL_DecodeQWZ(file);
			VFS_CLOSE(file);
		}
	}
	else if (!playbackfile) {
		int i;
		static char* demo_file_extensions[] = { "qwd", "mvd", "dem" };

		//
		// Find the demo path, trying different extensions if needed.
		//

		// If they specified a valid extension, try that first
		for (i = 0; playbackfile == NULL && i < sizeof(demo_file_extensions) / sizeof(demo_file_extensions[0]); ++i) {
			if (!strcasecmp(COM_FileExtension(name), demo_file_extensions[i])) {
				playbackfile = CL_Open_Demo_File(name, true, NULL);
			}
		}

		for (i = 0; playbackfile == NULL && i < sizeof(demo_file_extensions) / sizeof(demo_file_extensions[0]); ++i) {
			// A dot in the directory (including "./") is part of the path.
			char *dot = strrchr(COM_SkipPathWritable(name), '.');
			if (dot) {
				*dot = '\0';
			}
			strlcat(name, ".", sizeof(name));
			strlcat(name, demo_file_extensions[i], sizeof(name));

			playbackfile = CL_Open_Demo_File(name, true, NULL);
		}
	}

	if (playbackfile) {
		playbackfile = CL_LoadDemoIntoMemory(playbackfile);
	}
	if (playbackfile) {
		DemoExtension_Load(playbackfile, name);
		if (VFS_SEEK(playbackfile, 0, SEEK_SET)) {
			VFS_CLOSE(playbackfile);
			playbackfile = NULL;
		}
	}

	if (!playbackfile) {
		goto open_failed;
	}
	CL_DemoStartPlayback(name);
	return;

open_failed:
	Com_Printf("Error: Couldn't open %s\n", Cmd_Argv(1));
	key_dest = failure_dest;
}

static void CL_DemoStartPlayback(const char* name)
{
	strlcpy(cls.demoname, name, sizeof(cls.demoname));

	// Reset multiview track slots.
	CL_MultiviewDemoStart ();

	// Reset stuff so demo rewinding works.
	cls.demoseeking		= DST_SEEKING_NONE;
	cls.demorewinding	= false;
	cls.demo_rewindtime = 0;

	CL_DemoPlaybackInit();
	DemoExtension_StartDemo();
	TP_ExecTrigger("f_demostart");

	Com_Printf("Playing demo from %s\n", COM_SkipPath(name));
}

qbool CL_DemoExtensionMatch(const char* path)
{
	const char* file_ext = COM_FileExtension(path);
	const char* demo_file_extensions[] = {
		"qwd", "mvd", "dem", "qwz"
	};
	int i;

	for (i = 0; i < sizeof(demo_file_extensions) / sizeof(demo_file_extensions[0]); ++i) {
		if (!strcasecmp(file_ext, demo_file_extensions[i])) {
			return true;
		}
	}
	return false;
}

//
// Starts playback of a demo.
//
static void CL_Play_f(void)
{
	// Show usage.
	if (Cmd_Argc() != 2)
	{
		keydest_t failure_dest = KeyDestStartupDemo(key_dest) ? key_console : key_dest;

		Com_Printf("Usage: %s <demoname>\n", Cmd_Argv(0));
		key_dest = failure_dest;
		return;
	}

	CL_StartDemoCommand();
}

static vfsfile_t* CL_Open_Demo_File(const char* name, qbool searchpaks, char** fullPath)
{
	static char fullname[MAX_OSPATH];
	vfsfile_t *file = NULL;

	memset(fullname, 0, sizeof(fullname));
	if (fullPath != NULL)
		*fullPath = fullname;

	// An explicit path selects the file even if demo_dir contains the same name.
	if (COM_IsAbsolutePath(name) || (name[0] == '.' && IS_SLASH(name[1]))) {
		strlcpy(fullname, name, sizeof(fullname));
		return FS_OpenVFS(name, "rb", FS_NONE_OS);
	}

	// Look for the file in the above directory if it has ../ prepended to the filename.
	if (!strncmp(name, "../", 3) || !strncmp(name, "..\\", 3))
	{
		snprintf(fullname, MAX_OSPATH, "%s/%s", com_basedir, name + 3);
		file = FS_OpenVFS(fullname, "rb", FS_NONE_OS);
	}
	else if (searchpaks && fullPath)
	{
		// Only a file on disk has a path to report, so the search path is searched without its packs.
		searchpath_t *search;
		flocation_t loc;

		for (search = fs_searchpaths; search && !file; search = search->next) {
			if (search->funcs == &osfilefuncs && search->funcs->FindFile(search->handle, &loc, name, NULL) &&
				FS_FormatOSPath(fullname, sizeof(fullname), "%s/%s", (char *)search->handle, loc.rawname)) {
				file = FS_OpenVFS(fullname, "rb", FS_NONE_OS);
			}
		}
	}
	else if (searchpaks)
	{
		// Search demo on quake file system, even in paks.
		strlcpy(fullname, name, sizeof(fullname));
		file = FS_OpenVFS(name, "rb", FS_GAME);
	}

	// Look in the demo dir (user specified).
	if (!file)
	{
		snprintf(fullname, MAX_OSPATH, "%s/%s", CL_DemoDirectory(), name);
		file = FS_OpenVFS(fullname, "rb", FS_NONE_OS);
	}

	// Keep loose paths relative to the current directory as a fallback.
	if (!file)
	{
		strlcpy(fullname, name, sizeof(fullname));
		file = FS_OpenVFS(name, "rb", FS_NONE_OS);
	}

	return file;
}

//
// Renders a demo as quickly as possible.
//
void CL_TimeDemo_f(void)
{
	const char* command = Cmd_Argv(0);
	qbool classic = !strcasecmp(command, "timedemo");

	if (classic && Cmd_Argc() != 2)
	{
		Com_Printf("%s <demoname> : gets demo speeds\n", Cmd_Argv(0));
		return;
	}
	else if (!classic)
	{
		int desired_fps = TIMEDEMO_FIXEDFPS_DEFAULT;

		if (Cmd_Argc() < 2) {
			Com_Printf("%s <demoname> [<fps>]: gets demo speeds (default fps %d) \n", Cmd_Argv(0), desired_fps);
			return;
		}

		if (Cmd_Argc() >= 3) {
			desired_fps = atoi(Cmd_Argv(2));
			if (desired_fps < TIMEDEMO_FIXEDFPS_MINIMUM || desired_fps > TIMEDEMO_FIXEDFPS_MAXIMUM) {
				Com_Printf("Desired FPS must be between %d and %d\n", TIMEDEMO_FIXEDFPS_MINIMUM, TIMEDEMO_FIXEDFPS_MAXIMUM);
				return;
			}
		}

		cls.td_frametime = 1.0 / desired_fps;
	}

	CL_StartDemoCommand();

	// We failed to start demoplayback.
	if (cls.state != ca_demostart) {
		return;
	}

	// cls.td_starttime will be grabbed at the second frame of the demo,
	// so all the loading time doesn't get counted.

	cls.timedemo = (classic ? TIMEDEMO_CLASSIC : TIMEDEMO_FIXEDFPS);
	cls.td_starttime = 0;
	cls.td_startframe = cls.framecount;
	cls.td_lastframe = -1;		// Get a new message this frame.
	cls.td_nonrendering = 0;
	cls.td_frametime_max_frame = cls.td_frametime_max = 0;
	memset(cls.td_frametime_stats, 0, sizeof(cls.td_frametime_stats));
}

void CL_QTVPlay (vfsfile_t *newf, void *buf, int buflen);

char qtvrequestbuffer[512 * 1024] = {0}; // mmm, demo list may be pretty long
int  qtvrequestsize = 0;

char qtvpassword[128] = {0};

vfsfile_t *qtvrequest = NULL;

//
// Closes a QTV request.
//
void QTV_CloseRequest(qbool warn)
{
	if (qtvrequest)
	{
		if (warn)
			Com_Printf("Closing qtv request file\n");

		VFS_CLOSE(qtvrequest);
		qtvrequest = NULL;
	}

	qtvrequestsize = 0;
}

//
// Polls a QTV proxy. (Called on each frame to see if we have a new QTV request available)
//
void CL_QTVPoll (void)
{
	char QTVSV[] = "QTVSV ";
	int	 QTVSVLEN = sizeof(QTVSV)-1;

	char hash[512] = {0};
	char challenge[128] = {0};
	char authmethod[128] = {0};
	vfserrno_t err;
	char *start, *end, *colon;
	int len, need, chunk_size;
	qbool streamavailable = false;
	qbool saidheader = false;
	float svversion = 0;
	int qtv_ezquake_ext = 0;

	// We're not playing any QTV stream.
	if (!qtvrequest)
		return;

	//
	// Calculate how much we need to read from the buffer.
	//
	need = sizeof(qtvrequestbuffer); // Read the entire buffer
	need -= 1;						// For null terminator.
	need -= qtvrequestsize;			// We probably already have something, so don't re-read something we already read.
	need = max(0, need);			// Don't cause a crash by trying to read a negative value.

	// A read that completes BEGIN may also return MVD data for stream_buffer.
	need = min(need, (int)sizeof(stream_buffer));
	len = VFS_READ(qtvrequest, qtvrequestbuffer + qtvrequestsize, need, &err);

	// EOF, end of polling.
	if (!len && err == VFSERR_EOF)
	{
		QTV_CloseRequest(true);
		return;
	}

	// Increase how much we've read.
	qtvrequestsize += len;
	qtvrequestbuffer[qtvrequestsize] = '\0';

	// QTVSV not seen yet, abort.
	if (qtvrequestsize < QTVSVLEN)
		return;

	if (strncmp(qtvrequestbuffer, QTVSV, QTVSVLEN))
	{
		Com_Printf("Server is not a QTV server (or is incompatible)\n");
		QTV_CloseRequest(true);
		return;
	}

	// Make sure it's a complete chunk. "\n\n" specifies the end of a message.
	for (start = qtvrequestbuffer; *start; start++)
	{
		if (start[0] == '\n' && start[1] == '\n')
			break;
	}

	// We've reached the end and didn't find "\n\n" so the chunk is incomplete.
	if (!*start)
		return;

	svversion = atof(qtvrequestbuffer + QTVSVLEN);

	// server sent float version, but we compare only major version number here
	if ((int)svversion != (int)QTV_VERSION)
	{
		Com_Printf("QTV server doesn't support a compatible protocol version, returned %.2f, need %.2f\n", svversion, QTV_VERSION);
		QTV_CloseRequest(true);
		return;
	}

	start = qtvrequestbuffer;

	//
	// Loop through the request buffer line by line.
	//
	for (end = start; *end; )
	{
		// Found a new line.
		if (*end == '\n')
		{
			// Don't parse it again.
			*end = '\0';

			// Find the first colon in the string.
			colon = strchr(start, ':');

			// We found a request.
			if (colon)
			{
				// Remove the colon.
				*colon++ = '\0';

				while (*colon == ' ')
					colon++;

				//
				// Check the request type. Might be an error.
				//
				if (!strcmp(start, "PERROR"))
				{
					Com_Printf("QTV Error:\n%s\n", colon);
				}
				else if (!strcmp(start, "PRINT"))
				{
					Com_Printf("QTV:\n%s\n", colon);
				}
				else if (!strcmp(start, "TERROR"))
				{
					Com_Printf("QTV Error:\n%s\n", colon);
				}
				else if (!strcmp(start, "ADEMO"))
				{
					//
					// Print demos.
					//

					if (!saidheader)
					{
						saidheader = true;
						Com_Printf("Available Demos:\n");
					}

					Com_Printf("%s\n", colon);
				}
				else if (!strcmp(start, "ASOURCE"))
				{
					//
					// Print sources.
					//

					if (!saidheader)
					{
						saidheader = true;
						Com_Printf("Available Sources:\n");
					}

					Com_Printf("%s\n", colon);
				}
				else if (!strcmp(start, "AUTH"))
				{
					strlcpy(authmethod, colon, sizeof(authmethod));
				}
				else if (!strcmp(start, "CHALLENGE"))
				{
					strlcpy(challenge, colon, sizeof(challenge));
				}
				else if (!strcmp(start, "BEGIN"))
				{
					streamavailable = true;
				}
				else if (!strcmp(start, QTV_EZQUAKE_EXT))
				{
					qtv_ezquake_ext = atoi(colon);
				}
			}
			else
			{
				// What follows this is a stream.
				if (!strcmp(start, "BEGIN"))
				{
					streamavailable = true;
				}
				else if (!strncmp(start, "QTVSV ", 6))
				{
//					Com_Printf("QTVSV HEADER: %s\n", start);
				}
			}

			// From start to end, we have a line.
			start = end + 1;
		}

		end++;
	}

	// Get the size of the stream chunk.
	chunk_size = qtvrequestsize - (end - qtvrequestbuffer);

	if (chunk_size < 0)
	{
		Com_Printf("Error while parsing qtv request\n");
		QTV_CloseRequest(true);
		return;
	}

	// drop header
	qtvrequestsize = chunk_size;
	memmove(qtvrequestbuffer, end, qtvrequestsize);

//	Com_Printf("memmove: %d\n", qtvrequestsize);

	// We found a stream.
	if (streamavailable)
	{
		// Start playing the QTV stream.
		CL_QTVPlay(qtvrequest, qtvrequestbuffer, qtvrequestsize);
		cls.qtv_svversion = svversion;
		cls.qtv_ezquake_ext = qtv_ezquake_ext;
		qtvrequest = NULL;

		return;
	}

	// we need send auth now
	if (authmethod[0])
	{
		char connrequest[2048];

		if (!strcmp(authmethod, "PLAIN"))
		{
			strlcpy(connrequest, QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM), sizeof(connrequest));
			strlcat(connrequest, "AUTH: PLAIN\nPASSWORD: \"", sizeof(connrequest));
			strlcat(connrequest, qtvpassword, sizeof(connrequest));
			strlcat(connrequest, "\"\n", sizeof(connrequest));
			strlcat(connrequest, cls.qtv_source, sizeof(connrequest));
			strlcat(connrequest, "\n", sizeof(connrequest));

			VFS_WRITE(qtvrequest, connrequest, strlen(connrequest));

			return;
		}
		else if (!strcmp(authmethod, "SHA3_512"))
		{
			if (strlen(challenge)>=63)
			{
				sha3_context c;
				const uint8_t *byte_hash;

				sha3_Init512(&c);
				sha3_Update(&c, challenge, strlen(challenge));
				sha3_Update(&c, qtvpassword, strlen(qtvpassword));
				byte_hash = sha3_Finalize(&c);
				sha3_512_ByteToHex(hash, byte_hash);
				snprintf(connrequest, sizeof(connrequest),
					"%s" "AUTH: SHA3_512\nPASSWORD: \"%s\"\n\n", QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM), hash);

				VFS_WRITE(qtvrequest, connrequest, strlen(connrequest));

				return;
			}

			Com_Printf("Wrong challenge for AUTH: %s\n", authmethod);
		}
		else if (!strcmp(authmethod, "CCITT"))
		{
			if (strlen(challenge)>=32)
			{
				unsigned short crcvalue;

				snprintf(hash, sizeof(hash), "%s%s", challenge, qtvpassword);
				crcvalue = CRC_Block((byte *)hash, strlen(hash));
				snprintf(hash, sizeof(hash), "0x%X", (unsigned int)CRC_Value(crcvalue));
				snprintf(connrequest, sizeof(connrequest), 
					"%s" "AUTH: CCITT\nPASSWORD: \"%s\"\n\n", QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM), hash);

				VFS_WRITE(qtvrequest, connrequest, strlen(connrequest));

				return;
			}

			Com_Printf("Wrong challenge for AUTH: %s\n", authmethod);
		}
		else if (!strcmp(authmethod, "MD4"))
		{
			if (strlen(challenge)>=8)
			{
				unsigned int md4sum[4];

				snprintf(hash, sizeof(hash), "%s%s", challenge, qtvpassword);
				Com_BlockFullChecksum (hash, strlen(hash), (unsigned char*)md4sum);
				snprintf(hash, sizeof(hash), "%X%X%X%X", md4sum[0], md4sum[1], md4sum[2], md4sum[3]);
				snprintf(connrequest, sizeof(connrequest), 
					"%s" "AUTH: MD4\nPASSWORD: \"%s\"\n\n", QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM), hash);

				VFS_WRITE(qtvrequest, connrequest, strlen(connrequest));

				return;
			}

			Com_Printf("Wrong challenge for AUTH: %s\n", authmethod);
		}
		else if (!strcmp(authmethod, "NONE"))
		{
			snprintf(connrequest, sizeof(connrequest),
					"%s" "AUTH: NONE\nPASSWORD: \n\n", QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM));

			VFS_WRITE(qtvrequest, connrequest, strlen(connrequest));

			return;
		}
		else
		{
			Com_Printf("Unknown auth method %s\n", authmethod);
		}
	}

	QTV_CloseRequest(true);
}

/*
 * Queries a QTV proxy for a list of available stream sources or demos
 * This function is used for both for qtvlist and qtvdemolist
 */
void CL_QTVList_f (void)
{
	char *connrequest;
	vfsfile_t *newf;
	qbool qtvlist = !strcmp("qtv_query_sourcelist", Cmd_Argv(0));

	if (Cmd_Argc() < 2) {
		Com_Printf("Usage: %s hostname[:port] [password]\n", Cmd_Argv(0));
		return;
	}

	// Open the TCP connection to the QTV proxy.
	newf = FS_OpenTCP(Cmd_Argv(1));
	if (newf == NULL) {
		Com_Printf("Couldn't connect to proxy\n");
		return;
	}

	strlcpy(qtvpassword, Cmd_Argv(2), sizeof(qtvpassword));

	// Send the version of QTV the client supports.
	connrequest = QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM);
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	// Get a source list from the server.
	connrequest = qtvlist ? "SOURCELIST\n" : "DEMOLIST\n";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	// Send our userinfo
	connrequest = "USERINFO: ";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	connrequest = cls.userinfo;
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	connrequest =	"\n";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	/* if we use pass, then send our supported auth methods */
	if (qtvpassword[0]) {
		connrequest = "AUTH: SHA3_512\n" "AUTH: MD4\n" "AUTH: CCITT\n" "AUTH: PLAIN\n" "AUTH: NONE\n";
		VFS_WRITE(newf, connrequest, strlen(connrequest));
	}

	/* "\n\n" will end the session */
	connrequest = "\n";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	/* Close any old request that might still be open */
	QTV_CloseRequest(true);

	/* Set the current connection to be the QTVRequest to be used later */
	qtvrequest = newf;
}

//
// Plays a QTV stream.
//
void CL_QTVPlay (vfsfile_t *newf, void *buf, int buflen)
{
	// End any current game.
	Host_EndGame();

	// Close the old playback file just in case, and
	// open the "network file" for QTV playback.
	if (playbackfile)
		VFS_CLOSE(playbackfile);
	playbackfile = newf;

	// Reset multiview track slots
	CL_MultiviewDemoStart ();

	// We're now playing a demo.
	cls.demoplayback	= true;
	cls.mvdplayback		= QTV_PLAYBACK;
	cls.nqdemoplayback	= false;
#ifdef PROTOCOL_VERSION_FTE
	cls.fteprotocolextensions_offered = CL_SupportedFTEExtensions();
#endif

	// Init playback buffers.
	CL_Demo_PB_Init(buf, buflen);

	// NetQuake demo support.
	if (cls.nqdemoplayback)
	{
		NQD_StartPlayback (); // Maybe some day QTV will stream NQ demos too...
	}

	// Setup demo playback for the netchan.
	cls.state = ca_demostart;
	Netchan_Setup (NS_CLIENT, &cls.netchan, net_from, 0, 0);
	cls.demotime = 0;
	demostarttime = -1.0;
	olddemotime = nextdemotime = 0;
	cls.findtrack = true;

	cls.qtv_donotbuffer = true; // do not try buffering before "skins" not received

	bufferingtime = 0; // with eztv it correct, since eztv do not send data before we complete connection, so prebuffering is pointless

	// Used for knowing who messages is directed to in MVD's.
	cls.lastto = cls.lasttype = 0;

	CL_ClearPredict();

	// Recording not allowed during mvdplayback.
	if (cls.mvdplayback && cls.demorecording) {
		CL_Stop_f();
	}

	MVD_Initialise();
	TP_ExecTrigger ("f_demostart");

	Com_Printf("Attempting to stream QTV data, buffer is %.1fs\n", (double)(QTVBUFFERTIME));
}

static char prev_qtv_connrequest[512]; /* FIXME: Stupid name, it might as well be ACTUAL streaming address */
static char prev_qtv_password[128];

char *CL_QTV_GetCurrentStream(void)
{
	if (cls.mvdplayback == QTV_PLAYBACK) {
		if (prev_qtv_connrequest[0]) {
			return &prev_qtv_connrequest[0];
		}
	}
	/* Not connected to QTV, no address then */
	return NULL;
}

//
// Reconnects to the previous QTV.
//
void CL_QTVReconnect_f (void)
{
	if (!prev_qtv_connrequest[0])
	{
		Com_Printf("No previous QTV proxy available to connect to.\n");
		return;
	}

	Cbuf_AddText(va("qtvplay %s %s\n", prev_qtv_connrequest, prev_qtv_password));
}

// checks if the argument is of the form http://quakeworld.fi:28000/watch.qtv?sid=8
// if so, issue a new qtvplay command with stream@hostname:port format
static qbool CL_QTVPlay_URL_format(void)
{
	const char *prefix = strstr(Cmd_Argv(1), "http://");
	const char *docpart = strstr(Cmd_Argv(1), "/watch.qtv?sid=");

	if (prefix && docpart && prefix == Cmd_Argv(1) && prefix < docpart) {
		int streamid = Q_atoi(docpart + strlen("/watch.qtv?sid="));
		int hostnamelen = docpart - prefix - strlen("http://");
		Cbuf_AddText(va("qtvplay %d@%.*s\n", streamid, hostnamelen, Cmd_Argv(1) + strlen("http://")));
		return true;
	}
	else {
		return false;
	}
}

//
// Start playback of a QTV stream.
//
void CL_QTVPlay_f (void)
{
	char *connrequest;
	vfsfile_t *newf;
	char stream_host[1024] = {0}, *stream, *host;

	// Show usage.
	if (Cmd_Argc() < 2) {
		Com_Printf("Usage: qtvplay [stream@]hostname[:port] [password]\n");
		Com_Printf("Use [IPv6]:port for an IPv6 address.\n");
		return;
	}

	if (CL_QTVPlay_URL_format()) {
		return;
	}

	strlcpy(qtvpassword, Cmd_Argv(2), sizeof(qtvpassword));

	// The stream address.
	connrequest = Cmd_Argv(1);

	// We've succesfully connected to a QTV proxy, save the connrequest string so we can use it to reconnect.
	strlcpy(prev_qtv_connrequest, connrequest, sizeof(prev_qtv_connrequest));
	strlcpy(prev_qtv_password, qtvpassword, sizeof(prev_qtv_password));

	//
	// If a "#" is at the beginning of the given address it refers to a .qtv file.
	//
	if (*connrequest == '#')
	{
		#define QTV_FILE_STREAM     1
		#define QTV_FILE_JOIN       2
		#define QTV_FILE_OBSERVE    3
		#define QTV_FILE_CHALLENGE  4
		int match = 0;

		char buffer[1024];
		char *s;
		FILE *f;

		// Try to open the .qtv file.
		f = fopen(connrequest + 1, "rt");
		if (!f)
		{
			Com_Printf("qtvplay: can't open file %s\n", connrequest + 1);
			return;
		}

		//
		// Read the entire .qtv file and execute the approriate commands
		// Stream, join or observe.
		//
		while (!feof(f))
		{
			if (fgets(buffer, sizeof(buffer) - 1, f) == NULL) {
				Com_Printf("Error reading the QTV file.\n");
				break;
			}

			if (!strncmp(buffer, "Stream=", 7) || !strncmp(buffer, "Stream:", 7))
			{
				match = QTV_FILE_STREAM;
			}

			if (!strncmp(buffer, "Join=", 5) || !strncmp(buffer, "Join:", 5))
			{
				match = QTV_FILE_JOIN;
			}

			if (!strncmp(buffer, "Observe=", 8) || !strncmp(buffer, "Observe:", 8))
			{
				match = QTV_FILE_OBSERVE;
			}

			if (!strncmp(buffer, "Challenge=", 10) || !strncmp(buffer, "Challenge:", 10))
			{
				match = QTV_FILE_CHALLENGE;
			}

			// We found a match in the .qtv file.
			if (match)
			{
				// Strip new line chars.
				for (s = buffer + strlen(buffer)-1; s >= buffer; s--)
				{
					if (*s == '\r' || *s == '\n')
					{
						*s = 0;
					}
					else
					{
						break;
					}
				}

				// Skip the title part.
				s = buffer;
				while(*s && *s != ':' && *s != '=') {
					s++;
				}
				if (*s) {
					s++;
				}

				// Remove any leading white spaces.
				while(*s && *s <= ' ')
				{
					s++;
				}

				// Call the appropriate commands based on the match.
				switch (match)
				{
					case QTV_FILE_STREAM :
						Cbuf_AddText(va("qtvplay \"%s\"\n", s));
						break;
					case QTV_FILE_JOIN :
						Cbuf_AddText(va("join \"%s\"\n", s));
						break;
					case QTV_FILE_OBSERVE :
						Cbuf_AddText(va("observe \"%s\"\n", s));
						break;
					case QTV_FILE_CHALLENGE:
						// URL is passed in, it needs to be further processed by the qwurl command
						Cbuf_AddText(va("qwurl \"%s\"\n", s));
						break;
				}

				// Break the while-loop we found what we want.
				break;
			}
		}

		// Close the file.
		fclose(f);
		return;
	}

	// The argument is the host address for the QTV server.

	// Find the position of the last @ char in the connection string,
	// this is when the user specifies a specific stream # on the QTV proxy
	// that he wants to stream. Default is to stream the first one.
	// [stream@]hostname[:port]
	// (QTV proxies can be chained, so we must get the last @)
	// In other words split stream and host part

	// Chain through qtv_proxyaddr unless the address is already chained (has more than one @).
	if (qtv_proxyaddr.string[0] && strncmp(connrequest, "tcp:", 4) && strchr(connrequest, '@') == strchrrev(connrequest, '@'))
		snprintf(stream_host, sizeof(stream_host), "tcp:%s@%s", connrequest, qtv_proxyaddr.string);
	else
		strlcpy(stream_host, connrequest, sizeof(stream_host));

	connrequest = strchrrev(stream_host, '@');
	if (connrequest)
	{
		stream = stream_host;		// Stream part.
		connrequest[0] = 0;			// Truncate.
		host   = connrequest + 1;	// Host part.
	}
	else
	{
		stream = "";				// Use default stream, user not specifie stream part.
		host   = stream_host;		// Arg is just host.
	}

	// Open a TCP socket to the specified host.
	CL_StopPlayback();
	newf = FS_OpenTCP(host);

	// Failed to open the connection.
	if (!newf)
	{
		Com_Printf("Couldn't connect to proxy %s\n", host);
		return;
	}

	// Send a QTV request to the proxy.
	connrequest = QTV_CL_HEADER(QTV_VERSION, QTV_EZQUAKE_EXT_NUM);
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	// If the user specified a specific stream such as "5@hostname:port"
	// we need to send a SOURCE request.
	if (stream[0]) {
		strlcpy(cls.qtv_source, "SOURCE: ", sizeof(cls.qtv_source));
		strlcat(cls.qtv_source, stream, sizeof(cls.qtv_source));
		strlcat(cls.qtv_source, "\n", sizeof(cls.qtv_source));

		VFS_WRITE(newf, cls.qtv_source, strlen(cls.qtv_source));
	}
	else {
		memset(cls.qtv_source, 0, sizeof(cls.qtv_source));
	}

	// Send our userinfo
	connrequest = "USERINFO: ";
	VFS_WRITE(newf, connrequest, strlen(connrequest));
	connrequest = cls.userinfo;
	VFS_WRITE(newf, connrequest, strlen(connrequest));
	connrequest =	"\n";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	// if we use pass, then send our supported auth methods
	if (qtvpassword[0])
	{
		connrequest =
						"AUTH: SHA3_512\n"
						"AUTH: MD4\n"
						"AUTH: CCITT\n"
						"AUTH: PLAIN\n"
						"AUTH: NONE\n";

		VFS_WRITE(newf, connrequest, strlen(connrequest));
	}

	// Two \n\n tells the server we're done.
	connrequest =	"\n";
	VFS_WRITE(newf, connrequest, strlen(connrequest));

	// We're finished requesting, but not done yet so save the
	// socket for the actual streaming :)
	QTV_CloseRequest(false);
	qtvrequest = newf;
}


//=============================================================================
//								DEMO TOOLS
//=============================================================================

//
// Sets the playback speed of a demo.
//
void CL_Demo_SetSpeed_f (void)
{
	extern cvar_t cl_demospeed;

	if (Cmd_Argc() != 2)
	{
		Com_Printf("Usage: %s [speed %%]\n", Cmd_Argv(0));
		return;
	}

	Cvar_SetValue(&cl_demospeed, atof(Cmd_Argv(1)) / 100.0);
}

//
// Cleans up after demo has been rewound to the correct point
//
void CL_Demo_Stop_Rewinding(void) 
{
	// Make sure we keep our tracked players after rewinding.
	CL_MultiviewDemoStopRewind ();

	if (rewind_spec_track >= 0) 
	{
		Cam_Lock(rewind_spec_track);
	}
	else 
	{
		// Switch to free-floating camera and restore view
		Cam_Unlock();
		Cam_Pos_Set(rewind_pos[0], rewind_pos[1], rewind_pos[2]);
		Cam_Angles_Set(rewind_angle[0], rewind_angle[1], rewind_angle[2]);
	}
	cls.findtrack		= false;

	R_ClearParticles();
	cls.demorewinding   = false;
}

// 
// Checks if demo needs to be rewound to previous point in time
//
void CL_Demo_Check_For_Rewind(double nextdemotime)
{
	// If we're seeking and our seek destination is in the past we need to rewind.
	if (cls.demoseeking && !cls.demorewinding && (cls.demotime < nextdemotime))
	{
		// Rewinding replays the demo from the start, including the signon.
		if (cls.demorecording || cls.mvdrecording) {
			Com_Printf("Stopping demo recording before rewinding.\n");
			if (cls.mvdrecording)
				CL_StopMvd_f();
			if (cls.demorecording)
				CL_Stop_f();
		}

		// Restart playback from the start of the file and then demo seek to the rewind spot.
		VFS_SEEK(playbackfile, 0, SEEK_SET);

		// We need to save track information.
		CL_MultiviewDemoStartRewind ();
		rewind_spec_track = WhoIsSpectated(); //spec_track;

		cls.findtrack = false;
		VectorCopy(cl.viewangles, rewind_angle);
		VectorCopy(cl.simorg, rewind_pos);

		// Restart the demo from scratch.
		CL_DemoPlaybackInit();

		cls.demopackettime  = 0.0;
		cls.demorewinding   = true;
	}
	
	if (cls.demorewinding)
	{
		// If we've reached active state, we can set the new demotime
		// to trigger the demo seek to the desired location.
		// Before we're active, cl.demotime will just get overwritten.
		if (cls.state >= ca_active)
		{
			cls.demotime = demostarttime + cls.demo_rewindtime;
			cls.demoseeking = DST_SEEKING_NORMAL;
			//cls.demorewinding = false;

			// We have now finished restarting the demo and will now seek
			// to the new demotime just like we do when seeking forward.
		}
	}
}

//
// Jumps to a specified time in a demo.
//
void CL_Demo_Jump_f (void)
{
    int seconds = 0, seen_col, relative = 0;
    char *text, *s;
	static char *usage_message = "Usage: %s [+|-][m:]<s> (seconds)\n";

	// Cannot jump without playing demo.
	if (!cls.demoplayback)
	{
		Com_Printf("Error: not playing a demo\n");
        return;
	}

	if (cls.mvdplayback == QTV_PLAYBACK)
	{
		Com_Printf("Error: cannot jump during QTV playback.\n");
		return;
	}

	// Must be active to jump.
	if (cls.state < ca_active)
	{
		Com_Printf("Error: demo must be active first\n");
		return;
	}

	// Show usage.
    if (Cmd_Argc() != 2)
	{
        Com_Printf(usage_message, Cmd_Argv(0));
        return;
    }

	// Get the jump string.
    text = Cmd_Argv(1);

	//
	// Parse which direction we're jumping in if
	// we're jumping relativly based on the current time.
	//
	if (text[0] == '-')
	{
		// Jumping backwards.
		text++;
		relative = -1;
	}
	else if (text[0] == '+')
	{
		// Jumping forward.
		text++;
		relative = 1;
	}
	else if (!isdigit(text[0]))
	{
		// Incorrect input, show usage message.
        Com_Printf(usage_message, Cmd_Argv(0));
        return;
	}

	// Find the number of colons (max 2 allowed) and make sure
	// we only have digits in the string.
	for (seen_col = 0, s = text; *s; s++)
	{
		if (*s == ':')
		{
			seen_col++;
		}
		else if (!isdigit(*s))
		{
			// Not a digit, show usage message.
			Com_Printf(usage_message, Cmd_Argv(0));
			return;
		}

		if (seen_col >= 2)
		{
			// More than two colons found, show usage message.
			Com_Printf(usage_message, Cmd_Argv(0));
			return;
		}
	}

	// If there's at least 1 colon we know everything
	// before it is minutes, so add it them to our jump time.
    if (strchr(text, ':'))
	{
        seconds += 60 * atoi(text);
        text = strchr(text, ':') + 1;
    }

	// The numbers after the first colon will be seconds.
    seconds += atoi(text);

	CL_Demo_Jump(seconds, relative, DST_SEEKING_NORMAL);
}

//
// Jumps to a specified time in a demo.
//
void CL_Demo_Jump_Mark_f (void)
{
	int seconds = 99999; // as far as possible, we have NO idea about time, we search MARK

	// Cannot jump without playing demo.
	if (!cls.demoplayback)
	{
		Com_Printf("Error: not playing a demo\n");
        return;
	}

	// Must be active to jump.
	if (cls.state < ca_active)
	{
		Com_Printf("Error: demo must be active first\n");
		return;
	}

	CL_Demo_Jump(seconds, 0, DST_SEEKING_DEMOMARK);
}

void CL_Demo_Jump_End_f(void)
{
	int target_time;

	// Cannot jump without playing demo.
	if (!cls.demoplayback) {
		Com_Printf("Error: not playing a demo\n");
		return;
	}

	// Must be active to jump.
	if (cls.state < ca_active) {
		Com_Printf("Error: demo must be active first\n");
		return;
	}

	target_time = (cls.demoplayback ? (int)ceil(CL_GetDemoLength()) - 2 : 0);
	if (target_time - (cls.demotime - demostarttime) < (cl.intermission ? 10 : 2)) {
		Com_Printf("Error: too close to end of demo\n");
		return;
	}

	CL_Demo_Jump(target_time, 0, DST_SEEKING_END);
}

static void CL_Demo_Jump_Status_Free (demoseekingstatus_condition_t *condition)
{
	if (condition == NULL)
		return;

	CL_Demo_Jump_Status_Free(condition->or);
	CL_Demo_Jump_Status_Free(condition->and);

	Q_free(condition);
}

static demoseekingstatus_condition_t *CL_Demo_Jump_Status_Condition_New (demoseekingstatus_matchtype_t type, int stat, int value)
{
	demoseekingstatus_condition_t *condition = Q_malloc(sizeof(demoseekingstatus_condition_t));

	condition->type = type;
	condition->stat = stat;
	condition->value = value;
	condition->or = NULL;
	condition->and = NULL;

	return condition;
}

static void CL_Demo_Jump_Status_Condition_Negate (demoseekingstatus_condition_t *condition)
{
	switch (condition->type) {
		case DEMOSEEKINGSTATUS_MATCH_EQUAL:
			condition->type = DEMOSEEKINGSTATUS_MATCH_NOT_EQUAL;
			break;
		case DEMOSEEKINGSTATUS_MATCH_NOT_EQUAL:
			condition->type = DEMOSEEKINGSTATUS_MATCH_EQUAL;
			break;
		case DEMOSEEKINGSTATUS_MATCH_LESS_THAN:
			condition->type = DEMOSEEKINGSTATUS_MATCH_GREATER_THAN;
			condition->value -= 1;
			break;
		case DEMOSEEKINGSTATUS_MATCH_GREATER_THAN:
			condition->type = DEMOSEEKINGSTATUS_MATCH_LESS_THAN;
			condition->value += 1;
			break;
		case DEMOSEEKINGSTATUS_MATCH_BIT_ON:
			condition->type = DEMOSEEKINGSTATUS_MATCH_BIT_OFF;
			break;
		case DEMOSEEKINGSTATUS_MATCH_BIT_OFF:
			condition->type = DEMOSEEKINGSTATUS_MATCH_BIT_ON;
			break;
		default:
			assert(false);
			break;
	}
}

static qbool CL_Demo_Jump_Status_Match (demoseekingstatus_condition_t *condition)
{
	if (condition->or && CL_Demo_Jump_Status_Match(condition->or))
		return true;

	switch (condition->type) {
		case DEMOSEEKINGSTATUS_MATCH_EQUAL:
			if (cl.stats[condition->stat] != condition->value)
				return false;
			break;
		case DEMOSEEKINGSTATUS_MATCH_NOT_EQUAL:
			if (cl.stats[condition->stat] == condition->value)
				return false;
			break;
		case DEMOSEEKINGSTATUS_MATCH_LESS_THAN:
			if (cl.stats[condition->stat] >= condition->value)
				return false;
			break;
		case DEMOSEEKINGSTATUS_MATCH_GREATER_THAN:
			if (cl.stats[condition->stat] <= condition->value)
				return false;
			break;
		case DEMOSEEKINGSTATUS_MATCH_BIT_ON:
			if (!(cl.stats[condition->stat] & condition->value))
				return false;
			break;
		case DEMOSEEKINGSTATUS_MATCH_BIT_OFF:
			if (cl.stats[condition->stat] & condition->value)
				return false;
			break;
		default:
			assert(false);
			return false;
	}

	if (condition->and != NULL) {
		return CL_Demo_Jump_Status_Match(condition->and);
	} else {
		return true;
	}
}

void CL_Demo_Jump_Status_Check (void)
{
	if (CL_Demo_Jump_Status_Match(cls.demoseekingstatus.conditions)) {
		if (cls.demoseekingstatus.non_matching_found) {
			CL_Demo_Jump_Status_Free(cls.demoseekingstatus.conditions);
			cls.demoseekingstatus.conditions = NULL;
			cls.demoseeking = DST_SEEKING_FOUND;
		}
	} else if (!cls.demoseekingstatus.non_matching_found) {
		cls.demoseekingstatus.non_matching_found = true;
	}
}

static int CL_Demo_Jump_Status_Parse_Weapon (const char *arg)
{
	if (!strcasecmp("axe", arg)) {
		return IT_AXE;
	} else if (!strcasecmp("sg", arg)) {
		return IT_SHOTGUN;
	} else if (!strcasecmp("ssg", arg)) {
		return IT_SUPER_SHOTGUN;
	} else if (!strcasecmp("ng", arg)) {
		return IT_NAILGUN;
	} else if (!strcasecmp("sng", arg)) {
		return IT_SUPER_NAILGUN;
	} else if (!strcasecmp("gl", arg)) {
		return IT_GRENADE_LAUNCHER;
	} else if (!strcasecmp("rl", arg)) {
		return IT_ROCKET_LAUNCHER;
	} else if (!strcasecmp("lg", arg)) {
		return IT_LIGHTNING;
	} else {
		return 0;
	}
}

static int CL_Demo_Jump_Status_Parse_Constraint (const char *arg, int *value)
{
	if (strlen(arg) < 2)
		return -1;

	*value = Q_atoi(arg+1);

	switch (arg[0]) {
		case '=':
			return DEMOSEEKINGSTATUS_MATCH_EQUAL;
		case '<':
			return DEMOSEEKINGSTATUS_MATCH_LESS_THAN;
		case '>':
			return DEMOSEEKINGSTATUS_MATCH_GREATER_THAN;
		default:
			return -1;
	}
}

//
// Jumps to a point in demo based on the status of player in POV
//
static void CL_Demo_Jump_Status_f (void)
{
	int i;
	qbool or = false;
	demoseekingstatus_condition_t *parent = NULL;

	if (Cmd_Argc() < 2) {
		Com_Printf("Usage: %s <conditions>\n", Cmd_Argv(0));
		Com_Printf("\n");
		Com_Printf("Skip forward in the demo until the conditions based on the player in POV are met.\n");
		Com_Printf("\n");
		Com_Printf("Valid conditions are:\n");
		Com_Printf("  Weapon, armor and powerup names (rl, ya, quad etc.), for items held\n");
		Com_Printf("  Weapon names with + in front (+rl), for the weapon in hand\n");
		Com_Printf("  Constraints on health, armor and ammo held with syntax id=value, id<value or id>value\n");
		Com_Printf("    The id can be h for health, a for armor, s for shells, n for nails, r for rockets or c for cells\n");
		Com_Printf("  All the conditions can be negated by inserting a ! character in front\n");
		Com_Printf("  Special value \"or\" can be used to connect two conditions requiring only one of them to be true\n");
		Com_Printf("\n");
		Com_Printf("Example: %s h<1 +rl or +lg\n", Cmd_Argv(0));
		Com_Printf("  Skip to the next position where player in the POV drops a RL or LG pack\n");
		return;
	}

	// Cannot jump without playing demo.
	if (!cls.demoplayback) {
		Com_Printf("Error: not playing a demo\n");
		return;
	}

	// Must be active to jump.
	if (cls.state < ca_active) {
		Com_Printf("Error: demo must be active first\n");
		return;
	}

	cls.demoseekingstatus.non_matching_found = false;
	CL_Demo_Jump_Status_Free(cls.demoseekingstatus.conditions);
	cls.demoseekingstatus.conditions = NULL;

	for (i = 1; i < Cmd_Argc(); i++) {
		demoseekingstatus_condition_t *condition = NULL;
		qbool neg = false;
		char *arg = Cmd_Argv(i);
		int weapon, value;
		int type;

		if (!strcasecmp("or", arg)) {
			if (cls.demoseekingstatus.conditions == NULL) {
				Com_Printf("Error: or can't be the first argument\n");
				return;
			}
			or = true;
			continue;
		}

		if (arg[0] == '!') {
			neg = true;
			arg++;
		}

		if ((weapon = CL_Demo_Jump_Status_Parse_Weapon(arg)) != 0) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, weapon);
		} else if (arg[0] == '+' && (weapon = CL_Demo_Jump_Status_Parse_Weapon(arg+1)) != 0) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_EQUAL, STAT_ACTIVEWEAPON, weapon);
		} else if (arg[0] == 'h' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_HEALTH, value);
		} else if (arg[0] == 'a' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_ARMOR, value);
		} else if (arg[0] == 's' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_SHELLS, value);
		} else if (arg[0] == 'n' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_NAILS, value);
		} else if (arg[0] == 'r' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_ROCKETS, value);
		} else if (arg[0] == 'c' && (type = CL_Demo_Jump_Status_Parse_Constraint(arg+1, &value)) >= 0) {
			condition = CL_Demo_Jump_Status_Condition_New(type, STAT_CELLS, value);
		} else if (!strcasecmp("ga", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_ARMOR1);
		} else if (!strcasecmp("ya", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_ARMOR2);
		} else if (!strcasecmp("ra", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_ARMOR3);
		} else if (!strcasecmp("quad", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_QUAD);
		} else if (!strcasecmp("ring", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_INVISIBILITY);
		} else if (!strcasecmp("pent", arg)) {
			condition = CL_Demo_Jump_Status_Condition_New(DEMOSEEKINGSTATUS_MATCH_BIT_ON, STAT_ITEMS, IT_INVULNERABILITY);
		} else {
			Com_Printf("Error: unknown condition: %s\n", Cmd_Argv(i));
			CL_Demo_Jump_Status_Free(cls.demoseekingstatus.conditions);
			cls.demoseekingstatus.conditions = NULL;
			return;
		}

		if (neg)
			CL_Demo_Jump_Status_Condition_Negate(condition);

		if (parent != NULL) {
			if (or) {
				parent->or = condition;
			} else {
				parent->and = condition;
			}
		} else {
			cls.demoseekingstatus.conditions = condition;
		}
		parent = condition;
		or = false;
	}

	CL_Demo_Jump(99999, 0, DST_SEEKING_STATUS);
}


//
// Jumps to a specified time in a demo. Time specified in seconds.
//
void CL_Demo_Jump(double seconds, int relative, demoseekingtype_t seeking)
{
	// Calculate the new demo time we want to jump to.
	double initialtime = (cls.nqdemoplayback ? cl.servertime : cls.demotime);
	double newdemotime = relative ? (initialtime + (relative * seconds)) : (demostarttime + seconds);

	// Only interpolate between frames already read. A mark or status search
	// still needs to finish the seek and clear effects from before the jump.
	if (cls.mvdplayback == MVD_FILE_PLAYBACK && !cls.demorewinding
	    && seeking == DST_SEEKING_NORMAL && cls.demoseeking != DST_SEEKING_FOUND
	    && olddemotime < newdemotime && newdemotime <= cls.demopackettime) {
		seeking = DST_SEEKING_NONE;
	}

	// Several jumps can be queued before playback checks whether it needs to rewind.
	cls.demo_rewindtime = newdemotime - demostarttime;
	cls.demotime = newdemotime;
	cls.demoseeking = seeking;
	Con_ClearNotify ();
}

double Demo_GetSpeed(void)
{
	if (cls.mvdplayback == QTV_PLAYBACK) {
		return qtv_demospeed;
	}

	return bound(0, cl_demospeed.value, 20);
}

qbool qtv_playback_paused;

void Demo_AdjustSpeed(void)
{
	if (cls.mvdplayback == QTV_PLAYBACK) {
		if (qtv_playback_paused) {
			qtv_demospeed = 0;
			return;
		}

		if (qtv_adjustbuffer.integer) {
			int				ms;
			double			demospeed, desired, current;

			Demo_BufferSize(&ms);

			desired = max(0.5, QTVBUFFERTIME); // well, we need some reserve for adjusting
			current = 0.001 * ms;

			// adjustbuffer 1 (original): adjustments are made based on % of buffer filled
			if (qtv_adjustbuffer.integer != 2) {
				// qqshka: this is linear version
				demospeed = current / desired;

				// if you unwilling constant speed change, then you can set range with qtv_adjustlowstart and qtv_adjusthighstart
				if (demospeed > bound(0, qtv_adjustlowstart.value, 1) && demospeed < max(1, qtv_adjusthighstart.value)) {
					demospeed = 1;
				}
			}
			else {
				// adjustments made to keep within 0.5 seconds of target buffertime
				float minimum = max(0.5, desired - 0.5);
				float maximum = minimum + 1.0;
				float diff;

				current = bound(minimum, current, maximum);

				// Smootherstep
				if (current < desired) {
					// Slow down
					diff = desired - current;
					diff = diff * diff * diff * (diff * (diff * 6 - 15) + 10);
					demospeed = 1 - diff;
				}
				else {
					// Speed up
					diff = current - desired;
					diff = diff * diff * diff * (diff * (diff * 6 - 15) + 10);
					demospeed = 1 + diff;
				}
			}

			// bound demospeed
			demospeed = bound(qtv_adjustminspeed.value, demospeed, qtv_adjustmaxspeed.value);

			qtv_demospeed = demospeed;
			return;
		}

		if (!qtv_allow_pause.value) {
			qtv_demospeed = 1;
			return;
		}
	}
	
	qtv_demospeed = bound(0, cl_demospeed.value, 20);
}

// 
void CL_QTVFixUser_f(void) {
	int uid, i;
	char newuserinfo[MAX_INFO_STRING] = { 0 };
	char* newName = NULL;
	char* newTeam = NULL;
	int topcolor = 0;
	int bottomcolor = 0;
	qbool isSpectator = (Cmd_Argc() >= 3 && !strcmp(Cmd_Argv(2), "spectator"));
	qbool isPlayer = (Cmd_Argc() >= 3 && !strcmp(Cmd_Argv(2), "player"));

	if (!cls.demoplayback || cls.mvdplayback != QTV_PLAYBACK) {
		Com_Printf("Only valid when viewing QTV streams.", Cmd_Argv(0));
		return;
	}

	if (Cmd_Argc() <= 3 || !(isSpectator || isPlayer)) {
		Com_Printf("Usage: %s <userid> <spectator | player> <name> [team] [topcolor] [bottomcolor]\n", Cmd_Argv(0));
		Com_Printf("This allows you to directly set user info fields on bugged QTV streams.\n");
		Com_Printf("------ ----- ----\n");
		Com_Printf("userid frags name\n");
		Com_Printf("------ ----- ----\n");
		for (i = 0; i < MAX_CLIENTS; i++) {
			if (cl.players[i].name[0] || cl.players[i].userinfo[0] || cl.players[i].frags) {
				Com_Printf("%6i %4i %s\n", cl.players[i].userid, cl.players[i].frags, cl.players[i].name);
			}
		}
		return;
	}

	uid = atoi(Cmd_Argv(1));
	newName = Cmd_Argv(3);
	newTeam = Cmd_Argc() <= 4 ? "" : Cmd_Argv(4);
	topcolor = Cmd_Argc() <= 5 ? 0 : atoi(Cmd_Argv(5));
	bottomcolor = Cmd_Argc() <= 6 ? topcolor : atoi(Cmd_Argv(6));

	for (i = 0; i < MAX_CLIENTS; i++) {
		if (!cl.players[i].name[0] && !cl.players[i].userinfo[0] && !cl.players[i].frags)
			continue;

		if (cl.players[i].userid == uid) {
			player_info_t* player = &cl.players[i];

			strcpy(newuserinfo, "\\*client\\QTVBug");
			strlcat(newuserinfo, "\\name\\", MAX_INFO_STRING);
			strlcat(newuserinfo, newName, MAX_INFO_STRING);

			if (isSpectator) {
				strlcat(newuserinfo, "\\*spectator\\1", MAX_INFO_STRING);
			}

			if (*newTeam) {
				strlcat(newuserinfo, "\\team\\", MAX_INFO_STRING);
				strlcat(newuserinfo, newTeam, MAX_INFO_STRING);
			}

			strlcat(newuserinfo, "\\topcolor\\", MAX_INFO_STRING);
			strlcat(newuserinfo, va("%d", topcolor), MAX_INFO_STRING);
			strlcat(newuserinfo, "\\bottomcolor\\", MAX_INFO_STRING);
			strlcat(newuserinfo, va("%d", bottomcolor), MAX_INFO_STRING);

			// Our scoreboard will set spectators to -999 frags for sorting, so reset and wait for server update
			if (player->spectator && player->frags == -999 && isPlayer)
				player->frags = 0;

			memset(player->userinfo, 0, sizeof(player->userinfo));
			strlcpy(player->userinfo, newuserinfo, MAX_INFO_STRING);
			CL_ProcessUserInfo(i, player, NULL);
			return;
		}
	}
	Com_Printf("User not in server.\n");
}

//
// Inits the demo cache and adds demo commands.
//
void CL_Demo_Init(void)
{
	int parm, democache_size;
	byte *democache_buffer;

	//
	// Init the demo cache if the user specified to use one.
	//
	democache_available = false;
	if ((parm = COM_CheckParm(cmdline_param_client_democache)) && parm + 1 < COM_Argc())
	{
		democache_size = Q_atoi(COM_Argv(parm + 1)) * 1024;
		democache_size = max(democache_size, DEMOCACHE_MINSIZE);
		if ((democache_buffer = (byte *) malloc (democache_size)))
		{
			Com_Printf_State (PRINT_OK, "Democache initialized (%.1f MB)\n", (float) (democache_size) / (1024 * 1024));
			SZ_Init(&democache, democache_buffer, democache_size);
			democache_available = true;
		}
		else
		{
			Com_Printf_State (PRINT_FAIL, "Democache allocation failed\n");
		}
	}

	//
	// Add demo commands.
	//
	Cmd_AddCommand ("record", CL_Record_f);
	Cmd_AddCommand ("recordqwd", CL_Record_f);
	Cmd_AddCommand ("stop", CL_Stop_f);
	Cmd_AddCommand ("stopqwd", CL_Stop_f);
	Cmd_AddCommand ("playdemo", CL_Play_f);
	Cmd_AddCommand ("timedemo", CL_TimeDemo_f);
	Cmd_AddCommand ("timedemo2", CL_TimeDemo_f);
	Cmd_AddCommand ("easyrecord", CL_EasyRecord_f);

	Cmd_AddCommand("demo_setspeed", CL_Demo_SetSpeed_f);
	Cmd_AddCommand("demo_jump", CL_Demo_Jump_f);
	Cmd_AddCommand("demo_jump_mark", CL_Demo_Jump_Mark_f);
	Cmd_AddCommand("demo_jump_status", CL_Demo_Jump_Status_f);
	Cmd_AddCommand("demo_jump_end", CL_Demo_Jump_End_f);
	Cmd_AddCommand("demo_controls", DemoControls_f);
	DemoExtension_Init();

	//
	// mvd "recording"
	//
	Cmd_AddCommand("mvdrecord", CL_RecordMvd_f);
	Cmd_AddCommand("mvdstop", CL_StopMvd_f);

	//
	// QTV commands.
	//
	Cmd_AddCommand ("qtvplay", CL_QTVPlay_f);
	Cmd_AddCommand ("qtv_query_sourcelist", CL_QTVList_f);
	Cmd_AddCommand ("qtv_query_demolist", CL_QTVList_f);
	Cmd_AddCommand ("qtvreconnect", CL_QTVReconnect_f);
	Cmd_AddCommand ("qtv_fixuser", CL_QTVFixUser_f);

	// Macros
	Cmd_AddMacro (macro_demoname, CL_Macro_DemoName_f);
	Cmd_AddMacro (macro_demolength, CL_Macro_DemoLength_f);

	Cvar_SetCurrentGroup(CVAR_GROUP_DEMO);
	Cvar_Register(&demo_format);
	Cvar_Register(&demo_dir);
	Cvar_Register(&demo_benchmarkdumps);
	Cvar_Register(&cl_startupdemo);
	Cvar_Register(&demo_jump_rewind);
	Cvar_Register(&cl_demo_qwd_delta);
	Cvar_Register(&demo_jump_skip_messages);

	Cvar_ResetCurrentGroup();
}

qbool CL_Demo_NotForTrackedPlayer(void)
{
	int tracknum = Cam_TrackNum();

	if (cls.lasttype == dem_multiple && ((tracknum == -1) || !(cls.lastto & (1u << tracknum))))
		return true;
	if (cls.lasttype == dem_single && ((tracknum == -1) || (cls.lastto != cl.spec_track)))
		return true;

	return false;
}

qbool CL_Demo_SkipMessage (qbool skip_if_seeking)
{
	if (!cls.demoplayback)
		return false;
	if (skip_if_seeking && cls.demoseeking)
		return true;
	if (!cls.mvdplayback)
		return false;

	return CL_Demo_NotForTrackedPlayer();
}

qbool SCR_QTVBufferToBeDrawn(int options)
{
	return (options == 1 && cls.mvdplayback == QTV_PLAYBACK) || (options > 1 && cls.mvdplayback && !FSMMAP_IsMemoryMapped(playbackfile));
}

int Demo_BufferSize(int* ms)
{
	return ConsistantMVDDataEx(stream_buffer, stream_buffer_cnt, ms, 0);
}
