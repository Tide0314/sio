#include "internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Proposal implementation */
void sio_proposal_init(sio_proposal_t *prop) {
    memset(prop, 0, sizeof(*prop));
}

void sio_proposal_free(sio_proposal_t *prop) {
    if (!prop) {
        return;
    }
    for (size_t i = 0; i < prop->write_count; ++i) {
        free(prop->writes[i].key);
        sio_value_free(&prop->writes[i].value);
    }
    free(prop->writes);
    for (size_t i = 0; i < prop->output_count; ++i) {
        free(prop->outputs[i].type);
        sio_kv_map_free(&prop->outputs[i].payload);
    }
    free(prop->outputs);
    free(prop->failure_reason);
    memset(prop, 0, sizeof(*prop));
}

typedef struct sio_dispatch_frame {
    const sio_engine_t *engine;
    struct sio_dispatch_frame *prev;
} sio_dispatch_frame_t;

static _Thread_local sio_dispatch_frame_t *g_dispatch_stack = NULL;

static bool is_dispatching_engine(const sio_engine_t *engine) {
    for (const sio_dispatch_frame_t *f = g_dispatch_stack; f != NULL; f = f->prev) {
        if (f->engine == engine) {
            return true;
        }
    }
    return false;
}

static sio_status_t proposal_fail_oom(sio_proposal_t *prop) {
    sio_proposal_fail(prop, "out of memory staging proposal");
    return SIO_ERR_OOM;
}

sio_status_t sio_proposal_set(sio_proposal_t *prop, const char *key, const sio_value_t *value) {
    if (!prop || !key || key[0] == '\0' || !value) {
        return SIO_ERR_INVALID_ARG;
    }
    if (prop->write_count == prop->write_capacity) {
        const size_t new_cap = prop->write_capacity == 0 ? 8 : prop->write_capacity * 2;
        sio_proposed_write_t *arr =
            (sio_proposed_write_t *)realloc(prop->writes, new_cap * sizeof(sio_proposed_write_t));
        if (!arr) {
            return proposal_fail_oom(prop);
        }
        prop->writes = arr;
        prop->write_capacity = new_cap;
    }
    sio_proposed_write_t *w = &prop->writes[prop->write_count];
    w->op = SIO_WRITE_SET;
    w->key = sio_strdup(key);
    if (!w->key || sio_value_copy(&w->value, value) != SIO_OK) {
        free(w->key);
        return proposal_fail_oom(prop);
    }
    prop->write_count++;
    return SIO_OK;
}

sio_status_t sio_proposal_set_bool(sio_proposal_t *prop, const char *key, bool value) {
    const sio_value_t v = sio_value_bool(value);
    return sio_proposal_set(prop, key, &v);
}

sio_status_t sio_proposal_set_int(sio_proposal_t *prop, const char *key, int64_t value) {
    const sio_value_t v = sio_value_int(value);
    return sio_proposal_set(prop, key, &v);
}

sio_status_t sio_proposal_set_double(sio_proposal_t *prop, const char *key, double value) {
    const sio_value_t v = sio_value_double(value);
    return sio_proposal_set(prop, key, &v);
}

sio_status_t sio_proposal_set_string(sio_proposal_t *prop, const char *key, const char *value) {
    sio_value_t v = sio_value_string(value);
    if (!v.as.str_val) {
        return proposal_fail_oom(prop);
    }
    const sio_status_t st = sio_proposal_set(prop, key, &v);
    sio_value_free(&v);
    return st;
}

sio_status_t sio_proposal_set_null(sio_proposal_t *prop, const char *key) {
    const sio_value_t v = sio_value_null();
    return sio_proposal_set(prop, key, &v);
}

sio_status_t sio_proposal_erase(sio_proposal_t *prop, const char *key) {
    if (!prop || !key || key[0] == '\0') {
        return SIO_ERR_INVALID_ARG;
    }
    if (prop->write_count == prop->write_capacity) {
        const size_t new_cap = prop->write_capacity == 0 ? 8 : prop->write_capacity * 2;
        sio_proposed_write_t *arr =
            (sio_proposed_write_t *)realloc(prop->writes, new_cap * sizeof(sio_proposed_write_t));
        if (!arr) {
            return proposal_fail_oom(prop);
        }
        prop->writes = arr;
        prop->write_capacity = new_cap;
    }
    sio_proposed_write_t *w = &prop->writes[prop->write_count];
    w->op = SIO_WRITE_ERASE;
    w->key = sio_strdup(key);
    if (!w->key) {
        return proposal_fail_oom(prop);
    }
    w->value = sio_value_null();
    prop->write_count++;
    return SIO_OK;
}

sio_status_t sio_proposal_emit(
    sio_proposal_t *prop,
    const char *output_type,
    const sio_kv_map_t *payload_or_null) {
    if (!prop || !output_type || output_type[0] == '\0') {
        return SIO_ERR_INVALID_ARG;
    }
    if (prop->output_count == prop->output_capacity) {
        const size_t new_cap = prop->output_capacity == 0 ? 4 : prop->output_capacity * 2;
        sio_proposed_output_t *arr =
            (sio_proposed_output_t *)realloc(prop->outputs, new_cap * sizeof(sio_proposed_output_t));
        if (!arr) {
            return proposal_fail_oom(prop);
        }
        prop->outputs = arr;
        prop->output_capacity = new_cap;
    }
    sio_proposed_output_t *out = &prop->outputs[prop->output_count];
    out->type = sio_strdup(output_type);
    if (!out->type) {
        return proposal_fail_oom(prop);
    }
    if (payload_or_null) {
        if (sio_kv_map_clone(&out->payload, payload_or_null) != SIO_OK) {
            free(out->type);
            return proposal_fail_oom(prop);
        }
    } else {
        sio_kv_map_init(&out->payload);
    }
    prop->output_count++;
    return SIO_OK;
}

void sio_proposal_fail(sio_proposal_t *prop, const char *reason) {
    if (!prop) {
        return;
    }
    prop->failed = true;
    free(prop->failure_reason);
    prop->failure_reason = sio_strdup((reason && reason[0] != '\0') ? reason : "rule rejected evolution");
}

/* Compiled world DAG */
typedef struct {
    atomic_size_t ref_count;
    sio_conflict_policy_t conflict_policy;

    sio_owned_input_rule_t *input_rules;
    size_t input_rule_count;

    sio_owned_dependent_rule_t *dependent_rules_dag;
    size_t dependent_rule_count;

    sio_owned_invariant_t *invariants;
    size_t invariant_count;
} sio_compiled_world_t;

typedef struct sio_sink_subscription {
    uint64_t id;
    sio_output_sink_fn sink;
    void *user_data;
    atomic_size_t ref_count;
    bool active;
    bool in_callback;
    pthread_t callback_thread;
    pthread_cond_t done_cond;
} sio_sink_subscription_t;

static void sink_subscription_retain(sio_sink_subscription_t *sub) {
    atomic_fetch_add_explicit(&sub->ref_count, 1, memory_order_relaxed);
}

static void sink_subscription_release(sio_sink_subscription_t *sub) {
    if (!sub) {
        return;
    }
    if (atomic_fetch_sub_explicit(&sub->ref_count, 1, memory_order_acq_rel) == 1) {
        pthread_cond_destroy(&sub->done_cond);
        free(sub);
    }
}

struct sio_engine {
    pthread_mutex_t evolve_mutex;
    pthread_mutex_t snapshot_mutex;
    pthread_mutex_t config_mutex;
    pthread_mutex_t sinks_mutex;
    pthread_mutex_t dispatch_mutex;
    pthread_cond_t dispatch_cond;

    const sio_snapshot_t *published_snapshot;
    sio_world_config_t *active_config;
    sio_compiled_world_t *compiled_world;

    uint64_t next_sink_id;
    sio_sink_subscription_t **sinks;
    size_t sink_count;
    size_t sink_capacity;
    /* Commit tickets are assigned under evolve_mutex; dispatch is serialized
       in ticket order so slow sink callbacks do not hold evolve_mutex. */
    uint64_t next_dispatch_ticket;
    uint64_t dispatch_turn;
    /* Protected by config_mutex; bumped on every successful config install so
       optimistic mutators can retry without holding evolve_mutex while they
       clone/validate/compile. */
    uint64_t config_generation;
};

static sio_engine_t *as_mut_engine(const sio_engine_t *e) {
    return (sio_engine_t *)(uintptr_t)e;
}

static sio_compiled_world_t *compiled_world_retain(sio_compiled_world_t *w) {
    if (w) {
        atomic_fetch_add_explicit(&w->ref_count, 1, memory_order_relaxed);
    }
    return w;
}

static void compiled_world_release(sio_compiled_world_t *w) {
    if (!w) {
        return;
    }
    if (atomic_fetch_sub_explicit(&w->ref_count, 1, memory_order_acq_rel) == 1) {
        for (size_t i = 0; i < w->input_rule_count; ++i) {
            sio_owned_input_rule_free(&w->input_rules[i]);
        }
        free(w->input_rules);
        for (size_t i = 0; i < w->dependent_rule_count; ++i) {
            sio_owned_dependent_rule_free(&w->dependent_rules_dag[i]);
        }
        free(w->dependent_rules_dag);
        for (size_t i = 0; i < w->invariant_count; ++i) {
            sio_owned_invariant_free(&w->invariants[i]);
        }
        free(w->invariants);
        free(w);
    }
}

static bool find_cycle_dfs(
    size_t u,
    size_t n,
    const bool *adj,
    int *color,
    size_t *stack,
    size_t *stack_len,
    const sio_owned_dependent_rule_t *rules,
    char *out_msg,
    size_t out_cap) {
    color[u] = 1;
    stack[(*stack_len)++] = u;
    for (size_t v = 0; v < n; ++v) {
        if (!adj[u * n + v]) {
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
                    pos += (size_t)snprintf(out_msg + pos, out_cap - pos, " -> ");
                }
                pos += (size_t)snprintf(out_msg + pos, out_cap - pos, "%s", rules[stack[k]].id);
            }
            if (pos + 8 < out_cap) {
                snprintf(out_msg + pos, out_cap - pos, " -> %s", rules[v].id);
            }
            return true;
        }
        if (color[v] == 0) {
            if (find_cycle_dfs(v, n, adj, color, stack, stack_len, rules, out_msg, out_cap)) {
                return true;
            }
        }
    }
    (*stack_len)--;
    color[u] = 2;
    return false;
}

static sio_status_t compile_world_config(
    const sio_world_config_t *config,
    sio_compiled_world_t **out_world,
    sio_error_t *err) {
    *out_world = NULL;
    sio_compiled_world_t *cw = (sio_compiled_world_t *)calloc(1, sizeof(sio_compiled_world_t));
    if (!cw) {
        return SIO_ERR_OOM;
    }
    atomic_init(&cw->ref_count, 1);
    cw->conflict_policy = config->conflict_policy;

    sio_str_set_t seen_rule_ids;
    sio_str_set_init(&seen_rule_ids);

    if (config->input_rule_count > 0) {
        cw->input_rules =
            (sio_owned_input_rule_t *)calloc(config->input_rule_count, sizeof(sio_owned_input_rule_t));
        if (!cw->input_rules) {
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
    }
    for (size_t i = 0; i < config->input_rule_count; ++i) {
        const sio_owned_input_rule_t *r = &config->input_rules[i];
        if (sio_str_set_contains(&seen_rule_ids, r->id)) {
            sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule id: %s", r->id);
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_DUPLICATE_ID;
        }
        if (sio_str_set_add(&seen_rule_ids, r->id) != SIO_OK) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory tracking rule ids");
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
        if (sio_owned_input_rule_clone(&cw->input_rules[cw->input_rule_count], r) != SIO_OK) {
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
        cw->input_rule_count++;
    }

    const size_t n = config->dependent_rule_count;
    for (size_t i = 0; i < n; ++i) {
        const sio_owned_dependent_rule_t *r = &config->dependent_rules[i];
        if (sio_str_set_contains(&seen_rule_ids, r->id)) {
            sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate rule id: %s", r->id);
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_DUPLICATE_ID;
        }
        if (sio_str_set_add(&seen_rule_ids, r->id) != SIO_OK) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory tracking rule ids");
            sio_str_set_free(&seen_rule_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }

        for (size_t w = 0; w < r->writes.count; ++w) {
            if (sio_str_set_contains(&r->depends_on, r->writes.items[w])) {
                sio_error_set(
                    err,
                    SIO_ERR_CYCLE_DETECTED,
                    "Cyclic dependency detected: rule '%s' depends on and writes '%s'",
                    r->id,
                    r->writes.items[w]);
                sio_str_set_free(&seen_rule_ids);
                compiled_world_release(cw);
                return SIO_ERR_CYCLE_DETECTED;
            }
        }
    }
    sio_str_set_free(&seen_rule_ids);

    sio_str_set_t seen_inv_ids;
    sio_str_set_init(&seen_inv_ids);
    if (config->invariant_count > 0) {
        cw->invariants = (sio_owned_invariant_t *)calloc(config->invariant_count, sizeof(sio_owned_invariant_t));
        if (!cw->invariants) {
            sio_str_set_free(&seen_inv_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
    }
    for (size_t i = 0; i < config->invariant_count; ++i) {
        const sio_owned_invariant_t *inv = &config->invariants[i];
        if (sio_str_set_contains(&seen_inv_ids, inv->id)) {
            sio_error_set(err, SIO_ERR_DUPLICATE_ID, "Duplicate invariant id: %s", inv->id);
            sio_str_set_free(&seen_inv_ids);
            compiled_world_release(cw);
            return SIO_ERR_DUPLICATE_ID;
        }
        if (sio_str_set_add(&seen_inv_ids, inv->id) != SIO_OK) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory tracking invariant ids");
            sio_str_set_free(&seen_inv_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
        if (sio_owned_invariant_clone(&cw->invariants[cw->invariant_count], inv) != SIO_OK) {
            sio_str_set_free(&seen_inv_ids);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
        cw->invariant_count++;
    }
    sio_str_set_free(&seen_inv_ids);

    if (n == 0) {
        *out_world = cw;
        return SIO_OK;
    }

    /* Kahn's topological sort with deterministic lexicographic ID tie-breaking. */
    bool *adj = (bool *)calloc(n * n, sizeof(bool));
    size_t *in_deg = (size_t *)calloc(n, sizeof(size_t));
    bool *done = (bool *)calloc(n, sizeof(bool));
    cw->dependent_rules_dag = (sio_owned_dependent_rule_t *)calloc(n, sizeof(sio_owned_dependent_rule_t));
    if (!adj || !in_deg || !done || !cw->dependent_rules_dag) {
        free(adj);
        free(in_deg);
        free(done);
        compiled_world_release(cw);
        return SIO_ERR_OOM;
    }

    for (size_t i = 0; i < n; ++i) {
        const sio_owned_dependent_rule_t *ri = &config->dependent_rules[i];
        for (size_t w = 0; w < ri->writes.count; ++w) {
            const char *wkey = ri->writes.items[w];
            for (size_t j = 0; j < n; ++j) {
                if (sio_str_set_contains(&config->dependent_rules[j].depends_on, wkey)) {
                    if (!adj[i * n + j]) {
                        adj[i * n + j] = true;
                        in_deg[j]++;
                    }
                }
            }
        }
    }

    while (cw->dependent_rule_count < n) {
        size_t best = n;
        for (size_t i = 0; i < n; ++i) {
            if (!done[i] && in_deg[i] == 0) {
                if (best == n || strcmp(config->dependent_rules[i].id, config->dependent_rules[best].id) < 0) {
                    best = i;
                }
            }
        }
        if (best == n) {
            int *color = (int *)calloc(n, sizeof(int));
            size_t *stack = (size_t *)calloc(n, sizeof(size_t));
            size_t stack_len = 0;
            char cycle_buf[192] = "unknown cycle";
            if (color && stack) {
                for (size_t i = 0; i < n; ++i) {
                    if (!done[i] && color[i] == 0) {
                        if (find_cycle_dfs(
                                i, n, adj, color, stack, &stack_len, config->dependent_rules, cycle_buf, sizeof(cycle_buf))) {
                            break;
                        }
                    }
                }
            }
            free(color);
            free(stack);
            free(adj);
            free(in_deg);
            free(done);
            compiled_world_release(cw);
            sio_error_set(err, SIO_ERR_CYCLE_DETECTED, "Cyclic dependency detected: %s", cycle_buf);
            return SIO_ERR_CYCLE_DETECTED;
        }
        done[best] = true;
        if (sio_owned_dependent_rule_clone(
                &cw->dependent_rules_dag[cw->dependent_rule_count], &config->dependent_rules[best]) != SIO_OK) {
            free(adj);
            free(in_deg);
            free(done);
            compiled_world_release(cw);
            return SIO_ERR_OOM;
        }
        cw->dependent_rule_count++;
        for (size_t v = 0; v < n; ++v) {
            if (adj[best * n + v]) {
                in_deg[v]--;
            }
        }
    }

    free(adj);
    free(in_deg);
    free(done);
    *out_world = cw;
    return SIO_OK;
}

static sio_status_t seed_defaults(
    const sio_snapshot_t *base,
    const sio_world_config_t *config,
    uint64_t next_version,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    *out_snap = sio_snapshot_retain(base);
    if (!config || !config->has_default_state || config->default_state.count == 0) {
        return SIO_OK;
    }
    sio_snapshot_delta_t delta;
    sio_snapshot_delta_init(&delta);
    for (size_t i = 0; i < config->default_state.count; ++i) {
        if (!sio_snapshot_contains(base, config->default_state.items[i].key)) {
            if (sio_kv_map_set(
                    &delta.upserts, config->default_state.items[i].key, &config->default_state.items[i].value) !=
                SIO_OK) {
                sio_snapshot_delta_free(&delta);
                sio_snapshot_release(*out_snap);
                *out_snap = NULL;
                return SIO_ERR_OOM;
            }
        }
    }
    if (delta.upserts.count == 0) {
        sio_snapshot_delta_free(&delta);
        return SIO_OK;
    }
    const sio_snapshot_t *seeded = NULL;
    const sio_status_t st = sio_snapshot_derive(base, &delta, next_version, &seeded, err);
    sio_snapshot_delta_free(&delta);
    sio_snapshot_release(*out_snap);
    *out_snap = (st == SIO_OK) ? seeded : NULL;
    return st;
}

sio_engine_t *sio_engine_create(
    const sio_snapshot_t *initial_snapshot_or_null,
    const sio_world_config_t *config_or_null,
    sio_error_t *err) {
    sio_error_clear(err);
    sio_engine_t *eng = (sio_engine_t *)calloc(1, sizeof(sio_engine_t));
    if (!eng) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating sio_engine");
        return NULL;
    }
    pthread_mutex_init(&eng->evolve_mutex, NULL);
    pthread_mutex_init(&eng->snapshot_mutex, NULL);
    pthread_mutex_init(&eng->config_mutex, NULL);
    pthread_mutex_init(&eng->sinks_mutex, NULL);
    pthread_mutex_init(&eng->dispatch_mutex, NULL);
    pthread_cond_init(&eng->dispatch_cond, NULL);
    eng->next_sink_id = 1;

    eng->active_config =
        config_or_null ? sio_world_config_clone(config_or_null) : sio_world_config_create();
    if (!eng->active_config) {
        sio_engine_destroy((sio_engine_t *)eng);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning world config");
        return NULL;
    }

    if (compile_world_config(eng->active_config, &eng->compiled_world, err) != SIO_OK) {
        sio_engine_destroy((sio_engine_t *)eng);
        return NULL;
    }

    const sio_snapshot_t *base = NULL;
    if (initial_snapshot_or_null) {
        base = sio_snapshot_retain(initial_snapshot_or_null);
    } else if (sio_snapshot_create(NULL, 0, &base, err) != SIO_OK) {
        sio_engine_destroy((sio_engine_t *)eng);
        return NULL;
    }

    if (seed_defaults(base, eng->active_config, sio_snapshot_version(base), &eng->published_snapshot, err) != SIO_OK) {
        sio_snapshot_release(base);
        sio_engine_destroy((sio_engine_t *)eng);
        return NULL;
    }
    sio_snapshot_release(base);
    return (sio_engine_t *)eng;
}

sio_engine_t *sio_engine_create_from_state(
    const sio_kv_map_t *initial_state,
    const sio_world_config_t *config_or_null,
    sio_error_t *err) {
    const sio_snapshot_t *snap = NULL;
    if (sio_snapshot_create(initial_state, 0, &snap, err) != SIO_OK) {
        return NULL;
    }
    sio_engine_t *eng = sio_engine_create(snap, config_or_null, err);
    sio_snapshot_release(snap);
    return eng;
}

void sio_engine_destroy(sio_engine_t *engine) {
    if (!engine) {
        return;
    }
    sio_engine_t *eng = engine;
    sio_snapshot_release(eng->published_snapshot);
    sio_world_config_destroy(eng->active_config);
    compiled_world_release(eng->compiled_world);
    for (size_t i = 0; i < eng->sink_count; ++i) {
        sink_subscription_release(eng->sinks[i]);
    }
    free(eng->sinks);
    pthread_mutex_destroy(&eng->evolve_mutex);
    pthread_mutex_destroy(&eng->snapshot_mutex);
    pthread_mutex_destroy(&eng->config_mutex);
    pthread_mutex_destroy(&eng->sinks_mutex);
    pthread_cond_destroy(&eng->dispatch_cond);
    pthread_mutex_destroy(&eng->dispatch_mutex);
    free(eng);
}

const sio_snapshot_t *sio_engine_snapshot(const sio_engine_t *engine) {
    if (!engine) {
        return NULL;
    }
    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->snapshot_mutex);
    const sio_snapshot_t *snap = sio_snapshot_retain(eng->published_snapshot);
    pthread_mutex_unlock(&eng->snapshot_mutex);
    return snap;
}

sio_conflict_policy_t sio_engine_conflict_policy(const sio_engine_t *engine) {
    if (!engine) {
        return SIO_CONFLICT_VALUE_MISMATCH;
    }
    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->config_mutex);
    const sio_conflict_policy_t p = eng->compiled_world->conflict_policy;
    pthread_mutex_unlock(&eng->config_mutex);
    return p;
}

size_t sio_engine_input_rule_count(const sio_engine_t *engine) {
    if (!engine) {
        return 0;
    }
    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->config_mutex);
    const size_t c = eng->compiled_world->input_rule_count;
    pthread_mutex_unlock(&eng->config_mutex);
    return c;
}

size_t sio_engine_dependent_rule_count(const sio_engine_t *engine) {
    if (!engine) {
        return 0;
    }
    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->config_mutex);
    const size_t c = eng->compiled_world->dependent_rule_count;
    pthread_mutex_unlock(&eng->config_mutex);
    return c;
}

static void cfg_digest_bytes(uint64_t *h1, uint64_t *h2, const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        *h1 ^= bytes[i];
        *h1 *= 1099511628211ULL;
        *h2 ^= (uint64_t)(uint8_t)(bytes[i] ^ 0xA5U);
        *h2 *= 1099511628211ULL;
    }
}

static void cfg_digest_u64(uint64_t *h1, uint64_t *h2, uint64_t value) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = (uint8_t)((value >> (8 * i)) & 0xFFU);
    }
    cfg_digest_bytes(h1, h2, bytes, sizeof(bytes));
}

static void cfg_digest_str(uint64_t *h1, uint64_t *h2, const char *value) {
    const char *text = value ? value : "";
    const size_t len = strlen(text);
    cfg_digest_u64(h1, h2, (uint64_t)len);
    if (len > 0) {
        cfg_digest_bytes(h1, h2, text, len);
    }
}

static void cfg_digest_value(uint64_t *h1, uint64_t *h2, const sio_value_t *value) {
    cfg_digest_u64(h1, h2, (uint64_t)value->kind);
    switch (value->kind) {
        case SIO_VAL_BOOL:
            cfg_digest_u64(h1, h2, value->as.bool_val ? 1U : 0U);
            break;
        case SIO_VAL_INT:
            cfg_digest_u64(h1, h2, (uint64_t)value->as.int_val);
            break;
        case SIO_VAL_DOUBLE: {
            double normalized = (value->as.double_val == 0.0) ? 0.0 : value->as.double_val;
            uint64_t bits = 0;
            memcpy(&bits, &normalized, sizeof(bits));
            cfg_digest_u64(h1, h2, bits);
            break;
        }
        case SIO_VAL_STRING:
            cfg_digest_str(h1, h2, value->as.str_val);
            break;
        case SIO_VAL_NULL:
        default:
            break;
    }
}

static void cfg_digest_user_data(
    uint64_t *h1,
    uint64_t *h2,
    const void *user_data,
    sio_user_data_digest_fn digest_fn) {
    if (digest_fn && user_data) {
        char semantic[33] = {0};
        digest_fn(user_data, semantic);
        semantic[32] = '\0';
        cfg_digest_u64(h1, h2, 1U);
        cfg_digest_str(h1, h2, semantic);
    } else {
        cfg_digest_u64(h1, h2, 0U);
    }
}

void sio_engine_config_digest(const sio_engine_t *engine, char out_hex[33]) {
    if (!out_hex) {
        return;
    }
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    cfg_digest_str(&h1, &h2, "sio.config.v1");
    if (!engine) {
        cfg_digest_u64(&h1, &h2, 0);
    } else {
        sio_engine_t *eng = as_mut_engine(engine);
        pthread_mutex_lock(&eng->config_mutex);
        const sio_compiled_world_t *cw = eng->compiled_world;
        const sio_world_config_t *cfg = eng->active_config;

        cfg_digest_u64(&h1, &h2, (uint64_t)cw->conflict_policy);
        cfg_digest_u64(&h1, &h2, (cfg && cfg->has_default_state) ? 1U : 0U);
        if (cfg && cfg->has_default_state) {
            cfg_digest_u64(&h1, &h2, (uint64_t)cfg->default_state.count);
            for (size_t i = 0; i < cfg->default_state.count; ++i) {
                cfg_digest_str(&h1, &h2, cfg->default_state.items[i].key);
                cfg_digest_value(&h1, &h2, &cfg->default_state.items[i].value);
            }
        }

        cfg_digest_u64(&h1, &h2, (uint64_t)cw->input_rule_count);
        for (size_t i = 0; i < cw->input_rule_count; ++i) {
            const sio_owned_input_rule_t *r = &cw->input_rules[i];
            cfg_digest_str(&h1, &h2, r->id);
            cfg_digest_u64(&h1, &h2, r->enabled ? 1U : 0U);
            cfg_digest_u64(&h1, &h2, (uint64_t)r->trigger_inputs.count);
            for (size_t j = 0; j < r->trigger_inputs.count; ++j) {
                cfg_digest_str(&h1, &h2, r->trigger_inputs.items[j]);
            }
            cfg_digest_u64(&h1, &h2, (uint64_t)r->writes.count);
            for (size_t j = 0; j < r->writes.count; ++j) {
                cfg_digest_str(&h1, &h2, r->writes.items[j]);
            }
            cfg_digest_user_data(&h1, &h2, r->user_data, r->digest_user_data);
        }

        cfg_digest_u64(&h1, &h2, (uint64_t)cw->dependent_rule_count);
        for (size_t i = 0; i < cw->dependent_rule_count; ++i) {
            const sio_owned_dependent_rule_t *r = &cw->dependent_rules_dag[i];
            cfg_digest_str(&h1, &h2, r->id);
            cfg_digest_u64(&h1, &h2, r->enabled ? 1U : 0U);
            cfg_digest_u64(&h1, &h2, (uint64_t)r->depends_on.count);
            for (size_t j = 0; j < r->depends_on.count; ++j) {
                cfg_digest_str(&h1, &h2, r->depends_on.items[j]);
            }
            cfg_digest_u64(&h1, &h2, (uint64_t)r->writes.count);
            for (size_t j = 0; j < r->writes.count; ++j) {
                cfg_digest_str(&h1, &h2, r->writes.items[j]);
            }
            cfg_digest_user_data(&h1, &h2, r->user_data, r->digest_user_data);
        }

        cfg_digest_u64(&h1, &h2, (uint64_t)cw->invariant_count);
        for (size_t i = 0; i < cw->invariant_count; ++i) {
            cfg_digest_str(&h1, &h2, cw->invariants[i].id);
            cfg_digest_user_data(
                &h1, &h2, cw->invariants[i].user_data, cw->invariants[i].digest_user_data);
        }
        pthread_mutex_unlock(&eng->config_mutex);
    }
    snprintf(out_hex, 33, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
}

sio_status_t sio_engine_get_dependent_rule_order(
    const sio_engine_t *engine,
    char ***out_ids,
    size_t *out_count) {
    if (!engine || !out_ids || !out_count) {
        return SIO_ERR_INVALID_ARG;
    }
    *out_ids = NULL;
    *out_count = 0;

    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->config_mutex);
    const size_t n = eng->compiled_world->dependent_rule_count;
    if (n == 0) {
        pthread_mutex_unlock(&eng->config_mutex);
        return SIO_OK;
    }
    char **arr = (char **)calloc(n, sizeof(char *));
    if (!arr) {
        pthread_mutex_unlock(&eng->config_mutex);
        return SIO_ERR_OOM;
    }
    for (size_t i = 0; i < n; ++i) {
        arr[i] = sio_strdup(eng->compiled_world->dependent_rules_dag[i].id);
        if (!arr[i]) {
            sio_free_string_array(arr, i);
            pthread_mutex_unlock(&eng->config_mutex);
            return SIO_ERR_OOM;
        }
    }
    pthread_mutex_unlock(&eng->config_mutex);
    *out_ids = arr;
    *out_count = n;
    return SIO_OK;
}

typedef sio_status_t (*sio_config_edit_fn)(sio_world_config_t *cfg, const void *arg, sio_error_t *err);

/* Clone/apply/compile a candidate without holding evolve_mutex, then install it
   only if no other config edit/reconfigure won the race. This keeps cycle
   detection and config cloning (apart from the initial snapshot copy) off the
   evolution critical path. */
static sio_status_t apply_config_edit(
    sio_engine_t *eng,
    sio_config_edit_fn edit,
    const void *arg,
    sio_error_t *err) {
    for (unsigned attempt = 0; attempt < 64U; ++attempt) {
        pthread_mutex_lock(&eng->config_mutex);
        const uint64_t generation = eng->config_generation;
        sio_world_config_t *next_cfg = sio_world_config_clone(eng->active_config);
        pthread_mutex_unlock(&eng->config_mutex);
        if (!next_cfg) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning world config");
            return SIO_ERR_OOM;
        }
        sio_status_t st = edit(next_cfg, arg, err);
        if (st != SIO_OK) {
            sio_world_config_destroy(next_cfg);
            return st;
        }
        sio_compiled_world_t *next_cw = NULL;
        st = compile_world_config(next_cfg, &next_cw, err);
        if (st != SIO_OK) {
            sio_world_config_destroy(next_cfg);
            return st;
        }
        pthread_mutex_lock(&eng->evolve_mutex);
        pthread_mutex_lock(&eng->config_mutex);
        if (eng->config_generation != generation) {
            pthread_mutex_unlock(&eng->config_mutex);
            pthread_mutex_unlock(&eng->evolve_mutex);
            sio_world_config_destroy(next_cfg);
            compiled_world_release(next_cw);
            continue;
        }
        sio_world_config_t *old_cfg = eng->active_config;
        sio_compiled_world_t *old_cw = eng->compiled_world;
        eng->active_config = next_cfg;
        eng->compiled_world = next_cw;
        eng->config_generation++;
        pthread_mutex_unlock(&eng->config_mutex);
        pthread_mutex_unlock(&eng->evolve_mutex);
        sio_world_config_destroy(old_cfg);
        compiled_world_release(old_cw);
        return SIO_OK;
    }
    sio_error_set(err, SIO_ERR_CONFLICT,
                  "Concurrent configuration updates prevented applying the edit after 64 attempts");
    return SIO_ERR_CONFLICT;
}

typedef struct {
    const sio_input_rule_desc_t *desc;
} edit_input_rule_arg_t;

static sio_status_t edit_add_input_rule(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    const edit_input_rule_arg_t *a = (const edit_input_rule_arg_t *)arg;
    return sio_world_config_add_input_rule(cfg, a->desc, err);
}

typedef struct {
    const sio_dependent_rule_desc_t *desc;
} edit_dependent_rule_arg_t;

static sio_status_t edit_add_dependent_rule(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    const edit_dependent_rule_arg_t *a = (const edit_dependent_rule_arg_t *)arg;
    return sio_world_config_add_dependent_rule(cfg, a->desc, err);
}

typedef struct {
    const sio_invariant_desc_t *desc;
} edit_invariant_arg_t;

static sio_status_t edit_add_invariant(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    const edit_invariant_arg_t *a = (const edit_invariant_arg_t *)arg;
    return sio_world_config_add_invariant(cfg, a->desc, err);
}

typedef struct {
    const char *rule_id;
} edit_rule_id_arg_t;

static sio_status_t edit_remove_rule(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    const char *rule_id = ((const edit_rule_id_arg_t *)arg)->rule_id;
    bool found = false;
    for (size_t i = 0; i < cfg->input_rule_count;) {
        if (strcmp(cfg->input_rules[i].id, rule_id) == 0) {
            sio_owned_input_rule_free(&cfg->input_rules[i]);
            if (i + 1 < cfg->input_rule_count) {
                memmove(
                    &cfg->input_rules[i],
                    &cfg->input_rules[i + 1],
                    (cfg->input_rule_count - i - 1) * sizeof(sio_owned_input_rule_t));
            }
            cfg->input_rule_count--;
            found = true;
        } else {
            ++i;
        }
    }
    for (size_t i = 0; i < cfg->dependent_rule_count;) {
        if (strcmp(cfg->dependent_rules[i].id, rule_id) == 0) {
            sio_owned_dependent_rule_free(&cfg->dependent_rules[i]);
            if (i + 1 < cfg->dependent_rule_count) {
                memmove(
                    &cfg->dependent_rules[i],
                    &cfg->dependent_rules[i + 1],
                    (cfg->dependent_rule_count - i - 1) * sizeof(sio_owned_dependent_rule_t));
            }
            cfg->dependent_rule_count--;
            found = true;
        } else {
            ++i;
        }
    }
    if (!found) {
        sio_error_set(err, SIO_ERR_NOT_FOUND, "Unknown rule: %s", rule_id);
        return SIO_ERR_NOT_FOUND;
    }
    return SIO_OK;
}

typedef struct {
    const char *rule_id;
    bool enabled;
} edit_enabled_arg_t;

static sio_status_t edit_set_rule_enabled(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    const edit_enabled_arg_t *a = (const edit_enabled_arg_t *)arg;
    bool found = false;
    for (size_t i = 0; i < cfg->input_rule_count; ++i) {
        if (strcmp(cfg->input_rules[i].id, a->rule_id) == 0) {
            cfg->input_rules[i].enabled = a->enabled;
            found = true;
        }
    }
    for (size_t i = 0; i < cfg->dependent_rule_count; ++i) {
        if (strcmp(cfg->dependent_rules[i].id, a->rule_id) == 0) {
            cfg->dependent_rules[i].enabled = a->enabled;
            found = true;
        }
    }
    if (!found) {
        sio_error_set(err, SIO_ERR_NOT_FOUND, "Unknown rule: %s", a->rule_id);
        return SIO_ERR_NOT_FOUND;
    }
    return SIO_OK;
}

typedef struct {
    sio_conflict_policy_t policy;
} edit_policy_arg_t;

static sio_status_t edit_set_conflict_policy(sio_world_config_t *cfg, const void *arg, sio_error_t *err) {
    (void)err;
    sio_world_config_set_conflict_policy(cfg, ((const edit_policy_arg_t *)arg)->policy);
    return SIO_OK;
}

sio_status_t sio_engine_add_input_rule(
    sio_engine_t *engine,
    const sio_input_rule_desc_t *desc,
    sio_error_t *err) {
    if (!engine) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot mutate engine rules synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    edit_input_rule_arg_t arg = {.desc = desc};
    return apply_config_edit(engine, edit_add_input_rule, &arg, err);
}

sio_status_t sio_engine_add_dependent_rule(
    sio_engine_t *engine,
    const sio_dependent_rule_desc_t *desc,
    sio_error_t *err) {
    if (!engine) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot mutate engine rules synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    edit_dependent_rule_arg_t arg = {.desc = desc};
    return apply_config_edit(engine, edit_add_dependent_rule, &arg, err);
}

sio_status_t sio_engine_add_invariant(
    sio_engine_t *engine,
    const sio_invariant_desc_t *desc,
    sio_error_t *err) {
    if (!engine) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot add invariant synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    edit_invariant_arg_t arg = {.desc = desc};
    return apply_config_edit(engine, edit_add_invariant, &arg, err);
}

void sio_engine_set_conflict_policy(sio_engine_t *engine, sio_conflict_policy_t policy) {
    if (!engine || is_dispatching_engine(engine)) {
        return;
    }
    edit_policy_arg_t arg = {.policy = policy};
    sio_error_t err = {0};
    (void)apply_config_edit(engine, edit_set_conflict_policy, &arg, &err);
}

sio_status_t sio_engine_remove_rule(sio_engine_t *engine, const char *rule_id, sio_error_t *err) {
    if (!engine || !rule_id) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot remove rule synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    edit_rule_id_arg_t arg = {.rule_id = rule_id};
    return apply_config_edit(engine, edit_remove_rule, &arg, err);
}

sio_status_t sio_engine_set_rule_enabled(
    sio_engine_t *engine,
    const char *rule_id,
    bool enabled,
    sio_error_t *err) {
    if (!engine || !rule_id) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot toggle rule synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    edit_enabled_arg_t arg = {.rule_id = rule_id, .enabled = enabled};
    return apply_config_edit(engine, edit_set_rule_enabled, &arg, err);
}

sio_status_t sio_engine_reconfigure(
    sio_engine_t *engine,
    const sio_world_config_t *new_config,
    sio_error_t *err) {
    if (!engine || !new_config) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        sio_error_set(err, SIO_ERR_REENTRANT, "Cannot reconfigure engine synchronously inside an active engine callback");
        return SIO_ERR_REENTRANT;
    }
    /* Cloning and validating the candidate config/DAG is independent of the
       live engine. Do the expensive work before taking evolve_mutex so
       concurrent evolution and sink dispatch are not blocked by compilation;
       only publication of the already-validated candidate is serialized. */
    sio_world_config_t *next_cfg = sio_world_config_clone(new_config);
    if (!next_cfg) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning world config for reconfigure");
        return SIO_ERR_OOM;
    }
    sio_compiled_world_t *next_cw = NULL;
    sio_status_t st = compile_world_config(next_cfg, &next_cw, err);
    if (st != SIO_OK) {
        sio_world_config_destroy(next_cfg);
        return st;
    }

    sio_engine_t *eng = engine;
    pthread_mutex_lock(&eng->evolve_mutex);

    pthread_mutex_lock(&eng->snapshot_mutex);
    const sio_snapshot_t *cur = sio_snapshot_retain(eng->published_snapshot);
    pthread_mutex_unlock(&eng->snapshot_mutex);

    const sio_snapshot_t *seeded = NULL;
    const uint64_t cur_version = sio_snapshot_version(cur);
    if (cur_version == UINT64_MAX) {
        sio_error_set(err, SIO_ERR_VERSION_EXHAUSTED, "Snapshot version exhausted during reconfigure");
        sio_snapshot_release(cur);
        sio_world_config_destroy(next_cfg);
        compiled_world_release(next_cw);
        pthread_mutex_unlock(&eng->evolve_mutex);
        return SIO_ERR_VERSION_EXHAUSTED;
    }
    st = seed_defaults(cur, next_cfg, cur_version + 1, &seeded, err);
    sio_snapshot_release(cur);
    if (st != SIO_OK) {
        sio_world_config_destroy(next_cfg);
        compiled_world_release(next_cw);
        pthread_mutex_unlock(&eng->evolve_mutex);
        return st;
    }

    /* Publish snapshot and active config in one lock region (snapshot_mutex ->
       config_mutex) so read-only queries cannot observe a new snapshot paired
       with the old config digest/rule set. No other path takes config_mutex
       then snapshot_mutex, so this order is acyclic. */
    pthread_mutex_lock(&eng->snapshot_mutex);
    pthread_mutex_lock(&eng->config_mutex);
    const sio_snapshot_t *old_snap = eng->published_snapshot;
    eng->published_snapshot = seeded;
    sio_world_config_t *old_cfg = eng->active_config;
    sio_compiled_world_t *old_cw = eng->compiled_world;
    eng->active_config = next_cfg;
    eng->compiled_world = next_cw;
    eng->config_generation++;
    pthread_mutex_unlock(&eng->config_mutex);
    pthread_mutex_unlock(&eng->snapshot_mutex);
    sio_snapshot_release(old_snap);
    sio_world_config_destroy(old_cfg);
    compiled_world_release(old_cw);

    pthread_mutex_unlock(&eng->evolve_mutex);
    return SIO_OK;
}

sio_status_t sio_engine_reconfigure_from_json_string(
    sio_engine_t *engine,
    const char *json_text,
    const sio_rule_registry_t *registry_or_null,
    sio_error_t *err) {
    sio_world_config_t *cfg = NULL;
    sio_status_t st = sio_world_config_from_json_string(json_text, registry_or_null, &cfg, err);
    if (st != SIO_OK) {
        return st;
    }
    st = sio_engine_reconfigure(engine, cfg, err);
    sio_world_config_destroy(cfg);
    return st;
}

uint64_t sio_engine_add_output_sink(sio_engine_t *engine, sio_output_sink_fn sink, void *user_data) {
    if (!engine || !sink) {
        return 0;
    }
    sio_engine_t *eng = engine;
    sio_sink_subscription_t *sub = (sio_sink_subscription_t *)calloc(1, sizeof(*sub));
    if (!sub) {
        return 0;
    }
    atomic_init(&sub->ref_count, 1);
    sub->sink = sink;
    sub->user_data = user_data;
    sub->active = true;
    if (pthread_cond_init(&sub->done_cond, NULL) != 0) {
        free(sub);
        return 0;
    }

    pthread_mutex_lock(&eng->sinks_mutex);
    if (eng->sink_count == eng->sink_capacity) {
        const size_t new_cap = eng->sink_capacity == 0 ? 4 : eng->sink_capacity * 2;
        sio_sink_subscription_t **arr = (sio_sink_subscription_t **)realloc(
            eng->sinks, new_cap * sizeof(sio_sink_subscription_t *));
        if (!arr) {
            pthread_mutex_unlock(&eng->sinks_mutex);
            pthread_cond_destroy(&sub->done_cond);
            free(sub);
            return 0;
        }
        eng->sinks = arr;
        eng->sink_capacity = new_cap;
    }
    const uint64_t id = eng->next_sink_id++;
    sub->id = id;
    eng->sinks[eng->sink_count++] = sub;
    pthread_mutex_unlock(&eng->sinks_mutex);
    return id;
}

void sio_engine_remove_output_sink(sio_engine_t *engine, uint64_t sink_id) {
    if (!engine || sink_id == 0) {
        return;
    }
    sio_engine_t *eng = engine;
    pthread_mutex_lock(&eng->sinks_mutex);
    for (size_t i = 0; i < eng->sink_count; ++i) {
        if (eng->sinks[i]->id == sink_id) {
            sio_sink_subscription_t *sub = eng->sinks[i];
            sub->active = false;
            if (i + 1 < eng->sink_count) {
                memmove(
                    &eng->sinks[i],
                    &eng->sinks[i + 1],
                    (eng->sink_count - i - 1) * sizeof(sio_sink_subscription_t *));
            }
            eng->sink_count--;
            const bool self_removal =
                sub->in_callback && pthread_equal(sub->callback_thread, pthread_self());
            if (!self_removal) {
                while (sub->in_callback) {
                    pthread_cond_wait(&sub->done_cond, &eng->sinks_mutex);
                }
            }
            pthread_mutex_unlock(&eng->sinks_mutex);
            /* Drop the engine registry reference. In-flight dispatch holds
               its own reference, so the subscription object itself stays
               alive; its user_data is now safe to release for non-self
               removal, and for self-removal after the current callback
               returns no further callback will observe it. */
            sink_subscription_release(sub);
            return;
        }
    }
    pthread_mutex_unlock(&eng->sinks_mutex);
}

/* ProposalLedger for Steps 2..5 */
typedef struct {
    char *key;
    char *rule_id;
    sio_write_op_t op;
    sio_value_t value;
} recorded_proposal_t;

typedef struct {
    recorded_proposal_t *items;
    size_t count;
    size_t capacity;
} proposal_ledger_t;

static void ledger_free(proposal_ledger_t *l) {
    for (size_t i = 0; i < l->count; ++i) {
        free(l->items[i].key);
        free(l->items[i].rule_id);
        sio_value_free(&l->items[i].value);
    }
    free(l->items);
    memset(l, 0, sizeof(*l));
}

static sio_status_t ledger_push(
    proposal_ledger_t *l,
    const char *key,
    const char *rule_id,
    sio_write_op_t op,
    const sio_value_t *value) {
    if (l->count == l->capacity) {
        const size_t new_cap = l->capacity == 0 ? 16 : l->capacity * 2;
        recorded_proposal_t *arr =
            (recorded_proposal_t *)realloc(l->items, new_cap * sizeof(recorded_proposal_t));
        if (!arr) {
            return SIO_ERR_OOM;
        }
        l->items = arr;
        l->capacity = new_cap;
    }
    recorded_proposal_t *rec = &l->items[l->count];
    rec->key = sio_strdup(key);
    rec->rule_id = sio_strdup(rule_id);
    rec->op = op;
    if (!rec->key || !rec->rule_id || sio_value_copy(&rec->value, value) != SIO_OK) {
        free(rec->key);
        free(rec->rule_id);
        return SIO_ERR_OOM;
    }
    l->count++;
    return SIO_OK;
}

static sio_status_t ledger_upsert(
    proposal_ledger_t *l,
    const char *key,
    const char *rule_id,
    sio_write_op_t op,
    const sio_value_t *value) {
    /* A rule's repeated write to one key is one effective proposal (its last
       write), matching the staging/last-write-wins semantics. Keeping every
       intermediate write in the ledger made another rule's matching final
       value look like a conflict. */
    for (size_t i = 0; i < l->count; ++i) {
        if (strcmp(l->items[i].key, key) == 0 && strcmp(l->items[i].rule_id, rule_id) == 0) {
            sio_value_t copy;
            if (sio_value_copy(&copy, value) != SIO_OK) {
                return SIO_ERR_OOM;
            }
            sio_value_free(&l->items[i].value);
            l->items[i].op = op;
            l->items[i].value = copy;
            return SIO_OK;
        }
    }
    return ledger_push(l, key, rule_id, op, value);
}

static sio_status_t push_conflict(
    sio_evolution_result_t *res,
    const char *key,
    const recorded_proposal_t *prev,
    const char *rule_id,
    sio_write_op_t op,
    const sio_value_t *value) {
    sio_rule_conflict_t *arr = (sio_rule_conflict_t *)realloc(
        res->conflicts, (res->conflict_count + 1) * sizeof(sio_rule_conflict_t));
    if (!arr) {
        return SIO_ERR_OOM;
    }
    res->conflicts = arr;
    sio_rule_conflict_t *c = &res->conflicts[res->conflict_count];
    memset(c, 0, sizeof(*c));
    c->key = sio_strdup(key);
    c->first_rule_id = sio_strdup(prev->rule_id);
    c->first_is_erase = (prev->op == SIO_WRITE_ERASE);
    sio_value_copy(&c->first_value, &prev->value);
    c->second_rule_id = sio_strdup(rule_id);
    c->second_is_erase = (op == SIO_WRITE_ERASE);
    sio_value_copy(&c->second_value, value);

    char b1[64], b2[64];
    if (c->first_is_erase) {
        snprintf(b1, sizeof(b1), "<erase>");
    } else {
        sio_value_format(&prev->value, b1, sizeof(b1));
    }
    if (c->second_is_erase) {
        snprintf(b2, sizeof(b2), "<erase>");
    } else {
        sio_value_format(value, b2, sizeof(b2));
    }
    char msg[256];
    snprintf(
        msg,
        sizeof(msg),
        "Conflict on key '%s': rule '%s' proposed %s, rule '%s' proposed %s",
        key,
        prev->rule_id,
        b1,
        rule_id,
        b2);
    c->message = sio_strdup(msg);
    res->conflict_count++;
    return SIO_OK;
}

static sio_status_t append_output(
    sio_output_t **arr,
    size_t *count,
    size_t *cap,
    const sio_output_t *item) {
    if (*count == *cap) {
        const size_t new_cap = *cap == 0 ? 4 : (*cap) * 2;
        sio_output_t *next = (sio_output_t *)realloc(*arr, new_cap * sizeof(sio_output_t));
        if (!next) {
            return SIO_ERR_OOM;
        }
        *arr = next;
        *cap = new_cap;
    }
    const sio_status_t st = sio_output_copy(&(*arr)[*count], item);
    if (st != SIO_OK) {
        return st;
    }
    (*count)++;
    return SIO_OK;
}

static sio_status_t run_evolution_step(
    const sio_snapshot_t *current,
    const sio_compiled_world_t *world,
    const sio_input_t *input,
    sio_evolution_result_t *res) {
    memset(res, 0, sizeof(*res));
    res->snapshot = sio_snapshot_retain(current);

    if (!input || !input->type || input->type[0] == '\0') {
        sio_error_set(&res->error, SIO_ERR_INVALID_ARG, "WorldInput type cannot be empty");
        return SIO_ERR_INVALID_ARG;
    }

    if (sio_snapshot_version(current) == UINT64_MAX) {
        sio_error_set(&res->error, SIO_ERR_VERSION_EXHAUSTED, "Snapshot version space exhausted");
        return SIO_ERR_VERSION_EXHAUSTED;
    }
    const uint64_t candidate_version = sio_snapshot_version(current) + 1;

    proposal_ledger_t ledger = {0};
    sio_str_set_t conflicted_keys;
    sio_kv_map_t staged_upserts;
    sio_str_set_t staged_removals;
    sio_str_set_t dirty_keys;
    sio_str_list_t triggered_list;
    sio_output_t *staged_outputs = NULL;
    size_t staged_output_count = 0;
    size_t staged_output_cap = 0;
    sio_proposal_t prop;
    sio_proposal_init(&prop);

    sio_str_set_init(&conflicted_keys);
    sio_kv_map_init(&staged_upserts);
    sio_str_set_init(&staged_removals);
    sio_str_set_init(&dirty_keys);
    sio_str_list_init(&triggered_list);

    sio_status_t final_status = SIO_OK;

    /* Helper macro/block style cleanup via goto abort_step */
    #define ABORT_STEP(code_val, ...)                                   \
        do {                                                            \
            sio_error_set(&res->error, (code_val), __VA_ARGS__);        \
            final_status = (code_val);                                  \
            goto cleanup;                                               \
        } while (0)

    /* Process proposal helper inline loop */
    #define PROCESS_PROPOSAL(rule_id_str, prop_ptr, is_dep_bool, decl_writes_ptr)                      \
        do {                                                                                           \
            if ((prop_ptr)->failed) {                                                                  \
                ABORT_STEP(                                                                            \
                    SIO_ERR_RULE_FAILED,                                                               \
                    "Rule '%s' failed: %s",                                                            \
                    (rule_id_str),                                                                     \
                    (prop_ptr)->failure_reason ? (prop_ptr)->failure_reason : "rejected");             \
            }                                                                                          \
            for (size_t wi = 0; wi < (prop_ptr)->write_count; ++wi) {                                  \
                const sio_proposed_write_t *w = &(prop_ptr)->writes[wi];                               \
                if ((is_dep_bool) || (decl_writes_ptr)->count > 0) {                                   \
                    if (!sio_str_set_contains((decl_writes_ptr), w->key)) {                            \
                        ABORT_STEP(                                                                    \
                            SIO_ERR_UNDECLARED_WRITE,                                                  \
                            "Rule '%s' attempted undeclared write to key '%s'",                        \
                            (rule_id_str),                                                             \
                            w->key);                                                                   \
                    }                                                                                  \
                }                                                                                      \
                /* A rule's repeated writes to one key are one effective proposal:  */                  \
                /* only its final write participates in cross-rule conflict checks. */                  \
                bool superseded = false;                                                               \
                for (size_t wj = wi + 1; wj < (prop_ptr)->write_count; ++wj) {                         \
                    if (strcmp((prop_ptr)->writes[wj].key, w->key) == 0) {                            \
                        superseded = true;                                                             \
                        break;                                                                         \
                    }                                                                                  \
                }                                                                                      \
                if (superseded) {                                                                      \
                    continue;                                                                          \
                }                                                                                      \
                bool conflicted_now = false;                                                           \
                for (size_t li = 0; li < ledger.count; ++li) {                                         \
                    const recorded_proposal_t *prev = &ledger.items[li];                                \
                    if (strcmp(prev->key, w->key) != 0 || strcmp(prev->rule_id, (rule_id_str)) == 0) { \
                        continue;                                                                      \
                    }                                                                                  \
                    const bool same_eff =                                                              \
                        (prev->op == w->op) &&                                                         \
                        (w->op == SIO_WRITE_ERASE || sio_value_equals(&prev->value, &w->value));        \
                if (!same_eff || world->conflict_policy == SIO_CONFLICT_SINGLE_WRITER) {           \
                    if (push_conflict(res, w->key, prev, (rule_id_str), w->op, &w->value) != SIO_OK || \
                        sio_str_set_add(&conflicted_keys, w->key) != SIO_OK) {                         \
                        ABORT_STEP(SIO_ERR_OOM, "Out of memory recording conflict");                    \
                    }                                                                                  \
                    conflicted_now = true;                                                             \
                }                                                                                      \
            }                                                                                          \
            if (ledger_upsert(&ledger, w->key, (rule_id_str), w->op, &w->value) != SIO_OK) {           \
                ABORT_STEP(SIO_ERR_OOM, "Out of memory recording proposal");                            \
            }                                                                                          \
            if (!conflicted_now && !sio_str_set_contains(&conflicted_keys, w->key)) {                  \
                const sio_value_t *base_v = sio_snapshot_find(current, w->key);                        \
                if (w->op == SIO_WRITE_SET) {                                                          \
                    sio_str_set_remove(&staged_removals, w->key);                                      \
                    if (sio_kv_map_set(&staged_upserts, w->key, &w->value) != SIO_OK) {                \
                        ABORT_STEP(SIO_ERR_OOM, "Out of memory staging write");                        \
                    }                                                                                  \
                    if (!base_v || !sio_value_equals(base_v, &w->value)) {                             \
                        if (sio_str_set_add(&dirty_keys, w->key) != SIO_OK) {                          \
                            ABORT_STEP(SIO_ERR_OOM, "Out of memory marking dirty key");                \
                        }                                                                              \
                    } else {                                                                           \
                        sio_str_set_remove(&dirty_keys, w->key);                                       \
                    }                                                                                  \
                } else {                                                                               \
                    sio_kv_map_erase(&staged_upserts, w->key);                                         \
                    if (sio_str_set_add(&staged_removals, w->key) != SIO_OK) {                         \
                        ABORT_STEP(SIO_ERR_OOM, "Out of memory staging removal");                      \
                    }                                                                                  \
                    if (base_v) {                                                                      \
                        if (sio_str_set_add(&dirty_keys, w->key) != SIO_OK) {                          \
                            ABORT_STEP(SIO_ERR_OOM, "Out of memory marking dirty key");                \
                        }                                                                              \
                    } else {                                                                           \
                        sio_str_set_remove(&dirty_keys, w->key);                                       \
                    }                                                                                  \
                }                                                                                      \
            }                                                                                      \
            }                                                                                          \
            for (size_t oi = 0; oi < (prop_ptr)->output_count; ++oi) {                                 \
                sio_output_t tmp;                                                                      \
                if (sio_output_init(                                                                   \
                        &tmp,                                                                          \
                        (prop_ptr)->outputs[oi].type,                                                  \
                        &(prop_ptr)->outputs[oi].payload,                                              \
                        candidate_version,                                                             \
                        (rule_id_str)) != SIO_OK) {                                                    \
                    ABORT_STEP(SIO_ERR_OOM, "Out of memory creating output");                          \
                }                                                                                      \
                const sio_status_t ost =                                                               \
                    append_output(&staged_outputs, &staged_output_count, &staged_output_cap, &tmp);    \
                sio_output_free(&tmp);                                                                 \
                if (ost != SIO_OK) {                                                                   \
                    ABORT_STEP(SIO_ERR_OOM, "Out of memory staging output");                           \
                }                                                                                      \
            }                                                                                          \
        } while (0)

    /* Step 1-3: Evaluate applicable input rules against S_current */
    const sio_snapshot_view_t base_view = {current, NULL, NULL, NULL};
    for (size_t i = 0; i < world->input_rule_count; ++i) {
        const sio_owned_input_rule_t *rule = &world->input_rules[i];
        if (!rule->enabled) {
            continue;
        }
        bool matched = false;
        for (size_t ti = 0; ti < rule->trigger_inputs.count; ++ti) {
            const char *trig = rule->trigger_inputs.items[ti];
            if (strcmp(trig, "*") == 0 || strcmp(trig, input->type) == 0) {
                matched = true;
                break;
            }
        }
        if (!matched) {
            continue;
        }
        if (sio_str_list_push(&triggered_list, rule->id) != SIO_OK) {
            ABORT_STEP(SIO_ERR_OOM, "Out of memory recording triggered rule");
        }
        sio_proposal_init(&prop);
        rule->evaluate(&base_view, input, &prop, rule->user_data);
        PROCESS_PROPOSAL(rule->id, &prop, false, &rule->writes);
        sio_proposal_free(&prop);
    }

    /* Step 4: Propagate dependent changes incrementally along topological DAG */
    for (size_t i = 0; i < world->dependent_rule_count; ++i) {
        const sio_owned_dependent_rule_t *dep = &world->dependent_rules_dag[i];
        if (!dep->enabled) {
            continue;
        }
        bool triggered = false;
        for (size_t di = 0; di < dep->depends_on.count; ++di) {
            const char *dkey = dep->depends_on.items[di];
            if (sio_str_set_contains(&dirty_keys, dkey) && !sio_str_set_contains(&conflicted_keys, dkey)) {
                triggered = true;
                break;
            }
        }
        if (!triggered) {
            continue;
        }
        if (sio_str_list_push(&triggered_list, dep->id) != SIO_OK) {
            ABORT_STEP(SIO_ERR_OOM, "Out of memory recording triggered dependent rule");
        }
        const sio_snapshot_view_t working_view = {current, &staged_upserts, &staged_removals, &dirty_keys};
        sio_proposal_init(&prop);
        dep->evaluate(&working_view, &prop, dep->user_data);
        PROCESS_PROPOSAL(dep->id, &prop, true, &dep->writes);
        sio_proposal_free(&prop);
    }

    /* Step 5: Detect conflicts and check invariants */
    if (res->conflict_count > 0) {
        ABORT_STEP(SIO_ERR_CONFLICT, "%s", res->conflicts[0].message ? res->conflicts[0].message : "Write conflict");
    }

    const sio_snapshot_view_t candidate_view = {current, &staged_upserts, &staged_removals, &dirty_keys};
    for (size_t i = 0; i < world->invariant_count; ++i) {
        const sio_owned_invariant_t *inv = &world->invariants[i];
        char err_buf[192] = {0};
        if (!inv->check(&candidate_view, err_buf, sizeof(err_buf), inv->user_data)) {
            ABORT_STEP(
                SIO_ERR_INVARIANT_FAILED,
                "Invariant '%s' violated: %s",
                inv->id,
                err_buf[0] ? err_buf : "failed");
        }
    }

    /* Step 6: Produce consistent S_next */
    sio_snapshot_delta_t delta;
    sio_snapshot_delta_init(&delta);
    sio_str_set_t changed_set;
    sio_str_set_init(&changed_set);

    for (size_t i = 0; i < staged_upserts.count; ++i) {
        const char *k = staged_upserts.items[i].key;
        const sio_value_t *v = &staged_upserts.items[i].value;
        const sio_value_t *prev = sio_snapshot_find(current, k);
        if (!prev || !sio_value_equals(prev, v)) {
            if (sio_kv_map_set(&delta.upserts, k, v) != SIO_OK ||
                sio_str_set_add(&changed_set, k) != SIO_OK) {
                sio_snapshot_delta_free(&delta);
                sio_str_set_free(&changed_set);
                ABORT_STEP(SIO_ERR_OOM, "Out of memory building snapshot delta");
            }
        }
    }
    if (staged_removals.count > 0) {
        delta.removals = (char **)calloc(staged_removals.count, sizeof(char *));
        if (!delta.removals) {
            sio_snapshot_delta_free(&delta);
            sio_str_set_free(&changed_set);
            ABORT_STEP(SIO_ERR_OOM, "Out of memory allocating removal array");
        }
        for (size_t i = 0; i < staged_removals.count; ++i) {
            const char *k = staged_removals.items[i];
            if (sio_snapshot_contains(current, k)) {
                delta.removals[delta.removal_count] = sio_strdup(k);
                if (!delta.removals[delta.removal_count] ||
                    sio_str_set_add(&changed_set, k) != SIO_OK) {
                    sio_snapshot_delta_free(&delta);
                    sio_str_set_free(&changed_set);
                    ABORT_STEP(SIO_ERR_OOM, "Out of memory recording removal key");
                }
                delta.removal_count++;
            }
        }
    }

    const sio_snapshot_t *next_snap = NULL;
    sio_error_t derive_err = {0};
    if (sio_snapshot_derive(current, &delta, candidate_version, &next_snap, &derive_err) != SIO_OK) {
        sio_snapshot_delta_free(&delta);
        sio_str_set_free(&changed_set);
        ABORT_STEP(SIO_ERR_OOM, "Failed deriving next snapshot");
    }
    sio_snapshot_delta_free(&delta);

    sio_snapshot_release(res->snapshot);
    res->snapshot = next_snap;
    res->outputs = staged_outputs;
    res->output_count = staged_output_count;
    staged_outputs = NULL;
    staged_output_count = 0;

    res->changed_keys = changed_set.items;
    res->changed_count = changed_set.count;
    changed_set.items = NULL;
    changed_set.count = 0;
    changed_set.capacity = 0;
    sio_str_set_free(&changed_set);

    res->committed = true;

cleanup:
    #undef PROCESS_PROPOSAL
    #undef ABORT_STEP
    sio_proposal_free(&prop);
    res->triggered_rules = triggered_list.items;
    res->triggered_count = triggered_list.count;
    triggered_list.items = NULL;
    triggered_list.count = 0;
    triggered_list.capacity = 0;

    for (size_t i = 0; i < staged_output_count; ++i) {
        sio_output_free(&staged_outputs[i]);
    }
    free(staged_outputs);
    ledger_free(&ledger);
    sio_str_set_free(&conflicted_keys);
    sio_kv_map_free(&staged_upserts);
    sio_str_set_free(&staged_removals);
    sio_str_set_free(&dirty_keys);
    sio_str_list_free(&triggered_list);
    return final_status;
}

sio_status_t sio_engine_evolve(
    sio_engine_t *engine,
    const sio_input_t *input,
    sio_evolution_result_t *out_result) {
    if (!engine || !out_result) {
        return SIO_ERR_INVALID_ARG;
    }
    if (is_dispatching_engine(engine)) {
        memset(out_result, 0, sizeof(*out_result));
        out_result->snapshot = sio_engine_snapshot(engine);
        sio_error_set(
            &out_result->error,
            SIO_ERR_REENTRANT,
            "Re-entrant sio_engine_evolve() from an active engine callback is forbidden; enqueue next input asynchronously");
        return SIO_ERR_REENTRANT;
    }

    sio_engine_t *eng = engine;
    pthread_mutex_lock(&eng->evolve_mutex);

    /* Cover rule/invariant evaluation as well as output dispatch with the
       TLS guard: synchronous re-entry from any engine callback now fails with
       SIO_ERR_REENTRANT instead of self-deadlocking on evolve_mutex. */
    sio_dispatch_frame_t frame;
    frame.engine = engine;
    frame.prev = g_dispatch_stack;
    g_dispatch_stack = &frame;

    pthread_mutex_lock(&eng->snapshot_mutex);
    const sio_snapshot_t *current = sio_snapshot_retain(eng->published_snapshot);
    pthread_mutex_unlock(&eng->snapshot_mutex);

    pthread_mutex_lock(&eng->config_mutex);
    sio_compiled_world_t *world = compiled_world_retain(eng->compiled_world);
    pthread_mutex_unlock(&eng->config_mutex);
    const sio_status_t st = run_evolution_step(current, world, input, out_result);
    compiled_world_release(world);

    if (!out_result->committed) {
        sio_snapshot_release(current);
        pthread_mutex_unlock(&eng->evolve_mutex);
        g_dispatch_stack = frame.prev;
        return st;
    }

    /* Pre-retain sink subscriptions before Step 7 commit so allocation
       failure still rolls back cleanly. The registry may change while
       callbacks run; active flags decide whether a retained subscription
       may still be invoked. */
    sio_sink_subscription_t **sinks_copy = NULL;
    size_t scount = 0;
    if (out_result->output_count > 0) {
        pthread_mutex_lock(&eng->sinks_mutex);
        scount = eng->sink_count;
        if (scount > 0) {
            sinks_copy = (sio_sink_subscription_t **)calloc(scount, sizeof(*sinks_copy));
            if (!sinks_copy) {
                pthread_mutex_unlock(&eng->sinks_mutex);
                sio_evolution_result_free(out_result);
                out_result->snapshot = current;
                sio_error_set(&out_result->error, SIO_ERR_OOM, "Out of memory retaining output sinks");
                pthread_mutex_unlock(&eng->evolve_mutex);
                g_dispatch_stack = frame.prev;
                return SIO_ERR_OOM;
            }
            for (size_t i = 0; i < scount; ++i) {
                sinks_copy[i] = eng->sinks[i];
                sink_subscription_retain(sinks_copy[i]);
            }
        }
        pthread_mutex_unlock(&eng->sinks_mutex);
    }
    sio_snapshot_release(current);

    /* Step 7: Atomically publish new snapshot */
    pthread_mutex_lock(&eng->snapshot_mutex);
    const sio_snapshot_t *old_snap = eng->published_snapshot;
    eng->published_snapshot = sio_snapshot_retain(out_result->snapshot);
    pthread_mutex_unlock(&eng->snapshot_mutex);
    sio_snapshot_release(old_snap);

    /* Only output-producing evolutions with at least one retained sink need a
       dispatch ticket. Tickets are assigned while holding evolve_mutex, so
       they exactly match commit order. */
    uint64_t dispatch_ticket = 0;
    const bool needs_dispatch = sinks_copy != NULL;
    if (needs_dispatch) {
        dispatch_ticket = eng->next_dispatch_ticket++;
    }
    pthread_mutex_unlock(&eng->evolve_mutex);

    /* Step 8: publish outputs strictly after snapshot commit, in commit order
       and outside evolve_mutex. Later evolutions may evaluate/commit while a
       slow sink is running; they wait for their own ticket only when they also
       have outputs to dispatch. */
    if (sinks_copy) {
        pthread_mutex_lock(&eng->dispatch_mutex);
        while (eng->dispatch_turn != dispatch_ticket) {
            pthread_cond_wait(&eng->dispatch_cond, &eng->dispatch_mutex);
        }
        for (size_t oi = 0; oi < out_result->output_count; ++oi) {
            for (size_t si = 0; si < scount; ++si) {
                sio_sink_subscription_t *sub = sinks_copy[si];
                sio_output_sink_fn sink = NULL;
                void *user_data = NULL;
                pthread_mutex_lock(&eng->sinks_mutex);
                if (sub->active) {
                    sub->in_callback = true;
                    sub->callback_thread = pthread_self();
                    sink = sub->sink;
                    user_data = sub->user_data;
                }
                pthread_mutex_unlock(&eng->sinks_mutex);
                if (sink) {
                    sink(&out_result->outputs[oi], user_data);
                    pthread_mutex_lock(&eng->sinks_mutex);
                    sub->in_callback = false;
                    pthread_cond_broadcast(&sub->done_cond);
                    pthread_mutex_unlock(&eng->sinks_mutex);
                }
            }
        }
        eng->dispatch_turn++;
        pthread_cond_broadcast(&eng->dispatch_cond);
        pthread_mutex_unlock(&eng->dispatch_mutex);
        for (size_t i = 0; i < scount; ++i) {
            sink_subscription_release(sinks_copy[i]);
        }
        free(sinks_copy);
    }

    g_dispatch_stack = frame.prev;
    return SIO_OK;
}

void sio_evolution_result_free(sio_evolution_result_t *res) {
    if (!res) {
        return;
    }
    sio_snapshot_release(res->snapshot);
    for (size_t i = 0; i < res->output_count; ++i) {
        sio_output_free(&res->outputs[i]);
    }
    free(res->outputs);
    sio_free_string_array(res->triggered_rules, res->triggered_count);
    sio_free_string_array(res->changed_keys, res->changed_count);
    for (size_t i = 0; i < res->conflict_count; ++i) {
        free(res->conflicts[i].key);
        free(res->conflicts[i].first_rule_id);
        sio_value_free(&res->conflicts[i].first_value);
        free(res->conflicts[i].second_rule_id);
        sio_value_free(&res->conflicts[i].second_value);
        free(res->conflicts[i].message);
    }
    free(res->conflicts);
    memset(res, 0, sizeof(*res));
}

sio_status_t sio_engine_replay(
    const sio_engine_t *engine,
    const sio_snapshot_t *initial_snapshot,
    const sio_input_t *inputs,
    size_t input_count,
    sio_replay_result_t *out_result) {
    if (!engine || !initial_snapshot || !out_result || (input_count > 0 && !inputs)) {
        return SIO_ERR_INVALID_ARG;
    }
    memset(out_result, 0, sizeof(*out_result));

    sio_engine_t *eng = as_mut_engine(engine);
    pthread_mutex_lock(&eng->config_mutex);
    sio_compiled_world_t *world = compiled_world_retain(eng->compiled_world);
    pthread_mutex_unlock(&eng->config_mutex);

    out_result->all_committed = true;
    out_result->initial_snapshot = sio_snapshot_retain(initial_snapshot);

    if (input_count > 0) {
        out_result->steps = (sio_replay_step_t *)calloc(input_count, sizeof(sio_replay_step_t));
        if (!out_result->steps) {
            compiled_world_release(world);
            sio_replay_result_free(out_result);
            return SIO_ERR_OOM;
        }
    }

    const sio_snapshot_t *cursor = sio_snapshot_retain(initial_snapshot);
    size_t all_out_cap = 0;

    for (size_t i = 0; i < input_count; ++i) {
        sio_replay_step_t *step = &out_result->steps[out_result->step_count];
        step->step_index = i;
        if (sio_input_copy(&step->input, &inputs[i]) != SIO_OK) {
            sio_snapshot_release(cursor);
            compiled_world_release(world);
            sio_replay_result_free(out_result);
            return SIO_ERR_OOM;
        }
        (void)run_evolution_step(cursor, world, &inputs[i], &step->result);
        out_result->step_count++;

        if (step->result.committed) {
            sio_snapshot_release(cursor);
            cursor = sio_snapshot_retain(step->result.snapshot);
            for (size_t oi = 0; oi < step->result.output_count; ++oi) {
                if (append_output(
                        &out_result->all_outputs, &out_result->output_count, &all_out_cap, &step->result.outputs[oi]) !=
                    SIO_OK) {
                    sio_snapshot_release(cursor);
                    compiled_world_release(world);
                    sio_replay_result_free(out_result);
                    return SIO_ERR_OOM;
                }
            }
        } else {
            out_result->all_committed = false;
        }
    }

    out_result->final_snapshot = cursor;
    compiled_world_release(world);
    return SIO_OK;
}

sio_status_t sio_engine_replay_tape(
    const sio_engine_t *engine,
    const sio_replay_tape_t *tape,
    sio_replay_result_t *out_result) {
    if (!engine || !tape || !out_result) {
        return SIO_ERR_INVALID_ARG;
    }
    if (tape->config_digest[0] != '\0') {
        char actual[33];
        sio_engine_config_digest(engine, actual);
        if (strcmp(actual, tape->config_digest) != 0) {
            memset(out_result, 0, sizeof(*out_result));
            return SIO_ERR_CONFIG_MISMATCH;
        }
    }
    return sio_engine_replay(engine, tape->initial_snapshot, tape->inputs, tape->input_count, out_result);
}

sio_status_t sio_replay_tape_bind_engine(sio_replay_tape_t *tape, const sio_engine_t *engine) {
    if (!tape || !engine) {
        return SIO_ERR_INVALID_ARG;
    }
    char digest[33];
    sio_engine_config_digest(engine, digest);
    memcpy(tape->config_digest, digest, sizeof(tape->config_digest));
    return SIO_OK;
}

void sio_replay_result_free(sio_replay_result_t *res) {
    if (!res) {
        return;
    }
    sio_snapshot_release(res->initial_snapshot);
    sio_snapshot_release(res->final_snapshot);
    for (size_t i = 0; i < res->step_count; ++i) {
        sio_input_free(&res->steps[i].input);
        sio_evolution_result_free(&res->steps[i].result);
    }
    free(res->steps);
    for (size_t i = 0; i < res->output_count; ++i) {
        sio_output_free(&res->all_outputs[i]);
    }
    free(res->all_outputs);
    memset(res, 0, sizeof(*res));
}
