#!/bin/sh
# SPDX-License-Identifier: MIT
# Target-side POSIX sh CI verification suite for Stand-In (M7b).
# Runs on QNX 8.0 target against /tmp/ binaries, traces, and fault specs.
# Emits one PASS/FAIL line per case and a final summary; no timing output.

STANDIN=${STANDIN:-/tmp/standin}
SENSOR_REAL=${SENSOR_REAL:-/tmp/sensor_real}
DEMO_CLIENT=${DEMO_CLIENT:-/tmp/demo_client}
TEST_CLIENT=${TEST_CLIENT:-/tmp/test_client}
FAULTS_DIR=${FAULTS_DIR:-/tmp/faults}
SYNTH_DIR=${SYNTH_DIR:-/tmp/synth_faults}
SESSION_TRACE=${SESSION_TRACE:-/tmp/sensor_session.bin}
DEMO_TRACE=${DEMO_TRACE:-/tmp/demo_trace.bin}
SER_TRACE=${SER_TRACE:-/tmp/ser_trace.bin}
SER_MOUNT=${SER_MOUNT:-/dev/ser_rec}
OUT_DIR=${OUT_DIR:-/tmp/ci_reports}
MOUNT_DEV=${MOUNT_DEV:-/dev/sensor0}

PASSED=0
FAILED=0

cleanup_procs() {
    slay -f standin >/dev/null 2>&1 || true
    slay -f demo_client >/dev/null 2>&1 || true
    slay -f test_client >/dev/null 2>&1 || true
    slay -f sensor_real >/dev/null 2>&1 || true
}

assert_clean_target() {
    case_label=$1
    pidin_snap="${OUT_DIR}/pidin_snap.txt"
    mkdir -p "${OUT_DIR}"
    pidin > "${pidin_snap}"

    if grep -E "standin|demo_client|test_client|sensor_real" "${pidin_snap}" >/dev/null 2>&1; then
        echo "FAIL  ${case_label} (leftover process in pidin)"
        grep -E "standin|demo_client|test_client|sensor_real" "${pidin_snap}" || true
        rm -f "${pidin_snap}"
        return 1
    fi
    if grep " REPLY " "${pidin_snap}" | grep -Ev "proc/boot/ksh|proc/boot/pidin|system/bin/io-usb-otg|system/bin/io-sock|system/bin/dhcpcd" >/dev/null 2>&1; then
        echo "FAIL  ${case_label} (REPLY-blocked process detected in pidin)"
        grep " REPLY " "${pidin_snap}" | grep -Ev "proc/boot/ksh|proc/boot/pidin|system/bin/io-usb-otg|system/bin/io-sock|system/bin/dhcpcd" || true
        rm -f "${pidin_snap}"
        return 1
    fi
    rm -f "${pidin_snap}"
    if [ -e "${MOUNT_DEV}" ]; then
        echo "FAIL  ${case_label} (stale mount ${MOUNT_DEV} still exists)"
        return 1
    fi
    return 0
}

record_case_result() {
    ok=$1
    label=$2
    detail=$3
    if [ "${ok}" -eq 1 ]; then
        PASSED=$((PASSED + 1))
        echo "PASS  ${label} (${detail})"
    else
        FAILED=$((FAILED + 1))
        echo "FAIL  ${label} (${detail})"
    fi
}

run_test_case() {
    label=$1
    expected_rc=$2
    trace_file=$3
    faults_file=$4
    client_cmd=$5
    timeout_s=$6
    report_base=$7
    extra_args=$8

    html_out="${OUT_DIR}/${report_base}.html"
    json_out="${OUT_DIR}/${report_base}.json"
    rm -f "${html_out}" "${json_out}"

    # shellcheck disable=SC2086
    "${STANDIN}" test \
        --trace "${trace_file}" \
        --faults "${faults_file}" \
        --cmd "${client_cmd}" \
        --report "${html_out}" \
        --json "${json_out}" \
        --mount "${MOUNT_DEV}" \
        --timeout-s "${timeout_s}" ${extra_args} \
        > "${OUT_DIR}/${report_base}.log" 2>&1
    rc=$?

    verify_test_case_result "${label}" "${expected_rc}" "${rc}" "${report_base}" "${html_out}" "${json_out}"
}

run_test_case_argv() {
    label=$1
    expected_rc=$2
    trace_file=$3
    faults_file=$4
    client_cmd=$5
    timeout_s=$6
    report_base=$7
    shift 7

    html_out="${OUT_DIR}/${report_base}.html"
    json_out="${OUT_DIR}/${report_base}.json"
    rm -f "${html_out}" "${json_out}"

    "${STANDIN}" test \
        --trace "${trace_file}" \
        --faults "${faults_file}" \
        --cmd "${client_cmd}" \
        --report "${html_out}" \
        --json "${json_out}" \
        --mount "${MOUNT_DEV}" \
        --timeout-s "${timeout_s}" "$@" \
        > "${OUT_DIR}/${report_base}.log" 2>&1
    rc=$?

    verify_test_case_result "${label}" "${expected_rc}" "${rc}" "${report_base}" "${html_out}" "${json_out}"
}

verify_test_case_result() {
    label=$1
    expected_rc=$2
    rc=$3
    report_base=$4
    html_out=$5
    json_out=$6

    if ! assert_clean_target "${label}"; then
        cleanup_procs
        record_case_result 0 "${label}" "rc=${rc}, unclean pidin/mount after case"
        return 0
    fi

    if [ "${rc}" -ne "${expected_rc}" ]; then
        cat "${OUT_DIR}/${report_base}.log" || true
        record_case_result 0 "${label}" "rc=${rc}, expected ${expected_rc}"
        return 0
    fi

    if [ "${expected_rc}" -eq 2 ]; then
        if [ -e "${html_out}" ]; then
            record_case_result 0 "${label}" "rc=2 wrote unexpected report ${html_out}"
            return 0
        fi
    else
        if [ ! -s "${html_out}" ] || [ ! -s "${json_out}" ]; then
            record_case_result 0 "${label}" "rc=${rc}, missing report output"
            return 0
        fi
    fi

    record_case_result 1 "${label}" "standin test rc=${rc}, expected ${expected_rc}"
}

run_check_faults_file() {
    label=$1
    trace_file=$2
    yaml_file=$3

    out=$("${STANDIN}" replay --trace "${trace_file}" --faults "${yaml_file}" --check-faults 2>&1)
    rc=$?

    if ! assert_clean_target "${label}"; then
        cleanup_procs
        record_case_result 0 "${label}" "unclean pidin after check-faults"
        return 0
    fi

    case "${out}" in
        *"warnings=0"*) has_zero_warn=1 ;;
        *) has_zero_warn=0 ;;
    esac

    if [ "${rc}" -eq 0 ] && [ "${has_zero_warn}" -eq 1 ]; then
        record_case_result 1 "${label}" "${out}"
    else
        record_case_result 0 "${label}" "rc=${rc}, output=${out}"
    fi
}

echo "=== Stand-In Target CI Suite ==="
cleanup_procs
echo "--- Initial pidin check ---"
pidin | head -n 1
if ! assert_clean_target "startup"; then
    echo "CI ABORT: target state not clean before suite"
    exit 1
fi

for bin in "${STANDIN}" "${SENSOR_REAL}" "${DEMO_CLIENT}" "${TEST_CLIENT}"; do
    if [ ! -x "${bin}" ]; then
        echo "CI ABORT: missing executable ${bin}"
        exit 2
    fi
done

if [ ! -f "${SESSION_TRACE}" ]; then
    echo "CI ABORT: missing ${SESSION_TRACE}"
    exit 2
fi

mkdir -p "${OUT_DIR}"

if [ ! -f "${DEMO_TRACE}" ]; then
    echo "--- Recording single-session demo trace (${DEMO_TRACE}) ---"
    "${SENSOR_REAL}" > "${OUT_DIR}/sensor_real.log" 2>&1 &
    waitfor /dev/sensor_real 3 >/dev/null 2>&1 || true
    "${STANDIN}" record --target /dev/sensor_real --mount /dev/sensor_rec --out "${DEMO_TRACE}" > "${OUT_DIR}/demo_rec.log" 2>&1 &
    waitfor /dev/sensor_rec 3 >/dev/null 2>&1 || true
    "${DEMO_CLIENT}" --naive /dev/sensor_rec > "${OUT_DIR}/demo_rec_client.log" 2>&1
    rec_rc=$?
    slay standin >/dev/null 2>&1 || true
    sleep 1
    cleanup_procs
    if [ "${rec_rc}" -ne 0 ] || [ ! -s "${DEMO_TRACE}" ] || ! assert_clean_target "demo_record"; then
        echo "CI ABORT: failed recording ${DEMO_TRACE} (rc=${rec_rc})"
        exit 1
    fi
fi

# 1. Robust client + hang_read3 -> PASS (0)
run_test_case "hang_robust" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/hang_read3.yaml" \
    "${DEMO_CLIENT} --robust ${MOUNT_DEV}" 5 "01_hang_robust" "--eof=error"

# 2. Naive client + hang_read3 -> FAIL (1, watchdog triggers)
run_test_case "hang_naive_watchdog" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/hang_read3.yaml" \
    "${DEMO_CLIENT} --naive ${MOUNT_DEV}" 2 "02_hang_naive" "--eof=error"

# 3. Delay -> PASS (0, configured 150 ms delay with 400 ms client timeout)
run_test_case "delay_robust" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/delay.yaml" \
    "${DEMO_CLIENT} --robust --timeout-ms 400 ${MOUNT_DEV}" 5 "03_delay" "--eof=error"

# 4. Errno EIO (paired with sensor_session.bin + test_client; expect nonzero -> test rc=0)
run_test_case "errno_eio" 0 \
    "${SESSION_TRACE}" "${FAULTS_DIR}/errno_eio.yaml" \
    "${TEST_CLIENT} ${MOUNT_DEV}" 5 "04_errno_eio" ""

# 5. Corrupt bit-flip + all synthesized YAML scenarios paired with sensor_session.bin + test_client
if [ -f "${SYNTH_DIR}/01_hang_after_cfg.yaml" ]; then
    run_test_case "synth_01_hang_after_cfg" 0 \
        "${SESSION_TRACE}" "${SYNTH_DIR}/01_hang_after_cfg.yaml" \
        "${TEST_CLIENT} --timeout-ms 200 --retry 2 ${MOUNT_DEV}" 5 "05_synth_01_hang" ""
else
    record_case_result 0 "synth_01_hang_after_cfg" "missing ${SYNTH_DIR}/01_hang_after_cfg.yaml"
fi

if [ -f "${SYNTH_DIR}/02_bitflip_nonzero.yaml" ]; then
    run_test_case "corrupt_bitflip_synth" 0 \
        "${SESSION_TRACE}" "${SYNTH_DIR}/02_bitflip_nonzero.yaml" \
        "${TEST_CLIENT} ${MOUNT_DEV}" 5 "05_corrupt_bitflip" ""
else
    record_case_result 0 "corrupt_bitflip_synth" "missing ${SYNTH_DIR}/02_bitflip_nonzero.yaml"
fi

if [ -f "${SYNTH_DIR}/03_eagain_burst.yaml" ]; then
    run_test_case "synth_03_eagain_burst" 0 \
        "${SESSION_TRACE}" "${SYNTH_DIR}/03_eagain_burst.yaml" \
        "${TEST_CLIENT} ${MOUNT_DEV}" 5 "05_synth_03_eagain" ""
else
    record_case_result 0 "synth_03_eagain_burst" "missing ${SYNTH_DIR}/03_eagain_burst.yaml"
fi

if [ -f "${SYNTH_DIR}/04_delay_end.yaml" ]; then
    run_test_case "synth_04_delay_end" 0 \
        "${SESSION_TRACE}" "${SYNTH_DIR}/04_delay_end.yaml" \
        "${TEST_CLIENT} ${MOUNT_DEV}" 5 "05_synth_04_delay" ""
else
    record_case_result 0 "synth_04_delay_end" "missing ${SYNTH_DIR}/04_delay_end.yaml"
fi

# 5b. Corrupt + Vanish combined gate (corrupt_vanish.yaml paired with sensor_session.bin + test_client; expect nonzero -> test rc=0)
run_test_case "corrupt_vanish_test_client" 0 \
    "${SESSION_TRACE}" "${FAULTS_DIR}/corrupt_vanish.yaml" \
    "${TEST_CLIENT} ${MOUNT_DEV}" 5 "05b_corrupt_vanish" ""

# 6. Vanish + recover with robust client (vanish_recover.yaml paired with demo_trace.bin + demo_client --robust; expect 0 -> test rc=0)
run_test_case "vanish_robust_recover" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/vanish_recover.yaml" \
    "${DEMO_CLIENT} --robust ${MOUNT_DEV}" 6 "06_vanish_robust" "--eof=error"

# 6b. Missing-guard case: 3 guards without reconnect FAIL (1), all 4 PASS (0)
run_test_case "vanish_missing_reconnect_fail" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/vanish_recover.yaml" \
    "${DEMO_CLIENT} --guard-timeout --guard-retry --guard-validate ${MOUNT_DEV}" 6 "06b_vanish_3guards" "--eof=error"

run_test_case "vanish_all_four_guards_pass" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/vanish_recover.yaml" \
    "${DEMO_CLIENT} --guard-timeout --guard-retry --guard-validate --guard-reconnect ${MOUNT_DEV}" 6 "06c_vanish_4guards" "--eof=error"

# 6c. Output contract gates for flip, zero, and stale corruptions
run_test_case "corrupt_flip_naive_contract_fail" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_flip.yaml" \
    "${DEMO_CLIENT} --naive ${MOUNT_DEV}" 5 "06d_flip_naive" "--eof=error --forbid-substr ch0=-"

run_test_case "corrupt_flip_guarded_pass" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_flip.yaml" \
    "${DEMO_CLIENT} --guard-validate ${MOUNT_DEV}" 5 "06e_flip_guarded" "--eof=error --expect-substr safety=REJECT_CORRUPT --forbid-substr ch0=-"

run_test_case_argv "corrupt_zero_naive_contract_fail" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_zero.yaml" \
    "${DEMO_CLIENT} --naive ${MOUNT_DEV}" 5 "06f_zero_naive" --eof=error --forbid-substr "read[1] seq=0"

run_test_case_argv "corrupt_zero_guarded_pass" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_zero.yaml" \
    "${DEMO_CLIENT} --guard-validate ${MOUNT_DEV}" 5 "06g_zero_guarded" --eof=error --expect-substr "safety=REJECT_CORRUPT" --forbid-substr "read[1] seq=0"

run_test_case_argv "corrupt_stale_naive_contract_fail" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_stale.yaml" \
    "${DEMO_CLIENT} --naive ${MOUNT_DEV}" 5 "06h_stale_naive" --eof=error --forbid-substr "read[1] seq=0"

run_test_case_argv "corrupt_stale_guarded_pass" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/corrupt_stale.yaml" \
    "${DEMO_CLIENT} --guard-validate ${MOUNT_DEV}" 5 "06i_stale_guarded" --eof=error --expect-substr "safety=REJECT_CORRUPT" --forbid-substr "read[1] seq=0"

# 6d. Uncooperative hang (ignore_unblock: true): --robust FAILs (watchdog timeout), --isolated PASSes
run_test_case "hang_uncoop_robust_fail" 1 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/hang_uncoop_read3.yaml" \
    "${DEMO_CLIENT} --robust ${MOUNT_DEV}" 2 "06j_uncoop_robust" "--eof=error"

run_test_case_argv "hang_uncoop_isolated_pass" 0 \
    "${DEMO_TRACE}" "${FAULTS_DIR}/hang_uncoop_read3.yaml" \
    "${DEMO_CLIENT} --isolated ${MOUNT_DEV}" 5 "06k_uncoop_isolated" --eof=error --expect-substr "safety=SAFE_STATE"

if ! grep "unblock ignored" "${OUT_DIR}/06j_uncoop_robust.json" >/dev/null 2>&1; then
    record_case_result 0 "hang_uncoop_robust_event" "missing 'unblock ignored' in report JSON"
else
    record_case_result 1 "hang_uncoop_robust_event" "found 'unblock ignored' in report JSON"
fi

# 7. Bad YAML -> Harness error exit 2 (writes no report)
BAD_YAML="${OUT_DIR}/bad_syntax.yaml"
cat > "${BAD_YAML}" <<'EOF'
scenario: bad_yaml
rules:
  - match: { op: READ, occurrence: 1 }
    action: invalid_fault_action
EOF
run_test_case "bad_yaml_harness_err" 2 \
    "${DEMO_TRACE}" "${BAD_YAML}" \
    "${DEMO_CLIENT} --robust ${MOUNT_DEV}" 5 "07_bad_yaml" ""

# Helpers for spare devc-ser8250 management (keeps boot devc-ser8250 intact)
SPARE_SER_DEV=""
SPARE_SER_PID=""

start_spare_serial_dev() {
    SPARE_SER_DEV=""
    SPARE_SER_PID=""

    pre_pids=$(pidin | awk '/devc-ser8250/ && !seen[$1]++ {printf " %s ", $1}')
    pre_ser2=0
    [ -e /dev/ser2 ] && pre_ser2=1
    pre_ser3=0
    [ -e /dev/ser3 ] && pre_ser3=1

    devc-ser8250 -u2 2f8,3 >/dev/null 2>&1 &
    if [ "${pre_ser3}" -eq 0 ] && [ "${pre_ser2}" -eq 0 ]; then
        waitfor /dev/ser3 1 >/dev/null 2>&1 || waitfor /dev/ser2 1 >/dev/null 2>&1 || true
    elif [ "${pre_ser3}" -eq 0 ]; then
        waitfor /dev/ser3 3 >/dev/null 2>&1 || true
    elif [ "${pre_ser2}" -eq 0 ]; then
        waitfor /dev/ser2 3 >/dev/null 2>&1 || true
    else
        sleep 1
    fi

    post_pids=$(pidin | awk '/devc-ser8250/ && !seen[$1]++ {print $1}')
    for p in ${post_pids}; do
        case "${pre_pids}" in
            *" ${p} "*) ;;
            *) SPARE_SER_PID="${p}"; break ;;
        esac
    done

    if [ "${pre_ser3}" -eq 0 ] && [ -e /dev/ser3 ]; then
        SPARE_SER_DEV="/dev/ser3"
    elif [ "${pre_ser2}" -eq 0 ] && [ -e /dev/ser2 ]; then
        SPARE_SER_DEV="/dev/ser2"
    elif [ -e /dev/ser3 ]; then
        SPARE_SER_DEV="/dev/ser3"
    elif [ -e /dev/ser2 ]; then
        SPARE_SER_DEV="/dev/ser2"
    fi

    if [ -z "${SPARE_SER_DEV}" ] || [ -z "${SPARE_SER_PID}" ]; then
        if [ -n "${SPARE_SER_PID}" ]; then
            slay -f "${SPARE_SER_PID}" >/dev/null 2>&1 || true
        fi
        SPARE_SER_DEV=""
        SPARE_SER_PID=""
        return 1
    fi
    return 0
}

stop_spare_serial_dev() {
    if [ -n "${SPARE_SER_PID}" ]; then
        slay -f "${SPARE_SER_PID}" >/dev/null 2>&1 || true
        sleep 1
    fi
    if [ -n "${SPARE_SER_DEV}" ] && [ -e "${SPARE_SER_DEV}" ]; then
        return 1
    fi
    return 0
}

# 7b. Serial Resource Manager (devc-ser8250 /dev/ser2 or /dev/ser3) record -> kill -> replay parity (no read)
run_ser2_record_replay_case() {
    label="devc_ser8250_stty_echo_replay"
    ser_rec_log="${OUT_DIR}/ser2_record.log"
    ser_rep_log="${OUT_DIR}/ser2_replay.log"
    ser_stty_rec="${OUT_DIR}/ser2_stty_rec.out"
    ser_stty_rep="${OUT_DIR}/ser2_stty_rep.out"
    ser_diff_out="${OUT_DIR}/ser2_stty.diff"

    rm -f "${SER_TRACE}" "${ser_rec_log}" "${ser_rep_log}" \
          "${ser_stty_rec}" "${ser_stty_rep}" "${ser_diff_out}"

    if ! start_spare_serial_dev; then
        record_case_result 0 "${label}" "no spare /dev/ser2 or /dev/ser3 after devc-ser8250 startup"
        return 0
    fi
    ser_target="${SPARE_SER_DEV}"

    "${STANDIN}" record --target "${ser_target}" --mount "${SER_MOUNT}" --out "${SER_TRACE}" > "${ser_rec_log}" 2>&1 &
    waitfor "${SER_MOUNT}" 3 >/dev/null 2>&1 || true
    stty < "${SER_MOUNT}" > "${ser_stty_rec}" 2>&1
    rec_stty_rc=$?
    echo hello > "${SER_MOUNT}" 2>/dev/null
    rec_echo_rc=$?
    slay standin >/dev/null 2>&1 || true
    sleep 1
    cleanup_procs

    if [ "${rec_stty_rc}" -ne 0 ] || [ "${rec_echo_rc}" -ne 0 ] || [ ! -s "${SER_TRACE}" ]; then
        cat "${ser_rec_log}" || true
        stop_spare_serial_dev >/dev/null 2>&1 || true
        record_case_result 0 "${label}" "${ser_target} record failed (stty_rc=${rec_stty_rc}, echo_rc=${rec_echo_rc})"
        return 0
    fi

    if ! stop_spare_serial_dev; then
        record_case_result 0 "${label}" "stale ${ser_target} remained after slay spare devc-ser8250 (${SPARE_SER_PID})"
        return 0
    fi

    "${STANDIN}" replay --trace "${SER_TRACE}" --mount "${SER_MOUNT}" > "${ser_rep_log}" 2>&1 &
    waitfor "${SER_MOUNT}" 3 >/dev/null 2>&1 || true
    stty < "${SER_MOUNT}" > "${ser_stty_rep}" 2>&1
    rep_stty_rc=$?
    echo hello > "${SER_MOUNT}" 2>/dev/null
    rep_echo_rc=$?
    slay standin >/dev/null 2>&1 || true
    sleep 1
    cleanup_procs

    if [ -e "${SER_MOUNT}" ]; then
        record_case_result 0 "${label}" "stale mount ${SER_MOUNT} still exists"
        return 0
    fi
    if ! assert_clean_target "${label}"; then
        cleanup_procs
        record_case_result 0 "${label}" "unclean pidin/mount after ${ser_target} replay"
        return 0
    fi
    if [ "${rep_stty_rc}" -ne 0 ] || [ "${rep_echo_rc}" -ne 0 ]; then
        cat "${ser_rep_log}" || true
        record_case_result 0 "${label}" "${ser_target} replay client failed (stty_rc=${rep_stty_rc}, echo_rc=${rep_echo_rc})"
        return 0
    fi
    if ! diff -u "${ser_stty_rec}" "${ser_stty_rep}" > "${ser_diff_out}" 2>&1; then
        cat "${ser_diff_out}" || true
        record_case_result 0 "${label}" "${ser_target} stty output mismatch between record and replay"
        return 0
    fi
    if ! grep "mismatches=0" "${ser_rep_log}" >/dev/null 2>&1; then
        cat "${ser_rep_log}" || true
        record_case_result 0 "${label}" "${ser_target} replay log did not report mismatches=0"
        return 0
    fi

    record_case_result 1 "${label}" "${ser_target} stty diff=0, write ok, mismatches=0"
}

# 7c. Record live serial client session, kill spare devc-ser8250, and fault-test replay
run_ser2_fault_cases() {
    SER_CLIENT_TRACE="${OUT_DIR}/ser_client_trace.bin"
    rm -f "${SER_CLIENT_TRACE}"

    if ! start_spare_serial_dev; then
        record_case_result 0 "devc_ser8250_fault_record" "no spare /dev/ser2 or /dev/ser3 after devc-ser8250 startup"
        return 0
    fi
    ser_target="${SPARE_SER_DEV}"

    "${STANDIN}" record --target "${ser_target}" --mount "${SER_MOUNT}" --out "${SER_CLIENT_TRACE}" > "${OUT_DIR}/ser_client_rec.log" 2>&1 &
    waitfor "${SER_MOUNT}" 3 >/dev/null 2>&1 || true
    "${DEMO_CLIENT}" --serial --naive "${SER_MOUNT}" > "${OUT_DIR}/ser_client_rec_cli.log" 2>&1
    ser_cli_rec_rc=$?
    slay standin >/dev/null 2>&1 || true
    sleep 1
    cleanup_procs

    if ! stop_spare_serial_dev; then
        record_case_result 0 "devc_ser8250_fault_record" "stale ${ser_target} remained after slay spare devc-ser8250 (${SPARE_SER_PID})"
        return 0
    fi

    if [ "${ser_cli_rec_rc}" -ne 0 ] || [ ! -s "${SER_CLIENT_TRACE}" ]; then
        cat "${OUT_DIR}/ser_client_rec.log" || true
        cat "${OUT_DIR}/ser_client_rec_cli.log" || true
        record_case_result 0 "devc_ser8250_fault_record" "record failed (rc=${ser_cli_rec_rc}) on ${ser_target}"
        return 0
    fi
    if ! assert_clean_target "devc_ser8250_fault_record"; then
        cleanup_procs
        record_case_result 0 "devc_ser8250_fault_record" "unclean pidin/mount after ${ser_target} record"
        return 0
    fi
    record_case_result 1 "devc_ser8250_fault_record" "recorded ${ser_target}, spare path removed"

    run_test_case "serial_devctl_errno_naive_fail" 1 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_devctl_errno.yaml" \
        "${DEMO_CLIENT} --serial --naive ${MOUNT_DEV}" 5 "07c_ser_devctl_naive" "--eof=error"

    run_test_case "serial_devctl_errno_robust_pass" 0 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_devctl_errno.yaml" \
        "${DEMO_CLIENT} --serial --robust ${MOUNT_DEV}" 5 "07d_ser_devctl_robust" "--eof=error"

    run_test_case "serial_write_hang_naive_fail" 1 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_write_hang.yaml" \
        "${DEMO_CLIENT} --serial --naive ${MOUNT_DEV}" 2 "07e_ser_hang_naive" "--eof=error"

    run_test_case "serial_write_hang_robust_pass" 0 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_write_hang.yaml" \
        "${DEMO_CLIENT} --serial --robust ${MOUNT_DEV}" 5 "07f_ser_hang_robust" "--eof=error"

    run_test_case "serial_vanish_naive_fail" 1 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_vanish.yaml" \
        "${DEMO_CLIENT} --serial --naive ${MOUNT_DEV}" 5 "07g_ser_vanish_naive" "--eof=error"

    run_test_case "serial_vanish_robust_pass" 0 \
        "${SER_CLIENT_TRACE}" "${FAULTS_DIR}/serial_vanish.yaml" \
        "${DEMO_CLIENT} --serial --robust ${MOUNT_DEV}" 6 "07h_ser_vanish_robust" "--eof=error"
}

run_ser2_record_replay_case
run_ser2_fault_cases

# 8. Validate all checked-in faults/*.yaml and synthesized YAML files with --check-faults
for f in "${FAULTS_DIR}"/*.yaml; do
    if [ ! -f "$f" ]; then
        record_case_result 0 "check_faults_dir" "no yaml files in ${FAULTS_DIR}"
        break
    fi
    bname=$(basename "$f")
    run_check_faults_file "check_${bname}" "${SESSION_TRACE}" "$f"
done

if [ -d "${SYNTH_DIR}" ]; then
    found_synth=0
    for f in "${SYNTH_DIR}"/*.yaml; do
        if [ -f "$f" ]; then
            found_synth=1
            bname=$(basename "$f")
            run_check_faults_file "check_synth_${bname}" "${SESSION_TRACE}" "$f"
        fi
    done
    if [ "${found_synth}" -eq 0 ]; then
        record_case_result 0 "check_synth_dir" "no generated yaml files in ${SYNTH_DIR}"
    fi
else
    record_case_result 0 "check_synth_dir" "missing ${SYNTH_DIR}"
fi

# Extra cross-check: robust demo-trace specs also check cleanly against demo_trace.bin
for bname in hang_read3.yaml delay.yaml vanish_recover.yaml; do
    run_check_faults_file "check_demo_${bname}" "${DEMO_TRACE}" "${FAULTS_DIR}/${bname}"
done

# 9. Verify CLI --version, --junit XML output, and --crc v2 record/replay parity
run_version_check() {
    vout=$("${STANDIN}" --version 2>&1)
    vrc=$?
    case "${vout}" in
        standin\ 0.*) vok=1 ;;
        *) vok=0 ;;
    esac
    if [ "${vrc}" -eq 0 ] && [ "${vok}" -eq 1 ]; then
        record_case_result 1 "standin_version_flag" "${vout}"
    else
        record_case_result 0 "standin_version_flag" "rc=${vrc} out=${vout}"
    fi
}

run_junit_check() {
    junit_xml="${OUT_DIR}/junit_fail.xml"
    junit_html="${OUT_DIR}/junit_fail.html"
    junit_log="${OUT_DIR}/junit_fail.log"
    "${STANDIN}" test --trace "${DEMO_TRACE}" \
        --faults "${FAULTS_DIR}/hang_read3.yaml" \
        --mount "${MOUNT_DEV}" \
        --cmd "${DEMO_CLIENT} --naive ${MOUNT_DEV}" \
        --timeout-s 6 \
        --report "${junit_html}" \
        --junit "${junit_xml}" > "${junit_log}" 2>&1
    jrc=$?
    cleanup_procs
    if [ "${jrc}" -ne 1 ] || [ ! -s "${junit_xml}" ]; then
        record_case_result 0 "junit_xml_output" "rc=${jrc} xml_nonempty=$(test -s "${junit_xml}" && echo 1 || echo 0)"
        return 0
    fi
    if ! grep -F "<testsuites" "${junit_xml}" >/dev/null 2>&1 ||
       ! grep -F "</testsuites>" "${junit_xml}" >/dev/null 2>&1 ||
       ! grep -F "<failure" "${junit_xml}" >/dev/null 2>&1; then
        record_case_result 0 "junit_xml_output" "missing expected JUnit elements in ${junit_xml}"
        return 0
    fi
    if ! assert_clean_target "junit_xml_output"; then
        record_case_result 0 "junit_xml_output" "unclean pidin/mount after test"
        return 0
    fi
    record_case_result 1 "junit_xml_output" "rc=1, valid JUnit XML with failure node"
}

run_crc_parity_check() {
    crc_trace="${OUT_DIR}/crc_trace.bin"
    crc_mount="/dev/sensor_rec_crc"
    rm -f "${crc_trace}"
    "${SENSOR_REAL}" > "${OUT_DIR}/crc_sensor_real.log" 2>&1 &
    waitfor /dev/sensor_real 3 >/dev/null 2>&1 || true
    "${STANDIN}" record --crc --target /dev/sensor_real --mount "${crc_mount}" --out "${crc_trace}" > "${OUT_DIR}/crc_rec.log" 2>&1 &
    waitfor "${crc_mount}" 3 >/dev/null 2>&1 || true
    "${DEMO_CLIENT}" --naive "${crc_mount}" > "${OUT_DIR}/crc_rec_cli.log" 2>&1
    rec_rc=$?
    slay standin >/dev/null 2>&1 || true
    slay sensor_real >/dev/null 2>&1 || true
    sleep 1
    cleanup_procs

    if [ "${rec_rc}" -ne 0 ] || [ ! -s "${crc_trace}" ]; then
        record_case_result 0 "crc_v2_record_replay_parity" "record failed (rc=${rec_rc})"
        return 0
    fi
    dump_out=$("${STANDIN}" dump --trace "${crc_trace}" 2>&1)
    dump_rc=$?
    case "${dump_out}" in
        *"trace version=2 "*) is_v2=1 ;;
        *) is_v2=0 ;;
    esac
    if [ "${dump_rc}" -ne 0 ] || [ "${is_v2}" -ne 1 ]; then
        record_case_result 0 "crc_v2_record_replay_parity" "dump rc=${dump_rc} out=${dump_out}"
        return 0
    fi
    "${STANDIN}" test --trace "${crc_trace}" \
        --faults "${FAULTS_DIR}/hang_read3.yaml" \
        --mount "${MOUNT_DEV}" \
        --cmd "${DEMO_CLIENT} --robust ${MOUNT_DEV}" \
        --timeout-s 6 \
        --report "${OUT_DIR}/crc_replay.html" > "${OUT_DIR}/crc_replay.log" 2>&1
    rep_rc=$?
    cleanup_procs
    if [ "${rep_rc}" -ne 0 ]; then
        record_case_result 0 "crc_v2_record_replay_parity" "v2 replay rc=${rep_rc}"
        return 0
    fi
    if ! assert_clean_target "crc_v2_record_replay_parity"; then
        record_case_result 0 "crc_v2_record_replay_parity" "unclean pidin/mount after v2 replay"
        return 0
    fi
    record_case_result 1 "crc_v2_record_replay_parity" "v2 dump ok and robust replay rc=0"
}

run_version_check
run_junit_check
run_crc_parity_check

echo "=== CI SUMMARY: passed=${PASSED} failed=${FAILED} reports=${OUT_DIR} ==="
if [ "${FAILED}" -ne 0 ]; then
    exit 1
fi
exit 0

