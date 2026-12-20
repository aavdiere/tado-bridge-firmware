# Test bench

How the bench IB01 is connected, what Claude may do with it, and how the owner's other tado network is protected.

Owner decisions, 2026-11-11, unless noted. Status tags: **[V]** measured, **[D]** documented, **[I]** inference.

## Records

Records of single tests and flash sessions are in two sibling files (split off 2026-12-15: this file reached the 256 KB size limit of `tools/check-no-firmware.sh`):

- `bench-radio.md`: radio and over-the-air records (channel scan, demodulator, stock network reference, first transmit, pairing, ACK timing, joiner report, P7.1 channel 26 plan).
- `bench-flash-update.md`: flash, bootloader, update and identity records (flash work during traffic, bootloader, self-update, identity v2, P8 images, power cut, batch C, P8.2 step 6).

## Setup

| Link | Connection |
| :--- | :--- |
| SWD | ST-Link V2 on the test points: 3V3, GND, SWDIO, SWCLK (`hardware.md`) |
| Power | **USB, owner-changed supply (2026-11-14)**; the ST-Link 3V3 wire is disconnected, the ST-Link carries only GND, SWDIO and SWCLK. Never feed the board from two sources at once (`tanoclo/patch_ib_firmware/README.md:211`). Until 2026-11-14: ST-Link 3V3 only, which sagged (below) |
| Ethernet | Bridge straight to a USB Ethernet adapter on the laptop, `enp0s13f0u2u2`, on a private subnet of its own |
| RF | RTL-SDR dongle on the laptop, receiving 863-873 MHz |
| Server | tanoclo in Docker on the laptop, reachable only on the private Ethernet link |

**Power risk:** the ENC28J60 draws much more current while transmitting than the MCU and radio. A clone ST-Link's 3.3 V regulator may sag under that load. The fallback is a current-limited 3.3 V bench supply with the ST-Link wired without its 3V3. That fallback is a decision for the owner.

**The sag is real (2026-11-14) [V]:** with the ENC28J60 PHY active and the link up, the board's VDDA measures 2.67-2.83 V, below the chip's 3.10 V minimum. With the chip in power save it measures 3.09-3.21 V. The ST-Link reports 3.20 V in both cases, so its own reading does not show the sag. Out of range, the chip stops answering on SPI2 (`hardware.md`, "Cause: the supply sags below the ENC28J60's minimum"). Check it with `tools/bench/enc28j60_supply.tcl`.

**Fixed by the owner-changed supply (2026-11-14) [V]:** VDDA 3.28-3.29 V with the PHY on, in power save and on again, measured by `tools/bench/enc28j60_supply.tcl` against the running firmware. The ST-Link still reports about 3.20 V, its own regulator rather than the board (OpenOCD `Target voltage`). P3.1 results: `hardware.md`, "Result: margin test and 10-minute run".

## What Claude may do (owner, 2026-11-11)

Claude may flash the bench bridge and run tests on it, within these gates:

1. **P0 first.** No new firmware until the backup is done twice and compared, read protection is confirmed at level 0, and the restore has been rehearsed. Claude may run P0 itself once the hardware is connected.
2. **Never change option bytes** (read protection, write protection, brown-out level) without asking. A wrong read-protection change can erase the chip or lock it permanently (`design.md`).
3. **Flash with OpenOCD and verify** every write. Keep the backup images ready for a restore.
4. **Review first:** `fw-reviewer` must give a "safe to flash" verdict before radio transmit code (P5) or bootloader code (P7) goes onto the board. Since 2026-11-17 the default build has the transmitter in (`RADIO_TX_ALLOWED` 1, owner decision, `README.md`, "Project decisions"), so every default image is radio transmit code; an image for work that does not need the transmitter can be built receive-only with `make RADIO_TX_ALLOWED=0` (`build.md`, "Build options").
5. **Never reconfigure PA13 or PA14** (SWD). Without NRST on the test points, losing SWD makes recovery hard.
6. **Hardware steps still belong to the owner:** plugging cables, pressing buttons, probing. Ask for them.

## The other tado network

The owner runs a stock tado network nearby at the same time. Our test network must never disturb it.

**Shared parameters [D]:** both networks use the same band, the same PAN ID `0xABCD` and the same address suffix (`radio.md`). They differ only in **RF channel** and **network key**.

Rules:
1. **Find its channel with the SDR before any radio transmit** (P2). Stock defaults to channel 26 but may differ per install (`radio.md`).
2. **Protected channel:** the firmware gets a configured protected channel and refuses to transmit on it. The test channel must be at least 5 channels (about 1 MHz) away **[I]**.
3. **Receive-only on the stock channel.** Listening there to measure stock timing as a reference is fine. Never ACK, answer, wake or replay anything there.
4. **Answer only frames addressed to our own EUI-64.** Freedo's ACK rule already does this (`radio-runtime.md`). Exception (owner decision 2026-12-16, #88; [D] `src/icmp6.c`:175-181): an IPv6 Neighbor Solicitation sent to our solicited-node multicast address counts as addressed to us when its target is our own address and the frame is secured with our network key (key-holders only); the Neighbor Advertisement, and an Echo Reply to an Echo Request for our own address under the same conditions, is allowed. Anything else stays unanswered.
5. **Pairing windows only on the test channel,** and bounded: at most 120 s (owner decision 2026-12-10; 10 minutes before), for any tado device on the test channel since P10 stage 2 (#62; before it, the one device named at build time; see the rule below), with fixed limits on what a window sends (owner spec 2026-11-17). Stock devices only join while in pairing mode, but our Router Advertisements under the pairing key must not reach the stock channel.
   **Rule from P10 (owner, 2026-12-10, `README.md` "Project decisions"; built in stage 2 (#62), bench-verified with the spare 2026-12-10, `docs/radio-runtime.md` "Any device (#62)"):** inside a pairing window on the test channel (opened by the owner via button, tanoclo or the tado app, at most 120 s, logged) the bridge answers any tado device's Beacon Request, as stock does. Channel-26 builds keep named-device-only pairing. Until then: **pair only a device named by its EUI-64.** A tado device nearby scans channels with Beacon Requests (scan: `bench-radio.md`, "Channel scan result") and could otherwise join the test network. Freedo's pairing flow already supports naming the target (`freedo/docs/PROTOCOL.md:699-705`).
6. **Fresh network key** for the test network, generated as in `design.md`. Never try to obtain the stock network's key.
7. **Test device: one spare real tado device** that is not part of the stock network (owner, 2026-11-16; until then "no test device yet", 2026-11-11). Its EUI-64 stays out of git. Never power up tanoclo's ESP32 emulator with its default configuration: it transmits on channel 26 (`tanoclo/esphome/tado_emulator/tado_emulator.yaml:47`) **[D]**.
8. **Listen-before-transmit stays on,** which also helps coexistence (`radio-runtime.md`).

## The bench unit's own stock configuration [V]

The backup shows the bench IB01 is configured for **channel 26**, the same channel as the active stock network (`tanoclo/patch_ib_firmware/extract_channel.js` on the external flash backup, 2026-11-11). Whenever its stock firmware runs, the bench unit therefore acts as a tado bridge on the protected channel, and if it ever belonged to the same home it may share that network's key **[I]**.

- **The bench unit no longer runs the stock firmware [V]:** the P1 image replaced it on 2026-11-11 (`make flash`, OpenOCD verify OK). The stock firmware only returns if the backup is restored with `tools/restore.sh` (`hardware.md`, "Restore tool (#104)"; it ran stock once more on 2026-12-20 for the round trip, then our custom state was restored).
- Re-plugging the ST-Link or a reset now starts our firmware, not the stock one. The CC110L keeps its register state across an MCU reset, so after a test that touched the radio, power-cycle the board so it returns to power-on defaults instead of the stock channel-26 configuration (reviewer request, done after P1).
- Stage P8.2 will run the stock firmware again on purpose (owner, 2026-12-07), with Ethernet behind a firewall: see `stock-capture-plan.md`.
- The backup and the proven restore (`tools/restore.sh`) bring the stock firmware back if needed; never restore it while Ethernet is plugged in, since it would reach the tado cloud through the laptop's NAT (see Ethernet section) **[I]**.

## Bench tools

- `docs/tools/read_ib01_system_areas.tcl`: option bytes, OTP, unique ID (read-only).
- `tools/bench/io_check.tcl`: drives the LEDs in a fixed order and logs button presses as pin changes; peripheral registers only, undone by the final reset. Keeps the stock firmware halted.
- `tools/bench/enc28j60_probe.tcl`: SPI2 SCK sweep, EREVID and free-pin sweep by hand from the debugger (#12). Restores every register it touches.
- `tools/bench/enc28j60_supply.tcl`: board VDDA from the MCU's VREFINT and SPI2 read success per SCK, with the ENC28J60 PHY on, then in power save, then on again (#31). Works before and after the firmware's bring-up: good reads are counted against a reference read at 187 kHz, either the reset values or the firmware's buffer layout. Halts only between two SPI2 transactions and restores every register it touches, the ENC28J60's bank select and RXEN included; the running firmware continues without a re-init **[V]** (2026-11-14).
- `tools/entropy/pa3_noise.py`: host analysis of raw ADC readings (#14): spread, block-to-block repeatability, autocorrelation, bit bias, SP 800-90B min-entropy estimates and health-test cutoffs (`design.md`, "Entropy: measurement"). Raw readings are read out of RAM over SWD by temporary firmware code, and stay outside git.
- `tools/sdr/chanscan.py`, `tools/sdr/frames.py`: channel activity and tado frame decoding.
- `tools/sdr/demod.py`: per-frame GFSK demodulator with sub-microsecond timestamps, carrier offset and MAC header fields (#26). Usage and accuracy: `bench-radio.md`, "Demodulator `tools/sdr/demod.py` (#26)".
- `tools/sdr/burstscan.py`: power-versus-time scan of a whole capture; every energy burst per channel must be a decoded frame, spill-over from a stronger channel, or is listed with duration, centroid, width and symbol rate. Used to confirm that a receive-only image emits nothing.
- `tools/sdr/ackgap.py`: Data end to Enhanced ACK preamble per frame from a `demod.py --csv` file, uplinks and downlinks apart, unanswered uplinks listed, each pair on host time and tagged when it falls in a TLS handshake from the RTT log (#18). Usage and results: `bench-radio.md`, "ACK timing (#18)".
- `tools/sdr/stockscore.py`: the stock network's delivery per 10-minute block from a `demod.py --csv` file of the stock channel (#20, abort rule 2 of `bench-radio.md`, "P7.1 channel 26, plan"): coordinator Data frames ACKed by their device, device uplinks ACKed by the coordinator, retransmissions, CRC failures (overlapping any frame, and overlapping one of ours), busy share and the listen-window busy rate LBT sees; our frames (bridge, spare device, 4048 us trains) apart from stock; the short-address check by hash; `--save-baseline` and `--baseline` for scoring a run against the baseline. No address is printed. Usage and result: `p71-results.md`, "P7.1 step 1 baseline result".
- `tools/sdr/p71ours.py`: our frames on the stock channel from a `demod.py --csv` file (#20, rule 3 of `bench-radio.md`, "P7.1 channel 26, plan"): wake-up trains and their step, ACK gaps both ways between the bridge and the spare device, beacons after Beacon Requests (`--beacons`), and any frame with the bridge's ACK fingerprint after a stock Data frame (`suspect answers`); receive-only, prints no address. Result: `p71-results.md`, "P7.1 runs A1 and B result".
- `tools/sdr/pan43check.py`: the #43 wake-up PAN test on air (receive-only, offline, no address printed): per unicast train the wake-up frames, their PAN bytes and destination class, and any answer within 30 ms. Result: `pan43-results.md`.
- `tools/sdr/repair42.py`: the #42 re-pair check on air (receive-only, offline): the `d/pair` trains against the CSL grid and any answer. Result: `repair42-results.md`.
- `tools/sdr/timedcap.py`: writes `rtl_sdr`'s output to a file plus `<file>.times.csv` (host time per byte offset, about every 0.1 s), for a capture without hopping.
- `tools/sdr/rttlog.py`: the RTT stream from OpenOCD's port 19021 with a host-time prefix per line; read-only.
- `tools/sdr/hs18place.py`: for the temporary #18 test image, places each bridge ACK inside a TLS handshake step, between steps or outside, from the RTT `rx: t` and `hs18:` ticks, and checks the tick against the air time. Usage and result: `bench-radio.md`, "ACK during a TLS handshake (#18)".
- `tools/sdr/burstzoom.py`: per-pulse close look at one stretch of a capture (edges, carrier, tone/sweep/FSK, -10 dB width, optional PNG), for bursts `burstscan.py` cannot explain.
- `tools/bench/flash22_force.py`: forces counter-log sector erases on the running bridge for #22, through the telnet port of the OpenOCD that `tools/rtt.sh` started: `mdw` reads and two `mww` writes (`ctr.next`, then `limit`), never a halt, reset or flash command. It forces only when a frame counter has been used since the last reservation and the previous lowering has been taken, checks the counter log's RAM state after every append, and stops on anything unexpected. Usage and the aim modes: its docstring and `bench-flash-update.md`, "Flash work during traffic (#22) result". With `--put-log` it aims at a downlink just queued (from the PUT driver's response lines), and with `--csl-state` it logs the coordinator's state and hold at each write (used in `bench-flash-update.md`, "Flash work during traffic (#22) rerun").
- `tools/bench/mac_check.py`: compares the bridge's Ethernet MAC (#39) with the owner's file `~/ib01-backups/original-bridge-mac.txt` without printing it. `neigh` lists `ip neigh` entries on the interface of the NetworkManager connection `bench` (via `nmcli`) (IP, state, and "the MAC file's MAC", "the placeholder" or "another MAC"). `lease` lists the dnsmasq-dhcp journal lines for either MAC (time, message, IP). `log FILE...` says whether a file holds the MAC in any common spelling. Read-only.
- `tools/sdr/flash22place.py`: places each uplink and the bridge's ACK inside or outside the forced flash windows of `flash22_force.py`'s log, from a `demod.py --csv` file and `timedcap.py`'s host times.
- `tools/sdr/flash22down.py`: checks each bridge downlink against the forces of `flash22_force.py`'s log: on air (wake-up frames in its train, the device's ACK) and in the RTT (`tx:` attempt, result, wake-up frames; `no ack` lines), per force and in total. No address is printed.

- `tools/update/upload.py`: the bridge's firmware update over the server session (#24): `info`, `upload`, `status` through tanoclo's `POST /api/send-raw`, `--docker tanoclo-ws` for the API's localhost rule, `--blind` while tanoclo cannot return the bridge's answers (#38). Sends to the bridge only through tanoclo, never on air. `design.md`, "Uploader and tanoclo (#24, #38)".

**Device traffic after a bridge restart (images from `0e55b6b` on, both server modes).** The bridge relays a server downlink only to a device it has heard in this boot (an uplink under our key, or a pairing), so overlay PUTs and other commands for the spare are refused right after a flash, an update or a `d/reboot` (`session: downlink for a device (...): not a device of our network ...: not relayed, nothing sent`), until the spare's first uplink of the boot (about every 12 min [I]). Wait for that uplink (an `rx:` line from the spare ending `to server`, since only a frame forwarded to the server makes it a member, `src/session.c:910` and `:1443` (`members_heard()`); or `PUT neighbors (mid ..., 1 device(s), ...)`) before starting traffic that needs downlinks (`design.md`, "Downlinks to our own network only").

## RTL-SDR uses

| Use | How | Settles |
| :--- | :--- | :--- |
| Find the stock channel | Power scan across 863-873 MHz, then demodulate to confirm sync word `D3 91` | Protected channel |
| Check our own transmissions | IQ capture, GFSK demodulation, sync and CRC check | P2/P5 bring-up |
| Crystal offset | Carrier offset of our frames against channel centre | #7 |
| ACK and beacon timing | Gap between the end of a Data frame and the start of our ACK, from the IQ envelope | #16, #28 |
| Stock reference timing | Receive-only on the stock channel | Comparison for #16, #25 |

Tools present: `rtl_test`, `rtl_sdr`, `rtl_power`, `rtl_fm`; Python with numpy and scipy for a small GFSK demodulator (50 kbps, deviation about 25 kHz, sync `D391D391`, `radio.md`). The `dvb_usb_rtl28xxu` kernel module must not claim the dongle; blacklist it if it loads.

**SDR captures stay out of git.** They contain the stock network's traffic. `.gitignore` and `tools/check-no-firmware.sh` refuse common IQ formats.

## Bench network

Tested 2026-11-11 without changing anything.

| Piece | Root? | Notes |
| :--- | :--- | :--- |
| Network | No | NetworkManager profile `bench`, **shared** mode, on `enp0s13f0u2u2` (USB adapter) since 2026-12-15, before that `enp196s0f0`. Verified with the bridge connected (2026-11-11) **[V]**: link up at **10 Mb/s half duplex**, laptop at `10.42.0.1/24`, NAT to Wi-Fi |
| Server address | No | Firmware connects to `10.42.0.1` directly, with that IP in tanoclo's TLS certificate. A DNS name would need root: `/etc/NetworkManager/dnsmasq-shared.d` is root-only **[V]** |
| Docker | **Once, done** | Owner ran `sudo systemctl enable --now docker` (2026-11-11). Daemon active and enabled, server 29.9.3, usable without sudo **[V]** |
| tanoclo port 988 | No | Ports below 1024 are privileged **[V]**, but Docker publishes them |
| Firewall | No | firewalld, ufw, nftables and iptables services all inactive **[V]** |
| ST-Link | No | udev rules with `uaccess` for 0483:3748 and 0483:374b are installed **[V]** |
| RTL-SDR | No | RTL2832U with R820T tuner found and opened by `rtl_test` as a normal user **[V]**; DVB driver blacklisted in `/usr/lib/modprobe.d/rtlsdr.conf` **[V]** |

**DHCP and DNS on the link (#13, 2026-11-14) [V]:** NetworkManager's dnsmasq serves the link: range `10.42.0.10-10.42.0.254`, lease 1 h, DNS and gateway `10.42.0.1` (its command line in `pgrep -a dnsmasq`; the lease the bridge got). Started with `--no-hosts`, it forwards other names to the laptop's upstream resolvers and answers DHCP clients' host names: `tado-bridge` resolves to the bridge's lease. The lease file (`dnsmasq-enp196s0f0.leases` then, `dnsmasq-enp0s13f0u2u2.leases` now **[I]**, in `/var/lib/NetworkManager/`) is root-only, but `journalctl` shows `dnsmasq-dhcp` DISCOVER/OFFER/REQUEST/ACK lines without root. `nmcli device disconnect enp196s0f0` removes only the laptop's address and keeps the PHY carrier up, so it does not simulate a cable pull. No `dig` on the laptop; a 30-line Python query does the cross-check.

**Interface change, 2026-12-15 [V].** The profile `bench` now uses a USB Ethernet adapter, `enp0s13f0u2u2` (details: `README.md`, "Project decisions"). Older records name `enp196s0f0`.

**Duplex [V]/[I]:** the ENC28J60 is 10BASE-T only and does not auto-negotiate, so the laptop falls back to half duplex. The link comes up even with the MCU halted, because the PHY starts on its own. The P3 driver must run the ENC28J60 in half duplex to match, or both sides must be forced to full duplex; a mismatch works but drops packets.

**ST-Link 3V3 supply, revisited (2026-11-16, #35) [V]:** under the owner's temporary exception (`README.md`, "Project decisions") the bench unit ran from the ST-Link 3V3 for entropy checks 2 and 3. VDDA measured 2.666-2.732 V by VREFINT. The ENC28J60 failed on every retry in one boot (ERXST `ffff`) and worked in another (session ready on attempt 2): marginal, not usable for Ethernet. VDDA is below the 2.7 V that x32 flash programming needs, so never flash on it. The exception is finished and the USB-only rule is back in force; the final state is USB, production image c2b9b4d verified.

**Supply with Ethernet connected [V]:** 3.20 V at the ST-Link with the PHY linked and the MCU halted. **Conflict (2026-11-14) [V]:** the board itself measures only 2.74-2.83 V by VREFINT in the same state, so the ST-Link figure is not the board voltage ("Power risk" above). The current draw that matters comes when the bridge transmits (P3). With the owner-changed supply the board reads 3.28-3.29 V with the PHY linked (core halted for the measurement, so not during a transmission; 2026-11-14) **[V]**.

**With Ethernet plugged in, a reset lets the stock firmware reach the tado cloud** through the laptop's NAT, and transmit on channel 26. The stock firmware has been replaced by the P1 image (2026-11-11 **[V]**); keep it that way.

**tanoclo in Docker on the link (#27, 2026-11-14) [V]:** tanoclo's `docker-compose.yml` publishes 988, 3111, 80 and 443 on all interfaces (`tanoclo/docker-compose.yml:34-51`), so a local override outside both repos binds them to `10.42.0.1` only. Nothing under `../tanoclo` is changed (`git status` clean).

- Override: `~/tanoclo-bench/docker-compose.override.yml`. Start with `cd ../tanoclo && docker compose -p tanoclo-bench -f docker-compose.yml -f ~/tanoclo-bench/docker-compose.override.yml up -d --build` (stop with `down`; add `-v` to drop the database). It uses `ports: !override` for `node` (988, 3111) and `nginx` (80, 443), all as `10.42.0.1:N:N`. The containers have `restart: always` (`tanoclo/docker-compose.yml`), so they come back after a reboot, still bound to `10.42.0.1`; Docker fails to publish if the address is missing.
- **The base compose file does not start as is [V]:** it bind-mounts `./ws-server` over `/app/ws-server` (`tanoclo/docker-compose.yml:33`), which hides the image's `node_modules` (`tanoclo/Dockerfile.node:3-10`), and the node container loops with `Cannot find module 'uWebSockets.js'`. The override drops that mount (`volumes: !override`) and uses the files baked into the image. Also, `nginx` mounts `./ssl`, which does not exist in the repo (`tanoclo/docker-compose.yml:48`); the override mounts the bench certificate directory there instead, so Docker does not create a root-owned `ssl/` in the tanoclo tree.
- The node container downloads an OTA web bundle and APK from `raw.githubusercontent.com` at start-up (log lines `[ota-sync]`); that uses the laptop's internet, not the bridge's.

**How TLS reaches the bridge [D]:** port 988 is a plain Node `tls.createServer` in `ws-server/lib/proxy-manager.js:110-113`, listening via a `net` proxy on `wsPort` (default 988, `tanoclo/ws-server/lib/config.js:47`) and forwarding to an internal uWebSockets server on 19880 that serves `/hw/v2` (`tanoclo/ws-server/server.js:283,402`; proxy `tanoclo/ws-server/lib/proxy-manager.js:146-147`). It takes its key and certificate from `SSL_KEY_PATH` and `SSL_CERT_PATH` (default `ws-server/certs/tanoclo_key.pem`, `tanoclo_cert.pem`, `tanoclo/ws-server/lib/config.js:50-51`); a per-client-IP certificate map `certs/ip_certs.json` is optional (`tanoclo/ws-server/lib/config.js:15-31`). No client certificate is requested. The server also reads `TADO_ROOT_CA_PATH` at start-up (`tanoclo/ws-server/server.js:80`, `tanoclo/ws-server/lib/config.js:52`); it only matters for the tado-cloud proxy mode (`tanoclo/ws-server/lib/proxy-manager.js:198`), which is off. The stock procedure clones tado's root CA and signs a leaf for `tanoclo.tado.lan` with a DNS SAN only (`tanoclo/patch_ib_firmware/clone_chain.sh:97-150`); our firmware does not patch the stock image, so the bench uses its own CA with an IP SAN. Design: TLS 1.2, P-256 ECDSA (`docs/design.md:155`).

**Bench certificate [V]:** all in `~/tanoclo-bench/certs/` (outside git; `bench-ca.key` is mode 600).

| Item | Value |
| :--- | :--- |
| Bench CA | `bench-ca.pem`, `CN=tado-bridge-firmware bench CA`, self-signed, P-256, CA:true pathlen 0, valid to 2046-11-09. SHA-256 fingerprint `E9:E9:0E:A4:59:40:56:AD:7D:CA:85:FF:BB:AD:F3:3C:96:4F:42:0A:8F:86:43:6E:0B:90:0B:DA:43:9F:18:9E` |
| Server leaf | `tanoclo_cert.pem` / `tanoclo_key.pem`, `CN=10.42.0.1`, **SAN `IP:10.42.0.1`**, P-256, serverAuth, signed directly by the bench CA, valid to 2046-11-09. Copies as `tanoclo.fullchain` / `tanoclo.key` for nginx |
| Trust anchor for P4 (#15) | **`bench-ca.pem`** (public part only; embed as a build or config value, `docs/design.md:156`). The firmware must verify the IP SAN `10.42.0.1`, not a DNS name. The leaf is sent without the CA; the chain is leaf plus anchor. Pinning the leaf instead would also work, but then every re-issue needs a new firmware. **Conflict (2026-12-19) [D]:** pinning this leaf alone would not work: mbedTLS trusts an end-entity certificate from its trust list only if it is self-issued (`vendor/mbedtls/library/x509_crt.c:2448-2470`), and the leaf is issued by the bench CA; host test `tests/host/test_tls_trust.c`, case "anchor = leaf", refused with `NOT_TRUSTED`. A self-signed leaf can be pinned (`install.md` step 3) |
| `tadoRootCA.cer` | A copy of `bench-ca.pem`, only so the server finds the file it reads at start-up |

The certificate validity runs to 2046, so a bridge with no real-time clock cannot fail on dates other than by having a wrong clock **[I]**; the firmware has no time source yet.

**Verification (2026-11-14) [V]:**

| Check | Result |
| :--- | :--- |
| `ss -ltnp` | Listeners only on `10.42.0.1:988`, `:3111`, `:80`, `:443`; none on `0.0.0.0` or `[::]` |
| TLS to `10.42.0.1:988` | `openssl s_client -CAfile bench-ca.pem -verify_ip 10.42.0.1`: `Verification: OK`, TLS 1.3 `TLS_AES_256_GCM_SHA384`, ecdsa_secp256r1_sha256; the leaf shows `IP Address:10.42.0.1` |
| TLS 1.2 as the firmware will use | `-tls1_2 -cipher ECDHE-ECDSA-AES128-GCM-SHA256`: negotiated, `Verification: OK` |
| `10.42.0.1:443` (nginx) | `Verification: OK` with the same certificate |
| The laptop's Wi-Fi address | 988, 3111, 80, 443: connection refused |
| Containers | `tanoclo-ws` healthy, `tanoclo-db` and `tanoclo-nginx` up |

**The bridge on `/hw/v2` (#15, 2026-11-14) [V]:** the WebSocket upgrade, auth and time from the bridge work, with the certificate and its IP SAN verified by the firmware. The bridge is registered with one `devices` row in the bench database. The database previously had no homes, users or devices. The row, how to remove it, and the `log_level` setting: `build.md`, P4 TLS. For packet captures on port 988, a throwaway sidecar in tanoclo's network namespace works without root on the host, with the captures kept out of git (`build.md`, P4 TLS). The bridge's TCP peer is Node inside the container itself; the host has no established socket for it.

Not yet tested: the laptop's VPN (`tun0`) interface, which is not covered by the bind but gets nothing because Docker publishes on `10.42.0.1` only **[I]**.

**NAT gives the bridge internet access.** Our firmware never contacts tado, but the stock firmware would try to reach the tado cloud if it ran with Ethernet plugged in. It is no longer on the board since P1 (2026-11-11), so this only matters after a restore. P0 runs with Ethernet unplugged anyway (`tanoclo/patch_ib_firmware/README.md:247`).

## Bench lesson: RTT after a restart into a different image (2026-12-10) [V]

After the over-the-air restart into build a2ab227, OpenOCD 0.12 `rtt start` without a new `rtt setup` reused the old control block address. It read garbage and wrote its read offset into the new image's RAM (the control block ID bytes), so the 1 KB up buffer filled and lines were lost (the first session's lines). Always run `rtt setup` again, ideally at the new address (`arm-none-eabi-nm`), or restart `tools/rtt.sh` fresh after an image change. A USB replug also drops the OpenOCD session: restart `tools/rtt.sh` and `tools/sdr/rttlog.py`. Same mechanism as the note in `bench-flash-update.md`, "Identity v2 image (#39): first flash" [I].

After a reset (OpenOCD reset run, 2026-12-10, [V]) lines are lost until OpenOCD has found the new RTT control block ("up-channel 0 not active"): most boot and TLV lines of the 09:45 run were missing. Host tcpdump is not installed on the bench host; interface counters sampled 4 times a second are enough for timing. A restart with reset code 0 and an empty neighbour table can come from disconnecting the SWD leads (09:41, owner).

## Bench lesson: RTT polling interval (2026-12-19) [V]

OpenOCD's default 100 ms RTT polling loses boot lines; `rtt polling_interval 1` before a reset captures the whole boot (`~/ib01-captures/srv-1219/notes.txt`, outside git).

## Bench lesson: stop OpenOCD before an OTA upload (2026-12-16) [V]

OpenOCD's `rtt stop` does not stop its polling of the target. Stop the OpenOCD process and the RTT reader before an over-the-air upload, and restart them afterwards with the new image's control block address (`nm build/tado-bridge.elf | grep ' cb$'`, then `rtt setup`; see the lesson above).

## Bench lesson: a flash over SWD leaves a restart gap for zone pushes (2026-12-10) [V]

After the SWD write of the #65 image (reset 14:39:41), the spare's first context-0 push (14:40:24) was not answered: the radio task's member set is empty after a restart and a device joins it only with its first relayed uplink (14:42:32). Before judging a zone-plane change by the sync icon, wait for the spare's first relayed uplink, or turn the wheel once and then push again. The gap goes away with the device list in flash (P10 stage 1) [I]. Details: `radio-runtime.md`, "Zone plane (#65)".

P10 stage 3 bench log (2026-12-10): `test-bench-p10.md` (split off: this file is at the 256 KB size limit of `tools/check-no-firmware.sh`).

## Bench lesson: stopping tanoclo-ws takes the portal down (2026-12-20) [V]

Stopping `tanoclo-ws` in the tanoclo CT to keep a candidate from confirming (rollback test) also took the owner's portal behind nginx down with 502 (17:04:51 onward). Warn the owner first, or block only the bridge's connection. The bench bridge now runs the v0.1.0 release binaries (`release-pass-v0.1.0.md`).
