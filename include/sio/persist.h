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

/*
 * Engine-level checkpoint: snapshots `engine` and binds the checkpoint both to
 * the WAL watermark and to sio_engine_config_digest(engine). Recovery with this
 * checkpoint rejects a different configuration with SIO_ERR_CONFIG_MISMATCH.
 * Prefer this over sio_persist_save_checkpoint when recovery must detect
 * rule/config drift. The WAL is fsync'd first and the snapshot is retained
 * internally for the duration of the save.
 *
 * Concurrency contract: the caller must serialize this call with respect to
 * sio_engine_evolve/reconfigure/mutation on the engine and with respect to
 * sio_wal_append/truncate on the WAL. Snapshot, config digest and WAL
 * watermark are captured as separate steps, so concurrent writers can produce
 * a checkpoint that describes no single point in time. sio_wal_t is not
 * internally synchronized; the same rule applies to sio_persist_save_checkpoint.
 */
sio_status_t sio_persist_save_engine_checkpoint(
    const char *checkpoint_path,
    const sio_engine_t *engine,
    sio_wal_t *wal,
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
uint64_t sio_wal_last_seq(const sio_wal_t *wal);
void sio_wal_close(sio_wal_t *wal);

/*
 * Recovers a world engine from an optional checkpoint file and optional WAL file:
 * - If checkpoint_path exists, restores its snapshot as base; otherwise uses default_initial_or_null.
 * - If the checkpoint was written by sio_persist_save_engine_checkpoint and the
 *   supplied config's digest differs from the stored config_digest, recovery
 *   returns SIO_ERR_CONFIG_MISMATCH before replaying WAL inputs.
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

/*
 * Single-writer durable facade. Owns one recovered engine and one opened WAL
 * and serializes evolve, checkpoint and WAL rotation with an internal mutex,
 * so snapshot/config-digest/watermark capture cannot race with facade users.
 * Paths are copied. open() performs sio_persist_recover_engine() followed by
 * sio_wal_open(fsync_on_append).
 *
 * evolve() runs engine evolution first and, only if it commits, appends the
 * same input to the WAL. A transient/failed evolve is not logged. If the WAL
 * append fails after a commit, the facade becomes failed: the in-memory
 * engine may be ahead of durable state and the caller must destroy and reopen
 * from checkpoint+WAL. Do not access the borrowed engine concurrently with
 * facade mutation; external direct engine handles are not serialized here.
 */
typedef struct sio_durable_world sio_durable_world_t;

sio_status_t sio_durable_world_open(
    const sio_world_config_t *config,
    const sio_snapshot_t *default_initial_or_null,
    const char *checkpoint_path,
    const char *wal_path,
    bool fsync_on_append,
    sio_durable_world_t **out_world,
    sio_error_t *err);
void sio_durable_world_destroy(sio_durable_world_t *world);
sio_status_t sio_durable_world_evolve(
    sio_durable_world_t *world,
    const sio_input_t *input,
    sio_evolution_result_t *out_result,
    sio_error_t *err);
sio_status_t sio_durable_world_checkpoint(sio_durable_world_t *world, sio_error_t *err);
sio_status_t sio_durable_world_checkpoint_and_rotate(sio_durable_world_t *world, sio_error_t *err);
/* Retains a snapshot reference (caller releases); safe for read-only status/logging. */
const sio_snapshot_t *sio_durable_world_snapshot(const sio_durable_world_t *world);

#ifdef __cplusplus
}
#endif

#endif /* SIO_PERSIST_H */
