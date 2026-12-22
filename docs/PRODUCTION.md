# OrbisRPC Production Report

Status: 2026-12-22, `cooked` branch (`890b21d` + follow-ups), payload
`build-sdk/orbisrpc_sdk.elf` (daemon-world linkage only, zero baked titles).
Verified on host: `make -C tests test`, `make -C tests asan` and
`ORBISRPC_STRICT_SECRETS=1 python3 tests/e2e_consumer.py` pass; linkage gate
(libkernel_web / libSceLibcInternal / libSceNet, never libkernel.so).
On-console verification of the new gateway credential flow is **pending**
(it needs a fresh user token and the Vesktop session left alone); the
previous ELF parked on close 4004 as designed when handed a dead token.

## Architecture

- `daemon.c` — outer connect cycles (jittered backoff, 10-fail 10-min
  cadence) + inner session loop (12 s poll, 2-hit commit debounce,
  playback queue of one). Re-reads config every cycle; learned titles
  persist via atomic save. Token-4004 waits for a config fix, never exits;
  a rotation captured before a failed connect is persisted rather than
  discarded.
- `detect.c` — foreground app id/title id from libSceSystemService
  (`sceSystemServiceGetAppIdOfBigApp` + `sceLncUtilGetAppTitleId`), plus
  ShellUI scene log for Settings and Web Browser. One shared
  `resolve_name_chain()`: games_cache.json -> config `titles` override ->
  retro / pkg-zone / Sony TMDB -> community custom.json (disk-cached 24 h)
  -> raw-ID fallback. Tri-state unknown-hold, 5-min raw retry.
- `discord.c`/`ws.c`/`tls.c` — gateway v9, official desktop IDENTIFY
  (capabilities 1734653, Appendix E properties, `installation_id`,
  `client_state`), TLS 1.2 ceiling, VERIFY_REQUIRED against curated bundle,
  masked frames, HB ack tracking. READY is fully drained before REST so a
  rotated `auth_token` / `qos_token` is captured; rotation is persisted to
  config.json, QoS + installation id to `gateway.json`.
- `art.c` — mp: proxy via external-assets on `/api/v9` with the same desktop
  fingerprint headers (8-slot per-boot url -> mp: cache, JSON-escaped URLs,
  HTTP status logging), pack-pattern fallback, uploaded-key fallback; a
  failed POST omits the cover instead of emitting a dangling asset key.
  Home tile: PlayStation logo default; game tile: small system badge.
- `health.c`/`updater.c` — dirty-boot marker, 3-strike safe mode; update
  check is notify-only (no download, no rollback; the setup app owns updates).
- `cfg.c`/`lock.c`/`timesync.c` — schema'd fallible config, heartbeat-mtime
  single instance (no process-table walk), SNTP wall clock for timer ms.

## State machine

NONE -> HOME ("PlayStation 4" + logo) <-> GAME (name + art + badge +
ticking timer). Media titles map to Watching/Listening. Resume window:
same title back within 10 min (or cross-restart via session.json) resumes
the timer. Sessions append to playtime.log ledger.

## Third-party logic ported (verified against source)

- PS4-Rich-Presence (Python/C#): TMDB `_00` HMAC construction (live-200
  verified), persistent mapped cache (self-learning map), title-ID hover
  text, NPXS-skip classification, backoff cadence, asset-key fallback.
- PSN-API tool: small system badge pattern.
- XeCord / gateway-spec research: gateway v9, capabilities 1734653,
  external-assets `mp:` proxy, `platform: "ps4"` header. The unused
  appdb/SFO modules (and the SQLite dependency they pulled into the
  daemon build) have been deleted.
- Deliberate skips: PSN credentials, UI editors, PS1/PS2 lists, extra
  toggles, third-party scrapes (reasons in git history/discussion).

## Fixed this cycle

Sandbox param.sfo source, details-ID duplication, user `titles`
overrides, `home_art`, shipped logo default, app.db SQLite names,
self-learning map, presence-builder test seam, small badge, strncpy NUL
hardening, home_art validation, 4004 survival, cfg_save return,
CI ASan+e2e jobs.

## Not fixed (external / out of scope)

- Sony TMDB unreachable from the console when TCP is filtered (correct URL
  proven from LAN). Mitigated by games_cache / custom.json / learning map.
- GoldHEN settings-page loader segfaults every ELF (external).
- IME dialog init errors (external API behavior).
- Vesktop `?` tile (client quirk; phone renders fine).

## Risks

- Discord can rotate or challenge a user session token at any time; the
  daemon now follows the rotation and echoes QoS, but only a live session
  against a fresh token can confirm server acceptance.
- Bare home_art keys are trusted: a typo drops the home tile only.
- Full titles map (64) stops learning with a log line.

## Hardware matrix

Previously proven on console (9.00): gateway ready, TLS-ECDHE suite, game
detection + ticking timer post-SNTP, mp: art serving (phone), duplicate-ID
gone, reboot recovery. Pending on the new gateway build: token survival /
rotation, REST external-assets 200, badge render, logo tile.

## Readiness

Daemon scope is ready for host-tested review; the live console gate is still
open. The Setup PKG (autorun, nanoDNS exception) ships with the official
release — see [INSTALLER.md](INSTALLER.md).
