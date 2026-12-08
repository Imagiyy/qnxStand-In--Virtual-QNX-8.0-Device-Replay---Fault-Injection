/* SPDX-License-Identifier: MIT */
/*
 * main.c - CLI entrypoint for `standin` (M4b: record, replay, dump).
 */
#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "standin_version.h"
#include "trace.h"

int standin_record_main(int argc, char **argv);
int standin_replay_main(int argc, char **argv);
int standin_test_main(int argc, char **argv, const char *self_prog);

static void print_dump_usage(void) {
    fprintf(stderr, "Usage: standin dump --trace <trace.bin> [--json] [-V]\n");
}

static int standin_dump_main(int argc, char **argv) {
    const char *trace_path = NULL;
    bool json_mode = false;

    static const struct option k_dump_opts[] = {
        {"trace",   required_argument, NULL, 't'},
        {"json",    no_argument,       NULL, 'j'},
        {"version", no_argument,       NULL, 'V'},
        {"help",    no_argument,       NULL, 'h'},
        {NULL,      0,                 NULL,  0}
    };

    optind = 1;
    opterr = 0;
    int ch;
    while ((ch = getopt_long(argc, argv, "t:jVh", k_dump_opts, NULL)) != -1) {
        switch (ch) {
        case 't':
            trace_path = optarg;
            break;
        case 'j':
            json_mode = true;
            break;
        case 'V':
            printf("standin %s\n", STANDIN_VERSION);
            return 0;
        case 'h':
            print_dump_usage();
            return 0;
        default:
            print_dump_usage();
            return 2;
        }
    }
    if (optind < argc || trace_path == NULL) {
        print_dump_usage();
        return 2;
    }

    return trace_cli_dump_file("standin dump", trace_path, json_mode,
                               stdout, stderr);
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

