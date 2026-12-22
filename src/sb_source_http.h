#ifndef SB_SOURCE_HTTP_H
#define SB_SOURCE_HTTP_H

#include "sb_list.h"

qbool SB_HTTPFetch(const char *url, sb_list_input_t *list, qbool (*cancelled)(void *), void *context);

#endif
