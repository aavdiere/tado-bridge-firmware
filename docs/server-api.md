# Bridge-to-server API

The contract the new firmware must speak so that tanoclo works as the server unchanged. Paths are relative to `tanoclo/`.

Status tags: **[V]** seen on real hardware by a repo author, **[D]** stated in a repo or its code, **[I]** our own inference.

**Evidence limit:** most of this comes from server code and docs. Since 2026-12-07 a stock bridge's own traffic has been captured (P8.2); where it differs from the entries below, see "Stock bridge behaviour (P8.2 capture, [V])", which supersedes them.

## Transport [D]

- `wss://<server>/hw/v2`, header `Sec-WebSocket-Protocol: binary` (`ws-server/lib/proxy-manager.js:197-202`). Self-hosted server listens on TLS port 988 (`ws-server/lib/config.js:47`).
- With our own firmware, server URL and trust root are build or config values. No stock-image patching applies **[I]**.
- The stock client probably sends HTTP/1.0, since the server rewrites it to 1.1 (`ws-server/lib/proxy-manager.js:85-95`) **[I]**. New firmware should send HTTP/1.1.
- DNS is required for a hostname; DHCP is assumed. No NTP: time arrives over CoAP.
- No per-frame crypto at the WebSocket layer; TLS only (`ws-server/lib/ws-bridge.js`).

## Frame [D]

Big-endian, 28-byte header, then raw RFC 7252 CoAP (`docs/websocket.md:13-25`, `ws-server/lib/ws-bridge.js:11-15,62-130`).

| Offset | Size | Field | Value |
| :--- | :--- | :--- | :--- |
| 0 | 2 | direction | `0x0001` uplink, `0x0002` downlink |
| 2 | 1 | ipv6_len | `0x10` |
| 3 | 16 | ipv6 | End device or bridge address |
| 19 | 2 | field_a | Downlink `4`; uplink `3` on stock (P8.2 [V]) and ours since #59 (`src/relay.h`, `relay_frame_header()`) |
| 21 | 1 | field_b | `2` both ways on stock (P8.2 [V]); ours `2` since #59 |
| 22 | 2 | udp_port | Usually 5683 |
| 24 | 2 | field_c | `5` both ways on stock (P8.2 [V]); ours `5` since #59 |
| 26 | 2 | coap_len | CoAP length |
| 28 | n | CoAP | Message |

The server accepts `field_a/b/c` as 0 on uplink (`ws-server/test/test_ws_comprehensive.js:144-149`). Since #59 our firmware sends 3/2/5683/5 on every uplink, its own and relayed frames, as stock does (`src/relay.h`, `relay_frame_header()`; host tests `test_relay`, `test_link`) **[I]**. Downlinks are still taken whatever field_a/b/c hold, zeros included (tanoclo's send-raw tools send zeros), where stock drops 0/0/5683/0 **[V]** ("Stock bridge behaviour" below).

TLV payloads: FID u16be, length u8, value (`docs/coap_tlv.md:183-197`). FID dictionary: `docs/coap_tlv.md:243-474`. Options: 4, 7, 11, 12, 15, 17, 23, 27, 2048 (`ws-server/lib/coap.js:40-52`). Server message IDs are `0x7000-0xFFFF` (`ws-server/lib/coap-transport.js:39-44`).

## Bridge sends [D]

| Resource | Purpose | Source |
| :--- | :--- | :--- |
| `POST auth/key` | Serial `0x0260`; reply `0x0260` + 16-byte `0x0261` | `ws-server/lib/handlers.js:118-156` |
| `POST auth/token` | Serial, optional nonce `0x0007`; reply token `0x025E`, lifetime `0x025F` minutes | `ws-server/lib/handlers.js:214-257` |
| `GET time` | Reply `0D` + u32le Unix seconds | `ws-server/lib/coap.js:503-508` |
| `PUT d/{id}/neighbors` | Block1 at 64 bytes | `docs/coap_tlv.md:600-618` |
| `POST found` | Joiner report after a pairing (#41): the new device's IPv6 address (`05 10` + 16 bytes); reply 2.05 with `06 10` + factory key, or 2.03. Stock URI: `d/I/IB0000FT0100<digits>/pair/found`, ours too since #59, and stock adds `06 10` + the network key (P8.2 [V], below; supersedes "unknown"); tanoclo routes any path with a segment `found`. **Sent since #41** (below, "Joiner report") | `ws-server/lib/handlers/path-classifier.js:59`, `ws-server/lib/handlers.js:158-212` |

**Observed with our firmware against tanoclo (2026-11-14) [V]** (`build.md`, P4 TLS):
- All three replies are piggybacked ACKs with 2.05: `auth/key` with `0x0260` (the serial echoed) and a 16-byte `0x0261`; `auth/token` with an 8-byte `0x025E` and `0x025F` = 1440; `GET time` with `0D` plus u32le.
- The serial only has to be a row in `devices`. The whitelist is empty on the bench, so it lets every known device through. An unknown serial gets no answer at all.
- tanoclo stores the address from the frame header as the bridge's IPv6 address.
- It takes HTTP/1.1, `Sec-WebSocket-Protocol: binary` and TLS 1.2 with max_fragment_length 2048.

## Bridge handles itself [D]

| Resource | Purpose | Source |
| :--- | :--- | :--- |
| `POST d/I/IB0000FT0100<digits>/pair` | Open or close pairing; `dur` 0 closes. **Handled since #40** (below) | `ws-server/lib/commands/device.js:341-388` |
| `GET d/rfkey` | Network key. **Answered as stock since #59** (2.05 + TLV `0x0003`; "Stock bridge behaviour" below) | `ws-server/lib/commands/device.js:475-488`, `ws-server/server.js:251-280` |
| `PUT d/config` | Device registration push after a device paired (CON; TLV `0x0001` serial, `0x0036` type, `0x003a` firmware, `0x4000` zone, `0x4020` role) | `ws-server/lib/commands/device.js:773-827`, `ws-server/lib/handlers/device-handlers.js:151` |
| `POST d/reboot`, `PUT d/identify`, `GET d/info` | Control; stock answers 2.04, 2.04, 4.04 (P8.2 [V], below); ours the same since #59 (below) | `ws-server/lib/commands/device.js:269,287` |
| Time broadcast | NON 2.05 every 4 h, same 5 bytes as `GET time` | `ws-server/server.js:220-246` |
| `POST b/fw`, `GET b/fw` | **Ours, not tanoclo's (#24):** the bridge's own firmware update, CoAP Block1 of 1024 bytes, and its status line. tanoclo has no handler; `tools/update/upload.py` sends it through `POST /api/send-raw` | `src/session.c`, `src/fwupd.h`; `design.md`, "Implementation: self-update, application side (#24)" |

**Answers to the server's confirmable requests.** The server resends a CON downlink 6, 13, 26, 50 and 90 s apart (6, 19, 45, 95 and 185 s after the first send) until an ACK with its Message ID comes back from the bridge; it matches on the Message ID alone and reads neither the code nor the token (`ws-server/lib/coap-transport.js:35,195-265`, `ws-server/lib/message-router/index.js:197,542-549`) **[D]**. Its own answer to a PUT is a piggybacked 2.04 with the request's token and no options (`ws-server/lib/handlers/coap-helpers.js:24-49`, `ws-server/lib/coap.js:341-351`) **[D]**. The bridge answers `PUT d/config` the same way: ACK, 2.04, Message ID and token echoed, no options, no payload; the push is logged and not stored, since the bridge keeps no device table of its own (`src/session.c`, `on_config()`; host test `tests/host/test_coap.c` against bytes from tanoclo's own codec). Stateless, so a resent copy gets the same answer. What stock answers, and what it does with the push, is not known **[I]**. `b/fw` is answered as RFC 7959 says: 2.31 with the Block1 echo after each block is in flash, 2.04 after the last, 4.xx or 5.xx with a diagnostic text (`src/session.c`, `on_fw()`) **[I]**. Since #59 (`src/bridge_cmd.c`, `src/bridge_cmd.h`) **[I]**: `PUT d/identify` gets 2.04 and the cloud LED blinks for 5 s; `GET d/info` gets 4.04; `POST d/reboot` gets 2.04, then the bridge restarts 5 s later through the update task's restart path (`src/fwupd_task.c`, `fwupd_task_restart()`; called from `src/session.c:889`); another method on these paths gets 4.05. `GET d/rfkey` is deliberately not answered, pending an owner decision (`stock-capture-results.md`, "Step 7 (#59), first batch"); tanoclo resends it 5 times over about 185 s (above). Every answer built by `coap_reply()` carries option 12 (Content-Format) = 42, as stock's do, `d/config` included (host test `test_coap`, against stock's own answer to `PUT d/identify`); `b/fw` answers do not, since their payload is diagnostic text. Every other request for the bridge is only logged and gets no answer.

**Remote pairing trigger, `POST d/I/IB0000FT0100<digits>/pair` (#40) [I].** Owner decision 2026-11-17 (`open-questions.md`, row 28a). What tanoclo sends (`ws-server/lib/commands/device.js:341-388`, `ws-server/lib/command-api.js:102-157`) **[D]**: CON POST to the IPv6 address of the bridge's own `devices` row, so the bridge's address in the frame header; options 7 = `ff ff` and 12 = `2a`; no option 2048 (`skipVendor`); Uri-Path `d` / `I` / `IB0000FT0100` + the serial without its leading `IB` / `pair`; payload `01 04 00 00 <dur u16 BE> 02 01 00` (one-byte tags and lengths; `dur` 1-65535 s, default 300, 0 to close; tag `0x02` unknown). tanoclo also runs its own timer and sends `dur` 0 after the duration (`device.js:357-376`). Its triggers: `POST`/`DELETE .../devices/<bridge serial>/pairing` (`ws-server/api/routes/devices.js:332-375,981-982`, and the command router `lib/command-api.js:745-763`), a new device in the home (`devices.js:466-470`, opens) and a deleted one (`devices.js:520-524`, closes). What the bridge does (`src/session.c:611` `on_pair()`, `src/pair_remote.c`, `src/radio_pair.c:247` `pairing_remote()`; host test `tests/host/test_pair_remote.c` with bytes from tanoclo's codec):

| Request | Bridge | Answer |
| :--- | :--- | :--- |
| Uri-Path segment is not `IB0000FT0100` + our serial without `IB` (as tanoclo builds it) | Nothing | 4.04 |
| Not POST | Nothing | 4.05 |
| Payload not a list of tag, length, value with exactly one tag `0x01` of 4 bytes (other tags skipped) | Nothing | 4.00 |
| `dur` > 0, no `PAIR_TARGET_EUI64` in the build, or a receive-only image | Nothing | 5.01 |
| `dur` > 0, no window open | Opens the pair button's window through the same code and guards (`radio-runtime.md`, "Pairing (#19)"), for `min(dur, 600)` s: tanoclo's 300 s gives 300 s | 2.05, or 5.03 if a runtime guard refuses (flash, identity, radio, queued frames of the last window, network record) |
| `dur` > 0, a window open (button or server) | Nothing: its length, counters and any exchange stay as they are | 2.05 |
| `dur` 0 | Closes the open window, whoever opened it | 2.05 (also if none was open) |
| Another request while one is in work (a close sent while an open is in work, say) | Nothing yet | **None**: no ACK, so tanoclo sends it again after its retry interval and the copy is acted on once the first is done (below) |
| The radio task does not take the request within 10 s | Nothing (a withdrawn request never runs) | 5.03 |

The answer is a piggybacked ACK with the request's Message ID and token and no payload. Since #59 success is **2.05** with option 12 = 42, as stock answers; refusals keep their 4.xx or 5.xx code and also carry option 12 = 42 (`coap_reply()`) **[I]** (the table above lists the pre-#59 2.04); tanoclo reads neither the code nor the token (above), so every answer stops its resends. For that reason a request that arrives while another is in work gets no ACK at all (a 5.03 would end its resends and the request would be lost; fw-reviewer L1 of #40): tanoclo sends the same frame again 6, 19, 45, 95 and 185 s after the first send (`RETRY_INTERVALS` 6, 13, 26, 50, 90 s, `ws-server/lib/coap-transport.js:35,195-234`, the same `wsFrame` at line 222) **[D]**, and a request is in work at most about 11 s (10 s unclaimed, then withdrawn; a claimed one at most about 0.8 s), so the copy at 19 s at the latest is acted on **[I]** (`src/pair_remote.h`, `pair_remote_sort()`; host test `test_sort()`). A copy of the request the radio task has is likewise not answered until it is done. A copy of one acted on, for 247 s (RFC 7252 EXCHANGE_LIFETIME; tanoclo's resends end after 185 s), gets the first answer again and nothing is done again, also over a new connection (tanoclo resends by bridge). So a late copy of an "open" never reopens a window a later "close" closed. A copy is recognised by Message ID, token and duration together, not by the Message ID alone: tanoclo starts its Message IDs at a random point when it starts (`coap-transport.js:44`) and gives each request a new random token of 1-8 bytes (`ws-server/lib/command-api.js:115-118`) **[D]**, so after a restart a new request may carry the ID of one in the cache; with another token or duration it is acted on (fw-reviewer L2 of #40; host tests `test_key()`, `test_seen()`). One RTT line per request: `session: POST pair (mid ..., dur ... s): window opened for 300 s on channel 16 ...: 2.04 sent`, `...: window closed: 2.04 sent`, `...: refused: <why>: 5.xx sent`; a copy of one acted on `session: POST pair resent, nothing done again (mid ...): <the first outcome, its code> sent`; a request while another is in work `session: POST pair (mid ..., dur ... s) while another is in work: no ACK, the server resends it`. The joiner report that follows a pairing: "Joiner report" below. Stock answers 2.05 with option 12 = 42 (P8.2 [V], "Stock bridge behaviour" below).

**Joiner report, `POST found` (#41).** Owner decision 2026-11-20: in scope (`open-questions.md`, row 28a); the tanoclo half goes into the P9 pull request (#38).

What tanoclo does with it **[D]**:
- Routing: `found` is one of the flat routes (`ws-server/lib/handlers/path-classifier.js:59`). Any Uri-Path with a segment `found` and none of the segments tested before it (`auth`, `act`, `config`, `fw`, `fallback`, `s`, `overlay`, `hvac`, `path-classifier.js:76-201`) and none of the flat routes listed above it (`sen` ... `time`, `:46-58`) goes to `handlePairFound()` (`ws-server/lib/message-router/index.js:755-757`). The device of the request is the sender (the bridge), found from the frame header's address (`index.js:308-317`). Run against tanoclo's classifier: `found`, `pair/found` and `d/found` all give `pair_found` **[V, host]**.
- Payload: the handler takes the 16 bytes after the first `05 10` in the payload as the joiner's address (`handlers.js:177-185`): a one-byte tag and length, as in the pairing payloads (`pair` request `01 04 ...`, `d/pair` `12 10 ...`). It reads nothing else, not the method nor the options.
- Answer: it looks for a `devices` row with that `ipv6_address` (`handlers.js:189-194`). A row with a `factory_key`: piggybacked ACK 2.05 with `06 10` + the 16-byte key (`handlers.js:197-203`); otherwise ACK 2.03 with no payload (`handlers.js:207-211`). Both echo the Message ID and token (`ws-server/lib/coap.js:341-366`). A resent copy (same Message ID within the dedup window) gets the router's 2.04 instead and the handler does not run again (`index.js:646-653`, `lib/handlers/coap-helpers.js:24-49`).
- **It creates no row**: upstream tanoclo only reads `devices`. And it cannot from the report alone: the bridge knows the joiner's EUI-64 and address, not its serial, which is the `devices` key (`serial_no`, `ws-server/tanoclo.sql:23013-23014`). The serial first arrives in the device's own `POST auth/token` (TLV `0x0260`, `tanoclo/docs/pairing.md:54,107`; freedo: the valve "resumes with `auth/token`" after its 2.04, `freedo/docs/PROTOCOL.md:635-636`), which tanoclo drops without a row (`handlers.js:228-232`; row 28b) **[V]**. A device that was in this network before need not send it: on the bench (2026-11-21) the spare valve of #19 and #40 re-paired and went straight to telemetry, uplinks of 42, 113 and 101 bytes, no auth request, and tanoclo logged `Device VA… has no zone assignment` (`ws-server/lib/handlers/telemetry-handlers.js:138`) **[V]**.

What it means for stock **[I]**: tanoclo's own notes have the cloud hand the bridge the device's factory key so that the bridge can wrap the network key (`d/pair` tag `0x07`, `tanoclo/docs/pairing.md:11-14,41-42`; freedo: "a per-device KEK that only the cloud holds", `freedo/docs/PROTOCOL.md:631-633`). So on stock the report probably comes before `d/pair`, and the answer's key is what `d/pair` uses. We hand the key over in plaintext (tag `0x12`) and report after the 2.04, so the order is ours and the key in the answer is not used. Stock's URI, timing and payload are not observed.

**Registration: tanoclo patch `bench/found-register`** (local branch in `../tanoclo`, based on `bench/send-raw-waitack`, not pushed; for the P9 pull request; line numbers below are of that branch, worktree `../tanoclo-found-register`): `handlePairFound()` notes the joiner's address with the reporting bridge for 15 minutes, in memory (`ws-server/lib/joiner-registry.js`, new). **Rule (owner decision 2026-11-21, option B):** the device is registered at its first message, of any kind, that comes from that address over the same bridge's connection within the 15 minutes and carries a full serial that has no `devices` row. Where the serial comes from:
- `auth/key` and `auth/token`: TLV `0x0260`, in their handlers as before (`ws-server/lib/handlers.js:192,300`).
- Every other uplink request: the path's `d/<serial>` segment, as in telemetry `h/<home>/d/<serial>/sen` (`joiner-registry.js:61-67` `serialFromPath()`; the router calls `handlers.registerJoinerAtUplink()`, `handlers.js:156-168`, from `ws-server/lib/message-router/index.js:322-332`). The router then classifies the path again with the new serial, so the message itself is handled as if the row had existed (`index.js:328-330`).
- No full serial, so no registration; the report waits for a later message: `time`, `found`, `pair`, `identify`, zone, circuit, hvac and home paths, a `d/` path without a valid serial (`d/lock`, an `IB` serial), and every response (an ACK carries no path). TLV `0x0260` is not read from other messages.

The row: serial as sent (`VA`, `RU`, `BU`, `WR`, `SU`, `BP` or `BR` + 10 digits, as `createDevice()` accepts, `IB` excluded; `joiner-registry.js:48-53`), in the bridge's home (not the home in the device's path, which may be the home it was in before), `device_type` from the prefix as `createDevice()` derives it (`ws-server/api/routes/devices.js:394-400`), no zone, `ipv6_address` set, the other columns as `createDevice()` sets them (`devices.js:446-460`), the 25-device limit of a home kept. Guards: only the reporting bridge and the reported address; a serial that has a row is never overwritten (`handlers.js:161`, and `INSERT IGNORE`, `joiner-registry.js:149-152`); an address that another row already has registers nothing (`ipv6_taken`, `joiner-registry.js:134-136`, for both paths); not on a proxied connection (`index.js:322`); a database error registers nothing and the message goes on as before. Ordinary traffic costs one in-memory lookup: without a live report nothing else is done (`handlers.js:157`). Without a report, an unknown serial is handled (an auth request refused) as before. A tanoclo restart forgets the reports. Not changed: the whitelist check of `auth/token` (`handlers.js:316-324`), so with a non-empty `websocket_whitelist` the new device's serial or home must be in it. A device that gets its row from telemetry still logs `has no zone assignment` until it is put in a zone: the line to look for is `PAIR_FOUND: registered <serial> (<type>, home <id>, no zone) at <address> from /<path>, reported by bridge <bridge>`.

Trust **[I]**, for the pull request: any authenticated bridge can create a row in its own home for any serial not yet in `devices`, by reporting an address and then relaying a message from it whose path or TLV `0x0260` names that serial. Neither the path nor TLV `0x0260` is bound to the device by anything tanoclo checks; the guards above (own home, never overwrite, 15 minutes, home limit) bound what a misbehaving bridge can do, they do not prevent it.

Unit tests (vitest) **[V, host]**: `ws-server/test/test_joiner_registry.test.js` (21: the registry, `registerJoiner()`, `serialFromPath()`, and `handlePairFound()` followed by `registerJoinerAtUplink()` or `handleAuthKey()` with an in-memory `devices` table: registers from a telemetry path in the bridge's home, waits through messages without a serial, no database access without a report, never overwrites, other bridge, other address, address taken, database error) and `ws-server/test/test_joiner_router.test.js` (5: the real router with fakes: a registration classifies again and the handler gets the new row; auth requests, a proxied connection and a response do not call the hook). The full suite without a database: the same 15 files fail as before the change, all on `ECONNREFUSED 127.0.0.1:3306`.

What the bridge sends (`src/pair_found.c`, `src/session.c:722` `found_poll()`; host test `tests/host/test_pair_found.c` against bytes from tanoclo's codec) **[I]**:
- **When:** after the target's 2.04 to `d/pair` (`PAIRED`, `radio-runtime.md`, "Pairing (#19)"), once per pairing. The radio task posts the address in a queue of 4 (`src/link.c`); the net task sends it once the session is ready.
- **Request:** CON POST, token of 4 random bytes, Uri-Path `d` / `I` / `IB0000FT0100<digits>` / `pair` / `found` (the stock URI since #59, built by `pair_remote_segment()` as for the pair request's path, `src/pair_remote.h`), option 12 = 42, option 2048 with the session token, payload `05 10` + the joiner's IPv6 address (`fe80::` + its interface identifier, the very address its uplinks carry in the frame header, `src/relay.c` `relay_uplink()`, which tanoclo keys it by) + `06 10` + the network key the pairing window handed it: 36 bytes, 97 bytes of CoAP for a 12-character IB serial. **As stock since #59** (owner decision 3, 2026-12-08), except our 4-byte token (stock: TKL 0; decision 7). The key comes from the open window (`pair_net_key()`, `src/pair.h`), queued with the address by the radio task; a 2.04 that arrives after its window closed is reported with `05 10` only, never with another key [I]. The key is never logged; the queue slot and the request bytes are wiped when the report is done. tanoclo logs the whole payload in hex at info level (`ws-server/lib/handlers.js:172`, `PAIR_FOUND received ... payloadHex`), as it does for the stock bridge's report [D]. The frame header carries the bridge's own address, as every bridge request.
- **Two copies, as stock** (capture B, B1: 10.0 s apart, new MID each, both answered 2.03) [V]: once the first copy has an answer that is not a refusal, the second (new Message ID and token, same payload) goes 10 s after the first copy's send; its answer ends the report. A refusal (4.xx, 5.xx, Reset) ends it after the first copy [I].
- **Retries:** RFC 7252 per copy: first timeout 2-3 s, doubled after each send, 5 sends at most (0, T, 3T, 7T, 15T), given up at 31T (62-93 s): the report is dropped (after the first copy the log says to register the device by hand). Any answer with its Message ID and token ends a copy (2.xx, 4.xx, 5.xx, an empty ACK or a Reset).
- **Without a session:** the report waits in the queue until the session is ready; a session that ends during the exchange only means a new send (new Message ID) on the next one. A report already queued for the same address is not queued again; a full queue drops the new report and logs it. Not kept over a restart of the bridge (RAM only, as the window and its key copy): a report lost that way means registering by hand, as before.
- **The answer's factory key** is not used, not stored and never logged.
- **RTT,** one line per copy sent and one for its answer: `session: POST found (mid ...., copy 1 of 2): the joiner's address and the network key (not logged): sent` (after a late 2.04: `... and no network key (the window closed before the device's 2.04): sent`), then `session: POST found (mid ...., copy 1 of 2): answer 2.03 after N ms (send 1): taken; the second copy 10 s after the first one's send, as stock` (2.05 with a key: `taken; the server has a factory key for the device (16 bytes, not used, not logged)`; 4.xx or 5.xx: `REFUSED: register the device in tanoclo by hand`). A resend: `... no answer in N ms: send 2 of 5 sent`; giving up: `... no answer after 5 sends in N s: dropped`; a session's end: `... the session ended before an answer; sent again once the next one is ready`. No address is logged; tanoclo logs it (`PAIR_FOUND: Discovered device target IPv6 = ...`).

Omit `d/dbg/m`, `d/dbg/st` and `d/dbg2/tlvs` (`docs/coap_debug_endpoints.md`): not needed, and they expose memory and NVM. **Decision.**

## Bridge only relays [D]

- Devices to server: `d/{id}/sen`, `config`, `act`, `mnt`, `err`, `lock`, `selftest`, `fw/state`; `z/p`, `z/{id}/extui`, `z/{id}/fallback`, `z/{id}/ow`; `h/{id}/hvac/{mon,config,dhw,maint,codes}`.
- Server to devices: `z/s`, `z/ow`, `z/extui`, `d/config`, `d/lock`, `d/fallback`, `d/dispsettings`, `mnt`, `selftest`.
- CoAP message IDs appear to be preserved **[I]**: the server matches device ACKs to its own IDs (`ws-server/lib/coap-transport.js:237-265`).

## Who does what

- **Bridge:** network key, CSL coordination, Router Advertisements, pairing exchange, neighbour table, device firmware blocks from external flash.
- **Server:** schedules, sleepy-device queues, command retries at 6, 13, 26, 50, 90 s (`docs/websocket.md:270-285`).

## Test harness

- `ws-server/test/test_ws_comprehensive.js`: simulated bridge
- `ws-server/test/test_unit_wsbridge.test.js`, `test_unit_coap.test.js`, `test_unit_tlv.test.js`: codec vectors
- `ws-server/test/ci_seed.sql:39-67`: seeds a bridge and whitelist
- `POST /api/send-raw`: inject frames (`docs/websocket.md:249-250`)
- `esphome/tado_sniffer`: check the RF side

## Conflicts between tanoclo docs and code

| Topic | Docs | Code |
| :--- | :--- | :--- |
| Auth reply | 2.01 (`docs/websocket.md:58,62`) | 2.05 (`ws-server/lib/handlers.js:154,309`) |
| Option 7 | Location-Path (`docs/coap_tlv.md:101`) | `OPT_URI_PORT` (`ws-server/lib/coap.js:44`) |
| Accept | Option 6 (`docs/coap_debug_endpoints.md:23`) | 6 and 17 both used (`ws-server/lib/commands/device.js:680`, `ws-server/lib/coap.js:49`) |
| Time broadcast | `d/time` (`docs/websocket.md:319`) | No URI (`ws-server/server.js:226-232`) |
| Pair FIDs | `0x01fc`, `0x0104`, `0x0201` (`docs/coap_tlv.md:255,303,307`) | 1-byte tags (`ws-server/lib/commands/device.js:379`) |
| `0x016a` | Calibration state (`docs/coap_tlv.md:276`) | RF channel (`patch_ib_firmware/extract_channel.js:56`) |
| Token | "Validated on every payload" (`docs/coap_tlv.md:108`) | Mismatch only logged (`ws-server/lib/message-router/index.js:461-467`) |

Because compatibility with tanoclo is the goal, **code wins** over its docs for these.

## Stock bridge behaviour (P8.2 capture, [V])

Source: `~/ib01-captures/p82/captureA-findings.md` (outside git), sections 1-12 and B1-B3; summary in `stock-capture-results.md`. Stock firmware on the bench bridge against local tanoclo, 2026-12-07, and a short proxy run to the cloud. Values (serial, tokens, TLV 0x0007, network key) are not recorded here.

**Login.** After a boot the stock bridge sends only `POST auth/token`: options 11 `auth`, 11 `token`, 12 = 42, no option 2048, TKL 0; payload TLV 0x0260 (12 B, serial) + TLV 0x0007 (16 B). Answer 2.05 with 0x025E (8 B) + 0x025F = 1440. **No `auth/key`, no `GET time`** (three boots, one at `debug`) [V] (findings, sections 2, 8). 0x0007 is the same 16 bytes on every boot and differs per device; tanoclo calls it a nonce (`ws-server/lib/handlers.js:320-321`, stored as `devices.field_0007` by `db-devices.js:283-285`) but it is a per-device constant, probably a credential [I]. **The cloud accepts this login** (2.05 in 224 ms) [V] (findings, section 9).
- **Supersedes** the "Bridge sends" table above, which lists `auth/key` and `GET time` as bridge requests: that is tanoclo's server side and what our firmware did before #59, not stock. Devices (the spare) do send `GET time` [V] (findings, section 11).
- **Our login since #59 [I]** (owner decisions 1, 6, 7 of 2026-12-08; `design.md`, "Implementation: identity record v3 and the stock login (#59)"): with the credential in the identity record (version 3), `POST auth/token` alone as stock (Uri-Path `auth`, `token`, option 12 = 42, no 2048; TLV 0x0260 then 0x0007), then `GET time` (kept, decision 6); our 4-byte CoAP token stays (stock: TKL 0). Without a credential (record version 1 or 2) the login from before #59: `POST auth/key`, then `POST auth/token` with 0x0260 only, then `GET time`, with an RTT line saying so. tanoclo's auth/token does not need an auth/key before it (`ws-server/lib/handlers.js:214-330`) [D]. Code: `src/session.c`, `src/session_req.c`; host test `tests/host/test_session_req.c`. Not yet run against tanoclo or the cloud. The credential is 16 raw bytes at the stock configuration page + 0x5a in the internal flash [V] (`design.md`, same section).

**Option 2048.** The session token on every request after `auth/token`, not on `auth/token` or on answers. Reused over a reconnect without reboot: no login, the first message is a `PUT err` with the old token [V] (findings, section 3). The cloud answers a token it did not issue with 4.01, and the stock bridge does not log in again after that (8 min watched) [V] (findings, section 9).

**Option 12 = 42** on every request and every answer of the stock bridge, also on empty answers and on 4.04 [V] (findings, section 7). Option 7 is never sent by the bridge; tanoclo and the cloud send 7 = ffff on commands; it made no visible difference [V].

**Frame header.** field_a/b/port/c = **3/2/5683/5 uplink** (own and relayed frames), **4/2/5683/5 downlink** (tanoclo and the cloud). A downlink with 0/0/5683/0 is dropped silently [V] (findings, sections 6, 7). Supersedes the note above that tanoclo accepts 0 on uplink only for what stock does; tanoclo still accepts it.

**TLS and WebSocket** [V] (findings, sections 4, 5, 8): TLS 1.2, one suite 0xC02B, secp256r1, signature 0x0403, no SNI, no max_fragment_length, no session ticket or EMS. Request line `GET /hw/v2 HTTP/1.0` (confirms the [I] in "Transport"), `host:` lower case with port, `User-Agent: thsq.io 0.1`, `Sec-WebSocket-Protocol: binary`, a fixed `Sec-WebSocket-Key` (the RFC 6455 example). Every frame masked with key 00000000. WebSocket PING every 30.0 s regardless of traffic; no CoAP keepalive. Reconnect SYN about 3 s after the server went away.

**The bridge's own uplinks** (CON, TKL 0, 2048) [V] (findings, sections 2, 10): `PUT d/<IB>/neighbors` (Block1 0x02; 0x01d0 own address, 0x01d1/0x01d2 per neighbour; every 10 s for ~80 s after a start or change), `PUT d/<IB>/fw/state` (0x01a0, 0x003a, 0x003b, 0x0035, 0x0039, 0x0036, 0x003c, 0x0210, 0x0180, 0x014c), `GET d/<IB>/config` (ETag of the last config received, kept over reboots; Block2 0x03), `PUT d/<IB>/sen` (0x0160), `PUT d/<IB>/err` (0x01a3; bit 1 with no device in the network, bit 21 in the first report after a reconnect), `PUT d/<IB>/act` (0x01fc pairing on/off).

**Command answers** (piggybacked ACK, token echoed, option 12 = 42, 6-12 ms) [V] (findings, sections 7, 8, B1):

| Request | Stock answer | Ours |
| :--- | :--- | :--- |
| `PUT d/identify` | 2.04, no payload | **aligned by #59:** 2.04 + option 12 (`src/bridge_cmd.c`) |
| `GET d/info` | 4.04 | no answer |
| `GET d/rfkey` | 2.05, one TLV 0x0003 of 16 B (the network key) | **aligned by #59:** 2.05 + option 12 + TLV 0x0003; 4.04 without an active network [I] (`src/bridge_cmd.c`) |
| `POST d/reboot` | 2.04, reboot 5-12 s later | **aligned by #59:** 2.04, restart 5 s later |
| `POST d/I/IB0000FT0100<digits>/pair` | **2.05**, no payload | **aligned by #59:** 2.05 + option 12 |

**Found report.** `POST d/I/IB0000FT0100<digits>/pair/found`, TKL 0, options 12 = 42 and 2048; payload `05 10` + the joiner's fe80 address + `06 10` + **the network key in plaintext** (36 B). Sent twice, 10 s apart, new MID each; tanoclo answers 2.03 [V] (findings, B1). **Supersedes** "Stock URI unknown" (`POST found` row above and "Joiner report"). Ours uses the same URI since #59, but with a 4-byte token, no option 12 and `05 10` only (no key).

**Proxy limit.** tanoclo's proxy forwards only the bridge's requests to the cloud, never its responses (`ws-server/lib/message-router/index.js:236`) [D]; the cloud resent its `GET d/rfkey` with the same MID for that reason [V] (findings, section 9).

**Capture C, the tado cloud (2026-12-08, 15 min) [V]** (`~/ib01-captures/p82/captureA-findings.md`, "Capture C (#56)", C1-C6):
- The cloud accepted the stock login (2.05); its `config` (Block2) carries the home id (0x015c) and the RF channel (0x016a = 26). It never closed the session; the bridge pinged every 30 s.
- A device with a token the cloud did not issue got 4.01 seven times, then logged in by itself; the cloud sent it only ACKs.
- Cloud requests to the bridge: `GET d/rfkey` once and `POST d/I/IB0000FT0100<digits>/pair` three times, each with payload `01 04 00 00 00 00 02 01 00`: tag 0x01, length 4, u32 duration 0 (close pairing); tag 0x02, length 1, value 0. So the duration is 4 bytes, matching tanoclo's close request. Each CON was sent 5 times (first timeout 5.3-7.3 s, doubling), then dropped; the resends only because the proxy drops the bridge's responses (above).
- **Relayed server-to-device request:** tanoclo's queued `PUT d/identify` for the sleeping spare (header 4/2/5683/5, option 7 = ffff) was delivered by the stock bridge at the spare's next uplink; the spare answered 2.04, same MID and token, option 12 = 42, 1.87 s after the request. MIDs and tokens pass through unchanged both ways.
- No firmware traffic (`d/fw`, `fw/rq`, Block) in 15 min.

**Nightly `d/rfkey`.** tanoclo's "RF Key Broadcast" cron sends `GET d/rfkey` to every connected bridge daily at 03:15 UTC (`tanoclo/ws-server/lib/cron.js:449-481`, `ws-server/server.js:251-280`, sent once with `sendWrappedCoAP()`, no resends) [D]. Since #59 our firmware answers it as stock (owner decision 2). What tanoclo does with the answer [D]: the ACK goes through the router's response path (`ws-server/lib/message-router/index.js:542-566`), which logs it at debug level **with the payload in hex**, so the network key appears in tanoclo's debug log, as it does with the stock bridge; it cancels a pending resend and resolves a `waitForAck` (`lib/coap-transport.js:237-300`), and stores nothing (`handleDeviceRfKey()`, which stores 0x0003 as `field_0155`, `lib/handlers/device-handlers.js:308-319`, runs only for a *request* on a `rfkey` path, not for an answer). The answer path: `link_net_key()` (`src/link.h`), a copy of the key in use that the radio task writes under a sequence count in `link_set_key()` and `link_clear_key()`; the key is never logged and every copy in the answer path is wiped.

**Where our firmware differs** (full table: findings, section 12): MFL extension (`src/tls.c:217`); HTTP/1.1, random key, no User-Agent (`src/ws.c:154-164`); random WS mask (`src/ws.c:101-105`); idle-based ping (`src/ws.c:20-24,495-502`); `auth/key` + `auth/token` (0x0260 only) + `GET time` (`src/session.c:333-382`); 8-byte token on own requests; no option 12; uplink header 0/0/5683/0 (`src/session.c:194-200`); no own uplinks; downlink header not checked [I]; no answer to identify, reboot, rfkey, info (`src/session.c:860-869`); pair answered 2.04; `found` without the key.

**Aligned by #59 (second batch, built 2026-12-08, not yet on the bench) [I]:** `GET d/rfkey` answered (2.05 + TLV 0x0003; 4.04 without a network); the found report with option 12 and `06 10` + the network key, sent twice 10 s apart; WebSocket PING 1 s after the 101 and then every 30 s on a fixed phase (`src/ws_ping.c`); own uplinks `PUT neighbors`, `act`, `err` ("Own uplinks (#59)" below). **Still different after it:** `GET time` after the login; a reconnect logs in again; no `fw/state`, `GET config`, `sen`; MFL, HTTP/1.1 headers, random key and mask; a non-empty token on our own requests. The lines below are the state before it.

**Aligned by #59 (first batch) [I]:** answers to `d/identify`, `d/info`, `d/reboot` (option 12 = 42); uplink header 3/2/5683/5; pair answered 2.05 + option 12; found report on the stock URI. **Aligned by #59 (login, built 2026-12-08, not yet on the bench) [I]:** stock login (`auth/token` with 0x0260 + 0x0007, no `auth/key`) when the identity record holds the credential; option 12 = 42 on our own requests (not yet on the found report, `src/pair_found.c`). **Still different:** `GET time` after the login (decision 6); a reconnect logs in again (stock reuses its token); no own uplinks; WebSocket details (MFL, HTTP/1.1 headers, mask, idle ping); no answer to `d/rfkey`; no key in `found`; a non-empty token (stock TKL 0) on our own requests. The line above lists the pre-#59 state.

**Decided 2026-12-08 (owner; the login and option 12 built 2026-12-08, the rest planned):** stock login (`auth/token` with 0x0260 + 0x0007, no `auth/key`, identity record v3), then `GET time` kept; answer `d/rfkey` always (2.05 + TLV 0x0003); network key in `found`; all six stock uplinks, staged (act, neighbors, err, fw/state and config, sen); WebSocket ping fixed at 30 s (MFL, headers, mask kept); option 12 = 42 on our own requests (token stays non-empty). Details: `stock-capture-results.md`, "Owner decisions (2026-12-08)".

**Built and bench-checked 2026-12-09 [V]:** stock login (identity v3, tanoclo stored the 0x0007 value again), `d/rfkey` answered 2.05 with the key, own uplinks `neighbors` (every 10 s, 2.04) and `err` (flags 00200000 then 00000000, 2.04). Built but not checked on the bench: `act`, WebSocket ping 30 s, key in `found`. Still planned: fw/state, config, sen. Details: `stock-capture-results.md`, "Step 7 (#59), bench check 2026-12-09".

### Own uplinks (#59, built 2026-12-08) [I]

Owner decision 4 (2026-12-08), first stage: `act`, `neighbors`, `err`; second stage (owner decisions of 2026-12-09, `README.md`, "Project decisions"; built 2026-12-09, not reviewed or flashed): `fw/state`, `sen`. In a burst they go in the order `neighbors`, `fw/state`, `sen`, `act`, `err` (stock: `neighbors`, `fw/state`, `GET config`, `sen`, `act`, `err`, capture A section 2 [V]). Code: `src/report.c` (hardware independent, host test `tests/host/test_report.c`), fed and sent by `src/session.c`. Each is a CON PUT `d/<serial>/<name>` with our 4-byte token (one per transfer), option 12 = 42, option 2048, a TLV payload; one in flight at a time, resent on the found report's RFC 7252 schedule; any answer (a refusal included) or 5 unanswered sends end it; a session's end drops the one in flight and what was due stays due.

| Uplink | When (ours) | Payload | tanoclo [D] |
| :--- | :--- | :--- | :--- |
| `PUT d/<IB>/neighbors` | Right after every login, then 10, 20, ..., 80 and 120 s after it (stock after a boot [V]); a change of the neighbour table starts a new run 10 s later (stock: 10 s after a join [V]) | Block1 (64-byte blocks, `0x02` for one block); `0x01d0` (16 B) own fe80 address, `0x01d1` { `0x01d2` (16 B) address } per neighbour; more than two neighbours take more blocks, each after tanoclo's 2.31 [I] | `handleDeviceNeighbors()` (`lib/handlers/device-handlers.js:398-425`): 2.04 with Block1 echoed (`handlers/coap-helpers.js:24-49`); parses 0x01d0 and 0x01d1/0x01d2 (`:345-396`) and writes `neighbor_data` and a new `sen_etag` on the bridge's row (`lib/db-devices.js:318-335`). Blocks with M 1: 2.31 and reassembly by address and token (`lib/message-router/index.js:576-631`) |
| `PUT d/<IB>/act` | When the pairing window opens (1) or closes (0); a change while no session runs goes in the next one | `0x01fc` (1 B) | `handleDeviceActuator()` (`device-handlers.js:43-80`): 2.04, then `in_pairing_mode` on the bridge's row (`db-devices.js:167`), and `updateDeviceConnectionState()` plus an MQTT telemetry publish for the row |
| `PUT d/<IB>/err` | At every login; when the value changes; at least 5 s apart | `0x01a3` (u32 big-endian): bit 1 when the table has been empty for 3 min (since boot or since it emptied), bit 21 in the first err of every session after the first since boot (stock: after a reconnect, then 2 again 5 s later [V]) | `handleDeviceError()` (`device-handlers.js:236-290`): 2.04, `field_01a3` on the bridge's row, the VA motor-error rule (not for `IB`), `meshRecovery.onDeviceError()` |
| `PUT d/<IB>/fw/state` | In the burst after every login while no 2.xx answer to it came since the boot (stock: after every boot [V], none after a reconnect without a reboot, capture A section 3 [V]); after that only when one of its fields changes (a slot written, the candidate confirmed); not before the update task has read the boot state and both slot headers (`fwupd_slots_refresh()`, `src/fwupd.h`) | Stock's TLVs, order and sizes: `0x01a0` = 8, `0x003a` (u16) and `0x003b` (u8) the running image, `0x0035` (u16) the candidate slot's version, `0x0039` (u16) the previous slot's, `0x0036` and `0x003c` (u8) their status, `0x0210` (7 B) the build id, `0x0180` (u8) the reset code, `0x014c` = 1 while no 2.xx came since the boot. Our values below | `handleDeviceFirmware()` (`lib/handlers/device-handlers.js:322-341`): 2.04, then `updateDeviceFirmware()` (`lib/db-devices.js:194-218`): `0x003a` as `current_fw_version`, `0x0035`/`0x0039` formatted `v >> 6 . v & 63` (`:187-192`), `0x0210` as `fw_build_id`, the rest raw in `field_01a0/003b/0180/014c/0036/003c` |
| `PUT d/<IB>/sen` | At the first session after a boot, then (900 + uptime mod 300) s after each send (15 to 20 min; stock's timer [D], 16.4 min seen [V]); if it falls due while no session runs, right after the next login's first `neighbors`; cut off by a session's end: in the next session | `0x0160` (1 B) = 2, a constant in the stock bridge, not a reset reason there [D] | `handleSensorData()` (`lib/handlers/telemetry-handlers.js:28-50`): 2.04, and nothing stored for an `IB` serial |

The neighbour table [I]: the source address of every relayed uplink (frame header) and of every joiner report, 16 entries; a device not heard for 1 h leaves it; a full table drops the one heard longest ago. Stock's own rule is not known (a device was listed from its join on, capture B). The window state comes from the radio task (`radio_pairing_open()`, one byte written once per loop pass).

**fw/state values (ours) [I].** Code: `report_fw_from()` and `report_fw_payload()` (`src/report.c`), fed once a second by `src/session.c` from `fwupd_info()` (`src/fwupd.h`). What stock's fields mean comes from the analysis of the owner's stock image and captures (private notes outside git, `~/ib01-backups/p82/parity-docs/uplink-tlvs.md`, section 1) [D]: versions are `major << 6 | minor`; `0x0035`/`0x0036` are the slot at external 0x000000 and `0x0039`/`0x003c` the slot at 0x080000, the same addresses as our candidate and previous slots (`src/flash_layout.h`); status bits 0 pending, 1 image, 2 active, 3 confirmed; `0x0210` the first 7 characters of stock's git hash; `0x0180` the reset cause.
- Versions: `1000 << 6` plus `FW_VERSION` (`report_fw_version()`): `FW_VERSION` 0 is 1000.0 (0xfa00), 63 is 1000.63, 64 is 1001.0; above 1535 0xffff. Major 1000 is far from stock's 60 and 92, and the stock formatter shows any word from 0xa00 up as major.minor. A slot's version comes from its header's `fw_version` (what `tools/update/upload.py` wrote), 0 if the slot holds no valid header.
- Running image (`0x003b`): image and active always; confirmed unless it is the candidate under test (boot state `TESTING`): 14, or 6 while under test. No boot state (flashed over SWD) or any other state counts as confirmed.
- Slots (`0x0036`, `0x003c`): 0 without a valid header (only the header is checked, magic and CRC-32, not the image's SHA-256). Else image (2), plus confirmed (8) if its image is the running one and that is confirmed, or the boot state's previous image, or its candidate in state `CONFIRMED`; plus pending (1) if it is the candidate of boot state `PENDING`. Never active: a slot is a copy, and stock reported 10 for both of its slots, one of them its running image's source (capture A [V]). Typical: 10 and 10 after a confirmed update, 2 for a candidate under test or rolled back, 3 for a candidate written and waiting for the restart.
- `0x0210`: the build id (`docs/build.md`, "Build id"), `0000000` if the build could not tell the commit.
- `0x0180`: from `RCC_CSR` as read at boot before `RMVF` (`watchdog_reset_csr()`, `src/watchdog.c`): IWDG 2, else software reset 4 (`d/reboot`, the update's restart, an OpenOCD `reset`), else 0 (power-on, pin, brown-out); `watchdog_stock_reset_code()` (`src/watchdog.h`). The bootloader never reads or clears `RCC_CSR` (`src/boot/`), so the flags are those of the reset that started it.
- **Conflict (recorded):** tanoclo's device-registration push builds a version word as `major << 8 | minor` (`tanoclo/ws-server/lib/commands/device.js:786-793`), while its own `fw/state` decoder (`lib/db-devices.js:187-192`), freedo (`freedo/docs/PROTOCOL.md:1772`) and the stock formatter use `major << 6 | minor`; we follow the latter for `fw/state` [D].

RTT, one line per report when it ends: `session: PUT neighbors (mid ...., 1 device(s), 1 block(s)): 2.04 after N ms (send 1)`, `session: PUT act (mid ...., pairing on): 2.04 ...`, `session: PUT err (mid ...., flags 00000002): 2.04 ...` (`: REFUSED` on 4.xx/5.xx); resends and give-ups as for the found report. No address or serial is logged. Since the second stage also `session: PUT fw/state (mid ...., run 1000.0/14 cand 0.0/0 prev 1000.5/10 build 2b8d6ef reset 4 first): 2.04 ...` (version/status; `first` while it carries `0x014c`) and `session: PUT sen (mid ...., 0x0160 2): 2.04 ...`; the update task logs `update: slot headers: cand <id> fw <n>, prev <id> fw <n>` whenever it read them, and the boot log names the build id.

**Not built yet (later batch), what each needs:**
- `PUT d/<IB>/fw/state`: **built 2026-12-09** (owner decision of 2026-12-09), rows above. The research question (what each TLV means) is answered in the private notes cited above.
- `GET d/<IB>/config` with ETag and Block2 0x03 (stock right after the login): needs a stored ETag kept over reboots (a storage record or a field in an existing one: storage-format change, `fw-reviewer`), Block2 reassembly of the answer, and a decision what to do with the TLVs (`0x0143`, `0x015c` home id, `0x016a` RF channel 26, `0x0158`, ...; capture C). Acting on `0x016a` would retune the radio: never without the channel rules of `test-bench.md`. **Decided (owner, 2026-12-09, #59):** send it after the login as stock does, with the ETag of the last config received, kept over reboots in a new storage record (`fw-reviewer` needed); only log the TLVs of the answer, never act on them, never retune from `0x016a`.
- `PUT d/<IB>/sen`: **built 2026-12-09** (owner decision of 2026-12-09), row above. `0x0160` is a constant 2 in the bridge (stock image [D]); the reset cause is `fw/state` `0x0180`.

## Tado cloud, serial-only login (#44)

Stage 0 of `direct-cloud-plan.md` (2026-11-23, owner go-ahead; test channel 16 only, stock network untouched). The bench bridge, running our image, was put behind tanoclo's proxy mode (`tanoclo/ws-server/lib/proxy-manager.js:197-202`); raw logs stay in `~/ib01-captures/cloud0/`, outside git.

**Proxy mode needs no cloud account.** It only needs `homes.is_proxied` set, the tado root CA in `TADO_ROOT_CA_PATH` (as PEM) and the bridge's reconnect (`tanoclo/ws-server/lib/proxy-manager.js:171-198`). The root CA came from the owner's own P0 backup (offset 0x59FF0, 639 bytes, self-signed, valid 2019-2039); the cloud's chain verified against it **[V]**.

**Result [V].** Both attempts (one per bridge retry): TLS and WebSocket upgrade to the cloud succeeded, tanoclo forwarded `POST auth/key` with the bridge serial as the only TLV field, and **the cloud sent nothing** for the 10 s until our bridge closed (close code 1006 on the upstream side because we closed first). Nothing was pushed down either. Whether it would answer after more than 10 s, or closes an unknown serial silently, is unknown **[I]**. Gate reached: proxy mode was turned off. No `auth/token`, `GET time`, `d/fw`, `fw/rq`, keepalive, `field_a/b/c`, `b/fw` or `POST found` could be observed.

**TLS facts [V]** (`openssl s_client`, no bridge data sent):

| Item | Result |
| :--- | :--- |
| Port | 443 accepts TLS; port 988 gave no answer in 8 s |
| Version, suite | TLS 1.2 only (a TLS 1.3 offer fell back); ECDHE-ECDSA-AES128-GCM-SHA256 |
| Curve | prime256v1 accepted; P-384 and X25519 only offered: refused |
| Signature | ecdsa_secp256r1_sha256; both certificates ECDSA P-256 with ecdsa-with-SHA256 |
| Chain | 3 levels: leaf CN ingress.tado.com, "tado Ingress IntermediateCA", "tado RootCA"; the server sends 2 certificates (leaf and intermediate) |
| SNI | **Not required**: the same suite and chain with and without it, and by IP address |
| RSA suite | ECDHE-RSA-AES128-GCM-SHA256 refused |

So our fixed mbedTLS suite, curve and SHA-256 signature match the cloud **[I]**; the open points for stage 1 are only the chain size against the heap margin and the Host header.

**Retry with long wait [V] (2026-11-23, owner decision: same bench serial, wait much longer).** A host-side script (no bridge, no radio) opened `wss://ingress.tado.com:443/hw/v2` with `Sec-WebSocket-Protocol: binary` and the root CA from the P0 backup, and sent the same 61-byte `POST auth/key` frame the bridge had sent (taken from the tanoclo log of the first attempt). Raw log stays in `~/ib01-captures/cloud0/probe-*.log`, outside git.
- Upgrade answered 101 in 0.21 s; response headers `server: tado`, `sec-websocket-extensions: permessage-deflate;client_max_window_bits=15`; the cloud did not echo the `binary` subprotocol **[V]**.
- Run 1, no keepalive: connection held 190 s, **zero frames received**, no close from the cloud; we closed with 1000 cleanly **[V]**.
- Run 2, WebSocket ping every 20 s for 150 s: the cloud answered every ping with a pong within about 40 ms, still **zero data frames**, no close **[V]**.
- So the cloud accepts the connection and keeps it open but never answers a serial-only `auth/key`, within at least 190 s. It does not close an unknown or unauthenticated serial either; the connection just idles **[V]**. Why (serial unknown to the cloud, a credential missing in the frame, or the answer being sent elsewhere) is unknown **[I]**. The 10 s give-up of our bridge was therefore not the cause.
- **Gate result: STOP.** (Explained by P8.2, 2026-12-07: stock logs in with `auth/token` + TLV 0x0007 and never sends `auth/key`; see "Stock bridge behaviour" above.) No `auth/token`, `GET time`, `d/fw`, `fw/rq`, keepalive timing or `field_a/b/c` could be observed. No other serial or credential was tried. The firmware's own WebSocket ping (30 s idle) would be answered by the cloud's server layer, so a direct-mode session would stay up, but with no CoAP answers it cannot reach `ready`.

**Three changed probes [V] (2026-11-23, owner-approved, host-side, bench unit's own serial, one fresh connection each, 120 s, WebSocket ping every 20 s).** Same 28-byte bridge header and TLV payload as above; only the CoAP options changed. Raw logs in `~/ib01-captures/cloud0/probe2-*.log`, outside git. Path shape from `tanoclo/ws-server/lib/handlers/path-classifier.js:72-84` (`auth` plus `key`, device id taken from the path).

| Probe | CoAP change | Result |
| :--- | :--- | :--- |
| A | option 12 (Content-Format) = 42 added | upgrade 101 in 0.2 s; 6 pings, 6 pongs; **0 data frames**; no close |
| B | Uri-Path `d/<serial>/auth/key` instead of `auth/key` | same: **0 data frames**, no close |
| C | A and B together | same: **0 data frames**, no close |

- In all three, the cloud kept the socket open, answered every ping with a pong in about 40 ms, and sent nothing, exactly as with the unchanged frame **[V]**. We closed with 1000 each time.
- None of the three variants changes the cloud's behaviour. Content-Format and a device path in the URI are therefore not what the cloud waits for **[I]**. What stays unknown: the serial is not known to or not active at the cloud, a credential or session token is missing from the frame (the stock frame may carry more than the 61 bytes our bridge sends), or the answer depends on the source (stock bridge identity, IP) **[I]**.
- **Gate result (second): STOP.** No other variant was tried (no other serial, header, HTTP/1.0 or SNI). `auth/token`, `GET time`, pushed commands, keepalive timing and `field_a/b/c` remain unobserved.
- **For stage 1:** a direct cloud mode cannot be developed against the cloud from a serial-only `auth/key`. Stage 1 can only proceed on the transport (TLS 1.2, WebSocket, ping keepalive: all verified) with the CoAP session logic unproven; the next evidence would have to come from a stock bridge's own first frames (needs the owner), not from more probes **[I]**.

**Bench side effects [V].** The first proxy start created a local state snapshot (empty, no cloud data). Bridge back on local tanoclo: `ready` with auth/token accepted. The bench override now mounts the four patched tanoclo files from `~/tanoclo-bench/prev-files/` (the found-register worktree was rebased onto upstream during the run and its new `handlers.js` needs a module the image lacks).
