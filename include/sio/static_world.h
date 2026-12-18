#ifndef SIO_STATIC_WORLD_H
#define SIO_STATIC_WORLD_H

#include "sio/error.h"
#include "sio/rule.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Zero-malloc static-struct SIO evolution kernel for embedded / real-time C11 targets.
 * Uses double-buffered caller-provided C structs and uint64_t dirty/write bitmasks (up to 64 fields).
 */

#define SIO_STATIC_MAX_FIELDS 64U
#define SIO_STATIC_MAX_TRIGGERS 16U
#define SIO_STATIC_MAX_INPUT_RULES 64U
#define SIO_STATIC_MAX_DEP_RULES 64U
#define SIO_STATIC_MAX_INVARIANTS 32U
#define SIO_STATIC_MAX_PROPOSED_WRITES 64U
#define SIO_STATIC_MAX_OUTPUTS 32U
#define SIO_STATIC_MAX_PAYLOAD_BYTES 64U

typedef enum {
    SIO_STATIC_FLD_BOOL = 0,
    SIO_STATIC_FLD_I32 = 1,
    SIO_STATIC_FLD_I64 = 2,
    SIO_STATIC_FLD_U64 = 3,
    SIO_STATIC_FLD_F64 = 4,
    SIO_STATIC_FLD_BYTES = 5
} sio_static_field_kind_t;

typedef struct {
    uint8_t id; /* 0..63 */
    const char *name;
    size_t offset;
    size_t size;
    sio_static_field_kind_t kind;
} sio_static_field_desc_t;

typedef struct {
    uint32_t type;
    uint8_t payload[SIO_STATIC_MAX_PAYLOAD_BYTES];
    size_t payload_size;
} sio_static_input_t;

typedef struct {
    uint32_t type;
    uint8_t payload[SIO_STATIC_MAX_PAYLOAD_BYTES];
    size_t payload_size;
    uint64_t snapshot_version;
    const char *produced_by;
} sio_static_output_t;

typedef struct {
    const void *state;
    const void *base_state;
    uint64_t base_version;
    uint64_t dirty_mask;
} sio_static_view_t;

typedef struct sio_static_proposal sio_static_proposal_t;

typedef void (*sio_static_input_eval_fn)(
    const sio_static_view_t *view,
    const sio_static_input_t *input,
    sio_static_proposal_t *proposal,
    void *user_data);

typedef void (*sio_static_dep_eval_fn)(
    const sio_static_view_t *view,
    sio_static_proposal_t *proposal,
    void *user_data);

typedef bool (*sio_static_invariant_fn)(
    const sio_static_view_t *view,
    char *err_buf,
    size_t err_cap,
    void *user_data);

typedef void (*sio_static_output_sink_fn)(
    const sio_static_output_t *output,
    void *user_data);

typedef struct {
    const char *id;
    uint32_t trigger_inputs[SIO_STATIC_MAX_TRIGGERS];
    size_t trigger_count;
    bool match_any_input;
    uint64_t writes_mask; /* Optional when 0; enforced when non-zero. */
    bool enabled;
    sio_static_input_eval_fn evaluate;
    void *user_data;
} sio_static_input_rule_t;

typedef struct {
    const char *id;
    uint64_t depends_mask; /* Must be non-zero. */
    uint64_t writes_mask;  /* Required for any field written by this rule. */
    bool enabled;
    sio_static_dep_eval_fn evaluate;
    void *user_data;
} sio_static_dep_rule_t;

typedef struct {
    const char *id;
    sio_static_invariant_fn check;
    void *user_data;
} sio_static_invariant_t;

typedef struct {
    size_t state_size;
    const sio_static_field_desc_t *fields;
    size_t field_count;
    bool has_version_field;
    size_t version_field_offset; /* offsetof(StateStruct, version), uint64_t */
    sio_conflict_policy_t conflict_policy;
} sio_static_schema_t;

typedef struct {
    bool committed;
    uint64_t version;
    const void *snapshot;
    sio_static_output_t outputs[SIO_STATIC_MAX_OUTPUTS];
    size_t output_count;
    uint64_t changed_mask;
    sio_error_t error;
} sio_static_result_t;

typedef struct sio_static_world sio_static_world_t;

/* Opaque/caller-allocatable static world struct (zero malloc). */
struct sio_static_world {
    sio_static_schema_t schema;
    sio_static_field_desc_t fields[SIO_STATIC_MAX_FIELDS];
    bool field_present[SIO_STATIC_MAX_FIELDS];

    uint8_t *buffers[2];
    uint8_t *scratch_work;
    uint8_t active_idx;
    uint64_t version;

    sio_static_input_rule_t input_rules[SIO_STATIC_MAX_INPUT_RULES];
    size_t input_rule_count;

    sio_static_dep_rule_t dep_rules_dag[SIO_STATIC_MAX_DEP_RULES];
    size_t dep_rule_count;

    sio_static_invariant_t invariants[SIO_STATIC_MAX_INVARIANTS];
    size_t invariant_count;

    sio_static_output_sink_fn sink;
    void *sink_user_data;

    bool initialized;
    bool in_sink_dispatch;
};

/*
 * Initializes static world with 3 caller-owned buffers of size >= schema->state_size:
 * buf_a, buf_b (double-buffered snapshots) and scratch_work (staging buffer).
 * Performs zero heap allocations.
 */
sio_status_t sio_static_world_init(
    sio_static_world_t *world,
    const sio_static_schema_t *schema,
    const void *initial_state,
    void *buf_a,
    void *buf_b,
    void *scratch_work,
    const sio_static_input_rule_t *input_rules,
    size_t input_rule_count,
    const sio_static_dep_rule_t *dep_rules,
    size_t dep_rule_count,
    const sio_static_invariant_t *invariants,
    size_t invariant_count,
    sio_error_t *err);

void sio_static_world_set_sink(
    sio_static_world_t *world,
    sio_static_output_sink_fn sink,
    void *user_data);

const void *sio_static_world_snapshot(const sio_static_world_t *world, uint64_t *out_version);

sio_status_t sio_static_world_evolve(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result);

/* Pure deterministic replay using caller-provided replay buffers (zero malloc). */
sio_status_t sio_static_world_replay(
    const sio_static_world_t *world,
    const void *initial_state,
    uint64_t initial_version,
    void *replay_buf_a,
    void *replay_buf_b,
    void *replay_work,
    const sio_static_input_t *inputs,
    size_t input_count,
    uint64_t *out_final_version,
    sio_static_output_t *out_outputs,
    size_t max_outputs,
    size_t *out_output_count,
    bool *out_all_committed,
    sio_error_t *err);

/* Proposal API inside rules */
sio_status_t sio_static_set_field(
    sio_static_proposal_t *prop,
    uint8_t field_id,
    const void *value_bytes,
    size_t value_size);
sio_status_t sio_static_set_bool(sio_static_proposal_t *prop, uint8_t field_id, bool v);
sio_status_t sio_static_set_i32(sio_static_proposal_t *prop, uint8_t field_id, int32_t v);
sio_status_t sio_static_set_i64(sio_static_proposal_t *prop, uint8_t field_id, int64_t v);
sio_status_t sio_static_set_u64(sio_static_proposal_t *prop, uint8_t field_id, uint64_t v);
sio_status_t sio_static_set_f64(sio_static_proposal_t *prop, uint8_t field_id, double v);
sio_status_t sio_static_emit(
    sio_static_proposal_t *prop,
    uint32_t output_type,
    const void *payload,
    size_t payload_size);
void sio_static_fail(sio_static_proposal_t *prop, const char *reason);

static inline bool sio_static_view_changed(const sio_static_view_t *view, uint8_t field_id) {
    return view && field_id < SIO_STATIC_MAX_FIELDS &&
           ((view->dirty_mask & (1ULL << field_id)) != 0ULL);
}

#ifdef __cplusplus
}
#endif

#endif /* SIO_STATIC_WORLD_H */
