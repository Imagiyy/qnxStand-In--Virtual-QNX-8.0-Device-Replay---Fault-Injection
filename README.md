# Stand-In

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![QNX 8.0](https://img.shields.io/badge/Target-QNX%20SDP%208.0%20(x86__64%20%7C%20aarch64le)-006699.svg)](docs/SETUP.md)
[![Target CI](https://img.shields.io/badge/Target%20CI-53%2F53%20passing-brightgreen.svg)](#verification-matrix)
[![Host CI](https://img.shields.io/badge/Host%20CI-ASan%2FUBSan%20%2B%20CTest-brightgreen.svg)](.github/workflows/ci.yml)

**Record a real QNX 8.0 driver, replay it with no hardware, inject faults, and gate your CI build.**

- **The Problem:** QNX device drivers and client stacks usually require physical target hardware to test — and almost nobody systematically tests hung `MsgSend()` calls, corrupted bytes, or disappearing drivers before release.
- **The Solution:** Stand-In attaches a virtual Resource Manager in front of any `/dev/...` driver, captures every `open / read / write / devctl / close` into a portable binary trace, and replays that device offline under deterministic fault injection (`hang`, `delay`, `errno`, `corrupt`, `vanish`).
- **The Result:** Reproducible client resilience testing on a QNX 8.0 target VM or hardware, with clear exit codes (`0` PASS / `1` FAIL / `2` harness error), HTML/JSON timelines, JUnit XML CI reports, and post-run `pidin` deadlock verification.

> **License Note (QNX Non-Commercial License, Section 4.6(i)):** This project reports functional test outcomes only (`PASS`/`FAIL`, sample counts, error codes, `pidin` cleanliness). Trace record timestamps (`wall_start_ns`, `t_delta_ns`) and `--timeout-s` / `delay_ms` / `recover_after_ms` values are metadata and configured fault or watchdog parameters, never measured performance benchmarks.

---

## See It in Action (Naive FAIL vs. Robust PASS)

Against `faults/hang_read3.yaml` (which parks the 3rd `read()` forever until client unblock or watchdog drain), `standin test` runs your client binary untouched and catches broken error handling immediately:

```text
# 1. Naive client blocks until watchdog stops replay -> FAILS (exit 1):
$ /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
    --cmd "/tmp/demo_client --naive /dev/sensor0" --eof=error --report /tmp/fail.html --timeout-s 2
demo_client[naive]: read[2] failed errno=19 (No such device)
standin replay: shutdown requests_served=5 mismatches=0 faults=1 delays=0 unblocks=0 drained=1 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=FAIL scenario=demo_hang_on_read_3 client_exit=1 requests=5 mismatches=0 faults=1 unblocks=0 drained=1 pending_remaining=0 report=/tmp/fail.html reason=watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0

# 2. Robust client arms TimerTimeout, unblocks with EINTR, and retries -> PASSES (exit 0):
$ /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
    --cmd "/tmp/demo_client --robust /dev/sensor0" --eof=error --report /tmp/pass.html --timeout-s 5
demo_client[robust]: read[2] retry 1/8 errno=4 (Interrupted function call)
standin replay: shutdown requests_served=9 mismatches=0 faults=1 delays=0 unblocks=1 drained=0 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=PASS scenario=demo_hang_on_read_3 client_exit=0 requests=9 mismatches=0 faults=1 unblocks=1 drained=0 pending_remaining=0 report=/tmp/pass.html
```

Each run writes a self-contained HTML banner/timeline report (`PASS`/`FAIL`, client exit reason, request events, fault badges, and `pidin`-verified state), plus optional machine-readable `--json` and `--junit` XML.

---

## Architecture

```text
Capture phase (real driver present):
  client ──▶ /dev/sensor_rec ──▶ [ standin record ] ──▶ /dev/sensor_real (or hardware RM)
                                        │
                                        ▼
                                   trace.bin  (v1 plain / v2 CRC32C)

Replay & fault-injection phase (real driver removed):
  client ──▶ /dev/sensor0 ─────▶ [ standin replay ] ◀── faults.yaml
                                        │
                                        ▼
                         verdict (exit 0/1/2) + HTML / JSON / JUnit XML
```

*(Note: `standin_proxy` is also built as the standalone forwarding-only Resource Manager prototype that `standin record` was built upon; it forwards I/O without writing a trace.)*

---

## Key Differentiators

### 1. Pure-C Output Contracts (`--expect-substr`, `--forbid-substr`, `--expect-golden`)
A client that silently prints corrupted or stale data and still exits `0` must not pass CI. `standin test` captures client stdout to a bounded file (`1 MiB` max; overflow fails cleanly) and evaluates up to 8 substring assertions or byte-for-byte `--expect-golden` diffs, reporting `CONTRACT_VIOLATION: <rule>`:

```sh
# Naive client exits 0 on bit-flipped data -> caught and FAILED (exit 1):
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/corrupt_flip.yaml \
  --cmd "/tmp/demo_client --naive /dev/sensor0" \
  --forbid-substr "ch0=-" --eof=error --report /tmp/flip_naive.html

# Guarded client validates bounds/seq and prints safety=REJECT_CORRUPT -> PASS (exit 0):
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/corrupt_flip.yaml \
  --cmd "/tmp/demo_client --guard-validate /dev/sensor0" \
  --expect-substr "safety=REJECT_CORRUPT" --forbid-substr "ch0=-" \
  --eof=error --report /tmp/flip_guarded.html
```

### 2. Uncooperative `_NTO_CHF_UNBLOCK` Deadlock Testing (`ignore_unblock` + `--isolated`)
On QNX Neutrino, a thread `REPLY`-blocked on a server ignoring `_PULSE_CODE_UNBLOCK` remains wedged even after `exit()` or `SIGKILL`.
- `ignore_unblock: true` ([faults/hang_uncoop_read3.yaml](faults/hang_uncoop_read3.yaml)) keeps the request parked without honoring unblock pulses and logs `"unblock ignored"` in HTML/JSON reports.
- `standin test` handles watchdog timeouts safely by shutting down `standin replay` **first** so parked `rcvid`s drain cleanly with `MsgError(rcvid, ENODEV)` before reaping the client.
- `demo_client --isolated` demonstrates surviving an uncooperative server by isolating blocking I/O in a worker process (`safety=SAFE_STATE`).

### 3. Stock QNX Serial Driver Fault Injection (`devc-ser8250 --serial`)
Captures `OPEN`, `DEVCTL` (`tcgetattr`/`tcsetattr`/`stty`), `WRITE`, and `CLOSE` from a live spare `devc-ser8250` instance (`/dev/ser2` or `/dev/ser3`), kills the real serial driver, and tests `DEVCTL` `errno`, `WRITE` cooperative `hang`, and `WRITE` `vanish` + recovery (`serial_devctl_errno.yaml`, `serial_write_hang.yaml`, `serial_vanish.yaml`) against `--serial --naive` (FAIL) vs. `--serial --robust` (`at-least-once` write retry, PASS).

---

## Tested Platforms

| Host OS | Pinned Toolchain / Emulator | Verified Scope |
|---|---|---|
| **Linux** (`Fedora 44 x86_64`) | QNX SDP 8.0 (`qcc 12.2.0`), QEMU `10.2.2`, `cmake 4.3` | Full host suite (`make test-host`, `ctest`, `cpack`, C++17 headers) + `x86_64` / `aarch64le` builds + `53/53` QNX target CI + `secpol` |
| **Windows** (`10/11 x86_64`, `cmd.exe`) | QNX SDP 8.0, QEMU for Windows | `make qnx`, `make secpol`, local VM boot/SSH, `fault_synth.py` via QNX validator, and `50/50` earlier target CI suite *(newest 3 `--version`/`--junit`/`--crc` checks verified on Linux; see [Troubleshooting](#troubleshooting) for QEMU `io-sock` note)* |

Full step-by-step OS, QEMU bridge/port-forwarding, and `secpol` setup lives in **[docs/SETUP.md](docs/SETUP.md)**. For the full interactive walkthrough, see **[codelab/TUTORIAL.md](codelab/TUTORIAL.md)**.

---

## Quickstart (3 Steps)

*Assumes you have booted a QNX 8.0 QEMU VM and set `TARGET_HOST` (see [docs/SETUP.md](docs/SETUP.md) if not).*

### Step 1: Clone and build on host (Linux `bash`)

*(Tip: use GitHub's "Copy URL" button when copying the repository address.)*

```sh
git clone https://github.com/Imagiyy/qnxStand-In--Virtual-QNX-8.0-Device-Replay---Fault-Injection.git standin-qnx
cd standin-qnx
. ~/qnx800/qnxsdp-env.sh
make test-host qnx secpol
```

Host tools and libraries also build via CMake (`cmake -B build/cmake -G Ninja && cmake --build build/cmake && ctest --test-dir build/cmake --output-on-failure`), support QNX cross-compilation (`-DCMAKE_TOOLCHAIN_FILE=cmake/qnx-sdp8.cmake [-DQNX_ARCH=aarch64le]`), CPack (`cpack --config build/cmake/CPackConfig.cmake`), downstream `find_package(standin)` / `standin.pc`, and staged installs (`make install DESTDIR=/tmp/stage PREFIX=/usr`).

### Step 2: Run the 1-command target quickstart (`make demo`)

`make demo` deploys the QNX binaries, `sensor_session.bin`, `faults/*.yaml`, and [tests/quickstart.sh](tests/quickstart.sh), then runs Steps 1–4 automatically on your VM:

```sh
make demo QNX_IP="${TARGET_HOST}"
```

**Expected output (Steps 1–4):**
- **Direct driver (`demo_client --naive /dev/sensor_real`):** prints 6 samples (`seq=0` through `seq=5`, e.g. `ch0=36 ch1=424 status=0x00000000`) and `status=PASS`.
- **`standin record` + `dump`:** saves `/tmp/quickstart_out/demo_trace.bin` and decodes `OPEN`, six `READ`s, and `CLOSE`.
- **Offline `replay` parity:** kills `sensor_real` (`No such file or directory`), replays offline via `/dev/sensor0`, diffs client samples, and prints `IDENTICAL`.
- **Fault test (`hang_read3.yaml`):** confirms `naive_rc=1 (expected 1)` (`verdict=FAIL`) and `robust_rc=0 (expected 0)` (`verdict=PASS`).

### Step 3: Run the full automated CI suite

Synthesize extra fault scenarios from the sample trace, deploy them, and run all 53 checks:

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

*(Note: `run_ci_suite.sh` also tests `standin --version`, `--junit` XML generation, and v2 `--crc` trace parity; earlier `50/50` runs precede those 3 additions.)*

---

## How It Works

Stand-In operates strictly at the QNX Neutrino Resource Manager IPC layer (zero kernel patches or simulated hardware interrupts). During `standin record`, a thread pool forwards incoming client `MsgSend()` operations (`OPEN`, `READ`, `WRITE`, `DEVCTL`, `CLOSE`) to the real driver while writing each request/response frame into a self-contained binary trace (`SINTRC01`, with optional per-record Castagnoli CRC32C in `v2` via `--crc`). During `standin replay`, a single-threaded dispatch loop binds each client `open()` to its recorded session in `core/matcher.c` and checks fault triggers from YAML; I/O handlers never block directly—`delay` and `hang` park `(rcvid, ocb, reply)` and return `_RESMGR_NOREPLY`, completing later via a `CLOCK_MONOTONIC` `SIGEV_PULSE` timer or client timeout (`io_unblock` -> `MsgError(rcvid, EINTR)`). Full byte-level layout: **[docs/TRACE_FORMAT.md](docs/TRACE_FORMAT.md)**.

### Example Fault Specification (`faults/corrupt_vanish.yaml`)

```yaml
scenario: "sensor_corrupt_and_vanish"   # Report suite name
seed: 1                                 # Seed for deterministic corruption masks
expect:                                 # CI verdict assertions evaluated by standin test
  client_exit: nonzero                  # Expected client process exit status (0 or nonzero)
  max_mismatches: 0                     # Fail if trace/client call order diverges
  require_unblock: false                # True when a hang test must trigger io_unblock
rules:
  - match: { op: READ, occurrence: 1 }  # Selector: 1st READ (also supports every: N, from/count, ocb:, dcmd:)
    action: corrupt                     # Fault action: flip | zero | overwrite | stale | truncate
    mode: flip
    offset: 4
    mask: 0xFF
  - match: { op: READ, occurrence: 2 }  # 2nd READ detaches mount (/dev/sensor0) and recovers after 500ms
    action: vanish
    recover_after_ms: 500
```

### Trace-Aware Synthesis (`tools/fault_synth.py`)

`tools/fault_synth.py` runs deterministic, rule-based synthesis (no AI) over JSONL output from `standin dump --json` and validates every candidate YAML via `check-faults` (`warnings=0`). An optional `--llm` mode is **experimental and untested** against a live LLM endpoint.

```sh
./build/host/standin_host dump --trace tests/data/sensor_session.bin | head -n 6
# trace version=1 endian=1 records=18 wall_start_ns=1796478529043998163
# #1 OPEN   ocb=1 dt_ns=0 arg=0x00002080 ret=0 err=0 in=0 out=0
# #2 CLOSE  ocb=1 dt_ns=1008445 arg=0x00000000 ret=0 err=0 in=0 out=0
# #3 OPEN   ocb=2 dt_ns=2292670 arg=0x00002002 ret=0 err=0 in=0 out=0
# #4 DEVCTL ocb=2 dt_ns=605657 arg=0x80140502 ret=0 err=0 in=20 out=0
```

---

## Use It on Your Own QNX Driver

1. **Interpose & record:** Start `standin record --target /dev/your_driver --mount /dev/your_rec --crc --out /tmp/your_trace.bin &` and run your real application against `/dev/your_rec` (`slay standin` on completion so the header closes cleanly).
2. **Validate the recording:** Stop your real hardware/driver and verify clean offline playback with `standin replay --trace /tmp/your_trace.bin --mount /dev/your_driver --eof=error -v`.
3. **Generate or author faults:** Synthesize starter faults with `tools/fault_synth.py` or write a custom YAML targeting `DEVCTL` commands (`0x...`), `READ` bytes, or `WRITE` calls.
4. **Gate with `standin test`:** Run `standin test --trace /tmp/your_trace.bin --faults your_fault.yaml --mount /dev/your_driver --cmd "/path/to/your_app /dev/your_driver" --forbid-substr "FATAL" --junit /tmp/junit.xml`.
5. **Check verdict & logs:** Inspect `/tmp/junit.xml` or `slog2info | grep standin` for mismatch diagnostics and `pidin` cleanliness.

---

## CI Integration & Exit Codes

A team pipeline typically boots a pre-built QNX QEMU image in Terminal/Stage 1, runs `make deploy`, executes `run_ci_suite.sh` or individual `standin test --junit <xml>` scenarios over SSH, and archives the JUnit XML and HTML reports as build artifacts.

Exit codes: **`0`** = PASS, **`1`** = test FAIL (client contract, exit mismatch, unblock unmet, or leaked rcvids), **`2`** = harness/CLI/YAML error.

```sh
# Shell / CI step gate (runs on Linux runner after booting target QEMU VM)
ssh "root@${TARGET_HOST}" "/tmp/standin test \
  --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd '/tmp/demo_client --robust /dev/sensor0' --eof=error \
  --report /tmp/ci_hang.html --junit /tmp/ci_hang.xml --timeout-s 5"
scp -O "root@${SCP_HOST}:/tmp/ci_hang.*" build/ci_artifacts/
```

Sample JUnit XML emitted by `--junit` on a failing run (`hang_read3.yaml` with `--naive`):

```xml
<?xml version="1.0" encoding="UTF-8"?>
<testsuites tests="1" failures="1" errors="0">
  <testsuite name="demo_hang_on_read_3" tests="1" failures="1" errors="0">
    <testcase classname="standin" name="demo_hang_on_read_3">
      <failure message="watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0" type="StandInFailure">...
client_exit: 1
mismatches: 0
unblocks: 0
drained: 1
faults_injected: 1</failure>
      <system-out>verdict=FAIL requests_served=5 mismatches=0 faults_injected=1 unblocks=0 drained=1 vanishes=0 recoveries=0</system-out>
    </testcase>
  </testsuite>
</testsuites>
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

*Explicit scope:* **No `read()` was exercised on serial** (`devc-ser8250`): `DCMD_CHR_SERCTL` loopback returns `0`, but QEMU's 16550A emulation does not loop TX bytes back to RX (`read()` timed out with `EINTR`). Other design limits: single-threaded replay (`standin record` uses a thread pool); `64 KiB` max transfer (`ENOSYS` for non-default `xtype`); replay matches per-session call order (does not reorder calls); requests rejected by `iofunc_*_verify` are unrecorded; `mmap`, `select`/`ionotify`, block drivers, `io-sock`, and `devctl()` structs with embedded pointers are out of scope.

---

## FAQ / Why Not X?

- **Why not `umockdev`?** `umockdev` interposes via Linux `LD_PRELOAD` and `sysfs`/`ioctl` hooks; it does not speak QNX Neutrino `MsgSend`/`MsgReply`/pulse IPC or work on QNX 8.0.
- **Why not custom QEMU or Renode device models?** Hand-writing virtual hardware register models for every board variant takes weeks and couples tests to register layouts. Stand-In records traffic from any working driver at the Resource Manager boundary in seconds.
- **Why not `LD_PRELOAD` / C++ mock wrappers?** Client-side mocks require recompiling or linking test stubs into your app and miss real kernel states such as `_NTO_CHF_UNBLOCK` `REPLY`-blocked deadlocks, fd invalidation (`EBADF`/`ENOENT`), and pathspace re-attachment (`resmgr_attach`). Stand-In tests your unmodified production binary against the real QNX kernel.
- **Why not `QSplintNX`?** `QSplintNX` filters malicious calls in front of a live driver; Stand-In captures benign driver sessions so you can shut the driver off and test client resilience offline.

---

## Project Docs, Codelab & Roadmap

- **[codelab/TUTORIAL.md](codelab/TUTORIAL.md):** Guided step-by-step codelab with learning goals, checkpoints, `fault_synth.py`, output contracts, uncooperative hangs, serial fault injection, and `secpol`.
- **[docs/SETUP.md](docs/SETUP.md):** Full Linux (`br0`) and Windows (`cmd.exe`) VM creation, networking, and runtime `secpol` isolation steps.
- **[docs/TRACE_FORMAT.md](docs/TRACE_FORMAT.md):** Binary `SINTRC01` (`v1`/`v2` CRC32C) header, record framing, and matcher specification.
- **[CONTRIBUTING.md](CONTRIBUTING.md):** Build checks, Section 4.6(i) compliance rules, and **Roadmap** (`ionotify`/`select`, `mmap`, block drivers, full `DEVCTL`/`WRITE` fault verification, trace-paced timing, and self-hosted QNX CI).
- **[CHANGELOG.md](CHANGELOG.md)** · **[SECURITY.md](SECURITY.md)**

---

## Reference

### CLI Commands

| Command | Purpose |
|---|---|
| `standin record --target T --mount M --out trace.bin [--crc] [--mode 0660] [--uid id] [--gid id]` | Proxy live driver and record (`--crc` writes v2 CRC32C) |
| `standin replay --trace trace.bin --mount M [--faults f.yaml] [--mode 0660] [--uid id] [--gid id]` | Mount virtual device offline with optional faults |
| `standin test --trace T --faults F --cmd "<client>" --report out.html [--json out.json] [--junit out.xml] [--timeout-s N]` | Execute client under watchdog, evaluate contracts, write reports |
| `standin dump --trace trace.bin [--json]` | Decode v1 or CRC-verified v2 trace |
| `standin_host dump\|check-faults ...` | Host utility (same trace dumper + YAML rule validator) |
| `standin --version` / `standin_host --version` | Print `0.2.0` (`-V`) |

All QNX commands and `standin_proxy` use `getopt_long()`, default virtual device nodes to `0660`, drop unneeded root abilities via `procmgr_ability()` after `resmgr_attach()`, and log key lifecycle events via `slog2`. Replay flags include `--eof=wrap|zero|error`, `--match=relaxed|strict`, `--extra-opens=reuse|enodev`, `--on-mismatch=default|enosys|einval`, `--mode`, `--uid`, `--gid`, `--check-faults`, `-v`, `-V` (`--timing` is accepted for compatibility and deprecated). See `man/standin.1`, `man/standin_host.1`, and `completions/`.

---

## Troubleshooting

| Symptom | Fix |
|---|---|
| `bash: syntax error near unexpected token '('` or `protocol '[https' is not supported` after `git clone` | URL was pasted as a Markdown link; keep only the plain `https://...` address (no `[ ]` or `( )`) |
| `This script can be sourced only from bash` (Linux) | Run `bash` + Enter first on your `[HOST]` terminal before sourcing `qnxsdp-env.sh` |
| `REPLY-blocked process detected in pidin` showing `io-sock` or `dhcpcd` (Windows QEMU) | Transient networking IPC snapshot under software emulation; updated `run_ci_suite.sh` filters `io-sock`, `dhcpcd`, and `io-usb-otg` when zero Stand-In processes remain |
| `slay: command not found` or `/tmp/sensor_real: No such file` | You ran a `[QNX]` command on your laptop; `ssh` into the VM first |
| `ssh` hangs / `No route to host` / `Connection refused` | Verify VM booted (`Startup complete`), check `ifconfig` / `ip link`, or run `sudo ip route replace <ip>/32 dev <bridge>`; see [docs/SETUP.md](docs/SETUP.md) |
| `/dev/sensor0: No such file or directory` | `standin replay` is not running; check `pidin \| grep standin` |
| Suite fails on `synth_*` | Run `tools/fault_synth.py` and `scp` `synth_faults/*.yaml` to `/tmp/synth_faults/` |
| Security policy locked out SSH | Reboot the QEMU VM (runtime `secpolpush` is not persisted across reboot) |

### License

MIT (`SPDX-License-Identifier: MIT`). See [LICENSE](LICENSE).
