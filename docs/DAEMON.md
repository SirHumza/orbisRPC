# Daemon design

## Loop

Outer connect cycles use jittered exponential backoff around an inner session
loop. Network and gateway failures reconnect without exiting. An explicit 4004
authentication rejection is treated differently: the daemon waits for the
configured token to change before attempting another IDENTIFY. A fixed token
must be entered through Setup or in the config; the daemon does not invent or
refresh user credentials.

## Gateway credentials

IDENTIFY mirrors the Discord **web** client session that minted tokens taken
from Vesktop (gateway v9): capabilities `1767421` (`0x1AF8BD`), build
`698700`, Chrome/Mac `en-GB` user agent, web `properties` block (`os`,
`browser`, `device`, `device_model_name`, `system_locale`,
`has_client_mods`, browser version/OS version, app state `focused`,
`gateway_connect_reasons "AppSkeleton"`, per-launch `client_launch_id`,
persisted web-format `installation_id`), `client_state {guild_versions:{}}`,
empty activity list in the initial presence and `compress:false`. REST calls
send the matching `X-Super-Properties`, `X-Installation-ID`,
`X-Discord-Locale`, `Origin`, UA and `/api/v9` headers. (Earlier cooked
builds matched the desktop Electron client with capabilities `1734653`;
that identity mismatch is what killed web tokens with 4004.)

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
tile). Every `presence_reconcile_s` seconds (default 15 min, 0 disables)
the current state reposts regardless (reconciliation). Settings and browser
polls hold their own presence instead of falling through to the game branch.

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

One shared `resolve_name_chain()` handles every title id, in this order:

1. `titles` map in config (manual override wins over cache).
2. `games_cache.json` (name + cover, 30-day TTL).
3. Retro indexes for PS1/PS2/PSP prefixes.
4. Homebrew (shared `is_homebrew_id`/`pkgzone_wants` predicate: valid 9-char
   TITLEID, not CUSA, NPXS, retro or HARC/ELUA/ELUS/ELPM): local
   `/system_data/priv/appmeta/<TID>/param.sfo` (fallback
   `/user/appmeta/<TID>/param.sfo`) supplies the `TITLE` for **every**
   installed app with no manual list and no network; when `pkgzone_enabled`
   its cover is the deterministic `https://pkg-zone.com/images/<TID>/cover.png`.
   If local metadata is unreadable, the pkg-zone.com page scraper is still the
   fallback.
5. Retail titles: Sony TMDB live (`<ID>_00` + HMAC-SHA1 URL) over TLS-443
   only. There is no plain-HTTP port-80 retry; offline/failed TMDB falls back
   to the local appmeta param.sfo name, then `custom.json`.
6. Community `config/custom.json` (disk-cached 24 h) for anything still
   unresolved.
7. Raw ID (retried after 5 min, never frozen).

Every fresh resolve is persisted to `games_cache.json`.

Icon URLs from Sony's CDN still arrive as `http://` on some titles; they are
upgraded to `https://` before use, because Discord silently drops an activity
whose artwork is a non-https external URL (the tile just shows "?").

## Art

mp: proxy via external-assets → uploaded asset key → icon-pack pattern.
Dangling keys/URLs are dropped, never sent (they blank the activity).
Game presence matches official PSN: cover art + bold title + timer, with no
small corner badge, hover tooltip (`large_text`/`small_text`) or extra
details/state line. mp: mappings are cached in an 8-slot in-memory url -> mp:
cache for the current boot.

## Time, sessions, health

SNTP (connected UDP, Nov 2023–Dec 2034 window) drives timer ms. Sessions
persist atomically with validation; 10-min resume window; playtime ledger.
Health: dirty-boot marker (marker-first ordering), crash counter, 3-strike
safe mode. Updates are check-and-notify only; the setup app installs them.
Single-instance lock: atomic create plus heartbeat mtime (60 s stale window,
rewritten from the daemon's 1-second sleep loop and main loop).
