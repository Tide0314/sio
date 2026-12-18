#include "smart_light_world.h"

#include <stddef.h>

static bool ex_view_bool(const sio_snapshot_view_t *v, const char *k, bool fb) {
    return sio_value_as_bool(sio_view_find(v, k), fb);
}
static const char *ex_input_str(const sio_input_t *in, const char *k, const char *fb) {
    return sio_value_as_string(sio_input_param(in, k), fb);
}

static void rule_user_toggle_switch(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)input;
    (void)user_data;
    const bool current_switch = ex_view_bool(view, "switch.on", false);
    sio_proposal_set_bool(prop, "switch.on", !current_switch);
}

static void rule_sync_light_desired(
    const sio_snapshot_view_t *view,
    sio_proposal_t *prop,
    void *user_data) {
    (void)user_data;
    const bool switch_on = ex_view_bool(view, "switch.on", false);
    sio_proposal_set_bool(prop, "light.desired_on", switch_on);
}

static void rule_emit_light_command(
    const sio_snapshot_view_t *view,
    sio_proposal_t *prop,
    void *user_data) {
    (void)user_data;
    if (!sio_view_changed(view, "light.desired_on")) {
        return;
    }
    const bool desired_on = ex_view_bool(view, "light.desired_on", false);
    const bool actual_on = ex_view_bool(view, "light.actual_on", false);
    if (desired_on == actual_on) {
        return;
    }

    sio_kv_map_t payload;
    sio_kv_map_init(&payload);
    sio_kv_map_set_string(&payload, "target", "light");
    sio_kv_map_set_bool(&payload, "desired_on", desired_on);
    sio_proposal_emit(
        prop,
        desired_on ? "device.command.turn_on" : "device.command.turn_off",
        &payload);
    sio_kv_map_free(&payload);
}

static void rule_device_feedback_success(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)user_data;
    bool resolved_actual = ex_view_bool(view, "light.desired_on", false);
    const sio_value_t *explicit_actual = sio_input_param(input, "actual_on");
    if (explicit_actual && explicit_actual->kind == SIO_VAL_BOOL) {
        resolved_actual = explicit_actual->as.bool_val;
    }
    sio_proposal_set_bool(prop, "light.actual_on", resolved_actual);
    if (sio_view_find(view, "light.last_error") != NULL) {
        sio_proposal_erase(prop, "light.last_error");
    }
}

static void rule_device_feedback_failure(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)user_data;
    const char *reason = ex_input_str(input, "reason", "command_failed");
    sio_proposal_set_string(prop, "light.last_error", reason);

    sio_kv_map_t payload;
    sio_kv_map_init(&payload);
    sio_kv_map_set_string(&payload, "reason", reason);
    sio_kv_map_set_bool(&payload, "desired_on", ex_view_bool(view, "light.desired_on", false));
    sio_kv_map_set_bool(&payload, "actual_on", ex_view_bool(view, "light.actual_on", false));
    sio_proposal_emit(prop, "device.alert.command_failed", &payload);
    sio_kv_map_free(&payload);
}

const sio_snapshot_t *sio_examples_smart_light_initial_snapshot(sio_error_t *err) {
    sio_kv_map_t state;
    sio_kv_map_init(&state);
    sio_kv_map_set_bool(&state, "switch.on", false);
    sio_kv_map_set_bool(&state, "light.desired_on", false);
    sio_kv_map_set_bool(&state, "light.actual_on", false);

    const sio_snapshot_t *snap = NULL;
    (void)sio_snapshot_create(&state, 0, &snap, err);
    sio_kv_map_free(&state);
    return snap;
}

sio_world_config_t *sio_examples_smart_light_config(sio_error_t *err) {
    sio_world_config_t *cfg = sio_world_config_create();
    if (!cfg) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory creating smart light config");
        return NULL;
    }

    const char *trig_toggle[] = {"user.switch.toggle"};
    const char *writes_switch[] = {"switch.on"};
    const sio_input_rule_desc_t r_toggle = {
        .id = "user_toggle_switch",
        .trigger_inputs = trig_toggle,
        .trigger_count = 1,
        .writes = writes_switch,
        .write_count = 1,
        .enabled = true,
        .evaluate = rule_user_toggle_switch,
    };

    const char *dep_switch[] = {"switch.on"};
    const char *writes_desired[] = {"light.desired_on"};
    const sio_dependent_rule_desc_t r_desired = {
        .id = "sync_light_desired",
        .depends_on = dep_switch,
        .depends_count = 1,
        .writes = writes_desired,
        .write_count = 1,
        .enabled = true,
        .evaluate = rule_sync_light_desired,
    };

    const char *dep_desired[] = {"light.desired_on"};
    const sio_dependent_rule_desc_t r_command = {
        .id = "emit_light_command",
        .depends_on = dep_desired,
        .depends_count = 1,
        .writes = NULL,
        .write_count = 0,
        .enabled = true,
        .evaluate = rule_emit_light_command,
    };

    const char *trig_ok[] = {"device.feedback.success"};
    const char *writes_ok[] = {"light.actual_on", "light.last_error"};
    const sio_input_rule_desc_t r_ok = {
        .id = "device_feedback_success",
        .trigger_inputs = trig_ok,
        .trigger_count = 1,
        .writes = writes_ok,
        .write_count = 2,
        .enabled = true,
        .evaluate = rule_device_feedback_success,
    };

    const char *trig_fail[] = {"device.feedback.failure"};
    const char *writes_fail[] = {"light.last_error"};
    const sio_input_rule_desc_t r_fail = {
        .id = "device_feedback_failure",
        .trigger_inputs = trig_fail,
        .trigger_count = 1,
        .writes = writes_fail,
        .write_count = 1,
        .enabled = true,
        .evaluate = rule_device_feedback_failure,
    };

    if (sio_world_config_add_input_rule(cfg, &r_toggle, err) != SIO_OK ||
        sio_world_config_add_dependent_rule(cfg, &r_desired, err) != SIO_OK ||
        sio_world_config_add_dependent_rule(cfg, &r_command, err) != SIO_OK ||
        sio_world_config_add_input_rule(cfg, &r_ok, err) != SIO_OK ||
        sio_world_config_add_input_rule(cfg, &r_fail, err) != SIO_OK) {
        sio_world_config_destroy(cfg);
        return NULL;
    }
    return cfg;
}

sio_engine_t *sio_examples_smart_light_world(sio_error_t *err) {
    const sio_snapshot_t *init = sio_examples_smart_light_initial_snapshot(err);
    if (!init) {
        return NULL;
    }
    sio_world_config_t *cfg = sio_examples_smart_light_config(err);
    if (!cfg) {
        sio_snapshot_release(init);
        return NULL;
    }
    sio_engine_t *engine = sio_engine_create(init, cfg, err);
    sio_snapshot_release(init);
    sio_world_config_destroy(cfg);
    return engine;
}
