# SIO — Snapshot-Input-Output (`v0.8 Experimental C11 Prototype`)

[![CI](https://github.com/Tide0314/sio/actions/workflows/ci.yml/badge.svg)](https://github.com/Tide0314/sio/actions/workflows/ci.yml)

> **Status**: Experimental architectural prototype (`v0.8`, MIT License). Validated on Linux (`-std=c11 -Wall -Wextra -Wpedantic -Werror`) under ASan/UBSan/LSan and ThreadSanitizer.

SIO is an experimental **pure C11** software architecture that models an application as a **logical world** existing as an immutable snapshot, receiving external influences (`sio_input_t`), evolving deterministically according to defined laws (`F`), and producing external effects (`sio_output_t`).

```text
(S_next, Outputs) = F(S_current, Input)
```

There are **exactly three fundamental elements** in the SIO programming model:

1. **World Snapshot** (`const sio_snapshot_t *`) — opaque, reference-counted, immutable authoritative logical state.
2. **World Input** (`sio_input_t`) — pure-data external influences entering the world.
3. **World Output** (`sio_output_t`) — pure-data external effects leaving the world strictly after commit.

---

## When to Use / When Not to Use

- **Great fit**: Control-plane state machines, IoT/edge device orchestration (separating desired commands from physical feedback), diagnostic/alarm rule engines, configuration centers, and deterministic offline replay/simulation.
- **Not designed for**: Large persistent CRUD/analytics datasets, high-throughput stateless packet forwarding, or raw audio/video media streaming pipelines (keep those in the imperative shell around SIO worlds).

---

## Design Philosophy & Non-Goals

- **One transition, one world state**: `(S_next, Outputs) = F(S_current, Input)` remains the only mutation path. No entity objects, hidden polling loops, or background threads in the core.
- **Synchronous callback semantics**: per engine, one evolution at a time holds `evolve_mutex` through rule evaluation, commit and output dispatch. A sink therefore observes exactly the snapshot its output belongs to. Read-only queries are allowed from callbacks; mutating/re-entrant calls fail fast with `SIO_ERR_REENTRANT`.
- **Persistence is an adapter, not the core**: `sio::sio` is the pure transition kernel. WAL/checkpoint/recovery live in the separately linked `sio::persist` target; applications that do not need crash recovery do not depend on it.
- **Config identity is an outer-layer concern**: the core does not compute or enforce configuration fingerprints. Callers that need drift detection pin their own config version/hash before recovery or replay.
- **Zero-malloc mode stays opt-in per world**: `static_world` remains a fixed-size, caller-buffer implementation; no heap allocation is introduced there.
- **Non-goals for the core**: built-in cryptography/authentication, dynamic plugin loading, schema code generation, RPC/networking, and high-throughput asynchronous output pipelines. These belong in adapters or future separate layers.
- **Feature budget**: new core surface must protect the model or determinism; operational conveniences should live behind adapters/tests/docs rather than expand `sio::sio`.

### C-Style API Rules

- One primitive per concept: lookup returns `const sio_value_t *`; typed interpretation uses `sio_value_as_bool/int/double/string()`. Context-specific getter wrappers are intentionally not part of the public API.
- Explicit ownership and explicit synchronization: no hidden retries, no built-in durable facade, no implicit config identity checks.
- Errors return through `sio_status_t` / `sio_error_t`; no callbacks into hidden background systems.
- Convenience belongs in examples, tests, or the caller's shell — not in the kernel header.

### Guarantee Matrix

| Concern | `sio::sio` kernel | `sio::persist` adapter | Caller / outer layer |
|---|---|---|---|
| Deterministic transition, conflict/invariant handling, atomic commit, post-commit outputs | Guarantees | — | Supplies inputs/rules |
| Snapshot/result ownership, lifetime, OOM error returns | Guarantees | Uses | Frees results per API |
| Callback re-entrancy and per-engine evolution serialization | Guarantees | Low-level handles; caller serializes engine/WAL operations | Does not share one engine across writers without API rules |
| Config identity / version matching for checkpoints, WAL or replay tapes | Not provided | Does not enforce | **Caller pins and verifies** (config hash/version) |
| WAL framing, record CRC, watermark skip, torn-tail repair, atomic checkpoint replace | — | Guarantees | Chooses paths, fsync/backup policy |
| Filesystem/hardware crash tolerance, backups, replication | — | Best-effort per POSIX fsync contract | **Caller/platform** |
| Authentication, signatures, encryption, anti-tamper | — | Not provided | **Outer security layer** |
| Retries, compensation, timers, worker pools, multi-world scheduling | — | — | **Caller / imperative shell** |
| Plugin loading, code identity, schema code generation, config migration | Not provided | — | **Build/tooling layer** |

---

## Repository Layout

```text
sio/
├── .github/workflows/ci.yml     # GCC/Clang Release + ASan/UBSan + TSan + libFuzzer + benchmark smoke CI
├── CMakeLists.txt               # C11 build, CTest, and CMake package install()
├── cmake/sioConfig.cmake.in
├── LICENSE                      # MIT License
├── CONTRIBUTING.md
├── README.md
├── docs/
│   └── ARCHITECTURE.md          # C11 architecture, ownership rules, trade-offs & scaling
├── third_party/cjson/           # Vendored MIT-licensed cJSON v1.7.17
├── include/sio/
│   ├── error.h                  # sio_status_t, sio_error_t, string helpers
│   ├── value.h                  # Typed scalar sio_value_t & sorted sio_kv_map_t
│   ├── snapshot.h               # Opaque immutable sio_snapshot_t + read-only sio_snapshot_view_t
│   ├── input.h                  # sio_input_t & sio_replay_tape_t JSON serialization
│   ├── output.h                 # sio_output_t & sio_output_sink_fn
│   ├── rule.h                   # sio_proposal_t, input/dependent rule descriptors, invariants
│   ├── config.h                 # sio_world_config_t & sio_rule_registry_t (JSON dynamic config)
│   ├── engine.h                 # sio_engine_t (8-step atomic evolution & deterministic replay)
│   ├── static_world.h           # Zero-malloc double-buffered C struct kernel + uint64 bitmasks
│   └── persist.h                # Optional sio::persist adapter: checkpoints + CRC32 WAL + recovery primitives
├── src/
│   ├── internal.h
│   ├── value.c
│   ├── snapshot.c
│   ├── input.c
│   ├── output.c
│   ├── config.c
│   ├── engine.c
│   ├── static_world.c
│   └── persist.c                # Built into sio::persist, not into core sio::sio
├── examples/
│   ├── smart_light/             # Desired vs. actual physical state + failure feedback + replay
│   ├── multi_world_timer/       # Multi-world Output->Input composition + explicit timer retries
│   └── epoll_gateway/           # Real Linux epoll + timerfd + socketpair zero-malloc shell
├── bench/
│   └── bench_sio.c              # Reproducible lookup / evolve / serialize / parse microbenchmarks
├── fuzz/
│   ├── fuzz_serialization.c     # libFuzzer round-trip harness for all JSON surfaces
│   └── corpus/                  # Seed documents for deterministic fuzz smoke runs
└── tests/
    ├── consumer/                # Installed-package find_package() smoke consumer
    └── test_sio.c               # 26 CTest suites (callbacks, concurrency churn, random properties, WAL recovery, static world & TSan)
```

---

## Build, Test & Install (Linux / CMake / C11)

Prerequisites: CMake >= 3.20 and a C11 compiler with POSIX Threads (`Threads::Threads`) + `<stdatomic.h>` support (`gcc 13.3` / `clang`).

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

`sio::sio` is the core kernel. To use WAL/checkpoint APIs, also link the
persistence adapter:

```cmake
target_link_libraries(my_app PRIVATE sio::sio sio::persist)
```

Install and consume via CMake `find_package(sio CONFIG REQUIRED)`:

```bash
cmake --install build --prefix /usr/local
```

### Run the Example Applications

```bash
./build/sio_smart_light
./build/sio_smart_light --interactive
./build/sio_multi_world_timer
./build/sio_epoll_gateway
```

### Durability, Typed JSON & Callback Lifetimes (v0.8)

Everything in this section that mentions WAL/checkpoints belongs to the optional
`sio::persist` adapter; the core `sio::sio` library exposes only the transition
kernel, snapshots, config, and static world.

- **Exact values on the wire**: snapshot/input/output/replay JSON uses schema v2.
  Numeric scalars are typed envelopes (`{"$type":"i64","$value":"..."}` and
  `{"$type":"f64","$value":"<16 hex IEEE-754 bits>"}`), so `SIO_VAL_INT`,
  `SIO_VAL_DOUBLE`, the sign of zero, NaN payloads and the full `uint64_t` snapshot
  version round-trip exactly. Legacy v1 documents are still accepted for reading;
  their plain JSON numbers follow the old numeric inference rules. Declarative
  config JSON keeps accepting plain numbers and can also use typed envelopes.
- **WAL + checkpoint watermark**: WAL frames (`SIOW` v3) carry a WAL generation id
  and a monotonic sequence number. In a checkpoint+WAL workflow, save checkpoints
  with `sio_persist_save_checkpoint(path, snapshot, wal, &err)`; the watermark
  (generation + last sequence reflected in the snapshot) prevents recovery from
  replaying non-idempotent inputs twice. `sio_wal_truncate()` starts a new WAL
  generation after a durable checkpoint. A torn final WAL record is repaired by
  truncation during recovery/open; a WAL input that does not commit aborts
  recovery instead of being silently counted as recovered. v3 CRC32 covers the
  whole frame header (sequence, generation, length) plus payload, so a bit flip
  in `wal_id` can no longer look like a new generation and duplicate replay.
  Legacy v2 frames remain readable and can be followed by v3 appends; v0.1 WAL
  files are not supported.
- **Config identity belongs to the caller**: checkpoints, WAL and replay tapes
  store state/inputs, not rule identity. If a checkpoint/WAL/tape may be loaded
  with a different configuration, the outer layer must pin a config version or
  fingerprint (for example a hash of the JSON config file or plugin manifest)
  and verify it before calling recover/replay. The core no longer computes
  config digests or embeds config identity in tapes.
- **Persistence primitives are explicitly single-writer**: `sio_persist_*` and
  `sio_wal_*` do no internal locking. The caller serializes evolve, WAL append
  and checkpoint capture (for example on one owner thread) and passes the
  matching snapshot explicitly.
- **Callback ownership**: the call that removes an output sink waits for that
  subscription's in-flight callback from another thread, and a sink may remove
  itself in its own callback; no later output in that dispatch observes the
  removed sink. Concurrent duplicate removal of the same id must be serialized
  by one owner. `user_data` with a
  `destroy_user_data` hook must also provide `clone_user_data` (or neither hook
  for a borrowed pointer).
- **Static world snapshot lifetime**: the zero-malloc world retains only two
  generations. A borrowed snapshot pointer is valid through the first subsequent
  successful commit and is overwritten by the second; copy it if it must live
  longer.
- **Static world stack footprint**: `sio_static_world_evolve()` uses a workspace
  on the caller's stack (about 17 KB at default limits). Embedded callers can
  supply caller-owned memory to `sio_static_world_evolve_with_scratch()` and
  query the required size/alignment with `sio_static_world_scratch_size()`.
- **Fuzzing**: `-DSIO_BUILD_FUZZERS=ON -DSIO_BUILD_TESTS=OFF -DSIO_BUILD_EXAMPLES=OFF` (Clang) builds the libFuzzer harness
  `sio_fuzz_serialization`, which round-trips accepted snapshot/input/output/
  tape documents and parses config JSON under persistent ASan/UBSan. CI runs a
  deterministic 20k-input smoke pass over the checked-in seed corpus.
- **Synchronous callback semantics**: per engine, `evolve_mutex` is held from
  rule evaluation through snapshot commit and output dispatch. A sink therefore
  observes exactly the snapshot its output belongs to, and no later
  evolution/reconfiguration can interleave. Read-only queries are safe from
  callbacks; any mutating/re-entrant call from a rule, invariant or sink fails
  fast with `SIO_ERR_REENTRANT`. Removing a sink waits for its in-flight
  callback from another thread; self-removal is allowed.
- **Config mutation**: `sio_engine_reconfigure()` clones and validates the
  candidate outside `evolve_mutex` and publishes snapshot+config atomically.
  Direct rule add/remove/enable and conflict-policy edits stay simple and
  serialized under `evolve_mutex` (no optimistic retry machinery).
  `concurrent_sink_lifecycle` still exercises blocking cross-thread sink
  removal, add/remove/free churn, concurrent rule additions and
  reconfigure+evolve under TSan.

### Reproducible Microbenchmarks

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DSIO_BUILD_EXAMPLES=OFF -DSIO_BUILD_TESTS=OFF -DSIO_BUILD_BENCHMARKS=ON
cmake --build build-bench -j$(nproc)
./build-bench/sio_bench --quick
```

The benchmark reports single-threaded snapshot lookup (allocation-free sharded
bsearch), one-rule evolution (including atomic snapshot creation and result
teardown), snapshot serialization and parsing. CI runs the `--quick` mode on
`gcc-release` for smoke coverage; numbers are machine-dependent.

---

## Smart Light World Walkthrough

Initial snapshot (`v0`):

- `switch.on = false`
- `light.desired_on = false`
- `light.actual_on = false`

1. Input `user.switch.toggle`:
   - `user_toggle_switch` flips `switch.on = true`.
   - `sync_light_desired` propagates `switch.on -> light.desired_on = true`.
   - `emit_light_command` emits `device.command.turn_on`.
   - Committed snapshot (`v1`): `switch.on = true`, `light.desired_on = true`, `light.actual_on = false`. Physical command emission does **not** assume physical success.
2. Input `device.feedback.failure` (`reason: "relay_timeout"`):
   - `light.actual_on` remains `false`, `light.last_error = "relay_timeout"`, and `device.alert.command_failed` is emitted.
3. Input `device.feedback.success`:
   - `light.actual_on` converges to `true` and `light.last_error` is cleared.

---

## Minimal Public C11 API Example

```c
#include "sio/engine.h"

static void on_toggle(const sio_snapshot_view_t *v, const sio_input_t *in, sio_proposal_t *p, void *ud) {
    (void)in; (void)ud;
    sio_proposal_set_bool(p, "switch.on", !sio_value_as_bool(sio_view_find(v, "switch.on"), false));
}

static void on_switch_changed(const sio_snapshot_view_t *v, sio_proposal_t *p, void *ud) {
    (void)ud;
    sio_proposal_set_bool(p, "light.desired_on", sio_value_as_bool(sio_view_find(v, "switch.on"), false));
}
```

For design details, ownership conventions, assumptions, trade-offs, plugin strategy, and scalability notes, see [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md).

---

## Roadmap (`v0.8+`)

- **Dynamic C Plugin Loader**: `dlopen`/`dlsym` ABI boundary integrated with `sio_rule_registry_t` and plugin hash pinning in `sio_replay_tape_t`.
- **Fuzzing & Static Analysis**: `libFuzzer` harnesses for JSON parsers, WAL recovery, and evolution sequences.
- **Schema Codegen**: Generate `sio_static_schema_t` descriptors and typed C getters directly from YAML/JSON world schemas.
