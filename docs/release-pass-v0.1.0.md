# v0.1.0 release bench pass (#98), 2026-12-20

Pass on the bench bridge before the owner publishes the draft release. Raw logs are in `~/ib01-captures/release-pass/` (outside git). All times UTC. Tags: **[V]** measured on hardware, **[I]** our inference.

## Release under test

- Tag `v0.1.0` at `c2190b6`, moved twice on 2026-12-20 from `e5e7550` with the owner's approval (the owner disabled the release tag ruleset for each move) **[V]**.
- CI draft release files **[V]**: `tado-bridge.bin` sha256 `723cb009ade502068e0a1b779443524b40f369d70d7ce035f8723e4e29e0ca9b`, `tado-bridge-boot.bin` sha256 `72d250b8f3775c420274cb66693d3bb3adf8063bd9d2f20324fd98f2d9394bdd`.
- Built in CI with Ubuntu 24.04 arm-none-eabi-gcc 13.2.1, `FW_VERSION=1`, so fw/state reports firmware revision 256.1 **[V]**. A local `ubuntu:24.04` docker build reproduces CI byte for byte (twice, different paths). Builds at `2ce8519`, `7ca587c` and `c2190b6` differ only in the 7-byte build id string at `0x08044b04` **[V]**.
- `fw-reviewer`: "safe to flash" on the `2ce8519` gcc-13 image. Medium finding: gcc-13 images had never run on hardware (the bench used gcc 16.2), so this pass. Lows: stack not measured under gcc 13 (measured now, below), hash tied to the commit.

## Part 1: gcc-13 image `2ce8519` (app `9b86b35e`) via SWD

Flashed with `tools/flash.sh` ELFs at about 15:30, Verified OK. Before it the bench ran `bb53b2e` (app `77b04ecf`, installed over the air, CONFIRMED); a halted backup is in `~/ib01-backups/pre-release-pass-2026-12-20` (not restored: the owner decided the bench keeps the GitHub binaries) **[V]**.

- Boot, server record seq 2, TLS handshake 555 ms, session ready at attempt 1, fw/state 256.1 answered 2.04, tanoclo DB `current_fw_version` 256.1 **[V]**.
- Stack words never used: radio 500 (gcc 16: 480), net 913, hk 338, update 174; heap minimum 8816 **[V]**.
- No PANIC or watchdog in about 11 min, "too late" 0. One reconnect, caused by the laptop's network outage 15:20:19-15:20:34 **[V]**.

### SDR (rf-bench, receive only)

- Channel 26: 0 frames of ours in runs 15:32-15:44 (1012 CRC-OK stock frames) and 15:47-15:57 (2574). Ours only on channel 16, scanned over channels 0-34 **[V]**.
- Enhanced ACK gap (PSA build) n=37: 712.6-722.2 us, median 719.9 us, none over 1 ms. Reference gcc-16 PSA median 715.0 us (`radio-runtime.md:756`) **[V]**.
- Carrier offset: bridge +4793 Hz (+5.53 ppm), +0.80 ppm against the stock coordinator. Drift +4.46 to +5.37 kHz under about 10 % TX duty, probably self-heating **[I]**.
- Far device 0 (-79 to -96 dBm) misses most downlinks, with intermittent loss 16:15-16:36 and then recovery; the same was seen under gcc 16 on 2026-12-19 **[V]**.
- Airtime budget saturated at 74-83 s of 90 s/h; full trains refused with "no airtime, dropped", the designed threshold (`src/airtime.h:69`) **[V]**.
- The RTL-SDR drops about 1-1.5 % of samples at 2.88 MS/s on this laptop (shares a USB 2.0 hub with the ST-Link behind the dock); at 2.4 MS/s and below the figure is at most 31 ppm. Use 2.4 MS/s **[V]**.
- Older note, low confidence: re-analysis of `~/ib01-captures/run-1216d-psa` found 2 ACKs with a late envelope and short preamble (gaps 1061.8 and 981.9 us by preamble start) in a lossy capture. Open question (`open-questions.md`, row 47) **[I]**.

## Part 2: over-the-air update and rollback

- OTA with `tools/update/upload.py` (in the tanoclo CT) of the final `723cb009`: 225 blocks in 29.6 s, install 14.0 s, confirmed after 60 s; fw/state 256.1, build `c2190b6` **[V]**.
- Rollback on the gcc-13 bootloader: uploaded `9b86b35e`, stopped `tanoclo-ws` at 17:04:51 so it never held a 60 s session; restarts at 17:13:58, 17:24:02 and 17:34:05 (tries 1-3); the bootloader rolled back to `723cb009` ("boot state rolled_back") **[V]**.
- Lesson: stopping `tanoclo-ws` takes the owner's portal (behind nginx) down with 502. Warn the owner first, or block only the bridge's connection (`test-bench.md`, "Bench lesson: stopping tanoclo-ws takes the portal down").

## Final: the two release .bin files via SWD

`tools/flash.sh` with `tado-bridge-boot.bin` and `tado-bridge.bin` (the `.bin` route, `7ca587c`) printed `0x08000000` and `0x08010000`, Verified OK twice **[V]**. After it:

- boot build `c2190b6`; device list seq 2 (2 devices, no re-pair); network record seq 1; counter only forward (20480 to 57344 reserved over the pass); radio stack 614 **[V]**.
- Read-back of sector 0 and of `0x08010000` onward equals the two files **[V]**.
- Final state: internal flash holds the release binaries, candidate slot `9b86b35e`, previous slot `723cb009`, boot state ROLLED_BACK, tries 0 (settled) **[V]**. The bench now runs the v0.1.0 release.

## Result

No defect found in the gcc-13 release image; the reviewer's Medium is closed. Issue #98 stays open until the owner publishes the draft release.
