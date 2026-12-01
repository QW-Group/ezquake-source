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

#ifdef FTE_PEXT2_VOICECHAT

#include <speex/speex.h>
#include <speex/speex_preprocess.h>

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
static cvar_t cl_voip_capturingvol = { "cl_voip_capturingvol", "0.5" };                // Multiplier applied while capturing, to avoid your audio from being heard by others.
static cvar_t cl_voip_play = { "cl_voip_play", "1", CVAR_NONE, S_Voip_Play_Callback }; // Enables voip playback from other clients connected to server.
static cvar_t cl_voip_micamp = { "cl_voip_micamp", "2" };                              // Amplifies your microphone when using voip.
static cvar_t cl_voip_demorecord = { "cl_voip_demorecord", "1" };                      // Record VOIP in demo.
static cvar_t cl_voip_showmeter = { "cl_voip_showmeter", "1" };                        // Show speech volume above the hud.  0 = hide, 1=when transmitting, 2=even when voice-activation not triggered
static cvar_t cl_voip_showmeter_x = { "cl_voip_showmeter_x", "0" };                    // horizontal coordinate
static cvar_t cl_voip_showmeter_y = { "cl_voip_showmeter_y", "0" };                    // vertical coordinate

static float voicevolumemod = 1; // voice volume modifier.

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

	unsigned char decseq[MAX_CLIENTS];	/*sender's sequence, to detect+cover minor packetloss*/
	unsigned char decgen[MAX_CLIENTS];	/*last generation. if it changes, we flush the decoder to reset packet loss*/
	float decamp[MAX_CLIENTS];	/*amplify them by this*/
	float lastspoke[MAX_CLIENTS];	/*time when they're no longer considered talking. if future, they're talking*/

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

// Sets up the codecs the first time voice is used; false if they couldn't be
static qbool S_Voip_Init (void)
{
	int i;

	if (voice.inited)
		return voice.loaded;
	voice.inited = true;

	for (i = 0; i < MAX_CLIENTS; i++)
		voice.decamp[i] = 1;
	voice.loaded = S_Voip_InitSpeex ();
	return voice.loaded;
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

	voice.preproc = speex_preprocess_state_init (voice.speex.framesize, voice.speex.samplerate);
	if (!voice.preproc)
		return;
	speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_DENOISE, &on);
	speex_preprocess_ctl (voice.preproc, SPEEX_PREPROCESS_SET_AGC, &on);

	voice.driverctx = (void*)(intptr_t)S_CaptureDriverInit (voice.speex.samplerate);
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
	unsigned int i;

	decodesamps = 0;
	newseq = 0;
	drops = 0;
	start = data;

	if (voice.decgen[sender] != gen) {
		speex_bits_reset (&voice.speex.decbits[sender]);
		voice.decgen[sender] = gen;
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
		if (amp != 1) {
			for (i = decodesamps; i < decodesamps + voice.speex.framesize; i++)
				decodebuf[i] *= amp;
		}
		decodesamps += voice.speex.framesize;
	}
	voice.decseq[sender] += newseq;

	if (drops)
		Con_DPrintf ("%i dropped audio frames\n", drops);

	if (decodesamps > 0) {
		S_RawAudio (sender, (byte*)decodebuf, voice.speex.samplerate, decodesamps, 1, 2);
	}
}

// Called when data is received from server
// TODO: store the voip data and then process in the main S_Update() call
void S_Voip_Parse (void)
{
	unsigned int sender;
	int bytes;
	unsigned char data[1024];
	unsigned char seq, gen;

	sender = MSG_ReadByte ();
	gen = MSG_ReadByte ();
	seq = MSG_ReadByte ();
	bytes = MSG_ReadShort ();

	if (bytes > sizeof (data) || !cl_voip_play.integer || !S_Voip_Init () || (gen & 0xf0)) {
		Com_DPrintf ("skip data: %d\n", bytes);
		MSG_ReadSkip (bytes);
		return;
	}
	MSG_ReadData (data, bytes);

	sender &= MAX_CLIENTS - 1;

	voice.lastspoke[sender] = cls.realtime + 0.5;
	S_Voip_DecodeSpeex (sender, gen, seq, data, bytes, voice.decamp[sender]);
}

// One Speex frame of the capture into out, behind a length byte; returns the bytes used
static unsigned int S_Voip_EncodeSpeex(short *pcm, unsigned char *out, unsigned int outsize)
{
	speex_bits_reset (&voice.speex.encbits);
	speex_encode_int (voice.speex.encoder, pcm, &voice.speex.encbits);
	out[0] = speex_bits_write (&voice.speex.encbits, (char *)out + 1, outsize - 1);
	return 1 + out[0];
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
	float level, f;
	float micamp = cl_voip_micamp.value;
	qbool voipsendenable = (cl_voip_play.integer && (cls.fteprotocolextensions2 & FTE_PEXT2_VOICECHAT));

	if (!voipsendenable) {
		S_Capture_Shutdown();
		return;
	}

	voipsendenable = cl_voip_send.integer > 0;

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
		}
		else {
			voice.capturepos += S_CaptureDriverUpdate (voice.driverctx, (unsigned char*)voice.capturebuf + voice.capturepos, 1, sizeof (voice.capturebuf) - voice.capturepos);
		}
		S_CaptureDriverStart (voice.driverctx);

		voicevolumemod = cl_voip_capturingvol.value;
	}

	voice.capturepos += S_CaptureDriverUpdate (voice.driverctx, (unsigned char*)voice.capturebuf + voice.capturepos, voice.speex.framesize * 2, sizeof (voice.capturebuf) - voice.capturepos);
	if (!voice.wantsend && voice.capturepos < voice.speex.framesize * 2) {
		voice.voiplevel = -1;
		voice.capturepos = 0;
		voicevolumemod = 1;
		return;
	}

	initseq = voice.encsequence;
	level = 0;
	samps = 0;
	for (encpos = 0, outpos = 0; voice.capturepos - encpos >= voice.speex.framesize * 2 && sizeof (outbuf) - outpos > 64; voice.encsequence++) {
		start = (short*)(voice.capturebuf + encpos);

		speex_preprocess_run (voice.preproc, start);

		for (i = 0; i < voice.speex.framesize; i++) {
			f = start[i] * micamp;
			start[i] = f;
			f = (float)abs(start[i]);
			level += f*f;
		}
		samps += voice.speex.framesize;

		outpos += S_Voip_EncodeSpeex (start, outbuf + outpos, sizeof (outbuf) - outpos);
		encpos += voice.speex.framesize * 2;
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
			voice.keeps = voice.speex.samplerate * cl_voip_vad_delay.value;
		}

		if (outpos) {
			if (voice.dumps > voice.speex.samplerate / 4) {
				voice.generation++;
			}
			voice.dumps = 0;
		}
	}

	if (outpos && buf->maxsize - buf->cursize >= outpos + 4) {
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

	Cmd_AddCommand ("+voip", S_Voip_Enable_f);
	Cmd_AddCommand ("-voip", S_Voip_Disable_f);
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
	memset(&voice, 0, sizeof(voice));
}

#endif
