/*
Copyright (C) 2011 ezQuake team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

#ifndef MENU_BROWSER_COMMON_H
#define MENU_BROWSER_COMMON_H

#include "keys.h"
#include "Ctrl.h"
#include "menu.h"

#define SB_MENU_HEIGHT 480
#define SB_PAGE_STEP 10
#define SB_WHEEL_STEP 4
// Colored forms of the tab markers in CTab_Draw_PageLinks.
#define SB_HELP_KEY(label) "\x90" label "\x91"

enum { SBPG_SERVERS, SBPG_SOURCES, SBPG_PLAYERS, SBPG_OPTIONS, SBPG_CREATEGAME };

extern cvar_t sb_showhelp;

static inline int Browser_HelpHeight(int rows)
{
	return rows ? 8 * rows + 4 : 0;
}

static inline int Browser_DrawFooter(int x, int bottom, int w, const char *detail,
                                    const char *const *lines, int count, int rows)
{
	int detail_rows = detail && *detail;
	int help_rows = sb_showhelp.integer ? rows : 0;
	int height = Browser_HelpHeight(detail_rows + help_rows);
	int top = bottom - height, y = top + 2;
	int columns = w / 8 - 2;
	int i;

	if (height && columns > 0) {
		UI_DrawHintBox(x, top, w, height);
		if (detail_rows) {
			UI_Print(x + 8, y, va("%.*s", columns, detail), false);
			y += 8;
		}
		for (i = 0; i < min(count, help_rows); ++i)
			UI_Print(x + 8, y + 8 * i, va("%.*s", columns, lines[i]), false);
	}
	return top;
}

static inline int Browser_DrawHelpRows(int x, int bottom, int w, const char *const *lines, int count, int rows)
{
	return Browser_DrawFooter(x, bottom, w, NULL, lines, count, rows);
}

static inline int Browser_DrawHelp(int x, int bottom, int w, const char *const *lines, int count)
{
	return Browser_DrawHelpRows(x, bottom, w, lines, count, count);
}

static inline void Browser_TableHeader(int x, int y, int width)
{
	UI_DrawColoredAlphaBox(x, y, width, 8, RGBA_TO_COLOR(10, 10, 10, 200));
}

// A drawn row's distance from the first one. The menu height limits the rows on a page.
static inline int Browser_RowOffset(size_t row)
{
	return (int)min(row, SB_MENU_HEIGHT / 8) * 8;
}

static inline void Browser_TableRow(int x, int y, int width, size_t index, qbool selected, int arrow_column)
{
	if (selected) {
		UI_DrawGrayBox(x, y, width, 8);
		if (arrow_column < width / LETTERWIDTH)
			UI_DrawCharacter(x + arrow_column * LETTERWIDTH, y, FLASHINGARROW());
	} else {
		int shade = index % 2 ? 25 : 50;

		UI_DrawColoredAlphaBox(x, y, width, 8, RGBA_TO_COLOR(shade, shade, shade, 125));
	}
}

static inline void Browser_ToggleSort(cvar_t *setting, char key)
{
	const char *sort = setting->string;
	char next[32];

	if (sort[0] == '-' && sort[1] == key)
		strlcpy(next, sort + 1, sizeof(next));
	else
		snprintf(next, sizeof(next), "%c%.*s", sort[0] == key ? '-' : key, (int)sizeof(next) - 2, sort);
	Cvar_Set(setting, next);
}

static inline qbool Browser_MouseMoved(const mouse_state_t *ms)
{
	size_t i;

	if (ms->button_down || ms->button_up || (ms->x == ms->x_old && ms->y == ms->y_old))
		return false;
	for (i = 1; i < sizeof(ms->buttons) / sizeof(ms->buttons[0]); ++i) {
		if (ms->buttons[i])
			return false;
	}
	return true;
}

static inline qbool Browser_MoveCursor(int key, size_t count, size_t *cursor, qbool card_open)
{
	size_t last = count ? count - 1 : 0;
	int step;

	switch (key) {
		case K_HOME: *cursor = 0; return true;
		case K_END: *cursor = last; return true;
		case K_UPARROW: step = -1; break;
		case K_DOWNARROW: step = 1; break;
		case K_MWHEELUP: step = card_open ? -1 : -SB_WHEEL_STEP; break;
		case K_MWHEELDOWN: step = card_open ? 1 : SB_WHEEL_STEP; break;
		case K_PGUP: step = card_open ? -1 : -SB_PAGE_STEP; break;
		case K_PGDN: step = card_open ? 1 : SB_PAGE_STEP; break;
		default: return false;
	}
	*cursor = min(*cursor, last);
	if (step < 0)
		*cursor -= min(*cursor, (size_t)-step);
	else
		*cursor += min(last - *cursor, (size_t)step);
	return true;
}

#endif
