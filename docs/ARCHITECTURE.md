# SIO Architecture Documentation (Pure C11 v0.6)

## 1. Fundamental Model

SIO (**Snapshot-Input-Output**) models software as a deterministic logical world evolving through discrete atomic transitions:

```text
(S_next, Outputs) = F(S_current, Input)
```

- **World Snapshot (`const sio_snapshot_t *`)**: Single authoritative, opaque, reference-counted, immutable representation of logical world state at version `k`.
- **World Input (`sio_input_t`)**: Pure-data external stimulus (`type` + sorted `sio_kv_map_t` payload + optional `source`).
- **World Output (`sio_output_t`)**: Pure-data external effect descriptor emitted only after `S_next` commits atomically.

Implementation mechanisms—`sio_engine_t`, rule descriptors, `sio_world_config_t`, `sio_rule_registry_t`—exist strictly to execute `F` without exposing polling loops or per-entity threads to business code.

---

## 2. Internal C11 Structure & Ownership Model

```text
                +---------------------------------------------------+
                |                    sio_engine_t                   |
                |                                                   |
 sio_input_t -> | 1. Retain immutable S_current                     |
                | 2-3. Evaluate InputRules -> proposal_ledger_t     |
                | 4. Topological DAG propagation (DependentRules)   |
                | 5. Conflict detection & Invariant checks          |
                | 6. Derive S_next (prefix-sharded CoW + refcount)  |
                | 7. Atomic publish: published_snapshot = S_next    |
                +------------------------+--------------------------+
                                         | (only if Step 7 succeeded)
                                         v
                | 8. Publish sio_output_t to registered OutputSinks |
                +---------------------------------------------------+
```

### 2.1 Opaque Reference-Counted Immutable Snapshots (`src/snapshot.c`)

- `sio_snapshot_t` is an incomplete opaque struct in `include/sio/snapshot.h`; public callers only receive `const sio_snapshot_t *` handles and cannot mutate fields directly.
- Internal storage uses `<stdatomic.h>` `atomic_size_t ref_count` (`sio_snapshot_retain` / `sio_snapshot_release`).
- State keys are partitioned by top-level dot prefix (`switch`, `light`, `diagnostics`, etc.) into reference-counted immutable `sio_shard_t` objects (`sio_kv_map_t` sorted lexicographically for `O(log K)` binary search and deterministic hashing/serialization).
- `sio_snapshot_derive()` clones **only** shards touched by `sio_snapshot_delta_t`; untouched shards are shared by retaining the existing `sio_shard_t *` pointer.
- `sio_snapshot_state_digest()` and `sio_snapshot_canonical_digest()` compute deterministic 128-bit FNV-1a hex fingerprints.

### 2.2 Eight-Step Evolution Semantics (`src/engine.c`)

For each `sio_engine_evolve(engine, input, &result)`:

1. **Read `S_current`**: Retain `published_snapshot` under `snapshot_mutex`.
2. **Evaluate applicable `InputRule`s**: Rules matching `input->type` (or `"*"`) run against read-only `sio_snapshot_view_t`.
3. **Collect proposed changes**: `sio_proposal_set*`, `sio_proposal_erase`, `sio_proposal_emit`, and `sio_proposal_fail` write into local `sio_proposal_t` and `proposal_ledger_t`; `S_current` is never touched.
4. **Propagate dependent changes**: Enabled `DependentRule`s execute in Kahn topological DAG order **only** if at least one key in `depends_on` is present in `dirty_keys` (changed relative to `S_current`).
5. **Detect conflicts & validate invariants**:
   - Under `SIO_CONFLICT_VALUE_MISMATCH` (default), distinct rules proposing incompatible operations/values for the same key abort evolution.
   - Under `SIO_CONFLICT_SINGLE_WRITER`, any two distinct rules writing the same key in one step abort evolution.
   - `DependentRule`s writing undeclared keys fail with `SIO_ERR_UNDECLARED_WRITE` so static cycle checks cannot be bypassed.
   - Registered `sio_invariant_check_fn` predicates validate the candidate `S_next` view.
6. **Produce consistent `S_next`**: Build minimal `sio_snapshot_delta_t` and derive `S_next` (`version + 1`).
7. **Atomically publish `S_next`**: Swap `published_snapshot` under `snapshot_mutex` and release the superseded reference.
8. **Publish `sio_output_t`s**: Retained sink subscriptions are invoked strictly **after** Step 7 while `evolve_mutex` is still held. The transition, its commit and its sink dispatch therefore remain one serialized unit: a sink observes exactly the snapshot its output belongs to and no later evolution/reconfiguration can interleave. Read-only queries and `replay()` use a separate short-lived config lock and remain callable from callbacks.

The `_Thread_local` activity guard now covers the entire evolution (rule/invariant evaluation through sink dispatch). Synchronous `sio_engine_evolve()` / config mutation / `reconfigure()` re-entry from any callback — including nested A→sink→B→sink→A or a rule calling back into its own engine — fails fast with `SIO_ERR_REENTRANT` rather than deadlocking. Removing a sink is synchronous with respect to an in-flight callback on another thread; a sink may remove itself from its own callback, after which no later output in that dispatch reaches it.

`sio_engine_reconfigure()` clones and validates (including cycle detection) the candidate config/DAG before acquiring `evolve_mutex`; only seeding/publication of the already-validated candidate is serialized. Snapshot and active compiled world are published together under `snapshot_mutex → config_mutex`. Direct rule add/remove/enable and conflict-policy edits stay intentionally simple: they clone/compile/install under `evolve_mutex` with no generation counter or retry loop. No callbacks run during a config edit.

If any step in 2–6 fails (including allocation failure inside `sio_proposal_*`), `published_snapshot` stays unchanged and zero outputs are published.

### 2.3 Acyclic Dependency Graph & Cycle Rejection

- `compile_world_config()` enforces unique rule/invariant IDs, rejects self-loops (`depends_on ∩ writes != ∅`), builds directed key-mediated edges across dependent rules, and performs Kahn's topological sort with deterministic lexicographic ID tie-breaking.
- Cycles are rejected with `SIO_ERR_CYCLE_DETECTED` and an explicit DFS cycle path (`A -> B -> A`), leaving any prior live configuration intact.

### 2.4 Dynamic Configuration & Deterministic Replay

- **JSON Dynamic Configuration (`src/config.c`)**: Parsed strictly via `cJSON` (`sio_world_config_from_json_string`), supporting declarative rules (`on_input`, `depends_on`, `writes`, `when`, `actions`, `emit`), JSON invariants, and custom C rule factories registered in `sio_rule_registry_t` with `clone_user_data` / `destroy_user_data` hooks. For non-NULL `user_data`, both hooks must be supplied together (owned) or both omitted (borrowed); a lone destroy hook is rejected and cloning never inherits a destroy hook without its clone hook. Integer `increment` validates finite exact int64 `by` at load and checks overflow during evaluation; non-boolean `enabled`, non-numeric order comparisons and malformed `payload_from_key` are rejected at load.
- **Deterministic Replay (`sio_engine_replay`, `sio_engine_replay_tape`)**: Retains `compiled_world` and executes an isolated simulation over `sio_replay_tape_t` without modifying live state or firing physical `sio_output_sink_fn` callbacks. `sio_replay_tape_bind_engine()` stores the current `sio_engine_config_digest` in the tape (JSON field `config_digest`); a bound tape is checked by `sio_engine_replay_tape()` and rejected with `SIO_ERR_CONFIG_MISMATCH` if the engine config changed. Legacy unbound tapes still replay with the old semantics.

### 2.5 Zero-Malloc Static Struct Mode (`include/sio/static_world.h`, `src/static_world.c`)

- Complements the dynamic key-value engine for hard-real-time / embedded targets (`64MB` MCUs / 7×24 gateway daemons).
- Operates directly on caller-provided native C `struct` buffers (two alternating snapshot buffers + one scratch staging buffer) with **zero dynamic memory allocation** in `init`, `evolve`, or `replay`.
- Replaces string-key sets with `uint64_t` bitmasks (`1ULL << field_id` across up to 64 fields), preserving Kahn DAG cycle rejection, conflict detection, invariant checks, atomic double-buffer publish, and re-entrancy guards.
- Init validates full-range buffer/field/version ranges without offset overflow, rejects overlapping fields/version or partially overlapping buffers, rejects rule masks that reference missing fields, and rejects NULL rule arrays with non-zero counts. The entire `evolve()` call — not only sink dispatch — is covered by the re-entrancy guard, and sink delivery stops immediately if a callback clears or replaces its sink/user_data.
- The init adjacency matrix is stored as 64 `uint64_t` bitmask rows (stack footprint reduced from ~5.8 KB to ~2.2 KB). `run_static_step` itself uses <0.5 KB; its staging arrays (~16 KB) live in a workspace. `sio_static_world_evolve()` places that workspace on the caller's stack for convenience; `sio_static_world_evolve_with_scratch()` accepts a caller-owned, suitably aligned buffer from `sio_static_world_scratch_size()` for small-stack targets. `sio_static_world_replay()` still uses a stack workspace (~20 KB peak) at default limits.
- **Snapshot lifetime**: only two committed generations are retained. A borrowed snapshot pointer from generation N remains valid through generation N+1 and is overwritten by generation N+2; callers who need to keep it longer must copy it. This is the explicit zero-malloc trade-off in [include/sio/static_world.h](../include/sio/static_world.h).

### 2.6 Optional Persistence Adapter: Crash-Safe Checkpoint & WAL Recovery (`include/sio/persist.h`, `src/persist.c`)

WAL, checkpoints and recovery are built as the separate `sio::persist` target;
the core `sio::sio` target does not compile `src/persist.c`. Applications that
need durability link `sio::sio sio::persist` explicitly. All checkpoint/recovery
contracts below apply to that adapter.

- **Atomic Snapshot Checkpoints**: Writes CRC32-framed `SIOC` records to a unique `mkstemp` temp file, `fsync()`s the file, atomically replaces `<path>` (`rename()` on POSIX, `MoveFileExA(REPLACE_EXISTING|WRITE_THROUGH)` on Windows), and propagates `fsync()` failures of the parent directory. `sio_persist_save_checkpoint(path, snap, wal)` additionally stores the WAL generation id and last reflected sequence (the watermark). `sio_persist_save_engine_checkpoint(path, engine, wal)` stores `sio_engine_config_digest(engine)` as well; recovery computes the supplied config's digest and fails with `SIO_ERR_CONFIG_MISMATCH` on drift before opening the WAL. The digest covers compiled policy, defaults, rule ids/enabled flags/triggers/declared writes/dependencies, invariant ids, and optional `sio_user_data_digest_fn` results. Declarative JSON rules/invariants supply built-in semantic digests (actions, conditions, emits, thresholds); custom C callbacks with opaque `user_data` must supply their own digest hook or external plugin hash.
- **Durable facade**: `sio_durable_world_t` owns a recovered engine plus opened WAL and serializes `evolve`, checkpoint and checkpoint+rotate under one mutex. This removes the manual single-writer orchestration risk for applications using the facade; raw `sio_persist_save_engine_checkpoint`/WAL calls remain single-writer by contract. If a WAL append fails after an in-memory commit, the facade is poisoned and the caller must reopen from checkpoint+WAL.
- **Input WAL (`SIOW` v3)**: Frames carry a 32-byte header with generation id, monotonic sequence, length and CRC32. v3 CRC covers the complete header (including `wal_id`/sequence/length, with the CRC field zeroed) plus payload; legacy v2 frames (payload-only CRC) remain readable and may be followed by v3 appends. Writes are staged as one buffer and a failed write/fsync poisons the handle and attempts rollback. During recovery or `sio_wal_open()`, a torn/corrupt trailing record is truncated back to the last complete frame and fsync'd, mid-file corruption is rejected, and recovery skips records at or below a matching checkpoint watermark. If the WAL belongs to a different generation (after `sio_wal_truncate()` following a durable checkpoint), it is replayed from sequence 1. Every non-skipped WAL input must commit during recovery; otherwise recovery fails with the engine's status instead of silently leaving the engine behind.
- **Snapshot digest determinism**: state hashing merges shards in global `strcmp` key order. For >64 shards the cursor table is heap-allocated; if that allocation fails, an allocation-free binary-search/selection fallback emits the exact same global order, so OOM cannot silently change the digest.
- **Integrity boundary**: CRC32, FNV-1a 128 and config digests detect accidental drift/corruption, not malicious tampering. Files exposed to an untrusted writer need an authenticated/MAC layer or external signature.
- **Typed JSON v2**: snapshot/input/output/replay JSON encodes numeric values as `{"$type":"i64"|"f64","$value":"..."}` (decimal string for int64, 16 hex digits of IEEE-754 bits for double) and versions as decimal strings. This preserves kinds and bit patterns exactly. v1 snapshot/input/output/replay documents remain readable for migration; v0.1 WAL frames are not accepted. Config JSON still uses plain JSON numbers for authoring and accepts typed envelopes for exact values.

---

## 3. Important Assumptions and Trade-offs (C11 v0.6)

| Topic | Decision in C11 v0.6 | Trade-off / Rationale |
|---|---|---|
| Dynamic vs static schema | String-keyed sharded maps + `cJSON` | Maximizes v0.1 flexibility (dynamic config, arbitrary replay tapes); for hard real-time embedded targets (e.g., 1ms MCU/V4 loops), keys can be replaced by compile-time enum IDs + double-buffered flat `struct` snapshots with zero `malloc`. |
| Number precision in JSON | v2 persisted scalars use typed i64/f64 envelopes | Exact int64, double bits, ±0 and NaN payloads round-trip; plain JSON numbers remain convenient for config authoring. cJSON's number printer is only used for config/interchange, never for persisted SIO values. |
| Concurrency primitives | `pthread_mutex_t` (`Threads::Threads`), C11 `<stdatomic.h>` & `_Thread_local` | Portable on Linux with full ThreadSanitizer happens-before instrumentation. |
| Memory ownership | Explicit `*_free` / `*_destroy` / `sio_snapshot_release`; owned `user_data` requires clone+destroy pair | 27 test suites, including deterministic randomized property tests, concurrent sink churn, concurrent config edits, WAL header corruption and durable facade recovery, run in CI under AddressSanitizer + LeakSanitizer + UndefinedBehaviorSanitizer and ThreadSanitizer. Hooks that are not paired are rejected; borrowed pointers are never destroyed by SIO. |
| Robustness validation | Deterministic randomized round-trip properties + libFuzzer parser/config harness | CI runs a 20k-input persistent-ASan/UBSan fuzz smoke against checked-in seeds, complementing example-driven unit tests. |
| Performance observability | Optional `sio_bench` microbenchmark (lookup, evolve, serialize, parse) | CI runs quick mode on gcc-release as a reproducible smoke; benchmark numbers are informational, not hard CI thresholds. |
| Core/adapter boundary | `sio::sio` is the transition kernel; WAL/checkpoint/durable facade live in separate `sio::persist` target | Persistence is opt-in at link time and cannot pull WAL/fsync/cJSON durability code into core-only consumers. |
| Conflict & cycle policy | Fail-fast atomic abort + static cycle rejection | Preserves pure determinism; temporal feedback loops cross physical time via subsequent `sio_input_t` stimuli. |

---

## 4. Dynamic Plugin Loading Path (Future v0.6+)

Because rules in C11 SIO are already pure C function pointers with explicit `void *user_data` and `clone`/`destroy` hooks (no C++ ABI or exceptions!), Linux `.so` dynamic plugin loading is actually **much simpler** than in C++:

1. Define a versioned `sio_plugin_register(sio_rule_registry_t *reg, const sio_host_api_t *api)` symbol loaded via `dlopen`/`dlsym`.
2. Record `{plugin_id, version, sha256}` in `sio_world_config_t` / `sio_replay_tape_t` to guarantee deterministic replay matches exact rule code.
3. Build candidate `sio_world_config_t`, run `sio_engine_reconfigure()` (validates DAG atomically), and keep old `.so` handles open until active `compiled_world` refcounts drop to zero.

---

## 5. Scalability Outlook

- **Vertical**: Prefix-sharded copy-on-write snapshots + incremental `dirty_keys` DAG evaluation bound per-input work to affected domains/rules; replacing string maps with Schema-compiled flat C structs pushes single-step latency into the sub-microsecond range.
- **Horizontal / Multi-World**: Independent logical worlds run safely on separate worker threads or processes, communicating solely through `sio_output_t -> router -> sio_input_t` with zero shared mutable state.
