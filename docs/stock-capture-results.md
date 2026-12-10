# Stock firmware capture through tanoclo (P8.2), results

Results of the steps in `stock-capture-plan.md`. Work files stay outside git: `~/ib01-backups/p82/` (patched image, cloned chain, notes) and `~/ib01-backups/p82-before/` (state before step 3, with `README.txt` and `SHA256SUMS`). They are cited by path only; no keys, serials, EUI-64, MACs or firmware bytes are recorded here.

Tags: **[V]** measured on the bench, **[D]** documented or read from code or disassembly, **[I]** our inference.

## Step 0: desk work (#50, 2026-12-07)

- **Patched stock image** built offline with tanoclo's `patch_ib_firmware` pipeline from the P0 backup (`hardware.md:227-274`; its `a/` and `b/` reads are identical) [V], in `~/ib01-backups/p82/`.
- **Endpoint:** `ws://ingress.tado.com:443/hw/v2` replaced by `ws://tanoclo.tado.lan:988/hw/v2`, same length (31) [V]. `tanoclo/patch_ib_firmware/patch_endpoint.sh` needs exactly 25 characters for the host part, so an IP literal is not possible [D].
- **Trust anchor:** tanoclo clones tado's root (same DN, dates, P-256) into a new key and builds an intermediate and a leaf for `tanoclo.tado.lan` (`tanoclo/patch_ib_firmware/clone_rootca.sh`, `clone_chain.sh`) [D]. The bench CA is not used.
- **OpenSSL 4.x:** `clone_rootca.sh` fails there because self-signed certificates get no AKI [V]. A local variant forcing `authorityKeyIdentifier=keyid:always` and searching a serial that gives exactly 639 bytes of DER was used; tanoclo itself is unmodified. Note for #38 / P9 [I].
- **tado root CA** taken from the backup: `CN=tado RootCA, O=tado GmbH`, valid 2019-02-07 to 2039-02-02; it matches the hash hardcoded in `tanoclo/patch_ib_firmware/read_patch_flash.sh` [V].
- **Name resolution:** NetworkManager shared-mode dnsmasq, conf-dir `/etc/NetworkManager/dnsmasq-shared.d/`, entry `address=/tanoclo.tado.lan/10.42.0.1` (installed by the owner) [V].
- **Firewall:** nft table `inet p82_isolate`, forward hook priority -100; on `iifname enp196s0f0` accept only `ct original daddr 10.42.0.1` ports 80, 443, 988, 3111, drop the rest. Not persistent (loaded by the owner) [V].
- **tanoclo trust store:** `TADO_ROOT_CA_PATH` (`tanoclo/ws-server/lib/config.js:52`) points at a copy of the bench CA in the bench certs dir [D]. P8.2 uses a compose override with a separate certs dir (cloned chain + real tado root), so our own firmware cannot connect while it is active [I].
- **Proxy mode:** the proxy toggle in the setup portal reboots the bridge (`tanoclo/ws-server/api/routes/setup/homes.js:73-85`) [D]; P8.2 sets `homes.is_proxied` / `proxy_logging` by direct SQL instead. Proxied frames are logged only at `log_level` debug (`tanoclo/ws-server/lib/proxy-manager.js:244-288`) [D].
- **Proxy firmware block:** `proxy-manager.js:274-306` is unconditional, but lets through unparsable frames and path-less answers without a cached MID [D]. Hence the capture C guards in step 2.

## Step 1: save the current state (#51)

- State saved to `~/ib01-backups/p82-before/` (`README.txt`, `SHA256SUMS`) [V].
- tanoclo's `dump_external_flash.tcl` fails the RAM stub's JEDEC check unless the radio CSn (PA4) is driven high after `reset halt` (the #28 issue; block copied from `tools/identity/identity.tcl:113-125`) [V]. The same applies to `program_external_flash.tcl` [V].
- Internal SWD bulk reads dropped a 32-bit word in 7 of 9 reads [V]. Partly explained later by a second Claude session using the same ST-Link at the same time [V]. The reference copy was confirmed with on-target `verify_image` (CRC) [V].
- Our external records seen: IDN1 v1/v2 at `0x100000`/`0x101000`, NET1 at `0x102000`, counter log at `0x104000`, BOT1 at `0x106000`/`0x107000`, TFW1 slot headers at `0x000000`/`0x080000` [V].

## Step 2: review (#52)

`fw-reviewer`'s first verdict: **not safe**.

**Stock bootloader** (offline disassembly of the backup's `0x0000-0x3FFF`) [D]:

- An image descriptor is a 256-byte record: `u16 crc | u8 seq | 0 | u16 magic | u16 version | u8 flags | zeros`; crc = CRC-16/CCITT, init `0xFFFF`, over bytes 2..255.
- Internal descriptor table at `0x8000-0x8FFF` (16 records, wraps). The bootloader skips records with a bad crc and takes the newest seq.
- tanoclo's `check_firmware.sh` writes a 16-byte record at `0x8D00` treating bytes 0-3 as a 32-bit sequence, so its crc fails and the bootloader ignores it; `patch_crc.sh` writes the image CRC to `0x8D04` only.
- Result: the patched image is graded CRC-bad and the bootloader installs a valid SPI slot instead: slot A (`0x000000`, `0x60000` long; holds older firmware `0x0f07`) or slot B (`0x080000`; 92.1) [D][V]. tanoclo assumes slot A at 128 KiB, which is wrong for this bootloader [D][V].
- With tanoclo's flow on this unit, the bootloader would have replaced the patched image with the unpatched old `0x0f07` (cloud endpoint) [I].

**Fix used:** internal descriptor at `0x8700` updated in place (magic = new image CRC `0xc03c`, record crc recomputed), `0x8D00` left blank, external flash = unmodified stock backup. Corrected internal image sha256 `c122081131def3cb43ac6784d8586e83982c230c8b5657c76e49f9bfbebd0985`; 236 bytes differ from the backup: `0x8700-0x8705`, endpoint `0x59CFE-0x59D11`, CA `0x5A001-0x5A26E` [V].

**Conditions:** reviewer conditions C1-C7 applied for step 3. For later steps:

- Capture C: stop at the first PROXY BLOCK or any Block1/Block2 downlink; time-boxed; the spare off during C, or C before B.
- Step 6 must not reuse frame counters: restore the external flash with `0x102000-0x105FFF` blank, or do a network factory reset.

Notes for tanoclo (#38): the descriptor CRC bug and the slot A address.

## Step 3: flash the stock image (#53, 2026-12-07)

- The first two external writes failed on SWD errors: another Claude session's OpenOCD used the same ST-Link and killed one of our writes [V]. The retry procedure was re-reviewed (one ST-Link user, checked before every run).
- **External flash:** full 2 MB written at 480 kHz and read back (two reads agree per chunk, 4 re-reads), byte-identical to the stock backup [V].
- **Internal flash:** `write_image` failed twice mid-way in the flash algorithm ("corrupted fifo read pointer", "communication failure"), at 480 and 1800 kHz, with no other user [V]. The owner replugged the ST-Link and power-cycled the bridge; the stock bootloader then ran and rewrote sectors 2, 5 and 6 [V]. A sector-by-sector write with `verify_image` per sector and up to 3 tries then succeeded; the whole-image `verify_image` passed [V].
- **Lesson:** the bench SWD link drops data at times; flash per sector with CRC verify (`hardware.md`, Handling) [I].
- `reset run` at 18:56:58 UTC. The stock bridge got `10.42.0.162` by DHCP and connected to tanoclo (`DEV_NEIGHBORS` every 10 s, 0 neighbours) [V]. Its session dropped at 18:59 and came back at 20:50 by itself; the cause is under study in capture A (#54).

## Capture A (#54)

Source for this section and the next two: `~/ib01-captures/p82/captureA-findings.md` (outside git; raw values masked there, not repeated here). Section names below refer to that file. tanoclo ran at `debug` from 21:15:22 UTC; a tcpdump sidecar covered the TLS port and the plaintext WebSocket behind tanoclo's TLS front (findings, "Sources").

- **The 18:59-20:50 drop was the bench, not the firmware [V]:** the laptop lost its bench Ethernet, both USB devices and mains for 98 min; the bridge rebooted in that time (Message IDs jump, new `auth/token`) (findings, section 1).
- **Session start after a boot is `POST auth/token` alone [V]:** TLV 0x0260 (12 B, serial) + TLV 0x0007 (16 B), options 11 `auth`, 11 `token`, 12 = 42, no option 2048, TKL 0. Answer 2.05 with 0x025E (8 B) + 0x025F = 1440. No `auth/key` and no `GET time`, at three boots, one of them a commanded reboot seen at `debug` (findings, sections 2 and 8).
- **TLV 0x0007 is a per-device constant [V]**, the same 16 bytes over every boot; the spare's differs. It is likely a device credential [I] (findings, sections 2 and 11).
- After `auth/token`, within ~0.1 s: `PUT d/<IB>/neighbors` (Block1 0x02), `PUT fw/state` (10 TLVs), `GET config` with ETag and Block2 0x03, `PUT sen` (0x0160), `PUT err` (0x01a3), and `PUT act` (0x01fc) when pairing is on. Option 2048 (session token) on every request after `auth/token`; the bridge never sends option 7; its own requests have no CoAP token (TKL 0) [V] (findings, section 2).
- **The config ETag survives reboots [V]:** the bridge sends the ETag of the last config it received; 2.03 then (findings, sections 2 and 8).
- **Idle traffic [V]:** `neighbors` every 10 s for ~80 s after a start or network change, `err` when flags change (bit 1 set ~3 min after boot with no devices, cleared when the spare paired), `sen` now and then; otherwise only WebSocket pings. Quiet periods are idle, not stalls (findings, sections 2 and 10).
- **Reconnect without reboot [V]:** SYN ~3 s after the server went away; first CoAP message 8.9 s after SYN is a `PUT err` with the old token in 2048 (no login); bit 21 of 0x01a3 set only in that first report [V], meaning probably "connection lost" [I] (findings, section 3).
- **TLS [V]:** TLS 1.2, one suite 0xC02B, secp256r1 only, signature 0x0403 only, ec_point_formats; no SNI, MFL, ticket, EMS, renegotiation_info or ALPN; empty session ID. Client key exchange 3.9-4.9 s after the server flight (findings, sections 4 and 8).
- **HTTP upgrade [V]:** `GET /hw/v2 HTTP/1.0`, lower-case `host:` with port, `User-Agent: thsq.io 0.1`, `Sec-WebSocket-Protocol: binary`, and a fixed `Sec-WebSocket-Key` (the RFC 6455 example value, the same after a reboot) (findings, sections 4 and 8).
- **WebSocket [V]:** a PING every 30.0 s regardless of traffic; every bridge frame masked with key 00000000; no CoAP keepalive (findings, section 5).
- **Frame header [V]:** every bridge-to-server frame, own or relayed, has field_a/b/port/c = 3/2/5683/5; tanoclo and the cloud send 4/2/5683/5. A downlink with 0/0/5683/0 was dropped silently; the same request with 4/2/5683/5 was answered (findings, sections 6 and 7).
- **Commands [V]** (all to the bridge's own address; every answer a piggybacked ACK, token echoed, option 12 = 42, 6-10 ms): `PUT d/identify` 2.04; `GET d/info` 4.04 (with or without option 7); `GET d/rfkey` 2.05 with one TLV 0x0003 of 16 B (the network key); `POST d/reboot` 2.04, reboot 5-12 s later (findings, sections 7 and 8).
- Like ours before #16, the stock bridge delays its TCP ACKs past tanoclo's 200 ms RTO [V] (findings, section 3).
- Differences from our firmware: findings, section 12, summarised in `server-api.md`, "Stock bridge behaviour (P8.2 capture, [V])".

## Proxy test, 2026-12-07 21:26-21:35 UTC (part of #56)

Run by the main session: `is_proxied=1`, `proxy_logging=1` for home 1, tanoclo-ws restarted at 21:26:00, reverted at 21:35:05 (findings, section 9).

- The bridge resumed with tanoclo's token in option 2048; **the cloud answered both `PUT err` with 4.01** (no options, header 4/2/5683/5). The bridge did not log in again for 8 min; only pings [V].
- After an SWD reset (21:34:23), **the cloud accepted the stock login at once (224 ms): `POST auth/token` with 0x0260 + 0x0007, no `auth/key` before it; 2.05 with 0x025E (8 B) + 0x025F = 1440** [V].
- The cloud then answered the start-up burst (2.04s; `GET config` 2.05 with a new ETag, Block2 0x03 and TLVs 0x0143, 0x015c, 0x016a, 0x0158) and sent `GET d/rfkey` (option 7 = ffff, 12 = 42, as tanoclo's form). The bridge answered in 4-10 ms, but the cloud resent the GET twice with the same MID [V].
- **Why:** tanoclo's proxy forwards only the bridge's requests, never its responses (`tanoclo/ws-server/lib/message-router/index.js:236`, `if (proxyWs && !isDownlink && isReq)`) [D]; so the network key did not leave the bench through tanoclo [V from code and the resends]. In capture C, every cloud request to the bridge will look unanswered from the cloud's side [I].
- For P8.1 (#44): our firmware's serial-only `auth/key` was never answered because the cloud expects `auth/token` with TLV 0x0007 [I]; 0x0007 cannot be produced for a unit without reading it from that unit's stock image or flash [I].

## Capture B (#55)

The spare paired to the stock bridge (pairing run by the main session; analysis of the same pcaps and log) (findings, "Capture B", B1-B3).

- **Pair request:** tanoclo's `POST d/I/IB0000FT0100<digits>/pair` (dur 300) → **ACK 2.05**, token echoed, option 12 = 42, no payload, 12 ms; `PUT act` 0x01fc = 1 followed 3.1 s later. The close (dur 0) → 2.05, then `act` 0x01fc = 0 [V].
- **Found report [V]:** `POST d/I/IB0000FT0100<digits>/pair/found` (Uri-Path `d`, `I`, `IB0000FT0100` + the bridge serial's digits, `pair`, `found`), TKL 0, options 12 = 42 and 2048; payload 36 B: tag `05` len 16 (the joiner's fe80 address) + tag `06` len 16 (**the network key, in plaintext**, the same 16 bytes as the `d/rfkey` answer). Sent 28 s after the window opened and again 10 s later with a new MID; tanoclo answered 2.03 both times.
- The window stays open for its full duration after a join [V]. The bridge's `neighbors` lists the joiner from 10 s after `found` (0x01d1 with nested 0x01d2) [V].
- **The spare's login [V]:** relayed `POST auth/token` with 0x0260 + its own 0x0007; first refused 4.01 (whitelist), accepted 15 min later; then one request per ~1 s: `fw/state`, **`GET time`**, `GET config`, `GET lock`, `PUT sen`, `act`, `mnt`, `err`, `fallback`. So devices do `GET time`; the bridge does not. Idle baseline afterwards: one `sen` about every 12 min.
- **Relaying [V]:** device uplinks reach the server with the device's fe80 address and header 3/2/5683/5, CoAP unchanged. No server-originated request to the spare was sent, so downlink relaying (wake-up, timing) was not observed.

## Capture C (#56)

**Done 2026-12-08 07:14-07:30 UTC [V]** (`~/ib01-captures/p82/captureA-findings.md`, "Capture C (#56)", sections C1-C7). Owner approval 2026-12-08 ("Do C"). Proxy on for home 1 at 07:14:52, SWD `reset run` at 07:14:56; the owner shortened the time box from 30 to 15 min; stopped 07:30:28 (proxy off, tanoclo restarted).

- **Guards:** zero `PROXY BLOCK`; no frame with `fw` in its path except the bridge's own `PUT fw/state`; no Block1 or large payload from the cloud [V] (findings, "Capture C", guards).
- **Login:** the bridge logged in to the cloud at 07:15:18 with `POST auth/token` (0x0260 + 0x0007), answered 2.05 in 55 ms [V] (C1). The cloud's `config` for the bridge names the owner's imported home (0x015c) and RF channel 26 (0x016a) [V] (C1).
- **The spare:** seven 4.01s with its tanoclo-issued token, then it logged in to the cloud by itself at 07:16:05 (2.05). The cloud sent the spare only ACKs [V] (C2).
- **Cloud requests to the bridge:** one `GET d/rfkey` and three `POST d/I/IB0000FT0100<digits>/pair` with payload `01 04 00000000 02 01 00` (tag 0x01 = 4-byte duration 0, close pairing; tag 0x02 = 0). Each CON sent 5 times (first timeout 5.3-7.3 s, doubling), then the cloud gave up. The resends happened only because tanoclo's proxy drops the bridge's responses, so the network key never reached the cloud [V] (C3).
- **Connection:** bridge PING every 30 s; the cloud never closed the session [V] (C4).
- **After the stop:** tanoclo queued `d/identify` for the spare (07:30:42, 07:33:34; it keeps only the latest for a sleeping device). The spare woke at 07:34:35, the stock bridge relayed the request (header 4/2/5683/5, option 7 = ffff) and the spare answered 2.04 with the same MID and token plus option 12 = 42, 1.87 s later. The owner confirmed the spare signalled. MIDs and tokens pass through unchanged [V] (C5).
- **Wrap-up:** capture logging stopped 07:37:56, `log_level` back to `info`, node recreated with the P8.2 override 07:38:02; the bridge resumed on local tanoclo at 07:38:11 with the cloud-issued token [V] (C7).
- **Rows 14 and 23** (`open-questions.md`): row 14 gets the cloud's CON retransmission schedule and MID preservation; row 23 not answered, no firmware traffic in 15 min [V] (C6).

## Step 5 (#57): write-up check (2026-12-10)

The write-up was done piecemeal during steps 1-7. Checked against the issue body [I]: `server-api.md`, "Stock bridge behaviour (P8.2 capture, [V])" holds the stock behaviour tagged [V]; `open-questions.md` rows 10-13 are answered and row 23 is recorded as still open (no `d/fw` in capture C); the P8.1 gate (#44, `direct-cloud-plan.md` stage 0) carries the real login and our own use of it since #59; results are in this file. One stale line fixed: row 11 said where the device keeps 0x0007 was open, but `design.md:169` answers it [V]. No conflicts between sources found.

## Step 6 (#58): back to our firmware (2026-12-08/09)

**Internal flash [V].** Bootloader `ed7fce09` + application `71c9d0cc` (#59 batch 1, `fw-reviewer` "safe to flash" 2026-12-07). Whole 128 KB sector writes over the bench SWD link failed in 4 sessions in a row, also after an ST-Link replug and a power cycle (the erase seems to complete, the link drops during the wait or the write). What worked: 4 KB pieces with `flash write_bank` plus an on-target CRC per piece, at 480 kHz; 3 of 28 pieces needed a retry; sector 5 was already blank, so no erase. 480 kHz holds only if the target's reset-start event is overridden (`stm32f4x.cpu configure -event reset-start {adapter speed 480}`); otherwise `reset halt` raises 2000 -> 1800 kHz. The procedure was reviewed by `fw-reviewer` (safe to run) with conditions M1 skip the erase if the sector is blank, L1 `verify_image_checksum` only, L2 check FLASH_CR/SR after an erase error, L3 reset-handler piece written last. Sector 6 keeps patched-stock leftovers (unused; the application ends at 0x0803BC84; it holds no network key). Scripts and logs: `~/ib01-backups/p82-after/`.

**External flash [V].** Restore image = the external flash saved before P8.2, with 0x102000-0x105FFF blank (reviewer condition: no frame-counter reuse). tanoclo's `program_external_flash.tcl` and `dump_external_flash.tcl` abort on a single failed `read_memory` (after about 25 sectors or 166 chunks). A resumable `ext-resume.tcl` (work area 0x20010000, RAM buffer CRC, stub CRC, read-back CRC per 4 KB sector, then a second read-only pass; `fw-reviewer` safe to run) wrote all 2 MB with one retry. An independent two-reads-agree read-back matched the sha256 (24 single-read MISO mismatches in 347 chunks, all resolved by re-reads).

**Server [V].** tanoclo is back on the normal bench configuration (P8.2 override removed, proxy off). Boot 2026-12-08 19:49 UTC: identity v2, no network record, DHCP, TLS 1070 ms, `auth/key` + `auth/token` + `GET time`, session ready after 1100 ms; tx 0.

**Pairing, 2026-12-09 [V].** The owner held PC15 at 07:12:56.99 UTC (capture `~/ib01-captures/pair58b/`; baseline run without a press `~/ib01-captures/pair58/`: tx 0, nothing of ours anywhere).
- Network seq 1 created on channel 16, PAN abcd; Enhanced Beacon 4056.3 us after the end of the spare's request (n=1; #28 range 2.4-7.4 ms); PAIRED 07:13:12; found 2.03 in 5 ms. Only 1 beacon, and it answered the spare (requests from others: 0).
- Our ACK 225.9 us median (225.3-226.1, n=22). Bridge +5348 Hz = +6.17 ppm against the dongle, about +0.3 ppm against the stock coordinator.
- Airtime peak 8869 of 30000 ms/h; acks failed 0; heap minimum 8560 B.
- Channel 26 (view B, 15.5 % of the window, 142 s of run): 0 frames with our address. The wake-ups there are the stock coordinator's (3993 us step, -21 dBFS, against ours at 4051 us, +1 dBFS). The spare's 52 B broadcasts on 26 occur only before the button press (its own search).
- Off channel 16: channel-12 copies of our frames are a dongle distortion artefact (coincident within 3 us, 42 dB weaker, 59 kHz deviation against 25.4 kHz). 978 channel-9 bursts while our tx counter was 0 belong to another user.
- Recommendation **[I]**: lower the SDR gain by about 10 dB or move the dongle (wake-up trains clip it).

**Left loaded on the bench PC (owner-managed, harmless):** nft table `p82_isolate` and the dnsmasq entry `p82-tanoclo.conf`; the owner may remove them.

Step 6 closes #58.

## Step 7 (#59), first batch

Commits 2a8b359, cd1c89c, e75a3de, 3cee8ac, dba21c2 bring the firmware closer to the stock bridge's observed behaviour (`server-api.md`, "Stock bridge behaviour", "Aligned by #59") **[I]**:
- uplink frame header field_a/b/c 3/2/5, own and relayed frames (`src/relay.h`, `relay_frame_header()`); downlinks still taken with any values;
- answers built by `coap_reply()` carry option 12 = 42 (not `b/fw`);
- `d/identify` 2.04 (LED blinks 5 s), `d/info` 4.04, `d/reboot` 2.04 and a restart 5 s later (`src/bridge_cmd.c`); `d/rfkey` deliberately unanswered;
- remote pair request answered 2.05 + option 12;
- joiner report on `d/I/IB0000FT0100<digits>/pair/found` (`pair_remote_segment()`), 77 bytes, address only.

**Review:** fw-reviewer verdict **"safe to flash"** (2026-12-07): 0 critical, 0 high, 0 medium, 3 low (two of them in `design.md`, "Server reboots during the test window"). Rebuild identical. Application sha256 `71c9d0ccc441f4a0c90901edeb067c1fa398b4f9dc29a512c61e9e7f9b6201f8`, 179332 B; bootloader `ed7fce09...` unchanged. **Not flashed yet:** that is step 6, with the owner.

**Owner decisions (2026-12-08)** (feature-parity goal of 2026-12-07: our firmware matches the stock bridge's observable behaviour). Planned, not built yet:
1. Login: use the stock login everywhere (tanoclo and cloud): only `POST auth/token` with TLV 0x0260 (serial) + TLV 0x0007 (16 B per-device credential), no `auth/key`. Needs 0x0007 from the unit's backup and an identity record v3 (storage format change, `fw-reviewer`). Where stock keeps 0x0007 is being searched. If it cannot be found, the fallback is the current login.
2. Answer `GET d/rfkey` always, as stock: 2.05 + TLV 0x0003 (16 B network key), to any server (tanoclo and cloud). This fixes tanoclo's nightly 03:15 RF Key Broadcast.
3. Found report as stock: `05 10` + joiner address + `06 10` + network key.
4. Implement all six stock own uplinks (neighbors, fw/state, GET config with the ETag kept over reboots, sen, err, act), staged: act and neighbors first, then err, then fw/state and config, sen when its meaning is known.
5. WebSocket: keep our details (max_fragment_length kept for RAM; HTTP/1.1 headers, random key and mask kept), but change the ping to a fixed 30 s interval regardless of traffic, as stock.
6. Keep `GET time` after login (used for certificate date checks and logs). With decision 1 the login becomes `auth/token` then `GET time`.
7. Add option 12 = 42 on our own requests; keep our non-empty CoAP token (stock uses TKL 0).

Status 2026-12-08: 1, 6 and 7 built and host-tested (identity record v3; login and option 12 in `src/session.c`, `src/session_req.c`), not yet reviewed or flashed; 0x0007 found at the stock configuration page + 0x5a in the internal flash [V] (`design.md`, "Implementation: identity record v3 and the stock login (#59)").

Status 2026-12-09: 2, 3, 5 and the first stage of 4 (act, neighbors, err) built and host-tested, not yet reviewed or flashed: `d/rfkey` answered (`src/bridge_cmd.c`, key copy `link_net_key()`); found report with option 12 and the key, twice 10 s apart (`src/pair_found.c`); ping every 30 s on a fixed phase (`src/ws_ping.c`); own uplinks (`src/report.c`). `fw/state`, `GET config` and `sen` remain; what each needs: `server-api.md`, "Own uplinks (#59)".

**Owner decisions (2026-12-09, #59):** `GET d/<IB>/config`: send it after the login as stock does, with the ETag of the last config received, kept over reboots in a new storage record (storage-format change, `fw-reviewer`); only log the TLVs of the answer (0x0143, 0x015c, 0x016a, 0x0158, ...), never act on them, never retune the radio from 0x016a. `PUT fw/state`: deferred until the research on each TLV's meaning is done; the owner will be asked again. Both not built yet. Batch-2 review nits fixed in 413c5c2 (found report: second copy timed from the first one's send) and 617131f (found RTT lines, act row, d/rfkey answered).

### Step 7 (#59), bench check 2026-12-09 [V]

Image of commit 2031f9c (application sha256 `d01591c3...`, 184012 B) on the bench bridge. RTT captures in `~/ib01-captures/v3check/` (outside git).

- **Flashing:** internal SWD flash writes of this image failed repeatedly (link drops on erase and program, also at 240 kHz; logs in `~/ib01-backups/p82-after/app59/`). Recovery without SWD writes: with the sector 4 vector table and descriptor blank, a USB power cycle made the bootloader's rescue path install daf346f4 from external slot 0 (SHA-256 checked) and run it. Then `tools/update/upload.py --docker tanoclo-ws upload --watch` sent the 2031f9c build over the air of the server link: 181 blocks in 22.8 s, restart into TESTING, CONFIRMED by itself after 60 s, previous image daf346f4 kept.
- **Identity v3:** `tools/identity/provision.sh` wrote slot A seq 3, version 3 (the tool notes: version 2 seq 2 kept for pre-#59 firmware, no version 1 left, so pre-#39 firmware finds none). Its status poll afterwards failed on an SWD read error, but the boot log after a USB power cycle shows `identity: record seq 3, version 3: ... Ethernet MAC set, auth/token credential set`: the write had completed. The network record seq 1 (spare paired earlier the same day) survived and the frame counter continued.
- **Stock login:** tanoclo's `devices.field_0007` for the bridge was set to NULL and tanoclo-ws restarted; the bridge reconnected and tanoclo stored a 16 byte value again within 4 s (only an `auth/token` carrying TLV 0x0007 sets it), so the bridge logs in as the stock bridge. The fallback login (version 2, option 12 on auth/key, auth/token and GET time) also worked earlier the same day (fw-reviewer low finding L1 of the v3 review, answered).
- **`GET d/rfkey`:** sent by tanoclo's `POST /api/devices/<serial>/rfkey/refresh` to the bridge's own address (checked in the database); RTT: `session: GET /d/rfkey (mid db8e): 2.05 with the network key (16 bytes, not logged) sent`.
- **Own uplinks:** `PUT neighbors` with 1 device, 1 block, 2.04 in 4-6 ms, every 10 s after login; tanoclo logs the topology with neighborsCount=1 (the spare). `PUT err` after a reconnect: flags 00200000, then 00000000, both 2.04 in 4-5 ms (matches stock's sequence). `act` not exercised (no pairing window since the flash).
- **Not checked separately:** WebSocket ping every 30 s, found report with the key.
- **Lesson:** on this bench prefer the over-the-air path for application images; SWD only for what needs it (`hardware.md`, "Handling").

### Step 7 (#59), bench check 2026-12-10 [V]

Third batch (commits 2031f9c..a2ab227: `fw/state`, `sen`, `GET config` with the ETag record) reviewed and put on the bench bridge. RTT captures outside git (`~/ib01-captures/`).

- **Review [D]:** `fw-reviewer` 2026-12-10: "safe to flash" for 2031f9c..a2ab227; default app sha256 `9c33b46c...` (190172 B, build id a2ab227), bootloader `ed7fce09` unchanged; reproducible build; 0 critical, high or medium findings. Lows: the update task stack (estimated 180-200 words free); a session start skips the config backoff after a failure (bounded, as stock). Nits: `etag_port_area(false)` always restores the records area (`src/store_port.c:695-697`); known 1-4 B config TLVs print their value (home id in RTT); a future ETag record v2 is lost on downgrade (documented). The tanoclo 5.04 concern is cleared: every `d/<IB>/...` uplink refreshes `last_contact` (`tanoclo/ws-server/lib/message-router/index.js:536`, `tanoclo/ws-server/lib/db-devices.js:365-373`).
- **Over-the-air update [V]:** 08:18:06 CET, 187 blocks in 23.8 s, restart, self-confirmed after 60 s; status run `9c33b46c` confirmed, tries 0, previous `d01591c3`. tanoclo-ws and nginx had been stopped since 2026-12-09 18:47 CET and were restarted with the owner's OK before the update.
- **OTA boot [V]:** TRANSMIT image, channel 16, build a2ab227, reset RCC_CSR 14000002 (SOFTWARE, PIN), identity seq 3 v3, `etag: no config ETag record`. The first session's lines were lost (lesson in `test-bench.md`). tanoclo database after it: `current_fw_version` 1000.0, `fw_build_id` a2ab227, `field_0180` 4, `014c` 1, `01a0` 8, `003b` 14, `0036`/`003c` 10, `0035`/`0039` 1000.0. The ETag was written in that session (next boot: `etag: record seq 1: config ETag of 8 bytes`); flash totals: cycles 7, longest 82492 us, gave up 0.
- **Warm reset (OpenOCD reset run, 08:21:05) [V]:** etag seq 1, 8 B; network seq 1, channel 16, frame counter 32768, reserved below 36864; RX 866324156 Hz; slot headers cand `9c33b46c`, prev `d01591c3` (banner and slots say "fw 0" = FW_VERSION 0, reported as 1000.0). Burst in stock order: PUT neighbors 2.04; PUT fw/state (run 1000.0/14, cand 1000.0/10, prev 1000.0/10, build a2ab227, reset 4 first) 2.04 in 4 ms; GET config with the 8 B ETag -> 2.03 in 12 ms, "config unchanged; ETag kept"; PUT sen 2.04; PUT err 2.04. No new etag write; minute stats overflow 0, acks too late 0, gave up 0.
- **USB power cycle by the owner (reconnect 07:24:07 UTC) [V]:** tanoclo `field_0180` = 0 (reset code 0 as stock after power loss), version 1000.0, build a2ab227.
- **Stack words never used (radio/net/hk/update) [V]:** 530/804/332/170 (OTA boot), 566/806/332/170 (warm); before (`d01591c3`) 532/840/332/261; heap minimum 8560, unchanged. Update 170 passes the stop rule (>= 100).
- **Longer run after the power cycle (session start 07:24:07 UTC; RTT `~/ib01-captures/p59/batch3-rtt.log`, not in git) [V]:** `PUT sen` (0x0160, 2 values) answered 2.04 at 07:39:15, 07:54:31 and 08:10:03 UTC: gaps 15 min 08 s, 15 min 16 s, 15 min 32 s, inside stock's 900 + (uptime mod 300) s rule. The `GET config` hourly re-check came at 08:24:07 UTC, exactly 3600 s after the session start: 8 B ETag sent, 2.03 after 7 ms, "config unchanged; ETag kept". The alive line at 08:24: heap free 11816, minimum 8560; stack words never used 530/806/332/170, unchanged.
- **Not yet seen on the bench (state after the first checks; the later ones are in "Step 7 (#59), bench check 2026-12-10, second part"):** the 2.05 config path in RTT, `act`, the WebSocket 30 s ping, the key in `found`, the second `found` copy at 10 s.

### Step 7 (#59), bench check 2026-12-10, second part [V]

Image a2ab227 (as above). RTT `~/ib01-captures/p59/batch3-rtt.log`, outside git; all times UTC 2026-12-10.

- **Pairing window, `act`, `found` [V]:** the owner factory-reset the spare and held the pair button 1 s (spare in pairing mode), re-pairing on channel 16. 08:55:56 window open for 600 s on channel 16; `PUT act` (pairing on) answered 2.04 after 4 ms. Beacons seq 21 and 22 went to the target; STX 3918 us after the request (window 2400-7400 us). 08:56:18 PAIRED. `POST found` copy 1 (mid 01f8; joiner address and network key, key not logged) at 08:56:18.398, 2.03 after 5 ms; copy 2 (mid 01f9) at 08:56:28.398, exactly 10.000 s after copy 1's send, 2.03 after 4 ms (confirms 413c5c2). 08:57:09 window closed by the pair button ("paired so far 1, d/pair sent 1 delivered 1"); `PUT act` (pairing off) 2.04 after 4 ms at 08:57:09.427. Link: tx refused 0, acks too late 0.
- **No neighbors run after the join [V]:** `src/report.c:35` starts a run only when a device is added or gone; the spare was already a neighbour. Stock started a run 10 s after a join of a new device; what stock does on a re-pair of a known neighbour is not known [I]. Open point: a join of a new device is still unseen.
- **Forced 2.05 on `GET config` [V]:** the bench tanoclo database (test DB only, owner OK) had `devices.config_etag_real` of the bridge row set to a new random 8 B value; tanoclo answers with `config_etag_real || config_etag` (`tanoclo/ws-server/lib/handlers/device-handlers.js:112-114`) [D]. Hourly re-check 09:24:07: `GET config` (mid 01fd, 8 B ETag sent) -> 2.05 after 8 ms, 1 block of 52 B, "config taken, log only; ETag of 8 B stored". TLVs logged: 0x0143 (1 B) = 0, 0x0140 (2 B), 0x015d (2 B), 0x015c (4 B) = 1 (home id), 0x019d, 0x019e, 0x02b2 (2 B), 0x02b3, 0x0149, 0x015e (2 B), 0x0158 (2 B) = 512. tanoclo sent no 0x016a (`field_016a` empty for the bridge row, as predicted), so the never-apply path for 0x016a was not exercised live; it is covered by `tests/host/test_config_isolation.sh` [I]. The radio stayed on channel 16 (no channel change lines). 09:24:07 "etag: record seq 2 written: config ETag of 8 bytes". Minute 09:24:59: radio overflow 0; flash: radio served 90 times during flash work, cycles 4 (longest 87607 us), gave up 0; acks prepared 3 sent 3 too late 0.
- **Still not seen:** the WebSocket 30 s ping (`src/ws_ping.c` does not log pings; needs a packet capture of the TLS record timing), 0x016a never-applied live, a neighbors run after a new device joins.

### Step 7 (#59), bench check 2026-12-10, third part [V]

Image a2ab227. All times UTC 2026-12-10. RTT log `~/ib01-captures/p59/batch3-rtt.log`, outside git.

- **WebSocket ping every 30 s on a fixed phase [V]:** host-side interface counters of the bench host's Ethernet port (only the bridge is on that link; tcpdump is not installed on the bench host), sampled 4 times a second for 150 s from 09:53:14. Bursts of 2 packets / 149 B from the bridge at 09:53:16.6, 09:53:46.6, 09:54:16.7, 09:54:46.7 and 09:55:16.8, 30.0 s apart. An unrelated 247 B uplink at 09:53:44.9 did not shift the phase. 60 B frames about 5 s after each ping are TCP ACKs [I]; 149 B is the ping's TLS record plus one more small frame [I], contents not decrypted. Lesson: interface counters are enough for timing; no packet capture is needed.
- **`neighbors` run after a new device [V]:** after the 07:24:07 power-cycle boot, the boot run (0 devices, every 10 s, then 120 s) ended 07:26:07. The spare was first heard about 07:33:23 and a new run started 07:33:33 (1 device), at 10 s steps to 07:34:42, then 07:35:22 (the 120 s slot), as stock after a join (`src/report.c:35`, `changed()`). The re-pair of an already known neighbour (08:56) starts no run by design; stock's behaviour there is unknown (open question).
- **0x016a not testable live [V]:** the bench tanoclo with `devices.field_016a` = 10 on the bridge row (set 09:43, reverted to NULL about 09:50; test database only) still builds the bridge's config without 0x016a. Running tanoclo's own `buildDeviceConfigTLV()` for the bridge in the container gave 11 TLVs (0x0143, 0x0140, 0x015d, 0x015c, 0x019d, 0x019e, 0x02b2, 0x02b3, 0x0149, 0x015e, 0x0158), although `tanoclo/ws-server/lib/db-utils.js:138-139` adds it [V]. tanoclo's TLV encoder drops it for this device [I]. So tanoclo today never sends 0x016a to the bridge, while the tado cloud does (capture C) [D]. The never-apply rule stays covered by `tests/host/test_config_isolation.sh` only; a live check needs the cloud or a patched tanoclo.
- **Reset run 09:45 (OpenOCD) [V]:** `GET config` answered 2.05 again (52 B, ETag record seq 3 written). Most boot and TLV lines were lost because OpenOCD had not found the new RTT control block yet (up-channel 0 not active); lesson added to `test-bench.md`.
- **Restart 09:41:5x [V]:** caused by the owner disconnecting and reconnecting the SWD leads (reset code 0, neighbour table empty). A bench note, not a firmware fault.
- **Result:** every #59 item (2a8b359..a2ab227) is built and bench-checked. Open points are in `open-questions.md` (rows 34-38).

Point for decision 2 (capture C, 2026-12-08): tanoclo's nightly "RF Key Broadcast" (03:15 UTC) sends `GET d/rfkey` to every connected bridge (`tanoclo/ws-server/lib/cron.js:449-481`; `tanoclo/docs/websocket.md:320`) [D]. Our firmware did not answer it before 9ef5d6e, so that job failed against our bridge every night [I]; since 9ef5d6e it answers 2.05 with the network key, bench-checked 2026-12-09 ("Step 7 (#59), bench check 2026-12-09" above) [V].
