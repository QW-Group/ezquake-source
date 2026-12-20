#include "quakedef.h"
#include "sb_list.h"
#include <ctype.h>

static void *SB_ListGrow(void *items, size_t *capacity, size_t item_size)
{
	size_t next = *capacity ? *capacity * 2 : 128;
	void *grown = next <= SIZE_MAX / item_size ? realloc(items, next * item_size) : NULL;

	if (grown)
		*capacity = next;
	return grown;
}

qbool SB_ListAddNumeric(sb_list_input_t *input, const netadr_t *address)
{
	if (input->numeric.count == input->numeric_capacity) {
		netadr_t *grown = SB_ListGrow(input->numeric.addresses, &input->numeric_capacity, sizeof(*grown));

		if (!grown)
			return false;
		input->numeric.addresses = grown;
	}
	input->numeric.addresses[input->numeric.count++] = *address;
	return true;
}

qbool SB_ParseServerName(const char *line, sb_server_name_t *name)
{
	size_t length = strlen(line), host_length, label = 0, i;
	const char *colon = strchr(line, ':');
	qbool numeric = true;

	while (length && isspace((unsigned char)line[length - 1]))
		--length;
	host_length = colon ? (size_t)(colon - line) : length;
	if (!host_length || host_length > 253u + (line[host_length - 1] == '.'))
		return false;
	if (colon) {
		const char *port = colon + 1;
		unsigned long number;

		if (port == line + length || port + strspn(port, "0123456789") != line + length)
			return false;
		number = strtoul(port, NULL, 10);
		if (number > 65535)
			return false;
		name->port = (unsigned short)number;
	}
	for (i = 0; i < host_length; ++i) {
		unsigned char c = line[i];

		if (c == '.') {
			if (!label || line[i - 1] == '-')
				return false;
			label = 0;
		} else {
			if (!(isalnum(c) && c < 128) && (c != '-' || !label))
				return false;
			if (++label > 63)
				return false;
			if (c < '0' || c > '9')
				numeric = false;
		}
	}
	if (numeric || line[host_length - 1] == '-')
		return false;
	memcpy(name->host, line, host_length);
	name->host[host_length] = 0;
	return true;
}

sb_line_result_t SB_ListParseLine(sb_list_input_t *input, const char *line)
{
	netadr_t address;
	sb_server_name_t name = { 0 };

	while (isspace((unsigned char)*line))
		++line;
	if (!*line)
		return SB_LINE_OK;
	// Only our own allocation failures are distinguishable from invalid input.
	// NET_ParseNumericAdr also returns false for system resolver errors.
	if (NET_ParseNumericAdr(line, &address)) {
		if (!address.port)
			address.port = htons(PORT_SERVER);
		return SB_ListAddNumeric(input, &address) ? SB_LINE_OK : SB_LINE_ERROR;
	}
	if (!SB_ParseServerName(line, &name))
		return SB_LINE_INVALID;
	if (input->name_count == input->name_capacity) {
		sb_server_name_t *grown = SB_ListGrow(input->names, &input->name_capacity, sizeof(*grown));

		if (!grown)
			return SB_LINE_ERROR;
		input->names = grown;
	}
	input->names[input->name_count++] = name;
	return SB_LINE_OK;
}

qbool SB_ListAppendLine(sb_list_input_t *input, const char *line)
{
	return SB_ListParseLine(input, line) == SB_LINE_OK;
}

int SB_CompareAddresses(const void *left, const void *right)
{
	const netadr_t *a = left;
	const netadr_t *b = right;
	int order;

	if (a->type != b->type)
		return a->type < b->type ? -1 : 1;
	if (a->type == NA_IPV6) {
		order = memcmp(a->ip6, b->ip6, sizeof(a->ip6));
		if (a->scope_id != b->scope_id)
			return a->scope_id < b->scope_id ? -1 : 1;
	} else {
		order = memcmp(a->ip, b->ip, sizeof(a->ip));
	}
	if (order)
		return order;
	return (int)ntohs(a->port) - (int)ntohs(b->port);
}

qbool SB_AddressInList(const sb_addresses_t *list, const netadr_t *address)
{
	return list->count && bsearch(address, list->addresses, list->count, sizeof(*list->addresses), SB_CompareAddresses);
}

void SB_SortUnique(sb_addresses_t *list)
{
	size_t read, write = 1;

	if (list->count < 2)
		return;
	qsort(list->addresses, list->count, sizeof(*list->addresses), SB_CompareAddresses);
	for (read = 1; read < list->count; ++read) {
		if (SB_CompareAddresses(&list->addresses[read], &list->addresses[write - 1]))
			list->addresses[write++] = list->addresses[read];
	}
	list->count = write;
}

qbool SB_ParseNumericAddressList(const char *text, sb_list_input_t *input)
{
	static const char whitespace[] = " \t\r\n\v\f";
	size_t length;

	for (text += strspn(text, whitespace); *text; text += length + strspn(text + length, whitespace)) {
		char token[SB_LIST_LINE_SIZE];
		netadr_t address;

		length = strcspn(text, whitespace);
		if (length >= sizeof(token))
			continue;
		memcpy(token, text, length);
		token[length] = 0;
		if (NET_ParseNumericAdr(token, &address) && address.port && !SB_ListAddNumeric(input, &address))
			return false;
	}
	SB_SortUnique(&input->numeric);
	return true;
}

static int SB_CompareNames(const void *left, const void *right)
{
	const sb_server_name_t *a = left, *b = right;
	int order = strcasecmp(a->host, b->host);

	if (order)
		return order;
	return (a->port ? a->port : PORT_SERVER) - (b->port ? b->port : PORT_SERVER);
}

void SB_ListFinish(sb_list_input_t *input)
{
	size_t read, write = 1;

	SB_SortUnique(&input->numeric);
	if (input->name_count < 2)
		return;
	qsort(input->names, input->name_count, sizeof(*input->names), SB_CompareNames);
	for (read = 1; read < input->name_count; ++read) {
		if (SB_CompareNames(&input->names[read], &input->names[write - 1]))
			input->names[write++] = input->names[read];
	}
	input->name_count = write;
}

void SB_ListFree(sb_list_input_t *input)
{
	free(input->numeric.addresses);
	free(input->names);
	memset(input, 0, sizeof(*input));
}

qbool SB_ListCopy(sb_list_input_t *copy, const sb_list_input_t *input)
{
	if (input->numeric.count) {
		size_t bytes = input->numeric.count * sizeof(*input->numeric.addresses);

		copy->numeric.addresses = malloc(bytes);
		if (!copy->numeric.addresses)
			return false;
		memcpy(copy->numeric.addresses, input->numeric.addresses, bytes);
		copy->numeric_capacity = copy->numeric.count = input->numeric.count;
	}
	if (input->name_count) {
		size_t bytes = input->name_count * sizeof(*input->names);

		copy->names = malloc(bytes);
		if (!copy->names) {
			SB_ListFree(copy);
			return false;
		}
		memcpy(copy->names, input->names, bytes);
		copy->name_capacity = copy->name_count = input->name_count;
	}
	return true;
}

void SB_ListReuseNames(sb_list_input_t *input, const sb_list_input_t *previous)
{
	size_t i;

	if (!previous->name_count)
		return;
	for (i = 0; i < input->name_count; ++i) {
		sb_server_name_t *name = &input->names[i];
		const sb_server_name_t *old = bsearch(name, previous->names, previous->name_count,
		                                     sizeof(*old), SB_CompareNames);

		if (old)
			name->address = old->address;
	}
}

qbool SB_ListCollect(sb_list_input_t *input, const sb_list_input_t *previous)
{
	size_t i;

	if (!input->name_count)
		return true;
	for (i = 0; i < input->name_count; ++i) {
		sb_server_name_t *name = &input->names[i];

		if (name->retryable && previous && previous->name_count) {
			const sb_server_name_t *old = bsearch(name, previous->names, previous->name_count,
			                                     sizeof(*old), SB_CompareNames);

			if (old)
				name->address = old->address;
		}
		if (name->address.type != NA_INVALID && !SB_ListAddNumeric(input, &name->address))
			return false;
	}
	SB_SortUnique(&input->numeric);
	return true;
}
