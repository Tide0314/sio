#define _POSIX_C_SOURCE 200809L

#include "sio/config.h"
#include "sio/engine.h"
#include "sio/input.h"
#include "sio/snapshot.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

static volatile uint64_t g_bench_sink;

static double bench_now(void) {
#ifdef _WIN32
    LARGE_INTEGER frequency;
    LARGE_INTEGER counter;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&counter);
    return (double)counter.QuadPart / (double)frequency.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

static void bench_rule_increment(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)input;
    (void)user_data;
    (void)sio_proposal_set_int(prop, "x", sio_value_as_int(sio_view_find(view, "x"), 0) + 1);
}

static void print_rate(const char *name, size_t operations, double seconds) {
    const double ns = seconds * 1e9 / (double)(operations ? operations : 1);
    const double ops_per_sec = seconds > 0.0 ? (double)operations / seconds : 0.0;
    if (ops_per_sec >= 1e6) {
        printf("%-22s %9zu ops  %10.1f ns/op  %8.2f Mops/s\n", name, operations, ns, ops_per_sec / 1e6);
    } else if (ops_per_sec >= 1e3) {
        printf("%-22s %9zu ops  %10.1f ns/op  %8.2f kops/s\n", name, operations, ns, ops_per_sec / 1e3);
    } else {
        printf("%-22s %9zu ops  %10.1f ns/op  %8.2f ops/s\n", name, operations, ns, ops_per_sec);
    }
}

static void bench_snapshot_lookup(size_t nkeys, size_t nlookups, sio_error_t *err) {
    sio_kv_map_t map;
    sio_kv_map_init(&map);
    for (size_t i = 0; i < nkeys; ++i) {
        char key[48];
        snprintf(key, sizeof(key), "g%03zu.k%06zu", i % 64U, i);
        if (sio_kv_map_set_int(&map, key, (int64_t)i) != SIO_OK) {
            fprintf(stderr, "bench map allocation failed\n");
            exit(1);
        }
    }
    const sio_snapshot_t *snap = NULL;
    if (sio_snapshot_create(&map, 0, &snap, err) != SIO_OK) {
        fprintf(stderr, "bench snapshot create failed: %s\n", err->message);
        exit(1);
    }
    sio_kv_map_free(&map);

    const size_t cache = 1024U;
    char (*keys)[48] = (char (*)[48])calloc(cache, sizeof(*keys));
    if (!keys) {
        exit(1);
    }
    for (size_t i = 0; i < cache; ++i) {
        const size_t index = (i * 7919U) % nkeys;
        snprintf(keys[i], sizeof(keys[i]), "g%03zu.k%06zu", index % 64U, index);
    }
    uint64_t sum = 0;
    const double t0 = bench_now();
    for (size_t i = 0; i < nlookups; ++i) {
        sum += (uint64_t)sio_value_as_int(sio_snapshot_find(snap, keys[i % cache]), -1);
    }
    const double t1 = bench_now();
    g_bench_sink += sum;
    printf("snapshot: %zu keys, %zu shards\n", nkeys, (size_t)64U);
    print_rate("snapshot_lookup", nlookups, t1 - t0);
    free(keys);
    sio_snapshot_release(snap);
}

static void bench_evolve(size_t steps, sio_error_t *err) {
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    if (sio_kv_map_set_int(&init, "x", 0) != SIO_OK) {
        exit(1);
    }
    sio_world_config_t *cfg = sio_world_config_create();
    const char *triggers[] = {"inc"};
    const char *writes[] = {"x"};
    if (!cfg ||
        sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
            .id = "inc", .trigger_inputs = triggers, .trigger_count = 1,
            .writes = writes, .write_count = 1, .enabled = true,
            .evaluate = bench_rule_increment}, err) != SIO_OK) {
        fprintf(stderr, "bench config failed: %s\n", err->message);
        exit(1);
    }
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, err);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    if (!eng) {
        fprintf(stderr, "bench engine create failed: %s\n", err->message);
        exit(1);
    }
    sio_input_t input;
    if (sio_input_init(&input, "inc", NULL, NULL) != SIO_OK) {
        exit(1);
    }
    const double t0 = bench_now();
    for (size_t i = 0; i < steps; ++i) {
        sio_evolution_result_t res;
        if (sio_engine_evolve(eng, &input, &res) != SIO_OK || !res.committed) {
            fprintf(stderr, "bench evolve failed at %zu\n", i);
            exit(1);
        }
        sio_evolution_result_free(&res);
    }
    const double t1 = bench_now();
    print_rate("evolve_one_rule", steps, t1 - t0);
    sio_input_free(&input);
    sio_engine_destroy(eng);
}

static void bench_serialization(size_t nkeys, size_t reps, sio_error_t *err) {
    sio_kv_map_t map;
    sio_kv_map_init(&map);
    for (size_t i = 0; i < nkeys; ++i) {
        char key[48];
        snprintf(key, sizeof(key), "g%03zu.k%06zu", i % 64U, i);
        if (sio_kv_map_set_int(&map, key, (int64_t)i) != SIO_OK) {
            exit(1);
        }
    }
    const sio_snapshot_t *snap = NULL;
    if (sio_snapshot_create(&map, 7, &snap, err) != SIO_OK) {
        fprintf(stderr, "bench serialization snapshot failed: %s\n", err->message);
        exit(1);
    }
    sio_kv_map_free(&map);

    size_t bytes = 0;
    const double t0 = bench_now();
    for (size_t i = 0; i < reps; ++i) {
        char *json = sio_snapshot_to_json_string(snap, false, err);
        if (!json) {
            fprintf(stderr, "bench serialize failed: %s\n", err->message);
            exit(1);
        }
        bytes += strlen(json);
        sio_free_string(json);
    }
    const double t1 = bench_now();
    print_rate("snapshot_serialize", reps, t1 - t0);

    char *json = sio_snapshot_to_json_string(snap, false, err);
    if (!json) {
        exit(1);
    }
    const double t2 = bench_now();
    for (size_t i = 0; i < reps; ++i) {
        const sio_snapshot_t *restored = NULL;
        if (sio_snapshot_from_json_string(json, &restored, err) != SIO_OK) {
            fprintf(stderr, "bench parse failed: %s\n", err->message);
            exit(1);
        }
        sio_snapshot_release(restored);
    }
    const double t3 = bench_now();
    print_rate("snapshot_parse", reps, t3 - t2);
    printf("snapshot: %zu keys, json_bytes~%zu\n", nkeys, bytes / (reps ? reps : 1));
    sio_free_string(json);
    sio_snapshot_release(snap);
}

int main(int argc, char **argv) {
    const int quick = argc > 1 && strcmp(argv[1], "--quick") == 0;
    if (argc > 1 && !quick) {
        fprintf(stderr, "usage: %s [--quick]\n", argv[0]);
        return 2;
    }
    sio_error_t err = {0};
    printf("SIO v0.8 microbenchmark (%s, single-threaded)\n", quick ? "quick" : "full");
    bench_snapshot_lookup(quick ? 5000U : 20000U, quick ? 100000U : 500000U, &err);
    bench_evolve(quick ? 20000U : 100000U, &err);
    bench_serialization(quick ? 1000U : 5000U, quick ? 50U : 200U, &err);
    return 0;
}
