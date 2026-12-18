#include "internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *handler_name;
    sio_input_factory_fn factory;
    void *user_data;
} input_factory_entry_t;

typedef struct {
    char *handler_name;
    sio_dependent_factory_fn factory;
    void *user_data;
} dependent_factory_entry_t;

struct sio_rule_registry {
    input_factory_entry_t *input_factories;
    size_t input_count;
    size_t input_capacity;

    dependent_factory_entry_t *dependent_factories;
    size_t dependent_count;
    size_t dependent_capacity;
};

/* Declarative JSON rule specs */
typedef struct {
    char *key;
    char *op;
    sio_value_t value;
    bool has_value;
} decl_cond_t;

typedef struct {
    char *op;
    char *key;
    char *from_key;
    char *from_payload;
    sio_value_t value;
    bool has_value;
    int64_t step;
    char *reason;
} decl_action_t;

typedef struct {
    char *out_field;
    char *state_key;
} decl_payload_bind_t;

typedef struct {
    char *type;
    sio_kv_map_t payload;
    decl_payload_bind_t *bindings;
    size_t binding_count;
} decl_emit_t;

typedef struct {
    decl_cond_t *conditions;
    size_t condition_count;
    decl_action_t *actions;
    size_t action_count;
    decl_emit_t *emits;
    size_t emit_count;
} decl_program_t;

typedef struct {
    char *key;
    char *op;
    double min_val;
    double max_val;
    sio_value_t expected;
} decl_invariant_ctx_t;

static void decl_digest_bytes(uint64_t *h1, uint64_t *h2, const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    for (size_t i = 0; i < len; ++i) {
        *h1 ^= bytes[i];
        *h1 *= 1099511628211ULL;
        *h2 ^= (uint64_t)(uint8_t)(bytes[i] ^ 0xA5U);
        *h2 *= 1099511628211ULL;
    }
}

static void decl_digest_u64(uint64_t *h1, uint64_t *h2, uint64_t value) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; ++i) {
        bytes[i] = (uint8_t)((value >> (8 * i)) & 0xFFU);
    }
    decl_digest_bytes(h1, h2, bytes, sizeof(bytes));
}

static void decl_digest_str(uint64_t *h1, uint64_t *h2, const char *text) {
    const char *s = text ? text : "";
    const size_t len = strlen(s);
    decl_digest_u64(h1, h2, (uint64_t)len);
    if (len > 0) {
        decl_digest_bytes(h1, h2, s, len);
    }
}

static void decl_digest_double(uint64_t *h1, uint64_t *h2, double value) {
    double normalized = (value == 0.0) ? 0.0 : value;
    uint64_t bits = 0;
    memcpy(&bits, &normalized, sizeof(bits));
    decl_digest_u64(h1, h2, bits);
}

static void decl_digest_value(uint64_t *h1, uint64_t *h2, const sio_value_t *value) {
    decl_digest_u64(h1, h2, (uint64_t)value->kind);
    switch (value->kind) {
        case SIO_VAL_BOOL:
            decl_digest_u64(h1, h2, value->as.bool_val ? 1U : 0U);
            break;
        case SIO_VAL_INT:
            decl_digest_u64(h1, h2, (uint64_t)value->as.int_val);
            break;
        case SIO_VAL_DOUBLE:
            decl_digest_double(h1, h2, value->as.double_val);
            break;
        case SIO_VAL_STRING:
            decl_digest_str(h1, h2, value->as.str_val);
            break;
        case SIO_VAL_NULL:
        default:
            break;
    }
}

static void decl_program_digest(const void *user_data, char out_hex[33]) {
    const decl_program_t *prog = (const decl_program_t *)user_data;
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    decl_digest_str(&h1, &h2, "sio.decl.program.v1");
    if (prog) {
        decl_digest_u64(&h1, &h2, (uint64_t)prog->condition_count);
        for (size_t i = 0; i < prog->condition_count; ++i) {
            const decl_cond_t *c = &prog->conditions[i];
            decl_digest_str(&h1, &h2, c->op);
            decl_digest_str(&h1, &h2, c->key);
            decl_digest_u64(&h1, &h2, c->has_value ? 1U : 0U);
            if (c->has_value) {
                decl_digest_value(&h1, &h2, &c->value);
            }
        }
        decl_digest_u64(&h1, &h2, (uint64_t)prog->action_count);
        for (size_t i = 0; i < prog->action_count; ++i) {
            const decl_action_t *a = &prog->actions[i];
            decl_digest_str(&h1, &h2, a->op);
            decl_digest_u64(&h1, &h2, a->key ? 1U : 0U);
            if (a->key) decl_digest_str(&h1, &h2, a->key);
            decl_digest_u64(&h1, &h2, a->from_key ? 1U : 0U);
            if (a->from_key) decl_digest_str(&h1, &h2, a->from_key);
            decl_digest_u64(&h1, &h2, a->from_payload ? 1U : 0U);
            if (a->from_payload) decl_digest_str(&h1, &h2, a->from_payload);
            decl_digest_u64(&h1, &h2, a->has_value ? 1U : 0U);
            if (a->has_value) decl_digest_value(&h1, &h2, &a->value);
            decl_digest_u64(&h1, &h2, (uint64_t)a->step);
            decl_digest_u64(&h1, &h2, a->reason ? 1U : 0U);
            if (a->reason) decl_digest_str(&h1, &h2, a->reason);
        }
        decl_digest_u64(&h1, &h2, (uint64_t)prog->emit_count);
        for (size_t i = 0; i < prog->emit_count; ++i) {
            const decl_emit_t *e = &prog->emits[i];
            decl_digest_str(&h1, &h2, e->type);
            decl_digest_u64(&h1, &h2, (uint64_t)e->payload.count);
            for (size_t j = 0; j < e->payload.count; ++j) {
                decl_digest_str(&h1, &h2, e->payload.items[j].key);
                decl_digest_value(&h1, &h2, &e->payload.items[j].value);
            }
            decl_digest_u64(&h1, &h2, (uint64_t)e->binding_count);
            for (size_t j = 0; j < e->binding_count; ++j) {
                decl_digest_str(&h1, &h2, e->bindings[j].out_field);
                decl_digest_str(&h1, &h2, e->bindings[j].state_key);
            }
        }
    }
    snprintf(out_hex, 33, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
}

static void decl_invariant_digest(const void *user_data, char out_hex[33]) {
    const decl_invariant_ctx_t *ctx = (const decl_invariant_ctx_t *)user_data;
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 0x9E3779B97F4A7C15ULL;
    decl_digest_str(&h1, &h2, "sio.decl.invariant.v1");
    if (ctx) {
        decl_digest_str(&h1, &h2, ctx->key);
        decl_digest_str(&h1, &h2, ctx->op);
        decl_digest_double(&h1, &h2, ctx->min_val);
        decl_digest_double(&h1, &h2, ctx->max_val);
        decl_digest_value(&h1, &h2, &ctx->expected);
    }
    snprintf(out_hex, 33, "%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
}

static void decl_program_free(void *ptr) {
    decl_program_t *prog = (decl_program_t *)ptr;
    if (!prog) {
        return;
    }
    for (size_t i = 0; i < prog->condition_count; ++i) {
        free(prog->conditions[i].key);
        free(prog->conditions[i].op);
        sio_value_free(&prog->conditions[i].value);
    }
    free(prog->conditions);
    for (size_t i = 0; i < prog->action_count; ++i) {
        free(prog->actions[i].op);
        free(prog->actions[i].key);
        free(prog->actions[i].from_key);
        free(prog->actions[i].from_payload);
        sio_value_free(&prog->actions[i].value);
        free(prog->actions[i].reason);
    }
    free(prog->actions);
    for (size_t i = 0; i < prog->emit_count; ++i) {
        free(prog->emits[i].type);
        sio_kv_map_free(&prog->emits[i].payload);
        for (size_t b = 0; b < prog->emits[i].binding_count; ++b) {
            free(prog->emits[i].bindings[b].out_field);
            free(prog->emits[i].bindings[b].state_key);
        }
        free(prog->emits[i].bindings);
    }
    free(prog->emits);
    free(prog);
}

static void *decl_program_clone(void *ptr) {
    const decl_program_t *src = (const decl_program_t *)ptr;
    if (!src) {
        return NULL;
    }
    decl_program_t *dst = (decl_program_t *)calloc(1, sizeof(decl_program_t));
    if (!dst) {
        return NULL;
    }
    if (src->condition_count > 0) {
        dst->conditions = (decl_cond_t *)calloc(src->condition_count, sizeof(decl_cond_t));
        if (!dst->conditions) {
            decl_program_free(dst);
            return NULL;
        }
        for (size_t i = 0; i < src->condition_count; ++i) {
            dst->conditions[i].key = sio_strdup(src->conditions[i].key);
            dst->conditions[i].op = sio_strdup(src->conditions[i].op);
            dst->conditions[i].has_value = src->conditions[i].has_value;
            if (!dst->conditions[i].key || !dst->conditions[i].op ||
                sio_value_copy(&dst->conditions[i].value, &src->conditions[i].value) != SIO_OK) {
                dst->condition_count = i + 1;
                decl_program_free(dst);
                return NULL;
            }
            dst->condition_count++;
        }
    }
    if (src->action_count > 0) {
        dst->actions = (decl_action_t *)calloc(src->action_count, sizeof(decl_action_t));
        if (!dst->actions) {
            decl_program_free(dst);
            return NULL;
        }
        for (size_t i = 0; i < src->action_count; ++i) {
            dst->actions[i].op = sio_strdup(src->actions[i].op);
            dst->actions[i].key = src->actions[i].key ? sio_strdup(src->actions[i].key) : NULL;
            dst->actions[i].from_key = src->actions[i].from_key ? sio_strdup(src->actions[i].from_key) : NULL;
            dst->actions[i].from_payload =
                src->actions[i].from_payload ? sio_strdup(src->actions[i].from_payload) : NULL;
            dst->actions[i].has_value = src->actions[i].has_value;
            dst->actions[i].step = src->actions[i].step;
            dst->actions[i].reason = src->actions[i].reason ? sio_strdup(src->actions[i].reason) : NULL;
            if (!dst->actions[i].op ||
                (src->actions[i].key && !dst->actions[i].key) ||
                (src->actions[i].from_key && !dst->actions[i].from_key) ||
                (src->actions[i].from_payload && !dst->actions[i].from_payload) ||
                (src->actions[i].reason && !dst->actions[i].reason) ||
                sio_value_copy(&dst->actions[i].value, &src->actions[i].value) != SIO_OK) {
                dst->action_count = i + 1;
                decl_program_free(dst);
                return NULL;
            }
            dst->action_count++;
        }
    }
    if (src->emit_count > 0) {
        dst->emits = (decl_emit_t *)calloc(src->emit_count, sizeof(decl_emit_t));
        if (!dst->emits) {
            decl_program_free(dst);
            return NULL;
        }
        for (size_t i = 0; i < src->emit_count; ++i) {
            dst->emits[i].type = sio_strdup(src->emits[i].type);
            if (!dst->emits[i].type || sio_kv_map_clone(&dst->emits[i].payload, &src->emits[i].payload) != SIO_OK) {
                dst->emit_count = i + 1;
                decl_program_free(dst);
                return NULL;
            }
            if (src->emits[i].binding_count > 0) {
                dst->emits[i].bindings =
                    (decl_payload_bind_t *)calloc(src->emits[i].binding_count, sizeof(decl_payload_bind_t));
                if (!dst->emits[i].bindings) {
                    dst->emit_count = i + 1;
                    decl_program_free(dst);
                    return NULL;
                }
                for (size_t b = 0; b < src->emits[i].binding_count; ++b) {
                    dst->emits[i].bindings[b].out_field = sio_strdup(src->emits[i].bindings[b].out_field);
                    dst->emits[i].bindings[b].state_key = sio_strdup(src->emits[i].bindings[b].state_key);
                    if (!dst->emits[i].bindings[b].out_field || !dst->emits[i].bindings[b].state_key) {
                        dst->emits[i].binding_count = b + 1;
                        dst->emit_count = i + 1;
                        decl_program_free(dst);
                        return NULL;
                    }
                    dst->emits[i].binding_count++;
                }
            }
            dst->emit_count++;
        }
    }
    return dst;
}

static void decl_invariant_free(void *ptr) {
    decl_invariant_ctx_t *ctx = (decl_invariant_ctx_t *)ptr;
    if (!ctx) {
        return;
    }
    free(ctx->key);
    free(ctx->op);
    sio_value_free(&ctx->expected);
    free(ctx);
}

static void *decl_invariant_clone(void *ptr) {
    const decl_invariant_ctx_t *src = (const decl_invariant_ctx_t *)ptr;
    if (!src) {
        return NULL;
    }
    decl_invariant_ctx_t *dst = (decl_invariant_ctx_t *)calloc(1, sizeof(decl_invariant_ctx_t));
    if (!dst) {
        return NULL;
    }
    dst->key = sio_strdup(src->key);
    dst->op = sio_strdup(src->op);
    dst->min_val = src->min_val;
    dst->max_val = src->max_val;
    if (!dst->key || !dst->op || sio_value_copy(&dst->expected, &src->expected) != SIO_OK) {
        decl_invariant_free(dst);
        return NULL;
    }
    return dst;
}

static bool eval_decl_condition(
    const decl_cond_t *c,
    const sio_snapshot_view_t *view,
    const sio_input_t *input) {
    if (strcmp(c->op, "changed") == 0) {
        return sio_view_changed(view, c->key);
    }
    if (strcmp(c->op, "exists") == 0) {
        return sio_view_contains(view, c->key);
    }
    if (strcmp(c->op, "not_exists") == 0) {
        return !sio_view_contains(view, c->key);
    }
    if (strcmp(c->op, "payload_exists") == 0) {
        return input && sio_input_param(input, c->key) != NULL;
    }
    if (strcmp(c->op, "payload_equals") == 0) {
        const sio_value_t *pv = input ? sio_input_param(input, c->key) : NULL;
        return pv && c->has_value && sio_value_equals(pv, &c->value);
    }

    const sio_value_t *cur = sio_view_find(view, c->key);
    if (strcmp(c->op, "equals") == 0) {
        return cur && c->has_value && sio_value_equals(cur, &c->value);
    }
    if (strcmp(c->op, "not_equals") == 0) {
        return !cur || (c->has_value && !sio_value_equals(cur, &c->value));
    }

    if (!cur || !c->has_value) {
        return false;
    }
    if ((cur->kind != SIO_VAL_INT && cur->kind != SIO_VAL_DOUBLE) ||
        (c->value.kind != SIO_VAL_INT && c->value.kind != SIO_VAL_DOUBLE)) {
        return false;
    }
    const double lhs = sio_value_as_double(cur, 0.0);
    const double rhs = sio_value_as_double(&c->value, 0.0);
    if (strcmp(c->op, "gt") == 0) return lhs > rhs;
    if (strcmp(c->op, "gte") == 0) return lhs >= rhs;
    if (strcmp(c->op, "lt") == 0) return lhs < rhs;
    if (strcmp(c->op, "lte") == 0) return lhs <= rhs;
    return false;
}

static void execute_decl_program(
    const decl_program_t *prog,
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop) {
    for (size_t i = 0; i < prog->condition_count; ++i) {
        if (!eval_decl_condition(&prog->conditions[i], view, input)) {
            return;
        }
    }

    for (size_t i = 0; i < prog->action_count; ++i) {
        const decl_action_t *act = &prog->actions[i];
        if (strcmp(act->op, "fail") == 0) {
            sio_proposal_fail(prop, act->reason ? act->reason : "declarative rule rejected evolution");
            return;
        }
        if (strcmp(act->op, "erase") == 0) {
            sio_proposal_erase(prop, act->key);
            continue;
        }
        if (strcmp(act->op, "toggle") == 0) {
            const bool cur = sio_view_get_bool(view, act->key, false);
            sio_proposal_set_bool(prop, act->key, !cur);
            continue;
        }
        if (strcmp(act->op, "increment") == 0) {
            const int64_t cur = sio_view_get_int(view, act->key, 0);
            const int64_t step = act->step;
            /* Checked addition: both directions avoid signed overflow UB. */
            const bool overflow =
                (step > 0 && cur > INT64_MAX - step) || (step < 0 && cur < INT64_MIN - step);
            if (overflow) {
                char msg[192];
                snprintf(msg, sizeof(msg), "Integer overflow incrementing key '%s'", act->key);
                sio_proposal_fail(prop, msg);
                return;
            }
            sio_proposal_set_int(prop, act->key, cur + step);
            continue;
        }
        if (strcmp(act->op, "set") == 0) {
            if (act->from_payload) {
                const sio_value_t *pv = input ? sio_input_param(input, act->from_payload) : NULL;
                if (pv) {
                    sio_proposal_set(prop, act->key, pv);
                } else if (act->has_value) {
                    sio_proposal_set(prop, act->key, &act->value);
                } else {
                    char msg[256];
                    snprintf(msg, sizeof(msg), "Missing required input payload field: %s", act->from_payload);
                    sio_proposal_fail(prop, msg);
                    return;
                }
            } else if (act->from_key) {
                const sio_value_t *kv = sio_view_find(view, act->from_key);
                if (kv) {
                    sio_proposal_set(prop, act->key, kv);
                } else if (act->has_value) {
                    sio_proposal_set(prop, act->key, &act->value);
                }
            } else if (act->has_value) {
                sio_proposal_set(prop, act->key, &act->value);
            }
        }
    }

    for (size_t i = 0; i < prog->emit_count; ++i) {
        const decl_emit_t *em = &prog->emits[i];
        sio_kv_map_t out_payload;
        if (sio_kv_map_clone(&out_payload, &em->payload) != SIO_OK) {
            sio_proposal_fail(prop, "Out of memory cloning emit payload");
            return;
        }
        for (size_t b = 0; b < em->binding_count; ++b) {
            const sio_value_t *sv = sio_view_find(view, em->bindings[b].state_key);
            if (sv) {
                if (sio_kv_map_set(&out_payload, em->bindings[b].out_field, sv) != SIO_OK) {
                    sio_kv_map_free(&out_payload);
                    sio_proposal_fail(prop, "Out of memory binding emit payload");
                    return;
                }
            }
        }
        sio_proposal_emit(prop, em->type, &out_payload);
        sio_kv_map_free(&out_payload);
    }
}

static void eval_decl_input_rule(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    execute_decl_program((const decl_program_t *)user_data, view, input, prop);
}

static void eval_decl_dependent_rule(
    const sio_snapshot_view_t *view,
    sio_proposal_t *prop,
    void *user_data) {
    execute_decl_program((const decl_program_t *)user_data, view, NULL, prop);
}

static bool check_decl_invariant(
    const sio_snapshot_view_t *view,
    char *err_buf,
    size_t err_cap,
    void *user_data) {
    const decl_invariant_ctx_t *ctx = (const decl_invariant_ctx_t *)user_data;
    const sio_value_t *found = sio_view_find(view, ctx->key);
    if (strcmp(ctx->op, "between") == 0) {
        if (!found) {
            return true;
        }
        if (found->kind != SIO_VAL_INT && found->kind != SIO_VAL_DOUBLE) {
            snprintf(err_buf, err_cap, "key '%s' is not numeric", ctx->key);
            return false;
        }
        const double num = sio_value_as_double(found, 0.0);
        if (num < ctx->min_val || num > ctx->max_val) {
            snprintf(err_buf, err_cap, "key '%s' value %g outside [%g, %g]", ctx->key, num, ctx->min_val, ctx->max_val);
            return false;
        }
        return true;
    }
    if (strcmp(ctx->op, "equals") == 0) {
        if (!found || !sio_value_equals(found, &ctx->expected)) {
            char vbuf[64];
            sio_value_format(&ctx->expected, vbuf, sizeof(vbuf));
            snprintf(err_buf, err_cap, "key '%s' must equal %s", ctx->key, vbuf);
            return false;
        }
        return true;
    }
    if (strcmp(ctx->op, "not_equals") == 0) {
        if (found && sio_value_equals(found, &ctx->expected)) {
            char vbuf[64];
            sio_value_format(&ctx->expected, vbuf, sizeof(vbuf));
            snprintf(err_buf, err_cap, "key '%s' must not equal %s", ctx->key, vbuf);
            return false;
        }
        return true;
    }
    if (strcmp(ctx->op, "exists") == 0) {
        if (!found) {
            snprintf(err_buf, err_cap, "required key '%s' is missing", ctx->key);
            return false;
        }
        return true;
    }
    snprintf(err_buf, err_cap, "unknown invariant op '%s'", ctx->op);
    return false;
}

/* Registry implementation */
sio_rule_registry_t *sio_rule_registry_create(void) {
    return (sio_rule_registry_t *)calloc(1, sizeof(sio_rule_registry_t));
}

void sio_rule_registry_destroy(sio_rule_registry_t *registry) {
    if (!registry) {
        return;
    }
    for (size_t i = 0; i < registry->input_count; ++i) {
        free(registry->input_factories[i].handler_name);
    }
    free(registry->input_factories);
    for (size_t i = 0; i < registry->dependent_count; ++i) {
        free(registry->dependent_factories[i].handler_name);
    }
    free(registry->dependent_factories);
    free(registry);
}

sio_status_t sio_rule_registry_register_input(
    sio_rule_registry_t *registry,
    const char *handler_name,
    sio_input_factory_fn factory,
    void *factory_user_data,
    sio_error_t *err) {
    if (!registry || !handler_name || handler_name[0] == '\0' || !factory) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid input rule factory registration");
        return SIO_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < registry->input_count; ++i) {
        if (strcmp(registry->input_factories[i].handler_name, handler_name) == 0) {
            registry->input_factories[i].factory = factory;
            registry->input_factories[i].user_data = factory_user_data;
            return SIO_OK;
        }
    }
    if (registry->input_count == registry->input_capacity) {
        const size_t new_cap = registry->input_capacity == 0 ? 8 : registry->input_capacity * 2;
        input_factory_entry_t *arr =
            (input_factory_entry_t *)realloc(registry->input_factories, new_cap * sizeof(input_factory_entry_t));
        if (!arr) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory registering input factory");
            return SIO_ERR_OOM;
        }
        registry->input_factories = arr;
        registry->input_capacity = new_cap;
    }
    char *name_copy = sio_strdup(handler_name);
    if (!name_copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying handler name");
        return SIO_ERR_OOM;
    }
    registry->input_factories[registry->input_count++] =
        (input_factory_entry_t){name_copy, factory, factory_user_data};
    return SIO_OK;
}

sio_status_t sio_rule_registry_register_dependent(
    sio_rule_registry_t *registry,
    const char *handler_name,
    sio_dependent_factory_fn factory,
    void *factory_user_data,
    sio_error_t *err) {
    if (!registry || !handler_name || handler_name[0] == '\0' || !factory) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid dependent rule factory registration");
        return SIO_ERR_INVALID_ARG;
    }
    for (size_t i = 0; i < registry->dependent_count; ++i) {
        if (strcmp(registry->dependent_factories[i].handler_name, handler_name) == 0) {
            registry->dependent_factories[i].factory = factory;
            registry->dependent_factories[i].user_data = factory_user_data;
            return SIO_OK;
        }
    }
    if (registry->dependent_count == registry->dependent_capacity) {
        const size_t new_cap = registry->dependent_capacity == 0 ? 8 : registry->dependent_capacity * 2;
        dependent_factory_entry_t *arr = (dependent_factory_entry_t *)realloc(
            registry->dependent_factories, new_cap * sizeof(dependent_factory_entry_t));
        if (!arr) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory registering dependent factory");
            return SIO_ERR_OOM;
        }
        registry->dependent_factories = arr;
        registry->dependent_capacity = new_cap;
    }
    char *name_copy = sio_strdup(handler_name);
    if (!name_copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying handler name");
        return SIO_ERR_OOM;
    }
    registry->dependent_factories[registry->dependent_count++] =
        (dependent_factory_entry_t){name_copy, factory, factory_user_data};
    return SIO_OK;
}

/* User-data ownership helpers.
 *
 * When user_data is non-NULL the clone/destroy hooks form an ownership pair:
 * either both are supplied (config clones and later destroys the copy) or both
 * are NULL (the pointer is borrowed and the config never frees it). Supplying
 * only one hook is ambiguous and rejected by the add_* functions.
 *
 * Cloning is intentionally defensive about configs created by older code or
 * corrupted by other means: a non-NULL user_data without clone_user_data is
 * treated as borrowed and destroy_user_data is not inherited, so two configs
 * can never end up owning (and freeing) the same pointer. */
static bool user_data_hooks_valid(
    const void *user_data,
    sio_user_data_clone_fn clone_user_data,
    sio_user_data_destroy_fn destroy_user_data) {
    if (!user_data) {
        return true;
    }
    return (clone_user_data != NULL) == (destroy_user_data != NULL);
}

static sio_status_t clone_user_data_for_owned(
    void **dst_user_data,
    sio_user_data_clone_fn *dst_clone,
    sio_user_data_destroy_fn *dst_destroy,
    void *src_user_data,
    sio_user_data_clone_fn src_clone,
    sio_user_data_destroy_fn src_destroy) {
    *dst_user_data = NULL;
    *dst_clone = NULL;
    *dst_destroy = NULL;
    if (!src_user_data) {
        return SIO_OK;
    }
    if (!src_clone) {
        /* Borrowed pointer: keep it, but never inherit a mismatched destroy hook. */
        *dst_user_data = src_user_data;
        return SIO_OK;
    }
    void *copy = src_clone(src_user_data);
    if (!copy) {
        return SIO_ERR_OOM;
    }
    *dst_user_data = copy;
    *dst_clone = src_clone;
    *dst_destroy = src_destroy;
    return SIO_OK;
}

/* Owned rule lifecycle */
sio_status_t sio_owned_input_rule_clone(sio_owned_input_rule_t *dst, const sio_owned_input_rule_t *src) {
    memset(dst, 0, sizeof(*dst));
    dst->id = sio_strdup(src->id);
    if (!dst->id ||
        sio_str_list_clone(&dst->trigger_inputs, &src->trigger_inputs) != SIO_OK ||
        sio_str_set_clone(&dst->writes, &src->writes) != SIO_OK) {
        sio_owned_input_rule_free(dst);
        return SIO_ERR_OOM;
    }
    dst->enabled = src->enabled;
    dst->evaluate = src->evaluate;
    dst->digest_user_data = src->digest_user_data;
    if (clone_user_data_for_owned(
            &dst->user_data,
            &dst->clone_user_data,
            &dst->destroy_user_data,
            src->user_data,
            src->clone_user_data,
            src->destroy_user_data) != SIO_OK) {
        sio_owned_input_rule_free(dst);
        return SIO_ERR_OOM;
    }
    return SIO_OK;
}

void sio_owned_input_rule_free(sio_owned_input_rule_t *r) {
    if (!r) {
        return;
    }
    free(r->id);
    sio_str_list_free(&r->trigger_inputs);
    sio_str_set_free(&r->writes);
    if (r->user_data && r->destroy_user_data) {
        r->destroy_user_data(r->user_data);
    }
    memset(r, 0, sizeof(*r));
}

sio_status_t sio_owned_dependent_rule_clone(
    sio_owned_dependent_rule_t *dst,
    const sio_owned_dependent_rule_t *src) {
    memset(dst, 0, sizeof(*dst));
    dst->id = sio_strdup(src->id);
    if (!dst->id ||
        sio_str_set_clone(&dst->depends_on, &src->depends_on) != SIO_OK ||
        sio_str_set_clone(&dst->writes, &src->writes) != SIO_OK) {
        sio_owned_dependent_rule_free(dst);
        return SIO_ERR_OOM;
    }
    dst->enabled = src->enabled;
    dst->evaluate = src->evaluate;
    dst->digest_user_data = src->digest_user_data;
    if (clone_user_data_for_owned(
            &dst->user_data,
            &dst->clone_user_data,
            &dst->destroy_user_data,
            src->user_data,
            src->clone_user_data,
            src->destroy_user_data) != SIO_OK) {
        sio_owned_dependent_rule_free(dst);
        return SIO_ERR_OOM;
    }
    return SIO_OK;
}

void sio_owned_dependent_rule_free(sio_owned_dependent_rule_t *r) {
    if (!r) {
        return;
    }
    free(r->id);
    sio_str_set_free(&r->depends_on);
    sio_str_set_free(&r->writes);
    if (r->user_data && r->destroy_user_data) {
        r->destroy_user_data(r->user_data);
    }
    memset(r, 0, sizeof(*r));
}

sio_status_t sio_owned_invariant_clone(sio_owned_invariant_t *dst, const sio_owned_invariant_t *src) {
    memset(dst, 0, sizeof(*dst));
    dst->id = sio_strdup(src->id);
    if (!dst->id) {
        return SIO_ERR_OOM;
    }
    dst->check = src->check;
    dst->digest_user_data = src->digest_user_data;
    if (clone_user_data_for_owned(
            &dst->user_data,
            &dst->clone_user_data,
            &dst->destroy_user_data,
            src->user_data,
            src->clone_user_data,
            src->destroy_user_data) != SIO_OK) {
        sio_owned_invariant_free(dst);
        return SIO_ERR_OOM;
    }
    return SIO_OK;
}

void sio_owned_invariant_free(sio_owned_invariant_t *inv) {
    if (!inv) {
        return;
    }
    free(inv->id);
    if (inv->user_data && inv->destroy_user_data) {
        inv->destroy_user_data(inv->user_data);
    }
    memset(inv, 0, sizeof(*inv));
}

/* WorldConfig */
sio_world_config_t *sio_world_config_create(void) {
    sio_world_config_t *cfg = (sio_world_config_t *)calloc(1, sizeof(sio_world_config_t));
    if (!cfg) {
        return NULL;
    }
    cfg->conflict_policy = SIO_CONFLICT_VALUE_MISMATCH;
    sio_kv_map_init(&cfg->default_state);
    return cfg;
}

sio_world_config_t *sio_world_config_clone(const sio_world_config_t *cfg) {
    if (!cfg) {
        return NULL;
    }
    sio_world_config_t *copy = sio_world_config_create();
    if (!copy) {
        return NULL;
    }
    copy->conflict_policy = cfg->conflict_policy;
    copy->has_default_state = cfg->has_default_state;
    if (cfg->has_default_state && sio_kv_map_clone(&copy->default_state, &cfg->default_state) != SIO_OK) {
        sio_world_config_destroy(copy);
        return NULL;
    }

    if (cfg->input_rule_count > 0) {
        copy->input_rules =
            (sio_owned_input_rule_t *)calloc(cfg->input_rule_count, sizeof(sio_owned_input_rule_t));
        if (!copy->input_rules) {
            sio_world_config_destroy(copy);
            return NULL;
        }
        copy->input_rule_capacity = cfg->input_rule_count;
        for (size_t i = 0; i < cfg->input_rule_count; ++i) {
            if (sio_owned_input_rule_clone(&copy->input_rules[i], &cfg->input_rules[i]) != SIO_OK) {
                sio_world_config_destroy(copy);
                return NULL;
            }
            copy->input_rule_count++;
        }
    }

    if (cfg->dependent_rule_count > 0) {
        copy->dependent_rules =
            (sio_owned_dependent_rule_t *)calloc(cfg->dependent_rule_count, sizeof(sio_owned_dependent_rule_t));
        if (!copy->dependent_rules) {
            sio_world_config_destroy(copy);
            return NULL;
        }
        copy->dependent_rule_capacity = cfg->dependent_rule_count;
        for (size_t i = 0; i < cfg->dependent_rule_count; ++i) {
            if (sio_owned_dependent_rule_clone(&copy->dependent_rules[i], &cfg->dependent_rules[i]) != SIO_OK) {
                sio_world_config_destroy(copy);
                return NULL;
            }
            copy->dependent_rule_count++;
        }
    }

    if (cfg->invariant_count > 0) {
        copy->invariants = (sio_owned_invariant_t *)calloc(cfg->invariant_count, sizeof(sio_owned_invariant_t));
        if (!copy->invariants) {
            sio_world_config_destroy(copy);
            return NULL;
        }
        copy->invariant_capacity = cfg->invariant_count;
        for (size_t i = 0; i < cfg->invariant_count; ++i) {
            if (sio_owned_invariant_clone(&copy->invariants[i], &cfg->invariants[i]) != SIO_OK) {
                sio_world_config_destroy(copy);
                return NULL;
            }
            copy->invariant_count++;
        }
    }

    return copy;
}

void sio_world_config_destroy(sio_world_config_t *cfg) {
    if (!cfg) {
        return;
    }
    sio_kv_map_free(&cfg->default_state);
    for (size_t i = 0; i < cfg->input_rule_count; ++i) {
        sio_owned_input_rule_free(&cfg->input_rules[i]);
    }
    free(cfg->input_rules);
    for (size_t i = 0; i < cfg->dependent_rule_count; ++i) {
        sio_owned_dependent_rule_free(&cfg->dependent_rules[i]);
    }
    free(cfg->dependent_rules);
    for (size_t i = 0; i < cfg->invariant_count; ++i) {
        sio_owned_invariant_free(&cfg->invariants[i]);
    }
    free(cfg->invariants);
    free(cfg);
}

void sio_world_config_set_conflict_policy(sio_world_config_t *cfg, sio_conflict_policy_t policy) {
    if (cfg) {
        cfg->conflict_policy = policy;
    }
}

sio_conflict_policy_t sio_world_config_conflict_policy(const sio_world_config_t *cfg) {
    return cfg ? cfg->conflict_policy : SIO_CONFLICT_VALUE_MISMATCH;
}

sio_status_t sio_world_config_set_default_state(
    sio_world_config_t *cfg,
    const sio_kv_map_t *defaults,
    sio_error_t *err) {
    if (!cfg || !defaults) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in set_default_state");
        return SIO_ERR_INVALID_ARG;
    }
    sio_kv_map_t copy;
    const sio_status_t st = sio_kv_map_clone(&copy, defaults);
    if (st != SIO_OK) {
        sio_error_set(err, st, "Out of memory cloning default_state");
        return st;
    }
    sio_kv_map_free(&cfg->default_state);
    cfg->default_state = copy;
    cfg->has_default_state = true;
    return SIO_OK;
}

sio_status_t sio_world_config_add_input_rule(
    sio_world_config_t *cfg,
    const sio_input_rule_desc_t *desc,
    sio_error_t *err) {
    if (!cfg || !desc || !desc->id || desc->id[0] == '\0' || !desc->evaluate ||
        !desc->trigger_inputs || desc->trigger_count == 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid sio_input_rule_desc_t");
        return SIO_ERR_INVALID_ARG;
    }
    if (!user_data_hooks_valid(desc->user_data, desc->clone_user_data, desc->destroy_user_data)) {
        sio_error_set(
            err,
            SIO_ERR_INVALID_ARG,
            "Input rule '%s': user_data requires both clone_user_data and destroy_user_data",
            desc->id);
        return SIO_ERR_INVALID_ARG;
    }
    if (desc->write_count > 0 && !desc->writes) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Input rule '%s': writes is NULL with write_count > 0", desc->id);
        return SIO_ERR_INVALID_ARG;
    }

    sio_owned_input_rule_t owned;
    memset(&owned, 0, sizeof(owned));
    sio_str_list_init(&owned.trigger_inputs);
    sio_str_set_init(&owned.writes);
    owned.id = sio_strdup(desc->id);
    owned.enabled = desc->enabled;
    owned.evaluate = desc->evaluate;
    owned.digest_user_data = desc->digest_user_data;

    if (!owned.id) {
        sio_owned_input_rule_free(&owned);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying input rule id");
        return SIO_ERR_OOM;
    }
    for (size_t i = 0; i < desc->trigger_count; ++i) {
        if (!desc->trigger_inputs[i] || desc->trigger_inputs[i][0] == '\0') {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid trigger_input in rule '%s'", desc->id);
            return SIO_ERR_INVALID_ARG;
        }
        const sio_status_t pst = sio_str_list_push(&owned.trigger_inputs, desc->trigger_inputs[i]);
        if (pst != SIO_OK) {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, pst, "Out of memory copying trigger_input for rule '%s'", desc->id);
            return pst;
        }
    }
    for (size_t i = 0; i < desc->write_count; ++i) {
        if (!desc->writes[i] || desc->writes[i][0] == '\0') {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid write key in rule '%s'", desc->id);
            return SIO_ERR_INVALID_ARG;
        }
        const sio_status_t wst = sio_str_set_add(&owned.writes, desc->writes[i]);
        if (wst != SIO_OK) {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, wst, "Out of memory copying write key for rule '%s'", desc->id);
            return wst;
        }
    }
    if (desc->user_data && desc->clone_user_data) {
        owned.user_data = desc->clone_user_data(desc->user_data);
        if (!owned.user_data) {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning user_data for rule '%s'", desc->id);
            return SIO_ERR_OOM;
        }
        owned.clone_user_data = desc->clone_user_data;
        owned.destroy_user_data = desc->destroy_user_data;
    } else if (desc->user_data) {
        /* Both hooks are NULL: borrowed, non-owning user_data. */
        owned.user_data = desc->user_data;
    }

    if (cfg->input_rule_count == cfg->input_rule_capacity) {
        const size_t new_cap = cfg->input_rule_capacity == 0 ? 8 : cfg->input_rule_capacity * 2;
        sio_owned_input_rule_t *arr = (sio_owned_input_rule_t *)realloc(
            cfg->input_rules, new_cap * sizeof(sio_owned_input_rule_t));
        if (!arr) {
            sio_owned_input_rule_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory growing input rule array");
            return SIO_ERR_OOM;
        }
        cfg->input_rules = arr;
        cfg->input_rule_capacity = new_cap;
    }
    cfg->input_rules[cfg->input_rule_count++] = owned;
    return SIO_OK;
}

sio_status_t sio_world_config_add_dependent_rule(
    sio_world_config_t *cfg,
    const sio_dependent_rule_desc_t *desc,
    sio_error_t *err) {
    if (!cfg || !desc || !desc->id || desc->id[0] == '\0' || !desc->evaluate ||
        !desc->depends_on || desc->depends_count == 0) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid sio_dependent_rule_desc_t");
        return SIO_ERR_INVALID_ARG;
    }
    if (!user_data_hooks_valid(desc->user_data, desc->clone_user_data, desc->destroy_user_data)) {
        sio_error_set(
            err,
            SIO_ERR_INVALID_ARG,
            "Dependent rule '%s': user_data requires both clone_user_data and destroy_user_data",
            desc->id);
        return SIO_ERR_INVALID_ARG;
    }
    if (desc->write_count > 0 && !desc->writes) {
        sio_error_set(
            err, SIO_ERR_INVALID_ARG, "Dependent rule '%s': writes is NULL with write_count > 0", desc->id);
        return SIO_ERR_INVALID_ARG;
    }

    sio_owned_dependent_rule_t owned;
    memset(&owned, 0, sizeof(owned));
    sio_str_set_init(&owned.depends_on);
    sio_str_set_init(&owned.writes);
    owned.id = sio_strdup(desc->id);
    owned.enabled = desc->enabled;
    owned.evaluate = desc->evaluate;
    owned.digest_user_data = desc->digest_user_data;

    if (!owned.id) {
        sio_owned_dependent_rule_free(&owned);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying dependent rule id");
        return SIO_ERR_OOM;
    }
    for (size_t i = 0; i < desc->depends_count; ++i) {
        if (!desc->depends_on[i] || desc->depends_on[i][0] == '\0') {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid depends_on key in rule '%s'", desc->id);
            return SIO_ERR_INVALID_ARG;
        }
        const sio_status_t dst = sio_str_set_add(&owned.depends_on, desc->depends_on[i]);
        if (dst != SIO_OK) {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, dst, "Out of memory copying depends_on key for rule '%s'", desc->id);
            return dst;
        }
    }
    for (size_t i = 0; i < desc->write_count; ++i) {
        if (!desc->writes[i] || desc->writes[i][0] == '\0') {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid write key in rule '%s'", desc->id);
            return SIO_ERR_INVALID_ARG;
        }
        const sio_status_t wst = sio_str_set_add(&owned.writes, desc->writes[i]);
        if (wst != SIO_OK) {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, wst, "Out of memory copying write key for rule '%s'", desc->id);
            return wst;
        }
    }
    if (desc->user_data && desc->clone_user_data) {
        owned.user_data = desc->clone_user_data(desc->user_data);
        if (!owned.user_data) {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning user_data for rule '%s'", desc->id);
            return SIO_ERR_OOM;
        }
        owned.clone_user_data = desc->clone_user_data;
        owned.destroy_user_data = desc->destroy_user_data;
    } else if (desc->user_data) {
        /* Both hooks are NULL: borrowed, non-owning user_data. */
        owned.user_data = desc->user_data;
    }

    if (cfg->dependent_rule_count == cfg->dependent_rule_capacity) {
        const size_t new_cap = cfg->dependent_rule_capacity == 0 ? 8 : cfg->dependent_rule_capacity * 2;
        sio_owned_dependent_rule_t *arr = (sio_owned_dependent_rule_t *)realloc(
            cfg->dependent_rules, new_cap * sizeof(sio_owned_dependent_rule_t));
        if (!arr) {
            sio_owned_dependent_rule_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory growing dependent rule array");
            return SIO_ERR_OOM;
        }
        cfg->dependent_rules = arr;
        cfg->dependent_rule_capacity = new_cap;
    }
    cfg->dependent_rules[cfg->dependent_rule_count++] = owned;
    return SIO_OK;
}

sio_status_t sio_world_config_add_invariant(
    sio_world_config_t *cfg,
    const sio_invariant_desc_t *desc,
    sio_error_t *err) {
    if (!cfg || !desc || !desc->id || desc->id[0] == '\0' || !desc->check) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid sio_invariant_desc_t");
        return SIO_ERR_INVALID_ARG;
    }
    if (!user_data_hooks_valid(desc->user_data, desc->clone_user_data, desc->destroy_user_data)) {
        sio_error_set(
            err,
            SIO_ERR_INVALID_ARG,
            "Invariant '%s': user_data requires both clone_user_data and destroy_user_data",
            desc->id);
        return SIO_ERR_INVALID_ARG;
    }

    sio_owned_invariant_t owned;
    memset(&owned, 0, sizeof(owned));
    owned.id = sio_strdup(desc->id);
    if (!owned.id) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying invariant id");
        return SIO_ERR_OOM;
    }
    owned.check = desc->check;
    owned.digest_user_data = desc->digest_user_data;
    if (desc->user_data && desc->clone_user_data) {
        owned.user_data = desc->clone_user_data(desc->user_data);
        if (!owned.user_data) {
            sio_owned_invariant_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory cloning user_data for invariant '%s'", desc->id);
            return SIO_ERR_OOM;
        }
        owned.clone_user_data = desc->clone_user_data;
        owned.destroy_user_data = desc->destroy_user_data;
    } else if (desc->user_data) {
        /* Both hooks are NULL: borrowed, non-owning user_data. */
        owned.user_data = desc->user_data;
    }

    if (cfg->invariant_count == cfg->invariant_capacity) {
        const size_t new_cap = cfg->invariant_capacity == 0 ? 4 : cfg->invariant_capacity * 2;
        sio_owned_invariant_t *arr =
            (sio_owned_invariant_t *)realloc(cfg->invariants, new_cap * sizeof(sio_owned_invariant_t));
        if (!arr) {
            sio_owned_invariant_free(&owned);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory growing invariant array");
            return SIO_ERR_OOM;
        }
        cfg->invariants = arr;
        cfg->invariant_capacity = new_cap;
    }
    cfg->invariants[cfg->invariant_count++] = owned;
    return SIO_OK;
}

/* JSON config parsing helpers */

static sio_status_t parse_string_list_cjson(
    const cJSON *j,
    const char *field_name,
    sio_str_list_t *out,
    sio_error_t *err) {
    sio_str_list_init(out);
    if (cJSON_IsString(j)) {
        if (!j->valuestring || j->valuestring[0] == '\0') {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Field '%s' cannot be empty", field_name);
            return SIO_ERR_JSON_PARSE;
        }
        const sio_status_t st = sio_str_list_push(out, j->valuestring);
        if (st != SIO_OK) {
            sio_error_set(err, st, "Out of memory copying field '%s'", field_name);
        }
        return st;
    }
    if (!cJSON_IsArray(j)) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Field '%s' must be string or array", field_name);
        return SIO_ERR_JSON_PARSE;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, j) {
        if (!cJSON_IsString(item) || !item->valuestring || item->valuestring[0] == '\0') {
            sio_str_list_free(out);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Field '%s' items must be non-empty strings", field_name);
            return SIO_ERR_JSON_PARSE;
        }
        const sio_status_t st = sio_str_list_push(out, item->valuestring);
        if (st != SIO_OK) {
            sio_str_list_free(out);
            sio_error_set(err, st, "Out of memory copying field '%s' item", field_name);
            return st;
        }
    }
    return SIO_OK;
}

static sio_status_t parse_decl_program(const cJSON *rj, decl_program_t **out_prog, sio_error_t *err) {
    decl_program_t *prog = (decl_program_t *)calloc(1, sizeof(decl_program_t));
    if (!prog) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating rule program");
        return SIO_ERR_OOM;
    }

    const cJSON *when_j = cJSON_GetObjectItemCaseSensitive(rj, "when");
    if (when_j) {
        if (!cJSON_IsArray(when_j)) {
            decl_program_free(prog);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule 'when' must be an array");
            return SIO_ERR_JSON_PARSE;
        }
        const size_t n = (size_t)cJSON_GetArraySize(when_j);
        if (n > 0) {
            prog->conditions = (decl_cond_t *)calloc(n, sizeof(decl_cond_t));
            if (!prog->conditions) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating rule conditions");
                return SIO_ERR_OOM;
            }
        }
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, when_j) {
            const cJSON *op_j = cJSON_GetObjectItemCaseSensitive(item, "op");
            const cJSON *key_j = cJSON_GetObjectItemCaseSensitive(item, "key");
            if (!cJSON_IsObject(item) || !cJSON_IsString(op_j) || !op_j->valuestring ||
                op_j->valuestring[0] == '\0' || !cJSON_IsString(key_j) || !key_j->valuestring ||
                key_j->valuestring[0] == '\0') {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Each 'when' entry requires non-empty string 'op' and 'key'");
                return SIO_ERR_JSON_PARSE;
            }
            const char *op_str = op_j->valuestring;
            const bool no_val_op =
                strcmp(op_str, "changed") == 0 || strcmp(op_str, "exists") == 0 ||
                strcmp(op_str, "not_exists") == 0 || strcmp(op_str, "payload_exists") == 0;
            const bool needs_val_op =
                strcmp(op_str, "payload_equals") == 0 || strcmp(op_str, "equals") == 0 ||
                strcmp(op_str, "not_equals") == 0 || strcmp(op_str, "gt") == 0 ||
                strcmp(op_str, "gte") == 0 || strcmp(op_str, "lt") == 0 || strcmp(op_str, "lte") == 0;
            const bool numeric_cmp_op =
                strcmp(op_str, "gt") == 0 || strcmp(op_str, "gte") == 0 ||
                strcmp(op_str, "lt") == 0 || strcmp(op_str, "lte") == 0;
            if (!no_val_op && !needs_val_op) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown condition operator '%s'", op_str);
                return SIO_ERR_JSON_PARSE;
            }
            decl_cond_t *c = &prog->conditions[prog->condition_count++];
            c->op = sio_strdup(op_str);
            c->key = sio_strdup(key_j->valuestring);
            if (!c->op || !c->key) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory copying condition operator/key");
                return SIO_ERR_OOM;
            }
            const cJSON *val_j = cJSON_GetObjectItemCaseSensitive(item, "value");
            if (needs_val_op && !val_j) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Condition '%s' requires 'value'", op_str);
                return SIO_ERR_JSON_PARSE;
            }
            if (val_j) {
                c->has_value = true;
                const sio_status_t vst = sio_value_from_cjson(val_j, &c->value, err);
                if (vst != SIO_OK) {
                    decl_program_free(prog);
                    return vst;
                }
                /* Ordering comparisons only make sense on numeric operands; a
                 * tagged typed value that decodes to INT/DOUBLE is accepted. */
                if (numeric_cmp_op && c->value.kind != SIO_VAL_INT && c->value.kind != SIO_VAL_DOUBLE) {
                    decl_program_free(prog);
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Condition '%s' requires numeric 'value'", op_str);
                    return SIO_ERR_JSON_PARSE;
                }
            }
        }
    }

    const cJSON *act_j = cJSON_GetObjectItemCaseSensitive(rj, "actions");
    if (act_j) {
        if (!cJSON_IsArray(act_j)) {
            decl_program_free(prog);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule 'actions' must be an array");
            return SIO_ERR_JSON_PARSE;
        }
        const size_t n = (size_t)cJSON_GetArraySize(act_j);
        if (n > 0) {
            prog->actions = (decl_action_t *)calloc(n, sizeof(decl_action_t));
            if (!prog->actions) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating rule actions");
                return SIO_ERR_OOM;
            }
        }
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, act_j) {
            const cJSON *op_j = cJSON_GetObjectItemCaseSensitive(item, "op");
            if (!cJSON_IsObject(item) || !cJSON_IsString(op_j) || !op_j->valuestring ||
                op_j->valuestring[0] == '\0') {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Each action requires non-empty string 'op'");
                return SIO_ERR_JSON_PARSE;
            }
            decl_action_t *a = &prog->actions[prog->action_count++];
            a->op = sio_strdup(op_j->valuestring);
            a->step = 1;
            if (!a->op) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory copying action operator");
                return SIO_ERR_OOM;
            }
            /* 'by' belongs to 'increment', but any action carrying it is still
             * validated so malformed values cannot pass through unnoticed. */
            const cJSON *by_j = cJSON_GetObjectItemCaseSensitive(item, "by");
            if (by_j) {
                sio_value_t by_value = sio_value_null();
                const sio_status_t bst = sio_value_from_cjson(by_j, &by_value, err);
                if (bst != SIO_OK) {
                    decl_program_free(prog);
                    return bst;
                }
                if (by_value.kind != SIO_VAL_INT) {
                    sio_value_free(&by_value);
                    decl_program_free(prog);
                    sio_error_set(
                        err,
                        SIO_ERR_JSON_PARSE,
                        "Action 'by' must be an integer (use a typed i64 value beyond 2^53)");
                    return SIO_ERR_JSON_PARSE;
                }
                a->step = by_value.as.int_val;
                sio_value_free(&by_value);
            }
            if (strcmp(a->op, "fail") == 0) {
                const cJSON *rs_j = cJSON_GetObjectItemCaseSensitive(item, "reason");
                a->reason = sio_strdup(
                    cJSON_IsString(rs_j) && rs_j->valuestring ? rs_j->valuestring : "declarative rule rejected");
                if (!a->reason) {
                    decl_program_free(prog);
                    sio_error_set(err, SIO_ERR_OOM, "Out of memory copying action reason");
                    return SIO_ERR_OOM;
                }
            } else if (strcmp(a->op, "erase") == 0 || strcmp(a->op, "toggle") == 0 ||
                       strcmp(a->op, "increment") == 0 || strcmp(a->op, "set") == 0) {
                const cJSON *key_j = cJSON_GetObjectItemCaseSensitive(item, "key");
                if (!cJSON_IsString(key_j) || !key_j->valuestring || key_j->valuestring[0] == '\0') {
                    sio_error_set(
                        err, SIO_ERR_JSON_PARSE, "Action '%s' requires non-empty string 'key'", op_j->valuestring);
                    decl_program_free(prog);
                    return SIO_ERR_JSON_PARSE;
                }
                a->key = sio_strdup(key_j->valuestring);
                if (!a->key) {
                    decl_program_free(prog);
                    sio_error_set(err, SIO_ERR_OOM, "Out of memory copying action key");
                    return SIO_ERR_OOM;
                }
                const cJSON *fk_j = cJSON_GetObjectItemCaseSensitive(item, "from_key");
                if (fk_j) {
                    if (!cJSON_IsString(fk_j) || !fk_j->valuestring || fk_j->valuestring[0] == '\0') {
                        decl_program_free(prog);
                        sio_error_set(err, SIO_ERR_JSON_PARSE, "Action 'from_key' must be a non-empty string");
                        return SIO_ERR_JSON_PARSE;
                    }
                    a->from_key = sio_strdup(fk_j->valuestring);
                    if (!a->from_key) {
                        decl_program_free(prog);
                        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying action from_key");
                        return SIO_ERR_OOM;
                    }
                }
                const cJSON *fp_j = cJSON_GetObjectItemCaseSensitive(item, "from_payload");
                if (fp_j) {
                    if (!cJSON_IsString(fp_j) || !fp_j->valuestring || fp_j->valuestring[0] == '\0') {
                        decl_program_free(prog);
                        sio_error_set(err, SIO_ERR_JSON_PARSE, "Action 'from_payload' must be a non-empty string");
                        return SIO_ERR_JSON_PARSE;
                    }
                    a->from_payload = sio_strdup(fp_j->valuestring);
                    if (!a->from_payload) {
                        decl_program_free(prog);
                        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying action from_payload");
                        return SIO_ERR_OOM;
                    }
                }
                const cJSON *val_j = cJSON_GetObjectItemCaseSensitive(item, "value");
                if (val_j) {
                    a->has_value = true;
                    const sio_status_t vst = sio_value_from_cjson(val_j, &a->value, err);
                    if (vst != SIO_OK) {
                        decl_program_free(prog);
                        return vst;
                    }
                }
                if (strcmp(a->op, "set") == 0 && !a->has_value && !a->from_key && !a->from_payload) {
                    decl_program_free(prog);
                    sio_error_set(
                        err, SIO_ERR_JSON_PARSE, "Action 'set' requires 'value', 'from_key', or 'from_payload'");
                    return SIO_ERR_JSON_PARSE;
                }
            } else {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown action operator '%s'", op_j->valuestring);
                decl_program_free(prog);
                return SIO_ERR_JSON_PARSE;
            }
        }
    }

    const cJSON *emit_j = cJSON_GetObjectItemCaseSensitive(rj, "emit");
    if (emit_j) {
        if (!cJSON_IsArray(emit_j)) {
            decl_program_free(prog);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule 'emit' must be an array");
            return SIO_ERR_JSON_PARSE;
        }
        const size_t n = (size_t)cJSON_GetArraySize(emit_j);
        if (n > 0) {
            prog->emits = (decl_emit_t *)calloc(n, sizeof(decl_emit_t));
            if (!prog->emits) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating rule emits");
                return SIO_ERR_OOM;
            }
        }
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, emit_j) {
            const cJSON *type_j = cJSON_GetObjectItemCaseSensitive(item, "type");
            if (!cJSON_IsObject(item) || !cJSON_IsString(type_j) || !type_j->valuestring ||
                type_j->valuestring[0] == '\0') {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Each 'emit' requires non-empty string 'type'");
                return SIO_ERR_JSON_PARSE;
            }
            decl_emit_t *em = &prog->emits[prog->emit_count++];
            sio_kv_map_init(&em->payload);
            em->type = sio_strdup(type_j->valuestring);
            if (!em->type) {
                decl_program_free(prog);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory copying emit type");
                return SIO_ERR_OOM;
            }
            const cJSON *pj = cJSON_GetObjectItemCaseSensitive(item, "payload");
            if (pj && !cJSON_IsNull(pj)) {
                const sio_status_t pst = sio_kv_map_from_cjson(pj, &em->payload, err);
                if (pst != SIO_OK) {
                    decl_program_free(prog);
                    return pst;
                }
            }
            const cJSON *pfk = cJSON_GetObjectItemCaseSensitive(item, "payload_from_key");
            if (pfk) {
                if (!cJSON_IsObject(pfk)) {
                    decl_program_free(prog);
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Emit 'payload_from_key' must be an object");
                    return SIO_ERR_JSON_PARSE;
                }
                const size_t bn = (size_t)cJSON_GetArraySize(pfk);
                if (bn > 0) {
                    em->bindings = (decl_payload_bind_t *)calloc(bn, sizeof(decl_payload_bind_t));
                    if (!em->bindings) {
                        decl_program_free(prog);
                        sio_error_set(
                            err, SIO_ERR_OOM, "Out of memory allocating 'payload_from_key' bindings");
                        return SIO_ERR_OOM;
                    }
                }
                const cJSON *b = NULL;
                cJSON_ArrayForEach(b, pfk) {
                    if (!cJSON_IsString(b) || !b->valuestring || b->valuestring[0] == '\0' ||
                        !b->string || b->string[0] == '\0') {
                        decl_program_free(prog);
                        sio_error_set(
                            err,
                            SIO_ERR_JSON_PARSE,
                            "Emit 'payload_from_key' must map non-empty field names to non-empty strings");
                        return SIO_ERR_JSON_PARSE;
                    }
                    const size_t bi = em->binding_count;
                    em->bindings[bi].out_field = sio_strdup(b->string);
                    em->bindings[bi].state_key = sio_strdup(b->valuestring);
                    /* Count the slot before checking so decl_program_free can
                     * release whichever of the two copies succeeded. */
                    em->binding_count = bi + 1;
                    if (!em->bindings[bi].out_field || !em->bindings[bi].state_key) {
                        decl_program_free(prog);
                        sio_error_set(
                            err,
                            SIO_ERR_OOM,
                            "Out of memory copying 'payload_from_key' binding");
                        return SIO_ERR_OOM;
                    }
                }
            }
        }
    }

    *out_prog = prog;
    return SIO_OK;
}

sio_status_t sio_world_config_from_json_string(
    const char *json_text,
    const sio_rule_registry_t *registry_or_null,
    sio_world_config_t **out_cfg,
    sio_error_t *err) {
    if (!json_text || !out_cfg) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Null argument in sio_world_config_from_json_string");
        return SIO_ERR_INVALID_ARG;
    }
    if (strlen(json_text) > 4U * 1024U * 1024U) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldConfig JSON exceeds 4 MiB limit");
        return SIO_ERR_JSON_PARSE;
    }
    *out_cfg = NULL;

    cJSON *root = cJSON_ParseWithOpts(json_text, NULL, true);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WorldConfig JSON");
        return SIO_ERR_JSON_PARSE;
    }

    sio_world_config_t *cfg = sio_world_config_create();
    if (!cfg) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory creating WorldConfig");
        return SIO_ERR_OOM;
    }

    const cJSON *cp_j = cJSON_GetObjectItemCaseSensitive(root, "conflict_policy");
    if (cp_j) {
        if (!cJSON_IsString(cp_j) || !cp_j->valuestring) {
            sio_world_config_destroy(cfg);
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "'conflict_policy' must be a string");
            return SIO_ERR_JSON_PARSE;
        }
        if (strcmp(cp_j->valuestring, "value_mismatch") == 0) {
            cfg->conflict_policy = SIO_CONFLICT_VALUE_MISMATCH;
        } else if (strcmp(cp_j->valuestring, "single_writer") == 0) {
            cfg->conflict_policy = SIO_CONFLICT_SINGLE_WRITER;
        } else {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown conflict_policy: %s", cp_j->valuestring);
            sio_world_config_destroy(cfg);
            cJSON_Delete(root);
            return SIO_ERR_JSON_PARSE;
        }
    }

    const cJSON *ds_j = cJSON_GetObjectItemCaseSensitive(root, "default_state");
    if (ds_j && !cJSON_IsNull(ds_j)) {
        sio_kv_map_t defaults;
        sio_kv_map_init(&defaults);
        sio_status_t dst = sio_kv_map_from_cjson(ds_j, &defaults, err);
        if (dst == SIO_OK) {
            dst = sio_world_config_set_default_state(cfg, &defaults, err);
        }
        sio_kv_map_free(&defaults);
        if (dst != SIO_OK) {
            sio_world_config_destroy(cfg);
            cJSON_Delete(root);
            return dst;
        }
    }

    const cJSON *rules_j = cJSON_GetObjectItemCaseSensitive(root, "rules");
    if (rules_j) {
        if (!cJSON_IsArray(rules_j)) {
            sio_world_config_destroy(cfg);
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldConfig 'rules' must be an array");
            return SIO_ERR_JSON_PARSE;
        }
        const cJSON *rj = NULL;
        cJSON_ArrayForEach(rj, rules_j) {
            const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(rj, "id");
            const cJSON *kind_j = cJSON_GetObjectItemCaseSensitive(rj, "kind");
            if (!cJSON_IsObject(rj) || !cJSON_IsString(id_j) || !id_j->valuestring ||
                id_j->valuestring[0] == '\0' || !cJSON_IsString(kind_j) || !kind_j->valuestring ||
                kind_j->valuestring[0] == '\0') {
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule requires non-empty string 'id' and 'kind'");
                return SIO_ERR_JSON_PARSE;
            }
            const char *id = id_j->valuestring;
            const char *kind = kind_j->valuestring;
            const bool kind_is_input = strcmp(kind, "input") == 0;
            const bool kind_is_dependent = strcmp(kind, "dependent") == 0;
            if (!kind_is_input && !kind_is_dependent) {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown rule kind '%s'", kind);
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                return SIO_ERR_JSON_PARSE;
            }

            bool enabled = true;
            const cJSON *en_j = cJSON_GetObjectItemCaseSensitive(rj, "enabled");
            if (en_j) {
                if (!cJSON_IsBool(en_j)) {
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule '%s' field 'enabled' must be a boolean", id);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                enabled = cJSON_IsTrue(en_j);
            }

            const cJSON *handler_j = cJSON_GetObjectItemCaseSensitive(rj, "handler");
            if (handler_j) {
                if (!cJSON_IsString(handler_j) || !handler_j->valuestring || handler_j->valuestring[0] == '\0') {
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Rule 'handler' must be a non-empty string");
                    return SIO_ERR_JSON_PARSE;
                }
                const cJSON *params_j = cJSON_GetObjectItemCaseSensitive(rj, "params");
                char *params_str = NULL;
                if (params_j) {
                    params_str = cJSON_PrintUnformatted(params_j);
                } else {
                    params_str = sio_strdup("{}");
                }
                if (!params_str) {
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    sio_error_set(err, SIO_ERR_OOM, "Out of memory serializing rule 'params'");
                    return SIO_ERR_OOM;
                }
                sio_status_t fst = SIO_ERR_NOT_FOUND;
                if (kind_is_input && registry_or_null) {
                    for (size_t fi = 0; fi < registry_or_null->input_count; ++fi) {
                        if (strcmp(registry_or_null->input_factories[fi].handler_name, handler_j->valuestring) == 0) {
                            fst = registry_or_null->input_factories[fi].factory(
                                id,
                                params_str,
                                cfg,
                                enabled,
                                registry_or_null->input_factories[fi].user_data,
                                err);
                            break;
                        }
                    }
                } else if (kind_is_dependent && registry_or_null) {
                    for (size_t fi = 0; fi < registry_or_null->dependent_count; ++fi) {
                        if (strcmp(registry_or_null->dependent_factories[fi].handler_name, handler_j->valuestring) == 0) {
                            fst = registry_or_null->dependent_factories[fi].factory(
                                id,
                                params_str,
                                cfg,
                                enabled,
                                registry_or_null->dependent_factories[fi].user_data,
                                err);
                            break;
                        }
                    }
                }
                if (params_j) {
                    cJSON_free(params_str);
                } else {
                    free(params_str);
                }
                if (fst != SIO_OK) {
                    if (fst == SIO_ERR_NOT_FOUND) {
                        sio_error_set(err, SIO_ERR_NOT_FOUND, "Unknown rule handler '%s'", handler_j->valuestring);
                    }
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return fst;
                }
                continue;
            }

            decl_program_t *prog = NULL;
            const sio_status_t pst = parse_decl_program(rj, &prog, err);
            if (pst != SIO_OK) {
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                return pst;
            }

            sio_str_list_t writes_list;
            sio_str_list_init(&writes_list);
            const cJSON *wj = cJSON_GetObjectItemCaseSensitive(rj, "writes");
            if (wj) {
                const sio_status_t wst = parse_string_list_cjson(wj, "writes", &writes_list, err);
                if (wst != SIO_OK) {
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return wst;
                }
            }

            if (kind_is_input) {
                const cJSON *on_in = cJSON_GetObjectItemCaseSensitive(rj, "on_input");
                if (!on_in) {
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Input rule '%s' requires 'on_input'", id);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                sio_str_list_t trig_list;
                sio_str_list_init(&trig_list);
                const sio_status_t tst = parse_string_list_cjson(on_in, "on_input", &trig_list, err);
                if (tst != SIO_OK) {
                    sio_str_list_free(&trig_list);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return tst;
                }
                if (trig_list.count == 0) {
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Input rule '%s' requires at least one 'on_input'", id);
                    sio_str_list_free(&trig_list);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                const sio_input_rule_desc_t desc = {
                    .id = id,
                    .trigger_inputs = (const char *const *)trig_list.items,
                    .trigger_count = trig_list.count,
                    .writes = (const char *const *)writes_list.items,
                    .write_count = writes_list.count,
                    .enabled = enabled,
                    .evaluate = eval_decl_input_rule,
                    .user_data = prog,
                    .clone_user_data = decl_program_clone,
                    .destroy_user_data = decl_program_free,
                    .digest_user_data = decl_program_digest,
                };
                const sio_status_t ast = sio_world_config_add_input_rule(cfg, &desc, err);
                decl_program_free(prog);
                sio_str_list_free(&trig_list);
                sio_str_list_free(&writes_list);
                if (ast != SIO_OK) {
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return ast;
                }
            } else if (kind_is_dependent) {
                const cJSON *dep_j = cJSON_GetObjectItemCaseSensitive(rj, "depends_on");
                if (!dep_j) {
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Dependent rule '%s' requires 'depends_on'", id);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                sio_str_list_t dep_list;
                sio_str_list_init(&dep_list);
                const sio_status_t dst = parse_string_list_cjson(dep_j, "depends_on", &dep_list, err);
                if (dst != SIO_OK) {
                    sio_str_list_free(&dep_list);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return dst;
                }
                if (dep_list.count == 0) {
                    sio_error_set(
                        err, SIO_ERR_JSON_PARSE, "Dependent rule '%s' requires at least one 'depends_on'", id);
                    sio_str_list_free(&dep_list);
                    sio_str_list_free(&writes_list);
                    decl_program_free(prog);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                const sio_dependent_rule_desc_t desc = {
                    .id = id,
                    .depends_on = (const char *const *)dep_list.items,
                    .depends_count = dep_list.count,
                    .writes = (const char *const *)writes_list.items,
                    .write_count = writes_list.count,
                    .enabled = enabled,
                    .evaluate = eval_decl_dependent_rule,
                    .user_data = prog,
                    .clone_user_data = decl_program_clone,
                    .destroy_user_data = decl_program_free,
                    .digest_user_data = decl_program_digest,
                };
                const sio_status_t ast = sio_world_config_add_dependent_rule(cfg, &desc, err);
                decl_program_free(prog);
                sio_str_list_free(&dep_list);
                sio_str_list_free(&writes_list);
                if (ast != SIO_OK) {
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return ast;
                }
            } else {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown rule kind '%s'", kind);
                sio_str_list_free(&writes_list);
                decl_program_free(prog);
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                return SIO_ERR_JSON_PARSE;
            }
        }
    }

    const cJSON *invs_j = cJSON_GetObjectItemCaseSensitive(root, "invariants");
    if (invs_j) {
        if (!cJSON_IsArray(invs_j)) {
            sio_world_config_destroy(cfg);
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WorldConfig 'invariants' must be an array");
            return SIO_ERR_JSON_PARSE;
        }
        const cJSON *ij = NULL;
        cJSON_ArrayForEach(ij, invs_j) {
            const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(ij, "id");
            const cJSON *key_j = cJSON_GetObjectItemCaseSensitive(ij, "key");
            const cJSON *op_j = cJSON_GetObjectItemCaseSensitive(ij, "op");
            if (!cJSON_IsObject(ij) || !cJSON_IsString(id_j) || !id_j->valuestring ||
                id_j->valuestring[0] == '\0' || !cJSON_IsString(key_j) || !key_j->valuestring ||
                key_j->valuestring[0] == '\0' || !cJSON_IsString(op_j) || !op_j->valuestring ||
                op_j->valuestring[0] == '\0') {
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Invariant requires non-empty string 'id', 'key', 'op'");
                return SIO_ERR_JSON_PARSE;
            }
            decl_invariant_ctx_t *ctx = (decl_invariant_ctx_t *)calloc(1, sizeof(decl_invariant_ctx_t));
            if (!ctx) {
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating invariant context");
                return SIO_ERR_OOM;
            }
            ctx->key = sio_strdup(key_j->valuestring);
            ctx->op = sio_strdup(op_j->valuestring);
            if (!ctx->key || !ctx->op) {
                decl_invariant_free(ctx);
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                sio_error_set(err, SIO_ERR_OOM, "Out of memory copying invariant key/op");
                return SIO_ERR_OOM;
            }
            if (strcmp(ctx->op, "between") == 0) {
                const cJSON *min_j = cJSON_GetObjectItemCaseSensitive(ij, "min");
                const cJSON *max_j = cJSON_GetObjectItemCaseSensitive(ij, "max");
                if (!cJSON_IsNumber(min_j) || !cJSON_IsNumber(max_j) ||
                    !isfinite(min_j->valuedouble) || !isfinite(max_j->valuedouble)) {
                    decl_invariant_free(ctx);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    sio_error_set(
                        err, SIO_ERR_JSON_PARSE, "Invariant 'between' requires finite numeric 'min' and 'max'");
                    return SIO_ERR_JSON_PARSE;
                }
                ctx->min_val = min_j->valuedouble;
                ctx->max_val = max_j->valuedouble;
            } else if (strcmp(ctx->op, "equals") == 0 || strcmp(ctx->op, "not_equals") == 0) {
                const cJSON *val_j = cJSON_GetObjectItemCaseSensitive(ij, "value");
                if (!val_j) {
                    sio_error_set(err, SIO_ERR_JSON_PARSE, "Invariant '%s' requires 'value'", op_j->valuestring);
                    decl_invariant_free(ctx);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return SIO_ERR_JSON_PARSE;
                }
                const sio_status_t vst = sio_value_from_cjson(val_j, &ctx->expected, err);
                if (vst != SIO_OK) {
                    decl_invariant_free(ctx);
                    sio_world_config_destroy(cfg);
                    cJSON_Delete(root);
                    return vst;
                }
            } else if (strcmp(ctx->op, "exists") != 0) {
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Unknown invariant operator '%s'", op_j->valuestring);
                decl_invariant_free(ctx);
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                return SIO_ERR_JSON_PARSE;
            }
            const sio_invariant_desc_t desc = {
                .id = id_j->valuestring,
                .check = check_decl_invariant,
                .user_data = ctx,
                .clone_user_data = decl_invariant_clone,
                .destroy_user_data = decl_invariant_free,
                .digest_user_data = decl_invariant_digest,
            };
            const sio_status_t ast = sio_world_config_add_invariant(cfg, &desc, err);
            decl_invariant_free(ctx);
            if (ast != SIO_OK) {
                sio_world_config_destroy(cfg);
                cJSON_Delete(root);
                return ast;
            }
        }
    }

    cJSON_Delete(root);
    *out_cfg = cfg;
    return SIO_OK;
}
