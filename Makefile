CC ?= cc
BUILD := build
GENERATORS := workloads/generators
PACKAGES := glib-2.0 yaml-0.1 jansson
RUNNER_CFLAGS ?= $(shell pkg-config --cflags $(PACKAGES))
RUNNER_LIBS ?= $(shell pkg-config --libs $(PACKAGES))
CFLAGS += -O2 -std=gnu11 -Wall -Wextra -Werror
SOURCES := $(wildcard runner/*.c)

.PHONY: all git-test-suite kernel-rebuild
all: khbench $(BUILD)/mmap_workload $(BUILD)/pte_readers $(BUILD)/make_application

khbench: $(SOURCES) $(wildcard runner/*.h) $(GENERATORS)/pte_reader_config.h $(GENERATORS)/cache_residency.h Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) $(RUNNER_CFLAGS) $(SOURCES) $(LDFLAGS) $(RUNNER_LIBS) -lm -o $@

$(BUILD):
	mkdir -p $@

$(BUILD)/mmap_workload: $(GENERATORS)/mmap_workload.c $(GENERATORS)/mmap_parallel.h $(GENERATORS)/run_case.h runner/order_fingerprint.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $< $(LDFLAGS) -o $@

$(BUILD)/pte_readers: $(GENERATORS)/pte_readers.c $(GENERATORS)/pte_reader_config.h $(GENERATORS)/run_case.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) -pthread $< $(LDFLAGS) -o $@

$(BUILD)/make_application: workloads/applications/make_application.py | $(BUILD)
	install -m 755 $< $@

git-test-suite: $(BUILD)/make_application khbench
	$< fetch-git "$(abspath $(BUILD))/git.git"

kernel-rebuild: $(BUILD)/make_application khbench
	$< fetch-linux "$(abspath $(BUILD))/linux.git"

ifeq ($(shell uname -m),x86_64)
all: $(BUILD)/repeated_exec
endif

$(BUILD)/repeated_exec: workloads/generators/repeated_exec.S workloads/generators/repeated_exec.ld | $(BUILD)
	$(CC) -nostdlib -static -no-pie -Wl,--build-id=none,-z,max-page-size=4096,-T,workloads/generators/repeated_exec.ld $< -o $@

all: $(BUILD)/etcd_application

.PHONY: etcd
etcd: khbench $(BUILD)/etcd_application
	python3 "$(BUILD)/etcd_application" fetch "$(BUILD)"

$(BUILD)/etcd_application: workloads/applications/etcd/runner.py $(BUILD)/etcd_workload.py | $(BUILD)
	install -m 0755 $< $@

$(BUILD)/etcd_workload.py: workloads/applications/etcd/workload.py | $(BUILD)
	install -m 0644 $< $@

all: $(BUILD)/cache_residency
$(BUILD)/cache_residency: workloads/generators/cache_residency.c workloads/generators/cache_residency.h workloads/generators/run_case.h | $(BUILD)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) -o $@
