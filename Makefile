# Stand-In Makefile — QNX 8.0 virtual Resource Manager harness

HOST_CC      ?= gcc
HOST_CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -g -fsanitize=address,undefined -Iinclude -Icore
HOST_LDFLAGS := -fsanitize=address,undefined

QCC          ?= qcc
QNX_ARCH     ?= x86_64
QCC_TARGET   := -Vgcc_nto$(QNX_ARCH)
QNX_CFLAGS   := $(QCC_TARGET) -Wall -Wextra -Werror -O2 -Iinclude -Icore
QNX_LDFLAGS  := $(QCC_TARGET)
PREFIX       ?= /usr/local

BUILD_HOST   := build/host
BUILD_QNX    := build/qnx

CORE_SRCS    := $(wildcard core/*.c)
CORE_OBJS    := $(patsubst core/%.c,$(BUILD_HOST)/%.o,$(CORE_SRCS))
HOST_TESTS   := $(wildcard tests/host/*.c)
HOST_BINS    := $(patsubst tests/host/%.c,$(BUILD_HOST)/%,$(HOST_TESTS))

QNX_BINS     := $(BUILD_QNX)/standin $(BUILD_QNX)/sensor_real $(BUILD_QNX)/standin_proxy $(BUILD_QNX)/test_client $(BUILD_QNX)/demo_client

QNX_IP       ?=
QNX_USER     ?= root
QNX_PORT     ?= 22
QNX_DEST     ?= /tmp/
SSH_HOST     := $(patsubst [%],%,$(QNX_IP))
SCP_HOST     := $(if $(filter [%],$(QNX_IP)),$(QNX_IP),$(if $(findstring :,$(QNX_IP)),[$(QNX_IP)],$(QNX_IP)))
QNX_DEST_DIR := $(patsubst %/,%,$(QNX_DEST))

.PHONY: all host test-host section8-check secpol qnx deploy demo install clean

all: host

$(BUILD_HOST) $(BUILD_QNX):
	mkdir -p $@

$(BUILD_HOST)/%.o: core/%.c | $(BUILD_HOST)
	$(HOST_CC) $(HOST_CFLAGS) -c $< -o $@

$(BUILD_HOST)/%: tests/host/%.c $(CORE_OBJS) | $(BUILD_HOST)
	$(HOST_CC) $(HOST_CFLAGS) $< $(CORE_OBJS) $(HOST_LDFLAGS) -o $@

$(BUILD_HOST)/standin_host: tools/standin_host.c $(CORE_OBJS) | $(BUILD_HOST)
	$(HOST_CC) $(HOST_CFLAGS) $< $(CORE_OBJS) $(HOST_LDFLAGS) -o $@

host: $(CORE_OBJS) $(BUILD_HOST)/standin_host | $(BUILD_HOST)
	@if [ -z "$(CORE_SRCS)" ]; then \
		echo "[host] skeleton ready (no core/*.c modules yet)"; \
	else \
		echo "[host] built $(words $(CORE_OBJS)) core object(s)"; \
	fi

section8-check:
	@if grep -rnEi 'latency|throughput|overhead|benchmark|µs|us/' core/report.c core/report.h tests/data/ tests/run_ci_suite.sh qnx/ core/ include/ faults/ secpol/ tools/; then \
		echo "ERROR: Section 8 forbidden timing/benchmark token found!" >&2; \
		exit 1; \
	fi
	@if grep -rnEi 'timeout|elapsed|duration|wall_|_ns\b|clock|gettime|\bms\b' core/report.c core/report.h tests/data/golden_report.* | \
	   grep -Ev 'configured_timeout_s|timeout_s|Configured Timeout|watchdog timeout reached|configured (%lu|[0-9]+) ms|Deterministic Stand-In test summary\. Any ms or s|configured rule or watchdog parameters'; then \
		echo "ERROR: Un-whitelisted timing token in report templates!" >&2; \
		exit 1; \
	fi
	@echo "[section8-check] report templates and sources clean"

test-host: section8-check host $(HOST_BINS)
	@if [ -z "$(HOST_BINS)" ]; then \
		echo "[test-host] skeleton ready (no tests/host/*.c tests yet)"; \
	else \
		for t in $(HOST_BINS); do \
			echo "[test-host] running $$t"; \
			$$t || exit 1; \
		done; \
	fi
	@echo "[test-host] running tests/host/test_fault_synth.py"
	python3 tests/host/test_fault_synth.py

$(BUILD_QNX)/standin: qnx/main.c qnx/record.c qnx/replay.c qnx/test.c qnx/fault_glue.c qnx/pending.c \
                     qnx/fwd_common.h qnx/qnx_log.h qnx/atomic_stderr.h \
                     core/trace.c core/matcher.c core/fault_cfg.c core/fault_engine.c core/report.c \
                     core/trace.h core/matcher.h core/fault_cfg.h core/fault_engine.h core/report.h \
                     include/standin_trace.h include/standin_fault.h include/standin_version.h | $(BUILD_QNX)
	$(QCC) $(QNX_CFLAGS) qnx/main.c qnx/record.c qnx/replay.c qnx/test.c qnx/fault_glue.c qnx/pending.c \
		core/trace.c core/matcher.c core/fault_cfg.c core/fault_engine.c core/report.c $(QNX_LDFLAGS) -lslog2 -o $@

$(BUILD_QNX)/sensor_real: qnx/sensor_real.c include/sensor_proto.h | $(BUILD_QNX)
	$(QCC) $(QNX_CFLAGS) $< $(QNX_LDFLAGS) -o $@

$(BUILD_QNX)/standin_proxy: qnx/standin_proxy.c | $(BUILD_QNX)
	$(QCC) $(QNX_CFLAGS) $< $(QNX_LDFLAGS) -o $@

$(BUILD_QNX)/test_client: qnx/test_client.c include/sensor_proto.h | $(BUILD_QNX)
	$(QCC) $(QNX_CFLAGS) $< $(QNX_LDFLAGS) -o $@

$(BUILD_QNX)/demo_client: qnx/demo_client.c qnx/atomic_stderr.h include/sensor_proto.h | $(BUILD_QNX)
	$(QCC) $(QNX_CFLAGS) $< $(QNX_LDFLAGS) -o $@

$(BUILD_QNX)/standin_secpol.bin: secpol/standin.pol | $(BUILD_QNX)
	secpolcompile -m -p 1 -o $@ $<

secpol: $(BUILD_QNX)/standin_secpol.bin
	@echo "[secpol] compiled: $<"

qnx: $(QNX_BINS)
	@echo "[qnx] built: $(QNX_BINS)"

deploy: qnx
	@if [ -z "$(QNX_IP)" ]; then \
		echo "Usage: make deploy QNX_IP=<target-ip>" >&2; \
		exit 2; \
	fi
	ssh -p $(QNX_PORT) $(QNX_USER)@$(SSH_HOST) "mkdir -p $(QNX_DEST_DIR)/faults $(QNX_DEST_DIR)/synth_faults"
	scp -O -P $(QNX_PORT) $(QNX_BINS) tests/data/sensor_session.bin tests/run_ci_suite.sh tests/quickstart.sh $(QNX_USER)@$(SCP_HOST):$(QNX_DEST_DIR)/
	scp -O -P $(QNX_PORT) faults/*.yaml $(QNX_USER)@$(SCP_HOST):$(QNX_DEST_DIR)/faults/

demo: deploy
	ssh -p $(QNX_PORT) $(QNX_USER)@$(SSH_HOST) "chmod +x $(QNX_DEST_DIR)/quickstart.sh && sh $(QNX_DEST_DIR)/quickstart.sh"

install: host
	install -d "$(DESTDIR)$(PREFIX)/bin" "$(DESTDIR)$(PREFIX)/include/standin" "$(DESTDIR)$(PREFIX)/share/standin/faults" "$(DESTDIR)$(PREFIX)/share/man/man1" "$(DESTDIR)$(PREFIX)/share/standin/completions"
	install -m 0755 $(BUILD_HOST)/standin_host "$(DESTDIR)$(PREFIX)/bin/standin_host"
	install -m 0644 include/*.h core/*.h "$(DESTDIR)$(PREFIX)/include/standin/"
	install -m 0644 faults/*.yaml "$(DESTDIR)$(PREFIX)/share/standin/faults/"
	install -m 0644 man/*.1 "$(DESTDIR)$(PREFIX)/share/man/man1/"
	install -m 0644 completions/* "$(DESTDIR)$(PREFIX)/share/standin/completions/"

clean:
	rm -rf build

