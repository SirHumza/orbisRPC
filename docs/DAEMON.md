# Daemon design

## Loop

Outer connect cycles use jittered exponential backoff around an inner session
loop. Network and gateway failures reconnect without exiting. An explicit 4004
authentication rejection is treated differently: the daemon waits for the
configured token to change before attempting another IDENTIFY. A fixed token
must be entered in `config.json` (there is no installer app in releases); the
daemon does not invent or refresh user credentials. The 4004 notification says
`Discord token invalid or expired - paste a fresh token in config.json`.

## Gateway credentials

IDENTIFY mirrors the Discord **web** client session that minted the token
(gateway v9): capabilities `1767421` (`0x1AF8BD`), web build `700817` by
default, and a configurable `web_identity` block (`browser`, `os`,
`browser_version`, `os_version`, `user_agent`, `sec_ch_ua`, `locale`,
`timezone`, `accept_language`, `client_build`). Empty config falls back to
the legacy Chrome/150 Mac `en-GB` identity. IDENTIFY, the WebSocket upgrade
headers (UA, `Sec-CH-UA`, Origin, Accept-Language, Sec-Fetch-*) and REST
`X-Super-Properties` use the same resolved identity; properties include
`client_app_state focused`, `client_heartbeat_session_id` (30-minute UUID),
`gateway_connect_reasons "AppSkeleton"`, per-launch `client_launch_id`,
`is_fast_connect`, persisted web-format `installation_id`,
`client_state {guild_versions:{}}`, empty activity list and `compress:false`.
REST sends `X-Installation-ID`, `X-Discord-Locale`, `X-Discord-Timezone`,
`Origin` and `/api/v9` headers. Heartbeats use current web OP 40
`QOS_HEARTBEAT` (`{seq,qos:{active,ver:32,reasons:["foregrounded"]}}`) and
OP 41 `UPDATE_TIME_SPENT_SESSION_ID` is sent after READY. (Earlier 1.2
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
   TITLEID, not CUSA, NPXS, retro or HARC/ELUA/ELUS/ELPM): `pkgzone_resolve()`
   when `pkgzone_enabled` (name/cover from pkg-zone.com), otherwise
   `custom.json`. A missing cover for any named title is filled from the
   configurable `cover_url_template` (e.g.
   `https://pkg-zone.com/images/{TID}/cover.png`) while `pkgzone_enabled` is
   on.
5. Retail titles: Sony TMDB live (`<ID>_00` + HMAC-SHA1 URL) over TLS-443
   only. There is no plain-HTTP port-80 retry. TMDB's `category` also
   classifies unknown media apps (`gde` = Watching, `gdn` = Listening),
   alongside the known Netflix/YouTube/Spotify IDs. Offline/failed TMDB
   falls through to `pkgzone`/`custom.json`.
6. Community `config/custom.json` (disk-cached 24 h, failed refresh backs
   off 60 s, fresh-cache misses don't refetch) for anything unresolved.
7. Raw ID (retried after 5 min, never frozen).

Local appmeta `param.sfo` is no longer part of the naming or media
classification chain; the SFO parser was removed.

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
safe mode. Updates: once per boot, `auto_update_install=1` fetches the
latest release JSON, selects only the allowlisted `orbisRPC.elf` asset
(https GitHub URL + size + `sha256:` digest), downloads over allowlisted
hosts/redirects, verifies size + ELF64 x86-64 ET_DYN header + sha256, backs
up both ELF payload paths to timestamped `.bak-*` files, stages tmp + fsync and
atomically renames both. The daemon then exits cleanly (code 2) and `main.c`
reloads the new payload with `execv`; a failed tag is remembered for 24 h so
no update loop is possible. GoldHEN 14+ `.bin` users update manually from the
release page (the verified auto-update path covers the ELF payload). `auto_update_install=0` keeps check-and-notify
only. Safe mode skips updates entirely.

Stealth/timing: gateway IDENTIFY, WebSocket Upgrade and REST external-assets
share the same Vesktop/web identity; presence updates are rate-limited to
Discord's 5-per-60s window with latest-state coalescing; the presence heal
interval carries +/-10% jitter; failed external-assets URLs back off 5 min;
heartbeats keep their initial random jitter and reconnects use exponential
jittered backoff (4008 rate limits force >=60 s).

Local receipts (0600, atomic tmp+fsync+rename): `status.json` (build,
connected, token_rejected, counts, uptime, current title/name,
session_started, 16-hex token fingerprint, update/error state) and
`stats.json` (per-title playtime totals from both `playtime.log`
generations + last session). A gateway close 4004 sets `token_rejected` in
status.json, logs once, and raises a throttled + once-per-boot notification
while parking until `config.json` changes.
Single-instance lock: atomic create plus heartbeat mtime (60 s stale window,
rewritten from the daemon's 1-second sleep loop and main loop).
