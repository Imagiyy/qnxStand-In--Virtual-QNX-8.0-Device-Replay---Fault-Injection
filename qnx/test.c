/* SPDX-License-Identifier: MIT */
/*
 * test.c - `standin test` autonomous test orchestrator for QNX 8.0.
 *
 * Pre-validates trace + fault YAML, spawns `standin replay` as a fresh child,
 * waits for mount readiness, runs `--cmd` under an alarm watchdog, sends
 * SIGTERM to replay to collect shutdown counters/events, evaluates `expect:`
 * via core/report.c + core/fault_engine.c, and emits HTML/JSON reports.
 *
 * Exit codes:
 *   0 - Test scenario PASSED
 *   1 - Test scenario FAILED
 *   2 - Harness error (bad args, trace/yaml error, spawn/mount failure, I/O)
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fault_cfg.h"
#include "matcher.h"
#include "qnx_log.h"
#include "qnx_priv.h"
#include "report.h"
#include "sensor_proto.h"
#include "standin_version.h"

static void cleanup_test_tmp(const char *tmp_dir, const char *stats_path,
                             const char *stdout_path) {
    if (stdout_path != NULL && stdout_path[0] != '\0') {
        (void)unlink(stdout_path);
    }
    if (stats_path != NULL && stats_path[0] != '\0') {
        (void)unlink(stats_path);
    }
    if (tmp_dir != NULL && tmp_dir[0] != '\0') {
        (void)rmdir(tmp_dir);
    }
}

static volatile sig_atomic_t g_watchdog_fired = 0;

static void on_watchdog_alarm(int sig) {
    (void)sig;
    g_watchdog_fired = 1;
}

static void print_test_usage(void) {
    fprintf(stderr,
            "Usage: standin test --trace <trace.bin> --faults <faults.yaml> "
            "--cmd \"<client>\" --report <out.html> [--json <out.json>] "
            "[--junit <out.xml>] [--standin-bin <path>] [--mount <path>] "
            "[--eof wrap|zero|error] [--match relaxed|strict] "
            "[--extra-opens reuse|enodev] "
            "[--on-mismatch default|enosys|einval] "
            "[--expect-substr <s>] [--forbid-substr <s>] "
            "[--expect-golden <path>] [--golden-prefix <p>] "
            "[--timeout-s <N>] [-v] [-V]\n");
}

static int read_bounded_file(const char *path, size_t max_bytes,
                             char **out_buf, size_t *out_len,
                             bool *out_overflowed) {
    *out_buf = NULL;
    *out_len = 0U;
    if (out_overflowed != NULL) {
        *out_overflowed = false;
    }

    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return -1;
    }

    size_t cap = 4096U;
    size_t len = 0U;
    char *buf = malloc(cap + 1U);
    if (buf == NULL) {
        fclose(fp);
        return -1;
    }

    for (;;) {
        if (len >= max_bytes) {
            char extra;
            if (fread(&extra, 1U, 1U, fp) == 1U) {
                if (out_overflowed != NULL) {
                    *out_overflowed = true;
                }
                free(buf);
                fclose(fp);
                return 0;
            }
            break;
        }
        size_t avail = cap - len;
        size_t remain = max_bytes - len;
        size_t want = (avail < remain) ? avail : remain;
        if (want == 0U) {
            size_t new_cap = (cap <= max_bytes / 2U) ? (cap * 2U) : max_bytes;
            if (new_cap <= cap) {
                new_cap = max_bytes;
            }
            char *nb = realloc(buf, new_cap + 1U);
            if (nb == NULL) {
                free(buf);
                fclose(fp);
                return -1;
            }
            buf = nb;
            cap = new_cap;
            continue;
        }
        size_t nr = fread(buf + len, 1U, want, fp);
        len += nr;
        if (nr < want) {
            if (ferror(fp)) {
                free(buf);
                fclose(fp);
                return -1;
            }
            break;
        }
    }

    fclose(fp);
    buf[len] = '\0';
    *out_buf = buf;
    *out_len = len;
    return 0;
}

static void sleep_ms(uint32_t ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)((ms % 1000U) * 1000000UL);
    (void)nanosleep(&ts, NULL);
}

static void resolve_self_exe(const char *override_bin, const char *fallback,
                             char *buf, size_t cap, const char **out_src) {
    if (override_bin != NULL) {
        snprintf(buf, cap, "%s", override_bin);
        if (out_src != NULL) {
            *out_src = "--standin-bin";
        }
        return;
    }
#ifdef __QNXNTO__
    FILE *fp = fopen("/proc/self/exefile", "rb");
    if (fp != NULL) {
        size_t nr = fread(buf, 1U, cap - 1U, fp);
        fclose(fp);
        if (nr > 0U) {
            buf[nr] = '\0';
            while (nr > 0U &&
                   (buf[nr - 1U] == '\n' || buf[nr - 1U] == '\r' ||
                    buf[nr - 1U] == ' ' || buf[nr - 1U] == '\0')) {
                buf[--nr] = '\0';
            }
            struct stat st;
            if (buf[0] != '\0' && stat(buf, &st) == 0 &&
                access(buf, X_OK) == 0) {
                if (out_src != NULL) {
                    *out_src = "/proc/self/exefile";
                }
                return;
            }
        }
    }
#else
    ssize_t n = readlink("/proc/self/exe", buf, cap - 1U);
    if (n > 0 && (size_t)n < cap) {
        buf[n] = '\0';
        if (out_src != NULL) {
            *out_src = "/proc/self/exe";
        }
        return;
    }
#endif
    snprintf(buf, cap, "%s", (fallback != NULL) ? fallback : "standin");
    if (out_src != NULL) {
        *out_src = "argv[0]/PATH fallback";
    }
}

static bool validate_enum_opt(const char *val, const char *const *allowed,
                              size_t nallowed) {
    for (size_t i = 0U; i < nallowed; i++) {
        if (strcmp(val, allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

static int terminate_process_group(pid_t pgid_pid, int *out_status,
                                   bool *out_used_sigkill) {
    if (out_used_sigkill != NULL) {
        *out_used_sigkill = false;
    }
    if (pgid_pid <= 0) {
        return -1;
    }
    (void)kill(-pgid_pid, SIGTERM);
    for (int i = 0; i < 30; i++) {
        int st = 0;
        if (waitpid(pgid_pid, &st, WNOHANG) == pgid_pid) {
            if (out_status != NULL) {
                *out_status = st;
            }
            return 0;
        }
        sleep_ms(10U);
    }
    if (out_used_sigkill != NULL) {
        *out_used_sigkill = true;
    }
    (void)kill(-pgid_pid, SIGKILL);
    int st = 0;
    if (waitpid(pgid_pid, &st, 0) == pgid_pid) {
        if (out_status != NULL) {
            *out_status = st;
        }
        return 0;
    }
    return -1;
}

static int stop_and_reap_replay(pid_t replay_pid, int *out_status) {
    if (replay_pid <= 0) {
        return -1;
    }
    (void)kill(replay_pid, SIGTERM);
    for (int i = 0; i < 500; i++) {
        int st = 0;
        pid_t w = waitpid(replay_pid, &st, WNOHANG);
        if (w == replay_pid) {
            if (out_status != NULL) {
                *out_status = st;
            }
            return 0;
        }
        if (w < 0 && errno != EINTR) {
            return -1;
        }
        sleep_ms(10U);
    }
    (void)kill(replay_pid, SIGKILL);
    int st = 0;
    (void)waitpid(replay_pid, &st, 0);
    return -1;
}

int standin_test_main(int argc, char **argv, const char *self_prog) {
    const char *trace_path = NULL;
    const char *faults_path = NULL;
    const char *cmd_str = NULL;
    const char *report_path = NULL;
    const char *json_path = NULL;
    const char *junit_path = NULL;
    const char *standin_bin = NULL;
    const char *mount_path = SENSOR_PROXY_PATH;
    const char *eof_opt = NULL;
    const char *match_opt = NULL;
    const char *extra_opens_opt = NULL;
    const char *mismatch_opt = NULL;
    uint32_t timeout_s = 10U;
    bool verbose = false;
    report_contract_t contract;
    memset(&contract, 0, sizeof(contract));

    static const char *const k_eofs[] = {"wrap", "zero", "error"};
    static const char *const k_matches[] = {"relaxed", "strict"};
    static const char *const k_extras[] = {"reuse", "enodev"};
    static const char *const k_mismatches[] = {"default", "enosys", "einval"};

    enum {
        TEST_OPT_TRACE = 256,
        TEST_OPT_FAULTS,
        TEST_OPT_CMD,
        TEST_OPT_REPORT,
        TEST_OPT_JSON,
        TEST_OPT_JUNIT,
        TEST_OPT_STANDIN_BIN,
        TEST_OPT_MOUNT,
        TEST_OPT_EOF,
        TEST_OPT_MATCH,
        TEST_OPT_EXTRA_OPENS,
        TEST_OPT_ON_MISMATCH,
        TEST_OPT_EXPECT_SUBSTR,
        TEST_OPT_FORBID_SUBSTR,
        TEST_OPT_EXPECT_GOLDEN,
        TEST_OPT_GOLDEN_PREFIX,
        TEST_OPT_TIMEOUT_S
    };

    static const struct option long_opts[] = {
        {"trace", required_argument, NULL, TEST_OPT_TRACE},
        {"faults", required_argument, NULL, TEST_OPT_FAULTS},
        {"cmd", required_argument, NULL, TEST_OPT_CMD},
        {"report", required_argument, NULL, TEST_OPT_REPORT},
        {"json", required_argument, NULL, TEST_OPT_JSON},
        {"junit", required_argument, NULL, TEST_OPT_JUNIT},
        {"standin-bin", required_argument, NULL, TEST_OPT_STANDIN_BIN},
        {"mount", required_argument, NULL, TEST_OPT_MOUNT},
        {"eof", required_argument, NULL, TEST_OPT_EOF},
        {"match", required_argument, NULL, TEST_OPT_MATCH},
        {"extra-opens", required_argument, NULL, TEST_OPT_EXTRA_OPENS},
        {"on-mismatch", required_argument, NULL, TEST_OPT_ON_MISMATCH},
        {"expect-substr", required_argument, NULL, TEST_OPT_EXPECT_SUBSTR},
        {"forbid-substr", required_argument, NULL, TEST_OPT_FORBID_SUBSTR},
        {"expect-golden", required_argument, NULL, TEST_OPT_EXPECT_GOLDEN},
        {"golden-prefix", required_argument, NULL, TEST_OPT_GOLDEN_PREFIX},
        {"timeout-s", required_argument, NULL, TEST_OPT_TIMEOUT_S},
        {"verbose", no_argument, NULL, 'v'},
        {"version", no_argument, NULL, 'V'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };

    optind = 1;
    opterr = 0;
    int ch = -1;
    while ((ch = getopt_long(argc, argv, "vVh", long_opts, NULL)) != -1) {
        switch (ch) {
        case TEST_OPT_TRACE:
            trace_path = optarg;
            break;
        case TEST_OPT_FAULTS:
            faults_path = optarg;
            break;
        case TEST_OPT_CMD:
            cmd_str = optarg;
            break;
        case TEST_OPT_REPORT:
            report_path = optarg;
            break;
        case TEST_OPT_JSON:
            json_path = optarg;
            break;
        case TEST_OPT_JUNIT:
            junit_path = optarg;
            break;
        case TEST_OPT_STANDIN_BIN:
            if (optarg[0] == '\0') {
                print_test_usage();
                return 2;
            }
            standin_bin = optarg;
            break;
        case TEST_OPT_MOUNT:
            mount_path = optarg;
            break;
        case TEST_OPT_EOF:
            if (!validate_enum_opt(optarg, k_eofs, 3U)) {
                print_test_usage();
                return 2;
            }
            eof_opt = optarg;
            break;
        case TEST_OPT_MATCH:
            if (!validate_enum_opt(optarg, k_matches, 2U)) {
                print_test_usage();
                return 2;
            }
            match_opt = optarg;
            break;
        case TEST_OPT_EXTRA_OPENS:
            if (!validate_enum_opt(optarg, k_extras, 2U)) {
                print_test_usage();
                return 2;
            }
            extra_opens_opt = optarg;
            break;
        case TEST_OPT_ON_MISMATCH:
            if (!validate_enum_opt(optarg, k_mismatches, 3U)) {
                print_test_usage();
                return 2;
            }
            mismatch_opt = optarg;
            break;
        case TEST_OPT_EXPECT_SUBSTR:
            if (optarg[0] == '\0') {
                fprintf(stderr, "standin test: empty --expect-substr\n");
                return 2;
            }
            if (contract.nexpect_substrs >= REPORT_MAX_CONTRACT_RULES) {
                fprintf(stderr, "standin test: too many --expect-substr rules (max %u)\n",
                        (unsigned)REPORT_MAX_CONTRACT_RULES);
                return 2;
            }
            contract.expect_substrs[contract.nexpect_substrs++] = optarg;
            break;
        case TEST_OPT_FORBID_SUBSTR:
            if (optarg[0] == '\0') {
                fprintf(stderr, "standin test: empty --forbid-substr\n");
                return 2;
            }
            if (contract.nforbid_substrs >= REPORT_MAX_CONTRACT_RULES) {
                fprintf(stderr, "standin test: too many --forbid-substr rules (max %u)\n",
                        (unsigned)REPORT_MAX_CONTRACT_RULES);
                return 2;
            }
            contract.forbid_substrs[contract.nforbid_substrs++] = optarg;
            break;
        case TEST_OPT_EXPECT_GOLDEN:
            if (optarg[0] == '\0' || contract.has_golden) {
                fprintf(stderr, "standin test: invalid or duplicate --expect-golden\n");
                return 2;
            }
            contract.has_golden = true;
            contract.golden_path = optarg;
            break;
        case TEST_OPT_GOLDEN_PREFIX:
            if (optarg[0] == '\0' || contract.golden_prefix != NULL) {
                fprintf(stderr, "standin test: invalid or duplicate --golden-prefix\n");
                return 2;
            }
            contract.golden_prefix = optarg;
            break;
        case TEST_OPT_TIMEOUT_S: {
            uint32_t tv = 0U;
            if (standin_parse_u32_base(optarg, 10, 3600U, &tv) != 0 ||
                tv == 0U) {
                fprintf(stderr,
                        "standin test: invalid --timeout-s '%s' (1..3600)\n",
                        optarg);
                return 2;
            }
            timeout_s = tv;
            break;
        }
        case 'v':
            verbose = true;
            break;
        case 'V':
            printf("standin %s\n", STANDIN_VERSION);
            return 0;
        case 'h':
            print_test_usage();
            return 0;
        default:
            print_test_usage();
            return 2;
        }
    }
    if (optind < argc) {
        print_test_usage();
        return 2;
    }

    if (trace_path == NULL || faults_path == NULL || cmd_str == NULL ||
        cmd_str[0] == '\0' || report_path == NULL) {
        print_test_usage();
        return 2;
    }

    char contract_err[256];
    if (!report_validate_contract(&contract, contract_err,
                                  sizeof(contract_err))) {
        fprintf(stderr, "standin test: %s\n", contract_err);
        return 2;
    }

    char *golden_buf = NULL;
    size_t golden_len = 0U;
    if (contract.has_golden) {
        bool golden_overflow = false;
        if (read_bounded_file(contract.golden_path, REPORT_MAX_STDOUT_BYTES,
                              &golden_buf, &golden_len, &golden_overflow) != 0 ||
            golden_overflow) {
            fprintf(stderr, "standin test: unreadable or oversized golden '%s'\n",
                    contract.golden_path);
            free(golden_buf);
            return 2;
        }
        contract.golden_data = golden_buf;
        contract.golden_len = golden_len;
    }

    /* Pre-flight validate trace and YAML before spawning child processes. */
    matcher_t *preflight_m = NULL;
    matcher_cfg_t mcfg = matcher_default_cfg();
    trace_status_t tst = matcher_load(&preflight_m, trace_path, &mcfg);
    if (tst != TRACE_OK) {
        fprintf(stderr, "standin test: invalid trace '%s' (err=%d)\n",
                trace_path, (int)tst);
        free(golden_buf);
        return 2;
    }
    matcher_free(preflight_m);

    fault_cfg_t fcfg;
    char cfg_err[256];
    if (fault_cfg_load(faults_path, &fcfg, cfg_err, sizeof(cfg_err)) != 0) {
        fprintf(stderr, "standin test: fault YAML error: %s\n", cfg_err);
        free(golden_buf);
        return 2;
    }

    struct stat sb;
    if (lstat(mount_path, &sb) == 0) {
        fprintf(stderr,
                "standin test: mount path '%s' already exists; stop existing server\n",
                mount_path);
        free(golden_buf);
        return 2;
    }

    char self_exe[PATH_MAX];
    const char *exe_src = NULL;
    resolve_self_exe(standin_bin, self_prog, self_exe, sizeof(self_exe),
                     &exe_src);
    if (verbose) {
        fprintf(stderr, "standin test: using standin binary '%s' (%s)\n",
                self_exe, exe_src);
    }

    char tmp_dir[] = "/tmp/standin_test_XXXXXX";
    if (mkdtemp(tmp_dir) == NULL) {
        perror("standin test: mkdtemp");
        free(golden_buf);
        return 2;
    }

    char stats_path[256];
    snprintf(stats_path, sizeof(stats_path), "%s/stats.txt", tmp_dir);

    char stdout_path[256];
    snprintf(stdout_path, sizeof(stdout_path), "%s/stdout.txt", tmp_dir);

    const char *rargv[24];
    int rargc = 0;
    rargv[rargc++] = self_exe;
    rargv[rargc++] = "replay";
    rargv[rargc++] = "--trace";
    rargv[rargc++] = trace_path;
    rargv[rargc++] = "--mount";
    rargv[rargc++] = mount_path;
    rargv[rargc++] = "--faults";
    rargv[rargc++] = faults_path;
    rargv[rargc++] = "--stats-out";
    rargv[rargc++] = stats_path;
    if (eof_opt != NULL) {
        rargv[rargc++] = "--eof";
        rargv[rargc++] = eof_opt;
    }
    if (match_opt != NULL) {
        rargv[rargc++] = "--match";
        rargv[rargc++] = match_opt;
    }
    if (extra_opens_opt != NULL) {
        rargv[rargc++] = "--extra-opens";
        rargv[rargc++] = extra_opens_opt;
    }
    if (mismatch_opt != NULL) {
        rargv[rargc++] = "--on-mismatch";
        rargv[rargc++] = mismatch_opt;
    }
    if (verbose) {
        rargv[rargc++] = "-v";
    }
    rargv[rargc] = NULL;

    pid_t replay_pid = fork();
    if (replay_pid < 0) {
        perror("standin test: fork replay");
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }
    if (replay_pid == 0) {
        execvp(self_exe, (char *const *)rargv);
        fprintf(stderr, "standin test: execvp('%s') replay failed: %s\n",
                self_exe, strerror(errno));
        _exit(127);
    }

    /* Bounded poll until replay attaches mount_path or exits early. */
    bool mounted = false;
    for (int i = 0; i < 500; i++) {
        int rst = 0;
        pid_t w = waitpid(replay_pid, &rst, WNOHANG);
        if (w == replay_pid || w < 0) {
            fprintf(stderr, "standin test: replay failed to start\n");
            cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
            free(golden_buf);
            return 2;
        }
        if (lstat(mount_path, &sb) == 0) {
            mounted = true;
            break;
        }
        sleep_ms(10U);
    }
    if (!mounted) {
        fprintf(stderr, "standin test: mount '%s' never appeared\n", mount_path);
        (void)stop_and_reap_replay(replay_pid, NULL);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    struct sigaction sa_new;
    struct sigaction sa_old;
    memset(&sa_new, 0, sizeof(sa_new));
    sa_new.sa_handler = on_watchdog_alarm;
    sigemptyset(&sa_new.sa_mask);
    sa_new.sa_flags = 0; /* Do NOT set SA_RESTART; waitpid must return EINTR. */
    if (sigaction(SIGALRM, &sa_new, &sa_old) != 0) {
        perror("standin test: sigaction");
        (void)stop_and_reap_replay(replay_pid, NULL);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    int out_fd = open(stdout_path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (out_fd < 0) {
        perror("standin test: open stdout capture");
        (void)sigaction(SIGALRM, &sa_old, NULL);
        (void)stop_and_reap_replay(replay_pid, NULL);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    g_watchdog_fired = 0;
    pid_t client_pid = fork();
    if (client_pid < 0) {
        perror("standin test: fork client");
        close(out_fd);
        (void)sigaction(SIGALRM, &sa_old, NULL);
        (void)stop_and_reap_replay(replay_pid, NULL);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }
    if (client_pid == 0) {
        (void)setpgid(0, 0);
        if (dup2(out_fd, STDOUT_FILENO) < 0) {
            _exit(127);
        }
        close(out_fd);
        execl("/bin/sh", "sh", "-c", cmd_str, (char *)NULL);
        _exit(127);
    }
    close(out_fd);

    (void)alarm(timeout_s);
    bool client_done = false;
    bool client_timed_out = false;
    bool replay_died = false;
    int cst = 0;

    while (!client_done) {
        pid_t w = waitpid(-1, &cst, 0);
        if (w == client_pid) {
            client_done = true;
            break;
        }
        if (w == replay_pid) {
            replay_died = true;
            break;
        }
        if (w == -1 && errno == EINTR) {
            if (g_watchdog_fired) {
                pid_t chk = waitpid(client_pid, &cst, WNOHANG);
                if (chk == client_pid) {
                    client_done = true;
                    break;
                }
                client_timed_out = true;
                break;
            }
            continue;
        }
        if (w == -1) {
            break;
        }
    }
    (void)alarm(0U);
    (void)sigaction(SIGALRM, &sa_old, NULL);

    if (replay_died) {
        if (!client_done) {
            (void)terminate_process_group(client_pid, NULL, NULL);
        }
        fprintf(stderr, "standin test: replay exited prematurely\n");
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    /*
     * Critical teardown order:
     * 1. Verdict timeout is already latched in client_timed_out.
     * 2. Stop replay first so pending_drain_shutdown() releases parked requests
     *    with MsgError(rcvid, ENODEV).
     * 3. Only then wait for and reap the client process group.
     */
    int rst = 0;
    if (stop_and_reap_replay(replay_pid, &rst) != 0 ||
        !WIFEXITED(rst) || WEXITSTATUS(rst) != 0) {
        if (!client_done) {
            (void)terminate_process_group(client_pid, NULL, NULL);
        }
        fprintf(stderr, "standin test: replay failed clean shutdown\n");
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    int client_exit_code = 124;
    const char *watchdog_sig = NULL;
    if (!client_done) {
        bool used_sigkill = false;
        bool exited_cleanly = false;
        int term_cst = 0;
        pid_t w_after_drain = waitpid(client_pid, &term_cst, WNOHANG);
        int trc = (w_after_drain == client_pid)
                      ? 0
                      : terminate_process_group(client_pid, &term_cst,
                                                &used_sigkill);
        if (trc == 0) {
            if (WIFEXITED(term_cst)) {
                client_exit_code = WEXITSTATUS(term_cst);
                exited_cleanly = true;
            } else if (WIFSIGNALED(term_cst)) {
                client_exit_code = 128 + WTERMSIG(term_cst);
            }
        } else {
            client_exit_code = 124;
        }
        if (client_timed_out) {
            if (exited_cleanly) {
                watchdog_sig = "replay drained ENODEV";
            } else {
                watchdog_sig = used_sigkill ? "SIGTERM -> SIGKILL" : "SIGTERM";
            }
        }
    } else if (WIFEXITED(cst)) {
        client_exit_code = WEXITSTATUS(cst);
    } else if (WIFSIGNALED(cst)) {
        client_exit_code = 128 + WTERMSIG(cst);
    }

    report_stats_t stats;
    int read_rc = report_read_stats_file(stats_path, &stats);
    if (read_rc != 0) {
        fprintf(stderr, "standin test: failed reading stats from '%s'\n",
                stats_path);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        free(golden_buf);
        return 2;
    }

    char *stdout_buf = NULL;
    size_t stdout_len = 0U;
    bool stdout_overflowed = false;
    bool need_stdout = report_contract_has_rules(&contract);
    if (need_stdout) {
        int s_rc = read_bounded_file(stdout_path, REPORT_MAX_STDOUT_BYTES,
                                     &stdout_buf, &stdout_len,
                                     &stdout_overflowed);
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
        if (s_rc != 0) {
            fprintf(stderr, "standin test: failed reading client stdout '%s'\n",
                    stdout_path);
            report_stats_free(&stats);
            free(golden_buf);
            return 2;
        }
    } else {
        cleanup_test_tmp(tmp_dir, stats_path, stdout_path);
    }

    char fail_reason[256];
    bool passed = report_evaluate_verdict(&fcfg,
                                          client_exit_code,
                                          client_timed_out,
                                          watchdog_sig,
                                          stats.counters.mismatches,
                                          stats.counters.unblocks,
                                          stats.pending_remaining,
                                          fail_reason,
                                          sizeof(fail_reason));
    if (passed && need_stdout) {
        char contract_reason[256];
        if (!report_evaluate_contract(&contract, stdout_buf, stdout_len,
                                      stdout_overflowed, contract_reason,
                                      sizeof(contract_reason))) {
            passed = false;
            snprintf(fail_reason, sizeof(fail_reason), "%s", contract_reason);
        }
    }
    free(stdout_buf);
    free(golden_buf);

    report_data_t rdata;
    memset(&rdata, 0, sizeof(rdata));
    rdata.passed = passed;
    rdata.scenario = fcfg.scenario;
    rdata.trace_path = trace_path;
    rdata.faults_path = faults_path;
    rdata.mount_path = mount_path;
    rdata.command = cmd_str;
    rdata.fail_reason = fail_reason;
    rdata.configured_timeout_s = timeout_s;
    rdata.client_exit_code = client_exit_code;
    rdata.client_timed_out = client_timed_out;
    rdata.has_expect = true;
    rdata.expect = fcfg.expect;
    rdata.counters = stats.counters;
    rdata.qnx_api = stats.qnx_api;
    rdata.events = stats.events;
    rdata.nevents = stats.nevents;

    if (report_write_html_file(report_path, &rdata) != 0) {
        fprintf(stderr, "standin test: failed writing HTML report '%s'\n",
                report_path);
        report_stats_free(&stats);
        return 2;
    }
    if (json_path != NULL &&
        report_write_json_file(json_path, &rdata) != 0) {
        fprintf(stderr, "standin test: failed writing JSON report '%s'\n",
                json_path);
        report_stats_free(&stats);
        return 2;
    }
    if (junit_path != NULL &&
        report_write_junit_xml_file(junit_path, &rdata) != 0) {
        fprintf(stderr, "standin test: failed writing JUnit XML report '%s'\n",
                junit_path);
        report_stats_free(&stats);
        return 2;
    }

    qnx_log_init("standin_test");
    qnx_log_msg(SLOG2_INFO, "standin test: verdict=%s scenario=%s client_exit=%d",
                passed ? "PASS" : "FAIL", fcfg.scenario, client_exit_code);
    qnx_log_shutdown();

    printf("standin test: verdict=%s scenario=%s client_exit=%d "
           "requests=%llu mismatches=%llu faults=%llu unblocks=%llu "
           "drained=%llu pending_remaining=%llu report=%s%s%s\n",
           passed ? "PASS" : "FAIL",
           fcfg.scenario,
           client_exit_code,
           (unsigned long long)stats.counters.requests_served,
           (unsigned long long)stats.counters.mismatches,
           (unsigned long long)stats.counters.faults_injected,
           (unsigned long long)stats.counters.unblocks,
           (unsigned long long)stats.counters.drained,
           (unsigned long long)stats.pending_remaining,
           report_path,
           (fail_reason[0] != '\0') ? " reason=" : "",
           (fail_reason[0] != '\0') ? fail_reason : "");

    report_stats_free(&stats);
    return passed ? 0 : 1;
}
