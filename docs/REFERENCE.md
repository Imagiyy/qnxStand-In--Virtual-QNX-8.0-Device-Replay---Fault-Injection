# Reference, Architecture Scope & FAQ

## Terminology

- **Resource Manager (`RM`):** A QNX Neutrino user-space server that registers a pathname (such as `/dev/sensor0`) via `resmgr_attach()` and handles client POSIX calls (`open`, `read`, `write`, `devctl`, `close`) over synchronous `MsgSend()` / `MsgReply()` IPC.
- **Driver (Target Driver):** The live QNX Resource Manager backed by real or simulated hardware (for example `/dev/sensor_real` or stock `devc-ser8250`) that `standin record` observes.
- **Virtual Device:** The hardware-free `/dev/...` mount point served offline by `standin replay` from a recorded `SINTRC01` trace, with optional fault injection.
- **Forwarding Proxy (`standin_proxy`):** The standalone baseline forwarding Resource Manager prototype (`qnx/standin_proxy.c`) that `standin record` was built upon; it forwards I/O transparently without writing a trace file.

---

## CLI Commands & Flags (`v0.2.0`)

| Command | Purpose |
|---|---|
| `standin record --target T --mount M --out trace.bin [--crc] [--mode 0660] [--uid id] [--gid id] [-v]` | Proxy live driver and record `v1` or `v2` (`--crc`) trace |
| `standin replay --trace trace.bin --mount M [--faults f.yaml] [--mode 0660] [--uid id] [--gid id]` | Serve virtual device offline with optional YAML faults |
| `standin test --trace T --faults F --cmd "<client>" --report out.html [--json out.json] [--junit out.xml] [--timeout-s N]` | Run client under watchdog, verify contracts, write HTML/JSON/JUnit |
| `standin dump --trace trace.bin [--json]` | Decode `v1` or CRC-verified `v2` trace |
| `standin_host dump\|check-faults ...` | Host-portable trace dumper and fault YAML validator |
| `standin_proxy --target T --mount M [--timeout-ms N] [--mode 0660] [--uid id] [--gid id]` | Standalone unrecorded forwarding proxy |
| `standin --version` / `standin_host --version` / `standin_proxy --version` | Print `0.2.0` (`-V`) |

**Replay & security options:**
- `standin replay` flags: `--eof=wrap|zero|error`, `--match=relaxed|strict`, `--extra-opens=reuse|enodev`, `--on-mismatch=default|enosys|einval`, `--mode=<octal>` (default `0660`), `--uid=<id>`, `--gid=<id>`, `--check-faults`, `-v`, `-V`. `--timing` is accepted for backwards compatibility and deprecated.
- All QNX daemons (`record`, `replay`, `standin_proxy`) and `test` use `getopt_long()`, drop unneeded root abilities via `procmgr_ability()` after `resmgr_attach()`, and log lifecycle events via `slog2`. See `man/standin.1` and `man/standin_host.1`.

---

## Fault Types (YAML)

- `delay` (`delay_ms`): Parks the request (`_RESMGR_NOREPLY`) and replies later via `CLOCK_MONOTONIC` `SIGEV_PULSE`.
- `hang` (optional `ignore_unblock: true`): Parks forever until client `io_unblock` (`EINTR`) or shutdown drain (`ENODEV`).
- `errno` (`value`): Fails immediately with configured `errno` (e.g., `EIO`, `EAGAIN`).
- `corrupt` (`mode: flip|zero|overwrite|stale|truncate`): Mutates `READ` or `DEVDIR_FROM` `DEVCTL` reply payload bytes deterministically from `seed`.
- `vanish` (optional `recover_after_ms`): Detaches mount (`resmgr_detach`), fails blocked/new clients (`ENODEV`/`EBADF`/`ENOENT`), and optionally re-attaches later (`resmgr_attach`).

---

## QNX API Map

| QNX API | File | Functions |
|---|---|---|
| `resmgr_attach` / `resmgr_detach` | `qnx/replay.c`, `qnx/record.c`, `qnx/sensor_real.c`, `qnx/standin_proxy.c` | `standin_replay_main()`, `replay_trigger_vanish()`, `replay_vanish_recover_pulse()`, `standin_record_main()` |
| `iofunc_*` defaults and verify calls | `qnx/replay.c`, `qnx/record.c` | `replay_io_open/close_ocb/read/write/devctl()`, `record_io_*()` |
| `MsgReply` / `MsgReplyv` / `MsgError` | `qnx/pending.c` | `pending_handle_pulse()`, `pending_handle_unblock()` (`EINTR`), `pending_drain_shutdown()` (`ENODEV`) |
| `SIGEV_PULSE` timers | `qnx/pending.c`, `qnx/replay.c` | `pending_arm_delay_iov()`, `pending_handle_pulse()` |
| `pulse_attach`, `message_connect` | `qnx/replay.c` | `standin_replay_main()` |
| `io_unblock` | `qnx/replay.c`, `qnx/pending.c` | `replay_io_unblock()` -> `pending_handle_unblock()` |
| `TimerTimeout` | `qnx/demo_client.c`, `qnx/test_client.c`, `qnx/record.c` | `run_robust()`, `timed_read()`, `arm_backend_timeout()` |
| `secpol` | `secpol/standin.pol` | compiled with `make secpol`, pushed with `secpolpush` + `on -T` |
| `procmgr_ability` | `qnx/qnx_priv.h`, `qnx/replay.c`, `qnx/record.c`, `qnx/standin_proxy.c` | `standin_drop_rm_abilities()` |
| `slog2` (`slog2_register` / `vslog2f`) | `qnx/qnx_log.h`, `qnx/replay.c`, `qnx/record.c`, `qnx/test.c` | `qnx_log_init()`, `qnx_log_msg()` |

*Design rule:* I/O handlers never block. `delay` and `hang` park requests and return `_RESMGR_NOREPLY`.

---

## Scope & Limitations

- **Out of scope:** `mmap`, `select`/`ionotify`, block drivers (`io-blk`), `io-sock`, and `devctl()` structs containing embedded user-space pointers (`devctl()` requests beyond 64 KiB or containing embedded pointers cannot be marshaled across process boundaries and return `EINVAL`).
- **Serial `read()` scope:** No `read()` was exercised on `devc-ser8250`; `DCMD_CHR_SERCTL` loopback returns `0`, but QEMU's 16550A emulation does not loop TX bytes back to RX.
- **Call-order matching:** `standin replay` matches recorded per-session call order; if a client changes its call sequence, `replay` reports mismatches until you re-record the updated interaction.
- **Single-threaded replay:** `standin replay` uses a single dispatch thread to keep matcher state lock-free; `standin record` uses a thread pool.
- **Transfer limits:** Payloads are capped at 64 KiB (`ENOSYS` on non-default `xtype` reads/writes); requests rejected by `iofunc_read_verify` / `iofunc_write_verify` are unrecorded.
- **Observed errnos on QNX 8.0 (QEMU):** `EINTR` (4) after `TimerTimeout` on a hung read; `ENODEV` (19) on the request triggering `vanish` or watchdog drain; `EBADF` (9) on open fds after `vanish`; `ENOENT` (2) on `open()` while vanished.

---

## FAQ / Prior Art ("Why Stand-In vs. X?")

- **Why not `umockdev`?** `umockdev` is a Linux-only `LD_PRELOAD` and `sysfs`/`ioctl` tool that targets Linux device files rather than QNX Neutrino `MsgSend()` / `MsgReply()` / pulse IPC.
- **Why not custom QEMU / Renode hardware models?** Writing emulated register models couples tests to specific board silicon and takes weeks per peripheral. Stand-In records real traffic at the POSIX/Resource Manager layer in seconds.
- **Why not client-side library / mock wrappers (`LD_PRELOAD` or stub classes)?** Client-side mocks require linking/modifying your application and cannot reproduce real QNX kernel IPC behavior such as `_NTO_CHF_UNBLOCK` `REPLY`-blocked deadlocks, open fd invalidation (`EBADF`/`ENOENT`), or pathspace re-attachment (`resmgr_attach`). Stand-In runs your unmodified compiled client binary against the real QNX kernel.
- **Why not `QSplintNX`?** `QSplintNX` interposes in front of a live driver to filter malicious calls; Stand-In captures benign driver sessions so you can shut the driver off and inject controlled faults offline.
- **Commercial vECU / SIL tools:** Focus on AUTOSAR/vehicle bus stacks rather than general QNX 8.0 POSIX Resource Managers.
