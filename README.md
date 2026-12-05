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

## Prior Art

- Linux `umockdev` (`LD_PRELOAD`-based, Linux-only).
- `QSplintNX` (resource-manager interposition for security filtering on live drivers; Stand-In captures stateful traces and serves hardware-free virtual replacements).
- Commercial vECU/SIL tools targeting AUTOSAR; QEMU/Renode requiring hand-written peripheral models.

