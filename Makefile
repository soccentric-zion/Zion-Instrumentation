# Zion Instrumentation — top-level developer entry point (REQ §14).
#
# Builds in Docker by default (BUILD_IN_DOCKER=0 for host-native): a C++17 toolchain + CMake + protoc/grpc on the host is
# everything this repo needs to build and test. Binaries land in
# build-<PRESET>/ (build-host-debug/ by default) via the `host-debug` CMake
# preset — the same preset .claude/validate.sh exercises.

PRESET       ?= host-debug
BUILD_DIR    := build-$(PRESET)

# Default build path is Docker (image from docker/Dockerfile = CI's package
# set), so a stock host needs only make + Docker and no sudo.
# BUILD_IN_DOCKER=0 runs the same commands with the host toolchain.
BUILD_IN_DOCKER ?= 1
# Tagged by the Dockerfile's content, so a changed package set gets a new image.
DOCKER_IMAGE ?= zion-instrumentation-build:$(shell sha256sum docker/Dockerfile | cut -c1-12)
JOBS         ?= $(shell nproc)
DOCKER_TTY   := $(shell [ -t 0 ] && echo -t)
ifeq ($(BUILD_IN_DOCKER),1)
RUN       := docker run --rm -i $(DOCKER_TTY) -u $(shell id -u):$(shell id -g) -e HOME=/tmp \
             -v $(CURDIR):$(CURDIR) -w $(CURDIR) $(DOCKER_IMAGE)
IMAGE_DEP := docker-image
else
RUN       :=
IMAGE_DEP :=
endif

.DEFAULT_GOAL := build
.PHONY: setup docker-image docker-install help build test test-hq test-network test-device check-format format tidy clean

help:
	@echo 'Zion Instrumentation — make targets (host-native, PRESET=$(PRESET)):'
	@echo '  make build         default: host-native build -> $(BUILD_DIR)/'
	@echo '  make test          run the test suite (ctest) natively'
	@echo '  make test-hq       run against the real Zion-HQ gateway (ZION_HQ=its checkout)'
	@echo '  make test-network  apply settings to a real systemd-networkd and nftables in a container'
	@echo '  make check-format  clang-format gate natively'
	@echo '  make format        apply .clang-format natively'
	@echo '  make tidy          clang-tidy natively (run-clang-tidy target)'
	@echo '  make clean         remove $(BUILD_DIR)/'
	@echo
	@echo 'Variables: PRESET (default host-debug; see CMakePresets.json for others)'

build: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) -j$(JOBS)

test: build
	tools/ci/check_agent_proto.sh
	tools/ci/check_ota_agent_proto.sh
	$(RUN) ctest --preset $(PRESET) --output-on-failure

test-device: build
	test/device/run.sh

test-hq: build
	test/hq/run.sh

test-network: build
	test/network/run.sh

check-format: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target check-format

format: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target format

tidy: $(IMAGE_DEP)
	$(RUN) cmake --preset $(PRESET)
	$(RUN) cmake --build --preset $(PRESET) --target run-clang-tidy

clean:
	rm -rf $(BUILD_DIR)

docker-image: docker-install ## Build the build container (once; rebuilt when docker/Dockerfile or deps change)
	@docker image inspect $(DOCKER_IMAGE) >/dev/null 2>&1 || \
		docker build -t $(DOCKER_IMAGE) -f docker/Dockerfile .

# Host prerequisites. Never uses sudo: Docker must already be installed and
# the current user must be in the docker group. Everything else (buildx,
# emulation, toolchains) is fetched through Docker into $$HOME.
.PHONY: setup docker-install
setup: docker-install ## Prepare host: Docker access, buildx, emulation (no sudo)
	@docker buildx version >/dev/null 2>&1 || { \
		echo "Installing docker buildx plugin into $$HOME/.docker/cli-plugins..."; \
		mkdir -p "$$HOME/.docker/cli-plugins" && \
		c=$$(docker create docker/buildx-bin /buildx) && \
		docker cp "$$c:/buildx" "$$HOME/.docker/cli-plugins/docker-buildx" && \
		docker rm "$$c" >/dev/null; }
	@echo "Host is ready."

docker-install: ## Verify Docker is installed and usable without sudo
	@command -v docker >/dev/null 2>&1 || { echo "ERROR: Docker is not installed. Ask an admin to install it and add $$(id -un) to the docker group."; exit 1; }
	@docker info >/dev/null 2>&1 || { echo "ERROR: cannot reach the Docker daemon as $$(id -un). Add this user to the docker group."; exit 1; }

# Standard fleet targets: every repository exposes setup/build/test/lint.

.PHONY: lint
lint:
	@echo "Zion-Instrumentation: not applicable: this repository has no lint step."

# Standard fleet target: run the same stages as .basecamp.yml locally.
.PHONY: ci
ci: ## Run the Basecamp pipeline stages locally (setup, build, test, lint)
	@./bootstrap.sh
