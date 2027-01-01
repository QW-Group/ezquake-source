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

#ifndef CLIENTONLY
#include "qwsvdef.h"

/* Invalid appearance fields use zero; preserve all representable RD values.
 * Check QC floats before converting them, including non-finite input. */
static int SV_RD_AppearanceValue(double value, int minimum, int maximum)
{
	if (!isfinite(value) || value <= (double)minimum - 1 || value >= (double)maximum + 1) {
		return 0;
	}
	return (int)value;
}

/* Convert existing typed baselines/statics without changing legacy storage. */
void SV_RD_FromLegacy(rd_entity_state_t *to, const entity_state_t *from)
{
	MSG_RD_InitState(to);
	to->number = from->number;
	VectorCopy(from->origin, to->origin);
	VectorCopy(from->angles, to->angles);
	to->modelindex = SV_RD_AppearanceValue(from->modelindex, 0, MAX_MODELS - 1);
	to->frame = SV_RD_AppearanceValue(from->frame, 0, 65535);
	to->skinnum = SV_RD_AppearanceValue(from->skinnum, -32768, 32767);
	to->colormap = SV_RD_AppearanceValue(from->colormap, 0, 255);
	to->effects = from->effects;
	// A missing baseline has no model. Keep the RD defaults in that case.
	if (from->modelindex) {
#ifdef FTE_PEXT_TRANS
		to->trans = from->trans;
#endif
#ifdef FTE_PEXT_COLOURMOD
		memcpy(to->colourmod, from->colourmod, sizeof(to->colourmod));
#endif
	}
}

/* Internal pending marker; never passed to the wire field writer. */
#define RD_REMOVE UF_UNUSED1

typedef struct {
	rd_delta_t delta;                   // Fields and persistent prediction selections transmitted.
	unsigned short number;              // Entity slot, including reset-world slot zero.
} rd_change_t;

typedef struct {
	int sequence, count, capacity;      // Owned ring entry and allocated change count.
	rd_change_t *changes;               // Grown only to the number of emitted records.
} rd_frame_t;

struct sv_rd_state_s {
	int capacity, last_ack;             // Supported slots and acknowledged sequence.
	int cursor, player_cursor;          // Resume the world and player queues here.
	qbool world_first;                  // Share space with the world on alternate congested frames.
	uint32_t tick;                      // Local age counter, zero when the queue drains.
	uint32_t *pending_since;            // First deferred snapshot per slot, zero if unassigned.
	int slot_limit;                    // Exclusive highest queued slot; never shrinks before reset.
	rd_entity_state_t *current;         // Current desired state; number zero means absent.
	rd_delta_t *pending;               // Dirty fields/removals not yet delivered.
	byte *seen;                        // Visibility in the snapshot currently being built.
	int *introduction;                 // -1 awaiting first reset, 0 acked, otherwise first sequence+1.
	rd_frame_t frames[UPDATE_BACKUP];   // Bounded transmitted-change history.
};

/* Unacknowledged fields retain their selection, not the old field values. */
static rd_delta_t SV_RD_MergeDelta(rd_delta_t a, rd_delta_t b)
{
	a.fields |= b.fields;
	a.pred_fields |= b.pred_fields;
	return a;
}

/* Release RD allocations before a client slot or map state is reused. */
void SV_RD_ClearClient(client_t *client)
{
	struct sv_rd_state_s *rd = client->rd;
	int i;
	if (!rd) {
		return;
	}
	for (i = 0; i < UPDATE_BACKUP; ++i) {
		Q_free(rd->frames[i].changes);
	}
	Q_free(rd->current);
	Q_free(rd->pending);
	Q_free(rd->pending_since);
	Q_free(rd->seen);
	Q_free(rd->introduction);
	Q_free(rd);
	client->rd = NULL;
}

static void SV_RD_ResetCursors(struct sv_rd_state_s *rd)
{
	rd->cursor = MAX_CLIENTS + 1;
	rd->player_cursor = 1;
	rd->world_first = false;
}

/* Allocate history only for an RD connection, with the negotiated engine bound. */
void SV_RD_ResetClient(client_t *client, int capacity)
{
	struct sv_rd_state_s *rd;
	int i;
	SV_RD_ClearClient(client);
	if (capacity < 1 || capacity > MAX_EDICTS) {
		Sys_Error("Invalid RD capacity %d", capacity);
	}
	client->rd = rd = Q_malloc(sizeof(*rd));
	rd->capacity = capacity;
	rd->slot_limit = 1;
	rd->last_ack = -1;
	SV_RD_ResetCursors(rd);
	rd->tick = 0;
	rd->pending_since = Q_calloc(capacity, sizeof(*rd->pending_since));
	rd->current = Q_calloc(capacity, sizeof(*rd->current));
	rd->pending = Q_calloc(capacity, sizeof(*rd->pending));
	rd->seen = Q_calloc(capacity, sizeof(*rd->seen));
	rd->introduction = Q_calloc(capacity, sizeof(*rd->introduction));
	rd->pending[0] = (rd_delta_t){RD_REMOVE, 0};
	for (i = 0; i < UPDATE_BACKUP; ++i) {
		rd->frames[i].sequence = -1;
	}
}

/* Reset the world and every retained introduction without changing ACK history. */
static void SV_RD_ResetWorld(struct sv_rd_state_s *rd)
{
	int n;
	rd->pending[0] = (rd_delta_t){RD_REMOVE, 0};
	SV_RD_ResetCursors(rd);
	for (n = 1; n < rd->slot_limit; ++n) {
		if (rd->current[n].number) {
			rd->pending[n] = (rd_delta_t){UF_RESET, 0};
			rd->introduction[n] = -1;
		}
	}
}

/* A client without a valid delta sequence requests the complete current world. */
void SV_RD_RequestReset(client_t *client)
{
	struct sv_rd_state_s *rd = client->rd;
	if (!rd) {
		return;
	}
	SV_RD_ResetWorld(rd);
}

/* Begin collecting the real snapshot; unobserved slots become removals. */
void SV_RD_BeginSnapshot(client_t *client)
{
	if (client->rd) {
		memset(client->rd->seen, 0, client->rd->slot_limit);
	}
}

/* Queue current field values; a new/reused slot needs an acknowledged reset. */
void SV_RD_QueueEntity(client_t *client, const rd_entity_state_t *state)
{
	struct sv_rd_state_s *rd = client->rd;
	int n = state->number;
	if (!rd || n <= 0 || n >= rd->capacity) {
		return;
	}
	/* Newly reached array tails are still calloc-zero; retain the extent for
	 * removals and ACK recovery even after the highest slot disappears. */
	rd->slot_limit = max(rd->slot_limit, n + 1);
	rd->seen[n] = true;
	if (!rd->current[n].number) {
		rd->pending[n] = (rd_delta_t){UF_RESET, 0};
		rd->introduction[n] = -1;
	}
	/* A queued reset is always rebuilt against the baseline. An outstanding
	 * introduction alone may be ACKed before this change is written. */
	else if (!(rd->pending[n].fields & UF_RESET)) {
		rd->pending[n] = SV_RD_MergeDelta(rd->pending[n],
										  MSG_RD_SelectDelta(&rd->current[n], state, !client->edict || n != client->edict->e.entnum));
	}
	rd->current[n] = *state;
}

/* Lost packets reflag fields against the current slot, never obsolete values. */
static void SV_RD_Requeue(struct sv_rd_state_s *rd, const rd_frame_t *frame)
{
	int i, n;
	for (i = 0; i < frame->count; ++i) {
		n = frame->changes[i].number;
		if (!n) {
			SV_RD_ResetWorld(rd);
		}
		else if (!rd->current[n].number) {
			rd->pending[n] = (rd_delta_t){RD_REMOVE, 0};
		} else if (frame->changes[i].delta.fields & RD_REMOVE) {
			rd->pending[n] = (rd_delta_t){UF_RESET, 0};
		} else {
			rd->pending[n] = SV_RD_MergeDelta(rd->pending[n], frame->changes[i].delta);
		}
	}
}

/* A locally omitted unreliable datagram must not be retired by its packet ACK. */
void SV_RD_DroppedFrame(client_t *client, int sequence)
{
	struct sv_rd_state_s *rd = client->rd;
	rd_frame_t *frame;
	if (!rd) {
		return;
	}
	frame = &rd->frames[sequence & UPDATE_MASK];
	if (frame->sequence != sequence) {
		return;
	}
	SV_RD_Requeue(rd, frame);
	frame->count = 0;
}

/* QW netchan ACKs retire one frame and requeue earlier unacknowledged frames. */
void SV_RD_AckFrame(client_t *client, int sequence)
{
	struct sv_rd_state_s *rd = client->rd;
	int i, j;
	if (!rd || sequence <= rd->last_ack) {
		return;
	}
	for (i = 0; i < UPDATE_BACKUP; ++i) {
		rd_frame_t *f = &rd->frames[i];
		if (f->sequence <= rd->last_ack || f->sequence > sequence) {
			continue;
		}
		if (f->sequence != sequence) {
			SV_RD_Requeue(rd, f);
		} else {
			for (j = 0; j < f->count; ++j) {
				int n = f->changes[j].number;
				if (n && (f->changes[j].delta.fields & UF_RESET) && rd->introduction[n] > 0 && rd->introduction[n] <= sequence + 1) {
					rd->introduction[n] = 0;
				}
			}
		}
		f->count = 0;
	}
	rd->last_ack = sequence;
}

/* Build the change list for this packet, growing within the slot bound. */
static void SV_RD_Record(struct sv_rd_state_s *rd, rd_frame_t *frame, int number, rd_delta_t delta)
{
	if (frame->count == frame->capacity) {
		int capacity = min(rd->capacity, max(16, frame->capacity * 2));
		rd_change_t *changes = Q_malloc(capacity * sizeof(*changes));
		if (frame->count) {
			memcpy(changes, frame->changes, frame->count * sizeof(*changes));
		}
		Q_free(frame->changes);
		frame->changes = changes;
		frame->capacity = capacity;
	}
	frame->changes[frame->count].number = number;
	frame->changes[frame->count++].delta = delta;
}

/* Return the first deferred entity or end. A NULL frame probes the wire
 * size without touching ACK history. Only the final packet clears pending. */
static int SV_RD_WriteRange(client_t *client, rd_frame_t *frame, sizebuf_t *msg, int first, int end)
{
	struct sv_rd_state_s *rd = client->rd;
	int n;
	for (n = first; n < end; ++n) {
		rd_delta_t delta = rd->pending[n];
		rd_entity_state_t baseline;
		if (!delta.fields || (frame && n > MAX_CLIENTS && n < rd->cursor && !(delta.fields & RD_REMOVE))) {
			continue;
		}
		if (delta.fields & RD_REMOVE) {
			if (!MSG_RD_WriteRemove(msg, n)) {
				break;
			}
		}
		else {
			if (rd->introduction[n]) {
				delta.fields |= UF_RESET;
			}
			if (delta.fields & UF_RESET) {
				SV_RD_FromLegacy(&baseline, &EDICT_NUM(n)->e.baseline);
				delta = MSG_RD_SelectDelta(&baseline, &rd->current[n], !client->edict || n != client->edict->e.entnum);
				delta.fields |= UF_RESET;
			}
			/* Player angles carry the view-pitch / -3 basis even at rest. */
			if (n <= MAX_CLIENTS && (delta.fields & (UF_ANGLESXZ | UF_ANGLESY))) {
				delta.fields |= UF_PREDINFO;
			}
			if (!MSG_RD_WriteEntity(msg, &rd->current[n], delta, (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0)) {
				break;
			}
		}
		if (frame) {
			SV_RD_Record(rd, frame, n, delta);
		}
	}
	return n;
}

typedef struct {
	uint32_t since;
	int slot;
} rd_age_t;

static int SV_RD_CompareAge(const void *left, const void *right)
{
	const rd_age_t *a = left, *b = right;
	return (a->since > b->since) - (a->since < b->since);
}

/* At most MAX_EDICTS - 1 distinct nonzero ages can still be active.
 * Preserve ties, including the slot-number tie break in SV_RD_OldestFit. */
static void SV_RD_RebaseAges(struct sv_rd_state_s *rd)
{
	int n, count = 0;
	rd_age_t *active = Q_malloc(rd->slot_limit * sizeof(*active));
	for (n = 1; n < rd->slot_limit; ++n) {
		if (rd->pending_since[n]) {
			active[count++] = (rd_age_t){rd->pending_since[n], n};
		}
	}
	qsort(active, count, sizeof(*active), SV_RD_CompareAge);
	rd->tick = 0;
	for (n = 0; n < count; ++n) {
		if (!n || active[n].since != active[n - 1].since) {
			++rd->tick;
		}
		rd->pending_since[active[n].slot] = rd->tick;
	}
	Q_free(active);
}

/* Age all unsent changes at the snapshot boundary, including removals and
 * loss recovery. Smaller entity number wins equal timestamps. */
static int SV_RD_AgeQueue(struct sv_rd_state_s *rd)
{
	int n, count = 0;
	if (rd->tick == UINT32_MAX) {
		SV_RD_RebaseAges(rd);
	}
	++rd->tick;
	for (n = 1; n < rd->slot_limit; ++n) {
		if (rd->pending[n].fields) {
			if (!rd->pending_since[n]) {
				rd->pending_since[n] = rd->tick;
			}
			++count;
		}
	}
	return count;
}

/* Only count mandatory reset fields here. The wire writer still decides
 * whether a candidate fits, including wider fields and extensions. */
static qbool SV_RD_MayFitSmall(const client_t *client, int n, int room)
{
	const struct sv_rd_state_s *rd = client->rd;
	unsigned int fields = rd->pending[n].fields;
	if (fields & RD_REMOVE) {
		return true;
	}
	if (room < 4) {
		return false;
	}
	if (rd->introduction[n] || (fields & UF_RESET)) {
		const entity_state_t *base = &EDICT_NUM(n)->e.baseline;
		const rd_entity_state_t *to = &rd->current[n];
		int width = (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) ? 4 : msg_coordsize;
		int minimum = 4;
		if (to->origin[0] != base->origin[0] || to->origin[1] != base->origin[1]) {
			minimum += 2 * width;
		}
		if (to->origin[2] != base->origin[2]) {
			minimum += width;
		}
		if (to->modelindex != SV_RD_AppearanceValue(base->modelindex, 0, MAX_MODELS - 1)) {
			minimum += to->modelindex > 255 ? 2 : 1;
		}
		return minimum <= room;
	}
	return room >= 8 || !(fields & UF_ORIGINXY) || (room == 7 && fields == UF_ORIGINXY);
}

/* Probe only candidates older than the best fit so far. The scratch tail
 * is free until the winner is known. Equal ages favor the lower slot. */
static int SV_RD_OldestFit(client_t *client, sizebuf_t *staged, int view, int *size, qbool *has_world)
{
	struct sv_rd_state_s *rd = client->rd;
	int start = staged->cursize, room = staged->maxsize - start;
	int n, oldest = 0;

	for (n = 1; n < rd->slot_limit && room >= 2; ++n) {
		if (!rd->pending[n].fields || n == view) {
			continue;
		}
		if (n > MAX_CLIENTS) {
			*has_world = true;
		}
		if (oldest && rd->pending_since[n] >= rd->pending_since[oldest]) {
			continue;
		}
		if (room <= 16 && !SV_RD_MayFitSmall(client, n, room)) {
			continue;
		}
		if (SV_RD_WriteRange(client, NULL, staged, n, n + 1) != n) {
			oldest = n;
			*size = staged->cursize - start;
			staged->cursize = start;
		}
	}
	return oldest;
}

/* Guarantee the view and one oldest fitting record, then rotate the rest
 * of the players. Stage only players so wire numbers stay increasing. */
static void SV_RD_WritePriority(client_t *client, rd_frame_t *frame, sizebuf_t *msg)
{
	struct sv_rd_state_s *rd = client->rd;
	int view = client->edict ? client->edict->e.entnum : 0;
	int players = min(MAX_CLIENTS, rd->slot_limit - 1);
	int oldest, reserved = 0, guaranteed, first, next, share, n, i;
	struct { int offset, size; } player[MAX_CLIENTS + 1] = {0};
	byte data[MAX_DATAGRAM];
	sizebuf_t staged;
	qbool has_world = false;

	SZ_Init(&staged, data, min((int)sizeof(data), msg->maxsize - msg->cursize));
	if (client->spectator && client->spec_track > 0 && client->spec_track <= players) {
		view = client->spec_track;
	}
	if (view > 0 && view <= players && rd->pending[view].fields) {
		SV_RD_WriteRange(client, frame, &staged, view, view + 1);
		player[view].size = staged.cursize;
	}

	share = (staged.maxsize - staged.cursize) / 4;
	oldest = SV_RD_OldestFit(client, &staged, view, &reserved, &has_world);
	if (!oldest) {
		SZ_Write(msg, data, staged.cursize);
		return;
	}
	if (oldest > MAX_CLIENTS) {
		staged.maxsize -= reserved;
	}
	else {
		player[oldest].offset = staged.cursize;
		SV_RD_WriteRange(client, frame, &staged, oldest, oldest + 1);
		player[oldest].size = reserved;
	}

	guaranteed = frame->count;
	n = rd->player_cursor;
	for (i = 0; i < players; ++i) {
		if (n != view && n != oldest && rd->pending[n].fields) {
			player[n].offset = staged.cursize;
			if (SV_RD_WriteRange(client, frame, &staged, n, n + 1) == n) {
				break;
			}
			player[n].size = staged.cursize - player[n].offset;
		}
		n = n == players ? 1 : n + 1;
	}

	/* Only displace optional players when the player queue overflows.
	 * Give the world a quarter of the space after the view every other turn. */
	if (i < players && has_world && rd->world_first) {
		int room = msg->maxsize - msg->cursize;
		while (frame->count > guaranteed && room - staged.cursize < share) {
			n = frame->changes[--frame->count].number;
			staged.cursize -= player[n].size;
			player[n].size = 0;
		}
	}
	rd->world_first = i < players && !rd->world_first;
	rd->player_cursor = n;
	for (n = 1; n <= players; ++n) {
		if (player[n].size) {
			SZ_Write(msg, data + player[n].offset, player[n].size);
		}
	}

	first = MAX_CLIENTS + 1;
	if (oldest > MAX_CLIENTS) {
		msg->maxsize -= reserved;
		SV_RD_WriteRange(client, frame, msg, first, oldest);
		msg->maxsize += reserved;
		first = oldest;
		rd->cursor = oldest;
	}
	next = SV_RD_WriteRange(client, frame, msg, first, rd->slot_limit);
	rd->cursor = next < rd->slot_limit ? next : MAX_CLIENTS + 1;
}

/* Emit sorted updates within the caller's budget; retain any deferred fields. */
void SV_RD_WriteFrame(client_t *client, sizebuf_t *msg, int sequence, float time)
{
	struct sv_rd_state_s *rd = client->rd;
	rd_frame_t *frame;
	int n, start, limit = msg->maxsize;
	int count, queued = 0;
	if (!rd) {
		return;
	}
	frame = &rd->frames[sequence & UPDATE_MASK];
	if (frame->count) {
		SV_RD_Requeue(rd, frame);
	}
	frame->count = 0;
	frame->sequence = sequence;
	for (n = 1; n < rd->slot_limit; ++n) {
		if (rd->current[n].number && !rd->seen[n]) {
			rd->current[n].number = 0;
			rd->pending[n] = (rd_delta_t){RD_REMOVE, 0};
		}
	}
	if (msg->maxsize - msg->cursize < 7 + (rd->pending[0].fields ? 2 : 0)) {
		SV_RD_AgeQueue(rd);
		return;
	}
	MSG_WriteByte(msg, svc_fte_updateentities);
	MSG_WriteFloat(msg, time);
	msg->maxsize -= 2;
	if (rd->pending[0].fields) {
		MSG_RD_WriteRemove(msg, 0);
		SV_RD_Record(rd, frame, 0, (rd_delta_t){RD_REMOVE, 0});
	}
	/* Keep the usual single ordered pass until the first overflow.
	 * With a backlog, run the scheduler even if some world records fit. */
	start = msg->cursize;
	count = frame->count;
	if (rd->tick || SV_RD_WriteRange(client, frame, msg, 1, rd->slot_limit) < rd->slot_limit) {
		msg->cursize = start;
		frame->count = count;
		queued = SV_RD_AgeQueue(rd);
		SV_RD_WritePriority(client, frame, msg);
	}
	for (n = 0; n < frame->count; ++n) {
		int slot = frame->changes[n].number;
		if (rd->introduction[slot] == -1 && !(frame->changes[n].delta.fields & RD_REMOVE)) {
			rd->introduction[slot] = sequence + 1;
		}
		rd->pending[slot] = (rd_delta_t){0, 0};
		rd->pending_since[slot] = 0;
	}
	if (rd->tick && queued == frame->count - count) {
		rd->tick = 0;
		rd->cursor = MAX_CLIENTS + 1;
	}
	msg->maxsize = limit;
	MSG_WriteShort(msg, 0);
}

//=============================================================================

// because there can be a lot of nails, there is a special
// network protocol for them
#define MAX_NAILS 32
static edict_t *nails[MAX_NAILS];
static int numnails;
static int nailcount = 0;

#ifdef SV_HAS_CSQC
sizebuf_t csqcmsgbuffer;	// CSQC entity payload scratch buffer (per SendEntity call)
#endif

extern	int sv_nailmodel, sv_supernailmodel, sv_playermodel;

cvar_t	sv_nailhack	= {"sv_nailhack", "1"};

// Maximum packet entity count for live clients.
#define MAX_PACKETENTITIES_POSSIBLE 256

/* Conservative byte budget for a single entity delta record. */
#define ENTITY_DELTA_RESERVE_BYTES 40

static qbool SV_AddNailUpdate (edict_t *ent)
{
	if ((int)sv_nailhack.value)
		return false;

	if (ent->v->modelindex != sv_nailmodel && ent->v->modelindex != sv_supernailmodel)
		return false;

	if (msg_coordsize != 2)
		return false; // Do not allow nailhack in case of sv_bigcoords.

	if (numnails == MAX_NAILS)
		return true;

	nails[numnails] = ent;
	numnails++;
	return true;
}

static void SV_EmitNailUpdate (sizebuf_t *msg, qbool recorder)
{
	int x, y, z, p, yaw, n, i, count;
	byte bits[6]; // [48 bits] xyzpy 12 12 12 4 8
	edict_t *ent;


	count = min(numnails, (msg->maxsize - msg->cursize - 2) / (recorder ? 7 : 6));
	if (count <= 0)
		return;

	if (recorder)
		MSG_WriteByte (msg, svc_nails2);
	else
		MSG_WriteByte (msg, svc_nails);

	MSG_WriteByte (msg, count);

	for (n=0 ; n<count ; n++)
	{
		ent = nails[n];
		if (recorder)
		{
			if (!ent->v->colormap)
			{
				if (!((++nailcount)&255)) nailcount++;
				ent->v->colormap = nailcount&255;
			}

			MSG_WriteByte (msg, (byte)ent->v->colormap);
		}

		x = ((int)(ent->v->origin[0] + 4096 + 1) >> 1) & 4095;
		y = ((int)(ent->v->origin[1] + 4096 + 1) >> 1) & 4095;
		z = ((int)(ent->v->origin[2] + 4096 + 1) >> 1) & 4095;
		p = Q_rint(ent->v->angles[0]*(16.0/360.0)) & 15;
		yaw = Q_rint(ent->v->angles[1]*(256.0/360.0)) & 255;

		bits[0] = x;
		bits[1] = (x>>8) | (y<<4);
		bits[2] = (y>>4);
		bits[3] = z;
		bits[4] = (z>>8) | (p<<4);
		bits[5] = yaw;

		for (i=0 ; i<6 ; i++)
			MSG_WriteByte (msg, bits[i]);
	}
}

//=============================================================================


typedef enum {
	SV_DELTA_UPDATE,
	SV_DELTA_ADD,
	SV_DELTA_STATIC
} sv_delta_mode_t;

/*
==================
SV_WriteDelta

Returns true if a delta was written from a baseline or a previous packet entity.
==================
*/
static qbool SV_WriteDelta(client_t* client, const entity_state_t *from, entity_state_t *to, sizebuf_t *msg, sv_delta_mode_t mode)
{
	int bits, i;
#ifdef PROTOCOL_VERSION_FTE
	int evenmorebits = 0;
	unsigned int fte_extensions = client->fteprotocolextensions;
#endif

	// send an update
	bits = 0;

	for (i = 0; i < 3; i++)
		if (to->origin[i] != from->origin[i])
			bits |= U_ORIGIN1 << i;

	if (to->angles[0] != from->angles[0])
		bits |= U_ANGLE1;

	if (to->angles[1] != from->angles[1])
		bits |= U_ANGLE2;

	if (to->angles[2] != from->angles[2])
		bits |= U_ANGLE3;

	if (to->colormap != from->colormap)
		bits |= U_COLORMAP;

	if (to->skinnum != from->skinnum)
		bits |= U_SKIN;

	if (to->frame != from->frame)
		bits |= U_FRAME;

	if (to->effects != from->effects)
		bits |= U_EFFECTS;

	if (to->modelindex != from->modelindex) {
		bits |= U_MODEL;
#ifdef FTE_PEXT_MODELDBL
		if (to->modelindex > 255) {
			if (to->modelindex >= 512) {
				bits &= ~U_MODEL;
			}
			evenmorebits |= U_FTE_MODELDBL;
		}
#endif
	}

	if (bits & U_CHECKMOREBITS)
		bits |= U_MOREBITS;

	if (to->flags & U_SOLID)
		bits |= U_SOLID;

	// Taken from FTE
	if (msg->cursize + ENTITY_DELTA_RESERVE_BYTES > msg->maxsize && !MSG_HasOverflowHandler(msg))
	{
		// not enough space in the buffer, don't send the entity this frame. (not sending means nothing changes, and it takes no bytes!!)
		int oldnum = to->number;
		*to = *from;
		if (oldnum && !from->number) {
			to->number = oldnum;
		}
		return false;
	}

	// FTEQW appends unnumbered statics and replaces statics with a matching nonzero ID.
	if (mode == SV_DELTA_STATIC)
		to->number = 0;
	else if (!to->number)
		SV_Error("Unset entity number");

#ifdef PROTOCOL_VERSION_FTE
	if (to->number >= 512)
	{
		if (to->number >= MAX_LEGACY_EDICTS)
			SV_Error ("Entity number >= 2048");
		if (to->number & 512)
			evenmorebits |= U_FTE_ENTITYDBL;
		if (to->number & 1024)
			evenmorebits |= U_FTE_ENTITYDBL2;
	}

#ifdef U_FTE_TRANS
	if ((fte_extensions & FTE_PEXT_TRANS) && to->trans != from->trans) {
		evenmorebits |= U_FTE_TRANS;
	}
#endif

#ifdef U_FTE_COLOURMOD
	if ((fte_extensions & FTE_PEXT_COLOURMOD) && !VectorCompare(to->colourmod, from->colourmod)) {
		evenmorebits |= U_FTE_COLOURMOD;
	}
#endif

	if (evenmorebits&0xff00)
		evenmorebits |= U_FTE_YETMORE;
	if (evenmorebits&0x00ff)
		bits |= U_FTE_EVENMORE;
	if (bits & 511)
		bits |= U_MOREBITS;
#endif

	if (to->number >= sv.max_edicts) {
		/*SV_Error*/
		Con_Printf("Entity number >= MAX_EDICTS (%d), set to MAX_EDICTS - 1\n", sv.max_edicts);
		to->number = sv.max_edicts - 1;
	}

	if (!bits && mode == SV_DELTA_UPDATE) {
		return false;
	}
	i = (to->number & U_CHECKMOREBITS) | (bits&~U_CHECKMOREBITS);
	if (i & U_REMOVE)
		Sys_Error("U_REMOVE");
	MSG_WriteShort(msg, i);

	if (bits & U_MOREBITS)
		MSG_WriteByte(msg, bits & 255);
#ifdef PROTOCOL_VERSION_FTE
	if (bits & U_FTE_EVENMORE)
		MSG_WriteByte (msg, evenmorebits&255);
	if (evenmorebits & U_FTE_YETMORE)
		MSG_WriteByte (msg, (evenmorebits>>8)&255);
#endif

	if (bits & U_MODEL)
		MSG_WriteByte(msg, to->modelindex & 255);
	else if (evenmorebits & U_FTE_MODELDBL)
		MSG_WriteShort(msg, to->modelindex);
	if (bits & U_FRAME)
		MSG_WriteByte(msg, to->frame);
	if (bits & U_COLORMAP)
		MSG_WriteByte(msg, to->colormap);
	if (bits & U_SKIN)
		MSG_WriteByte(msg, to->skinnum);
	if (bits & U_EFFECTS)
		MSG_WriteByte(msg, to->effects);
	if (bits & U_ORIGIN1) {
		if (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			MSG_WriteLongCoord(msg, to->origin[0]);
		}
		else {
			MSG_WriteCoord(msg, to->origin[0]);
		}
	}
	if (bits & U_ANGLE1) {
		MSG_WriteAngle(msg, to->angles[0]);
	}
	if (bits & U_ORIGIN2) {
		if (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			MSG_WriteLongCoord(msg, to->origin[1]);
		}
		else {
			MSG_WriteCoord(msg, to->origin[1]);
		}
	}
	if (bits & U_ANGLE2) {
		MSG_WriteAngle(msg, to->angles[1]);
	}
	if (bits & U_ORIGIN3) {
		if (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			MSG_WriteLongCoord(msg, to->origin[2]);
		}
		else {
			MSG_WriteCoord(msg, to->origin[2]);
		}
	}
	if (bits & U_ANGLE3) {
		MSG_WriteAngle(msg, to->angles[2]);
	}

#ifdef U_FTE_TRANS
	if (evenmorebits & U_FTE_TRANS)
		MSG_WriteByte (msg, to->trans);
#endif

#ifdef U_FTE_COLOURMOD
	if (evenmorebits & U_FTE_COLOURMOD)
	{
		MSG_WriteByte (msg, to->colourmod[0]);
		MSG_WriteByte (msg, to->colourmod[1]);
		MSG_WriteByte (msg, to->colourmod[2]);
	}
#endif
	return true;
}

void SV_WriteSpawnDelta(client_t *client, sizebuf_t *msg, int command, const entity_state_t *state)
{
	entity_state_t to = *state;
	sv_delta_mode_t mode = command == svc_fte_spawnstatic2 ? SV_DELTA_STATIC : SV_DELTA_ADD;
	int start = msg->cursize;

	MSG_WriteByte(msg, command);
	if (!SV_WriteDelta(client, &null_entity_state, &to, msg, mode)) {
		// Skip the command too if the client cannot receive this delta.
		msg->cursize = start;
	}
}

/* Removal records use four bytes for extended entity IDs, two otherwise. */
static void SV_WriteEntityRemoval(sizebuf_t *msg, int number)
{
	if (number >= 512)
	{
		MSG_WriteShort (msg, (number & 511) | U_REMOVE | U_MOREBITS);
		MSG_WriteByte (msg, U_FTE_EVENMORE);
		if (number >= 1024)
		{
			if (number >= 1024 + 512)
			{
				MSG_WriteByte(msg, U_FTE_ENTITYDBL | U_FTE_ENTITYDBL2);
			}
			else
			{
				MSG_WriteByte(msg, U_FTE_ENTITYDBL2);
			}
		}
		else
		{
			MSG_WriteByte(msg, U_FTE_ENTITYDBL);
		}
	}
	else
	{
		MSG_WriteShort(msg, (number & 511) | U_REMOVE);
	}
}

/* Release legacy delta bases without changing ping, antilag or CSQC history. */
void SV_ClearEntityHistory(client_t *client)
{
	int i;

	Q_free(client->packet_entities);
	client->packet_entity_capacity = 0;
	for (i = 0; i < UPDATE_BACKUP; ++i) {
		client->frames[i].entities.num_entities = 0;
		client->frames[i].entities.entities = NULL;
	}
	client->delta_sequence = -1;
}

/* Allocate once for the negotiated legacy limit and reuse all ring slots. */
static void SV_AllocEntityHistory(client_t *client, int max_entities)
{
	int i;

	if (client->packet_entity_capacity == max_entities) {
		return;
	}
	SV_ClearEntityHistory(client);
	client->packet_entities = Q_malloc(UPDATE_BACKUP * max_entities * sizeof(*client->packet_entities));
	client->packet_entity_capacity = max_entities;
	for (i = 0; i < UPDATE_BACKUP; ++i) {
		client->frames[i].entities.entities = client->packet_entities + i * max_entities;
	}
}

static const entity_state_t *SV_LegacyBaselineForClient(const client_t *client, int number)
{
	const entity_state_t *baseline = &EDICT_NUM(number)->e.baseline;

	// Classic prespawn omits baselines whose model does not fit in a byte.
	if (!baseline->modelindex || (baseline->modelindex >= 256 && SV_UsesClassicLimits(client))) {
		return &null_entity_state;
	}
	return baseline;
}

/*
=============
SV_EmitPacketEntities

Writes a legacy entity delta update to the message.
Saves the state the receiver can reconstruct, including deferred removals.

=============
*/
static void SV_EmitPacketEntities(client_t *client, sv_packet_entities_t *to, sizebuf_t *msg,
                                 int max_entities, int tail_bytes)
{
	packet_entities_t sent;
	sv_packet_entities_t *from = NULL;
	byte remove_sizes[MAX_MVD_PACKET_ENTITIES];
	int oldmax = 0, oldindex, newindex, last_remove = -1;
	int remove_bytes = 0, reserved = 0, known_count, header;
	const int full_limit = msg->maxsize;

	/* A ring slot being reused cannot also supply the delta base. */
	if (client->delta_sequence != -1 && to == &client->frames[client->delta_sequence & UPDATE_MASK].entities)
		client->delta_sequence = -1;
	if (client->delta_sequence != -1)
	{
		from = &client->frames[client->delta_sequence & UPDATE_MASK].entities;
		oldmax = from->num_entities;
	}

	/* Skip this update if its header and terminator cannot fit. */
	header = from ? 2 : 1;
	if (msg->maxsize - msg->cursize < header + 2)
	{
		to->num_entities = oldmax;
		if (oldmax)
			memcpy(to->entities, from->entities, oldmax * sizeof(to->entities[0]));
		return;
	}

	/* Find removed entities and count the bytes their removal records need. */
	for (oldindex = 0, newindex = 0; oldindex < oldmax; ++oldindex)
	{
		int number = from->entities[oldindex].number;

		while (newindex < to->num_entities && to->entities[newindex].number < number)
			++newindex;
		remove_sizes[oldindex] = newindex == to->num_entities || to->entities[newindex].number != number
			? (number >= 512 ? 4 : 2) : 0;
		remove_bytes += remove_sizes[oldindex];
	}

	/* Normally retain room for effects/nails too; a crowded frame favours world progress. */
	if (tail_bytes > 0
		&& tail_bytes <= msg->maxsize - msg->cursize - header - 2 - remove_bytes - ENTITY_DELTA_RESERVE_BYTES)
		msg->maxsize -= tail_bytes;

	/* Reserve fitting removals and count the entity slots they free. */
	known_count = oldmax;
	for (oldindex = 0; oldindex < oldmax; ++oldindex)
	{
		if (!remove_sizes[oldindex])
			continue;
		if (reserved + remove_sizes[oldindex] > msg->maxsize - msg->cursize - header - 2)
			break;
		reserved += remove_sizes[oldindex];
		last_remove = oldindex;
		--known_count;
	}

	MSG_WriteByte(msg, from ? svc_deltapacketentities : svc_packetentities);
	if (from)
		MSG_WriteByte(msg, client->delta_sequence);

	/* Merge the sorted states and build the receiver's resulting state. */
	sent.num_entities = 0;
	oldindex = newindex = 0;
	while (newindex < to->num_entities || oldindex < oldmax)
	{
		int newnum = newindex < to->num_entities ? to->entities[newindex].number : 9999;
		int oldnum = oldindex < oldmax ? from->entities[oldindex].number : 9999;

		if (oldnum < newnum)
		{
			if (oldindex <= last_remove)
			{
				SV_WriteEntityRemoval(msg, oldnum);
				reserved -= remove_sizes[oldindex];
			}
			else
			{
				sent.entities[sent.num_entities++] = from->entities[oldindex];
			}
			++oldindex;
		}
		else
		{
			const int entity_limit = msg->maxsize;
			qbool existing = newnum == oldnum;
			qbool written = false;

			/* Leave room for pending removals and the terminator. */
			msg->maxsize -= reserved + 2;
			if ((existing || known_count < max_entities)
				&& msg->cursize + ENTITY_DELTA_RESERVE_BYTES <= msg->maxsize)
			{
				const entity_state_t *base = existing ? &from->entities[oldindex] : SV_LegacyBaselineForClient(client, newnum);
				written = SV_WriteDelta(client, base, &to->entities[newindex], msg, existing ? SV_DELTA_UPDATE : SV_DELTA_ADD);
			}
			msg->maxsize = entity_limit;

			/* Record emitted state; retain deferred entries and omit unsent additions. */
			if (written)
			{
				sent.entities[sent.num_entities++] = to->entities[newindex];
				if (!existing)
					++known_count;
			}
			else if (existing)
			{
				sent.entities[sent.num_entities++] = from->entities[oldindex];
			}
			if (existing)
				++oldindex;
			++newindex;
		}
	}

	MSG_WriteShort(msg, 0);
	msg->maxsize = full_limit;

	/* Save this packet's state as a future delta base. */
	to->num_entities = sent.num_entities;
	memcpy(to->entities, sent.entities, sent.num_entities * sizeof(to->entities[0]));
}

static int TranslateEffects (edict_t *ent)
{
	int fx = (int)ent->v->effects;
	if (pr_nqprogs)
		fx &= ~EF_MUZZLEFLASH;
	if (pr_nqprogs && (fx & EF_DIMLIGHT)) {
		if ((int)ent->v->items & IT_QUAD)
			fx |= EF_BLUE;
		if ((int)ent->v->items & IT_INVULNERABILITY)
			fx |= EF_RED;
	}
	return fx;
}

/* A particle effect index from a QC field, or 0 when it names no precache. */
static unsigned short SV_RD_ParticleEffect(float effect)
{
	return (effect >= 1 && effect < MAX_PARTICLE_PRECACHE && effect <= RD_TRAILEFFECT_MASK) ? (unsigned short)effect : 0;
}

/* Build the base RD representation from ordinary server entity fields. */
static void SV_RD_BuildEntityState(rd_entity_state_t *state, edict_t *ent, int number, client_t *client)
{
	MSG_RD_InitState(state);
	state->number = number;
	VectorCopy(ent->v->origin, state->origin);
	VectorCopy(ent->v->angles, state->angles);
	state->modelindex = SV_RD_AppearanceValue(ent->v->modelindex, 0, MAX_MODELS - 1);
	state->frame = SV_RD_AppearanceValue(ent->v->frame, 0, 65535);
	state->skinnum = SV_RD_AppearanceValue(ent->v->skin, -32768, 32767);
	state->colormap = SV_RD_AppearanceValue(ent->v->colormap, 0, 255);
	state->effects = TranslateEffects(ent);
	/* Player modelindex2 selects a vwep entry rather than a model precache. */
	if (number <= MAX_CLIENTS && sv.vw_model_name[0] && fofs_vw_index) {
		float index = EdictFieldFloat(ent, fofs_vw_index);
		if (index > 0 && index < MAX_VWEP_MODELS) {
			state->modelindex2 = (int)index;
		}
	}
	if (!ent->v->movetype || ent->v->movetype == MOVETYPE_STEP) {
		state->dpflags |= RENDER_STEP;
	}
	if (ent->v->solid == SOLID_BSP || (ent->v->skin < 0 && ent->v->modelindex)) {
		state->solidsize = ES_SOLID_BSP;
	} else if (ent->v->solid == SOLID_BBOX || ent->v->solid == SOLID_SLIDEBOX) {
		int x = bound(0, (int)ent->v->maxs[0] / 8, 31);
		int down = bound(0, (int)-ent->v->mins[2] / 8, 31);
		int up = bound(0, ((int)ent->v->maxs[2] + 32) / 8, 63);
		state->solidsize = x | (down << 5) | (up << 10);
	}
	if (client && ent->v->owner && PROG_TO_EDICT(ent->v->owner) == client->edict) {
		state->solidsize = 0;
	}
#ifdef FTE_PEXT_TRANS
	state->trans = SV_EdictTrans(ent);
#endif
#ifdef FTE_PEXT_COLOURMOD
	SV_EdictColourMod(ent, state->colourmod);
#endif
	// FTE's .traileffectnum and .emiteffectnum: particleeffectnum indices
	// that clients with the names draw along the entity's path or at it.
	if (fofs_traileffectnum) {
		state->traileffect = SV_RD_ParticleEffect(EdictFieldFloat(ent, fofs_traileffectnum));
	}
	if (fofs_emiteffectnum) {
		state->emiteffect = SV_RD_ParticleEffect(EdictFieldFloat(ent, fofs_emiteffectnum));
	}
}

/*
=============
SV_MVD_WritePlayersToClient
=============
*/
#ifdef SV_HAS_CSQC
static qbool SV_AddCSQCUpdate (client_t *client, edict_t *ent);
#endif
static void SV_MVD_WritePlayersToClient ( void )
{
	int j;
	demo_frame_t *demo_frame;
	demo_client_t *dcl;
	client_t *cl;
	edict_t *ent;

	if ( !sv.mvdrecording )
		return;

	demo_frame = &demo.frames[demo.parsecount&UPDATE_MASK];

	for (j = 0, cl = svs.clients, dcl = demo_frame->clients; j < MAX_CLIENTS; j++, cl++, dcl++)
	{
		if ( cl->state != cs_spawned || cl->spectator )
			continue;

		ent = cl->edict;

#ifdef SV_HAS_CSQC
		// keep the recorder's CSQC PVS list complete: players are not visited by
		// the entities loop (it starts at MAX_CLIENTS+1), so collect them here
		// to avoid the CSQC remove pass dropping an existing player entity.
		SV_AddCSQCUpdate (&demo.recorder, ent);
#endif

		dcl->parsecount = demo.parsecount;

		VectorCopy(ent->v->origin, dcl->origin);
		VectorCopy(ent->v->angles, dcl->angles);
		dcl->angles[0] *= -3;
#ifdef USE_PR2
		if( cl->isBot )
			VectorCopy(ent->v->v_angle, dcl->angles);
#endif
		dcl->angles[2] = 0; // no roll angle

		if (ent->v->health <= 0)
		{	// don't show the corpse looking around...
			dcl->angles[0] = 0;
			dcl->angles[1] = ent->v->angles[1];
			dcl->angles[2] = 0;
		}

		dcl->weaponframe = ent->v->weaponframe;
		dcl->frame       = ent->v->frame;
		dcl->skinnum     = ent->v->skin;
		dcl->model       = ent->v->modelindex;
		dcl->effects     = TranslateEffects(ent);
		dcl->flags       = 0;

		dcl->fixangle    = demo.fixangle[j];
		demo.fixangle[j] = 0;

		dcl->sec         = sv.time - cl->localtime;

		if (ent->v->health <= 0)
			dcl->flags |= DF_DEAD;
		if (ent->v->mins[2] != -24)
			dcl->flags |= DF_GIB;

		continue;
	}
}

static qbool SV_IgnorePVS(const edict_t *ent)
{
#ifdef SV_HAS_CSQC
	return ((int)ent->xv.pvsflags & PVSF_MODE_MASK) == PVSF_IGNOREPVS;
#else
	return false;
#endif
}

/*
=============
SV_PlayerVisibleToClient
=============
*/
qbool SV_PlayerVisibleToClient (client_t* client, int j, byte* pvs, edict_t* self_ent, edict_t* ent)
{
	client_t* cl = &svs.clients[j];

	// ZOID visibility tracking
	if (ent != self_ent && !(client->spec_track && client->spec_track - 1 == j))
	{
		int i;

		if (cl->spectator)
			return false;

		if (!SV_IgnorePVS(ent) &&
			pvs && ent->e.num_leafs >= 0) {
			// ignore if not touching a PV leaf
			for (i = 0; i < ent->e.num_leafs; i++) {
				if (pvs[ent->e.leafnums[i] >> 3] & (1 << (ent->e.leafnums[i] & 7))) {
					break;
				}
			}
			if (i == ent->e.num_leafs) {
				return false; // not visible
			}
		}
	}

	return true;
}

#ifdef SV_HAS_CSQC
// PVS-visible CSQC entities collected during one SV_WriteEntitiesToClient call
// (ascending by entnum): the players loop appends client edicts, the PVS loop
// appends the rest. SV_EmitCSQCUpdate walks this list so that only visible
// entities are sent, a PRESENT entity missing from the list is removed, and a
// visible entity without PRESENT is force-resend (late joiner / mid-map record).
static edict_t **csqcent;
static int csqcnuments;
static int csqcmaxents;

void SV_FreeCSQCList (void)
{
	Q_free (csqcent);
	csqcnuments = 0;
	csqcmaxents = 0;
}

/*
=============
SV_AddCSQCUpdate

Returns true if the entity is handled by the CSQC system and
should not be sent via the regular packetentities path.
=============
*/
static qbool SV_AddCSQCUpdate (client_t *client, edict_t *ent)
{
	if (!ent->xv.sendentity)
		return false;

	if (ent->e.free)
		return false;

	if (!client->csqcactive)
		return false;

	if (csqcnuments >= csqcmaxents)
	{	// grow the per-frame list (normally sized to sv.max_edicts)
		int newmax = csqcnuments + 256;
		edict_t **grown = Q_tryrealloc (csqcent, (size_t)newmax * sizeof(*csqcent));
		if (!grown)
			return false;	// out of memory: fall back to packetentities
		csqcent = grown;
		csqcmaxents = newmax;
	}
	csqcent[csqcnuments++] = ent;

	return true;
}

/*
=============
SV_EmitDeltaEntIndex

Writes a CSQC index. RD uses a third byte for slots above 16383;
other profiles use the ordinary two-byte index.
The caller reserves room for the index and the terminating short.
=============
*/
static void SV_EmitDeltaEntIndex (sizebuf_t *msg, unsigned int entnum, qbool remove, qbool extended_indices)
{
	unsigned int rflag = remove ? RD_ENTITYINDEX_REMOVE : 0;
	if (extended_indices && entnum >= RD_ENTITYINDEX_EXTEND)
	{
		MSG_WriteShort (msg, (entnum & RD_ENTITYINDEX_MASK) | RD_ENTITYINDEX_EXTEND | rflag);
		MSG_WriteByte (msg, entnum >> 14);
	}
	else
	{
		MSG_WriteShort (msg, entnum | rflag);
	}
}

// Record one entity update emitted into the current frame's datagram so a
// lost packet can re-flag it (FTE SV_EmitCSQCUpdate resend[]). The entry keeps
// the entity number plus a remove flag; on drop a remove is re-flagged
// SENDFLAGS_REMOVED (so the remove is re-sent) and a send SENDFLAGS_USABLE
// (full resend). Overflow falls back to a full resend of all PRESENT entities
// on drop (csqc_log_overflow).
static void SV_CSQC_LogAdd (client_t *client, client_frame_t *frame, int entnum, qbool removed)
{
	if (client == &demo.recorder)
		return;	// MVD recorder has its own frame store; no loss recovery there
	if (frame->csqc_log_overflow)
		return;
	if (frame->csqc_lognum >= CSQC_LOG_MAX)
	{
		// too many updates in one frame to track individually: on drop, fall
		// back to a full resend of every PRESENT entity (SV_CSQC_DroppedPacket).
		frame->csqc_log_overflow = true;
		return;
	}
	frame->csqc_log[frame->csqc_lognum] = entnum | (removed ? CSQC_LOG_REMOVE : 0);
	frame->csqc_lognum++;
}

/*
=============
SV_CSQC_DroppedPacket

A frame that went out under `sequence` was lost (client acked past it).
Re-flag the entities whose updates were in it so they are sent again.
Mirrors FTE sv_ents.c:557.
=============
*/
void SV_CSQC_DroppedPacket (client_t *client, int sequence)
{
	int i;
	client_frame_t *frame;

	if (!client->csqcactive || !client->pendingcsqcbits)
		return;

	frame = &client->frames[sequence & UPDATE_MASK];

	// skip if we never generated that frame, to avoid pulling in stale data
	if (frame->sequence != sequence)
		return;

	if (frame->csqc_log_overflow)
	{
		// too many tracked updates in that frame: resend everything PRESENT
		if ((int)sv_csqcdebug.value)
			Con_DPrintf("CSQC-DROP frame %d overflow, resend all PRESENT\n", sequence);
		for (i = 1; i < client->max_net_ents; i++)
			if (client->pendingcsqcbits[i] & SENDFLAGS_PRESENT)
				client->pendingcsqcbits[i] |= SENDFLAGS_USABLE;
	}
	else if (frame->csqc_lognum)
	{
		if ((int)sv_csqcdebug.value)
			Con_DPrintf("CSQC-DROP frame %d, re-flag %d entities\n", sequence, frame->csqc_lognum);
		for (i = 0; i < frame->csqc_lognum; i++)
		{
			int e = frame->csqc_log[i] & ~CSQC_LOG_REMOVE;

			if (e >= client->max_net_ents)
				continue;
			if (frame->csqc_log[i] & CSQC_LOG_REMOVE)
				client->pendingcsqcbits[e] |= SENDFLAGS_REMOVED;
			else
				client->pendingcsqcbits[e] |= SENDFLAGS_USABLE;
		}
		frame->csqc_lognum = 0;	// don't resend the same info twice
	}
}

/*
=============
SV_AckEntityFrame

The client acknowledged up to `framenum`; any frames between the previously
acknowledged one and this one were lost. Mirrors FTE sv_ents.c:618.
=============
*/
void SV_AckEntityFrame (client_t *client, int framenum)
{
	int frame;
	int acked = framenum;

	if (!client->csqcactive)
		return;

	frame = client->csqc_lastack + 1;
	if (framenum > client->csqc_lastack)
		client->csqc_lastack = framenum;
	if (framenum > frame + UPDATE_BACKUP)
		framenum = frame + UPDATE_BACKUP;

	for (; frame < framenum; frame++)
		SV_CSQC_DroppedPacket (client, frame);

	// The acknowledged datagram itself was delivered: drop its log so a later
	// slot reuse does not mistake it for a lost frame (it still carries
	// csqc_lognum from when it was built). Frames strictly between the previous
	// ack and this one were handled above.
	if (client->frames[acked & UPDATE_MASK].sequence == acked)
	{
		client->frames[acked & UPDATE_MASK].csqc_lognum = 0;
		client->frames[acked & UPDATE_MASK].csqc_log_overflow = false;
	}
}

/*
=============
SV_CSQC_EmitRemove

Emits a remove for entity `e` when it has PRESENT|REMOVED pending. Entities
that were never sent are just cleared (no bogus remove). Returns false when the
datagram is full (caller must stop and retry next frame).
=============
*/
static qbool SV_CSQC_EmitRemove (client_t *client, sizebuf_t *msg, int svcnumber,
                                 qbool *writtenheader, client_frame_t *logframe, int e)
{
	uint64_t bits;
	qbool extended_indices = SV_UsesRD(client);
	/* Opcode (1) + largest index (2 legacy / 3 RD) + zero terminator (2).
	 * Keep the opcode allowance even after the first record. */
	int reserve = extended_indices ? 6 : 5;

	if (e >= client->max_net_ents)
		return true;

	bits = client->pendingcsqcbits[e];
	if (!(bits & (SENDFLAGS_PRESENT | SENDFLAGS_REMOVED)))
	{
		client->pendingcsqcbits[e] = 0;	// never sent - nothing to remove
		return true;
	}

	if (!(bits & SENDFLAGS_REMOVED) && e < sv.num_edicts)
	{
		edict_t *ent = EDICT_NUM(e);
		if (!ent->e.free && ((int)ent->xv.pvsflags & PVSF_NOREMOVE))
			return true;	// client keeps it; only a remove-resend may take it away
	}

	if (msg->cursize + reserve >= msg->maxsize)
		return false;

	if (!*writtenheader)
	{
		*writtenheader = true;
		MSG_WriteByte (msg, svcnumber);
	}

	SV_EmitDeltaEntIndex (msg, e, true, extended_indices);
	SV_CSQC_LogAdd (client, logframe, e, true);
	client->pendingcsqcbits[e] = 0;
	return true;
}

/*
=============
SV_EmitCSQCUpdate

Writes CSQC entity updates, optionally with per-entity payload lengths.
Uses the persistent per-client pendingcsqcbits[].
=============
*/
static void SV_EmitCSQCUpdate (client_t *client, sizebuf_t *msg, int svcnumber, qbool allow_removes)
{
	byte messagebuffer[MAX_DATAGRAM];
	int e;
	edict_t *ent;
	qbool writtenheader = false;
	uint64_t bits;
	client_frame_t *logframe;
	qbool extended_indices = SV_UsesRD(client);
	/* Worst case: opcode (1), index (2 legacy / 3 RD), zero terminator (2).
	 * Sized updates add a 2-byte payload length; removes carry no length. */
	int remove_reserve = extended_indices ? 6 : 5;
	int reserve = remove_reserve + ((svcnumber == svc_fte_csqcentities_sized) ? 2 : 0);
	int en, entnum;
	qbool full = false;

	//we don't check that we got some already - because this is delta compressed!

	if (!client->csqcactive || !client->pendingcsqcbits)
		return;

	// The datagram we are building is transmitted under the client's next
	// outgoing sequence (Netchan_Transmit stamps it), and the client acks it as
	// netchan.incoming_acknowledged - the same numbering. Log every entity
	// update into frames[outgoing_sequence & UPDATE_MASK] so the ack handler can
	// re-flag the entities of a datagram that was actually lost. Keying this on
	// incoming_sequence mis-pairs the log with the ack once the two counters
	// diverge (e.g. on a bandwidth choke), so the wrong datagram was re-flagged
	// (FTE keys resend[] on outgoing_sequence).
	{
		int seq = client->netchan.outgoing_sequence;
		logframe = &client->frames[seq & UPDATE_MASK];
		if (logframe->sequence != seq)
		{
			// The slot is being reused for a newer datagram. Only an older frame
			// that was never acknowledged is lost (its log survives because
			// SV_AckEntityFrame never visited it); re-flag it before overwriting
			// (FTE SV_ReplaceEntityFrame). A frame that was acknowledged keeps
			// its log until this point and must not be re-flagged.
			//
			// Advancing the ack mark past the reused frame is the other half of
			// SV_ReplaceEntityFrame: the ring cannot track anything older than
			// the slot being overwritten, so SV_AckEntityFrame must not try to.
			// Without it, a one-way server->client outage longer than the frame
			// ring lets the ack handler's clamp skip the oldest un-acked frames,
			// which then fall below csqc_lastack and are never re-flagged.
			if (logframe->sequence > client->csqc_lastack)
			{
				if (logframe->csqc_lognum)
					SV_CSQC_DroppedPacket (client, logframe->sequence);
				client->csqc_lastack = logframe->sequence;
			}
			logframe->sequence = seq;
			logframe->csqc_lognum = 0;
			logframe->csqc_log_overflow = false;
		}
	}

	SZ_InitEx (&csqcmsgbuffer, messagebuffer, sizeof(messagebuffer), true);

	// Walk the PVS-visible list (ascending entnum). Entities with PRESENT bits
	// that are not in the list left the PVS (or were freed) and are removed;
	// visible entities without PRESENT are force-resend (late joiner).
	entnum = 1;
	for (en = 0; en < csqcnuments; en++, entnum++)
	{
		int mod_result = 0;
		int ve_num = NUM_FOR_EDICT (csqcent[en]);

		for (; allow_removes && entnum < ve_num; entnum++)
		{
			if (!SV_CSQC_EmitRemove (client, msg, svcnumber, &writtenheader, logframe, entnum))
			{
				full = true;
				break;
			}
		}
		if (full)
			break;

		ent = csqcent[en];
		e = ve_num;

		bits = client->pendingcsqcbits[e];
		if (bits == SENDFLAGS_PRESENT)
			continue;

		if (bits & SENDFLAGS_REMOVED)
		{	// we lost a remove, but it got readded since. make sure all is resent
			client->pendingcsqcbits[e] = SENDFLAGS_USABLE;
		}

		if (!(bits & SENDFLAGS_PRESENT))
			client->pendingcsqcbits[e] = SENDFLAGS_USABLE;	// new entity, make sure its fully transmitted

		bits = client->pendingcsqcbits[e];
		client->pendingcsqcbits[e] = 0;

		csqcmsgbuffer.cursize = 0;

#ifdef USE_PR2
		// Only PR2 mods set sendentity, so there is no PR1 path here.
		// PR2_SendEntity sets self/other from its args and restores them, so
		// nothing to do here.
		mod_result = PR2_SendEntity (ent, client->edict, (uint64_t)(bits >> SENDFLAGS_SHIFT));
#else
		mod_result = 0;
#endif

		if (csqcmsgbuffer.overflowed)
		{	// payload too big for the per-entity scratch buffer (MAX_DATAGRAM).
			// It can never fit the client datagram either, so requeueing the
			// same bits every frame would spin forever; drop
			// this entity's update with one warning and wait for a re-dirt.
			csqcmsgbuffer.overflowed = false;
			client->pendingcsqcbits[e] = 0;
			Con_Printf("CSQC: entity %i payload overflowed MSG_CSQC buffer, dropping update\n", e);
			continue;
		}

		if (mod_result)	//0 means not to tell the client about it
		{
			// diagnostic only: sv_csqcdebug 2 shows the datagram accounting
			// (cur + payload vs maxsize) that the per-entity reserve guards.
			if ((int)sv_csqcdebug.value == 2)
				Con_DPrintf("CSQC-EMIT e=%d cur=%d payload=%d max=%d reserve=%d\n",
				           e, msg->cursize, csqcmsgbuffer.cursize, msg->maxsize, reserve);
			//FIXME: don't overflow MAX_DATAGRAM... unless its too big anyway...
			if (msg->cursize + csqcmsgbuffer.cursize + reserve >= msg->maxsize)
			{
				client->pendingcsqcbits[e] = bits;
				if (csqcmsgbuffer.cursize < 32)
				{
					full = true;
					break;
				}
				continue;	// might be able to fit a different ent in there
			}

			if (!writtenheader)
			{
				writtenheader = true;
				MSG_WriteByte (msg, svcnumber);
			}
			SV_EmitDeltaEntIndex (msg, e, false, extended_indices);
			if (svcnumber == svc_fte_csqcentities_sized)	// optional extra length prefix
			{
				if (!csqcmsgbuffer.cursize)
					Con_Printf ("Warning: empty csqc packet on entity %i\n", e);
				MSG_WriteShort (msg, csqcmsgbuffer.cursize);
			}
			SZ_Write (msg, csqcmsgbuffer.data, csqcmsgbuffer.cursize);

			// the entity update went into this frame's datagram: remember what
			// was sent so a lost packet re-flags exactly these bits.
			SV_CSQC_LogAdd (client, logframe, e, false);

			client->pendingcsqcbits[e] |= SENDFLAGS_PRESENT;
		}
		else if ((bits & SENDFLAGS_PRESENT) && !((int)ent->xv.pvsflags & PVSF_NOREMOVE))
		{	// don't want to send, but they have it already
			if (msg->cursize + remove_reserve >= msg->maxsize)
			{
				client->pendingcsqcbits[e] = bits;
				full = true;
				break;
			}

			if (!writtenheader)
			{
				writtenheader = true;
				MSG_WriteByte (msg, svcnumber);
			}

			SV_EmitDeltaEntIndex (msg, e, true, extended_indices);
			SV_CSQC_LogAdd (client, logframe, e, true);
		}
	}

	// entities after the last PVS-visible one left the PVS / were freed
	if (!full && allow_removes)
	{
		for (; entnum < client->max_net_ents && entnum < sv.num_edicts; entnum++)
			if (!SV_CSQC_EmitRemove (client, msg, svcnumber, &writtenheader, logframe, entnum))
				break;
	}

	if (writtenheader)
		MSG_WriteShort (msg, 0);	// a 0 means no more.

	if ((int)sv_csqcdebug.value == 2)
		Con_Printf("CSQC-EMIT done cur=%d writtenheader=%d\n", msg->cursize, writtenheader);

	csqcnuments = 0;	// the list is rebuilt for the next client/frame

	// prevent the qc from trying to use it at inopertune times.
	csqcmsgbuffer.maxsize = 0;
	csqcmsgbuffer.data = NULL;
}

static int needcleanup = 0;

/*
=============
SV_ProcessSendFlags

Copies the ent->xv.sendflags bits into every client's pendingcsqcbits.
=============
*/
void SV_ProcessSendFlags (client_t *c)
{
	edict_t *ent;
	unsigned int e, h = 0;

	if (!c->csqcactive || !c->pendingcsqcbits)
		return;

	for (e = 1; e < sv.num_edicts && e < c->max_net_ents; e++)
	{
		ent = EDICT_NUM(e);
		if (ent->e.free || !ent->xv.sendentity)
			continue;	// only entities the CSQC system owns may be flagged
		if (ent->xv.sendflags[0] || ent->xv.sendflags[1] || ent->xv.sendflags[2])
		{
			// pack the 3 float components into the 24-bit fields of pendingcsqcbits
			c->pendingcsqcbits[e] |= ((uint64_t)((int)ent->xv.sendflags[0] & 0xffffff)
				| ((uint64_t)((int)ent->xv.sendflags[1] & 0xffffff) << 24)
				| ((uint64_t)((int)ent->xv.sendflags[2] & 0xffffff) << 48)) << SENDFLAGS_SHIFT;
			h = e;
		}
	}
	needcleanup = max(needcleanup, h);
}

/*
=============
SV_CleanupEnts

Clears the sendflags on all entities that were processed this frame.
=============
*/
void SV_CleanupEnts (void)
{
	int e, last;
	edict_t *ent;

	if (!needcleanup)
		return;

	// sv.num_edicts may have shrunk since the flags were set, so clamp the
	// range instead of returning early: skipping the clear entirely would leave
	// stale sendflags on edict slots that may be reused (spurious resends).
	last = needcleanup;
	if (last > sv.num_edicts - 1)
		last = sv.num_edicts - 1;

	for (e = 1; e <= last; e++)
	{
		ent = EDICT_NUM(e);
		ent->xv.sendflags[0] = 0;
		ent->xv.sendflags[1] = 0;
		ent->xv.sendflags[2] = 0;
	}
	needcleanup = 0;
}
#endif

// A mod's own .alpha field takes precedence over the engine field.
static int SV_EncodeEdictAlpha(edict_t *ent, int opaque)
{
	float alpha = fofs_alpha ? EdictFieldFloat(ent, fofs_alpha) : ent->xv.alpha;

	if (!alpha || alpha != alpha) { // Treat NaN as unset before converting to an integer.
		return 255;
	}
	return (int)bound(1, alpha * opaque, opaque);
}

int SV_EdictTrans(edict_t *ent)
{
	// Entity deltas reserve 255 for the material default.
	return SV_EncodeEdictAlpha(ent, 254);
}

#ifdef FTE_PEXT_COLOURMOD
// QC uses the zero vector for no tint. On the wire a multiplier of 1 is 32.
void SV_EdictColourMod(const edict_t *ent, byte colourmod[3])
{
	int i;

	if (VectorCompare(ent->xv.colourmod, vec3_origin)) {
		VectorCopy(null_entity_state.colourmod, colourmod);
		return;
	}

	for (i = 0; i < 3; ++i) {
		colourmod[i] = (byte)boundf(0, ent->xv.colourmod[i] * 32, 255);
	}
}
#endif

/* Shared player fields; live callers retain their recipient-specific omissions. */
static void SV_RD_BuildPlayerFields(rd_entity_state_t *state, edict_t *ent, client_t *player, int pm)
{
	int i;
	switch (pm) {
	case PM_DEAD:
		state->pmovetype = RD_MOVETYPE_TOSS;
		break;
	case PM_SPECTATOR:
	case PM_OLD_SPECTATOR:
		state->pmovetype = RD_MOVETYPE_NOCLIP;
		break;
	case PM_FLY:
		state->pmovetype = RD_MOVETYPE_FLY;
		break;
	case PM_NONE:
		state->pmovetype = RD_MOVETYPE_NONE;
		break;
	case PM_LOCK:
		state->pmovetype = RD_MOVETYPE_LOCK;
		break;
	default:
		state->pmovetype = RD_MOVETYPE_WALK;
		break;
	}
	if ((int)ent->v->flags & FL_ONGROUND) {
		state->pmovetype |= RD_MOVETYPE_ONGROUND;
	}
	if (player->jump_held) {
		state->pmovetype |= RD_MOVETYPE_JUMP_HELD;
	}
	if (pm != PM_DEAD) {
		VectorCopy(ent->v->v_angle, state->angles);
		state->angles[0] /= -3;
	}
	for (i = 0; i < 3; ++i) {
		state->velocity[i] = bound(-32768, (int)(ent->v->velocity[i] * 8), 32767);
	}
	state->movement[0] = player->lastcmd.forwardmove;
	state->movement[1] = player->lastcmd.sidemove;
	state->movement[2] = player->lastcmd.upmove;
	state->msec = bound(0, (int)(1000 * (sv.time - player->localtime)), 255);
	state->weaponframe = bound(0, (int)ent->v->weaponframe, 32767);
	if (player->spectator) {
		state->modelindex = 0;
	}
}

int SV_PMTypeForClient (client_t *cl);

/*
=============
SV_WritePlayersToClient
=============
*/
static void SV_WritePlayersToClient (client_t *client, client_frame_t *frame, byte *pvs, qbool disable_updates, sizebuf_t *msg)
{
	int msec, pflags, pm_type = 0, pm_code = 0, i, j;
	usercmd_t cmd;
	int hideent = 0;
	int trackent = 0;
	int spec_track_override = 0;
	qbool hide_players = fofs_hide_players && ((eval_t *)((byte *)(client->edict)->v + fofs_hide_players))->_int;

	if (fofs_hideentity)
		hideent = ((eval_t *)((byte *)(client->edict)->v + fofs_hideentity))->_int / pr_edict_size;

	if (fofs_trackent)
	{
		trackent = ((eval_t *)((byte *)(client->edict)->v + fofs_trackent))->_int;
		if (trackent < 1 || trackent > MAX_CLIENTS || svs.clients[trackent - 1].state != cs_spawned)
			trackent = 0;
	}

	if (client->spectator && trackent > 0 && client->spec_track > 0)
		spec_track_override = trackent;

	frame->sv_time = sv.time;

	for (j = 0; j < MAX_CLIENTS; j++)
	{
		client_t*   cl = &svs.clients[j];
		edict_t*    ent = NULL;
		edict_t*    self_ent = NULL;
		edict_t*    track_ent = NULL;
#ifdef FTE_PEXT_TRANS
		int trans = 255;
#endif

		if (fofs_visibility) {
			// Presume not visible
			((eval_t *)((byte *)(cl->edict)->v + fofs_visibility))->_int &= ~(1 << (client - svs.clients));
		}

		if (cl->state != cs_spawned)
			continue;

		if (client != cl && hide_players)
			continue;

		if (trackent && cl == client && !spec_track_override)
		{
			cl = &svs.clients[trackent - 1]; // fakenicking.

			track_ent = svs.clients[trackent - 1].edict;

			self_ent = track_ent;
			ent = track_ent;
		}
		else
		{
			self_ent = client->edict;
			ent = cl->edict;
		}

		if (spec_track_override && j == client->spec_track - 1)
		{
			cl = &svs.clients[spec_track_override - 1];
			ent = cl->edict;
		}

		// set up edicts.
		if (!SV_PlayerVisibleToClient (client, j, pvs, self_ent, ent))
			continue;

		if (fofs_visibility) {
			// Update flags so mods can tell what was visible
			((eval_t *)((byte *)(ent)->v + fofs_visibility))->_int |= (1 << (client - svs.clients));
		}

		if (j == hideent - 1)
			continue;

		if (j == trackent - 1)
		{
			if (!(spec_track_override && client->spec_track == trackent))
				continue;
		}

		if (disable_updates && ent != self_ent)
		{ // Vladis
			continue;
		}

#ifdef SV_HAS_CSQC
		if (SV_AddCSQCUpdate(client, ent))
			continue;
#endif

		if (client->rd) {
			rd_entity_state_t rd;
			int pm = track_ent ? PM_LOCK : SV_PMTypeForClient(cl);
			SV_RD_BuildEntityState(&rd, ent, j + 1, client);
			SV_RD_BuildPlayerFields(&rd, ent, cl, pm);
			if (ent == self_ent) {
				memset(rd.movement, 0, sizeof(rd.movement));
				rd.msec = 0;
			}
			if (ent != self_ent && client->spec_track != j + 1) {
				rd.weaponframe = 0;
			}
			SV_RD_QueueEntity(client, &rd);
			continue;
		}

		//====================================================
		// OK, seems we must send info about this player below

		pflags = PF_MSEC | PF_COMMAND;

		if (ent->v->modelindex != sv_playermodel)
			pflags |= PF_MODEL;
		for (i=0 ; i<3 ; i++)
			if (ent->v->velocity[i])
				pflags |= PF_VELOCITY1<<i;
		if (ent->v->effects)
			pflags |= PF_EFFECTS;
		if (ent->v->skin || ent->v->modelindex >= 256)
			pflags |= PF_SKINNUM;
		if (ent->v->health <= 0)
			pflags |= PF_DEAD;
		if (ent->v->mins[2] != -24)
			pflags |= PF_GIB;

		if (cl->spectator)
		{	// only sent origin and velocity to spectators
			pflags &= PF_VELOCITY1 | PF_VELOCITY2 | PF_VELOCITY3;
		}
		else if (ent == self_ent)
		{	// don't send a lot of data on personal entity
			pflags &= ~(PF_MSEC|PF_COMMAND);
			if (ent->v->weaponframe)
				pflags |= PF_WEAPONFRAME;
		}

#ifdef FTE_PEXT_TRANS
		if (client->fteprotocolextensions & FTE_PEXT_TRANS) {
			// Legacy playerinfo uses 255 for full opacity, also the default when omitted.
			trans = SV_EncodeEdictAlpha(ent, 255);
			if (trans != 255) {
				pflags |= PF_TRANS_Z;
			}
		}
#endif

		// Z_EXT_PM_TYPE protocol extension
		// encode pm_type and jump_held into pm_code
		pm_type = track_ent ? PM_LOCK : SV_PMTypeForClient (cl);
		switch (pm_type)
		{
			case PM_DEAD:
				pm_code = PMC_NORMAL; // plus PF_DEAD
				break;
			case PM_NORMAL:
				pm_code = PMC_NORMAL;
				if (cl->jump_held)
					pm_code = PMC_NORMAL_JUMP_HELD;
				break;
			case PM_OLD_SPECTATOR:
				pm_code = PMC_OLD_SPECTATOR;
				break;
			case PM_SPECTATOR:
				pm_code = PMC_SPECTATOR;
				break;
			case PM_FLY:
				pm_code = PMC_FLY;
				break;
			case PM_NONE:
				pm_code = PMC_NONE;
				break;
			case PM_LOCK:
				pm_code = PMC_LOCK;
				break;
			default:
				assert (false);
		}

		pflags |= pm_code << PF_PMC_SHIFT;

		// Z_EXT_PF_ONGROUND protocol extension
		if ((int)ent->v->flags & FL_ONGROUND)
			pflags |= PF_ONGROUND;

		// Z_EXT_PF_SOLID protocol extension
		if (ent->v->solid == SOLID_BBOX || ent->v->solid == SOLID_SLIDEBOX)
			pflags |= PF_SOLID;

		if (pm_type == PM_LOCK && ent == self_ent)
			pflags |= PF_COMMAND;	// send forced view angles

		if (client->spec_track && client->spec_track - 1 == j && ent->v->weaponframe)
			pflags |= PF_WEAPONFRAME;

		MSG_WriteByte (msg, svc_playerinfo);
		MSG_WriteByte (msg, j);

#if defined(FTE_PEXT_TRANS)
		if (client->fteprotocolextensions & FTE_PEXT_TRANS)
		{
			if (pflags & 0xff0000)
			{
				pflags |= PF_EXTRA_PFS;
			}
			MSG_WriteShort (msg, pflags & 0xffff);
			if (pflags & PF_EXTRA_PFS)
			{
				MSG_WriteByte(msg, (pflags & 0xff0000) >> 16);
			}
		}
		else
		{
			// Without PEXT_TRANS there's no PF_EXTRA_PFS, move
			// PF_ONGROUND and PF_SOLID to their expected offsets.
			MSG_WriteShort (msg, (pflags & 0x3fff) | ((pflags & 0xc00000) >> 8));
		}
#else
		MSG_WriteShort (msg, pflags);
#endif

		if (client->mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) {
			MSG_WriteLongCoord(msg, ent->v->origin[0]);
			MSG_WriteLongCoord(msg, ent->v->origin[1]);
			MSG_WriteLongCoord(msg, ent->v->origin[2]);
		}
		else {
			MSG_WriteCoord(msg, ent->v->origin[0]);
			MSG_WriteCoord(msg, ent->v->origin[1]);
			MSG_WriteCoord(msg, ent->v->origin[2]);
		}

		MSG_WriteByte (msg, ent->v->frame);

		if (pflags & PF_MSEC)
		{
			msec = 1000*(sv.time - cl->localtime);
			if (msec > 255)
				msec = 255;
			MSG_WriteByte (msg, msec);
		}

		if (pflags & PF_COMMAND)
		{
			cmd = cl->lastcmd;

			if (ent->v->health <= 0)
			{	// don't show the corpse looking around...
				cmd.angles[0] = 0;
				cmd.angles[1] = ent->v->angles[1];
				cmd.angles[0] = 0;
			}

			cmd.buttons = 0;	// never send buttons
			cmd.impulse = 0;	// never send impulses

			if (ent == self_ent)
			{
				// this is PM_LOCK, we only want to send view angles
				VectorCopy(ent->v->v_angle, cmd.angles);
				cmd.forwardmove = 0;
				cmd.sidemove = 0;
				cmd.upmove = 0;
			}

			if ((client->extensions & Z_EXT_VWEP) && sv.vw_model_name[0] && fofs_vw_index) {
				cmd.impulse = EdictFieldFloat (ent, fofs_vw_index);
			}

			MSG_WriteDeltaUsercmd (msg, &nullcmd, &cmd, 0);
		}

		for (i=0 ; i<3 ; i++)
			if (pflags & (PF_VELOCITY1<<i) )
				MSG_WriteShort (msg, ent->v->velocity[i]);

		if (pflags & PF_MODEL)
			MSG_WriteByte (msg, ent->v->modelindex);

		if (pflags & PF_SKINNUM)
			MSG_WriteByte (msg, (int)ent->v->skin | (((pflags & PF_MODEL)&&(ent->v->modelindex >= 256))<<7));

		if (pflags & PF_EFFECTS)
			MSG_WriteByte (msg, TranslateEffects(ent));

		if (pflags & PF_WEAPONFRAME)
			MSG_WriteByte (msg, ent->v->weaponframe);

#ifdef FTE_PEXT_TRANS
		if (pflags & PF_TRANS_Z)
		{
			MSG_WriteByte (msg, trans);
		}
#endif
	}
}

/*
=============
SV_EntityVisibleToClient
=============
*/
qbool SV_EntityVisibleToClient (client_t* client, int e, byte* pvs)
{
	edict_t* ent = EDICT_NUM (e);

	if (pr_nqprogs)
	{
		// don't send the player's model to himself
		if (e < MAX_CLIENTS + 1 && svs.clients[e-1].state != cs_free)
			return false;
	}

	// SendEntity can supply visible content without a model.
	if (
#ifdef SV_HAS_CSQC
		!(ent->xv.sendentity && client->csqcactive) &&
#endif
		(!ent->v->modelindex || !*PR_GetEntityString(ent->v->model)))
		return false;

	// PVSF_IGNOREPVS entities are global (scoreboard/HUD/objectives): skip the
	// PVS leaf test. PVSF_USEPHS is not implemented and falls back to PVS.
	if (!SV_IgnorePVS(ent) &&
		pvs && ent->e.num_leafs >= 0 )
	{
		int i;

		// ignore if not touching a PV leaf
		for (i=0 ; i < ent->e.num_leafs ; i++)
			if (pvs[ent->e.leafnums[i] >> 3] & (1 << (ent->e.leafnums[i]&7) ))
				break;

		if (i == ent->e.num_leafs)
			return false;		// not visible
	}

	return true;
}

/* Translate NQ flashes once, retaining RD recorder events until their snapshot. */
void SV_WriteNQMuzzleFlashes(sizebuf_t *msg)
{
	int e;
	edict_t *ent;

	if (!pr_nqprogs) {
		return;
	}
	for (e = 1, ent = EDICT_NUM(e); e < sv.num_edicts; ++e, ent = NEXT_EDICT(ent)) {
		if (!ent->v->modelindex || !*PR_GetEntityString(ent->v->model)) {
			continue;
		}
		if ((int)ent->v->effects & EF_MUZZLEFLASH) {
			byte data[3] = {svc_muzzleflash, (byte)e, (byte)(e >> 8)};

			if (sv.mvdrecording && SV_MVD_UsesRD()) {
				SZ_Write(&demo.recorder.datagram, data, sizeof(data));
			}
			ent->v->effects = (int)ent->v->effects & ~EF_MUZZLEFLASH;
			if (msg && msg->maxsize - msg->cursize >= 3) {
				SZ_Write(msg, data, sizeof(data));
			}
		}
	}
}

/*
=============
SV_WriteEntitiesToClient

Encodes the current state of the world as
a svc_packetentities messages and possibly
a svc_nails message and
svc_playerinfo messages
=============
*/

void SV_WriteEntitiesToClient (client_t *client, sizebuf_t *msg, qbool recorder)
{
	qbool replacement = !recorder && SV_UsesRD(client);
	const qbool classic = SV_UsesClassicLimits(client);
	qbool disable_updates; // disables sending entities to the client
	int e, i, max_packet_entities;
	int full_limit, datagram_bytes, tail_bytes;
	sv_packet_entities_t *pack = NULL;
	client_frame_t *frame;
	entity_state_t *state;
	edict_t *ent;
	byte *pvs;
	int hideent;
	// The recorder is not a player slot and must not change visclients.
	unsigned int client_flag = recorder ? 0 : 1u << (client - svs.clients);
	edict_t	*clent = client->edict;

	float distances[MAX_PACKETENTITIES_POSSIBLE] = { 0 };
	float distance;
	int position;
	vec3_t org;

#ifdef SV_HAS_CSQC
	// lazily allocate the per-client CSQC delta bitset, but only for clients
	// that actually run CSQC: a PR2 server with plain players must not pay for
	// it. SV_EnableClientsCSQC arms it earlier on enablecsqc.
	if (SV_CSQCActive() && client->csqcactive && !client->pendingcsqcbits && sv.max_edicts > 0)
	{
		client->pendingcsqcbits = Q_calloc(sv.max_edicts, sizeof(uint64_t));
		client->max_net_ents = sv.max_edicts;
	}

	// (re)start this client's PVS-visible CSQC entity list; size it once to the
	// current map's edict count (freed on shutdown)
	csqcnuments = 0;
	if (sv.max_edicts > 0 && csqcmaxents < sv.max_edicts)
	{
		edict_t **grown = Q_tryrealloc (csqcent, (size_t)sv.max_edicts * sizeof(*csqcent));
		if (grown)
		{
			csqcent = grown;
			csqcmaxents = sv.max_edicts;
		}
	}
#endif

	if ( recorder )
	{
		if ( !sv.mvdrecording )
			return;
	}

	// this is the frame we are creating
	frame = &client->frames[client->netchan.incoming_sequence & UPDATE_MASK];

	// find the client's PVS
	if ( recorder )
	{// demo
		hideent = 0;
		pvs = NULL; // ignore PVS for demos
		max_packet_entities = MAX_MVD_PACKET_ENTITIES;
		disable_updates = false; // updates always allowed in demos
	}
	else
	{// normal client
		vec3_t org;
		int trackent = 0;

		if (fofs_hideentity)
			hideent = ((eval_t *)((byte *)(client->edict)->v + fofs_hideentity))->_int / pr_edict_size;
		else
			hideent = 0;

		if (fofs_trackent)
		{
			trackent = ((eval_t *)((byte *)(client->edict)->v + fofs_trackent))->_int;
			if (trackent < 1 || trackent > MAX_CLIENTS || svs.clients[trackent - 1].state != cs_spawned)
				trackent = 0;
		}

		// we should use org of tracked player in case or trackent.
		if (trackent)
		{
			VectorAdd (svs.clients[trackent - 1].edict->v->origin, svs.clients[trackent - 1].edict->v->view_ofs, org);		
		}
		else
		{
			VectorAdd (client->edict->v->origin, client->edict->v->view_ofs, org);
		}

		pvs = CM_FatPVS (org); // search some PVS
		max_packet_entities = (client->fteprotocolextensions & FTE_PEXT_256PACKETENTITIES) ? MAX_PEXT256_PACKET_ENTITIES : MAX_PACKET_ENTITIES;

		if (client->disable_updates_stop > realtime)
		{
			#define ISUNDERWATER(x) ((x) == CONTENTS_WATER || (x) == CONTENTS_SLIME || (x) == CONTENTS_LAVA)

			// server flash should not work underwater
			int content = CM_HullPointContents(&sv.worldmodel->hulls[0], 0, client->edict->v->origin);
			disable_updates = !ISUNDERWATER(content);

			#undef ISUNDERWATER
		}
		else
		{
			disable_updates = false;
		}
	}

	if (replacement) {
		if (!client->rd) {
			SV_RD_ResetClient(client, sv.max_edicts);
		}
		SV_RD_BeginSnapshot(client);
	}

	// send over the players in the PVS
	if ( recorder )
		SV_MVD_WritePlayersToClient (); // nice, no params at all!
	else
		SV_WritePlayersToClient (client, frame, pvs, disable_updates, msg);

	// put other visible entities into either a packet_entities or a nails message
	if (!replacement) {
		SV_AllocEntityHistory(client, max_packet_entities);
		pack = &frame->entities;
		pack->num_entities = 0;
	}

	numnails = 0;

	if (!disable_updates)
	{// Vladis, server flash

		for (e = (pr_nqprogs && !replacement) ? 1 : MAX_CLIENTS + 1, ent = EDICT_NUM(e); e < sv.num_edicts; e++, ent = NEXT_EDICT(ent))
		{
			if (!SV_EntityVisibleToClient(client, e, pvs)) {
				if (fofs_visibility) {
					((eval_t *)((byte *)(ent)->v + fofs_visibility))->_int &= ~client_flag;
				}
				continue;
			}

			if (fofs_visibility) {
				// Don't include other filters in logic for setting this field
				((eval_t *)((byte *)(ent)->v + fofs_visibility))->_int |= client_flag;
			}

			if (e == hideent) {
				continue;
			}

#ifdef SV_HAS_CSQC
			if (SV_AddCSQCUpdate(client, ent))
				continue;
#endif

			if (replacement) {
				rd_entity_state_t rd;
				SV_RD_BuildEntityState(&rd, ent, e, client);
				SV_RD_QueueEntity(client, &rd);
				continue;
			}

			if (SV_AddNailUpdate (ent))
				continue; // added to the special update list

			// Unrepresentable entities must not displace visible ones in a full packet.
			if (classic && (e >= MAX_EDICTS_SAFE || ent->v->modelindex >= 256))
				continue;

			if (clent) {
				VectorAdd(ent->v->absmin, ent->v->absmax, org);
				VectorMA(clent->v->origin, -0.5, org, org);
				distance = DotProduct(org, org);	//Length

				// add to the packetentities
				if (pack->num_entities == max_packet_entities) {
					// replace the furthest entity
					float furthestdist = -1;
					int best = -1;
					for (i = 0; i < max_packet_entities; i++) {
						if (furthestdist < distances[i]) {
							furthestdist = distances[i];
							best = i;
						}
					}

					if (furthestdist <= distance || best == -1) {
						continue;
					}

					// shuffle other entities down, add to end
					if (best < pack->num_entities - 1) {
						memmove(&pack->entities[best], &pack->entities[best + 1], sizeof(pack->entities[0]) * (pack->num_entities - 1 - best));
						memmove(&distances[best], &distances[best + 1], sizeof(distances[0]) * (pack->num_entities - 1 - best));
					}
					position = pack->num_entities - 1;
				}
				else {
					position = pack->num_entities++;
				}

				distances[position] = distance;
			}
			else {
				if (pack->num_entities == max_packet_entities) {
					continue;
				}

				position = pack->num_entities++;
			}

			state = &pack->entities[position];
			memset(state, 0, sizeof(*state));

			state->number = e;
			state->flags = 0;
			VectorCopy (ent->v->origin, state->origin);
			VectorCopy (ent->v->angles, state->angles);
			state->modelindex = ent->v->modelindex;
			state->frame = ent->v->frame;
			state->colormap = ent->v->colormap;
			state->skinnum = ent->v->skin;
			state->effects = TranslateEffects(ent);
#ifdef FTE_PEXT_TRANS
			state->trans = SV_EdictTrans(ent);
#endif
#ifdef FTE_PEXT_COLOURMOD
			SV_EdictColourMod(ent, state->colourmod);
#endif
		}
	} // server flash

	full_limit = msg->maxsize;
	datagram_bytes = !recorder && !client->datagram.overflowed ? client->datagram.cursize : 0;
	tail_bytes = datagram_bytes + (numnails ? 2 + numnails * (recorder ? 7 : 6) : 0);

	if (replacement) {
		if (datagram_bytes > 0 && full_limit - datagram_bytes - msg->cursize >= 9)
			msg->maxsize -= datagram_bytes;
		SV_RD_WriteFrame(client, msg, client->netchan.incoming_sequence, sv.time);
		msg->maxsize = max(msg->cursize, full_limit - datagram_bytes);
	}
	else {
		// Encode packet entities, using the client's acknowledged frame when available.
		SV_EmitPacketEntities(client, pack, msg, max_packet_entities, tail_bytes);

		/* Keep optional tails from using space reserved for queued multicast. */
		msg->maxsize = max(msg->cursize, full_limit - datagram_bytes);
	}

#ifdef SV_HAS_CSQC
	// CSQC entity lump (delta-compressed), after the QW or RD entity stream.
	// The sized (92) variant is only for live CSQC clients under sv_csqcdebug;
	// recorded demos keep the plain (76) form so they play back elsewhere.
	// Removes are suppressed during a server-flash (disable_updates) frame,
	// where the PVS loop above did not collect the full visible set.
	SV_EmitCSQCUpdate (client, msg, (recorder || !(int)sv_csqcdebug.value) ? svc_fte_csqcentities : svc_fte_csqcentities_sized, !disable_updates);
#endif

	if (!replacement) {
		SV_EmitNailUpdate(msg, recorder);
	}

	SV_WriteNQMuzzleFlashes(msg);
	msg->maxsize = full_limit;
}

/* Free only the recorder's arrays; live clients retain their own ACK state. */
void SV_MVD_ClearRD(void)
{
	Q_free(demo.rd_previous);
	Q_free(demo.rd_current);
}

/* Collect the recorder's complete world, without a player's PVS/owner filters. */
static void SV_MVD_CollectRD(void)
{
	int n;
#ifdef SV_HAS_CSQC
	csqcnuments = 0;
#endif
	memset(demo.rd_current, 0, sv.max_edicts * sizeof(*demo.rd_current));
	for (n = 1; n < sv.num_edicts; ++n) {
		edict_t *ent = EDICT_NUM(n);
		rd_entity_state_t *state = &demo.rd_current[n];
		if (n <= MAX_CLIENTS) {
			client_t *player = &svs.clients[n - 1];
			if (player->state != cs_spawned || player->spectator) {
				continue;
			}
#ifdef SV_HAS_CSQC
			if (SV_AddCSQCUpdate(&demo.recorder, ent)) {
				continue;
			}
#endif
			SV_RD_BuildEntityState(state, ent, n, NULL);
			SV_RD_BuildPlayerFields(state, ent, player, SV_PMTypeForClient(player));
			if (!sv.demo_rd_predinfo) {
				memset(state->movement, 0, sizeof(state->movement));
				memset(state->velocity, 0, sizeof(state->velocity));
				state->msec = 0;
			}
		}
		else {
			if (ent->e.free || !SV_EntityVisibleToClient(&demo.recorder, n, NULL)) {
				continue;
			}
#ifdef SV_HAS_CSQC
			if (SV_AddCSQCUpdate(&demo.recorder, ent)) {
				continue;
			}
#endif
			SV_RD_BuildEntityState(state, ent, n, NULL);
		}
	}
}

/* Each bounded message commits only after output accepts it. Initial snapshots
 * target a new destination and must not change the ongoing recorder's base. */
qbool SV_MVD_WriteRDEntities(qbool initial)
{
	byte data[MAX_MSGLEN];
	sizebuf_t msg;
	int n = 1;
	qbool first_snapshot = initial && !demo.rd_previous;
	qbool first = true;
	if (!demo.rd_previous) {
		demo.rd_previous = Q_calloc(sv.max_edicts, sizeof(*demo.rd_previous));
	}
	if (!demo.rd_current) {
		demo.rd_current = Q_calloc(sv.max_edicts, sizeof(*demo.rd_current));
	}
	SV_MVD_CollectRD();
	do {
		int start = n;
		SZ_Init(&msg, data, sizeof(data));
		MSG_WriteByte(&msg, svc_fte_updateentities);
		MSG_WriteFloat(&msg, sv.time);
		if (initial && first) {
			MSG_RD_WriteRemove(&msg, 0);
		}
		first = false;
		msg.maxsize -= 2;
		for (; n < sv.max_edicts; ++n) {
			rd_entity_state_t *state = &demo.rd_current[n];
			rd_entity_state_t *previous = &demo.rd_previous[n];
			rd_delta_t delta;
			if (!state->number) {
				if (initial || !previous->number) {
					continue;
				}
				if (!MSG_RD_WriteRemove(&msg, n)) {
					break;
				}
			}
			else {
				if (initial || !previous->number) {
					rd_entity_state_t baseline;
					SV_RD_FromLegacy(&baseline, &EDICT_NUM(n)->e.baseline);
					delta = MSG_RD_SelectDelta(&baseline, state, true);
					delta.fields |= UF_RESET;
				}
				else {
					delta = MSG_RD_SelectDelta(previous, state, true);
				}
				if (!delta.fields) {
					continue;
				}
				if (n <= MAX_CLIENTS && (delta.fields & (UF_ANGLESXZ | UF_ANGLESY))) {
					delta.fields |= UF_PREDINFO;
				}
				if (!MSG_RD_WriteEntity(&msg, state, delta, (demo.recorder.mvdprotocolextensions1 & MVD_PEXT1_FLOATCOORDS) != 0)) {
					break;
				}
			}
		}
		if (n == start) {
			return false; // A single invalid record cannot make progress.
		}
		msg.maxsize = sizeof(data);
		MSG_WriteShort(&msg, 0);
		if (!SV_MVD_WriteRDMessage(&msg, initial)) {
			return false;
		}
		if (!initial) {
			memcpy(demo.rd_previous + start, demo.rd_current + start,
				   (n - start) * sizeof(*demo.rd_previous));
		}
	} while (n < sv.max_edicts);
	/* The first snapshot is the stream base, including entities removed before
	 * its first delta. Later destination snapshots must not replace that base. */
	if (first_snapshot)
		memcpy(demo.rd_previous, demo.rd_current, sv.max_edicts * sizeof(*demo.rd_previous));
#ifdef SV_HAS_CSQC
	/* Initial destinations receive the shared CSQC resend on the next frame,
	 * just as legacy recording does, without consuming other destinations' state. */
	if (!initial && demo.recorder.csqcactive) {
		byte csqc_data[MAX_MVD_SIZE];
		SZ_Init(&msg, csqc_data, sizeof(csqc_data));
		SV_EmitCSQCUpdate(&demo.recorder, &msg, svc_fte_csqcentities, true);
		if (msg.cursize && !SV_MVD_WriteRDMessage(&msg, false)) {
			return false;
		}
	}
#endif
	if (!initial) {
		if (demo.recorder.datagram.overflowed) {
			Sys_Printf("WARNING: NQ muzzle flashes overflowed in RD recording\n");
		}
		else if (demo.recorder.datagram.cursize
			&& !SV_MVD_WriteRDMessage(&demo.recorder.datagram, false)) {
			return false;
		}
		SZ_Clear(&demo.recorder.datagram);
	}
	return true;
}

/*
============
SV_SetVisibleEntitiesForBot
============
*/
void SV_SetVisibleEntitiesForBot (client_t* client)
{
	int j = 0;
	int e = 0;
	unsigned int client_flag = 1 << (client - svs.clients);
	vec3_t org;
	byte* pvs = NULL;

	if (!fofs_visibility)
		return;

	VectorAdd (client->edict->v->origin, client->edict->v->view_ofs, org);
	pvs = CM_FatPVS (org); // search some PVS

	// players first
	for (j = 0; j < MAX_CLIENTS; j++)
	{
		if (SV_PlayerVisibleToClient(client, j, pvs, client->edict, svs.clients[j].edict)) {
			((eval_t *)((byte *)(svs.clients[j].edict)->v + fofs_visibility))->_int |= client_flag;
		}
		else {
			((eval_t *)((byte *)(svs.clients[j].edict)->v + fofs_visibility))->_int &= ~client_flag;
		}
	}

	// Other entities
	for (e = pr_nqprogs ? 1 : MAX_CLIENTS + 1; e < sv.num_edicts; e++)
	{
		edict_t* ent = EDICT_NUM (e);

		if (SV_EntityVisibleToClient(client, e, pvs)) {
			((eval_t *)((byte *)(ent)->v + fofs_visibility))->_int |= client_flag;
		}
		else {
			((eval_t *)((byte *)(ent)->v + fofs_visibility))->_int &= ~client_flag;
		}
	}
}

qbool SV_SkipCommsBotMessage(client_t* client)
{
	extern cvar_t sv_serveme_fix;

	return sv_serveme_fix.value && client->spectator && !strcmp(client->name, "[ServeMe]");
}

#endif // !CLIENTONLY
