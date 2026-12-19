# Prototype plan

Builds the IB01 firmware in stages. Each stage ends in something testable and settles specific open questions (`open-questions.md`). Design: `design.md`. Pins: `hardware.md`.

**Status (2026-11-20): P0 to P4 and P3.1 are done and verified on the bench. P5 is done: #17, #18, #19 and #21 (P6) done; #11 (crystal offset) open; #20 skipped for now (owner decision 2026-11-18, listen-before-transmit stays on), moved 2026-11-20 to the new stage P7.1 (channel 26, before P8). P6 is done: #22 and the factory reset reviewed, flashed and checked 2026-11-18. P7: size check (#23), bootloader and application update side (#24) done and flashed and run on the bench 2026-11-19 (update A to B confirmed, rollback verified, `bench-flash-update.md`, "Self-update (#24): first over-the-air update, result") [V]; the end of step 5 (upload A back, `bench-flash-update.md`, "End of step 5") and the owner's power-cut test are done (power cut done 2026-11-20 [V], `bench-flash-update.md`, "Power cut during an install (#24 step 6), 2026-11-20"), The Ethernet MAC (#39) is done: identity record v2 built, reviewed, and provisioned and verified on the bench 2026-11-20 [V]; the physical power cycle with it is done too (`bench-flash-update.md`, "Power cycle with identity v2") [V]; the update with answers (`waitAck`) ran on the bench 2026-11-20 [V]. P6 and P7 are done (no open issues left; #23, #24, #39 closed). P8: done 2026-11-24 (#32, #33, #34 closed). P9 (pull request to tanoclo, #38) waits until everything else works.** The plan was reviewed on 2026-11-16; the changes are listed in "Plan review" at the end.

## Progress tracking on GitHub

Requirement (user, 2026-11-11): progress is tracked in a GitHub repo on the user's account (`aavdiere`, logged in through `gh`).

- **One public repo**, `tado-bridge-firmware`, holding the firmware and the design docs.
- **Milestones** = the stages below, P0 to P9, including P7.1 (between P7 and P8), P8.1 and P8.2 (between P8 and P9).
- **Issues** = the tasks in each stage.
- **README** shows a status table per stage. Each finished task is a commit that closes its issue.
- **Two number series.** Open questions in `open-questions.md` and GitHub issues both run from 1, and they do not match: open question 16 (ACK turnaround) is issue #18, and issue #16 was the RAM measurement (open question 17). In this file, "#N" always means GitHub issue N, and an open question is written "open question N". Older docs still write "#N" for open questions; read the number against the topic.

| Topic | Open question | Issue |
| :--- | :--- | :--- |
| Crystal offset and trim | 7 | #11 |
| ACK turnaround | 16 | #18 |
| RAM budget | 17 | #16 (closed) |
| Radio deadlines against flash work | 19 | #22 |
| Self-update sizes | 20 | #23 |
| Listen-before-transmit delivery | 25 | #20 |
| Entropy | 26 | #14, #35 (closed) |
| Storage of key and counters | 27 | #37 (network, counters), #21 (identity; done), #39 (MAC, v2; done, provisioned on the bench 2026-11-20) |
| Beacon answer | 28 | #19 |
- **Never pushed:** firmware dumps (they hold the bridge's secrets), keys, datasheet PDFs and their text extracts (third-party copyright). Enforced by `.gitignore`, `tools/check-no-firmware.sh` as a pre-commit hook, and the `no-firmware` CI scan of the whole history.

## Base: `stm-template`

[`aavdiere/stm-template`](https://github.com/aavdiere/stm-template) (public): CMake with a Makefile wrapper and libopencm3 as a submodule, with an STM32F4 family file and VS Code debug setup.

| Item | Template now | Change for the IB01 |
| :--- | :--- | :--- |
| Device | `STM32F413ZH` (`Makefile`) | `STM32F411CE`. libopencm3 knows it: 512 KB, 128 KB (`vendor/libopencm3/ld/devices.data:159`) |
| Linker script | `cmake/stm32f413zh.ld` with `ram2` | New `cmake/stm32f411ce.ld`: 512 KB at `0x08000000`, 128 KB RAM, no `ram2`. App moves to `0x08010000` in P7 |
| Family file | `cmake/stm32f4.cmake` (Cortex-M4F, hard float) | No change |
| Clock | 16 MHz internal, no setup (`src/firmware.c`) | 26 MHz crystal to about 96-100 MHz via PLL. libopencm3 has no 26 MHz preset and its `rcc_clock_setup_pll()` waits forever on HSE, so `src/clock.c` sets the registers itself with timeouts: 96 MHz, checked against RM0383 (`hardware.md`, Clock tree) **[I]** |
| Flashing | `st-flash --connect-under-reset` | IB01 test points carry no NRST (`tanoclo/patch_ib_firmware/README.md:151-158`), so use OpenOCD `program ... verify reset exit` with `stlink.cfg` and `stm32f4x.cfg` |
| Debugger | Cortex-Debug for J-Link or `stutil` | Cortex-Debug with OpenOCD |
| Logging | J-Link SWO viewer | SEGGER RTT over SWD; installed OpenOCD 0.12 supports `rtt server`. SWO needs PB3, which may not reach a test point |
| C library | Full newlib; `nano.specs` commented out (`cmake/toolchain-arm-none-eabi.cmake`) | Enable `nano.specs` to save flash for the size check (open question 20, #23) |
| Libraries | libopencm3 only | Add FreeRTOS-Kernel, lwIP, mbedTLS as pinned submodules |
| Build tool | Needs `cmake` | Installed |

Example code blinks PB0, which on the IB01 is the router LED, active high. So the template's own example is a valid first test.

libopencm3 is LGPL-3. That is fine for own use. Distributing binaries would require letting others relink.

## Safety rules for working on the IB01

Bench setup, Claude's permission to flash and test, and protection of the owner's stock network: `test-bench.md`.

- Power over USB with the ST-Link's 3V3 wire disconnected (owner decision, 2026-11-14); never two supplies at once (`tanoclo/patch_ib_firmware/README.md:211`).
- Never reconfigure PA13 or PA14, the SWD pins. With no NRST on the test points, losing SWD makes recovery hard.
- Start every build with a short delay before low-power modes or risky code, so the debugger can still attach **[I]**.
- Last resort if SWD is lost: pull BOOT0 high so the chip starts in ST's ROM bootloader, which leaves SWD usable (`hardware.md`) **[I]**.
- Keep the backup and restore images ready from P0.

## Subagents per stage

Each task is delegated to a subagent with its own model and effort, defined in `.claude/agents/` and summarised in `CLAUDE.md`. Owner decision, 2026-11-11. Prices per million tokens (input/output) as listed 2026-11-03: Fable 5.2 $8/$40, Opus 5.5 $4/$20, Sonnet 5.5 $2/$10, Haiku 5.5 $0.10/$0.50.

| Stage | Main subagent | Also |
| :--- | :--- | :--- |
| P0 Backup and restore | `fw-routine` (scripts, checks) | `log-reader` for OpenOCD output; the owner runs the hardware steps |
| P1 Skeleton | `fw-routine` | `fw-driver` for the clock tree |
| P2 Radio and flash | `fw-driver` | `rf-bench` for the channel scan and demodulator; `log-reader` for RTT logs |
| P3 Ethernet | `fw-driver` | `log-reader` |
| P3.1 ENC28J60 SPI2 bus | `fw-driver` | `log-reader`; the owner probes or captures the bus if the firmware tests do not settle it |
| P4 TLS and WebSocket | `fw-driver` | `log-reader` for RAM and handshake measurements |
| P5 Radio link to devices | `fw-critical` | `rf-bench` for over-the-air timing; `fw-reviewer` before flashing |
| P6 Storage | `fw-driver` | `fw-reviewer` for power-cut safety |
| P7 Size check, bootloader, self-update | `fw-critical` | `fw-reviewer` before flashing; `log-reader` for size reports |
| P7.1 Channel 26 and LBT | `fw-critical` | `rf-bench` for busy-rate and delivery; `fw-reviewer` before any channel-26 transmit image |
| P8 Code clean-up | `fw-critical` (Opus, high) | `fw-reviewer`; `log-reader` for size reports |
| Any stage | `docs-keeper` for docs, issues and commits | `fw-reviewer` before anything goes onto a board |

## Stages

### P0: Backup and restore (before anything is flashed)

- `read.sh` twice and compare, plus `tools/read_ib01_system_areas.tcl` (`hardware.md`, "Full backup").
- Confirm read protection is level 0 (`0xAA`). If not, stop.
- Extract the serial and EUI-64 from the dump (#8).
- Optional while connected: find the pair button through the GPIO input registers (`open-questions.md`, Todo).
- **Rehearse the restore:** write the backup back and re-read it.
- Store all dumps **outside any git repository** (for example `~/ib01-backups/`). This repo refuses them through `.gitignore`, a pre-commit hook and a CI scan of the whole history.
- **Done when:** two identical dumps are stored privately and the restore is proven. Closes #8, #9.

### P1: Skeleton

- Repo from the template, with the changes above.
- Clock at about 96-100 MHz from the 26 MHz crystal, RTT logging, OpenOCD flashing.
- All four LEDs (PB0, PB1, PB5, PB8, high = on) and the factory reset button (PB10, active low, internal pull-up).
- FreeRTOS with empty radio, net and housekeeping tasks; independent watchdog.
- **Done when:** LEDs follow the button, RTT shows logs, and the watchdog resets a deliberate hang.

**P1 result: done, 2026-11-11 [V]** (RTT logs, kept out of git; image sha256 `6f9a6a4acc3aeb12d1b95283d73b044ac672459334d6e40c5c99234d24378bba`, flashed with `make flash` after the `fw-reviewer` verdict "safe to flash"):

- Clock: HSE crystal, 96 MHz, registers as predicted (`hardware.md`). The #7 VOSRDY concern is settled: HSE+PLL completed without the "regulator scale 1 not ready" fault, PWR_CR `0000c000`, so VOSRDY sets within the 5 ms timeout on this unit.
- LEDs and buttons: power (PB1) and cloud (PB5) blink from the net and radio tasks (P1 test wiring); router (PB0) follows factory reset (PB10), pairing (PB8) follows pair (PC15), observed by the owner. RTT logged clean press and release events for both buttons.
- Watchdog: factory reset held >5 s gave `HANG TEST: net task stops checking in`, about 5 `watchdog: not kicked, missing check-in mask 2` lines at 500 ms intervals, then a reset with `reset: RCC_CSR 24000000: IWDG PIN`. Both buttons >5 s gave `HANG TEST: radio task spins`, a reset and `IWDG PIN`. RTT via OpenOCD reattached by itself after each reset.
- The temporary hang path used for the watchdog test was removed from the firmware afterwards (owner decision 2026-11-11, `README.md` "Project decisions"); the lines above are history.
- RAM at runtime: FreeRTOS heap free 25632 of 32768 bytes (minimum the same); unused stack words radio/net/hk 489/489/352 of 512 (early data point for open question 17, not a conclusion).
- The owner power-cycled the board afterwards so the CC110L is back at power-on defaults rather than the stock channel-26 configuration.
- Non-blocking review notes are tracked in the "Follow-ups from the P1 pre-flash review" issue (P2 milestone).

### P2: Radio and flash on SPI1

- SPI1 (PA5-7), radio CS PA4, flash CS PB9, GDO0 PA0, GDO2 PA1 (`hardware.md`).
- Read the radio's part number and version, load the register table with `FSCTRL1=0x06` (`radio.md`), enter RX.
- Log received frames: length, `CRC_OK`, RSSI, `FREQEST` (`radio-runtime.md`).
- Read the flash JEDEC ID on the same bus.
- Measure the crystal offset from `FREQEST` on frames from real devices.
- Find the stock network's channel with the RTL-SDR and set it as the protected channel (`bench-radio.md`).
- Build the SDR demodulator used later for timing measurements.
- **Done when:** frames from nearby Tado devices arrive with CRC OK, and flash and radio both work on the shared bus. Settles open question 7.
- **Status (2026-11-12, [V]): done except the crystal offset.** The receive-only run met the frame and shared-bus criteria (1115 of 1119 CRC OK, 30 of 30 flash ID checks; `radio-runtime.md`, `hardware.md`). `FREQEST` is now read inside the packet and is valid for the stock senders. The bridge's own crystal offset and the per-unit trim decision (open question 7, issue #11) need our own transmissions, so #11 moved to P5 (2026-11-16).

### P3: Ethernet

- SPI2 (PB12 CS, PB13-15), INT PB2, RESET PC14.
- ENC28J60 driver: revision ID, link status.
- Bench network: shared-mode wired port (`enp196s0f0` in P3, `enp0s13f0u2u2` since 2026-12-15), `dnsmasq`, tanoclo in Docker (`test-bench.md`).
- lwIP with DHCP, DNS and ping.
- **Done when:** the bridge gets an address, answers ping and resolves the server name. The router LED shows link and DHCP.
- **Status 2026-11-14 [V]:** ENC28J60 driver (#12), done: half duplex, link status, frame TX and RX against the laptop (ARP probe answered, 1514-byte frames both ways, 125 of 125 received pings intact), cable pull and full power cycle passed (`hardware.md`, "Result: half duplex, link, frame RX and TX"). lwIP (#13): result below. tanoclo in Docker on the link (#27): done 2026-11-14 (`test-bench.md`). **P3 is done.**

**P3 lwIP result (#13), 2026-11-14 [V].** Bench as in `test-bench.md` (USB supply, `enp196s0f0` shared mode, radio receive-only on channel 26 as in P2). lwIP 2.2.1 in the net task (`build.md`, P3). RTT logs kept outside the repo.

| Check | Result |
| :--- | :--- |
| DHCP | Lease `10.42.0.43/24`, gateway and DNS `10.42.0.1`, 3600 s, on each of 5 boots (flash resets and OpenOCD `reset run`). The laptop's journal shows DISCOVER, OFFER, REQUEST, ACK for `02:7a:d0:b1:00:01 tado-bridge` within the same second. On the very first boot the bridge sent DISCOVER twice: dnsmasq checks a new address with a ping before it offers it, and lwIP retransmitted meanwhile **[I]**. dnsmasq then resolves `tado-bridge` to `10.42.0.43` |
| DNS | Test image built with `NET_SERVER_HOST=example.com`: `dns: example.com is 104.20.23.154 (163 ms)` and on another boot `172.66.147.243 (613 ms)`, the two A records the laptop's own query to `10.42.0.1` returned. The final image resolves the literal `10.42.0.1` without a query |
| Ping, laptop to bridge | Final image: 200 of 200 (56 bytes, average 1.11 ms) and 100 of 100 with `-s 1472 -M do` (1514-byte frames, average 10.3 ms). Test image: 100/100, 100/100 and 20/20 at 0 bytes |
| Ping, bridge to laptop | Test-only gateway ping in the test image (raw API, 1472-byte payload checked byte by byte): 60 of 60 good replies, RTT 10.1-12.3 ms. Removed afterwards, with `LWIP_RAW` back to 0 (project rule) |
| TCP | A connect from the laptop to ports 80 and 988 is refused at once (lwIP answers with RST) |
| Router LED | PB0 in GPIOB_ODR read over SWD while running: steady 1 with the lease; power LED PB1 toggling at 1 Hz |
| Renewal and 30-minute run | Final image: the laptop logged the renewal REQUEST and ACK at 11:06:08, exactly T1 = 1800 s after the 10:36:08 ACK; no `address lost` on the bridge. 30 per-minute lines without an error or re-init and no fault or watchdog reset, while the radio received up to 2053 frames a minute on channel 26 (50 of 50 pings then, average 1.16 ms) |
| Counters | Per-minute lines: `bad 0`, `no pbuf 0`, `busy 0`, `drop 0`, `tx err 0`, `late-col retry 0`, `reinit 0`, `int storm 0`; laptop `rx_errors` and `collisions` 0 |
| RAM | Heap free 23504-23512 of 32768 bytes; net task 766-768 of 1024 stack words never used |
| Cable pull with lwIP [V] | 2026-11-14: the owner unplugged the cable at the bridge for about 10 s and replugged it. RTT log: `eth: link down (PHSTAT2 0000...)`, the 60 s line `link irq 1, reinit 0`, `eth: link up (PHSTAT2 0400...)`, then `ip: DHCP lease 10.42.0.43/255.255.255.0, gateway 10.42.0.1, DNS 10.42.0.1, lease 3600 s` (same address as before). Laptop ping 3 of 3, 1.1-1.9 ms. No PANIC, no re-init. Router LED (owner's observation): off unplugged, blinking after replug, steady on once the lease was back |

Final image sha256 (`build/tado-bridge.bin`) `74836cca837f716334afcae069a14f9d5d7a481f0fdd0198781666deed5994d2`, flashed with OpenOCD verify OK.

`nmcli device disconnect` on the laptop (IP outage, PHY carrier stays up): the bridge kept its lease and answered again right after reconnect. Cable pull with lwIP: see the last row of the result table above.

### P3.1: Reliable SPI2 bus to the ENC28J60

Inserted 2026-11-13 after the first P3 bench runs (`hardware.md`, "SPI2: ENC28J60 bring-up"). The chip works from the debugger at 6 MHz and below, but not from the firmware.

- Find what the firmware does differently: CS setup and CS-high time between transactions first (try about 1 µs and 5 µs, then shrink), then gaps between bytes. Small diagnostic images; no change to the radio.
- Find the margin: the largest SCK and the shortest CS timings that read 1000 of 1000 register reads correctly, then pick values with a factor of 2 margin.
- If the firmware tests do not explain it: owner measures CS (ENC28J60 pin 5) and SO (pin 2) with a scope or logic analyser during a read.
- Read the stock firmware's APB1 clock from the backup to know its real SPI2 rate.
- Record the cause and the chosen timings in `hardware.md`; remove the diagnostic code.
- **Done when:** the #12 bring-up passes on every boot (EREVID, PHID, read-back of every configured register) and a 10-minute run shows no `reinit` and no read-back mismatch. Then #12 continues.

**Status 2026-11-14 [V]:** the cause is not CS timing but the supply. With the PHY active, the board rail sags to about 2.7 V, below the ENC28J60's 3.10 V minimum, and the chip stops answering. With the chip in power save (3.1-3.2 V), 1000 of 1000 iterations are correct at 12, 6 and 3 MHz with the existing CS timings (`hardware.md`, "Cause: the supply sags below the ENC28J60's minimum"). Next: the owner decides on the supply (`test-bench.md`, "Power risk"). Then re-run `tools/bench/enc28j60_supply.tcl` and the margin test.

**Result 2026-11-14 [V]: done.** With the owner-changed supply, the board rail reads 3.28-3.29 V. Margin test with the firmware's own CS timings: 12000 of 12000 iterations good at 12 MHz and at 6 MHz. SPI2 stays at 6 MHz for a factor of 2 on timing margin. Bring-up passed at the first attempt on 7 consecutive resets, and a 10-minute run showed no `reinit`, no read-back mismatch and 65 of 65 self-test frames sent (`hardware.md`, "Result: margin test and 10-minute run"). The diagnostic code is removed. Bring-up after a full power cycle passed in the #12 run (P3 status above).

### P4: TLS and WebSocket to tanoclo

- Entropy pool from PA3 (`design.md`); log the raw readings to measure the noise (open question 26, issue #14).
- mbedTLS: TLS 1.2, `ECDHE-ECDSA-AES128-GCM-SHA256`, 4 KB in, 2 KB out (`design.md`).
- Connect to tanoclo on port 988, path `/hw/v2`; `auth/key`, `auth/token`, `GET time` (`server-api.md`). Seed the bridge serial in tanoclo first (`tanoclo/ws-server/test/ci_seed.sql:39-67`).
- Measure peak RAM and handshake time (open question 17, issue #16).
- **Done when:** tanoclo shows the bridge connected and authenticated, time is set, and RAM is within budget. The cloud LED shows the connection.

**P4 #15 result (2026-11-14) [V]:**
- tanoclo logs `AUTH OK` and `TIME_SYNC` for the bench bridge, and its `devices` row shows it connected.
- Time is set from `GET time`.
- Handshake 1.07 s.
- Heap free 12824 bytes while connected, 9568 at the lowest point (handshake); bss 56 KB.
- Reconnect after a tanoclo restart: about 3 s; backoff to 32 s during a 40 s outage.

Details: `build.md`, P4 TLS. The cloud LED is wired to the session; the owner saw it steady on with the session up (2026-11-16) **[V]**.

**P4 #16 result (2026-11-16) [V]:** peak RAM 59 KB reserved and about 46 KB used of 128 KB, at the TLS handshake; 69 KB unreserved, against about 11 KB estimated for P5 (`design.md`, "RAM measured (#16, #17)", open question 17). Handshake 1070-1083 ms, 1055-1064 ms CPU, three P-256 steps of 316-366 ms. The server retransmitted its first flight and the `GET time` reply in every connection, because lwIP's delayed ACK waited for its 250 ms timer; the bridge now ACKs every segment at once, and 8 of 8 connections had no retransmission (`design.md`, "Immediate ACK (#16)"). Production image `8e1c455`, sha256 of `build/tado-bridge.bin` `b1f40033a7646cf54c38f0bcf679fed09670a933a9a6ea510885d3063294fd5e`, OpenOCD verify OK. The radio ACK timing during a handshake (open question 16, issue #18) is measured in P5. **P4 is done.**

### P5: Radio link to devices

Restructured in the 2026-11-16 review. The steps run in this order, because each one is the safety gate for the next. Nothing transmits before step 3.

1. **Port, tested on the host (#17).** From freedo (`radio-runtime.md`): frame parse and build, Enhanced ACK, CCM, 6LoWPAN, wake trains, anchors, listen-before-transmit, and the CoAP relay in both directions through the WebSocket frame. The protocol logic is hardware-independent and checked on the laptop against vectors from freedo. Radio buffers are static, not on the FreeRTOS heap (`design.md`, "RAM measured (#16, #17)").
   - Transmit guards at the lowest layer that keys the transmitter: never on channel 26, ACK and answer only frames addressed to our EUI-64, pair only on the test channel, 16 since 2026-11-17, 10 before (`test-bench.md`, "The other tado network").
   - Nothing on the ACK path logs: `log_printf` takes a mutex without a timeout (last open item of #28).
   - The DRBG gets a lock before the radio task uses it (`design.md:151`; open question 26).
2. **Review.** `fw-reviewer` gives a "safe to flash" verdict on the transmit code (`test-bench.md`, gate 4).
3. **First transmissions, no device involved (#11).** Before keying the transmitter: re-check with the SDR that channel 10 is still quiet, and check the regulatory limits of its sub-band (duty cycle against 1 s wake trains, listen-before-transmit); `test-bench.md:105` records that this was not done. Then send test frames on channel 10 and confirm with the SDR: right frequency, deviation and CRC, and no emission on channel 26 (`burstscan.py`). Measure the bench unit's crystal offset with `demod.py` and decide on the per-unit trim. Settles open question 7.
4. **Network and counter records (#37, moved from P6).** Owner decision, 2026-11-16: the network key and frame counters are stored in external flash already in P5, so a paired device stays paired across resets and flashes. Layout as in `design.md`, "Slotted records" and "Counter log". This is a storage-format change, so `fw-driver` writes it and `fw-reviewer` reviews it before it is flashed. A fresh network key comes from the DRBG; it never leaves the bridge or enters git.
5. **Pairing (#19).** Beacon answer, double Router Advertisements, `d/pair` with tag `0x12` (`radio.md`), on the test channel 16 only (owner decision 2026-11-17; channel 10 before), in a 10-minute window (owner spec 2026-11-17) that a pairing does not close, for one device named by its EUI-64. **Status (2026-11-17):** built and host-tested; the committed build has the transmitter on by default since 2026-11-17 (owner decision, `RADIO_TX_ALLOWED` build option) and pairs only with a target named at build time; next `fw-reviewer`, then a bench image with the spare device's EUI-64 (`radio-runtime.md`, "Pairing (#19)"). **Done (2026-11-17/18) [V]:** reviewed (verdict A), flashed, spare device paired on channel 16, downlink and `d/config` reply work (`bench-radio.md`, "Pairing test (#19) result"). #17, #19 and #21 are done.
6. **Measurements.**
   - ACK start after the Data frame ends, idle and during a TLS handshake (open question 16, #18). Measured on air with `demod.py`, which timestamps to under 1 µs (`bench-radio.md`, "Demodulator"). The pairing LED (PB8) as a marker on a logic analyser is only the fallback if a late ACK has to be traced inside the firmware.
   - Beacon answer time (open question 28, #19).
   - Delivery rate with listen-before-transmit on (open question 25, #20). **Skipped for now (owner decision, 2026-11-18)**; listen-before-transmit stays on.
   - **Status (2026-11-18) [V]:** idle ACK 226 us median, n=31 (`bench-radio.md`, "ACK timing (#18)"); beacon 4057 us after the request; ACK inside a TLS handshake 225.2-233.9 us, median 226 us, n=21 of 34 uplinks in handshake steps (`bench-radio.md`, "ACK during a TLS handshake (#18)"). #18 closed.

- **Device to test with: one spare real tado device** that is not part of the stock network (owner decision, 2026-11-16; replaces "none chosen yet" of 2026-11-11). The owner names it by its EUI-64, which goes into the gitignored `config/local.cmake`, never into git. tanoclo's ESP32 emulator is not used for now: it sends plain MAC ACKs and no channel scan, and its config defaults to channel 26, the protected channel (`tanoclo/esphome/tado_emulator/tado_emulator.yaml:47`), so it must never be powered up with that default near the stock network.
- **tanoclo changes (#38, owner action point 2026-11-17):** a pull request to tanoclo will be needed in the end; owner decision 2026-11-20: it is postponed until the very, very end, after everything works fully. Known item: tanoclo drops a paired device's uplinks until it has a `devices` row (`tanoclo/ws-server/lib/handlers.js:229-232`; open question 28b, answered no [V]); a real flow needs registration from the bridge's pairing report or an admin action. On the bench the row is added by hand to the local database, and `../tanoclo` stays unchanged. Open question 28c.
- **Owner hand work in P5:** put the spare device into pairing mode when step 5 is ready, and again after a factory reset test. With step 4 done, flashing does not unpair it.
- **Done when:** the spare device pairs, reports through to tanoclo and takes a setpoint; it stays paired across a reset and a reflash; ACKs start within 0-1 ms of the end of the Data frame (project decision 2026-11-11, stricter than the stock bridge's measured 1.5-2.0 ms), also during a TLS handshake.

### P6: Storage

- Identity record in external flash (`design.md`); provision the serial and EUI-64 from P0 into it instead of the build-time `config/local.cmake` (#21). The network and counter records moved to P5 (#37). **Status (2026-11-18):** built and host-tested (`design.md`, "Implementation: identity record (#21)"; provisioning with `tools/identity/provision.sh`, `build.md`); reviewed, provisioned and flashed on the bench 2026-11-18, identity record seq 1, kept over a power cycle together with the network record **[V]** (`design.md`). #21 closed; the Ethernet MAC from the original bridge follows as #39 (end of P7).
- Erase and program while radio traffic runs (open question 19, #22). **Status (2026-11-18):** built and host-tested (`design.md`, "Implementation: flash work during radio traffic (#22)"), reviewed and on the bench; part 1 of the bench check measured 2026-11-18: ACKs during sector erases at 226 us, nothing late, one late short train after an erase (`bench-flash-update.md`, "Flash work during traffic (#22) result"). The late-train fix (`37b81c8`) was rerun the same evening aimed at the worst case: 71 of 71 downlinks delivered at attempt 1 with short trains (`bench-flash-update.md`, "Flash work during traffic (#22) rerun"). Open: read-back after a reset.
- Factory reset (PB10): erases the network and counter records, keeps the identity. **Status (2026-11-18):** built and host-tested, 10 s hold (`design.md`, "Implementation: factory reset (P6)"), flashed (main `774ec94`); the owner ran a factory reset and re-paired the spare device on 2026-11-18, and saw the warning flicker, all fine (by eye, RTT lines not recorded; `bench-flash-update.md`, "Factory reset and LEDs, owner check").
- **Done when:** identity and network survive power cycles, a factory reset re-pairs cleanly, and no ACK is missed during flash work.

### P7: Size check, bootloader and self-update

- **First the size check (open question 20, #23):** measure the release application size and estimate the bootloader size. Confirm the layout fits, or adjust it. Data point at P4: the application is 131.7 KB of the 448 KB planned for it (`make` size report, 2026-11-16) **[V]**. **Status (2026-11-18): done, the layout fits and is kept.** Release image at `9c36419` 161392 bytes with the transmitter on, 154860 with `RADIO_TX_ALLOWED=0` (35.2 % and 33.8 % of 448 KB) **[V]**; bootloader estimated at 6-8 KB of its 64 KB **[I]**; the 512 KB external update slots hold a full 448 KB image plus header (`design.md`, "Size check (#23)").
- Bootloader at `0x08000000`, application at `0x08010000`, update and rollback as in `design.md`. **Status (2026-11-18, #24):** bootloader, image and boot-state formats, and the application's move to `0x08010000` built and host-tested (power cut at 6320 steps, 100 random updates; `design.md`, "Implementation: bootloader and boot state (#24)"); recovery over SWD designed ("Recovery over SWD (#24)"); bootloader 6124 bytes [V]. `fw-reviewer` verdict A (2026-11-18): plan accepted with changes, recorded in `test-bench.md`. First flash and checks done 2026-11-19 (`bench-flash-update.md`, "Bootloader (#24): first flash and checks, result"). **The application's side of an update built and host-tested 2026-11-19, reviewed (`fw-reviewer` verdict A with findings M1, L1-L4), M1 and L1 fixed the same day, flashed and run on the bench 2026-11-19 [V]** (receive into the candidate slot, save itself to the previous slot, `PENDING`, confirm, the write guard as three areas; `design.md`, "Implementation: self-update, application side (#24)"). Delta review verdict A; first over-the-air update and rollback run 2026-11-19 (`bench-flash-update.md`, "Self-update (#24): first over-the-air update, result"). Open: the end of step 5 (upload A back) and the owner's power-cut test.
- Uploader through tanoclo (`POST /api/send-raw` or one added handler). **Built 2026-11-19:** `tools/update/upload.py`; `send-raw` cannot return the bridge's answers, so the additive `waitAck` change goes into #38; the bench tanoclo has the patch since 2026-11-20 (local branch `bench/send-raw-waitack`), so the uploader runs non-blind there (`--watch`) and `--blind` is only for an unpatched tanoclo (`bench-flash-update.md`, "Update with answers (waitAck), 2026-11-20"; `design.md`, "Uploader and tanoclo (#24, #38)").
- **Last step, Ethernet MAC from the original bridge (#39, owner decision 2026-11-18):** the owner gives the MAC by hand, or it is copied from the stock firmware in the backup; identity record version 2; runs after the bootloader and before P8. **Status (2026-11-20):** the owner gave the MAC (kept in `~/ib01-backups/`, outside git); it is in none of the backup files in plain form [V]. Identity record version 2 (the version 1 payload plus the MAC), the slot rule over both versions, the MAC in `src/net.c`, and `--mac-file` in `tools/identity/` built and host-tested; a version 1 record keeps the placeholder MAC; the bootloader binary is unchanged (`design.md`, "Implementation: Ethernet MAC, identity record v2 (#39)"). `fw-reviewer` verdict: safe to flash (2026-11-20). The image (`6da2352`) installed over the air on the bench and confirmed 2026-11-20, with the version 1 record and the placeholder MAC [V] (`bench-flash-update.md`, "Identity v2 image (#39): first flash"). The owner confirmed on 2026-11-20 that the MAC is this unit's own, which rules out a duplicate MAC on the segment. **Provisioned and verified on the bench 2026-11-20 [V]** (`bench-flash-update.md`, "Identity v2 provisioned (#39)"):
  - The version 2 record went to slot B with seq 2, and the version 1 record in slot A stays for a rollback.
  - The boot log shows `Ethernet MAC set` and `eth: MAC from the identity record (version 2)`, and the MAC itself is not printed.
  - dnsmasq gave a new lease, `10.42.0.13`, under the MAC file's MAC (checked by script).
  - The TLS session reconnected at attempt 1, and overlay PUT downlinks were delivered and ACKed.
  - Identity and network record persist over three warm resets.

  Done (#39 closed). Left for the owner: a physical power cycle with the version 2 record.
- **Done when:** an update installs, a broken image rolls back, and a power cut during install recovers.

### P7.1: Channel 26, listen-before-transmit and full check

Owner decision 2026-11-20 (`docs/README.md`, "Project decisions"). Milestone "P7.1", issue #20. Runs after P7 and before P8. **Status: done 2026-11-23, closed by the owner on runs A1 and B (A2 not run; `README.md`, "Project decisions", "P7.1 closed"; results in `p71-results.md`, "P7.1 runs A1 and B result"). The P7.1 exception has ended: the channel-26 hard rule (`CLAUDE.md`, `test-bench.md`) applies in full again, and nothing of ours transmits on channel 26.**

Plan:

1. Loosen the channel-26 guard: the transmit gate (`src/txgate.h` `TXGATE_TEST_CHANNEL`), the network's test-channel assertion (`src/network.c:17`), `RADIO_CHANNEL` in `radio.c`, and the hard rule in `CLAUDE.md` and `test-bench.md`. The owner changes the rule at that point.
2. Move the test network to channel 26, next to the live stock network.
3. Run one test that verifies everything there: pairing, uplinks and downlinks, Enhanced ACK timing, wake trains, update over the air, and #20's delivery with listen-before-transmit (LBT), possibly on and off.

Context:

- freedo found that LBT halved CSL ACK delivery next to the stock network: 43.9 % against 81.7 % (`freedo/docs/PROTOCOL.md:1594-1602`) **[D]**.
- Our LBT design: `radio-runtime.md:174`.
- Bench so far on channel 16 **[V]**: quiet, 0 busy listens per minute, highest listen RSSI about -103 dBm, first-attempt delivery (71 of 71 downlinks during forced erases, #22). This says nothing about a busy channel.
- Owner decisions: keep LBT (2026-11-11, `open-questions.md` row 25); #20 skipped for now (2026-11-18, `docs/README.md`).

Open points to settle when the stage starts (none decided):

- Risk to the owner's stock network: collisions, and the shared 1 % duty cycle.
- How the spare device moves to channel 26: it must re-pair there, and pairing is only allowed on the test channel today.
- The stock coordinator's frames must never be ACKed or answered by us (we answer only our EUI-64); confirm that on air.
- An RX-only busy-rate pre-check on channel 26 as a first, low-risk step.
- LBT on/off needs a temporary build option; per the no-test-code rule it is removed after the test.
- Reviewer gate: `fw-reviewer` verdict before any channel-26 transmit image is flashed.
- Afterwards: revert to channel 16, or keep 26.

### P8: Code clean-up checkpoint

Owner request, 2026-11-14 (`docs/README.md`, "Project decisions"). Runs after P7. Opus skims the whole repository and rewrites messy or unclear code without changing functionality. Issues: #32 (survey and progress list), #33 (per-module clean-up), #34 (proposal for major changes).

- **Behaviour-preserving only.** No functional change. Verify each step with the build and the size report, and where hardware is involved with the existing bench checks within `test-bench.md`. Any change touching the bootloader, the storage format or radio timing still needs a `fw-reviewer` "safe to flash" verdict before it is flashed.
- **Test-only code:** remove none that the owner wants kept; otherwise the existing rule applies, no test-only code is left in (`docs/README.md`, "Project decisions", 2026-11-11).
- **Small steps, frequent checkpoints.** One commit per file or module, with the build passing, so work can resume from the last commit if usage runs out.
- **Progress list:** a checklist of files and modules (done, todo, needs proposal) lives in #32 and is ticked after each commit, so a later session can continue.
- **Major changes are not made directly.** Architecture, module boundaries, API changes and renames across modules are written up as a plan and proposed to the owner for approval first (#34).
- **Subagents:** `fw-critical` (Opus, high) does the rewriting; `fw-reviewer` reviews.
- **Status (2026-11-24): done.** #32, #33, #34 closed and milestone P8 closed. #33 per-module clean-up done; #34 batches A, B (the `radio.c` split, flashed 2026-11-23) and C (bootloader items, reflash and recovery rehearsal 2026-11-23) done (`docs/cleanup-p8.md`).
- **Done when:** every module on the progress list is done or moved to an approved proposal, the build and size report match the pre-clean-up behaviour, and the bench checks still pass.

### P8.1: Direct tado cloud build option

Owner decision 2026-11-23 (`docs/README.md`, "Project decisions"). Milestone "P8.1 Direct tado cloud build option", issues #44-#49, one per stage of `docs/direct-cloud-plan.md` (commit `ea78a7c`), which holds the scope. Runs after P8 and before P9. **Status: planned, not started.**

- #44 Stage 0: capture through tanoclo proxy (no firmware change). **Needs the owner's explicit go-ahead before it runs: it sends the bench bridge's serial to tado's cloud.** Gate: if the cloud rejects a serial-only login, the stages after it stop and the owner decides.
- #45 Stage 1: TLS and WebSocket changes (`fw-driver`).
- #46 Stage 2: session behaviour in `tado` mode (`fw-critical` for radio or update parts, `fw-driver` otherwise).
- #47 Stage 3: tests and review (`fw-reviewer` "safe to flash" before flashing).
- #48 Stage 4: bench verification (owner go-ahead, owner does cabling).
- #49 Stage 5: docs.

### P8.2: Stock firmware capture through tanoclo

Owner decision 2026-12-07 (`docs/README.md`, "Project decisions"). Milestone "P8.2 Stock firmware capture through tanoclo", issues #50-#59, one per step of `docs/stock-capture-plan.md`, which holds the scope. Runs before P8.1 stages 1-5; capture C (#56) supplies the evidence for the P8.1 gate (#44). **Status: planned, not started.**

### P9: Pull request to tanoclo

Owner decision 2026-11-20 (`docs/README.md`, "Project decisions"): the tanoclo pull request is its own last stage. Milestone "P9 Pull request to tanoclo", issue #38.

- **Prepared (2026-11-23):** the tanoclo changes are on the owner's fork https://github.com/aavdiere/tanoclo, branch `bridge-pairing-support`: 4 commits on upstream main `345347a` (`send-raw` `waitAck`/`timeoutMs`, register a reported joiner at auth and at its first message with a serial, CHANGELOG). **The owner opens the pull request themself** (owner decision 2026-11-23); Claude never runs `gh pr create` for tanoclo. The bench branches in `../tanoclo` (such as `bench/send-raw-waitack`) stay local.
- **To add (2026-12-15): commands for a sleeping valve from the REST API were never sent [V].** The REST API runs as a child process (`IS_CHILD_PROCESS`). `internalPushViabridge()` queues a command for a valve that was not heard in the last 4 s (identify, lock, config) in that process's own sleepy-device queue (`ws-server/lib/coap-transport.js:474`). Only the main process sees uplinks and calls `drainSleepyDownlink()` (`ws-server/lib/message-router/index.js:338`), so nothing drains the child's queue. On the bench, a portal identify (2026-12-15 20:52:58Z, both valves) logged `is sleeping. Queuing downlink command for /d/identify` and never reached the bridge. Fix: local branch `fix/rest-child-sleepy-queue` in `../tanoclo`, commit `8a0cea2` on upstream main `e8985d8`, not pushed. The child hands the item to the main process over IPC (`QUEUE_SLEEPY_DOWNLINK`, without the non-serialisable `bridgeClient`). The main process sends it at once if the device is awake, else queues it where the next uplink drains it. One vitest case in `ws-server/test/test_sleepy_queue.test.js`: it fails on main and passes with the fix. It was run with a stub `test()` inside the container, because the image has no vitest. On the bench it is bind-mounted (`coap-transport.js`, `server.js`) since 2026-12-15 21:04Z.

- **Goal:** one pull request with the changes collected in #38 and `open-questions.md` row 28c: `send-raw` with `waitAck`/`timeoutMs` (including the ACK code formatted as "c.dd"), and device registration for a device the bridge paired. The `waitAck` part is already built and tested as a local bench patch (branch `bench/send-raw-waitack` in `../tanoclo`, never pushed; `design.md`, "Uploader and tanoclo (#24, #38)").
- **When:** after everything else works.
- **Agent:** main session and `docs-keeper` prepare; the owner opens the pull request.
- **Done when:** the owner has opened the pull request with the collected changes.

### P11: Airtime: polite access and traffic cuts

Owner decision 2026-12-15 (`docs/README.md`, "Project decisions"). Milestone "P11 Airtime: polite access and traffic cuts". Plan and scope: `docs/polite-access-plan.md`.

- **Stage 1 (#67):** airtime admission, defer, ACK reserve, anchored retry, gates at 27 s (commits `5c93ebc`..`6c58bde`); open until bench-verified.
- **S2 measure (#68-#71), S3 traffic cuts (#72-#77), S4 polite access behind `RADIO_PSA`, default 1 since 2026-12-16 (#78-#85), S5 PSA bench run and default decision (#86, #87).**
- **#88:** answer Neighbor Solicitation and Echo for our own address (found in the real-device pairing, `docs/test-bench-p10.md`). Closed 2026-12-19: the not-reset spare paired first try with the RA before `d/pair`, no NS seen (`docs/radio-runtime.md`, "Result of #88").
- **Done when:** S5-2 has recorded the `RADIO_PSA` default with its evidence (owner set it to 1 on 2026-12-16, #87; evidence follows from #86).

## Equipment

- ST-Link V2 and access to the SWD test points.
- RTL-SDR, for checking our transmissions and for ACK and beacon timing. A logic analyser or scope is optional (fallback in P5, step 6).
- A tanoclo server on the bench link (Docker on the laptop, `test-bench.md`).
- One spare real tado device, not part of the stock network (P5).

## Plan review (2026-11-16)

Changes made in this review, with the reason for each.

| Change | Reason |
| :--- | :--- |
| P5 split into six ordered steps, with first transmissions before any device is involved | The old list had no order. The transmit guards, the review and the SDR check of our own emissions must come before pairing, to protect channel 26 |
| Test device: one spare real device (owner, 2026-11-16) | The plan said "decide before P5". The emulator also defaults to channel 26 and does not behave like a real device at the MAC |
| Network and counter records moved from P6 to P5 as #37 (owner, 2026-11-16) | Without them the bridge loses its network key at every reset, and a real device would need the owner's hands after every flash |
| ACK and beacon timing measured with the SDR; logic analyser only as fallback | `demod.py` already timestamps frames to under 1 µs on air, with no probing by the owner |
| Regulatory check and a fresh channel-10 scan added before the first transmit | `test-bench.md:105` records both as not done |
| #11 (crystal offset) and the last item of #28 moved to P5; milestones P2, P3, P3.1, P4 closed | Both need transmit code. Nothing else was open in those stages |
| "#N" now always means a GitHub issue; open questions are named as such, with a mapping table | The two number series overlap (issue #16 is open question 17), which already caused one wrong reference (`fed0467`) |
| Stale statements removed: "proposal, nothing flashed yet", P3 "open: #27", P3.1 "still to try" | They contradicted the results recorded below them |

Not changed, but worth knowing:

- **No stage covers daily use.** The plan ends at P9. A soak run of several days, the production server address and CA in place of the bench values, and moving the stock network's devices over are not planned (owner, 2026-11-16: not now).
- **The ACK target of 1 ms is stricter than stock.** `bench-radio.md` notes that matching the stock 1.5-2.0 ms would be enough **[I]**; the project decision of 2026-11-11 keeps 1 ms. If P5 measures more than 1 ms but under 2 ms during a TLS handshake, that is a decision for the owner, not a failure of the port.
- **Open questions 10-14** (stock behaviour seen through tanoclo's proxy mode) stay optional. The firmware matches tanoclo, not the stock cloud.
