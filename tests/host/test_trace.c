/* SPDX-License-Identifier: MIT */
/*
 * test_trace.c - Host unit tests for core/trace.c (ASan + UBSan).
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "trace.h"

static void test_header_codec_and_errors(void) {
    uint8_t buf[TRACE_HEADER_SIZE];
    trace_header_t in = {
        .version = TRACE_VERSION,
        .endian = TRACE_ENDIAN_LE,
        .wall_start_ns = 0x1122334455667788ULL,
        .record_count = 42U
    };
    assert(trace_encode_header(buf, &in) == TRACE_OK);
    assert(memcmp(buf, TRACE_MAGIC, TRACE_MAGIC_LEN) == 0);
    assert(buf[8] == 1U && buf[9] == 0U);
    assert(buf[10] == 1U && buf[11] == 0U);
    assert(buf[20] == 42U && buf[21] == 0U);

    trace_header_t out;
    assert(trace_decode_header(buf, &out) == TRACE_OK);
    assert(out.version == in.version);
    assert(out.endian == in.endian);
    assert(out.wall_start_ns == in.wall_start_ns);
    assert(out.record_count == in.record_count);

    uint8_t bad[TRACE_HEADER_SIZE];
    memcpy(bad, buf, sizeof(bad));
    bad[0] = 'X';
    assert(trace_decode_header(bad, &out) == TRACE_ERR_MAGIC);

    memcpy(bad, buf, sizeof(bad));
    bad[8] = 99U;
    assert(trace_decode_header(bad, &out) == TRACE_ERR_VERSION);

    memcpy(bad, buf, sizeof(bad));
    bad[10] = 2U;
    assert(trace_decode_header(bad, &out) == TRACE_ERR_ENDIAN);
}

static void test_roundtrip_all_ops(void) {
    const char *path = "build/host/test_ops.bin";
    uint8_t w_in[4]  = {0xDE, 0xAD, 0xBE, 0xEF};
    uint8_t r_out[3] = {0x01, 0x02, 0x03};
    uint8_t d_in[2]  = {0xAA, 0x55};
    uint8_t d_out[2] = {0x11, 0x22};

    trace_record_t recs[5] = {
        {.op = TRACE_OP_OPEN,   .seq = 1U, .ocb_id = 10U, .t_delta_ns = 100ULL,
         .flags_or_dcmd = 0x0002U, .ret = 0, .err = 0},
        {.op = TRACE_OP_READ,   .seq = 2U, .ocb_id = 10U, .t_delta_ns = 250ULL,
         .flags_or_dcmd = 64U, .ret = 3, .err = 0, .out_len = 3U, .out = r_out},
        {.op = TRACE_OP_WRITE,  .seq = 3U, .ocb_id = 10U, .t_delta_ns = 300ULL,
         .flags_or_dcmd = 0U, .ret = -1, .err = 5, .in_len = 4U, .in = w_in},
        {.op = TRACE_OP_DEVCTL, .seq = 4U, .ocb_id = 10U, .t_delta_ns = 400ULL,
         .flags_or_dcmd = 0x40047302U, .ret = 0, .err = 0,
         .in_len = 2U, .out_len = 2U, .in = d_in, .out = d_out},
        {.op = TRACE_OP_CLOSE,  .seq = 5U, .ocb_id = 10U, .t_delta_ns = 500ULL,
         .flags_or_dcmd = 0U, .ret = 0, .err = 0}
    };

    trace_writer_t *w = NULL;
    assert(trace_writer_open(&w, path, 987654321ULL) == TRACE_OK);
    for (size_t i = 0U; i < 5U; i++) {
        assert(trace_writer_append(w, &recs[i]) == TRACE_OK);
    }
    assert(trace_writer_close(w) == TRACE_OK);

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    assert(trace_reader_open(&r, path, &hdr) == TRACE_OK);
    assert(hdr.record_count == 5U);
    assert(hdr.wall_start_ns == 987654321ULL);

    for (size_t i = 0U; i < 5U; i++) {
        trace_record_t got;
        assert(trace_reader_next(r, &got) == TRACE_OK);
        assert(got.op == recs[i].op);
        assert(got.seq == recs[i].seq);
        assert(got.ocb_id == recs[i].ocb_id);
        assert(got.t_delta_ns == recs[i].t_delta_ns);
        assert(got.flags_or_dcmd == recs[i].flags_or_dcmd);
        assert(got.ret == recs[i].ret);
        assert(got.err == recs[i].err);
        assert(got.in_len == recs[i].in_len);
        assert(got.out_len == recs[i].out_len);
        if (got.in_len > 0U) {
            assert(memcmp(got.in, recs[i].in, got.in_len) == 0);
        }
        if (got.out_len > 0U) {
            assert(memcmp(got.out, recs[i].out, got.out_len) == 0);
        }
        trace_record_free(&got);
    }

    trace_record_t eof_rec;
    assert(trace_reader_next(r, &eof_rec) == TRACE_EOF);
    trace_reader_close(r);
}

static void test_truncated_tail(void) {
    const char *path = "build/host/test_trunc.bin";
    uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};

    trace_writer_t *w = NULL;
    assert(trace_writer_open(&w, path, 100ULL) == TRACE_OK);
    for (uint32_t i = 0U; i < 3U; i++) {
        trace_record_t rec = {
            .op = TRACE_OP_READ, .seq = i + 1U, .ocb_id = 1U,
            .flags_or_dcmd = 8U, .ret = 8, .out_len = 8U, .out = payload
        };
        assert(trace_writer_append(w, &rec) == TRACE_OK);
    }
    assert(trace_writer_close(w) == TRACE_OK);

    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, 0L, SEEK_END) == 0);
    long full_sz = ftell(fp);
    assert(full_sz > 10L);
    fclose(fp);

    /* Rewrite truncated copy missing last 5 bytes of record 3 */
    FILE *src = fopen(path, "rb");
    uint8_t *raw = malloc((size_t)full_sz);
    assert(src != NULL && raw != NULL);
    assert(fread(raw, 1U, (size_t)full_sz, src) == (size_t)full_sz);
    fclose(src);

    FILE *dst = fopen(path, "wb");
    assert(dst != NULL);
    assert(fwrite(raw, 1U, (size_t)(full_sz - 5L), dst) ==
           (size_t)(full_sz - 5L));
    fclose(dst);
    free(raw);

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    assert(trace_reader_open(&r, path, &hdr) == TRACE_OK);

    trace_record_t got;
    assert(trace_reader_next(r, &got) == TRACE_OK);
    assert(got.seq == 1U);
    trace_record_free(&got);

    assert(trace_reader_next(r, &got) == TRACE_OK);
    assert(got.seq == 2U);
    trace_record_free(&got);

    assert(trace_reader_next(r, &got) == TRACE_ERR_TRUNCATED);
    trace_reader_close(r);
}

static void test_unclosed_stale_record_count(void) {
    const char *path = "build/host/test_stale_count.bin";
    uint8_t payload[4] = {0x10, 0x20, 0x30, 0x40};

    trace_writer_t *w = NULL;
    assert(trace_writer_open(&w, path, 555ULL) == TRACE_OK);
    for (uint32_t i = 0U; i < 2U; i++) {
        trace_record_t rec = {
            .op = TRACE_OP_READ, .seq = i + 1U, .ocb_id = 1U,
            .flags_or_dcmd = 4U, .ret = 4, .out_len = 4U, .out = payload
        };
        assert(trace_writer_append(w, &rec) == TRACE_OK);
    }
    assert(trace_writer_close(w) == TRACE_OK);

    /* Zero record_count at offset 20 to simulate unclosed crash after flush */
    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, (long)TRACE_HEADER_COUNT_OFFSET, SEEK_SET) == 0);
    uint8_t zero[4] = {0, 0, 0, 0};
    assert(fwrite(zero, 1U, sizeof(zero), fp) == sizeof(zero));
    fclose(fp);

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    assert(trace_reader_open(&r, path, &hdr) == TRACE_OK);
    assert(hdr.record_count == 0U);

    trace_record_t got;
    assert(trace_reader_next(r, &got) == TRACE_OK);
    assert(got.seq == 1U);
    trace_record_free(&got);

    assert(trace_reader_next(r, &got) == TRACE_OK);
    assert(got.seq == 2U);
    trace_record_free(&got);

    assert(trace_reader_next(r, &got) == TRACE_EOF);
    trace_reader_close(r);
}

static void test_corrupt_and_limits(void) {
    uint8_t buf[128];
    trace_record_t rec = {
        .op = TRACE_OP_READ, .seq = 1U, .ocb_id = 1U,
        .flags_or_dcmd = 4U, .ret = 4
    };
    size_t sz = 0U;
    assert(trace_encode_record(buf, sizeof(buf), &rec, &sz) == TRACE_OK);
    assert(sz == TRACE_REC_FIXED_SIZE);

    /* Corrupt total_len mismatch */
    buf[0] = (uint8_t)(TRACE_REC_FIXED_SIZE + 1U);
    trace_record_t out;
    size_t consumed = 0U;
    assert(trace_decode_record(buf, sz, &out, &consumed) == TRACE_ERR_CORRUPT);

    /* Oversized in_len / out_len > 65536 */
    trace_record_t big = {
        .op = TRACE_OP_WRITE, .in_len = TRACE_MAX_PAYLOAD + 1U, .in = buf
    };
    assert(trace_encode_record(buf, sizeof(buf), &big, &sz) == TRACE_ERR_CORRUPT);
    big.in_len = 0U;
    big.in = NULL;
    big.out_len = TRACE_MAX_PAYLOAD + 1U;
    big.out = buf;
    assert(trace_encode_record(buf, sizeof(buf), &big, &sz) == TRACE_ERR_CORRUPT);
}

static void test_dump_json_line(void) {
    uint8_t in_b[2] = {0x0A, 0xFF};
    trace_record_t rec = {
        .op = TRACE_OP_DEVCTL, .seq = 7U, .ocb_id = 2U, .t_delta_ns = 1234ULL,
        .flags_or_dcmd = 0x40047302U, .ret = 0, .err = 0,
        .in_len = 2U, .in = in_b
    };
    FILE *fp = tmpfile();
    assert(fp != NULL);
    assert(trace_dump_json_line(fp, &rec) == TRACE_OK);
    rewind(fp);
    char line[256];
    assert(fgets(line, sizeof(line), fp) != NULL);
    assert(strstr(line, "\"op\":\"DEVCTL\"") != NULL);
    assert(strstr(line, "\"in\":\"0aff\"") != NULL);
    assert(strstr(line, "\"out\":\"\"") != NULL);
    fclose(fp);
}

static void test_v2_crc32c_roundtrip_and_corruption(void) {
    const char *path = "build/host/test_v2_crc.bin";
    uint8_t payload[4] = {0x12, 0x34, 0x56, 0x78};
    trace_record_t rec = {
        .op = TRACE_OP_READ, .seq = 1U, .ocb_id = 1U,
        .flags_or_dcmd = 4U, .ret = 4, .out_len = 4U, .out = payload
    };

    trace_writer_t *w = NULL;
    assert(trace_writer_open_version(&w, path, 555ULL, TRACE_VERSION_CRC) == TRACE_OK);
    assert(trace_writer_append(w, &rec) == TRACE_OK);
    assert(trace_writer_close(w) == TRACE_OK);

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    assert(trace_reader_open(&r, path, &hdr) == TRACE_OK);
    assert(hdr.version == TRACE_VERSION_CRC);
    trace_record_t got;
    assert(trace_reader_next(r, &got) == TRACE_OK);
    assert(got.out_len == 4U && memcmp(got.out, payload, 4U) == 0);
    trace_record_free(&got);
    assert(trace_reader_next(r, &got) == TRACE_EOF);
    trace_reader_close(r);

    /* Flip one payload byte and verify CRC catches it */
    FILE *fp = fopen(path, "r+b");
    assert(fp != NULL);
    assert(fseek(fp, (long)(TRACE_HEADER_SIZE + TRACE_REC_FIXED_SIZE + 1U), SEEK_SET) == 0);
    uint8_t flipped = 0xFFU;
    assert(fwrite(&flipped, 1U, 1U, fp) == 1U);
    fclose(fp);

    assert(trace_reader_open(&r, path, &hdr) == TRACE_OK);
    assert(trace_reader_next(r, &got) == TRACE_ERR_CORRUPT);
    trace_reader_close(r);
    (void)remove(path);
}

int main(void) {
    test_header_codec_and_errors();
    test_roundtrip_all_ops();
    test_truncated_tail();
    test_unclosed_stale_record_count();
    test_corrupt_and_limits();
    test_dump_json_line();
    test_v2_crc32c_roundtrip_and_corruption();
    printf("test_trace: all tests passed\n");
    return 0;
}

