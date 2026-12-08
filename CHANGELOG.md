# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.2.0] - 2026-12-08

### Added
- Trace format v2 (`--crc`) with Castagnoli CRC32C record integrity verification while preserving full v1 backward compatibility.
- Section 4.6(i)-compliant JUnit XML test reporting (`standin test --junit <out.xml>`).
- Structured mismatch detail formatting (`matcher_format_mismatch_detail`) surfaced in replay event logs.
- Unified `-V` / `--version` across `standin`, subcommands, `standin_proxy`, and `standin_host`.
- `getopt_long()` CLI parsing across `standin_host`, `standin replay`, `standin record`, `standin test`, and `standin_proxy`.
- Least-privilege device defaults (`0660`), `--mode`, `--uid`, `--gid`, and post-attach `procmgr_ability()` privilege reduction.
- QNX `slog2` diagnostic logging for `record`, `replay`, and `test`.
- CMake + CTest build (`CMakeLists.txt`), QNX SDP 8.0 toolchain file (`cmake/qnx-sdp8.cmake`), `standin.pc` pkg-config manifest, `extern "C"` C++ header guards, libFuzzer harnesses (`tests/fuzz/`), GitHub Actions CI (`.github/workflows/ci.yml`), man pages (`man/`), `.clang-format`, and `.editorconfig`.

### Changed
- Encapsulated `qnx/replay.c` globals into `replay_ctx_t` and replaced the fixed 256-event cap with dynamic reallocation up to 4096 events.
- Replaced predictable `/tmp` test filenames in `qnx/test.c` with `mkdtemp()` + `O_CREAT | O_EXCL`.
- Replaced fixed `sleep 1` daemon startup waits in `tests/run_ci_suite.sh` with deterministic `waitfor` checks and filtered transient `io-sock`/`dhcpcd` `REPLY` snapshots.
