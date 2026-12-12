SHELL := /bin/bash
.DELETE_ON_ERROR:

ROOT := $(CURDIR)
PALM_TOOLCHAIN_ROOT ?= ../palm-toolchain
PALM_TLS_ROOT ?= ../palm-tls
PALM_TLS_REV := $(shell cat $(ROOT)/palm-tls.rev)
TOOLCHAIN_ROOT := $(abspath $(PALM_TOOLCHAIN_ROOT))
PREFIX := $(if $(PALM_TOOLCHAIN_PREFIX),$(PALM_TOOLCHAIN_PREFIX),$(TOOLCHAIN_ROOT)/.toolchain/prefix)
SDK := $(PREFIX)/palmdev/sdk/include
CC := $(PREFIX)/bin/m68k-none-elf-gcc
OBJCOPY := $(PREFIX)/bin/m68k-none-elf-objcopy
SIZE := $(PREFIX)/bin/m68k-none-elf-size
PILRC := $(PREFIX)/bin/pilrc
BUILD_PRC := $(PREFIX)/bin/build-prc
ARM_PREFIX := $(PREFIX)/bin/arm-none-eabi-

APP_NAME := PalmSyncthing
APP_ID := PalmSyncthing
APP_CREATOR := PSyn
APP_TYPE := appl
ifeq ($(BENCHMARK),1)
BUILD_DIR ?= $(ROOT)/build/benchmark
else ifeq ($(EMULATOR_TEST),1)
BUILD_DIR ?= $(ROOT)/build/emulator
else
BUILD_DIR ?= $(ROOT)/build
endif
ELF := $(BUILD_DIR)/code0001.68k.elf
CODE := $(BUILD_DIR)/code0001.bin
RESOURCES := $(BUILD_DIR)/$(APP_ID).ro
PRC := $(BUILD_DIR)/$(APP_ID).prc
APP_RESOURCE := resources/app.rcp
ICON_DIR := $(BUILD_DIR)/icons
ICON_STAMP := $(ICON_DIR)/stamp
OBJECTS := $(addprefix $(BUILD_DIR)/,main.o startup.o job.o manifest_compact.o)
BEP_OBJECTS := $(addprefix $(BUILD_DIR)/,bep.o discovery.o peer_address.o device_id.o dashboard.o sync_activity.o sd_picker.o)
STORAGE_OBJECTS := $(addprefix $(BUILD_DIR)/,storage.o retention.o sha256.o sha256_palm.o manifest.o)
SEGMENTS := $(addprefix $(BUILD_DIR)/,bep-segment.bin storage-segment.bin)
DEPS := $(OBJECTS:.o=.d) $(BEP_OBJECTS:.o=.d) $(STORAGE_OBJECTS:.o=.d)

SDK_INCLUDES := -isystem$(SDK) -isystem$(SDK)/Core \
	-isystem$(SDK)/Core/Hardware -isystem$(SDK)/Core/System \
	-isystem$(SDK)/Core/UI -isystem$(SDK)/Dynamic \
	-isystem$(SDK)/Libraries -isystem$(SDK)/Extensions/ExpansionMgr
ABI_FLAGS := -Wno-multichar -m68000 -mno-align-int -mpcrel -fpic \
	-fshort-enums -mshort
CFLAGS := $(ABI_FLAGS) -std=gnu17 -Os -Wall -Wextra -Wno-unused-parameter \
	-Wno-old-style-declaration -fno-merge-constants -MMD -MP -ffunction-sections -fdata-sections \
	-I$(ROOT)/resources -I$(PALM_TLS_ROOT)/library/include $(SDK_INCLUDES)
ifeq ($(EMULATOR_TEST),1)
CFLAGS += -DPALMSYNCTHING_EMULATOR_TEST
endif
ifeq ($(BENCHMARK),1)
ifneq ($(EMULATOR_TEST),1)
$(error BENCHMARK=1 requires EMULATOR_TEST=1)
endif
CFLAGS += -DPALMSYNCTHING_BENCHMARK
endif
LDFLAGS := $(ABI_FLAGS) -Os -nostartfiles -Wl,--gc-sections \
	-Wl,-T,$(ROOT)/linker.lkr -Wl,-Map,$(BUILD_DIR)/$(APP_ID).map

.PHONY: all test host-test storage-probe check-palm-tls fetch-palm-tls clean

all: $(PRC)

$(BUILD_DIR):
	@mkdir -p $@

check-palm-tls:
	@test "$$(git -C "$(PALM_TLS_ROOT)" rev-parse HEAD 2>/dev/null)" = "$(PALM_TLS_REV)" || { \
		echo "Check out https://github.com/palmsnipe/palm-tls at $(PALM_TLS_REV) in PALM_TLS_ROOT ($(PALM_TLS_ROOT))."; exit 1; }
	@git -C "$(PALM_TLS_ROOT)" diff --quiet "$(PALM_TLS_REV)" -- library/include apps/pen-probe/raw-pen.S || { \
		echo "PalmTLS build inputs differ from the pinned source in $(PALM_TLS_ROOT)."; exit 1; }

fetch-palm-tls:
	@python3 tools/fetch_palm_tls.py

# Keep the main code resource small enough for HotSync.
$(BUILD_DIR)/main.o: CFLAGS += -fno-inline-small-functions -fno-guess-branch-probability \
	-fno-reorder-blocks -fno-thread-jumps -fno-optimize-sibling-calls
$(BUILD_DIR)/main.o $(BUILD_DIR)/job.o: CFLAGS += -fno-tree-forwprop
$(BUILD_DIR)/job.o $(BUILD_DIR)/storage.o: CFLAGS += -fno-optimize-sibling-calls
$(BUILD_DIR)/job.o: CFLAGS += -fno-tree-dce
$(BUILD_DIR)/storage.o: CFLAGS += -fno-guess-branch-probability -fno-tree-tail-merge
$(BUILD_DIR)/manifest.o: CFLAGS += -fno-reorder-blocks
$(BUILD_DIR)/%.o: src/%.c resources/resource.h Makefile palm-tls.rev | $(BUILD_DIR) check-palm-tls
	@test -x "$(CC)" || { echo "Missing Palm compiler; run 'make bootstrap' from $(TOOLCHAIN_ROOT)" >&2; exit 1; }
	$(CC) $(CFLAGS) -c $< -o $@

# The QR encoder is vendored from Project Nayuki, version 1.8.0 (MIT).
QR_CFLAGS := -march=armv4t -marm -Os -ffreestanding -fno-builtin -fpic \
	-fno-unwind-tables -fno-asynchronous-unwind-tables -ffunction-sections \
	-fdata-sections -DNDEBUG -DPALMSYNCTHING_QR_ARM
$(BUILD_DIR)/qr-encoder.o: src/vendor/qrcodegen/qrcodegen.c src/vendor/qrcodegen/qrcodegen.h src/vendor/qrcodegen/arm_compat.h Makefile | $(BUILD_DIR)
	$(ARM_PREFIX)gcc $(QR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/qr-armlet.o: src/qr_armlet.c src/qr_armlet.h src/vendor/qrcodegen/qrcodegen.h Makefile | $(BUILD_DIR)
	$(ARM_PREFIX)gcc $(QR_CFLAGS) -c $< -o $@

$(BUILD_DIR)/qr-armlet.elf: $(BUILD_DIR)/qr-armlet.o $(BUILD_DIR)/qr-encoder.o qr-armlet.lkr
	$(ARM_PREFIX)gcc -march=armv4t -marm -nostdlib -Wl,--gc-sections,--orphan-handling=error \
		-T qr-armlet.lkr \
		-o $@ $(filter %.o,$^) -lgcc

$(BUILD_DIR)/qr-armlet.bin: $(BUILD_DIR)/qr-armlet.elf
	$(ARM_PREFIX)objcopy -O binary -j .text $< $@

$(ELF): $(OBJECTS) linker.lkr
	$(CC) -o $@.stage1 $(LDFLAGS) -Wl,--emit-relocs $(OBJECTS)
	node $(TOOLCHAIN_ROOT)/tools/generate-m68k-relocs.mjs \
		$@.stage1 $(BUILD_DIR)/reloc_offsets.s $(PREFIX)/bin/m68k-none-elf-readelf
	$(CC) $(ABI_FLAGS) -c $(BUILD_DIR)/reloc_offsets.s -o $(BUILD_DIR)/reloc_offsets.o
	$(CC) -o $@ $(LDFLAGS) -Wl,--emit-relocs $(OBJECTS) $(BUILD_DIR)/reloc_offsets.o
	rm -f $@.stage1

$(CODE): $(ELF)
	$(OBJCOPY) -O binary $< $@ -j .vec -j .text

$(BUILD_DIR)/%_vectors.o: src/segment_vectors.S src/%_vectors.inc Makefile | $(BUILD_DIR)
	$(CC) $(ABI_FLAGS) -DVECTORS='"$*_vectors.inc"' -c $< -o $@

$(BUILD_DIR)/bep-segment.elf: $(BUILD_DIR)/bep_vectors.o $(BEP_OBJECTS)
$(BUILD_DIR)/storage-segment.elf: $(BUILD_DIR)/storage_vectors.o $(STORAGE_OBJECTS)
$(BUILD_DIR)/bep-segment.elf $(BUILD_DIR)/storage-segment.elf: segment.lkr tools/check-segment-relocs.mjs
	$(CC) $(ABI_FLAGS) -nostartfiles -Wl,--gc-sections,--emit-relocs -T segment.lkr \
		-o $@ $(filter %.o,$^) -lgcc
	node tools/check-segment-relocs.mjs $@ $(PREFIX)/bin/m68k-none-elf-readelf

$(BUILD_DIR)/%-segment.bin: $(BUILD_DIR)/%-segment.elf
	$(OBJCOPY) -O binary $< $@ -j .text

$(BUILD_DIR)/sha256-armlet.o: src/sha256.c src/sha256.h Makefile | $(BUILD_DIR)
	$(ARM_PREFIX)gcc -march=armv4t -marm -O3 -ffreestanding -fno-builtin \
		-fpic -fno-unwind-tables -fno-asynchronous-unwind-tables \
		-Wall -Wextra -Werror -DPALMSYNCTHING_SHA256_ARMLET -c $< -o $@

$(BUILD_DIR)/sha256-arm.o: src/sha256_arm.S Makefile | $(BUILD_DIR)
	$(ARM_PREFIX)gcc -march=armv4t -marm -c $< -o $@

$(BUILD_DIR)/sha256-armlet.elf: $(BUILD_DIR)/sha256-armlet.o $(BUILD_DIR)/sha256-arm.o sha256-armlet.lkr
	$(ARM_PREFIX)ld --orphan-handling=error -T sha256-armlet.lkr -o $@ $(filter %.o,$^)

$(BUILD_DIR)/sha256-armlet.bin: $(BUILD_DIR)/sha256-armlet.elf
	$(ARM_PREFIX)objcopy -O binary -j .text $< $@

$(BUILD_DIR)/raw-pen.o: $(PALM_TLS_ROOT)/apps/pen-probe/raw-pen.S Makefile palm-tls.rev | $(BUILD_DIR) check-palm-tls
	$(ARM_PREFIX)as -march=armv5te $< -o $@

$(BUILD_DIR)/raw-pen.bin: $(BUILD_DIR)/raw-pen.o
	$(ARM_PREFIX)objcopy -O binary -j .text $< $@

$(ICON_STAMP): tools/make_launcher_icons.py | $(BUILD_DIR)
	mkdir -p $(ICON_DIR)
	python3 $< $(ICON_DIR)
	touch $@

$(RESOURCES): $(CODE) $(BUILD_DIR)/sha256-armlet.bin $(BUILD_DIR)/raw-pen.bin $(BUILD_DIR)/qr-armlet.bin $(SEGMENTS) $(ICON_STAMP) $(APP_RESOURCE) resources/resource.h resources/github-mark-1x.bmp resources/github-mark-2x.bmp
	cd $(BUILD_DIR) && $(PILRC) -ro -o $@ -creator $(APP_CREATOR) \
		-type $(APP_TYPE) -name '$(APP_NAME)' -I $(ROOT)/resources \
		$(ROOT)/$(APP_RESOURCE)

$(PRC): $(RESOURCES)
	$(BUILD_PRC) --no-check -o $@ -n '$(APP_NAME)' -c $(APP_CREATOR) \
		-t $(APP_TYPE) $(RESOURCES)
	$(SIZE) $(ELF)
	@echo "Built $@"

test: $(PRC) host-test
	node $(TOOLCHAIN_ROOT)/tools/validate-prc.mjs \
		$(PRC) '$(APP_NAME)' $(APP_TYPE) $(APP_CREATOR)
	node tools/check-segments.mjs $(PRC)

# An initialized E2 session and the emulator-only PalmTLS build are inputs.
EMU_TEST_BUILD := $(ROOT)/build/emulator-integration
STYLUS_TEST_BUILD := $(ROOT)/build/stylus-production
CP_UARM ?= ../cloudpilot-emu/src/uarm/cp-uarm
SYNCTHING ?= syncthing
EMU_SYNC_ARGS ?=
EMU_TLS_PRC ?= $(PALM_TLS_ROOT)/library/build/insecure-test-random/palm/PalmTLSArm-TLS13.prc
.PHONY: test-emulator test-stylus-pairing check-e2-session
check-e2-session:
	@test -n "$(E2_SESSION)" && test -f "$(E2_SESSION)" || { \
		echo "Set E2_SESSION to an initialized, unpaired Tungsten E2 session."; exit 1; }
test-emulator: check-e2-session
	@test -f "$(EMU_TLS_PRC)" || { \
		echo "Set EMU_TLS_PRC to the test-random ARM TLS 1.3 PalmTLS PRC."; exit 1; }
	$(MAKE) EMULATOR_TEST=1 BENCHMARK=0 BUILD_DIR="$(EMU_TEST_BUILD)" test
	PYTHONDONTWRITEBYTECODE=1 python3 tools/emulator_test.py --emulator "$(CP_UARM)" \
		--syncthing "$(SYNCTHING)" --session "$(E2_SESSION)" \
		--prc "$(EMU_TEST_BUILD)/PalmSyncthing.prc" --library "$(EMU_TLS_PRC)" $(EMU_SYNC_ARGS)

test-stylus-pairing: check-e2-session
	$(MAKE) EMULATOR_TEST=0 BENCHMARK=0 BUILD_DIR="$(STYLUS_TEST_BUILD)" test
	@tls_prc="$$(python3 tools/fetch_palm_tls.py --print-path $(if $(STYLUS_TLS_PRC),"$(STYLUS_TLS_PRC)"))" && \
	PYTHONDONTWRITEBYTECODE=1 python3 tools/emulator_test.py --stylus --reuse-stylus-seed --emulator "$(CP_UARM)" \
		--syncthing "$(SYNCTHING)" --session "$(E2_SESSION)" \
		--prc "$(STYLUS_TEST_BUILD)/PalmSyncthing.prc" --library "$$tls_prc"

# Exercise the packaged ARM code directly. The selected Python needs Unicorn.
PYTHON ?= python3
.PHONY: test-arm-sha256
test-arm-sha256: $(BUILD_DIR)/sha256-armlet.bin
	$(PYTHON) tests/test_sha256_arm.py $<

HOST_CC ?= cc
host-test: $(BUILD_DIR)/test_bep $(BUILD_DIR)/test_scan_cache $(BUILD_DIR)/test_device_id $(BUILD_DIR)/test_sha256 \
	$(BUILD_DIR)/test_discovery
	$(BUILD_DIR)/test_bep
	$(BUILD_DIR)/test_scan_cache
	$(BUILD_DIR)/test_device_id
	$(BUILD_DIR)/test_sha256
	$(BUILD_DIR)/test_discovery

$(BUILD_DIR)/test_discovery: tests/test_discovery.c src/discovery.c src/discovery.h src/peer_address.c src/peer_address.h | $(BUILD_DIR)
	$(HOST_CC) -std=c17 -Wall -Wextra -Werror -Isrc $(filter %.c,$^) -o $@

$(BUILD_DIR)/test_bep: tests/test_bep.c src/bep.c src/bep.h | $(BUILD_DIR)
	$(HOST_CC) -std=c17 -Wall -Wextra -Werror -Isrc tests/test_bep.c src/bep.c -o $@

$(BUILD_DIR)/test_scan_cache: tests/test_scan_cache.c src/scan_cache.h | $(BUILD_DIR)
	$(HOST_CC) -std=c17 -Wall -Wextra -Werror -Isrc tests/test_scan_cache.c -o $@

$(BUILD_DIR)/test_device_id: tests/test_device_id.c src/device_id.c src/device_id.h | $(BUILD_DIR)
	$(HOST_CC) -std=c17 -Wall -Wextra -Werror -Isrc tests/test_device_id.c src/device_id.c -o $@

$(BUILD_DIR)/test_sha256: tests/test_sha256.c src/sha256.c src/sha256.h | $(BUILD_DIR)
	$(HOST_CC) -std=c17 -Wall -Wextra -Werror -Isrc tests/test_sha256.c src/sha256.c -o $@

storage-probe:
	$(MAKE) BUILD_DIR="$(ROOT)/build/storage-probe" APP_NAME=StorageProbe \
		APP_ID=StorageProbe APP_CREATOR=PsPb APP_RESOURCE=tests/storage_probe.rcp SEGMENTS= \
		OBJECTS="$(addprefix $(ROOT)/build/storage-probe/,storage_probe.o startup.o retention.o sha256.o sha256_palm.o)"

$(BUILD_DIR)/storage_probe.o: tests/storage_probe.c tests/patch_probe.inc tests/sha256_probe.inc \
		tests/manifest_probe.inc tests/metadata_probe.inc src/manifest_compact.c src/manifest_compact.h \
		src/manifest_format.h src/storage.c src/storage_compact.inc src/storage_patch.inc \
		src/storage.h src/manifest.c src/manifest.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(BUILD_DIR)

-include $(DEPS)
