#include "sio/static_world.h"

#include <stdio.h>
#include <string.h>

/* True when the whole [a, a+size) and [b, b+size) address ranges intersect. Uses
 * subtraction instead of pointer addition so the comparison cannot overflow. */
static bool static_ranges_overlap(const void *a, const void *b, size_t size) {
    const uintptr_t ap = (uintptr_t)a;
    const uintptr_t bp = (uintptr_t)b;
    if (ap <= bp) {
        return size > (size_t)(bp - ap);
    }
    return size > (size_t)(ap - bp);
}

/* True when [a_off, a_off+a_size) and [b_off, b_off+b_size) intersect. Safe without
 * assuming that either offset + size fits in size_t. */
static bool static_offsets_overlap(size_t a_off, size_t a_size, size_t b_off, size_t b_size) {
    if (b_off >= a_off) {
        return (b_off - a_off) < a_size;
    }
    return (a_off - b_off) < b_size;
}

typedef struct {
    uint8_t field_id;
    uint8_t data[SIO_STATIC_MAX_PAYLOAD_BYTES];
    size_t size;
} static_write_t;

typedef struct {
    uint32_t type;
    uint8_t payload[SIO_STATIC_MAX_PAYLOAD_BYTES];
    size_t payload_size;
} static_output_item_t;

struct sio_static_proposal {
    static_write_t writes[SIO_STATIC_MAX_PROPOSED_WRITES];
    size_t write_count;
    static_output_item_t outputs[SIO_STATIC_MAX_OUTPUTS];
    size_t output_count;
    bool failed;
    char failure_reason[128];
};

typedef struct {
    uint8_t field_id;
    const char *rule_id;
    uint8_t data[SIO_STATIC_MAX_PAYLOAD_BYTES];
    size_t size;
} static_ledger_entry_t;

/* Reusable scratch for one static evolution step. Keeping this caller-owned
   (or on the caller's stack for the convenience API) lets embedded callers
   move ~17 KB of fixed staging arrays off small thread stacks. */
typedef struct {
    static_ledger_entry_t ledger[SIO_STATIC_MAX_PROPOSED_WRITES];
    sio_static_output_t staged_outputs[SIO_STATIC_MAX_OUTPUTS];
    sio_static_proposal_t prop;
} static_step_workspace_t;

static size_t expected_kind_size(sio_static_field_kind_t kind, size_t declared_size) {
    switch (kind) {
        case SIO_STATIC_FLD_BOOL: return sizeof(bool);
        case SIO_STATIC_FLD_I32: return sizeof(int32_t);
        case SIO_STATIC_FLD_I64: return sizeof(int64_t);
        case SIO_STATIC_FLD_U64: return sizeof(uint64_t);
        case SIO_STATIC_FLD_F64: return sizeof(double);
        case SIO_STATIC_FLD_BYTES: return declared_size;
    }
    return 0;
}

static bool field_bytes_equal(
    const sio_static_field_desc_t *f,
    const void *a_bytes,
    const void *b_bytes) {
    switch (f->kind) {
        case SIO_STATIC_FLD_BOOL: {
            bool va = false, vb = false;
            memcpy(&va, a_bytes, sizeof(va));
            memcpy(&vb, b_bytes, sizeof(vb));
            return va == vb;
        }
        case SIO_STATIC_FLD_I32: {
            int32_t va = 0, vb = 0;
            memcpy(&va, a_bytes, sizeof(va));
            memcpy(&vb, b_bytes, sizeof(vb));
            return va == vb;
        }
        case SIO_STATIC_FLD_I64: {
            int64_t va = 0, vb = 0;
            memcpy(&va, a_bytes, sizeof(va));
            memcpy(&vb, b_bytes, sizeof(vb));
            return va == vb;
        }
        case SIO_STATIC_FLD_U64: {
            uint64_t va = 0, vb = 0;
            memcpy(&va, a_bytes, sizeof(va));
            memcpy(&vb, b_bytes, sizeof(vb));
            return va == vb;
        }
        case SIO_STATIC_FLD_F64: {
            /* Compare normalized bit patterns (the same contract as sio_value_equals and
             * the snapshot digest): +0.0 == -0.0, identical NaN bit patterns compare equal,
             * and NaNs with different payloads compare unequal. */
            uint64_t ba = 0, bb = 0;
            memcpy(&ba, a_bytes, sizeof(ba));
            memcpy(&bb, b_bytes, sizeof(bb));
            if ((ba & 0x7fffffffffffffffULL) == 0ULL) {
                ba = 0ULL;
            }
            if ((bb & 0x7fffffffffffffffULL) == 0ULL) {
                bb = 0ULL;
            }
            return ba == bb;
        }
        case SIO_STATIC_FLD_BYTES:
            return memcmp(a_bytes, b_bytes, f->size) == 0;
    }
    return false;
}

static bool find_static_cycle(
    size_t u,
    size_t n,
    const uint64_t *adj,
    int color[SIO_STATIC_MAX_DEP_RULES],
    size_t stack[SIO_STATIC_MAX_DEP_RULES],
    size_t *stack_len,
    const sio_static_dep_rule_t *rules,
    char *out_buf,
    size_t out_cap) {
    color[u] = 1;
    stack[(*stack_len)++] = u;
    for (size_t v = 0; v < n; ++v) {
        if (((adj[u] >> v) & 1ULL) == 0ULL) {
            continue;
        }
        if (color[v] == 1) {
            size_t start = 0;
            while (start < *stack_len && stack[start] != v) {
                ++start;
            }
            size_t pos = 0;
            for (size_t k = start; k < *stack_len && pos + 8 < out_cap; ++k) {
                if (k > start) {
                    pos += (size_t)snprintf(out_buf + pos, out_cap - pos, " -> ");
                }
                pos += (size_t)snprintf(out_buf + pos, out_cap - pos, "%s", rules[stack[k]].id);
            }
            if (pos + 8 < out_cap) {
                snprintf(out_buf + pos, out_cap - pos, " -> %s", rules[v].id);
            }
            return true;
        }
        if (color[v] == 0) {
            if (find_static_cycle(v, n, adj, color, stack, stack_len, rules, out_buf, out_cap)) {
                return true;
            }
        }
    }
    (*stack_len)--;
    color[u] = 2;
    return false;
}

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
    sio_error_t *err) {
    sio_error_clear(err);
    if (!world || !schema || !initial_state || !buf_a || !buf_b || !scratch_work ||
        schema->state_size == 0 || !schema->fields || schema->field_count == 0 ||
        schema->field_count > SIO_STATIC_MAX_FIELDS ||
        input_rule_count > SIO_STATIC_MAX_INPUT_RULES ||
        dep_rule_count > SIO_STATIC_MAX_DEP_RULES ||
        invariant_count > SIO_STATIC_MAX_INVARIANTS ||
        (input_rule_count > 0 && !input_rules) ||
        (dep_rule_count > 0 && !dep_rules) ||
        (invariant_count > 0 && !invariants)) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments or limits in sio_static_world_init");
        return SIO_ERR_INVALID_ARG;
    }
    if (schema->conflict_policy != SIO_CONFLICT_VALUE_MISMATCH &&
        schema->conflict_policy != SIO_CONFLICT_SINGLE_WRITER) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Unknown conflict_policy in sio_static_world_init");
        return SIO_ERR_INVALID_ARG;
    }
    if (static_ranges_overlap(buf_a, buf_b, schema->state_size) ||
        static_ranges_overlap(buf_a, scratch_work, schema->state_size) ||
        static_ranges_overlap(buf_b, scratch_work, schema->state_size)) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Static world buffer ranges must not overlap");
        return SIO_ERR_INVALID_ARG;
    }
    /* An exact self-copy from a buffer start is allowed; any partial overlap is not. */
    if (initial_state != buf_a && initial_state != buf_b && initial_state != scratch_work &&
        (static_ranges_overlap(initial_state, buf_a, schema->state_size) ||
         static_ranges_overlap(initial_state, buf_b, schema->state_size) ||
         static_ranges_overlap(initial_state, scratch_work, schema->state_size))) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "initial_state partially overlaps a static world buffer");
        return SIO_ERR_INVALID_ARG;
    }

    memset(world, 0, sizeof(*world));
    world->schema = *schema;
    world->schema.fields = world->fields;

    uint64_t declared_fields_mask = 0ULL;
    for (size_t i = 0; i < schema->field_count; ++i) {
        const sio_static_field_desc_t *f = &schema->fields[i];
        if (f->id >= SIO_STATIC_MAX_FIELDS || !f->name || f->name[0] == '\0' ||
            world->field_present[f->id] || f->size == 0 || f->size > SIO_STATIC_MAX_PAYLOAD_BYTES ||
            f->offset > schema->state_size || f->size > schema->state_size - f->offset ||
            f->size != expected_kind_size(f->kind, f->size)) {
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid field descriptor at index %zu", i);
            return SIO_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < i; ++j) {
            const sio_static_field_desc_t *g = &schema->fields[j];
            if (static_offsets_overlap(f->offset, f->size, g->offset, g->size)) {
                sio_error_set(err, SIO_ERR_INVALID_ARG, "Overlapping field descriptor at index %zu", i);
                return SIO_ERR_INVALID_ARG;
            }
        }
        world->fields[f->id] = *f;
        world->field_present[f->id] = true;
        declared_fields_mask |= (1ULL << f->id);
    }

    if (schema->has_version_field) {
        if (schema->version_field_offset > schema->state_size ||
            sizeof(uint64_t) > schema->state_size - schema->version_field_offset) {
            sio_error_set(err, SIO_ERR_INVALID_ARG, "version_field_offset out of bounds");
            return SIO_ERR_INVALID_ARG;
        }
        for (size_t i = 0; i < schema->field_count; ++i) {
            const sio_static_field_desc_t *f = &schema->fields[i];
            if (static_offsets_overlap(
                    schema->version_field_offset,
                    sizeof(uint64_t),
                    f->offset,
                    f->size)) {
                sio_error_set(
                    err,
                    SIO_ERR_INVALID_ARG,
                    "version field overlaps field descriptor '%s'",
                    f->name);
                return SIO_ERR_INVALID_ARG;
            }
        }
    }

    /* Validate unique IDs across all rules */
    for (size_t i = 0; i < input_rule_count; ++i) {
        const sio_static_input_rule_t *r = &input_rules[i];
        if (!r->id || r->id[0] == '\0' || !r->evaluate ||
            r->trigger_count > SIO_STATIC_MAX_TRIGGERS ||
            (!r->match_any_input && r->trigger_count == 0) ||
            (r->writes_mask != 0ULL && (r->writes_mask & ~declared_fields_mask) != 0ULL)) {
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid static input rule at index %zu", i);
            return SIO_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(input_rules[j].id, r->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule id: %s", r->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        world->input_rules[world->input_rule_count++] = *r;
    }

    for (size_t i = 0; i < dep_rule_count; ++i) {
        const sio_static_dep_rule_t *d = &dep_rules[i];
        if (!d->id || d->id[0] == '\0' || !d->evaluate || d->depends_mask == 0ULL ||
            (d->depends_mask & ~declared_fields_mask) != 0ULL ||
            (d->writes_mask & ~declared_fields_mask) != 0ULL) {
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid static dependent rule at index %zu", i);
            return SIO_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < input_rule_count; ++j) {
            if (strcmp(input_rules[j].id, d->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule id: %s", d->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(dep_rules[j].id, d->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule id: %s", d->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        if ((d->depends_mask & d->writes_mask) != 0ULL) {
            sio_error_set(err, SIO_ERR_CYCLE_DETECTED, "Self-cycle detected in static rule '%s'", d->id);
            return SIO_ERR_CYCLE_DETECTED;
        }
    }

    for (size_t i = 0; i < invariant_count; ++i) {
        const sio_static_invariant_t *inv = &invariants[i];
        if (!inv->id || inv->id[0] == '\0' || !inv->check) {
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid static invariant at index %zu", i);
            return SIO_ERR_INVALID_ARG;
        }
        for (size_t j = 0; j < input_rule_count; ++j) {
            if (strcmp(input_rules[j].id, inv->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule/invariant id: %s", inv->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        for (size_t j = 0; j < dep_rule_count; ++j) {
            if (strcmp(dep_rules[j].id, inv->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule/invariant id: %s", inv->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        for (size_t j = 0; j < i; ++j) {
            if (strcmp(invariants[j].id, inv->id) == 0) {
                sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate invariant id: %s", inv->id);
                return SIO_ERR_DUPLICATE_ID;
            }
        }
        world->invariants[world->invariant_count++] = *inv;
    }

    /* Kahn's topological sort over bitmask edges with deterministic ID tie-breaking (zero malloc). */
    uint64_t adj[SIO_STATIC_MAX_DEP_RULES];
    size_t in_deg[SIO_STATIC_MAX_DEP_RULES];
    bool done[SIO_STATIC_MAX_DEP_RULES];
    memset(adj, 0, sizeof(adj));
    memset(in_deg, 0, sizeof(in_deg));
    memset(done, 0, sizeof(done));

    for (size_t i = 0; i < dep_rule_count; ++i) {
        for (size_t j = 0; j < dep_rule_count; ++j) {
            if ((dep_rules[i].writes_mask & dep_rules[j].depends_mask) != 0ULL) {
                adj[i] |= (1ULL << j);
                in_deg[j]++;
            }
        }
    }

    while (world->dep_rule_count < dep_rule_count) {
        size_t best = dep_rule_count;
        for (size_t i = 0; i < dep_rule_count; ++i) {
            if (!done[i] && in_deg[i] == 0) {
                if (best == dep_rule_count || strcmp(dep_rules[i].id, dep_rules[best].id) < 0) {
                    best = i;
                }
            }
        }
        if (best == dep_rule_count) {
            int color[SIO_STATIC_MAX_DEP_RULES] = {0};
            size_t stack[SIO_STATIC_MAX_DEP_RULES] = {0};
            size_t stack_len = 0;
            char cycle_buf[192] = "unknown cycle";
            for (size_t i = 0; i < dep_rule_count; ++i) {
                if (!done[i] && color[i] == 0) {
                    if (find_static_cycle(
                            i,
                            dep_rule_count,
                            adj,
                            color,
                            stack,
                            &stack_len,
                            dep_rules,
                            cycle_buf,
                            sizeof(cycle_buf))) {
                        break;
                    }
                }
            }
            sio_error_set(err, SIO_ERR_CYCLE_DETECTED, "Cyclic dependency detected: %s", cycle_buf);
            return SIO_ERR_CYCLE_DETECTED;
        }
        done[best] = true;
        world->dep_rules_dag[world->dep_rule_count++] = dep_rules[best];
        for (size_t v = 0; v < dep_rule_count; ++v) {
            if (((adj[best] >> v) & 1ULL) != 0ULL) {
                in_deg[v]--;
            }
        }
    }

    world->buffers[0] = (uint8_t *)buf_a;
    world->buffers[1] = (uint8_t *)buf_b;
    world->scratch_work = (uint8_t *)scratch_work;
    world->active_idx = 0;
    world->version = 0;

    /* memmove (not memcpy) so an allowed exact self-copy from a buffer start is well-defined. */
    memmove(world->buffers[0], initial_state, schema->state_size);
    if (schema->has_version_field) {
        memcpy(&world->version, world->buffers[0] + schema->version_field_offset, sizeof(uint64_t));
    }
    memcpy(world->buffers[1], world->buffers[0], schema->state_size);
    world->initialized = true;
    return SIO_OK;
}

void sio_static_world_set_sink(
    sio_static_world_t *world,
    sio_static_output_sink_fn sink,
    void *user_data) {
    if (!world) {
        return;
    }
    world->sink = sink;
    world->sink_user_data = user_data;
}

const void *sio_static_world_snapshot(const sio_static_world_t *world, uint64_t *out_version) {
    if (!world || !world->initialized) {
        if (out_version) {
            *out_version = 0;
        }
        return NULL;
    }
    if (out_version) {
        *out_version = world->version;
    }
    return world->buffers[world->active_idx];
}

static sio_status_t run_static_step(
    const sio_static_world_t *world,
    const uint8_t *current_buf,
    uint64_t current_version,
    uint8_t *work_buf,
    const sio_static_input_t *input,
    sio_static_result_t *res,
    static_step_workspace_t *ws) {
    memset(res, 0, sizeof(*res));
    res->version = current_version;
    res->snapshot = current_buf;

    if (!input) {
        sio_error_set(&res->error, SIO_ERR_INVALID_ARG, "Null static input");
        return SIO_ERR_INVALID_ARG;
    }

    if (current_version == UINT64_MAX) {
        sio_error_set(&res->error, SIO_ERR_VERSION_EXHAUSTED, "Snapshot version space exhausted");
        return SIO_ERR_VERSION_EXHAUSTED;
    }
    const uint64_t candidate_version = current_version + 1ULL;
    memcpy(work_buf, current_buf, world->schema.state_size);

    static_ledger_entry_t *const ledger = ws->ledger;
    size_t ledger_count = 0;
    uint64_t dirty_mask = 0ULL;
    uint64_t conflicted_mask = 0ULL;

    sio_static_output_t *const staged_outputs = ws->staged_outputs;
    size_t staged_output_count = 0;

    #define STATIC_ABORT(code_val, ...)                             \
        do {                                                        \
            sio_error_set(&res->error, (code_val), __VA_ARGS__);    \
            return (code_val);                                      \
        } while (0)

    #define STATIC_PROCESS(rule_id_str, prop_var, is_dep_bool, decl_mask)                                \
        do {                                                                                             \
            if ((prop_var).failed) {                                                                     \
                STATIC_ABORT(                                                                            \
                    SIO_ERR_RULE_FAILED,                                                                 \
                    "Rule '%s' failed: %s",                                                              \
                    (rule_id_str),                                                                       \
                    (prop_var).failure_reason[0] ? (prop_var).failure_reason : "rejected");              \
            }                                                                                            \
            for (size_t wi = 0; wi < (prop_var).write_count; ++wi) {                                     \
                const static_write_t *w = &(prop_var).writes[wi];                                        \
                if (w->field_id >= SIO_STATIC_MAX_FIELDS || !world->field_present[w->field_id]) {        \
                    STATIC_ABORT(SIO_ERR_INVALID_ARG, "Unknown field_id %u in rule '%s'", w->field_id, (rule_id_str)); \
                }                                                                                        \
                const sio_static_field_desc_t *fd = &world->fields[w->field_id];                         \
                if (w->size != fd->size) {                                                               \
                    STATIC_ABORT(SIO_ERR_INVALID_ARG, "Field size mismatch for '%s'", fd->name);         \
                }                                                                                        \
                const uint64_t fbit = (1ULL << w->field_id);                                             \
                if (((is_dep_bool) || (decl_mask) != 0ULL) && (((decl_mask) & fbit) == 0ULL)) {         \
                    STATIC_ABORT(                                                                        \
                        SIO_ERR_UNDECLARED_WRITE,                                                        \
                        "Rule '%s' attempted undeclared write to '%s'",                                  \
                        (rule_id_str),                                                                   \
                        fd->name);                                                                       \
                }                                                                                        \
                for (size_t li = 0; li < ledger_count; ++li) {                                           \
                    const static_ledger_entry_t *prev = &ledger[li];                                     \
                    if (prev->field_id != w->field_id || strcmp(prev->rule_id, (rule_id_str)) == 0) {  \
                        continue;                                                                        \
                    }                                                                                    \
                    const bool same_val = field_bytes_equal(fd, prev->data, w->data);                    \
                    if (!same_val || world->schema.conflict_policy == SIO_CONFLICT_SINGLE_WRITER) {      \
                        conflicted_mask |= fbit;                                                         \
                        STATIC_ABORT(                                                                    \
                            SIO_ERR_CONFLICT,                                                            \
                            "Conflict on field '%s' between '%s' and '%s'",                              \
                            fd->name,                                                                    \
                            prev->rule_id,                                                               \
                            (rule_id_str));                                                              \
                    }                                                                                    \
                }                                                                                        \
                if (ledger_count >= SIO_STATIC_MAX_PROPOSED_WRITES) {                                    \
                    STATIC_ABORT(SIO_ERR_OOM, "Exceeded static proposal write capacity");                \
                }                                                                                        \
                static_ledger_entry_t *le = &ledger[ledger_count++];                                     \
                le->field_id = w->field_id;                                                              \
                le->rule_id = (rule_id_str);                                                             \
                le->size = w->size;                                                                      \
                memcpy(le->data, w->data, w->size);                                                      \
                memcpy(work_buf + fd->offset, w->data, w->size);                                         \
                if (!field_bytes_equal(fd, current_buf + fd->offset, w->data)) {                         \
                    dirty_mask |= fbit;                                                                  \
                } else {                                                                                 \
                    dirty_mask &= ~fbit;                                                                 \
                }                                                                                        \
            }                                                                                            \
            for (size_t oi = 0; oi < (prop_var).output_count; ++oi) {                                    \
                if (staged_output_count >= SIO_STATIC_MAX_OUTPUTS) {                                     \
                    STATIC_ABORT(SIO_ERR_OOM, "Exceeded static output capacity");                        \
                }                                                                                        \
                sio_static_output_t *dst = &staged_outputs[staged_output_count++];                       \
                memset(dst, 0, sizeof(*dst));                                                            \
                dst->type = (prop_var).outputs[oi].type;                                                 \
                dst->payload_size = (prop_var).outputs[oi].payload_size;                                 \
                if (dst->payload_size > 0) {                                                             \
                    memcpy(dst->payload, (prop_var).outputs[oi].payload, dst->payload_size);             \
                }                                                                                        \
                dst->snapshot_version = candidate_version;                                               \
                dst->produced_by = (rule_id_str);                                                        \
            }                                                                                            \
        } while (0)

    /* Step 2-3: Input rules */
    const sio_static_view_t base_view = {current_buf, current_buf, current_version, 0ULL};
    for (size_t i = 0; i < world->input_rule_count; ++i) {
        const sio_static_input_rule_t *r = &world->input_rules[i];
        if (!r->enabled) {
            continue;
        }
        bool matched = r->match_any_input;
        for (size_t ti = 0; !matched && ti < r->trigger_count; ++ti) {
            if (r->trigger_inputs[ti] == input->type) {
                matched = true;
            }
        }
        if (!matched) {
            continue;
        }
        sio_static_proposal_t *const prop = &ws->prop;
        memset(prop, 0, sizeof(*prop));
        r->evaluate(&base_view, input, prop, r->user_data);
        STATIC_PROCESS(r->id, (*prop), false, r->writes_mask);
    }

    /* Step 4: Dependent rules in topological DAG order */
    for (size_t i = 0; i < world->dep_rule_count; ++i) {
        const sio_static_dep_rule_t *d = &world->dep_rules_dag[i];
        if (!d->enabled) {
            continue;
        }
        if (((dirty_mask & ~conflicted_mask) & d->depends_mask) == 0ULL) {
            continue;
        }
        const sio_static_view_t work_view = {work_buf, current_buf, current_version, dirty_mask};
        sio_static_proposal_t *const prop = &ws->prop;
        memset(prop, 0, sizeof(*prop));
        d->evaluate(&work_view, prop, d->user_data);
        STATIC_PROCESS(d->id, (*prop), true, d->writes_mask);
    }

    /* Step 5: Invariants */
    const sio_static_view_t cand_view = {work_buf, current_buf, current_version, dirty_mask};
    for (size_t i = 0; i < world->invariant_count; ++i) {
        char ebuf[192] = {0};
        if (!world->invariants[i].check(&cand_view, ebuf, sizeof(ebuf), world->invariants[i].user_data)) {
            STATIC_ABORT(
                SIO_ERR_INVARIANT_FAILED,
                "Invariant '%s' violated: %s",
                world->invariants[i].id,
                ebuf[0] ? ebuf : "failed");
        }
    }

    /* Step 6: Finalize candidate version inside work_buf */
    if (world->schema.has_version_field) {
        memcpy(work_buf + world->schema.version_field_offset, &candidate_version, sizeof(uint64_t));
    }

    res->committed = true;
    res->version = candidate_version;
    res->changed_mask = dirty_mask;
    res->output_count = staged_output_count;
    if (staged_output_count > 0) {
        memcpy(res->outputs, staged_outputs, staged_output_count * sizeof(sio_static_output_t));
    }
    return SIO_OK;

    #undef STATIC_PROCESS
    #undef STATIC_ABORT
}

static sio_status_t static_world_evolve_internal(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result,
    static_step_workspace_t *ws) {
    if (!world || !world->initialized || !out_result) {
        return SIO_ERR_INVALID_ARG;
    }
    if (world->evolving || world->in_sink_dispatch) {
        /* Re-entrant calls from rules, dependent rules, invariants or sinks must not touch
         * the in-flight evolution. Report the current committed generation without
         * modifying the world (the outer evolve still owns the evolving flag). */
        memset(out_result, 0, sizeof(*out_result));
        out_result->version = world->version;
        out_result->snapshot = world->buffers[world->active_idx];
        sio_error_set(
            &out_result->error,
            SIO_ERR_REENTRANT,
            "Re-entrant sio_static_world_evolve() during active evolution");
        return SIO_ERR_REENTRANT;
    }

    const uint8_t cur_idx = world->active_idx;
    const uint8_t next_idx = (uint8_t)(cur_idx ^ 1U);

    /* Guard every callback (input rules, dependent rules, invariants and sink) for the
     * entire evolve. Every exit path below clears this flag. */
    world->evolving = true;

    const sio_status_t st =
        run_static_step(world, world->buffers[cur_idx], world->version, world->scratch_work, input, out_result, ws);
    if (st != SIO_OK || !out_result->committed) {
        world->evolving = false;
        return st;
    }

    /* Step 7: Atomic double-buffer commit */
    memcpy(world->buffers[next_idx], world->scratch_work, world->schema.state_size);
    world->active_idx = next_idx;
    world->version = out_result->version;
    out_result->snapshot = world->buffers[next_idx];

    /* Step 8: Publish outputs strictly after commit.
     *
     * Capture the callback and its user_data at dispatch start. Before every invocation
     * re-check that the world still holds that exact pair: a callback may clear or replace
     * the sink (and possibly free/replace its user_data) from inside the callback. In that
     * case the remaining outputs are dropped, the old callback is never invoked again and
     * the old user_data is never touched again. */
    sio_static_output_sink_fn dispatch_sink = world->sink;
    void *dispatch_user_data = world->sink_user_data;
    if (dispatch_sink != NULL && out_result->output_count > 0) {
        world->in_sink_dispatch = true;
        for (size_t i = 0; i < out_result->output_count; ++i) {
            if (world->sink != dispatch_sink || world->sink_user_data != dispatch_user_data) {
                break;
            }
            dispatch_sink(&out_result->outputs[i], dispatch_user_data);
        }
    }

    world->in_sink_dispatch = false;
    world->evolving = false;
    return SIO_OK;
}

size_t sio_static_world_scratch_size(void) {
    return sizeof(static_step_workspace_t);
}

sio_status_t sio_static_world_evolve(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result) {
    static_step_workspace_t ws;
    return static_world_evolve_internal(world, input, out_result, &ws);
}

sio_status_t sio_static_world_evolve_with_scratch(
    sio_static_world_t *world,
    const sio_static_input_t *input,
    sio_static_result_t *out_result,
    void *scratch,
    size_t scratch_size) {
    if (!scratch || scratch_size < sizeof(static_step_workspace_t) ||
        ((uintptr_t)scratch % _Alignof(static_step_workspace_t)) != 0U) {
        return SIO_ERR_INVALID_ARG;
    }
    return static_world_evolve_internal(world, input, out_result, (static_step_workspace_t *)scratch);
}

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
    sio_error_t *err) {
    sio_error_clear(err);
    if (!world || !world->initialized || !initial_state || !replay_buf_a || !replay_buf_b || !replay_work ||
        (input_count > 0 && !inputs)) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_static_world_replay");
        return SIO_ERR_INVALID_ARG;
    }
    const size_t replay_state_size = world->schema.state_size;
    if (static_ranges_overlap(replay_buf_a, replay_buf_b, replay_state_size) ||
        static_ranges_overlap(replay_buf_a, replay_work, replay_state_size) ||
        static_ranges_overlap(replay_buf_b, replay_work, replay_state_size)) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Replay buffer ranges must not overlap");
        return SIO_ERR_INVALID_ARG;
    }
    if (initial_state != replay_buf_a && initial_state != replay_buf_b && initial_state != replay_work &&
        (static_ranges_overlap(initial_state, replay_buf_a, replay_state_size) ||
         static_ranges_overlap(initial_state, replay_buf_b, replay_state_size) ||
         static_ranges_overlap(initial_state, replay_work, replay_state_size))) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Replay initial_state partially overlaps a replay buffer");
        return SIO_ERR_INVALID_ARG;
    }

    uint8_t *bufs[2] = {(uint8_t *)replay_buf_a, (uint8_t *)replay_buf_b};
    uint8_t active = 0;
    uint64_t ver = initial_version;
    memmove(bufs[0], initial_state, world->schema.state_size);

    size_t out_total = 0;
    bool all_ok = true;
    static_step_workspace_t ws;

    for (size_t i = 0; i < input_count; ++i) {
        sio_static_result_t step;
        (void)run_static_step(world, bufs[active], ver, (uint8_t *)replay_work, &inputs[i], &step, &ws);
        if (step.committed) {
            const uint8_t next = (uint8_t)(active ^ 1U);
            memcpy(bufs[next], replay_work, world->schema.state_size);
            active = next;
            ver = step.version;
            for (size_t oi = 0; oi < step.output_count; ++oi) {
                if (out_outputs && out_total < max_outputs) {
                    out_outputs[out_total] = step.outputs[oi];
                }
                out_total++;
            }
        } else {
            all_ok = false;
        }
    }

    if (out_final_version) {
        *out_final_version = ver;
    }
    if (out_output_count) {
        *out_output_count = out_total;
    }
    if (out_all_committed) {
        *out_all_committed = all_ok;
    }
    return SIO_OK;
}

sio_status_t sio_static_set_field(
    sio_static_proposal_t *prop,
    uint8_t field_id,
    const void *value_bytes,
    size_t value_size) {
    if (!prop || !value_bytes || value_size == 0 || value_size > SIO_STATIC_MAX_PAYLOAD_BYTES) {
        if (prop) {
            sio_static_fail(prop, "invalid static write argument");
        }
        return SIO_ERR_INVALID_ARG;
    }
    if (prop->write_count >= SIO_STATIC_MAX_PROPOSED_WRITES) {
        sio_static_fail(prop, "static proposal write capacity exceeded");
        return SIO_ERR_OOM;
    }
    static_write_t *w = &prop->writes[prop->write_count++];
    w->field_id = field_id;
    w->size = value_size;
    memcpy(w->data, value_bytes, value_size);
    return SIO_OK;
}

sio_status_t sio_static_set_bool(sio_static_proposal_t *prop, uint8_t field_id, bool v) {
    return sio_static_set_field(prop, field_id, &v, sizeof(v));
}

sio_status_t sio_static_set_i32(sio_static_proposal_t *prop, uint8_t field_id, int32_t v) {
    return sio_static_set_field(prop, field_id, &v, sizeof(v));
}

sio_status_t sio_static_set_i64(sio_static_proposal_t *prop, uint8_t field_id, int64_t v) {
    return sio_static_set_field(prop, field_id, &v, sizeof(v));
}

sio_status_t sio_static_set_u64(sio_static_proposal_t *prop, uint8_t field_id, uint64_t v) {
    return sio_static_set_field(prop, field_id, &v, sizeof(v));
}

sio_status_t sio_static_set_f64(sio_static_proposal_t *prop, uint8_t field_id, double v) {
    return sio_static_set_field(prop, field_id, &v, sizeof(v));
}

sio_status_t sio_static_emit(
    sio_static_proposal_t *prop,
    uint32_t output_type,
    const void *payload,
    size_t payload_size) {
    if (!prop || (payload_size > 0 && !payload) || payload_size > SIO_STATIC_MAX_PAYLOAD_BYTES) {
        if (prop) {
            sio_static_fail(prop, "invalid static output argument");
        }
        return SIO_ERR_INVALID_ARG;
    }
    if (prop->output_count >= SIO_STATIC_MAX_OUTPUTS) {
        sio_static_fail(prop, "static proposal output capacity exceeded");
        return SIO_ERR_OOM;
    }
    static_output_item_t *out = &prop->outputs[prop->output_count++];
    memset(out, 0, sizeof(*out));
    out->type = output_type;
    out->payload_size = payload_size;
    if (payload_size > 0) {
        memcpy(out->payload, payload, payload_size);
    }
    return SIO_OK;
}

void sio_static_fail(sio_static_proposal_t *prop, const char *reason) {
    if (!prop) {
        return;
    }
    prop->failed = true;
    snprintf(prop->failure_reason, sizeof(prop->failure_reason), "%s", (reason && reason[0]) ? reason : "rejected");
}
