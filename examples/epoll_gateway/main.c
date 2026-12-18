#define _POSIX_C_SOURCE 200809L

#include "sio/static_world.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

/*
 * Production-style Linux Imperative Shell around a zero-malloc sio_static_world_t:
 * - epoll_create1() waits on kernel fds (zero busy-polling!)
 * - timerfd_create() implements real kernel retry timeouts triggered by committed SIO outputs
 * - socketpair() simulates northbound commands and a lossy southbound field device
 */

typedef struct {
    uint64_t version;
    bool switch_on;
    bool desired_on;
    bool actual_on;
    int32_t retry_count;
    bool timed_out;
} gw_state_t;

enum {
    FLD_SWITCH_ON = 0,
    FLD_DESIRED_ON = 1,
    FLD_ACTUAL_ON = 2,
    FLD_RETRY_COUNT = 3,
    FLD_TIMED_OUT = 4
};

enum {
    IN_NORTHBOUND_TOGGLE = 1,
    IN_KERNEL_TIMER_EXPIRED = 2,
    IN_SOUTHBOUND_ACK = 3
};

enum {
    OUT_SEND_DEVICE_CMD = 10,
    OUT_ARM_RETRY_TIMER = 11,
    OUT_DISARM_RETRY_TIMER = 12,
    OUT_ALERT_TIMEOUT = 13
};

typedef struct {
    bool desired_on;
} cmd_payload_t;

typedef struct {
    uint32_t delay_ms;
} timer_payload_t;

typedef struct {
    bool actual_on;
} ack_payload_t;

/* Pure SIO Rules (zero OS / socket / timerfd calls inside!) */
static void gw_on_toggle(
    const sio_static_view_t *v,
    const sio_static_input_t *in,
    sio_static_proposal_t *p,
    void *ud) {
    (void)in;
    (void)ud;
    const gw_state_t *s = (const gw_state_t *)v->state;
    sio_static_set_bool(p, FLD_SWITCH_ON, !s->switch_on);
    sio_static_set_i32(p, FLD_RETRY_COUNT, 0);
    sio_static_set_bool(p, FLD_TIMED_OUT, false);
}

static void gw_sync_desired(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    const gw_state_t *s = (const gw_state_t *)v->state;
    sio_static_set_bool(p, FLD_DESIRED_ON, s->switch_on);
}

static void gw_emit_device_cmd(const sio_static_view_t *v, sio_static_proposal_t *p, void *ud) {
    (void)ud;
    if (!sio_static_view_changed(v, FLD_DESIRED_ON)) {
        return;
    }
    const gw_state_t *s = (const gw_state_t *)v->state;
    if (s->desired_on == s->actual_on) {
        return;
    }
    const cmd_payload_t cp = {.desired_on = s->desired_on};
    const timer_payload_t tp = {.delay_ms = 50U};
    sio_static_emit(p, OUT_SEND_DEVICE_CMD, &cp, sizeof(cp));
    sio_static_emit(p, OUT_ARM_RETRY_TIMER, &tp, sizeof(tp));
}

static void gw_on_timer(
    const sio_static_view_t *v,
    const sio_static_input_t *in,
    sio_static_proposal_t *p,
    void *ud) {
    (void)in;
    (void)ud;
    const gw_state_t *s = (const gw_state_t *)v->state;
    if (s->desired_on == s->actual_on || s->timed_out) {
        return;
    }
    if (s->retry_count < 2) {
        sio_static_set_i32(p, FLD_RETRY_COUNT, s->retry_count + 1);
        const cmd_payload_t cp = {.desired_on = s->desired_on};
        const timer_payload_t tp = {.delay_ms = 50U};
        sio_static_emit(p, OUT_SEND_DEVICE_CMD, &cp, sizeof(cp));
        sio_static_emit(p, OUT_ARM_RETRY_TIMER, &tp, sizeof(tp));
    } else {
        sio_static_set_bool(p, FLD_TIMED_OUT, true);
        sio_static_emit(p, OUT_ALERT_TIMEOUT, NULL, 0);
    }
}

static void gw_on_ack(
    const sio_static_view_t *v,
    const sio_static_input_t *in,
    sio_static_proposal_t *p,
    void *ud) {
    (void)v;
    (void)ud;
    if (in->payload_size != sizeof(ack_payload_t)) {
        sio_static_fail(p, "malformed ack payload");
        return;
    }
    ack_payload_t ap;
    memcpy(&ap, in->payload, sizeof(ap));
    sio_static_set_bool(p, FLD_ACTUAL_ON, ap.actual_on);
    sio_static_set_bool(p, FLD_TIMED_OUT, false);
    sio_static_emit(p, OUT_DISARM_RETRY_TIMER, NULL, 0);
}

static bool gw_inv_retry_bounds(const sio_static_view_t *v, char *ebuf, size_t ecap, void *ud) {
    (void)ud;
    const gw_state_t *s = (const gw_state_t *)v->state;
    if (s->retry_count < 0 || s->retry_count > 3) {
        snprintf(ebuf, ecap, "retry_count=%d out of [0, 3]", s->retry_count);
        return false;
    }
    return true;
}

/* Shell I/O Sink Context */
typedef struct {
    int sb_fd;
    int timer_fd;
    int sb_tx_count;
} shell_io_t;

static void set_nonblocking(int fd) {
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
}

static void arm_timerfd_ms(int tfd, uint32_t delay_ms) {
    struct itimerspec its;
    memset(&its, 0, sizeof(its));
    its.it_value.tv_sec = (time_t)(delay_ms / 1000U);
    its.it_value.tv_nsec = (long)((delay_ms % 1000U) * 1000000UL);
    (void)timerfd_settime(tfd, 0, &its, NULL);
}

static void shell_output_sink(const sio_static_output_t *out, void *ud) {
    shell_io_t *io = (shell_io_t *)ud;
    switch (out->type) {
        case OUT_SEND_DEVICE_CMD: {
            cmd_payload_t cp;
            memcpy(&cp, out->payload, sizeof(cp));
            io->sb_tx_count++;
            const uint8_t frame[2] = {0xAAU, cp.desired_on ? 1U : 0U};
            const ssize_t wn = write(io->sb_fd, frame, sizeof(frame));
            (void)wn;
            printf("[SHELL->SB]   v%llu sent frame desired=%d (tx #%d)\n",
                   (unsigned long long)out->snapshot_version, cp.desired_on ? 1 : 0, io->sb_tx_count);
            break;
        }
        case OUT_ARM_RETRY_TIMER: {
            timer_payload_t tp;
            memcpy(&tp, out->payload, sizeof(tp));
            arm_timerfd_ms(io->timer_fd, tp.delay_ms);
            printf("[SHELL->TMR]  v%llu armed timerfd=%ums\n",
                   (unsigned long long)out->snapshot_version, tp.delay_ms);
            break;
        }
        case OUT_DISARM_RETRY_TIMER:
            arm_timerfd_ms(io->timer_fd, 0U);
            printf("[SHELL->TMR]  v%llu disarmed timerfd\n",
                   (unsigned long long)out->snapshot_version);
            break;
        case OUT_ALERT_TIMEOUT:
            printf("[SHELL->CLD]  v%llu device unresponsive alert\n",
                   (unsigned long long)out->snapshot_version);
            break;
        default:
            break;
    }
}

int main(void) {
    printf("SIO Linux epoll + timerfd + Zero-Malloc Static World Gateway Demo\n");
    printf("==================================================================\n");

    /* 1. Static zero-malloc world buffers */
    static gw_state_t buf_a, buf_b, buf_work;
    static sio_static_world_t world;

    const gw_state_t init = {.version = 0, .switch_on = false, .desired_on = false, .actual_on = false, .retry_count = 0, .timed_out = false};
    const sio_static_field_desc_t fields[] = {
        {FLD_SWITCH_ON, "switch_on", offsetof(gw_state_t, switch_on), sizeof(bool), SIO_STATIC_FLD_BOOL},
        {FLD_DESIRED_ON, "desired_on", offsetof(gw_state_t, desired_on), sizeof(bool), SIO_STATIC_FLD_BOOL},
        {FLD_ACTUAL_ON, "actual_on", offsetof(gw_state_t, actual_on), sizeof(bool), SIO_STATIC_FLD_BOOL},
        {FLD_RETRY_COUNT, "retry_count", offsetof(gw_state_t, retry_count), sizeof(int32_t), SIO_STATIC_FLD_I32},
        {FLD_TIMED_OUT, "timed_out", offsetof(gw_state_t, timed_out), sizeof(bool), SIO_STATIC_FLD_BOOL},
    };
    const sio_static_schema_t schema = {
        .state_size = sizeof(gw_state_t),
        .fields = fields,
        .field_count = sizeof(fields) / sizeof(fields[0]),
        .has_version_field = true,
        .version_field_offset = offsetof(gw_state_t, version),
        .conflict_policy = SIO_CONFLICT_VALUE_MISMATCH,
    };

    const sio_static_input_rule_t in_rules[] = {
        {.id = "gw_toggle", .trigger_inputs = {IN_NORTHBOUND_TOGGLE}, .trigger_count = 1,
         .writes_mask = (1ULL << FLD_SWITCH_ON) | (1ULL << FLD_RETRY_COUNT) | (1ULL << FLD_TIMED_OUT),
         .enabled = true, .evaluate = gw_on_toggle},
        {.id = "gw_timer", .trigger_inputs = {IN_KERNEL_TIMER_EXPIRED}, .trigger_count = 1,
         .writes_mask = (1ULL << FLD_RETRY_COUNT) | (1ULL << FLD_TIMED_OUT),
         .enabled = true, .evaluate = gw_on_timer},
        {.id = "gw_ack", .trigger_inputs = {IN_SOUTHBOUND_ACK}, .trigger_count = 1,
         .writes_mask = (1ULL << FLD_ACTUAL_ON) | (1ULL << FLD_TIMED_OUT),
         .enabled = true, .evaluate = gw_on_ack},
    };
    const sio_static_dep_rule_t dep_rules[] = {
        {.id = "sync_desired", .depends_mask = (1ULL << FLD_SWITCH_ON), .writes_mask = (1ULL << FLD_DESIRED_ON),
         .enabled = true, .evaluate = gw_sync_desired},
        {.id = "emit_cmd", .depends_mask = (1ULL << FLD_DESIRED_ON), .writes_mask = 0ULL,
         .enabled = true, .evaluate = gw_emit_device_cmd},
    };
    const sio_static_invariant_t invs[] = {
        {.id = "retry_bounds", .check = gw_inv_retry_bounds},
    };

    sio_error_t err = {0};
    if (sio_static_world_init(
            &world, &schema, &init, &buf_a, &buf_b, &buf_work,
            in_rules, 3, dep_rules, 2, invs, 1, &err) != SIO_OK) {
        fprintf(stderr, "Static world init failed: %s\n", err.message);
        return 1;
    }

    /* 2. Kernel socketpairs + timerfd + epoll */
    int nb_pair[2], sb_pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, nb_pair) != 0 ||
        socketpair(AF_UNIX, SOCK_STREAM, 0, sb_pair) != 0) {
        perror("socketpair");
        return 1;
    }
    const int timer_fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    const int epfd = epoll_create1(EPOLL_CLOEXEC);
    if (timer_fd < 0 || epfd < 0) {
        perror("timerfd/epoll");
        return 1;
    }
    set_nonblocking(nb_pair[0]);
    set_nonblocking(sb_pair[0]);
    set_nonblocking(sb_pair[1]);

    shell_io_t shell_io = {.sb_fd = sb_pair[0], .timer_fd = timer_fd, .sb_tx_count = 0};
    sio_static_world_set_sink(&world, shell_output_sink, &shell_io);

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = nb_pair[0];
    epoll_ctl(epfd, EPOLL_CTL_ADD, nb_pair[0], &ev);
    ev.data.fd = sb_pair[0];
    epoll_ctl(epfd, EPOLL_CTL_ADD, sb_pair[0], &ev);
    ev.data.fd = sb_pair[1]; /* Simulated physical device peer fd */
    epoll_ctl(epfd, EPOLL_CTL_ADD, sb_pair[1], &ev);
    ev.data.fd = timer_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, timer_fd, &ev);

    /* Trigger initial northbound switch toggle byte */
    const uint8_t toggle_byte = 1U;
    if (write(nb_pair[1], &toggle_byte, 1) != 1) {
        perror("write nb");
        return 1;
    }

    int mock_dev_rx = 0;
    bool converged = false;

    for (int iter = 0; iter < 32 && !converged; ++iter) {
        struct epoll_event events[4];
        const int nfds = epoll_wait(epfd, events, 4, 2000);
        if (nfds <= 0) {
            fprintf(stderr, "epoll_wait timeout/error\n");
            break;
        }
        for (int i = 0; i < nfds; ++i) {
            const int fd = events[i].data.fd;
            if (fd == nb_pair[0]) {
                uint8_t cmd = 0;
                if (read(nb_pair[0], &cmd, 1) == 1) {
                    sio_static_input_t in = {.type = IN_NORTHBOUND_TOGGLE, .payload_size = 0};
                    sio_static_result_t res;
                    sio_static_world_evolve(&world, &in, &res);
                    printf("[NB->SIO]     evolved v%llu committed=%d\n",
                           (unsigned long long)res.version, res.committed ? 1 : 0);
                }
            } else if (fd == sb_pair[1]) {
                /* Simulated hardware device: drops 1st packet, ACKs 2nd packet! */
                uint8_t frame[2];
                if (read(sb_pair[1], frame, sizeof(frame)) == 2 && frame[0] == 0xAAU) {
                    mock_dev_rx++;
                    if (mock_dev_rx == 1) {
                        printf("[MOCK_DEV]    dropped packet #1 (simulated RF noise)\n");
                    } else {
                        printf("[MOCK_DEV]    applied desired=%d -> sending ACK\n", frame[1]);
                        const uint8_t ack[2] = {0x55U, frame[1]};
                        const ssize_t wn = write(sb_pair[1], ack, sizeof(ack));
                        (void)wn;
                    }
                }
            } else if (fd == sb_pair[0]) {
                uint8_t ack[2];
                if (read(sb_pair[0], ack, sizeof(ack)) == 2 && ack[0] == 0x55U) {
                    const ack_payload_t ap = {.actual_on = (ack[1] != 0U)};
                    sio_static_input_t in = {.type = IN_SOUTHBOUND_ACK, .payload_size = sizeof(ap)};
                    memcpy(in.payload, &ap, sizeof(ap));
                    sio_static_result_t res;
                    sio_static_world_evolve(&world, &in, &res);
                    const gw_state_t *snap = (const gw_state_t *)res.snapshot;
                    printf("[SB->SIO]     v%llu actual_on=%d desired_on=%d retries=%d\n",
                           (unsigned long long)snap->version,
                           snap->actual_on ? 1 : 0,
                           snap->desired_on ? 1 : 0,
                           snap->retry_count);
                    if (snap->actual_on == snap->desired_on) {
                        converged = true;
                    }
                }
            } else if (fd == timer_fd) {
                uint64_t expirations = 0;
                if (read(timer_fd, &expirations, sizeof(expirations)) == sizeof(expirations)) {
                    sio_static_input_t in = {.type = IN_KERNEL_TIMER_EXPIRED, .payload_size = 0};
                    sio_static_result_t res;
                    sio_static_world_evolve(&world, &in, &res);
                    const gw_state_t *snap = (const gw_state_t *)res.snapshot;
                    printf("[TMR->SIO]    v%llu timer expired -> retry_count=%d\n",
                           (unsigned long long)snap->version, snap->retry_count);
                }
            }
        }
    }

    uint64_t final_ver = 0;
    const gw_state_t *final_snap = (const gw_state_t *)sio_static_world_snapshot(&world, &final_ver);
    printf("\nFinal Static Snapshot: v%llu switch=%d desired=%d actual=%d retry_count=%d\n",
           (unsigned long long)final_ver,
           final_snap->switch_on ? 1 : 0,
           final_snap->desired_on ? 1 : 0,
           final_snap->actual_on ? 1 : 0,
           final_snap->retry_count);

    const bool ok = converged && final_snap->switch_on && final_snap->desired_on &&
                    final_snap->actual_on && final_snap->retry_count == 1;

    close(epfd);
    close(timer_fd);
    close(nb_pair[0]);
    close(nb_pair[1]);
    close(sb_pair[0]);
    close(sb_pair[1]);
    return ok ? 0 : 1;
}
