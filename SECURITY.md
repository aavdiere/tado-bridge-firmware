# Security policy

## Supported versions

Only the latest release receives fixes. This is experimental firmware, verified on one bench bridge (see [`README.md`](README.md), "Status").

## Reporting a vulnerability

Report privately. Do not open a public issue. On the repository page, open the Security tab and choose "Report a vulnerability" (GitHub private vulnerability reporting).

## Scope

In scope:

- The firmware: the TLS and WebSocket session, the update path, radio pairing, and the storage records.
- The provisioning tools under `tools/`.

Out of scope:

- tanoclo itself: report to <https://github.com/tanoclo/tanoclo>.
- tado's cloud.
- The stock tado firmware.

## Never attach secrets

**Do not attach flash dumps, network keys or radio captures to a report or an issue.** A dump of a real bridge holds its network key and identity. Describe the problem, and redact keys from any log lines.

## Image trust

Images are not signed. An update is trusted because it arrives over TLS from your server and matches its SHA-256 (see [`README.md`](README.md), "Status").
