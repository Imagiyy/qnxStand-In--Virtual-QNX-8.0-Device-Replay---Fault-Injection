/* SPDX-License-Identifier: MIT */
/*
 * trace.c - Portable C11 binary trace reader, writer, codec, and JSONL dumper.
 */
#define _POSIX_C_SOURCE 200809L

#include "trace.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct trace_writer {
    FILE    *fp;
    uint16_t version;
    uint32_t count;
};

struct trace_reader {
    FILE    *fp;
    uint16_t version;
};

uint32_t trace_crc32c(const void *data, size_t len) {
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;
    if (bytes == NULL) {
        return 0U;
    }
    for (size_t i = 0U; i < len; i++) {
        crc ^= (uint32_t)bytes[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (crc & 1U) ? 0x82F63B78U : 0U;
            crc = (crc >> 1) ^ mask;
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

static void put_u16_le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (size_t i = 0U; i < 8U; i++) {
        p[i] = (uint8_t)((v >> (i * 8U)) & 0xFFU);
    }
}

static uint16_t get_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t get_u64_le(const uint8_t *p) {
    uint64_t v = 0ULL;
    for (size_t i = 0U; i < 8U; i++) {
        v |= ((uint64_t)p[i]) << (i * 8U);
    }
    return v;
}

static int valid_op(uint8_t op) {
    return op >= (uint8_t)TRACE_OP_OPEN && op <= (uint8_t)TRACE_OP_DEVCTL;
}

trace_status_t trace_encode_header(uint8_t out[TRACE_HEADER_SIZE],
                                   const trace_header_t *hdr) {
    if (out == NULL || hdr == NULL) {
        return TRACE_ERR_ARG;
    }
    memcpy(out, TRACE_MAGIC, TRACE_MAGIC_LEN);
    put_u16_le(out + 8U, hdr->version);
    put_u16_le(out + 10U, hdr->endian);
    put_u64_le(out + 12U, hdr->wall_start_ns);
    put_u32_le(out + 20U, hdr->record_count);
    return TRACE_OK;
}

trace_status_t trace_decode_header(const uint8_t in[TRACE_HEADER_SIZE],
                                   trace_header_t *hdr) {
    if (in == NULL || hdr == NULL) {
        return TRACE_ERR_ARG;
    }
    if (memcmp(in, TRACE_MAGIC, TRACE_MAGIC_LEN) != 0) {
        return TRACE_ERR_MAGIC;
    }
    uint16_t ver = get_u16_le(in + 8U);
    if (ver != TRACE_VERSION && ver != TRACE_VERSION_CRC) {
        return TRACE_ERR_VERSION;
    }
    uint16_t endian = get_u16_le(in + 10U);
    if (endian != TRACE_ENDIAN_LE) {
        return TRACE_ERR_ENDIAN;
    }
    hdr->version = ver;
    hdr->endian = endian;
    hdr->wall_start_ns = get_u64_le(in + 12U);
    hdr->record_count = get_u32_le(in + 20U);
    return TRACE_OK;
}

trace_status_t trace_encode_record(uint8_t *buf, size_t cap,
                                   const trace_record_t *rec,
                                   size_t *out_size) {
    if (buf == NULL || rec == NULL || out_size == NULL) {
        return TRACE_ERR_ARG;
    }
    if (!valid_op(rec->op) ||
        rec->in_len > TRACE_MAX_PAYLOAD ||
        rec->out_len > TRACE_MAX_PAYLOAD) {
        return TRACE_ERR_CORRUPT;
    }
    if ((rec->in_len > 0U && rec->in == NULL) ||
        (rec->out_len > 0U && rec->out == NULL)) {
        return TRACE_ERR_ARG;
    }

    size_t total = (size_t)TRACE_REC_FIXED_SIZE + rec->in_len + rec->out_len;
    if (cap < total) {
        return TRACE_ERR_ARG;
    }

    put_u32_le(buf + 0U, (uint32_t)total);
    buf[4] = rec->op;
    put_u32_le(buf + 5U, rec->seq);
    put_u32_le(buf + 9U, rec->ocb_id);
    put_u64_le(buf + 13U, rec->t_delta_ns);
    put_u32_le(buf + 21U, rec->flags_or_dcmd);
    put_u32_le(buf + 25U, (uint32_t)rec->ret);
    put_u32_le(buf + 29U, (uint32_t)rec->err);
    put_u32_le(buf + 33U, rec->in_len);
    put_u32_le(buf + 37U, rec->out_len);

    size_t off = TRACE_REC_FIXED_SIZE;
    if (rec->in_len > 0U) {
        memcpy(buf + off, rec->in, rec->in_len);
        off += rec->in_len;
    }
    if (rec->out_len > 0U) {
        memcpy(buf + off, rec->out, rec->out_len);
    }

    *out_size = total;
    return TRACE_OK;
}

trace_status_t trace_decode_record(const uint8_t *buf, size_t len,
                                   trace_record_t *rec, size_t *consumed) {
    if (buf == NULL || rec == NULL || consumed == NULL) {
        return TRACE_ERR_ARG;
    }
    if (len < TRACE_REC_FIXED_SIZE) {
        return TRACE_ERR_TRUNCATED;
    }

    uint32_t total_len = get_u32_le(buf + 0U);
    uint8_t op = buf[4];
    uint32_t in_len = get_u32_le(buf + 33U);
    uint32_t out_len = get_u32_le(buf + 37U);

    if (!valid_op(op) ||
        in_len > TRACE_MAX_PAYLOAD ||
        out_len > TRACE_MAX_PAYLOAD ||
        total_len < TRACE_REC_FIXED_SIZE ||
        total_len != (uint32_t)TRACE_REC_FIXED_SIZE + in_len + out_len) {
        return TRACE_ERR_CORRUPT;
    }
    if (len < total_len) {
        return TRACE_ERR_TRUNCATED;
    }

    memset(rec, 0, sizeof(*rec));
    rec->total_len = total_len;
    rec->op = op;
    rec->seq = get_u32_le(buf + 5U);
    rec->ocb_id = get_u32_le(buf + 9U);
    rec->t_delta_ns = get_u64_le(buf + 13U);
    rec->flags_or_dcmd = get_u32_le(buf + 21U);
    rec->ret = (int32_t)get_u32_le(buf + 25U);
    rec->err = (int32_t)get_u32_le(buf + 29U);
    rec->in_len = in_len;
    rec->out_len = out_len;

    size_t off = TRACE_REC_FIXED_SIZE;
    if (in_len > 0U) {
        rec->in = malloc(in_len);
        if (rec->in == NULL) {
            return TRACE_ERR_NOMEM;
        }
        memcpy(rec->in, buf + off, in_len);
        off += in_len;
    }
    if (out_len > 0U) {
        rec->out = malloc(out_len);
        if (rec->out == NULL) {
            free(rec->in);
            rec->in = NULL;
            return TRACE_ERR_NOMEM;
        }
        memcpy(rec->out, buf + off, out_len);
    }

    *consumed = total_len;
    return TRACE_OK;
}

trace_status_t trace_writer_open_version(trace_writer_t **out_w,
                                         const char *path,
                                         uint64_t wall_start_ns,
                                         uint16_t version) {
    if (out_w == NULL || path == NULL) {
        return TRACE_ERR_ARG;
    }
    if (version != TRACE_VERSION && version != TRACE_VERSION_CRC) {
        return TRACE_ERR_VERSION;
    }
    *out_w = NULL;

    FILE *fp = fopen(path, "w+b");
    if (fp == NULL) {
        return TRACE_ERR_IO;
    }

    trace_header_t hdr = {
        .version = version,
        .endian = TRACE_ENDIAN_LE,
        .wall_start_ns = wall_start_ns,
        .record_count = 0U
    };
    uint8_t hbuf[TRACE_HEADER_SIZE];
    trace_status_t st = trace_encode_header(hbuf, &hdr);
    if (st != TRACE_OK) {
        fclose(fp);
        return st;
    }
    if (fwrite(hbuf, 1U, TRACE_HEADER_SIZE, fp) != TRACE_HEADER_SIZE ||
        fflush(fp) != 0) {
        fclose(fp);
        return TRACE_ERR_IO;
    }

    trace_writer_t *w = calloc(1U, sizeof(*w));
    if (w == NULL) {
        fclose(fp);
        return TRACE_ERR_NOMEM;
    }
    w->fp = fp;
    w->version = version;
    w->count = 0U;
    *out_w = w;
    return TRACE_OK;
}

trace_status_t trace_writer_open(trace_writer_t **out_w, const char *path,
                                 uint64_t wall_start_ns) {
    return trace_writer_open_version(out_w, path, wall_start_ns, TRACE_VERSION);
}

trace_status_t trace_writer_append(trace_writer_t *w,
                                   const trace_record_t *rec) {
    if (w == NULL || w->fp == NULL || rec == NULL) {
        return TRACE_ERR_ARG;
    }
    if (rec->in_len > TRACE_MAX_PAYLOAD || rec->out_len > TRACE_MAX_PAYLOAD) {
        return TRACE_ERR_CORRUPT;
    }

    size_t rec_cap = (size_t)TRACE_REC_FIXED_SIZE + rec->in_len + rec->out_len;
    size_t extra = (w->version == TRACE_VERSION_CRC) ? TRACE_CRC_SIZE : 0U;
    uint8_t *buf = malloc(rec_cap + extra);
    if (buf == NULL) {
        return TRACE_ERR_NOMEM;
    }

    size_t sz = 0U;
    trace_status_t st = trace_encode_record(buf, rec_cap, rec, &sz);
    if (st != TRACE_OK) {
        free(buf);
        return st;
    }
    if (w->version == TRACE_VERSION_CRC) {
        uint32_t crc = trace_crc32c(buf, sz);
        put_u32_le(buf + sz, crc);
        sz += TRACE_CRC_SIZE;
    }

    size_t nw = fwrite(buf, 1U, sz, w->fp);
    free(buf);
    if (nw != sz || fflush(w->fp) != 0) {
        return TRACE_ERR_IO;
    }

    w->count++;
    return TRACE_OK;
}

trace_status_t trace_writer_close(trace_writer_t *w) {
    if (w == NULL) {
        return TRACE_ERR_ARG;
    }
    trace_status_t st = TRACE_OK;
    if (w->fp != NULL) {
        uint8_t cbuf[4];
        put_u32_le(cbuf, w->count);
        if (fseek(w->fp, (long)TRACE_HEADER_COUNT_OFFSET, SEEK_SET) != 0 ||
            fwrite(cbuf, 1U, sizeof(cbuf), w->fp) != sizeof(cbuf) ||
            fflush(w->fp) != 0 ||
            fsync(fileno(w->fp)) != 0) {
            st = TRACE_ERR_IO;
        }
        if (fclose(w->fp) != 0 && st == TRACE_OK) {
            st = TRACE_ERR_IO;
        }
        w->fp = NULL;
    }
    free(w);
    return st;
}

trace_status_t trace_reader_open(trace_reader_t **out_r, const char *path,
                                 trace_header_t *hdr) {
    if (out_r == NULL || path == NULL || hdr == NULL) {
        return TRACE_ERR_ARG;
    }
    *out_r = NULL;

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return TRACE_ERR_IO;
    }

    uint8_t hbuf[TRACE_HEADER_SIZE];
    size_t nr = fread(hbuf, 1U, TRACE_HEADER_SIZE, fp);
    if (nr != TRACE_HEADER_SIZE) {
        int io_err = ferror(fp);
        fclose(fp);
        return io_err ? TRACE_ERR_IO : TRACE_ERR_TRUNCATED;
    }

    trace_status_t st = trace_decode_header(hbuf, hdr);
    if (st != TRACE_OK) {
        fclose(fp);
        return st;
    }

    trace_reader_t *r = calloc(1U, sizeof(*r));
    if (r == NULL) {
        fclose(fp);
        return TRACE_ERR_NOMEM;
    }
    r->fp = fp;
    r->version = hdr->version;
    *out_r = r;
    return TRACE_OK;
}

trace_status_t trace_reader_next(trace_reader_t *r, trace_record_t *rec) {
    if (r == NULL || r->fp == NULL || rec == NULL) {
        return TRACE_ERR_ARG;
    }

    uint8_t fixed[TRACE_REC_FIXED_SIZE];
    size_t nr = fread(fixed, 1U, TRACE_REC_FIXED_SIZE, r->fp);
    if (nr == 0U) {
        return ferror(r->fp) ? TRACE_ERR_IO : TRACE_EOF;
    }
    if (nr < TRACE_REC_FIXED_SIZE) {
        return ferror(r->fp) ? TRACE_ERR_IO : TRACE_ERR_TRUNCATED;
    }

    uint32_t total_len = get_u32_le(fixed + 0U);
    uint8_t op = fixed[4];
    uint32_t in_len = get_u32_le(fixed + 33U);
    uint32_t out_len = get_u32_le(fixed + 37U);

    if (!valid_op(op) ||
        in_len > TRACE_MAX_PAYLOAD ||
        out_len > TRACE_MAX_PAYLOAD ||
        total_len < TRACE_REC_FIXED_SIZE ||
        total_len != (uint32_t)TRACE_REC_FIXED_SIZE + in_len + out_len) {
        return TRACE_ERR_CORRUPT;
    }

    uint8_t *full = malloc(total_len);
    if (full == NULL) {
        return TRACE_ERR_NOMEM;
    }
    memcpy(full, fixed, TRACE_REC_FIXED_SIZE);

    size_t rem = total_len - TRACE_REC_FIXED_SIZE;
    if (rem > 0U) {
        size_t got = fread(full + TRACE_REC_FIXED_SIZE, 1U, rem, r->fp);
        if (got != rem) {
            int io_err = ferror(r->fp);
            free(full);
            return io_err ? TRACE_ERR_IO : TRACE_ERR_TRUNCATED;
        }
    }

    if (r->version == TRACE_VERSION_CRC) {
        uint8_t crc_buf[TRACE_CRC_SIZE];
        size_t cgot = fread(crc_buf, 1U, TRACE_CRC_SIZE, r->fp);
        if (cgot != TRACE_CRC_SIZE) {
            int io_err = ferror(r->fp);
            free(full);
            return io_err ? TRACE_ERR_IO : TRACE_ERR_TRUNCATED;
        }
        uint32_t expected_crc = get_u32_le(crc_buf);
        uint32_t actual_crc = trace_crc32c(full, total_len);
        if (expected_crc != actual_crc) {
            free(full);
            return TRACE_ERR_CORRUPT;
        }
    }

    size_t consumed = 0U;
    trace_status_t st = trace_decode_record(full, total_len, rec, &consumed);
    free(full);
    return st;
}

void trace_reader_close(trace_reader_t *r) {
    if (r == NULL) {
        return;
    }
    if (r->fp != NULL) {
        fclose(r->fp);
        r->fp = NULL;
    }
    free(r);
}

void trace_record_free(trace_record_t *rec) {
    if (rec == NULL) {
        return;
    }
    free(rec->in);
    free(rec->out);
    rec->in = NULL;
    rec->out = NULL;
    rec->in_len = 0U;
    rec->out_len = 0U;
}

static const char *op_name(uint8_t op) {
    switch (op) {
    case TRACE_OP_OPEN:   return "OPEN";
    case TRACE_OP_CLOSE:  return "CLOSE";
    case TRACE_OP_READ:   return "READ";
    case TRACE_OP_WRITE:  return "WRITE";
    case TRACE_OP_DEVCTL: return "DEVCTL";
    default:              return "UNKNOWN";
    }
}

static void write_hex(FILE *fp, const uint8_t *buf, uint32_t len) {
    for (uint32_t i = 0U; i < len; i++) {
        fprintf(fp, "%02x", (unsigned)buf[i]);
    }
}

trace_status_t trace_dump_json_line(FILE *fp, const trace_record_t *rec) {
    if (fp == NULL || rec == NULL) {
        return TRACE_ERR_ARG;
    }
    fprintf(fp,
            "{\"seq\":%u,\"op\":\"%s\",\"ocb_id\":%u,\"t_delta_ns\":%llu,"
            "\"flags_or_dcmd\":\"0x%08x\",\"ret\":%d,\"err\":%d,"
            "\"in_len\":%u,\"out_len\":%u,\"in\":\"",
            rec->seq,
            op_name(rec->op),
            rec->ocb_id,
            (unsigned long long)rec->t_delta_ns,
            rec->flags_or_dcmd,
            rec->ret,
            rec->err,
            rec->in_len,
            rec->out_len);
    if (rec->in_len > 0U && rec->in != NULL) {
        write_hex(fp, rec->in, rec->in_len);
    }
    fprintf(fp, "\",\"out\":\"");
    if (rec->out_len > 0U && rec->out != NULL) {
        write_hex(fp, rec->out, rec->out_len);
    }
    fprintf(fp, "\"}\n");
    return ferror(fp) ? TRACE_ERR_IO : TRACE_OK;
}

int trace_cli_dump_file(const char *prog_label, const char *trace_path,
                        bool json_mode, FILE *out_fp, FILE *err_fp) {
    const char *label = (prog_label != NULL) ? prog_label : "dump";
    if (trace_path == NULL || out_fp == NULL || err_fp == NULL) {
        return 2;
    }

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    trace_status_t st = trace_reader_open(&r, trace_path, &hdr);
    if (st != TRACE_OK) {
        fprintf(err_fp, "%s: failed to open %s (%d)\n",
                label, trace_path, (int)st);
        return 1;
    }

    if (!json_mode) {
        fprintf(out_fp, "trace version=%u endian=%u records=%u wall_start_ns=%llu\n",
                (unsigned)hdr.version, (unsigned)hdr.endian,
                hdr.record_count, (unsigned long long)hdr.wall_start_ns);
    }

    trace_record_t rec;
    for (;;) {
        st = trace_reader_next(r, &rec);
        if (st == TRACE_EOF) {
            break;
        }
        if (st == TRACE_ERR_TRUNCATED) {
            fprintf(err_fp, "%s: warning: truncated trailing record\n", label);
            break;
        }
        if (st != TRACE_OK) {
            fprintf(err_fp, "%s: decode error (%d)\n", label, (int)st);
            trace_reader_close(r);
            return 1;
        }

        if (json_mode) {
            st = trace_dump_json_line(out_fp, &rec);
            if (st != TRACE_OK) {
                trace_record_free(&rec);
                trace_reader_close(r);
                return 1;
            }
        } else {
            fprintf(out_fp,
                    "#%u %-6s ocb=%u dt_ns=%llu arg=0x%08x ret=%d err=%d "
                    "in=%u out=%u\n",
                    rec.seq, op_name(rec.op), rec.ocb_id,
                    (unsigned long long)rec.t_delta_ns,
                    rec.flags_or_dcmd, rec.ret, rec.err,
                    rec.in_len, rec.out_len);
        }
        trace_record_free(&rec);
    }

    trace_reader_close(r);
    return 0;
}

