# Tado Bridge Firmware

[![Support on Tipeee](https://img.shields.io/badge/Support%20on-Tipeee-f2545b?style=for-the-badge)](https://en.tipeee.com/achimvandierendonck/)

Replacement firmware for the tado Internet Bridge (IB01). The bridge talks to a self-hosted [tanoclo](https://github.com/tanoclo/tanoclo) server instead of the tado cloud, and relays between that server and your tado devices over 868 MHz. An optional build mode talks to tado's cloud directly (see [`docs/design.md`](docs/design.md), "Server mode").

This is heavily AI-assisted work. The code and the documentation were written largely with AI assistance, under the direction of the project owner. Behavior was checked with automated tests, and on a real bridge only where the [Status](#status) section says so.

This project is not affiliated with tado. tado is a trademark of its owner. The name is used only to describe the hardware this firmware targets.

## Contents

- [What it is](#what-it-is)
- [Status](#status)
- [Requirements](#requirements)
- [Install](#install)
- [Safety](#safety)
- [Documentation](#documentation)
- [Development](#development)
- [Support](#support)
- [Licence](#licence)
- [FAQ](#faq)

## What it is

The IB01 is a small box with an STM32F411 microcontroller, a CC110L 868 MHz radio, an ENC28J60 Ethernet chip and a 2 MB flash chip. This firmware replaces the stock software on it. The bridge opens a TLS and WebSocket session to the server, speaks the stock bridge protocol over it, and talks to radiator valves and thermostats over the radio (6LoWPAN on IEEE 802.15.4, 868 MHz). The server holds the schedules and the logic. The bridge relays, answers what must be answered in time, and keeps its own list of devices.

```text
tado devices  <-- 868 MHz, 6LoWPAN -->  IB01 (this firmware)  <-- Ethernet, TLS, WebSocket -->  tanoclo
```

## Status

Experimental. It is verified on one bench bridge only, on a test network of its own. Keep a way to control the heating by hand.

What works today (details and evidence: [`docs/status.md`](docs/status.md), [`docs/README.md`](docs/README.md)):

- A TLS and WebSocket session to tanoclo.
- Pairing any tado device on the test channel (channel 16), opened by the bridge button or by the server. The window lasts 120 s.
- Downlinks to devices with CSL wake trains.
- Polite spectrum access (listen before talk, transmit-on and transmit-off limits) with an airtime budget; a mode with a plain 1 % duty cycle is a build option.
- Frame Pending follow-ups.
- Zone plane answers and relay.
- A device list in flash, up to 64 devices.
- Over-the-air self-update with automatic rollback.
- Factory reset.

What is not done, and the limits:

- HomeKit is not supported. The HomeKit coprocessor is left untouched.
- The stock network is not imported. Every device must be re-paired to the new network.
- One bench unit was tested. Other IB01 units may differ.
- Images are not signed. An update is checked by SHA-256 and delivered over TLS, whose trust is the server's certificate.
- The server needs changes that are on the owner's fork, branch `bridge-pairing-support` at <https://github.com/aavdiere/tanoclo>, until upstream tanoclo merges them (#38).

The stage-by-stage development history is in [`docs/status.md`](docs/status.md).

## Requirements

- An IB01 bridge, opened to reach the SWD test points.
- An ST-Link (V2) and a Tag-Connect TC2050 cable or wires to the test points.
- OpenOCD, `arm-none-eabi-gcc`, CMake and make. The bench uses `arm-none-eabi-gcc` 16.2.0, CMake 4.5.1 and OpenOCD 0.12.0.
- A running tanoclo server (the fork branch above), reachable from the bridge over Ethernet.

## Install

In short: back up the stock firmware, set up tanoclo and its certificates, build, flash the bootloader and the application over SWD, write the identity record and the server record, then pair the devices. The step-by-step guide is [`docs/install.md`](docs/install.md). Read it completely before you open the bridge.

## Safety

- **Back up first.** Keep the full dump of the stock internal and external flash. Without it you cannot go back. The dump holds your bridge's network key and identity: never commit it, and keep it outside any git repository, for example in `~/ib01-backups/`.
- **Radio rules.** 868 MHz is a short-range-device band with regional rules. By default the firmware enforces channel 16, away from the channel stock tado uses, and a duty-cycle and airtime budget. You are responsible for following the rules where you live.
- **No warranty.** Flashing can brick the bridge, and recovery needs SWD access.
- **Power.** Power the board from its 5 V USB connection with the ST-Link's 3V3 wire disconnected: the ST-Link's 3V3 sags below what the Ethernet chip needs ([`docs/install.md`](docs/install.md), step 1). Never feed it from two sources at once. Do not reconfigure PA13 or PA14 (SWD).

## Documentation

- [`docs/install.md`](docs/install.md): step-by-step install guide.
- [`docs/status.md`](docs/status.md): the stage table, the development history.
- [`docs/README.md`](docs/README.md): index of the design notes and every project decision.
- [`docs/design.md`](docs/design.md): the design (stack, storage, self-update, server mode).
- [`docs/hardware.md`](docs/hardware.md): IB01 hardware, pin map, SWD test points, backup.
- [`docs/build.md`](docs/build.md): build and options.

## Development

Build with `make` (see [`docs/build.md`](docs/build.md)) and run the host tests with `make test`. Clone with `git clone --recursive`.

Contributing rules: [`CONTRIBUTING.md`](CONTRIBUTING.md).

Security reports: [`SECURITY.md`](SECURITY.md).

**Never commit firmware.** A dump of a real bridge holds its network key. Firmware images, flash dumps, captures and keys must never enter this repository. `.gitignore`, `tools/check-no-firmware.sh` and the `no-firmware` GitHub Action enforce it. Enable the pre-commit hook once per clone with `git config core.hooksPath .githooks`, and never bypass it with `git add -f` or `--no-verify`.

**Working with Claude Code.** `CLAUDE.md` gives the project rules, and `.claude/agents/` defines subagents with a fixed model and effort for each kind of task. Mapping per stage: [`docs/prototype-plan.md`](docs/prototype-plan.md#subagents-per-stage).

## Support

If this firmware is useful to you, you can support its development on Tipeee:

[![Support on Tipeee](https://img.shields.io/badge/Support%20on-Tipeee-f2545b?style=for-the-badge)](https://en.tipeee.com/achimvandierendonck/)

## Licence

MIT, see [`LICENSE`](LICENSE). Code ported from other projects and third-party components keep their own licences: see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) and the texts in [`LICENSES/`](LICENSES/).

## FAQ

**Q: Why make it identical to the existing internet bridge instead of simplifying for local use?**

**A:** Having the hardware mapped out, a custom API could be made.
I do feel that having a _stable_ common ground to work around will help development in the long run.
By ensuring the firmware can function as a 1-on-1 copy of the original, maybe even talking to the actual Tado servers, others (such as tanoclo) can implement the server part and have it work together by design.
After that, additional functionality or simpler designs can still be made, knowing that there is an original implementation to reference back to.

**Q: Why make this only using LLMs?**

**A:** Because I can. That's really it. I estimate myself capable of doing all this myself given enough time, but this project was an ideal test case to see how good LLMs have become and for me to learn how to prepare and constrain them. The idea is that, aside from this FAQ section, everything is done using LLMs, up to fixing any mistakes the LLM makes, using another LLM.


