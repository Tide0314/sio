#ifndef SIO_RULE_H
#define SIO_RULE_H

#include "sio/error.h"
#include "sio/input.h"
#include "sio/snapshot.h"
#include "sio/value.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    SIO_CONFLICT_VALUE_MISMATCH = 0,
    SIO_CONFLICT_SINGLE_WRITER = 1
} sio_conflict_policy_t;

typedef struct sio_proposal sio_proposal_t;

sio_status_t sio_proposal_set(sio_proposal_t *prop, const char *key, const sio_value_t *value);
sio_status_t sio_proposal_set_bool(sio_proposal_t *prop, const char *key, bool value);
sio_status_t sio_proposal_set_int(sio_proposal_t *prop, const char *key, int64_t value);
sio_status_t sio_proposal_set_double(sio_proposal_t *prop, const char *key, double value);
sio_status_t sio_proposal_set_string(sio_proposal_t *prop, const char *key, const char *value);
sio_status_t sio_proposal_set_null(sio_proposal_t *prop, const char *key);
sio_status_t sio_proposal_erase(sio_proposal_t *prop, const char *key);
sio_status_t sio_proposal_emit(
    sio_proposal_t *prop,
    const char *output_type,
    const sio_kv_map_t *payload_or_null);
void sio_proposal_fail(sio_proposal_t *prop, const char *reason);

typedef void (*sio_input_eval_fn)(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *proposal,
    void *user_data);

typedef void (*sio_dependent_eval_fn)(
    const sio_snapshot_view_t *view,
    sio_proposal_t *proposal,
    void *user_data);

/* Returns true when valid; on violation writes reason into err_buf and returns false. */
typedef bool (*sio_invariant_check_fn)(
    const sio_snapshot_view_t *view,
    char *err_buf,
    size_t err_cap,
    void *user_data);

typedef void *(*sio_user_data_clone_fn)(void *user_data);
typedef void (*sio_user_data_destroy_fn)(void *user_data);
/*
 * Optional deterministic semantic fingerprint for owned/borrowed user_data.
 * Write 32 lowercase hex digits plus NUL into out_hex. When supplied,
 * sio_engine_config_digest() includes this value so checkpoint recovery can
 * detect semantic drift hidden inside user_data (declarative JSON rules and
 * invariants provide built-in implementations). It must not mutate state.
 * Without this hook the engine digest covers only structural configuration;
 * pin callback/plugin code or opaque data hashes yourself.
 */
typedef void (*sio_user_data_digest_fn)(const void *user_data, char out_hex[33]);

/*
 * user_data ownership for all rule/invariant descriptors:
 * - If user_data is NULL, the hooks are ignored.
 * - If user_data is non-NULL, provide BOTH clone_user_data and
 *   destroy_user_data (owned: every config/engine clone gets its own copy), or
 *   NEITHER (borrowed: the pointer must outlive every config/engine that uses
 *   it and is never destroyed by SIO). Providing only one hook is rejected.
 */
typedef struct {
    const char *id;
    const char *const *trigger_inputs;
    size_t trigger_count;
    const char *const *writes;
    size_t write_count;
    bool enabled;
    sio_input_eval_fn evaluate;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
    sio_user_data_digest_fn digest_user_data;
} sio_input_rule_desc_t;

typedef struct {
    const char *id;
    const char *const *depends_on;
    size_t depends_count;
    const char *const *writes;
    size_t write_count;
    bool enabled;
    sio_dependent_eval_fn evaluate;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
    sio_user_data_digest_fn digest_user_data;
} sio_dependent_rule_desc_t;

typedef struct {
    const char *id;
    sio_invariant_check_fn check;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
    sio_user_data_digest_fn digest_user_data;
} sio_invariant_desc_t;

#ifdef __cplusplus
}
#endif

#endif /* SIO_RULE_H */
