#!/bin/sh
# SPDX-License-Identifier: MIT
# Stand-In QNX 8.0 target quickstart: runs Steps 1-4 end-to-end on the VM.

STANDIN=${STANDIN:-/tmp/standin}
SENSOR_REAL=${SENSOR_REAL:-/tmp/sensor_real}
DEMO_CLIENT=${DEMO_CLIENT:-/tmp/demo_client}
OUT_DIR=${OUT_DIR:-/tmp/quickstart_out}
FAULTS_DIR=${FAULTS_DIR:-/tmp/faults}

cleanup() {
    slay -f standin >/dev/null 2>&1 || true
    slay -f demo_client >/dev/null 2>&1 || true
    slay -f sensor_real >/dev/null 2>&1 || true
}

wait_gone() {
    p=$1
    n=0
    while [ -e "$p" ] && [ "$n" -lt 30 ]; do
        sleep 1
        n=$((n + 1))
    done
}

mkdir -p "${OUT_DIR}"
cleanup
sleep 1

echo "=== Step 1: Run sensor_real and verify direct client output ==="
"${SENSOR_REAL}" > "${OUT_DIR}/sensor_real.log" 2>&1 &
waitfor /dev/sensor_real 3 >/dev/null 2>&1 || true
"${DEMO_CLIENT}" --naive /dev/sensor_real | tee "${OUT_DIR}/direct.out" || {
    echo "quickstart: step 1 failed" >&2
    cleanup
    exit 1
}

echo ""
echo "=== Step 2: Record through standin record (/dev/sensor_rec -> /dev/sensor_real) ==="
"${STANDIN}" record --target /dev/sensor_real --mount /dev/sensor_rec --out "${OUT_DIR}/demo_trace.bin" > "${OUT_DIR}/record.log" 2>&1 &
waitfor /dev/sensor_rec 3 >/dev/null 2>&1 || true
"${DEMO_CLIENT}" --naive /dev/sensor_rec > "${OUT_DIR}/rec_client.out" || {
    echo "quickstart: step 2 client failed" >&2
    cleanup
    exit 1
}
slay standin >/dev/null 2>&1 || true
wait_gone /dev/sensor_rec
slay -f standin >/dev/null 2>&1 || true
"${STANDIN}" dump --trace "${OUT_DIR}/demo_trace.bin"

echo ""
echo "=== Step 3: Kill sensor_real and replay offline with zero diff ==="
slay -f sensor_real >/dev/null 2>&1 || true
wait_gone /dev/sensor_real
"${STANDIN}" replay --trace "${OUT_DIR}/demo_trace.bin" --mount /dev/sensor0 --eof=error -v > "${OUT_DIR}/replay.log" 2>&1 &
waitfor /dev/sensor0 3 >/dev/null 2>&1 || true
"${DEMO_CLIENT}" --naive /dev/sensor0 > "${OUT_DIR}/replay_client.out" || {
    echo "quickstart: step 3 client failed" >&2
    cleanup
    exit 1
}
slay standin >/dev/null 2>&1 || true
wait_gone /dev/sensor0
slay -f standin >/dev/null 2>&1 || true

grep '^demo_client\[' "${OUT_DIR}/rec_client.out" > "${OUT_DIR}/rec_samples.txt"
grep '^demo_client\[' "${OUT_DIR}/replay_client.out" > "${OUT_DIR}/replay_samples.txt"
if diff "${OUT_DIR}/rec_samples.txt" "${OUT_DIR}/replay_samples.txt"; then
    echo "IDENTICAL (direct recorded output matches offline replay)"
else
    echo "quickstart: step 3 diff mismatch" >&2
    cleanup
    exit 1
fi

echo ""
echo "=== Step 4: Inject hang on read #3 (naive FAIL vs robust PASS) ==="
"${STANDIN}" test --trace "${OUT_DIR}/demo_trace.bin" \
    --faults "${FAULTS_DIR}/hang_read3.yaml" \
    --cmd "${DEMO_CLIENT} --naive /dev/sensor0" \
    --eof=error --report "${OUT_DIR}/fail.html" \
    --json "${OUT_DIR}/fail.json" \
    --junit "${OUT_DIR}/fail.xml" --timeout-s 2
naive_rc=$?
echo "naive_rc=${naive_rc} (expected 1)"

"${STANDIN}" test --trace "${OUT_DIR}/demo_trace.bin" \
    --faults "${FAULTS_DIR}/hang_read3.yaml" \
    --cmd "${DEMO_CLIENT} --robust /dev/sensor0" \
    --eof=error --report "${OUT_DIR}/pass.html" \
    --json "${OUT_DIR}/pass.json" \
    --junit "${OUT_DIR}/pass.xml" --timeout-s 5
robust_rc=$?
echo "robust_rc=${robust_rc} (expected 0)"

cleanup
if [ "${naive_rc}" -ne 1 ] || [ "${robust_rc}" -ne 0 ]; then
    echo "quickstart: unexpected verdicts (naive=${naive_rc}, robust=${robust_rc})" >&2
    exit 1
fi

echo ""
echo "=== Quickstart complete: reports in ${OUT_DIR}/{fail,pass}.{html,json,xml} ==="
