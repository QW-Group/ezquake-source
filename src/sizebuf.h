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

#ifndef SIZEBUF_H
#define SIZEBUF_H

struct sizebuf_s;

typedef void (*sizebuf_overflow_handler_func_t)(struct sizebuf_s*, int);

typedef struct sizebuf_s {
	qbool	allowoverflow;	// if false, do a Sys_Error
	qbool	overflowed;		// set to true if the buffer size failed
	byte	*data;
	int		maxsize;
	int		cursize;
	sizebuf_overflow_handler_func_t overflow_handler;
} sizebuf_t;

#define MSG_HasOverflowHandler(m) ((m)->overflow_handler != NULL)

void SZ_Init(sizebuf_t *buf, byte *data, int length);
void SZ_InitEx(sizebuf_t *buf, byte *data, int length, qbool allowoverflow);
void SZ_InitEx2(sizebuf_t *buf, byte *data, int length, qbool allowoverflow, sizebuf_overflow_handler_func_t overflow_handler);
void SZ_Clear(sizebuf_t *buf);
void *SZ_GetSpace(sizebuf_t *buf, int length);
void SZ_Write(sizebuf_t *buf, const void *data, int length);
void SZ_Print(sizebuf_t *buf, const char *data);	// strcats onto the sizebuf

#endif
