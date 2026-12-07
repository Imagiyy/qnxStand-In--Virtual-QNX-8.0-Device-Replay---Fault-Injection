/*
 * main.c - CLI entrypoint for `standin` (M4b: record, replay, dump).
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "standin_version.h"
#include "trace.h"

int standin_record_main(int argc, char **argv);
int standin_replay_main(int argc, char **argv);
int standin_test_main(int argc, char **argv, const char *self_prog);

static const char *op_str(uint8_t op) {
    switch (op) {
    case TRACE_OP_OPEN:   return "OPEN";
    case TRACE_OP_CLOSE:  return "CLOSE";
    case TRACE_OP_READ:   return "READ";
    case TRACE_OP_WRITE:  return "WRITE";
    case TRACE_OP_DEVCTL: return "DEVCTL";
    default:              return "UNKNOWN";
    }
}

static void print_dump_usage(void) {
    fprintf(stderr, "Usage: standin dump --trace <trace.bin> [--json]\n");
}

static int standin_dump_main(int argc, char **argv) {
    const char *trace_path = NULL;
    bool json_mode = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            trace_path = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            json_mode = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_dump_usage();
            return 0;
        } else {
            print_dump_usage();
            return 2;
        }
    }

    if (trace_path == NULL) {
        print_dump_usage();
        return 2;
    }

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    trace_status_t st = trace_reader_open(&r, trace_path, &hdr);
    if (st != TRACE_OK) {
        fprintf(stderr, "standin dump: failed to open %s (%d)\n",
                trace_path, (int)st);
        return 1;
    }

    if (!json_mode) {
        printf("trace version=%u endian=%u records=%u wall_start_ns=%llu\n",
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
            fprintf(stderr, "standin dump: warning: truncated trailing record\n");
            break;
        }
        if (st != TRACE_OK) {
            fprintf(stderr, "standin dump: decode error (%d)\n", (int)st);
            trace_reader_close(r);
            return 1;
        }

        if (json_mode) {
            st = trace_dump_json_line(stdout, &rec);
            if (st != TRACE_OK) {
                trace_record_free(&rec);
                trace_reader_close(r);
                return 1;
            }
        } else {
            printf("#%u %-6s ocb=%u dt_ns=%llu arg=0x%08x ret=%d err=%d "
                   "in=%u out=%u\n",
                   rec.seq, op_str(rec.op), rec.ocb_id,
                   (unsigned long long)rec.t_delta_ns,
                   rec.flags_or_dcmd, rec.ret, rec.err,
                   rec.in_len, rec.out_len);
        }
        trace_record_free(&rec);
    }

    trace_reader_close(r);
    return 0;
}

static void print_main_usage(void) {
    fprintf(stderr,
            "standin %s - QNX 8.0 virtual Resource Manager harness\n"
            "Usage: standin <record|replay|dump|test> [options]\n"
            "       standin --version | --help\n",
            STANDIN_VERSION);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_main_usage();
        return 2;
    }

    if (strcmp(argv[1], "-V") == 0 || strcmp(argv[1], "--version") == 0) {
        printf("standin %s\n", STANDIN_VERSION);
        return 0;
    }
    if (strcmp(argv[1], "record") == 0) {
        return standin_record_main(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "replay") == 0) {
        return standin_replay_main(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "dump") == 0) {
        return standin_dump_main(argc - 1, argv + 1);
    }
    if (strcmp(argv[1], "test") == 0) {
        return standin_test_main(argc - 1, argv + 1, argv[0]);
    }
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        print_main_usage();
        return 0;
    }

    print_main_usage();
    return 2;
}

