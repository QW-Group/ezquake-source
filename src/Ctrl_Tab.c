/*
Copyright (C) 2011 azazello and ezQuake team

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

#include "quakedef.h"
#include "Ctrl.h"
#include "Ctrl_Tab.h"
#include "keys.h"
#include "qsound.h"

// initialize control
void CTab_Init(CTab_t *tab)
{
	memset(tab, 0, sizeof(CTab_t));
	tab->lastViewedPage = -1;
	tab->hoveredPage = -1;
}


// clear control
void CTab_Clear(CTab_t *tab)
{
	// no dynamic data, just clear it
	CTab_Init(tab);
}


// create new control
CTab_t * CTab_New(void)
{
	CTab_t *tab = (CTab_t *) Q_malloc(sizeof(CTab_t));
	CTab_Init(tab);
	return tab;
}


// free control
void CTab_Free(CTab_t *tab)
{
	CTab_Clear(tab);
	Q_free(tab);
}


// add tab
void CTab_AddPage(CTab_t *tab, const char *name, int id, const CTabPage_Handlers_t *handlers)
{
	int i;
	CTabPage_t *page;

	if (tab->nPages >= TAB_MAX_TABS)
	{
		Sys_Error("CTab_AddPage: Maximum page number reached "
				"while adding %s", name);
		return;
	}

	for (i=0; i < tab->nPages; i++)
	{
		if (tab->pages[i].id == id)
			Sys_Error("CTab_AddPage: such id already exist");
		if (!strcmp(tab->pages[i].name, name))
			Sys_Error("CTab_AddPage: such name already exist");
	}

	page = &tab->pages[tab->nPages++];

	// set name
	strlcpy (page->name, name, sizeof (page->name));

	// set id
	page->id = id;

	// set handlers
	memcpy(&page->handlers, handlers, sizeof(CTabPage_Handlers_t));
}

static qbool CTab_DrawCompactPageLinks(CTab_t *tab, int x, int y, int w)
{
	const int gap = LETTERWIDTH - 1;
	const int bracket_width = gap - 2, margin = gap - 1;
	int label_width = 0;
	int regular_width, compact_width, cx, left, i;

	for (i = 0; i < tab->nPages; ++i)
		label_width += (int)strlen(tab->pages[i].name) * LETTERWIDTH;
	regular_width = label_width + (tab->nPages + 1) * LETTERWIDTH;
	compact_width = label_width + (tab->nPages - 1) * gap + 2 * margin;
	if (regular_width <= w || compact_width > w)
		return false;

	// Keep labels fixed and give the active tab the gaps occupied by its brackets.
	left = (w - compact_width) / 2;
	cx = left + margin;
	for (i = 0; i < tab->nPages; ++i) {
		const char *name = tab->pages[i].name;
		int width = (int)strlen(name) * LETTERWIDTH;
		qbool active = tab->activePage == i;
		int trailing_gap = gap / 2;

		if (active) {
			Draw_SizedCharacter(x + cx - bracket_width, y, 0x90, bracket_width, LETTERHEIGHT, false);
			Draw_SizedCharacter(x + cx + width, y, 0x91, bracket_width, LETTERHEIGHT, false);
		}
		UI_Print(x + cx, y, name, active || tab->hoveredPage == i);
		if (i + 1 == tab->nPages)
			trailing_gap = margin;
		else if (active)
			trailing_gap = gap;
		else if (i + 1 == tab->activePage)
			trailing_gap = 0;
		tab->navi_boxes[i].x = left;
		left = cx + width + trailing_gap;
		tab->navi_boxes[i].x2 = left;
		tab->navi_boxes[i].y = 0;
		tab->navi_boxes[i].y2 = LETTERHEIGHT;
		cx += width + gap;
	}
	return true;
}

// Draw the navigation bar, remember the label positions and return its height.
static int CTab_Draw_PageLinks(CTab_t *tab, int x, int y, int w, int h)
{
	char buf[TAB_MAX_NAME_LENGTH+3];
	int i, cx, cy, ww, wh;          // current x/y, word width/height
	qbool ap, hp;                   // active page / hovered page

	if (tab->compactNavigation && CTab_DrawCompactPageLinks(tab, x, y, w))
		return LETTERHEIGHT;

	cx = 0; cy = 0;
	for (i = 0; i < tab->nPages; i++)
	{
		*buf = 0;
		ap = tab->activePage == i;
		hp = tab->hoveredPage == i;

		// add leading space/brace
		strlcat (buf, ap ? "\x10" : " ", sizeof (buf));

		// adds white or red variant of the page name to the buf string
		strlcat (buf, tab->pages[i].name, sizeof (buf));

		// add closing space/brace
		strlcat (buf, ap ? "\x11" : " ", sizeof (buf));

		ww = strlen(buf) * LETTERWIDTH;
		wh = LETTERHEIGHT;

		// this is not the first word we are printing and we don't fit on the line anymore
		if (cx && (cx + ww > w)) {
			// so wrap the line already
			cx = 0;
			cy += LETTERHEIGHT;
		}

		UI_Print(x + cx, y + cy, buf, ap || hp);

		// remember where the text was so we can point to it with the mouse later
		tab->navi_boxes[i].x = cx;
		tab->navi_boxes[i].y = cy;
		tab->navi_boxes[i].x2 = cx+ww-LETTERWIDTH;
		tab->navi_boxes[i].y2 = cy+wh;

		// we substract 1 letter here and above because we want only one (common) space
		// between the labels, not two (one for each)
		cx += ww - LETTERWIDTH;
	}

	return cy + LETTERHEIGHT;
}

void CTab_SetSeparatorLeftLabel(CTab_t *tab, const char *label)
{
	strlcpy(tab->separatorLeftLabel, label, sizeof(tab->separatorLeftLabel));
}

void CTab_SetSeparatorRightLabel(CTab_t *tab, const char *label)
{
	strlcpy(tab->separatorRightLabel, label, sizeof(tab->separatorRightLabel));
}

static void CTab_DrawSeparator(const CTab_t *tab, int x, int y, int w)
{
	char line[1024];
	int columns = min(w / LETTERWIDTH, (int)sizeof(line) - 1);
	int right_length = strlen(tab->separatorRightLabel);
	int right_column = columns - right_length - 2;
	qbool show_right = right_length && right_column >= 2;
	int left_limit = (show_right ? right_column : columns) - 5;
	int left_length = min((int)strlen(tab->separatorLeftLabel), left_limit);

	if (columns < 2)
		return;
	UI_MakeLine(line, columns);
	if (left_length > 0)
		memset(line + 1, ' ', left_length + 2);
	if (show_right)
		memset(line + right_column - 1, ' ', right_length + 2);
	x += (w - columns * LETTERWIDTH) / 2;
	UI_Print(x, y, line, false);
	if (left_length > 0)
		UI_Print(x + 2 * LETTERWIDTH, y, va("%.*s", left_length, tab->separatorLeftLabel), true);
	if (show_right)
		UI_Print(x + right_column * LETTERWIDTH, y, tab->separatorRightLabel, true);
}

// draw control
void CTab_Draw(CTab_t *tab, int x, int y, int w, int h)
{
	int nav_height, page_top;

	if (tab->activePage != tab->lastViewedPage && tab->activePage < tab->nPages)
	{
		CTabPage_OnShowType onshowFnc = tab->pages[tab->activePage].handlers.onshow;
		if (onshowFnc != NULL) onshowFnc();
		tab->lastViewedPage = tab->activePage;
	}

	tab->width = w;
	tab->height = h;

	nav_height = CTab_Draw_PageLinks(tab, x, y, w, h);
	page_top = nav_height + LETTERHEIGHT;
	tab->separatorLeftLabel[0] = 0;
	tab->separatorRightLabel[0] = 0;
	if (!tab->separatorLabelEnabled)
		CTab_DrawSeparator(tab, x, y + nav_height, w);
	if (tab->pages[tab->activePage].handlers.draw != NULL)
		tab->pages[tab->activePage].handlers.draw(x, y + page_top, w, h - page_top, tab, &tab->pages[tab->activePage]);
	if (tab->separatorLabelEnabled)
		CTab_DrawSeparator(tab, x, y + nav_height, w);
}


// process key
int CTab_Key(CTab_t *tab, int key, wchar unichar)
{
	int handled;

	if (tab->hoveredPage >= 0 && key == K_MOUSE1)
	{
		tab->activePage = tab->hoveredPage;
		return true;
	}

	// we first call tabs handlers, because they might override
	// default tab keys for modal dialogs
	// tabs are responsible for not using "our" keys for other
	// purposes
	handled = false;
	if (tab->pages[tab->activePage].handlers.key != NULL)
		handled = tab->pages[tab->activePage].handlers.key(key, unichar, tab, &tab->pages[tab->activePage]);

	// then try our handlers
	if (!handled)
	{
		switch (key)
		{
			case K_PGUP:
			case K_MOUSE4:
				S_LocalSound ("misc/menu1.wav");
				tab->activePage--;
				handled = true;
				break;

			case K_PGDN:
			case K_MOUSE5:
				S_LocalSound ("misc/menu1.wav");
				tab->activePage++;
				handled = true;
				break;

			case K_LEFTARROW:
				S_LocalSound ("misc/menu1.wav");
				tab->activePage--;
				handled = true;
				break;

			case K_RIGHTARROW:
				S_LocalSound ("misc/menu1.wav");
				tab->activePage++;
				handled = true;
				break;

			case K_TAB:
				S_LocalSound ("misc/menu1.wav");
				if (keydown[K_SHIFT]) tab->activePage--; else tab->activePage++;
				handled = true;
				break;
		}

		if (handled)
			tab->activePage = (tab->activePage + tab->nPages) % tab->nPages;
	}

	// return handled status
	return handled;
}

static qbool CTab_Navi_Mouse_Event (CTab_t *tab, const mouse_state_t *ms) 
{
	int i;
	if (!tab->width) return false;

	if (ms->button_up == 1) {
		CTab_Key(tab, K_MOUSE1, 0);
		return true;
	} else if (ms->button_up == 2) {
		CTab_Key(tab, K_MOUSE2, 0);
		return true;
	}

	for (i = 0; i < tab->nPages; i++)
	{
		if (!(tab->navi_boxes[i].x > ms->x || tab->navi_boxes[i].y > ms->y || tab->navi_boxes[i].x2 < ms->x || tab->navi_boxes[i].y2 < ms->y))
		{   // pointer is within the bounds
			tab->hoveredPage = i;
			return true;
		}
	}
	return false;
}

qbool CTab_MouseInPage(const CTab_t *tab, const mouse_state_t *ms)
{
	return tab->nPages && ms->x >= 0 && ms->x <= tab->width &&
	       ms->y >= tab->navi_boxes[tab->nPages - 1].y2 + LETTERHEIGHT && ms->y <= tab->height;
}

qbool CTab_Mouse_Event(CTab_t *tab, const mouse_state_t *ms)
{
	int nav_height;

	if (!tab->nPages || ms->x < 0 || ms->x > tab->width || ms->y < 0 || ms->y > tab->height)
		return false;
	nav_height = tab->navi_boxes[tab->nPages - 1].y2;

	if (ms->y <= nav_height)
	{   // pointer is in the navigation area
		return CTab_Navi_Mouse_Event(tab, ms);
	}
	else if (CTab_MouseInPage(tab, ms))
	{   // pointer is in the main area
		CTabPage_MouseMoveType mmf;
		mouse_state_t lms = *ms;

		lms.y -= nav_height + LETTERHEIGHT;
		lms.y_old -= nav_height + LETTERHEIGHT;
		tab->hoveredPage = -1;

		mmf = tab->pages[tab->activePage].handlers.mousemove;
		if (mmf)
			return mmf(&lms);
	}

	return false;
}

// get current page
CTabPage_t * CTab_GetCurrent(CTab_t *tab)
{
	return &tab->pages[tab->activePage];
}


// get current page id
int CTab_GetCurrentId(CTab_t *tab)
{
	return tab->pages[tab->activePage].id;
}


// get current page name
char * CTab_GetCurrentPage(CTab_t *tab)
{
	return tab->pages[tab->activePage].name;
}


// set current page by ID
void CTab_SetCurrentId(CTab_t *tab, int id)
{
	int i;
	for (i=0; i < tab->nPages; i++)
	{
		if (tab->pages[i].id == id)
		{
			tab->activePage = i;
			return;
		}
	}
	Sys_Error("CTab_SetCurrentId: id not found");
}


// set current page by string
void SetCurrentPage(CTab_t *tab, char *name)
{
	int i;
	for (i=0; i < tab->nPages; i++)
	{
		if (!strcmp(tab->pages[i].name, name))
		{
			tab->activePage = i;
			return;
		}
	}
	Sys_Error("CTab_SetCurrentName: name not found");
}

