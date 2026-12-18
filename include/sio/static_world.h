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
 *
 * Buffers and snapshot lifetime (IMPORTANT):
 *   - buf_a, buf_b and scratch_work are caller-owned regions of at least schema->state_size
 *     bytes. Their whole [ptr, ptr + state_size) ranges must be pairwise disjoint; distinct
 *     starting pointers alone are not sufficient. scratch_work is private staging space and
 *     is overwritten by every evolve() call.
 *   - The world commits atomically by copying scratch_work into the inactive buffer and
 *     swapping buffers. Only the two most recently committed generations are retained: a
 *     snapshot from generation N stays intact through the first subsequent successful commit
 *     (generation N+1) and is overwritten by the second subsequent successful commit
 *     (generation N+2). A failed evolve() does not overwrite a committed snapshot.
 *   - A pointer returned by sio_static_world_snapshot() and the `snapshot` field of
 *     sio_static_result_t are non-owning, borrowed views into a world buffer. They must not
 *     be freed or written through. A snapshot held across commits (i.e. across another
 *     successful sio_static_world_evolve()) must be copied into caller-owned storage first:
 *     keeping the raw borrowed pointer does not pin or retain that generation.
 *   - initial_state may equal the start of buf_a, buf_b or scratch_work as a safe self-copy,
 *     but any partial overlap with a buffer's [ptr, ptr + state_size) range is rejected.
 *
 * Output sinks and reentrancy:
 *   - A sink is invoked only after a successful atomic commit, while in_sink_dispatch is
 *     true and evolving is true.
 *   - A sink callback may call sio_static_world_set_sink() to clear or replace the callback
 *     and/or its user_data. Delivery uses the callback/user_data pair captured at dispatch
 *     start and re-checks it against the world's current pair before every invocation. If
 *     the callback clears or changes either, the remaining outputs of that evolve are NOT
 *     delivered: delivery stops immediately, the old callback is not called again, and the
 *     old user_data is not touched again. Installing the identical callback and identical
 *     user_data is a no-op, so delivery continues.
 *   - Re-entrant sio_static_world_evolve() calls from input rule callbacks, dependent rule
 *     callbacks, invariant checks or output sinks are rejected with SIO_ERR_REENTRANT before
 *     modifying anything. The nested result is zeroed and reports the current committed
 *     version/snapshot. world->evolving guards the entire evolve (rule evaluation, staging,
 *     commit and post-commit sink dispatch) and is cleared on every return path, so a
 *     rejected nested call cannot overwrite the outer commit.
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
    const void *snapshot; /* Borrowed view into a world buffer; see lifetime notes above. */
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
    bool in_sink_dispatch; /* True only while post-commit outputs are being dispatched. */
    bool evolving;         /* True for the entire duration of sio_static_world_evolve(). */
};

/*
 * Initializes static world with 3 caller-owned buffers of size >= schema->state_size:
 * buf_a, buf_b (double-buffered snapshots) and scratch_work (staging buffer).
 * Performs zero heap allocations.
 *
 * Strict validation performed before anything is committed:
 *   - schema->conflict_policy must be SIO_CONFLICT_VALUE_MISMATCH or
 *     SIO_CONFLICT_SINGLE_WRITER.
 *   - Every field descriptor must have a non-empty unique name, id <
 *     SIO_STATIC_MAX_FIELDS, a size matching its declared kind, an [offset, offset+size)
 *     range contained in state_size without arithmetic overflow, and must not overlap any
 *     other field descriptor's range.
 *   - If has_version_field is true, [version_field_offset, +sizeof(uint64_t)) must be
 *     contained in state_size without arithmetic overflow and must not overlap any field
 *     range.
 *   - The complete buffer ranges must be pairwise disjoint. initial_state may equal a
 *     buffer start exactly (safe self-copy) but must not partially overlap any buffer.
 *   - input_rules, dep_rules and invariants must be non-NULL whenever their count is
 *     non-zero. Counts must not exceed their SIO_STATIC_MAX_* limits.
 *   - An input rule's trigger_count must be <= SIO_STATIC_MAX_TRIGGERS (and non-zero unless
 *     match_any_input is true). A non-zero writes_mask may only reference declared field ids.
 *   - A dependent rule's depends_mask must be non-zero and, like its writes_mask, may only
 *     reference declared field ids.
 *   - Rule and invariant ids must be unique across the world (SIO_ERR_DUPLICATE_ID), and
 *     dependent rule dependencies must be acyclic (SIO_ERR_CYCLE_DETECTED).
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

/*
 * Installs or clears the post-commit output sink and its opaque user_data.
 * Safe to call from inside a sink callback; see the sink lifecycle notes above: clearing or
 * changing the callback/user_data stops delivery of the remaining outputs of that dispatch.
 */
void sio_static_world_set_sink(
    sio_static_world_t *world,
    sio_static_output_sink_fn sink,
    void *user_data);

/*
 * Returns a borrowed, non-owning pointer to the currently committed state (the active
 * double-buffer), or NULL if world is NULL/uninitialized. The pointed-to generation is
 * reused/overwritten by the second subsequent successful evolve(); copy the state if it
 * must outlive that. When out_version is non-NULL it receives the committed version.
 */
const void *sio_static_world_snapshot(const sio_static_world_t *world, uint64_t *out_version);

/*
 * Runs one complete evolution step: input rules, dependent rules in DAG order, invariants,
 * atomic double-buffer commit, then post-commit output dispatch to the sink, if any.
 *
 * On commit, out_result is populated and its borrowed snapshot points to the newly committed
 * buffer. On failure, committed is false and out_result carries the current committed
 * version/snapshot. Calling evolve() while another evolve is active (from a rule, dependent
 * rule, invariant or sink callback) is rejected with SIO_ERR_REENTRANT without modifying
 * world state; the nested result is zeroed and reports the current committed version and
 * snapshot. Sink dispatch snapshots the callback/user_data at dispatch start and stops early
 * if a callback clears or changes either (see the notes above).
 */
sio_status_t sio_static_world_evolve(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result);

/*
 * Low-stack variant: staging arrays (~17 KB at default SIO_STATIC_MAX_* limits)
 * live in caller-provided scratch instead of the calling thread's stack.
 * scratch must be suitably aligned (max_align_t) and at least
 * sio_static_world_scratch_size() bytes; contents are overwritten on each call.
 * The scratch must not be shared by concurrent calls on the same or different
 * worlds. Semantics, re-entrancy guards and result lifetime are identical to
 * sio_static_world_evolve(). Keep using sio_static_world_evolve() when stack
 * space is not constrained.
 */
size_t sio_static_world_scratch_size(void);
sio_status_t sio_static_world_evolve_with_scratch(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result,
    void *scratch,
    size_t scratch_size);

/*
 * Pure deterministic replay using caller-provided replay buffers (zero malloc).
 * The three replay buffers must have pairwise disjoint whole [ptr, ptr+state_size) ranges,
 * and initial_state may equal a replay buffer start but must not partially overlap one.
 * Rules are evaluated with the same proposal/validation logic as evolve(), but no state is
 * committed into `world` and its sink is not invoked.
 */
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
