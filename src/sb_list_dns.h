#ifndef SB_LIST_DNS_H
#define SB_LIST_DNS_H

#include "sb_list.h"

void SB_ListDNSInit(void);
void SB_ListDNSShutdown(void);
qbool SB_ResolveListNames(sb_list_input_t *input, qbool (*cancelled)(void *), void *context);
qbool SB_ResolveListEndpoint(const char *text, unsigned short default_port, unsigned int timeout_ms,
                            netadr_t *address, qbool (*cancelled)(void *), void *context);

#endif
