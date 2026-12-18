#include "sio/config.h"
#include "sio/engine.h"
#include "sio/input.h"
#include "sio/output.h"
#include "sio/persist.h"
#include "sio/snapshot.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void fuzz_snapshot(const char *text) {
    sio_error_t err = {0};
    const sio_snapshot_t *snap = NULL;
    if (sio_snapshot_from_json_string(text, &snap, &err) != SIO_OK) {
        return;
    }
    char *json = sio_snapshot_to_json_string(snap, false, &err);
    if (json) {
        const sio_snapshot_t *round_trip = NULL;
        if (sio_snapshot_from_json_string(json, &round_trip, &err) != SIO_OK ||
            !sio_snapshot_equals(snap, round_trip)) {
            abort();
        }
        sio_snapshot_release(round_trip);
        sio_free_string(json);
    }
    sio_snapshot_release(snap);
}

static void fuzz_input(const char *text) {
    sio_error_t err = {0};
    sio_input_t input;
    if (sio_input_from_json_string(text, &input, &err) != SIO_OK) {
        return;
    }
    char *json = sio_input_to_json_string(&input, false, &err);
    if (json) {
        sio_input_t round_trip;
        if (sio_input_from_json_string(json, &round_trip, &err) != SIO_OK) {
            abort();
        }
        if (!sio_input_equals(&input, &round_trip)) {
            abort();
        }
        sio_input_free(&round_trip);
        sio_free_string(json);
    }
    sio_input_free(&input);
}

static void fuzz_output(const char *text) {
    sio_error_t err = {0};
    sio_output_t output;
    if (sio_output_from_json_string(text, &output, &err) != SIO_OK) {
        return;
    }
    char *json = sio_output_to_json_string(&output, false, &err);
    if (json) {
        sio_output_t round_trip;
        if (sio_output_from_json_string(json, &round_trip, &err) != SIO_OK) {
            abort();
        }
        if (!sio_output_equals(&output, &round_trip)) {
            abort();
        }
        sio_output_free(&round_trip);
        sio_free_string(json);
    }
    sio_output_free(&output);
}

static void fuzz_tape(const char *text) {
    sio_error_t err = {0};
    sio_replay_tape_t tape;
    if (sio_replay_tape_from_json_string(text, &tape, &err) != SIO_OK) {
        return;
    }
    char *json = sio_replay_tape_to_json_string(&tape, false, &err);
    if (json) {
        sio_replay_tape_t round_trip;
        if (sio_replay_tape_from_json_string(json, &round_trip, &err) != SIO_OK) {
            abort();
        }
        if (!sio_snapshot_equals(tape.initial_snapshot, round_trip.initial_snapshot) ||
            tape.input_count != round_trip.input_count ||
            strcmp(tape.config_digest, round_trip.config_digest) != 0) {
            abort();
        }
        for (size_t i = 0; i < tape.input_count; ++i) {
            if (!sio_input_equals(&tape.inputs[i], &round_trip.inputs[i])) {
                abort();
            }
        }
        sio_replay_tape_free(&round_trip);
        sio_free_string(json);
    }
    sio_replay_tape_free(&tape);
}

static void fuzz_config(const char *text) {
    sio_error_t err = {0};
    sio_world_config_t *cfg = NULL;
    if (sio_world_config_from_json_string(text, NULL, &cfg, &err) == SIO_OK) {
        sio_world_config_destroy(cfg);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size == 0 || size > (1024U * 1024U)) {
        return 0;
    }
    char *text = (char *)malloc(size + 1U);
    if (!text) {
        return 0;
    }
    memcpy(text, data, size);
    text[size] = '\0';

    fuzz_snapshot(text);
    fuzz_input(text);
    fuzz_output(text);
    fuzz_tape(text);
    fuzz_config(text);
    free(text);
    return 0;
}
