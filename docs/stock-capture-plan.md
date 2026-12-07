# Stock firmware capture through tanoclo (P8.2), plan

Results so far: [`stock-capture-results.md`](stock-capture-results.md).

Owner request, 2026-12-07: put the bench bridge back on its original stock firmware, run it through tanoclo, and use what it does to close the remaining protocol gaps of our firmware. Status: planned, not started.

## Why

Our firmware matches tanoclo, not the stock bridge (`prototype-plan.md:318`). These gaps remain, and only a stock bridge can answer them:

1. **Bridge commands without an answer.** `GET d/rfkey`, `POST d/reboot`, `PUT d/identify` and `GET d/info` only give a "not handled yet" log line (`src/session.c:860-869`); the stock replies are unknown (`server-api.md:58,60`; `open-questions.md` row 13).
2. **Fields we guess.** The uplink `field_a/b/c` (`server-api.md:26-29`, row 10), the credential and `0x0261` in `auth/key` (row 11), options 2048 and 7 (row 12), the exact `found` URI (`server-api.md:45`, row 13).
3. **Device firmware over `d/fw/rq`** (row 23): not served by tanoclo; only observed here.
4. **P8.1 gate (#44).** The tado cloud stayed silent to our serial-only `auth/key` (`server-api.md:152-184`). A real stock login through the proxy shows what the cloud expects.

Not answered by this plan: a soak run, moving the live network's devices, other units (`prototype-plan.md:315`) and HomeKit (out of scope, `CLAUDE.md`).

## Owner decisions for this stage (2026-12-07)

- **The old backup is safe to run.** The owner's live tado setup is entirely different hardware, so the bench bridge's stock network (channel 26 in its backup, `test-bench.md:53`) is not the live network. The stock firmware runs as stock, on its own channel 26; no channel patch. Both networks must cope with a neighbour on the same channel anyway.
- **The stock firmware may transmit** for this stage, on channel 26 included (exception to the channel-26 rule in `CLAUDE.md`, for P8.2 and the stock image only).
- **Capture C (proxy to the tado cloud) is approved:** the bench bridge's real stock login goes to tado's cloud through tanoclo's proxy.
- **The spare device** leaves our test network for the stock bridge during capture B and comes back in step 6; the owner puts it in pairing mode when asked.

Unchanged: our own firmware keeps every radio rule of `CLAUDE.md` and `test-bench.md` (channel 16, no channel-26 transmit without a new approval); nothing from the captures, the backup or the patched image enters git; the HomeKit coprocessor's I2C bus is never driven by us (the stock firmware drives it as shipped).

## Steps

### 0. Desk work (no hardware) (#50)

- **Patched stock image**, built outside git (e.g. `~/ib01-backups/p82/`), from the P0 backup (`~/ib01-backups/2026-11-11/`, `hardware.md:249-274`) with tanoclo's scripts: server address to the bench tanoclo (`tanoclo/patch_ib_firmware/patch_endpoint.sh`), the trust anchor to the bench CA chain (`clone_chain.sh`, `clone_rootca.sh`, `patch_rootca_validate.sh`), CRC fixed (`patch_crc.sh`); see `tanoclo/patch_ib_firmware/README.md` and `tanoclo/QUICKSTART.md:31-93`. Byte diff against the backup: only the endpoint, the CA and the CRC may differ. **As done (2026-12-07):** the trust anchor is tanoclo's clone of tado's root, not the bench CA, and the step 2 review replaced tanoclo's CRC step (the stock bootloader ignores its descriptor) with an in-place fix of the active descriptor, keeping the external flash stock (`stock-capture-results.md`, steps 0 and 2).
- **tado root CA** for tanoclo's proxy (`TADO_ROOT_CA`, `tanoclo/ws-server/lib/proxy-manager.js:50-60,198`), taken from the owner's backup (`tanoclo/patch_ib_firmware/README.md:321`, offset `0x59FF0`, 639 bytes; `direct-cloud-plan.md:11`), kept outside git.
- **Name resolution:** the bench dnsmasq resolves the patched endpoint to `10.42.0.1`.
- **Firewall:** the laptop forwards nothing from `10.42.0.0/24` to the internet, so the bridge can only reach tanoclo; only tanoclo's proxy talks to the cloud. The NAT risk is in `test-bench.md:1026`.
- **tanoclo checks:** the command routes reach a stock bridge: `identify`, `reboot`, `rfkey/refresh`, `pairing` (`tanoclo/ws-server/lib/command-api.js:679-683,745-760`; `commands/device.js:269,287,482`); there is no route for `d/info` yet, so it goes with `send-raw` (`command-api.js:653`). Proxy logging on (`proxy-manager.js:195-237`; `tanoclo/QUICKSTART.md:199-213`). The proxy's firmware block stays on (`proxy-manager.js:274-306`).

### 1. Save the current state (#51)

- Read the external flash (our identity, network, counter and boot-state records) and internal flash into `~/ib01-backups/p82-before/`, twice, compared (`tanoclo/patch_ib_firmware/read.sh`).
- Note the running image (app `303e1bbb...`, bootloader `ed7fce09...`, `repair42-results.md`) and the spare's row in the bench database (as in `test-bench.md:1036-1040`).

### 2. Review (#52)

`fw-reviewer` checks the procedure and the byte diff of the patched image against the backup (only endpoint, CA, CRC), the firewall rule, and the way back (step 6). Verdict "safe to flash" before step 3.

### 3. Flash the stock image (#53)

- Internal and external flash written and verified as in the P0 restore rehearsal (`hardware.md:274`: `flash write_image erase`, `verify_image`; external flash through tanoclo's RAM stub, then read back).
- Power over USB, ST-Link 3V3 disconnected; PA13/PA14 and option bytes untouched (`CLAUDE.md`).
- Ethernet plugged in only after the firewall rule is checked.
- `rf-bench` records channels 16 and 26 during the first minutes, to record where the stock bridge transmits.

### 4. Captures (#54, #55, #56)

Everything is logged outside git (`~/ib01-captures/p82/`): tanoclo frame logs, `docker logs`, SDR.

- **A. (#54) Local, tanoclo only, no cloud.** The stock session start: TLS facts, `auth/key` and `auth/token` contents (credential, `0x0261`, options 2048 and 7), `GET time`, keepalive. Then tanoclo sends `PUT d/identify`, `POST d/reboot`, `GET d/rfkey` and `GET d/info`, one at a time, and the replies are logged. The `d/rfkey` reply holds the stock network key: the docs record its format only.
- **B. (#55) Pair the spare to the stock bridge.** The spare is factory reset by the owner and paired through tanoclo's pairing route (owner puts it in pairing mode when asked). Logged: the exact `found` URI and payload, the `d/config` flow, and real uplinks with their `field_a/b/c`. Let it run long enough for several uplinks and downlinks.
- **C. (#56) Proxy to the tado cloud.** Proxy mode with logging for the bench home. Logged: what the cloud answers to the stock `auth/key` and `auth/token`, what it pushes (`d/fw`, `fw/rq`, ETags), keepalive timing. Firmware pushes stay blocked by tanoclo; the bridge and the spare are never updated. End: proxy off.

### 5. Write up (#57)

`docs/server-api.md` (stock behaviour, [V]), `docs/open-questions.md` rows 10-13 and 23, the P8.1 gate (#44, `direct-cloud-plan.md`) with the real login, results in `docs/stock-capture-results.md`.

### 6. Back to our firmware (#58)

- `tools/flash.sh` (bootloader and app, verified); identity record v2 re-provisioned (`tools/identity/`, as in #39) or the saved external flash records written back from step 1.
- Spare: owner factory reset and pairing mode, paired on channel 16 (as in `repair42-results.md`); session and downlinks checked; the spare's database row restored if needed.
- `rf-bench`: nothing of ours on channel 26.

### 7. Firmware work from the findings (#59)

One issue each, with host tests, `fw-reviewer` and a bench check: replies to the four bridge commands, the real uplink `field_a/b/c`, the real `found` URI, and any `auth/key` change. Then the owner decides P8.1 with the capture in hand.

## Risks

- **The cloud may flag or reject the bench serial** after capture C (`direct-cloud-plan.md:62`). Accepted by the owner.
- **The stock firmware may update itself** if the cloud pushes an image: tanoclo's proxy blocks it; the backup restores it if not.
- **The stock firmware writes its own records** into the external flash: step 1 saves ours, step 6 puts them back.
- **`d/reboot`** reboots the stock bridge: run it last in capture A.
