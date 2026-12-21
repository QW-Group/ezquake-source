/*
menuqc_json.c -- the JSON builtins of menu.dat

json_parse reads a document into a table of nodes. A node's handle is an int
word looked up in that table, so a handle the module made up, or one of a
freed document, reads as a null node until handles start over, which they do
when no document is open. None of this is offered to csprogs.dat.
*/

#include "quakedef.h"
#include <jansson.h>
#include "pr1vm.h"
#include "csqc_client.h"
#include "csqc_vm.h"
#include "menuqc.h"

// Our limit on the bytes all open documents hold together.
#define MENUQC_JSON_MEMORY (64 << 20)

// json_get_value_type's numbers.
#define MENUQC_JSON_STRING 0
#define MENUQC_JSON_NUMBER 1
#define MENUQC_JSON_OBJECT 2
#define MENUQC_JSON_ARRAY 3
#define MENUQC_JSON_TRUE 4
#define MENUQC_JSON_FALSE 5
#define MENUQC_JSON_NULL 6

typedef struct menuqc_jsonnode_s {
	int type;
	int name; // 0 for none, offset + 1 in the text, or -(index + 1) in an array
	union {
		double num;
		struct {
			int first, count;
		} children;
		int text;
	} u;
} menuqc_jsonnode_t;

typedef struct menuqc_jsondoc_s {
	int base; // the root's handle, the other nodes' follow it
	int count;
	menuqc_jsonnode_t *nodes;
	char *text;
	size_t size; // counted against MENUQC_JSON_MEMORY
} menuqc_jsondoc_t;

typedef struct menuqc_jsonbuild_s {
	menuqc_jsonnode_t *nodes;
	json_t **values;
	int count, max;
	char *text;
	size_t len, cap;
	size_t room;
} menuqc_jsonbuild_t;

static const menuqc_jsonnode_t menuqc_json_null = { MENUQC_JSON_NULL };
static menuqc_jsondoc_t *menuqc_json_docs; // by base
static int menuqc_json_numdocs;
static int menuqc_json_maxdocs; // slots allocated
static int menuqc_json_next = 1; // starts over when no document is open
static size_t menuqc_json_memory;

static size_t MenuQC_JsonBytes(int count, size_t len)
{
	return sizeof(menuqc_jsondoc_t) + (size_t)count * sizeof(menuqc_jsonnode_t) + len;
}

// The most values text can hold: the root and one for each [, { and , outside strings.
static size_t MenuQC_JsonMaxNodes(const char *s)
{
	size_t count = 1;
	qbool quoted = false;

	for (; *s; s++) {
		if (quoted) {
			if (*s == '\\' && s[1]) {
				s++;
			}
			else if (*s == '"') {
				quoted = false;
			}
		}
		else if (*s == '"') {
			quoted = true;
		}
		else if (*s == '[' || *s == '{' || *s == ',') {
			count++;
		}
	}
	return count;
}

// Offset + 1 of a copy of s in the text, or 0 when it does not fit.
static int MenuQC_JsonText(menuqc_jsonbuild_t *b, const char *s)
{
	size_t len = strlen(s) + 1, ofs = b->len;

	if (MenuQC_JsonBytes(b->count, b->len + len) > b->room) {
		return 0;
	}
	if (b->len + len > b->cap) {
		b->cap = b->cap * 2 > b->len + len ? b->cap * 2 : b->len + len;
		b->text = (char *)Q_realloc(b->text, b->cap);
	}
	memcpy(b->text + b->len, s, len);
	b->len += len;
	return (int)ofs + 1;
}

static qbool MenuQC_JsonAdd(menuqc_jsonbuild_t *b, json_t *value, int name)
{
	if (MenuQC_JsonBytes(b->count + 1, b->len) > b->room) {
		return false;
	}
	if (b->count == b->max) {
		b->max = b->max ? b->max * 2 : 64;
		b->nodes = (menuqc_jsonnode_t *)Q_realloc(b->nodes, (size_t)b->max * sizeof(*b->nodes));
		b->values = (json_t **)Q_realloc(b->values, (size_t)b->max * sizeof(*b->values));
	}
	memset(&b->nodes[b->count], 0, sizeof(b->nodes[b->count]));
	b->nodes[b->count].name = name;
	b->values[b->count++] = value;
	return true;
}

// Breadth first, so that the children of a node follow each other.
static qbool MenuQC_JsonBuild(menuqc_jsonbuild_t *b, json_t *root)
{
	menuqc_jsonnode_t *n;
	json_t *v;
	void *iter;
	const char *key;
	int i, first, name, text;
	size_t j;

	if (!MenuQC_JsonAdd(b, root, 0)) {
		return false;
	}
	for (i = 0; i < b->count; i++) {
		v = b->values[i];
		first = b->count;
		text = 0;
		if (json_is_object(v)) {
			for (iter = json_object_iter(v); iter; iter = json_object_iter_next(v, iter)) {
				key = json_object_iter_key(iter);
				name = 0;
				if (*key && !(name = MenuQC_JsonText(b, key))) {
					return false;
				}
				if (!MenuQC_JsonAdd(b, json_object_iter_value(iter), name)) {
					return false;
				}
			}
		}
		else if (json_is_array(v)) {
			for (j = 0; j < json_array_size(v); j++) {
				if (!MenuQC_JsonAdd(b, json_array_get(v, j), -(int)j - 1)) {
					return false;
				}
			}
		}
		else if (json_is_string(v) && !(text = MenuQC_JsonText(b, json_string_value(v)))) {
			return false;
		}
		n = &b->nodes[i];
		switch (json_typeof(v)) {
			case JSON_OBJECT:
			case JSON_ARRAY:
				n->type = json_is_object(v) ? MENUQC_JSON_OBJECT : MENUQC_JSON_ARRAY;
				n->u.children.first = first;
				n->u.children.count = b->count - first;
				break;
			case JSON_STRING:
				n->type = MENUQC_JSON_STRING;
				n->u.text = text - 1;
				break;
			case JSON_INTEGER:
			case JSON_REAL:
				n->type = MENUQC_JSON_NUMBER;
				n->u.num = json_number_value(v);
				break;
			case JSON_TRUE:
				n->type = MENUQC_JSON_TRUE;
				n->u.num = 1;
				break;
			case JSON_FALSE:
				n->type = MENUQC_JSON_FALSE;
				break;
			default:
				n->type = MENUQC_JSON_NULL;
				break;
		}
	}
	return true;
}

static const menuqc_jsonnode_t *MenuQC_JsonNode(int handle, const menuqc_jsondoc_t **doc)
{
	const menuqc_jsondoc_t *d;
	int lo = 0, hi = menuqc_json_numdocs - 1, mid;

	while (lo <= hi) {
		mid = (lo + hi) / 2;
		d = &menuqc_json_docs[mid];
		if (handle < d->base) {
			hi = mid - 1;
		}
		else if (handle - d->base >= d->count) {
			lo = mid + 1;
		}
		else {
			if (doc) {
				*doc = d;
			}
			return &d->nodes[handle - d->base];
		}
	}
	return &menuqc_json_null;
}

static const menuqc_jsonnode_t *MenuQC_JsonArg(pr1vm_t *vm, int ofs, const menuqc_jsondoc_t **doc)
{
	return MenuQC_JsonNode(*(int *)&vm->globals[ofs], doc);
}

static void MenuQC_JsonReturn(pr1vm_t *vm, int value)
{
	*(int *)&vm->globals[OFS_RETURN] = value;
}

static void MenuQC_JsonFreeDoc(int i)
{
	menuqc_jsondoc_t *d = &menuqc_json_docs[i];

	Q_free(d->nodes);
	Q_free(d->text);
	menuqc_json_memory -= d->size;
	menuqc_json_numdocs--;
	memmove(d, d + 1, (size_t)(menuqc_json_numdocs - i) * sizeof(*d));
}

void MenuQC_CloseJson(void)
{
	while (menuqc_json_numdocs) {
		MenuQC_JsonFreeDoc(menuqc_json_numdocs - 1);
	}
	Q_free(menuqc_json_docs);
	menuqc_json_maxdocs = 0;
	menuqc_json_next = 1;
}

static void MenuQC_JsonNoRoom(void)
{
	MenuQC_LimitMessage("MenuQC: open JSON documents are limited to %d MB together, one was not parsed\n", MENUQC_JSON_MEMORY >> 20);
}

/*
 int(string text) json_parse = #0
 The root's handle, or 0 when the text is no JSON document.
*/
static void MenuQC_Json_Parse(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	menuqc_jsonbuild_t b;
	menuqc_jsondoc_t *d;
	json_error_t error;
	json_t *root;
	const char *s;
	qbool built;

	if (!vm) {
		return;
	}
	MenuQC_JsonReturn(vm, 0);
	if (!(s = CSQCVM_Str(OFS_PARM0))) {
		s = "";
	}
	if (!strncmp(s, "\xef\xbb\xbf", 3)) {
		s += 3; // a byte order mark
	}
	memset(&b, 0, sizeof(b));
	b.room = MENUQC_JSON_MEMORY - menuqc_json_memory;
	// The library's tree costs many times ours, so it only gets text whose nodes fit.
	if (MenuQC_JsonMaxNodes(s) > b.room / sizeof(menuqc_jsonnode_t)) {
		MenuQC_JsonNoRoom();
		return;
	}
	if (!(root = json_loads(s, JSON_DECODE_ANY | JSON_DECODE_INT_AS_REAL | JSON_ALLOW_NUL, &error))) {
		Con_DPrintf("MenuQC: json_parse: %s at line %d\n", error.text, error.line);
		return;
	}
	if (!menuqc_json_numdocs) {
		menuqc_json_next = 1;
	}
	built = MenuQC_JsonBuild(&b, root);
	if (!built || b.count > INT_MAX - menuqc_json_next) {
		if (built) {
			MenuQC_LimitMessage("MenuQC: all %d JSON handles used, none is left until every document is freed\n", INT_MAX);
		}
		else {
			MenuQC_JsonNoRoom();
		}
		Q_free(b.nodes);
		Q_free(b.text);
	}
	else {
		if (menuqc_json_numdocs == menuqc_json_maxdocs) {
			menuqc_json_maxdocs = menuqc_json_maxdocs ? menuqc_json_maxdocs * 2 : 16;
			menuqc_json_docs = (menuqc_jsondoc_t *)Q_realloc(menuqc_json_docs, (size_t)menuqc_json_maxdocs * sizeof(*menuqc_json_docs));
		}
		d = &menuqc_json_docs[menuqc_json_numdocs++];
		d->base = menuqc_json_next;
		d->count = b.count;
		d->nodes = (menuqc_jsonnode_t *)Q_realloc(b.nodes, (size_t)b.count * sizeof(*b.nodes));
		d->text = b.text ? (char *)Q_realloc(b.text, b.len) : NULL;
		d->size = MenuQC_JsonBytes(b.count, b.len);
		menuqc_json_memory += d->size;
		menuqc_json_next += b.count;
		MenuQC_JsonReturn(vm, d->base);
	}
	Q_free(b.values);
	json_decref(root);
}

/*
 void(int node) json_free = #0
 Frees the document of a root; any other handle is left alone.
*/
static void MenuQC_Json_Free(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	int handle, i;

	if (!vm || !(handle = *(int *)&vm->globals[OFS_PARM0])) {
		return;
	}
	for (i = 0; i < menuqc_json_numdocs; i++) {
		if (menuqc_json_docs[i].base == handle) {
			MenuQC_JsonFreeDoc(i);
			return;
		}
	}
	Con_DPrintf("MenuQC: json_free: %d is no open document\n", handle);
}

// int(int node) json_get_value_type = #0
static void MenuQC_Json_Get_Value_Type(void)
{
	pr1vm_t *vm = CSQCVM_Active();

	if (vm) {
		MenuQC_JsonReturn(vm, MenuQC_JsonArg(vm, OFS_PARM0, NULL)->type);
	}
}

// The low 32 bits of the number a string starts with, the same on every platform.
static int MenuQC_JsonAtoi(const char *s)
{
	return (int)(unsigned int)(unsigned long long)strtoll(s, NULL, 10);
}

// int(int node) json_get_integer = #0
static void MenuQC_Json_Get_Integer(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;

	if (!vm) {
		return;
	}
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	switch (n->type) {
		case MENUQC_JSON_NUMBER:
		case MENUQC_JSON_TRUE:
		case MENUQC_JSON_FALSE:
			MenuQC_JsonReturn(vm, CSQCVM_DoubleToInt(n->u.num));
			break;
		case MENUQC_JSON_STRING:
			MenuQC_JsonReturn(vm, MenuQC_JsonAtoi(d->text + n->u.text));
			break;
		default:
			MenuQC_JsonReturn(vm, 0);
			break;
	}
}

// float(int node) json_get_float = #0
static void MenuQC_Json_Get_Float(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;

	if (!vm) {
		return;
	}
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	switch (n->type) {
		case MENUQC_JSON_NUMBER:
		case MENUQC_JSON_TRUE:
		case MENUQC_JSON_FALSE:
			vm->globals[OFS_RETURN] = (float)n->u.num;
			break;
		case MENUQC_JSON_STRING:
			vm->globals[OFS_RETURN] = (float)atof(d->text + n->u.text);
			break;
		default:
			vm->globals[OFS_RETURN] = 0;
			break;
	}
}

/*
 string(int node) json_get_string = #0
 Null for anything but a string; an empty string is not null.
*/
static void MenuQC_Json_Get_String(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;

	if (!vm) {
		return;
	}
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	if (n->type != MENUQC_JSON_STRING) {
		MenuQC_JsonReturn(vm, 0);
		return;
	}
	PR1VM_ClientSetNonNullString(vm, (int *)&vm->globals[OFS_RETURN], d->text + n->u.text);
}

// A node's name, "" for none. Array elements are named by their index.
static const char *MenuQC_JsonName(const menuqc_jsondoc_t *d, const menuqc_jsonnode_t *n, char *buf, size_t size)
{
	if (n->name > 0) {
		return d->text + n->name - 1;
	}
	if (n->name < 0) {
		snprintf(buf, size, "%d", -(n->name + 1));
		return buf;
	}
	return "";
}

/*
 int(int node, string name) json_find_object_child = #0
 The first child of an object or array with that name, or 0.
*/
static void MenuQC_Json_Find_Object_Child(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;
	const char *name;
	char buf[16];
	int i;

	if (!vm) {
		return;
	}
	MenuQC_JsonReturn(vm, 0);
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	if (n->type != MENUQC_JSON_OBJECT && n->type != MENUQC_JSON_ARRAY) {
		return;
	}
	if (!(name = CSQCVM_Str(OFS_PARM1))) {
		name = "";
	}
	for (i = n->u.children.first; i < n->u.children.first + n->u.children.count; i++) {
		if (!strcmp(name, MenuQC_JsonName(d, &d->nodes[i], buf, sizeof(buf)))) {
			MenuQC_JsonReturn(vm, d->base + i);
			return;
		}
	}
}

// int(int node) json_get_length = #0
static void MenuQC_Json_Get_Length(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsonnode_t *n;

	if (!vm) {
		return;
	}
	n = MenuQC_JsonArg(vm, OFS_PARM0, NULL);
	MenuQC_JsonReturn(vm, n->type == MENUQC_JSON_OBJECT || n->type == MENUQC_JSON_ARRAY ? n->u.children.count : 0);
}

// int(int node, int index) json_get_child_at_index = #0
static void MenuQC_Json_Get_Child_At_Index(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;
	unsigned int i;

	if (!vm) {
		return;
	}
	MenuQC_JsonReturn(vm, 0);
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	i = *(unsigned int *)&vm->globals[OFS_PARM1];
	if ((n->type == MENUQC_JSON_OBJECT || n->type == MENUQC_JSON_ARRAY) && i < (unsigned int)n->u.children.count) {
		MenuQC_JsonReturn(vm, d->base + n->u.children.first + (int)i);
	}
}

/*
 string(int node) json_get_name = #0
 Null for the root and for an object member with an empty name.
*/
static void MenuQC_Json_Get_Name(void)
{
	pr1vm_t *vm = CSQCVM_Active();
	const menuqc_jsondoc_t *d = NULL;
	const menuqc_jsonnode_t *n;
	char buf[16];

	if (!vm) {
		return;
	}
	n = MenuQC_JsonArg(vm, OFS_PARM0, &d);
	PR1VM_ClientSetString(vm, (int *)&vm->globals[OFS_RETURN], (char *)MenuQC_JsonName(d, n, buf, sizeof(buf)));
}

void MenuQC_RegisterJsonBuiltins(pr1vm_t *vm)
{
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_PARSE, (builtin_t)MenuQC_Json_Parse); // #0 int(string text) json_parse
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_FREE, (builtin_t)MenuQC_Json_Free); // #0 void(int node) json_free
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_VALUE_TYPE, (builtin_t)MenuQC_Json_Get_Value_Type); // #0 int(int node) json_get_value_type
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_INTEGER, (builtin_t)MenuQC_Json_Get_Integer); // #0 int(int node) json_get_integer
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_FLOAT, (builtin_t)MenuQC_Json_Get_Float); // #0 float(int node) json_get_float
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_STRING, (builtin_t)MenuQC_Json_Get_String); // #0 string(int node) json_get_string
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_FIND_OBJECT_CHILD, (builtin_t)MenuQC_Json_Find_Object_Child); // #0 int(int node, string name) json_find_object_child
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_LENGTH, (builtin_t)MenuQC_Json_Get_Length); // #0 int(int node) json_get_length
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_CHILD_AT_INDEX, (builtin_t)MenuQC_Json_Get_Child_At_Index); // #0 int(int node, int index) json_get_child_at_index
	PR1VM_RegisterBuiltin(vm, MENUQC_BUILTIN_JSON_GET_NAME, (builtin_t)MenuQC_Json_Get_Name); // #0 string(int node) json_get_name
}
