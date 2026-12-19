# Install guide

Step-by-step guide for installing the firmware on an IB01 and connecting it to a tanoclo server. Read the whole guide first. Flashing can brick the bridge, and the way back needs the backup of step 2. Tags: **[V]** measured on the bench bridge, **[D]** documented, **[I]** our inference. Only one bench unit was tested.

## 0. Prerequisites and code

Hardware:

- The IB01 bridge, opened to reach the SWD test points (step 1).
- An ST-Link V2 and a Tag-Connect TC2050-IDC cable.
- A USB cable and 5 V supply for the bridge, and an Ethernet cable to the network of the tanoclo server.

Software, on Linux (tested versions in brackets):

- git, bash, make, CMake 3.13 or newer (4.5.1), a host C compiler (gcc), python3, openssl.
- `arm-none-eabi-gcc` with newlib (16.2.0) and OpenOCD (0.12.0).
- For the server: Docker, as tanoclo's README describes.

```sh
sudo pacman -S git make cmake gcc python openssl arm-none-eabi-gcc arm-none-eabi-newlib openocd   # Arch
sudo apt install git make cmake gcc python3 openssl gcc-arm-none-eabi libnewlib-arm-none-eabi openocd   # Debian, Ubuntu
```

Then get this repo. The bridge tools of steps 1 to 6 need nothing else. The server of step 7 runs tanoclo, from the owner's fork (step 7 says why). The commands in this guide are bash and run from this repo's folder.

```sh
git clone --recursive https://github.com/aavdiere/tado-bridge-firmware
git clone -b bridge-pairing-support https://github.com/aavdiere/tanoclo
cd tado-bridge-firmware
```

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
- Check the connection:

  ```sh
  tools/check-connection.sh
  ```

  It reads the MCU ID over SWD and, while the stock firmware runs, the Ethernet chip's MAC address. Expect three `ok` lines; on a stock bridge the MAC starts with tado's prefix `ec:e5:12`:

  ```
  ok   swd: STM32F411 (DEV_ID 0x431, rev 0x1000), 512 KiB flash
  ok   ethernet: ENC28J60 answers (EREVID 06, 06 = B7)
  ok   mac: ec:e5:12:xx:xx:xx
  ```

  It only halts the core for a moment and changes nothing (`tools/check-connection.tcl`). Checked on the bench with stock running: the MAC read matches the one the laptop sees on the network (2026-12-19) [V].

## 2. Back up the stock firmware and the external flash

```sh
mkdir -p ~/ib01-backups
tools/backup.sh -o ~/ib01-backups/stock-$(date +%F)
```

It reads the internal flash (`internal.bin`, 512 KiB), the external flash (`external.bin`, 2 MiB), the option bytes, the OTP area and the MCU's unique ID, and writes `SHA256SUMS` and `backup.log` next to them. Everything is read twice and kept only if both reads are identical. The script only reads, then restarts the bridge's own firmware. It needs OpenOCD and `arm-none-eabi-gcc` (step 3). On the bench bridge it takes about a minute. It does not read the HomeKit chip.

The backup holds the bridge's network key and identity: keep it private and outside any git repository (the script refuses a folder inside one). Without `-o` it writes to a temporary folder; move that somewhere durable. If it fails, it prints the likely cause and a report to paste into an issue.

## 3. Build

Toolchain measured on the bench: `arm-none-eabi-gcc` 16.2.0, CMake 4.5.1, OpenOCD 0.12.0 [V].

```sh
make
```

This builds the bootloader and the application into `build/`. Build options (channel, server mode, receive-only image, radio access mode) are in `docs/build.md`. The defaults are channel 16, polite spectrum access, transmitter on. `make RADIO_TX_ALLOWED=0` builds a receive-only image. `make test` runs the host tests.

## 4. Flash the bootloader and the application

```sh
make flash        # or: tools/flash.sh
```

`tools/flash.sh` programs the bootloader (0x08000000) and the application (0x08010000) together and verifies each, erasing only the sectors they cover, then resets the board (`tools/flash.sh:1-14`). It does not touch option bytes. Flash both images together: the application alone is fine only after a bootloader is in place (`tools/flash.sh:9-14`). The board should boot, but until step 5 it stops with an LED error code because it has no identity (`docs/hardware.md:77`, `docs/design.md:155`) [I].

## 5. Identity record

The firmware needs the bridge's own serial, EUI-64, Ethernet MAC and credential. All four come from the internal-flash backup of step 2 (`internal.bin`):

```sh
tools/identity/provision.sh ~/ib01-backups/identity-$(date +%F) --backup ~/ib01-backups/stock-$(date +%F)/internal.bin
```

The first argument is a work folder outside any git repository. Run the script in a terminal. It reads the two identity sectors of the external flash over SWD, shows what it will write, and asks. Then it writes one 4 KB sector, reads both back and checks them:

```
Reading the identity sectors from the bridge... done
On the bridge now: no identity record
To write, sector 0x100000: serial IB.. (12 characters), EUI-64 ..:..:..:..:..:..:..:xx, MAC set, credential set
Write this identity to the bridge now? [y/N] y
Writing sector 0x100000 and reading both sectors back... done
Identity record OK. The bridge restarted and uses it.
```

- It never prints the full serial, the MAC or the credential. The bridge keeps its original MAC (`docs/design.md`, "Where the MAC comes from").
- Every SWD step ends with a reset, so the bridge runs its own firmware again afterwards: after a write, a "no", Ctrl-C or an error. On an error it prints the cause and the log, `openocd.log` in the work folder.
- It needs only this repo, OpenOCD and `arm-none-eabi-gcc`. It builds a small SRAM program for the external flash that can erase and write only the identity and server record sectors (`tools/swd-read/stub.c`).
- `--yes` writes without asking. The identity is meant never to change: replacing a different one needs `--replace`.

## 6. Server record: host, port and CA

The server record tells the bridge where tanoclo is and which certificate to trust. It is written like the identity record, with the same questions, `--yes`, log and reset:

```sh
tools/server/provision.sh ~/ib01-backups/server-$(date +%F) --host H [--port 988] --ca ca.pem
```

The tool also has `--show` (print the record) and `--erase`. Limits (`docs/design.md`, "Server record"):

- The CA is one P-256 certificate, DER or PEM, at most 1536 bytes.
- The host is at most 63 characters, a name or an address.
- The certificate's subject alternative name must match the host you give.

> **Warning: write the record before the image needs it.** The generic release image has no CA built in. Without a record it logs `tls: no trust anchor` and never opens a session, and an image without a session is never confirmed: it restarts after 10 min and the bootloader rolls it back on the 4th boot [V: no session without a record; I, from code: the rollback; `docs/design.md`, "Server record"]. So:
>
> - First install over SWD (step 4): write the record right after flashing, before the bridge has to connect.
> - OTA to the generic image from a build with a built-in CA (step 9): write the record BEFORE the update. The running image keeps working, because the record wins over its built-in CA. Or write it within the test boots right after the update.

Without a server record the image uses the build-time server of `docs/build.md` (`NET_SERVER_HOST` and `NET_SERVER_PORT`, default `10.42.0.1:988`; `docs/build.md:8`).

## 7. tanoclo setup

- Create a CA and a leaf certificate for the server. The leaf's SAN must match the host in the server record. When the record holds the server's address, the bridge needs no DNS [I].
- Run tanoclo from the owner's fork, branch `bridge-pairing-support` (<https://github.com/aavdiere/tanoclo>), until upstream merges the changes. Without them, pairing from the server and OTA updates do not work [I].
- Register the bridge in tanoclo as you would a patched stock bridge: tanoclo's own documentation (`tanoclo/README.md`, `tanoclo/patch_ib_firmware/README.md`) says how. The bridge logs in with its serial and credential.

## 8. Pair devices

- Open a pairing window with either: hold the bridge button for 1 s (`PAIR_HOLD_MS` 1000, `src/app.c:53`) [D], or send `POST /api/devices/<bridge>/pair` with `{"enabled":true}` to tanoclo. The window lasts 120 s and is logged.
- The bridge answers any tado device's Beacon Request in the window, on the test channel only.
- Re-pair every device. The stock network is not imported. A device that was on another network needs a factory reset first, as in the tado instructions for the device [I].
- The bridge keeps the device list in flash (up to 64). The factory reset button erases network, counters and device list but keeps the identity; the devices must be paired again (`docs/design.md:85`).

## 9. OTA updates and rollback

> **Warning:** updating over the air to the generic release image needs the server record (step 6) in place first, or written within the test boots right after. Without it the image has no session, is not confirmed and is rolled back [V: no session without a record; I, from code: the rollback; `docs/design.md`, "Server record"].

```sh
tools/update/upload.py upload IMAGE [--bridge SERIAL] [--watch]
```

The tool sends the image through tanoclo's command API. It needs the tanoclo branch of step 7 so it can wait for each acknowledgement; otherwise use `--blind`, which sends at a fixed pace (`tools/update/upload.py:26,251`). The update is checked by SHA-256, installed by the bootloader, and starts as TESTING. If the new image does not confirm itself, the bootloader rolls back to the previous one automatically (`docs/design.md`, "Implementation: bootloader and boot state"; `docs/hardware.md:224`) [V on the bench].

## 10. Going back to stock

Write the step 2 backup back: the internal flash with OpenOCD `flash write_image erase` and `verify_image`, the external flash through tanoclo's RAM stub. This was rehearsed on the bench and both chips came back byte-identical (`docs/hardware.md:262,276,278`) [V]. Check the options of the patch scripts' `-Revert` before relying on that route (`docs/hardware.md:262`).
