#ifndef SIO_CONFIG_H
#define SIO_CONFIG_H

#include "sio/error.h"
#include "sio/rule.h"
#include "sio/value.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct sio_world_config sio_world_config_t;
typedef struct sio_rule_registry sio_rule_registry_t;

typedef sio_status_t (*sio_input_factory_fn)(
    const char *id,
    const char *params_json,
    sio_world_config_t *target_cfg,
    bool enabled,
    void *factory_user_data,
    sio_error_t *err);

typedef sio_status_t (*sio_dependent_factory_fn)(
    const char *id,
    const char *params_json,
    sio_world_config_t *target_cfg,
    bool enabled,
    void *factory_user_data,
    sio_error_t *err);

sio_rule_registry_t *sio_rule_registry_create(void);
void sio_rule_registry_destroy(sio_rule_registry_t *registry);

sio_status_t sio_rule_registry_register_input(
    sio_rule_registry_t *registry,
    const char *handler_name,
    sio_input_factory_fn factory,
    void *factory_user_data,
    sio_error_t *err);

sio_status_t sio_rule_registry_register_dependent(
    sio_rule_registry_t *registry,
    const char *handler_name,
    sio_dependent_factory_fn factory,
    void *factory_user_data,
    sio_error_t *err);

sio_world_config_t *sio_world_config_create(void);
sio_world_config_t *sio_world_config_clone(const sio_world_config_t *cfg);
void sio_world_config_destroy(sio_world_config_t *cfg);

void sio_world_config_set_conflict_policy(sio_world_config_t *cfg, sio_conflict_policy_t policy);
sio_conflict_policy_t sio_world_config_conflict_policy(const sio_world_config_t *cfg);

sio_status_t sio_world_config_set_default_state(
    sio_world_config_t *cfg,
    const sio_kv_map_t *defaults,
    sio_error_t *err);

sio_status_t sio_world_config_add_input_rule(
    sio_world_config_t *cfg,
    const sio_input_rule_desc_t *desc,
    sio_error_t *err);

sio_status_t sio_world_config_add_dependent_rule(
    sio_world_config_t *cfg,
    const sio_dependent_rule_desc_t *desc,
    sio_error_t *err);

sio_status_t sio_world_config_add_invariant(
    sio_world_config_t *cfg,
    const sio_invariant_desc_t *desc,
    sio_error_t *err);

sio_status_t sio_world_config_from_json_string(
    const char *json_text,
    const sio_rule_registry_t *registry_or_null,
    sio_world_config_t **out_cfg,
    sio_error_t *err);

#ifdef __cplusplus
}
#endif

#endif /* SIO_CONFIG_H */
