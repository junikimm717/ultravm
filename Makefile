# SPDX-License-Identifier: GPL-2.0-only
# Builds everything into build/. "make help" lists the targets.

BUILD ?= build
DOWNLOADS ?= $(BUILD)/dl
# Where "make install" puts things. DESTDIR, for packages, goes in front of all of them.
PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib
INSTALL_OPTIONS = --prefix="$(PREFIX)" --bindir="$(BINDIR)" --libdir="$(LIBDIR)"
# How long "make fuzz" runs, in seconds
DURATION ?= 60

CFLAGS := -O2 -g -Wall -Wextra -Wno-format-truncation
ifdef STATIC
LDFLAGS += -static
endif
# Identifies the code that snapshots depend on
FVM_ID = -DFVM_ID=\"$$(cat $(BUILD)/id)\"

# Programs for the guest do without a libc, so that they work in any image
GUEST_CFLAGS := -Os -static -nostdlib -ffreestanding -fno-stack-protector \
	-fcf-protection=none -fno-asynchronous-unwind-tables -Wl,--build-id=none
# A tiny libc that comes with Linux, in header files only
NOLIBC := $(BUILD)/linux/tools/include/nolibc

# tests/fuzz/mutants.py replaces this by a copy with a bug
VMM := src/vmm
VMM_SOURCES := $(wildcard $(VMM)/*.c)
VMM_HEADERS := $(wildcard $(VMM)/*.h)
CLI_SOURCES := $(wildcard src/cli/*.c)
AGENT_SOURCES := $(wildcard src/agent/*.c)
# Tests bring their own main()
VMM_MODULES := $(filter-out $(VMM)/main.c,$(VMM_SOURCES))

# fvm-image is written in Python, and imports its modules from the directory it is in
IMAGE_TOOL := $(patsubst src/cli/%,$(BUILD)/%,src/cli/fvm-image $(wildcard src/cli/image_*))

PROGRAMS := $(addprefix $(BUILD)/,fastvm fvm fvm-agent) $(IMAGE_TOOL)
TESTS := $(BUILD)/tests
LINT_TOOLS := $(BUILD)/lint-tools

# The programs in Go are static, without any path of this machine in them. The only library of the
# web server is in web/vendor, so that building needs no network access.
GO_BUILD := CGO_ENABLED=0 GOTOOLCHAIN=local GOCACHE=$(abspath $(BUILD))/go-cache \
	go build -trimpath -buildvcs=false -ldflags "-s -w -buildid="
WEB_SOURCES := $(wildcard web/*.go web/go.* web/static/* web/static/xterm/*)

all: $(PROGRAMS) kernel ## build the programs and the kernel (default)

kernel: $(BUILD)/vmlinux ## build only the kernel

web: $(BUILD)/fvm-web ## build the web server. Needs Go

swarm: $(BUILD)/ultravm ## build ultravm, which runs many jobs in VMs. Needs Go

web-dev: all ## run the web server from its source; changes to the page show after a reload
	cd web && go run .

lint: $(LINT_TOOLS)/.installed ## check formatting, layout, licences and links
	scripts/lint.sh $(LINT_TOOLS)/bin

format: $(LINT_TOOLS)/.installed ## format all source files
	scripts/lint.sh $(LINT_TOOLS)/bin --fix

test: all test-programs ## run the tests in real VMs. Needs /dev/kvm and passt
	tests/run.sh

test-crash: all ## end VMs at random moments while their disk grows. After "make test"
	tests/crash.py

test-swarm: all ## test ultravm, simulated and with real VMs. Needs Go 1.25 and /dev/kvm
	cd swarm && go test -count=1 -run 'Simulated|Rule' . -seeds 1000
	cd swarm && go test -race -count=1 -skip Simulated .

test-web: all ## test the web server, also with real VMs. Needs Go and /dev/kvm
	cd web && go test -race -count=1 . -args -real

fuzz: $(addprefix $(TESTS)/,devices channel vsock snapshot) ## attack the device code, DURATION=60 s
	tests/fuzz/run.sh $(DURATION)

test-policy: $(TESTS)/filter $(TESTS)/egress ## check the filters in full
	$(TESTS)/filter 05
	$(TESTS)/egress
	tests/fuzz/mutants.py egress
	tests/fuzz/mutants.py vsock
	tests/fuzz/mutants.py snapshot

release: ## build the release in a container, into dist/
	release/build.sh

release-check: ## build the release twice and compare the results
	release/build.sh check

install: all ## install into ~/.local, or PREFIX=... BINDIR=... LIBDIR=...
	release/assemble.sh $(BUILD) $(BUILD)/install
	DESTDIR="$(DESTDIR)" $(BUILD)/install/install.sh $(INSTALL_OPTIONS)

uninstall: ## remove what "make install" with the same directories has installed
	DESTDIR="$(DESTDIR)" release/install.sh --uninstall $(INSTALL_OPTIONS)

clean: ## empty build/, except for downloads
	find $(BUILD) -mindepth 1 -maxdepth 1 ! -name dl -exec rm -rf {} +

help: ## show this list
	@awk -F ':.*## ' '/^[a-z-]+:.*## / { printf "%-14s %s\n", $$1, $$2 }' $(MAKEFILE_LIST)

# Programs

$(BUILD)/fastvm: $(VMM_SOURCES) $(VMM_HEADERS) $(BUILD)/id Makefile
	$(CC) $(CFLAGS) $(FVM_ID) -pthread $(VMM_SOURCES) $(LDFLAGS) -o $@

$(BUILD)/fvm: $(CLI_SOURCES) $(wildcard src/cli/*.h) $(BUILD)/id Makefile
	$(CC) $(CFLAGS) $(FVM_ID) -pthread $(CLI_SOURCES) $(LDFLAGS) -o $@

$(BUILD)/fvm-web: $(WEB_SOURCES) Makefile | $(BUILD)
	cd web && $(GO_BUILD) -mod=vendor -o $(abspath $@) .

$(BUILD)/ultravm: $(wildcard swarm/*.go) swarm/setup.sh swarm/go.mod Makefile | $(BUILD)
	cd swarm && $(GO_BUILD) -o $(abspath $@) .

$(IMAGE_TOOL): $(BUILD)/%: src/cli/% | $(BUILD)
	cp --remove-destination $< $@

$(BUILD)/fvm-agent: $(AGENT_SOURCES) $(wildcard src/agent/*.h) $(BUILD)/linux.stamp Makefile
	$(CC) $(GUEST_CFLAGS) -Wall -Wextra -include $(NOLIBC)/nolibc.h -I$(NOLIBC) \
		$(AGENT_SOURCES) -lgcc -o $@

# Only changes if the identification does, so that programs are not linked again without need
$(BUILD)/id: FORCE | $(BUILD)
	@release/id.sh > $@.new
	@if cmp -s $@.new $@; then rm $@.new; else mv $@.new $@; fi

# Kernel

$(BUILD)/linux.stamp: scripts/build-kernel.sh release/sources.sha256 $(wildcard kernel/patches/*) \
		| $(BUILD)
	DOWNLOADS=$(DOWNLOADS) scripts/build-kernel.sh source $(BUILD)
	touch $@

$(BUILD)/vmlinux: $(BUILD)/linux.stamp kernel/config
	scripts/build-kernel.sh compile $(BUILD)

# Test programs

test-programs: $(addprefix $(TESTS)/,fastvm-attack fastvm-refused start_order init \
	ia32 rewrite_and_check)

# A fastvm that attacks its own sandbox
$(TESTS)/fastvm-attack: $(VMM_SOURCES) $(VMM_HEADERS) tests/sandbox/attack.c Makefile | $(TESTS)
	$(CC) $(CFLAGS) -DSANDBOX_TEST -I$(VMM) -pthread $(VMM_SOURCES) \
		tests/sandbox/attack.c -o $@

# A fastvm to which KVM refuses its service now and then
$(TESTS)/fastvm-refused: $(VMM_SOURCES) $(VMM_HEADERS) tests/refused.c Makefile | $(TESTS)
	$(CC) $(CFLAGS) -I$(VMM) -pthread -Wl,--wrap=ioctl $(VMM_SOURCES) \
		tests/refused.c -o $@

$(TESTS)/start_order: tests/sandbox/start_order.c $(VMM_MODULES) $(VMM_HEADERS) Makefile | $(TESTS)
	$(CC) $(CFLAGS) -I$(VMM) -pthread $< $(VMM_MODULES) -o $@

$(TESTS)/filter $(TESTS)/egress: $(TESTS)/%: tests/fuzz/%.c $(VMM_MODULES) $(VMM_HEADERS) \
		Makefile | $(TESTS)
	$(CC) $(CFLAGS) -O3 -I$(VMM) -pthread $< $(VMM_MODULES) -o $@

$(addprefix $(TESTS)/,devices channel vsock snapshot): $(TESTS)/%: tests/fuzz/%.c $(VMM_MODULES) \
		$(VMM_HEADERS) tests/fuzz/test_vm.h Makefile | $(TESTS)
	clang -g -O1 -fsanitize=$(SANITIZERS) -fno-sanitize-recover=undefined \
		-fno-sanitize=alignment -Wno-gnu-variable-sized-type-not-at-end \
		-I$(VMM) -pthread $< $(VMM_MODULES) -o $@

$(TESTS)/channel $(TESTS)/vsock $(TESTS)/snapshot: SANITIZERS := address,undefined
$(TESTS)/devices: SANITIZERS := fuzzer,address,undefined

# Programs that tests and benchmarks run in the guest
$(TESTS)/init $(TESTS)/ia32: $(TESTS)/%: tests/guests/%.c Makefile | $(TESTS)
	$(CC) $(GUEST_CFLAGS) $< -o $@

$(TESTS)/ia32: GUEST_CFLAGS += -m32 -fno-pie -no-pie

$(TESTS)/rewrite_and_check: tests/guests/rewrite_and_check.c $(BUILD)/linux.stamp \
		Makefile | $(TESTS)
	$(CC) $(GUEST_CFLAGS) -include $(NOLIBC)/nolibc.h -I$(NOLIBC) $< -lgcc -o $@

# Tools

$(LINT_TOOLS)/.installed: scripts/lint-requirements.txt | $(BUILD)
	python3 -m venv --clear $(LINT_TOOLS)
	$(LINT_TOOLS)/bin/pip install -q --disable-pip-version-check -r $<
	touch $@

$(BUILD) $(TESTS):
	mkdir -p $@

.PHONY: all kernel web web-dev test-web test-crash swarm test-swarm \
	lint format test fuzz test-policy test-programs release release-check install \
	clean help FORCE
.DELETE_ON_ERROR:
