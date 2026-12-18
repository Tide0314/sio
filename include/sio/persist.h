#ifndef SIO_PERSIST_H
#define SIO_PERSIST_H

#include "sio/engine.h"
#include "sio/error.h"
#include "sio/input.h"
#include "sio/snapshot.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Crash-safe POSIX persistence helpers for SIO:
 * 1. Atomic Snapshot Checkpoints (write temp -> fsync -> rename -> fsync dir) with CRC32 framing.
 * 2. Append-only CRC32-framed Input Write-Ahead Log (WAL) with safe truncated-tail recovery.
 */

typedef struct sio_wal sio_wal_t;

sio_status_t sio_persist_save_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_error_t *err);

sio_status_t sio_persist_load_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t **out_snap,
    sio_error_t *err);

sio_status_t sio_wal_open(
    const char *wal_path,
    bool fsync_on_append,
    sio_wal_t **out_wal,
    sio_error_t *err);

sio_status_t sio_wal_append(
    sio_wal_t *wal,
    const sio_input_t *input,
    sio_error_t *err);

sio_status_t sio_wal_truncate(sio_wal_t *wal, sio_error_t *err);
void sio_wal_close(sio_wal_t *wal);

/*
 * Recovers a world engine from an optional checkpoint file and optional WAL file:
 * - If checkpoint_path exists, restores its snapshot as base; otherwise uses default_initial_or_null.
 * - Replays all intact CRC32-verified WAL inputs in order.
 * - If the final WAL record was partially written (e.g., mid-write power loss), ignores that incomplete
 *   tail, sets *out_truncated_tail_ignored = true, and returns SIO_OK at the last consistent snapshot.
 * - Mid-file corruption returns SIO_ERR_JSON_PARSE.
 */
sio_status_t sio_persist_recover_engine(
    const sio_world_config_t *config,
    const sio_snapshot_t *default_initial_or_null,
    const char *checkpoint_path_or_null,
    const char *wal_path_or_null,
    sio_engine_t **out_engine,
    size_t *out_replayed_count,
    bool *out_truncated_tail_ignored,
    sio_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* SIO_PERSIST_H */
