# Plan: pair any device, persistent device list (P10)

## Context

Since P5 (#19) the bridge pairs only the one device named in the build (`PAIR_TARGET_EUI64` in the gitignored `config/local.cmake`, `PROVISION_PAIR_EUI64`, `src/radio_pair.c:152-200`, `cmake/CMakeLists.txt:179-187`). It answers no other device's Beacon Request, and without a named target the build holds no code that opens a window (`docs/README.md`, "Transmitter on in committed code"). The P8.1 stage 4 run (2026-12-10) showed the bridge working directly against tado's cloud, with the spare paired from the tado app. To use it for real devices, the owner decided (2026-12-10):

1. **Any device may pair, with no limit, as on the stock network.** The named-device rule goes.
2. **The network stays on channel 16** (test channel). That shows our firmware works, and the owner moves devices off the stock network (channel 26) one by one: factory reset, then pair with our bridge.
3. **The owner moves the devices later**, by hand.
4. **A device list in flash** fixes the gap after a restart: today a device counts as ours only after its first uplink in this boot (about 12 min for the spare), so server commands sent in that gap are refused (`docs/design.md`, "Downlinks to our own network only"; `src/members.c`, RAM only, `MEMBERS_MAX` 16).
5. **Later, not in this plan:** the longer unsupervised run of the tado image, and an over-the-air update test.

## Rules that do not change

- Never transmit on channel 26. The transmit gate (`src/txgate.h` rules 1-2) stays, and the default build stays `RADIO_NET_CHANNEL=16`, `RADIO_ALLOW_CH26=0`.
- Never ACK a Data frame not addressed to our EUI-64 (Enhanced ACK rule, `txgate.h` rules 3-4).
- Pair only on the test channel. A window opens only when the owner opens it (pair button 1 s, tanoclo, or the tado app through the cloud), lasts at most 120 s (owner, 2026-12-10; 600 s until then), and is logged.
- Never drive the HomeKit I2C bus; IB01 safety rules unchanged (`CLAUDE.md`).
- A `fw-reviewer` "safe to flash" verdict before any image goes on the bridge; the storage-format change gets its own review.

## What changes in the rules (owner decision 2026-12-10, to be written into `CLAUDE.md`)

- **Old:** "pair only our named spare device", and during a window a beacon answers only the named device's Beacon Request.
- **New:** during an open window on channel 16, the bridge answers the Beacon Request of **any** tado device, as stock does. A Beacon Request is a broadcast, so this is a new kind of answer to a frame not addressed to our EUI-64; it is allowed only inside a window.
- Channel-26 builds (P7.1 style, `RADIO_ALLOW_CH26=1`) keep the named-device rule (`txgate.h` rule 6); they need the owner's approval per run anyway.

## Risk: devices of the stock network that scan on channel 16

Earlier windows saw stock devices of the owner's real network send Beacon Requests on channel 16: they scan every channel when they search (`docs/test-bench.md:1090`; stock device 1 and 2, -56 to -80 dBm at the bridge, run 1 and run 2 of #41). The bridge ignored them because they were not the named target (`PAIR_REQ_NOT_TARGET`). With any-device pairing, **a stock device that happens to be searching while our window is open would join our network and leave the stock one.** Stock bridges have the same behaviour; it is the reason stock pairing is short and user-started.

**Owner decision (2026-12-10): (b), as stock; later the same day the length part of (c): every window lasts at most 120 s (any number of devices in it, `docs/README.md` "Project decisions").** The options that were offered:

- **(a) One join per window (recommended):** the window closes right after the first device pairs (PAIRED and the found report). The owner opens a new window for each device. A wrong join is then at most one device, seen at once in the log and in the app.
- (b) Keep the stock behaviour: the window stays open for its 600 s and any number of devices may join.
- (c) A short window (for example 120 s) instead of 600 s, combined with (a) or (b).

A device that joined by mistake is moved back with a factory reset and a pairing on the stock bridge; nothing is lost.

## Stages

Each stage is a GitHub issue under a new milestone "P10 Any-device pairing and device list". Subagents per `CLAUDE.md`.

### Stage 0: decisions and rules (`docs-keeper`, owner) - DONE 2026-12-10 (#60)

- Record the decisions of 2026-12-10 in `docs/README.md` ("Project decisions") and this plan in the docs index.
- Window behaviour decided (owner, 2026-12-10): as stock, 600 s, any number of devices; the risk above is accepted. Shortened the same day (owner): every window lasts at most 120 s, still any number of devices (`PAIR_WINDOW_MS`, `src/pair.h`; built in #62).
- Update the rule text in `CLAUDE.md` ("Hard rules", channel paragraph) and `docs/test-bench.md` to the new pairing rule; owner confirms the wording.
- Capacity: **64 devices** (owner, 2026-12-10). Today 16 everywhere (`RELAY_PEERS` 16, owner decision, `src/relay.h:74`; `REPORT_NBR_MAX` 16, `src/report.h:130`; `MEMBERS_MAX` 16), so stage 1 raises the limits and checks RAM (88.4 KB bss of 128 KB, heap fixed at 32 KB; the tado image's lowest free heap is 6.3 KB).

### Stage 1: persistent device list (`fw-driver`; `fw-reviewer` for the storage format)

**Built and host-tested 2026-12-10 (#61), not reviewed or flashed:** `design.md`, "Implementation: device list record (#61)" (record at `0x10A000`/`0x10B000`, bound to the network by a cut SHA-256 of the key, 64 devices, two-byte Block1, RAM figures). Differs from the text below in one point: the CSL neighbour queues are sized by the job pool (25), not by the anchors; the anchors are 64. Open points: `open-questions.md` rows 39-40.

- New slotted storage record in external flash, like the config ETag record (`docs/design.md`, "Implementation: config ETag record (#59)"): a list of devices of our network (EUI-64 or fe80 interface identifier), written when a device pairs (PAIRED) and, at most rarely, when a device not yet listed is heard under our key. Power-cut safe (old or new list always loads), wear-limited, its own write-guard area in free sectors after `0x109FFF`, ignored by older images, erased by the factory reset (it belongs to the network, like the network record).
- Bound to the network: a list stored for one network key is not used with another (store a network id or the record sequence with it).
- At boot, `members` (`src/members.c`) starts from the list, so server commands reach paired devices right after a restart. The uplink rule stays as a second source.
- Removal: a device leaves the list on a factory reset of the bridge. Whether the server can remove one device (a stock "unpair" command) is unknown; record it as an open question, not built.
- Capacity: **64 devices** (owner, 2026-12-10). The record and the tables (`RELAY_PEERS`, `REPORT_NBR_MAX`, `MEMBERS_MAX`, CSL anchors) hold 64.
  - RAM estimate [I]: about 180 B per device (relay peer ~128 B incl. the last frame, `src/relay.h:77-90`; neighbour 24 B, `src/report.h:222`; member 13 B; CSL state), so 16 -> 64 adds about 9 KB; the image uses about 88.5 KB of 128 KB today. Measure in the build and record it.
  - The `neighbors` report for 64 devices is about 1.4 KB, about 23 Block1 blocks of 64 B; today `REPORT_NBR_PAYLOAD_MAX <= 15 * REPORT_BLOCK` (`src/report.c:9`, Block1 NUM in a one-byte option) caps it: use a two-byte Block1 option (RFC 7959) and test it against tanoclo's reassembly.
  - The device-list record for 64 devices is about 0.5 KB (one sector).
- Host tests as for the ETag record: power cuts at every step, bit flips, wear, wrong network.

### Stage 2: pair any device (`fw-critical`; `fw-reviewer`)

**Built and host-tested 2026-12-10 (#62), not reviewed or flashed:** `radio-runtime.md`, "Any device (#62)". Decisions taken in the build, for review: one exchange at a time (a second device waits for the first one's exchange; not decrypted meanwhile); limits per exchange (4 beacons, 2 advertisement pairs, 3 `d/pair`), the driver's 30 s/h airtime budget the bound over a window; `PAIR_TARGET_EUI64` kept for channel-26 builds only (required there), ignored with a CMake warning by channel-16 builds; a device the full device list (64) does not hold gets no beacon; the joiner report queue holds 8. Owner decisions (2026-12-10): no airtime cap per window, as stock (only the 30 s/h budget bounds it); one exchange at a time stays, stock's behaviour with parallel joiners unknown (`radio-runtime.md`, "Any device (#62)", "Owner decisions"; `open-questions.md` rows 41-42).

- Pairing answers any tado device's Beacon Request inside an open window on channel 16 (same beacon timing, 2400-7400 us after the request, as today; `docs/radio-runtime.md`, "Pairing (#19)"), with the mitigation chosen in stage 0.
- `PAIR_TARGET_EUI64` is no longer required to pair on channel 16. Decide in review whether it stays as an optional "named only" build option for channel-26 builds only (`txgate.h` rule 6) or goes entirely.
- The found report, `act`, `d/rfkey` and the device list work for every joiner (the found report already carries the joiner's address).
- Remote pair (tanoclo and the tado app) and the pair button open the same window. The texts that say "for the device named in the build only" change (`src/main.c:68`, `src/session.c`, `src/pair_remote.c:133-135`).
- Host tests: several different devices pair in one window, a window opened with no device named, the device list written on each PAIRED, the list full.

### Stage 3: review and bench (`fw-reviewer`, `rf-bench`, owner)

**Progress (2026-12-10, [V], #63):** `fw-reviewer` verdicts "safe to flash" given for the images flashed so far. Step 1: any-device pairing and the device list write verified (list record DVL1 seq 1 at 16:54:43, 1 device); the re-pair itself awaits the owner. Step 2 verified: after a restart the list loads and the spare's zone push is answered before any relayed uplink. Step 3 (a real device) not started. Step 4 so far clean: 0 frames of ours on channel 26, 16:44-18:44. Bug #66 found and fixed on the way (`radio.md`, "Sequence numbers (#66)").  Final image `a40326b` (with #61, #62, #66 and the review fixes) flashed 18:53, cloud session up, #66 closed. SDR watch 16:44-19:44: one watcher false alarm on channel 26 (stock wake-up train; `watch26.py` fixed in `11f8b22`), 0 frames of ours on channel 26 in 3 h. Still open: step 1's re-pair through the tado app and step 3 (a real device), then the overnight run. Log: `test-bench-p10.md`.

- `fw-reviewer` "safe to flash" for the default (tanoclo) and the tado image.
- Bench, owner present, SDR on channels 16 and 26:
  1. Re-pair the spare without naming it in the build; found report, `act`, device list written.
  2. Restart the bridge: a server command to the spare is delivered at once (no 12-minute gap).
  3. Owner moves one real device from the stock network (factory reset, pair with our bridge on channel 16). Check it works in the tado app, and that the stock network shows no problem with its other devices.
  4. Check nothing of ours on channel 26 in the SDR.
- Then the owner moves further devices one by one, in their own time, a few at a time, and watches `airtime last hour` in the minute log while doing so (no cap per pairing window, owner decision 2026-12-10).
- Airtime, as devices move: our transmit gate allows 30 s per hour (`src/airtime.h:38`, under the band's 1 % duty cycle, 36 s/h). Each downlink costs a wake-up train (about 0.1 s short, up to about 1 s full). Watch the minute log's `airtime last hour` as the device count grows; if it nears the budget, frames are delayed or refused, and the owner decides what to do.

### Stage 4: docs (`docs-keeper`)

- `docs/design.md` (record format, sizes), `docs/radio-runtime.md` (pairing), `docs/test-bench.md` (bench rules), `docs/server-api.md`, root `README.md` stage table, issues closed from commits.

## Later (owner, 2026-12-10)

- A longer unsupervised run of the tado image (heap margin over hours, reconnects).
- An over-the-air update test, and whether the tado image should get an update path (today it has none on purpose, `docs/design.md`, "Server mode: session in tado mode").
