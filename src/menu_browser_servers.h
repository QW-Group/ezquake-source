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

#ifndef MENU_BROWSER_SERVERS_H
#define MENU_BROWSER_SERVERS_H

#include "Ctrl_Tab.h"
#include "sb_backend.h"

void Menu_BrowserServers_Init(qbool available, const sb_browser_view_t *(*update_view)(void));
const CTabPage_Handlers_t *Menu_BrowserServers_Handlers(int page);
qbool Menu_BrowserServers_CloseCard(void);
qbool Menu_BrowserServers_CloseAddressEdit(void);
void Menu_BrowserServers_CancelClick(void);
void Menu_BrowserServers_ClearHover(void);
void Menu_BrowserServers_ResetInput(void);
void Menu_BrowserServers_Shutdown(void);

#endif
