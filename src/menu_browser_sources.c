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
#include "Ctrl.h"
#include "utils.h"
#include "Ctrl_EditBox.h"
#include "menu_browser_common.h"
#include "menu_browser_sources.h"
#include <inttypes.h>

#define SB_SOURCE_MARK_COLUMNS 4
#define SB_SOURCE_TYPE_COLUMNS 7
#define SB_SOURCE_COUNT_COLUMNS 6
#define SB_SOURCE_STATUS_COLUMNS 7
#define SB_SOURCE_DATE_COLUMNS 6
#define SB_SOURCE_EDITOR_FIELDS_Y 40

static const sb_browser_view_t *(*take_view)(void);
static size_t source_cursor, first_source, source_count;
static sb_source_id_t drawn_source, source_selection;
static cvar_t sb_sortsources = { "sb_sortsources", "3" };

static struct {
	const sb_browser_source_t **items;
	size_t capacity;
	uint64_t revision;
	char sort[32];
} source_order;

static struct {
	sb_source_id_t ids[SB_MENU_HEIGHT / 8];
	size_t count;
	int width, top;
} source_rows;

static struct {
	sb_source_id_t id;
	int right, y;
} source_click;

static struct {
	enum { SOURCES_LIST, SOURCES_EDIT, SOURCES_DELETE } mode;
	sb_source_id_t id;
	CEditBox name, location;
	int type, field;
	qbool failed, drawn;
} source_editor;

static const char *source_types[] = { "File in sb/", "Absolute file", "HTTP URL", "Master address" };

static void Sources_DrawEditor(int x, int y, int w, int h)
{
	int columns = max(0, w / 8);
	int fields_y = y + SB_SOURCE_EDITOR_FIELDS_Y;
	const char *hint = source_editor.mode == SOURCES_DELETE ? SB_HELP_KEY("Enter") " Delete  " SB_HELP_KEY("Esc") " Cancel"
	                                                       : SB_HELP_KEY("Enter") " Save " SB_HELP_KEY("Tab") " Field " SB_HELP_KEY("Esc") " Cancel";
	int bottom = Browser_DrawHelp(x, y + h, w, &hint, 1);

	x += 8;
	y += 16;
	columns = max(1, columns - 2);
	source_editor.drawn = true;
	if (source_editor.mode == SOURCES_DELETE) {
		UI_Print(x, y, "Delete source?", true);
		UI_Print(x, y + 16, va("%.*s", columns, source_editor.name.text), false);
	} else {
		const char *location_label = source_editor.type < 2 ? "Path" : source_editor.type == 2 ? "URL" : "Address";

		UI_Print(x, y, source_editor.id ? "Edit source" : "New source", true);
		UI_Print(x, fields_y, va("Type  < %s >", source_types[source_editor.type]), source_editor.field == 0);
		UI_Print(x, fields_y + 16, "Name", source_editor.field == 1);
		UI_Print(x, fields_y + 32, location_label, source_editor.field == 2);
		source_editor.name.width = source_editor.location.width = max(1, columns - 9);
		CEditBox_Draw(&source_editor.name, x + 72, fields_y + 16, source_editor.field == 1);
		CEditBox_Draw(&source_editor.location, x + 72, fields_y + 32, source_editor.field == 2);
	}
	if (source_editor.failed)
		UI_Print(x, bottom - 8, "Could not save source catalog", true);
}

static void Sources_SetEditText(CEditBox *edit, const char *text)
{
	size_t length = strlcpy(edit->text, text, sizeof(edit->text));

	edit->pos = (unsigned int)min(length, sizeof(edit->text) - 1);
}

static void Sources_BeginEditor(sb_source_id_t id, qbool remove)
{
	sb_source_definition_t definition = { .kind = SB_SOURCE_FILE, .relative_file = true };
	const sb_browser_view_t *view = take_view();

	if ((view && view->catalog_error) || (id && !SB_BackendSourceDefinition(id, &definition)))
		return;
	source_editor.mode = remove ? SOURCES_DELETE : SOURCES_EDIT;
	source_editor.id = id;
	source_editor.type = definition.kind == SB_SOURCE_FILE ? !definition.relative_file : (int)definition.kind + 1;
	source_editor.field = id ? 1 : 0;
	source_editor.failed = source_editor.drawn = false;
	CEditBox_Init(&source_editor.name, 1, MAX_EDITTEXT);
	CEditBox_Init(&source_editor.location, 1, MAX_EDITTEXT);
	Sources_SetEditText(&source_editor.name, definition.name);
	Sources_SetEditText(&source_editor.location, definition.location);
	Menu_BrowserSources_CancelClick();
}

static void Sources_CommitEditor(void)
{
	sb_source_definition_t definition = {
		.kind = source_editor.type < 2 ? SB_SOURCE_FILE : (sb_source_kind_t)(source_editor.type - 1),
		.relative_file = source_editor.type == 0
	};
	qbool saved;

	if (source_editor.mode == SOURCES_DELETE) {
		saved = SB_BackendSaveSource(source_editor.id, NULL);
	} else {
		saved = strlcpy(definition.name, source_editor.name.text, sizeof(definition.name)) < sizeof(definition.name) &&
		        strlcpy(definition.location, source_editor.location.text, sizeof(definition.location)) < sizeof(definition.location) &&
		        SB_BackendSaveSource(source_editor.id, &definition);
	}
	if (saved)
		Menu_BrowserSources_ResetInput();
	else
		source_editor.failed = true;
}

static void Sources_EditorKey(int key, wchar unichar)
{
	if (key == K_ENTER) {
		Sources_CommitEditor();
	} else if (source_editor.mode == SOURCES_EDIT) {
		if (key == K_TAB || key == K_UPARROW || key == K_DOWNARROW) {
			int direction = key == K_UPARROW || (key == K_TAB && keydown[K_SHIFT]) ? -1 : 1;

			source_editor.field = (source_editor.field + direction + 3) % 3;
		} else if (source_editor.field) {
			CEditBox_Key(source_editor.field == 1 ? &source_editor.name : &source_editor.location, key, unichar ? unichar : key);
		} else if (key == K_LEFTARROW || key == K_RIGHTARROW) {
			int types = sizeof(source_types) / sizeof(*source_types);

			source_editor.type = (source_editor.type + (key == K_LEFTARROW ? -1 : 1) + types) % types;
		}
	}
}

static int Sources_Compare(const void *left, const void *right)
{
	static const int types[] = { 1, 2, 0, 3 }; // Master, file, URL, with Unbound pinned first.
	const sb_browser_source_t *a = *(const sb_browser_source_t *const *)left;
	const sb_browser_source_t *b = *(const sb_browser_source_t *const *)right;
	const char *key;
	int id_order = (a->id > b->id) - (a->id < b->id);
	qbool descending = false;

	if (a->id == SB_UNBOUND_SOURCE_ID || b->id == SB_UNBOUND_SOURCE_ID)
		return -id_order;
	for (key = source_order.sort; *key; ++key) {
		int result;

		if (*key == '-') {
			descending = true;
			continue;
		}
		if (*key == '1')
			result = types[a->kind] - types[b->kind];
		else if (*key == '2')
			result = funcmp(a->name, b->name);
		else if (*key == '3')
			result = id_order;
		else
			result = 0;
		if (result)
			return descending ? -result : result;
		descending = false;
	}
	return id_order;
}

static void Sources_UpdateOrder(const sb_browser_view_t *view)
{
	size_t i;

	if (source_order.revision == view->source_revision &&
	    !strncmp(source_order.sort, sb_sortsources.string, sizeof(source_order.sort) - 1))
		return;
	source_order.revision = view->source_revision;
	strlcpy(source_order.sort, sb_sortsources.string, sizeof(source_order.sort));
	if (view->source_count > source_order.capacity) {
		Q_free(source_order.items);
		source_order.items = Q_malloc(view->source_count * sizeof(*source_order.items));
		source_order.capacity = view->source_count;
	}
	for (i = 0; i < view->source_count; ++i)
		source_order.items[i] = &view->sources[i];
	if (view->source_count > 1)
		qsort(source_order.items, view->source_count, sizeof(*source_order.items), Sources_Compare);
}

static qbool Sources_LocalTime(time_t time_value, struct tm *result)
{
#ifdef _WIN32
	return localtime_s(result, &time_value) == 0;
#else
	return localtime_r(&time_value, result) != NULL;
#endif
}

static void Sources_DrawDate(int x, int y, const sb_browser_source_t *source, const struct tm *today)
{
	struct tm loaded;
	char date[SB_SOURCE_DATE_COLUMNS];

	if (source->last_loaded > 0 && Sources_LocalTime(source->last_loaded, &loaded)) {
		qbool same_day = today->tm_year == loaded.tm_year && today->tm_yday == loaded.tm_yday;

		if (strftime(date, sizeof(date), same_day ? "%H:%M" : "%m-%d", &loaded))
			UI_Print(x, y, date, false);
	} else {
		UI_Print(x, y, source->kind == SB_SOURCE_UNBOUND ? "-" : "Never", false);
	}
}

static void Sources_Draw(int x, int y, int w, int h, CTab_t *tab, CTabPage_t *page)
{
	static const char *status[] = { "Ready", "Loading", "Failed" };
	static const char *kind[] = { "File", "HTTP", "Master", "Local" };
	const sb_browser_view_t *view = take_view();
	int columns = max(0, w / 8);
	int name_columns = columns - SB_SOURCE_MARK_COLUMNS - SB_SOURCE_TYPE_COLUMNS - SB_SOURCE_COUNT_COLUMNS - SB_SOURCE_STATUS_COLUMNS - SB_SOURCE_DATE_COLUMNS;
	int type_x = x + SB_SOURCE_MARK_COLUMNS * 8;
	int name_x = type_x + SB_SOURCE_TYPE_COLUMNS * 8;
	int count_x = name_x + name_columns * 8;
	int status_x = count_x + SB_SOURCE_COUNT_COLUMNS * 8;
	int date_x = status_x + SB_SOURCE_STATUS_COLUMNS * 8;
	struct tm today = { 0 };
	int header_y = y, row_y = header_y + 8, footer_y;
	size_t i, visible, selected = 0;
	qbool table = name_columns >= 2;
	const char *summary = NULL;
	const char *shortcuts[] = {
		SB_HELP_KEY("N") " Add " SB_HELP_KEY("E") " Edit " SB_HELP_KEY("D") " Del " SB_HELP_KEY("U") " Update",
		SB_HELP_KEY("Space") " Refresh " SB_HELP_KEY("Enter") " Toggle",
		SB_HELP_KEY("Ctrl+Enter") " Select only",
	};

	drawn_source = 0;
	source_rows.count = 0;
	source_count = view ? view->source_count : 0;
	if (source_editor.mode != SOURCES_LIST) {
		Sources_DrawEditor(x, y, w, h);
		return;
	}
	if (view && view->catalog_error)
		summary = "Cannot read catalog";
	else if (view && view->status == SB_SOURCE_ERROR)
		summary = "Source operation failed";
	else if (view && view->status == SB_POLL_ERROR)
		summary = "Could not start server poll";
	if (view) {
		for (i = 0; i < source_count; ++i)
			selected += view->sources[i].selected;
		CTab_SetSeparatorRightLabel(tab, va("%" PRIu64 "/%" PRIu64 " selected", (uint64_t)selected, (uint64_t)source_count));
	}
	if (source_count) {
		Sources_UpdateOrder(view);
		source_cursor = min(source_cursor, source_count - 1);
		for (i = 0; source_selection && i < source_count; ++i) {
			if (source_order.items[i]->id == source_selection) {
				source_cursor = i;
				break;
			}
		}
		source_selection = source_order.items[source_cursor]->id;
		if (source_selection == SB_UNBOUND_SOURCE_ID)
			shortcuts[2] = SB_HELP_KEY("Ctrl+Enter") " Enable";
	}
	footer_y = Browser_DrawHelp(x, y + h, w, shortcuts, 3);
	if (summary || !source_count) {
		footer_y -= 8;
		Browser_TableHeader(x, footer_y, columns * 8);
		UI_Print(x, footer_y, va("%.*s", columns, summary ? summary : "No sources"), summary != NULL);
	}
	if (!source_count)
		return;
	visible = max(0, (footer_y - row_y) / 8);
	Browser_TableHeader(x, header_y, columns * 8);
	if (!table) {
		name_x = type_x;
		name_columns = max(0, columns - SB_SOURCE_MARK_COLUMNS);
	} else {
		UI_Print(type_x, header_y, "Type", true);
		UI_Print(count_x, header_y, "Servs", true);
		UI_Print(status_x, header_y, "Status", true);
		UI_Print(date_x, header_y, "Loaded", true);
		Sources_LocalTime(time(NULL), &today);
	}
	UI_Print(name_x, header_y, va("%.*s", name_columns, "Name"), true);
	source_cursor = min(source_cursor, view->source_count - 1);
	first_source = min(first_source, source_cursor);
	first_source = min(first_source, view->source_count - min(view->source_count, visible));
	if (visible && source_cursor - first_source >= visible)
		first_source = source_cursor - visible + 1;
	source_rows.top = row_y - y;
	source_rows.width = columns * 8;
	for (i = first_source; i < view->source_count && i - first_source < visible; ++i) {
		const sb_browser_source_t *source = source_order.items[i];
		qbool cursor = i == source_cursor;

		source_rows.ids[source_rows.count++] = source->id;
		if (cursor)
			drawn_source = source->id;
		Browser_TableRow(x, row_y, source_rows.width, i, cursor, SB_SOURCE_MARK_COLUMNS - 1);
		UI_Print(x, row_y, va("%.*s", columns, source->selected ? "[x]" : "[ ]"), source->selected);
		UI_Print(name_x, row_y, va("%.*s", max(0, name_columns - 1), source->name), cursor);
		if (table) {
			UI_Print(type_x, row_y, kind[source->kind], false);
			UI_Print(count_x, row_y, source->count > 99999 ? " 99k+" : va("%*" PRIu64, SB_SOURCE_COUNT_COLUMNS - 1, (uint64_t)source->count), false);
			UI_Print(status_x, row_y, status[source->status], source->status == SB_SOURCE_FAILED);
			Sources_DrawDate(date_x, row_y, source, &today);
		}
		row_y += 8;
	}
}

static qbool Sources_Select(sb_source_id_t id, qbool toggle, qbool advance)
{
	const sb_browser_view_t *view = take_view();
	size_t i;

	source_count = view ? view->source_count : 0;
	if (!source_count)
		return false;
	Sources_UpdateOrder(view);
	for (i = 0; i < source_count; ++i) {
		if (id == source_order.items[i]->id) {
			sb_source_id_t next = source_order.items[min(i + advance, source_count - 1)]->id;

			if (SB_BackendSelectSourceById(id, toggle))
				source_selection = next;
			return true;
		}
	}
	return false;
}

static int Sources_Key(int key, wchar unichar, CTab_t *tab, CTabPage_t *page)
{
	if (source_editor.mode != SOURCES_LIST) {
		Sources_EditorKey(key, unichar);
		return true;
	}
	if (key == K_BACKSPACE)
		return SB_BackendCancelPending();
	if (key == K_INS || key == 'n' || key == 'e' || key == K_DEL || key == 'd') {
		qbool adding = key == K_INS || key == 'n';

		if (adding || drawn_source)
			Sources_BeginEditor(adding ? 0 : drawn_source, key == K_DEL || key == 'd');
		return true;
	}
	if (key == '+' || key == '=' || key == '-' || key == '*') {
		SB_BackendMarkSources(key == '-' ? SB_MARK_NONE : key == '*' ? SB_MARK_INVERT : SB_MARK_ALL);
		return true;
	}
	if (key == K_SPACE || key == 'r') {
		SB_BackendRefreshSources(keydown[K_CTRL]);
		return true;
	}
	if (key == 'u') {
		SB_BackendRefreshSource(drawn_source);
		return true;
	}
	if (key >= '1' && key <= '3') {
		Browser_ToggleSort(&sb_sortsources, key);
		return true;
	}
	if (key == K_ENTER || key == ']') {
		qbool only = key == K_ENTER && keydown[K_CTRL];

		if (drawn_source)
			Sources_Select(drawn_source, !only, key == K_ENTER && !only);
		return true;
	}
	if (key == K_MWHEELUP || key == K_MWHEELDOWN)
		key = key == K_MWHEELUP ? K_UPARROW : K_DOWNARROW;
	if (!Browser_MoveCursor(key, source_count, &source_cursor, false))
		return false;
	source_selection = 0;
	return true;
}

static qbool Sources_MouseEvent(const mouse_state_t *ms)
{
	if (source_editor.mode != SOURCES_LIST) {
		if (ms->button_down == 1 && source_editor.drawn && source_editor.mode == SOURCES_EDIT &&
		    ms->y >= SB_SOURCE_EDITOR_FIELDS_Y && ms->y < SB_SOURCE_EDITOR_FIELDS_Y + 48)
			source_editor.field = (ms->y - SB_SOURCE_EDITOR_FIELDS_Y) / 16;
		return true;
	}
	if (ms->button_down == 1 || Browser_MouseMoved(ms)) {
		size_t row;

		if (ms->x < 0 || ms->x >= source_rows.width || ms->y < source_rows.top ||
		    ms->y >= source_rows.top + source_rows.count * 8)
			return false;
		row = (size_t)(ms->y - source_rows.top) / 8;
		if (ms->button_down == 1) {
			source_click.id = source_rows.ids[row];
			source_click.right = source_rows.width;
			source_click.y = source_rows.top + Browser_RowOffset(row);
		} else {
			source_cursor = first_source + row;
			source_selection = drawn_source = source_rows.ids[row];
		}
		return true;
	}
	if (ms->button_up != 1 || !source_click.id || ms->x < 0 ||
	    ms->x >= source_click.right || ms->y < source_click.y || ms->y >= source_click.y + 8)
		return false;

	Sources_Select(source_click.id, true, true);
	return true;
}

void Menu_BrowserSources_AddPage(CTab_t *tabs, int page_id,
                                const sb_browser_view_t *(*update_view)(void))
{
	static const CTabPage_Handlers_t handlers = {
		.draw = Sources_Draw,
		.key = Sources_Key,
		.mousemove = Sources_MouseEvent,
	};

	Cvar_SetCurrentGroup(CVAR_GROUP_SERVER_BROWSER);
	Cvar_Register(&sb_sortsources);
	Cvar_ResetCurrentGroup();
	take_view = update_view;
	CTab_AddPage(tabs, "Sources", page_id, &handlers);
}

void Menu_BrowserSources_Shutdown(void)
{
	Q_free(source_order.items);
	memset(&source_order, 0, sizeof(source_order));
}

void Menu_BrowserSources_CancelClick(void)
{
	source_click.id = 0;
}

void Menu_BrowserSources_ResetInput(void)
{
	Menu_BrowserSources_CloseEditor();
	drawn_source = 0;
	source_rows.count = 0;
	Menu_BrowserSources_CancelClick();
}

qbool Menu_BrowserSources_CloseEditor(void)
{
	if (source_editor.mode == SOURCES_LIST)
		return false;
	source_editor.mode = SOURCES_LIST;
	return true;
}
