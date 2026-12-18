#include "smart_light_world.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    sio_output_t *items;
    size_t count;
    size_t cap;
} output_bus_t;

static void bus_sink(const sio_output_t *out, void *user_data) {
    output_bus_t *bus = (output_bus_t *)user_data;
    if (bus->count == bus->cap) {
        const size_t ncap = bus->cap == 0 ? 8 : bus->cap * 2;
        sio_output_t *arr = (sio_output_t *)realloc(bus->items, ncap * sizeof(sio_output_t));
        if (!arr) {
            return;
        }
        bus->items = arr;
        bus->cap = ncap;
    }
    if (sio_output_copy(&bus->items[bus->count], out) == SIO_OK) {
        bus->count++;
    }
}

static void bus_free(output_bus_t *bus) {
    for (size_t i = 0; i < bus->count; ++i) {
        sio_output_free(&bus->items[i]);
    }
    free(bus->items);
    memset(bus, 0, sizeof(*bus));
}

static void print_snapshot(const char *label, const sio_snapshot_t *snap) {
    char digest[33];
    sio_snapshot_canonical_digest(snap, digest);
    printf("[%s] version=%llu digest=%.12s\n", label, (unsigned long long)sio_snapshot_version(snap), digest);

    sio_kv_map_t map;
    if (sio_snapshot_entries(snap, &map) == SIO_OK) {
        for (size_t i = 0; i < map.count; ++i) {
            char vbuf[128];
            sio_value_format(&map.items[i].value, vbuf, sizeof(vbuf));
            printf("  %s = %s\n", map.items[i].key, vbuf);
        }
        sio_kv_map_free(&map);
    }
}

static void print_step(const char *title, const sio_evolution_result_t *res) {
    printf("\n=== %s ===\n", title);
    printf("committed=%s\n", res->committed ? "true" : "false");
    if (res->error.message[0] != '\0') {
        printf("error=%s\n", res->error.message);
    }
    print_snapshot("snapshot", res->snapshot);
    printf("outputs (%zu):\n", res->output_count);
    for (size_t i = 0; i < res->output_count; ++i) {
        printf(
            "  -> %s (by %s, v%llu)\n",
            res->outputs[i].type,
            res->outputs[i].produced_by ? res->outputs[i].produced_by : "?",
            (unsigned long long)res->outputs[i].snapshot_version);
    }
}

static void interactive_sink(const sio_output_t *out, void *user_data) {
    (void)user_data;
    sio_error_t err = {0};
    char *js = sio_output_to_json_string(out, false, &err);
    if (js) {
        printf("  [PHYSICAL OUTPUT SINK] %s\n", js);
        sio_free_string(js);
    }
}

static void run_interactive(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    if (!engine) {
        fprintf(stderr, "Init error: %s\n", err.message);
        return;
    }
    sio_engine_add_output_sink(engine, interactive_sink, NULL);

    const sio_snapshot_t *init = sio_engine_snapshot(engine);
    print_snapshot("initial", init);
    sio_snapshot_release(init);

    printf("Commands: toggle | success | failure | snapshot | quit\n");
    char line[128];
    while (printf("> "), fflush(stdout), fgets(line, sizeof(line), stdin) != NULL) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
            break;
        }
        if (strcmp(line, "snapshot") == 0) {
            const sio_snapshot_t *cur = sio_engine_snapshot(engine);
            print_snapshot("current", cur);
            sio_snapshot_release(cur);
            continue;
        }
        sio_input_t in = {0};
        if (strcmp(line, "toggle") == 0) {
            sio_input_init(&in, "user.switch.toggle", NULL, "cli");
        } else if (strcmp(line, "success") == 0) {
            sio_input_init(&in, "device.feedback.success", NULL, "cli");
        } else if (strcmp(line, "failure") == 0) {
            sio_kv_map_t p;
            sio_kv_map_init(&p);
            sio_kv_map_set_string(&p, "reason", "timeout");
            sio_input_init(&in, "device.feedback.failure", &p, "cli");
            sio_kv_map_free(&p);
        } else {
            printf("Unknown command. Try: toggle | success | failure | snapshot | quit\n");
            continue;
        }
        sio_evolution_result_t res;
        sio_engine_evolve(engine, &in, &res);
        print_step(in.type, &res);
        sio_evolution_result_free(&res);
        sio_input_free(&in);
    }

    sio_engine_destroy(engine);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--interactive") == 0) {
        run_interactive();
        return 0;
    }

    printf("SIO (Snapshot-Input-Output) C11 Smart Light World Demo\n");
    printf("======================================================\n");

    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    if (!engine) {
        fprintf(stderr, "Failed to create smart light world: %s\n", err.message);
        return 1;
    }

    output_bus_t physical_bus = {0};
    sio_engine_add_output_sink(engine, bus_sink, &physical_bus);

    const sio_snapshot_t *initial = sio_engine_snapshot(engine);
    print_snapshot("Initial Snapshot", initial);

    sio_replay_tape_t tape;
    sio_replay_tape_init(&tape, initial);

    /* Step 1: User toggles switch */
    sio_input_t in1;
    sio_input_init(&in1, "user.switch.toggle", NULL, "wall_switch");
    sio_replay_tape_add_input(&tape, &in1);
    sio_evolution_result_t r1;
    sio_engine_evolve(engine, &in1, &r1);
    print_step("Input 1: user.switch.toggle", &r1);
    sio_evolution_result_free(&r1);
    sio_input_free(&in1);

    /* Step 2: Physical failure feedback -> actual_on stays false */
    sio_kv_map_t fail_payload;
    sio_kv_map_init(&fail_payload);
    sio_kv_map_set_string(&fail_payload, "reason", "relay_timeout");
    sio_input_t in2;
    sio_input_init(&in2, "device.feedback.failure", &fail_payload, "zigbee_bulb");
    sio_kv_map_free(&fail_payload);
    sio_replay_tape_add_input(&tape, &in2);
    sio_evolution_result_t r2;
    sio_engine_evolve(engine, &in2, &r2);
    print_step("Input 2: device.feedback.failure (relay_timeout)", &r2);
    sio_evolution_result_free(&r2);
    sio_input_free(&in2);

    /* Step 3: Later physical feedback succeeds -> actual_on becomes true */
    sio_input_t in3;
    sio_input_init(&in3, "device.feedback.success", NULL, "zigbee_bulb");
    sio_replay_tape_add_input(&tape, &in3);
    sio_evolution_result_t r3;
    sio_engine_evolve(engine, &in3, &r3);
    print_step("Input 3: device.feedback.success", &r3);
    sio_evolution_result_free(&r3);
    sio_input_free(&in3);

    /* Step 4: Replay tape JSON round-trip and verification */
    char *tape_json = sio_replay_tape_to_json_string(&tape, true, &err);
    sio_replay_tape_t reloaded = {0};
    sio_replay_tape_from_json_string(tape_json, &reloaded, &err);
    sio_free_string(tape_json);

    sio_replay_result_t rep;
    sio_engine_replay_tape(engine, &reloaded, &rep);

    const sio_snapshot_t *live_final = sio_engine_snapshot(engine);
    char live_digest[33], rep_digest[33];
    sio_snapshot_canonical_digest(live_final, live_digest);
    sio_snapshot_canonical_digest(rep.final_snapshot, rep_digest);

    bool outputs_match = (physical_bus.count == rep.output_count);
    for (size_t i = 0; outputs_match && i < physical_bus.count; ++i) {
        if (!sio_output_equals(&physical_bus.items[i], &rep.all_outputs[i])) {
            outputs_match = false;
        }
    }
    const bool snap_match = sio_snapshot_equals(live_final, rep.final_snapshot);

    printf("\n=== Deterministic Replay Verification ===\n");
    printf("live digest   : %s\n", live_digest);
    printf("replay digest : %s\n", rep_digest);
    printf("match         : %s\n", snap_match ? "YES" : "NO");
    printf("outputs match : %s\n", outputs_match ? "YES" : "NO");

    sio_snapshot_release(live_final);
    sio_snapshot_release(initial);
    sio_replay_result_free(&rep);
    sio_replay_tape_free(&reloaded);
    sio_replay_tape_free(&tape);
    bus_free(&physical_bus);
    sio_engine_destroy(engine);

    return (snap_match && outputs_match) ? 0 : 1;
}
