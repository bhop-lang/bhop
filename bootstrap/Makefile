# GNU Make bootstrap, invoked by the repository's make compiler target.
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:
CFLAGS ?= -O2 -g
WARN := -std=c11 -Wall -Wextra -Werror
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all

ifeq ($(OS),Windows_NT)
SHELL := cmd.exe
.SHELLFLAGS := /d /c
ifeq ($(origin CC),default)
CC := clang
endif
ifeq ($(origin AR),default)
AR := llvm-ar
endif
TRIPLE := $(shell $(CC) -dumpmachine)
ifeq ($(and $(filter aarch64-%,$(TRIPLE)),$(findstring windows-msvc,$(TRIPLE))),)
$(error Expected Clang targeting ARM64 Windows, got "$(TRIPLE)")
endif
run = $(subst /,\,$1)
OUT := build/windows-arm64
EXE := .exe
RT_SRC := ../runtime/rt_windows.c
RTFLAGS := -gno-codeview-command-line -fdebug-compilation-dir=.
RT_OBJ_NAME = -Xclang -object-file-name=$(notdir $@)
WARN += -D_CRT_SECURE_NO_WARNINGS
LINK := -fuse-ld=lld
BUILTINS := $(shell $(CC) --rtlib=compiler-rt --print-libgcc-file-name)
LDLIBS := "$(BUILTINS)"
mkdir = if not exist "$(subst /,\,$1)" mkdir "$(subst /,\,$1)"
remove = if exist "$(subst /,\,$1)" del /q "$(subst /,\,$1)"
devnull := nul
touch_new = type nul > "$(subst /,\,$1)"
else
run = $1
OUT := build
RT_SRC := ../runtime/bhop_rt.c
RTFLAGS := -fexceptions -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
ifeq ($(findstring darwin,$(shell $(CC) -dumpmachine)),)
RTFLAGS += -ffunction-sections -fdata-sections
endif
LDLIBS := -lm -pthread
mkdir = mkdir -p "$1"
remove = rm -f "$1"
devnull := /dev/null
touch_new = : > "$1"
endif

# The runtime's debug records are linked into programs built in other checkouts.
RTFLAGS += "-ffile-prefix-map=$(CURDIR)=." "-ffile-prefix-map=$(abspath ../runtime)=bhopc-runtime" \
           "-ffile-prefix-map=../runtime=bhopc-runtime" \
           "-ffile-prefix-map=$(abspath ../lib/std)=bhopc-std" \
           "-ffile-prefix-map=../lib/std=bhopc-std"

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=$(OUT)/obj/%.o)
ASAN_OBJS := $(SRCS:src/%.c=$(OUT)/asan/obj/%.o)
RT_OBJ := $(OUT)/runtime/runtime.o
RT_BUNDLE_STUB_OBJ := $(OUT)/runtime/bundle_stub.o $(OUT)/runtime/version_stub.o
ASAN_RT_BUNDLE_STUB_OBJ := $(OUT)/asan/runtime/bundle_stub.o $(OUT)/asan/runtime/version_stub.o
RT_STD_SRCS := $(sort $(wildcard ../lib/std/*/*.c))
RT_STD_NAMES := $(foreach s,$(RT_STD_SRCS),$(subst /,_,$(patsubst ../lib/std/%.c,std_%,$(s))))
RT_STD_OBJS := $(RT_STD_NAMES:%=$(OUT)/runtime/%.o)
ASAN_RT_STD_OBJS := $(RT_STD_NAMES:%=$(OUT)/asan/runtime/%.o)
ARCHIVE := $(OUT)/runtime/libbhop_rt.a
GEN := $(OUT)/gen
GENERATOR := $(GEN)/embed_bundle$(EXE)
BUNDLE_C := $(GEN)/embedded_bundle.c
BUNDLE_OBJ := $(OUT)/obj/embedded_bundle.o
ASAN_BUNDLE_OBJ := $(OUT)/asan/obj/embedded_bundle.o
# What `bhopc --version` prints: the commit of this checkout as `git describe`
# names it, or `unknown` outside a Git checkout. Track the last successful
# link separately for each build. Force both steps on a version change even
# when the previous build was in the same second (GNU Make 3.81).
BHOPC_VERSION := $(strip $(shell git -C .. describe --always --dirty --abbrev=12 2>$(devnull)))
ifeq ($(BHOPC_VERSION),)
BHOPC_VERSION := unknown
endif
VERSION_STAMP := bhopc-version-$(subst /,_,$(BHOPC_VERSION)).stamp
ifeq ($(wildcard $(OUT)/$(VERSION_STAMP)),)
.PHONY: $(OUT)/obj/version.o $(OUT)/bhopc$(EXE)
endif
ifeq ($(wildcard $(OUT)/asan/$(VERSION_STAMP)),)
.PHONY: $(OUT)/asan/obj/version.o $(OUT)/asan/bhopc$(EXE)
endif
VERSION_DEF := "-DBHOPC_VERSION=\"$(BHOPC_VERSION)\""
NOTICES := ../COPYRIGHT ../LICENSE ../CONTRIBUTORS ../LICENSE-MIT ../LICENSE-APACHE \
           ../runtime/LICENSE-EXCEPTION ../runtime/LICENSE-UNICODE ../pkg/quant/LICENSE-GGML

.PHONY: all asan clean
all: $(OUT)/bhopc$(EXE) $(ARCHIVE)
asan: $(OUT)/asan/bhopc$(EXE) $(OUT)/asan/runtime/libbhop_rt.a

$(GENERATOR): tools/embed_bundle.c src/info_scan.h src/bundle.h src/platform.h src/hash.h src/base.h \
              $(OUT)/obj/base.o $(OUT)/obj/platform.o $(OUT)/obj/hash.o $(OUT)/obj/info_scan.o | $(GEN)
	$(CC) $(WARN) $(CFLAGS) $(LINK) -Isrc $< $(filter %.o,$^) $(LDLIBS) -o $@

ifeq ($(wildcard $(GEN)/bundle.d),)
.PHONY: discover-bundle
$(BUNDLE_C): discover-bundle
endif

$(BUNDLE_C): Makefile $(GENERATOR) $(ARCHIVE) ../CHEATSHEET.md $(NOTICES) | $(GEN)
	$(call run,$(GENERATOR)) $@ $(GEN)/bundle.d $(ARCHIVE) $(NOTICES)

$(BUNDLE_OBJ): $(BUNDLE_C) src/bundle.h | $(OUT)/obj
	$(CC) $(WARN) -O0 -Isrc -c -o $@ $<

$(ASAN_BUNDLE_OBJ): $(BUNDLE_C) src/bundle.h | $(OUT)/asan/obj
	$(CC) $(WARN) -O0 $(SAN) -Isrc -c -o $@ $<

$(OUT)/bhopc$(EXE): $(OBJS) $(BUNDLE_OBJ)
	$(CC) $(CFLAGS) $(LINK) -o $@ $^ $(LDLIBS)
	@$(call touch_new,$(@D)/$(VERSION_STAMP))

$(OUT)/asan/bhopc$(EXE): $(ASAN_OBJS) $(ASAN_BUNDLE_OBJ)
	$(CC) $(CFLAGS) $(LINK) $(SAN) -o $@ $^ $(LDLIBS)
	@$(call touch_new,$(@D)/$(VERSION_STAMP))

# Invalidate the previous link before replacing its version object.
clear_version = $(call remove,$(firstword $(wildcard $1/bhopc-version-*.stamp) $1/$(VERSION_STAMP)))
$(OUT)/obj/version.o: src/version.c Makefile | $(OUT)/obj
	@$(call clear_version,$(OUT))
	$(CC) $(WARN) $(CFLAGS) $(VERSION_DEF) -MMD -MP -c -o $@ $<

$(OUT)/asan/obj/version.o: src/version.c Makefile | $(OUT)/asan/obj
	@$(call clear_version,$(OUT)/asan)
	$(CC) $(WARN) $(CFLAGS) $(SAN) $(VERSION_DEF) -MMD -MP -c -o $@ $<

$(OUT)/obj/%.o: src/%.c Makefile | $(OUT)/obj
	$(CC) $(WARN) $(CFLAGS) -MMD -MP -c -o $@ $<

$(OUT)/asan/obj/%.o: src/%.c Makefile | $(OUT)/asan/obj
	$(CC) $(WARN) $(CFLAGS) $(SAN) -MMD -MP -c -o $@ $<

$(RT_OBJ): $(RT_SRC) Makefile | $(OUT)/runtime
	$(CC) $(WARN) $(CFLAGS) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

$(OUT)/runtime/bundle_stub.o: ../runtime/bundle_stub.c Makefile | $(OUT)/runtime
	$(CC) $(WARN) $(CFLAGS) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

$(OUT)/asan/runtime/bundle_stub.o: ../runtime/bundle_stub.c Makefile | $(OUT)/asan/runtime
	$(CC) $(WARN) $(CFLAGS) $(SAN) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

$(OUT)/runtime/version_stub.o: ../runtime/version_stub.c Makefile | $(OUT)/runtime
	$(CC) $(WARN) $(CFLAGS) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

$(OUT)/asan/runtime/version_stub.o: ../runtime/version_stub.c Makefile | $(OUT)/asan/runtime
	$(CC) $(WARN) $(CFLAGS) $(SAN) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

$(OUT)/asan/runtime/runtime.o: $(RT_SRC) Makefile | $(OUT)/asan/runtime
	$(CC) $(WARN) $(CFLAGS) $(SAN) $(RTFLAGS) $(RT_OBJ_NAME) -MMD -MP -c -o $@ $<

define STD_SHIM_RULE
$(OUT)/runtime/$(2).o: $(1) Makefile | $(OUT)/runtime
	$$(CC) $$(WARN) -Wno-deprecated-declarations $$(CFLAGS) $$(RTFLAGS) $$(RT_OBJ_NAME) -I../runtime -MMD -MP -c -o $$@ $$<

$(OUT)/asan/runtime/$(2).o: $(1) Makefile | $(OUT)/asan/runtime
	$$(CC) $$(WARN) -Wno-deprecated-declarations $$(CFLAGS) $$(SAN) $$(RTFLAGS) $$(RT_OBJ_NAME) -I../runtime -MMD -MP -c -o $$@ $$<
endef
$(foreach s,$(RT_STD_SRCS),$(eval $(call STD_SHIM_RULE,$(s),$(subst /,_,$(patsubst ../lib/std/%.c,std_%,$(s))))))

$(ARCHIVE): $(RT_OBJ) $(RT_STD_OBJS) $(RT_BUNDLE_STUB_OBJ)
	$(call remove,$@)
	$(AR) rcs $@ $^

$(OUT)/asan/runtime/libbhop_rt.a: $(OUT)/asan/runtime/runtime.o $(ASAN_RT_STD_OBJS) $(ASAN_RT_BUNDLE_STUB_OBJ)
	$(call remove,$@)
	$(AR) rcs $@ $^

$(OUT)/obj $(OUT)/asan/obj $(OUT)/runtime $(OUT)/asan/runtime $(GEN):
	@$(call mkdir,$@)

clean:
ifeq ($(OS),Windows_NT)
	if exist build\windows-arm64 rmdir /s /q build\windows-arm64
else
	rm -rf build/asan build/obj build/gen build/runtime build/bhopc
endif

-include $(OBJS:.o=.d) $(ASAN_OBJS:.o=.d) $(RT_OBJ:.o=.d) $(RT_STD_OBJS:.o=.d) $(OUT)/asan/runtime/runtime.d $(ASAN_RT_STD_OBJS:.o=.d) $(GEN)/bundle.d
