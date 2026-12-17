/*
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

// server.h
#ifndef __SERVER_H__
#define __SERVER_H__

#include "progs.h"
#ifdef USE_PR2
#include "vm.h"
#include "pr2.h"
#include "g_public.h"
#endif

// FTE's MAX_SSPARTICLESPRE: svc_fte_precache and the client keep 1024
#define MAX_PARTICLE_PRECACHE 1024

// The server can send CSQC stats in slots 32 through 255.
#ifdef SV_HAS_CSQC
#define MAX_SV_STATS 256
#else
#define MAX_SV_STATS MAX_WIRE_STATS
#endif

#define CHAT_ICON_EXPERIMENTAL 1

#define	MAX_MASTERS 16 // max recipients for heartbeat packets

#define	MAX_SIGNON_BUFFERS 16

// sv_specprint stuff
#define SPECPRINT_CENTERPRINT	0x1
#define SPECPRINT_SPRINT	0x2
#define SPECPRINT_STUFFCMD	0x4

typedef enum {
	ss_dead,	// no map loaded
	ss_loading,	// spawning level edicts
	ss_active	// actively running
} server_state_t;
// some qc commands are only valid before the server has finished
// initializing (precache commands, static sounds / objects, etc)

typedef struct packet_s
{
	double		time;
	sizebuf_t	msg;
	byte		buf[MSG_BUF_SIZE]; // ?MAX_MSGLEN?
	struct packet_s *next;
} packet_t;

#define MAX_DELAYED_PACKETS 1024 // maxclients 32 * 77fps * max minping 0.3 = 739.2
#define MAP_NAME_LEN 64
typedef struct
{
	int demo_format;                    // Map-latched MVD format: -1 refused, 0 legacy, 1 RD.
	qbool demo_rd_predinfo;             // Map-latched full player prediction payloads in RD recordings.
	server_state_t	state;				// precache commands are only valid during load

	double		time;
	double		old_time;			// bumped by SV_Physics
	double      old_bot_time;       // bumped by SV_RunBots

	double		physicstime;		// last time physics was run

	int			lastcheck;			// used by PF_checkclient
	byte		*checkpvs;			// map-owned copy for the current checkclient selection
	double		lastchecktime;			// for monster ai

	int			paused;				// pause bits: 1=normal, 2=auto (single player), 3=both
	double		pausedsince;		// Sys_DoubleTime() when pause started

	qbool		loadgame;			// handle connections specially

	//check player/eyes models for hacks
	unsigned	model_player_checksum;
	unsigned	model_newplayer_checksum;
	unsigned	eyes_player_checksum;

	char		mapname[MAP_NAME_LEN];		// map name
	char		modelname[MAX_QPATH];		// maps/<name>.bsp, for model_precache[0]
	unsigned	map_checksum;
	unsigned	map_checksum2;
	cmodel_t	*worldmodel;
	char		*model_precache[MAX_MODELS];	// may be full; bound scans by MAX_MODELS
	char		*vw_model_name[MAX_VWEP_MODELS];	// may be full; bound scans by MAX_VWEP_MODELS
	char		*sound_precache[MAX_SOUNDS];	// may be full; bound scans by MAX_SOUNDS
	char		*lightstyles[MAX_LIGHTSTYLES];
	cmodel_t	*models[MAX_MODELS];

	int         num_edicts;         // increases towards MAX_EDICTS
	int         num_baseline_edicts;// number of entities that have baselines

	edict_t		*edicts; // Allocated once per map for sv.max_edicts; entity addresses remain stable.
	qbool		edicts_initialized; // The edict table and client pointers are ready for game shutdown callbacks.
	entvars_t	*game_edicts;		// can NOT be array indexed, because entvars_t is variable sized

	int         max_edicts;         // might not MAX_EDICTS if mod allocates memory

	// particle effect names for svc_fte_precache, at indices
	// 1..particle_precache_count; index 0 means no effect
	char		particle_precache[MAX_PARTICLE_PRECACHE][MAX_QPATH];
	int         particle_precache_count;

	byte		*pvs, *phs;			// fully expanded and decompressed

	// added to every client's unreliable buffer each frame, then cleared
	sizebuf_t	datagram;
	byte		datagram_buf[MAX_DATAGRAM];

	// added to every client's reliable buffer each frame, then cleared
	sizebuf_t	reliable_datagram;
	byte		reliable_datagram_buf[MAX_MSGLEN];

	// the multicast buffer is used to send a message to a set of clients
	sizebuf_t	multicast;
	byte		multicast_buf[MAX_MSGLEN];
#ifdef SV_HAS_CSQC
	// set when a mod's multicast starts with svc_fte_cgamepacket (the first
	// byte of a fresh buffer); PF2_multicast then dispatches it through
	// SV_CSQCMulticast so only CSQC clients receive it. Cleared on every
	// multicast dispatch.
	qbool		multicast_csqc;
#endif

	// the signon buffer will be sent to each client as they connect
	// includes the entity baselines, the static entities, etc
	// large levels will have >MAX_DATAGRAM sized signons, so
	// multiple signon messages are kept
	sizebuf_t      signon;
	unsigned int   num_signon_buffers;
	int            signon_buffer_size[MAX_SIGNON_BUFFERS];
	byte           signon_buffers[MAX_SIGNON_BUFFERS][MAX_DATAGRAM];

	qbool		   mvdrecording;

	entity_state_t static_entities[MAX_STATIC_ENTITIES];
	int            static_entity_count;
#ifdef SV_HAS_CSQC
	unsigned int	csqcchecksum;
#endif
} server_t;

#ifdef SV_HAS_CSQC

#define MSG_CSQC		5		// for csqc (pr2_cmds.c WriteDest2)

// CSQC stat wire opcodes for fractional/string stats (svc_fte_updatestatstring/
// updatestatfloat 78/79) come from qwprot (upstream master d29fbd4+). mvdsv emits
// them (live clients and, under sv_mvd_csqc, MVD/QTV).

// per-entity CSQC delta flags, mirror of FTE server.h SENDFLAGS_*
#define SENDFLAGS_PRESENT	0x1u	// this entity is present on that client
#define SENDFLAGS_REMOVED	0x2u	// to handle remove packetloss
#define SENDFLAGS_RESERVED	(SENDFLAGS_PRESENT|SENDFLAGS_REMOVED)
#define SENDFLAGS_SHIFT		2u
#define SENDFLAGS_USABLE	(~(uint64_t)SENDFLAGS_RESERVED)	// bits actually safe in a float

// per-frame CSQC resend log: which entities were updated into which outgoing
// datagram, so a lost packet re-flags them (FTE SV_CSQC_DroppedPacket). Each
// entry stores the entity number plus CSQC_LOG_REMOVE; on drop the entity is
// OR'ed with SENDFLAGS_REMOVED (a lost remove) or SENDFLAGS_USABLE (a send).
#define CSQC_LOG_MAX		64
typedef unsigned short	csqc_log_t;
#define CSQC_LOG_REMOVE		0x8000	// entry flag: this logged update was a remove

// CSQC pvsflags (FTE server.h): the low 2 bits select the visibility mode,
// 0x80 suppresses the automatic remove when the entity leaves the PVS.
#define PVSF_NORMALPVS		0x0
#define PVSF_NOTRACECHECK	0x1
#define PVSF_USEPHS			0x2
#define PVSF_IGNOREPVS		0x3
#define PVSF_MODE_MASK		0x3
#define PVSF_NOREMOVE		0x80

// sv_ents.c
extern sizebuf_t csqcmsgbuffer;
void SV_FreeCSQCList (void);   // release the per-frame CSQC PVS entity list
// sv_main.c
extern cvar_t sv_csqcdebug;
// sv_init.c
qbool SV_CSQCActive (void);   // true for a PR2 mod (native/QVM), or PR1 progs with a csprogs loaded
void SV_UpdateCSQCExtension (void); // set/clear FTE_PEXT_CSQC in svs.fteprotocolextensions by mod type
// sv_send.c
void SV_ClearQCStats (void);
void SV_QCStatFieldIdx (int type, unsigned int fieldindex, int statnum);
void SV_QCStatPtr (int type, void *ptr, int statnum);
void SV_QCStatGlobal (int type, const char *name, int statnum);
void SV_UpdateQCStats (edict_t *ent, int *statsi, float *statsf, const char **statss);
// CSQC stat wire kinds: drives the emit opcode for a statnum
#define QCSTAT_KIND_INT		0
#define QCSTAT_KIND_FLOAT	1
#define QCSTAT_KIND_STRING	2
int SV_QCStatKind (int statnum);
// sv_user.c - state of the qcrequest (sendevent) currently being dispatched
const char *SV_QCRequestName (void);	// event name (via trap_Argv(0) in the game)
int SV_QCRequestArg (int idx, void *dst, size_t dstsize);	// copies arg, returns QCREQ_T_* / -1
#endif

#define	NUM_SPAWN_PARMS 16

// { sv_antilag related
typedef struct
{
	qbool present;
	vec3_t laggedpos;
} laggedentinfo_t;
// }

typedef enum
{
	cs_free,		// can be reused for a new connection
	cs_zombie,		// client has been disconnected, but don't reuse
				// connection for a couple seconds
	cs_preconnected,	// has been assigned, but login/realip not settled yet
	cs_connected,		// has been assigned to a client_t, but not in game yet
	cs_spawned		// client is fully in game
} sv_client_state_t;		// FIXME

typedef struct
{
	int num_entities;
	entity_state_t *entities;
} sv_packet_entities_t;

typedef struct
{
	// received from client

	// reply
	double			senttime;
	float			ping_time;

// { sv_antilag
	double				sv_time;
// }

	sv_packet_entities_t	entities;

#ifdef SV_HAS_CSQC
	// outgoing sequence this frame was built for (0 if unused); lets
	// SV_CSQC_DroppedPacket skip stale slots (FTE checks frame->sequence).
	int				sequence;
	// CSQC entities emitted in this frame's datagram (see CSQC_LOG_MAX).
	int				csqc_lognum;
	qbool			csqc_log_overflow;
	csqc_log_t		csqc_log[CSQC_LOG_MAX];
#endif
} client_frame_t;

typedef struct
{
	double			localtime;
	vec3_t			origin;
} antilag_position_t;

#define MAX_ANTILAG_POSITIONS      128
#define MAX_BACK_BUFFERS           128
#define MAX_STUFFTEXT              256
#define	CLIENT_LOGIN_LEN            16
#define	CLIENT_NAME_LEN             32
#define LOGIN_CHALLENGE_LENGTH     128
#define LOGIN_FLAG_LENGTH            8
#define LOGIN_MIN_RETRY_TIME         5    // 1 login attempt per x seconds

#ifdef MVD_PEXT1_SERVERSIDEWEAPON
#define MAX_WEAPONSWITCH_OPTIONS    10
#endif

// Serverinfo keys still to send, from pos to len of the size bytes at data. An entry is the
// length of the value the receiver holds for the key, an int, then the key and a zero.
typedef struct serverinfo_keys_s {
	char			*data;
	size_t			pos, len, size;
} serverinfo_keys_t;

// keys[0] holds the keys whose value in the serverinfo is not longer than the receiver's, keys[1]
// the others, sent only when keys[0] is empty, so a receiver as large as the server has room.
typedef struct serverinfo_queue_s {
	serverinfo_keys_t	keys[2];
} serverinfo_queue_t;

typedef struct client_s
{
	sv_client_state_t	state;

	int				extensions;			// what ZQuake extensions the client supports
	int				spectator;			// non-interactive
	int				vip;

	qbool			sendinfo;			// at end of frame, send info to all
							// this prevents malicious multiple broadcasts
	float			lastnametime;			// time of last name change
	int				lastnamecount;			// time of last name change
	unsigned		checksum;			// checksum for calcs
	qbool			drop;				// lose this guy next opportunity
	int				lossage;			// loss percentage

	int				userid;				// identifying number
	ctxinfo_t		_userinfo_ctx_;			// infostring
	ctxinfo_t		_userinfoshort_ctx_;	// infostring

	antilag_position_t	antilag_positions[MAX_ANTILAG_POSITIONS];
	int				antilag_position_next;

	struct sv_rd_state_s *rd;            // RD-only pending entity state and resend history.

	usercmd_t		lastcmd;			// for filling in big drops and partial predictions
	double			localtime;			// of last message
	qbool			jump_held;

	float			maxspeed;			// localized maxspeed
	float			entgravity;			// localized ent gravity
	int				pm_waterlevel;		// waterlevel and watertype the last move wrote to the edict
	int				pm_watertype;

	edict_t			*edict;				// EDICT_NUM(clientnum+1)
#ifdef USE_PR2
	int				isBot;
	usercmd_t		botcmd;				// bot movment
#endif
	char			name[CLIENT_NAME_LEN];		// for printing to other people

	char			team[CLIENT_NAME_LEN];
	// extracted from userinfo
	int				messagelevel;			// for filtering printed messages

	// the datagram is written to after every frame, but only cleared
	// when it is sent out to the client.  overflow is tolerated.
	sizebuf_t		datagram;
	byte			datagram_buf[MAX_DATAGRAM];

	// back buffers for client reliable data
	sizebuf_t		backbuf;
	int				num_backbuf;
	int				backbuf_size[MAX_BACK_BUFFERS];
	byte			backbuf_data[MAX_BACK_BUFFERS][MAX_MSGLEN];

	char			stufftext_buf[MAX_STUFFTEXT];

	// the fullserverinfo string of the last Cmd_New_f, which Cmd_Begin_f completes
	char			serverinfo_sent[MAX_FULLSERVERINFO_STRING];
	// serverinfo keys still to send to the client, a few each frame
	serverinfo_queue_t	serverinfo_queue;

	// Use SV_ClientConnectedTime & SV_ClientGameTime instead
	double          connection_started_realtime; // or time of disconnect for zombies
	double          connection_started_curtime;  // like connection_started but curtime (not affected by pause)
	qbool           send_message;                // set on frames a datagram arrived on

// { sv_antilag related
	laggedentinfo_t	laggedents[MAX_CLIENTS];
	unsigned int	laggedents_count;
	float			laggedents_frac;
	float           laggedents_time;
// }

	// spawn parms are carried from level to level
	float			spawn_parms[NUM_SPAWN_PARMS];

	// client known data for deltas
	int				old_frags;

	int				stats[MAX_SV_STATS];

#ifdef SV_HAS_CSQC
	float			statsf[MAX_SV_STATS];	// last emitted float stat value
	char			*statss[MAX_SV_STATS];	// last emitted string stat (host copy, Q_strdup)
#endif

	double			lastservertimeupdate;		// last realtime we sent STAT_TIME to the client

	client_frame_t	frames[UPDATE_BACKUP];		// updates can be deltad from here
	entity_state_t	*packet_entities;			// one legacy history block, absent for RD
	int				packet_entity_capacity;		// entities per legacy frame

	vfsfile_t		*download;			// file being downloaded
	int             dupe;               // duplicate packets requested
#ifdef PROTOCOL_VERSION_FTE
#ifdef FTE_PEXT_CHUNKEDDOWNLOADS
	int				download_chunks_perframe;
#endif
#endif
	int				downloadsize;			// total bytes
	int				downloadcount;			// bytes sent

	// demo download list for internal cmd dl function
	// Added by VVD {
	int				demonum[MAX_ARGS];
	qbool			demolist;
	// } Added by VVD

	int             spec_track;             // entnum of player tracking

	double          whensaid[10];           // JACK: For floodprots
	int             whensaidhead;           // Head value for floodprots
	double          lockedtill;
	qbool           penalties_restored;

	FILE			*upload;
	char			uploadfn[MAX_QPATH];
	netadr_t		snap_from;
	qbool			remote_snap;

	char			login[CLIENT_LOGIN_LEN];
	char            login_alias[CLIENT_NAME_LEN];
	char            login_flag[LOGIN_FLAG_LENGTH];
	char            login_confirmation[LOGIN_CHALLENGE_LENGTH];
	char            login_challenge[LOGIN_CHALLENGE_LENGTH];
	int				logged;
	qbool           logged_in_via_web;
	double          login_request_time;

	int				spawncount;			// for tracking map changes during downloading

//bliP: additional ->
	int				file_percent;
	qbool			special;
	int				logincount;
	float			lasttoptime;			// time of last topcolor change
	int				lasttopcount;			// count of last topcolor change
	int				spec_print;
	double			cuff_time;
//bliP: 24/9 anti speed ->
	int				msecs;
	double			last_check;
//<-
//<-
	float			lastuserinfotime;		// time of last userinfo change
	int				lastuserinfocount;		// count of last userinfo change

#ifdef PROTOCOL_VERSION_FTE
	unsigned int	fteprotocolextensions;
#endif // PROTOCOL_VERSION_FTE

#ifdef PROTOCOL_VERSION_FTE2
	unsigned int	fteprotocolextensions2;
#endif // PROTOCOL_VERSION_FTE2

#ifdef PROTOCOL_VERSION_MVD1
	unsigned int    mvdprotocolextensions1;
#endif

#ifdef FTE_PEXT2_VOICECHAT
	unsigned int voice_read;	/*place in ring*/
	unsigned char voice_mute[MAX_CLIENTS/8];
	qbool voice_active;
	enum
	{
		/*note - when recording an mvd, only 'all' will be received by non-spectating viewers. all other chat will only be heard when spectating the receiver(or sender) of said chat*/

		/*should we add one to respond to the last speaker? or should that be an automagic +voip_reply instead?*/
		VT_TEAM,
		VT_ALL,
		VT_NONMUTED,	/*cheap, but allows custom private channels with no external pesters*/
		VT_PLAYERSLOT0
		/*player0+...*/
	} voice_target;
#endif

#ifdef SV_HAS_CSQC
	qbool			csqcactive;
	uint64_t		*pendingcsqcbits;	// per-entity CSQC delta bits, size max_net_ents
	int				max_net_ents;		// actual size of pendingcsqcbits
	int				csqc_lastack;		// last outgoing seq known acknowledged (loss recovery)
#endif

	//===== NETWORK ============
	qbool           process_pext;             // true if we wait for reply from client on "cmd pext" command.
	int             chokecount;
	int             delta_sequence;           // -1 = no compression
	netchan_t       netchan;
	netadr_t        realip;                   // client's ip, not latest proxy's
	int             realip_num;               // random value
	int             realip_count;
	int             rip_vip;
	double          delay;
	double          disable_updates_stop;     // Vladis
	qbool           maxping_met;              // set if user meets maxping requirements
	packet_t        *packets, *last_packet;

#ifdef MVD_PEXT1_HIGHLAGTELEPORT
	// lagged-teleport extension
	qbool           lastteleport_teleport;    // true if teleport, otherwise it was spawn
	int             lastteleport_outgoingseq; // outgoing sequence# when the player teleported
	int             lastteleport_incomingseq; // incoming sequence# when the player teleported
	float           lastteleport_teleportyaw; // new yaw angle, post-teleport
#endif

#ifdef MVD_PEXT1_SERVERSIDEWEAPON
	// server-side weapons extension
	int             weaponswitch_sequence_set; // need to remember what packet current choices were sent in for forgetorder
	qbool           weaponswitch_pending;
	int             weaponswitch_hide;         // 0=none, 1=hide axe, 2=hide SG
	qbool           weaponswitch_hide_on_death;// switch back to 2 1 when dying
	qbool           weaponswitch_wasfiring;    // fire pressed on previous frame (will only hide if so)

	qbool           weaponswitch_enabled;      // allow user to disable while connected
	int             weaponswitch_mode;         // user preference
	qbool           weaponswitch_forgetorder;  // if set, decide best weapon immediately and don't rank on fire
	byte            weaponswitch_priority[MAX_WEAPONSWITCH_OPTIONS];
#endif

	qbool           mvd_write_usercmds;

	// Safestrafe enforcement state
	struct {
		int      pending_frames;    // Frames of forced stop remaining
		float    pending_direction; // Desired sidemove after stop
		int      stop_frames;       // Accumulated frames with sidemove=0
		float    last_sidemove;     // Previous frame's sidemove value
	} safestrafe;
} client_t;

#ifdef SV_HAS_CSQC
// sv_ents.c
void SV_ProcessSendFlags (client_t *c);
void SV_CleanupEnts (void);
#endif
int SV_EdictTrans(edict_t *ent);

// a client can leave the server in one of four ways:
// dropping properly by quiting or disconnecting
// timing out if no valid messages are received for timeout.value seconds
// getting kicked off by the server operator
// a program error, like an overflowed reliable buffer

typedef struct
{
	int				parsecount;

	vec3_t			origin;
	vec3_t			angles;
	int				weaponframe;
	int				frame;
	int				skinnum;
	int				model;
	int				effects;
	int				flags;

	qbool			fixangle;

	float			sec;

} demo_client_t;

typedef struct
{
	demo_client_t	clients[MAX_CLIENTS];
	double			time;
	qbool           paused;
	byte            pause_duration;

// { reset each time frame wroten with SV_MVDWritePackets()
	sizebuf_t		_buf_;
	// !!! OUCH OUCH OUCH, 64 frames, so it about 2mb !!!
	// here data with mvd headers, so it up to 4 mvd msg with maximum size, however basically here alot of small msgs,
	// so this size pathetic
	byte			_buf__data[(MAX_MVD_SIZE + 10) * 4];

	int				lastto;
	int				lasttype;
	int				lastsize;
	int				lastsize_offset; // this is tricky
// }

} demo_frame_t;

//qtv proxies are meant to send a small header now, bit like http
//this header gives supported version numbers and stuff
typedef struct mvdpendingdest_s
{
	qbool error; //disables writers, quit ASAP.
	socket_t socket;

	char inbuffer[2048];
	char outbuffer[2048];

	char challenge[64];
	qbool hasauthed;

	int insize;
	int outsize;

	qbool			must_be_qizmo_tcp_connect; // HACK, this stream should not be allowed but just checked ONLY AND ONLY for qizmo tcp connection

	double			io_time; // when last IO occur on socket, so we can timeout this dest
	netadr_t		na;

	struct mvdpendingdest_s *nextdest;
} mvdpendingdest_t;

typedef enum {DEST_NONE, DEST_FILE, DEST_BUFFEREDFILE, DEST_STREAM} desttype_t;

#define MAX_PROXY_INBUFFER		4096 /* qqshka: too small??? */

typedef struct mvddest_s
{
	qbool error; //disables writers, quit ASAP.

	desttype_t desttype;

	socket_t socket;
	FILE *file;

	char *record_path; // owns the path used to open the MVD file
	char *record_relpath; // owns the game-relative path passed to the finish script
	char *final_path; // owns where record_path moves when the recording completes
	char *name; // basename within record_path

	char *cache;
	int cacheused; // queued cache bytes
	int cachesize; // allocated cache bytes
	int maxcachesize; // allowed queued bytes

	unsigned int totalsize;

// { used by QTV
	qbool			reverse;
	double			io_time; // when last IO occur on socket, so we can timeout this dest
	double			prefix_time; // when the current queued stream prefix started
	int				prefix_bytes; // bytes of that prefix still awaiting a stream send
	int				id; // dest id, used by QTV only
	netadr_t		na;

	char			inbuffer[MAX_PROXY_INBUFFER];
	int				inbuffersize;

	char			qtvname[64];

	qtvuser_t		*qtvuserlist;

	char            qtvaddress[128];
	int             qtvstreamid;
// }

	struct mvddest_s *nextdest;
} mvddest_t;

typedef struct
{
	sizebuf_t		datagram;
	byte			datagram_data[MAX_MVD_SIZE]; // data without mvd header

	double          time;             // sv.time
	double          curtime;          // curtime
	double          pingtime;         // compare to curtime

	// Something like time of last mvd message, so we can guess delta milliseconds for next message.
	// you better not relay on this variable...
	double			prevtime;

	client_t		recorder;
	rd_entity_state_t *rd_previous;     // Last successfully recorded RD entities.
	rd_entity_state_t *rd_current;      // Scratch world for the current recording snapshot.

	qbool			fixangle[MAX_CLIENTS];

	int				stats[MAX_CLIENTS][MAX_SV_STATS];
	qbool			resend_player_stats[MAX_CLIENTS]; // A new occupant or role needs full HUD stats.

#ifdef SV_HAS_CSQC
	float			statsf[MAX_CLIENTS][MAX_SV_STATS];
	char			*statss[MAX_CLIENTS][MAX_SV_STATS];
#endif

	int				parsecount;  // current frame, to which we add demo data
	int				lastwritten; // lastwriten frame

	demo_frame_t	frames[UPDATE_BACKUP]; // here we store all previous frames
	demo_client_t	clients[MAX_CLIENTS]; // we store here what we wrote last time so we can delta

	// =====================================
	char			mem_set_point; // fields below, like ->dest and ->pendingdest must not be memset to 0
	// =====================================

	struct mvddest_s		*dest;
	struct mvdpendingdest_s *pendingdest;

	// last recorded demo's names for command "cmd dl . .." (maximum 15 dots)
	char			*lastdemosname[16];
	int				lastdemospos;
} demo_t;

//=============================================================================


#define	STATFRAMES	100
typedef struct
{
	double			active;
	double			idle;
	double			demo;
	int				count;
	int				packets;

	double			latched_active;
	double			latched_idle;
	double			latched_demo;
	int				latched_packets;
} svstats_t;

// MAX_CHALLENGES is made large to prevent a denial
// of service attack that could cycle all of them
// out before legitimate users connected
#define	MAX_CHALLENGES	1024

typedef struct
{
	netadr_t		adr;
	int				challenge;
	double				time;
} challenge_t;

// TCPCONNECT -->
typedef struct svtcpstream_s
{
	socket_t                socketnum;                         // socket
	qbool                   waitingforprotocolconfirmation;    // wait for "qizmo\n", first 6 bytes before confirming that is tcpconnection
	int                     inlen;                             // how much bytes we have in inbuffer
	char                    inbuffer[1500];                    // recv buffer
	int                     outlen;                            // how much bytes we have in outbuffer
	char                    outbuffer[1500 * 5];               // send buffer
	qbool                   drop;                              // do we need drop that connection ASAP
	float                   timeouttime;                       // I/O timeout
	netadr_t                remoteaddr;                        // peer remoter addr
	struct svtcpstream_s    *next;                             // next tcpconnection in list
} svtcpstream_t;
// <-- TCPCONNECT

typedef struct
{
	int				spawncount;		// number of servers spawned since start,
									// used to check late spawns
	int				lastuserid;		// userid of last spawned client

	socket_t		socketip;		// main server UDP socket.

// TCPCONNECT -->
	svtcpstream_t *	tcpstreams;
// <-- TCPCONNECT

	client_t        clients[MAX_CLIENTS];
	int             serverflags;    // episode completion information

	double          last_heartbeat;
	int             heartbeat_sequence;
	svstats_t       stats;

	char            *info;          // the serverinfo, info_size bytes
	int             info_size;      // sv_serverinfo_bytelimit

#ifdef PROTOCOL_VERSION_FTE
	unsigned int fteprotocolextensions;
#endif // PROTOCOL_VERSION_FTE

#ifdef PROTOCOL_VERSION_FTE2
	unsigned int fteprotocolextensions2;
#endif // PROTOCOL_VERSION_FTE2

#ifdef PROTOCOL_VERSION_MVD1
	unsigned int mvdprotocolextension1;
#endif

	// log messages are used so that fraglog processes can get stats
	int				logsequence;		// the message currently being filled
	double			logtime;		// time of last swap
	sizebuf_t		log[2];
	byte			log_buf[2][MAX_DATAGRAM];

	challenge_t		challenges[MAX_CHALLENGES];	// to prevent invalid IPs from connecting

	packet_t		*free_packets;
} server_static_t;

//=============================================================================

// edict->movetype values
#define	MOVETYPE_NONE			0		// never moves
#define	MOVETYPE_ANGLENOCLIP		1
#define	MOVETYPE_ANGLECLIP		2
#define	MOVETYPE_WALK			3		// gravity
#define	MOVETYPE_STEP			4		// gravity, special edge handling
#define	MOVETYPE_FLY			5
#define	MOVETYPE_TOSS			6		// gravity
#define	MOVETYPE_PUSH			7		// no clip to world, push and crush
#define	MOVETYPE_NOCLIP			8
#define	MOVETYPE_FLYMISSILE		9		// extra size to monsters
#define	MOVETYPE_BOUNCE			10
#define	MOVETYPE_LOCK			15		// server controls view angles

// edict->solid values
#define	SOLID_NOT			0		// no interaction with other objects
#define	SOLID_TRIGGER			1		// touch on edge, but not blocking
#define	SOLID_BBOX			2		// touch on edge, block
#define	SOLID_SLIDEBOX			3		// touch on edge, but not an onground
#define	SOLID_BSP			4		// bsp clip, touch on edge, block

// edict->deadflag values
#define	DAMAGE_NO			0
#define	DAMAGE_YES			1
#define	DAMAGE_AIM			2

// edict->flags
#define	FL_FLY				1
#define	FL_SWIM				2
#define	FL_GLIMPSE			4
#define	FL_CLIENT			8
#define	FL_INWATER			16
#define	FL_MONSTER			32
#define	FL_GODMODE			64
#define	FL_NOTARGET			128
#define	FL_ITEM				256
#define	FL_ONGROUND			512
#define	FL_PARTIALGROUND		1024	// not all corners are valid
#define	FL_WATERJUMP			2048	// player jumping out of water

// { sv_antilag
#define FL_LAGGEDMOVE			(1<<16)
// }

#define	SPAWNFLAG_NOT_EASY		256
#define	SPAWNFLAG_NOT_MEDIUM		512
#define	SPAWNFLAG_NOT_HARD		1024
#define	SPAWNFLAG_NOT_DEATHMATCH	2048

#define	MULTICAST_ALL			0
#define	MULTICAST_PHS			1
#define	MULTICAST_PVS			2

#define	MULTICAST_ALL_R			3
#define	MULTICAST_PHS_R			4
#define	MULTICAST_PVS_R			5

#define MULTICAST_KTX1_EXT      6  // Only send to those using ktx1 protocol extension (todo)
#define MULTICAST_MVD_HIDDEN    7  // Insert into MVD stream only, as dem_multiple(0)

#define MAX_LOCALINFOS			10000
// maps in localinfo {
#define LOCALINFO_MAPS_LIST_START	1000
#define LOCALINFO_MAPS_LIST_END		4999
// }

#define MAX_REDIRECTMESSAGES	128
#define OUTPUTBUF_SIZE			8000

// { server flags

// force player enter server as spectator if all players's slots are busy and
// if there are empty slots for spectators and sv_forcespec_onfull == 2
#define SVF_SPEC_ONFULL			(1<<0)
// do not join server as spectator if server full and sv_forcespec_onfull == 1
#define SVF_NO_SPEC_ONFULL		(1<<1)

// } server flags

//============================================================================

extern	cvar_t	sv_paused; // 1 - normal, 2 - auto (single player), 3 - both
extern	cvar_t	sv_maxspeed;
extern	cvar_t	sv_mintic, sv_maxtic, sv_maxfps;
extern	cvar_t	sv_calcphs;
extern	cvar_t	sv_antilag, sv_antilag_no_pred, sv_antilag_projectiles;
extern	cvar_t	sv_serverinfo_priority;

extern	int current_skill;

extern	cvar_t	spawn;
extern	cvar_t	teamplay;
extern	cvar_t	serverdemo;
extern	cvar_t	deathmatch;
extern	cvar_t	watervis;
extern	cvar_t	fraglimit;
extern	cvar_t	timelimit;
extern	cvar_t	skill;
extern	cvar_t	coop;
extern	cvar_t	maxclients;

extern	cvar_t	sv_specprint;	//bliP: spectator print

extern	server_static_t	svs;	// persistant server info
extern	server_t	sv;	// local server
extern	demo_t		demo;	// server demo struct

extern	client_t	*sv_client;
extern	edict_t		*sv_player;

#define	MODEL_NAME_LEN	6
extern	char		localmodels[MAX_MODELS][MODEL_NAME_LEN]; // inline model names for precache
//extern	char		localinfo[MAX_LOCALINFO_STRING+1];
extern  ctxinfo_t _localinfo_;

extern	qbool		sv_error;
#ifdef SERVERONLY
extern cvar_t sys_restart_on_error;
#endif

extern char			master_rcon_password[128];

//===========================================================

//
// sv_main.c
//

/* Map-latched entity capacity policy. */
extern cvar_t sv_maxedicts;
int SV_MapEdictCapacity(qbool map_loaded);
qbool SV_EntityCapacityRequiresRD(void);

extern	double	realtime; // not bounded in any way, changed at start of every frame, never reset

typedef enum {
	ipft_ban,
	ipft_safe
} ipfiltertype_t;

typedef struct
{
	netadr_t	address;
	byte		mask[16];
	unsigned	prefix; // IPv6 prefix length
	int			level;
	double		time; // for ban expiration
	ipfiltertype_t type;
} ipfilter_t;

qbool StringToFilter(const char *text, ipfilter_t *filter);
qbool SV_FilterMatches(const ipfilter_t *filter, const netadr_t *address);
const char *SV_FilterString(const ipfilter_t *filter);

//bliP: penalty filters ->
typedef enum {
	ft_mute,
	ft_cuff
} filtertype_t;

typedef struct
{
	netadr_t	address;
	double		time;
	filtertype_t	type;
} penfilter_t;
//<-

void SV_Frame (double time);
void SV_FinalMessage (const char *message);
void SV_DropClient (client_t *drop);

#ifdef SV_HAS_CSQC
// sv_ents.c - CSQC loss recovery (FTE SV_AckEntityFrame / SV_CSQC_DroppedPacket)
void SV_AckEntityFrame (client_t *client, int framenum);
void SV_CSQC_DroppedPacket (client_t *client, int sequence);
// sv_send.c - emit CSQC stats 32..255 to this destination (live client / recorder)
qbool SV_WantsQCStats (client_t *client);
#endif

int SV_CalcPing (client_t *cl);
void SV_FullClientUpdate (client_t *client, sizebuf_t *buf);
void SV_FullClientUpdateToClient (client_t *client, client_t *cl);

qbool SV_CheckBottom (edict_t *ent);
qbool SV_movestep (edict_t *ent, vec3_t move, qbool relink);

qbool SV_CloseEnough (edict_t *ent, edict_t *goal, float dist);
qbool SV_StepDirection (edict_t *ent, float yaw, float dist);
void SV_NewChaseDir (edict_t *actor, edict_t *enemy, float dist);

void SV_WriteClientdataToMessage (client_t *client, sizebuf_t *msg);

void SV_MoveToGoal (void);

void SV_InitOperatorCommands (void);

void SV_SendServerinfo (client_t *client);
void SV_ExtractFromUserinfo (client_t *cl, qbool namechanged);
int SV_BoundRate (qbool dl, int rate);

typedef struct
{
	int sec;
	int min;
	int hour;
	int day;
	int mon;
	int year;
	char str[128];
} date_t;

void SV_TimeOfDay(date_t *date, char *timeformat);


//bliP: init ->
void SV_ListFiles_f (void);
void SV_RemoveFile_f (void);
void SV_RemoveDirectory_f (void);

#define	MAX_PENFILTERS 512
void SV_RemoveIPFilter (int i);
//static qbool SV_IPCompare (byte *a, byte *b);
//static void SV_IPCopy (byte *dest, byte *src);
void SV_SavePenaltyFilter (client_t *cl, filtertype_t type, double pentime);
double SV_RestorePenaltyFilter (client_t *cl, filtertype_t type);
qbool SV_HasIPv4RealIP(const client_t *cl);

qbool SV_FilterPacket (void);
void SV_SendBan (void);
qbool GameStarted(void);
//<-
void SV_Script_f (void);
void SV_RunScript(const char *arg_prefix);
int SV_GenerateUserID (void);

//
// sv_init.c
//
int SV_ModelIndex (char *name);
void SV_FlushSignon (void);
void SV_ShutdownGame(void);
void SV_SpawnServer (char *server, qbool devmap, char* entityfile, qbool loading_savegame);


//
// sv_phys.c
//
void SV_ProgStartFrame (qbool isBotFrame);
void SV_Physics (void);
void SV_CheckVelocity (edict_t *ent);
float SV_EntGravity (edict_t *ent);
void SV_AddGravity (edict_t *ent, float scale);
qbool SV_RunThink (edict_t *ent);
void SV_Physics_Toss (edict_t *ent);
void SV_RunNewmis (void);
void SV_RunNQNewmis (void);
void SV_Impact (edict_t *e1, edict_t *e2);
void SV_SetMoveVars(void);
#ifdef USE_PR2
void SV_RunBots(void);
#endif

//
// sv_send.c
//
typedef enum {RD_NONE, RD_CLIENT, RD_PACKET, RD_MOD} redirect_t;
void SV_BeginRedirect (redirect_t rd);
void SV_EndRedirect (void);
qbool SV_AddToRedirect(char *msg);

void SV_Multicast(vec3_t origin, int to);
void SV_MulticastEx(vec3_t origin, int to, const char *cl_reliable_key);
#ifdef SV_HAS_CSQC
// dispatch a mod's CSQC multicast (svc_fte_cgamepacket) to CSQC clients only
void SV_CSQCMulticast(vec3_t origin, int to);
// send to clients that negotiated FTE_PEXT_CSQC (particle messages); rd may be NULL
void SV_PextCSQCMulticast(vec3_t origin, int to, const sizebuf_t *legacy, const sizebuf_t *rd);
#endif
// Send a PHS rail effect using each recipient's wire format.
void SV_RailTrail(vec3_t start, vec3_t end, int player, int color);
// Queue a reliable NQ beam for spawned clients after earlier broadcasts.
void SV_SendNQBeam(int entity, const byte *coordinates);
void SV_SendNQExplosion2(const byte *payload);
void SV_MulticastNQMessage(byte *data, int length);
void SV_StartParticle(vec3_t org, vec3_t dir, int color, int count, int replacement_te, int replacement_count);
int SV_SoundPrecacheCount(char *const *sounds, int capacity);
// Resolve a precached ambient sample without reordering the catalog; -1 if missing.
int SV_AmbientSoundIndex(const char *sample);
/* Write a complete static sound record using the current coordinate format. */
void SV_WriteStaticSound(sizebuf_t *msg, const float origin[3], int sound_id,
                         int volume, int attenuation);
void SV_StartSound(edict_t *entity, int channel, char *sample, int volume, float attenuation);
void SV_ClientPrintf(client_t *cl, int level, char *fmt, ...);
void SV_ClientPrintf2(client_t *cl, int level, char *fmt, ...);
void SV_BroadcastPrintf(int level, char *fmt, ...);
#define BPRINT_IGNOREINDEMO  (1<<0) // broad cast print will be not put in demo
#define BPRINT_IGNORECLIENTS (1<<1) // broad cast print will not be seen by clients, but may be seen in demo
#define BPRINT_QTVONLY       (1<<2) // if broad cast print goes to demo, then it will be only qtv sream, but not file
#define BPRINT_IGNORECONSOLE (1<<3) // broad cast print will not be put in server console
void SV_BroadcastPrintfEx (int level, int flags, char *fmt, ...);
void SV_BroadcastCommand (char *fmt, ...);
// Queues a key for a receiver that holds a value of held characters for it, where the serverinfo
// holds one of now, 0 for none; a queued key keeps its held and moves only when it changes side.
void SV_QueueServerinfoKey (serverinfo_queue_t *queue, const char *key, int held, int now);
// Empties a queue of serverinfo keys and frees it.
void SV_ClearServerinfoQueue (serverinfo_queue_t *queue);
int SV_ItemsStat (edict_t *ent);
void SV_SendClientMessages (void);
void SV_SendDemoMessage(void);
void SV_SendMessagesToAll (void);
void SV_FindModelNumbers (void);


//
// sv_user.c
//
qbool SV_CheckClientMapSupport(client_t *client);
void SV_ExecuteClientMessage (client_t *cl);
void SV_ExecuteUserCommandFromProgs(client_t *client, char *s);
void SV_UserInit (void);
void SV_TogglePause (const char *msg, int bit);
void ProcessUserInfoChange (client_t* sv_client, const char* key, const char* old_value);
void SV_RotateCmd(client_t* cl, usercmd_t* cmd);
double SV_ClientAntilagRewindMsec (client_t *cl);	// ms sv_antilag rewinds the world for this client

#ifdef FTE_PEXT2_VOICECHAT
void SV_VoiceInitClient(client_t *client);
void SV_VoiceSendPacket(client_t *client, sizebuf_t *buf);
#endif

//
// sv_ccmds.c
//
void SV_Status_f (void);
void SV_ServerinfoChanged (char *key, char *string);
// Queues a changed key for the receivers; held is the length of the value it had before.
void SV_SendServerInfoChange (char *key, int held);
// Writes a fullserverinfo stufftext to msg that leaves reserve bytes of it free. The
// string, in the order of sv_serverinfo_priority, is kept in first, size bytes.
void SV_WriteFullServerinfo (sizebuf_t *msg, char *first, int size, int reserve);
void SV_KickClient(client_t* client, const char* reason);

//
// sv_ents.c
//
void SV_ClearEntityHistory(client_t *client);

/* RD ownership, snapshot collection and QW acknowledgement lifecycle. */
void SV_RD_FromLegacy(rd_entity_state_t *to, const entity_state_t *from);
void SV_RD_ClearClient(client_t *client);
void SV_RD_ResetClient(client_t *client, int capacity);
void SV_RD_BeginSnapshot(client_t *client);
void SV_RD_RequestReset(client_t *client);
void SV_RD_QueueEntity(client_t *client, const rd_entity_state_t *state);
void SV_RD_AckFrame(client_t *client, int sequence);
void SV_RD_DroppedFrame(client_t *client, int sequence);
void SV_RD_WriteFrame(client_t *client, sizebuf_t *msg, int sequence, float time);

/* RD recorder state and complete-world snapshots. */
void SV_MVD_ClearRD(void);
qbool SV_MVD_WriteRDEntities(qbool initial);

/* Live NQ flash conversion and RD recorder event capture. */
void SV_WriteNQMuzzleFlashes(sizebuf_t *msg);
void SV_WriteEntitiesToClient (client_t *client, sizebuf_t *msg, qbool recorder);
void SV_SetVisibleEntitiesForBot (client_t* client);

//
// sv_nchan.c
//
void ClientReliableCheckBlock(client_t *cl, int maxsize);
void ClientReliable_FinishWrite(client_t *cl);
void ClientReliableWrite_Begin(client_t *cl, int c, int maxsize);
void ClientReliableWrite_Angle(client_t *cl, float f);
void ClientReliableWrite_Angle16(client_t *cl, float f);
void ClientReliableWrite_Byte(client_t *cl, int c);
void ClientReliableWrite_Char(client_t *cl, int c);
void ClientReliableWrite_Float(client_t *cl, float f);
void ClientReliableWrite_Coord(client_t *cl, float f);
void ClientReliableWrite_Long(client_t *cl, int c);
void ClientReliableWrite_Short(client_t *cl, int c);
void ClientReliableWrite_String(client_t *cl, char *s);
void ClientReliableWrite_SZ(client_t *cl, void *data, int len);
void SV_ClearReliable (client_t *cl); // clear cl->netchan.message and backbuf

//
// sv_demo.c
//

void MVD_MSG_WriteChar   (const int c);
void MVD_MSG_WriteByte   (const int c);
void MVD_MSG_WriteShort  (const int c);
void MVD_MSG_WriteLong   (const int c);
void MVD_MSG_WriteFloat  (const float f);
void MVD_MSG_WriteString (const char *s);
void MVD_MSG_WriteCoord  (const float f);
void MVD_MSG_WriteAngle  (const float f);
void MVD_SZ_Write        (const void *data, int length);

void MVD_PlayerReset(int player);
qbool MVDWrite_Begin(byte type, int to, int size);
qbool MVDWrite_HiddenBlockBegin(int length);
qbool MVDWrite_HiddenBlock(const void* data, int length);

void SV_MVD_Record_f (void);
void SV_MVDEasyRecord_f (void);

typedef enum { MVD_FINISH, MVD_CANCEL, MVD_DISCONNECTED, MVD_ERROR } mvd_stop_t;
int SV_MVDStop (mvd_stop_t reason, qbool mvdonly);
void SV_MVDStop_f (void);
qbool SV_MVDWritePackets (int num);
void SV_MVD_SendInitialGamestate(mvddest_t *dest);
qbool SV_MVD_Record (mvddest_t *dest, qbool mapchange);
qbool SV_MVD_UsesRD(void);
void SV_MVD_ConfigureMap(void);
void SV_MVD_FinishMap(void);
void SV_MVD_FlushCurrentFrame(void);
qbool SV_MVD_WriteRDMessage(sizebuf_t *msg, qbool initial);

qbool		DestClose (mvddest_t *d, qbool destroyfiles);
const char *SV_GetAdvertisedGamedir(void);

void DestFlush(qbool complete);
int DemoWriteDest (void *data, int len, mvddest_t *d);

extern demo_t	demo; // server demo struct

extern cvar_t	sv_demoUseCache;
extern cvar_t	sv_demoCacheSize;
extern cvar_t	sv_demoMaxDirSize;
extern cvar_t	sv_demoClearOld;
extern cvar_t	sv_demoDir;
extern cvar_t	sv_demoDirAlt;
const char *SV_DemoPathRoot(const char **directory);
char *SV_DemoDirPath(void);
qbool SV_FormatDemoPath(char *path, size_t size, const char *directory, const char *filename);
extern cvar_t	sv_demofps;
extern cvar_t	sv_demoPings;
extern cvar_t	sv_demoMaxSize;
extern cvar_t	sv_demoExtraNames;

extern cvar_t	sv_demoPrefix;
extern cvar_t	sv_demoSuffix;
extern cvar_t	sv_demotxt;
extern cvar_t	sv_onrecordfinish;

extern cvar_t	sv_ondemoremove;
extern cvar_t	sv_demoRegexp;

extern cvar_t	sv_silentrecord;

void SV_MVDInit (void);
char *SV_MVDNum(int num);

//
// sv_demo_misc.c
//

char	*SV_PrintTeams (void);
void	SV_RunOnRecordFinish(char *relpath);
qbool	SV_DirSizeCheck (void);
char	*SV_CleanName (unsigned char *name);
int     Dem_CountPlayers (void);
char	*Dem_Team (int num);
char	*Dem_PlayerName (int num);
char	*Dem_PlayerNameTeam (char *t);
int		Dem_CountTeamPlayers (char *t);
char	*quote (char *str);
void	CleanName_Init (void);
void	SV_LastScores_f (void);
void	SV_LastStats_f (void);
void	SV_DemoList_f (void);
void	SV_DemoListRegex_f (void);
qbool SV_CancelRecording(const char *path);
void	SV_MVDRemove_f (void);
void	SV_MVDRemoveNum_f (void);
void	SV_MVDInfoAdd_f (void);
void	SV_MVDInfoRemove_f (void);
void	SV_MVDInfo_f (void);
void	SV_LastScores_f (void);
char*   SV_MVDName2Txt (const char *name);
void SV_MVDEmbedInfo_f(void);
void SV_MVDEmbedStartTimestamp(void);

//
// sv_demo_qtv.c
//

extern cvar_t	qtv_streamtimeout;
extern cvar_t	qtv_stream_max_queue_size;


void SV_MVDStream_Poll(void);
void SV_QTV_Init(void);
void SV_QTV_ShutdownReverse(void);

void DemoWriteQTV (sizebuf_t *msg);
void QTVsv_FreeUserList(mvddest_t *d);
int QTV_Streams_List (qbool print);
void QTV_Streams_UserList (void);
void QTV_Client_UserList (client_t *client);
const char* SV_MVDDemoName(void);
qbool SV_FormatActiveDemoTxtPath(char *path, size_t size);
qbool SV_FormatRecordingTxtPath(char *path, size_t size);
qbool SV_DemoIsHiddenName(const char *name);

//
// sv_login.c
//

void SV_LoadAccounts(void);
void SV_CreateAccount_f(void);
void SV_RemoveAccount_f(void);
void SV_ListAccount_f (void);
void Login_Init (void);
qbool SV_Login(client_t *cl);
void SV_Logout(client_t *cl);
void SV_ParseWebLogin(client_t* cl);
void SV_ParseLogin(client_t *cl);
void SV_LoginCheckTimeOut(client_t *cl);
void SV_LoginWebCheck(client_t* cl);
void SV_LoginWebFailed(client_t* cl);
qbool SV_LoginRequired(client_t* cl);
qbool SV_LoginBlockJoinRequest(client_t* cl);

// sv_master.c
void SV_SetMaster_f (void);
void SV_Heartbeat_f (void);
void Master_Shutdown (void);
void Master_Heartbeat (void);

// sv_save.c
void SV_SaveGame_f (void);
void SV_LoadGame_f (void);

//
void SV_WriteDelta(client_t* client, entity_state_t *from, entity_state_t *to, sizebuf_t *msg, qbool force);
qbool SV_SkipCommsBotMessage(client_t* client);

//
#ifdef SERVERONLY
#include "central.h"
#else
extern qbool server_cfg_done;
#endif

// These functions tell us how much time has passed since the client connected
// Sometimes this should be affected by pause (scoreboards) and sometimes not (spam, networking)
// GameTime() stops while game is paused, Connected() continues as normal
// Both return 0 if client hasn't connected yet
double SV_ClientConnectedTime(client_t* client);    // real-world time passed
double SV_ClientGameTime(client_t* client);         // affected by pause
void SV_SetClientConnectionTime(client_t* client);

#ifndef EZQUAKE_CMDLINE_PARAMS_H
// MVDSV looks up command-line parameters by name.
#define SV_CommandLineEnableCheats() (COM_CheckParm("-cheats"))
#define SV_CommandLineEnableLocalCommand() (COM_CheckParm("-enablelocalcommand"))
#define SV_CommandLineDemoCacheArgument() (COM_CheckParm("-democache"))
#define SV_CommandLineProgTypeArgument() (COM_CheckParm("-progtype"))
#define SV_CommandLineUseMinimumMemory() (COM_CheckParm("-minmemory"))
#define SV_CommandLineHeapSizeMemoryKB() (COM_CheckParm("-heapsize"))
#define SV_CommandLineHeapSizeMemoryMB() (COM_CheckParm("-mem"))
#else
#define SV_CommandLineEnableCheats() (COM_CheckParm(cmdline_param_server_enablecheats))
#define SV_CommandLineEnableLocalCommand() (COM_CheckParm(cmdline_param_server_enablelocalcommand))
#define SV_CommandLineDemoCacheArgument() (COM_CheckParm(cmdline_param_server_democache_kb))
#define SV_CommandLineProgTypeArgument() (COM_CheckParm(cmdline_param_server_progtype))
#define SV_CommandLineUseMinimumMemory() (COM_CheckParm(cmdline_param_host_memory_minimum))
#define SV_CommandLineHeapSizeMemoryKB() (COM_CheckParm(cmdline_param_host_memory_kb))
#define SV_CommandLineHeapSizeMemoryMB() (COM_CheckParm(cmdline_param_host_memory_mb))
#endif

#endif /* !__SERVER_H__ */
