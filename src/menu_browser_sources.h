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

#ifndef MENU_BROWSER_SOURCES_H
#define MENU_BROWSER_SOURCES_H

#include "Ctrl_Tab.h"
#include "sb_backend.h"

void Menu_BrowserSources_AddPage(CTab_t *tabs, int page_id,
                                const sb_browser_view_t *(*update_view)(void));
void Menu_BrowserSources_Shutdown(void);
void Menu_BrowserSources_ResetInput(void);
void Menu_BrowserSources_CancelClick(void);
qbool Menu_BrowserSources_CloseEditor(void);

#endif
