# The short way into the build on Linux. The build itself is CMake's: CMakeLists.txt lists every
# source, flag and shader, for Linux and for Windows alike, and nothing here repeats it. `make`
# configures work/cmake and builds everything into work/; `make test` runs the checks, whose list
# is src/tools/run_tests.py's. Options go through to the configure:
#
#   NR_IMAGE_ARCH=-march=...  the host passes' CPU floor (default x86-64-v3; a release keeps it)
#   LAYER32=0|1               the 32-bit layer left out, or required (default: where it builds)
#   CMAKE_ARGS='...'          anything else, e.g. -DNR_BUILD_LAYER=OFF
BUILD := work/cmake
JOBS ?= $(shell nproc 2>/dev/null || echo 4)
CONFIGURE_ARGS := $(if $(NR_IMAGE_ARCH),-DNR_IMAGE_ARCH="$(NR_IMAGE_ARCH)") \
                  $(if $(filter 0,$(LAYER32)),-DNR_BUILD_LAYER32=OFF) \
                  $(if $(filter 1,$(LAYER32)),-DNR_BUILD_LAYER32=ON) $(CMAKE_ARGS)

all:
	cmake -S . -B $(BUILD) $(CONFIGURE_ARGS)
	cmake --build $(BUILD) --parallel $(JOBS)

# Parts of it, for the tools that need one piece: the layer (src/layer/nr-photo), the 32-bit one,
# and the GPU report with its two shaders (the Arc A-series template). Quiet but for what goes
# wrong, which compilers and CMake write to stderr.
layer layer32 probe: %:
	cmake -S . -B $(BUILD) $(CONFIGURE_ARGS) >/dev/null
	cmake --build $(BUILD) --parallel $(JOBS) --target $(TARGETS_$@) >/dev/null
TARGETS_layer := nr_layer
TARGETS_layer32 := nr_layer32
TARGETS_probe := coopmat_probe shaders

# Every check once. src/tools/run_tests.py holds the list and each check's kind: the ones that
# open no device run in a pool beside the GPU's queue, which keeps one process on the device at
# a time. TEST_ARGS passes options through (--serial for one at a time in the list's order,
# -k TEXT for some checks only, --list for the kinds, --verbose for every check's output in the
# terminal). The terminal gets a line a check and the end of a failing one's output; the whole
# logs and the times are in work/test-logs and work/test-times.json.
test: all
	python3 tests/run_tests.py $(TEST_ARGS)

# The second memory mode changes only what opens the device: XMX_STAGING=1 make test-gpu runs
# those checks, and leaves out the ones the mode cannot reach.
test-gpu: all
	python3 tests/run_tests.py --only gpu $(TEST_ARGS)

# Small GPU image checks can be run independently of the full matrix suite.
test-image: all
	python3 tests/engine/test_image_preprocess.py
	python3 tests/engine/test_image_compose.py
	python3 tests/engine/test_image_stats.py
	python3 tests/engine/test_image_history.py
	python3 tests/engine/test_image_pipeline.py --full-model

# Recorder, metadata and lifecycle contracts without a Vulkan device.
test-image-host:
	python3 tests/engine/test_image_preprocess.py --cpu-only
	python3 tests/engine/test_image_compose.py --host-only
	python3 tests/engine/test_image_stats.py --host-only
	python3 tests/engine/test_image_history.py --host-only
	python3 tests/engine/test_image_pipeline.py --host-only

# Focused checks for the FFN schedule, including a complete frame with both variants.
# Repeat with XMX_STAGING=1 to cover device buffers without host mappings.
test-ffn: all
	python3 tests/engine/test_ffn_batch.py --gpu
	python3 tests/engine/test_frame_execution.py

# The 32-bit layer through the loader, as a 32-bit game under Proton finds it.
test-proton: all
	python3 tests/layer/test_launcher.py
	python3 src/layer/prepare_layer.py work/layer-check
	VK_LAYER_PATH=$(CURDIR)/work/layer-check ENABLE_NR_LAYER=1 work/test_layer_loader
	VK_LAYER_PATH=$(CURDIR)/work/layer-check ENABLE_NR_LAYER=1 work/test_layer_loader32

bench: all
	python3 tools/bench/half_probe.py
	python3 tools/bench/split_cost.py

# Everything the tracked tree must not contain, and — slower — everything the history
# must not either. `make test` runs the first; run the second before publishing.
publish-check:
	python3 tests/checks/publish_check.py --history

.PHONY: all layer layer32 probe test test-gpu test-image test-image-host test-ffn test-proton \
        bench publish-check
