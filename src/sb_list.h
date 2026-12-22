#ifndef SB_LIST_H
#define SB_LIST_H

#include "q_shared.h"
#include "net.h"

// A 253-byte host, final dot, colon, five port digits, CR and terminator.
#define SB_LIST_LINE_SIZE 262

typedef struct {
	netadr_t *addresses;
	size_t count;
} sb_addresses_t;

typedef struct {
	char host[SB_LIST_LINE_SIZE];
	unsigned short port;
	netadr_t address;
	qbool retryable;
} sb_server_name_t;

typedef struct {
	sb_addresses_t numeric;
	sb_server_name_t *names;
	size_t name_count;
	size_t numeric_capacity, name_capacity;
} sb_list_input_t;

typedef enum {
	SB_LINE_OK,
	SB_LINE_INVALID,
	SB_LINE_ERROR
} sb_line_result_t;

qbool SB_ListAddNumeric(sb_list_input_t *input, const netadr_t *address);
qbool SB_ParseServerName(const char *text, sb_server_name_t *name);
sb_line_result_t SB_ListParseLine(sb_list_input_t *input, const char *line);
qbool SB_ListAppendLine(sb_list_input_t *input, const char *line);
void SB_ListFinish(sb_list_input_t *input);
void SB_ListFree(sb_list_input_t *input);
qbool SB_ListCopy(sb_list_input_t *copy, const sb_list_input_t *input);
void SB_ListReuseNames(sb_list_input_t *input, const sb_list_input_t *previous);
qbool SB_ListCollect(sb_list_input_t *input, const sb_list_input_t *previous);
int SB_CompareAddresses(const void *left, const void *right);
qbool SB_AddressInList(const sb_addresses_t *list, const netadr_t *address);
void SB_SortUnique(sb_addresses_t *list);
qbool SB_ParseNumericAddressList(const char *text, sb_list_input_t *input);

#endif
