#include "sio/config.h"
#include "sio/engine.h"
#include "sio/input.h"
#include "sio/output.h"
#include "sio/persist.h"
#include "sio/rule.h"
#include "sio/snapshot.h"
#include "sio/static_world.h"
#include "sio/value.h"
#include "smart_light_world.h"

#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sched.h>
#endif

static void rv_thread_yield(void) {
#ifdef _WIN32
    Sleep(0);
#else
    (void)sched_yield();
#endif
}

#define SIO_ASSERT(cond)                                                                         \
    do {                                                                                         \
        if (!(cond)) {                                                                           \
            fprintf(stderr, "Assertion failed: %s at %s:%d\n", #cond, __FILE__, __LINE__);       \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

#define SIO_ASSERT_EQ_INT(a, b)                                                                  \
    do {                                                                                         \
        long long va_ = (long long)(a);                                                          \
        long long vb_ = (long long)(b);                                                          \
        if (va_ != vb_) {                                                                        \
            fprintf(stderr, "Assertion failed: %s (%lld) == %s (%lld) at %s:%d\n",               \
                    #a, va_, #b, vb_, __FILE__, __LINE__);                                       \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

#define SIO_ASSERT_STREQ(a, b)                                                                   \
    do {                                                                                         \
        const char *sa_ = (a);                                                                   \
        const char *sb_ = (b);                                                                   \
        if (!sa_ || !sb_ || strcmp(sa_, sb_) != 0) {                                             \
            fprintf(stderr, "Assertion failed: %s ('%s') == %s ('%s') at %s:%d\n",                \
                    #a, sa_ ? sa_ : "(null)", #b, sb_ ? sb_ : "(null)", __FILE__, __LINE__);     \
            exit(1);                                                                             \
        }                                                                                        \
    } while (0)

static void test_temp_path(char *buf, size_t cap, const char *tag) {
    const char *dir = getenv("SIO_TEST_TMPDIR");
    if (!dir || dir[0] == '\0') {
        dir = "/tmp";
    }
    snprintf(buf, cap, "%s/sio_%s_%ld.tmp", dir, tag, (long)getpid());
}

typedef struct {
    sio_output_t *items;
    size_t count;
    size_t cap;
} test_sink_log_t;

static void test_sink_cb(const sio_output_t *out, void *user_data) {
    test_sink_log_t *log = (test_sink_log_t *)user_data;
    if (log->count == log->cap) {
        const size_t ncap = log->cap == 0 ? 8 : log->cap * 2;
        sio_output_t *arr = (sio_output_t *)realloc(log->items, ncap * sizeof(sio_output_t));
        SIO_ASSERT(arr != NULL);
        log->items = arr;
        log->cap = ncap;
    }
    SIO_ASSERT(sio_output_copy(&log->items[log->count++], out) == SIO_OK);
}

static void test_sink_free(test_sink_log_t *log) {
    for (size_t i = 0; i < log->count; ++i) {
        sio_output_free(&log->items[i]);
    }
    free(log->items);
    memset(log, 0, sizeof(*log));
}

/* 1. Snapshot immutability */
static void test_snapshot_immutability(void) {
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    sio_kv_map_set_bool(&init, "switch.on", false);
    sio_kv_map_set_bool(&init, "light.desired_on", false);
    sio_kv_map_set_bool(&init, "light.actual_on", false);
    sio_kv_map_set_int(&init, "diagnostics.boot_count", 7);

    sio_error_t err = {0};
    sio_world_config_t *cfg = sio_examples_smart_light_config(&err);
    SIO_ASSERT(cfg != NULL);
    sio_engine_t *engine = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(engine != NULL);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);

    const sio_snapshot_t *s0 = sio_engine_snapshot(engine);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(s0), 0);
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "switch.on", true));
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "light.desired_on", true));

    sio_input_t in;
    sio_input_init(&in, "user.switch.toggle", NULL, NULL);
    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(engine, &in, &r1) == SIO_OK);
    SIO_ASSERT(r1.committed);

    const sio_snapshot_t *s1 = sio_engine_snapshot(engine);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(s1), 1);
    SIO_ASSERT(sio_snapshot_get_bool(s1, "switch.on", false));
    SIO_ASSERT(sio_snapshot_get_bool(s1, "light.desired_on", false));

    /* Captured s0 must remain completely untouched. */
    SIO_ASSERT_EQ_INT(sio_snapshot_version(s0), 0);
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "switch.on", true));
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "light.desired_on", true));

    /* Unchanged shard "diagnostics" shares pointer; modified shards are copied on write. */
    SIO_ASSERT(sio_snapshot_shares_shard(s1, s0, "diagnostics"));
    SIO_ASSERT(!sio_snapshot_shares_shard(s1, s0, "switch"));
    SIO_ASSERT(!sio_snapshot_shares_shard(s1, s0, "light"));

    sio_evolution_result_free(&r1);
    sio_input_free(&in);
    sio_snapshot_release(s0);
    sio_snapshot_release(s1);
    sio_engine_destroy(engine);
}

/* 2. State evolution */
static void test_state_evolution(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    const sio_snapshot_t *s0 = sio_engine_snapshot(engine);
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "switch.on", true));
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "light.desired_on", true));
    SIO_ASSERT(!sio_snapshot_get_bool(s0, "light.actual_on", true));
    sio_snapshot_release(s0);

    sio_input_t toggle, ok;
    sio_input_init(&toggle, "user.switch.toggle", NULL, NULL);
    sio_input_init(&ok, "device.feedback.success", NULL, NULL);

    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(engine, &toggle, &r1) == SIO_OK);
    SIO_ASSERT(r1.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(r1.snapshot), 1);
    SIO_ASSERT(sio_snapshot_get_bool(r1.snapshot, "switch.on", false));
    SIO_ASSERT(sio_snapshot_get_bool(r1.snapshot, "light.desired_on", false));
    SIO_ASSERT(!sio_snapshot_get_bool(r1.snapshot, "light.actual_on", true));
    sio_evolution_result_free(&r1);

    sio_evolution_result_t r2;
    SIO_ASSERT(sio_engine_evolve(engine, &ok, &r2) == SIO_OK);
    SIO_ASSERT(r2.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(r2.snapshot), 2);
    SIO_ASSERT(sio_snapshot_get_bool(r2.snapshot, "light.actual_on", false));
    sio_evolution_result_free(&r2);

    sio_evolution_result_t r3;
    SIO_ASSERT(sio_engine_evolve(engine, &toggle, &r3) == SIO_OK);
    SIO_ASSERT(r3.committed);
    SIO_ASSERT(!sio_snapshot_get_bool(r3.snapshot, "switch.on", true));
    SIO_ASSERT(!sio_snapshot_get_bool(r3.snapshot, "light.desired_on", true));
    SIO_ASSERT(sio_snapshot_get_bool(r3.snapshot, "light.actual_on", false));
    sio_evolution_result_free(&r3);

    sio_evolution_result_t r4;
    SIO_ASSERT(sio_engine_evolve(engine, &ok, &r4) == SIO_OK);
    SIO_ASSERT(r4.committed);
    SIO_ASSERT(!sio_snapshot_get_bool(r4.snapshot, "light.actual_on", true));
    sio_evolution_result_free(&r4);

    sio_input_free(&toggle);
    sio_input_free(&ok);
    sio_engine_destroy(engine);
}

/* 3. Dependency propagation (Diamond DAG + incremental skip) */
static void rule_set_a(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)ud;
    sio_proposal_set_int(p, "a", sio_input_param_int(in, "value", 0));
}

static void rule_derive_b(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)ud;
    sio_proposal_set_bool(p, "b", sio_view_get_int(v, "a", 0) > 0);
}

static void rule_derive_c(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)ud;
    sio_proposal_set_int(p, "c", sio_view_get_int(v, "a", 0) * 2);
}

static void rule_derive_d(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    int *cnt = (int *)ud;
    (*cnt)++;
    const int64_t score = (sio_view_get_bool(v, "b", false) ? 100 : 0) + sio_view_get_int(v, "c", 0);
    sio_proposal_set_int(p, "d", score);
}

static void rule_derive_e(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    int *cnt = (int *)ud;
    (*cnt)++;
    sio_proposal_set_string(p, "e", sio_view_get_bool(v, "b", false) ? "positive" : "non_positive");
}

static void test_dependency_propagation(void) {
    int d_eval_count = 0;
    int e_eval_count = 0;

    sio_error_t err = {0};
    sio_world_config_t *cfg = sio_world_config_create();
    const char *trig_a[] = {"set.a"};
    const char *wa[] = {"a"};
    const char *wb[] = {"b"};
    const char *wc[] = {"c"};
    const char *wd[] = {"d"};
    const char *we[] = {"e"};
    const char *dbc[] = {"b", "c"};

    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "set_a", .trigger_inputs = trig_a, .trigger_count = 1, .writes = wa, .write_count = 1,
        .enabled = true, .evaluate = rule_set_a}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_dependent_rule(cfg, &(sio_dependent_rule_desc_t){
        .id = "derive_b", .depends_on = wa, .depends_count = 1, .writes = wb, .write_count = 1,
        .enabled = true, .evaluate = rule_derive_b}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_dependent_rule(cfg, &(sio_dependent_rule_desc_t){
        .id = "derive_c", .depends_on = wa, .depends_count = 1, .writes = wc, .write_count = 1,
        .enabled = true, .evaluate = rule_derive_c}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_dependent_rule(cfg, &(sio_dependent_rule_desc_t){
        .id = "derive_d", .depends_on = dbc, .depends_count = 2, .writes = wd, .write_count = 1,
        .enabled = true, .evaluate = rule_derive_d, .user_data = &d_eval_count}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_dependent_rule(cfg, &(sio_dependent_rule_desc_t){
        .id = "derive_e_only_b", .depends_on = wb, .depends_count = 1, .writes = we, .write_count = 1,
        .enabled = true, .evaluate = rule_derive_e, .user_data = &e_eval_count}, &err) == SIO_OK);

    sio_kv_map_t init;
    sio_kv_map_init(&init);
    sio_kv_map_set_int(&init, "a", 0);
    sio_kv_map_set_bool(&init, "b", false);
    sio_kv_map_set_int(&init, "c", 0);
    sio_kv_map_set_int(&init, "d", 0);
    sio_kv_map_set_string(&init, "e", "non_positive");

    sio_engine_t *engine = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(engine != NULL);
    sio_kv_map_free(&init);
    sio_world_config_destroy(cfg);

    sio_kv_map_t p1;
    sio_kv_map_init(&p1);
    sio_kv_map_set_int(&p1, "value", 5);
    sio_input_t in1;
    sio_input_init(&in1, "set.a", &p1, NULL);
    sio_kv_map_free(&p1);

    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(engine, &in1, &r1) == SIO_OK);
    SIO_ASSERT(r1.committed);
    SIO_ASSERT(sio_snapshot_get_bool(r1.snapshot, "b", false));
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r1.snapshot, "c", 0), 10);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r1.snapshot, "d", 0), 110);
    SIO_ASSERT_STREQ(sio_snapshot_get_string(r1.snapshot, "e", ""), "positive");
    SIO_ASSERT_EQ_INT(d_eval_count, 1);
    SIO_ASSERT_EQ_INT(e_eval_count, 1);
    sio_evolution_result_free(&r1);
    sio_input_free(&in1);

    /* a = 7 -> b stays true (unchanged), so derive_e_only_b must be skipped incrementally! */
    sio_kv_map_t p2;
    sio_kv_map_init(&p2);
    sio_kv_map_set_int(&p2, "value", 7);
    sio_input_t in2;
    sio_input_init(&in2, "set.a", &p2, NULL);
    sio_kv_map_free(&p2);

    sio_evolution_result_t r2;
    SIO_ASSERT(sio_engine_evolve(engine, &in2, &r2) == SIO_OK);
    SIO_ASSERT(r2.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r2.snapshot, "c", 0), 14);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r2.snapshot, "d", 0), 114);
    SIO_ASSERT_EQ_INT(d_eval_count, 2);
    SIO_ASSERT_EQ_INT(e_eval_count, 1);
    sio_evolution_result_free(&r2);
    sio_input_free(&in2);

    sio_engine_destroy(engine);
}

/* 4. Cycle rejection */
static void noop_dep(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)p;
    (void)ud;
}

static void test_cycle_rejection(void) {
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    sio_kv_map_set_int(&init, "a", 0);
    sio_kv_map_set_int(&init, "b", 0);
    sio_kv_map_set_int(&init, "c", 0);

    sio_error_t err = {0};
    sio_engine_t *engine = sio_engine_create_from_state(&init, NULL, &err);
    SIO_ASSERT(engine != NULL);
    sio_kv_map_free(&init);

    const char *ka[] = {"a"};
    const char *kb[] = {"b"};
    const char *kc[] = {"c"};

    /* Self-cycle */
    SIO_ASSERT_EQ_INT(sio_engine_add_dependent_rule(engine, &(sio_dependent_rule_desc_t){
        .id = "self_cycle", .depends_on = ka, .depends_count = 1, .writes = ka, .write_count = 1,
        .enabled = true, .evaluate = noop_dep}, &err), SIO_ERR_CYCLE_DETECTED);

    /* Two-node cycle: a -> b -> a */
    SIO_ASSERT(sio_engine_add_dependent_rule(engine, &(sio_dependent_rule_desc_t){
        .id = "r_ab", .depends_on = ka, .depends_count = 1, .writes = kb, .write_count = 1,
        .enabled = true, .evaluate = noop_dep}, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_engine_add_dependent_rule(engine, &(sio_dependent_rule_desc_t){
        .id = "r_ba", .depends_on = kb, .depends_count = 1, .writes = ka, .write_count = 1,
        .enabled = true, .evaluate = noop_dep}, &err), SIO_ERR_CYCLE_DETECTED);

    /* Three-node cycle: a -> b -> c -> a */
    SIO_ASSERT(sio_engine_add_dependent_rule(engine, &(sio_dependent_rule_desc_t){
        .id = "r_bc", .depends_on = kb, .depends_count = 1, .writes = kc, .write_count = 1,
        .enabled = true, .evaluate = noop_dep}, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_engine_add_dependent_rule(engine, &(sio_dependent_rule_desc_t){
        .id = "r_ca", .depends_on = kc, .depends_count = 1, .writes = ka, .write_count = 1,
        .enabled = true, .evaluate = noop_dep}, &err), SIO_ERR_CYCLE_DETECTED);

    SIO_ASSERT_EQ_INT(sio_engine_dependent_rule_count(engine), 2);
    sio_engine_destroy(engine);
}

/* 5. Atomic commit */
static void rule_set_brightness(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)ud;
    sio_proposal_set_int(p, "light.brightness", sio_input_param_int(in, "level", 50));
    sio_proposal_emit(p, "device.command.set_brightness", NULL);
}

static bool inv_brightness_bounds(const sio_snapshot_view_t *v, char *ebuf, size_t ecap, void *ud) {
    (void)ud;
    if (!sio_view_contains(v, "light.brightness")) {
        return true;
    }
    const int64_t b = sio_view_get_int(v, "light.brightness", 0);
    if (b < 0 || b > 100) {
        snprintf(ebuf, ecap, "brightness out of range");
        return false;
    }
    return true;
}

static void rule_reject_if_forced(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)ud;
    if (sio_input_param_bool(in, "force_fail", false)) {
        sio_proposal_emit(p, "should.never.be.published", NULL);
        sio_proposal_fail(p, "interlock active");
    }
}

static void rule_bump_a(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)in;
    (void)ud;
    sio_proposal_set_int(p, "a", 1);
}

static void rule_sneaky_writer(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)v;
    (void)ud;
    sio_proposal_set_int(p, "secret", 99);
    sio_proposal_emit(p, "sneaky.output", NULL);
}

static void test_atomic_commit(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    test_sink_log_t sink_log = {0};
    sio_engine_add_output_sink(engine, test_sink_cb, &sink_log);

    const char *trig_b[] = {"light.brightness.set"};
    const char *wb[] = {"light.brightness"};
    SIO_ASSERT(sio_engine_add_input_rule(engine, &(sio_input_rule_desc_t){
        .id = "set_brightness", .trigger_inputs = trig_b, .trigger_count = 1, .writes = wb, .write_count = 1,
        .enabled = true, .evaluate = rule_set_brightness}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_invariant(engine, &(sio_invariant_desc_t){
        .id = "brightness_bounds", .check = inv_brightness_bounds}, &err) == SIO_OK);

    const char *trig_tog[] = {"user.switch.toggle"};
    SIO_ASSERT(sio_engine_add_input_rule(engine, &(sio_input_rule_desc_t){
        .id = "reject_if_locked", .trigger_inputs = trig_tog, .trigger_count = 1,
        .enabled = true, .evaluate = rule_reject_if_forced}, &err) == SIO_OK);

    const sio_snapshot_t *before = sio_engine_snapshot(engine);

    /* Case 1: explicit fail() aborts atomically */
    sio_kv_map_t fp;
    sio_kv_map_init(&fp);
    sio_kv_map_set_bool(&fp, "force_fail", true);
    sio_input_t in_fail;
    sio_input_init(&in_fail, "user.switch.toggle", &fp, NULL);
    sio_kv_map_free(&fp);

    sio_evolution_result_t r_fail1;
    SIO_ASSERT(sio_engine_evolve(engine, &in_fail, &r_fail1) == SIO_ERR_RULE_FAILED);
    SIO_ASSERT(!r_fail1.committed);
    SIO_ASSERT_EQ_INT(r_fail1.output_count, 0);
    SIO_ASSERT_EQ_INT(sink_log.count, 0);
    const sio_snapshot_t *after1 = sio_engine_snapshot(engine);
    SIO_ASSERT(sio_snapshot_equals(after1, before));
    sio_snapshot_release(after1);
    sio_evolution_result_free(&r_fail1);
    sio_input_free(&in_fail);

    /* Case 2: invariant violation rolls back write & output */
    sio_kv_map_t bp_bad;
    sio_kv_map_init(&bp_bad);
    sio_kv_map_set_int(&bp_bad, "level", 150);
    sio_input_t in_bad;
    sio_input_init(&in_bad, "light.brightness.set", &bp_bad, NULL);
    sio_kv_map_free(&bp_bad);

    sio_evolution_result_t r_fail2;
    SIO_ASSERT(sio_engine_evolve(engine, &in_bad, &r_fail2) == SIO_ERR_INVARIANT_FAILED);
    SIO_ASSERT(!r_fail2.committed);
    SIO_ASSERT_EQ_INT(r_fail2.output_count, 0);
    SIO_ASSERT_EQ_INT(sink_log.count, 0);
    const sio_snapshot_t *after2 = sio_engine_snapshot(engine);
    SIO_ASSERT(sio_snapshot_equals(after2, before));
    sio_snapshot_release(after2);
    sio_evolution_result_free(&r_fail2);
    sio_input_free(&in_bad);

    /* Case 3: valid evolution commits after failures */
    sio_kv_map_t bp_ok;
    sio_kv_map_init(&bp_ok);
    sio_kv_map_set_int(&bp_ok, "level", 80);
    sio_input_t in_ok;
    sio_input_init(&in_ok, "light.brightness.set", &bp_ok, NULL);
    sio_kv_map_free(&bp_ok);

    sio_evolution_result_t r_ok;
    SIO_ASSERT(sio_engine_evolve(engine, &in_ok, &r_ok) == SIO_OK);
    SIO_ASSERT(r_ok.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(r_ok.snapshot), 1);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r_ok.snapshot, "light.brightness", 0), 80);
    SIO_ASSERT_EQ_INT(sink_log.count, 1);
    sio_evolution_result_free(&r_ok);
    sio_input_free(&in_ok);

    sio_snapshot_release(before);
    test_sink_free(&sink_log);
    sio_engine_destroy(engine);

    /* Case 4: DependentRule attempting undeclared write fails atomically */
    sio_kv_map_t init2;
    sio_kv_map_init(&init2);
    sio_kv_map_set_int(&init2, "a", 0);
    sio_kv_map_set_int(&init2, "secret", 0);
    sio_engine_t *eng2 = sio_engine_create_from_state(&init2, NULL, &err);
    sio_kv_map_free(&init2);

    const char *trig_bump[] = {"bump"};
    const char *ka[] = {"a"};
    SIO_ASSERT(sio_engine_add_input_rule(eng2, &(sio_input_rule_desc_t){
        .id = "bump_a", .trigger_inputs = trig_bump, .trigger_count = 1, .writes = ka, .write_count = 1,
        .enabled = true, .evaluate = rule_bump_a}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_dependent_rule(eng2, &(sio_dependent_rule_desc_t){
        .id = "sneaky_writer", .depends_on = ka, .depends_count = 1, .writes = NULL, .write_count = 0,
        .enabled = true, .evaluate = rule_sneaky_writer}, &err) == SIO_OK);

    sio_input_t in_bump;
    sio_input_init(&in_bump, "bump", NULL, NULL);
    sio_evolution_result_t r_sneaky;
    SIO_ASSERT(sio_engine_evolve(eng2, &in_bump, &r_sneaky) == SIO_ERR_UNDECLARED_WRITE);
    SIO_ASSERT(!r_sneaky.committed);
    SIO_ASSERT_EQ_INT(r_sneaky.output_count, 0);
    const sio_snapshot_t *s_eng2 = sio_engine_snapshot(eng2);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(s_eng2), 0);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(s_eng2, "a", -1), 0);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(s_eng2, "secret", -1), 0);

    sio_snapshot_release(s_eng2);
    sio_evolution_result_free(&r_sneaky);
    sio_input_free(&in_bump);
    sio_engine_destroy(eng2);
}

/* 6. Conflict detection */
static void rule_scene_bright(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_set_bool(p, "light.desired_on", true);
    sio_proposal_emit(p, "device.command.turn_on", NULL);
}

static void rule_scene_dark(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_set_bool(p, "light.desired_on", false);
}

static void rule_write_x_42(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_set_int(p, "x", 42);
}

static void rule_override_input(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_set_bool(p, "switch.on", true);
    sio_proposal_set_bool(p, "light.desired_on", false);
}

static void rule_sync_desired_simple(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)ud;
    sio_proposal_set_bool(p, "light.desired_on", sio_view_get_bool(v, "switch.on", false));
}

static void rule_flag_false(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_set_bool(p, "flag", false);
}

static void rule_flag_erase(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)v; (void)in; (void)ud;
    sio_proposal_erase(p, "flag");
}

static void test_conflict_detection(void) {
    sio_error_t err = {0};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    sio_kv_map_set_bool(&init, "switch.on", false);
    sio_kv_map_set_bool(&init, "light.desired_on", false);
    sio_engine_t *engine = sio_engine_create_from_state(&init, NULL, &err);
    sio_kv_map_free(&init);

    test_sink_log_t sink_log = {0};
    sio_engine_add_output_sink(engine, test_sink_cb, &sink_log);

    const char *trig_scene[] = {"scene.activate"};
    const char *w_des[] = {"light.desired_on"};
    SIO_ASSERT(sio_engine_add_input_rule(engine, &(sio_input_rule_desc_t){
        .id = "scene_bright", .trigger_inputs = trig_scene, .trigger_count = 1, .writes = w_des, .write_count = 1,
        .enabled = true, .evaluate = rule_scene_bright}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_input_rule(engine, &(sio_input_rule_desc_t){
        .id = "scene_dark", .trigger_inputs = trig_scene, .trigger_count = 1, .writes = w_des, .write_count = 1,
        .enabled = true, .evaluate = rule_scene_dark}, &err) == SIO_OK);

    const sio_snapshot_t *s0 = sio_engine_snapshot(engine);
    sio_input_t in_scene;
    sio_input_init(&in_scene, "scene.activate", NULL, NULL);
    sio_evolution_result_t r_conf;
    SIO_ASSERT(sio_engine_evolve(engine, &in_scene, &r_conf) == SIO_ERR_CONFLICT);
    SIO_ASSERT(!r_conf.committed);
    SIO_ASSERT_EQ_INT(r_conf.conflict_count, 1);
    SIO_ASSERT_STREQ(r_conf.conflicts[0].key, "light.desired_on");
    SIO_ASSERT_EQ_INT(r_conf.output_count, 0);
    SIO_ASSERT_EQ_INT(sink_log.count, 0);
    const sio_snapshot_t *s_cur = sio_engine_snapshot(engine);
    SIO_ASSERT(sio_snapshot_equals(s_cur, s0));
    sio_snapshot_release(s_cur);
    sio_snapshot_release(s0);
    sio_evolution_result_free(&r_conf);
    sio_input_free(&in_scene);
    test_sink_free(&sink_log);
    sio_engine_destroy(engine);

    /* ValueMismatch vs SingleWriter on identical values */
    sio_kv_map_t init2;
    sio_kv_map_init(&init2);
    sio_kv_map_set_int(&init2, "x", 0);
    sio_engine_t *eng2 = sio_engine_create_from_state(&init2, NULL, &err);
    sio_kv_map_free(&init2);

    const char *trig_go[] = {"go"};
    const char *wx[] = {"x"};
    SIO_ASSERT(sio_engine_add_input_rule(eng2, &(sio_input_rule_desc_t){
        .id = "w1", .trigger_inputs = trig_go, .trigger_count = 1, .writes = wx, .write_count = 1,
        .enabled = true, .evaluate = rule_write_x_42}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_input_rule(eng2, &(sio_input_rule_desc_t){
        .id = "w2", .trigger_inputs = trig_go, .trigger_count = 1, .writes = wx, .write_count = 1,
        .enabled = true, .evaluate = rule_write_x_42}, &err) == SIO_OK);

    sio_input_t in_go;
    sio_input_init(&in_go, "go", NULL, NULL);
    sio_evolution_result_t r_vm;
    SIO_ASSERT(sio_engine_evolve(eng2, &in_go, &r_vm) == SIO_OK);
    SIO_ASSERT(r_vm.committed);
    sio_evolution_result_free(&r_vm);

    sio_engine_set_conflict_policy(eng2, SIO_CONFLICT_SINGLE_WRITER);
    sio_evolution_result_t r_sw;
    SIO_ASSERT(sio_engine_evolve(eng2, &in_go, &r_sw) == SIO_ERR_CONFLICT);
    SIO_ASSERT(!r_sw.committed);
    SIO_ASSERT_EQ_INT(r_sw.conflict_count, 1);
    sio_evolution_result_free(&r_sw);
    sio_input_free(&in_go);
    sio_engine_destroy(eng2);

    /* Cross-stage conflict: InputRule vs DependentRule */
    sio_kv_map_t init3;
    sio_kv_map_init(&init3);
    sio_kv_map_set_bool(&init3, "switch.on", false);
    sio_kv_map_set_bool(&init3, "light.desired_on", false);
    sio_engine_t *eng3 = sio_engine_create_from_state(&init3, NULL, &err);
    sio_kv_map_free(&init3);

    const char *trig_f[] = {"force"};
    const char *w_both[] = {"switch.on", "light.desired_on"};
    const char *d_sw[] = {"switch.on"};
    SIO_ASSERT(sio_engine_add_input_rule(eng3, &(sio_input_rule_desc_t){
        .id = "override_input", .trigger_inputs = trig_f, .trigger_count = 1, .writes = w_both, .write_count = 2,
        .enabled = true, .evaluate = rule_override_input}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_dependent_rule(eng3, &(sio_dependent_rule_desc_t){
        .id = "sync_desired", .depends_on = d_sw, .depends_count = 1, .writes = w_des, .write_count = 1,
        .enabled = true, .evaluate = rule_sync_desired_simple}, &err) == SIO_OK);

    sio_input_t in_force;
    sio_input_init(&in_force, "force", NULL, NULL);
    sio_evolution_result_t r_cross;
    SIO_ASSERT(sio_engine_evolve(eng3, &in_force, &r_cross) == SIO_ERR_CONFLICT);
    SIO_ASSERT(!r_cross.committed);
    SIO_ASSERT_EQ_INT(r_cross.conflict_count, 1);
    SIO_ASSERT_STREQ(r_cross.conflicts[0].key, "light.desired_on");
    sio_evolution_result_free(&r_cross);
    sio_input_free(&in_force);
    sio_engine_destroy(eng3);

    /* Set vs Erase conflict */
    sio_kv_map_t init4;
    sio_kv_map_init(&init4);
    sio_kv_map_set_bool(&init4, "flag", true);
    sio_engine_t *eng4 = sio_engine_create_from_state(&init4, NULL, &err);
    sio_kv_map_free(&init4);

    const char *trig_c[] = {"collide"};
    const char *w_flag[] = {"flag"};
    SIO_ASSERT(sio_engine_add_input_rule(eng4, &(sio_input_rule_desc_t){
        .id = "setter", .trigger_inputs = trig_c, .trigger_count = 1, .writes = w_flag, .write_count = 1,
        .enabled = true, .evaluate = rule_flag_false}, &err) == SIO_OK);
    SIO_ASSERT(sio_engine_add_input_rule(eng4, &(sio_input_rule_desc_t){
        .id = "eraser", .trigger_inputs = trig_c, .trigger_count = 1, .writes = w_flag, .write_count = 1,
        .enabled = true, .evaluate = rule_flag_erase}, &err) == SIO_OK);

    sio_input_t in_col;
    sio_input_init(&in_col, "collide", NULL, NULL);
    sio_evolution_result_t r_erase;
    SIO_ASSERT(sio_engine_evolve(eng4, &in_col, &r_erase) == SIO_ERR_CONFLICT);
    SIO_ASSERT(!r_erase.committed);
    const sio_snapshot_t *s4 = sio_engine_snapshot(eng4);
    SIO_ASSERT(sio_snapshot_get_bool(s4, "flag", false));
    sio_snapshot_release(s4);
    sio_evolution_result_free(&r_erase);
    sio_input_free(&in_col);
    sio_engine_destroy(eng4);
}

/* 7. Dynamic configuration */
typedef struct {
    int64_t cap;
} limiter_ctx_t;

static void *limiter_ctx_clone(void *p) {
    limiter_ctx_t *dst = (limiter_ctx_t *)malloc(sizeof(limiter_ctx_t));
    if (dst && p) {
        *dst = *(const limiter_ctx_t *)p;
    }
    return dst;
}

static void limiter_ctx_free(void *p) {
    free(p);
}

static void eval_threshold_limiter(
    const sio_snapshot_view_t *v,
    const sio_input_t *in,
    sio_proposal_t *prop,
    void *ud) {
    (void)v;
    const limiter_ctx_t *ctx = (const limiter_ctx_t *)ud;
    const int64_t req = sio_input_param_int(in, "level", 50);
    sio_proposal_set_int(prop, "light.brightness", req > ctx->cap ? ctx->cap : req);
}

static sio_status_t factory_threshold_limiter(
    const char *id,
    const char *params_json,
    sio_world_config_t *target_cfg,
    bool enabled,
    void *factory_user_data,
    sio_error_t *err) {
    (void)factory_user_data;
    int64_t cap = 60;
    const char *p = params_json ? strstr(params_json, "max_brightness") : NULL;
    if (p) {
        const char *colon = strchr(p, ':');
        if (colon) {
            cap = strtoll(colon + 1, NULL, 10);
        }
    }
    limiter_ctx_t ctx = {cap};
    const char *trig[] = {"light.brightness.set"};
    const char *writes[] = {"light.brightness"};
    const sio_input_rule_desc_t desc = {
        .id = id,
        .trigger_inputs = trig,
        .trigger_count = 1,
        .writes = writes,
        .write_count = 1,
        .enabled = enabled,
        .evaluate = eval_threshold_limiter,
        .user_data = &ctx,
        .clone_user_data = limiter_ctx_clone,
        .destroy_user_data = limiter_ctx_free,
    };
    return sio_world_config_add_input_rule(target_cfg, &desc, err);
}

static void test_dynamic_configuration(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    sio_rule_registry_t *registry = sio_rule_registry_create();
    SIO_ASSERT(sio_rule_registry_register_input(
        registry, "threshold_limiter", factory_threshold_limiter, NULL, &err) == SIO_OK);

    const char *dynamic_json =
        "{"
        "  \"conflict_policy\": \"value_mismatch\","
        "  \"default_state\": { \"switch.locked\": false, \"light.brightness\": 50 },"
        "  \"rules\": ["
        "    {"
        "      \"id\": \"toggle_when_unlocked\","
        "      \"kind\": \"input\","
        "      \"on_input\": \"user.switch.toggle\","
        "      \"when\": [{ \"key\": \"switch.locked\", \"op\": \"equals\", \"value\": false }],"
        "      \"actions\": [{ \"op\": \"toggle\", \"key\": \"switch.on\" }]"
        "    },"
        "    {"
        "      \"id\": \"set_lock\","
        "      \"kind\": \"input\","
        "      \"on_input\": \"user.switch.lock\","
        "      \"actions\": [{ \"op\": \"set\", \"key\": \"switch.locked\", \"from_payload\": \"locked\" }]"
        "    },"
        "    {"
        "      \"id\": \"sync_desired\","
        "      \"kind\": \"dependent\","
        "      \"depends_on\": [\"switch.on\"],"
        "      \"writes\": [\"light.desired_on\"],"
        "      \"actions\": [{ \"op\": \"set\", \"key\": \"light.desired_on\", \"from_key\": \"switch.on\" }]"
        "    },"
        "    {"
        "      \"id\": \"emit_turn_on\","
        "      \"kind\": \"dependent\","
        "      \"depends_on\": [\"light.desired_on\"],"
        "      \"writes\": [],"
        "      \"when\": ["
        "        { \"key\": \"light.desired_on\", \"op\": \"changed\" },"
        "        { \"key\": \"light.desired_on\", \"op\": \"equals\", \"value\": true }"
        "      ],"
        "      \"emit\": [{ \"type\": \"device.command.turn_on\" }]"
        "    },"
        "    {"
        "      \"id\": \"night_brightness_cap\","
        "      \"kind\": \"input\","
        "      \"handler\": \"threshold_limiter\","
        "      \"params\": { \"max_brightness\": 40 }"
        "    }"
        "  ],"
        "  \"invariants\": ["
        "    { \"id\": \"brightness_0_100\", \"key\": \"light.brightness\", \"op\": \"between\", \"min\": 0, \"max\": 100 }"
        "  ]"
        "}";

    SIO_ASSERT(sio_engine_reconfigure_from_json_string(engine, dynamic_json, registry, &err) == SIO_OK);

    const sio_snapshot_t *seeded = sio_engine_snapshot(engine);
    SIO_ASSERT(!sio_snapshot_get_bool(seeded, "switch.locked", true));
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(seeded, "light.brightness", 0), 50);
    sio_snapshot_release(seeded);

    /* Brightness 95 capped to 40 by dynamic factory rule */
    sio_kv_map_t bp;
    sio_kv_map_init(&bp);
    sio_kv_map_set_int(&bp, "level", 95);
    sio_input_t in_br;
    sio_input_init(&in_br, "light.brightness.set", &bp, NULL);
    sio_kv_map_free(&bp);
    sio_evolution_result_t r_br;
    SIO_ASSERT(sio_engine_evolve(engine, &in_br, &r_br) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(r_br.snapshot, "light.brightness", 0), 40);
    sio_evolution_result_free(&r_br);
    sio_input_free(&in_br);

    /* Lock switch -> toggle does nothing; unlock -> toggle flips and emits turn_on */
    sio_kv_map_t lp_true, lp_false;
    sio_kv_map_init(&lp_true);
    sio_kv_map_set_bool(&lp_true, "locked", true);
    sio_kv_map_init(&lp_false);
    sio_kv_map_set_bool(&lp_false, "locked", false);

    sio_input_t in_lock, in_unlock, in_tog;
    sio_input_init(&in_lock, "user.switch.lock", &lp_true, NULL);
    sio_input_init(&in_unlock, "user.switch.lock", &lp_false, NULL);
    sio_input_init(&in_tog, "user.switch.toggle", NULL, NULL);
    sio_kv_map_free(&lp_true);
    sio_kv_map_free(&lp_false);

    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(engine, &in_lock, &res) == SIO_OK);
    sio_evolution_result_free(&res);

    SIO_ASSERT(sio_engine_evolve(engine, &in_tog, &res) == SIO_OK);
    SIO_ASSERT(!sio_snapshot_get_bool(res.snapshot, "switch.on", true));
    SIO_ASSERT_EQ_INT(res.output_count, 0);
    sio_evolution_result_free(&res);

    SIO_ASSERT(sio_engine_evolve(engine, &in_unlock, &res) == SIO_OK);
    sio_evolution_result_free(&res);

    SIO_ASSERT(sio_engine_evolve(engine, &in_tog, &res) == SIO_OK);
    SIO_ASSERT(sio_snapshot_get_bool(res.snapshot, "switch.on", false));
    SIO_ASSERT(sio_snapshot_get_bool(res.snapshot, "light.desired_on", false));
    SIO_ASSERT_EQ_INT(res.output_count, 1);
    SIO_ASSERT_STREQ(res.outputs[0].type, "device.command.turn_on");
    sio_evolution_result_free(&res);

    sio_input_free(&in_lock);
    sio_input_free(&in_unlock);
    sio_input_free(&in_tog);

    /* Dynamic config with dependency cycle must fail atomically leaving prior config intact */
    const char *cyclic_json =
        "{"
        "  \"rules\": ["
        "    { \"id\": \"c1\", \"kind\": \"dependent\", \"depends_on\": [\"x\"], \"writes\": [\"y\"], \"actions\": [] },"
        "    { \"id\": \"c2\", \"kind\": \"dependent\", \"depends_on\": [\"y\"], \"writes\": [\"x\"], \"actions\": [] }"
        "  ]"
        "}";
    SIO_ASSERT_EQ_INT(
        sio_engine_reconfigure_from_json_string(engine, cyclic_json, registry, &err), SIO_ERR_CYCLE_DETECTED);
    SIO_ASSERT_EQ_INT(sio_engine_input_rule_count(engine), 3);

    sio_rule_registry_destroy(registry);
    sio_engine_destroy(engine);
}

/* 8. Snapshot serialization */
static void test_snapshot_serialization(void) {
    sio_kv_map_t state;
    sio_kv_map_init(&state);
    sio_kv_map_set_bool(&state, "switch.on", true);
    sio_kv_map_set_bool(&state, "light.desired_on", true);
    sio_kv_map_set_bool(&state, "light.actual_on", false);
    sio_kv_map_set_int(&state, "light.level", 75);
    sio_kv_map_set_double(&state, "light.temp_k", 3200.5);
    sio_kv_map_set_string(&state, "light.label", "living_room");
    const sio_value_t nval = sio_value_null();
    sio_kv_map_set(&state, "light.note", &nval);

    sio_error_t err = {0};
    const sio_snapshot_t *orig = NULL;
    SIO_ASSERT(sio_snapshot_create(&state, 42, &orig, &err) == SIO_OK);
    sio_kv_map_free(&state);

    char *json_str = sio_snapshot_to_json_string(orig, true, &err);
    SIO_ASSERT(json_str != NULL);

    const sio_snapshot_t *restored = NULL;
    SIO_ASSERT(sio_snapshot_from_json_string(json_str, &restored, &err) == SIO_OK);
    sio_free_string(json_str);

    SIO_ASSERT(sio_snapshot_equals(orig, restored));
    SIO_ASSERT_EQ_INT(sio_snapshot_version(orig), sio_snapshot_version(restored));

    char d1[33], d2[33], sd1[33], sd2[33];
    sio_snapshot_canonical_digest(orig, d1);
    sio_snapshot_canonical_digest(restored, d2);
    sio_snapshot_state_digest(orig, sd1);
    sio_snapshot_state_digest(restored, sd2);
    SIO_ASSERT_STREQ(d1, d2);
    SIO_ASSERT_STREQ(sd1, sd2);

    sio_snapshot_release(orig);
    sio_snapshot_release(restored);

    const sio_snapshot_t *bad = NULL;
    SIO_ASSERT_EQ_INT(sio_snapshot_from_json_string("{bad json", &bad, &err), SIO_ERR_JSON_PARSE);
    SIO_ASSERT_EQ_INT(
        sio_snapshot_from_json_string("{\"version\": 1, \"state\": {\"arr\": [1, 2]}}", &bad, &err),
        SIO_ERR_JSON_PARSE);
}

/* 9. Deterministic replay */
static void test_deterministic_replay(void) {
    sio_error_t err = {0};
    sio_engine_t *live = sio_examples_smart_light_world(&err);
    SIO_ASSERT(live != NULL);
    const sio_snapshot_t *s0 = sio_engine_snapshot(live);

    test_sink_log_t live_outputs = {0};
    sio_engine_add_output_sink(live, test_sink_cb, &live_outputs);

    sio_replay_tape_t tape;
    SIO_ASSERT(sio_replay_tape_init(&tape, s0) == SIO_OK);
    SIO_ASSERT(sio_replay_tape_bind_engine(&tape, live) == SIO_OK);

    sio_kv_map_t fp;
    sio_kv_map_init(&fp);
    sio_kv_map_set_string(&fp, "reason", "rf_interference");

    sio_input_t seq[5];
    sio_input_init(&seq[0], "user.switch.toggle", NULL, NULL);
    sio_input_init(&seq[1], "device.feedback.failure", &fp, NULL);
    sio_input_init(&seq[2], "device.feedback.success", NULL, NULL);
    sio_input_init(&seq[3], "user.switch.toggle", NULL, NULL);
    sio_input_init(&seq[4], "device.feedback.success", NULL, NULL);
    sio_kv_map_free(&fp);

    for (size_t i = 0; i < 5; ++i) {
        sio_replay_tape_add_input(&tape, &seq[i]);
        sio_evolution_result_t step;
        SIO_ASSERT(sio_engine_evolve(live, &seq[i], &step) == SIO_OK);
        SIO_ASSERT(step.committed);
        sio_evolution_result_free(&step);
        sio_input_free(&seq[i]);
    }

    char *tape_json = sio_replay_tape_to_json_string(&tape, false, &err);
    SIO_ASSERT(tape_json != NULL);
    sio_replay_tape_t restored_tape = {0};
    SIO_ASSERT(sio_replay_tape_from_json_string(tape_json, &restored_tape, &err) == SIO_OK);
    sio_free_string(tape_json);

    sio_engine_t *rep_eng = sio_examples_smart_light_world(&err);
    SIO_ASSERT_STREQ(restored_tape.config_digest, tape.config_digest);
    sio_engine_t *empty_eng = sio_engine_create(NULL, NULL, &err);
    SIO_ASSERT(empty_eng != NULL);
    sio_replay_result_t rep_bad;
    SIO_ASSERT_EQ_INT(sio_engine_replay_tape(empty_eng, &restored_tape, &rep_bad),
                      SIO_ERR_CONFIG_MISMATCH);
    SIO_ASSERT_EQ_INT(rep_bad.all_committed, 0);
    sio_engine_destroy(empty_eng);
    sio_replay_result_t rep1, rep2;
    SIO_ASSERT(sio_engine_replay_tape(rep_eng, &restored_tape, &rep1) == SIO_OK);
    SIO_ASSERT(sio_engine_replay_tape(rep_eng, &restored_tape, &rep2) == SIO_OK);

    const sio_snapshot_t *live_final = sio_engine_snapshot(live);
    SIO_ASSERT(rep1.all_committed);
    SIO_ASSERT(sio_snapshot_equals(rep1.final_snapshot, live_final));
    SIO_ASSERT(sio_snapshot_equals(rep1.final_snapshot, rep2.final_snapshot));
    SIO_ASSERT_EQ_INT(rep1.step_count, 5);
    SIO_ASSERT_EQ_INT(rep1.output_count, live_outputs.count);
    SIO_ASSERT_EQ_INT(rep2.output_count, live_outputs.count);
    for (size_t i = 0; i < live_outputs.count; ++i) {
        SIO_ASSERT(sio_output_equals(&rep1.all_outputs[i], &live_outputs.items[i]));
        SIO_ASSERT(sio_output_equals(&rep2.all_outputs[i], &live_outputs.items[i]));
    }

    sio_snapshot_release(live_final);
    sio_snapshot_release(s0);
    sio_replay_result_free(&rep1);
    sio_replay_result_free(&rep2);
    sio_replay_tape_free(&restored_tape);
    sio_replay_tape_free(&tape);
    test_sink_free(&live_outputs);
    sio_engine_destroy(rep_eng);
    sio_engine_destroy(live);
}

/* 10. Output generation */
typedef struct {
    sio_engine_t *engine;
    test_sink_log_t log;
    bool sink_saw_committed_snapshot;
} output_order_ctx_t;

static void output_order_sink(const sio_output_t *out, void *ud) {
    output_order_ctx_t *ctx = (output_order_ctx_t *)ud;
    test_sink_cb(out, &ctx->log);
    const sio_snapshot_t *during = sio_engine_snapshot(ctx->engine);
    ctx->sink_saw_committed_snapshot =
        (sio_snapshot_version(during) == out->snapshot_version) &&
        sio_snapshot_get_bool(during, "light.desired_on", false);
    sio_snapshot_release(during);
}

static void test_output_generation(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    output_order_ctx_t ctx = {.engine = engine, .log = {0}, .sink_saw_committed_snapshot = false};
    sio_engine_add_output_sink(engine, output_order_sink, &ctx);

    sio_input_t toggle, ok;
    sio_input_init(&toggle, "user.switch.toggle", NULL, NULL);
    sio_input_init(&ok, "device.feedback.success", NULL, NULL);

    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(engine, &toggle, &r1) == SIO_OK);
    SIO_ASSERT(r1.committed);
    SIO_ASSERT_EQ_INT(r1.output_count, 1);
    SIO_ASSERT_STREQ(r1.outputs[0].type, "device.command.turn_on");
    SIO_ASSERT(ctx.sink_saw_committed_snapshot);
    SIO_ASSERT_EQ_INT(ctx.log.count, 1);
    sio_evolution_result_free(&r1);

    sio_evolution_result_t r2;
    SIO_ASSERT(sio_engine_evolve(engine, &ok, &r2) == SIO_OK);
    SIO_ASSERT(r2.committed);
    SIO_ASSERT_EQ_INT(r2.output_count, 0);
    SIO_ASSERT_EQ_INT(ctx.log.count, 1);
    sio_evolution_result_free(&r2);

    sio_evolution_result_t r3;
    SIO_ASSERT(sio_engine_evolve(engine, &toggle, &r3) == SIO_OK);
    SIO_ASSERT(r3.committed);
    SIO_ASSERT_EQ_INT(r3.output_count, 1);
    SIO_ASSERT_STREQ(r3.outputs[0].type, "device.command.turn_off");
    SIO_ASSERT_EQ_INT(ctx.log.count, 2);
    sio_evolution_result_free(&r3);

    sio_input_free(&toggle);
    sio_input_free(&ok);
    test_sink_free(&ctx.log);
    sio_engine_destroy(engine);
}

/* 11. Failure feedback */
static void test_failure_feedback(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    sio_input_t toggle, fail, ok;
    sio_input_init(&toggle, "user.switch.toggle", NULL, NULL);
    sio_kv_map_t fp;
    sio_kv_map_init(&fp);
    sio_kv_map_set_string(&fp, "reason", "bulb_unreachable");
    sio_input_init(&fail, "device.feedback.failure", &fp, NULL);
    sio_kv_map_free(&fp);
    sio_input_init(&ok, "device.feedback.success", NULL, NULL);

    /* 1. Toggle switch -> command emitted, actual_on still false */
    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(engine, &toggle, &r1) == SIO_OK);
    SIO_ASSERT_EQ_INT(r1.output_count, 1);
    SIO_ASSERT_STREQ(r1.outputs[0].type, "device.command.turn_on");
    SIO_ASSERT(sio_snapshot_get_bool(r1.snapshot, "switch.on", false));
    SIO_ASSERT(sio_snapshot_get_bool(r1.snapshot, "light.desired_on", false));
    SIO_ASSERT(!sio_snapshot_get_bool(r1.snapshot, "light.actual_on", true));
    sio_evolution_result_free(&r1);

    /* 2. Failure feedback -> actual_on remains false, error captured, alert emitted */
    sio_evolution_result_t r2;
    SIO_ASSERT(sio_engine_evolve(engine, &fail, &r2) == SIO_OK);
    SIO_ASSERT(sio_snapshot_get_bool(r2.snapshot, "light.desired_on", false));
    SIO_ASSERT(!sio_snapshot_get_bool(r2.snapshot, "light.actual_on", true));
    SIO_ASSERT_STREQ(sio_snapshot_get_string(r2.snapshot, "light.last_error", ""), "bulb_unreachable");
    SIO_ASSERT_EQ_INT(r2.output_count, 1);
    SIO_ASSERT_STREQ(r2.outputs[0].type, "device.alert.command_failed");
    sio_evolution_result_free(&r2);

    /* 3. Subsequent success feedback -> actual_on converges to true and error clears */
    sio_evolution_result_t r3;
    SIO_ASSERT(sio_engine_evolve(engine, &ok, &r3) == SIO_OK);
    SIO_ASSERT(sio_snapshot_get_bool(r3.snapshot, "light.actual_on", false));
    SIO_ASSERT(!sio_snapshot_contains(r3.snapshot, "light.last_error"));
    SIO_ASSERT_EQ_INT(r3.output_count, 0);
    sio_evolution_result_free(&r3);

    sio_input_free(&toggle);
    sio_input_free(&fail);
    sio_input_free(&ok);
    sio_engine_destroy(engine);
}

/* 12. OutputSink synchronous re-entrancy guard */
typedef struct {
    sio_engine_t *engine;
    sio_status_t observed_status;
    bool snapshot_read_ok;
} reentrant_ctx_t;

static void reentrant_sink(const sio_output_t *out, void *ud) {
    (void)out;
    reentrant_ctx_t *ctx = (reentrant_ctx_t *)ud;

    /* Reading snapshot inside sink must succeed safely */
    const sio_snapshot_t *snap = sio_engine_snapshot(ctx->engine);
    ctx->snapshot_read_ok = (snap != NULL && sio_snapshot_version(snap) == 1);
    sio_snapshot_release(snap);

    /* Calling evolve() synchronously inside sink must fail with SIO_ERR_REENTRANT, never deadlock */
    sio_input_t nested_in;
    sio_input_init(&nested_in, "user.switch.toggle", NULL, NULL);
    sio_evolution_result_t nested_res;
    ctx->observed_status = sio_engine_evolve(ctx->engine, &nested_in, &nested_res);
    SIO_ASSERT(!nested_res.committed);
    sio_evolution_result_free(&nested_res);
    sio_input_free(&nested_in);
}

static void test_sink_reentrancy_guard(void) {
    sio_error_t err = {0};
    sio_engine_t *engine = sio_examples_smart_light_world(&err);
    SIO_ASSERT(engine != NULL);

    reentrant_ctx_t ctx = {.engine = engine, .observed_status = SIO_OK, .snapshot_read_ok = false};
    sio_engine_add_output_sink(engine, reentrant_sink, &ctx);

    sio_input_t in;
    sio_input_init(&in, "user.switch.toggle", NULL, NULL);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(engine, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT(ctx.snapshot_read_ok);
    SIO_ASSERT_EQ_INT(ctx.observed_status, SIO_ERR_REENTRANT);

    sio_evolution_result_free(&res);
    sio_input_free(&in);
    sio_engine_destroy(engine);
}

typedef struct {
    sio_engine_t *engine;
    sio_status_t evolve_status;
    sio_status_t mutate_status;
    bool nested_snapshot_ok;
} rule_reentry_ctx_t;

static void rule_reentry_cb(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    rule_reentry_ctx_t *ctx = (rule_reentry_ctx_t *)user_data;
    sio_input_t nested;
    SIO_ASSERT(sio_input_init(&nested, "go", NULL, NULL) == SIO_OK);
    sio_evolution_result_t nested_res;
    ctx->evolve_status = sio_engine_evolve(ctx->engine, &nested, &nested_res);
    ctx->nested_snapshot_ok = nested_res.snapshot != NULL && !nested_res.committed;
    sio_evolution_result_free(&nested_res);
    sio_input_free(&nested);
    sio_error_t err = {0};
    ctx->mutate_status = sio_engine_set_rule_enabled(ctx->engine, "go", false, &err);
    SIO_ASSERT(sio_proposal_set_int(prop, "x", 1) == SIO_OK);
}

/* 12b. Engine callbacks (not only OutputSink) get fail-fast re-entrancy semantics. */
static void test_rule_callback_reentrancy(void) {
    sio_error_t err = {0};
    rule_reentry_ctx_t ctx = {.engine = NULL, .evolve_status = SIO_OK,
                              .mutate_status = SIO_OK, .nested_snapshot_ok = false};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    sio_world_config_t *cfg = sio_world_config_create();
    const char *triggers[] = {"go"};
    const char *writes[] = {"x"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "go", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true,
        .evaluate = rule_reentry_cb, .user_data = &ctx}, &err) == SIO_OK);
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    ctx.engine = eng;
    sio_input_t go;
    SIO_ASSERT(sio_input_init(&go, "go", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(eng, &go, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(ctx.evolve_status, SIO_ERR_REENTRANT);
    SIO_ASSERT_EQ_INT(ctx.mutate_status, SIO_ERR_REENTRANT);
    SIO_ASSERT(ctx.nested_snapshot_ok);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(res.snapshot, "x", -1), 1);
    sio_evolution_result_free(&res);
    sio_input_free(&go);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    sio_engine_destroy(eng);
}

/* 13. Strict JSON config & snapshot validation */
static void test_strict_config_validation(void) {
    sio_error_t err = {0};
    const sio_snapshot_t *snap = NULL;
    SIO_ASSERT_EQ_INT(
        sio_snapshot_from_json_string("{\"version\": 1.5, \"state\": {}}", &snap, &err),
        SIO_ERR_JSON_PARSE);

    sio_world_config_t *cfg = NULL;
    /* Unknown condition operator rejected at load time */
    SIO_ASSERT_EQ_INT(
        sio_world_config_from_json_string(
            "{\"rules\":[{\"id\":\"r1\",\"kind\":\"input\",\"on_input\":\"x\","
            "\"when\":[{\"key\":\"a\",\"op\":\"bogus_op\",\"value\":1}],\"actions\":[]}]}",
            NULL,
            &cfg,
            &err),
        SIO_ERR_JSON_PARSE);

    /* Unknown action operator rejected at load time */
    SIO_ASSERT_EQ_INT(
        sio_world_config_from_json_string(
            "{\"rules\":[{\"id\":\"r1\",\"kind\":\"input\",\"on_input\":\"x\","
            "\"actions\":[{\"op\":\"teleport\",\"key\":\"a\"}]}]}",
            NULL,
            &cfg,
            &err),
        SIO_ERR_JSON_PARSE);

    /* 'set' without value / from_key / from_payload rejected at load time */
    SIO_ASSERT_EQ_INT(
        sio_world_config_from_json_string(
            "{\"rules\":[{\"id\":\"r1\",\"kind\":\"input\",\"on_input\":\"x\","
            "\"actions\":[{\"op\":\"set\",\"key\":\"a\"}]}]}",
            NULL,
            &cfg,
            &err),
        SIO_ERR_JSON_PARSE);

    /* Unknown invariant operator rejected at load time */
    SIO_ASSERT_EQ_INT(
        sio_world_config_from_json_string(
            "{\"invariants\":[{\"id\":\"i1\",\"key\":\"a\",\"op\":\"magic\"}]}",
            NULL,
            &cfg,
            &err),
        SIO_ERR_JSON_PARSE);
}

/* 14. Multi-threaded concurrency (TSan stress test) */
static void rule_inc_counter(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)in;
    (void)ud;
    const int64_t next = sio_view_get_int(v, "counter.raw", 0) + 1;
    sio_proposal_set_int(p, "counter.raw", next);
}

static void rule_double_counter(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)ud;
    sio_proposal_set_int(p, "counter.doubled", sio_view_get_int(v, "counter.raw", 0) * 2);
}

static bool inv_counter_consistent(const sio_snapshot_view_t *v, char *ebuf, size_t ecap, void *ud) {
    (void)ud;
    const int64_t raw = sio_view_get_int(v, "counter.raw", 0);
    const int64_t dbl = sio_view_get_int(v, "counter.doubled", 0);
    if (dbl != raw * 2) {
        snprintf(ebuf, ecap, "doubled mismatch");
        return false;
    }
    return true;
}

typedef struct {
    sio_engine_t *engine;
    int iterations;
} mt_worker_arg_t;

static void *mt_writer_thread(void *arg) {
    mt_worker_arg_t *w = (mt_worker_arg_t *)arg;
    sio_input_t in;
    sio_input_init(&in, "inc", NULL, NULL);
    for (int i = 0; i < w->iterations; ++i) {
        sio_evolution_result_t res;
        if (sio_engine_evolve(w->engine, &in, &res) != SIO_OK || !res.committed) {
            sio_evolution_result_free(&res);
            sio_input_free(&in);
            return (void *)1;
        }
        sio_evolution_result_free(&res);
    }
    sio_input_free(&in);
    return NULL;
}

static void *mt_reader_thread(void *arg) {
    mt_worker_arg_t *w = (mt_worker_arg_t *)arg;
    uint64_t last_ver = 0;
    for (int i = 0; i < w->iterations; ++i) {
        const sio_snapshot_t *snap = sio_engine_snapshot(w->engine);
        const uint64_t ver = sio_snapshot_version(snap);
        const int64_t raw = sio_snapshot_get_int(snap, "counter.raw", -1);
        const int64_t dbl = sio_snapshot_get_int(snap, "counter.doubled", -1);
        const bool ok = (ver >= last_ver) && (raw == (int64_t)ver) && (dbl == raw * 2);
        last_ver = ver;
        sio_snapshot_release(snap);
        if (!ok) {
            return (void *)1;
        }
    }
    return NULL;
}

static void noop_mt_sink(const sio_output_t *out, void *ud) {
    (void)out;
    atomic_size_t *cnt = (atomic_size_t *)ud;
    atomic_fetch_add_explicit(cnt, 1, memory_order_relaxed);
}

static void test_concurrent_evolution(void) {
    sio_error_t err = {0};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    sio_kv_map_set_int(&init, "counter.raw", 0);
    sio_kv_map_set_int(&init, "counter.doubled", 0);

    sio_world_config_t *cfg = sio_world_config_create();
    const char *t_inc[] = {"inc"};
    const char *w_raw[] = {"counter.raw"};
    const char *w_dbl[] = {"counter.doubled"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "inc_raw", .trigger_inputs = t_inc, .trigger_count = 1, .writes = w_raw, .write_count = 1,
        .enabled = true, .evaluate = rule_inc_counter}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_dependent_rule(cfg, &(sio_dependent_rule_desc_t){
        .id = "dbl", .depends_on = w_raw, .depends_count = 1, .writes = w_dbl, .write_count = 1,
        .enabled = true, .evaluate = rule_double_counter}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_invariant(cfg, &(sio_invariant_desc_t){
        .id = "consistent", .check = inv_counter_consistent}, &err) == SIO_OK);

    sio_engine_t *engine = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(engine != NULL);
    sio_kv_map_free(&init);
    sio_world_config_destroy(cfg);

    atomic_size_t sink_hits = 0;
    sio_engine_add_output_sink(engine, noop_mt_sink, &sink_hits);

    pthread_t writers[4];
    pthread_t readers[2];
    mt_worker_arg_t warg = {.engine = engine, .iterations = 100};
    mt_worker_arg_t rarg = {.engine = engine, .iterations = 400};

    for (int i = 0; i < 4; ++i) {
        SIO_ASSERT(pthread_create(&writers[i], NULL, mt_writer_thread, &warg) == 0);
    }
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_create(&readers[i], NULL, mt_reader_thread, &rarg) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        void *rc = NULL;
        SIO_ASSERT(pthread_join(writers[i], &rc) == 0 && rc == NULL);
    }
    for (int i = 0; i < 2; ++i) {
        void *rc = NULL;
        SIO_ASSERT(pthread_join(readers[i], &rc) == 0 && rc == NULL);
    }

    const sio_snapshot_t *final = sio_engine_snapshot(engine);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(final), 400);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(final, "counter.raw", 0), 400);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(final, "counter.doubled", 0), 800);
    sio_snapshot_release(final);
    sio_engine_destroy(engine);
}

/* 15. Zero-malloc Static World (double-buffered native C structs) */
typedef struct {
    uint64_t version;
    int32_t a;
    bool b;
    int32_t c;
    int32_t d;
    int32_t e_hits;
} static_dag_state_t;

enum {
    SF_A = 0,
    SF_B = 1,
    SF_C = 2,
    SF_D = 3,
    SF_E_HITS = 4
};

static void st_set_a(const sio_static_view_t *v, const sio_static_input_t *in, sio_static_proposal_t *p, void *ud) {
    (void)v;
    (void)ud;
    int32_t val = 0;
    if (in->payload_size == sizeof(val)) {
        memcpy(&val, in->payload, sizeof(val));
    }
    if (val == -999) {
        sio_static_emit(p, 77U, NULL, 0);
        sio_static_fail(p, "bad static value");
        return;
    }
    sio_static_set_i32(p, SF_A, val);
}

static void st_set_a_conflict(const sio_static_view_t *v, const sio_static_input_t *in, sio_static_proposal_t *p, void *ud) {
    (void)v;
    (void)in;
    (void)ud;
    sio_static_set_i32(p, SF_A, 12345);
}

static void st_derive_b(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    const static_dag_state_t *s = (const static_dag_state_t *)v->state;
    sio_static_set_bool(p, SF_B, s->a > 0);
}

static void st_derive_c(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    const static_dag_state_t *s = (const static_dag_state_t *)v->state;
    sio_static_set_i32(p, SF_C, s->a * 2);
}

static void st_derive_d(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    const static_dag_state_t *s = (const static_dag_state_t *)v->state;
    sio_static_set_i32(p, SF_D, (s->b ? 100 : 0) + s->c);
    sio_static_emit(p, 1U, &s->c, sizeof(s->c));
}

static void st_derive_e(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    const static_dag_state_t *s = (const static_dag_state_t *)v->state;
    sio_static_set_i32(p, SF_E_HITS, s->e_hits + 1);
}

static bool st_inv_a_limit(const sio_static_view_t *v, char *ebuf, size_t ecap, void *ud) {
    (void)ud;
    const static_dag_state_t *s = (const static_dag_state_t *)v->state;
    if (s->a > 1000) {
        snprintf(ebuf, ecap, "a > 1000");
        return false;
    }
    return true;
}

typedef struct {
    sio_static_world_t *world;
    sio_status_t reenter_status;
    size_t sink_count;
} static_sink_ctx_t;

static void static_reenter_sink(const sio_static_output_t *out, void *ud) {
    (void)out;
    static_sink_ctx_t *ctx = (static_sink_ctx_t *)ud;
    ctx->sink_count++;
    const sio_static_input_t nested = {.type = 1U, .payload_size = 0};
    sio_static_result_t nres;
    ctx->reenter_status = sio_static_world_evolve(ctx->world, &nested, &nres);
}

static void test_static_world_zero_malloc(void) {
    static_dag_state_t ba, bb, bw;
    static_dag_state_t ra, rb, rw;
    sio_static_world_t world;

    const sio_static_field_desc_t flds[] = {
        {SF_A, "a", offsetof(static_dag_state_t, a), sizeof(int32_t), SIO_STATIC_FLD_I32},
        {SF_B, "b", offsetof(static_dag_state_t, b), sizeof(bool), SIO_STATIC_FLD_BOOL},
        {SF_C, "c", offsetof(static_dag_state_t, c), sizeof(int32_t), SIO_STATIC_FLD_I32},
        {SF_D, "d", offsetof(static_dag_state_t, d), sizeof(int32_t), SIO_STATIC_FLD_I32},
        {SF_E_HITS, "e_hits", offsetof(static_dag_state_t, e_hits), sizeof(int32_t), SIO_STATIC_FLD_I32},
    };
    const sio_static_schema_t schema = {
        .state_size = sizeof(static_dag_state_t),
        .fields = flds,
        .field_count = 5,
        .has_version_field = true,
        .version_field_offset = offsetof(static_dag_state_t, version),
        .conflict_policy = SIO_CONFLICT_VALUE_MISMATCH,
    };

    const static_dag_state_t init = {.version = 0, .a = 0, .b = false, .c = 0, .d = 0, .e_hits = 0};
    const sio_static_input_rule_t in_rules[] = {
        {.id = "set_a", .trigger_inputs = {1U}, .trigger_count = 1, .writes_mask = (1ULL << SF_A),
         .enabled = true, .evaluate = st_set_a},
        {.id = "conflict_a", .trigger_inputs = {99U}, .trigger_count = 1, .writes_mask = (1ULL << SF_A),
         .enabled = true, .evaluate = st_set_a_conflict},
    };
    const sio_static_dep_rule_t dep_rules[] = {
        {.id = "derive_b", .depends_mask = (1ULL << SF_A), .writes_mask = (1ULL << SF_B),
         .enabled = true, .evaluate = st_derive_b},
        {.id = "derive_c", .depends_mask = (1ULL << SF_A), .writes_mask = (1ULL << SF_C),
         .enabled = true, .evaluate = st_derive_c},
        {.id = "derive_d", .depends_mask = (1ULL << SF_B) | (1ULL << SF_C), .writes_mask = (1ULL << SF_D),
         .enabled = true, .evaluate = st_derive_d},
        {.id = "derive_e", .depends_mask = (1ULL << SF_B), .writes_mask = (1ULL << SF_E_HITS),
         .enabled = true, .evaluate = st_derive_e},
    };
    const sio_static_invariant_t invs[] = {
        {.id = "a_limit", .check = st_inv_a_limit},
    };

    sio_error_t err = {0};
    SIO_ASSERT(sio_static_world_init(
        &world, &schema, &init, &ba, &bb, &bw, in_rules, 2, dep_rules, 4, invs, 1, &err) == SIO_OK);

    /* Cycle rejection in static world */
    sio_static_world_t bad_world;
    const sio_static_dep_rule_t cyclic_deps[] = {
        {.id = "c1", .depends_mask = (1ULL << SF_A), .writes_mask = (1ULL << SF_B), .enabled = true, .evaluate = st_derive_b},
        {.id = "c2", .depends_mask = (1ULL << SF_B), .writes_mask = (1ULL << SF_A), .enabled = true, .evaluate = st_derive_b},
    };
    SIO_ASSERT_EQ_INT(
        sio_static_world_init(&bad_world, &schema, &init, &ra, &rb, &rw, NULL, 0, cyclic_deps, 2, NULL, 0, &err),
        SIO_ERR_CYCLE_DETECTED);

    static_sink_ctx_t sctx = {.world = &world, .reenter_status = SIO_OK, .sink_count = 0};
    sio_static_world_set_sink(&world, static_reenter_sink, &sctx);

    /* Hold pointer to published buffer v0 before evolution */
    uint64_t v0_num = 0;
    const static_dag_state_t *s0_ptr = (const static_dag_state_t *)sio_static_world_snapshot(&world, &v0_num);
    SIO_ASSERT_EQ_INT(v0_num, 0);

    sio_static_input_t in1 = {.type = 1U, .payload_size = sizeof(int32_t)};
    const int32_t val5 = 5;
    memcpy(in1.payload, &val5, sizeof(val5));

    sio_static_result_t r1;
    SIO_ASSERT(sio_static_world_evolve(&world, &in1, &r1) == SIO_OK);
    SIO_ASSERT(r1.committed);
    SIO_ASSERT_EQ_INT(sctx.reenter_status, SIO_ERR_REENTRANT);
    SIO_ASSERT_EQ_INT(sctx.sink_count, 1);

    const static_dag_state_t *s1 = (const static_dag_state_t *)r1.snapshot;
    SIO_ASSERT_EQ_INT(s1->version, 1);
    SIO_ASSERT_EQ_INT(s1->a, 5);
    SIO_ASSERT(s1->b);
    SIO_ASSERT_EQ_INT(s1->c, 10);
    SIO_ASSERT_EQ_INT(s1->d, 110);
    SIO_ASSERT_EQ_INT(s1->e_hits, 1);
    /* Previously held double-buffer s0_ptr remains immutable! */
    SIO_ASSERT_EQ_INT(s0_ptr->version, 0);
    SIO_ASSERT_EQ_INT(s0_ptr->a, 0);

    /* Step 2: a = 7 -> b unchanged -> derive_e skipped incrementally! */
    const int32_t val7 = 7;
    sio_static_input_t in2 = {.type = 1U, .payload_size = sizeof(int32_t)};
    memcpy(in2.payload, &val7, sizeof(val7));
    sio_static_result_t r2;
    SIO_ASSERT(sio_static_world_evolve(&world, &in2, &r2) == SIO_OK);
    const static_dag_state_t *s2 = (const static_dag_state_t *)r2.snapshot;
    SIO_ASSERT_EQ_INT(s2->version, 2);
    SIO_ASSERT_EQ_INT(s2->d, 114);
    SIO_ASSERT_EQ_INT(s2->e_hits, 1);

    /* Invariant violation & explicit failure rollback atomically */
    const int32_t val_bad = 2000;
    sio_static_input_t in_bad = {.type = 1U, .payload_size = sizeof(int32_t)};
    memcpy(in_bad.payload, &val_bad, sizeof(val_bad));
    sio_static_result_t r_bad;
    SIO_ASSERT_EQ_INT(sio_static_world_evolve(&world, &in_bad, &r_bad), SIO_ERR_INVARIANT_FAILED);
    SIO_ASSERT(!r_bad.committed);
    SIO_ASSERT_EQ_INT(sctx.sink_count, 2);

    /* Deterministic zero-malloc replay */
    const sio_static_input_t seq[2] = {in1, in2};
    sio_static_output_t rep_outs[8];
    uint64_t rep_ver = 0;
    size_t rep_out_cnt = 0;
    bool all_ok = false;
    SIO_ASSERT(sio_static_world_replay(
        &world, &init, 0, &ra, &rb, &rw, seq, 2,
        &rep_ver, rep_outs, 8, &rep_out_cnt, &all_ok, &err) == SIO_OK);
    SIO_ASSERT(all_ok);
    SIO_ASSERT_EQ_INT(rep_ver, 2);
    SIO_ASSERT_EQ_INT(rep_out_cnt, 2);
}

/* 16. Crash-safe Persistence (Atomic Checkpoint + WAL + Truncated-Tail Power Loss Recovery) */
static void test_persistence_checkpoint_wal(void) {
    char ckpt_path[128], wal_path[128];
    test_temp_path(ckpt_path, sizeof(ckpt_path), "ckpt");
    test_temp_path(wal_path, sizeof(wal_path), "wal");
    (void)unlink(ckpt_path);
    (void)unlink(wal_path);

    sio_error_t err = {0};
    sio_engine_t *eng = sio_examples_smart_light_world(&err);
    SIO_ASSERT(eng != NULL);

    /* Step 1: evolve toggle -> save atomic checkpoint at v1 */
    sio_input_t in_tog, in_ok;
    sio_input_init(&in_tog, "user.switch.toggle", NULL, "panel");
    sio_input_init(&in_ok, "device.feedback.success", NULL, "bulb");

    sio_evolution_result_t r1;
    SIO_ASSERT(sio_engine_evolve(eng, &in_tog, &r1) == SIO_OK);
    SIO_ASSERT(sio_persist_save_snapshot(ckpt_path, r1.snapshot, &err) == SIO_OK);
    sio_evolution_result_free(&r1);

    /* Step 2: append 2 further inputs into WAL and evolve live engine to v3 */
    sio_wal_t *wal = NULL;
    SIO_ASSERT(sio_wal_open(wal_path, true, &wal, &err) == SIO_OK);
    SIO_ASSERT(sio_wal_append(wal, &in_ok, &err) == SIO_OK);
    SIO_ASSERT(sio_wal_append(wal, &in_tog, &err) == SIO_OK);
    sio_wal_close(wal);

    sio_evolution_result_t r2, r3;
    SIO_ASSERT(sio_engine_evolve(eng, &in_ok, &r2) == SIO_OK);
    SIO_ASSERT(sio_engine_evolve(eng, &in_tog, &r3) == SIO_OK);
    const sio_snapshot_t *expected_snap = sio_snapshot_retain(r3.snapshot);
    sio_evolution_result_free(&r2);
    sio_evolution_result_free(&r3);
    sio_engine_destroy(eng);

    /* Simulate mid-write power loss at EOF of WAL (partial SIOW header + payload bytes) */
    const int wfd = open(wal_path, O_WRONLY | O_APPEND);
    SIO_ASSERT(wfd >= 0);
    const uint8_t partial_tail[12] = {'S', 'I', 'O', 'W', 2, 0, 0, 0, 50, 0, 0, 0};
    SIO_ASSERT(write(wfd, partial_tail, sizeof(partial_tail)) == (ssize_t)sizeof(partial_tail));
    close(wfd);

    /* Recover from checkpoint + WAL: must recover exact v3 state and report truncated tail ignored */
    sio_world_config_t *cfg = sio_examples_smart_light_config(&err);
    sio_engine_t *recovered = NULL;
    size_t replayed_count = 0;
    bool tail_ignored = false;
    SIO_ASSERT(sio_persist_recover_engine(
        cfg, NULL, ckpt_path, wal_path, &recovered, &replayed_count, &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed_count, 2);
    SIO_ASSERT(tail_ignored);

    const sio_snapshot_t *rec_snap = sio_engine_snapshot(recovered);
    SIO_ASSERT(sio_snapshot_equals(rec_snap, expected_snap));

    sio_snapshot_release(rec_snap);
    sio_snapshot_release(expected_snap);
    sio_engine_destroy(recovered);

    /* Mid-file WAL corruption must fail explicitly instead of silently ignoring */
    const int cfd = open(wal_path, O_WRONLY);
    SIO_ASSERT(cfd >= 0);
    const uint8_t corrupt_byte = 0xFFU;
    /* Byte 40 is inside the first record's payload (after its 32-byte header),
       so this must be detected by the CRC branch, not by sequence validation. */
    SIO_ASSERT(lseek(cfd, 40, SEEK_SET) == 40);
    SIO_ASSERT(write(cfd, &corrupt_byte, 1) == 1);
    close(cfd);

    sio_engine_t *bad_rec = NULL;
    SIO_ASSERT_EQ_INT(
        sio_persist_recover_engine(cfg, NULL, ckpt_path, wal_path, &bad_rec, NULL, NULL, &err),
        SIO_ERR_JSON_PARSE);
    SIO_ASSERT(bad_rec == NULL);

    sio_world_config_destroy(cfg);
    sio_input_free(&in_tog);
    sio_input_free(&in_ok);
    (void)unlink(ckpt_path);
    (void)unlink(wal_path);
}

/* 17. OutputSink lifecycle, reentrant read-only queries, nested engine guard */
static void rv_emit_two_rule(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    (void)user_data;
    sio_proposal_set_int(prop, "x", 1);
    sio_proposal_emit(prop, "rv.output.one", NULL);
    sio_proposal_emit(prop, "rv.output.two", NULL);
}

static sio_engine_t *rv_make_two_output_engine(void) {
    sio_error_t err = {0};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    sio_world_config_t *cfg = sio_world_config_create();
    SIO_ASSERT(cfg != NULL);
    const char *triggers[] = {"go"};
    const char *writes[] = {"x"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "emit_two", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true,
        .evaluate = rv_emit_two_rule}, &err) == SIO_OK);
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    return eng;
}

typedef struct {
    sio_engine_t *engine;
    uint64_t sink_id;
} rv_remove_ctx_t;

static int g_rv_removed_sink_calls;

static void rv_self_removing_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    rv_remove_ctx_t *ctx = (rv_remove_ctx_t *)user_data;
    g_rv_removed_sink_calls++;
    SIO_ASSERT(g_rv_removed_sink_calls == 1);
    sio_engine_remove_output_sink(ctx->engine, ctx->sink_id);
    free(ctx);
}

static void rv_counting_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    int *calls = (int *)user_data;
    (*calls)++;
}

static sio_engine_t *g_rv_nested_a;
static sio_engine_t *g_rv_nested_b;
static sio_status_t g_rv_nested_reenter;

static void rv_query_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    bool *ok = (bool *)user_data;
    bool good = sio_engine_input_rule_count(g_rv_nested_a) == 1 &&
                sio_engine_dependent_rule_count(g_rv_nested_a) == 0 &&
                sio_engine_conflict_policy(g_rv_nested_a) == SIO_CONFLICT_VALUE_MISMATCH;
    char **ids = NULL;
    size_t count = 99;
    if (sio_engine_get_dependent_rule_order(g_rv_nested_a, &ids, &count) != SIO_OK ||
        ids != NULL || count != 0) {
        good = false;
    }
    sio_free_string_array(ids, count);
    *ok = good;
}

static void rv_nested_a_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    (void)user_data;
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "go", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    const sio_status_t st = sio_engine_evolve(g_rv_nested_b, &in, &res);
    if (st == SIO_OK) {
        sio_evolution_result_free(&res);
    }
    sio_input_free(&in);
}

static void rv_nested_b_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    (void)user_data;
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "go", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    g_rv_nested_reenter = sio_engine_evolve(g_rv_nested_a, &in, &res);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
}

static void test_callback_lifecycle(void) {
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "go", NULL, NULL) == SIO_OK);
    sio_engine_t *eng = rv_make_two_output_engine();
    rv_remove_ctx_t *ctx = (rv_remove_ctx_t *)calloc(1, sizeof(*ctx));
    SIO_ASSERT(ctx != NULL);
    ctx->engine = eng;
    ctx->sink_id = sio_engine_add_output_sink(eng, rv_self_removing_sink, ctx);
    SIO_ASSERT(ctx->sink_id != 0);
    int regular_calls = 0;
    SIO_ASSERT(sio_engine_add_output_sink(eng, rv_counting_sink, &regular_calls) != 0);
    g_rv_removed_sink_calls = 0;
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(res.output_count, 2);
    SIO_ASSERT_EQ_INT(g_rv_removed_sink_calls, 1);
    SIO_ASSERT_EQ_INT(regular_calls, 2);
    sio_evolution_result_free(&res);
    sio_engine_destroy(eng);

    /* Read-only engine queries are legal inside a sink and must not self-lock. */
    g_rv_nested_a = rv_make_two_output_engine();
    bool query_ok = true;
    SIO_ASSERT(sio_engine_add_output_sink(g_rv_nested_a, rv_query_sink, &query_ok) != 0);
    SIO_ASSERT(sio_engine_evolve(g_rv_nested_a, &in, &res) == SIO_OK);
    SIO_ASSERT(query_ok);
    sio_evolution_result_free(&res);
    sio_engine_destroy(g_rv_nested_a);

    /* A -> sink -> B evolve -> sink -> A evolve must fail fast, not deadlock. */
    g_rv_nested_a = rv_make_two_output_engine();
    g_rv_nested_b = rv_make_two_output_engine();
    g_rv_nested_reenter = SIO_OK;
    SIO_ASSERT(sio_engine_add_output_sink(g_rv_nested_a, rv_nested_a_sink, NULL) != 0);
    SIO_ASSERT(sio_engine_add_output_sink(g_rv_nested_b, rv_nested_b_sink, NULL) != 0);
    SIO_ASSERT(sio_engine_evolve(g_rv_nested_a, &in, &res) == SIO_OK);
    SIO_ASSERT_EQ_INT(g_rv_nested_reenter, SIO_ERR_REENTRANT);
    sio_evolution_result_free(&res);
    sio_engine_destroy(g_rv_nested_b);
    sio_engine_destroy(g_rv_nested_a);
    sio_input_free(&in);
}

/* 18. Exact value/type and 64-bit version JSON round trips; strict JSON. */
static void test_value_roundtrip_exact(void) {
    sio_error_t err = {0};
    sio_kv_map_t state;
    sio_kv_map_init(&state);
    const int64_t big_int = 9007199254740991LL;
    SIO_ASSERT(sio_kv_map_set_int(&state, "i.max", INT64_MAX) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_int(&state, "i.min", INT64_MIN) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_int(&state, "i.safe_edge", big_int) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_double(&state, "d.one", 1.0) == SIO_OK);
    const double next = nextafter(1.0, 2.0);
    SIO_ASSERT(sio_kv_map_set_double(&state, "d.next", next) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_double(&state, "d.negzero", -0.0) == SIO_OK);
    const double nan_value = NAN;
    SIO_ASSERT(sio_kv_map_set_double(&state, "d.nan", nan_value) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_double(&state, "d.inf", INFINITY) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_string(&state, "s", "hello\nworld") == SIO_OK);
    const sio_value_t null_value = sio_value_null();
    SIO_ASSERT(sio_kv_map_set(&state, "n", &null_value) == SIO_OK);

    const sio_snapshot_t *snap = NULL;
    SIO_ASSERT(sio_snapshot_create(&state, UINT64_MAX, &snap, &err) == SIO_OK);
    sio_kv_map_free(&state);
    char *json = sio_snapshot_to_json_string(snap, true, &err);
    SIO_ASSERT(json != NULL);
    const sio_snapshot_t *restored = NULL;
    SIO_ASSERT(sio_snapshot_from_json_string(json, &restored, &err) == SIO_OK);
    sio_free_string(json);
    SIO_ASSERT(sio_snapshot_equals(snap, restored));
    SIO_ASSERT_EQ_INT(sio_snapshot_version(restored), UINT64_MAX);
    const sio_value_t *v = sio_snapshot_find(restored, "i.safe_edge");
    SIO_ASSERT(v && v->kind == SIO_VAL_INT && v->as.int_val == big_int);
    v = sio_snapshot_find(restored, "d.one");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE && v->as.double_val == 1.0);
    v = sio_snapshot_find(restored, "d.next");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE && v->as.double_val == next);
    v = sio_snapshot_find(restored, "d.negzero");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE && signbit(v->as.double_val));
    v = sio_snapshot_find(restored, "d.nan");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE && isnan(v->as.double_val));
    v = sio_snapshot_find(restored, "d.inf");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE && isinf(v->as.double_val));
    sio_snapshot_release(restored);
    sio_snapshot_release(snap);

    /* Input/output payloads and 64-bit snapshot versions use the same wire types. */
    sio_kv_map_t payload;
    sio_kv_map_init(&payload);
    SIO_ASSERT(sio_kv_map_set_int(&payload, "big", INT64_MAX) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_double(&payload, "one", 1.0) == SIO_OK);
    sio_input_t input;
    SIO_ASSERT(sio_input_init(&input, "evt", &payload, "unit") == SIO_OK);
    char *in_json = sio_input_to_json_string(&input, false, &err);
    SIO_ASSERT(in_json != NULL);
    sio_input_t input2;
    SIO_ASSERT(sio_input_from_json_string(in_json, &input2, &err) == SIO_OK);
    SIO_ASSERT(sio_input_equals(&input, &input2));
    v = sio_input_param(&input2, "one");
    SIO_ASSERT(v && v->kind == SIO_VAL_DOUBLE);
    sio_free_string(in_json);
    sio_input_free(&input2);
    sio_input_free(&input);

    sio_output_t output;
    SIO_ASSERT(sio_output_init(&output, "evt", &payload, UINT64_MAX, "rule") == SIO_OK);
    char *out_json = sio_output_to_json_string(&output, false, &err);
    SIO_ASSERT(out_json != NULL);
    sio_output_t output2;
    SIO_ASSERT(sio_output_from_json_string(out_json, &output2, &err) == SIO_OK);
    SIO_ASSERT(sio_output_equals(&output, &output2));
    SIO_ASSERT_EQ_INT(output2.snapshot_version, UINT64_MAX);
    sio_free_string(out_json);
    sio_output_free(&output2);
    sio_output_free(&output);
    sio_kv_map_free(&payload);

    /* Legacy v1/v2 snapshots still load; malformed trailing data and embedded NUL do not. */
    const sio_snapshot_t *legacy = NULL;
    SIO_ASSERT(sio_snapshot_from_json_string(
        "{\"schema\":\"sio.snapshot.v1\",\"version\":7,\"state\":{\"x\":1,\"y\":1.5}}", &legacy, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(legacy), 7);
    SIO_ASSERT(sio_snapshot_get_int(legacy, "x", -1) == 1);
    SIO_ASSERT_EQ_INT(sio_snapshot_find(legacy, "y")->kind, SIO_VAL_DOUBLE);
    sio_snapshot_release(legacy);
    SIO_ASSERT(sio_snapshot_from_json_string(
        "{\"version\":0,\"state\":{}} trailing", &legacy, &err) == SIO_ERR_JSON_PARSE);
    SIO_ASSERT(sio_snapshot_from_json_string(
        "{\"version\":0,\"state\":{\"a\\u0000b\":1}}", &legacy, &err) == SIO_ERR_JSON_PARSE);
    SIO_ASSERT(sio_snapshot_from_json_string(
        "{\"version\":0,\"state\":{\"s\":\"X\\u0000Y\"}}", &legacy, &err) == SIO_ERR_JSON_PARSE);
    sio_input_t bad_input;
    SIO_ASSERT(sio_input_from_json_string("{\"type\":\"x\",\"payload\":{}} trailing", &bad_input, &err) ==
               SIO_ERR_JSON_PARSE);
    sio_world_config_t *bad_cfg = NULL;
    SIO_ASSERT(sio_world_config_from_json_string("{\"rules\":[]} trailing", NULL, &bad_cfg, &err) ==
               SIO_ERR_JSON_PARSE);
}

/* 19. kv_map self-aliasing under realloc + missing shard semantics. */
static void test_map_alias_safety(void) {
    sio_kv_map_t map;
    sio_kv_map_init(&map);
    for (int i = 0; i < 8; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "k%d", i);
        SIO_ASSERT(sio_kv_map_set_int(&map, key, i * 10) == SIO_OK);
    }
    const sio_value_t *alias = sio_kv_map_find(&map, "k0");
    SIO_ASSERT(alias != NULL);
    SIO_ASSERT(sio_kv_map_set(&map, "new", alias) == SIO_OK);
    const sio_value_t *copied = sio_kv_map_find(&map, "new");
    SIO_ASSERT(copied && copied->kind == SIO_VAL_INT && copied->as.int_val == 0);
    sio_kv_map_free(&map);

    sio_kv_map_init(&map);
    for (int i = 0; i < 8; ++i) {
        char key[16];
        snprintf(key, sizeof(key), "s%d", i);
        SIO_ASSERT(sio_kv_map_set_string(&map, key, i == 0 ? "original" : "other") == SIO_OK);
    }
    alias = sio_kv_map_find(&map, "s0");
    SIO_ASSERT(sio_kv_map_set(&map, "new_string", alias) == SIO_OK);
    copied = sio_kv_map_find(&map, "new_string");
    SIO_ASSERT(copied && strcmp(sio_value_as_string(copied, ""), "original") == 0);
    sio_kv_map_free(&map);

    const sio_snapshot_t *s0 = NULL;
    sio_error_t err = {0};
    SIO_ASSERT(sio_snapshot_create(NULL, 0, &s0, &err) == SIO_OK);
    SIO_ASSERT(!sio_snapshot_shares_shard(s0, s0, "no_such_shard"));
    SIO_ASSERT(!sio_snapshot_shares_shard(NULL, NULL, "no_such_shard"));
    sio_snapshot_release(s0);

    /* Digest order stays global strcmp order even when shard-prefix order differs. */
    sio_kv_map_init(&map);
    SIO_ASSERT(sio_kv_map_set_int(&map, "a-b", 1) == SIO_OK);
    SIO_ASSERT(sio_kv_map_set_int(&map, "a.z", 1) == SIO_OK);
    sio_snapshot_create(&map, 0, &s0, &err);
    sio_kv_map_free(&map);
    char digest[33];
    sio_snapshot_state_digest(s0, digest);
    SIO_ASSERT_STREQ(digest, "253bc36c6181a4a0ead30d5bad8fa196");
    sio_snapshot_release(s0);
}

/* 20. A single rule's intermediate overwrite must not create a false conflict. */
static void rv_overwrite_a(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    (void)user_data;
    SIO_ASSERT(sio_proposal_set_int(prop, "x", 1) == SIO_OK);
    SIO_ASSERT(sio_proposal_set_int(prop, "x", 2) == SIO_OK);
}

static void rv_overwrite_b(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    (void)user_data;
    SIO_ASSERT(sio_proposal_set_int(prop, "x", 2) == SIO_OK);
}

static void test_same_rule_overwrite_conflict(void) {
    sio_error_t err = {0};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    sio_world_config_t *cfg = sio_world_config_create();
    const char *triggers[] = {"go"};
    const char *writes[] = {"x"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "overwrite_a", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_overwrite_a}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "overwrite_b", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_overwrite_b}, &err) == SIO_OK);
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "go", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(res.snapshot, "x", -1), 2);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
    sio_engine_destroy(eng);

    /* Symmetric case: both rules overwrite 1 -> 2; their effective proposal matches. */
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    cfg = sio_world_config_create();
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "both_a", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_overwrite_a}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "both_b", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_overwrite_a}, &err) == SIO_OK);
    eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    SIO_ASSERT(sio_input_init(&in, "go", NULL, NULL) == SIO_OK);
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(res.snapshot, "x", -1), 2);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
    sio_engine_destroy(eng);
}

/* 21. WAL tail repair/resume, watermark skip, rotation, strict recovery. */
static void rv_inc_rule(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)input;
    (void)user_data;
    SIO_ASSERT(sio_proposal_set_int(prop, "x", sio_view_get_int(view, "x", 0) + 1) == SIO_OK);
}

static bool rv_always_false_invariant(
    const sio_snapshot_view_t *view,
    char *err_buf,
    size_t err_cap,
    void *user_data) {
    (void)view;
    (void)user_data;
    snprintf(err_buf, err_cap, "forced rejection");
    return false;
}

static sio_world_config_t *rv_counter_config(bool add_failing_invariant) {
    sio_error_t err = {0};
    sio_world_config_t *cfg = sio_world_config_create();
    SIO_ASSERT(cfg != NULL);
    const char *triggers[] = {"inc"};
    const char *writes[] = {"x"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "inc", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_inc_rule}, &err) == SIO_OK);
    if (add_failing_invariant) {
        SIO_ASSERT(sio_world_config_add_invariant(cfg, &(sio_invariant_desc_t){
            .id = "always_false", .check = rv_always_false_invariant}, &err) == SIO_OK);
    }
    return cfg;
}

static const sio_snapshot_t *rv_zero_x_snapshot(void) {
    sio_error_t err = {0};
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    const sio_snapshot_t *snap = NULL;
    SIO_ASSERT(sio_snapshot_create(&init, 0, &snap, &err) == SIO_OK);
    sio_kv_map_free(&init);
    return snap;
}

static void rv_append_inc(sio_wal_t *wal) {
    sio_error_t err = {0};
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "inc", NULL, NULL) == SIO_OK);
    SIO_ASSERT(sio_wal_append(wal, &in, &err) == SIO_OK);
    sio_input_free(&in);
}

static void rv_evolve_and_append_inc(sio_engine_t *eng, sio_wal_t *wal) {
    sio_error_t err = {0};
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "inc", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT(sio_wal_append(wal, &in, &err) == SIO_OK);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
}

static uint32_t rv_crc32_ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

/* Hand-built legacy v2 frame: payload-only CRC, to prove migration reads still work. */
static void rv_write_legacy_v2_inc_wal(const char *path) {
    sio_error_t err = {0};
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "inc", NULL, NULL) == SIO_OK);
    char *json = sio_input_to_json_string(&in, false, &err);
    SIO_ASSERT(json != NULL);
    sio_input_free(&in);
    const size_t len = strlen(json);
    uint8_t hdr[32];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "SIOW", 4);
    hdr[4] = 2; /* legacy WAL v2 */
    hdr[8] = (uint8_t)(len & 0xFFU);
    hdr[9] = (uint8_t)((len >> 8) & 0xFFU);
    hdr[10] = (uint8_t)((len >> 16) & 0xFFU);
    hdr[11] = (uint8_t)((len >> 24) & 0xFFU);
    const uint32_t crc = rv_crc32_ieee((const uint8_t *)json, len);
    hdr[12] = (uint8_t)(crc & 0xFFU);
    hdr[13] = (uint8_t)((crc >> 8) & 0xFFU);
    hdr[14] = (uint8_t)((crc >> 16) & 0xFFU);
    hdr[15] = (uint8_t)((crc >> 24) & 0xFFU);
    hdr[16] = 1; /* seq = 1 */
    hdr[24] = 0xEF; /* fixed non-zero legacy generation */
    hdr[25] = 0xCD;
    hdr[26] = 0xAB;
    hdr[27] = 0x89;
    hdr[28] = 0x67;
    hdr[29] = 0x45;
    hdr[30] = 0x23;
    hdr[31] = 0x01;
    FILE *f = fopen(path, "wb");
    SIO_ASSERT(f != NULL);
    SIO_ASSERT(fwrite(hdr, 1, sizeof(hdr), f) == sizeof(hdr));
    SIO_ASSERT(fwrite(json, 1, len, f) == len);
    fclose(f);
    sio_free_string(json);
}

static void test_persistence_resume_and_rotation(void) {
    char wal_path[160], ckpt_path[160], ckpt2_path[160], bad_wal[160], hdr_wal[160], hdr_ckpt[160], legacy_wal[160];
    test_temp_path(wal_path, sizeof(wal_path), "wal_resume");
    test_temp_path(ckpt_path, sizeof(ckpt_path), "ckpt_main");
    test_temp_path(ckpt2_path, sizeof(ckpt2_path), "ckpt_rot");
    test_temp_path(bad_wal, sizeof(bad_wal), "wal_reject");
    test_temp_path(hdr_wal, sizeof(hdr_wal), "wal_header_crc");
    test_temp_path(hdr_ckpt, sizeof(hdr_ckpt), "ckpt_header_crc");
    test_temp_path(legacy_wal, sizeof(legacy_wal), "wal_legacy_v2");
    (void)unlink(wal_path);
    (void)unlink(ckpt_path);
    (void)unlink(ckpt2_path);
    (void)unlink(bad_wal);
    (void)unlink(hdr_wal);
    (void)unlink(hdr_ckpt);
    (void)unlink(legacy_wal);

    sio_error_t err = {0};
    const sio_snapshot_t *base = rv_zero_x_snapshot();
    sio_world_config_t *cfg = rv_counter_config(false);

    /* A torn tail is repaired by recovery; a subsequent append is then safe. */
    sio_wal_t *wal = NULL;
    SIO_ASSERT(sio_wal_open(wal_path, true, &wal, &err) == SIO_OK);
    rv_append_inc(wal);
    sio_wal_close(wal);
    const uint8_t partial_tail[20] = {'S', 'I', 'O', 'W', 2, 0, 0, 0, 50, 0, 0, 0,
                                      1, 0, 0, 0, 0, 0, 0, 0};
    FILE *tail_file = fopen(wal_path, "ab");
    SIO_ASSERT(tail_file != NULL);
    SIO_ASSERT(fwrite(partial_tail, 1, sizeof(partial_tail), tail_file) == sizeof(partial_tail));
    fclose(tail_file);

    sio_engine_t *eng = NULL;
    size_t replayed = 0;
    bool tail_ignored = false;
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, NULL, wal_path, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 1);
    SIO_ASSERT(tail_ignored);
    const sio_snapshot_t *snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    SIO_ASSERT(sio_wal_open(wal_path, true, &wal, &err) == SIO_OK);
    rv_append_inc(wal);
    sio_wal_close(wal);
    eng = NULL;
    replayed = 0;
    tail_ignored = true;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, NULL, wal_path, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 2);
    SIO_ASSERT(!tail_ignored);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 2);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 2);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* Watermarked checkpoint + WAL: zero duplicate replay of non-idempotent inc. */
    eng = sio_engine_create(base, cfg, &err);
    SIO_ASSERT(eng != NULL);
    /* Batch WAL fsyncs: save_checkpoint must fsync the WAL before committing
       a watermark that claims those records are durable. */
    SIO_ASSERT(sio_wal_open(wal_path, false, &wal, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_wal_last_seq(wal), 2);
    SIO_ASSERT(sio_wal_truncate(wal, &err) == SIO_OK); /* isolated file for the checkpoint flow */
    rv_evolve_and_append_inc(eng, wal); /* seq 1, x=1 */
    rv_evolve_and_append_inc(eng, wal); /* seq 2, x=2 */
    SIO_ASSERT_EQ_INT(sio_wal_last_seq(wal), 2);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT(sio_persist_save_engine_checkpoint(ckpt_path, eng, wal, &err) == SIO_OK);
    sio_snapshot_release(snap);
    rv_evolve_and_append_inc(eng, wal); /* seq 3, x=3; not reflected in the checkpoint */
    sio_wal_close(wal);
    sio_engine_destroy(eng);

    eng = NULL;
    replayed = 0;
    tail_ignored = true;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, ckpt_path, wal_path, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 1);
    SIO_ASSERT(!tail_ignored);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 3);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 3);

    /* Save a second checkpoint at seq 3, rotate WAL to a new generation, then append seq 1. */
    SIO_ASSERT(sio_wal_open(wal_path, true, &wal, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_wal_last_seq(wal), 3);
    SIO_ASSERT(sio_persist_save_engine_checkpoint(ckpt2_path, eng, wal, &err) == SIO_OK);
    sio_snapshot_release(snap);
    SIO_ASSERT(sio_wal_truncate(wal, &err) == SIO_OK);
    rv_append_inc(wal); /* fresh generation seq 1, not yet reflected in ckpt2 */
    sio_wal_close(wal);
    sio_engine_destroy(eng);

    eng = NULL;
    replayed = 0;
    tail_ignored = true;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, ckpt2_path, wal_path, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 1);
    SIO_ASSERT(!tail_ignored);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 4);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 4);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* The checkpoint is bound to the engine config digest: config drift must fail. */
    sio_world_config_t *drifted_cfg = rv_counter_config(true);
    eng = NULL;
    replayed = 0;
    tail_ignored = false;
    err = (sio_error_t){0};
    SIO_ASSERT_EQ_INT(sio_persist_recover_engine(drifted_cfg, base, ckpt2_path, wal_path,
                                                 &eng, &replayed, &tail_ignored, &err),
                      SIO_ERR_CONFIG_MISMATCH);
    SIO_ASSERT(eng == NULL);
    SIO_ASSERT_EQ_INT(replayed, 0);
    SIO_ASSERT(strstr(err.message, "config digest") != NULL);
    sio_world_config_destroy(drifted_cfg);

    /* A WAL record that does not commit is a recovery error, not a silent skip. */
    sio_world_config_t *bad_cfg = rv_counter_config(true);
    SIO_ASSERT(sio_wal_open(bad_wal, true, &wal, &err) == SIO_OK);
    rv_append_inc(wal);
    sio_wal_close(wal);
    eng = NULL;
    replayed = 0;
    tail_ignored = false;
    err = (sio_error_t){0};
    SIO_ASSERT_EQ_INT(sio_persist_recover_engine(bad_cfg, base, NULL, bad_wal, &eng, &replayed,
                                                 &tail_ignored, &err),
                      SIO_ERR_INVARIANT_FAILED);
    SIO_ASSERT(eng == NULL);
    SIO_ASSERT_EQ_INT(replayed, 0);

    /* v3 header CRC: corrupting wal_id of a checkpoint-covered single record
       must not look like a "new generation" and replay a non-idempotent input. */
    sio_engine_t *hdr_eng = sio_engine_create(base, cfg, &err);
    SIO_ASSERT(hdr_eng != NULL);
    sio_wal_t *hdr_wal_handle = NULL;
    SIO_ASSERT(sio_wal_open(hdr_wal, true, &hdr_wal_handle, &err) == SIO_OK);
    rv_evolve_and_append_inc(hdr_eng, hdr_wal_handle); /* x=1, seq=1 */
    SIO_ASSERT(sio_persist_save_engine_checkpoint(hdr_ckpt, hdr_eng, hdr_wal_handle, &err) == SIO_OK);
    sio_wal_close(hdr_wal_handle);
    sio_engine_destroy(hdr_eng);
    FILE *hdr_file = fopen(hdr_wal, "r+b");
    SIO_ASSERT(hdr_file != NULL);
    SIO_ASSERT(fseek(hdr_file, 24, SEEK_SET) == 0); /* header wal_id field */
    const int wal_id_byte = fgetc(hdr_file);
    SIO_ASSERT(wal_id_byte != EOF);
    SIO_ASSERT(fseek(hdr_file, 24, SEEK_SET) == 0);
    SIO_ASSERT(fputc(wal_id_byte ^ 0xFF, hdr_file) != EOF);
    fclose(hdr_file);
    eng = NULL;
    replayed = 0;
    tail_ignored = false;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, hdr_ckpt, hdr_wal, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 0);
    SIO_ASSERT(tail_ignored);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 1);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* Legacy v2 WAL remains readable and can be followed by new v3 appends. */
    rv_write_legacy_v2_inc_wal(legacy_wal);
    eng = NULL;
    replayed = 0;
    tail_ignored = false;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, NULL, legacy_wal, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 1);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);
    sio_wal_t *legacy_handle = NULL;
    SIO_ASSERT(sio_wal_open(legacy_wal, true, &legacy_handle, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_wal_last_seq(legacy_handle), 1);
    rv_append_inc(legacy_handle); /* writes a v3 frame after the v2 generation */
    sio_wal_close(legacy_handle);
    eng = NULL;
    replayed = 0;
    tail_ignored = true;
    err = (sio_error_t){0};
    SIO_ASSERT(sio_persist_recover_engine(cfg, base, NULL, legacy_wal, &eng, &replayed,
                                          &tail_ignored, &err) == SIO_OK);
    SIO_ASSERT_EQ_INT(replayed, 2);
    SIO_ASSERT(!tail_ignored);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 2);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    sio_world_config_destroy(bad_cfg);
    sio_world_config_destroy(cfg);
    sio_snapshot_release(base);
    (void)unlink(wal_path);
    (void)unlink(ckpt_path);
    (void)unlink(ckpt2_path);
    (void)unlink(bad_wal);
    (void)unlink(hdr_wal);
    (void)unlink(hdr_ckpt);
    (void)unlink(legacy_wal);
}

/* 26. Durable facade: serialized evolve/checkpoint/WAL rotation + config-bound reopen. */
static void test_durable_world_facade(void) {
    char wal_path[160], ckpt_path[160];
    test_temp_path(wal_path, sizeof(wal_path), "wal_durable");
    test_temp_path(ckpt_path, sizeof(ckpt_path), "ckpt_durable");
    (void)unlink(wal_path);
    (void)unlink(ckpt_path);
    sio_error_t err = {0};
    const sio_snapshot_t *base = rv_zero_x_snapshot();
    sio_world_config_t *cfg = rv_counter_config(false);
    sio_input_t inc;
    SIO_ASSERT(sio_input_init(&inc, "inc", NULL, NULL) == SIO_OK);

    sio_durable_world_t *world = NULL;
    SIO_ASSERT(sio_durable_world_open(cfg, base, ckpt_path, wal_path, true, &world, &err) == SIO_OK);
    SIO_ASSERT(world != NULL);
    for (int i = 0; i < 2; ++i) {
        sio_evolution_result_t res;
        SIO_ASSERT(sio_durable_world_evolve(world, &inc, &res, &err) == SIO_OK);
        SIO_ASSERT(res.committed);
        sio_evolution_result_free(&res);
    }
    const sio_snapshot_t *snap = sio_durable_world_snapshot(world);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 2);
    sio_snapshot_release(snap);
    SIO_ASSERT(sio_durable_world_checkpoint_and_rotate(world, &err) == SIO_OK);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_durable_world_evolve(world, &inc, &res, &err) == SIO_OK);
    SIO_ASSERT(res.committed);
    sio_evolution_result_free(&res);
    snap = sio_durable_world_snapshot(world);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 3);
    sio_snapshot_release(snap);
    sio_durable_world_destroy(world);
    world = NULL;

    /* Reopen from checkpoint (x=2) + rotated WAL (one inc) -> x=3. */
    SIO_ASSERT(sio_durable_world_open(cfg, base, ckpt_path, wal_path, true, &world, &err) == SIO_OK);
    snap = sio_durable_world_snapshot(world);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 3);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 3);
    sio_snapshot_release(snap);
    SIO_ASSERT(sio_durable_world_evolve(world, &inc, &res, &err) == SIO_OK);
    SIO_ASSERT(res.committed);
    sio_evolution_result_free(&res);
    SIO_ASSERT(sio_durable_world_checkpoint(world, &err) == SIO_OK);
    sio_durable_world_destroy(world);
    world = NULL;

    SIO_ASSERT(sio_durable_world_open(cfg, base, ckpt_path, wal_path, true, &world, &err) == SIO_OK);
    snap = sio_durable_world_snapshot(world);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 4);
    sio_snapshot_release(snap);
    sio_durable_world_destroy(world);
    world = NULL;

    /* The facade's checkpoint is still config-bound. */
    sio_world_config_t *drift = rv_counter_config(true);
    SIO_ASSERT_EQ_INT(sio_durable_world_open(drift, base, ckpt_path, wal_path, true, &world, &err),
                      SIO_ERR_CONFIG_MISMATCH);
    SIO_ASSERT(world == NULL);

    sio_world_config_destroy(drift);
    sio_input_free(&inc);
    sio_world_config_destroy(cfg);
    sio_snapshot_release(base);
    (void)unlink(wal_path);
    (void)unlink(ckpt_path);
}

/* 22. Declarative config strict validation and checked integer increments. */
static void rv_dummy_eval(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    (void)prop;
    (void)user_data;
}

static void rv_dummy_destroy(void *user_data) {
    (void)user_data;
}

static void test_config_validation_hardening(void) {
    sio_error_t err = {0};
    sio_world_config_t *cfg = NULL;
    const char *bad_configs[] = {
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\",\"enabled\":1,"
        "\"actions\":[{\"op\":\"set\",\"key\":\"a\",\"value\":1}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":0.5}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":1e100}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":9007199254740993}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":9007199254740992}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"when\":[{\"key\":\"a\",\"op\":\"gt\",\"value\":\"10\"}],"
        "\"actions\":[{\"op\":\"set\",\"key\":\"b\",\"value\":1}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"emit\":[{\"type\":\"evt\",\"payload_from_key\":{\"out\":123}}]}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"x\","
        "\"actions\":[{\"op\":\"set\",\"key\":\"a\",\"value\":1}]}],"
        "\"invariants\":[{\"id\":\"i\",\"key\":\"\",\"op\":\"exists\"}]}",
    };
    for (size_t i = 0; i < sizeof(bad_configs) / sizeof(bad_configs[0]); ++i) {
        err = (sio_error_t){0};
        cfg = NULL;
        SIO_ASSERT_EQ_INT(sio_world_config_from_json_string(bad_configs[i], NULL, &cfg, &err),
                          SIO_ERR_JSON_PARSE);
        SIO_ASSERT(cfg == NULL);
    }

    /* A typed scalar is accepted in declarative JSON and preserves the full int64 value. */
    err = (sio_error_t){0};
    SIO_ASSERT(sio_world_config_from_json_string(
        "{\"rules\":[{\"id\":\"setbig\",\"kind\":\"input\",\"on_input\":\"set\",\"writes\":[\"a\"],"
        "\"actions\":[{\"op\":\"set\",\"key\":\"a\",\"value\":{\"$type\":\"i64\","
        "\"$value\":\"9223372036854775807\"}}]}]}",
        NULL, &cfg, &err) == SIO_OK);
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "a", 0) == SIO_OK);
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_kv_map_free(&init);
    sio_world_config_destroy(cfg);
    sio_input_t in;
    SIO_ASSERT(sio_input_init(&in, "set", NULL, NULL) == SIO_OK);
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(res.snapshot, "a", 0), INT64_MAX);
    sio_evolution_result_free(&res);
    sio_engine_destroy(eng);

    /* Runtime increment overflow becomes a rule failure, not signed-overflow UB. */
    err = (sio_error_t){0};
    cfg = NULL;
    SIO_ASSERT(sio_world_config_from_json_string(
        "{\"rules\":[{\"id\":\"inc\",\"kind\":\"input\",\"on_input\":\"inc\",\"writes\":[\"a\"],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":1}]}]}",
        NULL, &cfg, &err) == SIO_OK);
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "a", INT64_MAX) == SIO_OK);
    eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_kv_map_free(&init);
    sio_world_config_destroy(cfg);
    sio_input_free(&in);
    SIO_ASSERT(sio_input_init(&in, "inc", NULL, NULL) == SIO_OK);
    SIO_ASSERT_EQ_INT(sio_engine_evolve(eng, &in, &res), SIO_ERR_RULE_FAILED);
    SIO_ASSERT(!res.committed);
    const sio_snapshot_t *snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "a", -1), INT64_MAX);
    sio_snapshot_release(snap);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
    sio_engine_destroy(eng);

    /* Typed i64 'by' is the lossless opt-in for increments beyond 2^53. */
    err = (sio_error_t){0};
    cfg = NULL;
    SIO_ASSERT(sio_world_config_from_json_string(
        "{\"rules\":[{\"id\":\"incbig\",\"kind\":\"input\",\"on_input\":\"inc\",\"writes\":[\"a\"],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"a\",\"by\":{\"$type\":\"i64\","
        "\"$value\":\"9007199254740993\"}}]}]}",
        NULL, &cfg, &err) == SIO_OK);
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "a", 0) == SIO_OK);
    eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_kv_map_free(&init);
    sio_world_config_destroy(cfg);
    SIO_ASSERT(sio_input_init(&in, "inc", NULL, NULL) == SIO_OK);
    SIO_ASSERT(sio_engine_evolve(eng, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(res.snapshot, "a", 0), 9007199254740993LL);
    sio_evolution_result_free(&res);
    sio_input_free(&in);
    sio_engine_destroy(eng);

    /* A destroy hook without a clone hook cannot make user_data owned. */
    sio_world_config_t *hook_cfg = sio_world_config_create();
    const char *triggers[] = {"go"};
    int borrowed = 7;
    err = (sio_error_t){0};
    SIO_ASSERT_EQ_INT(sio_world_config_add_input_rule(hook_cfg, &(sio_input_rule_desc_t){
        .id = "bad_hooks", .trigger_inputs = triggers, .trigger_count = 1,
        .enabled = true, .evaluate = rv_dummy_eval, .user_data = &borrowed,
        .clone_user_data = NULL, .destroy_user_data = rv_dummy_destroy}, &err),
        SIO_ERR_INVALID_ARG);
    sio_world_config_destroy(hook_cfg);

    /* Engine config fingerprints are stable and change when the compiled world changes. */
    sio_world_config_t *c1 = rv_counter_config(false);
    sio_world_config_t *c2 = rv_counter_config(false);
    sio_world_config_t *c3 = rv_counter_config(true);
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    sio_engine_t *e1 = sio_engine_create_from_state(&init, c1, &err);
    sio_engine_t *e2 = sio_engine_create_from_state(&init, c2, &err);
    sio_engine_t *e3 = sio_engine_create_from_state(&init, c3, &err);
    SIO_ASSERT(e1 && e2 && e3);
    sio_kv_map_free(&init);
    sio_world_config_destroy(c1);
    sio_world_config_destroy(c2);
    sio_world_config_destroy(c3);
    char d1[33], d2[33], d3[33];
    sio_engine_config_digest(e1, d1);
    sio_engine_config_digest(e2, d2);
    sio_engine_config_digest(e3, d3);
    SIO_ASSERT_STREQ(d1, d2);
    SIO_ASSERT(strcmp(d1, d3) != 0);
    SIO_ASSERT_EQ_INT(strlen(d1), 32);
    sio_engine_destroy(e1);
    sio_engine_destroy(e2);
    sio_engine_destroy(e3);

    /* Same ids/structure but different declarative semantics must change the digest. */
    const char *semantic_configs[] = {
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"go\",\"writes\":[\"x\"],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"x\",\"by\":1}]}],"
        "\"invariants\":[{\"id\":\"i\",\"key\":\"x\",\"op\":\"between\",\"min\":0,\"max\":9}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"go\",\"writes\":[\"x\"],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"x\",\"by\":1}]}],"
        "\"invariants\":[{\"id\":\"i\",\"key\":\"x\",\"op\":\"between\",\"min\":0,\"max\":9}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"go\",\"writes\":[\"x\"],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"x\",\"by\":2}]}],"
        "\"invariants\":[{\"id\":\"i\",\"key\":\"x\",\"op\":\"between\",\"min\":0,\"max\":5}]}",
        "{\"rules\":[{\"id\":\"r\",\"kind\":\"input\",\"on_input\":\"go\",\"writes\":[\"x\"],"
        "\"when\":[{\"key\":\"x\",\"op\":\"gte\",\"value\":1}],"
        "\"actions\":[{\"op\":\"increment\",\"key\":\"x\",\"by\":1}]}],"
        "\"invariants\":[{\"id\":\"i\",\"key\":\"x\",\"op\":\"between\",\"min\":0,\"max\":9}]}",
    };
    char semantic_digests[4][33];
    for (size_t i = 0; i < 4; ++i) {
        err = (sio_error_t){0};
        cfg = NULL;
        SIO_ASSERT(sio_world_config_from_json_string(semantic_configs[i], NULL, &cfg, &err) == SIO_OK);
        sio_kv_map_init(&init);
        SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
        eng = sio_engine_create_from_state(&init, cfg, &err);
        SIO_ASSERT(eng != NULL);
        sio_kv_map_free(&init);
        sio_world_config_destroy(cfg);
        sio_engine_config_digest(eng, semantic_digests[i]);
        sio_engine_destroy(eng);
    }
    SIO_ASSERT_STREQ(semantic_digests[0], semantic_digests[1]);
    SIO_ASSERT(strcmp(semantic_digests[0], semantic_digests[2]) != 0);
    SIO_ASSERT(strcmp(semantic_digests[0], semantic_digests[3]) != 0);
}

/* 23. Static world schema/buffer validation, full-step reentrancy guard, sink clear. */
typedef struct {
    uint64_t version;
    int32_t a;
    int32_t b;
} rv_static_state_t;

enum { RV_SF_A = 0, RV_SF_B = 1 };

static void rv_static_set_a(
    const sio_static_view_t *view,
    const sio_static_input_t *input,
    sio_static_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)user_data;
    int32_t value = 0;
    memcpy(&value, input->payload, sizeof(value));
    SIO_ASSERT(sio_static_set_i32(prop, RV_SF_A, value) == SIO_OK);
}

static void rv_static_emit_two(
    const sio_static_view_t *view,
    const sio_static_input_t *input,
    sio_static_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)input;
    (void)user_data;
    SIO_ASSERT(sio_static_emit(prop, 1U, NULL, 0) == SIO_OK);
    SIO_ASSERT(sio_static_emit(prop, 2U, NULL, 0) == SIO_OK);
}

static void rv_static_dep_dummy(
    const sio_static_view_t *view,
    sio_static_proposal_t *prop,
    void *user_data) {
    (void)view;
    (void)prop;
    (void)user_data;
}

static bool rv_static_inv_ok(
    const sio_static_view_t *view,
    char *err_buf,
    size_t err_cap,
    void *user_data) {
    (void)view;
    (void)err_buf;
    (void)err_cap;
    (void)user_data;
    return true;
}

typedef struct {
    sio_static_world_t *world;
    sio_status_t nested_status;
    bool nested_committed;
} rv_static_reenter_ctx_t;

static void rv_static_reenter_rule(
    const sio_static_view_t *view,
    const sio_static_input_t *input,
    sio_static_proposal_t *prop,
    void *user_data) {
    (void)view;
    rv_static_reenter_ctx_t *ctx = (rv_static_reenter_ctx_t *)user_data;
    int32_t value = 0;
    memcpy(&value, input->payload, sizeof(value));
    SIO_ASSERT(sio_static_set_i32(prop, RV_SF_A, value) == SIO_OK);
    sio_static_input_t nested = {.type = 99U};
    sio_static_result_t nested_result;
    ctx->nested_status = sio_static_world_evolve(ctx->world, &nested, &nested_result);
    ctx->nested_committed = nested_result.committed;
}

static sio_static_world_t *g_rv_static_sink_world;
static int g_rv_static_sink_calls;

static void rv_static_self_clear_sink(const sio_static_output_t *out, void *user_data) {
    (void)out;
    g_rv_static_sink_calls++;
    sio_static_world_set_sink(g_rv_static_sink_world, NULL, NULL);
    free(user_data);
}

static void test_static_world_hardening(void) {
    sio_error_t err = {0};
    const sio_static_field_desc_t fields[] = {
        {RV_SF_A, "a", offsetof(rv_static_state_t, a), sizeof(int32_t), SIO_STATIC_FLD_I32},
        {RV_SF_B, "b", offsetof(rv_static_state_t, b), sizeof(int32_t), SIO_STATIC_FLD_I32},
    };
    const sio_static_schema_t schema = {
        .state_size = sizeof(rv_static_state_t),
        .fields = fields,
        .field_count = 2,
        .has_version_field = true,
        .version_field_offset = offsetof(rv_static_state_t, version),
        .conflict_policy = SIO_CONFLICT_VALUE_MISMATCH,
    };
    const rv_static_state_t init = {.version = 0, .a = 0, .b = 0};
    union {
        uint64_t align;
        unsigned char bytes[128];
    } storage;
    rv_static_state_t *ba = (rv_static_state_t *)storage.bytes;
    rv_static_state_t *bb = (rv_static_state_t *)(storage.bytes + 32);
    rv_static_state_t *bw = (rv_static_state_t *)(storage.bytes + 64);
    sio_static_world_t world;

    /* Overflowed offset can no longer wrap past state_size. */
    const sio_static_field_desc_t overflow_fields[] = {
        {0, "bad", (size_t)-4, 8, SIO_STATIC_FLD_U64},
    };
    sio_static_schema_t bad_schema = schema;
    bad_schema.fields = overflow_fields;
    bad_schema.field_count = 1;
    bad_schema.has_version_field = false;
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &bad_schema, &init, ba, bb, bw, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &schema, &init, ba, ba, bw, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &schema, &init, storage.bytes, storage.bytes + 8,
                                           storage.bytes + 64, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);

    /* Overlapping fields and version field overlap are rejected. */
    const sio_static_field_desc_t overlap_fields[] = {
        {0, "x", offsetof(rv_static_state_t, a), 4, SIO_STATIC_FLD_I32},
        {1, "y", offsetof(rv_static_state_t, a), 4, SIO_STATIC_FLD_I32},
    };
    sio_static_schema_t overlap_schema = schema;
    overlap_schema.fields = overlap_fields;
    overlap_schema.field_count = 2;
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &overlap_schema, &init, ba, bb, bw, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    sio_static_schema_t version_overlap = schema;
    version_overlap.version_field_offset = offsetof(rv_static_state_t, a);
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &version_overlap, &init, ba, bb, bw, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);

    /* NULL arrays with non-zero counts, unknown policy and stale masks fail cleanly. */
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &schema, &init, ba, bb, bw, NULL, 0, NULL, 1, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    sio_static_schema_t bad_policy = schema;
    bad_policy.conflict_policy = (sio_conflict_policy_t)99;
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &bad_policy, &init, ba, bb, bw, NULL, 0, NULL, 0, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    const sio_static_dep_rule_t bad_mask_rules[] = {
        {.id = "badmask", .depends_mask = (1ULL << 60), .writes_mask = 1ULL, .enabled = true,
         .evaluate = rv_static_dep_dummy},
    };
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &schema, &init, ba, bb, bw, NULL, 0,
                                           bad_mask_rules, 1, NULL, 0, &err),
                      SIO_ERR_INVALID_ARG);
    const sio_static_input_rule_t valid_input_rules[] = {
        {.id = "valid_set", .trigger_inputs = {1U}, .trigger_count = 1,
         .writes_mask = (1ULL << RV_SF_A), .enabled = true, .evaluate = rv_static_set_a},
    };
    SIO_ASSERT(sio_static_world_init(&world, &schema, &init, ba, bb, bw,
                                     valid_input_rules, 1, NULL, 0, NULL, 0, &err) == SIO_OK);
    const sio_static_invariant_t colliding_invariants[] = {
        {.id = "valid_set", .check = rv_static_inv_ok},
    };
    SIO_ASSERT_EQ_INT(sio_static_world_init(&world, &schema, &init, ba, bb, bw,
                                           valid_input_rules, 1, NULL, 0,
                                           colliding_invariants, 1, &err),
                      SIO_ERR_DUPLICATE_ID);

    /* Reentry from a rule callback is rejected without changing the outer commit. */
    rv_static_reenter_ctx_t rctx = {.world = &world, .nested_status = SIO_OK, .nested_committed = true};
    const sio_static_input_rule_t reenter_rules[] = {
        {.id = "set_a", .trigger_inputs = {1U}, .trigger_count = 1,
         .writes_mask = (1ULL << RV_SF_A), .enabled = true,
         .evaluate = rv_static_reenter_rule, .user_data = &rctx},
    };
    SIO_ASSERT(sio_static_world_init(&world, &schema, &init, ba, bb, bw,
                                     reenter_rules, 1, NULL, 0, NULL, 0, &err) == SIO_OK);
    sio_static_input_t in = {.type = 1U, .payload_size = sizeof(int32_t)};
    const int32_t seven = 7;
    memcpy(in.payload, &seven, sizeof(seven));
    sio_static_result_t res;
    SIO_ASSERT(sio_static_world_evolve(&world, &in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(rctx.nested_status, SIO_ERR_REENTRANT);
    SIO_ASSERT(!rctx.nested_committed);
    const rv_static_state_t *snap = (const rv_static_state_t *)sio_static_world_snapshot(&world, NULL);
    SIO_ASSERT(snap && snap->version == 1 && snap->a == 7);

    /* Low-stack scratch API uses caller storage and keeps identical semantics. */
    const size_t scratch_size = sio_static_world_scratch_size();
    void *step_scratch = malloc(scratch_size);
    SIO_ASSERT(step_scratch != NULL);
    SIO_ASSERT_EQ_INT(
        sio_static_world_evolve_with_scratch(&world, &in, &res, step_scratch, scratch_size - 1U),
        SIO_ERR_INVALID_ARG);
    SIO_ASSERT(sio_static_world_evolve_with_scratch(&world, &in, &res, step_scratch, scratch_size) == SIO_OK);
    SIO_ASSERT(res.committed);
    snap = (const rv_static_state_t *)sio_static_world_snapshot(&world, NULL);
    SIO_ASSERT(snap && snap->version == 2 && snap->a == 7);
    free(step_scratch);

    /* Clearing a sink from its own callback stops delivery of the second output. */
    const sio_static_input_rule_t emit_rules[] = {
        {.id = "emit", .trigger_inputs = {2U}, .trigger_count = 1, .enabled = true,
         .evaluate = rv_static_emit_two},
    };
    SIO_ASSERT(sio_static_world_init(&world, &schema, &init, ba, bb, bw,
                                     emit_rules, 1, NULL, 0, NULL, 0, &err) == SIO_OK);
    g_rv_static_sink_world = &world;
    g_rv_static_sink_calls = 0;
    void *sink_ctx = malloc(8);
    SIO_ASSERT(sink_ctx != NULL);
    sio_static_world_set_sink(&world, rv_static_self_clear_sink, sink_ctx);
    sio_static_input_t out_in = {.type = 2U};
    SIO_ASSERT(sio_static_world_evolve(&world, &out_in, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    SIO_ASSERT_EQ_INT(res.output_count, 2);
    SIO_ASSERT_EQ_INT(g_rv_static_sink_calls, 1);

    /* A maxed-out version field cannot wrap to zero on a static evolve. */
    const rv_static_state_t max_init = {.version = UINT64_MAX, .a = 0, .b = 0};
    SIO_ASSERT(sio_static_world_init(&world, &schema, &max_init, ba, bb, bw,
                                     NULL, 0, NULL, 0, NULL, 0, &err) == SIO_OK);
    sio_static_input_t exhausted_in = {.type = 7U};
    SIO_ASSERT_EQ_INT(sio_static_world_evolve(&world, &exhausted_in, &res),
                      SIO_ERR_VERSION_EXHAUSTED);
    SIO_ASSERT(!res.committed);
    uint64_t still_max = 0;
    const rv_static_state_t *held = (const rv_static_state_t *)sio_static_world_snapshot(&world, &still_max);
    SIO_ASSERT(held && held->version == UINT64_MAX && still_max == UINT64_MAX);
}

/* 24. Deterministic randomized round-trip properties (snapshots and replay tapes). */
static uint64_t rv_next_u64(uint64_t *state) {
    uint64_t x = *state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 2685821657736338717ULL;
}

static void rv_random_string(uint64_t *rng, char *buf, size_t cap) {
    static const char alphabet[] = "abcXYZ012 .-_\\\"\n\t";
    const size_t len = (size_t)(rv_next_u64(rng) % (cap - 1));
    for (size_t i = 0; i < len; ++i) {
        buf[i] = alphabet[rv_next_u64(rng) % (sizeof(alphabet) - 1)];
    }
    buf[len] = '\0';
}

static void test_property_roundtrip(void) {
    uint64_t rng = 0x1234ABCD9876FEDCULL;
    sio_error_t err = {0};
    for (int round = 0; round < 40; ++round) {
        sio_kv_map_t map;
        sio_kv_map_init(&map);
        const size_t count = (size_t)(rv_next_u64(&rng) % 48);
        for (size_t i = 0; i < count; ++i) {
            char key[64];
            snprintf(key, sizeof(key), "s%llu.k%zu",
                     (unsigned long long)(rv_next_u64(&rng) % 9), i);
            char text[40];
            rv_random_string(&rng, text, sizeof(text));
            const uint64_t pick = rv_next_u64(&rng) % 5;
            if (pick == 0) {
                const sio_value_t value = (rv_next_u64(&rng) & 1U) ? sio_value_bool(true) : sio_value_null();
                SIO_ASSERT(sio_kv_map_set(&map, key, &value) == SIO_OK);
            } else if (pick == 1) {
                static const int64_t edges[] = {INT64_MIN, -1, 0, 1, 9007199254740991LL, INT64_MAX};
                const int64_t value =
                    (rv_next_u64(&rng) & 1U) ? (int64_t)rv_next_u64(&rng)
                                            : edges[rv_next_u64(&rng) % (sizeof(edges) / sizeof(edges[0]))];
                SIO_ASSERT(sio_kv_map_set_int(&map, key, value) == SIO_OK);
            } else if (pick == 2) {
                const uint64_t bits = rv_next_u64(&rng);
                double value = 0.0;
                memcpy(&value, &bits, sizeof(value));
                SIO_ASSERT(sio_kv_map_set_double(&map, key, value) == SIO_OK);
            } else if (pick == 3) {
                SIO_ASSERT(sio_kv_map_set_string(&map, key, text) == SIO_OK);
            } else {
                SIO_ASSERT(sio_kv_map_set_double(&map, key, (double)(int64_t)rv_next_u64(&rng)) == SIO_OK);
            }
        }
        const uint64_t version = (round % 7 == 0) ? UINT64_MAX : rv_next_u64(&rng);
        const sio_snapshot_t *snap = NULL;
        SIO_ASSERT(sio_snapshot_create(&map, version, &snap, &err) == SIO_OK);
        sio_kv_map_free(&map);
        char *json = sio_snapshot_to_json_string(snap, (round & 1) != 0, &err);
        SIO_ASSERT(json != NULL);
        const sio_snapshot_t *restored = NULL;
        SIO_ASSERT(sio_snapshot_from_json_string(json, &restored, &err) == SIO_OK);
        SIO_ASSERT(sio_snapshot_equals(snap, restored));
        char d1[33], d2[33];
        sio_snapshot_canonical_digest(snap, d1);
        sio_snapshot_canonical_digest(restored, d2);
        SIO_ASSERT_STREQ(d1, d2);
        sio_free_string(json);
        sio_snapshot_release(restored);
        sio_snapshot_release(snap);
    }

    for (int seed = 1; seed <= 5; ++seed) {
        uint64_t state = (uint64_t)seed * 0x9E3779B97F4A7C15ULL + 7U;
        sio_world_config_t *cfg = sio_examples_smart_light_config(&err);
        SIO_ASSERT(cfg != NULL);
        sio_engine_t *live = sio_examples_smart_light_world(&err);
        SIO_ASSERT(live != NULL);
        test_sink_log_t outputs = {0};
        SIO_ASSERT(sio_engine_add_output_sink(live, test_sink_cb, &outputs) != 0);
        const sio_snapshot_t *initial = sio_engine_snapshot(live);
        sio_replay_tape_t tape;
        SIO_ASSERT(sio_replay_tape_init(&tape, initial) == SIO_OK);
        sio_snapshot_release(initial);
        SIO_ASSERT(sio_replay_tape_bind_engine(&tape, live) == SIO_OK);
        bool all_committed = true;
        for (int step = 0; step < 30; ++step) {
            const uint64_t choice = rv_next_u64(&state) % 4;
            sio_kv_map_t payload;
            sio_kv_map_init(&payload);
            const char *type = "user.switch.toggle";
            if (choice == 1) {
                type = "device.feedback.success";
                SIO_ASSERT(sio_kv_map_set_bool(&payload, "actual_on", (rv_next_u64(&state) & 1U) != 0) == SIO_OK);
            } else if (choice == 2) {
                type = "device.feedback.failure";
                char reason[24];
                rv_random_string(&state, reason, sizeof(reason));
                SIO_ASSERT(sio_kv_map_set_string(&payload, "reason", reason) == SIO_OK);
            } else if (choice == 3) {
                type = "random.unhandled";
                SIO_ASSERT(sio_kv_map_set_int(&payload, "n", (int64_t)rv_next_u64(&state)) == SIO_OK);
            }
            sio_input_t input;
            SIO_ASSERT(sio_input_init(&input, type, &payload, "property") == SIO_OK);
            sio_kv_map_free(&payload);
            SIO_ASSERT(sio_replay_tape_add_input(&tape, &input) == SIO_OK);
            sio_evolution_result_t live_step;
            SIO_ASSERT(sio_engine_evolve(live, &input, &live_step) == SIO_OK);
            all_committed = all_committed && live_step.committed;
            sio_evolution_result_free(&live_step);
            sio_input_free(&input);
        }
        char *tape_json = sio_replay_tape_to_json_string(&tape, false, &err);
        SIO_ASSERT(tape_json != NULL);
        sio_replay_tape_t restored_tape = {0};
        SIO_ASSERT(sio_replay_tape_from_json_string(tape_json, &restored_tape, &err) == SIO_OK);
        sio_free_string(tape_json);
        sio_replay_result_t replay;
        SIO_ASSERT(sio_engine_replay_tape(live, &restored_tape, &replay) == SIO_OK);
        SIO_ASSERT_EQ_INT(replay.all_committed, all_committed);
        const sio_snapshot_t *final_live = sio_engine_snapshot(live);
        SIO_ASSERT(sio_snapshot_equals(replay.final_snapshot, final_live));
        SIO_ASSERT_EQ_INT(replay.output_count, outputs.count);
        for (size_t i = 0; i < outputs.count; ++i) {
            SIO_ASSERT(sio_output_equals(&replay.all_outputs[i], &outputs.items[i]));
        }
        sio_snapshot_release(final_live);
        sio_replay_result_free(&replay);
        sio_replay_tape_free(&restored_tape);
        sio_replay_tape_free(&tape);
        test_sink_free(&outputs);
        sio_engine_destroy(live);
        sio_world_config_destroy(cfg);
    }
}

/* 25. Concurrent sink lifecycle: blocking remove and add/remove/evolve churn. */
static void rv_tick_rule(
    const sio_snapshot_view_t *view,
    const sio_input_t *input,
    sio_proposal_t *prop,
    void *user_data) {
    (void)input;
    (void)user_data;
    SIO_ASSERT(sio_proposal_set_int(prop, "x", sio_view_get_int(view, "x", 0) + 1) == SIO_OK);
    SIO_ASSERT(sio_proposal_emit(prop, "tick", NULL) == SIO_OK);
}

static sio_engine_t *rv_make_tick_engine(void) {
    sio_error_t err = {0};
    sio_world_config_t *cfg = sio_world_config_create();
    SIO_ASSERT(cfg != NULL);
    const char *triggers[] = {"tick"};
    const char *writes[] = {"x"};
    SIO_ASSERT(sio_world_config_add_input_rule(cfg, &(sio_input_rule_desc_t){
        .id = "tick", .trigger_inputs = triggers, .trigger_count = 1,
        .writes = writes, .write_count = 1, .enabled = true, .evaluate = rv_tick_rule}, &err) == SIO_OK);
    sio_kv_map_t init;
    sio_kv_map_init(&init);
    SIO_ASSERT(sio_kv_map_set_int(&init, "x", 0) == SIO_OK);
    sio_engine_t *eng = sio_engine_create_from_state(&init, cfg, &err);
    SIO_ASSERT(eng != NULL);
    sio_world_config_destroy(cfg);
    sio_kv_map_free(&init);
    return eng;
}

typedef struct {
    sio_engine_t *engine;
    uint64_t sink_id;
    atomic_int entered;
    atomic_int release;
    atomic_int remove_started;
    atomic_int remove_done;
} rv_wait_remove_ctx_t;

static void rv_blocking_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    rv_wait_remove_ctx_t *ctx = (rv_wait_remove_ctx_t *)user_data;
    atomic_store_explicit(&ctx->entered, 1, memory_order_release);
    while (!atomic_load_explicit(&ctx->release, memory_order_acquire)) {
        /* The main thread releases us only after proving remove() blocks. */
        rv_thread_yield();
    }
}

typedef struct {
    sio_engine_t *engine;
    sio_input_t input;
    atomic_int finished;
} rv_evolve_once_arg_t;

static void *rv_evolve_once_thread(void *arg) {
    rv_evolve_once_arg_t *a = (rv_evolve_once_arg_t *)arg;
    sio_evolution_result_t res;
    SIO_ASSERT(sio_engine_evolve(a->engine, &a->input, &res) == SIO_OK);
    SIO_ASSERT(res.committed);
    sio_evolution_result_free(&res);
    atomic_store_explicit(&a->finished, 1, memory_order_release);
    return NULL;
}

static void *rv_wait_remove_thread(void *arg) {
    rv_wait_remove_ctx_t *ctx = (rv_wait_remove_ctx_t *)arg;
    atomic_store_explicit(&ctx->remove_started, 1, memory_order_release);
    sio_engine_remove_output_sink(ctx->engine, ctx->sink_id);
    atomic_store_explicit(&ctx->remove_done, 1, memory_order_release);
    return NULL;
}

typedef struct {
    atomic_int calls;
} rv_churn_ctx_t;

static atomic_size_t g_rv_churn_callbacks;
static atomic_uint_fast64_t g_rv_last_dispatch_version;
static atomic_bool g_rv_dispatch_order_ok;

static void rv_churn_sink(const sio_output_t *out, void *user_data) {
    (void)out;
    rv_churn_ctx_t *ctx = (rv_churn_ctx_t *)user_data;
    atomic_fetch_add_explicit(&ctx->calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_rv_churn_callbacks, 1, memory_order_relaxed);
    for (volatile int spin = 0; spin < 50; ++spin) {
    }
}

static void rv_order_sink(const sio_output_t *out, void *user_data) {
    (void)user_data;
    const uint64_t version = out->snapshot_version;
    const uint64_t prev = atomic_load_explicit(&g_rv_last_dispatch_version, memory_order_relaxed);
    if (version <= prev) {
        atomic_store_explicit(&g_rv_dispatch_order_ok, false, memory_order_relaxed);
    }
    atomic_store_explicit(&g_rv_last_dispatch_version, version, memory_order_relaxed);
}

typedef struct {
    sio_engine_t *engine;
    const sio_input_t *input;
    atomic_int *start;
} rv_churn_worker_arg_t;

static void *rv_churn_sink_thread(void *arg) {
    rv_churn_worker_arg_t *w = (rv_churn_worker_arg_t *)arg;
    while (!atomic_load_explicit(w->start, memory_order_acquire)) {
        rv_thread_yield();
    }
    for (int i = 0; i < 300; ++i) {
        rv_churn_ctx_t *ctx = (rv_churn_ctx_t *)calloc(1, sizeof(*ctx));
        SIO_ASSERT(ctx != NULL);
        atomic_init(&ctx->calls, 0);
        uint64_t id = sio_engine_add_output_sink(w->engine, rv_churn_sink, ctx);
        SIO_ASSERT(id != 0);
        for (volatile int spin = 0; spin < 20; ++spin) {
        }
        sio_engine_remove_output_sink(w->engine, id);
        free(ctx);
    }
    return NULL;
}

static void *rv_churn_evolve_thread(void *arg) {
    rv_churn_worker_arg_t *w = (rv_churn_worker_arg_t *)arg;
    while (!atomic_load_explicit(w->start, memory_order_acquire)) {
        rv_thread_yield();
    }
    for (int i = 0; i < 250; ++i) {
        sio_evolution_result_t res;
        SIO_ASSERT(sio_engine_evolve(w->engine, w->input, &res) == SIO_OK);
        SIO_ASSERT(res.committed);
        sio_evolution_result_free(&res);
    }
    return NULL;
}

typedef struct {
    sio_engine_t *engine;
    const sio_world_config_t *cfg;
    atomic_int *start;
} rv_reconfig_arg_t;

static void *rv_reconfig_thread(void *arg) {
    rv_reconfig_arg_t *w = (rv_reconfig_arg_t *)arg;
    while (!atomic_load_explicit(w->start, memory_order_acquire)) {
        rv_thread_yield();
    }
    for (int i = 0; i < 100; ++i) {
        sio_error_t err = {0};
        SIO_ASSERT(sio_engine_reconfigure(w->engine, w->cfg, &err) == SIO_OK);
    }
    return NULL;
}

typedef struct {
    sio_engine_t *engine;
    const char *prefix;
    int count;
    atomic_int *start;
    atomic_int failures;
} rv_add_rules_arg_t;

static void *rv_add_rules_thread(void *arg) {
    rv_add_rules_arg_t *w = (rv_add_rules_arg_t *)arg;
    while (!atomic_load_explicit(w->start, memory_order_acquire)) {
        rv_thread_yield();
    }
    const char *triggers[] = {"aux"};
    const char *writes[] = {"x"};
    for (int i = 0; i < w->count; ++i) {
        char id[64];
        snprintf(id, sizeof(id), "%s_%d", w->prefix, i);
        sio_error_t err = {0};
        sio_status_t st = sio_engine_add_input_rule(w->engine, &(sio_input_rule_desc_t){
            .id = id, .trigger_inputs = triggers, .trigger_count = 1,
            .writes = writes, .write_count = 1, .enabled = true,
            .evaluate = rv_tick_rule}, &err);
        if (st != SIO_OK) {
            atomic_fetch_add_explicit(&w->failures, 1, memory_order_relaxed);
        }
    }
    return NULL;
}

static void test_concurrent_sink_lifecycle(void) {
    sio_error_t err = {0};
    sio_input_t tick;
    SIO_ASSERT(sio_input_init(&tick, "tick", NULL, NULL) == SIO_OK);

    /* Deterministic check: remove() from another thread waits for the callback. */
    sio_engine_t *eng = rv_make_tick_engine();
    rv_wait_remove_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.engine = eng;
    atomic_init(&ctx.entered, 0);
    atomic_init(&ctx.release, 0);
    atomic_init(&ctx.remove_started, 0);
    atomic_init(&ctx.remove_done, 0);
    ctx.sink_id = sio_engine_add_output_sink(eng, rv_blocking_sink, &ctx);
    SIO_ASSERT(ctx.sink_id != 0);
    rv_evolve_once_arg_t ev_arg;
    ev_arg.engine = eng;
    ev_arg.input = tick;
    atomic_init(&ev_arg.finished, 0);
    pthread_t ev_thread, rm_thread;
    SIO_ASSERT(pthread_create(&ev_thread, NULL, rv_evolve_once_thread, &ev_arg) == 0);
    while (!atomic_load_explicit(&ctx.entered, memory_order_acquire)) {
        rv_thread_yield();
    }
    SIO_ASSERT(pthread_create(&rm_thread, NULL, rv_wait_remove_thread, &ctx) == 0);
    while (!atomic_load_explicit(&ctx.remove_started, memory_order_acquire)) {
        rv_thread_yield();
    }
#ifdef _WIN32
    Sleep(20);
#else
    for (int i = 0; i < 10000; ++i) {
        (void)sched_yield();
    }
#endif
    SIO_ASSERT(atomic_load_explicit(&ctx.remove_done, memory_order_acquire) == 0);
    atomic_store_explicit(&ctx.release, 1, memory_order_release);
    SIO_ASSERT(pthread_join(ev_thread, NULL) == 0);
    SIO_ASSERT(pthread_join(rm_thread, NULL) == 0);
    SIO_ASSERT(atomic_load_explicit(&ctx.remove_done, memory_order_acquire) == 1);
    const sio_snapshot_t *snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* A blocked slow sink must not hold evolve_mutex: a no-output evolution
       from another thread commits and returns while the sink is still running. */
    eng = rv_make_tick_engine();
    rv_wait_remove_ctx_t slow_ctx;
    memset(&slow_ctx, 0, sizeof(slow_ctx));
    slow_ctx.engine = eng;
    atomic_init(&slow_ctx.entered, 0);
    atomic_init(&slow_ctx.release, 0);
    atomic_init(&slow_ctx.remove_started, 0);
    atomic_init(&slow_ctx.remove_done, 0);
    slow_ctx.sink_id = sio_engine_add_output_sink(eng, rv_blocking_sink, &slow_ctx);
    SIO_ASSERT(slow_ctx.sink_id != 0);
    rv_evolve_once_arg_t slow_arg;
    slow_arg.engine = eng;
    slow_arg.input = tick;
    atomic_init(&slow_arg.finished, 0);
    pthread_t slow_thread;
    SIO_ASSERT(pthread_create(&slow_thread, NULL, rv_evolve_once_thread, &slow_arg) == 0);
    while (!atomic_load_explicit(&slow_ctx.entered, memory_order_acquire)) {
        rv_thread_yield();
    }
    sio_input_t noop;
    SIO_ASSERT(sio_input_init(&noop, "noop", NULL, NULL) == SIO_OK);
    sio_evolution_result_t no_out;
    SIO_ASSERT(sio_engine_evolve(eng, &noop, &no_out) == SIO_OK);
    SIO_ASSERT(no_out.committed);
    SIO_ASSERT_EQ_INT(no_out.output_count, 0);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(no_out.snapshot, "x", -1), 1);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(no_out.snapshot), 2);
    sio_evolution_result_free(&no_out);
    sio_input_free(&noop);
    atomic_store_explicit(&slow_ctx.release, 1, memory_order_release);
    SIO_ASSERT(pthread_join(slow_thread, NULL) == 0);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 2);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* Churn add/remove/free concurrently with many evolving writers. */
    eng = rv_make_tick_engine();
    atomic_init(&g_rv_dispatch_order_ok, true);
    atomic_init(&g_rv_last_dispatch_version, 0);
    SIO_ASSERT(sio_engine_add_output_sink(eng, rv_order_sink, NULL) != 0);
    atomic_int start;
    atomic_init(&start, 0);
    atomic_init(&g_rv_churn_callbacks, 0);
    rv_churn_worker_arg_t warg = {.engine = eng, .input = &tick, .start = &start};
    pthread_t evolvers[4], churners[2];
    for (int i = 0; i < 4; ++i) {
        SIO_ASSERT(pthread_create(&evolvers[i], NULL, rv_churn_evolve_thread, &warg) == 0);
    }
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_create(&churners[i], NULL, rv_churn_sink_thread, &warg) == 0);
    }
    atomic_store_explicit(&start, 1, memory_order_release);
    for (int i = 0; i < 4; ++i) {
        SIO_ASSERT(pthread_join(evolvers[i], NULL) == 0);
    }
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_join(churners[i], NULL) == 0);
    }
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 1000);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 1000);
    SIO_ASSERT(atomic_load_explicit(&g_rv_dispatch_order_ok, memory_order_relaxed));
    SIO_ASSERT_EQ_INT(atomic_load_explicit(&g_rv_last_dispatch_version, memory_order_relaxed), 1000);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);

    /* Concurrent evolves + reconfigures: compile outside lock, publish atomically. */
    eng = rv_make_tick_engine();
    sio_world_config_t *c1 = sio_world_config_create();
    sio_world_config_t *c2 = sio_world_config_create();
    SIO_ASSERT(c1 && c2);
    SIO_ASSERT(sio_world_config_add_input_rule(c1, &(sio_input_rule_desc_t){
        .id = "tick", .trigger_inputs = (const char *const[]){"tick"}, .trigger_count = 1,
        .writes = (const char *const[]){"x"}, .write_count = 1, .enabled = true,
        .evaluate = rv_tick_rule}, &err) == SIO_OK);
    SIO_ASSERT(sio_world_config_add_input_rule(c2, &(sio_input_rule_desc_t){
        .id = "tick", .trigger_inputs = (const char *const[]){"tick"}, .trigger_count = 1,
        .writes = (const char *const[]){"x"}, .write_count = 1, .enabled = true,
        .evaluate = rv_tick_rule}, &err) == SIO_OK);
    atomic_int rc_start;
    atomic_init(&rc_start, 0);
    rv_reconfig_arg_t rc_arg[2] = {
        {.engine = eng, .cfg = c1, .start = &rc_start},
        {.engine = eng, .cfg = c2, .start = &rc_start},
    };
    rv_churn_worker_arg_t ev_arg2 = {.engine = eng, .input = &tick, .start = &rc_start};
    pthread_t rc_threads[2], ev_threads[2];
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_create(&rc_threads[i], NULL, rv_reconfig_thread, &rc_arg[i]) == 0);
        SIO_ASSERT(pthread_create(&ev_threads[i], NULL, rv_churn_evolve_thread, &ev_arg2) == 0);
    }
    atomic_store_explicit(&rc_start, 1, memory_order_release);
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_join(rc_threads[i], NULL) == 0);
        SIO_ASSERT(pthread_join(ev_threads[i], NULL) == 0);
    }
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 500);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 500);
    sio_snapshot_release(snap);
    sio_world_config_destroy(c1);
    sio_world_config_destroy(c2);
    sio_engine_destroy(eng);

    /* Concurrent rule additions and evolution: optimistic config edits retry
       on generation drift without blocking the evolve hot path on compile. */
    eng = rv_make_tick_engine();
    atomic_int add_start;
    atomic_init(&add_start, 0);
    rv_add_rules_arg_t add_args[2] = {
        {.engine = eng, .prefix = "aux_a", .count = 20, .start = &add_start},
        {.engine = eng, .prefix = "aux_b", .count = 20, .start = &add_start},
    };
    atomic_init(&add_args[0].failures, 0);
    atomic_init(&add_args[1].failures, 0);
    rv_churn_worker_arg_t add_ev_arg = {.engine = eng, .input = &tick, .start = &add_start};
    pthread_t add_threads[2], add_ev_thread;
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_create(&add_threads[i], NULL, rv_add_rules_thread, &add_args[i]) == 0);
    }
    SIO_ASSERT(pthread_create(&add_ev_thread, NULL, rv_churn_evolve_thread, &add_ev_arg) == 0);
    atomic_store_explicit(&add_start, 1, memory_order_release);
    for (int i = 0; i < 2; ++i) {
        SIO_ASSERT(pthread_join(add_threads[i], NULL) == 0);
        SIO_ASSERT_EQ_INT(atomic_load_explicit(&add_args[i].failures, memory_order_relaxed), 0);
    }
    SIO_ASSERT(pthread_join(add_ev_thread, NULL) == 0);
    SIO_ASSERT_EQ_INT(sio_engine_input_rule_count(eng), 41);
    snap = sio_engine_snapshot(eng);
    SIO_ASSERT_EQ_INT(sio_snapshot_version(snap), 250);
    SIO_ASSERT_EQ_INT(sio_snapshot_get_int(snap, "x", -1), 250);
    sio_snapshot_release(snap);
    sio_engine_destroy(eng);
    sio_input_free(&tick);
}

typedef struct {
    const char *name;
    void (*fn)(void);
} test_case_entry_t;

int main(int argc, char **argv) {
#ifdef _WIN32
    _fmode = _O_BINARY;
#endif
    const test_case_entry_t cases[] = {
        {"snapshot_immutability", test_snapshot_immutability},
        {"state_evolution", test_state_evolution},
        {"dependency_propagation", test_dependency_propagation},
        {"cycle_rejection", test_cycle_rejection},
        {"atomic_commit", test_atomic_commit},
        {"conflict_detection", test_conflict_detection},
        {"dynamic_configuration", test_dynamic_configuration},
        {"snapshot_serialization", test_snapshot_serialization},
        {"deterministic_replay", test_deterministic_replay},
        {"output_generation", test_output_generation},
        {"failure_feedback", test_failure_feedback},
        {"sink_reentrancy_guard", test_sink_reentrancy_guard},
        {"rule_callback_reentrancy", test_rule_callback_reentrancy},
        {"strict_config_validation", test_strict_config_validation},
        {"concurrent_evolution", test_concurrent_evolution},
        {"static_world_zero_malloc", test_static_world_zero_malloc},
        {"persistence_checkpoint_wal", test_persistence_checkpoint_wal},
        {"callback_lifecycle", test_callback_lifecycle},
        {"value_roundtrip_exact", test_value_roundtrip_exact},
        {"map_alias_safety", test_map_alias_safety},
        {"same_rule_overwrite_conflict", test_same_rule_overwrite_conflict},
        {"persistence_resume_and_rotation", test_persistence_resume_and_rotation},
        {"durable_world_facade", test_durable_world_facade},
        {"config_validation_hardening", test_config_validation_hardening},
        {"static_world_hardening", test_static_world_hardening},
        {"property_roundtrip", test_property_roundtrip},
        {"concurrent_sink_lifecycle", test_concurrent_sink_lifecycle},
    };
    const size_t case_count = sizeof(cases) / sizeof(cases[0]);

    const char *filter = NULL;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--case=", 7) == 0) {
            filter = argv[i] + 7;
        }
    }

    int ran = 0;
    for (size_t i = 0; i < case_count; ++i) {
        if (filter && strcmp(cases[i].name, filter) != 0) {
            continue;
        }
        cases[i].fn();
        printf("[PASS] %s\n", cases[i].name);
        ++ran;
    }

    if (ran == 0) {
        fprintf(stderr, "No matching test case for filter: %s\n", filter ? filter : "");
        return 2;
    }
    return 0;
}
