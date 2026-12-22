# Daemon design

## Loop

Outer connect cycles use jittered exponential backoff around an inner session
loop. Network and gateway failures reconnect without exiting. An explicit 4004
authentication rejection is treated differently: the daemon waits for the
configured token to change before attempting another IDENTIFY. A fixed token
must be entered through Setup or in the config; the daemon does not invent or
refresh user credentials.

## Gateway credentials

IDENTIFY mirrors the official Discord desktop client (gateway v9): the same
capabilities `1734653` (`0x1A77FD`, including bit 8 `AUTH_TOKEN_REFRESH`),
the Appendix E `properties` block (`client_version 0.0.421`, build `663810`,
`client_app_state "unfocused"`, `gateway_connect_reasons "COLD_START"`,
per-launch `client_launch_id`, persisted `installation_id`), the full
`client_state` object, `presence {status:"online", since:0, activities:[],
afk:false}` and `compress:false`.

A user token is mutable: when READY carries a replacement `auth_token`, the
daemon persists it to `config.json` (lineage-checked, so a manual edit during
the session wins; failed saves retry each tick) and uses it for the next
connect and REST calls. READY may also carry `qos_token` (base64
`DerivedQosData`); it is wrapped as the `QosToken` protobuf, stored in
`/data/orbisRPC/gateway.json` bound to the token hash it was issued for, and
echoed in the next IDENTIFY only while that token still matches. The same
file holds the generated `installation_id`. The daemon drains the rest of
the READY body before any REST call so a rotated credential is never missed.
Credential buffers are cleared when the connection ends.

Reconnects use a fresh IDENTIFY. This implementation does not persist a
Discord RESUME session. Offline tests cover extraction, IDENTIFY construction,
QoS wrapping, and persistence; they do not prove Discord will accept a user
token on a console IP or prevent account security challenges. Close 4004 parks
until the configured token changes; it never retries the same rejected token.

## States

`NONE -> HOME <-> GAME`, every transition logged. Game commits need 2
consecutive polls; closes need 2 misses. Home posts once (timerless logo
tile) and re-posts after every reconnect (a drop can never leave a blank
tile). Every 15 min the current state reposts regardless (reconciliation).

## Detection

The OS is asked directly: `sceSystemServiceGetAppIdOfBigApp()` names the app in
front, `sceLncUtilGetAppTitleId()` turns that into a TITLEID. One call yields
both state and identity, so they cannot disagree. No struct offsets, no
directory scans, no mtime inference — nothing here a firmware can invalidate.
`research/proc-table-offsets.md` records what this replaced and why.

Three answers stay distinct, because collapsing any two of them clears
presence while a game is open:

| Reading | Meaning | Presence |
|---|---|---|
| `app_id == -1` | nothing in front | may clear (2 misses) |
| `app_id == 0` / `NPXS` id | system app in front | **hold** — the game is still running |
| unreadable / malformed id | no opinion | **hold** |

## Settings

ShellUI logs every scene change to `kern.msgbuf`; the newest
`OnFocusActiveSceneChanged` entry is the live scene. Settings scenes carry
`: SettingPage`.

Settings **replaces** the whole presence — its own name (`presence_settings_text`),
no artwork, no timer, no small icon — rather than the game carrying a changed
state line. The game underneath keeps its `started` epoch, so returning
restores the original elapsed time instead of restarting the clock. The buffer
is sized from the kernel's own answer and `mmap`ed, because a hardcoded size
fails with ENOMEM on any console whose ring is larger.

## Names (first hit wins, no baked tables ever)

1. `titles` map in config (manual override + self-learned).
2. Local pronunciation.xml / param.sfo / app.xml.
3. Sony TMDB live (`<ID>_00` + HMAC-SHA1 URL) over TLS-443; port 80 is blocked
   on a jailbroken console, so it is the last resort, not the first.
4. pkg-zone.com, **homebrew titles only** (`pkgzone_enabled`, default on).
   Retail titles never reach it — TMDB owns them — and PS1/PS2 ids are excluded
   as a separate deferred problem. It is a scraped third-party page with no API
   contract, so a layout change degrades silently to the raw title id rather
   than blocking the presence. Every hit is written back to the `titles` map.
5. Raw ID (never shown twice; retried after 5 min, never frozen).

Icon URLs from Sony's CDN still arrive as `http://` on some titles; they are
upgraded to `https://` before use, because Discord silently drops an activity
whose artwork is a non-https external URL (the tile just shows "?").

## Art

mp: proxy via external-assets → uploaded asset key → icon-pack pattern.
Dangling keys/URLs are dropped, never sent (they blank the activity).
Game tile carries a small system badge. mp: mappings are cached in an
8-slot in-memory url -> mp: cache for the current boot.

## Time, sessions, health

SNTP (connected UDP, Nov 2023–Dec 2034 window) drives timer ms. Sessions
persist atomically with validation; 10-min resume window; playtime ledger.
Health: dirty-boot marker (marker-first ordering), crash counter, 3-strike
safe mode. Updates are check-and-notify only; the setup app installs them.
Single-instance lock: atomic create plus heartbeat mtime (60 s stale window,
rewritten from the daemon's 1-second sleep loop and main loop).
