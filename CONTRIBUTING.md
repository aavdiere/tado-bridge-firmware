# Contributing

Pull requests are welcome against `main`. Keep changes small and focused, and make sure CI passes.

## Build and test

Clone with `git clone --recursive`. Build with `make` and run the host tests with `make test`. Options and toolchain: [`docs/build.md`](docs/build.md). CI (`.github/workflows/build.yml`) builds the default image and runs the host tests on every push and pull request.

## Rules

- **Never commit firmware, flash dumps, captures or keys.** A dump of a real bridge holds its network key. Enable the pre-commit hook once per clone with `git config core.hooksPath .githooks`, run `tools/check-no-firmware.sh` before you push, and never use `git add -f` or `--no-verify`. The `no-firmware` CI job checks the whole history.
- **Radio.** Never transmit on a channel a live stock tado network uses. Stock uses channel 26 (868.3237 MHz) in the maintainer's setup. The firmware defaults to channel 16. Follow the radio rules where you live.
- **HomeKit.** Never drive the HomeKit coprocessor's I2C bus. The chip stays as shipped.
- **SWD.** Never reconfigure PA13 or PA14.
- Changes to radio timing, the bootloader or the storage format need extra review: say so in the pull request.

## Docs

Notes live in `docs/`, one Markdown file per topic, listed in [`docs/README.md`](docs/README.md). Cite every factual claim with a path and line number, and tag it **[V]** measured on hardware, **[D]** documented, or **[I]** our inference. Record conflicts between sources instead of picking one silently.

## AI assistance

This project is heavily AI-assisted. `CLAUDE.md` and `.claude/agents/` describe how. Contributions made with or without AI are fine; you are responsible for what you submit.

## Licence

By contributing you agree that your contribution is licensed under the MIT licence of this project ([`LICENSE`](LICENSE)).

## Making a release (maintainers)

1. Note each notable change under `## [Unreleased]` in [`CHANGELOG.md`](CHANGELOG.md) as it lands.
2. To release, rename that section to the version and date, for example `## [0.2.0] - 2027-01-15`, add a new empty `## [Unreleased]` above it and the compare link at the bottom, and commit on `main`.
3. Tag that commit and push the tag: `git tag -a v0.2.0 -m "v0.2.0" && git push origin v0.2.0`. Release tags cannot be moved or deleted afterwards; a fix becomes a new patch version.
4. CI builds the clean image from the tag and creates a draft GitHub release whose notes are that `CHANGELOG.md` section. It refuses a tag without a dated section.
5. Check the draft's binary (review and bench run), then publish the draft on GitHub.
