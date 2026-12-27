# Changelog

Notable changes to the firmware, newest first. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning](https://semver.org/). Versions below 1.0 are experimental.

When a version is tagged, its section below becomes the release notes on GitHub.

## [Unreleased]

### Fixed

- The build fails when static data reaches into the memory that is kept for the main stack. Before, such an image was built with no warning.
- `tools/ack-path-diff.sh` stops when `xxd` or `gawk` is missing. Before, it compared less and still said "the same".

## [0.1.0] - 2026-12-20

First public release. Experimental: verified on one bench bridge only, on a test network of its own. Keep a way to control the heating by hand.

### Before you start

- Back up the stock firmware and the external flash first, and keep the backup outside any git repository: a dump holds your network key. See [`docs/install.md`](https://github.com/aavdiere/tado-bridge-firmware/blob/main/docs/install.md).
- The image ships without a server. Write the server record (host, port, CA) with `tools/server/provision.sh` before first use.
- When updating over the air to this image from a build with a built-in CA, write the record before the update: an image that cannot open a session is not confirmed and is rolled back.
- Every device must be re-paired: the stock network is not imported.
- tanoclo needs the changes on the branch `bridge-pairing-support` of <https://github.com/aavdiere/tanoclo> until upstream merges them.

### Added

- TLS and WebSocket session to a self-hosted [tanoclo](https://github.com/tanoclo/tanoclo) server, speaking the stock bridge protocol.
- Server record in external flash: host, port and CA set over SWD with `tools/server/provision.sh`, so one image works with any server (#93).
- Radio link to tado devices on 868 MHz (6LoWPAN on IEEE 802.15.4), on the test channel 16.
- Pairing of any tado device, in a 120 s window opened by the bridge button or by the server.
- Device list in flash, up to 64 devices.
- Downlinks with CSL wake trains, steered to each device's sample phase.
- Polite spectrum access (listen before talk, transmit-on and transmit-off limits) with an airtime budget; a plain 1 % duty-cycle mode is a build option.
- Frame Pending follow-ups: a second message to a device follows its ACK without a new wake train (#76).
- Zone plane: answers to devices' zone pushes, and relay between members of a zone (#65).
- Over-the-air self-update with automatic rollback, safe against power cuts.
- Factory reset.
- Install tools over SWD: `tools/check-connection.sh` (ST-Link and Ethernet check), `tools/backup.sh` (both flashes read twice and compared) and `tools/restore.sh` (writes a full backup back, stock firmware included) (#104).
- `tools/flash.sh` also flashes the release `.bin` files, each at the address its contents show; the records in external flash, the network included, stay.
- Firmware revision 256.1 in the bridge's status to the server: 256 + major, then minor, so it never clashes with a stock version.
- Optional build mode that talks to tado's cloud directly (`SERVER_MODE=tado`), with firmware pushes from the cloud refused.

### Known limits

- HomeKit is not supported; the HomeKit coprocessor is left untouched.
- Images are not signed: an update is checked by SHA-256 and delivered over TLS to your server.
- One bench unit was tested; other IB01 units may differ.

[Unreleased]: https://github.com/aavdiere/tado-bridge-firmware/compare/v0.1.0...HEAD
[0.1.0]: https://github.com/aavdiere/tado-bridge-firmware/releases/tag/v0.1.0
