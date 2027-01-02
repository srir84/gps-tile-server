# Makefile: builds gpstiles and runs the checks (AGENTS.md "Commands").
# Must work with GNU Make 3.81, the version on macOS: no .ONESHELL, $(file ...) or grouped targets.

CC     ?= cc
PYTHON ?= python3
WARN   := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror
CFLAGS ?= -O2 -g
LDLIBS += -lm -lz
ifeq ($(origin GPSTILES_VERSION),undefined)
_git_ver := $(shell git describe --tags --dirty --always 2>/dev/null | sed 's/^v//')
ifneq ($(_git_ver),)
GPSTILES_VERSION := $(_git_ver)
else
GPSTILES_VERSION := 2.3.1-dev
endif
endif
SANITIZE_FLAGS := -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
TSAN_FLAGS     := -O2 -g -fsanitize=thread -fno-omit-frame-pointer

# Validate GPSTILES_VERSION in pure GNU Make 3.81 (never shell-interpolated before allowlist check).
_VER_CHARS := 0 1 2 3 4 5 6 7 8 9 a b c d e f g h i j k l m n o p q r s t u v w x y z A B C D E F G H I J K L M N O P Q R S T U V W X Y Z . _ + -
_ver_raw   := $(value GPSTILES_VERSION)
_ver_rem   := $(value _ver_raw)
$(foreach c,$(_VER_CHARS),$(eval _ver_rem := $$(subst $$(c),,$$(value _ver_rem))))
ifneq ($(words $(value _ver_raw)),1)
$(error invalid GPSTILES_VERSION: must be a single non-empty token of [0-9A-Za-z._+-])
endif
ifneq ($(value _ver_rem),)
$(error invalid GPSTILES_VERSION: disallowed character)
endif

# `make sanitize` / `make tsan` re-run this Makefile with B=build/san|tsan and MODE_FLAGS=...
UNAME_S    := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
GC_LDFLAGS := -Wl,-dead_strip
else
GC_LDFLAGS := -Wl,--gc-sections
endif
B          ?= build
MODE_FLAGS ?= $(CFLAGS)
ALL_CFLAGS  = $(WARN) $(MODE_FLAGS) -fvisibility=hidden -ffunction-sections -fdata-sections -D_FILE_OFFSET_BITS=64 -pthread -MMD -MP -Isrc -Itests -I$(B)/gen
# How hard each file is squeezed on non-sanitizer builds (measured in docs/steps/step-40.md):
#   -O2  the kernels that queries spend their time in: wm, gpt2, for64, radix, render, cache, geo (and everything not listed)
#   -Os  import, and with clang polygons (-Oz makes them 2% slower there, not with GCC)
#   -Oz  the command line, HTTP framing with the export's row text, the demo generator: 50 KB smaller (GCC: from 12 on); from step 47
#        on manifests, their statistics, opening a file and the build's outer part (the import would get 30% slower); from step 48 on
#        verify and zones; from step 52 on the planning of questions, the numbers' wire format, and rows
# Together they cost no speed: 12 kinds of query take as long as with -O2 everywhere, single ones -6% to +3%.
# -Oz hardly ever copies a function into its callers if there are several. So in these files the small ones that a loop over points or pixels calls are ALWAYS_INLINE: without that
# a tile's numbers took 0.51 ms to write instead of 0.33, and questions by the hour 8% longer (step 52).
# Clang's -O2 copies loops and functions so often that the kernels get a third larger. On macOS that gains nothing (18 kinds of query
# take the same processor time with -Os, `verify` 3% more), on Linux only in wm: so it builds the other kernels, except for64 and values,
# with -Os. In these three it neither unrolls nor vectorizes loops: that makes them up to a third larger and no faster (step 50).
SMALLEST_OBJ = $(patsubst %,$(B)/obj/src/%.o,main cli server route answer demo manifest mapstats parallel tempfile tilefile build verify zones ztable seconds columns lanes pts names sorter tracks ahead countswire measure listing csv $(if $(CLANG),,area))
CLANG       := $(findstring clang,$(shell $(CC) --version 2>/dev/null))
KERNELS     := gpt2 radix render cache geo threadctx unpack $(if $(findstring Darwin,$(UNAME_S))$(filter 1,$(RELEASE)),wm)
COLD_OBJ     = $(patsubst %,$(B)/obj/src/%.o,import $(if $(CLANG),area $(KERNELS)) $(if $(TINY),for64 values))
OZ          := $(shell $(CC) -Oz -E -x c /dev/null > /dev/null 2>&1 && echo -Oz || echo -Os)
TIGHT       := $(if $(CLANG),-fno-unroll-loops -fno-vectorize -fno-slp-vectorize)
# A release's program (make RELEASE=1, as tools/release.sh does) is 6 to 16 KB smaller: GCC and Apple's clang go over the whole of it once more when they
# link it. Clang on Linux would make it larger so. There it copies fewer functions into others, and every file is built with -Oz; nobody downloads that
# one (step 51). Not the library: its .a is for any compiler.
TINY :=
ifeq ($(RELEASE),1)
TINY := $(if $(CLANG),$(if $(findstring Darwin,$(UNAME_S)),,1))
WHOLE := $(if $(CLANG),$(if $(TINY),-DGPSTILES_SMALLEST -mllvm -inline-threshold=0 -Wno-unused-command-line-argument,-flto),-flto -flto-partition=one)
endif
COLD_CFLAGS     = $(if $(findstring -fsanitize,$(MODE_FLAGS)),$(ALL_CFLAGS),$(ALL_CFLAGS) $(if $(TINY),$(OZ),-Os))
SMALLEST_CFLAGS = $(if $(findstring -fsanitize,$(MODE_FLAGS)),$(ALL_CFLAGS),$(ALL_CFLAGS) $(OZ))

SRC      := $(filter-out src/lib.c src/arrow.c,$(wildcard src/*.c))
LIB_SRC  := $(filter-out src/main.c,$(SRC)) src/lib.c src/arrow.c
UNIT_SRC := $(wildcard tests/unit/*.c) tests/check.c
FUZZ_SRC := tests/fuzz/fuzz_for64.c tests/fuzz/fuzz_gpt2.c tests/fuzz/fuzz_wm.c tests/fuzz/fuzz_http.c tests/fuzz/fuzz_import.c tests/fuzz/fuzz_counts.c tests/fuzz/fuzz_manifest.c tests/fuzz/fuzz_zones.c

# The browser reader's sources (make wasm), and the program that tries them on this machine (tests/e2e/test_remote.py).
WASM_SRC := src/gpt2.c src/wm.c src/for64.c src/geo.c src/area.c src/render.c src/countswire.c src/tilefile.c src/threadctx.c src/cache.c src/import.c src/verify.c src/manifest.c src/mapstats.c src/ztable.c src/seconds.c src/columns.c src/lanes.c src/names.c src/values.c src/tracks.c src/sorter.c src/radix.c src/measure.c src/listing.c src/csv.c src/route.c src/answer.c wasm/io_wasm.c wasm/remote.c wasm/pixels.c wasm/gpsw.c
WASM_OBJ  = $(patsubst %.c,$(B)/obj/wasm/%.o,$(WASM_SRC))

# The map page, Leaflet and the command line's help, packed into the program (src/www.h, tools/embed.sh).
WWW      := www/index.html www/app.css www/app.js www/unpack.js www/leaflet/leaflet.css www/leaflet/leaflet.js
WWW_OBJ  := $(B)/obj/www.o

BIN             := $(B)/gpstiles
UNIT_BIN        := $(B)/tests/unit
SELF_BIN        := $(B)/tests/always_fails
DEMO_GEN        := $(B)/demo-gen
FUZZ_REPLAY_BIN := $(B)/tests/fuzz_replay
FAULT_UNIT_BIN  := $(B)/tests/fault_unit
FAULT_TESTS     := test_fault fault_values sweeps
FAULT_CLI_BIN   := $(B)/tests/gpstiles-fi
LIB_CONTRACT_BIN := $(B)/tests/contract
LIB_UNLOAD_BIN  := $(B)/tests/unload
REMOTE_TEST_BIN := $(B)/tests/remote
SIDECAR_REPLAY_BIN := $(B)/tests/sidecar_replay
# Test-only fault-injection flags (linked only into build/*/tests/{fault_unit,gpstiles-fi}).
FAULT_CFLAGS     = $(ALL_CFLAGS) -DGPSTILES_FAULT_INJECT -DZONES_MOST_PIECES=64u -DZONES_LEAST_POINTS=40000u -DSECONDS_AT_ONCE=256u -DSHARE_NS=2000u -DTIMES_AT_ONCE=2048u -DLONGEST_RUN=100u -DWM_STAGE_SIZE=4096u -DINTERVALS_MOST=12000u -DMEASURE_MOST=134217728u -DTRACKS_LEAST=65536u -DPAIRS_MOST=60000u -DPAIRS_AT_ONCE=1024u -DPIECES_AT_ONCE=500u -DSERVER_LONG_NS=sys_long_ns -DSERVER_MAX_UNREAD=8388608u -DCPU_MAX=sys_cpu_max -DLOOKS_AT_ONCE=1u -Itests/fault -Dfree=fi_free

objects = $(patsubst %.c,$(B)/obj/%.o,$(1))

# libgpstiles, include/gpstiles.h (make lib): the same sources once more, position-independent and without threads of their
# own. Everything but gpstiles_*() stays hidden: in the .a too, which is one object that has been linked already.
SO_SRC    := $(patsubst %,src/%.c,ahead area arrow build cache columns for64 geo gpt2 import lanes lib listing manifest mapstats measure names parallel pts radix rows seconds sorter tempfile threadctx tilefile tracks values verify wm zones ztable)
SO_OBJ    := $(patsubst %.c,$(B)/obj/so/%.o,$(SO_SRC))
SO_CFLAGS  = $(ALL_CFLAGS) -fPIC -DGPSTILES_LIB '-DGPSTILES_API=__attribute__((visibility("default")))'
ifeq ($(UNAME_S),Darwin)
SO_NAME   := libgpstiles.1.dylib
SO_LINK   := libgpstiles.dylib
SO_LDFLAGS = -dynamiclib -Wl,-install_name,@rpath/$(SO_NAME) -Wl,-compatibility_version,1 -Wl,-current_version,1 -Wl,-dead_strip \
             -Wl,-headerpad_max_install_names
HIDE       = true
ARCHIVE    = ZERO_AR_DATE=1 $(AR) rcs
DUCK_LINK := -dynamiclib -Wl,-install_name,gpstiles.duckdb_extension -Wl,-exported_symbol,_gpstiles_init_c_api -Wl,-dead_strip -Wl,-x -Wl,-S
else
SO_NAME   := libgpstiles.so.1
SO_LINK   := libgpstiles.so
# -z defs: a function that is missing stops the build here, not a host program later. Clang leaves a sanitizer's own to the host.
SO_LDFLAGS = -shared -Wl,-soname,$(SO_NAME) -Wl,--gc-sections -Wl,-z,relro,-z,now $(if $(findstring -fsanitize,$(MODE_FLAGS)),,-Wl,-z,defs)
HIDE       = objcopy --localize-hidden
ARCHIVE    = $(AR) rcsD
DUCK_LINK := -shared -s -Wl,--exclude-libs,ALL -Wl,--gc-sections -Wl,-z,defs -Wl,-z,relro,-z,now
endif

# Everything is rebuilt when the compiler or its flags change, so `make sanitize` can never
# reuse objects built without sanitizers. Stamps are skipped during `make -n` dry runs.
BUILD_CONFIG := $(CC) $(ALL_CFLAGS) $(TIGHT) $(WHOLE) $(FAULT_CFLAGS) $(COLD_CFLAGS) $(COLD_OBJ) $(OZ) $(SMALLEST_OBJ) $(GC_LDFLAGS) $(SO_LDFLAGS) $(LDLIBS)
CONFIG_STAMP := $(B)/.build-config
VERSION_H    := $(B)/gen/version.h
_DRY_RUN     := $(filter n -n,$(MAKEFLAGS))$(findstring n,$(firstword $(filter-out --% %=%,$(MAKEFLAGS))))
_ver_len_err := $(shell v="$(_ver_raw)"; n=$$(printf "%s" "$$v" | wc -c); if [ "$$n" -gt 64 ]; then echo "invalid GPSTILES_VERSION: length > 64"; fi)
ifneq ($(_ver_len_err),)
$(error $(_ver_len_err))
endif
ifeq ($(_DRY_RUN),)
$(shell mkdir -p $(B) && echo '$(BUILD_CONFIG)' | cmp -s - $(CONFIG_STAMP) || echo '$(BUILD_CONFIG)' > $(CONFIG_STAMP))
$(shell mkdir -p "$(B)/gen" && rhash=$$(LC_ALL=C sh -c 'cat src/*.c src/*.h 2>/dev/null' | (sha256sum 2>/dev/null || shasum -a 256) | awk '{print $$1}'); want=$$(printf "\043define GPSTILES_VERSION \"%s\"\n\043define GPSTILES_RENDER_SRC_HASH \"%s\"\n" "$(_ver_raw)" "$$rhash"); if [ ! -f "$(VERSION_H)" ] || [ "$$(cat "$(VERSION_H)")" != "$$want" ]; then printf "%s\n" "$$want" > "$(VERSION_H)" && rm -f "$(B)/obj/src/main.o" "$(B)/obj/src/server.o" "$(B)/obj/src/answer.o" "$(B)/obj/fi/src/main.o" "$(B)/obj/fi/src/server.o" "$(B)/obj/fi/src/answer.o" "$(B)/obj/wasm/src/answer.o" "$(B)/obj/wasm/wasm/gpsw.o" "$(BIN)" "$(UNIT_BIN)" "$(FUZZ_REPLAY_BIN)" "$(FAULT_UNIT_BIN)" "$(FAULT_CLI_BIN)" "$(REMOTE_TEST_BIN)" "$(SIDECAR_REPLAY_BIN)"; fi)
endif

all: $(BIN)

lib: $(B)/lib/$(SO_NAME) $(B)/lib/libgpstiles.a

$(B)/lib/$(SO_NAME): $(SO_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(SO_LDFLAGS) -o $@ $^ $(LDLIBS)
	@ln -sf $(SO_NAME) $(B)/lib/$(SO_LINK)

$(B)/lib/libgpstiles.a: $(SO_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(filter -m%,$(MODE_FLAGS)) -r -nostdlib -o $(B)/obj/so/gpstiles.o $^
	$(HIDE) $(B)/obj/so/gpstiles.o
	@rm -f $@
	$(ARCHIVE) $@ $(B)/obj/so/gpstiles.o

# The DuckDB extension (step 44): libgpstiles.a behind DuckDB's stable C interface, whose headers are in duckdb/vendor/. DuckDB
# loads a file only if it ends with what footer.py writes, and finds the function to call by the file's name.
duckdb: $(B)/duckdb/gpstiles.duckdb_extension

$(B)/obj/duckdb/gpstiles_extension.o: duckdb/gpstiles_extension.c include/gpstiles.h duckdb/vendor/duckdb.h duckdb/vendor/duckdb_extension.h $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -fPIC -fvisibility=hidden -Iinclude -isystem duckdb/vendor -c -o $@ $<

$(B)/duckdb/gpstiles.duckdb_extension: $(B)/obj/duckdb/gpstiles_extension.o $(B)/lib/libgpstiles.a duckdb/footer.py $(VERSION_H)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(DUCK_LINK) -o $@.tmp $< $(B)/lib/libgpstiles.a $(LDLIBS)
	$(PYTHON) duckdb/footer.py $@.tmp "$(_ver_raw)"
	mv $@.tmp $@

# Two programs that know the library only from its header: one is linked with it, the other one loads and unloads it.
$(LIB_CONTRACT_BIN): tests/lib/contract.c include/gpstiles.h $(B)/lib/libgpstiles.a
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(MODE_FLAGS) -pthread -Iinclude -o $@ tests/lib/contract.c $(B)/lib/libgpstiles.a $(LDLIBS)

$(LIB_UNLOAD_BIN): tests/lib/unload.c include/gpstiles.h $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(MODE_FLAGS) -pthread -Iinclude -o $@ tests/lib/unload.c -ldl -lm

$(BIN): $(call objects,$(SRC)) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WHOLE) $(GC_LDFLAGS) -o $@ $^ $(LDLIBS)

$(UNIT_BIN): $(call objects,$(LIB_SRC) $(UNIT_SRC)) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WHOLE) -o $@ $^ $(LDLIBS)

$(SELF_BIN): $(call objects,tests/selftest/always_fails.c tests/check.c)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WHOLE) -o $@ $^

$(DEMO_GEN): tools/demo_gen.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(MODE_FLAGS) -o $@ $< -lm

$(FUZZ_REPLAY_BIN): $(call objects,$(LIB_SRC) $(FUZZ_SRC) tests/fuzz/replay.c) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WHOLE) -o $@ $^ $(LDLIBS)

$(B)/obj/wasm/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -DGPSTILES_WASM -D_POSIX_C_SOURCE=200809L -c -o $@ $<

$(REMOTE_TEST_BIN): $(WASM_OBJ) $(B)/obj/wasm/tests/wasm/remote_test.o
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(SIDECAR_REPLAY_BIN): $(WASM_OBJ) $(B)/obj/wasm/tests/fuzz/fuzz_sidecar.o $(B)/obj/wasm/tests/fuzz/replay.o
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(B)/obj/fi/src/main.o: src/main.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(B)/obj/fi/src/server.o: src/server.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(B)/obj/fi/src/answer.o: src/answer.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(B)/obj/fi/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(FAULT_UNIT_BIN): $(patsubst %.c,$(B)/obj/fi/%.o,$(LIB_SRC)) $(B)/obj/tests/fault/fault_inject.o $(patsubst %,$(B)/obj/fi/tests/fault/%.o,$(FAULT_TESTS)) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(FAULT_CLI_BIN): $(patsubst %.c,$(B)/obj/fi/%.o,$(SRC)) $(B)/obj/tests/fault/fault_inject.o $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(GC_LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/gen/www.c: src/help.txt $(WWW) tools/embed.sh tools/minify.py tools/pack.c src/unpack.c
	@mkdir -p $(dir $@)
	CC="$(CC)" PYTHON="$(PYTHON)" sh tools/embed.sh src/help.txt $(WWW) > $@.tmp && mv $@.tmp $@

$(WWW_OBJ): $(B)/gen/www.c src/www.h $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(B)/obj/src/main.o $(B)/obj/src/server.o $(B)/obj/src/answer.o $(B)/obj/wasm/src/answer.o $(B)/obj/src/lib.o $(B)/obj/so/src/lib.o $(B)/obj/fi/src/lib.o $(B)/obj/wasm/wasm/gpsw.o: $(VERSION_H)

$(B)/obj/so/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(SO_CFLAGS) -c -o $@ $<

$(SMALLEST_OBJ): $(B)/obj/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(SMALLEST_CFLAGS) $(WHOLE) -c -o $@ $<

$(COLD_OBJ): $(B)/obj/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) $(WHOLE) -c -o $@ $<

$(patsubst %,$(B)/obj/src/%.o,wm for64 values): ALL_CFLAGS += $(TIGHT)
$(B)/obj/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(WHOLE) -c -o $@ $<

check: $(BIN) $(UNIT_BIN) $(SELF_BIN) $(DEMO_GEN) $(FUZZ_REPLAY_BIN) $(FAULT_UNIT_BIN) $(FAULT_CLI_BIN) $(LIB_CONTRACT_BIN) $(LIB_UNLOAD_BIN) $(REMOTE_TEST_BIN) $(SIDECAR_REPLAY_BIN) lib
	@$(UNIT_BIN) > $(B)/check-unit.txt 2>&1 & unit=$$!; \
	 { $(FUZZ_REPLAY_BIN) tests/fuzz/corpus tests/golden/format && $(SIDECAR_REPLAY_BIN) tests/fuzz/corpus; } > $(B)/check-replay.txt 2>&1 & replay=$$!; \
	 $(FAULT_UNIT_BIN) > $(B)/check-fault.txt 2>&1 & fault=$$!; \
	 trap 'kill $$unit $$replay $$fault 2>/dev/null; exit 130' INT TERM; \
	 rc=0; for part in $$unit $$replay $$fault; do wait $$part || rc=1; done; \
	 cat $(B)/check-unit.txt $(B)/check-replay.txt $(B)/check-fault.txt; exit $$rc
	@GPSTILES_BIN=$(BIN) GPSTILES_FI_BIN=$(FAULT_CLI_BIN) GPSTILES_REMOTE_BIN=$(REMOTE_TEST_BIN) CHECK_SELFTEST_BIN=$(SELF_BIN) $(PYTHON) -I -B tests/e2e/run.py
	@echo "ALL PASSED ($(B))"

sanitize:
	@rm -rf build/san/logs && mkdir -p build/san/logs
	@rc=0; GPSTILES_SANITIZER=1 \
	 ASAN_OPTIONS="halt_on_error=1:log_path='$(CURDIR)/build/san/logs/asan'" \
	 UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1:log_path='$(CURDIR)/build/san/logs/ubsan'" \
	 $(MAKE) --no-print-directory check B=build/san MODE_FLAGS="$(SANITIZE_FLAGS)" || rc=$$?; \
	 if [ -n "$$(ls -A build/san/logs 2>/dev/null)" ]; then \
	     echo "SANITIZER REPORT FOUND IN build/san/logs:" >&2; \
	     head -n 60 build/san/logs/* >&2; \
	     exit 1; \
	 fi; \
	 exit $$rc

tsan:
	@rm -rf build/tsan/logs && mkdir -p build/tsan/logs
	@rc=0; GPSTILES_SANITIZER=1 \
	 TSAN_OPTIONS="halt_on_error=1:exitcode=66:log_path='$(CURDIR)/build/tsan/logs/tsan'" \
	 $(MAKE) --no-print-directory check B=build/tsan MODE_FLAGS="$(TSAN_FLAGS)" || rc=$$?; \
	 if [ -n "$$(ls -A build/tsan/logs 2>/dev/null)" ]; then \
	     echo "TSAN REPORT FOUND IN build/tsan/logs:" >&2; \
	     head -n 60 build/tsan/logs/* >&2; \
	     exit 1; \
	 fi; \
	 exit $$rc

# Real-data checks against awk and Python (TESTING.md level 6), one script per dataset. Each prints SKIPPED without
# its data in data/raw/.
check-data: $(BIN)
	@GPSTILES_BIN=$(BIN) $(PYTHON) -I -B tests/data/check_tdrive.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_geolife.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_usgs.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_porto.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_ais.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_osm.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_opensky.py
	@GPSTILES_BIN="$(CURDIR)/$(BIN)" $(PYTHON) -I -B tests/data/check_gbif.py
	@if [ -x data/tools/venv/bin/python ]; then GPSTILES_BIN="$(CURDIR)/$(BIN)" data/tools/venv/bin/python -I -B tests/data/check_nyc.py; \
	elif ls data/raw/nyc-taxi/*.parquet > /dev/null 2>&1; then echo "check-data FAILED (NYC): the files are here, DuckDB isn't (README)"; exit 1; \
	else echo "check-data: SKIPPED (NYC): no data in data/raw/nyc-taxi"; fi

# Everything, in order, stopping at the first red part (TESTING.md §12.1). The steps' scripts in step order (1, 2, …, 10).

verify:
	@$(MAKE) --no-print-directory check || { echo "VERIFY FAILED at: make check"; exit 1; }
	@$(MAKE) --no-print-directory sanitize || { echo "VERIFY FAILED at: make sanitize"; exit 1; }
	@$(MAKE) --no-print-directory check-data || { echo "VERIFY FAILED at: make check-data"; exit 1; }
	@for script in $$(ls tests/validate/step-*.sh | sort -t- -k2n); do \
		echo "--- $$script"; \
		bash "$$script" || { echo "VERIFY FAILED at: $$script"; exit 1; }; \
	done
	@echo "VERIFY PASSED"

# Local service on this Mac (TESTING.md §12.6). deploy-test is the pre-approval check: build/deploy-test/,
# test label, free port, removed afterwards. The others act on the real service: after approval only.
deploy-test: $(BIN)
	@bash tools/deploy-test.sh

deploy: check
	@bash tools/deploy.sh deploy

rollback:
	@bash tools/deploy.sh rollback

undeploy:
	@bash tools/deploy.sh undeploy

status:
	@bash tools/deploy.sh status

# A package others can install (TESTING.md §12.7). release-test is the pre-approval check: the package and
# its smoke test in build/release-test/, no tag. release: dist/ + .sha256 + a local tag, after approval only.
release-test:
	@bash tools/release.sh test

# VERSION reaches the script through the environment, quoted by the shell: never pasted into the command.
release: export RELEASE_VERSION = $(VERSION)
release:
	@test -n "$$RELEASE_VERSION" || { echo "usage: make release VERSION=x.y.z"; exit 2; }
	@bash tools/release.sh "$$RELEASE_VERSION"

# Links .git/hooks/pre-commit to tools/pre-commit. Never replaces a hook that isn't ours.
hooks:
	@hook="$$(git rev-parse --git-path hooks)/pre-commit"; \
	if { [ -e "$$hook" ] || [ -L "$$hook" ]; } && [ "$$(readlink "$$hook")" != "$(CURDIR)/tools/pre-commit" ]; then \
		echo "make hooks: $$hook already exists and is not ours. Not replacing it."; exit 1; \
	fi; \
	ln -sf "$(CURDIR)/tools/pre-commit" "$$hook" && echo "make hooks: $$hook -> tools/pre-commit"

PREFIX ?= /usr/local

install: $(BIN)
	install -d "$(DESTDIR)$(PREFIX)/bin"
	install -m 0755 $(BIN) "$(DESTDIR)$(PREFIX)/bin/gpstiles"

# The library, its header and a pkg-config file: `make lib && sudo make install-lib`. Then, with
# PKG_CONFIG_PATH=/usr/local/lib/pkgconfig if pkg-config doesn't look there: cc program.c $(pkg-config --cflags --libs gpstiles)
install-lib: lib
	@bash tools/install-lib.sh "$(B)" "$(PREFIX)" "$(DESTDIR)"

# Browser-local WebAssembly reader (step 36, excluded from default `make` and `tools/embed.sh` -> 0 B native growth).
EMSDK_IMAGE ?= emscripten/emsdk@sha256:b65cf3fb6a6737d45401458342164e1e5a1f20b5917bc4dc6c445bae6a0f10c1
WASM_FLAGS  := $(WARN) -Os -flto -DGPSTILES_WASM -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64 -Isrc -I$(B)/gen \
               -sUSE_ZLIB=1 -sFILESYSTEM=0 -sENVIRONMENT=worker,node -sMODULARIZE=1 -sEXPORT_NAME=createGpstiles \
               -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=2GB \
               -sEXPORTED_FUNCTIONS=@wasm/exports.txt \
               -sEXPORTED_RUNTIME_METHODS=HEAPU8,UTF8ToString \
               --js-library wasm/io_library.js

wasm: $(WASM_SRC) wasm/exports.txt wasm/io_library.js wasm/index.html wasm/page.py wasm/worker.js wasm/remote.js wasm/sw.js $(WWW) $(VERSION_H)
	@mkdir -p wasm/dist/leaflet $(B)/emcache
	@if command -v emcc >/dev/null 2>&1; then \
		emcc --cache "$(CURDIR)/$(B)/emcache" $(WASM_FLAGS) $(WASM_SRC) -o wasm/dist/gpstiles.js; \
	elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then \
		docker run --rm --cpus=2 --memory=2g --user "$$(id -u):$$(id -g)" -e HOME=/tmp -v "$(CURDIR):/src" -w /src "$(EMSDK_IMAGE)" \
			emcc --cache "/src/$(B)/emcache" $(WASM_FLAGS) $(WASM_SRC) -o wasm/dist/gpstiles.js; \
	else \
		echo "make wasm: need emcc in PATH or running Docker ($(EMSDK_IMAGE))" >&2; exit 1; \
	fi
	@cat wasm/remote.js wasm/dist/gpstiles.js wasm/worker.js > wasm/dist/worker.js # one file comes sooner than three
	@python3 -B wasm/page.py # index.html and map.html
	@cp wasm/sw.js wasm/dist/
	@echo '{"datasets":[]}' > wasm/dist/site.json # tools/site.py lists data here
	@cp www/app.css www/app.js www/unpack.js wasm/dist/
	@cp www/leaflet/leaflet.css www/leaflet/leaflet.js wasm/dist/leaflet/
	@ls -lh wasm/dist/gpstiles.wasm wasm/dist/gpstiles.js

clean:
	rm -rf build wasm/dist

# Zero-download timed demo: 2,000,000 synthetic great-circle flights with diurnal solar daylight wave.
demo-build: $(BIN) $(DEMO_GEN)
	@mkdir -p $(B)/demo
	@bash -euo pipefail -c '"$(DEMO_GEN)" | "$(BIN)" import --lon-col 1 --lat-col 2 --time-col 3 --skip 1 -o "$(B)/demo/synthetic-flights.pts" /dev/stdin'
	@$(BIN) build --time-step 60 -o $(B)/demo/synthetic-flights.gpt2 $(B)/demo/synthetic-flights.pts
	@rm -f $(B)/demo/synthetic-flights.pts

demo: demo-build
	@echo "Serving 2,000,000 synthetic timed global flights (diurnal wave) at http://127.0.0.1:$${GPSTILES_PORT:-8080}/ (Ctrl-C to stop)"
	@$(BIN) serve --port "$${GPSTILES_PORT:-8080}" $(B)/demo/synthetic-flights.gpt2

-include $(patsubst %.c,$(B)/obj/%.d,$(SRC) src/lib.c src/arrow.c $(UNIT_SRC) $(FUZZ_SRC) tests/fuzz/replay.c tests/fault/fault_inject.c tests/selftest/always_fails.c) $(patsubst %.c,$(B)/obj/fi/%.d,$(SRC) src/lib.c src/arrow.c $(patsubst %,tests/fault/%.c,$(FAULT_TESTS))) $(SO_OBJ:.o=.d) $(WASM_OBJ:.o=.d) $(patsubst %,$(B)/obj/wasm/tests/%.d,wasm/remote_test fuzz/fuzz_sidecar fuzz/replay)

.PHONY: all lib install-lib duckdb wasm check sanitize tsan check-data verify hooks install clean demo-build demo deploy-test deploy rollback undeploy status release-test release
