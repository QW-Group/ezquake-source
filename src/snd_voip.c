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
// snd_voip.c -- voice over ip (mm3)
// Original code taken from ezquake 2.2, which used speex
// Now using SDL audio capture (requires SDL 2.0.5 or above)

#include <SDL.h>
#include "quakedef.h"
#include "qsound.h"
#include "utils.h"

#ifdef FTE_PEXT2_VOICECHAT

#include <speex/speex.h>
#include <speex/speex_preprocess.h>
#include <opus.h>

// Codec ids as FTE numbers them, in bits 4-6 of the generation byte
#define VOIP_SPEEX_OLD 0
#define VOIP_OPUS 2
#define VOIP_NO_CODEC 0xff // not a codec: the sender's decoder starts over on its next packet

#define VOIP_OPUS_RATE 48000
#define VOIP_OPUS_FRAME 960 // 20 ms, what we send
#define VOIP_OPUS_MAX_FRAME 5760 // 120 ms, the longest an Opus packet decodes to
#define VOIP_OPUS_SEQ_STEP (VOIP_OPUS_RATE / 400) // FTE counts the sequence in 2.5 ms steps
#define VOIP_OPUS_MAX_CONCEAL 24 // lost steps (60 ms) covered by concealment
#define VOIP_OPUS_MIN_BITRATE 6000
#define VOIP_OPUS_MAX_BITRATE 64000
#define VOIP_OPUS_MAX_PACKET (VOIP_OPUS_MAX_BITRATE / 400) // bytes in a 20 ms frame at the highest bitrate

// FTEQW type and naming compatibility
// it's not really necessary, simple find & replace would do the job too
#ifdef _MSC_VER
#define VARGS __cdecl
#endif
#ifndef VARGS
#define VARGS
#endif

static void S_Voip_Play_Callback (cvar_t *var, char *string, qbool *cancel);
void CL_SendClientCommand (qbool reliable, char *format, ...);

static cvar_t s_inputdevice = { "s_inputdevice", "0" };                                // SDL device to use as microphone
static cvar_t cl_voip_send = { "cl_voip_send", "0", CVAR_NOTFROMSERVER };                                  // Sends voice-over-ip data to the server whenever it is set.
static cvar_t cl_voip_vad_threshhold = { "cl_voip_vad_threshhold", "15", CVAR_NOTFROMSERVER };             // This is the threshhold for voice-activation-detection when sending voip data.
static cvar_t cl_voip_vad_delay = { "cl_voip_vad_delay", "0.3", CVAR_NOTFROMSERVER };                      // Keeps sending voice data for this many seconds after voice activation would normally stop.
static cvar_t cl_voip_capturingvol = { "cl_voip_capturingvol", "1" };                  // Multiplier applied while capturing, to avoid your audio from being heard by others.
static cvar_t cl_voip_play = { "cl_voip_play", "1", CVAR_NONE, S_Voip_Play_Callback }; // Enables voip playback from other clients connected to server.
static cvar_t cl_voip_micamp = { "cl_voip_micamp", "2" };                              // Amplifies your microphone when using voip.
static cvar_t cl_voip_demorecord = { "cl_voip_demorecord", "1" };                      // Record VOIP in demo.
static cvar_t cl_voip_showmeter = { "cl_voip_showmeter", "1" };                        // Show speech volume above the hud.  0 = hide, 1=when transmitting, 2=even when voice-activation not triggered
static cvar_t cl_voip_showmeter_x = { "cl_voip_showmeter_x", "0" };                    // horizontal coordinate
static cvar_t cl_voip_showmeter_y = { "cl_voip_showmeter_y", "0" };                    // vertical coordinate
static cvar_t cl_voip_codec = { "cl_voip_codec", "1", CVAR_NOTFROMSERVER };            // 0: speex, 1: opus
static cvar_t cl_voip_bitrate = { "cl_voip_bitrate", "24000", CVAR_NOTFROMSERVER };    // Opus bits per second
static cvar_t cl_voip_test = { "cl_voip_test", "0", CVAR_NOTFROMSERVER };              // Hear your own voice locally
static cvar_t cl_voip_demo_tracked = { "cl_voip_demo_tracked", "0" };                  // MVD/QTV: play team voice only when it was sent to the tracked player

static float voicevolumemod = 1; // voice volume modifier.

// voip_volume: a player's voice louder or quieter, kept while the slot holds that name
static struct {
	char name[MAX_SCOREBOARDNAME];
	float amp;
} voip_volume[MAX_CLIENTS];

float S_VoipVoiceTransmitVolume(void)
{
	return voicevolumemod;
}

static struct
{
	qbool inited;
	qbool loaded;

	struct {
		SpeexBits encbits;
		void *encoder;
		unsigned int framesize;
		unsigned int samplerate;
		SpeexBits decbits[MAX_CLIENTS];
		void *decoder[MAX_CLIENTS];
	} speex;

	struct {
		OpusEncoder *encoder;
		int bitrate;	/*bitrate the encoder was last set to*/
		OpusDecoder *decoder[MAX_CLIENTS];	/*created when that player first sends opus*/
	} opus;

	unsigned char decseq[MAX_CLIENTS];	/*sender's sequence, to detect+cover minor packetloss*/
	unsigned char decgen[MAX_CLIENTS];	/*last generation. if it changes, we flush the decoder to reset packet loss*/
	unsigned char deccodec[MAX_CLIENTS];	/*codec of the last packet. if it changes, the decoder starts over too*/
	float lastspoke[MAX_CLIENTS];	/*time when they're no longer considered talking. if future, they're talking*/

	int enccodec;	/*codec we capture and send with*/
	unsigned int encsamplerate;
	unsigned int encframesize;
	SpeexPreprocessState *preproc;	/*denoises and levels the capture, at the codec's rate and frame size*/

	unsigned char capturebuf[32768]; /*pending data*/
	unsigned int capturepos;/*amount of pending data*/
	unsigned int encsequence;/*the outgoing sequence count*/
	unsigned int generation;/*incremented whenever capture is restarted*/
	qbool wantsend;	/*set if we're capturing data to send*/
	float voiplevel;	/*your own voice level*/
	unsigned int dumps;	/*trigger a new generation thing after a bit*/
	unsigned int keeps;	/*for vad_delay*/

	void *driverctx;	/*capture driver context*/
} voice;

static qbool S_Voip_InitSpeex (void)
{
	int i;
	const SpeexMode *mode = speex_lib_get_mode (SPEEX_MODEID_NB);

	speex_bits_init (&voice.speex.encbits);
	speex_bits_reset (&voice.speex.encbits);

	voice.speex.encoder = speex_encoder_init (mode);
	if (!voice.speex.encoder) {
		Com_Printf ("voip: couldn't create the Speex encoder\n");
		return false;
	}

	speex_encoder_ctl (voice.speex.encoder, SPEEX_GET_FRAME_SIZE, &voice.speex.framesize);
	voice.speex.samplerate = 11025;
	speex_encoder_ctl (voice.speex.encoder, SPEEX_SET_SAMPLING_RATE, &voice.speex.samplerate);

	for (i = 0; i < MAX_CLIENTS; i++) {
		speex_bits_init (&voice.speex.decbits[i]);
		speex_bits_reset (&voice.speex.decbits[i]);
		voice.speex.decoder[i] = speex_decoder_init (mode);
		if (!voice.speex.decoder[i]) {
			Com_Printf ("voip: couldn't create the Speex decoder\n");
			return false;
		}
	}
	return true;
}

static void S_Voip_ShutdownSpeex (void)
{
	int i;

	if (voice.speex.encoder)
		speex_encoder_destroy (voice.speex.encoder);
	speex_bits_destroy (&voice.speex.encbits);
	for (i = 0; i < MAX_CLIENTS; i++) {
		if (voice.speex.decoder[i])
			speex_decoder_destroy (voice.speex.decoder[i]);
		speex_bits_destroy (&voice.speex.decbits[i]);
	}
}

static qbool S_Voip_InitOpus (void)
{
	voice.opus.encoder = opus_encoder_create (VOIP_OPUS_RATE, 1, OPUS_APPLICATION_VOIP, NULL);
	if (!voice.opus.encoder) {
		Com_Printf ("voip: couldn't create the Opus encoder\n");
		return false;
	}
	return true;
}

static void S_Voip_ShutdownOpus (void)
{
	int i;

	if (voice.opus.encoder)
		opus_encoder_destroy (voice.opus.encoder);
	for (i = 0; i < MAX_CLIENTS; i++) {
		if (voice.opus.decoder[i])
			opus_decoder_destroy (voice.opus.decoder[i]);
	}
}

// Sets up the codecs the first time voice is used; false if they couldn't be
static qbool S_Voip_Init (void)
{
	if (voice.inited)
		return voice.loaded;
	voice.inited = true;

	voice.loaded = S_Voip_InitSpeex () && S_Voip_InitOpus ();
	return voice.loaded;
}

// The codec to send with, as its id on the wire
static int S_Voip_Codec(void)
{
	return cl_voip_codec.integer == 1 ? VOIP_OPUS : VOIP_SPEEX_OLD;
}

// A player's voip_volume, 1 unless set for the name now in that slot
static float S_Voip_PlayerVolume(unsigned int slot)
{
	if (voip_volume[slot].name[0] && !strcmp(voip_volume[slot].name, cl.players[slot].name)) {
		return voip_volume[slot].amp;
	}
	return 1;
}

static void S_Voip_Amplify(short *pcm, unsigned int samples, float amp)
{
	unsigned int i;

	if (amp == 1) {
		return;
	}
	for (i = 0; i < samples; i++) {
		pcm[i] = bound(-32768, pcm[i] * amp, 32767);
	}
}

static int S_CaptureDriverInit (int sampleRate)
{
	SDL_AudioDeviceID inputdevid = 0;
	SDL_AudioSpec desired, obtained;
	int ret = 0;
	const char *requested_device = NULL;

	if (SDL_WasInit (SDL_INIT_AUDIO) == 0)
		ret = SDL_InitSubSystem (SDL_INIT_AUDIO);

	if (ret == -1) {
		Con_Printf ("Couldn't initialize SDL audio: %s\n", SDL_GetError ());
		return false;
	}

	memset (&desired, 0, sizeof (desired));
	desired.freq = sampleRate;
	desired.samples = 64;
	desired.format = AUDIO_S16LSB;
	desired.channels = 1;

	/* Make audiodevice list start from index 1 so that 0 can be system default */
	if (s_inputdevice.integer > 0) {
		requested_device = SDL_GetAudioDeviceName (s_inputdevice.integer - 1, 0);
	}

	if ((inputdevid = SDL_OpenAudioDevice (requested_device, 1, &desired, &obtained, 0)) <= 0) {
		Com_Printf ("sound: couldn't open SDL audio: %s\n", SDL_GetError ());
		if (requested_device != NULL) {
			Com_Printf ("sound: retrying with default audio device\n");
			if ((inputdevid = SDL_OpenAudioDevice (NULL, 1, &desired, &obtained, 0)) <= 0) {
				Com_Printf ("sound: failure again, aborting...\n");
				return 0;
			}
			Cvar_LatchedSet (&s_inputdevice, "0");
		}
	}

	if (obtained.format != AUDIO_S16LSB) {
		Com_Printf ("SDL audio format %d unsupported.\n", obtained.format);
		SDL_CloseAudioDevice (inputdevid);
		inputdevid = 0;
		return 0;
	}

	if (obtained.channels != 1 && obtained.channels != 2) {
		Com_Printf ("SDL audio channels %d unsupported.\n", obtained.channels);
		SDL_CloseAudioDevice (inputdevid);
		inputdevid = 0;
		return 0;
	}

	Com_Printf ("Using SDL audio capture driver: %s @ %d Hz (samplerate %d)\n", SDL_GetCurrentAudioDriver (), obtained.freq, obtained.samples);
	SDL_PauseAudioDevice (inputdevid, 0);

	return inputdevid;
}

static void S_CaptureDriverStart (void *ctx)
{
	SDL_AudioDeviceID inputdevid = (SDL_AudioDeviceID)(intptr_t)ctx;

	SDL_PauseAudioDevice (inputdevid, 0);
}

static void S_CaptureDriverStop (void *ctx)
{
	SDL_AudioDeviceID inputdevid = (SDL_AudioDeviceID)(intptr_t)ctx;

	SDL_PauseAudioDevice (inputdevid, 1);
}

static void S_CaptureDriverShutdown (void *ctx)
{
	SDL_AudioDeviceID inputdevid = (SDL_AudioDeviceID)(intptr_t)ctx;

	if (inputdevid) {
		SDL_CloseAudioDevice (inputdevid);
	}
}

static unsigned int S_CaptureDriverUpdate (void* driverContext, unsigned char* buffer, int minBytes, int maxBytes)
{
	SDL_AudioDeviceID inputdevid = (SDL_AudioDeviceID)(intptr_t)driverContext;
	unsigned int available = SDL_GetQueuedAudioSize (inputdevid);

	if (available > minBytes) {
		return SDL_DequeueAudio (inputdevid, buffer, maxBytes);
	}

	return 0;
}

// Opens the microphone, and the preprocessor that denoises and levels it, at the codec's rate and frame size
static void S_Voip_OpenCapture (void)
{
	int on = 1;

	voice.enccodec = S_Voip_Codec ();
	voice.encsamplerate = voice.enccodec == VOIP_OPUS ? VOIP_OPUS_RATE : voice.speex.samplerate;
	voice.encframesize = voice.enccodec == VOIP_OPUS ? VOIP_OPUS_FRAME : voice.speex.framesize;

	voice.preproc = speex_preprocess_state_init (voice.encframesize, voice.encsamplerate);
	if (!voice.preproc)
		return;
	speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_DENOISE, &on);
	speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_AGC, &on);

	voice.driverctx = (void*)(intptr_t)S_CaptureDriverInit (voice.encsamplerate);
	if (!voice.driverctx) {
		speex_preprocess_state_destroy (voice.preproc);
		voice.preproc = NULL;
	}
}

// Closes what S_Voip_OpenCapture opened
static void S_Voip_CloseCapture (void)
{
	S_CaptureDriverShutdown (voice.driverctx);
	voice.driverctx = NULL;
	if (voice.preproc) {
		speex_preprocess_state_destroy (voice.preproc);
		voice.preproc = NULL;
	}
}

typedef struct voip_data_s {
	unsigned int sender;
	unsigned char gen;
	unsigned char seq;
	int bytes;
	unsigned char data[1024];
} voip_data_t;

// One Speex message: each frame behind a length byte, seq counts frames, a gap is filled in by the decoder
static void S_Voip_DecodeSpeex(unsigned int sender, unsigned char gen, unsigned char seq,
	unsigned char *data, int bytes, float amp)
{
	unsigned char *start;
	short decodebuf[1024];
	unsigned int decodesamps, len, newseq, drops;

	decodesamps = 0;
	newseq = 0;
	drops = 0;
	start = data;

	if (voice.decgen[sender] != gen || voice.deccodec[sender] != VOIP_SPEEX_OLD) {
		speex_bits_reset (&voice.speex.decbits[sender]);
		voice.decgen[sender] = gen;
		voice.deccodec[sender] = VOIP_SPEEX_OLD;
		voice.decseq[sender] = seq;
	}

	while (bytes > 0) {
		if (decodesamps + voice.speex.framesize > sizeof (decodebuf) / sizeof (decodebuf[0])) {
			S_RawAudio (sender, (byte*)decodebuf, voice.speex.samplerate, decodesamps, 1, 2);
			decodesamps = 0;
		}

		if (voice.decseq[sender] != seq) {
			speex_decode_int (voice.speex.decoder[sender], NULL, decodebuf + decodesamps);
			voice.decseq[sender]++;
			drops++;
		}
		else {
			bytes--;
			len = *start++;
			speex_bits_read_from (&voice.speex.decbits[sender], (char *)start, len);
			bytes -= len;
			start += len;
			speex_decode_int (voice.speex.decoder[sender], &voice.speex.decbits[sender], decodebuf + decodesamps);
			newseq++;
		}
		S_Voip_Amplify (decodebuf + decodesamps, voice.speex.framesize, amp);
		decodesamps += voice.speex.framesize;
	}
	voice.decseq[sender] += newseq;

	if (drops)
		Con_DPrintf ("%i dropped audio frames\n", drops);

	if (decodesamps > 0) {
		S_RawAudio (sender, (byte*)decodebuf, voice.speex.samplerate, decodesamps, 1, 2);
	}
}

// One Opus packet, as FTE sends them: seq counts 2.5 ms steps, a gap is covered by concealment
static void S_Voip_DecodeOpus(unsigned int sender, unsigned char gen, unsigned char seq,
	const unsigned char *data, int bytes, float amp)
{
	short pcm[VOIP_OPUS_MAX_FRAME];
	unsigned char missing;
	int samples;

	if (bytes <= 0) {
		return;
	}
	if (!voice.opus.decoder[sender] && !(voice.opus.decoder[sender] = opus_decoder_create(VOIP_OPUS_RATE, 1, NULL))) {
		return;
	}

	if (voice.decgen[sender] != gen || voice.deccodec[sender] != VOIP_OPUS) {
		opus_decoder_ctl(voice.opus.decoder[sender], OPUS_RESET_STATE);
		voice.decgen[sender] = gen;
		voice.deccodec[sender] = VOIP_OPUS;
		voice.decseq[sender] = seq;
	}

	missing = seq - voice.decseq[sender];
	if (missing > 256 - VOIP_OPUS_MAX_CONCEAL) { // just behind what was played: late
		return;
	}
	if (missing > 0 && missing <= VOIP_OPUS_MAX_CONCEAL) {
		samples = opus_decode(voice.opus.decoder[sender], NULL, 0, pcm, missing * VOIP_OPUS_SEQ_STEP, 0);
		if (samples > 0) {
			S_Voip_Amplify(pcm, samples, amp);
			S_RawAudio(sender, (byte *)pcm, VOIP_OPUS_RATE, samples, 1, 2);
		}
		Con_DPrintf("%.1f ms of voice lost\n", missing * 2.5f);
	}
	// a longer gap isn't covered: play on from here

	samples = opus_decode(voice.opus.decoder[sender], data, bytes, pcm, VOIP_OPUS_MAX_FRAME, 0);
	if (samples <= 0) {
		return;
	}
	S_Voip_Amplify(pcm, samples, amp);
	S_RawAudio(sender, (byte *)pcm, VOIP_OPUS_RATE, samples, 1, 2);
	voice.decseq[sender] = seq + samples / VOIP_OPUS_SEQ_STEP;
}

// A voice packet from sender played back, whichever codec it is in
static void S_Voip_Decode(unsigned int sender, unsigned char codec, unsigned char gen, unsigned char seq,
	unsigned char *data, int bytes)
{
	float amp = S_Voip_PlayerVolume(sender);

	if (codec != VOIP_SPEEX_OLD && codec != VOIP_OPUS) {
		Com_DPrintf("skip voip codec %d\n", codec);
		return;
	}

	voice.lastspoke[sender] = cls.realtime + 0.5;
	if (codec == VOIP_OPUS) {
		S_Voip_DecodeOpus(sender, gen, seq, data, bytes, amp);
	}
	else {
		S_Voip_DecodeSpeex(sender, gen, seq, data, bytes, amp);
	}
}

// Called when data is received from server
// TODO: store the voip data and then process in the main S_Update() call
void S_Voip_Parse (void)
{
	unsigned int sender;
	int bytes;
	unsigned char data[1024];
	unsigned char seq, gen, codec;

	sender = MSG_ReadByte ();
	gen = MSG_ReadByte ();
	codec = gen >> 4;
	gen &= 0x0f;
	seq = MSG_ReadByte ();
	bytes = MSG_ReadShort ();

	if (bytes > sizeof (data) || !cl_voip_play.integer || !S_Voip_Init ()) {
		Com_DPrintf ("skip data: %d\n", bytes);
		MSG_ReadSkip (bytes);
		return;
	}
	MSG_ReadData (data, bytes);

	sender &= MAX_CLIENTS - 1;

	// Team voice in an MVD carries its receivers; free-fly still hears all of it.
	// The skipped packets aren't losses to conceal later, so the decoder starts over.
	if (cls.mvdplayback && cl_voip_demo_tracked.integer && Cam_TrackNum() != -1 && CL_Demo_NotForTrackedPlayer()) {
		voice.deccodec[sender] = VOIP_NO_CODEC;
		return;
	}

	if (cl_voip_test.integer && sender == cl.playernum) {
		return;	/*heard locally already*/
	}
	S_Voip_Decode (sender, codec, gen, seq, data, bytes);
}

// One Speex frame of the capture into out, behind a length byte; returns the bytes used
static unsigned int S_Voip_EncodeSpeex(short *pcm, unsigned char *out, unsigned int outsize)
{
	speex_bits_reset (&voice.speex.encbits);
	speex_encode_int (voice.speex.encoder, pcm, &voice.speex.encbits);
	out[0] = speex_bits_write (&voice.speex.encbits, (char *)out + 1, outsize - 1);
	return 1 + out[0];
}

// One Opus frame of the capture into out, behind a two-byte length (0: it failed); returns the bytes used
static unsigned int S_Voip_EncodeOpus(const short *pcm, unsigned char *out, unsigned int outsize)
{
	int len = opus_encode(voice.opus.encoder, pcm, VOIP_OPUS_FRAME, out + 2, outsize - 2);

	len = max(len, 0);
	out[0] = len & 0xff;
	out[1] = len >> 8;
	return 2 + len;
}

// cl_voip_bitrate given to the Opus encoder when it changed
static void S_Voip_UpdateOpusBitrate(void)
{
	int bitrate = bound(VOIP_OPUS_MIN_BITRATE, cl_voip_bitrate.integer, VOIP_OPUS_MAX_BITRATE);

	if (voice.opus.bitrate != bitrate) {
		voice.opus.bitrate = bitrate;
		opus_encoder_ctl(voice.opus.encoder, OPUS_SET_BITRATE(bitrate));
	}
}

// The packets S_Voip_Transmit kept, a message each with the codec in the generation byte (buf NULL: none),
// and played back here too under cl_voip_test
static void S_Voip_SendOpus(unsigned char clc, sizebuf_t *buf, unsigned char seq,
	unsigned char *packets, unsigned int bytes)
{
	unsigned int pos, len;

	for (pos = 0; pos + 2 <= bytes; pos += 2 + len, seq += VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP) {
		len = packets[pos] | (packets[pos + 1] << 8);
		if (!len) {
			continue;
		}
		if (cl_voip_test.integer) {
			S_Voip_Decode(cl.playernum & (MAX_CLIENTS - 1), VOIP_OPUS, voice.generation & 0x0f, seq,
				packets + pos + 2, len);
		}
		if (buf && buf->maxsize - buf->cursize < (int)len + 5) {
			buf = NULL; // full: the rest isn't sent
		}
		if (!buf) {
			continue;
		}
		MSG_WriteByte(buf, clc);
		MSG_WriteByte(buf, (VOIP_OPUS << 4) | (voice.generation & 0x0f));
		MSG_WriteByte(buf, seq);
		MSG_WriteShort(buf, len);
		SZ_Write(buf, packets + pos + 2, len);
	}
}

// Called just prior to sending command to server
void S_Voip_Transmit (unsigned char clc, sizebuf_t *buf)
{
	unsigned char outbuf[1024];
	unsigned int outpos;//in bytes
	unsigned int encpos;//in bytes
	short *start;
	unsigned char initseq;//in frames
	unsigned int i;
	unsigned int samps;
	unsigned int minroom;//in bytes, left in outbuf for another frame
	float level, f;
	float micamp = cl_voip_micamp.value;
	qbool canwrite = buf && cl_voip_play.integer && (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT);
	qbool voipsendenable = canwrite || cl_voip_test.integer;

	if (!voipsendenable) {
		if (voice.inited)	/*called every frame while disconnected: nothing to free most of the time*/
			S_Capture_Shutdown();
		return;
	}

	voipsendenable = cl_voip_send.integer > 0;

	if (voice.driverctx && voice.enccodec != S_Voip_Codec ()) {
		/*the codec changed: capture again at its rate*/
		S_Voip_CloseCapture ();
		voice.capturepos = 0;
		voice.wantsend = false;
		voicevolumemod = 1;
	}

	if (!voice.driverctx) {
		voice.voiplevel = -1;
		/*only init the first time capturing is requested*/
		if (!voipsendenable)
			return;

		/*see if we can init the codecs...*/
		if (!S_Voip_Init ())
			return;

		S_Voip_OpenCapture ();
	}

	/*couldn't init a driver?*/
	if (!voice.driverctx) {
		return;
	}

	if (!voipsendenable && voice.wantsend) {
		voice.wantsend = false;
		voice.capturepos += S_CaptureDriverUpdate (voice.driverctx, (unsigned char*)voice.capturebuf + voice.capturepos, 1, sizeof (voice.capturebuf) - voice.capturepos);
		S_CaptureDriverStop (voice.driverctx);
		/*note: we still grab audio to flush everything that was captured while it was active*/
	}
	else if (voipsendenable && !voice.wantsend) {
		voice.wantsend = true;
		if (!voice.capturepos) {	/*if we were actually still sending, it was probably only off for a single frame, in which case don't reset it*/
			voice.dumps = 0;
			voice.generation++;
			voice.encsequence = 0;
			speex_bits_reset (&voice.speex.encbits);
			opus_encoder_ctl (voice.opus.encoder, OPUS_RESET_STATE);
		}
		else {
			voice.capturepos += S_CaptureDriverUpdate (voice.driverctx, (unsigned char*)voice.capturebuf + voice.capturepos, 1, sizeof (voice.capturebuf) - voice.capturepos);
		}
		S_CaptureDriverStart (voice.driverctx);

		voicevolumemod = cl_voip_capturingvol.value;
	}

	voice.capturepos += S_CaptureDriverUpdate (voice.driverctx, (unsigned char*)voice.capturebuf + voice.capturepos, voice.encframesize * 2, sizeof (voice.capturebuf) - voice.capturepos);
	if (!voice.wantsend && voice.capturepos < voice.encframesize * 2) {
		voice.voiplevel = -1;
		voice.capturepos = 0;
		voicevolumemod = 1;
		return;
	}

	minroom = 64;
	if (voice.enccodec == VOIP_OPUS) {
		S_Voip_UpdateOpusBitrate ();
		minroom = 2 + VOIP_OPUS_MAX_PACKET;
	}

	initseq = voice.encsequence;
	level = 0;
	samps = 0;
	for (encpos = 0, outpos = 0; voice.capturepos - encpos >= voice.encframesize * 2 && sizeof (outbuf) - outpos > minroom; encpos += voice.encframesize * 2) {
		start = (short*)(voice.capturebuf + encpos);

		speex_preprocess_run (voice.preproc, start);

		for (i = 0; i < voice.encframesize; i++) {
			f = start[i] * micamp;
			start[i] = bound (-32768, f, 32767);
			f = (float)abs(start[i]);
			level += f*f;
		}
		samps += voice.encframesize;

		if (voice.enccodec == VOIP_OPUS) {
			/*one packet a message, as FTE sends them: kept here and sent by S_Voip_SendOpus*/
			outpos += S_Voip_EncodeOpus (start, outbuf + outpos, sizeof (outbuf) - outpos);
			voice.encsequence += VOIP_OPUS_FRAME / VOIP_OPUS_SEQ_STEP;
		}
		else {
			outpos += S_Voip_EncodeSpeex (start, outbuf + outpos, sizeof (outbuf) - outpos);
			voice.encsequence++;
		}
	}

	if (samps) {
		float nl = (3000 * level) / (32767.0f * 32767 * samps);

		voice.voiplevel = (voice.voiplevel * 7 + nl) / 8;
		if (voice.voiplevel < cl_voip_vad_threshhold.integer && !(cl_voip_send.integer & 2)) {
			/*try and dump it, it was too quiet, and they're not pressing +voip*/
			if (voice.keeps > samps) {
				/*but not instantly*/
				voice.keeps -= samps;
			}
			else {
				outpos = 0;
				voice.dumps += samps;
				voice.keeps = 0;
			}
		}
		else {
			voice.keeps = voice.encsamplerate * cl_voip_vad_delay.value;
		}

		if (outpos) {
			if (voice.dumps > voice.encsamplerate / 4) {
				voice.generation++;
			}
			voice.dumps = 0;
		}
	}

	if (voice.enccodec == VOIP_OPUS) {
		S_Voip_SendOpus (clc, canwrite ? buf : NULL, initseq, outbuf, outpos);
		outpos = 0;	/*sent as packets of their own*/
	}
	if (outpos && cl_voip_test.integer) {
		S_Voip_Decode (cl.playernum & (MAX_CLIENTS - 1), VOIP_SPEEX_OLD, voice.generation & 0x0f, initseq,
			outbuf, outpos);
	}
	if (outpos && canwrite && buf->maxsize - buf->cursize >= outpos + 4) {
		MSG_WriteByte (buf, clc);
		MSG_WriteByte (buf, (voice.generation & 0x0f)); /*gonna leave that nibble clear here... in this version, the client will ignore packets with those bits set. can use them for codec or something*/
		MSG_WriteByte (buf, initseq);
		MSG_WriteShort (buf, outpos);
		SZ_Write (buf, outbuf, outpos);
	}

	/*remove sent data*/
	memmove (voice.capturebuf, voice.capturebuf + encpos, voice.capturepos - encpos);
	voice.capturepos -= encpos;
}

// Called when VOIP playback is toggled - pass stop/start to server
static void S_Voip_Play_Callback (cvar_t *var, char *string, qbool *cancel)
{
	if (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT) {
		if (atoi (string))
			CL_SendClientCommand (true, "unmuteall");
		else
			CL_SendClientCommand (true, "muteall");
	}
}

// Add to the ignore list
void S_Voip_Ignore (unsigned int slot, qbool ignore)
{
	if (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT) {
		CL_SendClientCommand (true, "vignore %i %i", slot, ignore);
	}
}

// +voip
static void S_Voip_Enable_f (void)
{
	Cvar_SetValue (&cl_voip_send, cl_voip_send.integer | 2);
}

// -voip
static void S_Voip_Disable_f (void)
{
	Cvar_SetValue (&cl_voip_send, cl_voip_send.integer & ~2);
}

// voip_volume <userid | name> [0 - 2]
static void S_Voip_Volume_f(void)
{
	int slot;

	if (Cmd_Argc() != 2 && Cmd_Argc() != 3) {
		Con_Printf("Usage: %s <userid | name> [0 - 2]\n", Cmd_Argv(0));
		return;
	}
	slot = Player_StringtoSlot(Cmd_Argv(1), true, true);
	if (slot < 0) {
		Con_Printf("%s : no player %s\n", Cmd_Argv(0), Cmd_Argv(1));
		return;
	}
	if (Cmd_Argc() == 3) {
		strlcpy(voip_volume[slot].name, cl.players[slot].name, sizeof(voip_volume[slot].name));
		voip_volume[slot].amp = bound(0, Q_atof(Cmd_Argv(2)), 2);
	}
	Con_Printf("%s : %s %.2f\n", Cmd_Argv(0), cl.players[slot].name, S_Voip_PlayerVolume(slot));
}

// 
void S_Voip_RegisterCvars (void)
{
	Cvar_SetCurrentGroup (CVAR_GROUP_SOUND);
	Cvar_Register (&cl_voip_send);
	Cvar_Register (&cl_voip_vad_threshhold);
	Cvar_Register (&cl_voip_vad_delay);
	Cvar_Register (&cl_voip_capturingvol);
	Cvar_Register (&cl_voip_play);
	Cvar_Register (&cl_voip_micamp);
	Cvar_Register (&cl_voip_demorecord);
	Cvar_Register (&cl_voip_showmeter);
	Cvar_Register (&cl_voip_showmeter_x);
	Cvar_Register (&cl_voip_showmeter_y);
	Cvar_Register (&cl_voip_codec);
	Cvar_Register (&cl_voip_bitrate);
	Cvar_Register (&cl_voip_test);
	Cvar_Register (&cl_voip_demo_tracked);

	Cmd_AddCommand ("+voip", S_Voip_Enable_f);
	Cmd_AddCommand ("-voip", S_Voip_Disable_f);
	Cmd_AddCommand ("voip_volume", S_Voip_Volume_f);
}

// Called after new serverdata received
void S_Voip_MapChange (void)
{
	Cvar_ForceCallback (&cl_voip_play);
}

int S_Voip_Loudness(void)
{
	qbool ignorevad = cl_voip_showmeter.integer == 2;

	if (voice.voiplevel > 100)
		return 100;
	if (!voice.driverctx || (!ignorevad && voice.dumps))
		return -1;
	return voice.voiplevel;
}

qbool S_Voip_ShowMeter (int* x, int* y)
{
	*x = cl_voip_showmeter_x.integer + 10;
	*y = cl_voip_showmeter_y.integer + vid.height - 8 - 10;

	return cl_voip_showmeter.integer;
}

qbool S_Voip_Speaking(unsigned int plno)
{
	if (!snd_initialized) {
		return false;
	}

	if (plno == cl.playernum) {
		return voice.voiplevel >= cl_voip_vad_threshhold.integer || (cl_voip_send.integer & 2);
	}

	return plno < MAX_CLIENTS && voice.lastspoke[plno] > cls.realtime;
}

void S_Capture_Shutdown(void)
{
	S_Voip_CloseCapture ();
	S_Voip_ShutdownSpeex ();
	S_Voip_ShutdownOpus ();
	memset(&voice, 0, sizeof(voice));
}

#endif
