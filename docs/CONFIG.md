# Config reference (`/data/orbisRPC/config.json`)

Only `token` is required. Everything else ships with working defaults
(see `cfg_defaults()` in `orbisrpc/cfg.c`). Junk values are clamped
(`poll_interval_s` is forced into 5–300, `presence_reconcile_s` into
0–86400); a missing or `SET_ME` token makes the daemon log a reminder and
exit (the supervisor leaves the payload stopped until relaunched).
When the daemon writes the config, it uses owner-only file permissions
(`0600`) because the token grants full account access.

## Auth

| Key | Default | Meaning |
|---|---|---|
| `token` | `"SET_ME"` | Discord user session token (**required**). Full account access — never share it, never commit it. A gateway `4004` means Discord rejected the token as invalid/expired/revoked: check the account in Discord's official client, then paste a fresh token (do not log out the browser you copied it from). |
| `application_id` | `"1536977374795538532"` | Discord application id used for `mp:` external-asset requests. Set your own app id to avoid sharing the default app identity; `"clientID"` is accepted as an alias (canonical `application_id` wins if both exist). |
| `web_identity` | legacy Mac Chrome (`700817`) | Browser/OS identity copied from the browser that minted `token` (see `docs/TOKEN_SETUP.md`, console helper). Fields: `browser`, `os`, `browser_version`, `os_version`, `user_agent`, `sec_ch_ua`, `locale`, `timezone`, `accept_language`, `client_build`. Used by IDENTIFY, the WebSocket upgrade and REST `X-Super-Properties`; mismatched OS/browser from another IP causes close `4004`. Control characters are rejected on load. |
| `enabled` | `1` | Master switch. |

## Presence text

The default game presence mirrors official PSN: bold game title, cover art,
play timer and the "Playing on PlayStation" platform header. No extra
details/state line is emitted unless you set one. `presence_details_home`
and `presence_settings_text` still drive the home/settings tiles.

| Key | Default | Meaning |
|---|---|---|
| `presence_state` | `"On PS4"` | Legacy override. Left at the default it does not add a state line; change it to opt back into an `On PS4` line. |
| `presence_details_game` | `""` (empty) | Optional details line while a game is open. The old `"Playing %name%"` default is treated as unset so it cannot duplicate the title. |
| `presence_details_home` | `"Idling on Home Menu"` | Details line on home. |
| `presence_settings_text` | `"In Settings"` | Activity name while Settings is open (replaces the whole presence; the game timer underneath is kept). |
| `presence_reconcile_s` | `900` | Re-post the current presence every N seconds so a desynced tile heals. `0` disables. Clamped 0–86400. |

Details, state and settings text accept placeholders, expanded per game:

| Placeholder | Value |
|---|---|
| `%name%` | Resolved game or app name (e.g. `Minecraft`) |
| `%cusacode%` / `%titleid%` | Raw title id (e.g. `CUSA00265`) |
| `%firmware%` | Firmware version (e.g. `14.02`) |
| `%fwversion%` / `%version%` | Same as `%firmware%` |
| `%platform%` | `PlayStation 4` |

Unknown placeholders are left as written. The Discord header
"Playing on PlayStation" comes from the activity's platform field and does
not depend on these strings.

## Visibility flags

A `false` flag still detects the title — it just stops telling Discord
about it, so a game underneath keeps showing. Exception: with
`show_idle` off, a closed game clears (nothing runs underneath home).

| Key | Default | Hides |
|---|---|---|
| `show_firmware` | `false` | The `Firmware X.YY` state line (off by default for official PSN shape). |
| `show_idle` | `true` | Home screen, Settings, browser presence. |
| `show_media` | `true` | Media apps (Netflix, YouTube, Plex…) as `Watching`. |
| `show_homebrew` | `true` | Homebrew titles. Retro classics (PS1/PS2/PSP) are **not** affected. |
| `join_button` | `true` | The **Join orbisRPC** button on every Discord activity, linking to the community Discord. |

## Sources & art

| Key | Default | Meaning |
|---|---|---|
| `poll_interval_s` | `12` | Detection cadence (clamped 5–300). |
| `pkgzone_enabled` | `true` | Homebrew lookup: ask pkg-zone.com for name/cover and enables the `cover_url_template` fallback. Sends the title id to pkg-zone; one boolean away from off. Retail titles resolve through Sony TMDB first and only reach pkg-zone/custom on failure. |
| `retro_enabled` | `true` | PS1/PS2/PSP names + covers from the retro indexes. |
| `art_base_url` | project icon pack | Per-title art source, resolved through Discord's `mp:` proxy at post time. |
| `large_art` / `small_art` / `browser_art` | project logos | Fallback artwork (large falls back to `home_art`, small to large). Raw `https` only renders via the `mp:` proxy — a typo here blanks the tile, nothing else. |
| `asset_idle` / `asset_playing` | empty | Uploaded Discord asset keys. A key needs no network; empty means the URLs above get used. |
| `home_art` | project logo | Legacy idle-tile fallback (predates `large_art`). |
| `custom_enabled` | `true` | Community `config/custom.json` fallback for titles nothing else resolved (currently 42 entries, including issue #37 submissions). Cached on disk for a day. Entries may also set optional `details`, `state` and `template` presence overrides for that title. |
| `cover_url_template` | `https://pkg-zone.com/images/{TID}/cover.png` | Cover fallback for any named title with no cover: `{TID}` uppercase / `{tid}` lowercase. Only used while `pkgzone_enabled` is on. |
| `auto_update` | `1` | Once-per-boot release check. |
| `auto_update_install` | `true` | With `auto_update` on: install a verified newer `orbisRPC.elf` release (allowlisted GitHub asset, size + ELF header + `sha256:` digest check, timestamped `.bak-*` backups, atomic replace of both payload paths) and reload. `false` keeps check-and-notify only. Safe mode always skips. A failed tag is not retried for 24 h. |
| `debug` | `false` | Verbose per-poll logging. |

## Self-learned state (daemon-written, don't hand-edit)

- `titles` map — every resolved title is remembered, so later boots
  resolve instantly. Also the manual-override slot: one entry fixes a
  title forever.
- `session.json` / `playtime.log` — resume window (10 min, cross-restart)
  and the playtime ledger.
- `status.json` — owner-only receipt: build, connected, token_rejected
  (close 4004 parked), posts/reconnects/failed_connects, uptime, current
  title/name/session start, 16-hex token fingerprint (never the token),
  update state and last error.
- `stats.json` — per-title playtime totals (top 16) and last session,
  aggregated from `playtime.log` + `playtime.log.1`.
- `custom_cache.json` — 24 h on-disk copy of `config/custom.json`.
- `update_tried` — last attempted release tag + time (24 h failed-version
  backoff).
- Payload backups: `/data/payloads/orbisRPC.elf.bak-<epoch>`
  (kept after an update).
