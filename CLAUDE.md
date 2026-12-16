# tado-bridge-firmware

Replacement firmware for the tado Internet Bridge (IB01): STM32F411 + CC110L radio + ENC28J60 Ethernet + MX25R1635F flash. It talks to a self-hosted server ([tanoclo](https://github.com/tanoclo/tanoclo)) instead of the tado cloud.

## Start here

- `docs/README.md`: index of the design notes and every project decision.
- `docs/open-questions.md`: what is still open, with a status summary at the top.
- `docs/test-bench.md`: bench setup, what Claude may do on hardware, and how the stock network is protected.
- `docs/prototype-plan.md`: stages P0-P8. Each stage is a GitHub milestone, and its tasks are issues (`gh issue list`).
- Source citations such as `freedo/...`, `tanoclo/...`, `Tado_Hardware_Teardown.wiki/...` refer to sibling folders of this repo (`../freedo`, `../tanoclo`, ...).

## Hard rules

- **Never commit firmware, flash dumps, captures or keys.** A dump of a real bridge holds its network key. `.gitignore`, `tools/check-no-firmware.sh` and the `no-firmware` CI job enforce this. The pre-commit hook needs `git config core.hooksPath .githooks` once per clone. Never use `git add -f` or `--no-verify` to get around them.
- **This repo is public.** Check content before every push. **Push permission (owner, 2026-11-14):** Claude may always push, as long as `tools/check-no-firmware.sh` has been run and passed on what is being pushed. Backups of the bridge belong outside any git repository, for example `~/ib01-backups/`.
- **Bench permission (owner, 2026-11-11):** Claude may flash and test the bench bridge (ST-Link + Ethernet + RTL-SDR), within the gates in `docs/test-bench.md`: P0 done first, never change option bytes without asking, verify every write, and get a `fw-reviewer` "safe to flash" verdict before radio-transmit (P5) or bootloader (P7) code. Since 2026-11-17 the transmitter is on in committed code (`RADIO_TX_ALLOWED` is a build option, default 1), so every default image counts as radio-transmit code and needs that verdict before it is flashed; `make RADIO_TX_ALLOWED=0` builds a receive-only image.
- **The owner's stock tado network runs nearby on channel 26 (868.3237 MHz), the protected channel.** The test network uses channel 16 (866.3242 MHz; owner decision 2026-11-17, was channel 10). Never transmit on channel 26. Never ACK or answer frames not addressed to our EUI-64 (a Neighbor Solicitation for our own address under our network key counts as addressed to us; owner decision 2026-12-16, #88), with one exception: inside a pairing window on the test channel (opened by the owner via button, tanoclo or the tado app, at most 120 s since owner decision 2026-12-10 (was 600 s), logged), the bridge answers any tado device's Beacon Request, as stock does (owner decision 2026-12-10, P10; the firmware enforces named-device-only pairing until stage 2 (#62) is built). Channel-26 builds keep named-device-only pairing. Pair only on the test channel, and keep SDR captures out of git. Details: `docs/test-bench.md`. **P7.1 exception (owner, 2026-11-20, explicit approval; ENDED 2026-11-23 when P7.1 closed, so the rule above applies in full again and any new channel-26 transmit needs the owner's approval first):** for stage P7.1 (#20) the test network may move to channel 26 and transmit there, only with an image built with the channel-26 opt-in, a `fw-reviewer` "safe to flash" verdict for it, and the abort rules of the P7.1 plan in `docs/bench-radio.md` (stop if the stock network's delivery suffers). Everything else stays: never ACK or answer frames not addressed to our EUI-64, never pair or answer a stock device, pair only our named spare device, airtime budget unchanged. **P8.2 exception (owner, 2026-12-07; ENDED 2026-12-09 by the owner after step 6 (#58), so running stock firmware on the bench again needs the owner's approval first):** the bench bridge may run its own patched stock firmware from the P0 backup, which transmits as stock on its own channel 26 (the owner's live setup is different hardware, not that network), and the spare may pair to it; plan and limits in `docs/stock-capture-plan.md`. It covers the stock image only: our firmware keeps every rule above.
- **Never drive the HomeKit coprocessor's I2C bus** (MFI337S3959, probably PB6/PB7). HomeKit is out of scope, and the chip must stay exactly as shipped.
- **IB01 safety:** power over USB with the ST-Link's 3V3 wire disconnected (owner decision, 2026-11-14: the ST-Link 3V3 sagged below the ENC28J60's minimum; never feed the board from two sources at once); never reconfigure PA13 or PA14 (SWD); no NRST on the test points, so flash with OpenOCD, not `st-flash --connect-under-reset`. Details: `docs/hardware.md`, `docs/prototype-plan.md`.

## Docs conventions

- One Markdown file per topic in `docs/`, listed in `docs/README.md`.
- Cite every factual claim with a path and line number. Tag claims **[V]** measured on hardware, **[D]** documented, **[I]** our inference.
- Record conflicts between sources instead of silently picking one. Record owner decisions in `docs/README.md` under "Project decisions".
- Update docs as findings arrive. Keep the stage table in the root `README.md` current.
- Close issues from commits (`Closes #N`) when a task is done.

## Delegate work to the matching subagent

Pick the subagent by the task, not by the stage. Each one has its own model and effort set in `.claude/agents/`. Delegate one issue or one coherent task per subagent call, and give it the issue number and the relevant docs. Do not switch models in the middle of a task.

| Task | Subagent | Model, effort |
| :--- | :--- | :--- |
| Project setup from `stm-template`, CMake, build scripts, simple GPIO (LEDs, button), routine code | `fw-routine` | Sonnet, medium |
| Clock tree, CC110L driver, ENC28J60 driver, lwIP port, mbedTLS config, entropy, storage records | `fw-driver` | Opus, high |
| freedo MAC and 6LoWPAN port, ACK timing, pairing, wake trains; bootloader, self-update, rollback | `fw-critical` | Opus, high |
| Behaviour-preserving clean-up of the whole repository (P8), in small commits | `fw-critical` (reviewed by `fw-reviewer`) | Opus, high |
| Review before anything is flashed, and of any change to bootloader, storage format or radio timing | `fw-reviewer` | Opus, high, read-only |
| RTL-SDR: channel scans, GFSK demodulation, frequency offset, ACK and beacon timing over the air | `rf-bench` | Opus, high |
| Reading long RTT logs, OpenOCD output, logic captures, size reports | `log-reader` | Haiku, low, read-only |
| Docs upkeep, issue and milestone updates, commit messages | `docs-keeper` | Sonnet, low |

The main session coordinates: it talks to the owner, splits the work, delegates, and checks the results. Anything the owner must do by hand (cabling, probing, pressing buttons) is asked of the owner. Flashing and testing on the bench are allowed within `docs/test-bench.md`.

Refusals from safety filters have come up on firmware-dumping and key-extraction wording. Frame tasks as what they are: interoperability work on the owner's own device and own network key.
