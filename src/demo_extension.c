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

	loaded = FS_ZipUnpackOneFileToMemory(demo_extension_zip, path, &unpacked_len);
	if (!loaded || unpacked_len > INT_MAX) {
		if (loaded) {
			Q_free(loaded);
		}
		return false;
	}

	*data = loaded;
	*len = (int)unpacked_len;
	return true;
#else
	return false;
#endif
}

static qbool DemoExtension_ExecConfig(vfsfile_t *file, const char *name,
	const char *config)
{
#ifdef WITH_ZIP
	int cfg_len;
	byte *cfg;
	char *text;
	qbool loaded = false;
	fs_zip_t *zip;

	if (!file) {
		return false;
	}

	zip = FS_ZipOpen(name, file);
	if (!zip) {
		return false;
	}

	demo_extension_zip = zip;
	if (DemoExtension_LoadFile(config, &cfg, &cfg_len)) {
		text = Q_malloc_named(cfg_len + 2, config);
		if (!text) {
			Q_free(cfg);
			demo_extension_zip = NULL;
			FS_ZipClose(zip);
			return false;
		}
		memcpy(text, cfg, cfg_len);
		text[cfg_len] = '\n';
		text[cfg_len + 1] = 0;
		Q_free(cfg);

		Cbuf_AddTextEx(&cbuf_demo_extension, text);
		Cbuf_ExecuteEx(&cbuf_demo_extension);
		Q_free(text);
		loaded = true;
		Com_Printf("demo_extension: loaded %s from %s\n",
			config, COM_SkipPath(name));
	}
	demo_extension_zip = NULL;

	FS_ZipClose(zip);
	return loaded;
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
	loaded = DemoExtension_ExecConfig(file, name, DEMO_EXTENSION_AUTOEXEC);
	return VFS_SEEK(file, pos, SEEK_SET) == 0 && loaded;
}
