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
//=============================
//David's hash tables
//string based.

#ifndef __HASH_H__
#define __HASH_H__

typedef struct bucket_s {
	void *data;
	char *keystring;
	struct bucket_s *next;
	int flags;
} bucket_t;

typedef struct hashtable_s {
	int numbuckets;
	bucket_t **bucket;
} hashtable_t;

hashtable_t *Hash_InitTable(int numbucks);
void Hash_ShutdownTable(hashtable_t *table);

void *Hash_Get(hashtable_t *table, const char *name);
void *Hash_GetInsensitive(hashtable_t *table, const char *name);
bucket_t *Hash_GetInsensitiveBucket(hashtable_t *table, const char *name);

// Pass NULL to allocate a bucket, or supply a fresh bucket that Q_free can
// release directly. It may be the first member of a larger allocation.
// Both functions copy name and transfer ownership of the bucket to the table.
// Flush and shutdown free the bucket and the copy of the key.
// The caller retains ownership of data.
bucket_t *Hash_Add(hashtable_t *table, const char *name, void *data, bucket_t *bucket);
bucket_t *Hash_AddInsensitive(hashtable_t *table, const char *name, void *data, bucket_t *bucket);

void Hash_Flush(hashtable_t *table);

#endif // __HASH_H__
