# Install guide

How to install this firmware on a tado Internet Bridge (IB01) and connect it to a tanoclo server. Read the whole guide first. Flashing can brick the bridge, and the way back needs the backup of step 2.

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

Then get this repo, and tanoclo next to it for the server (step 3). The commands in this guide are bash and run from this repo's folder.

```sh
git clone --recursive https://github.com/aavdiere/tado-bridge-firmware
git clone -b bridge-pairing-support https://github.com/aavdiere/tanoclo
cd tado-bridge-firmware
```

## 1. Connect the ST-Link

- The SWD test points are a Tag-Connect TC2050 footprint, on the same side of the board as the Ethernet connector. Plug the TC2050 in from the Ethernet connector side.
- Wire the IDC end of the TC2050-IDC cable to the ST-Link V2 (pad n of the footprint is IDC pin n):

  ![TC2050-IDC end: IDC 2 SWDIO to ST-Link pin 4, IDC 3 SWCLK to ST-Link pin 2, IDC 6 GND to ST-Link pin 5, IDC 10 3V3 left open; the odd pins are the row next to the housing key](img/tc2050-idc-stlink.svg)

  | IDC pin | Signal | ST-Link V2 pin |
  | :--- | :--- | :--- |
  | 2 | SWDIO | 4 (SWDIO) |
  | 3 | SWCLK | 2 (SWCLK) |
  | 6 | GND | 5 (GND) |
  | 10 | 3V3 | leave open |
  | 1, 4, 5, 7, 8, 9 | not connected | |

  This is not the ARM Cortex 10-pin layout: a TC2050-to-ARM adapter would short SWCLK to ground. Check each wire by continuity before powering.
- **Power the bridge from its 5 V USB connection, with the ST-Link's 3V3 wire left unconnected.** Never feed it from both. Under load the ST-Link's 3V3 sags below the 3.1 V the Ethernet chip needs (details: `docs/hardware.md`, "ST-Link 3V3 as supply").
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

  It pauses the bridge for a moment and changes nothing.

## 2. Back up the stock firmware and the external flash

```sh
mkdir -p ~/ib01-backups
tools/backup.sh -o ~/ib01-backups/stock-$(date +%F)
```

It reads the internal flash (`internal.bin`, 512 KiB), the external flash (`external.bin`, 2 MiB), the option bytes, the OTP area and the MCU's unique ID, and writes `SHA256SUMS` and `backup.log` next to them. Everything is read twice and kept only if both reads are identical. The script only reads, then restarts the bridge's own firmware. It takes about a minute.

The backup holds the bridge's network key and identity: keep it private and outside any git repository (the script refuses a folder inside one). Without `-o` it writes to a temporary folder; move that somewhere durable. If it fails, it prints the cause and a report to paste into a GitHub issue.

## 3. Server: tanoclo and its certificate

The bridge connects to tanoclo over TLS on port 988. tanoclo gets one self-signed certificate, valid 20 years; the bridge trusts exactly that certificate (step 7). No CA is needed.

**Server machine.** Any Linux machine with Docker that the bridge can reach on port 988: on the same network, or elsewhere through your router (a port forward, a VPN). Pick the name the bridge will use for it, and keep it fixed:

- an IPv4 address (`ip -4 addr`), fixed with a DHCP reservation in your router; the bridge then needs no DNS, or
- a host name (at most 63 characters) that the DNS server your router hands out resolves to that machine.

The certificate and the bridge's server record (step 7) both hold this name.

**Certificate.** On the server machine, in its tanoclo checkout (step 0 clones it next to this repo; on another machine, clone the same branch there and adjust the path). Replace `192.168.1.10` with your address or host name:

```sh
HOST=192.168.1.10   # the server machine's address or host name
mkdir -p ../tanoclo/ws-server/certs && cd ../tanoclo/ws-server/certs
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -sha256 -days 7300 \
    -subj "/CN=tanoclo $HOST" -addext "subjectAltName=$([[ $HOST =~ ^[0-9.]+$ ]] && echo IP || echo DNS):$HOST" \
    -addext "basicConstraints=critical,CA:FALSE" -addext "keyUsage=critical,digitalSignature" \
    -addext "extendedKeyUsage=serverAuth" -keyout tanoclo_key.pem -out tanoclo_cert.pem
chmod 600 tanoclo_key.pem
cp tanoclo_cert.pem tadoRootCA.cer
mkdir -p ../../ssl && cp tanoclo_cert.pem ../../ssl/tanoclo.fullchain && cp tanoclo_key.pem ../../ssl/tanoclo.key
cd -
```

`tanoclo_key.pem` is the server's private key: keep it there and nowhere else. tanoclo also refuses to start without `tadoRootCA.cer`, but uses it only to pass a stock bridge through to tado's cloud, which this firmware never does; a copy of the certificate is enough. The copies in tanoclo's `ssl/` serve its web portal over HTTPS (step 7). Keep all these files out of git.

**tanoclo.** Start it as tanoclo's [Deploy the Backend Server](https://github.com/aavdiere/tanoclo/tree/bridge-pairing-support#step-2-deploy-the-backend-server) describes, with the files above in place of its copy commands. Skip tanoclo's other steps: they patch the stock firmware and redirect DNS, which this firmware does not need. On Home Assistant, use [tanoclo's app](https://github.com/aavdiere/tanoclo/tree/bridge-pairing-support/tanoclo-ws-server/DOCS.md) instead.

Before starting it, tell tanoclo its own address, without which its portal refuses every change: in tanoclo's folder,

```sh
echo "TANOCLO_DOMAIN=$HOST" >> .env
```

Also change the passwords and secrets that tanoclo's `docker-compose.yml` ships with (`MYSQL_PASSWORD`, `MYSQL_ROOT_PASSWORD`, `DB_PASS`, `JWT_SECRET`) before the first start, as its README says.

The branch `bridge-pairing-support` is needed until tanoclo merges it: without it, pairing from the server and OTA updates do not work.

## 4. Build, or download a release

Either take the prebuilt images of a [release](https://github.com/aavdiere/tado-bridge-firmware/releases): download `tado-bridge-boot.bin`, `tado-bridge.bin` and `SHA256SUMS` into one folder and check them there with `sha256sum -c --ignore-missing SHA256SUMS`. They are the default build (channel 16, transmitter on, no server built in), the same image for everyone. Skip to step 5.

Or build it yourself:

```sh
make
```

This builds the bootloader and the application into `build/`. Check these lines in the output:

```
Radio: transmitter ON (RADIO_TX_ALLOWED=1, test channel only)
Radio: network channel 16
```

The defaults are channel 16, polite spectrum access and the transmitter on; other options (receive-only, channel, server mode) are in `docs/build.md`.

## 5. Flash

Your own build:

```sh
make flash
```

A release, from the folder you downloaded it to (the bootloader first):

```sh
tools/flash.sh ~/Downloads/v0.1.0/tado-bridge-boot.bin ~/Downloads/v0.1.0/tado-bridge.bin
```

`tools/flash.sh` finds each `.bin` file's address from its contents (bootloader at `0x08000000`, application at `0x08010000`) and refuses a file that is neither. Either way it writes the bootloader and the application, verifies both, and restarts the bridge. It writes only the internal flash: an identity, network or server record already in the external flash stays, so flashing a newer release keeps your paired devices. It does not touch option bytes. The bridge has no identity yet: `tools/check-connection.sh` shows the placeholder MAC `02:7a:d0:b1:00:01` until step 6.

## 6. Identity record

The bridge's serial, EUI-64, Ethernet MAC and credential come from the backup of step 2. Run this in a terminal; it asks before it writes:

```sh
tools/identity/provision.sh ~/ib01-backups/identity-$(date +%F) --backup ~/ib01-backups/stock-YYYY-MM-DD/internal.bin
```

The first argument is a work folder outside any git repository. Expected:

```
Reading the identity sectors from the bridge... done
On the bridge now: no identity record
To write, sector 0x100000: serial IB.. (12 characters), EUI-64 ..:..:..:..:..:..:..:xx, MAC set, credential set
Write this identity to the bridge now? [y/N] y
Writing sector 0x100000 and reading both sectors back... done
Identity record OK. The bridge restarted and uses it.
```

`tools/check-connection.sh` now shows the bridge's own MAC (`ec:e5:12:...`) again. The script never prints the full serial, MAC or credential, and always leaves the bridge running; on an error it names the cause and the log (`openocd.log` in the work folder).

## 7. Server record

Tells the bridge where tanoclo is and which certificate to trust. The script fetches tanoclo's certificate over the network, as the bridge will see it, shows it, and after your `y` writes it to the bridge like the identity record. Run it where the path to the server is your own network:

```sh
tools/server/provision.sh ~/ib01-backups/server-$(date +%F) --host 192.168.1.10
```

`--host` is the address or host name of step 3, the one in the certificate; `--port` defaults to 988. Expected:

```
Fetching the certificate of 192.168.1.10:988...
192.168.1.10:988 sends 1 certificate:
  1. CN = tanoclo 192.168.1.10, self-signed, EC P-256
To trust: this certificate, the only one the server sends.
  subject:  CN = tanoclo 192.168.1.10
  issuer:   CN = tanoclo 192.168.1.10 (self-signed)
  SHA-256:  5F:34:A1:...:72:D5
  valid to: Dec 14 17:26:22 2046 GMT
  key:      EC P-256, 420 bytes DER
  names 192.168.1.10: yes (IP:192.168.1.10)
  TLS 1.2, ECDHE-ECDSA-AES128-GCM-SHA256, P-256: yes
To make sure it is your server's, compare the SHA-256 with what the server machine shows:
  openssl x509 -in tanoclo_cert.pem -noout -fingerprint -sha256   (in tanoclo's ws-server/certs)
Trust this certificate and write it with 192.168.1.10:988 to the bridge? [y/N] y
Reading the server record sectors from the bridge... done
On the bridge now: none
To write, sector 0x10C000: seq 1: 192.168.1.10:988, CA 420 bytes, CRC-32 ........
Writing sector 0x10C000 and reading both sectors back... done
Server record OK. The bridge restarted and uses it.
```

Nothing touches the bridge before the `y`. If the certificate does not name the address, or tanoclo is not reachable, the script says so and stops. After a new certificate on the server, run it again. With a CA of your own instead, add `--ca <ca.pem>`. `--show` prints the record, `--erase` removes it. Without a server record the bridge cannot connect. Then add the bridge to tanoclo, which refuses a bridge it does not know. Until then tanoclo logs `AUTH REJECTED: Device IB… is not a known device`.

1. Open tanoclo's admin portal at `https://<host>/setup/login` and accept the browser's warning for the self-signed certificate. (`https://<host>/` is tanoclo's app for users, with other accounts.)
2. Log in with tanoclo's default admin account: user `admin`, password `admin123`, and the 2FA code of tanoclo's default secret `JBSWY3DPEHPK3PXP` (from an authenticator app, or `oathtool --totp -b JBSWY3DPEHPK3PXP`; it changes every 30 s).
3. **First replace both defaults, which are public.** Under **Security**:
   - **Two-Factor Authentication (2FA)**: enter a new Base32 secret (for example from `head -c 20 /dev/urandom | base32`), add it to your authenticator app, and press **Update 2FA Secret**.
   - **Change Admin Password**: enter a new password and press **Update Password**.
4. Under **Homes**, **Add Home**: type a name, pick the time zone, and set the home's location, then press **Add home**. For the location, type the address and press **Search** (tanoclo looks it up on OpenStreetMap; pick the right match if there are several), or press **Use my location**, or type the latitude and longitude. The location is required: tanoclo uses it for the outdoor weather and geofencing. A home made before this was required sits at 0, 0 and shows "not set" under **Location** in its row; fix it there with **Change**. (If the bridge is still in your tado account, **Start Tado Import** creates the home and the bridge from there instead.)
5. In the new home's row, under **IB Serial**, type the bridge's serial and press **Add bridge**. The serial is on the bridge's label, and this prints it from the backup of step 2: `tools/identity/provision.sh --show-serial ~/ib01-backups/stock-YYYY-MM-DD/internal.bin`.
6. Optionally, **Add a user for this home** for tanoclo's app. The bridge retries by itself and logs in within a minute.

If successful, the cloud LED should remain lit. You can now use MQTT to connect tanoclo to your home server.

## 8. Pair devices

- Open a pairing window: hold the bridge button for 1 s, or use the tanoclo web interface. The window lasts 120 s.
- In the window the bridge answers any tado device that asks to join, on channel 16. Stock tado uses channel 26, this avoids any interference and simpler RF sniffing.
- The devices of the stock network are not taken over: re-pair each one.
- The bridge keeps up to 64 devices. Its factory reset button erases the network and the device list but keeps the identity; the devices must then be paired again.

## 9. Updates over the network

The file to install is `tado-bridge.bin` of a newer release (checked against its `SHA256SUMS`), or `build/tado-bridge.bin` of your own build (`build.md`). Not `tado-bridge-boot.bin`: that is the bootloader, which an update never replaces, and it is refused.

**From tanoclo's admin portal.** This needs the `feat/bridge-fw-update` branch of tanoclo (at least `abfb9d9`: earlier commits have a dead Update button and a login that needs cleared cookies) (it is not yet in `bridge-pairing-support`; check it out in tanoclo's folder and rebuild with `docker compose up -d --build node`).

1. Open `https://<host>/setup/login` and log in as in step 7. The bridge must be connected: it shows in the log as logged in, and the portal refuses an update for a bridge that is not. Use the address set as `TANOCLO_DOMAIN` in step 3: tanoclo refuses the upload with "forbidden" from any other address, such as a reverse-proxy name (`ws-server/api/server.js` origin check).
2. On the Homes tab, find the home of the bridge. Under its settings, "Bridge firmware" has a file field. Choose `build/tado-bridge.bin` and press **Update**, then confirm.
3. The file is checked twice, in the browser and on the server: size (at most 448 KB, a multiple of 4), the descriptor at 0x200, the length it states, the stack pointer and the reset vector. Anything else, such as a PDF or the bootloader, is refused with the reason, and nothing is sent.
4. The page shows the blocks going to the bridge (about 160 KB, one answer per 1 KB block), then "restarting" while the bridge reboots and its bootloader installs the image, then waits for the bridge to confirm. It ends with "The new image runs and is confirmed". The whole run takes a few minutes; the home is offline while the bridge restarts. One update per bridge at a time.

**From the command line**, with the same effect, from the machine of the server:

```sh
tools/update/upload.py upload build/tado-bridge.bin [--bridge SERIAL] [--watch]
```

**Safety.** The bridge checks the image's SHA-256 before it takes it, installs it at the next start, and confirms it once it has been connected to the server for 60 s. An image that does not confirm itself is rolled back to the previous one after 3 restarts, and the portal then shows "Not installed". Images are not signed: whoever can log in to the portal can install firmware, so keep the admin password and 2FA of step 7. Write the server record (step 7) before updating to an image that needs it.

## 10. Going back to stock

`tools/restore.sh` writes a backup folder of step 2 back, internal and external flash, over SWD (`tools/restore.sh:1-45`). Same cabling as step 2: USB power, ST-Link 3V3 open, no other OpenOCD running.

1. Save what the bridge holds now, so that you can come back to our firmware, and name the stock backup:

   ```sh
   tools/restore.sh --save ~/ib01-backups/before-stock-$(date +%F) ~/ib01-backups/stock-YYYY-MM-DD
   ```

   `--save DIR` first runs `tools/backup.sh -o DIR --halt`. The core is halted for that backup, so our firmware cannot run and advance its frame counter between the saved copy and the restore. A copy taken while it ran could hold an older counter, and restoring it later would rewind the counter under the same network key (`tools/restore.sh:19-26`).
2. To see what would be written without writing anything, add `--check` (a dry run).
3. The tool compares the bridge with the backup and prints a summary of what differs. Answer `y` at `[y/N]` to write. Plan on 5 to 6 minutes. It ends with a CRC of both flashes against the backup and a fresh backup compared byte for byte, then resets the bridge, which starts the restored firmware.

Never restore the stock firmware with Ethernet plugged in unless you want it to reach the tado cloud.

To come back to our firmware, restore the folder you saved in step 1:

```sh
tools/restore.sh ~/ib01-backups/before-stock-YYYY-MM-DD
```

If a restore stops or fails, run the same command again without `--save`; it continues. A backup whose frame counter log is behind the bridge's is refused by default (`--allow-counter-rewind`); do not override that unless you know why. A backup made from another bridge is refused too, since it holds that bridge's identity and key (`--other-bridge`). Option bytes and OTP are never written.
