# Stand-In

**Hardware-free record, replay, and deterministic fault injection for QNX 8.0 Resource Managers.**

> Status: Core modules, QNX Resource Managers, test harness, and runtime secpol isolation verified on host (ASan/UBSan) and QEMU x86_64 (QNX SDP 8.0).

## Target Environment

- **OS / Toolchain:** QNX SDP 8.0 (`qcc -Vgcc_ntox86_64`)
- **Target VM:** QEMU x86_64
- **Host tests:** `gcc` (`-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined`)

## Build

Source your QNX SDP 8.0 environment first (example path):

```sh
. ~/qnx800/qnxsdp-env.sh
```

Then build:

```sh
make host        # Host-portable core/ objects (zero QNX headers)
make test-host   # Host unit tests under ASan/UBSan
make qnx         # Cross-compile QNX 8.0 x86_64 binaries via qcc -Vgcc_ntox86_64
make deploy QNX_IP=<target-ip>
```

## M1 Risk Gate Quick Run (on QEMU x86_64)

After deploying to `/tmp/` on the QNX 8.0 target:

```sh
/tmp/sensor_real &
/tmp/standin_proxy --target /dev/sensor_real --mount /dev/sensor0 &
/tmp/test_client /dev/sensor_real > /tmp/direct.out
/tmp/test_client /dev/sensor0     > /tmp/proxy.out
diff /tmp/direct.out /tmp/proxy.out
```

## Single-Session Demo Trace & `demo_client` (M6b)

Record a single-session trace (`demo_client --naive` against `sensor_real` through `standin record`) so replay has `0` mismatches under normal, hang (`faults/hang_read3.yaml`), and vanish-recovery runs:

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

Validate `hang_read3.yaml` and run `--robust` under hang injection:

```sh
/tmp/standin replay --trace /tmp/demo_trace.bin --faults /tmp/hang_read3.yaml --check-faults
/tmp/standin replay --trace /tmp/demo_trace.bin --mount /dev/sensor0 --faults /tmp/hang_read3.yaml --eof=error -v > /tmp/demo_hang_robust.log 2>&1 &
sleep 1
/tmp/demo_client --robust /dev/sensor0
slay standin; sleep 1; slay -f standin
```

## Automated CI Runner: `standin test` (M6c)

- **Design constraint:** Replay/record Resource Managers use **no blocking calls in I/O handlers** (`delay` and `hang` faults park requests on a mutex-guarded pending queue and return `_RESMGR_NOREPLY` immediately).
- **Binary resolution:** `standin test` locates the `standin` binary via `--standin-bin <path>` if provided, otherwise `/proc/self/exefile` (QNX) / `/proc/self/exe`, with fallback to `argv[0]` / `PATH`.
- **Exit codes:**
  - `0`: Scenario `PASS` (`expect:` satisfied, `mismatches <= max_mismatches`, zero parked `rcvid`s remaining).
  - `1`: Scenario `FAIL` (writes HTML/JSON reports showing verdict reason prominently on the banner).
  - `2`: Harness error (bad CLI args, trace/YAML parse error, mount collision, replay startup failure, or report write failure; **exit `2` writes no report**).

```sh
/tmp/standin test --trace /tmp/demo_trace.bin --faults /tmp/hang_read3.yaml \
  --cmd "/tmp/demo_client --robust /dev/sensor0" \
  --report /tmp/pass.html --json /tmp/pass.json --timeout-s 5
```

## Runtime Security Policy Isolation (M6d, QNX 8.0)

[standin.pol](secpol/standin.pol) defines least-privilege QNX security types applied **strictly at runtime** (never baked into the boot IFS):

- `standin_t`: confined strictly to attaching `/dev/sensor0` (`allow_attach standin_t { /dev/sensor0 };`) with minimal runtime IPC/timer abilities.
- `standin_client_t`: permitted to connect to `standin_t` channels without `pathspace`.
- `standin_denied_t`: denied `pathspace` and denied IPC connections to `standin_t`.
- `default`: retains full system abilities + `allow_attach default /...;` + `allow_link default /...;` + `derive_type default privsep default;` so SSH (`sshd-auth`), `sensor_real`, and system daemons stay functional.

Compile on host and apply at runtime on target (takes effect until reboot):

```sh
make secpol
scp -O build/qnx/standin_secpol.bin "$QNX_TARGET/x86_64/bin/secpolpush" root@<target-ip>:/tmp/
# On QNX target:
ln -sPf /tmp/standin_secpol.bin /proc/boot/secpol.bin
/tmp/secpolpush /tmp/standin_secpol.bin
secpol -Q   # prints policy id:1
```

Verified target behavior under active `policy id:1`:
- **Attach restriction (`standin_t`):** `on -T standin_t /tmp/standin replay --mount /dev/forbidden0 ...` failed at attach (`resmgr_attach: Permission denied`, exit `1`), whereas `/dev/sensor0` succeeded.
- **Denied client IPC (`standin_denied_t`):** `on -T standin_denied_t /tmp/demo_client --naive /dev/sensor0` failed at open (`open(/dev/sensor0) failed errno=1 (Operation not permitted)`, `EPERM`, exit `1`), while `on -T standin_client_t` passed.
- **Confined `standin test` (`standin_t`):** `on -T standin_t /tmp/standin test ...` passed end-to-end (`verdict=PASS`, exit `0`, `mismatches=0`, `unblocks=1`).

**Scope notes:**
- Only processes explicitly launched under `on -T <type>` (`standin_t`, `standin_client_t`, `standin_denied_t`) are confined.
- The `default` type stays permissive (`allow_attach default /...;`, `allow_link default /...;`, full abilities) so existing daemons (`sshd`, `sensor_real`, root shells) continue running unmodified.
- Backend-path protection (confining `--target` driver paths during `standin record` or protecting arbitrary backend servers) was **NOT verified**.

## Prior Art

- Linux `umockdev` (`LD_PRELOAD`-based, Linux-only).
- `QSplintNX` (resource-manager interposition for security filtering on live drivers; Stand-In captures stateful traces and serves hardware-free virtual replacements).
- Commercial vECU/SIL tools targeting AUTOSAR; QEMU/Renode requiring hand-written peripheral models.

