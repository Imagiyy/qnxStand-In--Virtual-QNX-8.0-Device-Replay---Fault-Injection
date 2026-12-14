# CI Pipeline Integration Guide

Stand-In separates **Host CI** (Linux portability/sanitizers, running on standard GitHub-hosted runners in [.github/workflows/ci.yml](../.github/workflows/ci.yml)) from **QNX Target CI** (real QNX 8.0 kernel IPC tests, running on a self-hosted Linux runner with QNX SDP 8.0 + QEMU KVM or hardware target).

---

## Exit Codes (`standin test`)

| Code | Meaning | Pipeline Action |
|---|---|---|
| `0` | Scenario **PASS** (`expect:`, output contracts, `pidin` cleanliness met) | Pass build gate |
| `1` | Scenario **FAIL** (client hang/crash/wrong exit, mismatch, unblock unmet, contract violation, leaked rcvids) | Fail build & publish JUnit/HTML report |
| `2` | Harness / configuration error (invalid CLI args, bad YAML, failed mount) | Fail job as infrastructure/config error |

---

## Runnable Shell CI Script (Boot VM → Test → JUnit Gate)

Run on a single **`[HOST]`** terminal or CI runner (`bash`/`sh`) — this script boots QEMU headless (`mkqnximage --run=-h`) and tears it down on exit, so no separate Terminal 1 console is needed.

```sh
#!/bin/sh
set -eu

. ~/qnx800/qnxsdp-env.sh

# 1. Host checks + QNX x86_64 cross-build
make test-host qnx

# 2. Boot QEMU headless (assumes image created in ~/qnx_target)
(cd ~/qnx_target && mkqnximage --run=-h)
trap '(cd ~/qnx_target && mkqnximage --stop) >/dev/null 2>&1 || true' EXIT

# Wait for SSH readiness on target VM
TARGET_HOST="${TARGET_HOST:-fe80::5054:ff:fea4:560%br0}"
SCP_HOST="[${TARGET_HOST}]"
i=0
while [ "$i" -lt 30 ]; do
  if ssh -o ConnectTimeout=2 -o BatchMode=yes "root@${TARGET_HOST}" "uname -a" >/dev/null 2>&1; then
    break
  fi
  sleep 1
  i=$((i + 1))
done

# 3. Synthesize & deploy binaries + traces + faults
./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
python3 tools/fault_synth.py --input /tmp/session.jsonl --trace tests/data/sensor_session.bin --out-dir /tmp/synth_faults
make deploy QNX_IP="${TARGET_HOST}"
scp -O /tmp/synth_faults/*.yaml "root@${SCP_HOST}:/tmp/synth_faults/"

# 4. Run full 53-case QNX suite and pull JUnit/HTML artifacts
mkdir -p build/ci_artifacts
set +e
ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"
ci_rc=$?
set -e
scp -O "root@${SCP_HOST}:/tmp/ci_reports/*.xml" "root@${SCP_HOST}:/tmp/ci_reports/*.html" build/ci_artifacts/ || true
exit "${ci_rc}"
```

---

## Example Self-Hosted GitHub Actions Job (`qnx-target-ci`)

```yaml
jobs:
  qnx-target-ci:
    runs-on: [self-hosted, linux, qnx800]
    steps:
      - uses: actions/checkout@v4
      - name: Run QNX 8.0 target fault-injection suite
        env:
          TARGET_HOST: fe80::5054:ff:fea4:560%br0
        run: |
          . ~/qnx800/qnxsdp-env.sh
          make test-host qnx deploy QNX_IP="${TARGET_HOST}"
          ./build/host/standin_host dump --trace tests/data/sensor_session.bin --json > /tmp/session.jsonl
          python3 tools/fault_synth.py --input /tmp/session.jsonl --trace tests/data/sensor_session.bin --out-dir /tmp/synth_faults
          scp -O /tmp/synth_faults/*.yaml "root@[${TARGET_HOST}]:/tmp/synth_faults/"
          mkdir -p build/ci_artifacts
          ssh "root@${TARGET_HOST}" "sh /tmp/run_ci_suite.sh"
      - name: Archive JUnit XML and HTML reports
        if: always()
        uses: actions/upload-artifact@v4
        with:
          name: qnx-ci-reports
          path: build/ci_artifacts/
```

---

## Sample `--junit` XML Output (Observed on `demo_hang_on_read_3` Naive Client)

```xml
<?xml version="1.0" encoding="UTF-8"?>
<testsuites tests="1" failures="1" errors="0">
  <testsuite name="demo_hang_on_read_3" tests="1" failures="1" errors="0">
    <testcase classname="standin" name="demo_hang_on_read_3">
      <failure message="watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0" type="StandInFailure">watchdog timeout reached (replay drained ENODEV); require_unblock=true but unblocks=0
command: /tmp/demo_client --naive /dev/sensor0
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
