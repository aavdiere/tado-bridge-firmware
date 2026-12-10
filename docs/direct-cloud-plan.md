# Plan: build option to talk directly to the tado cloud

## Context
The firmware connects only to tanoclo (`wss://<NET_SERVER_HOST>:988/hw/v2`). The owner wants an additional **build option** that makes it connect to tado's cloud (`wss://ingress.tado.com/hw/v2`, probably port 443) instead. tanoclo already has a transparent proxy to that endpoint (`tanoclo/ws-server/lib/proxy-manager.js:197-202`), but nobody has observed what the real cloud expects from a bridge (`docs/open-questions.md` section C, rows 10-14). So the plan starts with a capture and only then changes firmware.

Decisions (owner, this session): selection is a **build option**, no storage format change; **capture first**.

## Known gaps in the current firmware (from exploration)
1. **SNI is off** (`src/tado_mbedtls_config.h:98-100`). A public cloud host very likely needs it.
2. **One cipher suite, one curve**: ECDHE-ECDSA-AES128-GCM-SHA256, secp256r1, SHA-256 only (`src/tado_mbedtls_config.h:51,79`). tado's PKI is probably compatible (tanoclo's clone chain is ECDSA P-256, `tanoclo/patch_ib_firmware/clone_chain.sh`), but this is unverified.
3. **Single trust anchor**: `PROVISION_CA_PEM` from `SERVER_CA_PEM` (`cmake/CMakeLists.txt:146-158`, `src/tls.c:184-224`). The real tado root is not in either repo; it must come from the owner's own stock flash backup (`tanoclo/patch_ib_firmware/README.md:321`, offset 0x59FF0, 639 bytes) or from the capture.
4. **Server certificate validity is not checked** (no `MBEDTLS_HAVE_TIME`, no clock before first connect). Acceptable for tanoclo, a weaker position against a real public server. Note it, do not fix now. **Partly closed in stage 2 (#46):** tado mode checks expiry against the cloud's time from an earlier session of the boot; not on the first connection after a restart (`design.md`, "Server mode: session in tado mode").
5. **Port**: `ws.c` sends `Host: <host>` without port; the real endpoint is probably 443 (`patch_endpoint.sh` uses `ws://ingress.tado.com:443`, unverified).
6. **Our extensions the cloud has never seen**: `b/fw` (our own update), `POST found` (guessed URI), no nonce on `auth/token`, `field_a/b/c` zero on uplink. The real cloud also pushes firmware (`d/fw`, `fw/rq`, `fw/state`) that tanoclo's proxy blocks (`proxy-manager.js:274-306`); direct mode would receive them unfiltered.
7. **RAM margin**: TLS handshake peak leaves about 9.5 KB free (`docs/design.md:446`). A longer chain, RSA or a second curve could break it.
8. **No host tests** for `tls.c`, `ws.c`, `net.c`, `session.c` state machine; only the pulled-out parts (`test_coap.c`, `test_pair_*`, `test_fwupd.c`) are tested.

## Stages

### Stage 0: capture through tanoclo proxy (no firmware change)
- Obtain tado root CA from the owner's own P0 backup (stays outside git, e.g. `~/ib01-backups/`), configure `TADO_ROOT_CA_PATH` for tanoclo.
- Enable proxy for the bench home with logging (`tanoclo/QUICKSTART.md:201-213`); bridge stays on the **test network, channel 16**; never the stock network.
- Record: what the cloud answers to `auth/key`, `auth/token`, `GET time`; what it pushes down (`d/fw`, `fw/rq`, ETags); the uplink `field_a/b/c`; keepalive timing; whether our `b/fw` and `found` cause trouble; the TLS facts (cipher suite, curve, signature algorithm, whether SNI is required, chain length).
- This sends the bench bridge's serial to tado's cloud. Needs the owner's explicit go-ahead before running. Delegate log reading to `log-reader`; results go in `docs/open-questions.md` (rows 10-14) and `docs/server-api.md`.
- **Gate**: if the cloud rejects a serial-only login, the remaining stages stop and the owner decides.
- **Note (2026-12-07, P8.2):** a stock bridge logs in with `POST auth/token` carrying TLV 0x0260 + TLV 0x0007 (16 B, per device) and no `auth/key`, and the cloud accepts that at once [V] (`server-api.md`, "Stock bridge behaviour (P8.2 capture, [V])"; `stock-capture-results.md`, "Proxy test"). **Update (2026-12-10, #57):** the gate question is answered: the cloud accepts the stock login, and our firmware sends it since #59 (identity record v3 holds the credential, `design.md:167-171`); our old serial-only `auth/key` explains the silence of stage 0. Stages 1-5 (#45-#49) stay waiting for the owner's decision whether to build the direct option.

### Stage 1: TLS and WebSocket changes (`fw-driver`)
- New cmake option `SERVER_MODE` (`tanoclo` default, `tado`) in `cmake/CMakeLists.txt` next to `NET_SERVER_HOST` (line 21). `tado` sets host `ingress.tado.com`, port 443 (values confirmed by Stage 0) and requires `SERVER_CA_PEM` to be the tado root (fail the configure otherwise).
- SNI: enable `MBEDTLS_SSL_SERVER_NAME_INDICATION` only if Stage 0 shows it is needed; in `src/tls.c` send the host name only in `tado` mode, so tanoclo mode behaves exactly as now.
- `src/ws.c:154-170`: Host header with port when it is not 443, any extra headers Stage 0 shows the cloud needs. Keep HTTP/1.1.
- mbedTLS config: add only what Stage 0 proves necessary (a suite, a curve, SHA-384). Re-measure the handshake heap peak and flash size after each addition and record it in `docs/design.md`/`docs/build.md`.
- Reuse: `tls_setup`/`tls_open` (`src/tls.c`), `ws_open` (`src/ws.c:379-396`), `cmake/CMakeLists.txt:355-356` define pattern, `build/generated/provision.h` flow.
- **Built (#45, 2026-12-10, commit `a84b876`, not flashed):** `SERVER_MODE` in `cmake/CMakeLists.txt` and the `Makefile`, `SERVER_MODE_TADO` in the sources (`src/server_mode.h`). Tado mode fixes `ingress.tado.com:443` and pins tado's root CA (one certificate, checked at configure time). Nothing added to the mbedTLS config and no SNI (stage 0). `src/ws.c` needed no header change: it already sends HTTP/1.1, `/hw/v2`, `Sec-WebSocket-Protocol: binary` and `Host` without port (right for 443); tado mode only allows a 1024-byte 101 head. Oversized records: error, clean close, reconnect, a log line in tado mode (`src/tls.c` `log_record_refused()`), verified on a host model. The default image is the same as before apart from the build id and one line number. Sizes, host heap estimate (lowest free heap about 6.3 KB in tado mode against 8.6 KB now) and details: `design.md`, "Server mode"; usage: `build.md`, "Build options". Host test `tests/host/test_server_mode.sh`.
- **Left for later stages:** stage 2 (#46): the session's tanoclo-specific texts (`src/session.c` give-up on 4.01 and the "is the serial a device in tanoclo's database?" hint), refusing cloud firmware pushes and `b/fw` in tado mode, the ETag (the proxy stripped ours; direct, the cloud sees it). Stage 4 (#48): the bench network must give the bridge DNS and a route to `ingress.tado.com:443`; read the lowest free heap in the first `tls:` line against the cloud; the direct upgrade from the bridge (101 head size, no permessage-deflate offered, subprotocol not echoed) is untested; certificate dates stay unchecked (gap 4).

### Stage 2: session behaviour in `tado` mode (`fw-critical` for anything touching radio or update, `fw-driver` otherwise)
- `src/session.c`: wrap the tanoclo-specific parts in the mode: the give-up text at `:357` and mismatch log at `:1030`; nonce on `auth/token` if the cloud needs it; uplink `field_a/b/c` values if they matter; `GET time` and `auth/key` handling per the capture.
- **Safety in direct mode**: refuse everything that changes the bridge from the cloud side. The cloud's `d/fw`, `fw/rq` and similar are ignored (no answer or a CoAP refusal, as the capture shows is safe); our `b/fw` handler is compiled out or refused, so only a local build and OpenOCD flash updates it. **Owner decisions 2026-12-10 (replace the earlier "do not send `POST found`, keep `d/rfkey` unanswered"):** in both modes answer `GET d/rfkey` with 2.05 + the network key and send the found report with the key, as stock (#59 decisions 2 and 3; full parity). Cloud firmware pushes stay refused.
- Radio rules are unchanged: only the test channel, never answer frames not for our EUI-64. **Owner decision 2026-12-10:** cloud downlinks are relayed to devices of our own network only, exactly as tanoclo's downlinks today (same radio rules, test channel only, never to devices not paired with us).
- Print no serial, key or token in logs beyond what the code logs now; commit nothing from the capture.
- **Built (#46, 2026-12-10, commits `1c615a1`, `eb96271`, `a5dfdf6`, not reviewed, not flashed):** details and sizes in `design.md`, "Server mode: session in tado mode". All under `#if SERVER_MODE_TADO`; the default image differs from the one before only in the build id [V]. The decisions are in `src/cloud_guard.c` with host tests (`tests/host/test_cloud_guard.c`).
  - Firmware: a firmware path (the proxy's rule, both directions) gets no action; to the bridge, no answer (the cloud gave up an unanswered CON after 5 sends in stage 0 and kept the session [V]; the bridge never answered `d/fw` or `fw/rq` before either). `b/fw` is compiled out; the linker drops the update's write path with it [V].
  - Downlinks only for devices of our network, known in this boot by a frame under our key or a pairing; refused ones never reach the radio queue. After a restart a device counts again from its next uplink.
  - **Finding for tanoclo mode [V from code]:** the default build has no such check. `relay_downlink()` queues a downlink for any link-local tado address but our own (`src/relay.c:191`); only a channel-26 build limits it to the named spare (`:194`). It goes out only on the test channel, under our network key, which no other device holds, so nothing reaches a device that is not ours, but a wake-up train is spent. Tanoclo only addresses its registered devices. Not changed here because the tanoclo image must stay the same; **owner decision needed:** apply the same membership filter in tanoclo mode too (a behaviour change of the default image, its own review), or leave it.
  - Login only with the identity record's credential (no serial-only `auth/key` to the cloud). Texts mode-aware (4.01 give-up, unanswered login, found refusal and give-up).
  - Config ETag: no change needed (8 B fits; 2.03 keeps it, 2.05 stores the cloud's; tested); the cloud's 2.03 is not observed yet.
  - Certificate expiry checked from the second connection of a boot on (gap 4 above).
- **For stage 3 (`fw-reviewer`):** the `#if SERVER_MODE_TADO` blocks of `src/session.c` and `src/tls.c` (no tanoclo change, check with `cmp -l` of the default `.bin`: build id only); that no tado path reaches `fwupd_task_submit()`; the guard's order in `on_message()` (device downlinks first, then answers, then the firmware refusal before any handler); the member evidence (only `on_data()` after `mac_open_data(&net_key, ...)` fills the uplink queue); the expiry callback's flags and its time source; the tanoclo-mode finding above.

### Stage 3: tests and review
- Host tests: extend `tests/host/test_coap.c` with the byte vectors captured in Stage 0 (auth, time, blocked paths); add a host test for the direct-mode filter (new small file, pattern of `test_pair_remote.c`) by moving the decision logic out of `session.c` as was done for pairing and `fwupd`. `session.c`, `tls.c`, `ws.c` stay bench-tested.
- `fw-reviewer` verdict "safe to flash" is required before flashing (CLAUDE.md: every default image counts as radio-transmit code). A default build (`SERVER_MODE=tanoclo`) must stay byte-identical in behaviour; compare the size report and the P4 bench session against tanoclo as a regression check.

### Stage 4: bench verification (owner go-ahead, owner does cabling)
- Flash the `tado` build with OpenOCD (P0 backup ready, verify every write, ST-Link 3V3 disconnected, no option-byte changes).
- Expected result: TLS up, auth and time OK, session READY against the real cloud for the bench serial, keepalive stable for 30+ minutes, no firmware push accepted, nothing transmitted on channel 26.
- Stage 2 checks (#46): the `d/rfkey` answer now reaches the cloud (does it stop resending after the first 2.05?); `GET config` with the stored 8 B ETag gets 2.03 ("config unchanged", ETag kept) and nothing else changes; a reconnect within the boot passes the expiry check (no `tls: certificate at depth ... expired` line); the 60 s line `session: 60 s, tado mode refused: ...` stays at 0 for the spare's traffic, and any non-zero count is read (which path, which device); the spare's downlinks still arrive after a bridge restart once it has sent an uplink; any `firmware request for the bridge` line is recorded with its path and how often the cloud resends it.
- Then flash the tanoclo build back and confirm the regression run.

### Stage 5: docs
- `docs/server-api.md` (cloud behaviour with [V] tags), `docs/build.md` (the option), `docs/design.md` (sizes), `docs/open-questions.md` (rows 10-14), `docs/README.md` project decisions (owner: build option, capture first), root `README.md` stage table, GitHub issue and milestone per stage; commits with `Closes #N`. Use `docs-keeper`.

## Stage 0 result, rerun with the stock login (#44, 2026-12-10)

Owner go-ahead 2026-12-10 (`docs/README.md`, "Project decisions"). Firmware `a2ab227` unchanged, nothing flashed, test channel 16 only. Private logs: `~/ib01-captures/p81/` (`timeline.txt`, `tanoclo.log`, `rtt-stage0.log`, `tls-*.txt`, `chain*.pem`), outside git.

**Setup [V].** Proxy on 2026-12-10 10:34:26 UTC (home 1 `is_proxied=1`, `proxy_logging=1`, server log level debug; proxy lines are debug level, `tanoclo/ws-server/lib/proxy-manager.js:345`), `tanoclo-ws` restarted 10:34:27; reverted 10:48:59 (0/0/0, info), restarted 10:49:00; the bridge was session-ready on tanoclo again at 10:49:03. Bench note: `TADO_ROOT_CA_PATH` of the bench override pointed at `/certs/tadoRootCA.cer`, which held a copy of the bench CA, not tado's root; for the run the real root from the P0 backup (outside git) was copied in and the bench copy restored afterwards.

**Gate: holds [V].** The cloud accepted our firmware's stock login `POST auth/token` (TLV 0x0260 + 0x0007, no `auth/key`): 2.05, 8-byte token, lifetime 1440 min; 36-42 ms at the proxy, 240/279 ms in the RTT log. `GET time` 2.05 (bridge clock 2 s off). The session stayed up for the whole ~14.5 min, no 4.01 on the bridge's token, no close by the cloud. So stages 1-5 (#45-#49) may proceed, subject to the owner's go-ahead per stage.

**Session behaviour [V].**
- Reconnect without reset: our firmware sends only `neighbors` and `err` (2.04). After an OpenOCD reset at 10:34:53 the burst at 10:35:00 was answered in 36-44 ms each: `neighbors` 2.04; `fw/state` (run 1000.0/14, cand/prev 1000.0/10, build `a2ab227`) 2.04 and no push; `GET config` 2.05 (the proxy strips our ETag, so always full), one 20 B block, TLVs 0x0143=0, 0x015c (the owner's imported home id), 0x016a=26, 0x0158=0 and an 8 B ETag (same value stock got in P8.2), stored; tanoclo's own local 2.03 suppressed ("Skipping local WS send because connection is proxied"); `sen` 2.04; `err` 2.04 (0x00200000 on the reconnect, 0 after the reset).
- Config 0x016a=26 live: RTT "RF channel: logged only, never applied" (`src/session.c:1145-1148`, `src/config_get.c:183`); no channel change; radio TX only relays to the spare (10:36:32, 10:36:36, 10:38:46) and our RA broadcast at 10:43:31, all on the test channel; the spare kept working [V]/[I].
- `fw/state` 1000.x: the cloud answered 2.04 and pushed nothing in 15 min.
- Cloud push: one `GET d/rfkey` (MID 4cf3) sent 5 times (10:35:01.96, then +6.4, +19.2, +44.8, +95.9 s) and then given up, as in capture C. Our firmware answered 2.05 with the key each time, but the proxy forwards only the bridge's requests (`tanoclo/ws-server/lib/message-router/index.js:236`), so the key did not reach the cloud [V from code and resends]. No `d/fw`, `fw/rq`, pair, no other ETag push; zero PROXY BLOCK lines.
- Idle: `neighbors` every 10 s until 10:38:31, then stopped as designed; the bridge pings every 30 s; the proxy pings the cloud every 30 s itself (`proxy-manager.js:222`).
- The spare: its relayed `GET lock` got 4.01 from the cloud at 10:36:31 (tanoclo token); it logged in to the cloud by itself at 10:36:35 (2.05), as in capture C, its 0x0007 going to the cloud; its `sen` got 2.04 at 10:38:45. After the revert tanoclo will answer it 4.01 until it logs in again [I].

**TLS of `ingress.tado.com:443` [V]** (`openssl s_client` from the host, no serial or credential sent): TLS 1.2 only (1.3-only refused); suite ECDHE-ECDSA-AES128-GCM-SHA256 (0xC02B), also chosen from the bridge's one-suite offer; ECDHE P-256; signature ecdsa_secp256r1_sha256; SNI not required (same chain, verifies with `-noservername`); chain sent: leaf CN=ingress.tado.com (valid 2026-02-23 to 2027-03-05) + "tado Ingress IntermediateCA" (to 2029-02-04); root CN=tado RootCA (2019-2039) matches the P0 backup root. `max_fragment_length` is ignored (ServerHello has only EC point formats, extended master secret, renegotiation info), so records up to 16 KB are possible; largest handshake record 1496 B (Certificate). Session tickets are offered; EMS is supported. The proxy's own upgrade was HTTP/1.1 with `Sec-WebSocket-Protocol: binary`, path `/hw/v2`; a direct upgrade was not tested.

**What stages 1 and 2 must change [I].**
- Stage 1: no SNI, no new suite, curve or SHA-384 needed (the plan's gaps 1 and 2 drop). Record size: the cloud ignores MFL. **Decided 2026-12-10 (main session, owner informed; `README.md`, "Project decisions"): keep the receive buffer as it is, and treat an oversized record as an error: the connection closes cleanly, the session reconnects, and the log says why.** The receive buffer is `MBEDTLS_SSL_IN_CONTENT_LEN` 4096 B (`src/tado_mbedtls_config.h`); the 2048 B are the MFL request and the send buffer (correction, #45). Built in #45 (`design.md`, "Server mode"). Pin the root, not the leaf (leaf valid only to 2027-03-05). Send `Sec-WebSocket-Protocol: binary` in the upgrade to be safe. Host header with port 443 omitted as now. No nonce is needed.
- Stage 2: the login is the one we already send, so no `auth/key` and no nonce work. In direct mode the cloud requests `d/rfkey` at every login and `found` carries the key: **owner decided 2026-12-10: answer and send both, as stock** (see Stage 2 above). Config 0x016a stays log-only. The old "keep unanswered" default is replaced (2026-12-10).
- Still unanswered: firmware push by the cloud (row 23), and the direct (non-proxy) WebSocket upgrade.

## Critical files
`cmake/CMakeLists.txt`, `config/local.cmake.example`, `src/tls.c`, `src/ws.c`, `src/session.c`, `src/net.c`, `src/tado_mbedtls_config.h`, `tests/host/test_coap.c`; sibling `tanoclo/ws-server/lib/proxy-manager.js` (read only).

## Verification
1. Stage 0 capture log answers rows 10-14 and decides the go/no-go gate.
2. `make` default build: size and behaviour unchanged; host tests pass (`make test` or the repo's equivalent, check `docs/build.md`); `tools/check-no-firmware.sh` passes before any push.
3. `make SERVER_MODE=tado SERVER_CA_PEM=...`: builds; handshake heap peak and flash size recorded and within the budget (about 9.5 KB heap margin, 297 KB flash).
4. Bench run per Stage 4, with log reading by `log-reader` and a `fw-reviewer` verdict first.

## Risks
- The real cloud may reject a non-stock client or flag the account/serial. Stage 0 limits this to one bench serial.
- The serial goes to a third party; keep it out of git and public logs.
- OTA pushes from the cloud could brick the unit if mishandled; Stage 2 blocks them by design.
- Certificate dates in direct mode: expiry checked from the second connection of a boot on, not on the first, notBefore never (stage 2, `design.md`).
