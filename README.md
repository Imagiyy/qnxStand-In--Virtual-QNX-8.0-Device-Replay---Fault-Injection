# Stand-In

**Hardware-free record, replay, and deterministic fault injection for QNX 8.0 Resource Managers.**

> Status: M0/M1 Risk Gate skeleton. Only components verified on target are claimed.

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

## Prior Art

- Linux `umockdev` (`LD_PRELOAD`-based, Linux-only).
- `QSplintNX` (resource-manager interposition for security filtering on live drivers; Stand-In captures stateful traces and serves hardware-free virtual replacements).
- Commercial vECU/SIL tools targeting AUTOSAR; QEMU/Renode requiring hand-written peripheral models.

