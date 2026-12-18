#ifndef SIO_SNAPSHOT_H
#define SIO_SNAPSHOT_H

#include "sio/error.h"
#include "sio/value.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque immutable snapshot handle: callers only ever observe const sio_snapshot_t*. */
typedef struct sio_snapshot sio_snapshot_t;

/* Opaque read-only view presented to evolution rules and invariants. */
typedef struct sio_snapshot_view sio_snapshot_view_t;

typedef struct {
    sio_kv_map_t upserts;
    char **removals;
    size_t removal_count;
} sio_snapshot_delta_t;

void sio_snapshot_delta_init(sio_snapshot_delta_t *delta);
void sio_snapshot_delta_free(sio_snapshot_delta_t *delta);

sio_status_t sio_snapshot_create(
    const sio_kv_map_t *initial_state,
    uint64_t version,
    const sio_snapshot_t **out_snap,
    sio_error_t *err);

const sio_snapshot_t *sio_snapshot_retain(const sio_snapshot_t *snap);
void sio_snapshot_release(const sio_snapshot_t *snap);

uint64_t sio_snapshot_version(const sio_snapshot_t *snap);
size_t sio_snapshot_size(const sio_snapshot_t *snap);
bool sio_snapshot_empty(const sio_snapshot_t *snap);

bool sio_snapshot_contains(const sio_snapshot_t *snap, const char *key);
const sio_value_t *sio_snapshot_find(const sio_snapshot_t *snap, const char *key);
bool sio_snapshot_get_bool(const sio_snapshot_t *snap, const char *key, bool fallback);
int64_t sio_snapshot_get_int(const sio_snapshot_t *snap, const char *key, int64_t fallback);
double sio_snapshot_get_double(const sio_snapshot_t *snap, const char *key, double fallback);
const char *sio_snapshot_get_string(const sio_snapshot_t *snap, const char *key, const char *fallback);

sio_status_t sio_snapshot_entries(const sio_snapshot_t *snap, sio_kv_map_t *out_map);
bool sio_snapshot_shares_shard(const sio_snapshot_t *a, const sio_snapshot_t *b, const char *shard_prefix);
bool sio_snapshot_equals(const sio_snapshot_t *a, const sio_snapshot_t *b);

void sio_snapshot_state_digest(const sio_snapshot_t *snap, char out_hex[33]);
void sio_snapshot_canonical_digest(const sio_snapshot_t *snap, char out_hex[33]);

char *sio_snapshot_to_json_string(const sio_snapshot_t *snap, bool pretty, sio_error_t *err);
sio_status_t sio_snapshot_from_json_string(
    const char *json_text,
    const sio_snapshot_t **out_snap,
    sio_error_t *err);

/* Read-only rule inspection API over current or staged working snapshot. */
uint64_t sio_view_base_version(const sio_snapshot_view_t *view);
bool sio_view_contains(const sio_snapshot_view_t *view, const char *key);
const sio_value_t *sio_view_find(const sio_snapshot_view_t *view, const char *key);
bool sio_view_get_bool(const sio_snapshot_view_t *view, const char *key, bool fallback);
int64_t sio_view_get_int(const sio_snapshot_view_t *view, const char *key, int64_t fallback);
double sio_view_get_double(const sio_snapshot_view_t *view, const char *key, double fallback);
const char *sio_view_get_string(const sio_snapshot_view_t *view, const char *key, const char *fallback);
bool sio_view_changed(const sio_snapshot_view_t *view, const char *key);
const sio_value_t *sio_view_previous(const sio_snapshot_view_t *view, const char *key);

#ifdef __cplusplus
}
#endif

#endif /* SIO_SNAPSHOT_H */
