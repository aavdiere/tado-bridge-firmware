# Radio runtime behaviour

How to drive the CC110L after init. Source is freedo's working ESP32 + CC1101 firmware: `freedo/firmware/cc1101_bridge/cc1101_bridge.ino` (`.ino` below) and its `README.md`. Validated on air by freedo on a CC1101, not on an IB01.

The stock SPI sequence after init has not been decoded. See `open-questions.md` #1.

Status tags: **[D]** stated in code or docs, **[I]** our own inference.

## Reset and init [D]

1. Manual power-on reset, then `SRES` (`.ino:582-596`).
2. Drive both GDO pins low and read them back to confirm the chip accepted writes (`.ino:599-603`). After reset `IOCFG0` outputs a 135 kHz clock that would flood the interrupt (`.ino:143-146`).
3. Load the register table (`radio.md`), with `FSCTRL1=0x06`, then calibrate and enter RX.

## Receive [D]

- **Interrupts (P2 implementation: GDO0 on both edges, see below):** GDO0 stamps end of frame with a timestamp, GDO2 signals RX FIFO threshold. A periodic tick (8 ms in freedo) also pumps the FIFO, because an overflow raises no interrupt. The FIFO overflows about 11 ms after a frame starts (`README.md:71-77`).
- **Reading the FIFO** (`rxPump`, `.ino:772-816`): read the length byte first, then expect `1 + len + 2` bytes in total. While still receiving, **leave one byte in the FIFO**. Read everything only when the rest of the frame is there.
- **Overflow or bad length:** flush and re-arm.
- **Status bytes:** the last appended byte holds `CRC_OK` in bit 7 (`.ino:700`).
- **`FREQEST`:** freedo reads it when the frame completes, before any strobe or TX (`README.md:49-53`). On the CC110L with `MCSM1 = 3F` that is too late; P2 reads it in the packet (below, #11).
- **Errata:** read `RXBYTES`, `TXBYTES` and `MARCSTATE` until two reads agree (`README.md:99-101`).
- A frame with a bad CRC flushes the FIFO (`README.md:82`).

## Transmit [D]

`ccSendFrame`, `.ino:639-678`.

1. Send `SIDLE`, `SFRX`, `SFTX` in **one** SPI access (`.ino:648-649`). The flush has to happen before TX, because TX ends straight back in RX and the reply arrives about 192 µs later (`README.md:103-108`).
2. Write `[len][payload]` to the FIFO, up to 64 bytes. The radio appends the CRC.
3. Strobe `STX`.
4. For longer frames, top up the FIFO while checking `TXBYTES` for underflow (`.ino:656-675`).
5. Done when `MARCSTATE` has left TX and TX_END and `TXBYTES` is 0. It never shows IDLE, because `MCSM1` returns to RX (`.ino:611-625`).
6. On failure: `SFTX`, then `SIDLE`, `SFRX`, `SRX` (`.ino:575-579,631-635`).

## Answering an uplink [D]

`ccAutoAck`, `.ino:699-725`. Conditions: CRC OK, FCF `69 EC` or `79 EC`, destination is us. It answers **before** decrypting, so no AES is needed in the ACK path.

| Bytes | Content |
| :--- | :--- |
| 0-2 | `42 EE`, seq copied from the frame |
| 3-10 | Sender's 5 address bytes + `C5 1B 00` |
| 11-18 | Coordinator EUI-64 |
| 19-20 | `04 0D`, CSL IE |
| 21-22 | CSL phase, LE |
| 23-24 | `35 0C`, period 3125 |
| 25-26 | `80 3F`, termination IE |
| 27-28 | Inner CRC over bytes 0-26, LE |

Only the phase and CRC vary with time; the rest can be prepared in advance **[I]**.

If the inbound queue is full, send no ACK, so the device retransmits instead of losing data (`README.md:86-88`).

## Sending to a sleeping device [D]

State machine IDLE, RX, WAKE, ACK, FOLLOW (`README.md:63`, `.ino:1402-1473`).

1. **Schedule** on the device's next sample, using its stored anchor.
2. **Wake train:** repeat `25 <seq> CD AB <dst short> 82 0E <rendez LE> 80 3F` (`.ino:1357-1358`). `seq` is the seq of the Data frame that follows. `rendez` is time remaining in 320 µs units (`freedo/tado/mac.go:24`). Broadcast uses dst `FF FF`.
3. **End** on a wake frame with `rendez` 0, then send the Data frame immediately (`.ino:1366-1373`).
4. **ACK window:** check seq and addresses, then refresh the anchor from the ACK's GDO0 timestamp. Send no ACKs of our own in this window, because that would cover the target's ACK (`README.md:110-117`).
5. **Follow window:** optional, for a reply straight after the ACK.

The wiki says the wake seq increments per frame (`wiki/Tado-868-MHz-Link-Protocol.md:267`). Follow freedo, which matches its captures (`freedo/docs/PROTOCOL.md:1433`).

## Anchors [D]

`README.md:137-156`.

- Sampling period nominally 1 s.
- Guard starts at 40 ms each side of the sample and grows by 30 ppm of time since the last refresh, up to half a period.
- Short train about 79 ms when the anchor is fresh; full 1 s train when it is not known.
- 4 missed ACKs in a row drop the anchor.
- **Re-pair (#42, built 2026-12-07, not yet on the bench) [I]:** a device that pairs again moves its sample grid, and its uplinks carry no CSL phase, so the anchor of its earlier membership is wrong (4 bench re-pairs: 186-490 ms off against a guard of about ±46 ms, `tools/sdr/repair42.py`, issue #42). When a pairing window's exchange with its target starts (the first beacon sent to it, or its first frame under the pairing key), the link layer drops the target's anchor (`exchange_started()`, `src/link.c:167`; `csl_anchor_forget()`, `src/csl.c:117`), so its first `d/pair` goes on the full 1 s train and its Enhanced ACK places the new anchor. Frames later in the same exchange do not drop it again; a device the window names but that does not pair keeps its anchor. The miss fallback (full train after one miss) and `CSL_ATTEMPTS` 3 stay. Host tests: `test_anchor_forget()` (`tests/host/test_csl.c:430`), `test_repair_anchor()` (`tests/host/test_link.c:451`).
- Use the GDO0 stamp only if it is later than the Data frame.
- No drift measurement is needed; device clocks measured -6 to +18 ppm.

## Listen before transmit [D]

The commercial bridge uses a random backoff of 0-6 × 640 µs and a 3.97 ms listen before the first frame of a job. Freedo leaves it out, because adding it cut answered jobs from 81.7% to 43.9%, cause unknown (`README.md:125-135`). **Decision (user, 2026-11-11): implement it as stock does**, then measure delivery on the prototype against freedo's finding.

## Porting to the F411 [I]

- Freedo splits radio and serial across two ESP32 cores. The F411 has one core, so radio work belongs in interrupts or a high-priority task.
- Radio and flash share SPI1. Flash access must never run during a train, ACK window or ACK transmission. **As built (#22, 2026-11-18) [I]:** flash work starts only at a quiet moment of the radio task (no frame arriving, no coordinator transaction, so no train; verified on air 2026-11-18 with 71 erases forced while a short train waited, all delivered at attempt 1 **[V]**, `test-bench.md`, "Flash work during traffic (#22) rerun"); no flash bus transaction starts while a frame arrives or a frame of ours (an ACK) is on the air; during a program or erase cycle the radio task keeps pumping the FIFO and preparing ACKs (`design.md`, "Implementation: flash work during radio traffic (#22)"). The update's flash work (#24, 2026-11-19, not flashed) runs the same way, one bounded operation at a time (at most one 4 KB sector erase with its blank check, about 250 ms), posted by the low-priority update task (`design.md`, "Implementation: self-update, application side (#24)").
- Freedo's host-to-radio split goes away: the ring, queue and CCM all run on the F411.

## P2 receive-only implementation (#9) [I]

P5 changes parts of this section: the channel, `IOCFG2`, the receive loop's timing and the transmit guard. See "P5 link implementation" at the end; everything else here still holds.

`src/radio.c` (task loop), `src/radio_rx.c` (receive and the ACK's task side), `src/radio_bringup.c`, `src/radio_flash.c`, `src/radio_csl.c`, `src/radio_pair.c` (split out of `src/radio.c` by #34 on 2026-11-23; the run itself was on the single-file `radio.c`) and `src/cc110l.c` (register access, transmit guard). Run on the bench unit 2026-11-12 (bench RTT capture, 300 s, 2026-11-12, kept outside the repo); results below, **[V]** unless marked.

- RX on channel 26 = 868323668 Hz. **Earlier image (first P2 run, `FREQEST` read after the packet, before in-packet sampling; the final-image run is in the bench result below).** Five 60 s windows: 285/127/226/242/239 frames, CRC OK 283/126/226/242/238, so **1115 of 1119 CRC OK (99.6%)**. Wake frames 188/62/150/149/149. Overflow 0, bad length 0, stale 0, rearm 0, reinit 0, SPI errors 0, status glitch 0.
- RSSI from about -41 to -72 dBm.
- Runtime: FreeRTOS heap free 25560 (min 25560) of 32768; unused stack words radio/net/hk 308/489/342 of 512.
- **`FREQEST` fix (#11; per-unit trim decided 2026-11-20: none, a drift warning instead, "Frequency offset warning (#11)" below):** read after the packet it gave 0 or -1 on almost every frame (452 of 453), against a sender spread seen by the SDR of 5.1 kHz across devices and 8.1 kHz including the coordinator (about 3 and 5 units) (`test-bench.md`, "Stock network reference"). Cause **[I]**: with `MCSM1 = 3F` the chip returns RX_END and RX_RST to RX after every packet (`datasheets/cc110l.txt:4481-4482`), which re-arms RSSI (`cc110l.txt:2113-2115,2485-2488`); the datasheet does not say when `FREQEST` is held (`cc110l.txt:1695-1698,4429-4434`), so that it is reset too is inference, supported by the bench data. **Conflict:** freedo reads `FREQEST` at end of frame on a CC1101 and gets good values (`freedo/docs/PROTOCOL.md:1670-1685`; `freedo/firmware/cc1101_bridge/cc1101_bridge.ino:770-813`); the CC110L die differs in this. `FOC_BS_CS_GATE` is not the fix (`cc110l.txt:1684-1686`; `freedo/docs/PROTOCOL.md:1695-1697`); `FOCCFG` stays `0x16`, no register change.
- **Fix:** EXTI0 (GDO0, `IOCFG0 = 06`) triggers on both edges; the ISR counts edges and classifies by pin level (high = sync, low = end or discard). On sync the radio task, after the FIFO pump, takes stable reads of `FREQEST` (0xF2) and RSSI (0xF4) and keeps them only if GDO0 stayed high with no edge during the reads. The sample attaches to the next completed frame; it is dropped (counted "stale sample dropped") if more than 2 GDO0 edges passed since it was taken (its own end plus the next sync), and cleared on flush, re-init and the next sync. The sampled RSSI is cross-checked against the appended RSSI byte (counted only).
- **Bench result [V] (2026-11-12, channel 26, receive-only, OpenOCD flash verified, 300 s each):** comparison run with both read points logged: 1706 frames, 1700 CRC OK, in-packet sample on 1706, none 0, sync rssi differs 0; the after-packet read stayed 0 or -1 on every frame. In-packet `FREQEST` by frame control bytes: `49 e8` n=270 mean -1.03; `69 ec` n=97 mean -3.04; `42 ee` (Enhanced ACK) n=104 mean -3.50; `0b e8` n=13 mean -1.15; overall 0 to -6 units (about 8 kHz at 1586.9 Hz/unit), matching the 8.1 kHz spread the SDR measured across all senders, coordinator +5.2 kHz to devices +13.3 kHz (`test-bench.md:123`). Wake trains each -5..-4, mean about -4.8 (-7.6 kHz). Per-sender attribution is not possible because the log omits addresses. Final image (comparison code removed): 1602 frames, 1598 CRC OK (99.75%), freqest in packet 1602, none 0, stale sample dropped 0, sync rssi differs 0, all error counters 0, flash ID ok; wake trains -5..-4, mean -4.5..-4.8. Radio stack 282 words never used (308 before); heap free 25560. "sync rssi differs 0" supports that the RSSI frozen at sync equals the appended RSSI byte on this die.
- **Settled (#7, #11):** these are offsets of the stock senders relative to this bridge. The bridge's own crystal offset was measured on our own transmissions from 2026-11-17 on (open question 7); the owner decided on 2026-11-20 against a per-unit trim, with a run-time drift warning instead ("Frequency offset warning (#11)" below). Pins and SPI settings: `hardware.md`, "SPI1: radio and flash".

**Channel.** `RADIO_RX_CHANNEL` = 26 (868.3237 MHz), the stock network's channel, so frames from real devices arrive; receive-only there is allowed (`test-bench.md` rule 3). `RADIO_PROTECTED_CHANNEL` = 26 is defined now for the P5 transmit guard. `_Static_assert`s recompute base 863.125 MHz, spacing 199.951 kHz, channels 10 and 26, IF, data rate, bandwidth and deviation from the table with the datasheet formulas (`datasheets/cc110l.txt:3700-3711,3724-3736,3755-3778,3869-3906`).

**Register table.** The stock burst write `0x00..0x2E` (`radio.md`, "Stock CC110L register table"), as one 47-byte burst, with four changes:

| Reg | Stock | P2 | Why |
| :-- | :-- | :-- | :-- |
| `IOCFG2` | `04` RX overflow | `00` RX FIFO at or above threshold | Wake for long frames, as freedo (`freedo/cc1101/cc1101.go:47`) |
| `IOCFG0` | `01` threshold or end of packet | `06` sync word until end of packet | Rising edge = sync (FREQEST/RSSI sample), falling edge = end of every packet, CRC good or bad; also falls on RX FIFO overflow and length-filtered packets (`cc110l.txt:2916-2918`) |
| `CHANNR` | `00`, later `1A` | `1A` (`RADIO_RX_CHANNEL`) | |
| `FSCTRL1` | `18` | `06` | Owner decision (`radio.md`, Conflicts) |

`FIFOTHR = 03` keeps the stock 16-byte RX threshold, which leaves 48 bytes, about 7.7 ms at 160 µs per byte, before an overflow. `MCSM1 = 3F`: RXOFF_MODE and TXOFF_MODE both RX (`cc110l.txt:3929-3955`). `MCSM0 = 08`: no automatic calibration, so the firmware strobes `SCAL` once after loading the table and checks `FSCAL1 != 0x3F` for PLL lock (`cc110l.txt:2756-2759`). The table is read back after the burst and compared, except the four "Not used" addresses; any mismatch keeps the radio in IDLE and retries in 10 s.

`freedo` and `cc110l-vs-cc1101.md` prefer `IOCFG0 = 07` (CRC-OK packet) for the CSL end-of-frame timestamp. P2 uses `06` instead, so CRC failures are seen and counted; `06` also gives the end-of-frame edge for P5. Revisit in P5.

**Receive flow.** Interrupts only wake the radio task (`design.md`). The task blocks on a notification with a timeout (2 ms while a frame is being assembled, else 100 ms), so its watchdog check-in never stops. The pump follows freedo's `rxPump` (above): stable `RXBYTES` reads, length byte first, one byte left in the FIFO until the packet is complete (`cc110l.txt:2593-2597`), `FREQEST` and RSSI sampled in the packet right after sync (after the FIFO pump), not after it (#11). Overflow, a length of 0 or above `PKTLEN = 0x80`, or a frame stuck for 60 ms: `SIDLE`, wait for IDLE, `SFRX`, `SRX` (`cc110l.txt:1449-1451,1501`). **Deviation from freedo:** a bad CRC does not flush the FIFO. The chip still wrote exactly `1 + len + 2` bytes, so the FIFO stays aligned, and a flush would need `SIDLE`, which would cut a following packet that may already be arriving.

**Status bytes.** RSSI from the first appended byte, `RSSI_dBm = signed/2 - 74` at 868 MHz (`cc110l.txt:2130-2144`). `CRC_OK` is bit 7 of the second; bits 6:0 are reserved on the CC110L, where a CC1101 has LQI (`cc110l.txt:1747-1757`). The log prints those bits as `lqi(rsvd)` to see whether this die fills them. **[V]** (2026-11-12) they are filled: 43-48 on CRC-OK frames, so this die appears to fill an LQI-like value. `FREQEST` is printed raw and in Hz, at `26 MHz / 2^14 = 1586.9 Hz` per unit (`cc110l.txt:4429-4434`).

**Log.** One line per frame with tick time, length, CRC, RSSI, `lqi(rsvd)`, in-packet `FREQEST` and the first three MAC bytes (frame control and sequence number) only; no addresses or payload. Wake-up frames (frame type 5) are summarised per train (count, CRC OK, RSSI range, in-packet count, mean in tenths of Hz, min..max `FREQEST`). Every 60 s: `radio: 60 s: freqest in packet N, none N (stale sample dropped N), sync rssi differs N` (since #11, 2026-11-20, followed by `; our network N frames, mean +H Hz (min..max)`, "Frequency offset warning (#11)" below); frames, CRC OK and bad, wake frames, overflows, bad lengths, stale frames, re-arms, re-inits, SPI errors, and the flash ID checks. The cloud LED toggled on each CRC-OK frame (P2 test wiring); since P4 (#15) it shows the server session instead.

**Health check every 10 s.** `IOCFG0` must still read `06`; otherwise the radio lost its configuration (brown-out or reset) and is re-initialised. `MARCSTATE` IDLE is re-armed.

**Transmit guard (receive-only image).** In P2 `RADIO_TX_ALLOWED` was 0 and `#error`ed if set. Since 2026-11-17 it is a build option, default 1 (owner decision, `README.md`, "Project decisions"; `build.md`, "Build options"); a receive-only build (`make RADIO_TX_ALLOWED=0`) keeps this guard exactly, and in a transmitting build it stays the guard outside the transmit functions ("P5 link implementation (#17)" below). Every SPI header byte goes through one check in `src/cc110l.c`:
- Strobes: only `SRES`, `SCAL`, `SRX`, `SIDLE`, `SFRX`, `SNOP`. `STX`, `SFSTXON` (and `SXOFF`, `SPWD`, `SFTX`) call `fw_panic`. The check covers strobe headers with either R/W bit, since both execute the strobe (`cc110l.txt:1453-1456`). `cc110l_strobe()` is the only strobe function.
- No TX FIFO or `PATABLE` access, and no write outside `0x00-0x2E`, including a burst that would run past `0x2E`.
- Any write of `MCSM1` with RXOFF_MODE or TXOFF_MODE set to FSTXON or TX (`cc110l.txt:3929-3955`), and any `PKTCTRL0` other than FIFO mode with variable length (since 2026-11-17 also refused: fixed, infinite and the reserved length mode, `datasheets/cc110l.txt:3673-3684`), is refused.
- Every chip status byte is checked for STATE TX or FSTXON (`cc110l.txt:1381-1405`); the radio task confirms with `MARCSTATE` and, if the chip really is in a TX state, strobes `SIDLE` and stops the board (`fw_panic`, watchdog reset). The 10 s health check does the same.
The CC110L has no automatic acknowledgement and no wake-on-radio (`datasheets/cc110l-vs-cc1101.md`), so with `STX`, `SFSTXON` and the MCSM1 TX paths refused it has no way to transmit.

**Reset.** CSn low 10 µs, high 50 µs, then `SRES` with `CHIP_RDYn` (SO low) awaited before and after, bounded at 5 ms (`cc110l.txt:2398-2407`). SCLK idles low during this, where the datasheet's power-up sequence sets it high; the chip is already past its automatic power-on reset and `SRES` resets it fully either way [I], as in freedo (`.ino:582-596`). The GDO interrupts stay off from reset until the table is loaded, because `IOCFG0`'s reset value outputs a 135 kHz clock (`cc110l.txt:2894-2896`). `PARTNUM`/`VERSION` are logged; the datasheet gives `00`/`17`, the version "subject to change" (`cc110l.txt:4419-4426`).

## P5 link implementation (#17) [I]

Host-tested, built; the TX-off image was reviewed (`fw-reviewer`, "safe to flash"), flashed and verified (2026-11-17); the first test frames went out with a temporary sender, since reverted (`test-bench.md`, "First transmit test" [V]). Until 2026-11-17 the committed image could not transmit (`RADIO_TX_ALLOWED` 0, edited to 1 only in local bench images). Since the owner decision of 2026-11-17 the transmitter is built in by default: `RADIO_TX_ALLOWED` is a CMake option, default ON, and `make RADIO_TX_ALLOWED=0` builds a receive-only image (`cmake/CMakeLists.txt:25-43`, `src/cc110l.h:21-38`, `build.md`, "Build options"); the boot log's first line names the variant. What a transmitting image may send is bounded by the transmit gate, the airtime budget and the PATABLE cap (below), by the network key and by the named pairing target. Without a network key nothing is queued for the air and no ACK is prepared (`src/radio_rx.c:419`, `link_ready()` in `src/link.c:121`). Since #37 the key is set at boot from a valid network record in flash (`design.md`, "Implementation: network and counter records (#37)"); no network is created until the owner opens the first pairing window (#19, "Pairing (#19)" below), which needs a target named at build time, so on the bench there is still no key, and a build without a target has no code that creates one.

**Modules.** Hardware-independent and tested on the host: `src/mac.c`, `src/ccm.c`, `src/lowpan.c`, `src/txgate.c`, `src/csl.c`, `src/relay.c`, `src/msgq.c`, `src/link.c`. Hardware side: `src/radio.c` (task loop), `src/radio_rx.c` (interrupts, receive), `src/radio_csl.c` (the coordinator's `csl_port_*` functions), `src/radio_pair.c`, `src/radio_bringup.c` and `src/radio_flash.c` and `src/cc110l.c` (the only code that can key the transmitter). Net task side: `src/session.c` moves frames between the server and the two static 4 KB queues of `src/link.c`.

**Changes to the P2 radio setup.**

| Item | P2 | P5 | Why |
| :--- | :--- | :--- | :--- |
| Channel | 26, receive-only | 16 (`RADIO_CHANNEL`; 10 until 2026-11-17) | The test network's channel (`test-bench.md`, owner decision 2026-11-17); the bridge no longer listens on the stock channel |
| `IOCFG2` | `00` RX FIFO threshold | `07` packet received with CRC OK (`datasheets/cc110l.txt:2919`) | Its rising edge is the end of a good frame: the interrupt that sends the Enhanced ACK |
| FIFO pump | On the threshold interrupt, else every 2 or 100 ms | Every tick (1 ms) from the sync edge to the end of the frame, else every 100 ms or sooner if the coordinator needs it | No threshold interrupt any more; 1 ms is 6 bytes of the 64-byte FIFO |
| Work that can wait (flash ID, health check, minute log) | Any time | Only while no packet is arriving and no transaction holds the air; asked again after each step that may touch the flash, since flash work receives frames (#22) | Nothing may sit between a frame and its ACK |

**Enhanced ACK path.** Differs from the plan in `radio.md`, "ACK prebuild", in two points: the ACK bytes go into the TX FIFO in the interrupt, not during reception, and `STX` is strobed from IDLE, not from RX. From RX, `STX` only works if the channel is clear (`MCSM1` CCA_MODE 3, `datasheets/cc110l.txt:2253-2262`), which right after a packet it may not be; from IDLE no assessment applies.

1. Task, while the Data frame arrives: once its 16 header bytes are out of the FIFO, `ack_consider()` (`src/radio_rx.c:416`) builds the ACK. Conditions: identity and key set, the frame is a unicast Data frame addressed to our EUI-64, the coordinator is not in a train or ACK window, the uplink queue has room for the largest message, the chip's frequency registers read back as written, the GDO interrupts are on.
2. Hand-over, with the GDO interrupts masked: `cc110l_ack_prepare()` runs the transmit gate (`src/txgate.c`) on the ACK and the header it answers, and arms it only if no GDO0 edge has come since the frame was seen arriving and GDO0 is still high. So the next CRC-OK edge is that frame's.
3. Interrupt on the CRC-OK edge (`exti1_isr`, `cc110l_ack_fire_from_isr()`): `SIDLE`, `SFTX`, the 30 bytes, then `STX` in a second access. A new sync edge or the end of frame handling drops an ACK that was not sent.

Latency, estimate only, nothing measured yet: interrupt entry a few µs; about 36 bytes at 6 MHz, 60-80 µs to the `STX`; IDLE to TX 75 µs (`datasheets/cc110l.txt`, Table 5-11). The preamble should start **0.15-0.3 ms** after the CRC-OK edge, against the 0-1 ms target and the 0.35-0.39 ms of stock devices (`test-bench.md`). The interrupt can be held off by one SPI1 access of the radio task, at most a 64-byte FIFO read, about 0.1 ms; the net task's P-256 steps do not mask it. To be measured with `tools/sdr/demod.py` (#18).

**Transmit guard, from the bottom up.** Rules in `src/txgate.h`.

- `guard_header()` in `src/cc110l.c` refuses `STX`, `SFTX` and the TX FIFO except inside the transmit functions, and `SFSTXON`, `SXOFF`, `SPWD` and the `MCSM1`/`PKTCTRL0` values that transmit by themselves always (as in P2).
- **Output power.** `PATABLE` is written only by `cc110l_set_pa()`, one byte to `PATABLE[0]`, never a burst (`PATABLE[1]`), and `FREND0` must keep `PA_POWER = 0` (`datasheets/cc110l.txt:2799-2805`). It accepts only the reset value `0xC6` (9.6 dBm wire-wound, 8.5 dBm multi-layer inductors, `cc110l.txt:2834-2839,2868-2873`) and the 868 MHz settings documented at 0 dBm and below (`cc110l.txt:2816-2832,2852-2865`), read back after the write. The PA code is not monotonic: `0xC0`-`0xC5` are numerically below `0xC6` but give 10-12 dBm, so a numeric "at most 0xC6" would let them through; the check is a list. Output level `RADIO_PA_LEVEL = 0x26` (set at every bring-up), -10 dBm with wire-wound inductors (`cc110l.txt:2828`; -10 dBm is `0x27` with multi-layer ones, `:2862`; the IB01's variant is not known). Stock keeps `0xC6` (`radio.md:53`). Nothing is sent until the setting has read back since the last reset, and it is read back again before every frame and ACK and in every health check. The receive-only image now writes `PATABLE` too (a lower power, no transmission).
- `STX` is strobed in two places only: `cc110l_tx_start()` (task) and `cc110l_ack_fire_from_isr()` (interrupt). Both need `RADIO_TX_ALLOWED`, a full register table written since the last reset, and the gate's verdict on the carrier those registers give: at least 999 kHz from channel 26, on the channel plan, the image's network channel only: `RADIO_NET_CHANNEL`, default 16 (10 until 2026-11-17; `build.md`, "Build options"). Only in a channel-26 build with the opt-in `RADIO_ALLOW_CH26=1` (stage P7.1, #20) does the gate pass channel 26's own carrier, never a neighbour's, and in that build it also refuses unicast to any device but the build's pairing target (`src/txgate.h` rules 1 and 6).
- The chip's own frequency registers are read back and compared before every frame the task sends, and before every ACK is prepared; the interrupt refuses an ACK whose read-back is older than 50 ms. A chip that reset holds 800 MHz, not the table.
- Frame rules: an Enhanced ACK only as the byte-for-byte answer to a unicast Data frame addressed to our EUI-64; other frames only with our source address and of a class a coordinator sends; a beacon only flagged as pairing, on the test channel, as the answer to a Beacon Request.
- One transmission at a time: a new frame is refused while one of ours is on the air, and the interrupt sends no ACK then.
- **Airtime (duty cycle).** The test channel 16 (866.3242 MHz), like channel 10 before it, lies in the 865-868 MHz band: 25 mW e.r.p., at most 1 % duty cycle (36 s per hour) **[I]**: ERC Recommendation 70-03, Annex 1, band h1.4, recalled, not checked against a copy in this repository; our listen-before-transmit is not the regulated LBT+AFA alternative. `src/airtime.c` keeps a rolling window of 61 one-minute buckets (at least the last 60 minutes) with a budget of **30 s per hour**. The driver charges every frame before it is keyed: `cc110l_tx_start()` (wake-up and Data frames, Router Advertisements, everything the coordinator sends) and `cc110l_ack_prepare()` (an Enhanced ACK, charged when prepared, so the interrupt never touches the budget). A frame that does not fit is refused (`CC_TX_DUTY`), never queued; the coordinator fails that attempt and drops the datagram after its 3 attempts. Charge per frame: (11 + length) × 161 µs + 100 µs, above the real 160.04 µs per byte plus 75.2 µs IDLE to TX. The PHY values (crystal, channel plan, bit rate, bytes around a frame, byte time, IDLE to TX) have one home, `src/phy.h` (#34), which also says why this charge rounds up while the driver's TX watch window uses the nominal 160 µs and 75 µs plus a 2 ms margin. Logged every minute: airtime of the last hour, frames and ACKs refused for airtime. **Reset (owner decision, 2026-11-17):** the window starts empty at every boot; no record is kept over a reset, and this is not a use case to cover. A reset loop that transmits after each boot could therefore exceed the limit.
- The radio code (`src/radio_rx.c`, `src/radio_csl.c`, `src/radio_pair.c`) sends nothing while the GDO interrupts are off (storm guard or failed bring-up), and the TX-state watch of P2 now stops the board only for a TX state outside the airtime of a frame we started.

**Host tests of the driver.** `tests/host/test_cc110l.c` compiles `src/cc110l.c` with the switch set for that one translation unit and runs it against a simulated chip (`tests/host/cc110l_model.h`) that logs every `STX` with the carrier its own registers give. `tests/host/test_cc110l_off.c` runs the driver as built. `make test`: 1475660 checks in 9 programs (with `tests/host/test_airtime.c`), 0 failed (2026-11-17, after the review fixes) **[V]** on the host.

**Bench result (2026-12-10, UTC) [V].**
- Review: `fw-reviewer` "safe to flash" for 7c39384: tado app `f02bfbdd...c7996` (190984 B), default image `80affccb...d88a` (192792 B), a clean git clone builds, bootloader `ed7fce09`. Lows: the 14 zone answer ids `0xFFF0`-`0xFFFD` can be dropped by an earlier job with the same id (`src/link.c:291`, `src/csl.c:410-418`; P10 gives per-device ids); the channel-26 branch `src/link.c:274-280` is never compiled or tested.
- Flash: written over SWD 14:38-14:39 with the reviewed magic-last script, final verify passed, reset 14:39:41, build 7c39384 on the tado cloud page.
- RTT: 14:40:24 the spare's CON PUT `z/s?lid=19` (77 B datagram) to our context-0 address: "NOT A MEMBER: no answer" (restart gap, until its first relayed uplink at 14:42:32); 14:42:40 `z/p?lid=19` (56 B) answered 2.04, delivered 14:42:41 on the first attempt, short train. From 14:49 every `z/s` and `z/p` push was answered on its first send (message ids 99c9, 99cf, 99d3, 99da, 99db, 99dc; zone acks 4 to 7, dropped 0).
- Owner, by eye: before #65 the spare showed the sync icon after setpoint changes (stock does not); right after the flash it still did (the first `z/s` push after the restart went unanswered through all retries, the restart gap); once pushes were answered, no sync icon. The cause is CappyT/freedo#52 (unanswered zone pushes). The device list in flash (P10 stage 1) removes the restart gap.
- Wheel turns send home-plane uplinks to the server (113, 80, 79, 75 B frames), answered about 0.96 s later with 43 B frames (cloud answers relayed).
- SDR (`rf-bench`, channel 16, 14:49:54-14:54:54, `tools/sdr/csltrack.py`): the spare announced CSL period 3125 (1 s) in 17 of 17 Enhanced ACKs before, during and after the pushes (phase 60-64 ms; one 145 ms after a late full-train retry). So the fixed `CSL_PERIOD_US` (`src/csl.h:23`; period parsed but unused at `src/mac.c:127`) is not a cause. Our ACKs 226-234 us. Zone pushes 86 B (`z/p`) and 107 B (`z/s`); our answers 46 B (6 of 6). Answer delay after a push 828-903 ms, or 1770-1829 ms when a home-plane answer was already set up for the spare's next sample (`start()` builds the frame and decides Frame Pending at the end of the previous transaction, `src/csl.c:478,497-526`; all our downlinks were `69ec`, never `79ec`). One downlink at 14:53:02.37 got no ACK, was retried behind a full train and ACKed at 14:53:05.55.

**Follow-up, proposed, not built [I].** Cut the 1.8 s case to one period: when a job for the same device arrives after `start()`, set Frame Pending and send it in the same wake, or let a zone answer go ahead of a not-yet-sent server downlink.

**Still open.**
- Stock's own answer to a zone push, on air (length and options).
- No answer to a NON push or to another node's address: host-tested, not seen on air.
- Step 2 of #65: a device moved from another bridge holds that bridge's context-0 endpoints (`for another node` in the log); reading and writing `z/extui?lid=pzh` is not built.
- Step 3 of #65: the L2 relay of context-0 datagrams between members (freedo `relayZone`) is not built.
