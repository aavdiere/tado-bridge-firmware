# Re-pair of a known device (#42): results

Bench run r4 of 2026-12-07, channel 16 only (nothing of ours was seen on channel 26; it was not in the SDR view). Captures and outputs stay outside git, in `~/ib01-captures/repair42b/`. Tags: **[V]** measured on hardware, **[D]** documented, **[I]** our inference. Background: issue #42 (first `d/pair` train of a re-pair used the stale anchor of the device's earlier membership), earlier bench run `bench-radio.md`, "Remote pairing trigger (#40) result" and "Joiner report (#41)".

## Result in one line

The fix works as designed [V]: the first `d/pair` attempt of a re-pair now goes on a full train, not on the stale anchor. Its single miss is on the spare's side and not caused by the fix [I].

## The change and its review

- Commit `3b7f74a`: the bridge drops the pairing target's CSL anchor when a re-pair exchange starts (`src/csl.c:117-123` anchor forget, `src/link.c:157-173`, `src/pair.c:144-156`) [D]. Commit `b778a10` adds `tools/sdr/repair42.py`, which lines up the `d/pair` trains of a re-pair against the CSL grid (receive-only, offline) [D].
- `fw-reviewer` verdict "safe to flash", 2026-12-07, no High or Medium findings [V]. Rebuild identical: application `tado-bridge.bin` 178152 B, sha256 `303e1bbbbfb18681f8c251dbabcda65fea275b5f878b266b1fb60d506794e5ee`; bootloader 6100 B, sha256 `ed7fce090c22237554810f14a32ce71d1026c8d46b58320b824cc31c320868f7` (unchanged) [V].
- Host tests: 776,283,121 checks, 0 failed [V]. New tests: `tests/host/test_csl.c:430` `test_anchor_forget` and `tests/host/test_link.c:451` `test_repair_anchor`; with the drop disabled `test_link` fails 4 checks [V].
- Flashed the application only, over OpenOCD, verified, 2026-12-07 about 16:31 UTC [V].

## Bench run r4

- The pairing window opened 16:37:40 UTC (tanoclo localhost route, 300 s); the owner put the spare in pairing mode [V]. Beacons seq 07 and 08 went to the target; request end to beacon preamble 4052.8 and 4054.0 us (earlier runs 4055.5-4058.1 us; RTT STX 3915 us) [V]. PAIRED 16:37:53.8, `found` answered 2.03, window closed 16:38:02 [V].
- SDR: `rtl_sdr -f 865924158 -s 2400000 -g 8.7` through `tools/sdr/timedcap.py`, 900 s, decoded with `tools/sdr/demod.py`, evaluated with `tools/sdr/repair42.py` [V].

### `d/pair` after the re-pair [V]

- Attempt 1 went on a full train (249 wake-ups), not on the stale anchor. It got no ACK: the spare's grid sample fell 996.9 ms into the 1007.0 ms train, 10.5 ms before the Data frame; the Data frame went out and the spare sent nothing on channels 10-18 until attempt 2.
- Attempt 2 (full train, sample 916.2 ms in) was ACKed after 395.4 us.
- `d/pair` was released by the 12 s fallback (12.005 s after beacon 07). This time the spare sent no length-123 pairing-key frame before `d/pair`; it stopped its channel scan right after beacon 08 (no channel 21 request), 4 s before attempt 1.

### After the window [V]

- Downlinks seq 0a (22 wake-ups, centre +2.8 ms off the new grid) and 0c (27 wake-ups, +0.1 ms) were delivered on attempt 1 on short trains; grid drift about 2 ppm.
- Nothing from the bridge off channel 16 within the view (channels 10-18; channel 26 not in view). The bridge's 3 Enhanced ACKs all answered the spare's frames addressed to it.

## The attempt-1 miss [I]

On the spare's side, not caused by the fix.

- Comparison: #41 run 2 attempt 2 was a mid-train miss (sample 338 ms in, 7.01 s after the request end). Delivered samples came at 7.01, 7.01, 7.01, 10.01 and 8.01 s after the last request end; misses at 7.01 s and here at 5.01 s (and 4.01 s at the train edge). No clean readiness threshold.
- Edge geometry: across 335 ACKed downlinks in the captures the caught wake-up always had rendezvous >= 102; attempt 1 offered only edge cases (idle channel 3.0 ms before the train start, rendezvous 1 at the end). About 4 % of grid phases fall in that edge zone with a 1 s + 7 ms train. A full train about 40 ms longer would always give a sample with rendezvous >= 100, for about +4 % airtime. **Not built (owner decision, 2026-12-07):** the retries already cover a miss (3 attempts per `d/pair`, all on full trains, costing about 1 s per extra train and only during a re-pair); the edge explanation rests on one miss; #41 run 2 missed mid-train, which a longer train would not change; and the extra 4 % would apply to every full train, broadcast Router Advertisements included. Revisit only if `d/pair` starts needing all 3 attempts or a re-pair fails.
- Not proven, not built; an open idea for the owner.

## Airtime [I]

A re-pair now uses one or two full trains (about 1.02 s each) instead of a short miss plus full trains. The worst case per pairing window is unchanged, about 15.4 s of the 30 s/h budget.
