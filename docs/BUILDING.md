# Building, Packaging & Host Verification

## Quick Makefile Targets

Run these commands on **`[HOST]` (Terminal 2)** after sourcing your QNX SDP 8.0 environment (`bash` on Linux: `. ~/qnx800/qnxsdp-env.sh`; `cmd.exe` on Windows: `call C:\qnx800\qnxsdp-env.bat`). If targeting a QEMU VM, keep the VM running in **Terminal 1**.

| Command | Output / Purpose |
|---|---|
| `make host` | Host-portable `core/*.o` + `build/host/standin_host` |
| `make test-host` | Section 4.6(i) check + 6 ASan/UBSan C tests + 3 Python tests |
| `make qnx` | Cross-compiles QNX binaries (`QNX_ARCH=x86_64` default, or `QNX_ARCH=aarch64le`) |
| `make secpol` | Compiles `secpol/standin.pol` → `build/qnx/standin_secpol.bin` |
| `make deploy QNX_IP=<addr>` | Uploads QNX binaries, sample trace, scripts, and `faults/*.yaml` to `/tmp/` |
| `make demo QNX_IP=<addr>` | Deploys and runs the 1-command Steps 1–4 quickstart (`tests/quickstart.sh`) |
| `make install DESTDIR=... PREFIX=/usr` | Installs `standin_host`, headers (`include/*.h`, `core/*.h`), `faults/`, `man/`, `completions/` |

---

## CMake + CTest + CPack (Host)

```sh
cmake -B build/cmake -G Ninja \
  -DSTANDIN_ENABLE_SANITIZERS=ON \
  -DCMAKE_C_FLAGS="-Wpedantic"
cmake --build build/cmake
ctest --test-dir build/cmake --output-on-failure

# Staged install (includes libstandin_core.a, standin.pc, CMake config package, man pages, completions)
cmake --install build/cmake --prefix build/stage

# Release tarball
cpack --config build/cmake/CPackConfig.cmake -B build/cpack
```

---

## CMake Cross-Compilation for QNX SDP 8.0

```sh
. ~/qnx800/qnxsdp-env.sh

# x86_64 (default):
cmake -B build/cmake-qnx -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake
cmake --build build/cmake-qnx

# aarch64le:
cmake -B build/cmake-qnx-arm -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake -DQNX_ARCH=aarch64le
cmake --build build/cmake-qnx-arm
```

---

## Downstream C/C++ Consumer (`find_package` or `pkg-config`)

All public and `core/` headers include `extern "C"` guards for C++17+ projects:

```cmake
cmake_minimum_required(VERSION 3.16)
project(consumer LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
find_package(standin REQUIRED)
add_executable(app main.cpp)
target_link_libraries(app PRIVATE standin::standin_core)
```

Or via `pkg-config`:

```sh
PKG_CONFIG_PATH=build/stage/lib64/pkgconfig pkg-config --cflags --libs standin
```

---

## libFuzzer Smoke Harnesses (`tests/fuzz/`)

```sh
mkdir -p build/fuzz
for src in tests/fuzz/fuzz_fault_cfg.c tests/fuzz/fuzz_trace.c tests/fuzz/fuzz_report_stats.c; do
  name=$(basename "${src}" .c)
  clang -std=c11 -Wall -Wextra -Werror -O1 -g \
    -fsanitize=fuzzer,address,undefined -Iinclude -Icore \
    "${src}" core/*.c -o "build/fuzz/${name}"
  "build/fuzz/${name}" -max_total_time=10
done
```
