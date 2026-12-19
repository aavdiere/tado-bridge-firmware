# Polite spectrum access and airtime plan (2026-12-15)

Plan for two owner goals of 2026-12-15: **(A) cut the bridge's radio traffic** and **(B) build compliant polite spectrum access (listen before talk)**, so that the bridge may use more than the 1 % duty cycle where EN 300 220 allows it. Research and plan; stage S4 (the polite access function) is built since 2026-12-16 (status at its items below; design and declarations in `radio-runtime.md`, "Polite spectrum access (stage S4, #78-#85)"). The airtime work already under way (stage 1: admission instead of drop, ACK reserve, thresholds 24/27/30 s, anchored retry before a full train, z/extui and zone relay gates at 27 s; `src/airtime.h:29-57`, `src/csl.h` "Airtime admission") is the starting point and is not repeated here.

Tags: **[V]** measured on hardware, **[D]** documented in a cited source, **[I]** our inference. ETSI texts were read from the ETSI download server (URLs below); clause, table and page numbers are those of the cited version.

## Owner acceptance (2026-12-15)

The owner accepted this plan in advance on 2026-12-15, including its decision items, and asked for a strict compliance bar: the higher airtime budget applies only as far as EN 300 220 polite spectrum access really permits it for this hardware and network; where a requirement cannot be met, the compliant fallback is the choice. The owner added: **build the polite access function in full even if a requirement cannot be met; enable the higher budget by default only if compliant, otherwise behind a build option, default off (the compliant 30 s per hour), which the owner can switch on themselves.** The decisions that follow from this are listed in "Decisions" at the end; each is the recommended choice, taken as decided.

## Summary

- **Polite spectrum access (PSA) is allowed on our channel.** Channel 16 (866.3242 MHz) is in band L, 865-868 MHz, "≤ 1 % duty cycle or polite spectrum access" (EN 300 220-2 V3.3.1 Table 4; V3.2.1 Table B.1, band 47 of Decision (EU) 2017/1483) **[D]**. With PSA the limit is **100 s of cumulative on-time per hour per 200 kHz**, plus per-transmission limits (1 s on, 100 ms off, CCA of at least 160 µs, random deferral) **[D]**.
- **AFA (frequency agility) is not required.** It is optional ("may"); with one channel the 100 s per hour is the cap, and more needs more AFA channels **[D]**. tado devices are fixed to one channel, so we stay single-channel **[I]**.
- **What we have does not meet PSA yet.** Today the bridge has a listen before transmit (3.968 ms, RSSI and sync word) but: its RSSI is sampled only about 3 times per listen; there is no 100 ms off-time; a full wake train with its frame is 1.023 s on air, over the 1 s limit; the Enhanced ACK goes without a listen, and the current standard has no exemption for it; trains are charged per frame, not by the time they hold the channel. List: "Gaps".
- **Two gaps may not close at all under the strict reading**: the CCA before the Enhanced ACK must fit the device's 1 ms ACK window, and the 100 ms off-time stops us from ACKing a frame that comes less than 100 ms after our last transmission (fragmented uplinks; since the owner decision of 2026-12-16, Decisions item 2, only when that frame does not continue a dialogue with the same device or the dialogue passes 4 s). The CCA threshold and receiver sensitivity cannot be verified without a calibrated signal source. **So the expected outcome is: PSA built in full, host-tested and bench-tested, but behind the build option `RADIO_PSA`, default off; the default image keeps 30 s per hour.**
- **Traffic is the real limit.** Model: about 8.6 s per hour fixed (periodic Router Advertisements) plus about 4.9 s per hour per device after stage 1 **[I]**. That fits about 3 devices in 27 s, about 15 in a PSA budget. With the cuts of part A (shorter short-train guard, unicast advertisements on a solicitation, longer advertisement interval) about 4.6 s fixed plus 2.8 s per device: about 8 devices in 27 s and about 25 with PSA **[I]**. A real home of 20 devices needs PSA and the cuts; with the 1 % fallback it does not fit **[I]**.

## Part B: what EN 300 220 requires

### Which texts apply

- EN 300 220-2 V3.3.1 (2025-03) merges the test methods of part 1 into part 2 (https://www.etsi.org/deliver/etsi_en/300200_300299/30022002/03.03.01_60/en_30022002v030301p.pdf). Its reference was published in the Official Journal by Implementing Decision (EU) 2025/2499 of 9 December 2025 (OJ L 11.12.2025, http://data.europa.eu/eli/dec_impl/2025/2499/oj; read in the Spanish edition, https://www.boe.es/doue/2025/2499/L00001-00003.pdf, recitals 4-9, Annex point "10 bis"), which also withdraws EN 300 220-2 V3.1.1, its point 1 applying from 11 June 2027 (Article 2) **[D]**. Until then both versions give presumption of conformity **[I]** (from the deferred withdrawal).
- EN 300 220-2 V3.2.1 (2018-06) (https://www.etsi.org/deliver/etsi_en/300200_300299/30022002/03.02.01_60/en_30022002v030201p.pdf) and V3.1.1 refer to EN 300 220-1 V3.1.1 (2017-02), clause 5.21, for PSA (https://www.etsi.org/deliver/etsi_en/300200_300299/30022001/03.01.01_60/en_30022001v030101p.pdf) **[D]** for V3.2.1 (clauses 4.5.1-4.5.4); for V3.1.1 of part 2 **[I]** (not read; the 2025 decision names V3.1.1, not V3.2.1, as the cited version).
- EN 300 220-1 V2.4.1 (2012-05), the older LBT text, is history only, but it explains where the "LBT+AFA" and the ACK exemption come from (https://www.etsi.org/deliver/etsi_en/300200_300299/30022001/02.04.01_60/en_30022001v020401p.pdf) **[D]**.
- The ETSI PDFs were downloaded to the session scratchpad only; nothing of them is in the repository.

### Band and limits

| Item | Requirement | Source |
| :--- | :--- | :--- |
| Band of channel 16 (866.3242 MHz) | Band L, 865-868 MHz, 25 mW e.r.p., "≤ 1 % duty cycle or polite spectrum access", max occupied bandwidth 3 MHz | V3.3.1 Table 4 (p. 20); V3.2.1 Table B.1 row L, band 47 of 2017/1483 (p. 22) [D] |
| Band of channel 26 (868.3237 MHz, protected) | Band M, 868.0-868.6 MHz, same rule; we never transmit there | V3.3.1 Table 4; `CLAUDE.md` hard rules [D] |
| Duty cycle exemption | Duty cycle applies to all transmitters except those using PSA in bands K, L, M, N, O, Q or W | V3.3.1 4.4.3.1 (p. 23); V3.2.1 4.3.3.0 [D] |
| Duty cycle measure | Ton_cum over Tobs 1 h over the band; "each transmission consists of an RF emission, or sequence of RF emissions separated by intervals < Tdisregard" | V3.3.1 4.4.3.2; EN 300 220-1 V3.1.1 5.4.1 (p. 28) [D] |
| Tdisregard | Declared by the manufacturer: below it two emissions count as one transmission | V3.3.1 3.1 (p. 16); EN 300 220-1 V3.1.1 3.1 [D] |
| The ACK under duty cycle | "the additional transmitter on-time from a message responder shall be declared only once" (initiator or responder) | EN 300 220-1 V3.1.1 5.4.2 (p. 29) [D] |
| EU decision | 2017/1483 band 47: 25 mW, "techniques to access spectrum and mitigate interference" or else 1 %; band 47b needs Adaptive Power Control, which we lack | `radio-runtime.md:166` (checked 2026-12-15) [D]. EUR-Lex refused automated fetches today, so the consolidated text of 2006/771/EC was not re-read [I] |

### PSA requirements

| Parameter | V3.3.1 (Table 18, 4.6) | EN 300 220-1 V3.1.1 (Table 48, 5.21) | V2.4.1 (history) |
| :--- | :--- | :--- | :--- |
| CCA before transmitting | Sense the channel at least the CCA interval; transmit if the **average** level over it is below the threshold, else defer (4.6.1.0, p. 33) | Same (5.21.1, p. 55) | LBT, 5 ms fixed listen + 0-5 ms random (9.2.2) |
| Minimum CCA interval | 160 µs | 160 µs | 5 ms |
| Deferral | Random interval before a new CCA on the same frequency; "should be consistent with the duration of transmissions" (4.6.1.0 NOTE) | Minimum deferral = CCA interval; unit declared (Table 48 note 1) | |
| Dead time (end of CCA to start of TX) | Not in Table 18 | ≤ 5 ms, declared (Table 48 note 2) | ≤ 5 ms (9.2.3) |
| Ton_max, single transmission | 1 s | 1 s | 1 s (9.2.5.2.1) |
| Ton_max, dialogue or polling sequence | 4 s (no definition of "dialogue") | 4 s | 4 s, "multiple transmissions and acknowledgements" (9.2.5.1 b) |
| Toff_min, same frequency | 100 ms "after a transmission" | 100 ms | > 100 ms after "a transmission or a communication dialogue" (9.2.1.1) |
| Tcum_on | **100 s per hour per 200 kHz** | 100 s per hour per 200 kHz | 100 s per hour per 200 kHz (9.2.5.2.3) |
| More than 100 s | "possible by implementing more AFA channels" (Table 18 NOTE) | Same (Table 48 note 3) | Same |
| CCA threshold, e.r.p. < 100 mW | ≤ RX sensitivity limit + 15 dB, 0 dBd antenna, corrected for other gains (Table 17) | Same (Table 45) | Table 12, by RX bandwidth: -90 dBm at 100 kHz, -87 dBm at 200 kHz |
| RX sensitivity limit | S = 10 log OCW[kHz] - 117 dBm (Table 11, 4.5.1.3, required for PSA) | S = 10 log RB[kHz] - 117 dBm, RB the declared RX bandwidth (Table 32) | |
| ACK without listen | **No exemption** in the text | **No exemption** | "There is no requirement for a listen time before an acknowledge" (9.2.4) |
| AFA | Optional: "may select another operating frequency" (4.6.1.0, 4.6.1.1) | Optional (5.21.1, 5.21.4) | Optional ("alternatively", 9.2.2.1) |
| Declarations | Test report records CCA interval (5.6.2.4.1, Table 61) | CCA interval, dead time, randomisation, deferral unit and range, Ton_max, Toff_min (5.21.3.2) | |

Test of the CCA interval (V3.3.1 5.6.2.4.1, Table 60, Figure 17) **[D]**: an unmodulated carrier 20 dB above the sensitivity limit or 5 dB above the CCA threshold is switched off for a time T every ≥ 10 T; T starts at 120 µs and grows until the equipment transmits; a transmission with T < 160 µs fails. Our listen must therefore see a carrier that is on for as little as about 1.2 ms out of every 1.3 ms **[I]**.

Freedo's reading agrees on two points: "the standard has no text that exempts an ACK from the listen", and 100 s per hour with a listen before talk (`freedo/docs/PROTOCOL.md:2070-2079`) **[D]**. Freedo applies it to 868.0-868.6 MHz, the stock channel's band M (`freedo/docs/OPERATION.md:560-563`) **[D]**; our test channel is band L, same rule.

### What stock does (for comparison, not as a licence)

- Stock RA pairs go about 6 ms apart (`freedo/docs/PROTOCOL.md:869-873`) and some trains start 12-22 ms after a CSL exchange ends (`:1629-1631`) **[D]**; stock trains are 254 wake-ups (`:870-871`), about 1.0 s plus the frame **[I]** from the 3.97 ms step (`docs/bench-radio.md:193`). Under the strict reading stock keeps neither the 100 ms off-time nor the 1 s on-time; it may declare a dialogue, rely on the 1 % per unit, or not comply. Unknown **[I]**.
- The stock network's channel was busy 2.4 % of the time in the P7.1 baseline (2.5-6.1 % in shorter runs) (`docs/p71-results.md:61`), coordinator and devices together **[V]**; freedo measures about 100-120 s per hour for 9 devices on stock-like traffic (`freedo/docs/OPERATION.md:557`) **[D]**. Both suggest stock uses more than 1 % for the coordinator, so PSA or a dialogue reading **[I]**.

## Part B: our hardware and code against it

### Hardware [D] unless marked

- CC110L, 49.99 kBaud GFSK, deviation 25.39 kHz, RX filter 135 kHz, channel spacing 199.95 kHz (`src/radio_bringup.c:43-47,115-145`).
- RSSI register: updates continuously in RX until a sync word freezes it; ½ dB steps; update rate 2 × BW / (8 × 2^FILTER_LENGTH) (`docs/datasheets/cc110l.txt:2109-2124`); with 135 kHz and `AGCCTRL0 = 0x91` (FILTER_LENGTH 1) about one update every 59 µs **[I]**. Typical RSSI offset 74 dB at 868 MHz, no spread given (`cc110l.txt:2140-2144`).
- Hardware TX-if-CCA exists (`MCSM1.CCA_MODE`, `cc110l.txt:2253-2266`), but only for `STX` from RX; we send every frame from IDLE, so it has no effect (`src/radio_bringup.c:36,103`).
- Sensitivity: -104 dBm typical at 38.4 kBaud with a 100 kHz filter (`cc110l.txt:599-603`); not given for our 50 kBaud, 135 kHz **[I]**.
- Occupied channel width (99 %): median 87.8 kHz, maximum 90.7 kHz over 95 of our frames on channel 16 **[V]** (`~/ib01-captures/run-1217b-psa/notes.txt` "#71 OBW", `tools/sdr/obw.py`, outside git; `radio-runtime.md` "Declarations"). The earlier Carson estimate of about 100 kHz (2 × (25.4 + 25) kHz) was too wide **[I]**.
- PA level `0x26`, about 20 dB below the reset value (`src/cc110l.h:50`, `src/radio_bringup.c:383-384`); the e.r.p. is far below 25 mW **[I]**. Antenna gain of the IB01 PCB antenna unknown.

### Our listen before transmit [D] from code

- Random backoff 0-6 × 640 µs, then a 3.968 ms listen that ends where the train starts (`src/csl.h:35-44`, `src/csl.c:775-790`); before the first frame of every transaction (`src/csl.c:995-1013`).
- Busy if a GDO0 (sync word) edge comes, a frame is arriving or ours is on the air, the channel registers do not read back, or RSSI ≥ -85 dBm at the start, at the end or at the radio task's loop passes in between, about one (`src/radio_csl.c:195-240`, `src/radio_internal.h:170-172`, `docs/radio-runtime.md:175`).
- Busy: no attempt counted, retry 20 ms later with a new backoff; 10 busy listens in a row end the attempt (`src/csl.c:693-699`, `src/csl.h:43-44`). An anchored transaction snaps its start to the device's next sample (`src/csl.c:777-783`), so the random part of the backoff disappears there **[I]**.
- The Enhanced ACK goes 0-1 ms after the device's frame with no listen (`docs/radio-runtime.md:217`; median 226 µs, `docs/open-questions.md` status item 2) **[V]**.
- A full train: 248 wake-ups at a 4.05 ms step, 1.0035 s from first to last; from the first preamble to the frame's end the channel is held 1.023 s, of which the radio is keyed 0.93 s (`docs/bench-radio.md:193,289`) **[V]**. Gaps between wake-ups about 0.37 ms **[I]** (4.05 - 3.68 ms).
- Airtime is charged per frame, (11 + length) × 161 µs + 100 µs (`src/airtime.h:64-74`); a full train is charged 0.96 s (`docs/open-questions.md:114`) **[V]**.

### Gaps (PSA mode, strict reading)

| # | Gap | Fix | Can it be closed? |
| :--- | :--- | :--- | :--- |
| G1 | RSSI sampled about 3 times per 3.968 ms listen: the pulsed-carrier test (off 120-160 µs, on ≥ 1.2 ms) can fall between samples, and the bridge would transmit | Sample RSSI at most 100 µs apart through the whole listen, busy if any sample (or the mean) is at or above the threshold; the last sample at most 100 µs before the first `STX` | Yes [I]. 40 SPI status reads in 4 ms in the radio task; the listen already blocks nothing else. Verifiable only with a pulsed carrier source, which the bench lacks (the RTL-SDR does not transmit) |
| G2 | Threshold -85 dBm against the limit: V3.3.1, measured OCW 87.8 kHz (maximum 90.7) [V]: 10 log 88 - 117 + 15 = **-82.6 dBm**; V3.1.1, RB 135 kHz: -95.7 + 15 = **-80.7 dBm**; margin 2.4 / 4.3 dB with the datasheet's typical RSSI offset, unit spread and antenna gain unknown | In PSA mode -88 dBm (5.4 / 7.3 dB margin); OCW measured on the SDR (S2-4, #71, done 2026-12-17) | Design yes [I]; **verification no** without a calibrated source |
| G3 | Deferral after busy: 20 ms + random backoff, but anchored transactions snap to the next sample, so the retry is deterministic | After busy, defer by a random 1-4 device sample periods (anchored) or random 1-8 × 20 ms (full trains, broadcasts); declare unit 640 µs, minimum 20 ms | Yes |
| G4 | No minimum off-time: the next transaction listens 4-8 ms after the last ends; RA pair copies back to back; an Enhanced ACK at any time; a train can follow an ACK at once | One "last own TX end" stamp in the driver; no listen starts before it + 100 ms; the coordinator schedules around it; in PSA mode an Enhanced ACK within 100 ms of our last TX end is prepared only if it continues a dialogue with the same device of at most 4 s (owner decision 2026-12-16, Decisions item 2), else refused (counted, the device repeats its frame); in a `RADIO_FP_COALESCE` build the same for the Frame Pending follow-up Data frame to that device (owner decision 2026-12-17, #76) | Trains: yes. **ACKs: under the dialogue reading** (Ton_max 4 s for a dialogue, Toff after it); under the strict reading only by refusing them, which hurts fragmented uplinks if the device's fragments come less than 100 ms apart (to measure, issue S2-3) |
| G5 | A full train with its frame holds the channel 1.023 s > 1 s | In PSA mode cap the train so that first preamble to frame end ≤ 0.99 s: span ≈ 0.96 s, about 237 wake-ups | Yes, at a cost: a train shorter than the 1 s sample period misses a device whose sample falls in the gap, about 3-4 % of full trains [I] (retry, or the next advertisement). Measure (S4-6) |
| G6 | The Enhanced ACK goes without CCA; neither V3.1.1 nor V3.3.1 exempts it (V2.4.1 9.2.4 did) | In PSA mode: after the frame's CRC, back to RX, wait for a valid RSSI (about 3 updates, ~180 µs [I]), ≥ 160 µs of samples, then `STX`: the ACK lands about 0.6-0.8 ms after the frame [I] | **Uncertain**, less so than first written: freedo says the device waits 0-1 ms (`freedo/docs/PROTOCOL.md:2070-2072`) **[D]**, but devices accept the stock coordinator's ACKs 1.50-1.99 ms after the Data frame (n=56, `open-questions.md` row 16, `bench-radio.md:52`) **[V]**, so the device's window reaches at least 1.99 ms; conflict recorded (`radio-runtime.md`, "Listen before the Enhanced ACK"). Our own limit is the owner's 1 ms target (`radio.md` "ACK timing", decision 2026-11-11). Bench: ACKs too late and device repeats must stay at today's level |
| G7 | Charge per frame (0.96 s per full train) while a transmission counts from first emission to last, gaps < Tdisregard included (1.023 s) | In PSA mode Tdisregard must cover the 0.37 ms gaps (else every wake-up is a transmission and G4 breaks inside the train), so charge a train by its span; 1 % mode: declare Tdisregard below the gap [I], per-frame charge stays, and 30 s charged is at most 32 s held, below 36 s [I] | Yes |
| G8 | RX sensitivity limit for PSA, -97.6 dBm at the measured 87.8 kHz OCW [V] | Nothing to build | Likely met (CC110L -104 dBm typical at 38.4 kBaud) [I]; **not verifiable** on the bench |
| G9 | Dead time (V3.1.1 only, ≤ 5 ms) | The first frame follows the listen's verdict in the same task step, about 0.1-0.3 ms [I]; with G1 the last RSSI sample is the verdict | Yes |
| G10 | Declarations (CCA interval, Tdisregard, deferral, Ton_max, Toff_min) | A table in `radio-runtime.md` when built | Yes |
| G11 | AFA | Not required; single channel, cap 100 s per hour | n/a |

**Legal standing [I].** A harmonised standard gives presumption of conformity to equipment that meets it (Directive 2014/53/EU Art. 16, as recited in 2025/2499 recital 1). The IB01 runs replacement firmware on the owner's own unit, nothing here is tested by a lab, and the owner carries the responsibility. "Compliant" in this plan means: the design meets every parameter above by its own construction and the bench data we can get, under the strict reading. G2 and G8 can only be argued from the datasheet.

### Design: the polite access function

Built in full, host-tested; what costs delivery runs only in PSA mode.

**Always on (both modes; cheap, more polite than today):**
- Dense CCA (G1) at the current threshold of the mode.
- Random deferral (G3).
- The "last own TX end" stamp and its log (G4 data, no gate in 1 % mode).

**PSA mode only, build option `RADIO_PSA` (CMake, default 0 when written; default 1 since 2026-12-16, #87):**
- Budget: hard **90 s** per rolling hour (10 s under the 100 s, as 30 is 6 under 36), admission high **84 s**, low **75 s**; z/extui and zone relay gates at the high threshold. 1 % mode keeps 30/27/24 s (stage 1).
- Span charging for trains (G7); the Enhanced ACK charged as now.
- Toff_min 100 ms after every transmission, and after a dialogue; an Enhanced ACK that continues a dialogue with the same device, at most 4 s long, is exempt (G4; owner decision 2026-12-16, Decisions item 2; was: ACKs included), and so is the Frame Pending follow-up Data frame to that device in a `RADIO_FP_COALESCE` build (owner decision 2026-12-17, #76).
- Full-train cap 0.99 s on air (G5).
- CCA before the Enhanced ACK (G6).
- Threshold -88 dBm (G2).
- A channel-26 build cannot select it (`_Static_assert`, like `TXGATE_NET_ON_PROTECTED`); the protected-channel rule does not change.
- The boot banner names the mode, and the minute log prints: listens, busy by RSSI and by sync, deferrals, ACKs refused for Toff, ACKs refused for CCA, trains capped, airtime used against the mode's budget.

**Default rule.** `RADIO_PSA` stays default 0 unless every gate G1-G9 is closed with **[V]** bench evidence, or by a cited document where the bench cannot measure. G2 and G8 cannot be closed by measurement on this bench, so **the expected result was default 0**: the owner switches it on themselves (`make RADIO_PSA=1`). **Overridden by the owner on 2026-12-16 (#87, "Turn it on by default"): default 1, with G2, G6 and G8 open; see `README.md` "Project decisions".** Every PSA image is radio-transmit code and needs a `fw-reviewer` "safe to flash" verdict (`CLAUDE.md`, bench permission).

### Resulting allowed airtime

| Mode | Regulatory cap | Our hard budget | Admission (high / low) | Status |
| :--- | :--- | :--- | :--- | :--- |
| 1 % duty cycle (default) | 36 s per hour over the band | 30 s | 27 / 24 s | Compliant [I] |
| PSA, single channel | 100 s per hour per 200 kHz, plus 1 s on, 100 ms off, CCA ≥ 160 µs, random deferral | 90 s | 84 / 75 s | Built behind `RADIO_PSA`; compliant only once G1-G9 hold |
| PSA with AFA | More than 100 s | - | - | Not possible: tado devices are on one channel [I] |

## Part A: traffic

### Per-device airtime model [I]

Costs per transmission as charged (`docs/open-questions.md:114`) [V]: full train 0.96 s (248 wake-ups at 3.80 ms), short train 0.08-0.10 s (21-23), Enhanced ACK about 6.5 ms (92 ACKs, 0.6 s), beacon 7 ms. Rates from the 2026-12-15 run (2 devices, 20:13:57-20:55:56, 0.70 h, same row), with the pairing-window items left out:

| Item | Rate | Cost | Today (before stage 1) | After stage 1 |
| :--- | :--- | :--- | :--- | :--- |
| Periodic RA, every 200-600 s (`src/link.c:93-102`) | 9 per hour | 0.96 s | 8.6 s/h fixed | 8.6 s/h fixed |
| Server downlinks, short train | (57 - 21) / 0.70 / 2 ≈ 26 per device-hour | 0.077 s | 2.0 | 2.0 |
| Zone answers, short train | 21 / 0.70 / 2 ≈ 15 | 0.095 s | 1.4 | 1.4 |
| Enhanced ACKs | 92 / 0.70 / 2 ≈ 66 | 6.5 ms | 0.43 | 0.43 |
| Retries after one miss | 3 / 0.70 / 2 ≈ 2.1 | 0.96 s full; about 0.17 s anchored wide (stage 1) plus some full | 2.0 | 0.5 |
| Solicited RA (steady state unknown; the 2 seen followed pairings) | assume 0.5 (today's 2 / 0.70 / 2 = 1.4) | 0.96 s | 1.35 | 0.48 |
| z/extui | about one read per member and boot | - | 0.1 | 0.1 |
| **Per device** | | | **about 7.3 s/h** | **about 4.9 s/h** |

Check: today's model gives 8.6 + 2 × 7.3 ≈ 23.2 s per hour for 2 devices, against 23.5 s measured with no window open (`docs/open-questions.md:114`) [V].

Total T(N) = fixed + N × per device:

| N devices | Today | After stage 1 | After stage 1 + cuts C1-C3 |
| :--- | :--- | :--- | :--- |
| 2 | 23 s/h | 18 s/h | 10 s/h |
| 9 | 74 s/h | 53 s/h | 30 s/h |
| 20 | 155 s/h | 107 s/h | 61 s/h |
| Max at 27 s admission (1 %) | 2 | 3 | 8 |
| Max at 84 s admission (PSA) | 10 | 15 | about 25 (span charging adds about 7 % on trains) |

The rates per device depend on what the server and the zones send; a real valve's traffic is not known per hour, so these are orders of magnitude to be replaced by S2 measurements.

### Cuts beyond stage 1, ranked by saving at 20 devices

| Rank | Cut | Saving N=2 / N=20 | Departure from stock | Risk | Bench test |
| :--- | :--- | :--- | :--- | :--- | :--- |
| C1 | **Shorter short-train guard**, set from measured anchor error (CSL anchor tracking). Today 40 ms + 30 ppm × age each side (`src/csl.h:26-27`), so 21 wake-ups. If the error stays under 5 ms: 12 ms + 30 ppm × age, about 8-9 wake-ups, 0.045 s instead of 0.087 s | 3.4 / 34 s/h (1.7 per device) | Stock's own guard unknown; ours shorter | Misses rise if the anchor error is larger than measured; stage 1's wide retry catches one miss | First log the anchor residual (S2-1). Then 2 valves 4 h: attempt-1 delivery of short trains ≥ today's (no-ack lines per hour not higher) |
| C2 | **Unicast RA on a short train** to a member that solicits and has an anchor (RFC 4861 6.2.6 allows a unicast answer); broadcast when 2 or more members solicit within 10 s or no anchor | 0.9 / 8.6 s/h (0.43 per device, rate uncertain) | Stock answers with a broadcast train (`freedo/docs/PROTOCOL.md:1625-1637`) | A member may ignore a unicast RA | Spare: power-cycle it (it solicits), check the RA reaches it (it keeps reporting, no second RS within 60 s) |
| C3 | **RA interval 600-900 s** instead of 200-600 s (Router Lifetime 1800 s unchanged, `src/lowpan.c:626`) | 4.0 / 4.0 s/h | Stock and Contiki: 200-600 s (`freedo/docs/PROTOCOL.md:1618-1620`) | A device stops reporting after about 20 min without an RA (`:1620-1622`); 900 s leaves 300 s; one missed RA puts a device past 20 min, it then solicits and gets one (C2) | 2 valves, 6 h: no device silent > 20 min in the server log; RS count per hour; uplinks per hour unchanged |
| C4 | **Coalescing downlinks** to one device behind one train: the frame carries Frame Pending and the next frame follows without a train, as stock sets FP while another frame waits (`freedo/docs/PROTOCOL.md:1556-1559`). Hold a zone answer up to about 300 ms for a server downlink to the same device | ≤ 1.0 / ≤ 10 s/h (≤ 0.5 per device after C1) | Stock sets FP; how stock sends the following frame (train or not) is unknown | Device may sleep after the frame despite FP: the follow-up is lost and retried with a train | Spare: 50 FP pairs; the second frame ACKed without a train in ≥ 95 % (bench 2026-12-17 [V]: 98.0 % in a 1 % build, 0 % in a PSA build, which waits for Toff; see S3-5) |
| C5 | **Fewer server answers.** Count downlinks by kind first (S2-2); then e.g. tanoclo answering device CONs with fewer separate messages | unknown, ≤ 2 / ≤ 20 s/h; **measured (S3-6): about 0.05 / 0.5 s/h**, since tanoclo already sends one piggybacked ACK per CON | tanoclo change; prepared on the owner's fork, the owner opens the PR | Server semantics | Per-kind counts before and after |
| C6 | **No RA pair at window open**: the pair goes only when the joiner solicits under the pairing key (it does, within 1.4 s, `freedo/docs/PROTOCOL.md:875-876`) | 1.9 s per window (event) | Stock sends the window's first pair before any joiner frame (`:872-873`) | A joiner that waits for an RA without soliciting | Spare paired 3 times through the app and the button: all pair at first try |
| C7 | **Frame Pending in our Enhanced ACK** when a downlink for that device is queued, to send it without a train while the device listens (802.15.4 indirect transmission) | unknown, potentially most of the zone answers | Not seen in stock captures: stock never sets FP in its Enhanced ACKs (0 of 4582), so no precedent (`~/ib01-captures/run-1217b-psa/analysis-92-70-82.md`:6, "Valve B misses (#92)" in `radio-runtime.md`) [V] | tado devices may not listen after an ACK; the ACK is prepared before the frame is decrypted, so zone answers would not be queued yet | Research first: SDR on the spare after an ACK with FP; only if it listens is a design worth it |

Not a cut: the per-frame charge rounds up about 3 % on wake-ups (3.80 vs 3.68 ms), but G7 shows that the held time is longer still; leave it.

## Stages and issues

Milestone proposal: **"Airtime: polite access and traffic cuts"**. Stage 1 belongs to the work already under way and is not listed. Every stage that changes transmitting code ends with a `fw-reviewer` "safe to flash" verdict before it is flashed.

### Stage S2: measure (no behaviour change)

1. **S2-1 Log CSL anchor error on every Enhanced ACK.** The predicted sample against the phase the ACK reports, in µs, with the anchor's age. Acceptance: host test; minute line with min/median/max and count; 4 h on 2 valves recorded in `radio-runtime.md` [V]. **Status 2026-12-15: built (commits 6771f5d, 0460226), host tests pass; the line also gives per device the oldest anchor and the base guard it needed (`radio-runtime.md`, "Measurement log lines of stage S2"). Data collected 2026-12-15/16 (4.07 h, 2 valves): `radio-runtime.md`, "S2 baseline of the 4 h run" [V]. Open: `fw-reviewer` verdict.**
2. **S2-2 Count downlinks by kind.** Server request, server answer, zone answer, z/extui, relay hop, RA periodic, RA solicited, retry; with airtime per kind each minute. Acceptance: host test; 4 h run summarised; the model table above replaced by measured rates. **Status 2026-12-15: built (commit 282bb35), host tests pass; also counted: d/pair, RA pairs, Enhanced Beacons, our Enhanced ACKs and the minute's total. Data collected 2026-12-15/16: 63.6 s in 4.07 h, about 15.6 s/h, per kind in `radio-runtime.md`, "S2 baseline of the 4 h run" [V]. Open: `fw-reviewer` verdict.** **Done 2026-12-17 (#69): measured rates in `radio-runtime.md`, "S2 baseline of the 4 h run" and the S5-1 table replace the model table; `fw-reviewer` verdict covered by the SAFE verdicts of later images that contain the code [I].**
3. **S2-3 Measure the spacing of a device's fragments and back-to-back frames.** From RTT stamps of frames from one source less than 200 ms apart. Acceptance: histogram for 2 valves over 4 h; answers whether G4 breaks fragmented uplinks. **Done 2026-12-17 (#70): fragments 7-18 ms apart, dialogues at most 0.27 s; strict Toff would refuse the second fragment's ACK, the dialogue reading covers it [V/I] (`radio-runtime.md`, "Fragment and frame spacing (S2-3, #70)").**
4. **S2-4 Measure the occupied channel width (99 %) of our frames on the SDR.** Acceptance: OCW in kHz, method and the threshold limits of G2 computed from it, recorded in `radio-runtime.md`; captures kept out of git. **Done 2026-12-17 (#71): 99 % OBW median 87.8 kHz, maximum 90.7 kHz [V]; G2 limit -82.6 dBm (V3.3.1); recorded in `radio-runtime.md` "Declarations" (`~/ib01-captures/run-1217b-psa/notes.txt`, outside git).**

### Stage S3: traffic cuts

5. **S3-1 Short-train guard from S2-1 data (C1).** Acceptance: guard = max(10 ms, 1.5 × the 99.9th-percentile error) + 30 ppm × age; host test; 4 h bench: no-ack lines per hour not above the S2 baseline, airtime per short train down. **Status 2026-12-16: built (#72), host tests pass. The 245 errors of the 2026-12-15/16 run lie on a steady drift line per valve (+11 to +15 ppm and −2 to −9 ppm); with 30 ppm of the age taken off none is above 236 µs (the 99.9th percentile cannot be told from the maximum with 245 errors), so the guard is the 10 ms floor + 30 ppm × age (was 40 ms); expected about 7 instead of 23 wake-up frames per short train, about 3.1 s/h less on the bench (`radio-runtime.md`, "Short-train guard"). Bench 2026-12-16 (`fa9331f`, 70 min): 8 no-ack first attempts in 63 short trains, 6.9 per hour against the baseline 1.5, although the anchor put the sample 10-20 ms inside the train each time; acceptance failed. The floor is back at 40 ms (the anchor error cannot show when a valve really listens); the formula and the S2-1 measure stay (`radio-runtime.md`, "Short-train guard").** **Closed 2026-12-17 as not needed (owner decision, `docs/README.md`): not retried after #91; saving about 1.7 s/h per valve against the 90 s/h PSA budget, and stock's short trains are 21-22 wake-up frames too.**
6. **S3-2 Unicast RA for a member's solicitation (C2).** Acceptance: host tests (anchor known: unicast short train; no anchor or 2 solicitors in 10 s: broadcast); spare power-cycle test passes. **Status 2026-12-16: built (commit 90f9e23, #73), host tests pass. Each unicast advertisement is checked on the air (60 s without another solicitation of its device: `VERIFIED`; sooner, or failed: broadcast at once; 3 not taken in a row: unicast off until reboot), so the unverified acceptance by tado devices shows in RTT and falls back by itself (`radio-runtime.md`, "ICMPv6 for our own addresses, unicast and fewer Router Advertisements"). Open: `fw-reviewer` verdict, then the spare power-cycle test.** **Done 2026-12-17 (#73): host tests pass; on the bench 3 unicast advertisements in `run-1216d-psa`, all delivered and VERIFIED (a real valve solicited, no spare power-cycle needed) [V, `rtt.log` of the run, outside git]; `fw-reviewer` SAFE on the images since `ec509dc` [I].**
7. **S3-3 RA interval 600-900 s (C3).** Acceptance: constants changed with the reason; 6 h bench, no device silent > 20 min, RS per hour recorded. **Status 2026-12-16: built (commit 73c14a5, #74), host tests pass; M1's overdue rule moved to 960 s (it must exceed the longest interval, or every periodic advertisement would go in the 27 s class), with static asserts. Open: `fw-reviewer` verdict, then the 6 h run.**
8. **S3-4 No RA pair at window open (C6).** Acceptance: host test (no pair until the joiner's RS); 3 pairings of the spare pass at first try. **Status 2026-12-16: built (commit f5dd92d, #75), host tests pass. With #88 (commits 87f5b35, 504252e) a joiner that sends no RS gets the pair before its `d/pair`, and a Neighbor Solicitation for our address is answered (the 2026-12-15 real device that was not factory-reset needed both). Acceptance met 2026-12-17 (#75 closed): 3 pairings of the spare at the first try (2026-12-16 07:06Z, 2026-12-17 20:09:02Z opened from tanoclo, 20:11:21Z opened with the button) on `51c3848-psa`, channel 16 [V] (`~/ib01-captures/pair-1217/notes.txt`:3-4, `rtt.log`, outside git; tanoclo stands in for the tado app, which cannot be used while the bridge is on tanoclo, owner choice 2026-12-17). In both new pairings the joiner sent no RS and the RA pair went before `d/pair`; found copies answered 2.03 x2, `z/extui` 2.05 ours; NS for our address 0. Open for #88: a device that is not factory-reset.**
9. **S3-5 Coalescing with Frame Pending, trial (C4).** Acceptance: build-time option, default off; bench ≥ 95 % follow-ups delivered without a train, else closed as "not supported" with data. **Status 2026-12-17: built behind `RADIO_FP_COALESCE` (default 0, refused on channel 26; commits `7e1e13e`, `45d9d73`), host tests pass. With the option off the images are the same code as before (only the build id and one `__LINE__` differ). The follow-up goes about 2-4 ms after the device's ACK in a 1 % build and about 95 ms after it in a PSA build, which waits for Toff (the dialogue reading covers our ACKs only); the 300 ms hold of a zone answer is not built (`frame-pending-trial.md`). Bench 2026-12-17 (`fw-reviewer` SAFE, images `1c6333a-fp-psa0`/`-psa1`) [V]: 1 % build 50 of 51 pairs ACKed without a train (98.0 %, acceptance met; valves listen at least ~2 ms after a Frame Pending ACK; follow-up ACKed 44 of 45 on the SDR); PSA build 0 of 51 (49 busy: our ACK to the valve's answer 14-30 ms later moves Toff past the follow-up's listen, so it falls back to a train; all pairs delivered). Usable in the default build only if the owner extends the dialogue reading to a Frame Pending follow-up Data frame: pending owner decision, asked 2026-12-17; option was default 0 at this point; #76 open.** **Owner decision 2026-12-17: "yes, extend the dialogue rule" (Decisions item 2). Built and host-tested: in a PSA build the follow-up goes about 2 ms after the device's ACK, within Toff, as part of the dialogue (`frame-pending-trial.md`, "PSA and the dialogue reading"); option was still default 0 then. Bench 2026-12-19 (`a0fa342`, `fw-reviewer` SAFE) [V]: PSA build 51 of 51 follow-ups ACKed without a train (100 %, acceptance met; valve A 27/27, B 24/24; follow-up about 2.0 ms after the valve's ACK on the SDR; channel 26 ours 0; `~/ib01-captures/fp-1219/notes.txt`, outside git). #76 closed 2026-12-19. Owner decision 2026-12-19: the option is default 1, 0 for channel-26 builds (`fw-reviewer` verdict and bench confirmation of the default image pending).**
10. **S3-6 Server answers (C5).** Acceptance: from S2-2 data a written proposal; any tanoclo change on the owner's fork. **Done 2026-12-17 (#77): proposal in `radio-runtime.md`, "Server answers (S3-6, C5, #77)". Every server answer is already one piggybacked ACK to a device CON (250 of 250 in `run-1216d-psa`), as the tado cloud does. The cost is the wake-up train (about 78 % of 113 ms), not the message, so C5 has almost nothing to cut. The one downlink no device needs is tanoclo's 4-hourly NON time broadcast to the valves (5 of 255). Branch `fix/time-broadcast-bridges-only` (commit `f57e1ba`) on the owner's fork sends it to bridges only, about 0.05 / 0.5 s/h at N=2 / 20; the owner opens any PR. The large lever, an answer without a train, goes to C7 and #92 as research.**

### Stage S4: polite access function

11. **S4-1 Dense CCA (G1, G9).** RSSI at most 100 µs apart through the listen, the last within 100 µs of `STX`. Acceptance: host test with a model RSSI pulse of 1.2 ms in a 1.32 ms period → busy; minute log counts; both modes. **Status 2026-12-16: built (branch `s4-polite-access`), host tests pass (`test_cca`, `test_first_frame_cca()`, `test_final_cca()`); the listen is a spin of the radio task, samples about 48 µs apart, last sample about 50 µs before the STX [I]. Open: `fw-reviewer`, bench.** **Done 2026-12-17 (#78): host tests pass, minute log counts, both modes; `fw-reviewer` SAFE on the images since; the pulsed-carrier check stays open as gate G1.**
12. **S4-2 Random deferral (G3).** Acceptance: host test of the deferral distribution for anchored and full-train jobs; no change to attempts counting. **Status 2026-12-16: built, host test `test_deferral()` passes (both modes). Open: `fw-reviewer`, bench.** **Done 2026-12-17 (#79): host test `test_deferral()` passes; in the 12 h run deferred 0 [V].**
13. **S4-3 `RADIO_PSA` build option and budgets (90/84/75 s), span charging (G7).** Acceptance: CMake option, default 0 at the time (default 1 since 2026-12-16, #87); boot banner names the mode; `_Static_assert` that a channel-26 build cannot select it; host tests of both budget sets and the span charge. **Status 2026-12-16: built; refused for channel 26 by the Makefile, CMake and `src/psa.h`; host tests pass (`test_airtime(_psa)`, `test_psa_rules()`, `test_channel_build.sh`). Open: `fw-reviewer`, bench.** **Done 2026-12-17 (#80): acceptance met; the default 0 was superseded by the owner decision of 2026-12-16 (#87).**
14. **S4-4 Toff_min 100 ms (G4).** Acceptance: host tests: no listen within 100 ms of the last TX end; RA pair copies ≥ 100 ms apart; in PSA mode an ACK within 100 ms is refused and counted. **Status 2026-12-16: built, host tests pass (`test_toff()`, `test_psa_rules()`, the driver's random test checks every STX). 1 % builds count the ACKs PSA would refuse (G4 data). Open: `fw-reviewer`, bench (S2-3).** **2026-12-16, dialogue reading (owner decision, Decisions item 2): built (commits `911cc4a`, `478f624`); an ACK within Toff goes when it continues a dialogue with the same device, at most 4 s from the dialogue's first frame; host test `test_dialogue()`; minute line `acks sent inside a dialogue N, dialogue over 4 s N, other device inside toff N` (`radio-runtime.md`, "Dialogues"). Open: `fw-reviewer`, bench.** **Done 2026-12-17 (#81): host tests; in the 12 h run 18 ACKs of another device refused for Toff, 0 frames refused for Toff [V].**
15. **S4-5 Ton_max 1 s (G5).** Acceptance: in PSA mode no train plus frame over 0.99 s on air (host test across frame lengths up to `MAC_FRAME_MAX`); SDR check of the span. **Status 2026-12-16: built, host test `test_ton_cap()` passes; the driver refuses past 1 s. Open: `fw-reviewer`, SDR check.** **Done 2026-12-17 (#82): SDR span of 89 capped trains at most 984.05 ms by model, none over 0.99 s [V] (`radio-runtime.md`, "PSA bench run S5-1 (#86)").**
16. **S4-6 CCA before the Enhanced ACK (G6).** Acceptance: in PSA mode RX, RSSI valid, ≥ 160 µs of samples, then `STX`; SDR: ACK delay distribution; bench: device repeats and ACKs too late per hour against the S2 baseline. **Status 2026-12-16: built (PSA builds only; the 1 % build's ACK path is the same machine code as before), host test `test_ack_listen()` passes; ACK expected about 0.72 ms after the frame, at most about 0.83 ms [I] (timing analysis in `radio-runtime.md`). Open: `fw-reviewer`, SDR and bench.** **Done 2026-12-17 (#83): ACK delay on the SDR (71 ACKs, median 715.0 us, max 730.4 us); `acks failed 0` in all 754 minute lines, retries 1.7 an hour against 2.0 baseline [V]; compliance of the CCA stays open as gate G6.**
17. **S4-7 PSA threshold -88 dBm (G2).** Acceptance: constant per mode; busy-by-RSSI rate on channel 16 over 4 h recorded. **Status 2026-12-16: built (`PSA_CCA_BUSY_DBM`, `src/psa.h`). Open: the 4 h busy-by-RSSI rate.** **Done 2026-12-17 (#84): constant per mode; busy by RSSI 0 in 656 listens, deferred 0 over the 12.57 h run on channel 16 [V, `rtt.log` of `run-1216d-psa`]; the threshold against a calibrated source stays open as gate G2.**
18. **S4-8 Declarations (G10).** Acceptance: table in `radio-runtime.md` (CCA interval, Tdisregard, deferral unit and range, Ton_max, Toff_min, threshold, budget). **Status 2026-12-16: table written (`radio-runtime.md`, "Declarations (G10, #85)").** **Done 2026-12-17 (#85).**

### Stage S5: verify and decide the default

19. **S5-1 PSA bench run.** `fw-reviewer` verdict, then 12 h on 2 valves with `RADIO_PSA=1` on channel 16. Acceptance: each gate G1-G9 marked closed [V], closed [D] or open; delivery per kind against the S2 baseline; nothing of ours on channel 26 (SDR). **Status 2026-12-17: run done (`run-1216d-psa`, `cdc1548-psa`, 12.57 h, 2 valves, channel 16); report `radio-runtime.md`, "PSA bench run S5-1 (#86)" [V]. 636 of 636 delivered; no-ack first attempts 1.4 an hour against 1.5; airtime 9.97 s/h against 15.6; 0 of ours on channel 26. Gate table below. Delivery per kind compared against the S2 baseline in `radio-runtime.md` (every kind delivered; airtime down mainly by RA periodic). Acceptance met: each gate marked, delivery per kind compared, nothing on channel 26; #86 closed. The gates left open (G1, G2, G6 compliance, G8) are recorded with the owner decision of 2026-12-16 to make PSA the default (#87).**
20. **S5-2 Default decision.** Acceptance: if every gate is closed, flip the default to 1 with the evidence in `README.md` "Project decisions"; otherwise record which gates stay open and keep 0. Expected: 0 (G2, G8 not measurable; G6 uncertain). **Status 2026-12-16: the owner decided the default is 1 without waiting (commit `eab8561`, #87), knowing G2, G6 and G8 are open and the dialogue reading rests on an undefined term (compliance risk, `README.md` "Project decisions"). S4 is flashed on the bench and the 12 h run `run-1216d-psa` (S5-1, #86) is in progress until 2026-12-17 02:54Z; the gate table is to be marked from its results. #87 stays open until the end-of-run report in #86.** **Decided by the owner on 2026-12-16 (commit `0bb62c5`, `README.md` "Project decisions"); closed with the S5-1 report (#87). The default image `0bb62c5` (sha256 `2c91b70e...`, identical to `cdc1548-psa` apart from the build hash, `fw-reviewer` SAFE) has been on the bench since 2026-12-17 03:01:56Z by OTA, boot confirmed (reported by the main session; not in the run notes).**

**Gate table after S5-1 (2026-12-17).** Source of every [V]: `~/ib01-captures/run-1216d-psa/notes.txt`.

| Gate | Result | Reason |
| :--- | :--- | :--- |
| G1 dense CCA | Open (design built [I]) | Host tests `test_cca`, `test_first_frame_cca()`, `test_final_cca()` pass; the run shows no refused or deferred frame by RSSI, but a pulsed carrier source is needed to test it and the bench lacks one |
| G2 threshold | Open | -88 dBm built (`PSA_CCA_BUSY_DBM`); not verifiable without a calibrated source; the busy-by-RSSI rate over the 12 h is not in the notes |
| G3 deferral | Closed [D] by construction | Host test `test_deferral()`; the run notes carry no deferral counts, so no [V] |
| G4 Toff_min | Closed [V] under the dialogue reading | Dialogue ACKs 214, dialogue over 4 s 0, ACKs of another device inside Toff refused 18, frames refused for Toff 0 (notes:55). The compliance risk of the reading stays (Decisions item 2) |
| G5 Ton_max | Closed [V] (SDR span check, #82) | Host test `test_ton_cap()`; full-train deliveries 63 (notes:50), frames refused for Ton 0 (notes:55); SDR span of the 89 capped full trains measured: at most 984.05 ms by model, 980.0 ms raw, none over 0.99 s (`~/ib01-captures/run-1217b-psa/analysis-92-70-82.md`:14; the 3 boot-time capped trains were before the SDR started); trains capped 66 in the run (`radio-runtime.md`, "PSA bench run S5-1 (#86)") |
| G6 CCA before the ACK | ACK delay closed [V]; compliance open | Enhanced ACK delay median 715.0 µs, 5-95 % 681.8-722.0, max 730.4, none over 1 ms (n 71, notes:65). CCA compliance is still a reading, see Decisions item 2 and the dialogue decision |
| G7 span charge | Closed [D] by construction | Host tests; airtime 9.97 s/h, maximum rolling hour 14.5 s of 90 s (notes:54) is no check of the charge itself |
| G8 sensitivity | Open | Not verifiable on this bench |
| G9 dead time | Closed [D] by construction | Host tests, 0.1-0.3 ms by design [I]; no measurement in the run |
| G10 declarations | Closed [D] | `radio-runtime.md`, "Declarations (G10, #85)" |
| Channel 26 | Closed [V] | Ours 0, images 0 (notes:56) |

By the rule of the default, G1, G2, G6 and G8 are not closed [V]; the owner set the default to 1 regardless on 2026-12-16 (#87).

## Decisions (owner acceptance 2026-12-15)

Taken as decided with the plan's acceptance; each is the recommended choice.

1. **PSA behind `RADIO_PSA`, default 0.** Built in full; the default image keeps the 1 % budget (30/27/24 s). Default 1 only when S5-2 finds every gate closed. The owner may build `RADIO_PSA=1` themselves. **Superseded 2026-12-16 (owner, #87): default 1 (0 on channel 26); `make RADIO_PSA=0` builds the 1 % mode.**
2. **Reading of EN 300 220 in PSA mode.** Decided 2026-12-15: the strict reading, Toff_min 100 ms after every transmission, ACKs included; Ton_max 1 s for a train with its frame (the 4 s dialogue limit not used); CCA before the Enhanced ACK; trains charged by span. **Amended by the owner on 2026-12-16 ("implement the alternative instead, to reduce the held-back ack and extra retries"): the dialogue reading for Enhanced ACKs.** EN 300 220 allows Ton_max 4 s for a "dialogue or polling sequence" (V3.3.1 Table 18; EN 300 220-1 V3.1.1 Table 48; V2.4.1 9.2.5.1 b, "multiple transmissions and acknowledgements"), and V2.4.1 9.2.1.1 puts Toff "after a transmission or a communication dialogue" **[D]**. So an Enhanced ACK of ours (all ACK rules unchanged: a frame addressed to our EUI-64, never channel 26) may go within Toff when it continues a dialogue with the device it answers: our last transmission was to that device (our Data frame or its train, or our ACK to it) and ended less than 100 ms before, and the dialogue, from the start of its first frame, ours or the device's, to the end of this ACK, stays within 4 s. Beyond 4 s, or for another device within Toff, the ACK is refused as before. Toff 100 ms still applies after the dialogue: no train, advertisement, beacon or other new transmission until 100 ms after our last transmission of it. The CCA before the ACK, Ton 1 s per transmission (train with frame), span charging and the 90/84/75 s budget are unchanged; dialogue ACKs are charged as every ACK. **Compliance risk [I]:** V3.3.1 does not define "dialogue" (row "Ton_max, dialogue" above), and a test lab could take the strict reading, under which an ACK within Toff is a new transmission that breaks Toff_min; this weakens the case for gate G4 and is one more reason the default stays `RADIO_PSA=0`. **Extended by the owner on 2026-12-17 ("yes, extend the dialogue rule", #76):** in a `RADIO_FP_COALESCE` build the Frame Pending follow-up Data frame to the device that has just ACKed our Frame Pending frame may also go within Toff as part of the same dialogue, under the same 4 s bound, and continues it (our next ACKs to the device stay dialogue ACKs); trains, RAs, beacons and every other new transmission keep Toff, the CCA before the follow-up, Ton 1 s and the budgets are unchanged (`frame-pending-trial.md`, "PSA and the dialogue reading"). **Compliance [I]:** that a Data frame of ours within Toff is part of a dialogue is the owner's reading of V2.4.1 9.2.5.1 b ("multiple transmissions and acknowledgements"); the strict reading would count it as a new transmission inside Toff.
3. **PSA budget 90 s hard, 84 s and 75 s admission.**
4. **CCA threshold:** -85 dBm in 1 % mode (as now), -88 dBm in PSA mode.
5. **Dense CCA and random deferral in both modes**, so the default image is also more polite than today.
6. **No AFA.** Single channel 16; no PSA in a channel-26 build; the protected-channel rules are unchanged.
7. **Short-train guard from measured anchor error**, never below 10 ms plus 30 ppm of the anchor's age (C1, after S2-1).
8. **Unicast RA on a short train** for a soliciting member with an anchor; broadcast otherwise (C2).
9. **RA interval 600-900 s** if the 6 h test passes, else back to 200-600 s (C3).
10. **No RA pair at window open**; the pair answers the joiner's solicitation (C6), if the 3 pairings pass.
11. **Frame Pending coalescing as a trial** behind a build option, default off, enabled only at ≥ 95 % delivery (C4). **FP in our Enhanced ACK (C7): research only.**
12. **Server answers: measure first**; tanoclo changes on the owner's fork, the owner opens any PR (C5).
