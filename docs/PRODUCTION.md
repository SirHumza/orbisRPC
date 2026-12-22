# OrbisRPC Production Report

Status: 2026-12-22, `cooked` branch (`dd6f9e5`, `34b5d29` and the audit
cleanup commit), payload `build-sdk/orbisrpc_sdk.elf` (daemon-world linkage
only, zero baked titles). Verified on host: `make -C tests test`,
`make -C tests asan` and `ORBISRPC_STRICT_SECRETS=1 python3 tests/e2e_consumer.py`
pass; linkage gate (libkernel_web / libSceLibcInternal / libSceNet, never
libkernel.so). Live-verified on PS4 9.00 (GitHub issue #55/#56 closure
evidence): web-identity gateway READY with qos token, no close 4004, REST and
external-assets 200, session resume across restarts, and the official PSN
presence shape (`platform:"ps4"`, cover art, title, timer, no badge/firmware
lines). Deployed at `/data/payloads/orbisrpcooked`.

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
  `resolve_name_chain()`: config `titles` -> games_cache -> retro -> local
  appmeta `param.sfo` for homebrew (all installed apps, no manual list) /
  Sony TMDB HTTPS-only for retail (with local `param.sfo` fallback when
  offline) -> pkg-zone fallback cover/name -> custom.json (disk-cached 24 h)
  -> raw-ID fallback. Tri-state unknown-hold, 5-min raw retry.
- `discord.c`/`ws.c`/`tls.c` — gateway v9, Discord web IDENTIFY matching
  Vesktop web tokens (capabilities 1767421, build 698700, Chrome/Mac UA,
  web properties, persisted `installation_id`, `client_state`), TLS 1.2
  ceiling, VERIFY_REQUIRED against curated bundle, masked frames, HB ack
  tracking. READY is fully drained before REST so a rotated `auth_token` /
  `qos_token` is captured; rotation is persisted to config.json, QoS +
  installation id to `gateway.json`.
- `art.c` — mp: proxy via external-assets on `/api/v9` with the same web
  identity headers (8-slot per-boot url -> mp: cache, JSON-escaped URLs,
  HTTP status logging), pack-pattern fallback, uploaded-key fallback; a
  failed POST omits the cover instead of emitting a dangling asset key.
  Home tile: PlayStation logo default; game tile: cover art + title + timer
  only (small badge/tooltips removed).
- `sfo.c` — bounds-checked PARAM.SFO `TITLE` parser + on-console appmeta
  lookup (`/system_data/priv/appmeta/<TID>/param.sfo`), restored for
  automatic homebrew naming.
- `health.c`/`updater.c` — dirty-boot marker, 3-strike safe mode; update
  check is notify-only (no download, no rollback; the setup app owns updates).
- `cfg.c`/`lock.c`/`timesync.c` — schema'd fallible config, heartbeat-mtime
  single instance (no process-table walk), SNTP wall clock for timer ms.

## State machine

NONE -> HOME ("PlayStation 4" + logo) <-> GAME (name + cover art +
ticking timer; no badge/extra lines). Media titles map to
Watching/Listening. Resume window: same title back within 10 min (or
cross-restart via session.json) resumes the timer. Sessions append to
playtime.log ledger. Presence reconciles every `presence_reconcile_s`
(default 900 s, configurable, 0 disables).

## Third-party logic ported (verified against source)

- PS4-Rich-Presence (Python/C#): TMDB `_00` HMAC construction (live-200
  verified), persistent mapped cache (self-learning map), title-ID hover
  text, NPXS-skip classification, backoff cadence, asset-key fallback.
- PSN-API tool: small system badge pattern.
- XeCord / gateway-spec research: gateway v9, external-assets `mp:` proxy,
  `platform: "ps4"` header, official PSN cover/title/timer shape. The dead
  appdb module and SQLite dependency remain deleted; the pure SFO parser is
  restored for local appmeta homebrew naming.
- Deliberate skips: PSN credentials, UI editors, PS1/PS2 lists, extra
  toggles, third-party scrapes (reasons in git history/discussion).

## Fixed this cycle

Web identity matching (token 4004 root cause), official PSN presence with
cover art, small badge/tooltips removed, PS4-safe fsync via path-based
fd reopen, local appmeta param.sfo homebrew naming, TMDB plain-HTTP fallback
removed, configurable reconcile interval, shared homebrew predicate,
`config/custom.json` issue #37 SSBU00001 added, dead ws_skip helper deleted,
cfg_save return, CI ASan+e2e jobs.

## Not fixed (external / out of scope)

- Sony TMDB unreachable from the console when TCP is filtered (correct URL
  proven from LAN). Mitigated by games_cache / custom.json / learning map.
- GoldHEN settings-page loader segfaults every ELF (external).
- IME dialog init errors (external API behavior).
- Vesktop `?` tile (client quirk; phone renders fine).

## Risks

- Discord can rotate or challenge a user session token at any time; the
  daemon follows READY rotation and echoes QoS, and the current web identity
  is live-verified against a Vesktop-issued token. A token minted by a
  different client identity would need matching headers again.
- Bare home_art keys are trusted: a typo drops the home tile only.
- Full titles map (64) stops learning with a log line.

## Hardware matrix

Proven live on console (PS4 9.00, GoldHEN/elfldr): web-identity gateway
READY + qos, no 4004 during soak/restarts, REST/external-assets 200, official
PSN presence with Minecraft cover art and timer, fsync path writes, session
resume, reboot recovery. Host coverage: `make -C tests test`,
`make -C tests asan`, `ORBISRPC_STRICT_SECRETS=1 python3 tests/e2e_consumer.py`.

## Readiness

Daemon scope is live-verified on the target console and host-tested. The
Setup PKG (autorun, nanoDNS exception) ships with the official release — see
[INSTALLER.md](INSTALLER.md).
