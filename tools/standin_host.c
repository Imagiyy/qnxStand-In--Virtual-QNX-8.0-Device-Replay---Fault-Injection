/*
 * standin_host.c - Host-side utility exposing core/ trace dumper and fault
 * config checker under Linux gcc (ASan + UBSan) for host tools and CI tests.
 */
#include <stdio.h>
#include <string.h>

#include "fault_cfg.h"
#include "trace.h"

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

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s dump --trace <trace.bin> [--json]\n"
            "  %s check-faults --trace <trace.bin> --faults <faults.yaml>\n",
            prog, prog);
}

static int cmd_dump(int argc, char **argv) {
    const char *trace_path = NULL;
    bool json_mode = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            trace_path = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0) {
            json_mode = true;
        } else {
            return 2;
        }
    }
    if (trace_path == NULL) {
        return 2;
    }

    trace_reader_t *r = NULL;
    trace_header_t hdr;
    trace_status_t st = trace_reader_open(&r, trace_path, &hdr);
    if (st != TRACE_OK) {
        fprintf(stderr, "standin_host dump: failed to open %s (%d)\n",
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
            fprintf(stderr, "standin_host dump: truncated trailing record\n");
            break;
        }
        if (st != TRACE_OK) {
            fprintf(stderr, "standin_host dump: decode error (%d)\n", (int)st);
            trace_reader_close(r);
            return 1;
        }
        if (json_mode) {
            if (trace_dump_json_line(stdout, &rec) != TRACE_OK) {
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

static int cmd_check_faults(int argc, char **argv) {
    const char *trace_path = NULL;
    const char *faults_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--trace") == 0 && i + 1 < argc) {
            trace_path = argv[++i];
        } else if (strcmp(argv[i], "--faults") == 0 && i + 1 < argc) {
            faults_path = argv[++i];
        } else {
            return 2;
        }
    }
    if (trace_path == NULL || faults_path == NULL) {
        return 2;
    }

    fault_cfg_t fcfg;
    char err[256];
    if (fault_cfg_load(faults_path, &fcfg, err, sizeof(err)) != 0) {
        fprintf(stderr, "standin_host check-faults: %s\n", err);
        return 2;
    }

    size_t warnings = 0U;
    if (fault_cfg_check_against_trace(&fcfg, trace_path, stderr, &warnings) != 0) {
        fprintf(stderr, "standin_host check-faults: failed checking %s\n",
                trace_path);
        return 1;
    }

    printf("check-faults: scenario=%s rules=%zu warnings=%zu\n",
           fcfg.scenario, fcfg.nrules, warnings);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 2;
    }
    if (strcmp(argv[1], "dump") == 0) {
        int rc = cmd_dump(argc - 1, argv + 1);
        if (rc == 2) {
            print_usage(argv[0]);
        }
        return rc;
    }
    if (strcmp(argv[1], "check-faults") == 0) {
        int rc = cmd_check_faults(argc - 1, argv + 1);
        if (rc == 2) {
            print_usage(argv[0]);
        }
        return rc;
    }
    print_usage(argv[0]);
    return 2;
}

