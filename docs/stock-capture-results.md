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
