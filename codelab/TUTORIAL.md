# Virtualize and Fault-Test Your First QNX 8.0 Driver Without Hardware

This step-by-step codelab walks through building **Stand-In**, recording a real QNX 8.0 Resource Manager session (`sensor_real`), killing the driver, replaying deterministically with fault injection (`standin test`), generating heuristic trace-aware fault scenarios, running the target CI suite, and testing optional runtime `secpol` isolation.

> [!NOTE]
> **Section 4.6(i) Scope:** All outputs below are **functional only** (`PASS`/`FAIL`, sample counts, error codes, and `pidin` cleanliness). No timings or performance metrics are measured; millisecond values in CLI flags and YAML rules are configured timeouts or fault parameters.

---

> ### Concepts: Why `standin` Handlers Never Block (`_RESMGR_NOREPLY` + Pulses + `io_unblock`)
>
> A QNX Resource Manager handles incoming client `MsgSend()` calls sequentially per dispatch context. If an I/O handler (`replay_io_read()`, `replay_io_write()`, or `replay_io_devctl()`) called `sleep()` or blocked waiting for a fault delay or hang, that handler would stop servicing requests, subsequent messages, and unblock events.
>
> Instead, `standin replay` performs **zero blocking calls inside I/O handlers**:
> 1. **Park & return `_RESMGR_NOREPLY`:** When a `delay` or `hang` fault triggers in `qnx/replay.c`, the handler records the request `(rcvid, ocb, reply status and IOV)` on a mutex-guarded pending queue (`pending_arm_delay_iov()` in `qnx/pending.c`) and immediately returns `_RESMGR_NOREPLY`. The client thread remains cleanly `REPLY`-blocked in the microkernel while the server thread immediately returns to `dispatch_block()`.
> 2. **Timer completion via `SIGEV_PULSE`:** For a configured `delay`, `pending_arm_delay_iov()` arms a monotonic `timer_create(CLOCK_MONOTONIC, ...)` carrying a **`SIGEV_PULSE`** to a pulse handler (`pulse_attach` -> `replay_pulse_handler()` -> `pending_handle_pulse()`), which finishes the parked request later via `MsgReplyv()` / `MsgReply()`.
> 3. **Client timeouts via `io_unblock`:** For a `hang` fault, no completion pulse is armed. When a resilient client's `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_REPLY, ...)` expires, the QNX kernel delivers an **`io_unblock`** callback (`replay_io_unblock()` -> `pending_handle_unblock()`), which replies **`MsgError(rcvid, EINTR)`** and removes the pending entry. If `replay` shuts down or vanishes while requests are parked, `pending_drain_shutdown()` replies **`ENODEV`** so zero `REPLY`-blocked clients or leaked `rcvid`s remain.

---

## Step 0: Prerequisites (SDP 8.0, QEMU x86_64 VM, Snapshot, VM Access)

You need:
- Linux host with **QNX SDP 8.0** installed (`~/qnx800/qnxsdp-env.sh`), `gcc`, and Python 3 (`stdlib` only).
- A working **QEMU x86_64 QNX 8.0 VM** workspace (for example `~/qnx_target` managed by `mkqnximage`).

### Take a cold VM snapshot before testing

**Command** (run inside `bash` so `qnxsdp-env.sh` sources cleanly):

```sh
bash -c '
. ~/qnx800/qnxsdp-env.sh
cd ~/qnx_target
mkqnximage --stop
cp -a output "output_snapshot_$(date +%Y%m%d_%H%M)"
mkqnximage --run=-h
'
```

### Set `TARGET_HOST` and verify SSH connectivity

Read the guest NIC address using `ifconfig` on the QEMU serial console, set `TARGET_HOST` and `SCP_HOST`, and test with `ssh`:

**Command:**

```sh
TARGET_HOST="<vm-ip>"
SCP_HOST="${TARGET_HOST}"
ssh "root@${TARGET_HOST}" "uname -a"
```

**Fallback (check your bridge name with `ip link` — it may differ from `br0`):**
- **IPv4 address (e.g., AutoIP):** add a direct host route:
  ```sh
  sudo ip route replace <ip>/32 dev <bridge>
  ssh "root@${TARGET_HOST}" "uname -a"
  ```
- **IPv6 link-local (`fe80::...`):** no route is needed — just append the `%<bridge>` scope suffix (and bracket `SCP_HOST` for `scp -O`).

*(Note: `mkqnximage --getip` works on DHCP-backed setups, but can fail with `Failed to find address` on AutoIP or isolated bridge setups — so serial-console `ifconfig` is the primary method.)*

**Example (IPv6 link-local with `%<bridge>` scope, observed on QEMU using `br0`):**

```sh
TARGET_HOST="fe80::5054:ff:fea4:560%br0"
SCP_HOST="[${TARGET_HOST}]"
ssh "root@${TARGET_HOST}" "uname -a"
```

**Expected output:**

```text
QNX noname 8.0.0 <build-timestamp> x86pc x86_64
```

**If this fails:**
- `mkqnximage: command not found` or `This script can be sourced only from bash`: always source `qnxsdp-env.sh` from `bash`, not `zsh`.
- Never copy `output/` while QEMU is running (`mkqnximage --stop` avoids snapshotting mid-write). If `mkqnximage --run=-h` runs inside a non-interactive script that reaps child processes on exit, start QEMU from a persistent terminal/daemon session.
- `No route to host` or `Connection timed out`: re-check `ifconfig` on the QEMU serial console and `ip link` on the host; for IPv4 run `sudo ip route replace <ip>/32 dev <bridge>`, or for IPv6 link-local use the `%<bridge>` scope suffix with no route.

---

## Step 1: Build (`make qnx`) and Deploy to Target

From the repository root on your Linux host, cross-compile all QNX x86_64 binaries (`qcc -Vgcc_ntox86_64 -Wall -Wextra -Werror -O2`) and deploy binaries, traces, fault specs, and the CI script to `/tmp/` on QEMU.

**Command:**

```sh
. ~/qnx800/qnxsdp-env.sh
make qnx
scp -O build/qnx/standin build/qnx/sensor_real build/qnx/standin_proxy \
  build/qnx/test_client build/qnx/demo_client tests/data/sensor_session.bin \
  tests/run_ci_suite.sh "root@${SCP_HOST}:/tmp/"
ssh "root@${TARGET_HOST}" "mkdir -p /tmp/faults /tmp/synth_faults"
scp -O faults/*.yaml "root@${SCP_HOST}:/tmp/faults/"
```

**Expected output:**

```text
QNX_HOST=/home/abrar/qnx800/host/linux/x86_64
QNX_TARGET=/home/abrar/qnx800/target/qnx
MAKEFLAGS=-I/home/abrar/qnx800/target/qnx/usr/include
[qnx] built: build/qnx/standin build/qnx/sensor_real build/qnx/standin_proxy build/qnx/test_client build/qnx/demo_client
```

Followed by `100%` transfer lines for `standin`, `sensor_real`, `standin_proxy`, `test_client`, `demo_client`, `sensor_session.bin`, `run_ci_suite.sh`, and each `faults/*.yaml` file.

**If this fails:**
- `qcc: not found`: verify `. ~/qnx800/qnxsdp-env.sh` ran in your active `bash` shell (`echo "$QNX_HOST"` is non-empty).
- `scp` fails with subsystem/sftp error: keep `-O` (legacy SCP protocol; QNX minimal images may omit `sftp-server`). If `TARGET_HOST` is an IPv6 address, keep `SCP_HOST="[${TARGET_HOST}]"` bracketed.

---

## Step 2: Run `sensor_real` and Confirm Direct Client Output

Start the reference QNX Resource Manager `sensor_real` on `/dev/sensor_real` and read 6 deterministic samples with `demo_client --naive`.

**Command:**

```sh
ssh "root@${TARGET_HOST}" "
slay -f standin; slay -f sensor_real; slay -f demo_client
/tmp/sensor_real > /tmp/sensor_real.log 2>&1 &
sleep 1
/tmp/demo_client --naive /dev/sensor_real | tee /tmp/direct_demo.out
"
```

**Expected output:**

```text
demo_client: path=naive dev=/dev/sensor_real reads=6
demo_client[naive]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[naive]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[naive]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[naive]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[naive]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[naive]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=naive completed=6/6 status=PASS
```

**If this fails:**
- `open(/dev/sensor_real) failed`: inspect `/tmp/sensor_real.log` and ensure `sensor_real` is executable (`chmod +x /tmp/sensor_real`) and no stale `/dev/sensor_real` owner is stuck (`slay -f sensor_real`).

---

## Step 3: Record Through `standin record` and Inspect with `standin dump`

Place `standin record` in front of `/dev/sensor_real`, expose `/dev/sensor_rec`, run `demo_client --naive /dev/sensor_rec`, stop `standin` cleanly so the trace header updates, and inspect `/tmp/demo_trace.bin` with `standin dump`.

**Command:**

```sh
ssh "root@${TARGET_HOST}" "
/tmp/standin record --target /dev/sensor_real --mount /dev/sensor_rec --out /tmp/demo_trace.bin > /tmp/demo_rec.log 2>&1 &
sleep 1
/tmp/demo_client --naive /dev/sensor_rec
slay standin; sleep 1; slay -f standin
/tmp/standin dump --trace /tmp/demo_trace.bin
"
```

**Expected output:**

```text
demo_client: path=naive dev=/dev/sensor_rec reads=6
demo_client[naive]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[naive]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[naive]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[naive]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[naive]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[naive]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=naive completed=6/6 status=PASS
trace version=1 endian=1 records=8 wall_start_ns=<timestamp>
#1 OPEN   ocb=1 dt_ns=<ns> arg=0x00002000 ret=0 err=0 in=0 out=0
#2 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#3 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#4 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#5 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#6 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#7 READ   ocb=1 dt_ns=<ns> arg=0x00000010 ret=16 err=0 in=0 out=16
#8 CLOSE  ocb=1 dt_ns=<ns> arg=0x00000000 ret=0 err=0 in=0 out=0
```

*(Placeholders `<timestamp>` and `<ns>` replace raw wall/inter-call nanosecond stamps.)*

**If this fails:**
- `records=0` or truncated warning: ensure `slay standin` (SIGTERM, before `slay -f`) runs so `standin record` exits `sigwait()` cleanly and writes the final header via `trace_writer_close()`.
- Missing trace file: inspect `/tmp/demo_rec.log` to confirm `standin record` attached `/dev/sensor_rec` and `sensor_real` was still running.

---

## Step 4: Kill the Real Driver, Replay Offline, and Verify Identical Client Output

Terminate `sensor_real`, confirm `/dev/sensor_real` no longer exists, start `standin replay` on `/dev/sensor0`, run `demo_client --naive /dev/sensor0`, and diff the sample lines against Step 2's direct driver output.

**Command:**

```sh
ssh "root@${TARGET_HOST}" "
slay -f sensor_real
ls /dev/sensor_real 2>&1 || true
/tmp/standin replay --trace /tmp/demo_trace.bin --mount /dev/sensor0 --eof=error > /tmp/replay_clean.log 2>&1 &
sleep 1
/tmp/demo_client --naive /dev/sensor0 > /tmp/replay_demo.out
cat /tmp/replay_demo.out
grep \"^demo_client\[\" /tmp/direct_demo.out > /tmp/direct_samples.txt
grep \"^demo_client\[\" /tmp/replay_demo.out > /tmp/replay_samples.txt
diff /tmp/direct_samples.txt /tmp/replay_samples.txt && echo \"SAMPLES IDENTICAL (0 diff)\"
slay standin; sleep 1; slay -f standin
grep \"shutdown\" /tmp/replay_clean.log
"
```

**Expected output:**

```text
ls: /dev/sensor_real: No such file or directory
demo_client: path=naive dev=/dev/sensor0 reads=6
demo_client[naive]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[naive]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[naive]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[naive]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[naive]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[naive]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=naive completed=6/6 status=PASS
SAMPLES IDENTICAL (0 diff)
standin replay: shutdown requests_served=8 mismatches=0 faults=0 delays=0 unblocks=0 drained=0 stale_pulses=0 vanishes=0 recoveries=0
```

**If this fails:**
- `mismatches > 0` or `ENODEV`/`ENODATA`: verify `/tmp/demo_trace.bin` was recorded with `demo_client --naive` (6 reads) and `--eof=error` is used only after all 6 recorded reads match.
- `resmgr_attach: Resource busy`: run `slay -f standin` so `/dev/sensor0` is detached before starting `standin replay`.

---

## Step 5: Inject a Hang ([hang_read3.yaml](../faults/hang_read3.yaml)), Compare Naive FAIL vs. Robust PASS, and Open the HTML Report

Run `standin test` with [hang_read3.yaml](../faults/hang_read3.yaml) (`hang` on `READ` occurrence 3, expecting `client_exit: 0` and `require_unblock: true`):
1. `demo_client --naive` blocks indefinitely until `standin test`'s watchdog fires -> exit `1` (`FAIL`).
2. `demo_client --robust` uses `TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_REPLY, ...)` -> kernel fires `io_unblock` -> receives `EINTR` (`errno=4`), retries `read[2]`, and completes all 6 reads -> exit `0` (`PASS`).

**Command:**

```sh
ssh "root@${TARGET_HOST}" "
slay -f standin; slay -f demo_client
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd \"/tmp/demo_client --naive /dev/sensor0\" \
  --eof=error --report /tmp/fail.html --json /tmp/fail.json --timeout-s 2
echo \"naive_test_rc=\$?\"

/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd \"/tmp/demo_client --robust /dev/sensor0\" \
  --eof=error --report /tmp/pass.html --json /tmp/pass.json --timeout-s 5
echo \"robust_test_rc=\$?\"
"
```

Copy both HTML reports to `/tmp/` on your Linux host and open them:

```sh
scp -O "root@${SCP_HOST}:/tmp/pass.html" "root@${SCP_HOST}:/tmp/fail.html" /tmp/
xdg-open /tmp/fail.html
xdg-open /tmp/pass.html
```

**Expected output:**

```text
standin replay: faults loaded (demo_hang_on_read_3, b4: all 5 fault classes active)
standin replay: mounted /dev/sensor0 (trace=/tmp/demo_trace.bin, sessions=1)
demo_client: path=naive dev=/dev/sensor0 reads=6
demo_client[naive]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[naive]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
Terminated 
standin replay: shutdown requests_served=5 mismatches=0 faults=1 delays=0 unblocks=1 drained=0 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=FAIL scenario=demo_hang_on_read_3 client_exit=143 requests=5 mismatches=0 faults=1 unblocks=1 drained=0 pending_remaining=0 report=/tmp/fail.html reason=watchdog timeout reached (SIGTERM)
naive_test_rc=1
standin replay: faults loaded (demo_hang_on_read_3, b4: all 5 fault classes active)
standin replay: mounted /dev/sensor0 (trace=/tmp/demo_trace.bin, sessions=1)
demo_client: path=robust dev=/dev/sensor0 reads=6 timeout_ms=200 max_retries=8 reopen_delay_ms=100
demo_client[robust]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[robust]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[robust]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[robust]: read[2] retry 1/8 errno=4 (Interrupted function call)
demo_client[robust]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[robust]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[robust]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=robust completed=6/6 retries=1 reopens=0 status=PASS
standin replay: shutdown requests_served=9 mismatches=0 faults=1 delays=0 unblocks=1 drained=0 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=PASS scenario=demo_hang_on_read_3 client_exit=0 requests=9 mismatches=0 faults=1 unblocks=1 drained=0 pending_remaining=0 report=/tmp/pass.html
robust_test_rc=0
```

`/tmp/fail.html` shows `FAIL`, `Reason: watchdog timeout reached (SIGTERM)`, and `Client Exit 143 (watchdog timeout reached)` on the banner/summary; `/tmp/pass.html` shows `PASS`.

**If this fails:**
- Exit code `2` (and no HTML report written): a harness error occurred (bad CLI args, missing `/tmp/demo_trace.bin` or `/tmp/faults/hang_read3.yaml`, or `/dev/sensor0` still mounted). Re-run `slay -f standin; ls /tmp/demo_trace.bin /tmp/faults/hang_read3.yaml`.
- `robust_test_rc=1` with `unblocks=0`: ensure `--faults /tmp/faults/hang_read3.yaml` is specified (without it, no `hang` fires so `require_unblock: true` fails).

---

## Step 6: Generate Fault Scenarios with [ai_fault_gen.py](../tools/ai_fault_gen.py) (Heuristic)

On your Linux host, build the portable host CLI (`standin_host`), dump [sensor_session.bin](../tests/data/sensor_session.bin) to JSONL, run `tools/ai_fault_gen.py`, and copy the generated specs to `/tmp/synth_faults/` on QEMU.

> [!NOTE]
> In its default mode, `tools/ai_fault_gen.py` is **deterministic, rule-based heuristic trace analysis** labeled `"trace-aware fault synthesis"` — **not AI**. Every candidate YAML is validated with `--check-faults` before being accepted. `"AI (--llm)"` mode is used only when `--llm` is explicitly supplied with `--llm-url` or `STANDIN_LLM_URL`.

**Command:**

```sh
make host
./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/ai_fault_gen.py \
  --input /tmp/session.jsonl \
  --trace tests/data/sensor_session.bin \
  --out-dir /tmp/synth_faults
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"
```

**Expected output:**

```json
[host] built 5 core object(s)
{
  "mode": "trace-aware fault synthesis",
  "paired_trace": "tests/data/sensor_session.bin",
  "generated": [
    {
      "file": "/tmp/synth_faults/01_hang_after_cfg.yaml",
      "check": "check-faults: scenario=synth_hang_after_cfg rules=1 warnings=0"
    },
    {
      "file": "/tmp/synth_faults/02_bitflip_nonzero.yaml",
      "check": "check-faults: scenario=synth_bitflip_nonzero_byte rules=1 warnings=0"
    },
    {
      "file": "/tmp/synth_faults/03_eagain_burst.yaml",
      "check": "check-faults: scenario=synth_eagain_burst rules=1 warnings=0"
    },
    {
      "file": "/tmp/synth_faults/04_delay_end.yaml",
      "check": "check-faults: scenario=synth_delay_near_end rules=1 warnings=0"
    }
  ]
}
```

**If this fails:**
- Validator not found: build `build/host/standin_host` first via `make host` (or pass `--validator /path/to/standin_host`).
- Zero files written if validation fails: `ai_fault_gen.py` validates temp files and aborts before writing if any rule is unreachable (`warnings != 0`). Ensure `--trace` matches the trace dumped into `--input`.

---

## Step 7: Run the Full Target CI Suite ([run_ci_suite.sh](../tests/run_ci_suite.sh))

Execute the POSIX `sh` target verification suite. It runs `slay -f` cleanup, executes every `standin test` case and `--check-faults` check, verifies zero leftover processes and zero unexpected `REPLY`-blocked threads via `pidin` after each case, and writes HTML/JSON reports under `/tmp/ci_reports/`.

**Command:**

```sh
ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"
```

**Expected output:**

```text
=== Stand-In Target CI Suite ===
--- Initial pidin check ---
     pid tid name                         prio STATE          Blocked                     
PASS  hang_robust (standin test rc=0, expected 0)
PASS  hang_naive_watchdog (standin test rc=1, expected 1)
PASS  delay_robust (standin test rc=0, expected 0)
PASS  errno_eio (standin test rc=0, expected 0)
PASS  synth_01_hang_after_cfg (standin test rc=0, expected 0)
PASS  corrupt_bitflip_synth (standin test rc=0, expected 0)
PASS  synth_03_eagain_burst (standin test rc=0, expected 0)
PASS  synth_04_delay_end (standin test rc=0, expected 0)
PASS  corrupt_vanish_test_client (standin test rc=0, expected 0)
PASS  vanish_robust_recover (standin test rc=0, expected 0)
PASS  bad_yaml_harness_err (standin test rc=2, expected 2)
PASS  check_corrupt_vanish.yaml (check-faults: scenario=sensor_corrupt_and_vanish rules=2 warnings=0)
PASS  check_delay.yaml (check-faults: scenario=sensor_delay_on_reads rules=1 warnings=0)
PASS  check_errno_eio.yaml (check-faults: scenario=sensor_devctl_eio rules=1 warnings=0)
PASS  check_hang.yaml (check-faults: scenario=sensor_hang_on_second_read rules=1 warnings=0)
PASS  check_hang_read3.yaml (check-faults: scenario=demo_hang_on_read_3 rules=1 warnings=0)
PASS  check_vanish_recover.yaml (check-faults: scenario=demo_vanish_recover_500ms rules=1 warnings=0)
PASS  check_synth_01_hang_after_cfg.yaml (check-faults: scenario=synth_hang_after_cfg rules=1 warnings=0)
PASS  check_synth_02_bitflip_nonzero.yaml (check-faults: scenario=synth_bitflip_nonzero_byte rules=1 warnings=0)
PASS  check_synth_03_eagain_burst.yaml (check-faults: scenario=synth_eagain_burst rules=1 warnings=0)
PASS  check_synth_04_delay_end.yaml (check-faults: scenario=synth_delay_near_end rules=1 warnings=0)
PASS  check_demo_hang_read3.yaml (check-faults: scenario=demo_hang_on_read_3 rules=1 warnings=0)
PASS  check_demo_delay.yaml (check-faults: scenario=sensor_delay_on_reads rules=1 warnings=0)
PASS  check_demo_vanish_recover.yaml (check-faults: scenario=demo_vanish_recover_500ms rules=1 warnings=0)
=== CI SUMMARY: passed=24 failed=0 reports=/tmp/ci_reports ===
```

**If this fails:**
- `CI ABORT: missing executable` or missing `/tmp/synth_faults`: re-run Step 1 and Step 6 uploads.
- `REPLY-blocked process detected in pidin` or stale `/dev/sensor0`: run `slay -f standin; slay -f demo_client; slay -f test_client; slay -f sensor_real`; if a hung thread persists in kernel `REPLY` state, reboot/restore QEMU from your Step 0 clean snapshot.

---

## Step 8 (Optional): Runtime `secpol` Isolation (Snapshot + Second-SSH-Session Lesson)

Compile [standin.pol](../secpol/standin.pol) on the host and push it strictly **at runtime** (`secpolpush` — never baked into the boot `ifs.bin`).

> [!IMPORTANT]
> **The Snapshot + Second-SSH-Session Lesson:**
> 1. **Never skip the cold snapshot (`Step 0`)** and **never bake an untested policy into `ifs.bin`**; runtime `secpolpush` resets back to `policy id:0` on reboot.
> 2. **Keep your current SSH shell (or serial console) open AND test a second SSH login immediately after `secpolpush`:** QNX `sshd` uses privilege separation (`sshd-auth`) and opens channels for incoming logins. An existing SSH session can appear healthy while **new** SSH logins fail unless the policy preserves `default` privileges (`derive_type default privsep default;`, `allow_attach default /...;`, `allow_link default /...;` in [standin.pol](../secpol/standin.pol)).

**Command (compile, push, verify `policy id:1` and second SSH login):**

```sh
. ~/qnx800/qnxsdp-env.sh
make secpol
scp -O build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" \
  "root@${SCP_HOST}:/tmp/"

ssh "root@${TARGET_HOST}" "
ln -sPf /tmp/standin_secpol.bin /proc/boot/secpol.bin
/tmp/secpolpush /tmp/standin_secpol.bin
secpol -Q
"

# Immediately test opening a fresh second SSH session:
ssh "root@${TARGET_HOST}" "id"
```

**Verify confined behavior (`standin_t` attach check, `standin_denied_t` `EPERM`, `standin_client_t` allow, and confined `standin test`):**

```sh
ssh "root@${TARGET_HOST}" "
on -T standin_t /tmp/standin replay --trace /tmp/demo_trace.bin --mount /dev/forbidden0 --eof=error || echo \"forbidden_attach_denied_rc=\$?\"
on -T standin_t /tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/faults/hang_read3.yaml \
  --cmd \"/tmp/demo_client --robust /dev/sensor0\" --eof=error --report /tmp/secpol_pass.html --timeout-s 5
on -T standin_t /tmp/standin replay --trace /tmp/demo_trace.bin --mount /dev/sensor0 --eof=error > /tmp/secpol_srv.log 2>&1 &
sleep 1
on -T standin_denied_t /tmp/demo_client --naive /dev/sensor0 || echo \"denied_client_rc=\$?\"
on -T standin_client_t /tmp/demo_client --naive /dev/sensor0
slay standin; sleep 1; slay -f standin
"
```

**Expected output:**

```text
QNX_HOST=/home/abrar/qnx800/host/linux/x86_64
QNX_TARGET=/home/abrar/qnx800/target/qnx
MAKEFLAGS=-I/home/abrar/qnx800/target/qnx/usr/include
[secpol] compiled: build/qnx/standin_secpol.bin
policy id:1
uid=0(root) gid=0(root) groups=0(root)
forbidden_attach_denied_rc=1
standin replay: resmgr_attach: Permission denied
standin replay: faults loaded (demo_hang_on_read_3, b4: all 5 fault classes active)
standin replay: mounted /dev/sensor0 (trace=/tmp/demo_trace.bin, sessions=1)
demo_client: path=robust dev=/dev/sensor0 reads=6 timeout_ms=200 max_retries=8 reopen_delay_ms=100
demo_client[robust]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[robust]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[robust]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[robust]: read[2] retry 1/8 errno=4 (Interrupted function call)
demo_client[robust]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[robust]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[robust]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=robust completed=6/6 retries=1 reopens=0 status=PASS
standin replay: shutdown requests_served=9 mismatches=0 faults=1 delays=0 unblocks=1 drained=0 stale_pulses=0 vanishes=0 recoveries=0
standin test: verdict=PASS scenario=demo_hang_on_read_3 client_exit=0 requests=9 mismatches=0 faults=1 unblocks=1 drained=0 pending_remaining=0 report=/tmp/secpol_pass.html
demo_client: path=naive dev=/dev/sensor0 reads=6
demo_client[naive]: open(/dev/sensor0) failed errno=1 (Operation not permitted)
denied_client_rc=1
demo_client: path=naive dev=/dev/sensor0 reads=6
demo_client[naive]: read[0] seq=0 ch0=0 ch1=331 status=0x00000000
demo_client[naive]: read[1] seq=1 ch0=37 ch1=432 status=0x00000000
demo_client[naive]: read[2] seq=2 ch0=75 ch1=659 status=0x00000000
demo_client[naive]: read[3] seq=3 ch0=100 ch1=800 status=0x00000000
demo_client[naive]: read[4] seq=4 ch0=131 ch1=127 status=0x00000000
demo_client[naive]: read[5] seq=5 ch0=162 ch1=657 status=0x00000000
demo_client: path=naive completed=6/6 status=PASS
```

**If this fails (or scope note):**
- **Scope:** Only processes explicitly launched under `on -T <type>` are confined; `default` stays permissive, and backend `--target` path protection during `standin record` was **not verified**.
- If the second SSH session is refused after `secpolpush`, do not close your active shell/serial console — reboot the VM to revert cleanly to `policy id:0`, or restore the cold `output_snapshot_*` copy from Step 0.
