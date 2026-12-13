# Stand-In (`v0.2.0`)

**Record a real QNX 8.0 driver, replay it with no hardware, inject faults, and gate your CI build.**

- **The Problem:** QNX device drivers and client stacks require physical hardware to test, and almost nobody tests driver hangs, silent byte corruption, or vanishing devices before release.
- **The Solution:** Stand-In attaches a virtual Resource Manager in front of any `/dev/...` driver, records every `open / read / write / devctl / close` call into a binary trace, and replays that device offline under YAML fault injection (`hang`, `delay`, `errno`, `corrupt`, `vanish`).
- **The Result:** Reproducible client resilience testing with clear CI exit codes (`0` PASS / `1` FAIL / `2` harness error), self-contained HTML/JSON timelines, JUnit XML reports, and post-run `pidin` deadlock verification.

[![Version](https://img.shields.io/badge/Version-0.2.0-blue.svg)](CHANGELOG.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![Target CI: 53/53 Linux](https://img.shields.io/badge/Target%20CI-53%2F53%20(Linux)-brightgreen.svg)](#step-3-run-the-full-53-case-ci-suite)
[![Host CI](https://img.shields.io/badge/Host%20CI-GitHub%20Actions-brightgreen.svg)](.github/workflows/ci.yml)

> **License Note (QNX Non-Commercial License, Section 4.6(i)):** Stand-In reports functional outcomes only (`PASS`/`FAIL`, sample counts, error codes, `pidin` state). Trace header timestamps (`wall_start_ns`, `t_delta_ns`) and `--timeout-s` / `delay_ms` / `recover_after_ms` values are metadata and configured parameters, never measured timings.

---

## See It in Action (Naive FAIL vs. Robust PASS)

Testing `demo_client` against `faults/hang_read3.yaml` (which parks the 3rd `read()` forever until client unblock or watchdog shutdown):

```text
# Naive client blocks until watchdog stops replay -> FAILS (exit 1):
$ /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
    --cmd "/tmp/demo_client --naive /dev/sensor0" --eof=error --report /tmp/verify_fail.html --timeout-s 2
standin replay: faults loaded (demo_hang_on_read_3, b4: all 5 fault classes active)
standin replay: mounted /dev/sensor0 (trace=/tmp/demo_trace.bin, sessions=1, mode=0660)
demo_client[naive]: read[2] failed errno=19 (No such device)
standin replay: shutdown requests_served=5 mismatches=0 faults=1 delays=0 unblocks=0 drained=1 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=FAIL scenario=demo_hang_on_read_3 client_exit=1 requests=5 mismatches=0 faults=1 unblocks=0 drained=1 pending_remaining=0 report=/tmp/verify_fail.html reason=watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0

# Robust client arms TimerTimeout, unblocks with EINTR, and retries -> PASSES (exit 0):
$ /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
    --cmd "/tmp/demo_client --robust /dev/sensor0" --eof=error --report /tmp/verify_pass.html --timeout-s 5
standin replay: faults loaded (demo_hang_on_read_3, b4: all 5 fault classes active)
standin replay: mounted /dev/sensor0 (trace=/tmp/demo_trace.bin, sessions=1, mode=0660)
demo_client[robust]: read[2] retry 1/8 errno=4 (Interrupted function call)
standin replay: shutdown requests_served=9 mismatches=0 faults=1 delays=0 unblocks=1 drained=0 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=PASS scenario=demo_hang_on_read_3 client_exit=0 requests=9 mismatches=0 faults=1 unblocks=1 drained=0 pending_remaining=0 report=/tmp/verify_pass.html
```

![Stand-In FAIL and PASS HTML Reports](docs/images/report_pass_fail.png)

---

## Architecture & How It Works

```text
Capture phase (target driver running):
  client ──▶ /dev/sensor_rec ──▶ [ standin record ] ──▶ /dev/sensor_real (or real driver)
                                        │
                                        ▼
                                   trace.bin  (SINTRC01 v1 / v2 CRC32C)

Replay & fault-injection phase (target driver stopped):
  client ──▶ /dev/sensor0 ─────▶ [ standin replay ] ◀── faults.yaml
                                        │
                                        ▼
                         verdict (exit 0/1/2) + HTML / JSON / JUnit XML
```

In QNX Neutrino, a **Resource Manager (`RM`)** is a user-space server handling POSIX calls over `MsgSend()` IPC; a **target driver** backs real or simulated hardware (such as `/dev/sensor_real` or `devc-ser8250`), while `standin replay` exposes a trace-backed **virtual device** with zero hardware. During capture, `standin record` logs operations into `SINTRC01` format ([docs/TRACE_FORMAT.md](docs/TRACE_FORMAT.md)). During replay, `core/matcher.c` binds each `open()` session sequentially, while fault injection uses non-blocking `_RESMGR_NOREPLY`, `CLOCK_MONOTONIC` `SIGEV_PULSE` timers, and `io_unblock` callbacks (`EINTR`/`ENODEV`). **Note:** replay follows the recorded call order; if your client changes its call sequence, replay reports mismatches and you re-record.

*(Also built: `standin_proxy`, the standalone forwarding-only Resource Manager baseline that `standin record` evolved from — use it when you want transparent forwarding without trace capture.)*

**Where to find the QNX connection in the code:** All QNX 8.0 native code lives under [qnx/](qnx/) (`resmgr_attach`/`resmgr_detach`, `iofunc_*`, `MsgReplyv`/`MsgError`, `SIGEV_PULSE`, `io_unblock`, `TimerTimeout`, `procmgr_ability`, `slog2`) and [secpol/standin.pol](secpol/standin.pol), while [core/](core/) stays portable C11. See the full function-level table in [docs/REFERENCE.md](docs/REFERENCE.md#qnx-api-map).

---

## Key Differentiators

- **Pure-C Output Contracts (`--expect-substr`, `--forbid-substr`, `--expect-golden`):** Catches clients that accept bit-flipped/zeroed/stale data and still exit `0`, failing CI with `CONTRACT_VIOLATION`.
- **Uncooperative `_NTO_CHF_UNBLOCK` Deadlock Testing (`ignore_unblock` + `--isolated`):** Reproduces unkillable QNX `REPLY`-blocked hangs ([faults/hang_uncoop_read3.yaml](faults/hang_uncoop_read3.yaml)); `standin test` stops `replay` first to drain parked `rcvid`s cleanly (`ENODEV`), and `demo_client --isolated` proves worker-process containment (`safety=SAFE_STATE`).
- **Stock QNX `devc-ser8250` Serial Fault Injection (`--serial`):** Records `OPEN`, `DEVCTL` (`tcgetattr`/`tcsetattr`/`stty`), `WRITE`, and `CLOSE` from a live spare serial port, kills `devc-ser8250`, and verifies `DEVCTL` `errno`, `WRITE` `hang`, and `WRITE` `vanish` recovery.

---

## Quickstart (3 Steps)

*Assumes you have booted a QNX 8.0 QEMU VM and set `TARGET_HOST`. First-time Linux/Windows VM & `secpol` setup lives in **[docs/SETUP.md](docs/SETUP.md)**.*

### Step 1: Clone and build on Linux (`bash`)

```sh
git clone https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git standin-qnx
cd standin-qnx
. ~/qnx800/qnxsdp-env.sh
make test-host qnx secpol
```

For CMake, CTest, CPack tarballs, `find_package(standin)`, `aarch64le`, `pkg-config`, and `make install`, see **[docs/BUILDING.md](docs/BUILDING.md)**.

### Step 2: Run the 1-command target demo (`make demo`)

Deploys QNX binaries, `sensor_session.bin`, `faults/*.yaml`, and [tests/quickstart.sh](tests/quickstart.sh), then runs Steps 1–4 end-to-end on your VM:

```sh
make demo QNX_IP="${TARGET_HOST}"
```

Expect `seq=0`..`seq=5` (`status=PASS`) from `/dev/sensor_real`, decoded `OPEN`/`READ`/`CLOSE` records from `standin dump`, `IDENTICAL` sample diff against offline `replay`, `naive_rc=1`, and `robust_rc=0`.

### Step 3: Run the full 53-case CI suite

Requires `./build/host/standin_host` (built in Step 1) and `python3` on Linux *(for Windows without WSL/Linux `standin_host`, see the QNX validator command in [docs/SETUP.md](docs/SETUP.md#option-2-windows-host-windows-1011-x86_64--local-port-forwarding))*:

```sh
./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/fault_synth.py --input /tmp/session.jsonl --trace tests/data/sensor_session.bin --out-dir /tmp/synth_faults
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"
ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"
```

Expected final summary line:

```text
=== CI SUMMARY: passed=53 failed=0 reports=/tmp/ci_reports ===
```

---

## Verification Matrix

`✅` = target-verified on QNX 8.0 QEMU VM · `impl.` = implemented in engine (not target-verified) · `n/a` = out of scope

| Operation / Target | `errno` | `delay` | `hang` | `corrupt` | `vanish` |
|---|---|---|---|---|---|
| **`READ`** (`sensor_real`) | ✅ | ✅ | ✅ *(coop + `ignore_unblock`)* | ✅ *(5 modes)* | ✅ *(+ `recover_after_ms`)* |
| **`DEVCTL`** (`sensor_real` & `devc-ser8250`) | ✅ | impl. | impl. | impl. | impl. |
| **`WRITE`** (`devc-ser8250`, `--serial`) | impl. | impl. | ✅ | n/a | ✅ *(+ `recover_after_ms`)* |
| **`OPEN`** | impl. | n/a | n/a | n/a | n/a |

**Explicit scope:** No `read()` was exercised on serial (`devc-ser8250` returns `0` for `DCMD_CHR_SERCTL`, but QEMU 16550A does not loop TX bytes back to RX).

### Tested Platforms

| Host OS | Pinned Toolchain / Emulator | Verified Scope |
|---|---|---|
| **Linux** (`Fedora 44 x86_64`) | QNX SDP 8.0 (`qcc 12.2.0`), QEMU `10.2.2`, `cmake 4.3` | Full host suite + multi-arch build (`x86_64`, `aarch64le`) + `53/53` QNX target CI + `secpol` |
| **Windows** (`10/11 x86_64`) | QNX SDP 8.0 (`cmd.exe`), QEMU for Windows | `make qnx`, `make secpol`, VM/SSH, `fault_synth.py` via QNX validator, `50/50` prior CI suite |

---

## Use It on Your Own QNX Driver

1. **Record:** `standin record --target /dev/your_driver --mount /dev/your_rec --crc --out /tmp/driver.bin &`, exercise your client, then `slay standin`.
2. **Discover `DEVCTL` opcodes & payload sizes:** Inspect the recorded sequence with `standin dump`:
   ```sh
   ./build/host/standin_host dump --trace /tmp/driver.bin
   # trace version=2 endian=1 records=...
   # #1 OPEN   ocb=1 arg=0x00002080 ret=0 err=0 in=0 out=0
   # #4 DEVCTL ocb=2 arg=0x80140502 ret=0 err=0 in=20 out=0
   ```
   *(If your driver uses `devctl` structs with embedded user-space pointers, see the pointer-marshaling limit in [docs/REFERENCE.md](docs/REFERENCE.md#scope--limitations).)*
3. **Author or synthesize faults:** Run `tools/fault_synth.py` (deterministic trace-aware rule synthesis; optional `--llm` mode is experimental and untested) or write a YAML spec targeting exact `op`/`dcmd`/`ocb` selectors:
   ```yaml
   scenario: "sensor_corrupt_and_vanish"   # Suite name in HTML/JSON/JUnit reports
   seed: 1                                 # Deterministic mask seed
   expect:                                 # CI verdict rules checked by standin test
     client_exit: nonzero
     max_mismatches: 0
     require_unblock: false
   rules:
     - match: { op: READ, occurrence: 1 }  # Fault 1: bit-flip payload byte 4
       action: corrupt
       mode: flip
       offset: 4
       mask: 0xFF
     - match: { op: READ, occurrence: 2 }  # Fault 2: detach mount and recover later
       action: vanish
       recover_after_ms: 500
   ```
4. **Gate CI with `--junit`:** Run `standin test --trace /tmp/driver.bin --faults spec.yaml --mount /dev/your_driver --cmd "/path/to/app /dev/your_driver" --forbid-substr "FATAL" --junit /tmp/junit.xml`.

---

## CI Integration

[.github/workflows/ci.yml](.github/workflows/ci.yml) runs **Host CI** (`gcc` & `clang` ASan/UBSan, CTest, CPack, `cppcheck`, `shellcheck`, `ruff`, `mypy`, `clang-tidy`, libFuzzer, `gcovr`) on GitHub-hosted Ubuntu runners. QNX **Target CI** runs on a booted QEMU VM or self-hosted runner with QNX SDP 8.0 (`exit 0` PASS, `1` test FAIL, `2` harness error). See **[docs/CI_EXAMPLE.md](docs/CI_EXAMPLE.md)** for a complete runnable script, self-hosted GitHub Actions workflow, and sample JUnit XML output.

---

## Roadmap

- `ionotify` / `select` readiness and `mmap` shared-memory virtualization
- Target verification for `DEVCTL` (`delay`, `hang`, `corrupt`, `vanish`) and `WRITE` (`errno`, `delay`)
- Block drivers (`io-blk`) and `io-sock` capture/replay
- Deterministic trace-paced timing playback (`t_delta_ns`)
- Automated QNX 8.0 QEMU runner workflow for PR target gating

---

## More Documentation

- **[codelab/TUTORIAL.md](codelab/TUTORIAL.md)** — Guided 11-step codelab with learning goals & checkpoints
- **[docs/SETUP.md](docs/SETUP.md)** — Linux/Windows VM build, networking, and runtime `secpol` isolation
- **[docs/BUILDING.md](docs/BUILDING.md)** — CMake, CTest, CPack, `find_package(standin)`, `pkg-config`, and fuzzers
- **[docs/TRACE_FORMAT.md](docs/TRACE_FORMAT.md)** — Binary `SINTRC01` (`v1`/`v2` CRC32C) specification
- **[docs/REFERENCE.md](docs/REFERENCE.md)** — Terminology, full CLI tables, API map, scope, and FAQ ("Why Not X?")
- **[docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md)** — Fixes for clone paste errors, QEMU `io-sock`, Windows flags, and `secpol`
- **[docs/CI_EXAMPLE.md](docs/CI_EXAMPLE.md)** — Runnable CI script, self-hosted GitHub workflow, and JUnit XML sample
- **[CONTRIBUTING.md](CONTRIBUTING.md)** · **[CHANGELOG.md](CHANGELOG.md)** · **[SECURITY.md](SECURITY.md)** · **[LICENSE](LICENSE)**
