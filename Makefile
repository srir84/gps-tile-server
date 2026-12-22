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
GPSTILES_VERSION := 2.3.0-dev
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
ALL_CFLAGS  = $(WARN) $(MODE_FLAGS) -ffunction-sections -fdata-sections -D_FILE_OFFSET_BITS=64 -pthread -MMD -MP -Isrc -Itests -I$(B)/gen
# Optimize cold CLI/offline-ingest/control-plane/query-planner/framing objects for size on non-sanitizer builds
# while keeping all core data-plane kernels (wm, gpt2, for64, radix, render, cache, geo) at full -O2.
COLD_CFLAGS = $(if $(findstring -fsanitize,$(MODE_FLAGS)),$(ALL_CFLAGS),$(ALL_CFLAGS) -Os)

SRC      := $(wildcard src/*.c)
LIB_SRC  := $(filter-out src/main.c,$(SRC))
UNIT_SRC := $(wildcard tests/unit/*.c) tests/check.c
FUZZ_SRC := tests/fuzz/fuzz_for64.c tests/fuzz/fuzz_gpt2.c tests/fuzz/fuzz_wm.c tests/fuzz/fuzz_http.c tests/fuzz/fuzz_import.c tests/fuzz/fuzz_counts.c tests/fuzz/fuzz_manifest.c

# The map page and Leaflet, compiled into the program (src/www.h, tools/embed.sh).
WWW      := www/index.html www/app.css www/app.js www/leaflet/leaflet.css www/leaflet/leaflet.js
WWW_OBJ  := $(B)/obj/www.o

BIN             := $(B)/gpstiles
UNIT_BIN        := $(B)/tests/unit
SELF_BIN        := $(B)/tests/always_fails
DEMO_GEN        := $(B)/demo-gen
FUZZ_REPLAY_BIN := $(B)/tests/fuzz_replay
FAULT_UNIT_BIN  := $(B)/tests/fault_unit
FAULT_CLI_BIN   := $(B)/tests/gpstiles-fi
# Test-only fault-injection flags (linked only into build/*/tests/{fault_unit,gpstiles-fi}).
FAULT_CFLAGS     = $(ALL_CFLAGS) -DGPSTILES_FAULT_INJECT -Itests/fault

objects = $(patsubst %.c,$(B)/obj/%.o,$(1))

# Everything is rebuilt when the compiler or its flags change, so `make sanitize` can never
# reuse objects built without sanitizers. Stamps are skipped during `make -n` dry runs.
BUILD_CONFIG := $(CC) $(ALL_CFLAGS) $(COLD_CFLAGS) $(GC_LDFLAGS) $(LDLIBS)
CONFIG_STAMP := $(B)/.build-config
VERSION_H    := $(B)/gen/version.h
_DRY_RUN     := $(filter n -n,$(MAKEFLAGS))$(findstring n,$(firstword $(filter-out --% %=%,$(MAKEFLAGS))))
_ver_len_err := $(shell v="$(_ver_raw)"; n=$$(printf "%s" "$$v" | wc -c); if [ "$$n" -gt 64 ]; then echo "invalid GPSTILES_VERSION: length > 64"; fi)
ifneq ($(_ver_len_err),)
$(error $(_ver_len_err))
endif
ifeq ($(_DRY_RUN),)
$(shell mkdir -p $(B) && echo '$(BUILD_CONFIG)' | cmp -s - $(CONFIG_STAMP) || echo '$(BUILD_CONFIG)' > $(CONFIG_STAMP))
$(shell mkdir -p "$(B)/gen" && rhash=$$(LC_ALL=C sh -c 'cat src/*.c src/*.h 2>/dev/null' | (sha256sum 2>/dev/null || shasum -a 256) | awk '{print $$1}'); want=$$(printf "\043define GPSTILES_VERSION \"%s\"\n\043define GPSTILES_RENDER_SRC_HASH \"%s\"\n" "$(_ver_raw)" "$$rhash"); if [ ! -f "$(VERSION_H)" ] || [ "$$(cat "$(VERSION_H)")" != "$$want" ]; then printf "%s\n" "$$want" > "$(VERSION_H)" && rm -f "$(B)/obj/src/main.o" "$(B)/obj/src/server.o" "$(B)/obj/fi/src/main.o" "$(B)/obj/fi/src/server.o" "$(BIN)" "$(UNIT_BIN)" "$(FUZZ_REPLAY_BIN)" "$(FAULT_UNIT_BIN)" "$(FAULT_CLI_BIN)"; fi)
endif

all: $(BIN)

$(BIN): $(call objects,$(SRC)) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(GC_LDFLAGS) -o $@ $^ $(LDLIBS)

$(UNIT_BIN): $(call objects,$(LIB_SRC) $(UNIT_SRC)) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(SELF_BIN): $(call objects,tests/selftest/always_fails.c tests/check.c)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^

$(DEMO_GEN): tools/demo_gen.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(WARN) $(MODE_FLAGS) -o $@ $< -lm

$(FUZZ_REPLAY_BIN): $(call objects,$(LIB_SRC) $(FUZZ_SRC) tests/fuzz/replay.c) $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(B)/obj/fi/src/main.o: src/main.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(B)/obj/fi/src/server.o: src/server.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(B)/obj/fi/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(FAULT_CFLAGS) -c -o $@ $<

$(FAULT_UNIT_BIN): $(patsubst %.c,$(B)/obj/fi/%.o,$(LIB_SRC)) $(B)/obj/tests/fault/fault_inject.o $(B)/obj/fi/tests/fault/test_fault.o $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -o $@ $^ $(LDLIBS)

$(FAULT_CLI_BIN): $(patsubst %.c,$(B)/obj/fi/%.o,$(SRC)) $(B)/obj/tests/fault/fault_inject.o $(WWW_OBJ)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) $(GC_LDFLAGS) -o $@ $^ $(LDLIBS)

$(B)/gen/www.c: $(WWW) tools/embed.sh
	@mkdir -p $(dir $@)
	PYTHON="$(PYTHON)" sh tools/embed.sh $(WWW) > $@.tmp && mv $@.tmp $@

$(WWW_OBJ): $(B)/gen/www.c src/www.h $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

$(B)/obj/src/main.o: src/main.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/server.o: src/server.c $(VERSION_H) $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/demo.o: src/demo.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/verify.o: src/verify.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/manifest.o: src/manifest.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/tilefile.o: src/tilefile.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/build.o: src/build.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/import.o: src/import.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/area.o: src/area.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/src/countswire.o: src/countswire.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(COLD_CFLAGS) -c -o $@ $<

$(B)/obj/%.o: %.c $(CONFIG_STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(ALL_CFLAGS) -c -o $@ $<

check: $(BIN) $(UNIT_BIN) $(SELF_BIN) $(DEMO_GEN) $(FUZZ_REPLAY_BIN) $(FAULT_UNIT_BIN) $(FAULT_CLI_BIN)
	@$(UNIT_BIN)
	@$(FUZZ_REPLAY_BIN) tests/fuzz/corpus
	@$(FAULT_UNIT_BIN)
	@GPSTILES_BIN=$(BIN) GPSTILES_FI_BIN=$(FAULT_CLI_BIN) CHECK_SELFTEST_BIN=$(SELF_BIN) $(PYTHON) -I -B tests/e2e/run.py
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

# Browser-local WebAssembly reader (step 36, excluded from default `make` and `tools/embed.sh` -> 0 B native growth).
EMSDK_IMAGE ?= emscripten/emsdk@sha256:b65cf3fb6a6737d45401458342164e1e5a1f20b5917bc4dc6c445bae6a0f10c1
WASM_SRC    := src/gpt2.c src/wm.c src/for64.c src/geo.c src/area.c src/render.c src/countswire.c src/tilefile.c src/cache.c src/import.c src/verify.c src/manifest.c wasm/io_wasm.c wasm/gpsw.c
WASM_FLAGS  := $(WARN) -Os -flto -DGPSTILES_WASM -D_POSIX_C_SOURCE=200809L -D_FILE_OFFSET_BITS=64 -Isrc -I$(B)/gen \
               -sUSE_ZLIB=1 -sFILESYSTEM=0 -sENVIRONMENT=worker,node -sMODULARIZE=1 -sEXPORT_NAME=createGpstiles \
               -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=2GB \
               -sEXPORTED_FUNCTIONS=@wasm/exports.txt \
               -sEXPORTED_RUNTIME_METHODS=HEAPU8,UTF8ToString \
               --js-library wasm/io_library.js

wasm: $(WASM_SRC) wasm/exports.txt wasm/io_library.js wasm/index.html wasm/worker.js wasm/sw.js $(WWW) $(VERSION_H)
	@mkdir -p wasm/dist/leaflet $(B)/emcache
	@if command -v emcc >/dev/null 2>&1; then \
		emcc --cache "$(CURDIR)/$(B)/emcache" $(WASM_FLAGS) $(WASM_SRC) -o wasm/dist/gpstiles.js; \
	elif command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then \
		docker run --rm --cpus=2 --memory=2g --user "$$(id -u):$$(id -g)" -e HOME=/tmp -v "$(CURDIR):/src" -w /src "$(EMSDK_IMAGE)" \
			emcc --cache "/src/$(B)/emcache" $(WASM_FLAGS) $(WASM_SRC) -o wasm/dist/gpstiles.js; \
	else \
		echo "make wasm: need emcc in PATH or running Docker ($(EMSDK_IMAGE))" >&2; exit 1; \
	fi
	@cp wasm/index.html wasm/worker.js wasm/sw.js wasm/dist/
	@cp www/index.html wasm/dist/map.html
	@cp www/app.css www/app.js wasm/dist/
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

-include $(patsubst %.c,$(B)/obj/%.d,$(SRC) $(UNIT_SRC) $(FUZZ_SRC) tests/fuzz/replay.c tests/fault/fault_inject.c tests/selftest/always_fails.c) $(patsubst %.c,$(B)/obj/fi/%.d,$(SRC) tests/fault/test_fault.c)

.PHONY: all wasm check sanitize tsan check-data verify hooks install clean demo-build demo deploy-test deploy rollback undeploy status release-test release
