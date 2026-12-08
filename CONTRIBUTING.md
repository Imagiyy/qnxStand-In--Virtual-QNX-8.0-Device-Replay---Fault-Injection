# Contributing to Stand-In

Thank you for contributing to Stand-In!

## Compliance Rules

- **QNX Non-Commercial License Section 4.6(i):** This project reports functional test results only. Never add performance measurements, throughput/latency numbers, or benchmark claims anywhere in code, reports, tests, or documentation. Run `make section8-check` before submitting.
- **Portable core:** Keep `core/` and `include/` pure C11 (`-Wall -Wextra -Werror -Wpedantic`) with zero QNX headers and `extern "C"` guards for C++ compatibility.

## Local Verification

```sh
# Host build, Section 4.6(i) check, ASan/UBSan C tests, Python tests
make test-host

# CMake + CTest + C++ header check
cmake -B build/cmake -G Ninja -DSTANDIN_ENABLE_SANITIZERS=ON -DCMAKE_C_FLAGS="-Wpedantic"
cmake --build build/cmake
ctest --test-dir build/cmake --output-on-failure

# QNX 8.0 SDP cross-build (source ~/qnx800/qnxsdp-env.sh first)
make qnx
make secpol
```

## Formatting & Style

- Follow `.clang-format` and `.editorconfig`.
- Prefer small single-purpose helpers and keep shared logic in `core/` or `qnx/` headers rather than duplicating code across binaries.

## Roadmap

Planned future capabilities (currently out of scope in `0.2.0`):
- **`ionotify` / `select` & `mmap` virtualization:** support shared-memory ring buffers and event-driven readiness notifications alongside message-passing reads/writes.
- **Full `DEVCTL` & `WRITE` fault coverage:** target verification for `delay`/`hang`/`corrupt`/`vanish` on `DEVCTL`, `errno`/`delay`/`corrupt` on `WRITE`, and `ioctl`/`devctl` structs with pointer marshaling helpers.
- **Block drivers & `io-sock`:** capture/replay for `io-blk` / network stacks beyond character and serial Resource Managers.
- **Deterministic timing playback:** trace-paced replay mode calibrated against recorded `t_delta_ns` gaps.
- **Self-hosted QNX 8.0 CI runner:** automated QEMU target execution inside pull-request pipelines alongside the Linux Host CI.

