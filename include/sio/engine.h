#ifndef SIO_ENGINE_H
#define SIO_ENGINE_H

#include "sio/config.h"
#include "sio/error.h"
#include "sio/input.h"
#include "sio/output.h"
#include "sio/rule.h"
#include "sio/snapshot.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sio_engine sio_engine_t;

typedef struct {
    char *key;
    char *first_rule_id;
    bool first_is_erase;
    sio_value_t first_value;
    char *second_rule_id;
    bool second_is_erase;
    sio_value_t second_value;
    char *message;
} sio_rule_conflict_t;

typedef struct {
    bool committed;
    const sio_snapshot_t *snapshot;
    sio_output_t *outputs;
    size_t output_count;
    char **triggered_rules;
    size_t triggered_count;
    char **changed_keys;
    size_t changed_count;
    sio_rule_conflict_t *conflicts;
    size_t conflict_count;
    sio_error_t error;
} sio_evolution_result_t;

typedef struct {
    size_t step_index;
    sio_input_t input;
    sio_evolution_result_t result;
} sio_replay_step_t;

typedef struct {
    bool all_committed;
    const sio_snapshot_t *initial_snapshot;
    const sio_snapshot_t *final_snapshot;
    sio_replay_step_t *steps;
    size_t step_count;
    sio_output_t *all_outputs;
    size_t output_count;
} sio_replay_result_t;

sio_engine_t *sio_engine_create(
    const sio_snapshot_t *initial_snapshot_or_null,
    const sio_world_config_t *config_or_null,
    sio_error_t *err);

sio_engine_t *sio_engine_create_from_state(
    const sio_kv_map_t *initial_state,
    const sio_world_config_t *config_or_null,
    sio_error_t *err);

void sio_engine_destroy(sio_engine_t *engine);

const sio_snapshot_t *sio_engine_snapshot(const sio_engine_t *engine);

sio_conflict_policy_t sio_engine_conflict_policy(const sio_engine_t *engine);
size_t sio_engine_input_rule_count(const sio_engine_t *engine);
size_t sio_engine_dependent_rule_count(const sio_engine_t *engine);
/*
 * Deterministic 128-bit fingerprint of the active compiled world
 * (conflict policy, default state, rule ids/enabled flags/triggers/declared
 * writes/dependencies, invariant ids and optional sio_user_data_digest_fn
 * results), rendered as 32 lowercase hex digits. Declarative JSON rules and
 * invariants provide built-in semantic digests for their conditions, actions,
 * emits and thresholds. It is persisted by sio_persist_save_engine_checkpoint()
 * so recovery can reject configuration drift. C callback bodies and user_data
 * without a digest hook are not introspectable; supply digest_user_data or pin
 * plugin/module hashes when those can change independently.
 */
void sio_engine_config_digest(const sio_engine_t *engine, char out_hex[33]);
sio_status_t sio_engine_get_dependent_rule_order(
    const sio_engine_t *engine,
    char ***out_ids,
    size_t *out_count);

sio_status_t sio_engine_add_input_rule(
    sio_engine_t *engine,
    const sio_input_rule_desc_t *desc,
    sio_error_t *err);

sio_status_t sio_engine_add_dependent_rule(
    sio_engine_t *engine,
    const sio_dependent_rule_desc_t *desc,
    sio_error_t *err);

sio_status_t sio_engine_add_invariant(
    sio_engine_t *engine,
    const sio_invariant_desc_t *desc,
    sio_error_t *err);

void sio_engine_set_conflict_policy(sio_engine_t *engine, sio_conflict_policy_t policy);

sio_status_t sio_engine_remove_rule(sio_engine_t *engine, const char *rule_id, sio_error_t *err);
sio_status_t sio_engine_set_rule_enabled(
    sio_engine_t *engine,
    const char *rule_id,
    bool enabled,
    sio_error_t *err);

sio_status_t sio_engine_reconfigure(
    sio_engine_t *engine,
    const sio_world_config_t *new_config,
    sio_error_t *err);

sio_status_t sio_engine_reconfigure_from_json_string(
    sio_engine_t *engine,
    const char *json_text,
    const sio_rule_registry_t *registry_or_null,
    sio_error_t *err);

/* Returns 0 on OOM/invalid args. Sinks run after the snapshot is committed. */
uint64_t sio_engine_add_output_sink(sio_engine_t *engine, sio_output_sink_fn sink, void *user_data);
/*
 * Removing a sink prevents all further callbacks, including later outputs in
 * the current dispatch. The call that detaches the subscription waits for an
 * in-flight callback on it to finish before returning; a sink removing itself
 * from its own callback may release user_data immediately after this call
 * returns. Concurrent duplicate removal of the same sink id is not a second
 * wait barrier: serialize removal (or use one owner for the id's lifetime)
 * when multiple threads may remove the same subscription.
 */
void sio_engine_remove_output_sink(sio_engine_t *engine, uint64_t sink_id);

sio_status_t sio_engine_evolve(
    sio_engine_t *engine,
    const sio_input_t *input,
    sio_evolution_result_t *out_result);

void sio_evolution_result_free(sio_evolution_result_t *res);

sio_status_t sio_engine_replay(
    const sio_engine_t *engine,
    const sio_snapshot_t *initial_snapshot,
    const sio_input_t *inputs,
    size_t input_count,
    sio_replay_result_t *out_result);

sio_status_t sio_engine_replay_tape(
    const sio_engine_t *engine,
    const sio_replay_tape_t *tape,
    sio_replay_result_t *out_result);
/*
 * Bind a tape to the engine's current config digest (stored inside the tape
 * and serialized as optional JSON field "config_digest"). A bound tape passed
 * to sio_engine_replay_tape() is rejected with SIO_ERR_CONFIG_MISMATCH if the
 * engine's compiled world digest differs. Unbound legacy tapes keep the old
 * behavior; prefer binding before storing or shipping a tape.
 */
sio_status_t sio_replay_tape_bind_engine(sio_replay_tape_t *tape, const sio_engine_t *engine);

void sio_replay_result_free(sio_replay_result_t *res);

#ifdef __cplusplus
}
#endif

#endif /* SIO_ENGINE_H */
