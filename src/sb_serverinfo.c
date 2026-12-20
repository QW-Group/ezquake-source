#include "quakedef.h"
#include "sb_serverinfo.h"
#include <pcre2.h>

#define SB_INFO_MAX_PAIRS 100

typedef struct {
	char key[MAX_INFO_KEY];
	pcre2_code *regex;
	pcre2_match_data *match;
	qbool include;
} sb_info_rule_t;

struct sb_info_filter_s {
	int count;
	sb_info_rule_t rules[];
};

// Return the start of the next pair and expose the value of the current pair.
static const char *SB_ServerInfoNext(const char *pair, const char **value)
{
	if (*pair != '\\')
		return NULL;
	*value = strchr(pair + 1, '\\');
	if (!*value)
		return NULL;
	++*value;
	return *value + strcspn(*value, "\\");
}

qbool SB_ServerInfoComplete(const char *info)
{
	const char *next, *value;

	while ((next = SB_ServerInfoNext(info, &value))) {
		if (value == info + 2)
			return false;
		if (!*next)
			return true;
		info = next;
	}
	return false;
}

char *SB_ServerInfoCopy(const char *info)
{
	const char *pair = info, *end, *value;
	int remaining = SB_INFO_MAX_PAIRS;
	size_t length;
	char *copy;

	while (remaining-- && (end = SB_ServerInfoNext(pair, &value)))
		pair = end;
	length = pair - info;
	if (!length)
		return NULL;
	copy = malloc(length + 1);
	if (copy) {
		memcpy(copy, info, length);
		copy[length] = 0;
	}
	return copy;
}

static const char *SB_ServerInfoValue(const char *info, const char *key, size_t *length)
{
	const char *next, *value;
	size_t key_length = strlen(key);

	while (info && (next = SB_ServerInfoNext(info, &value))) {
		if ((size_t)(value - info - 2) == key_length && !memcmp(info + 1, key, key_length)) {
			*length = next - value;
			return value;
		}
		info = next;
	}
	return NULL;
}

sb_info_filter_t *SB_InfoFilterCompile(const char *expression)
{
	tokenizecontext_t context;
	sb_info_filter_t *filter;
	int count, i;

	if (!*expression)
		return NULL;
	Cmd_TokenizeStringEx(&context, expression);
	count = Cmd_ArgcEx(&context);
	if (!count)
		return NULL;
	filter = Q_malloc(sizeof(*filter) + count * sizeof(*filter->rules));
	filter->count = 0;
	for (i = 0; i < count; ++i) {
		char *definition = Cmd_ArgvEx(&context, i);
		char *pattern;
		sb_info_rule_t rule = { 0 };

		if (definition[0] != '+' && definition[0] != '-') {
			Com_Printf("Invalid info-filter: bad syntax (%s)\n", definition);
			continue;
		}
		rule.include = definition[0] == '+';
		pattern = strchr(definition + 1, '=');
		if (pattern)
			*pattern++ = 0;
		strlcpy(rule.key, definition + 1, sizeof(rule.key));
		if (!rule.key[0]) {
			Com_Printf("Invalid info-filter: empty key name\n");
			continue;
		}
		if (pattern && *pattern && *pattern != '*') {
			int error;
			PCRE2_SIZE offset;

			rule.regex = pcre2_compile((PCRE2_SPTR)pattern, PCRE2_ZERO_TERMINATED,
			                           PCRE2_CASELESS, &error, &offset, NULL);
			if (!rule.regex) {
				PCRE2_UCHAR message[256] = { 0 };

				pcre2_get_error_message(error, message, sizeof(message));
				Com_Printf("Invalid rule definition: %s\n", message);
				continue;
			}
			rule.match = pcre2_match_data_create_from_pattern(rule.regex, NULL);
			if (!rule.match) {
				pcre2_code_free(rule.regex);
				continue;
			}
		}
		filter->rules[filter->count++] = rule;
	}
	return filter;
}

qbool SB_InfoFilterPasses(const sb_info_filter_t *filter, const char *info)
{
	int i;

	if (!filter || !filter->count)
		return true;
	for (i = 0; i < filter->count; ++i) {
		const sb_info_rule_t *rule = &filter->rules[i];
		const char *value;
		size_t length;

		if (!strcmp(rule->key, "*"))
			return rule->include;
		value = SB_ServerInfoValue(info, rule->key, &length);
		if (value && (rule->regex
		              ? pcre2_match(rule->regex, (PCRE2_SPTR)value, length, 0, 0, rule->match, NULL) >= 0
		              : length != 0))
			return rule->include;
	}
	return !filter->rules[filter->count - 1].include;
}

void SB_InfoFilterFree(sb_info_filter_t *filter)
{
	int i;

	if (!filter)
		return;
	for (i = 0; i < filter->count; ++i) {
		pcre2_match_data_free(filter->rules[i].match);
		pcre2_code_free(filter->rules[i].regex);
	}
	Q_free(filter);
}
