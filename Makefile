# Wolf — single source of truth for the common commands.
#
# Consumers: local dev shells (nix develop, distro packages), CI
# (.github/workflows/linux-build-test.yml) and docker/wolf.Dockerfile.
# When you change a flag here, update the consumer call sites too — nothing
# else should pass raw cmake/ninja invocations for the common workflow.
#
# All knobs can be set on the command line, e.g.:
#   make test DOCKER_SOCKET_PATH=$XDG_RUNTIME_DIR/podman/podman.sock
#   make build BUILD_TYPE=Debug

BUILD_DIR    ?= build
BUILD_TYPE   ?= RelWithDebInfo
CXX_STANDARD ?= 20
CXX_FLAGS    ?=

# Static or shared link. The docker image builds static (-DBUILD_SHARED_LIBS=OFF)
# for portability; local dev defaults to shared, which every distro supports.
SHARED ?= ON

# Catch2 test suite. CI keeps these on, docker/wolf.Dockerfile builds the image
# without tests (TESTING=OFF goes with TEST_* too): the .dockerignore allow-list
# keeps tests/ out of the build context, so enabling them there breaks configure.
TESTING            ?= ON
CATCH_DEVELOPMENT_BUILD ?= ON
TEST_VIRTUAL_INPUT ?= ON
TEST_DOCKER        ?= ON
TEST_NVIDIA        ?= ON
TEST_EXCEPTIONS    ?= ON
TEST_SDL           ?= OFF

# fake-udev: a static binary needs a static libc (glibc-static / libc6-dev);
# only the docker image wants that, local builds stay dynamic.
BUILD_FAKE_UDEV_CLI ?= ON
FAKE_UDEV_STATIC    ?= OFF

# Escape hatch for consumer-specific flags (e.g. -DBoost_USE_STATIC_LIBS=ON
# in the docker image). Prefer a real knob above when a flag is used twice.
CMAKE_ARGS ?=

# Use ccache as the compiler launcher when it is available.
CCACHE  := $(shell command -v ccache 2>/dev/null)
LAUNCH  := $(if $(CCACHE),-DCMAKE_CXX_COMPILER_LAUNCHER=$(CCACHE) -DCMAKE_C_COMPILER_LAUNCHER=$(CCACHE),)

CMAKE ?= cmake
NINJA ?= ninja

CMAKE_ARGS_ALL := \
	-DCMAKE_BUILD_TYPE=$(BUILD_TYPE) \
	-DCMAKE_CXX_STANDARD=$(CXX_STANDARD) \
	-DCMAKE_CXX_EXTENSIONS=OFF \
	-DBUILD_SHARED_LIBS=$(SHARED) \
	-DBUILD_TESTING=$(TESTING) \
	-DCATCH_DEVELOPMENT_BUILD=$(CATCH_DEVELOPMENT_BUILD) \
	-DTEST_VIRTUAL_INPUT=$(TEST_VIRTUAL_INPUT) \
	-DTEST_DOCKER=$(TEST_DOCKER) \
	-DTEST_NVIDIA=$(TEST_NVIDIA) \
	-DTEST_EXCEPTIONS=$(TEST_EXCEPTIONS) \
	-DTEST_SDL=$(TEST_SDL) \
	-DBUILD_FAKE_UDEV_CLI=$(BUILD_FAKE_UDEV_CLI) \
	-DFAKE_UDEV_STATIC=$(FAKE_UDEV_STATIC) \
	$(if $(strip $(CXX_FLAGS)),-DCMAKE_CXX_FLAGS="$(CXX_FLAGS)") \
	$(LAUNCH) \
	$(CMAKE_ARGS)

# ---- test-run environment -------------------------------------------------
# Tests must run in a clean room: config fixture files (config.test.toml) are
# picked up relative to the build tests dir, and dev shells export WOLF_* state
# vars that would otherwise redirect the config loader to generated defaults.
#
# WOLF_USE_ZERO_COPY=FALSE is the canonical test value: GPU-less CI machines get
# zero-copy implicitly forced off anyway, and on a GPU host the fixed expectation
# asserts the non-zero-copy pipeline.
TEST_ZERO_COPY      ?= FALSE
TEST_XDG_RUNTIME    ?= /tmp
TEST_RUST_LOG       ?= FATAL
TEST_RUST_BACKTRACE ?= FULL
DOCKER_SOCKET_PATH  ?= /var/run/docker.sock

# Optional JUnit report: make test JUNIT=report.xml
ifeq ($(strip $(JUNIT)),)
  WOLFTESTS_ARGS :=
else
  WOLFTESTS_ARGS := --reporter JUnit::out=$(JUNIT) --reporter console::out=-::colour-mode=ansi
endif

# ---- docker image builds ---------------------------------------------------
# `docker` builds only the final wolf stage on top of the published base images
# (ghcr cache); `docker-full` rebuilds every Dockerfile from scratch, chaining
# local tags: gpu-drivers -> gstreamer -> wolf. Works with docker or podman.
ENGINE     ?= docker
REGISTRY   ?= ghcr.io/games-on-whales
IMAGE_TAG  ?= wolf:dev
GPU_DRIVERS_VERSION ?= 2026.11
GSTREAMER_VERSION   ?= 1.28.4
# scratch prefix for locally built base images
LOCAL_BASE ?= wolf-dev

.PHONY: help configure build test test-build run clean docker docker-full

help: ## Show this help
	@printf 'usage: make <target> [VAR=value ...]\n\n'
	@printf 'targets:\n'
	@grep -hE '^[a-zA-Z_-]+:.*##' $(MAKEFILE_LIST) | sed -E 's/^([a-zA-Z_-]+):.*## */\1|/' | awk -F'|' '{printf "  %-12s %s\n", $$1, $$2}'
	@printf '\ncommon knobs: BUILD_DIR BUILD_TYPE CXX_STANDARD SHARED TESTING TEST_* DOCKER_SOCKET_PATH JUNIT\n'
	@printf 'see the header of this file for the full list and defaults\n'

configure: ## Configure cmake in BUILD_DIR
	$(CMAKE) -B $(BUILD_DIR) -S . -G Ninja $(CMAKE_ARGS_ALL)

build: configure ## Build wolf + fake-udev + fake-uinput
	$(NINJA) -C $(BUILD_DIR) wolf fake-udev fake_uinput

test-build: configure ## Build the Catch2 unit test suite
	$(NINJA) -C $(BUILD_DIR) wolftests

test: test-build ## Build and run the unit tests (TEST_ARGS=... to filter tags)
	cd $(BUILD_DIR)/tests && \
	  env -u WOLF_CFG_FOLDER -u WOLF_CFG_FILE -u WOLF_PRIVATE_KEY_FILE \
	       -u WOLF_PRIVATE_CERT_FILE -u HOST_APPS_STATE_FOLDER \
	       WOLF_USE_ZERO_COPY=$(TEST_ZERO_COPY) \
	       XDG_RUNTIME_DIR=$(TEST_XDG_RUNTIME) \
	       RUST_LOG=$(TEST_RUST_LOG) \
	       RUST_BACKTRACE=$(TEST_RUST_BACKTRACE) \
	       DOCKER_SOCKET_PATH=$(DOCKER_SOCKET_PATH) \
	       ./wolftests $(WOLFTESTS_ARGS) $(TEST_ARGS)

run: build ## Run wolf
	./$(BUILD_DIR)/src/moonlight-server/wolf

clean: ## Remove the build dir
	rm -rf $(BUILD_DIR)

docker: ## Build the wolf image on top of the published base images
	$(ENGINE) build -f docker/wolf.Dockerfile \
	  --build-arg BASE_IMAGE=$(REGISTRY)/gstreamer:$(GSTREAMER_VERSION) \
	  -t $(IMAGE_TAG) .

docker-full: ## Rebuild the whole chain from scratch: gpu-drivers -> gstreamer -> wolf
	$(ENGINE) build -f docker/gpu-drivers.Dockerfile \
	  -t $(LOCAL_BASE)/gpu-drivers:$(GPU_DRIVERS_VERSION) docker/
	$(ENGINE) build -f docker/gstreamer.Dockerfile \
	  --build-arg GSTREAMER_VERSION=$(GSTREAMER_VERSION) \
	  --build-arg BASE_IMAGE=$(LOCAL_BASE)/gpu-drivers:$(GPU_DRIVERS_VERSION) \
	  -t $(LOCAL_BASE)/gstreamer:$(GSTREAMER_VERSION) docker/
	$(ENGINE) build -f docker/wolf.Dockerfile \
	  --build-arg BASE_IMAGE=$(LOCAL_BASE)/gstreamer:$(GSTREAMER_VERSION) \
	  -t $(IMAGE_TAG) .
