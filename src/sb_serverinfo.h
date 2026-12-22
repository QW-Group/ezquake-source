#ifndef SB_SERVERINFO_H
#define SB_SERVERINFO_H

#include "q_shared.h"

typedef struct sb_info_filter_s sb_info_filter_t;

// Require complete key/value pairs, including for a short status without LF.
qbool SB_ServerInfoComplete(const char *info);
// Keep the original spelling, order, and values of the keys visible to master.
char *SB_ServerInfoCopy(const char *info);
// The first value of a key, not terminated; NULL when info has no such key.
const char *SB_ServerInfoValue(const char *info, const char *key, size_t *length);

sb_info_filter_t *SB_InfoFilterCompile(const char *expression);
qbool SB_InfoFilterPasses(const sb_info_filter_t *filter, const char *info);
void SB_InfoFilterFree(sb_info_filter_t *filter);

#endif
