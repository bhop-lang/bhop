.DEFAULT_GOAL := compiler

ifeq ($(OS),Windows_NT)
SHELL := cmd.exe
.SHELLFLAGS := /d /c
PYTHON ?= python
ifeq ($(origin CC),default)
CC := clang
endif
HOST_CPPFLAGS := -D_CRT_SECURE_NO_WARNINGS
HOST_BUILD := bootstrap/build/windows-arm64
EXE := .exe
run = $(subst /,\,$1)
MKHOST = if not exist "$(subst /,\,$(HOST_BUILD))" mkdir "$(subst /,\,$(HOST_BUILD))"
else
PYTHON ?= python3
HOST_BUILD := bootstrap/build
run = $1
MKHOST = mkdir -p "$(HOST_BUILD)"
endif
LAKE ?= lake
JOBS ?= 4
PATTERN ?= *
BENCH ?= *
BENCH_DIR ?= build/bench
BENCH_BACKEND ?= auto

export PATTERN BENCH BENCH_DIR

.PHONY: help compiler bhopc-ng test test-host-bundle test-host-cache test-host-path test-host-process test-host-target test-driver test-build conformance lean bench-build bench

define HELP
make compiler                Build bhopc and the runtime archive (default)
make bhopc-ng                Build standalone self-hosted bhopc-ng with embedded bundle
make test                    Run driver and incremental-build tests
make test-driver PATTERN=... Run matching driver cases
make test-build PATTERN=...  Run matching incremental-build scenarios
make conformance PATTERN=... Run conformance tests
make lean                    Build the Lean proofs and oracle
make bench-build BENCH=...   Build benchmark binaries into BENCH_DIR
make bench BENCH=...         Build and run benchmark comparisons

PATTERN and BENCH accept shell globs. Quote globs on the command line.
Benchmark families are algorithms, graph, json, regex and kv.
See the root README for JOBS, TEST_ARGS, BENCH_BACKEND and BENCH_ARGS.
endef

help:
	$(info $(HELP))

compiler:
	+$(MAKE) -C bootstrap

DARWIN_STACK_FLAGS := -Wl,-stack_size,0x08000000
BHOPC_NG_LINK_FLAGS := $(if $(filter Darwin,$(shell uname -s)),$(DARWIN_STACK_FLAGS),)

bhopc-ng: compiler
	mkdir -p build
	$(HOST_BUILD)/bhopc$(EXE) build --backend=c --opt=2 -o build/bhopc-ng-s1$(EXE) pkg/compiler/cmd/bhopc-ng
	./build/bhopc-ng-s1$(EXE) build --opt=3 --emit-obj build/bhopc-ng.o pkg/compiler/cmd/bhopc-ng
	$(CC) -o build/bhopc-ng$(EXE) build/bhopc-ng.o $(HOST_BUILD)/obj/embedded_bundle.o $(HOST_BUILD)/obj/version.o $(HOST_BUILD)/runtime/libbhop_rt.a -lm -pthread $(BHOPC_NG_LINK_FLAGS)

test: test-host-bundle test-host-cache test-host-path test-host-process test-host-target test-driver test-build

test-host-bundle:
	@$(MKHOST)
	$(CC) $(HOST_CPPFLAGS) -std=c11 -Wall -Wextra -Werror bootstrap/src/bundle.c bootstrap/src/platform.c bootstrap/src/base.c tests/driver/host-bundle.c -o $(HOST_BUILD)/host-bundle$(EXE)
	$(PYTHON) tests/driver/host-bundle.py $(HOST_BUILD)/host-bundle$(EXE)

test-host-cache:
	@$(MKHOST)
	$(CC) $(HOST_CPPFLAGS) -std=c11 -Wall -Wextra -Werror bootstrap/src/cache.c bootstrap/src/platform.c bootstrap/src/base.c bootstrap/src/hash.c tests/driver/host-cache.c -o $(HOST_BUILD)/host-cache$(EXE)
	$(PYTHON) tests/driver/host-cache.py $(HOST_BUILD)/host-cache$(EXE)

test-host-path:
	@$(MKHOST)
	$(CC) $(HOST_CPPFLAGS) -std=c11 -Wall -Wextra -Werror bootstrap/src/platform.c tests/driver/host-path.c -o $(HOST_BUILD)/host-path$(EXE)
	$(PYTHON) tests/driver/host-path.py $(HOST_BUILD)/host-path$(EXE)

test-host-process:
	@$(MKHOST)
	$(CC) $(HOST_CPPFLAGS) -std=c11 -Wall -Wextra -Werror bootstrap/src/platform.c bootstrap/src/process.c tests/driver/host-process.c -o $(HOST_BUILD)/host-process$(EXE)
	$(call run,$(HOST_BUILD)/host-process$(EXE))

test-host-target:
	@$(MKHOST)
	$(CC) $(HOST_CPPFLAGS) -std=c11 -Wall -Wextra -Werror bootstrap/src/target.c tests/driver/host-target.c -o $(HOST_BUILD)/host-target$(EXE)
	$(call run,$(HOST_BUILD)/host-target$(EXE))

test-driver: compiler
	$(PYTHON) tests/driver/run.py --pattern "$(PATTERN)" $(TEST_ARGS)

test-build: compiler
	$(PYTHON) tests/build/run.py --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)

conformance: compiler
	$(PYTHON) tests/run.py --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)

lean:
	cd formal/lean && $(LAKE) build

bench-build: compiler
	$(PYTHON) tools/bench/suite.py "$(BENCH)" --backend=$(BENCH_BACKEND) --build-only "$(BENCH_DIR)" $(BENCH_ARGS)

bench: compiler
	$(PYTHON) tools/bench/suite.py "$(BENCH)" --backend=$(BENCH_BACKEND) $(BENCH_ARGS)
