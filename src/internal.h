#ifndef SIO_INTERNAL_H
#define SIO_INTERNAL_H

#include "sio/config.h"
#include "sio/engine.h"
#include "sio/error.h"
#include "sio/input.h"
#include "sio/output.h"
#include "sio/rule.h"
#include "sio/snapshot.h"
#include "sio/value.h"

#include <cJSON.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Internal snapshot-delta builder used by engine.c's CoW derive path. */
typedef struct {
    sio_kv_map_t upserts;
    char **removals;
    size_t removal_count;
} sio_snapshot_delta_t;

void sio_snapshot_delta_init(sio_snapshot_delta_t *delta);
void sio_snapshot_delta_free(sio_snapshot_delta_t *delta);

/* String utilities */
char *sio_strdup(const char *s);
char *sio_strndup(const char *s, size_t n);

/* Sorted unique string set */
typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} sio_str_set_t;

void sio_str_set_init(sio_str_set_t *set);
void sio_str_set_free(sio_str_set_t *set);
sio_status_t sio_str_set_clone(sio_str_set_t *dst, const sio_str_set_t *src);
sio_status_t sio_str_set_add(sio_str_set_t *set, const char *s);
bool sio_str_set_remove(sio_str_set_t *set, const char *s);
bool sio_str_set_contains(const sio_str_set_t *set, const char *s);

/* String list (order-preserving) */
typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} sio_str_list_t;

void sio_str_list_init(sio_str_list_t *list);
void sio_str_list_free(sio_str_list_t *list);
sio_status_t sio_str_list_clone(sio_str_list_t *dst, const sio_str_list_t *src);
sio_status_t sio_str_list_push(sio_str_list_t *list, const char *s);
bool sio_str_list_contains(const sio_str_list_t *list, const char *s);

/* JSON helpers */
cJSON *sio_value_to_cjson(const sio_value_t *v);
sio_status_t sio_value_from_cjson(const cJSON *j, sio_value_t *out, sio_error_t *err);
cJSON *sio_kv_map_to_cjson(const sio_kv_map_t *map);
sio_status_t sio_kv_map_from_cjson(const cJSON *j, sio_kv_map_t *out, sio_error_t *err);
bool sio_cjson_add_take(cJSON *object, const char *key, cJSON *item);
bool sio_u64_from_decimal(const char *s, uint64_t *out);
bool sio_u64_from_cjson(const cJSON *j, uint64_t *out);

cJSON *sio_snapshot_to_cjson(const sio_snapshot_t *snap);
sio_status_t sio_snapshot_from_cjson(const cJSON *j, const sio_snapshot_t **out_snap, sio_error_t *err);
sio_status_t sio_snapshot_derive(
    const sio_snapshot_t *base,
    const sio_snapshot_delta_t *delta,
    uint64_t next_version,
    const sio_snapshot_t **out_snap,
    sio_error_t *err);

cJSON *sio_input_to_cjson(const sio_input_t *input);
sio_status_t sio_input_from_cjson(const cJSON *j, sio_input_t *out_input, sio_error_t *err);

cJSON *sio_output_to_cjson(const sio_output_t *output);
sio_status_t sio_output_from_cjson(const cJSON *j, sio_output_t *out_output, sio_error_t *err);

/* Snapshot view internal representation */
struct sio_snapshot_view {
    const sio_snapshot_t *base;
    const sio_kv_map_t *staged_upserts;
    const sio_str_set_t *staged_removals;
    const sio_str_set_t *dirty_keys;
};

/* Proposal internal representation */
typedef enum {
    SIO_WRITE_SET = 0,
    SIO_WRITE_ERASE = 1
} sio_write_op_t;

typedef struct {
    sio_write_op_t op;
    char *key;
    sio_value_t value;
} sio_proposed_write_t;

typedef struct {
    char *type;
    sio_kv_map_t payload;
} sio_proposed_output_t;

struct sio_proposal {
    sio_proposed_write_t *writes;
    size_t write_count;
    size_t write_capacity;
    sio_proposed_output_t *outputs;
    size_t output_count;
    size_t output_capacity;
    bool failed;
    char *failure_reason;
};

void sio_proposal_init(sio_proposal_t *prop);
void sio_proposal_free(sio_proposal_t *prop);

/* Owned rule representations inside sio_world_config */
typedef struct {
    char *id;
    sio_str_list_t trigger_inputs;
    sio_str_set_t writes;
    bool enabled;
    sio_input_eval_fn evaluate;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
} sio_owned_input_rule_t;

typedef struct {
    char *id;
    sio_str_set_t depends_on;
    sio_str_set_t writes;
    bool enabled;
    sio_dependent_eval_fn evaluate;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
} sio_owned_dependent_rule_t;

typedef struct {
    char *id;
    sio_invariant_check_fn check;
    void *user_data;
    sio_user_data_clone_fn clone_user_data;
    sio_user_data_destroy_fn destroy_user_data;
} sio_owned_invariant_t;

struct sio_world_config {
    sio_conflict_policy_t conflict_policy;
    bool has_default_state;
    sio_kv_map_t default_state;

    sio_owned_input_rule_t *input_rules;
    size_t input_rule_count;
    size_t input_rule_capacity;

    sio_owned_dependent_rule_t *dependent_rules;
    size_t dependent_rule_count;
    size_t dependent_rule_capacity;

    sio_owned_invariant_t *invariants;
    size_t invariant_count;
    size_t invariant_capacity;
};

sio_status_t sio_owned_input_rule_clone(sio_owned_input_rule_t *dst, const sio_owned_input_rule_t *src);
void sio_owned_input_rule_free(sio_owned_input_rule_t *r);

sio_status_t sio_owned_dependent_rule_clone(
    sio_owned_dependent_rule_t *dst,
    const sio_owned_dependent_rule_t *src);
void sio_owned_dependent_rule_free(sio_owned_dependent_rule_t *r);

sio_status_t sio_owned_invariant_clone(sio_owned_invariant_t *dst, const sio_owned_invariant_t *src);
void sio_owned_invariant_free(sio_owned_invariant_t *inv);

#endif /* SIO_INTERNAL_H */
