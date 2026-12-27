# Host-side unit tests for the hardware-independent protocol modules (#17).
# Plain gcc on the build machine; run with `make test` from the repository
# root or `make -C tests/host`. The vectors in vectors_freedo.h come from
# freedo's Go code (gen-vectors.sh).
CC      ?= gcc
ROOT    := ../..
SRC     := $(ROOT)/src
MBEDTLS := $(ROOT)/vendor/mbedtls
# The radio access mode (cmake option RADIO_PSA, src/psa.h): every program
# is compiled with RADIO_PSA from the command line (default 1, polite
# spectrum access, owner decision 2026-12-16, #87; `make test RADIO_PSA=0`
# from the repository root runs them all as a 1 % duty cycle build), in its
# own output directory. The channel-26 programs are always built with 0.
RADIO_PSA ?= 1
# Frame Pending follow-ups (cmake option RADIO_FP_COALESCE, #76, src/csl.h):
# every program is compiled with it (default 1, as the firmware, owner
# decision 2026-12-19; `make test RADIO_FP_COALESCE=0` from the repository
# root runs them all without), in its own output directory; the
# test_<name>_fp programs always with 1, the test_<name>_nofp programs always
# with 0, so that `make test` covers both. Channel-26 programs always 0.
RADIO_FP_COALESCE ?= 1
OUT     := $(ROOT)/build/host-tests$(if $(filter 1,$(RADIO_PSA)),-psa)$(if $(filter 0,$(RADIO_FP_COALESCE)),-nofp)

CFLAGS := -std=c11 -O1 -g -Wall -Wextra -Werror -Wundef -Wshadow -Wconversion \
          -Wno-sign-conversion -fsanitize=address,undefined -fno-sanitize-recover=all \
          -I$(SRC) -I$(SRC)/boot -I. -I$(MBEDTLS)/include \
          -DMBEDTLS_CONFIG_FILE='"mbedtls_host_config.h"'
# mbedTLS is third-party code: built without our warning set.
MBEDTLS_CFLAGS := -std=c11 -O1 -g -fsanitize=address,undefined -I. -I$(MBEDTLS)/include \
          -DMBEDTLS_CONFIG_FILE='"mbedtls_host_config.h"'

AES_OBJS := $(OUT)/aes.o $(OUT)/platform_util.o $(OUT)/sha256.o

TESTS := test_mac test_lowpan test_txgate test_csl test_relay test_link \
         test_airtime test_cc110l test_cc110l_off test_store test_identity test_pair test_coap \
         test_mx25r test_button test_pair_led test_boot test_fwupd test_handoff test_pair_remote \
         test_freqoff test_pair_found test_txgate_ch26 test_cc110l_ch26 test_store_ch26 \
         test_relay_ch26 test_session_req test_ws_ping test_report test_etag test_config_get \
         test_cloud_guard test_members test_members_tado test_zone test_extui test_devlist \
         test_uplink_hold test_link_ch26 test_minute_slots test_log_fmt test_anchor_err test_csl_guard test_csl_steer test_txkind \
         test_icmp6 test_cca test_csl_psa test_cc110l_psa test_airtime_psa test_link_psa \
         test_radio_csl test_radio_csl_psa test_csl_fp test_csl_fp_psa test_radio_csl_fp \
         test_cc110l_fp_psa test_csl_nofp test_csl_nofp_psa test_radio_csl_nofp \
         test_cc110l_nofp_psa test_server_rec

# Protocol modules each test links.
test_mac_SRCS := mac.c ccm.c
test_lowpan_SRCS := lowpan.c mac.c ccm.c
test_txgate_SRCS := txgate.c mac.c ccm.c
test_csl_SRCS := csl.c txgate.c mac.c ccm.c cca.c
test_relay_SRCS := relay.c msgq.c lowpan.c csl.c txgate.c mac.c ccm.c
test_link_SRCS := link.c icmp6.c txkind.c zone.c extui.c members.c pair.c pair_found.c pair_remote.c coap.c relay.c msgq.c lowpan.c csl.c txgate.c mac.c ccm.c
# The zone plane (#65): the decision whether a device's context-0 push gets
# the bridge's empty 2.04, the answer's bytes against freedo's
# BuildContextAck, and the log line.
test_zone_SRCS := zone.c lowpan.c coap.c
# z/extui (#65 step 2): the read and the write against freedo's builders,
# the decision whether to write, and the exchanges' bounds and retries.
test_extui_SRCS := extui.c lowpan.c coap.c
# Pairing window, beacon and d/pair (#19).
test_pair_SRCS := pair.c mac.c ccm.c
# CoAP codec, the bridge's answer to PUT d/config (refs #19) and to the
# control requests d/identify, d/info, d/reboot, d/rfkey (#59).
test_coap_SRCS := coap.c bridge_cmd.c
# The server's remote pairing trigger (#40): path, payload, outcomes,
# duplicates and the hand-over to the radio task.
test_pair_remote_SRCS := pair_remote.c coap.c
# The joiner report (#41): queue, request and answer bytes against
# tanoclo's codec, retransmission schedule.
test_pair_found_SRCS := pair_found.c pair_remote.c coap.c
# A joiner's uplinks held until its report's first copy has gone (#62
# review L-a, L-b): with the real report queue and a model of found_poll().
test_uplink_hold_SRCS := uplink_hold.c pair_found.c pair_remote.c coap.c
# The bridge's own requests (#15, #59): the stock login's auth/token with
# the credential, the login without one, GET time, byte for byte.
test_session_req_SRCS := session_req.c coap.c store.c
# The WebSocket keepalive (#59): a ping every 30 s on a fixed phase.
test_ws_ping_SRCS := ws_ping.c
# The bridge's own reports (#59): neighbors, act, err, fw/state, sen; bytes against
# tanoclo's codec, their schedule, Block1, retransmission.
test_report_SRCS := report.c config_get.c pair_found.c pair_remote.c coap.c
# GET d/<IB>/config (#59): request bytes and Block2 answers against tanoclo's
# codec, the edge cases of the transfer, the TLV text (log only), and its
# schedule among the own reports (ETag per answer code, the hourly timer).
test_config_get_SRCS := report.c config_get.c pair_found.c pair_remote.c coap.c
# What tado mode refuses from the cloud (#46): firmware paths as tanoclo's
# proxy filters them, certificate expiry.
test_cloud_guard_SRCS := cloud_guard.c coap.c
# The devices of our network and the downlink check (owner decision
# 2026-12-10, relay filter), in both server modes: test_members as the
# tanoclo (default) build compiles it, test_members_tado as the tado build
# does (with the firmware rule of cloud_guard.c).
test_members_SRCS := members.c coap.c
test_members_tado_MAIN := test_members.c
test_members_tado_SRCS := members.c cloud_guard.c coap.c
test_members_tado_MODE := 1
# Network record and counter log against a flash model with power cuts (#37).
test_store_SRCS := store.c
# Identity record (#21), as the provisioning tool writes it and the boot loads it.
test_identity_SRCS := store.c
# Server record (#93): host and CA checks, the record against a flash
# model with power cuts, bit flips and other data, as the provisioning
# tool writes it and the boot loads it.
test_server_rec_SRCS := store.c
# Config ETag record (#59): the record against a flash model with power
# cuts, and the hand-over from the net task to the radio task's writes.
test_etag_SRCS := etag.c store.c
# Device list record (#61): the record against a flash model with power
# cuts, failures and bit flips, and the module that keeps the list (its
# network binding, write policy and hand-over to the net task).
test_devlist_SRCS := devlist.c store.c
# Flash work while frames arrive (#22): the flash driver (included by the
# test program) and the store above it, against a simulated flash on SPI1
# and a simulated receiver with random traffic.
# Also the update's flash operations (#24, src/fwupd.c fwupd_op_run()) on the
# real driver under traffic, the driver's writable areas, the config ETag
# write (#59) and the device list's write and erase (#61) through the real
# port.
test_mx25r_SRCS := store.c store_port.c fwupd.c fwimg.c etag.c devlist.c
test_mx25r_DEPS := $(SRC)/mx25r.c
# Bootloader decisions and the image and boot-state formats (#24), against
# models of the external and internal flash with power cuts.
test_boot_SRCS := store.c fwimg.c boot/bootctl.c
# The application's side of an update (#24): receive, save, PENDING, confirm,
# with the real formats and bootloader decisions on the same flash models.
# With tools/update/upload.py: test_upload_tool.sh feeds the tool's frames through
# the session's parsers (coap.c) into fwupd.c.
test_fwupd_SRCS := fwupd.c store.c fwimg.c boot/bootctl.c coap.c
# The update task's hand-over of one operation to the radio task, with its
# time limit (#24 review M1), against a scripted runner and clock.
test_handoff_SRCS := handoff.c
# Debounce and long press of the buttons (factory reset, pair).
test_button_SRCS := button.c
# Pairing LED phase (#19).
test_pair_led_SRCS := pair_led.c
# Frequency offset of our network's frames and the drift warning (#11).
test_freqoff_SRCS := freqoff.c
# The rolling one-hour airtime budget (src/airtime.h).
test_airtime_SRCS := airtime.c
# The radio driver's transmit functions against a simulated chip
# (cc110l_model.h). Both programs include src/cc110l.c themselves:
# test_cc110l as the default firmware builds it, transmitter on;
# test_cc110l_off as a receive-only build (RADIO_TX_ALLOWED=0) does.
test_cc110l_SRCS := txgate.c mac.c ccm.c airtime.c cca.c
test_cc110l_DEPS := $(SRC)/cc110l.c cc110l_model.h
test_cc110l_off_SRCS := txgate.c mac.c ccm.c airtime.c cca.c
test_cc110l_off_DEPS := $(SRC)/cc110l.c cc110l_model.h

# The firmware's transmitter switch (cmake option RADIO_TX_ALLOWED, default
# ON): every program and the sources it links are compiled with the value
# the variant it tests has, 1 unless test_<name>_TX says otherwise.
test_cc110l_off_TX := 0

# The server mode (cmake option SERVER_MODE, src/server_mode.h): every
# program is compiled as the tanoclo (default) build, SERVER_MODE_TADO=0,
# unless test_<name>_MODE says 1 (tado).

# The network channel (cmake option RADIO_NET_CHANNEL, default 16; stage
# P7.1, src/txgate.h): every program is compiled for channel 16 unless
# test_<name>_CH says otherwise. The _ch26 programs are the same test
# sources (test_<name>_MAIN) compiled as the channel-26 build with its
# opt-in RADIO_ALLOW_CH26=1 is; test_channel_build.sh checks that channel 26
# without the opt-in, and the opt-in without channel 26, do not build.
test_txgate_ch26_MAIN := test_txgate.c
test_txgate_ch26_SRCS := $(test_txgate_SRCS)
test_txgate_ch26_CH := 26
test_cc110l_ch26_MAIN := test_cc110l.c
test_cc110l_ch26_SRCS := $(test_cc110l_SRCS)
test_cc110l_ch26_DEPS := $(test_cc110l_DEPS)
test_cc110l_ch26_CH := 26
test_store_ch26_MAIN := test_store.c
test_store_ch26_SRCS := $(test_store_SRCS)
test_store_ch26_CH := 26
test_relay_ch26_MAIN := test_relay.c
test_relay_ch26_SRCS := $(test_relay_SRCS)
test_relay_ch26_CH := 26
# The link layer as a channel-26 build compiles it (#65): no z/extui
# request and no zone relay there; step 1's zone answer as before.
test_link_ch26_SRCS := $(test_link_SRCS)
test_link_ch26_CH := 26
# Polite spectrum access (stage S4, #78-#85, src/psa.h): the listen's
# verdict from RSSI samples against a pulsed carrier (src/cca.h), and the
# programs whose code differs by access mode once more as a RADIO_PSA=1
# build compiles them (test_<name>_PSA), so that `make test RADIO_PSA=0`
# covers both modes; `make test` (RADIO_PSA=1) runs every program in PSA mode.
test_cca_SRCS := cca.c
test_csl_psa_MAIN := test_csl.c
test_csl_psa_SRCS := $(test_csl_SRCS)
test_csl_psa_PSA := 1
test_cc110l_psa_MAIN := test_cc110l.c
test_cc110l_psa_SRCS := $(test_cc110l_SRCS)
test_cc110l_psa_DEPS := $(test_cc110l_DEPS)
test_cc110l_psa_PSA := 1
test_airtime_psa_MAIN := test_airtime.c
test_airtime_psa_SRCS := $(test_airtime_SRCS)
test_airtime_psa_PSA := 1
test_link_psa_MAIN := test_link.c
test_link_psa_SRCS := $(test_link_SRCS)
test_link_psa_PSA := 1
# The coordinator's port as the firmware builds it (#90): src/radio_csl.c
# with the coordinator, against a model of the driver (drv_model.h) and the
# stand-ins of shim/ for the kernel and libopencm3 headers it includes.
# Its C is built for the target without -Wconversion (cmake/CMakeLists.txt
# adds it for C++ only), so not here either: test_<name>_CFLAGS.
test_radio_csl_SRCS := radio_csl.c csl.c cca.c anchor_err.c txgate.c mac.c ccm.c
test_radio_csl_DEPS := shim/FreeRTOS.h shim/task.h shim/libopencm3/stm32/gpio.h
test_radio_csl_CFLAGS := -Ishim -Wno-conversion
test_radio_csl_psa_MAIN := test_radio_csl.c
test_radio_csl_psa_SRCS := $(test_radio_csl_SRCS)
test_radio_csl_psa_DEPS := $(test_radio_csl_DEPS)
test_radio_csl_psa_CFLAGS := $(test_radio_csl_CFLAGS)
test_radio_csl_psa_PSA := 1
# Frame Pending coalescing (#76, src/csl.h): the coordinator's tests once
# more as a RADIO_FP_COALESCE=1 build compiles them, in both access modes,
# and the port with it.
test_csl_fp_MAIN := test_csl.c
test_csl_fp_SRCS := $(test_csl_SRCS)
test_csl_fp_FP := 1
test_csl_fp_PSA := 0
test_csl_fp_psa_MAIN := test_csl.c
test_csl_fp_psa_SRCS := $(test_csl_SRCS)
test_csl_fp_psa_FP := 1
test_csl_fp_psa_PSA := 1
test_radio_csl_fp_MAIN := test_radio_csl.c
test_radio_csl_fp_SRCS := $(test_radio_csl_SRCS)
test_radio_csl_fp_DEPS := $(test_radio_csl_DEPS)
test_radio_csl_fp_CFLAGS := $(test_radio_csl_CFLAGS)
test_radio_csl_fp_FP := 1
# The driver with it, in a PSA build: the follow-up's dialogue reading
# (owner decision 2026-12-17, src/cc110l.h cc110l_tx_followup()).
test_cc110l_fp_psa_MAIN := test_cc110l.c
test_cc110l_fp_psa_SRCS := $(test_cc110l_SRCS)
test_cc110l_fp_psa_DEPS := $(test_cc110l_DEPS)
test_cc110l_fp_psa_PSA := 1
test_cc110l_fp_psa_FP := 1
# The same programs as a RADIO_FP_COALESCE=0 build compiles them (the
# default is 1 since 2026-12-19): every frame behind a train.
test_csl_nofp_MAIN := test_csl.c
test_csl_nofp_SRCS := $(test_csl_SRCS)
test_csl_nofp_FP := 0
test_csl_nofp_PSA := 0
test_csl_nofp_psa_MAIN := test_csl.c
test_csl_nofp_psa_SRCS := $(test_csl_SRCS)
test_csl_nofp_psa_FP := 0
test_csl_nofp_psa_PSA := 1
test_radio_csl_nofp_MAIN := test_radio_csl.c
test_radio_csl_nofp_SRCS := $(test_radio_csl_SRCS)
test_radio_csl_nofp_DEPS := $(test_radio_csl_DEPS)
test_radio_csl_nofp_CFLAGS := $(test_radio_csl_CFLAGS)
test_radio_csl_nofp_FP := 0
test_cc110l_nofp_psa_MAIN := test_cc110l.c
test_cc110l_nofp_psa_SRCS := $(test_cc110l_SRCS)
test_cc110l_nofp_psa_DEPS := $(test_cc110l_DEPS)
test_cc110l_nofp_psa_PSA := 1
test_cc110l_nofp_psa_FP := 0
# S2-1 (#68): the anchor error's minute summary and its lines.
test_anchor_err_SRCS := anchor_err.c
# S3-1 (#72): the short train's guard (header only).
# #91: the wake train's phase and the drift estimate (header only).
# S2-2 (#69): transmissions by kind and their lines.
test_txkind_SRCS := txkind.c
# Neighbor Advertisement and Echo Reply to a device (#88), and the check
# of a Router Solicitation for a unicast advertisement (#73).
test_icmp6_SRCS := icmp6.c lowpan.c
# A channel-26 build needs a pairing target, the one device it may send
# unicast to (src/txgate.h rule 6): the _ch26 programs get the stand-in
# provision.h of provision/peer/ (a made-up target), as the firmware gets
# the generated one. test_channel_build.sh checks the build without one.
CH26_PROVISION := provision/peer

.PHONY: all run
all: run

# The identity provisioning tool (#21), built as tools/identity/ builds it,
# run against made-up values by test_identity_tool.sh.
IDENTITY_TOOL := $(ROOT)/build/host-tools/identity
# The server record provisioning tool (#93), built as tools/server/ builds
# it, run against made-up values by test_server_tool.sh.
SERVER_TOOL := $(ROOT)/build/host-tools/server-record

# The SWD tools (tools/backup.sh, tools/restore.sh, tools/swd-read/):
# test_swd_stub.sh builds the SRAM stub three ways and checks its opcode,
# address and CRC rules on the host; test_restore_tcl.sh runs restore.tcl's
# phases against a simulated bridge in OpenOCD's Tcl (no adapter, no
# hardware); test_restore_tool.sh checks restore.sh's refusals before it
# touches a bridge, with a fake openocd; test_flash_tool.sh checks the
# OpenOCD commands tools/flash.sh builds for ELFs and release .bin files.
run: $(addprefix $(OUT)/,$(TESTS)) $(OUT)/test_tls_trust $(OUT)/test_net_rx identity-tool server-tool
	@fail=0; for t in $(addprefix $(OUT)/,$(TESTS)); do $$t || fail=1; done; \
	$(OUT)/test_net_rx || fail=1; \
	./test_tls_trust.sh $(OUT)/test_tls_trust $(OUT)/tls-trust || fail=1; \
	./test_identity_tool.sh $(IDENTITY_TOOL) $(OUT)/identity-tool || fail=1; \
	./test_server_tool.sh $(SERVER_TOOL) $(OUT)/server-tool || fail=1; \
	./test_swd_stub.sh $(OUT)/swd-stub || fail=1; \
	./test_restore_tcl.sh $(OUT)/restore-tcl || fail=1; \
	./test_restore_tool.sh $(OUT)/restore-tool || fail=1; \
	./test_flash_tool.sh $(OUT)/flash-tool || fail=1; \
	./test_upload_tool.sh $(OUT)/test_fwupd $(OUT)/upload-tool || fail=1; \
	./test_channel_build.sh $(OUT)/channel-build || fail=1; \
	./test_config_isolation.sh $(OUT)/config-isolation || fail=1; \
	./test_server_mode.sh $(OUT)/server-mode || fail=1; \
	if [ $$fail = 0 ]; then echo "host tests: all passed"; else echo "host tests: FAILED"; exit 1; fi

.PHONY: identity-tool server-tool
identity-tool:
	$(MAKE) -C $(ROOT)/tools/identity --no-print-directory
server-tool:
	$(MAKE) -C $(ROOT)/tools/server --no-print-directory

$(OUT):
	mkdir -p $@

$(OUT)/aes.o: $(MBEDTLS)/library/aes.c mbedtls_host_config.h | $(OUT)
	$(CC) $(MBEDTLS_CFLAGS) -c $< -o $@
$(OUT)/platform_util.o: $(MBEDTLS)/library/platform_util.c mbedtls_host_config.h | $(OUT)
	$(CC) $(MBEDTLS_CFLAGS) -c $< -o $@
$(OUT)/sha256.o: $(MBEDTLS)/library/sha256.c mbedtls_host_config.h | $(OUT)
	$(CC) $(MBEDTLS_CFLAGS) -c $< -o $@

# The firmware's TLS against a self-signed server certificate as its only
# trust anchor (docs/install.md steps 3 and 7): a handshake in memory with
# the client of src/tls.c on mbedTLS built with src/tado_mbedtls_config.h
# (mbedtls_tls_config.h adds the test's server). The mbedTLS files are the
# firmware's list, read from cmake/CMakeLists.txt, plus the TLS 1.2 server.
# test_tls_trust.sh makes the certificates and runs it.
TLS_MBEDTLS := $(shell sed -n '/^set(MBEDTLS_SRCS/,/^)/s|.*/library/\(.*\)\.c$$|\1|p' \
                 $(ROOT)/cmake/CMakeLists.txt) ssl_tls12_server
TLS_OBJS    := $(addprefix $(OUT)/tls/,$(addsuffix .o,$(TLS_MBEDTLS)))
TLS_MBEDTLS_CFLAGS := -std=c11 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
          -I. -I$(SRC) -I$(MBEDTLS)/include -DMBEDTLS_CONFIG_FILE='"mbedtls_tls_config.h"'
$(OUT)/tls:
	mkdir -p $@
$(OUT)/tls/%.o: $(MBEDTLS)/library/%.c mbedtls_tls_config.h $(SRC)/tado_mbedtls_config.h | $(OUT)/tls
	$(CC) $(TLS_MBEDTLS_CFLAGS) -c $< -o $@
$(OUT)/test_tls_trust: test_tls_trust.c test.h $(TLS_OBJS) | $(OUT)
	$(CC) $(TLS_MBEDTLS_CFLAGS) -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion \
	    $< $(TLS_OBJS) -o $@

# Frames from the Ethernet chip to lwIP (src/net_rx.c), over the real lwIP with the
# firmware's options. NET_RX=-DNET_RX_WAIT_PASSES=0 builds it as it was before frames
# waited, for "test_net_rx compare" (docs/design.md); its checks fail then.
LWIP      := $(ROOT)/vendor/lwip/src
LWIP_SRCS := $(addprefix $(LWIP)/core/,init.c def.c inet_chksum.c ip.c mem.c memp.c netif.c \
    pbuf.c stats.c sys.c tcp.c tcp_in.c tcp_out.c timeouts.c udp.c dns.c \
    ipv4/acd.c ipv4/dhcp.c ipv4/etharp.c ipv4/icmp.c ipv4/ip4.c ipv4/ip4_addr.c) \
    $(LWIP)/netif/ethernet.c
$(OUT)/test_net_rx: test_net_rx.c test.h $(SRC)/net_rx.c $(SRC)/net_rx.h $(SRC)/enc28j60.h $(SRC)/lwipopts.h | $(OUT)
	$(CC) -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-sanitize=alignment -Wall -Wextra -Werror \
	    -Wno-unused-parameter -Wno-address $(NET_RX) \
	    -I. -I$(SRC) -I$(LWIP)/include $< $(SRC)/net_rx.c $(LWIP_SRCS) -o $@

.SECONDEXPANSION:
$(OUT)/test_%: $$(or $$(test_$$*_MAIN),test_$$*.c) test.h drv_model.h vectors_freedo.h Makefile $(CH26_PROVISION)/provision.h $$(addprefix $(SRC)/,$$(test_$$*_SRCS)) $$(test_$$*_DEPS) $(wildcard $(SRC)/*.h $(SRC)/boot/*.h) $(AES_OBJS) | $(OUT)
	$(CC) $(CFLAGS) $(test_$*_CFLAGS) -DRADIO_TX_ALLOWED=$(if $(test_$*_TX),$(test_$*_TX),1) \
	    -DRADIO_NET_CHANNEL=$(or $(test_$*_CH),16) \
	    -DRADIO_ALLOW_CH26=$(if $(filter 26,$(test_$*_CH)),1,0) \
	    -DSERVER_MODE_TADO=$(or $(test_$*_MODE),0) \
	    -DRADIO_PSA=$(if $(filter 26,$(test_$*_CH)),0,$(or $(test_$*_PSA),$(RADIO_PSA))) \
	    -DRADIO_FP_COALESCE=$(if $(filter 26,$(test_$*_CH)),0,$(or $(test_$*_FP),$(RADIO_FP_COALESCE))) \
	    $(if $(filter 26,$(test_$*_CH)),-I$(CH26_PROVISION)) \
	    -DTEST_NAME='"test_$*"' \
	    $< $(addprefix $(SRC)/,$(test_$*_SRCS)) $(AES_OBJS) -lm -o $@
