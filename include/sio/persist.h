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
 *
 * These are low-level building blocks: handles are not internally locked.
 * Callers must serialize engine evolution, WAL appends and checkpoint capture
 * themselves (for example on one owner thread).
 */

typedef struct sio_wal sio_wal_t;

sio_status_t sio_persist_save_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_error_t *err);

/*
 * Saves a checkpoint that records `snap` together with the current WAL
 * watermark (wal_id + last appended sequence). The caller guarantees that
 * the snapshot already reflects every record appended to `wal` so far.
 * On recovery, records with the same wal_id and seq <= watermark are skipped.
 * Use this instead of sio_persist_save_snapshot in a checkpoint+WAL workflow.
 * The WAL is fsync'd before the checkpoint is committed; failure poisons the
 * WAL handle and returns SIO_ERR_IO.
 */
sio_status_t sio_persist_save_checkpoint(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_wal_t *wal,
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
uint64_t sio_wal_last_seq(const sio_wal_t *wal);
void sio_wal_close(sio_wal_t *wal);

/*
 * Recovers a world engine from an optional checkpoint file and optional WAL file:
 * - If checkpoint_path exists, restores its snapshot as base; otherwise uses default_initial_or_null.
 *   Matching the supplied config to the configuration that produced the
 *   checkpoint/WAL is the caller's responsibility (e.g. pin a config version
 *   or hash in the outer layer); the adapter does not interpret config semantics.
 * - If the checkpoint has a WAL watermark, records whose wal_id matches it and
 *   seq <= watermark are skipped.
 *   A WAL with a different wal_id is treated as a new generation and replayed
 *   from the start (e.g. after a checkpoint + wal_truncate rotation).
 * - All other intact CRC32-verified WAL inputs are replayed in order. Each one
 *   must commit; a rejected/failed evolution aborts recovery with that status.
 * - If the final WAL record was torn or failed its CRC at EOF, recovery truncates
 *   the WAL back to the last complete record (fsync'd), sets
 *   *out_truncated_tail_ignored = true, and returns SIO_OK at the last
 *   consistent snapshot. Mid-file corruption returns SIO_ERR_JSON_PARSE.
 *   *out_replayed_count counts records actually applied in this recovery.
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
