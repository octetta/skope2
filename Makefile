CMAKE ?= cmake
BUILD_DIR ?= build
BUILD_TYPE ?= Release
VERSION ?= $(shell cat VERSION 2>/dev/null || echo 0.1.1)
SHM_NAME ?= skred-scope

.PHONY: default help build release debug run clean version

default: help

help:
	@echo "skope2 Audio Oscilloscope Build Targets (v$(VERSION)):"
	@echo "  make help     - Show this list of targets (default)"
	@echo "  make build    - Configure and build skope in $(BUILD_DIR)/ ($(BUILD_TYPE))"
	@echo "  make release  - Configure and build Release binary in $(BUILD_DIR)/"
	@echo "  make debug    - Configure and build Debug binary in $(BUILD_DIR)/"
	@echo "  make run      - Build and launch skope (SHM_NAME=$(SHM_NAME))"
	@echo "  make version  - Print skope2 and vendored sk_scope_ipc versions"
	@echo "  make clean    - Remove $(BUILD_DIR)/"

build:
	$(CMAKE) -S . -B $(BUILD_DIR) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE)
	$(CMAKE) --build $(BUILD_DIR) -j$$(nproc 2>/dev/null || echo 4)

release:
	$(MAKE) build BUILD_TYPE=Release

debug:
	$(MAKE) build BUILD_TYPE=Debug

run: build
	./$(BUILD_DIR)/skope $(SHM_NAME)

version:
	@echo "skope2: $(VERSION)"
	@echo "sk_scope_ipc: $$(cat src/vendor/sk_scope_ipc/VERSION 2>/dev/null || echo unknown)"
	@echo "sk_dsp: $$(cat src/vendor/sk_dsp/VERSION 2>/dev/null || echo unknown)"

clean:
	rm -rf $(BUILD_DIR)
