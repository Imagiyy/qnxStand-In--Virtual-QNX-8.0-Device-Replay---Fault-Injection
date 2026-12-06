# Stand-In

**Hardware-free record, replay, and deterministic fault injection for QNX 8.0 Resource Managers.**

> [!NOTE]
> **Section 4.6(i) Verification Scope:** Functional verification results only; no measured performance metrics. All millisecond values in fault specs (`ms`, `recover_after_ms`) and CLI options (`--timeout-s`, `--timeout-ms`) are configured fault parameters or watchdog bounds, never measured timings.

> **Status (Feature Freeze):** Host core libraries and trace-aware fault synthesis pass ASan/UBSan + Python tests (`make test-host`). QNX 8.0 binaries cross-compiled via `qcc -Vgcc_ntox86_64` and verified end-to-end on QEMU x86_64 across M1 proxy parity, M6b/M6c `standin test` scenarios, M7b `tests/run_ci_suite.sh` (`25/25` passing checks), and M6d runtime `secpol` isolation (`policy id:1`).

---

## Target Environment & VM Access

- **Target OS / Toolchain:** QNX SDP 8.0 (`qcc -Vgcc_ntox86_64 -Wall -Wextra -Werror -O2`)
- **Target VM:** QEMU x86_64
- **Host Compiler / Python:** `gcc -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined` and Python 3 (stdlib only)
- **Booting the VM (requires `sudo` on first boot to configure `br0` networking):**

```sh
bash -c '. ~/qnx800/qnxsdp-env.sh && cd ~/qnx_target && mkqnximage --run=-h'
```

- **Documented VM access method:** Read the guest NIC address using `ifconfig` on the QEMU serial console, set `TARGET_HOST` and `SCP_HOST` on your host shell, and test with `ssh`:

```sh
TARGET_HOST="<vm-ip>"
SCP_HOST="${TARGET_HOST}"
ssh "root@${TARGET_HOST}" "uname -a"
```

- **Fallback (check your bridge name with `ip link` — it may differ from `br0`):**
  - **IPv4 address (e.g., AutoIP):** add a direct host route:
    ```sh
    sudo ip route replace <ip>/32 dev <bridge>
    ssh "root@${TARGET_HOST}" "uname -a"
    ```
  - **IPv6 link-local (`fe80::...`):** no route is needed — just append the `%<bridge>` scope suffix (and bracket `SCP_HOST` for `scp -O`).

*(Note: `mkqnximage --getip` works on DHCP-backed setups, but can fail with `Failed to find address` on AutoIP or isolated bridge setups — so serial-console `ifconfig` is the primary method.)*

- **Example (IPv6 link-local with `%<bridge>` scope, observed on QEMU using `br0`):**

```sh
TARGET_HOST="fe80::5054:ff:fea4:560%br0"
SCP_HOST="[${TARGET_HOST}]"
ssh "root@${TARGET_HOST}" "uname -a"
```

---

## Verified Targets

- **`sensor_real` (`/dev/sensor_real`, synthetic QNX character Resource Manager):**
  - Verified via `standin_proxy` forwarding parity (`M1`: `/tmp/test_client /dev/sensor_real` output matched `/tmp/test_client /dev/sensor0`).
  - Verified end-to-end via **`standin record`, `standin replay`, and `standin test`**:
    - Single-session trace (`/tmp/demo_trace.bin` recorded with `demo_client --naive`) replayed against `demo_client --robust` and `demo_client --naive` under normal operation, `hang_read3.yaml`, `delay.yaml`, and `vanish_recover.yaml`.
    - Multi-session trace (`tests/data/sensor_session.bin`) replayed against `test_client` under `errno_eio.yaml`, `corrupt_vanish.yaml`, and synthesized `synth_faults/01..04` via `tests/run_ci_suite.sh` (`25/25` passing checks).
    - Confined target execution (`standin_t`, `standin_client_t`, `standin_denied_t`) verified under runtime `secpol` (`policy id:1`).
- **`devc-ser8250` (`/dev/ser2` / `/dev/ser3`, QNX serial Resource Manager):**
  - Verified via `standin_proxy` on `/dev/ser2` (`open`, `devctl`, `write`, `close`).
  - Verified functionally via **`standin record` and `standin replay`** on spare unit `devc-ser8250 -u2 2f8,3` (whether created as `/dev/ser3` on clean boot or `/dev/ser2` after `slay devc-ser8250`, mounted at `/dev/ser_rec`): `stty < /dev/ser_rec` and `echo hello > /dev/ser_rec` replayed offline with identical `stty` output (`diff` exit `0`), `write` ok, and `0` mismatches (`devc_ser8250_stty_echo_replay` in `tests/run_ci_suite.sh`). **No `read()` operations or fault-injection rules were exercised on the serial driver.**

---

## Build & Run Steps

### 1. Build on Linux Host

Run in **`bash`** (not `zsh` — `qnxsdp-env.sh` requires `bash`) from the repository root (`cd ~/Downloads/qnx`):

```sh
bash
cd ~/Downloads/qnx
. ~/qnx800/qnxsdp-env.sh
make host        # Host-portable core/ objects + build/host/standin_host (zero QNX headers)
make test-host   # Section 4.6(i) report/source token check + ASan/UBSan C tests + Python generator tests
make qnx         # Cross-compile build/qnx/{standin,sensor_real,standin_proxy,test_client,demo_client}
make secpol      # Compile secpol/standin.pol -> build/qnx/standin_secpol.bin
```

### 2. Deploy Artifacts to QEMU x86_64

Use `make deploy` (handles both IPv4 and IPv6 link-local `QNX_IP` values, creates `/tmp/faults` and `/tmp/synth_faults`, and copies all QNX binaries, `tests/data/sensor_session.bin`, `tests/run_ci_suite.sh`, and `faults/*.yaml`):

```sh
make deploy QNX_IP="${TARGET_HOST}"
```

*(Note: `make deploy` does not generate `synth_faults/*.yaml` — run Step 6 below before executing `tests/run_ci_suite.sh`.)*

### 3. M1 Risk Gate Parity Check (Run on QNX Target via SSH)

Verify transparent forwarding through `standin_proxy` matches direct access to `sensor_real` (run inside `ssh "root@${TARGET_HOST}"`, not on the Linux host):

```sh
/tmp/sensor_real &
/tmp/standin_proxy --target /dev/sensor_real --mount /dev/sensor0 &
/tmp/test_client /dev/sensor_real > /tmp/direct.out
/tmp/test_client /dev/sensor0     > /tmp/proxy.out
diff /tmp/direct.out /tmp/proxy.out
slay -f standin_proxy; slay -f sensor_real
```

### 4. Record, Dump & Single-Session Demo Run (Run on QNX Target via SSH)

Record a deterministic single-session trace (`demo_client --naive` through `standin record` backed by `sensor_real`) inside `ssh "root@${TARGET_HOST}"`:

```sh
slay -f standin; slay -f sensor_real; slay -f demo_client
/tmp/sensor_real &
sleep 1
/tmp/standin record --target /dev/sensor_real --mount /dev/sensor_rec --out /tmp/demo_trace.bin -v > /tmp/demo_rec.log 2>&1 &
sleep 1
/tmp/demo_client --naive /dev/sensor_rec > /tmp/demo_rec_client.out
slay standin; sleep 1; slay -f standin
slay -f sensor_real
/tmp/standin dump --trace /tmp/demo_trace.bin
```

### 5. Automated Test Runner: `standin test` (Target)

- **Handler constraint:** `standin replay` and `standin record` use **no blocking calls in I/O handlers** (`delay` and `hang` park requests on a mutex-guarded pending queue and return `_RESMGR_NOREPLY` immediately, completing later via `SIGEV_PULSE` timers or `io_unblock`).
- **Binary resolution:** `standin test` finds the `standin` binary via `--standin-bin <path>`, otherwise `/proc/self/exefile` (QNX) / `/proc/self/exe`, with fallback to `argv[0]` / `PATH`.
- **Exit codes:**
  - `0`: Scenario `PASS` (`expect:` satisfied, `mismatches <= max_mismatches`, zero parked `rcvid`s remaining at replay shutdown).
  - `1`: Scenario `FAIL` (writes HTML/JSON reports displaying the failure reason prominently on the banner).
  - `2`: Harness error (bad CLI args, trace/YAML parse error, mount collision, replay startup failure, or report write failure; **exit `2` writes no report**).

```sh
# Robust client survives hang on READ 3 via TimerTimeout -> PASS (exit 0)
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" \
  --eof=error --report /tmp/pass.html --json /tmp/pass.json --timeout-s 5

# Naive client blocks on hung READ 3 until watchdog fires -> FAIL (exit 1)
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --naive /dev/sensor0" \
  --eof=error --report /tmp/fail.html --json /tmp/fail.json --timeout-s 2
```

### 6. Host Trace-Aware Fault Synthesis (`tools/ai_fault_gen.py`)

Default mode runs deterministic **trace-aware fault synthesis** (stdlib Python, no LLM calls) and validates every generated file with `--check-faults` before accepting it:

```sh
./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/ai_fault_gen.py \
  --input /tmp/session.jsonl \
  --trace tests/data/sensor_session.bin \
  --out-dir /tmp/synth_faults
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"
```

Optional `--llm` mode (labeled `"AI (--llm)"`) invokes an external HTTP endpoint (`--llm-url` or `STANDIN_LLM_URL`); default mode is purely rule-based trace analysis.

### 7. Full Target CI Suite (`tests/run_ci_suite.sh`)

Ensure both Step 2 (`make deploy`) and Step 6 (`tools/ai_fault_gen.py` + `scp` to `/tmp/synth_faults/`) have been run, then execute the suite on the target:

```sh
ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"
```

Expected summary line: `=== CI SUMMARY: passed=25 failed=0 reports=/tmp/ci_reports ===`.

`tests/run_ci_suite.sh` cleans processes with `slay -f`, checks `pidin` after every case for leftover binaries, stale mounts, or unexpected `REPLY`-blocked threads, validates every checked-in `faults/*.yaml` and synthesized YAML via `--check-faults`, and runs all `standin test` scenarios.

### 8. Runtime Security Policy Isolation (`secpol`, Optional)

[standin.pol](secpol/standin.pol) defines least-privilege QNX security types applied **strictly at runtime** (never baked into the boot IFS, lasting until reboot):

```sh
scp -O build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" \
  "root@${SCP_HOST}:/tmp/"

# On QNX target:
ln -sPf /tmp/standin_secpol.bin /proc/boot/secpol.bin
/tmp/secpolpush /tmp/standin_secpol.bin
secpol -Q   # prints policy id:1

# Confined run example:
on -T standin_t /tmp/standin test \
  --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" \
  --eof=error --report /tmp/secpol_pass.html --timeout-s 5
```

---

## QNX API Map

| QNX 8.0 API | File | Function(s) |
|---|---|---|
| `resmgr_attach` / `resmgr_detach` | `qnx/replay.c` | `standin_replay_main()`, `replay_trigger_vanish()`, `replay_vanish_recover_pulse()` |
| `resmgr_attach` / `resmgr_detach` | `qnx/record.c` | `standin_record_main()` |
| `resmgr_attach` / `resmgr_detach` | `qnx/sensor_real.c`, `qnx/standin_proxy.c` | Forwarding & reference Resource Manager setup/teardown |
| `iofunc_func_init`, `iofunc_mount_init`, `iofunc_attr_init` | `qnx/replay.c`, `qnx/record.c` | `standin_replay_main()`, `standin_record_main()` |
| `iofunc_open_default` | `qnx/replay.c`, `qnx/record.c` | `replay_io_open()`, `record_io_open()` |
| `iofunc_close_ocb_default` | `qnx/replay.c`, `qnx/record.c` | `replay_io_close_ocb()`, `record_io_close_ocb()` |
| `iofunc_read_verify` | `qnx/replay.c`, `qnx/record.c`, `qnx/sensor_real.c` | `replay_io_read()`, `record_io_read()`, `sensor_io_read()` |
| `iofunc_write_verify` | `qnx/replay.c`, `qnx/record.c`, `qnx/sensor_real.c` | `replay_io_write()`, `record_io_write()`, `sensor_io_write()` |
| `iofunc_attr_lock` / `iofunc_attr_unlock` | `qnx/record.c` | `record_io_read()`, `record_io_write()` |
| `iofunc_devctl_default` | `qnx/replay.c`, `qnx/record.c` | `replay_io_devctl()`, `record_io_devctl()` |
| `iofunc_unblock_default` | `qnx/replay.c` | `replay_io_unblock()` |
| `dispatch_create`, `dispatch_context_alloc`, `dispatch_block`, `dispatch_handler`, `dispatch_destroy` | `qnx/replay.c`, `qnx/record.c` | `standin_replay_main()`, `standin_record_main()` (`thread_pool_create`/`thread_pool_start` in `record.c`) |
| `MsgReply` / `MsgReplyv` / `MsgError` | `qnx/pending.c` | `pending_handle_pulse()` (`MsgReply`/`MsgReplyv`), `pending_handle_unblock()` (`MsgError` `EINTR`), `pending_drain_shutdown()` (`MsgError` `ENODEV`) |
| `SIGEV_PULSE` timers (`SIGEV_PULSE_PTR_INIT`, `timer_create(CLOCK_MONOTONIC, ...)`, `timer_settime`, `timer_delete`) | `qnx/pending.c`, `qnx/replay.c` | `pending_arm_delay_iov()`, `pending_handle_pulse()`, `pending_handle_unblock()`, `pending_drain_shutdown()`, `replay_trigger_vanish()`, `replay_vanish_recover_pulse()` |
| `pulse_attach`, `message_connect`, `pulse_detach`, `ConnectDetach` | `qnx/replay.c` | `standin_replay_main()` (delay completion & vanish-recovery pulses) |
| `io_unblock` (`io_funcs.unblock` callback) | `qnx/replay.c`, `qnx/pending.c` | `replay_io_unblock()` -> `pending_handle_unblock()` |
| `TimerTimeout` (`SIGEV_UNBLOCK_INIT` + `TimerTimeout(CLOCK_MONOTONIC, ...)`) | `qnx/demo_client.c`, `qnx/test_client.c`, `qnx/record.c`, `qnx/standin_proxy.c` | `run_robust()` (`qnx/demo_client.c`), `timed_read()` (`qnx/test_client.c`), `arm_backend_timeout()` / `disarm_backend_timeout()` (`qnx/record.c`) |
| `secpol` (`secpolcompile`, `secpolpush`, `secpol -Q`, `on -T`) | `secpol/standin.pol`, `Makefile` | Compiled by `make secpol`; pushed at runtime and activated per-process via `on -T` (`standin_t`, `standin_client_t`, `standin_denied_t`) |

---

## Scope & Limitations

### Out of Scope

- `mmap`
- `select` / `ionotify`
- Block drivers
- `io-sock`
- `devctl()` structs with embedded pointers (`qnx/record.c` cannot marshal pointer targets across process boundaries and returns `EINVAL` on oversized/truncated payloads)

### Known Limitations

- **Fault action coverage & target verification ([replay.c](qnx/replay.c)):**
  - **`OPEN` (`replay_io_open()`):** **`errno`: implemented** (`replay_io_open()` calls `fault_glue_eval()` before `matcher_bind_open()` and returns `_RESMGR_ERRNO(fdec.err_value)` when `fdec.action == FAULT_ACT_ERRNO`, without consuming a trace session; no `OPEN` fault target test exists); **`delay`, `hang`, `corrupt`, and `vanish`: not applied on `OPEN`** (`replay_io_open()` only branches on `FAULT_ACT_ERRNO` and falls through to normal open for other actions).
  - **`READ` (`replay_io_read()`):** `errno`, `hang`, `vanish`, `corrupt`, and `delay` are **implemented and target-verified on `READ`**.
  - **`DEVCTL` (`replay_io_devctl()`):** `errno` is **implemented and target-verified** (`faults/errno_eio.yaml` injects `EIO` on `DEVCTL` in `tests/run_ci_suite.sh`); `hang`, `vanish`, `corrupt` (gated on `out_bytes > 0`), and `delay` are **implemented; target-verified on READ only** (no `DEVCTL` target fault test exists for those actions).
  - **`WRITE` (`replay_io_write()`):** `errno`, `hang`, `vanish`, and `delay` are **implemented; target-verified on READ only** (no `WRITE` target fault test exists; `corrupt` is not implemented on `WRITE`).
- **Execution & payload boundaries:**
  - No hardware interrupt/ISR simulation (replay operates strictly at the Resource Manager message layer).
  - Per-request transfers are capped at `64 KiB` (`TRACE_MAX_PAYLOAD` / `RECORD_MAX_IO` / `REPLAY_MAX_IO`): `read`/`write` beyond `64 KiB` produce a short transfer, and `devctl()` above `64 KiB` returns `EINVAL` in `qnx/record.c`.
  - Non-`_IO_XTYPE_NONE` extended `read`/`write` xtypes return `ENOSYS` in `qnx/record.c`.
  - `standin replay` uses a single dispatch loop (unlike `standin record`, which uses a `thread_pool`).
  - Session matching follows the recorded per-OCB operation sequence without automatic generalization across arbitrarily reordered client call sequences.
- **Verify failures not recorded:** In `qnx/record.c` (`record_io_read()` and `record_io_write()`), if `iofunc_read_verify()` or `iofunc_write_verify()` returns non-`EOK`, the handler returns `_RESMGR_ERRNO(status)` without calling `record_append_trace()`. Standard devctls handled by `iofunc_devctl_default()` (other than `DCMD_ALL_SETFLAGS`) also return directly without recording.
- **`ENODATA` at EOF (`--eof=error`):** Once all recorded `READ` records for the matched OCB session are consumed, `matcher_match_read()` in `core/matcher.c` returns `MATCH_MISMATCH_READ_EOF` with `ENODATA` when `--eof=error` is enabled.
- **Observed target errnos (verified on QEMU x86_64):**
  - `EINTR` (`4`): Client `TimerTimeout(_NTO_TIMEOUT_REPLY)` on a hung `read()` triggers `replay_io_unblock()` -> `pending_handle_unblock()` -> `MsgError(..., EINTR)`.
  - `ENODEV` (`19`): The I/O request whose rule triggers `VANISH` receives `ENODEV` (and parked requests drained on vanish/shutdown receive `ENODEV`).
  - `EBADF` (`9`): Already-open file descriptors receive `EBADF` on subsequent `read()` (`errno=9`) and `devctl()` (return value `9`) after `resmgr_detach(_RESMGR_DETACH_ALL | _RESMGR_DETACH_CLOSE)`.
  - `ENOENT` (`2`): Fresh `open()` calls while vanished fail with `ENOENT` until the recovery timer re-attaches the mount.
- **`secpol` verification scope (QNX 8.0 runtime `policy id:1`):**
  - **Verified on target:** `standin_t` attach restriction (`on -T standin_t /tmp/standin replay --mount /dev/forbidden0 ...` failed with `resmgr_attach: Permission denied`, whereas `/dev/sensor0` succeeded); denied client IPC (`on -T standin_denied_t /tmp/demo_client --naive /dev/sensor0` failed with `errno=1` `EPERM`, while `on -T standin_client_t` passed); confined `standin test` (`on -T standin_t /tmp/standin test ...` exited `0`, `verdict=PASS`, `mismatches=0`, `unblocks=1`).
  - **Scope limitations:** Only processes explicitly launched with `on -T <type>` are confined. The `default` type remains permissive (`allow_attach default /...;`, `allow_link default /...;`, `derive_type default privsep default;`) so SSH, `sensor_real`, and root shells remain functional. Backend `--target` driver path confinement during `standin record` was **not verified**.
- **`corrupt` detection depends on the client:** `corrupt` rules deterministically flip/zero/set response bytes as configured, but `demo_client` and `test_client` only validate return codes, `errno`, and transfer sizes (not payload contents/checksums). Accordingly, `synth_faults/02_bitflip_nonzero.yaml` pairs with `test_client` using `expect: client_exit: 0`.
- **Expected-failure scenarios in `tests/run_ci_suite.sh`:**
  - `hang_naive_watchdog`: `standin test` expects exit `1` (`FAIL` verdict via watchdog termination when `demo_client --naive` blocks past `--timeout-s 2` on `hang_read3.yaml`).
  - `errno_eio`, `corrupt_vanish_test_client`, and `synth_03_eagain_burst`: set `expect: client_exit: nonzero` for `test_client` because injected faults (`EIO`, `VANISH`/`ENODEV`, `EAGAIN`) are expected to fail the client, yielding `standin test` verdict `PASS` (`0`).
  - `bad_yaml_harness_err`: intentionally malformed YAML expecting `standin test` exit `2` (and verifying no report is written).
- **`tools/ai_fault_gen.py` synthesis mode:** Default synthesis is deterministic, rule-based **"trace-aware fault synthesis"** (not AI), checked via `--check-faults` before saving. The `"AI (--llm)"` path runs only when `--llm` is passed with `--llm-url` or `STANDIN_LLM_URL`, and was not exercised against an external LLM endpoint during target verification.

---

## Prior Art

- **Linux `umockdev`:** Record/replay for Linux `ioctl`/`sysfs`/`udev` hardware via `LD_PRELOAD` and Linux-specific virtual devices; does not target QNX's microkernel message-passing Resource Manager (`iofunc` / `devctl` / `resmgr_attach` / `io_unblock`) architecture.
- **`QSplintNX`:** QNX Resource Manager interposition focused on runtime security filtering/mediation in front of live drivers; Stand-In captures stateful trace sessions and stands in offline as a deterministic fault-injecting virtual Resource Manager with replay matching and CI reporting.
- **Commercial vECU / SIL platforms:** Focused on AUTOSAR / OEM-specific virtual ECU stacks rather than standalone POSIX/QNX Resource Manager traces.
- **QEMU / Renode peripheral emulation:** Full-machine virtual hardware emulators requiring hand-written register/MMIO device models; Stand-In virtualizes devices directly at the QNX Resource Manager I/O contract layer from recorded traffic.
