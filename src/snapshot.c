#include "internal.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    atomic_size_t ref_count;
    char *prefix;
    sio_kv_map_t entries;
} sio_shard_t;

struct sio_snapshot {
    atomic_size_t ref_count;
    uint64_t version;
    size_t total_keys;
    sio_shard_t **shards;
    size_t shard_count;
};

static sio_shard_t *shard_retain(sio_shard_t *sh) {
    if (sh) {
        atomic_fetch_add_explicit(&sh->ref_count, 1, memory_order_relaxed);
    }
    return sh;
}

static void shard_release(sio_shard_t *sh) {
    if (!sh) {
        return;
    }
    if (atomic_fetch_sub_explicit(&sh->ref_count, 1, memory_order_acq_rel) == 1) {
        free(sh->prefix);
        sio_kv_map_free(&sh->entries);
        free(sh);
    }
}

static char *shard_prefix_of(const char *key) {
    const char *dot = strchr(key, '.');
    if (!dot) {
        return sio_strdup(key);
    }
    return sio_strndup(key, (size_t)(dot - key));
}

static const sio_shard_t *find_shard(const sio_snapshot_t *snap, const char *prefix) {
    if (!snap || !prefix || snap->shard_count == 0) {
        return NULL;
    }
    size_t lo = 0;
    size_t hi = snap->shard_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int cmp = strcmp(snap->shards[mid]->prefix, prefix);
        if (cmp < 0) {
            lo = mid + 1;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            return snap->shards[mid];
        }
    }
    return NULL;
}

static const sio_shard_t *find_shard_for_key(const sio_snapshot_t *snap, const char *key) {
    if (!snap || !key) {
        return NULL;
    }
    /* Allocation-free lookup: compare the key's prefix with each shard's
       stored prefix using an explicit length. Read-only lookups must not fail
       (or become "missing") merely because malloc failed. */
    const char *dot = strchr(key, '.');
    const size_t prefix_len = dot ? (size_t)(dot - key) : strlen(key);
    size_t lo = 0;
    size_t hi = snap->shard_count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const char *stored = snap->shards[mid]->prefix;
        const size_t stored_len = strlen(stored);
        const size_t common = stored_len < prefix_len ? stored_len : prefix_len;
        int cmp = memcmp(stored, key, common);
        if (cmp == 0) {
            cmp = (stored_len < prefix_len) ? -1 : (stored_len > prefix_len ? 1 : 0);
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else if (cmp > 0) {
            hi = mid;
        } else {
            return snap->shards[mid];
        }
    }
    return NULL;
}

void sio_snapshot_delta_init(sio_snapshot_delta_t *delta) {
    sio_kv_map_init(&delta->upserts);
    delta->removals = NULL;
    delta->removal_count = 0;
}

void sio_snapshot_delta_free(sio_snapshot_delta_t *delta) {
    if (!delta) {
        return;
    }
    sio_kv_map_free(&delta->upserts);
    sio_free_string_array(delta->removals, delta->removal_count);
    delta->removals = NULL;
    delta->removal_count = 0;
}

const sio_snapshot_t *sio_snapshot_retain(const sio_snapshot_t *snap) {
    if (snap) {
        sio_snapshot_t *mutable_ref = (sio_snapshot_t *)(uintptr_t)snap;
        atomic_fetch_add_explicit(&mutable_ref->ref_count, 1, memory_order_relaxed);
    }
    return snap;
}

void sio_snapshot_release(const sio_snapshot_t *snap) {
    if (!snap) {
        return;
    }
    sio_snapshot_t *mutable_ref = (sio_snapshot_t *)(uintptr_t)snap;
    if (atomic_fetch_sub_explicit(&mutable_ref->ref_count, 1, memory_order_acq_rel) == 1) {
        for (size_t i = 0; i < mutable_ref->shard_count; ++i) {
            shard_release(mutable_ref->shards[i]);
        }
        free(mutable_ref->shards);
        free(mutable_ref);
    }
}

sio_status_t sio_snapshot_create(
    const sio_kv_map_t *initial_state,
    uint64_t version,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    if (!out_snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "out_snap is NULL");
        return SIO_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    sio_snapshot_t *snap = (sio_snapshot_t *)calloc(1, sizeof(sio_snapshot_t));
    if (!snap) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating snapshot");
        return SIO_ERR_OOM;
    }
    atomic_init(&snap->ref_count, 1);
    snap->version = version;

    if (!initial_state || initial_state->count == 0) {
        *out_snap = snap;
        return SIO_OK;
    }

    sio_str_set_t prefixes;
    sio_str_set_init(&prefixes);
    for (size_t i = 0; i < initial_state->count; ++i) {
        char *p = shard_prefix_of(initial_state->items[i].key);
        if (!p || sio_str_set_add(&prefixes, p) != SIO_OK) {
            free(p);
            sio_str_set_free(&prefixes);
            sio_snapshot_release(snap);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory building snapshot shards");
            return SIO_ERR_OOM;
        }
        free(p);
    }

    snap->shards = (sio_shard_t **)calloc(prefixes.count, sizeof(sio_shard_t *));
    if (!snap->shards) {
        sio_str_set_free(&prefixes);
        sio_snapshot_release(snap);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating shard array");
        return SIO_ERR_OOM;
    }

    for (size_t p_idx = 0; p_idx < prefixes.count; ++p_idx) {
        sio_shard_t *sh = (sio_shard_t *)calloc(1, sizeof(sio_shard_t));
        if (!sh) {
            sio_str_set_free(&prefixes);
            sio_snapshot_release(snap);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating shard");
            return SIO_ERR_OOM;
        }
        atomic_init(&sh->ref_count, 1);
        sh->prefix = sio_strdup(prefixes.items[p_idx]);
        sio_kv_map_init(&sh->entries);
        snap->shards[snap->shard_count++] = sh;
        if (!sh->prefix) {
            sio_str_set_free(&prefixes);
            sio_snapshot_release(snap);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory copying shard prefix");
            return SIO_ERR_OOM;
        }
    }
    sio_str_set_free(&prefixes);

    for (size_t i = 0; i < initial_state->count; ++i) {
        char *p = shard_prefix_of(initial_state->items[i].key);
        sio_shard_t *sh = (sio_shard_t *)(uintptr_t)find_shard(snap, p);
        free(p);
        if (!sh || sio_kv_map_set(&sh->entries, initial_state->items[i].key, &initial_state->items[i].value) != SIO_OK) {
            sio_snapshot_release(snap);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory inserting key into shard");
            return SIO_ERR_OOM;
        }
        snap->total_keys++;
    }

    *out_snap = snap;
    return SIO_OK;
}

sio_status_t sio_snapshot_derive(
    const sio_snapshot_t *base,
    const sio_snapshot_delta_t *delta,
    uint64_t next_version,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    if (!base || !out_snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments to sio_snapshot_derive");
        return SIO_ERR_INVALID_ARG;
    }
    *out_snap = NULL;

    const bool delta_empty = (!delta || (delta->upserts.count == 0 && delta->removal_count == 0));
    if (delta_empty && next_version == base->version) {
        *out_snap = sio_snapshot_retain(base);
        return SIO_OK;
    }

    sio_str_set_t touched;
    sio_str_set_init(&touched);
    if (delta) {
        for (size_t i = 0; i < delta->upserts.count; ++i) {
            char *p = shard_prefix_of(delta->upserts.items[i].key);
            if (!p || sio_str_set_add(&touched, p) != SIO_OK) {
                free(p);
                sio_str_set_free(&touched);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory collecting touched upsert shards");
                return SIO_ERR_OOM;
            }
            free(p);
        }
        for (size_t i = 0; i < delta->removal_count; ++i) {
            char *p = shard_prefix_of(delta->removals[i]);
            if (!p || sio_str_set_add(&touched, p) != SIO_OK) {
                free(p);
                sio_str_set_free(&touched);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory collecting touched removal shards");
                return SIO_ERR_OOM;
            }
            free(p);
        }
    }

    /* Union of base shard prefixes and touched prefixes, sorted. */
    sio_str_set_t all_prefixes;
    sio_str_set_init(&all_prefixes);
    for (size_t i = 0; i < base->shard_count; ++i) {
        if (sio_str_set_add(&all_prefixes, base->shards[i]->prefix) != SIO_OK) {
            sio_str_set_free(&touched);
            sio_str_set_free(&all_prefixes);
            return SIO_ERR_OOM;
        }
    }
    for (size_t i = 0; i < touched.count; ++i) {
        if (sio_str_set_add(&all_prefixes, touched.items[i]) != SIO_OK) {
            sio_str_set_free(&touched);
            sio_str_set_free(&all_prefixes);
            return SIO_ERR_OOM;
        }
    }

    sio_snapshot_t *next = (sio_snapshot_t *)calloc(1, sizeof(sio_snapshot_t));
    if (!next) {
        sio_str_set_free(&touched);
        sio_str_set_free(&all_prefixes);
        return SIO_ERR_OOM;
    }
    atomic_init(&next->ref_count, 1);
    next->version = next_version;

    if (all_prefixes.count > 0) {
        next->shards = (sio_shard_t **)calloc(all_prefixes.count, sizeof(sio_shard_t *));
        if (!next->shards) {
            sio_str_set_free(&touched);
            sio_str_set_free(&all_prefixes);
            sio_snapshot_release(next);
            return SIO_ERR_OOM;
        }
    }

    for (size_t i = 0; i < all_prefixes.count; ++i) {
        const char *prefix = all_prefixes.items[i];
        const sio_shard_t *existing = find_shard(base, prefix);
        if (!sio_str_set_contains(&touched, prefix)) {
            if (existing) {
                sio_shard_t *retained = shard_retain((sio_shard_t *)(uintptr_t)existing);
                next->shards[next->shard_count++] = retained;
                next->total_keys += retained->entries.count;
            }
            continue;
        }

        sio_shard_t *cloned = (sio_shard_t *)calloc(1, sizeof(sio_shard_t));
        if (!cloned) {
            sio_str_set_free(&touched);
            sio_str_set_free(&all_prefixes);
            sio_snapshot_release(next);
            return SIO_ERR_OOM;
        }
        atomic_init(&cloned->ref_count, 1);
        cloned->prefix = sio_strdup(prefix);
        if (!cloned->prefix) {
            shard_release(cloned);
            sio_str_set_free(&touched);
            sio_str_set_free(&all_prefixes);
            sio_snapshot_release(next);
            return SIO_ERR_OOM;
        }
        if (existing) {
            if (sio_kv_map_clone(&cloned->entries, &existing->entries) != SIO_OK) {
                shard_release(cloned);
                sio_str_set_free(&touched);
                sio_str_set_free(&all_prefixes);
                sio_snapshot_release(next);
                return SIO_ERR_OOM;
            }
        } else {
            sio_kv_map_init(&cloned->entries);
        }

        if (delta) {
            for (size_t r = 0; r < delta->removal_count; ++r) {
                char *rp = shard_prefix_of(delta->removals[r]);
                if (rp && strcmp(rp, prefix) == 0) {
                    sio_kv_map_erase(&cloned->entries, delta->removals[r]);
                }
                free(rp);
            }
            for (size_t u = 0; u < delta->upserts.count; ++u) {
                char *up = shard_prefix_of(delta->upserts.items[u].key);
                if (up && strcmp(up, prefix) == 0) {
                    if (sio_kv_map_set(
                            &cloned->entries,
                            delta->upserts.items[u].key,
                            &delta->upserts.items[u].value) != SIO_OK) {
                        free(up);
                        shard_release(cloned);
                        sio_str_set_free(&touched);
                        sio_str_set_free(&all_prefixes);
                        sio_snapshot_release(next);
                        return SIO_ERR_OOM;
                    }
                }
                free(up);
            }
        }

        if (cloned->entries.count == 0) {
            shard_release(cloned);
        } else {
            next->shards[next->shard_count++] = cloned;
            next->total_keys += cloned->entries.count;
        }
    }

    sio_str_set_free(&touched);
    sio_str_set_free(&all_prefixes);
    *out_snap = next;
    return SIO_OK;
}

uint64_t sio_snapshot_version(const sio_snapshot_t *snap) {
    return snap ? snap->version : 0;
}

size_t sio_snapshot_size(const sio_snapshot_t *snap) {
    return snap ? snap->total_keys : 0;
}

bool sio_snapshot_empty(const sio_snapshot_t *snap) {
    return !snap || snap->total_keys == 0;
}

const sio_value_t *sio_snapshot_find(const sio_snapshot_t *snap, const char *key) {
    const sio_shard_t *sh = find_shard_for_key(snap, key);
    if (!sh) {
        return NULL;
    }
    return sio_kv_map_find(&sh->entries, key);
}

bool sio_snapshot_contains(const sio_snapshot_t *snap, const char *key) {
    return sio_snapshot_find(snap, key) != NULL;
}

bool sio_snapshot_get_bool(const sio_snapshot_t *snap, const char *key, bool fallback) {
    return sio_value_as_bool(sio_snapshot_find(snap, key), fallback);
}

int64_t sio_snapshot_get_int(const sio_snapshot_t *snap, const char *key, int64_t fallback) {
    return sio_value_as_int(sio_snapshot_find(snap, key), fallback);
}

double sio_snapshot_get_double(const sio_snapshot_t *snap, const char *key, double fallback) {
    return sio_value_as_double(sio_snapshot_find(snap, key), fallback);
}

const char *sio_snapshot_get_string(const sio_snapshot_t *snap, const char *key, const char *fallback) {
    return sio_value_as_string(sio_snapshot_find(snap, key), fallback);
}

sio_status_t sio_snapshot_entries(const sio_snapshot_t *snap, sio_kv_map_t *out_map) {
    if (!out_map) {
        return SIO_ERR_INVALID_ARG;
    }
    sio_kv_map_init(out_map);
    if (!snap) {
        return SIO_OK;
    }
    for (size_t i = 0; i < snap->shard_count; ++i) {
        const sio_shard_t *sh = snap->shards[i];
        for (size_t j = 0; j < sh->entries.count; ++j) {
            const sio_status_t st =
                sio_kv_map_set(out_map, sh->entries.items[j].key, &sh->entries.items[j].value);
            if (st != SIO_OK) {
                sio_kv_map_free(out_map);
                return st;
            }
        }
    }
    return SIO_OK;
}

bool sio_snapshot_shares_shard(const sio_snapshot_t *a, const sio_snapshot_t *b, const char *shard_prefix) {
    const sio_shard_t *sa = find_shard(a, shard_prefix);
    const sio_shard_t *sb = find_shard(b, shard_prefix);
    return sa != NULL && sa == sb;
}

bool sio_snapshot_equals(const sio_snapshot_t *a, const sio_snapshot_t *b) {
    if (a == b) {
        return true;
    }
    if (!a || !b || a->version != b->version || a->total_keys != b->total_keys ||
        a->shard_count != b->shard_count) {
        return false;
    }
    /* Both snapshots keep shards ordered by prefix and entries keyed in
       lexicographic order. Comparing them directly is allocation-free and
       cannot turn OOM into a false inequality. */
    for (size_t i = 0; i < a->shard_count; ++i) {
        const sio_shard_t *sa = a->shards[i];
        const sio_shard_t *sb = b->shards[i];
        if (strcmp(sa->prefix, sb->prefix) != 0 || sa->entries.count != sb->entries.count) {
            return false;
        }
        for (size_t j = 0; j < sa->entries.count; ++j) {
            if (strcmp(sa->entries.items[j].key, sb->entries.items[j].key) != 0 ||
                !sio_value_equals(&sa->entries.items[j].value, &sb->entries.items[j].value)) {
                return false;
            }
        }
    }
    return true;
}

/* 128-bit FNV-1a deterministic digest */
static void fnv_feed_bytes(uint64_t *h1, uint64_t *h2, const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        *h1 ^= bytes[i];
        *h1 *= 1099511628211ULL;
        *h2 ^= (uint64_t)(bytes[i] ^ 0xA5U);
        *h2 *= 1099511628211ULL;
    }
}

static void fnv_feed_u64(uint64_t *h1, uint64_t *h2, uint64_t v) {
    fnv_feed_bytes(h1, h2, &v, sizeof(v));
}

static void fnv_feed_str(uint64_t *h1, uint64_t *h2, const char *s) {
    const size_t len = s ? strlen(s) : 0;
    fnv_feed_u64(h1, h2, (uint64_t)len);
    if (len > 0) {
        fnv_feed_bytes(h1, h2, s, len);
    }
}

static void fnv_feed_value(uint64_t *h1, uint64_t *h2, const sio_value_t *v) {
    fnv_feed_u64(h1, h2, (uint64_t)v->kind);
    switch (v->kind) {
        case SIO_VAL_NULL:
            break;
        case SIO_VAL_BOOL:
            fnv_feed_u64(h1, h2, v->as.bool_val ? 1ULL : 0ULL);
            break;
        case SIO_VAL_INT: {
            uint64_t raw = 0;
            memcpy(&raw, &v->as.int_val, sizeof(raw));
            fnv_feed_u64(h1, h2, raw);
            break;
        }
        case SIO_VAL_DOUBLE: {
            const double norm = (v->as.double_val == 0.0) ? 0.0 : v->as.double_val;
            uint64_t raw = 0;
            memcpy(&raw, &norm, sizeof(raw));
            fnv_feed_u64(h1, h2, raw);
            break;
        }
        case SIO_VAL_STRING:
            fnv_feed_str(h1, h2, v->as.str_val);
            break;
    }
}

/* Allocation-free global-order fallback used only when the shard-cursor table
   cannot be allocated. Each step binary-searches the first key greater than
   the previous hash-order key in every shard and takes the smallest one. This
   yields exactly the same global strcmp order as the cursor merge (and the
   legacy sorted-map digest), at the cost of extra comparisons under OOM. */
static void hash_entries_global_order_noalloc(
    const sio_snapshot_t *snap, uint64_t *h1, uint64_t *h2, size_t remaining) {
    const char *previous_key = NULL;
    while (remaining > 0) {
        size_t best_shard = snap->shard_count;
        const sio_kv_entry_t *best = NULL;
        for (size_t i = 0; i < snap->shard_count; ++i) {
            const sio_shard_t *sh = snap->shards[i];
            size_t lo = 0;
            size_t hi = sh->entries.count;
            while (lo < hi) {
                const size_t mid = lo + (hi - lo) / 2;
                const bool after = previous_key == NULL ||
                                   strcmp(sh->entries.items[mid].key, previous_key) > 0;
                if (after) {
                    hi = mid;
                } else {
                    lo = mid + 1;
                }
            }
            if (lo < sh->entries.count) {
                const sio_kv_entry_t *candidate = &sh->entries.items[lo];
                if (best == NULL || strcmp(candidate->key, best->key) < 0) {
                    best = candidate;
                    best_shard = i;
                }
            }
        }
        if (best == NULL) {
            break;
        }
        (void)best_shard;
        fnv_feed_str(h1, h2, best->key);
        fnv_feed_value(h1, h2, &best->value);
        previous_key = best->key;
        remaining--;
    }
}

static void hash_entries_global_order(const sio_snapshot_t *snap, uint64_t *h1, uint64_t *h2) {
    if (!snap || snap->total_keys == 0) {
        return;
    }
    /* K-way merge of the sorted shard maps preserves the original digest
       contract (keys hashed in global strcmp order, independent of which shard
       owns a key). Small snapshots use stack cursors and allocate nothing. */
    size_t stack_cursors[64];
    size_t *cursors = stack_cursors;
    bool heap_cursors = false;
    if (snap->shard_count > (sizeof(stack_cursors) / sizeof(stack_cursors[0]))) {
        cursors = (size_t *)calloc(snap->shard_count, sizeof(size_t));
        if (!cursors) {
            hash_entries_global_order_noalloc(snap, h1, h2, snap->total_keys);
            return;
        }
        heap_cursors = true;
    } else {
        memset(cursors, 0, snap->shard_count * sizeof(size_t));
    }

    size_t remaining = snap->total_keys;
    while (remaining > 0) {
        size_t best_shard = snap->shard_count;
        const char *best_key = NULL;
        for (size_t i = 0; i < snap->shard_count; ++i) {
            const sio_shard_t *sh = snap->shards[i];
            if (cursors[i] >= sh->entries.count) {
                continue;
            }
            const char *key = sh->entries.items[cursors[i]].key;
            if (best_shard == snap->shard_count || strcmp(key, best_key) < 0) {
                best_shard = i;
                best_key = key;
            }
        }
        if (best_shard == snap->shard_count) {
            break;
        }
        const sio_shard_t *sh = snap->shards[best_shard];
        const sio_kv_entry_t *entry = &sh->entries.items[cursors[best_shard]];
        fnv_feed_str(h1, h2, entry->key);
        fnv_feed_value(h1, h2, &entry->value);
        cursors[best_shard]++;
        remaining--;
    }
    if (heap_cursors) {
        free(cursors);
    }
}

static void compute_digest(const sio_snapshot_t *snap, bool include_version, char out_hex[33]) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    if (include_version) {
        fnv_feed_u64(&h1, &h2, snap ? snap->version : 0);
    }
    fnv_feed_u64(&h1, &h2, (uint64_t)(snap ? snap->total_keys : 0));
    hash_entries_global_order(snap, &h1, &h2);
    snprintf(out_hex, 33, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
}

void sio_snapshot_state_digest(const sio_snapshot_t *snap, char out_hex[33]) {
    compute_digest(snap, false, out_hex);
}

void sio_snapshot_canonical_digest(const sio_snapshot_t *snap, char out_hex[33]) {
    compute_digest(snap, true, out_hex);
}

cJSON *sio_snapshot_to_cjson(const sio_snapshot_t *snap) {
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    sio_kv_map_t map;
    if (sio_snapshot_entries(snap, &map) != SIO_OK) {
        cJSON_Delete(root);
        return NULL;
    }
    cJSON *state_obj = sio_kv_map_to_cjson(&map);
    sio_kv_map_free(&map);
    if (!state_obj) {
        cJSON_Delete(root);
        return NULL;
    }

    char version_buf[32];
    snprintf(version_buf, sizeof(version_buf), "%llu",
             (unsigned long long)(snap ? snap->version : 0));
    const bool header_ok =
        cJSON_AddStringToObject(root, "schema", "sio.snapshot.v2") != NULL &&
        cJSON_AddStringToObject(root, "version", version_buf) != NULL;
    if (!header_ok) {
        cJSON_Delete(state_obj);
        cJSON_Delete(root);
        return NULL;
    }
    if (!sio_cjson_add_take(root, "state", state_obj)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

sio_status_t sio_snapshot_from_cjson(const cJSON *j, const sio_snapshot_t **out_snap, sio_error_t *err) {
    if (!j || !cJSON_IsObject(j) || !out_snap) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot JSON must be an object");
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(j, "schema");
    if (schema) {
        if (!cJSON_IsString(schema) ||
            (strcmp(schema->valuestring, "sio.snapshot.v1") != 0 &&
             strcmp(schema->valuestring, "sio.snapshot.v2") != 0)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unsupported snapshot schema");
            return SIO_ERR_JSON_PARSE;
        }
    }
    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(j, "version");
    uint64_t version = 0;
    if (!ver || !sio_u64_from_cjson(ver, &version)) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot JSON requires non-negative integer 'version'");
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(j, "state");
    if (!state || !cJSON_IsObject(state)) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot JSON requires object 'state'");
        return SIO_ERR_JSON_PARSE;
    }

    sio_kv_map_t map;
    const sio_status_t st = sio_kv_map_from_cjson(state, &map, err);
    if (st != SIO_OK) {
        return st;
    }
    const sio_status_t cst = sio_snapshot_create(&map, version, out_snap, err);
    sio_kv_map_free(&map);
    return cst;
}

char *sio_snapshot_to_json_string(const sio_snapshot_t *snap, bool pretty, sio_error_t *err) {
    cJSON *root = sio_snapshot_to_cjson(snap);
    if (!root) {
        sio_error_set(err, SIO_ERR_OOM, "Failed building snapshot JSON");
        return NULL;
    }
    char *raw = pretty ? cJSON_Print(root) : cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) {
        sio_error_set(err, SIO_ERR_OOM, "Failed serializing snapshot JSON");
        return NULL;
    }
    char *copy = sio_strdup(raw);
    cJSON_free(raw);
    if (!copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory duplicating JSON string");
    }
    return copy;
}

sio_status_t sio_snapshot_from_json_string(
    const char *json_text,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    if (!json_text || !out_snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_snapshot_from_json_string");
        return SIO_ERR_INVALID_ARG;
    }
    if (strlen(json_text) > 4U * 1024U * 1024U) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot JSON exceeds 4 MiB limit");
        return SIO_ERR_JSON_PARSE;
    }
    *out_snap = NULL;
    cJSON *root = cJSON_ParseWithOpts(json_text, NULL, true);
    if (!root) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid snapshot JSON");
        return SIO_ERR_JSON_PARSE;
    }
    const sio_status_t st = sio_snapshot_from_cjson(root, out_snap, err);
    cJSON_Delete(root);
    return st;
}

/* Read-only view */
uint64_t sio_view_base_version(const sio_snapshot_view_t *view) {
    return (view && view->base) ? sio_snapshot_version(view->base) : 0;
}

const sio_value_t *sio_view_find(const sio_snapshot_view_t *view, const char *key) {
    if (!view || !key) {
        return NULL;
    }
    if (view->staged_removals && sio_str_set_contains(view->staged_removals, key)) {
        return NULL;
    }
    if (view->staged_upserts) {
        const sio_value_t *found = sio_kv_map_find(view->staged_upserts, key);
        if (found) {
            return found;
        }
    }
    return sio_snapshot_find(view->base, key);
}

bool sio_view_contains(const sio_snapshot_view_t *view, const char *key) {
    return sio_view_find(view, key) != NULL;
}

bool sio_view_get_bool(const sio_snapshot_view_t *view, const char *key, bool fallback) {
    return sio_value_as_bool(sio_view_find(view, key), fallback);
}

int64_t sio_view_get_int(const sio_snapshot_view_t *view, const char *key, int64_t fallback) {
    return sio_value_as_int(sio_view_find(view, key), fallback);
}

double sio_view_get_double(const sio_snapshot_view_t *view, const char *key, double fallback) {
    return sio_value_as_double(sio_view_find(view, key), fallback);
}

const char *sio_view_get_string(const sio_snapshot_view_t *view, const char *key, const char *fallback) {
    return sio_value_as_string(sio_view_find(view, key), fallback);
}

bool sio_view_changed(const sio_snapshot_view_t *view, const char *key) {
    if (!view || !view->dirty_keys || !key) {
        return false;
    }
    return sio_str_set_contains(view->dirty_keys, key);
}

const sio_value_t *sio_view_previous(const sio_snapshot_view_t *view, const char *key) {
    if (!view || !view->base) {
        return NULL;
    }
    return sio_snapshot_find(view->base, key);
}
