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

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#ifdef SERVERONLY
#include "qwsvdef.h"
#else
#include "quakedef.h"
#include "q_shared.h"
#include "hash.h"
#endif

hashtable_t *Hash_InitTable(int numbucks)
{
	hashtable_t *table;

	table = Q_malloc(sizeof(*table));

	table->bucket = (bucket_t**)Q_calloc(numbucks, sizeof(bucket_t *));
	table->numbuckets = numbucks;

	return table;
}

void Hash_ShutdownTable(hashtable_t *table)
{
	if (!table) {
		return;
	}

	Hash_Flush(table);
	Q_free(table->bucket);
	Q_free(table);
}

// djb2
static int Hash_Key(const char *name, int modulus)
{
	unsigned int key = 5381;

	for (; *name; ++name) {
		key = key * 33 + *name;
	}
	return (int)(key % modulus);
}

static int Hash_KeyInsensitive(const char *name, int modulus)
{
	unsigned int key = 5381;

	for (; *name; ++name) {
		key = key * 33 + tolower((unsigned char)*name);
	}
	return (int)(key % modulus);
}

void *Hash_Get(hashtable_t *table, const char *name)
{
	int index = Hash_Key(name, table->numbuckets);
	bucket_t *bucket;

	for (bucket = table->bucket[index]; bucket; bucket = bucket->next) {
		if (!strcmp(name, bucket->keystring)) {
			return bucket->data;
		}
	}
	return NULL;
}

bucket_t *Hash_GetInsensitiveBucket(hashtable_t *table, const char *name)
{
	int index = Hash_KeyInsensitive(name, table->numbuckets);
	bucket_t *bucket;

	for (bucket = table->bucket[index]; bucket; bucket = bucket->next) {
		if (!strcasecmp(name, bucket->keystring)) {
			return bucket;
		}
	}
	return NULL;
}

void *Hash_GetInsensitive(hashtable_t *table, const char *name)
{
	const bucket_t *buck = Hash_GetInsensitiveBucket(table, name);
	return buck ? buck->data : NULL;
}

void *Hash_Add(hashtable_t *table, const char *name, void *data)
{
	int bucknum = Hash_Key(name, table->numbuckets);

	bucket_t *buck = (bucket_t *) Q_malloc(sizeof(bucket_t));
	char *keystring = Q_strdup(name);

	buck->data = data;
	buck->keystring = keystring;
	buck->next = table->bucket[bucknum];
	buck->flags = 0;
	table->bucket[bucknum] = buck;

	return buck;
}

void *Hash_AddInsensitive(hashtable_t *table, const char *name, void *data)
{
	int bucknum = Hash_KeyInsensitive(name, table->numbuckets);

	bucket_t *buck = (bucket_t *) Q_malloc(sizeof(bucket_t));
	char *keystring = Q_strdup(name);

	buck->data = data;
	buck->keystring = keystring;
	buck->next = table->bucket[bucknum];
	buck->flags = 0;
	table->bucket[bucknum] = buck;

	return buck;
}

void Hash_Flush(hashtable_t *table)
{
	int i;

	for (i = 0; i < table->numbuckets; ++i) {
		bucket_t *bucket = table->bucket[i];

		table->bucket[i] = NULL;
		while (bucket) {
			bucket_t *next = bucket->next;

			Q_free(bucket->keystring);
			Q_free(bucket);
			bucket = next;
		}
	}
}
