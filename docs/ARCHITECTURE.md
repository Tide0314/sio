# SIO Architecture Documentation (Pure C11 v0.1)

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
8. **Publish `sio_output_t`s**: Pre-copied sinks are invoked under a `_Thread_local` re-entrancy guard strictly **after** Step 7 so sinks calling `sio_engine_snapshot()` observe `S_next` safely while synchronous `sio_engine_evolve()` / `reconfigure()` re-entry fails fast with `SIO_ERR_REENTRANT` rather than deadlocking.

If any step in 2–6 fails (including allocation failure inside `sio_proposal_*`), `published_snapshot` stays unchanged and zero outputs are published.

### 2.3 Acyclic Dependency Graph & Cycle Rejection

- `compile_world_config()` enforces unique rule/invariant IDs, rejects self-loops (`depends_on ∩ writes != ∅`), builds directed key-mediated edges across dependent rules, and performs Kahn's topological sort with deterministic lexicographic ID tie-breaking.
- Cycles are rejected with `SIO_ERR_CYCLE_DETECTED` and an explicit DFS cycle path (`A -> B -> A`), leaving any prior live configuration intact.

### 2.4 Dynamic Configuration & Deterministic Replay

- **JSON Dynamic Configuration (`src/config.c`)**: Parsed via `cJSON` (`sio_world_config_from_json_string`), supporting declarative rules (`on_input`, `depends_on`, `writes`, `when`, `actions`, `emit`), JSON invariants, and custom C rule factories registered in `sio_rule_registry_t` with `clone_user_data` / `destroy_user_data` hooks.
- **Deterministic Replay (`sio_engine_replay`, `sio_engine_replay_tape`)**: Retains `compiled_world` and executes an isolated simulation over `sio_replay_tape_t` without modifying live state or firing physical `sio_output_sink_fn` callbacks.

### 2.5 Zero-Malloc Static Struct Mode (`include/sio/static_world.h`, `src/static_world.c`)

- Complements the dynamic key-value engine for hard-real-time / embedded targets (`64MB` MCUs / 7×24 gateway daemons).
- Operates directly on caller-provided native C `struct` buffers (two alternating snapshot buffers + one scratch staging buffer) with **zero dynamic memory allocation** in `init`, `evolve`, or `replay`.
- Replaces string-key sets with `uint64_t` bitmasks (`1ULL << field_id` across up to 64 fields), preserving Kahn DAG cycle rejection, conflict detection, invariant checks, atomic double-buffer publish, and re-entrancy guards.

### 2.6 Crash-Safe Checkpoint & WAL Recovery (`include/sio/persist.h`, `src/persist.c`)

- **Atomic Snapshot Checkpoints**: Writes CRC32-framed `SIOC` records to `<path>.tmp`, `fsync()`s the file, atomically `rename()`s onto `<path>`, and `fsync()`s the parent directory.
- **Input WAL**: Appends CRC32-framed `SIOW` input records with optional `fsync()`. During `sio_persist_recover_engine()`, an incomplete trailing record caused by mid-write power loss is safely ignored while mid-file corruption is rejected explicitly.

---

## 3. Important Assumptions and Trade-offs (C11 v0.1)

| Topic | Decision in C11 v0.1 | Trade-off / Rationale |
|---|---|---|
| Dynamic vs static schema | String-keyed sharded maps + `cJSON` | Maximizes v0.1 flexibility (dynamic config, arbitrary replay tapes); for hard real-time embedded targets (e.g., 1ms MCU/V4 loops), keys can be replaced by compile-time enum IDs + double-buffered flat `struct` snapshots with zero `malloc`. |
| Number precision in JSON | `cJSON` stores JSON numbers as IEEE-754 `double` | Integers within `±2^53` round-trip bit-exactly as `SIO_VAL_INT`; 64-bit integers beyond `2^53` should be encoded as strings if exact JSON round-trip is needed. |
| Concurrency primitives | `pthread_mutex_t` (`Threads::Threads`), C11 `<stdatomic.h>` & `_Thread_local` | Portable on Linux with full ThreadSanitizer happens-before instrumentation. |
| Memory ownership | Explicit `*_free` / `*_destroy` / `sio_snapshot_release` | Verified leak-free across all 11 test suites with AddressSanitizer + LeakSanitizer + UndefinedBehaviorSanitizer. |
| Conflict & cycle policy | Fail-fast atomic abort + static cycle rejection | Preserves pure determinism; temporal feedback loops cross physical time via subsequent `sio_input_t` stimuli. |

---

## 4. Dynamic Plugin Loading Path (Future v0.2+)

Because rules in C11 SIO are already pure C function pointers with explicit `void *user_data` and `clone`/`destroy` hooks (no C++ ABI or exceptions!), Linux `.so` dynamic plugin loading is actually **much simpler** than in C++:

1. Define a versioned `sio_plugin_register(sio_rule_registry_t *reg, const sio_host_api_t *api)` symbol loaded via `dlopen`/`dlsym`.
2. Record `{plugin_id, version, sha256}` in `sio_world_config_t` / `sio_replay_tape_t` to guarantee deterministic replay matches exact rule code.
3. Build candidate `sio_world_config_t`, run `sio_engine_reconfigure()` (validates DAG atomically), and keep old `.so` handles open until active `compiled_world` refcounts drop to zero.

---

## 5. Scalability Outlook

- **Vertical**: Prefix-sharded copy-on-write snapshots + incremental `dirty_keys` DAG evaluation bound per-input work to affected domains/rules; replacing string maps with Schema-compiled flat C structs pushes single-step latency into the sub-microsecond range.
- **Horizontal / Multi-World**: Independent logical worlds run safely on separate worker threads or processes, communicating solely through `sio_output_t -> router -> sio_input_t` with zero shared mutable state.
