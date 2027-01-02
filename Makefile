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
ifeq ($(OS),Windows_NT)
JOBS ?= 4
else
JOBS ?= $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
endif
PATTERN ?= *
NODE ?= node
BENCH ?= *
BENCH_DIR ?= build/bench
BENCH_BACKEND ?= auto

export PATTERN BENCH BENCH_DIR

.PHONY: help bootstrap compiler bhopc-ng test test-host-bundle test-host-cache test-host-path test-host-process test-host-target test-driver test-build conformance lean bench-build bench bench-report

define HELP
make compiler                Build verified Stage-3 self-hosted build/bhopc (default)
make bootstrap               Build the Stage-0 C11 seed compiler (bootstrap/build/bhopc)
make bhopc-ng                Alias for make compiler
make test                    Run driver and incremental-build tests
make sanitize                Check Stage 3 and generated programs (SANITIZE_ARGS=...)
make test-driver PATTERN=... Run matching driver cases
make test-build PATTERN=...  Run matching incremental-build scenarios
make refinement-conformance  Check refinement conformance tests at opt 1 and 3
make conformance PATTERN=... Run conformance tests against build/bhopc
make test-matrix-spec        Validate spec tables and generated test coverage (no compiler)
make test-matrix             Run generated conformance tests (MATRIX_ARGS=--full for all)
make web                     Build the browser playground into build/web
make test-wasm               Test the wasm64 JavaScript host (needs Node 24 or later)
make conformance-wasm        Run conformance tests on wasm64 under Node
make lean                    Build the Lean proofs and oracle
make bench-build BENCH=...   Build benchmark binaries into BENCH_DIR
make bench BENCH=...         Build and run benchmark comparisons
make bench-report            Run all benchmark suites and print the summary report

PATTERN and BENCH accept shell globs. Quote globs on the command line.
Benchmark families are algorithms, bfs, digest, graph, json, regex and kv.
See the root README for JOBS, TEST_ARGS, BENCH_BACKEND and BENCH_ARGS.
endef

help:
	$(info $(HELP))

bootstrap:
	+$(MAKE) -C bootstrap

ifeq ($(OS),Windows_NT)
compiler: bootstrap
else
compiler: bootstrap
	mkdir -p build/runtime
	$(HOST_BUILD)/bhopc$(EXE) build --backend=c --opt=2 --no-debug -o build/bhopc-s1$(EXE) pkg/compiler/cmd/bhopc-ng
	./build/bhopc-s1$(EXE) build $(STAGE_DEBUG) --freestanding --allow-simd --opt=3 --emit-obj build/runtime/bhop_rt_native.o lib/runtime
	rm -f build/runtime/libbhop_rt.a
	ar rcs build/runtime/libbhop_rt.a build/runtime/bhop_rt_native.o $(HOST_BUILD)/runtime/bundle_stub.o $(HOST_BUILD)/runtime/version_stub.o
	cd bootstrap && ./build/gen/embed_bundle$(EXE) --binary ../build/bundle.bin ../build/bundle.d ../build/runtime/libbhop_rt.a ../COPYRIGHT ../LICENSE ../CONTRIBUTORS ../LICENSE-MIT ../LICENSE-APACHE runtime/LICENSE-EXCEPTION runtime/LICENSE-UNICODE ../pkg/quant/LICENSE-GGML
	cp bootstrap/tools/bundle_access.bhop.in build/bundle_access.bhop
	./build/bhopc-s1$(EXE) build --lib --freestanding --opt=3 --emit-obj build/embedded_bundle.o build/bundle_access.bhop
	./build/bhopc-s1$(EXE) build $(STAGE_DEBUG) --opt=3 --emit-obj build/stage2.o pkg/compiler/cmd/bhopc-ng
	$(CC) -o build/bhopc-s2$(EXE) build/stage2.o build/embedded_bundle.o $(HOST_BUILD)/obj/version.o build/runtime/bhop_rt_native.o -lm -pthread
	./build/bhopc-s2$(EXE) build $(STAGE_DEBUG) --opt=3 --emit-obj build/stage3.o pkg/compiler/cmd/bhopc-ng
	cmp -s build/stage2.o build/stage3.o || (echo "ERROR: Stage 2 and Stage 3 object files differ!" >&2; exit 1)
	$(CC) -o build/bhopc$(EXE) build/stage3.o build/embedded_bundle.o $(HOST_BUILD)/obj/version.o build/runtime/bhop_rt_native.o -lm -pthread
	ln -sf bhopc$(EXE) build/bhopc-ng$(EXE)
	@echo "Stage 2 and Stage 3 object files match (bit-exact). Built build/bhopc$(EXE)"
endif

bhopc-ng: compiler

.PHONY: sanitize
sanitize: STAGE_DEBUG = -g
sanitize: compiler
	$(PYTHON) tools/sanitize.py $(SANITIZE_ARGS)

test: test-grammar test-matrix-spec test-host-bundle test-host-cache test-host-path test-host-process test-host-target test-driver test-build

.PHONY: test-grammar test-matrix-spec test-matrix
test-grammar:
	$(PYTHON) tools/grammar/check.py

test-matrix-spec:
	$(PYTHON) tests/matrix/matrix.py --validate --full

test-matrix:
	$(PYTHON) tests/matrix/matrix.py $(MATRIX_ARGS)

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

test-driver: bootstrap
	$(PYTHON) tests/driver/run.py --c-compiler ./bootstrap/build/bhopc$(EXE) --pattern "$(PATTERN)" $(TEST_ARGS)

test-build: bootstrap
	# The separate-compilation scenarios exercise the bootstrap cache and --build-log.
	$(PYTHON) tests/build/run.py --compiler ./bootstrap/build/bhopc$(EXE) --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)

.PHONY: refinement-conformance
refinement-conformance: compiler
	$(PYTHON) tests/run.py --compiler ./build/bhopc$(EXE) --opt 1 --jobs $(JOBS) tests/conformance/03-types/refinements
	$(PYTHON) tests/run.py --compiler ./build/bhopc$(EXE) --opt 3 --jobs $(JOBS) tests/conformance/03-types/refinements

ifeq ($(OS),Windows_NT)
conformance: compiler
	$(PYTHON) tests/run.py --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
conformance-default: compiler
	$(PYTHON) tests/run.py --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
conformance-debug: compiler
	$(PYTHON) tests/run.py --opt debug --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
else
conformance: compiler
	$(PYTHON) tests/run.py --compiler ./build/bhopc$(EXE) --opt 3 --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
conformance-default: compiler
	$(PYTHON) tests/run.py --compiler ./build/bhopc$(EXE) --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
conformance-debug: compiler
	$(PYTHON) tests/run.py --compiler ./build/bhopc$(EXE) --opt debug --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)
endif

test-ng-regressions: compiler
	$(PYTHON) tests/driver/bhopc-ng-regressions.py --compiler ./build/bhopc$(EXE)
	$(PYTHON) tests/driver/differential-variants.py --self-test
	$(PYTHON) tests/driver/differential-variants.py --compiler ./build/bhopc$(EXE) --bootstrap $(HOST_BUILD)/bhopc$(EXE)
	$(PYTHON) tests/driver/parallel-determinism-and-abi.py --compiler ./build/bhopc$(EXE)
	$(PYTHON) tests/driver/robustness-corpus.py --compiler ./build/bhopc$(EXE)

.PHONY: web test-wasm conformance-wasm
web: compiler
	$(PYTHON) tools/web/build.py --compiler ./build/bhopc$(EXE) $(WEB_ARGS)

test-wasm: compiler
	./build/bhopc$(EXE) build --opt=1 --target=wasm64-web tests/wasm/sample.bhop -o build/wasm-sample.wasm
	$(NODE) tests/wasm/host.mjs build/wasm-sample.wasm
	$(NODE) tests/wasm/build.mjs ./build/bhopc$(EXE)
	./build/bhopc$(EXE) build --opt=1 --target=wasm64-web tests/wasm/webgl.bhop -o build/wasm-webgl.wasm
	$(NODE) tests/wasm/webgl.mjs build/wasm-webgl.wasm || test $$? -eq 77

conformance-wasm: compiler
	$(PYTHON) tests/wasm/conformance.py --compiler ./build/bhopc$(EXE) --jobs $(JOBS) --pattern "$(PATTERN)" $(TEST_ARGS)

lean:
	cd formal/lean && $(LAKE) build

bench-build: compiler
	$(PYTHON) tools/bench/suite.py "$(BENCH)" --backend=$(BENCH_BACKEND) --build-only "$(BENCH_DIR)" $(BENCH_ARGS)

bench: compiler
	$(PYTHON) tools/bench/suite.py "$(BENCH)" --backend=$(BENCH_BACKEND) $(BENCH_ARGS)

bench-report: compiler
	$(PYTHON) tools/bench/report.py --compiler ./build/bhopc$(EXE) $(BENCH_ARGS)
