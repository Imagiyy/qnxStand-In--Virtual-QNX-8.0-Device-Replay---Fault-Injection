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
