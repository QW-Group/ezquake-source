/*
 * Copyright (C) 2026 Oscar Linderholm <osm@recv.se>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 *
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.
 */

#include "quakedef.h"
#include "demo_extension.h"
#include "demo_extension_voice.h"
#include "fs.h"
#include <limits.h>

#define DEMO_EXTENSION_AUTOEXEC "autoexec.cfg"

#ifdef WITH_ZIP
static fs_zip_t *demo_extension_zip;
#endif

void DemoExtension_Init(void)
{
	DemoExtensionVoice_Init();
}

void DemoExtension_UpdateFrame(void)
{
	DemoExtensionVoice_UpdateFrame();
}

static void DemoExtension_Unload(void)
{
	DemoExtensionVoice_Unload();
}

void DemoExtension_StartDemo(void)
{
	DemoExtensionVoice_StartDemo();
}

void DemoExtension_StopDemo(void)
{
	DemoExtensionVoice_StopDemo();
}

qbool DemoExtension_LoadFile(const char *path, byte **data, int *len)
{
#ifdef WITH_ZIP
	size_t unpacked_len;
	void *loaded;

	if (!demo_extension_zip || !FS_IsSafeRelativePath(path)) {
		return false;
	}

	loaded = FS_ZipUnpackOneFileToMemory(demo_extension_zip, path, INT_MAX, &unpacked_len);
	if (!loaded) {
		return false;
	}

	*data = loaded;
	*len = (int)unpacked_len;
	return true;
#else
	return false;
#endif
}

static qbool DemoExtension_ExecConfig(vfsfile_t *file, const char *name)
{
#ifdef WITH_ZIP
	cbuf_t *buf = &cbuf_demo_extension;
	size_t available = buf->maxsize - (buf->text_end - buf->text_start);
	size_t cfg_len;
	char *cfg, *text;
	fs_zip_t *zip;

	if (!available) {
		return false;
	}

	zip = FS_ZipOpen(name, file);
	if (!zip) {
		return false;
	}

	// The command buffer needs a newline. Only the temporary string needs a NUL.
	cfg = FS_ZipUnpackOneFileToMemory(zip, DEMO_EXTENSION_AUTOEXEC, available - 1, &cfg_len);
	if (!cfg) {
		FS_ZipClose(zip);
		return false;
	}
	text = Q_tryrealloc(cfg, cfg_len + 2);
	if (!text) {
		Q_free(cfg);
		FS_ZipClose(zip);
		return false;
	}
	text[cfg_len] = '\n';
	text[cfg_len + 1] = '\0';
	Cbuf_AddTextEx(buf, text);
	Q_free(text);

	demo_extension_zip = zip;
	Cbuf_ExecuteEx(buf);
	demo_extension_zip = NULL;
	FS_ZipClose(zip);

	Com_Printf("demo_extension: loaded %s from %s\n", DEMO_EXTENSION_AUTOEXEC, COM_SkipPath(name));
	return true;
#else
	return false;
#endif
}

qbool DemoExtension_Load(vfsfile_t *file, const char *name)
{
	qbool loaded;
	int64_t pos;

	if (!file) {
		return false;
	}

	DemoExtension_Unload();
	pos = VFS_TELL(file);
	if (pos < 0) {
		return false;
	}
	loaded = DemoExtension_ExecConfig(file, name);
	return VFS_SEEK(file, pos, SEEK_SET) == 0 && loaded;
}
