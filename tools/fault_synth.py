#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Trace-aware fault specification synthesizer for Stand-In (stdlib-only).

Reads JSONL output produced by `standin dump --json`, synthesizes targeted
faults YAML scenarios, and validates every generated file with
`standin replay --check-faults` (or host `standin_host check-faults`) before
accepting it.

Default mode is labeled "trace-aware fault synthesis". The "AI" label is used
only when `--llm` is passed.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple


DEFAULT_MODE_LABEL = "trace-aware fault synthesis"
LLM_MODE_LABEL = "AI (--llm)"

SCENARIO_HEADER_RE = re.compile(r"warnings=(\d+)")


def parse_jsonl_records(text: str) -> List[Dict[str, Any]]:
    records: List[Dict[str, Any]] = []
    for line_no, raw in enumerate(text.splitlines(), start=1):
        line = raw.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
        except json.JSONDecodeError as exc:
            raise ValueError(f"line {line_no}: invalid JSON: {exc}") from exc
        for key in ("seq", "op", "ocb_id", "flags_or_dcmd", "in_len", "out_len"):
            if key not in rec:
                raise ValueError(f"line {line_no}: missing field '{key}'")
        records.append(rec)
    if not records:
        raise ValueError("input trace JSONL contains zero records")
    return records


def count_matching_up_to(
    records: List[Dict[str, Any]],
    target_idx: int,
    op: str,
    dcmd: Optional[str] = None,
    ocb_id: Optional[int] = None,
) -> int:
    count = 0
    for idx in range(target_idx + 1):
        r = records[idx]
        if r["op"] != op:
            continue
        if dcmd is not None and r["flags_or_dcmd"].lower() != dcmd.lower():
            continue
        if ocb_id is not None and int(r["ocb_id"]) != int(ocb_id):
            continue
        count += 1
    return count


def format_match(
    op: str,
    dcmd: Optional[str] = None,
    ocb_id: Optional[int] = None,
    occurrence: Optional[int] = None,
    from_occ: Optional[int] = None,
    count: Optional[int] = None,
) -> str:
    parts = [f"op: {op}"]
    if dcmd is not None:
        parts.append(f"dcmd: {dcmd}")
    if ocb_id is not None:
        parts.append(f"ocb: {ocb_id}")
    if occurrence is not None:
        parts.append(f"occurrence: {occurrence}")
    if from_occ is not None and count is not None:
        parts.append(f"from: {from_occ}, count: {count}")
    return "{ " + ", ".join(parts) + " }"


def render_yaml(
    mode_label: str,
    paired_trace: str,
    paired_client: str,
    scenario: str,
    seed: int,
    expect_exit: str,
    max_mismatches: int,
    require_unblock: bool,
    rules_lines: List[str],
    rationale: str,
) -> str:
    lines = [
        f"# Mode: {mode_label}",
        f"# Paired-Trace: {paired_trace} (client: {paired_client})",
        f"# Rationale: {rationale}",
        f'scenario: "{scenario}"',
        f"seed: {seed}",
        "expect:",
        f"  client_exit: {expect_exit}",
        f"  max_mismatches: {max_mismatches}",
        f"  require_unblock: {'true' if require_unblock else 'false'}",
        "rules:",
    ]
    lines.extend(rules_lines)
    return "\n".join(lines) + "\n"


def synth_hang_after_cfg(
    records: List[Dict[str, Any]], mode_label: str, paired_trace: str, seed: int
) -> Tuple[str, str]:
    cfg_idx: Optional[int] = None
    for idx, r in enumerate(records):
        if r["op"] == "DEVCTL" and int(r["in_len"]) > 0 and int(r["out_len"]) == 0:
            cfg_idx = idx
            break
    if cfg_idx is None:
        for idx, r in enumerate(records):
            if r["op"] == "DEVCTL" and int(r["in_len"]) > 0:
                cfg_idx = idx
                break

    target_idx: Optional[int] = None
    if cfg_idx is not None:
        cfg_ocb = int(records[cfg_idx]["ocb_id"])
        # Prefer the first READ after config DEVCTL so TimerTimeout-capable
        # read clients (test_client --timeout-ms/--retry, demo_client --robust)
        # unblock cleanly; fall back to next I/O op only if no READ exists.
        for idx in range(cfg_idx + 1, len(records)):
            r = records[idx]
            if int(r["ocb_id"]) == cfg_ocb and r["op"] == "READ":
                target_idx = idx
                break
        if target_idx is None:
            for idx in range(cfg_idx + 1, len(records)):
                r = records[idx]
                if int(r["ocb_id"]) == cfg_ocb and r["op"] in ("READ", "DEVCTL", "WRITE"):
                    target_idx = idx
                    break
        if target_idx is None:
            for idx in range(cfg_idx + 1, len(records)):
                if records[idx]["op"] == "READ":
                    target_idx = idx
                    break

    if target_idx is None:
        for idx, r in enumerate(records):
            if r["op"] in ("READ", "DEVCTL", "WRITE"):
                target_idx = idx
                break
    if target_idx is None:
        raise ValueError("no I/O op found in trace for hang synthesis")

    tr = records[target_idx]
    op = str(tr["op"])
    ocb = int(tr["ocb_id"])
    dcmd = str(tr["flags_or_dcmd"]) if op == "DEVCTL" else None
    occ = count_matching_up_to(records, target_idx, op, dcmd=dcmd, ocb_id=ocb)

    if cfg_idx is not None:
        cfg_r = records[cfg_idx]
        rationale = (
            f"hang on first {op} seq={tr['seq']} (ocb={ocb}, occ={occ}) after "
            f"config DEVCTL seq={cfg_r['seq']} dcmd={cfg_r['flags_or_dcmd']}"
        )
    else:
        rationale = f"hang on {op} seq={tr['seq']} (ocb={ocb}, occ={occ})"

    match_str = format_match(op, dcmd=dcmd, ocb_id=ocb, occurrence=occ)
    yaml_text = render_yaml(
        mode_label=mode_label,
        paired_trace=paired_trace,
        paired_client="test_client --timeout-ms 200 --retry 2 (or demo_client --robust)",
        scenario="synth_hang_after_cfg",
        seed=seed,
        expect_exit="0",
        max_mismatches=0,
        require_unblock=True,
        rules_lines=[
            f"  - match: {match_str}",
            "    action: hang",
        ],
        rationale=rationale,
    )
    return "01_hang_after_cfg.yaml", yaml_text


def synth_bitflip_nonzero(
    records: List[Dict[str, Any]], mode_label: str, paired_trace: str, seed: int
) -> Tuple[str, str]:
    chosen: Optional[Tuple[int, int, int]] = None  # (idx, offset, byte_val)
    for prefer_op in ("READ", "DEVCTL"):
        for idx, r in enumerate(records):
            if r["op"] != prefer_op:
                continue
            hex_out = str(r.get("out", ""))
            if not hex_out:
                continue
            raw = bytes.fromhex(hex_out)
            for off, byte_val in enumerate(raw):
                if byte_val != 0:
                    chosen = (idx, off, byte_val)
                    break
            if chosen is not None:
                break
        if chosen is not None:
            break

    if chosen is None:
        raise ValueError("no record with a non-zero output payload byte found")

    idx, offset, byte_val = chosen
    tr = records[idx]
    op = str(tr["op"])
    ocb = int(tr["ocb_id"])
    dcmd = str(tr["flags_or_dcmd"]) if op == "DEVCTL" else None
    occ = count_matching_up_to(records, idx, op, dcmd=dcmd, ocb_id=ocb)
    match_str = format_match(op, dcmd=dcmd, ocb_id=ocb, occurrence=occ)

    yaml_text = render_yaml(
        mode_label=mode_label,
        paired_trace=paired_trace,
        paired_client="test_client (or demo_client; no client payload validator so exit=0)",
        scenario="synth_bitflip_nonzero_byte",
        seed=seed,
        expect_exit="0",
        max_mismatches=0,
        require_unblock=False,
        rules_lines=[
            f"  - match: {match_str}",
            "    action: corrupt",
            "    mode: flip",
            f"    offset: {offset}",
            "    mask: 0x01",
            "    len: 1",
        ],
        rationale=(
            f"bit-flip non-zero byte (0x{byte_val:02x}) at offset {offset} of "
            f"{op} seq={tr['seq']} (ocb={ocb}, occ={occ}); clients exit 0 without "
            "payload checksum validation"
        ),
    )
    return "02_bitflip_nonzero.yaml", yaml_text


def choose_stream_op(records: List[Dict[str, Any]]) -> Tuple[str, int]:
    for candidate in ("READ", "DEVCTL", "WRITE"):
        n = sum(1 for r in records if r["op"] == candidate)
        if n > 0:
            return candidate, n
    raise ValueError("trace contains no READ, DEVCTL, or WRITE operations")


def synth_eagain_burst(
    records: List[Dict[str, Any]], mode_label: str, paired_trace: str, seed: int
) -> Tuple[str, str]:
    op, total = choose_stream_op(records)
    if total >= 3:
        start = 2
        count = min(3, total - 1)
    else:
        start = 1
        count = total

    match_str = format_match(op, from_occ=start, count=count)
    yaml_text = render_yaml(
        mode_label=mode_label,
        paired_trace=paired_trace,
        paired_client="test_client (or demo_client; neither retries EAGAIN, so exit=nonzero)",
        scenario="synth_eagain_burst",
        seed=seed,
        expect_exit="nonzero",
        max_mismatches=0,
        require_unblock=False,
        rules_lines=[
            f"  - match: {match_str}",
            "    action: errno",
            "    value: EAGAIN",
        ],
        rationale=(
            f"EAGAIN burst across {count} {op} request(s) starting at "
            f"occurrence {start} (trace has {total} {op} records)"
        ),
    )
    return "03_eagain_burst.yaml", yaml_text


def synth_delay_near_end(
    records: List[Dict[str, Any]], mode_label: str, paired_trace: str, seed: int
) -> Tuple[str, str]:
    op, total = choose_stream_op(records)
    start = max(1, total - 1)
    count = 2 if total >= 2 else 1

    match_str = format_match(op, from_occ=start, count=count)
    yaml_text = render_yaml(
        mode_label=mode_label,
        paired_trace=paired_trace,
        paired_client="test_client (or demo_client --timeout-ms 400)",
        scenario="synth_delay_near_end",
        seed=seed,
        expect_exit="0",
        max_mismatches=0,
        require_unblock=False,
        rules_lines=[
            f"  - match: {match_str}",
            "    action: delay",
            "    ms: 150",
        ],
        rationale=(
            f"configured 150 ms delay near end of {op} stream "
            f"(from={start}, count={count} of {total})"
        ),
    )
    return "04_delay_end.yaml", yaml_text


def synthesize_deterministic(
    records: List[Dict[str, Any]], seed: int, paired_trace: str = "trace.bin"
) -> List[Tuple[str, str]]:
    return [
        synth_hang_after_cfg(records, DEFAULT_MODE_LABEL, paired_trace, seed),
        synth_bitflip_nonzero(records, DEFAULT_MODE_LABEL, paired_trace, seed),
        synth_eagain_burst(records, DEFAULT_MODE_LABEL, paired_trace, seed),
        synth_delay_near_end(records, DEFAULT_MODE_LABEL, paired_trace, seed),
    ]


def synthesize_via_llm(
    records: List[Dict[str, Any]], seed: int, llm_url: Optional[str]
) -> List[Tuple[str, str]]:
    endpoint = llm_url or os.environ.get("STANDIN_LLM_URL", "")
    if not endpoint:
        raise RuntimeError(
            "--llm requires --llm-url or STANDIN_LLM_URL to be configured"
        )
    summary = [
        {
            "seq": r["seq"],
            "op": r["op"],
            "ocb_id": r["ocb_id"],
            "dcmd": r["flags_or_dcmd"],
            "in_len": r["in_len"],
            "out_len": r["out_len"],
            "out_preview": str(r.get("out", ""))[:32],
        }
        for r in records[:64]
    ]
    payload = json.dumps(
        {
            "mode": LLM_MODE_LABEL,
            "seed": seed,
            "records": summary,
            "targets": [
                "hang_after_cfg",
                "bitflip_nonzero",
                "eagain_burst",
                "delay_end",
            ],
        }
    ).encode("utf-8")
    req = urllib.request.Request(
        endpoint,
        data=payload,
        headers={"Content-Type": "application/json"},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as resp:
            body = json.loads(resp.read().decode("utf-8"))
    except (urllib.error.URLError, TimeoutError, json.JSONDecodeError) as exc:
        raise RuntimeError(f"--llm request failed: {exc}") from exc

    files = body.get("files")
    if not isinstance(files, dict) or not files:
        raise RuntimeError("--llm response missing non-empty 'files' object")
    out: List[Tuple[str, str]] = []
    for fname, content in files.items():
        safe_name = Path(str(fname)).name
        out.append((safe_name, f"# Mode: {LLM_MODE_LABEL}\n" + str(content)))
    return out


def detect_validator(
    validator_arg: Optional[str], repo_root: Path
) -> Tuple[str, str]:
    if validator_arg:
        p = validator_arg
    else:
        candidates = [
            repo_root / "build" / "host" / "standin_host",
            repo_root / "build" / "qnx" / "standin",
        ]
        found = next((str(c) for c in candidates if c.is_file() and os.access(c, os.X_OK)), None)
        if found is None:
            raise RuntimeError(
                "no validator binary found (pass --validator or build standin_host via `make host`)"
            )
        p = found

    base = Path(p).name
    kind = "host" if base == "standin_host" else "replay"
    return p, kind


def validate_fault_yaml(
    validator_bin: str,
    validator_kind: str,
    trace_path: str,
    yaml_path: Path,
) -> str:
    if validator_kind == "host":
        cmd = [validator_bin, "check-faults", "--trace", trace_path, "--faults", str(yaml_path)]
    else:
        cmd = [
            validator_bin,
            "replay",
            "--trace",
            trace_path,
            "--faults",
            str(yaml_path),
            "--check-faults",
        ]

    proc = subprocess.run(cmd, capture_output=True, text=True)
    combined = (proc.stdout or "") + (proc.stderr or "")
    if proc.returncode != 0:
        raise RuntimeError(
            f"validation failed for {yaml_path.name} (rc={proc.returncode}): {combined.strip()}"
        )
    m = SCENARIO_HEADER_RE.search(combined)
    if m is None:
        raise RuntimeError(
            f"validator output missing warnings count for {yaml_path.name}: {combined.strip()}"
        )
    warnings = int(m.group(1))
    if warnings != 0:
        raise RuntimeError(
            f"validation reported {warnings} warning(s) for {yaml_path.name}: {combined.strip()}"
        )
    return proc.stdout.strip()


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Synthesize targeted fault YAML files from `standin dump --json`."
    )
    parser.add_argument(
        "-V",
        "--version",
        action="version",
        version="fault_synth 0.2.0",
    )
    parser.add_argument(
        "--input",
        required=True,
        help="Path to JSONL output from `standin dump --json`, or `-` for stdin.",
    )
    parser.add_argument(
        "--trace",
        required=True,
        help="Path to trace.bin passed to validator (`--check-faults`).",
    )
    parser.add_argument(
        "--out-dir",
        required=True,
        help="Output directory for generated faults YAML files.",
    )
    parser.add_argument(
        "--validator",
        default=None,
        help="Path to `standin_host` or `standin` binary for validation.",
    )
    parser.add_argument(
        "--validator-mode",
        choices=("auto", "host", "replay"),
        default="auto",
        help="Validator subcommand mode (default: auto).",
    )
    parser.add_argument(
        "--seed",
        type=int,
        default=1,
        help="Deterministic seed embedded in synthesized YAML specs.",
    )
    parser.add_argument(
        "--llm",
        action="store_true",
        help=(
            "Optional LLM mode (experimental, untested): "
            "external synthesizer via --llm-url or STANDIN_LLM_URL."
        ),
    )
    parser.add_argument(
        "--llm-url",
        default=None,
        help="HTTP endpoint used when `--llm` is specified.",
    )

    args = parser.parse_args(argv)
    mode_label = LLM_MODE_LABEL if args.llm else DEFAULT_MODE_LABEL
    repo_root = Path(__file__).resolve().parent.parent

    if args.input == "-":
        raw_text = sys.stdin.read()
    else:
        raw_text = Path(args.input).read_text(encoding="utf-8")

    records = parse_jsonl_records(raw_text)

    validator_bin, detected_kind = detect_validator(args.validator, repo_root)
    validator_kind = detected_kind if args.validator_mode == "auto" else args.validator_mode

    if args.llm:
        candidates = synthesize_via_llm(records, args.seed, args.llm_url)
    else:
        candidates = synthesize_deterministic(
            records, args.seed, paired_trace=Path(args.trace).name
        )

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    accepted: List[Dict[str, str]] = []
    for fname, yaml_text in candidates:
        tmp_path = out_dir / f".tmp_{fname}"
        final_path = out_dir / fname
        tmp_path.write_text(yaml_text, encoding="utf-8")
        try:
            check_line = validate_fault_yaml(
                validator_bin, validator_kind, args.trace, tmp_path
            )
        except Exception:
            if tmp_path.exists():
                tmp_path.unlink()
            raise
        os.replace(tmp_path, final_path)
        accepted.append({"file": str(final_path), "check": check_line})

    print(
        json.dumps(
            {
                "mode": mode_label,
                "paired_trace": args.trace,
                "generated": accepted,
            },
            indent=2,
        )
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())

