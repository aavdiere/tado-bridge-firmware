BINARY			?= tado-bridge
DEVICE			?= STM32F411CE
BUILD_TYPE 		?= Release
BUILD_DIR		?= build
FIRMWARE		?= $(BUILD_DIR)/$(BINARY).elf
# The bootloader (#24), built with the application by the same CMake run.
BOOTLOADER		:= $(BUILD_DIR)/$(BINARY)-boot.elf
# Radio transmitter (cmake/CMakeLists.txt, owner decision 2026-11-17):
# 1 builds it in (test channel only), 0 a receive-only image.
RADIO_TX_ALLOWED	?= 1
ifeq ($(filter 0 1,$(RADIO_TX_ALLOWED)),)
$(error RADIO_TX_ALLOWED must be 0 or 1, not '$(RADIO_TX_ALLOWED)')
endif
# Network channel (stage P7.1, cmake/CMakeLists.txt, src/txgate.h): the one
# channel the image transmits on, default 16. Channel 26, the protected
# channel of the owner's stock network, needs RADIO_ALLOW_CH26=1 as well
# (CLAUDE.md hard rule and its P7.1 exception), so that no one-word slip
# builds a channel-26 image.
RADIO_NET_CHANNEL	?= 16
RADIO_ALLOW_CH26	?= 0
ifeq ($(filter 0 1,$(RADIO_ALLOW_CH26)),)
$(error RADIO_ALLOW_CH26 must be 0 or 1, not '$(RADIO_ALLOW_CH26)')
endif
ifeq ($(RADIO_NET_CHANNEL),26)
ifneq ($(RADIO_ALLOW_CH26),1)
$(error RADIO_NET_CHANNEL=26 is the protected channel, the owner's stock tado network (CLAUDE.md hard rule). A stage P7.1 channel-26 image needs RADIO_ALLOW_CH26=1 as well, and the P7.1 gates before it is flashed (docs/bench-radio.md "P7.1 channel 26, plan"))
endif
else ifeq ($(RADIO_ALLOW_CH26),1)
$(error RADIO_ALLOW_CH26=1 is for RADIO_NET_CHANNEL=26 only, not '$(RADIO_NET_CHANNEL)')
endif
# Radio access mode (stage S4, #80; src/psa.h, cmake/CMakeLists.txt): 1
# polite spectrum access, 0 the 1 % duty cycle. On by default (owner
# decision 2026-12-16, #87), except in a channel-26 build, whose default is
# 0: the protected channel's rules do not change, and an explicit
# RADIO_PSA=1 with channel 26 is refused below.
RADIO_PSA		?= $(if $(filter 26,$(RADIO_NET_CHANNEL)),0,1)
ifeq ($(filter 0 1,$(RADIO_PSA)),)
$(error RADIO_PSA must be 0 or 1, not '$(RADIO_PSA)')
endif
ifeq ($(RADIO_PSA)-$(RADIO_NET_CHANNEL),1-26)
$(error RADIO_PSA=1 is not for a channel-26 build: the protected channel's rules do not change (CLAUDE.md hard rules))
endif
# Frame Pending follow-ups (#76, S3-5; src/csl.h, cmake/CMakeLists.txt):
# 1 sends a device's next queued frame right after its Enhanced ACK to a
# frame with Frame Pending, without a train; 0 sends every frame behind a
# train. On by default (owner decision 2026-12-19, #76), except in a
# channel-26 build, whose default is 0: the protected channel's behaviour
# does not change, and an explicit RADIO_FP_COALESCE=1 with channel 26 is
# refused below, as RADIO_PSA.
RADIO_FP_COALESCE	?= $(if $(filter 26,$(RADIO_NET_CHANNEL)),0,1)
ifeq ($(filter 0 1,$(RADIO_FP_COALESCE)),)
$(error RADIO_FP_COALESCE must be 0 or 1, not '$(RADIO_FP_COALESCE)')
endif
ifeq ($(RADIO_FP_COALESCE)-$(RADIO_NET_CHANNEL),1-26)
$(error RADIO_FP_COALESCE=1 is not for a channel-26 build: the protected channel's behaviour does not change (CLAUDE.md hard rules))
endif
# The image descriptor's fw_version (#24, cmake/CMakeLists.txt FW_VERSION).
FW_VERSION		?= 0
# Server mode (P8.1 stage 1, #45; cmake/CMakeLists.txt SERVER_MODE): tanoclo
# (default) or tado, tado's cloud directly, which needs tado's root CA from
# the owner's P0 backup, outside git: SERVER_CA_PEM=<path>. SERVER_CA_PEM,
# when given, wins over config/local.cmake in either mode.
SERVER_MODE		?= tanoclo
SERVER_CA_PEM	?=
ifeq ($(filter tanoclo tado,$(SERVER_MODE)),)
$(error SERVER_MODE must be tanoclo or tado, not '$(SERVER_MODE)')
endif
# A leading ~/ is the home directory, also from shells that leave it as it
# is in VAR=~/... (fish). The stamp below holds the mode and a tag of the
# certificate path.
CA_PATH			:= $(if $(SERVER_CA_PEM),$(abspath $(patsubst ~/%,$(HOME)/%,$(SERVER_CA_PEM))))
CA_TAG			:= $(if $(CA_PATH),-ca$(shell printf '%s' '$(CA_PATH)' | sha256sum | cut -c1-8))

DEVICE_LC		:= $(shell echo $(DEVICE) | tr '[:upper:]' '[:lower:]')
FAMILY			:= $(shell echo $(DEVICE_LC) | cut -c1-7)
FAMILY_CMAKE	:= cmake/$(FAMILY).cmake
LINKER_SCRIPT	:= cmake/$(DEVICE_LC).ld
DEVICE_STAMP	:= $(BUILD_DIR)/.device-$(DEVICE_LC)-$(BUILD_TYPE)-tx$(RADIO_TX_ALLOWED)-ch$(RADIO_NET_CHANNEL)-psa$(RADIO_PSA)-fp$(RADIO_FP_COALESCE)-v$(FW_VERSION)-$(SERVER_MODE)$(CA_TAG)
OPENCM3_LIB		:= vendor/libopencm3/lib/libopencm3_$(FAMILY).a

.PHONY: all format build cmake clean flash rtt size test identity-tool server-tool

all: build
build: $(FIRMWARE)

SRCS := $(shell find src -name '*.[ch]' -or -name '*.[ch]pp')
format: $(addsuffix .format, $(SRCS))

%.format: %
	clang-format -i $<

# libopencm3 must be built once (git submodule update --init first)
$(OPENCM3_LIB):
	$(MAKE) -C vendor/libopencm3 TARGETS=stm32/f4 -j8

.PHONY: $(FIRMWARE)
$(FIRMWARE): cmake $(OPENCM3_LIB)
	$(MAKE) -C $(BUILD_DIR) -j8 --no-print-directory

cmake: $(BUILD_DIR)/Makefile

$(BUILD_DIR)/Makefile: cmake/CMakeLists.txt $(FAMILY_CMAKE) $(LINKER_SCRIPT) cmake/toolchain-arm-none-eabi.cmake $(DEVICE_STAMP)
	cmake -G "Unix Makefiles" -B$(BUILD_DIR) -DBINARY=$(BINARY) \
		-DDEVICE=$(DEVICE) -DCMAKE_BUILD_TYPE=$(BUILD_TYPE) \
		-DRADIO_TX_ALLOWED=$(RADIO_TX_ALLOWED) -DFW_VERSION=$(FW_VERSION) \
		-DRADIO_NET_CHANNEL=$(RADIO_NET_CHANNEL) -DRADIO_ALLOW_CH26=$(RADIO_ALLOW_CH26) \
		-DRADIO_PSA=$(RADIO_PSA) -DRADIO_FP_COALESCE=$(RADIO_FP_COALESCE) \
		-DSERVER_MODE=$(SERVER_MODE) \
		$(if $(CA_PATH),-DSERVER_CA_PEM=$(CA_PATH),-USERVER_CA_PEM) cmake/

# Start from a clean build directory whenever DEVICE, BUILD_TYPE,
# RADIO_TX_ALLOWED, RADIO_NET_CHANNEL, RADIO_PSA, RADIO_FP_COALESCE, FW_VERSION, SERVER_MODE or
# SERVER_CA_PEM changes, so a cached value can never pick the variant
# (RADIO_ALLOW_CH26 follows from the channel, above)
$(DEVICE_STAMP):
	rm -rf $(BUILD_DIR)
	mkdir -p $(BUILD_DIR)
	touch $@

$(FAMILY_CMAKE) $(LINKER_SCRIPT):
	$(error $@ not found for DEVICE=$(DEVICE))

clean:
	rm -rf $(BUILD_DIR)

# Host-side unit tests of the protocol modules (tests/host, plain gcc).
# RADIO_PSA=0 runs them as a 1 % duty cycle build compiles the sources,
# RADIO_FP_COALESCE=0 as a build without Frame Pending follow-ups (own
# output directory each; the defaults are RADIO_PSA=1, RADIO_FP_COALESCE=1).
test:
	$(MAKE) -C tests/host --no-print-directory RADIO_PSA=$(RADIO_PSA) \
		RADIO_FP_COALESCE=$(RADIO_FP_COALESCE)

# Host tool that builds the identity record (#21): tools/identity/provision.sh.
identity-tool:
	$(MAKE) -C tools/identity --no-print-directory

# Host tool that builds the server record (#93): tools/server/provision.sh.
server-tool:
	$(MAKE) -C tools/server --no-print-directory

size: $(FIRMWARE)
	arm-none-eabi-size $(BOOTLOADER) $(FIRMWARE)

# OpenOCD only: the IB01 test points carry no NRST, so never use
# --connect-under-reset or st-flash. Bootloader and application together
# (#24): the pair always matches.
flash: $(FIRMWARE)
	tools/flash.sh $(BOOTLOADER) $(FIRMWARE)

rtt:
	tools/rtt.sh
