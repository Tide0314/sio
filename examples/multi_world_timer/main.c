#include "sio/config.h"
#include "sio/engine.h"
#include "sio/input.h"
#include "sio/output.h"
#include "sio/snapshot.h"
#include "sio/value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool ex_view_bool(const sio_snapshot_view_t *v, const char *k, bool fb) {
    return sio_value_as_bool(sio_view_find(v, k), fb);
}
static int64_t ex_view_int(const sio_snapshot_view_t *v, const char *k, int64_t fb) {
    return sio_value_as_int(sio_view_find(v, k), fb);
}
static const char *ex_view_str(const sio_snapshot_view_t *v, const char *k, const char *fb) {
    return sio_value_as_string(sio_view_find(v, k), fb);
}
static bool ex_input_bool(const sio_input_t *in, const char *k, bool fb) {
    return sio_value_as_bool(sio_input_param(in, k), fb);
}
static int64_t ex_input_int(const sio_input_t *in, const char *k, int64_t fb) {
    return sio_value_as_int(sio_input_param(in, k), fb);
}
static bool ex_snapshot_bool(const sio_snapshot_t *s, const char *k, bool fb) {
    return sio_value_as_bool(sio_snapshot_find(s, k), fb);
}
static int64_t ex_snapshot_int(const sio_snapshot_t *s, const char *k, int64_t fb) {
    return sio_value_as_int(sio_snapshot_find(s, k), fb);
}
static const char *ex_snapshot_str(const sio_snapshot_t *s, const char *k, const char *fb) {
    return sio_value_as_string(sio_snapshot_find(s, k), fb);
}

/*
 * Demonstrates two SIO principles without polluting the 3-element model:
 * 1. Explicit Timer Workflow: Controller World emits "sys.timer.schedule" and reacts to "sys.timer.fired".
 * 2. Multi-World Composition: Controller World's Output is routed by the imperative shell as Actuator World's Input,
 *    and Actuator World's Output feeds back as Controller World's Input.
 */

typedef struct {
    sio_output_t *items;
    size_t count;
    size_t cap;
} out_queue_t;

static void queue_sink(const sio_output_t *out, void *ud) {
    out_queue_t *q = (out_queue_t *)ud;
    if (q->count == q->cap) {
        const size_t ncap = q->cap == 0 ? 8 : q->cap * 2;
        sio_output_t *arr = (sio_output_t *)realloc(q->items, ncap * sizeof(sio_output_t));
        if (!arr) {
            return;
        }
        q->items = arr;
        q->cap = ncap;
    }
    if (sio_output_copy(&q->items[q->count], out) == SIO_OK) {
        q->count++;
    }
}

static void queue_clear(out_queue_t *q) {
    for (size_t i = 0; i < q->count; ++i) {
        sio_output_free(&q->items[i]);
    }
    q->count = 0;
}

static void queue_free(out_queue_t *q) {
    queue_clear(q);
    free(q->items);
    memset(q, 0, sizeof(*q));
}

/* Controller World Rules */
static void ctrl_on_command(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)ud;
    const bool target = ex_input_bool(in, "on", true);
    const int64_t next_seq = ex_view_int(v, "ctrl.seq", 0) + 1;

    sio_proposal_set_bool(p, "ctrl.desired_on", target);
    sio_proposal_set_int(p, "ctrl.seq", next_seq);
    sio_proposal_set_int(p, "ctrl.retry_count", 0);
    sio_proposal_set_string(p, "ctrl.phase", "awaiting_ack");

    sio_kv_map_t net_p;
    sio_kv_map_init(&net_p);
    sio_kv_map_set_bool(&net_p, "on", target);
    sio_kv_map_set_int(&net_p, "seq", next_seq);
    sio_proposal_emit(p, "net.send_command", &net_p);
    sio_kv_map_free(&net_p);

    sio_kv_map_t timer_p;
    sio_kv_map_init(&timer_p);
    sio_kv_map_set_string(&timer_p, "id", "ack_timeout");
    sio_kv_map_set_int(&timer_p, "delay_ms", 500);
    sio_kv_map_set_int(&timer_p, "seq", next_seq);
    sio_proposal_emit(p, "sys.timer.schedule", &timer_p);
    sio_kv_map_free(&timer_p);
}

static void ctrl_on_timer(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)ud;
    if (strcmp(ex_view_str(v, "ctrl.phase", ""), "awaiting_ack") != 0) {
        return;
    }
    const int64_t active_seq = ex_view_int(v, "ctrl.seq", 0);
    if (ex_input_int(in, "seq", -1) != active_seq) {
        return; /* Stale timer ignored deterministically */
    }
    const int64_t retries = ex_view_int(v, "ctrl.retry_count", 0);
    const int64_t max_retries = ex_view_int(v, "ctrl.max_retries", 2);

    if (retries < max_retries) {
        const int64_t next_retry = retries + 1;
        sio_proposal_set_int(p, "ctrl.retry_count", next_retry);

        sio_kv_map_t net_p;
        sio_kv_map_init(&net_p);
        sio_kv_map_set_bool(&net_p, "on", ex_view_bool(v, "ctrl.desired_on", false));
        sio_kv_map_set_int(&net_p, "seq", active_seq);
        sio_proposal_emit(p, "net.send_command", &net_p);
        sio_kv_map_free(&net_p);

        sio_kv_map_t timer_p;
        sio_kv_map_init(&timer_p);
        sio_kv_map_set_string(&timer_p, "id", "ack_timeout");
        sio_kv_map_set_int(&timer_p, "delay_ms", 500);
        sio_kv_map_set_int(&timer_p, "seq", active_seq);
        sio_proposal_emit(p, "sys.timer.schedule", &timer_p);
        sio_kv_map_free(&timer_p);
    } else {
        sio_proposal_set_string(p, "ctrl.phase", "timed_out");
        sio_proposal_emit(p, "alarm.device_unresponsive", NULL);
    }
}

static void ctrl_on_ack(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)ud;
    if (ex_input_int(in, "seq", -1) != ex_view_int(v, "ctrl.seq", 0)) {
        return;
    }
    sio_proposal_set_string(p, "ctrl.phase", "synced");
    sio_proposal_set_bool(p, "ctrl.confirmed_on", ex_input_bool(in, "actual_on", false));

    sio_kv_map_t cancel_p;
    sio_kv_map_init(&cancel_p);
    sio_kv_map_set_string(&cancel_p, "id", "ack_timeout");
    sio_proposal_emit(p, "sys.timer.cancel", &cancel_p);
    sio_kv_map_free(&cancel_p);
}

/* Actuator World Rules */
static void act_on_packet(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)ud;
    const int64_t attempt = ex_view_int(v, "hw.rx_attempts", 0) + 1;
    sio_proposal_set_int(p, "hw.rx_attempts", attempt);

    /* Simulate loss on first 2 packets, succeed on 3rd attempt (after retries). */
    if (attempt <= 2) {
        sio_proposal_set_string(p, "hw.last_rx", "dropped_rf_noise");
        return;
    }

    const bool target = ex_input_bool(in, "on", false);
    const int64_t seq = ex_input_int(in, "seq", 0);
    sio_proposal_set_bool(p, "hw.relay_on", target);
    sio_proposal_set_string(p, "hw.last_rx", "applied");

    sio_kv_map_t ack_p;
    sio_kv_map_init(&ack_p);
    sio_kv_map_set_int(&ack_p, "seq", seq);
    sio_kv_map_set_bool(&ack_p, "actual_on", target);
    sio_proposal_emit(p, "net.ack", &ack_p);
    sio_kv_map_free(&ack_p);
}

int main(void) {
    printf("SIO Multi-World + Explicit Timer Retry Demo\n");
    printf("===========================================\n");

    sio_error_t err = {0};

    /* Build Controller World */
    sio_kv_map_t ctrl_init;
    sio_kv_map_init(&ctrl_init);
    sio_kv_map_set_bool(&ctrl_init, "ctrl.desired_on", false);
    sio_kv_map_set_bool(&ctrl_init, "ctrl.confirmed_on", false);
    sio_kv_map_set_int(&ctrl_init, "ctrl.seq", 0);
    sio_kv_map_set_int(&ctrl_init, "ctrl.retry_count", 0);
    sio_kv_map_set_int(&ctrl_init, "ctrl.max_retries", 2);
    sio_kv_map_set_string(&ctrl_init, "ctrl.phase", "idle");

    sio_world_config_t *ctrl_cfg = sio_world_config_create();
    const char *t_cmd[] = {"ui.command"};
    const char *w_cmd[] = {"ctrl.desired_on", "ctrl.seq", "ctrl.retry_count", "ctrl.phase"};
    const char *t_tmr[] = {"sys.timer.fired"};
    const char *w_tmr[] = {"ctrl.retry_count", "ctrl.phase"};
    const char *t_ack[] = {"net.ack"};
    const char *w_ack[] = {"ctrl.phase", "ctrl.confirmed_on"};

    sio_world_config_add_input_rule(ctrl_cfg, &(sio_input_rule_desc_t){
        .id = "on_command", .trigger_inputs = t_cmd, .trigger_count = 1,
        .writes = w_cmd, .write_count = 4, .enabled = true, .evaluate = ctrl_on_command}, &err);
    sio_world_config_add_input_rule(ctrl_cfg, &(sio_input_rule_desc_t){
        .id = "on_timer", .trigger_inputs = t_tmr, .trigger_count = 1,
        .writes = w_tmr, .write_count = 2, .enabled = true, .evaluate = ctrl_on_timer}, &err);
    sio_world_config_add_input_rule(ctrl_cfg, &(sio_input_rule_desc_t){
        .id = "on_ack", .trigger_inputs = t_ack, .trigger_count = 1,
        .writes = w_ack, .write_count = 2, .enabled = true, .evaluate = ctrl_on_ack}, &err);

    sio_engine_t *ctrl_world = sio_engine_create_from_state(&ctrl_init, ctrl_cfg, &err);
    sio_kv_map_free(&ctrl_init);
    sio_world_config_destroy(ctrl_cfg);

    /* Build Actuator World */
    sio_kv_map_t act_init;
    sio_kv_map_init(&act_init);
    sio_kv_map_set_bool(&act_init, "hw.relay_on", false);
    sio_kv_map_set_int(&act_init, "hw.rx_attempts", 0);
    sio_kv_map_set_string(&act_init, "hw.last_rx", "none");

    sio_world_config_t *act_cfg = sio_world_config_create();
    const char *t_pkt[] = {"net.send_command"};
    const char *w_pkt[] = {"hw.rx_attempts", "hw.relay_on", "hw.last_rx"};
    sio_world_config_add_input_rule(act_cfg, &(sio_input_rule_desc_t){
        .id = "on_packet", .trigger_inputs = t_pkt, .trigger_count = 1,
        .writes = w_pkt, .write_count = 3, .enabled = true, .evaluate = act_on_packet}, &err);

    sio_engine_t *act_world = sio_engine_create_from_state(&act_init, act_cfg, &err);
    sio_kv_map_free(&act_init);
    sio_world_config_destroy(act_cfg);

    out_queue_t ctrl_q = {0};
    out_queue_t act_q = {0};
    sio_engine_add_output_sink(ctrl_world, queue_sink, &ctrl_q);
    sio_engine_add_output_sink(act_world, queue_sink, &act_q);

    /* Imperative Shell: drives UI command -> routes outputs between worlds -> fires simulated timers */
    sio_kv_map_t ui_p;
    sio_kv_map_init(&ui_p);
    sio_kv_map_set_bool(&ui_p, "on", true);
    sio_input_t ui_in;
    sio_input_init(&ui_in, "ui.command", &ui_p, "panel");
    sio_kv_map_free(&ui_p);

    sio_evolution_result_t r = {0};
    sio_engine_evolve(ctrl_world, &ui_in, &r);
    sio_evolution_result_free(&r);
    sio_input_free(&ui_in);

    int64_t scheduled_seq = -1;
    bool timer_armed = false;

    for (int round = 0; round < 5; ++round) {
        /* 1. Route Controller outputs -> Actuator World + Shell Timer */
        for (size_t i = 0; i < ctrl_q.count; ++i) {
            const sio_output_t *out = &ctrl_q.items[i];
            printf("[Round %d] Ctrl Output -> %s\n", round, out->type);
            if (strcmp(out->type, "net.send_command") == 0) {
                sio_input_t pkt;
                sio_input_init(&pkt, "net.send_command", &out->payload, "router");
                sio_engine_evolve(act_world, &pkt, &r);
                sio_evolution_result_free(&r);
                sio_input_free(&pkt);
            } else if (strcmp(out->type, "sys.timer.schedule") == 0) {
                timer_armed = true;
                scheduled_seq = sio_value_as_int(sio_kv_map_find(&out->payload, "seq"), -1);
            } else if (strcmp(out->type, "sys.timer.cancel") == 0) {
                timer_armed = false;
            }
        }
        queue_clear(&ctrl_q);

        /* 2. Route Actuator outputs -> Controller World */
        for (size_t i = 0; i < act_q.count; ++i) {
            const sio_output_t *out = &act_q.items[i];
            printf("[Round %d] Actuator Output -> %s\n", round, out->type);
            sio_input_t ack;
            sio_input_init(&ack, out->type, &out->payload, "router");
            sio_engine_evolve(ctrl_world, &ack, &r);
            sio_evolution_result_free(&r);
            sio_input_free(&ack);
        }
        queue_clear(&act_q);

        if (ctrl_q.count == 0 && !timer_armed) {
            break;
        }
        if (ctrl_q.count == 0 && timer_armed) {
            timer_armed = false;
            printf("[Round %d] Shell fires explicit Timer Input (seq=%lld)\n", round, (long long)scheduled_seq);
            sio_kv_map_t tp;
            sio_kv_map_init(&tp);
            sio_kv_map_set_string(&tp, "id", "ack_timeout");
            sio_kv_map_set_int(&tp, "seq", scheduled_seq);
            sio_input_t t_in;
            sio_input_init(&t_in, "sys.timer.fired", &tp, "os_timer");
            sio_kv_map_free(&tp);
            sio_engine_evolve(ctrl_world, &t_in, &r);
            sio_evolution_result_free(&r);
            sio_input_free(&t_in);
        }
    }

    const sio_snapshot_t *ctrl_final = sio_engine_snapshot(ctrl_world);
    const sio_snapshot_t *act_final = sio_engine_snapshot(act_world);

    printf("\nFinal Controller: phase=%s retry_count=%lld confirmed_on=%s\n",
           ex_snapshot_str(ctrl_final, "ctrl.phase", ""),
           (long long)ex_snapshot_int(ctrl_final, "ctrl.retry_count", -1),
           ex_snapshot_bool(ctrl_final, "ctrl.confirmed_on", false) ? "true" : "false");
    printf("Final Actuator  : relay_on=%s rx_attempts=%lld last_rx=%s\n",
           ex_snapshot_bool(act_final, "hw.relay_on", false) ? "true" : "false",
           (long long)ex_snapshot_int(act_final, "hw.rx_attempts", -1),
           ex_snapshot_str(act_final, "hw.last_rx", ""));

    const bool ok =
        strcmp(ex_snapshot_str(ctrl_final, "ctrl.phase", ""), "synced") == 0 &&
        ex_snapshot_int(ctrl_final, "ctrl.retry_count", -1) == 2 &&
        ex_snapshot_bool(ctrl_final, "ctrl.confirmed_on", false) &&
        ex_snapshot_bool(act_final, "hw.relay_on", false);

    sio_snapshot_release(ctrl_final);
    sio_snapshot_release(act_final);
    queue_free(&ctrl_q);
    queue_free(&act_q);
    sio_engine_destroy(ctrl_world);
    sio_engine_destroy(act_world);
    return ok ? 0 : 1;
}
