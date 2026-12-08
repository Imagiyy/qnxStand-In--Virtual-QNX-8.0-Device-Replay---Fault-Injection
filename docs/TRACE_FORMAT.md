# Stand-In Binary Trace Format (`SINTRC01`)

Stand-In traces capture Resource Manager I/O operations at the QNX message-passing boundary (`open`, `close`, `read`, `write`, `devctl`) as a self-contained little-endian binary stream (`include/standin_trace.h`, `core/trace.c`).

---

## File Header (`24 bytes`, little-endian)

| Offset | Size | Field | Value / Description |
|---|---|---|---|
| `0` | `8` | `magic` | ASCII `"SINTRC01"` |
| `8` | `2` | `version` | `1` (plain records) or `2` (trailing CRC32C per record) |
| `10` | `2` | `endian` | `1` (`TRACE_ENDIAN_LE`) |
| `12` | `8` | `wall_start_ns` | Recording start timestamp (`CLOCK_REALTIME`, nanoseconds) |
| `20` | `4` | `record_count` | Number of records written (`0` until clean shutdown / `trace_writer_close`) |

---

## Record Framing (`41 bytes` fixed header + variable payloads)

| Offset | Size | Field | Description |
|---|---|---|---|
| `0` | `4` | `total_len` | `41 + in_len + out_len` (`TRACE_REC_FIXED_SIZE` + payloads; excludes v2 CRC) |
| `4` | `1` | `op` | `1`=`OPEN`, `2`=`CLOSE`, `3`=`READ`, `4`=`WRITE`, `5`=`DEVCTL` |
| `5` | `4` | `seq` | 1-based sequence number |
| `9` | `4` | `ocb_id` | Session/OCB identifier assigned during recording |
| `13` | `8` | `t_delta_ns` | Monotonic nanoseconds elapsed since previous record |
| `21` | `4` | `flags_or_dcmd` | Op-specific input argument (see table below) |
| `25` | `4` | `ret` | Signed return value (`-1` on error) |
| `29` | `4` | `err` | `errno` (`0` on success) |
| `33` | `4` | `in_len` | Byte length of input payload (capped at `65536`) |
| `37` | `4` | `out_len` | Byte length of output payload (capped at `65536`) |
| `41` | `in_len` | `in` | Input bytes sent by client (`WRITE` body or `DEVDIR_TO` `devctl` struct) |
| `41 + in_len` | `out_len` | `out` | Output bytes returned by driver (`READ` body or `DEVDIR_FROM` `devctl` struct) |
| `41 + in_len + out_len` | `4` *(v2 only)* | `crc32c` | Little-endian Castagnoli CRC32C over the `total_len` record bytes |

---

## Per-Operation Field Semantics

| `op` | `flags_or_dcmd` | `ret` (when `err == 0`) | `in` payload | `out` payload |
|---|---|---|---|---|
| `TRACE_OP_OPEN` (`1`) | Client `oflag` | `0` | empty | empty |
| `TRACE_OP_CLOSE` (`2`) | `0` | `0` | empty | empty |
| `TRACE_OP_READ` (`3`) | Requested `nbytes` | Bytes read | empty | Read bytes |
| `TRACE_OP_WRITE` (`4`) | `0` (or `xtype`) | Bytes written | Write bytes | empty |
| `TRACE_OP_DEVCTL` (`5`) | Encoded `dcmd` | `_io_devctl_reply.ret_val` | Input struct (`DEVDIR_TO`) | Output struct (`DEVDIR_FROM`) |

---

## Replay Session Matching (`core/matcher.c`)

1. On `io_open`, `standin replay` binds the next unused recorded session (`ocb_id`) sequentially; extra opens follow `--extra-opens` (`reuse` or `enodev`).
2. Each `read`, `write`, or `devctl` consumes the next non-`OPEN`/`CLOSE` record from that session's cursor (ignoring injected `hang`/`errno` retries that do not advance the cursor).
3. On EOF (`wrap`, `zero`, or `error` -> `ENODATA`) or call/argument mismatch (`--match relaxed|strict`, `--on-mismatch default|enosys|einval`), structured mismatch details are logged via `matcher_format_mismatch_detail()`.

