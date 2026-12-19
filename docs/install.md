# Install guide

Step-by-step guide for installing the firmware on an IB01 and connecting it to a tanoclo server. Read the whole guide first. Flashing can brick the bridge, and the way back needs the backup of step 2. Tags: **[V]** measured on the bench bridge, **[D]** documented, **[I]** our inference. Only one bench unit was tested.

## 1. Hardware access

- The bridge has SWD test points, a 10-pin 1.27 mm cluster that is a Tag-Connect TC2050 legged footprint, on the same side of the board as the Ethernet connector. Plug the TC2050 in from the Ethernet connector side (owner, 2026-12-19) [V].
- With a TC2050-IDC cable, wire the IDC end to an ST-Link V2 like this (pad n of the footprint is IDC pin n; `docs/hardware.md:237-245`; this wiring worked on the bench, `docs/hardware.md:271`) [V]:

  ![TC2050-IDC end: IDC 2 SWDIO to ST-Link pin 4, IDC 3 SWCLK to ST-Link pin 2, IDC 6 GND to ST-Link pin 5, IDC 10 3V3 left open; the odd pins are the row next to the housing key](img/tc2050-idc-stlink.svg)

  | IDC pin | Signal | ST-Link V2 pin |
  | :--- | :--- | :--- |
  | 2 | SWDIO | 4 (SWDIO) |
  | 3 | SWCLK | 2 (SWCLK) |
  | 6 | GND | 5 (GND) |
  | 10 | 3V3 | leave open: power over USB |
  | 1, 4, 5, 7, 8, 9 | not connected | |

  The layout is not the ARM Cortex 10-pin one: a TC2050-to-ARM adapter would short SWCLK to ground. Wire the signals individually and check each by continuity before powering (`docs/hardware.md:247-249`).
- **Power the board from its 5 V USB connection, with the ST-Link's 3V3 wire (IDC 10) left unconnected.** Never feed it from both at once.

  > **Why not the ST-Link's 3V3?** Under load (Ethernet on, radio transmitting) the ST-Link's 3V3 sags to about 2.8-2.9 V at the chip, while the ENC28J60 Ethernet chip needs 3.10-3.60 V. On 2026-12-19 the bench bridge still reached its server on all 6 boots from the ST-Link 3V3, but one boot spent its first minute re-initialising the Ethernet chip, and register reads at 12 MHz failed 5 of 40 times. On 2026-11-16 one boot failed outright. On USB the rail is 3.28 V and every boot is clean. Flash programming also needs at least 2.7 V, which the sagging rail does not leave a margin for (`docs/hardware.md`, "ST-Link 3V3 as supply") [V].
- Never reconfigure PA13 or PA14 (SWD). There is no NRST on the test points, so use OpenOCD (`tools/flash.sh` does) and never `st-flash --connect-under-reset` (`tools/flash.sh:3-6`).
- Do not touch the HomeKit chip's I2C bus. HomeKit is out of scope (`CLAUDE.md`).

## 2. Back up the stock firmware and the external flash

This is stage P0. Use tanoclo's `patch_ib_firmware/read.sh` with the ST-Link and OpenOCD (`docs/hardware.md:233`, guide `tanoclo/patch_ib_firmware/README.md` sections 5 and 6.1).

- Run `read.sh` twice and compare the two dumps. Move the first set aside first, because `read.sh` overwrites its outputs (`docs/hardware.md:255`).
- Do not run `read_patch_flash.sh` for a backup: by default it goes on to patch and flash (`docs/hardware.md:257`).
- The dump holds the network key and identity. Store it outside any git repository, for example in `~/ib01-backups/` (`docs/hardware.md:261`).
- `read.sh` does not capture option bytes, OTP or the HomeKit chip (`docs/hardware.md:259`) [I]. This firmware never changes the option bytes.

## 3. Build

Toolchain measured on the bench: `arm-none-eabi-gcc` 16.2.0, CMake 4.5.1, OpenOCD 0.12.0 [V].

```sh
git clone --recursive https://github.com/aavdiere/tado-bridge-firmware
cd tado-bridge-firmware
make
```

This builds the bootloader and the application into `build/`. Build options (channel, server mode, receive-only image, radio access mode) are in `docs/build.md`. The defaults are channel 16, polite spectrum access, transmitter on. `make RADIO_TX_ALLOWED=0` builds a receive-only image. `make test` runs the host tests.

## 4. Flash the bootloader and the application

```sh
make flash        # or: tools/flash.sh
```

`tools/flash.sh` programs the bootloader (0x08000000) and the application (0x08010000) together and verifies each, erasing only the sectors they cover, then resets the board (`tools/flash.sh:1-14`). It does not touch option bytes. Flash both images together: the application alone is fine only after a bootloader is in place (`tools/flash.sh:9-14`). The board should boot, but until step 5 it stops with an LED error code because it has no identity (`docs/hardware.md:77`, `docs/design.md:155`) [I].

## 5. Identity record

The firmware needs the bridge's own serial, EUI-64 and credential. They come from the bridge's own backup of step 2:

```sh
tools/identity/provision.sh <workdir> --backup <internal.bin> [--mac-file <file>]
```

`<workdir>` must lie outside any git repository, for example `~/ib01-backups/identity-YYYY-MM-DD`. The script writes one sector of the external flash over SWD, verifies it, asks before it writes, and never prints the credential (`tools/identity/provision.sh:1-40`). With `--mac-file` (one line, the original Ethernet MAC as 6 hex bytes) the bridge keeps its original MAC. The identity is meant never to change: replacing it needs `--replace`.

## 6. Server record: host, port and CA

The server record tells the bridge where tanoclo is and which certificate to trust. It is written like the identity record:

```sh
tools/server/provision.sh <workdir> --host H [--port 988] --ca ca.pem
```

The tool also has `--show` (print the record) and `--erase`. Limits (built in #93, `docs/design.md`, "Server record (#93)"):

- The CA is one P-256 certificate, DER or PEM, at most 1536 bytes.
- The host is at most 63 characters, a name or an address.
- The certificate's subject alternative name must match the host you give.

> **Warning: write the record before the image needs it.** The generic release image has no CA built in. Without a record it logs `tls: no trust anchor` and never opens a session, and an image without a session is never confirmed: it restarts after 10 min and the bootloader rolls it back on the 4th boot [V: no session without a record; I, from code: the rollback; `docs/design.md`, "Server record (#93)"]. So:
>
> - First install over SWD (step 4): write the record right after flashing, before the bridge has to connect.
> - OTA to the generic image from a build with a built-in CA (step 9): write the record BEFORE the update. The running image keeps working, because the record wins over its built-in CA. Or write it within the test boots right after the update.

Without a server record the image uses the build-time server of `docs/build.md` (`NET_SERVER_HOST` and `NET_SERVER_PORT`, default `10.42.0.1:988`; `docs/build.md:8`).

## 7. tanoclo setup

- Create a CA and a leaf certificate for the server. The leaf's SAN must match the host in the server record. When the record holds the server's address, the bridge needs no DNS [I].
- Run tanoclo from the owner's fork, branch `bridge-pairing-support` (<https://github.com/aavdiere/tanoclo>), until upstream merges the changes (#38). Without them, pairing from the server and OTA updates do not work [I].
- Register the bridge in tanoclo as you would a patched stock bridge: tanoclo's own documentation (`tanoclo/README.md`, `tanoclo/patch_ib_firmware/README.md`) says how. The bridge logs in with its serial and credential.

## 8. Pair devices

- Open a pairing window with either: hold the bridge button for 1 s (`PAIR_HOLD_MS` 1000, `src/app.c:53`) [D], or send `POST /api/devices/<bridge>/pair` with `{"enabled":true}` to tanoclo. The window lasts 120 s and is logged.
- The bridge answers any tado device's Beacon Request in the window, on the test channel only.
- Re-pair every device. The stock network is not imported. A device that was on another network needs a factory reset first, as in the tado instructions for the device [I].
- The bridge keeps the device list in flash (up to 64). The factory reset button erases network, counters and device list but keeps the identity; the devices must be paired again (`docs/design.md:85`).

## 9. OTA updates and rollback

> **Warning:** updating over the air to the generic release image needs the server record (step 6) in place first, or written within the test boots right after. Without it the image has no session, is not confirmed and is rolled back [V: no session without a record; I, from code: the rollback; `docs/design.md`, "Server record (#93)"].

```sh
tools/update/upload.py upload IMAGE [--bridge SERIAL] [--watch]
```

The tool sends the image through tanoclo's command API. It needs the tanoclo branch of step 7 so it can wait for each acknowledgement; otherwise use `--blind`, which sends at a fixed pace (`tools/update/upload.py:26,251`). The update is checked by SHA-256, installed by the bootloader, and starts as TESTING. If the new image does not confirm itself, the bootloader rolls back to the previous one automatically (`docs/design.md`, "Implementation: bootloader and boot state (#24)"; `docs/hardware.md:224`) [V on the bench].

## 10. Going back to stock

Write the step 2 backup back: the internal flash with OpenOCD `flash write_image erase` and `verify_image`, the external flash through tanoclo's RAM stub. This was rehearsed on the bench and both chips came back byte-identical (`docs/hardware.md:262,276,278`) [V]. Check the options of the patch scripts' `-Revert` before relying on that route (`docs/hardware.md:262`).
