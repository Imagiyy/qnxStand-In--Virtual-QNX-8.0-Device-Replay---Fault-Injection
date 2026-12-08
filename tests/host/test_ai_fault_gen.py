#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for tools/ai_fault_gen.py against tests/data/sensor_session.bin."""

import json
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parent.parent.parent
HOST_BIN = Path(
    os.environ.get("STANDIN_HOST_BIN", str(REPO_ROOT / "build" / "host" / "standin_host"))
)
SYNTH_SCRIPT = REPO_ROOT / "tools" / "ai_fault_gen.py"
SAMPLE_TRACE = REPO_ROOT / "tests" / "data" / "sensor_session.bin"


class TestFaultSynthesis(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp_dir = Path(tempfile.mkdtemp(prefix="standin_m7a_"))

    def tearDown(self) -> None:
        shutil.rmtree(self.tmp_dir, ignore_errors=True)

    def test_synthesize_from_sensor_session_dump(self) -> None:
        dump_proc = subprocess.run(
            [str(HOST_BIN), "dump", "--trace", str(SAMPLE_TRACE), "--json"],
            capture_output=True,
            text=True,
            check=True,
        )
        jsonl_path = self.tmp_dir / "sensor_dump.jsonl"
        jsonl_path.write_text(dump_proc.stdout, encoding="utf-8")

        out_dir = self.tmp_dir / "faults"
        gen_proc = subprocess.run(
            [
                "python3",
                str(SYNTH_SCRIPT),
                "--input",
                str(jsonl_path),
                "--trace",
                str(SAMPLE_TRACE),
                "--out-dir",
                str(out_dir),
                "--validator",
                str(HOST_BIN),
            ],
            capture_output=True,
            text=True,
            check=True,
        )

        manifest = json.loads(gen_proc.stdout)
        self.assertEqual(manifest["mode"], "trace-aware fault synthesis")
        self.assertNotIn("AI", manifest["mode"])

        generated = {Path(item["file"]).name: item for item in manifest["generated"]}
        expected_files = {
            "01_hang_after_cfg.yaml",
            "02_bitflip_nonzero.yaml",
            "03_eagain_burst.yaml",
            "04_delay_end.yaml",
        }
        self.assertEqual(set(generated.keys()), expected_files)

        for name in sorted(expected_files):
            fpath = out_dir / name
            self.assertTrue(fpath.is_file(), f"missing {fpath}")
            content = fpath.read_text(encoding="utf-8")
            self.assertIn("trace-aware fault synthesis", content)
            self.assertNotIn("# Mode: AI", content)
            self.assertIn("expect:", content)

            # Explicitly validate every generated YAML via the C ASan/UBSan checker
            chk = subprocess.run(
                [
                    str(HOST_BIN),
                    "check-faults",
                    "--trace",
                    str(SAMPLE_TRACE),
                    "--faults",
                    str(fpath),
                ],
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("warnings=0", chk.stdout)

        hang_yaml = (out_dir / "01_hang_after_cfg.yaml").read_text(encoding="utf-8")
        self.assertIn("action: hang", hang_yaml)
        self.assertIn("require_unblock: true", hang_yaml)
        self.assertIn("client_exit: 0", hang_yaml)
        self.assertIn("op: READ", hang_yaml)  # first READ after SET_CFG 0x80140502
        self.assertIn("ocb: 2", hang_yaml)
        self.assertIn("Paired-Trace: sensor_session.bin", hang_yaml)

        flip_yaml = (out_dir / "02_bitflip_nonzero.yaml").read_text(encoding="utf-8")
        self.assertIn("action: corrupt", flip_yaml)
        self.assertIn("mode: flip", flip_yaml)
        self.assertIn("client_exit: 0", flip_yaml)
        self.assertIn("offset: 4", flip_yaml)  # first non-zero byte in sensor_session READ #1
        self.assertIn("mask: 0x01", flip_yaml)

        eagain_yaml = (out_dir / "03_eagain_burst.yaml").read_text(encoding="utf-8")
        self.assertIn("action: errno", eagain_yaml)
        self.assertIn("value: EAGAIN", eagain_yaml)
        self.assertIn("client_exit: nonzero", eagain_yaml)
        self.assertIn("from: 2, count: 3", eagain_yaml)

        delay_yaml = (out_dir / "04_delay_end.yaml").read_text(encoding="utf-8")
        self.assertIn("action: delay", delay_yaml)
        self.assertIn("client_exit: 0", delay_yaml)
        self.assertIn("from: 3, count: 2", delay_yaml)

    def test_rejects_unreachable_rule_before_accepting(self) -> None:
        import sys

        sys.path.insert(0, str(SYNTH_SCRIPT.parent))
        import ai_fault_gen  # type: ignore

        bad_yaml = self.tmp_dir / "bad.yaml"
        bad_yaml.write_text(
            'scenario: "bad_occ"\nrules:\n'
            '  - match: { op: READ, occurrence: 999 }\n    action: hang\n',
            encoding="utf-8",
        )
        with self.assertRaises(RuntimeError) as ctx:
            ai_fault_gen.validate_fault_yaml(
                str(HOST_BIN), "host", str(SAMPLE_TRACE), bad_yaml
            )
        self.assertIn("warning", str(ctx.exception).lower())

    def test_stdin_and_single_session_without_devctl(self) -> None:
        recs = [
            '{"seq":1,"op":"OPEN","ocb_id":1,"t_delta_ns":0,"flags_or_dcmd":"0x00002000","ret":0,"err":0,"in_len":0,"out_len":0,"in":"","out":""}',
            '{"seq":2,"op":"READ","ocb_id":1,"t_delta_ns":100,"flags_or_dcmd":"0x00000010","ret":16,"err":0,"in_len":0,"out_len":16,"in":"","out":"00000000000000004b01000000000000"}',
            '{"seq":3,"op":"READ","ocb_id":1,"t_delta_ns":100,"flags_or_dcmd":"0x00000010","ret":16,"err":0,"in_len":0,"out_len":16,"in":"","out":"0100000025000000b001000000000000"}',
            '{"seq":4,"op":"CLOSE","ocb_id":1,"t_delta_ns":100,"flags_or_dcmd":"0x00000000","ret":0,"err":0,"in_len":0,"out_len":0,"in":"","out":""}',
        ]
        import sys

        sys.path.insert(0, str(SYNTH_SCRIPT.parent))
        import ai_fault_gen  # type: ignore

        parsed = ai_fault_gen.parse_jsonl_records("\n".join(recs))
        cands = dict(ai_fault_gen.synthesize_deterministic(parsed, seed=7))
        self.assertEqual(len(cands), 4)
        self.assertIn("offset: 8", cands["02_bitflip_nonzero.yaml"])
        self.assertIn("from: 1, count: 2", cands["03_eagain_burst.yaml"])
        self.assertIn("from: 1, count: 2", cands["04_delay_end.yaml"])


if __name__ == "__main__":
    unittest.main(verbosity=2)

