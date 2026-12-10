# P10 stage 3 bench log and lessons

Split from `test-bench.md` (size limit). Bench rules stay there.

## Stage 3 log (2026-12-10, UTC) [V]

Owner decision 2026-12-10: the bridge may stay on tado's cloud unattended overnight (this counts as the "longer unattended run" of `any-device-plan.md`, "Later"), and Claude may flash reviewed images while the owner is away (`README.md`, "Project decisions").

- **Part 1 (#63, #61 + #62):** tado image `c226cb63` (`5416df0`) installed over SWD at 16:44 (FINAL VERIFIED); it boots on tado's cloud, banner "for any tado device", channel 16. Device list record DVL1 seq 1 written at 16:54:43 (600 s after boot, 1 device, longest flash cycle 80.9 ms, radio served 101 times, 0 held or given up); it is the only write, and the external flash diff before and after shows only the device-list slot A and the boot's counter reservation. After a reboot the list loaded (loaded_ok 1, loaded_n 1, bound) and the spare's zone push was answered before any relayed uplink: the 12-minute member gap after a restart is closed (compare `test-bench.md`, "a flash over SWD leaves a restart gap"). Radio stack minimum 564 words free, heap minimum 6328 B. SDR channel 26, 16:44-18:44: 0 frames of ours.
- **#66 found (reset 16:56:34) and fixed:** see `radio.md`, "Sequence numbers (#66)". Fix `5279ad9` (with `e5cfd28`/`4e348cc`) installed 18:08 (tado `ff23a82a`); three resets (18:09:00, 18:18:21, 18:28:20) all clean.
- **Install set:** the image now spills into flash sector 6 (197564 B, above 0x08040000). Sector 6 held patched stock code from P8.2, so such an image needs a new install set for sectors 4-6.
- **RTT:** the 1 KB up buffer overflows before OpenOCD attaches, so the boot lines between `etag:` and DHCP are lost; the device-list boot lines need a RAM read.
- **Lessons:** (1) bulk SWD host reads at 480 kHz drop bytes on this bench (one block lost 4 bytes): trust the on-target CRC checks, not a host-side read-back alone. (2) Images above 0x08040000 need the sectors-4-6 install set. (3) `pkill -f` can kill the calling shell, because the pattern matches its own command line; use `pkill -x` or a PID.
