# Contributing to SIO

Thank you for exploring **SIO (Snapshot-Input-Output)**!

## Architectural Guardrails

Before submitting pull requests, please ensure your changes preserve the core SIO model:

1. **Three-Element Purity**: Keep `WorldSnapshot`, `WorldInput`, and `WorldOutput` as the only fundamental public abstractions.
2. **Immutable Snapshots**: Published `sio_snapshot_t` handles must remain strictly immutable (`const sio_snapshot_t *`).
3. **No Hidden Mutable State or Direct I/O in Rules**: Rules must derive proposals strictly from `sio_snapshot_view_t` and `sio_input_t`.
4. **C11 Cleanliness**: All library, example, and test code must build cleanly under `-std=c11 -Wall -Wextra -Wpedantic -Werror` on Linux (GCC and Clang) and pass ASan/UBSan/LSan and TSan suites.

## Local Verification

```bash
# Release build & tests
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure

# ASan + UBSan + LSan
cmake -S . -B build-asan -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake --build build-asan -j$(nproc)
ctest --test-dir build-asan --output-on-failure

# ThreadSanitizer (setarch -R avoids Ubuntu 24.04 high-entropy ASLR mapping conflict)
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer"
cmake --build build-tsan -j$(nproc)
setarch x86_64 -R ctest --test-dir build-tsan --output-on-failure
```
