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

#include "quakedef.h"
#include "Ctrl_Tab.h"
#include "menu.h"
#include "menu_browser_common.h"
#include "menu_browser_servers.h"
#include "menu_browser_sources.h"
#include "menu_create_game.h"
#include "menu_multiplayer.h"

#define BROWSERPADDING 4

static CTab_t sb_tab;
static int menu_x, menu_y;
static int drawn_page = -1;
static enum { SB_MOUSE_IDLE, SB_MOUSE_PAGE, SB_MOUSE_SUPPRESSED } left_gesture;

static const sb_browser_view_t *Browser_UpdateView(void)
{
	return SB_BackendUpdateMenu();
}

void Menu_MultiPlayer_CloseCard(void)
{
	SB_BackendCancelAdd();
	Menu_BrowserServers_CloseCard();
}

static void Browser_CancelClick(void)
{
	Menu_BrowserServers_CancelClick();
	Menu_BrowserSources_CancelClick();
}

static void Browser_CancelScrollbar(int page)
{
	if (page == SBPG_CREATEGAME)
		Menu_CreateGame_CancelMouse();
}

static void Browser_ResetInput(int page)
{
	if (left_gesture == SB_MOUSE_PAGE)
		left_gesture = SB_MOUSE_SUPPRESSED;
	drawn_page = -1;
	Menu_BrowserServers_ResetInput();
	Menu_BrowserSources_ResetInput();
	Browser_CancelScrollbar(page);
}

static void Browser_CheckTabChange(int previous)
{
	int current = CTab_GetCurrentId(&sb_tab);

	if (current != previous) {
		Browser_ResetInput(previous);
		Menu_MultiPlayer_CloseCard();
	}
}

void Menu_MultiPlayer_Draw (void)
{
	int x, y, w, h;

	M_Unscale_Menu();

	w = min(640, vid.width) - BROWSERPADDING*2;
	h = min(SB_MENU_HEIGHT, vid.height) - BROWSERPADDING*2;
	x = (vid.width - w) / 2;
	y = (vid.height - h) / 2;

	menu_x = x;
	menu_y = y;
	drawn_page = CTab_GetCurrentId(&sb_tab);
	CTab_Draw(&sb_tab, x, y, w, h);
}

void Menu_MultiPlayer_Key(int key, wchar unichar)
{
	int page = CTab_GetCurrentId(&sb_tab);

	if (key == K_ESCAPE || key == K_MOUSE2) {
		if (Menu_BrowserServers_CloseAddressEdit()) {
			Browser_ResetInput(page);
			return;
		}
		if (page == SBPG_SOURCES && Menu_BrowserSources_CloseEditor()) {
			Browser_ResetInput(page);
			return;
		}
		if (!Menu_BrowserServers_CloseCard()) {
			if (key == K_ESCAPE && (page == SBPG_SERVERS || page == SBPG_PLAYERS || page == SBPG_SOURCES) &&
			    SB_BackendCancelPending())
				return;
			Browser_ResetInput(page);
			M_Menu_Main_f();
		}
		return;
	}

	CTab_Key(&sb_tab, key, unichar);
	Browser_CheckTabChange(page);
}

qbool Menu_MultiPlayer_Mouse_Event(const mouse_state_t *ms)
{
	mouse_state_t nms = *ms;
	int page = CTab_GetCurrentId(&sb_tab);
	qbool in_page;
	qbool handled;

	// Consume the press so Key_Event cannot also send K_MOUSE2 before release.
	if (ms->button_down == 2)
		return true;
	if (ms->button_up == 2) {
		Browser_CancelClick();
		Menu_MultiPlayer_Key(K_MOUSE2, 0);
		return true;
	}

	nms.x -= menu_x;
	nms.y -= menu_y;
	nms.x_old -= menu_x;
	nms.y_old -= menu_y;

	in_page = CTab_MouseInPage(&sb_tab, &nms);
	if (!in_page && page == SBPG_SERVERS)
		Menu_BrowserServers_ClearHover();
	if (ms->button_down == 1) {
		Browser_CancelClick();
		left_gesture = in_page ? SB_MOUSE_PAGE : SB_MOUSE_IDLE;
		if (in_page && drawn_page != page)
			left_gesture = SB_MOUSE_SUPPRESSED;
	}
	if (left_gesture == SB_MOUSE_SUPPRESSED) {
		// Sources and Players need the held button to distinguish motion from hover.
		if (page != SBPG_SOURCES && page != SBPG_PLAYERS)
			nms.buttons[1] = false;
		if (ms->button_down == 1 || ms->button_up == 1) {
			if (ms->button_up == 1)
				left_gesture = SB_MOUSE_IDLE;
			return true;
		}
	}
	if (in_page && drawn_page != page)
		handled = ms->button_down == 1 || ms->button_up == 1;
	else
		handled = CTab_Mouse_Event(&sb_tab, &nms);
	if (ms->button_up == 1) {
		left_gesture = SB_MOUSE_IDLE;
		Browser_CancelClick();
		Browser_CancelScrollbar(page);
	}
	Browser_CheckTabChange(page);
	return handled;
}

void Menu_MultiPlayer_Init(void)
{
	Menu_BrowserServers_Init(SB_BackendInit(), Browser_UpdateView);

	CTab_Init(&sb_tab);
	sb_tab.compactNavigation = true;
	sb_tab.separatorLabelEnabled = true;
	CTab_AddPage(&sb_tab, "Servers", SBPG_SERVERS, Menu_BrowserServers_Handlers(SBPG_SERVERS));
	Menu_BrowserSources_AddPage(&sb_tab, SBPG_SOURCES, Browser_UpdateView);
	CTab_AddPage(&sb_tab, "Players", SBPG_PLAYERS, Menu_BrowserServers_Handlers(SBPG_PLAYERS));
	CTab_AddPage(&sb_tab, "Options", SBPG_OPTIONS, Menu_BrowserServers_Handlers(SBPG_OPTIONS));
	Menu_CreateGame_AddPage(&sb_tab, SBPG_CREATEGAME);
	CTab_SetCurrentId(&sb_tab, SBPG_SERVERS);
}

void Menu_MultiPlayer_Shutdown(void)
{
	Menu_BrowserServers_Shutdown();
	Menu_BrowserSources_Shutdown();
	SB_BackendShutdown();
	Menu_CreateGame_Shutdown();
}

void Menu_MultiPlayer_Open(void)
{
	Browser_ResetInput(CTab_GetCurrentId(&sb_tab));
	SB_BackendOpen();
}

void Menu_MultiPlayer_SwitchToServersTab(void)
{
	int page = CTab_GetCurrentId(&sb_tab);

	Menu_MultiPlayer_CloseCard();
	Menu_BrowserServers_CloseAddressEdit();
	M_EnterMenu(m_multiplayer);
	CTab_SetCurrentId(&sb_tab, SBPG_SERVERS);
	Browser_CheckTabChange(page);
}
