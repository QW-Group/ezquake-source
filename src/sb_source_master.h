#ifndef SB_SOURCE_MASTER_H
#define SB_SOURCE_MASTER_H

#include "sb_list.h"

typedef struct {
	unsigned int timeout_ms, attempts;
} sb_master_settings_t;

qbool SB_MasterFetch(const char *location, sb_list_input_t *list, const sb_master_settings_t *settings,
                     qbool (*cancelled)(void *), void *context);

#endif
