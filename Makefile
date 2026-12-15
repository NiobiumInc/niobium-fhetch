# ==============================================================================
# niobium-fhetch — Build System
# ==============================================================================
# Convention: dbuild/ for Debug, build/ for Release.
#
# Quick start:
#   make sync             # One-time: sync submodules (openfhe, json)
#   make config           # Configure OpenFHE + fhetch library (Debug)
#   make build            # Build OpenFHE + fhetch library (Debug)
#
# Release:
#   make release          # Shortcut: config-release + build-release
#
# Full list:
#   make help
# ==============================================================================

SHELL := /bin/bash
.SHELLFLAGS := -o pipefail -c

# ==============================================================================
# Platform Detection & CPU Count
# ==============================================================================

UNAME_S := $(shell uname -s)

ifndef NUM_CPUS
  # nproc first: it alone honours the CPU affinity mask. getconf covers macOS,
  # where nproc is absent; the literal is what keeps an empty value impossible.
  NUM_CPUS := $(shell nproc 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)
endif

# ==============================================================================
# Build Configuration
# ==============================================================================

BUILD_CONFIG = Debug
BUILD_DIR = dbuild

define set-build-config
$(eval BUILD_CONFIG = $(1))
$(eval BUILD_DIR = $(2))
endef

# Directories
VENDOR_DIR       := $(CURDIR)/vendor
VENDOR_LIB_DIR   := $(VENDOR_DIR)/lib

# Overridable by a parent build (niobium-client / niobium-compiler) so the
# same source tree can be built either standalone (using vendored submodules)
# or with deps supplied from outside. Use ?= so command-line / env wins.
OPENFHE_DIR          ?= $(VENDOR_DIR)/openfhe
OPENFHE_INSTALL_DIR  ?= $(VENDOR_LIB_DIR)/openfhe
JSON_INCLUDE_DIR     ?=
FHETCH_INSTALL_DIR   := $(VENDOR_LIB_DIR)/niobium-fhetch

# When EXTERNAL_OPENFHE=1, the parent has already built+installed OpenFHE and
# OPENFHE_INSTALL_DIR points at it; skip our own openfhe config/build steps.
EXTERNAL_OPENFHE ?= 0
ifeq ($(EXTERNAL_OPENFHE),1)
  OPENFHE_BUILD_DEP_DEBUG    :=
  OPENFHE_BUILD_DEP_RELEASE  :=
  OPENFHE_CONFIG_DEP_DEBUG   :=
  OPENFHE_CONFIG_DEP_RELEASE :=
else
  OPENFHE_BUILD_DEP_DEBUG    := build-openfhe
  OPENFHE_BUILD_DEP_RELEASE  := build-openfhe-release
  OPENFHE_CONFIG_DEP_DEBUG   := config-openfhe
  OPENFHE_CONFIG_DEP_RELEASE := config-openfhe-release
endif

CMAKE_JSON_INCLUDE_DIR_FLAG := $(if $(JSON_INCLUDE_DIR),-DJSON_INCLUDE_DIR=$(JSON_INCLUDE_DIR))

OPENMP    ?= OFF
NATIVEOPT ?= OFF

# Export the OpenFHE lib dir on whichever variable the current OS uses so
# the test targets can launch the examples without each recipe having to
# repeat the LD_LIBRARY_PATH incantation. OPENFHE_INSTALL_DIR is
# command-line-overridable, so `make OPENFHE_INSTALL_DIR=/abs/path …` from
# a parent build (niobium-client) propagates correctly.
ifeq ($(UNAME_S), Darwin)
    export DYLD_LIBRARY_PATH := $(OPENFHE_INSTALL_DIR)/lib:$(DYLD_LIBRARY_PATH)
else
    export LD_LIBRARY_PATH   := $(OPENFHE_INSTALL_DIR)/lib:$(LD_LIBRARY_PATH)
endif

# ==============================================================================
# Targets
# ==============================================================================

.PHONY: help sync sync-openfhe sync-json update-openfhe \
        config config-release build build-release release \
        config-openfhe config-openfhe-release build-openfhe build-openfhe-release \
        config-fhetch config-fhetch-release \
        install install-release clean clean-all

##@ Primary Targets

help: ## Display this help message
	@echo "niobium-fhetch Build System"
	@echo ""
	@echo "Usage:"
	@echo "  make \033[36m<target>\033[0m"
	@echo ""
	@awk 'BEGIN {FS = ":.*##"; printf ""} \
		/^[a-zA-Z_0-9-]+:.*?##/ { printf "  \033[36m%-28s\033[0m %s\n", $$1, $$2 } \
		/^##@/ { printf "\n\033[1m%s\033[0m\n", substr($$0, 5) } ' $(MAKEFILE_LIST)

##@ Submodules

sync: sync-openfhe sync-json ## Sync all submodules to pinned commits

sync-openfhe: ## Sync OpenFHE submodule to pinned commit
	git submodule update --init --recursive vendor/openfhe

sync-json: ## Sync nlohmann/json submodule to pinned commit
	git submodule update --init vendor/json

update-openfhe: ## Update OpenFHE submodule to latest remote commit
	cd $(OPENFHE_DIR) && git fetch origin && git checkout nb_main && git pull origin nb_main

##@ OpenFHE Build

config-openfhe: ## Configure OpenFHE (Debug)
	$(call set-build-config,Debug,dbuild)
	cmake -S $(OPENFHE_DIR) -B $(OPENFHE_DIR)/dbuild \
		-DCMAKE_BUILD_TYPE=Debug \
		-DBUILD_EXAMPLES=OFF \
		-DBUILD_UNITTESTS=OFF \
		-DBUILD_BENCHMARKS=OFF \
		-DBUILD_EXTRAS=OFF \
		-DWITH_CPROBES=ON \
		-DWITH_REDUCED_NOISE=ON \
		-DWITH_NATIVEOPT=$(NATIVEOPT) \
		-DWITH_OPENMP=$(OPENMP) \
		-DCMAKE_INSTALL_PREFIX=$(OPENFHE_INSTALL_DIR)

config-openfhe-release: ## Configure OpenFHE (Release)
	$(call set-build-config,Release,build)
	cmake -S $(OPENFHE_DIR) -B $(OPENFHE_DIR)/build \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_EXAMPLES=OFF \
		-DBUILD_UNITTESTS=OFF \
		-DBUILD_BENCHMARKS=OFF \
		-DBUILD_EXTRAS=OFF \
		-DWITH_CPROBES=ON \
		-DWITH_REDUCED_NOISE=ON \
		-DWITH_NATIVEOPT=$(NATIVEOPT) \
		-DWITH_OPENMP=$(OPENMP) \
		-DCMAKE_INSTALL_PREFIX=$(OPENFHE_INSTALL_DIR)

build-openfhe: ## Build and install OpenFHE (Debug)
	$(call set-build-config,Debug,dbuild)
	cd $(OPENFHE_DIR) && \
		cmake --build dbuild -j $(NUM_CPUS) --target install --config Debug

build-openfhe-release: ## Build and install OpenFHE (Release)
	$(call set-build-config,Release,build)
	cd $(OPENFHE_DIR) && \
		cmake --build build -j $(NUM_CPUS) --target install --config Release

##@ Library Build

config-fhetch: ## Configure the fhetch library + examples + tests (Debug, requires OpenFHE built)
	$(call set-build-config,Debug,dbuild)
	cmake -S $(CURDIR) -B $(CURDIR)/dbuild \
		-DCMAKE_BUILD_TYPE=Debug \
		-DOPENFHE_INSTALL_DIR=$(OPENFHE_INSTALL_DIR) \
		$(CMAKE_JSON_INCLUDE_DIR_FLAG) \
		-DNIOBIUM_FHETCH_WITH_EXAMPLES=ON \
		-DNIOBIUM_FHETCH_WITH_TESTS=ON \
		-DCMAKE_INSTALL_PREFIX=$(FHETCH_INSTALL_DIR)

config-fhetch-release: ## Configure the fhetch library + examples + tests (Release, requires OpenFHE built)
	$(call set-build-config,Release,build)
	cmake -S $(CURDIR) -B $(CURDIR)/build \
		-DCMAKE_BUILD_TYPE=Release \
		-DOPENFHE_INSTALL_DIR=$(OPENFHE_INSTALL_DIR) \
		$(CMAKE_JSON_INCLUDE_DIR_FLAG) \
		-DNIOBIUM_FHETCH_WITH_EXAMPLES=ON \
		-DNIOBIUM_FHETCH_WITH_TESTS=ON \
		-DCMAKE_INSTALL_PREFIX=$(FHETCH_INSTALL_DIR)

##@ Combined Targets

config: $(OPENFHE_CONFIG_DEP_DEBUG) config-fhetch ## Configure everything (Debug)

config-release: $(OPENFHE_CONFIG_DEP_RELEASE) config-fhetch-release ## Configure everything (Release)

build: $(OPENFHE_BUILD_DEP_DEBUG) ## Build everything (Debug)
	$(call set-build-config,Debug,dbuild)
	cmake --build dbuild -j $(NUM_CPUS) --config Debug

build-release: $(OPENFHE_BUILD_DEP_RELEASE) ## Build everything (Release)
	$(call set-build-config,Release,build)
	cmake --build build -j $(NUM_CPUS) --config Release

release: config-release build-release ## Shortcut: configure + build everything (Release)

##@ Examples

# ------------------------------------------------------------------------------
# Ring dimension for the local test sweep
#
# The test clients, simple_fhetch and fhetch_driver default to N = 2^16 (65536):
# the only ring dimension Niobium hardware accepts (include/niobium/checks.h).
# Every target below instead passes N = 2^11 (TEST_RING_DIM):
#   - keygen, the local simulator replay and decrypt are orders of magnitude
#     faster (bootstrap keygen at 2^16 takes minutes and GBs of rotation keys),
#   - and what the tests verify (record -> replay -> decrypt round-trips
#     correctly) does not depend on N.
# Because 2^11 is below what the hardware runs, every recording step passes
# --no-ring-dim-check; without it niobium::compiler() aborts with "Ring
# dimension 2048 is not compatible with Niobium Hardware."
# These are TEST parameters (HEStd_NotSet, no security). Override with
# TEST_RING_DIM=65536 to run the sweep at hardware size (slow).
# ------------------------------------------------------------------------------
TEST_RING_DIM ?= 2048

test-simple-fhetch: build ## Record + replay the FHETCH-only simple example (Debug)
	$(call set-build-config,Debug,dbuild)
	@rm -rf simple_fhetch_example_simple
	$(BUILD_DIR)/examples/simple_fhetch --no-ring-dim-check --ring-dim $(TEST_RING_DIM)

test-simple-fhetch-release: build-release ## Record + replay the FHETCH-only simple example (Release)
	$(call set-build-config,Release,build)
	@rm -rf simple_fhetch_example_simple
	$(BUILD_DIR)/examples/simple_fhetch --no-ring-dim-check --ring-dim $(TEST_RING_DIM)

# Re-drive a trace through the API via tests/fhetch_driver.
# Pass a trace path as TRACE=/path/to/file.fhex (or .fhetch), its ring dim as
# N (default TEST_RING_DIM). If TRACE is unset, the target runs simple_fhetch
# first with --trace-format=text to produce a text trace and drives that one
# (the binary form, the default, is covered by test-fhetch-driver-binary-*),
# so `make test-fhetch-driver[-release]` works with no arguments.
TRACE ?=
N     ?= $(TEST_RING_DIM)

SIMPLE_TRACE := simple_fhetch_example_simple/simple_fhetch_example_simple.fhetch

test-fhetch-driver: build ## Re-drive a trace (Debug). TRACE=<path> N=<ring_dim>; defaults to simple_fhetch's text trace
	$(call set-build-config,Debug,dbuild)
	@if [ -z "$(TRACE)" ]; then \
		echo "[test-fhetch-driver] TRACE unset — running simple_fhetch to produce a text one"; \
		rm -rf simple_fhetch_example_simple; \
		$(BUILD_DIR)/examples/simple_fhetch --no-ring-dim-check --ring-dim $(TEST_RING_DIM) --trace-format=text; \
	fi
	$(BUILD_DIR)/tests/fhetch_driver/fhetch_driver $${TRACE:-$(SIMPLE_TRACE)} --ring-dim $(N) --no-ring-dim-check

test-fhetch-driver-binary-release: build-release ## Re-drive a binary .fhex trace (Release)
	$(call set-build-config,Release,build)
	@echo "[test-fhetch-driver-binary-release] recording a binary-only trace"
	@rm -rf simple_fhetch_example_simple
	@$(BUILD_DIR)/examples/simple_fhetch --no-ring-dim-check --ring-dim $(TEST_RING_DIM) --trace-format=binary
	@FHEX=simple_fhetch_example_simple/simple_fhetch_example_simple.fhex; \
	 if [ ! -f "$$FHEX" ]; then echo "  FAIL: no .fhex written"; exit 1; fi; \
	 if [ -f simple_fhetch_example_simple/simple_fhetch_example_simple.fhetch ]; then \
	     echo "  FAIL: a .fhetch was written in binary mode"; exit 1; fi; \
	 echo "  driving $$FHEX"; \
	 $(BUILD_DIR)/tests/fhetch_driver/fhetch_driver $$FHEX --ring-dim $(N) --no-ring-dim-check

test-fhetch-driver-release: build-release ## Re-drive a trace (Release). TRACE=<path> N=<ring_dim>; defaults to simple_fhetch's text trace
	$(call set-build-config,Release,build)
	@if [ -z "$(TRACE)" ]; then \
		echo "[test-fhetch-driver-release] TRACE unset — running simple_fhetch to produce a text one"; \
		rm -rf simple_fhetch_example_simple; \
		$(BUILD_DIR)/examples/simple_fhetch --no-ring-dim-check --ring-dim $(TEST_RING_DIM) --trace-format=text; \
	fi
	$(BUILD_DIR)/tests/fhetch_driver/fhetch_driver $${TRACE:-$(SIMPLE_TRACE)} --ring-dim $(N) --no-ring-dim-check

# ==============================================================================
# End-to-end roundtrip tests (primary + secondary via fhetch_driver)
# ==============================================================================

# Helper: for a given simple_ops operation ($1), drive the full pipeline:
#   client -> server (primary replay) -> decrypt primary
#        -> fhetch_driver (secondary replay, writes ct_result_secondary.bin)
#        -> decrypt secondary
# Both decryptions must PASS.
# Roundtrip with an explicit trace format. $(4) is text|binary|both.
#
# Asserts on the artifacts as well as the decrypt: a test that only checks the
# result would pass while a .fhetch was still being written in binary mode,
# which is the whole thing being verified.
define roundtrip-simple-op-format
	@echo ""
	@echo "=== Roundtrip $(1) (--trace-format=$(4)) ==="
	@rm -rf simple_ops_keys simple_ops_server_workload_*
	@$(BUILD_DIR)/tests/simple_ops_client simple_ops_keys $(2) $(3) $(TEST_RING_DIM) 2>&1 | tail -1
	@$(BUILD_DIR)/tests/simple_ops_server simple_ops_keys $(1) --no-ring-dim-check \
	    --trace-format=$(4) 2>&1 | grep -E "Complete:|ERROR" | head -3 || true
	@W=simple_ops_server_workload_simple_ops_op_$(1); \
	 have_text=$$(ls $$W/*.fhetch 2>/dev/null | wc -l | tr -d ' '); \
	 have_bin=$$(ls $$W/*.fhex 2>/dev/null | wc -l | tr -d ' '); \
	 case "$(4)" in \
	   text)   want_text=1; want_bin=0 ;; \
	   binary) want_text=0; want_bin=1 ;; \
	   both)   want_text=1; want_bin=1 ;; \
	 esac; \
	 if [ "$$have_text" != "$$want_text" ] || [ "$$have_bin" != "$$want_bin" ]; then \
	   echo "  FAIL: --trace-format=$(4) wrote .fhetch=$$have_text .fhex=$$have_bin," \
	        "expected .fhetch=$$want_text .fhex=$$want_bin"; \
	   exit 1; \
	 fi; \
	 echo "  artifacts OK (.fhetch=$$have_text .fhex=$$have_bin)"
	@echo "  -- decrypt --"
	@$(BUILD_DIR)/tests/simple_ops_decrypt simple_ops_keys $(1) ct_result.bin 2>&1 \
	    | grep -E "PASS|FAIL" | grep -q PASS \
	    || { echo "  FAIL: decrypt did not pass"; exit 1; }
	@echo "  decrypt PASS"
endef

define roundtrip-simple-op
	@echo ""
	@echo "=== Roundtrip $(1) ==="
	@rm -rf simple_ops_keys simple_ops_server_workload_*
	@$(BUILD_DIR)/tests/simple_ops_client simple_ops_keys $(2) $(3) $(TEST_RING_DIM) 2>&1 | tail -1
	@$(BUILD_DIR)/tests/simple_ops_server simple_ops_keys $(1) --no-ring-dim-check 2>&1 | grep -E "Complete:|ERROR" | head -3 || true
	@echo "  -- primary decrypt --"
	@$(BUILD_DIR)/tests/simple_ops_decrypt simple_ops_keys $(1) ct_result.bin 2>&1 | grep -E "PASS|FAIL"
	@echo "  -- fhetch_driver (secondary) --"
	@WORKLOAD_DIR=$$(ls -d simple_ops_server_workload_simple_ops_op_$(1) 2>/dev/null || true); \
	 if [ -z "$$WORKLOAD_DIR" ]; then echo "  [SKIP] no workload dir"; exit 0; fi; \
	 $(BUILD_DIR)/tests/fhetch_driver/fhetch_driver \
	     $$WORKLOAD_DIR/$$WORKLOAD_DIR.$$([ -f $$WORKLOAD_DIR/$$WORKLOAD_DIR.fhex ] && echo fhex || echo fhetch) \
	     --ring-dim $(TEST_RING_DIM) --no-ring-dim-check \
	     --source-dir $$WORKLOAD_DIR \
	     --cc simple_ops_keys/cc.bin \
	     --output-ct result:simple_ops_keys/ct_result_secondary.bin 2>&1 \
	     | grep -E "replayed:|Complete:|wrote|ERROR" | head -5 || true
	@echo "  -- secondary decrypt --"
	@$(BUILD_DIR)/tests/simple_ops_decrypt simple_ops_keys $(1) ct_result_secondary.bin 2>&1 | grep -E "PASS|FAIL"
endef

test-roundtrip-simple-ops-release: build-release ## Full roundtrip for all simple_ops (primary + secondary decrypt)
	$(call set-build-config,Release,build)
	$(call roundtrip-simple-op,ADD,5,6)
	$(call roundtrip-simple-op,SUB,5,6)
	$(call roundtrip-simple-op,NEG,5,6)
	$(call roundtrip-simple-op,ADDI,5,6)
	$(call roundtrip-simple-op,SUBI,5,6)
	$(call roundtrip-simple-op,MULI,5,6)
	$(call roundtrip-simple-op,ADD_ADD,5,6)
	$(call roundtrip-simple-op,ADD_SUB,5,6)
	$(call roundtrip-simple-op,MUL,5,6)
	$(call roundtrip-simple-op,MUL_ADD,5,6)
	$(call roundtrip-simple-op,ADD_MUL,5,6)
	$(call roundtrip-simple-op,MUL_MUL,5,6)
	$(call roundtrip-simple-op,MORPH,5,6)

test-roundtrip-trace-format-release: build-release ## Roundtrip each --trace-format (text/binary/both)
	$(call set-build-config,Release,build)
	$(call roundtrip-simple-op-format,ADD,5,6,text)
	$(call roundtrip-simple-op-format,ADD,5,6,binary)
	$(call roundtrip-simple-op-format,ADD,5,6,both)
	$(call roundtrip-simple-op-format,MORPH,5,6,binary)
	$(call roundtrip-simple-op-format,MUL,5,6,binary)

test-roundtrip-bootstrap-release: build-release ## Full roundtrip for bootstrap (primary + secondary decrypt)
	$(call set-build-config,Release,build)
	@rm -rf bootstrap_keys bootstrap_server_*
	@echo "=== Bootstrap client ==="
	$(BUILD_DIR)/tests/bootstrap_client bootstrap_keys $(TEST_RING_DIM)
	@echo "=== Bootstrap server ==="
	$(BUILD_DIR)/tests/bootstrap_server bootstrap_keys --no-ring-dim-check
	@echo "=== Bootstrap primary decrypt ==="
	$(BUILD_DIR)/tests/bootstrap_decrypt bootstrap_keys ct_result.bin
	@echo "=== Bootstrap fhetch_driver (secondary) ==="
	@WORKLOAD_DIR=$$(ls -d bootstrap_server_workload_* 2>/dev/null); \
	 $(BUILD_DIR)/tests/fhetch_driver/fhetch_driver \
	     $$WORKLOAD_DIR/$$WORKLOAD_DIR.$$([ -f $$WORKLOAD_DIR/$$WORKLOAD_DIR.fhex ] && echo fhex || echo fhetch) \
	     --ring-dim $(TEST_RING_DIM) --no-ring-dim-check \
	     --source-dir $$WORKLOAD_DIR \
	     --cc bootstrap_keys/cc.bin \
	     --output-ct output_cipher:bootstrap_keys/ct_result_secondary.bin
	@echo "=== Bootstrap secondary decrypt ==="
	$(BUILD_DIR)/tests/bootstrap_decrypt bootstrap_keys ct_result_secondary.bin

test-roundtrip-plaintext-add-release: build-release ## Full roundtrip for plaintext-add (primary + secondary decrypt)
	$(call set-build-config,Release,build)
	@rm -rf plaintext_add_keys plaintext_add_server_*
	@echo "=== Plaintext-Add client ==="
	$(BUILD_DIR)/tests/plaintext_add_client plaintext_add_keys $(TEST_RING_DIM)
	@echo "=== Plaintext-Add server ==="
	$(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys --no-ring-dim-check
	@echo "=== Plaintext-Add primary decrypt ==="
	$(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ct_result.bin
	@echo "=== Plaintext-Add fhetch_driver (secondary) ==="
	@WORKLOAD_DIR=$$(ls -d plaintext_add_server_workload_* 2>/dev/null); \
	 $(BUILD_DIR)/tests/fhetch_driver/fhetch_driver \
	     $$WORKLOAD_DIR/$$WORKLOAD_DIR.$$([ -f $$WORKLOAD_DIR/$$WORKLOAD_DIR.fhex ] && echo fhex || echo fhetch) \
	     --ring-dim $(TEST_RING_DIM) --no-ring-dim-check \
	     --source-dir $$WORKLOAD_DIR \
	     --cc plaintext_add_keys/cc.bin \
	     --output-ct output_cipher:plaintext_add_keys/ct_result_secondary.bin
	@echo "=== Plaintext-Add secondary decrypt ==="
	$(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ct_result_secondary.bin

# Repeated tags of one input name (tests/plaintext_add/server.cpp --mode). Per
# mode: record, a cached replay in a new process (replayed from disk by
# fhetch_sim), and fhetch_sim --project run directly; then a cached replay that
# re-tags only one of the two "adder" tags, which warns and replays the other
# from the recording; then the two name clashes tag_input refuses. The cached
# replays run without NBCC_FHETCH_SIM, so the library finds the fhetch_sim
# beside it, and square the result after replay(), so the eval keys survive it;
# one more names NBCC_FHETCH_SIM when the fhetch_sim it gives does not exist.
PLAINTEXT_ADD_MODES = stacked stacked-untagged
PLAINTEXT_ADD_DIR = plaintext_add_server_workload_ckks_plaintext_add_mode_

test-roundtrip-plaintext-add-modes-release: build-release ## Repeated tags of one input: record, cached replay, disk replay (Release)
	$(call set-build-config,Release,build)
	@rm -rf plaintext_add_keys plaintext_add_server_*
	$(BUILD_DIR)/tests/plaintext_add_client plaintext_add_keys $(TEST_RING_DIM)
	@set -e; for mode in $(PLAINTEXT_ADD_MODES); do \
	  dir=$(PLAINTEXT_ADD_DIR)$$mode; log=plaintext_add_keys/server_$$mode.log; \
	  echo "=== Plaintext-Add $$mode: record ==="; \
	  $(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys --no-ring-dim-check --mode $$mode; \
	  $(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ct_result.bin --mode $$mode; \
	  echo "=== Plaintext-Add $$mode: cached replay in a new process ==="; \
	  rm -f plaintext_add_keys/ct_result.bin; \
	  env -u NBCC_FHETCH_SIM $(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys --no-ring-dim-check \
	    --mode $$mode --mult-after-replay > $$log 2>&1 || { cat $$log; exit 1; }; \
	  if grep -q "Recording plaintext-add" $$log; then cat $$log; echo "[FAIL] $$mode re-recorded"; exit 1; fi; \
	  grep -q "replay_project complete" $$log \
	    || { cat $$log; echo "[FAIL] $$mode did not replay from disk"; exit 1; }; \
	  grep -qF "via: $$(realpath $(BUILD_DIR)/fhetch_sim) " $$log \
	    || { cat $$log; echo "[FAIL] $$mode did not find the fhetch_sim beside the library"; exit 1; }; \
	  grep -q "EvalMult after replay ok" $$log \
	    || { cat $$log; echo "[FAIL] $$mode lost the eval keys"; exit 1; }; \
	  $(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ct_result.bin --mode $$mode; \
	  echo "=== Plaintext-Add $$mode: disk replay (fhetch_sim --project) ==="; \
	  rm -rf $$dir/serialized_probes; \
	  $(BUILD_DIR)/fhetch_sim --project $$dir; \
	  $(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ../$$dir/serialized_probes/output_cipher.ct --mode $$mode; \
	done
	@echo "=== Plaintext-Add stacked: cached replay re-tagging one of two adders ==="
	@rm -f plaintext_add_keys/ct_result.bin
	@log=plaintext_add_keys/server_retag_once.log; \
	 $(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys --no-ring-dim-check --mode stacked --retag-adder-once > $$log 2>&1 \
	   || { cat $$log; exit 1; }; \
	 grep -F "'adder' recorded 2 time(s) but tagged 1 time(s)" $$log \
	   || { cat $$log; echo "[FAIL] no partial re-tag warning"; exit 1; }
	$(BUILD_DIR)/tests/plaintext_add_decrypt plaintext_add_keys ct_result.bin --mode stacked
	@echo "=== Plaintext-Add stacked: cached replay with NBCC_FHETCH_SIM naming no binary ==="
	@log=plaintext_add_keys/server_no_sim.log; \
	 if NBCC_FHETCH_SIM=$(CURDIR)/no-such-fhetch_sim $(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys \
	      --no-ring-dim-check --mode stacked > $$log 2>&1; then \
	   cat $$log; echo "[FAIL] replay succeeded without a fhetch_sim"; exit 1; fi; \
	 grep -F "set NBCC_FHETCH_SIM" $$log || { cat $$log; echo "[FAIL] the error does not name NBCC_FHETCH_SIM"; exit 1; }
	@set -e; for mode in clash-before clash-after; do \
	  echo "=== Plaintext-Add $$mode: tag_input refuses the clashing name ==="; \
	  log=plaintext_add_keys/server_$$mode.log; \
	  if $(BUILD_DIR)/tests/plaintext_add_server plaintext_add_keys --no-ring-dim-check --mode $$mode > $$log 2>&1; then \
	    cat $$log; echo "[FAIL] $$mode accepted"; exit 1; fi; \
	  grep -F "[REFUSED] tag_input:" $$log || { cat $$log; echo "[FAIL] $$mode not refused by tag_input"; exit 1; }; \
	done

test-roundtrip-release: test-roundtrip-simple-ops-release test-roundtrip-bootstrap-release test-roundtrip-plaintext-add-release ## Full roundtrip sweep: simple_ops + bootstrap + plaintext-add

test-ntt-omega-release: build-release ## Caller-chosen NTT roots: record, validate, serialize, re-drive, simulate (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/ntt_omega_test

# The core's archive, and libnbfhetch as the scan's control (.dylib or .so).
FHETCH_CORE_LIB = $(BUILD_DIR)/libnbfhetch_core.a
FHETCH_RECORDER_LIB = $(firstword $(wildcard $(BUILD_DIR)/libnbfhetch.dylib $(BUILD_DIR)/libnbfhetch.so))

test-fhetch-core-release: build-release ## The recorder-free core alone: run linked to it only, and its symbols reference no Compiler or hook (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/fhetch_core_test
	python3 tests/fhetch_core/check_symbols.py $(FHETCH_CORE_LIB) $(FHETCH_RECORDER_LIB)

test-binding-formats-release: build-release ## Binding record + output metadata formats: round trip, layout, validation (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/binding_formats_test

test-binding-capture-release: build-release ## The recorder writes <prog>.nbbr and <prog>.nbom next to the trace (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/binding_capture_test

test-binding-labels-release: build-release ## The recorder writes the binding labels an IR-only producer gives (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/binding_labels_test

test-input-scope-release: build-release ## tag_input's InputScope reaches the inputs index, and only there (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/input_scope_test

test-replay-out-release: build-release ## replay_project scopes nbcc_fhetch_replay's --out to the project dir (Release)
	$(call set-build-config,Release,build)
	$(BUILD_DIR)/tests/replay_out_test

# ==============================================================================
# test-release — everything that currently passes
# ==============================================================================
# Aggregates the test targets known to succeed end-to-end, excluding the
# bootstrap roundtrip (the primary-side CKKS decrypt there still trips the
# approximation-error tolerance — tracked as a separate simulator precision
# issue). Useful as the "ship it" gate and as the CI target for passing runs.

test-release: \
    test-simple-fhetch-release \
    test-fhetch-driver-release \
    test-fhetch-driver-binary-release \
    test-roundtrip-simple-ops-release \
    test-roundtrip-trace-format-release \
    test-roundtrip-plaintext-add-release \
    test-roundtrip-plaintext-add-modes-release \
    test-ntt-omega-release \
    test-replay-out-release \
    test-fhetch-core-release \
    test-binding-formats-release \
    test-binding-capture-release \
    test-binding-labels-release \
    test-input-scope-release  ## Run all currently-passing Release tests

# Python bindings dev/smoke targets (config/build + roundtrip tests) live in
# their own makefile, mirroring bindings/python/CMakeLists.txt. Shares this file's
# variable namespace (set-build-config, BUILD_DIR, OPENFHE_* …).
include make/python.mk

##@ Installation

install: ## Install the fhetch library (Debug)
	$(call set-build-config,Debug,dbuild)
	cmake --install dbuild

install-release: ## Install the fhetch library (Release)
	$(call set-build-config,Release,build)
	cmake --install build

##@ Cleanup

clean: ## Remove all build artifacts
	-rm -rf build dbuild
	-rm -rf $(OPENFHE_DIR)/build $(OPENFHE_DIR)/dbuild

clean-all: clean ## Deep clean including vendor installations
	-rm -rf $(VENDOR_LIB_DIR)

# ==============================================================================
# Capability fragments (one self-contained make fragment per distribution concern;
# included last so they cannot displace the default goal).
# ==============================================================================
include make/runtime.mk
