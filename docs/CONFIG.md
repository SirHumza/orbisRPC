# Config reference (`/data/orbisRPC/config.json`)

Only `token` is required. Everything else ships with working defaults
(see `cfg_defaults()` in `orbisrpc/cfg.c`). Junk values are clamped
(`poll_interval_s` is forced into 5–300); a missing or `SET_ME` token makes
the daemon log a reminder and exit (the supervisor leaves the payload stopped
until relaunched).
When the daemon or setup app writes the config, it uses owner-only file
permissions (`0600`) because the token grants full account access.

## Auth

| Key | Default | Meaning |
|---|---|---|
| `token` | `"SET_ME"` | Discord user session token (**required**). Full account access — never share it, never commit it. A gateway `4004` means Discord rejected the login; check Discord's account recovery prompts, then enter a fresh token if the account is healthy. |
| `application_id` | `"1536977374795538532"` | Only needed for custom uploaded-asset images. |
| `enabled` | `1` | Master switch. |

## Presence text

Discord shows three lines: name, details, state (+ timer). Details says
what you're doing; state carries the firmware.

| Key | Default | Meaning |
|---|---|---|
| `presence_state` | `"On PS4"` | State line for games and home. |
| `presence_details_game` | `"Playing %name%"` | Details line while a game is open. |
| `presence_details_home` | `"Idling on Home Menu"` | Details line on home. |
| `presence_settings_text` | `"In Settings"` | Activity name while Settings is open (replaces the whole presence; the game timer underneath is kept). |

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

## Visibility flags (all default `true`)

A `false` flag still detects the title — it just stops telling Discord
about it, so a game underneath keeps showing. Exception: with
`show_idle` off, a closed game clears (nothing runs underneath home).

| Key | Hides |
|---|---|
| `show_firmware` | The `Firmware X.YY` line. |
| `show_idle` | Home screen, Settings, browser presence. |
| `show_media` | Media apps (Netflix, YouTube, Plex…) as `Watching`. |
| `show_homebrew` | Homebrew titles. Retro classics (PS1/PS2/PSP) are **not** affected. |

## Sources & art

| Key | Default | Meaning |
|---|---|---|
| `poll_interval_s` | `12` | Detection cadence (clamped 5–300). |
| `pkgzone_enabled` | `true` | Ask pkg-zone.com for **homebrew-only** names. Sends the title id to a third party — one boolean away from off. Retail titles never reach it. |
| `retro_enabled` | `true` | PS1/PS2/PSP names + covers from the retro indexes. |
| `art_base_url` | project icon pack | Per-title art source, resolved through Discord's `mp:` proxy at post time. |
| `large_art` / `small_art` / `browser_art` | project logos | Fallback artwork (large falls back to `home_art`, small to large). Raw `https` only renders via the `mp:` proxy — a typo here blanks the tile, nothing else. |
| `asset_idle` / `asset_playing` | empty | Uploaded Discord asset keys. A key needs no network; empty means the URLs above get used. |
| `home_art` | project logo | Legacy idle-tile fallback (predates `large_art`). |
| `custom_enabled` | `true` | Ask the community `config/custom.json` list for names/covers nothing else resolved. Cached on disk for a day. |
| `auto_update` | `1` | Once-per-boot update **check**; only raises a notification. The setup app installs updates. |
| `debug` | `false` | Verbose per-poll logging. |

## Self-learned state (daemon-written, don't hand-edit)

- `titles` map — every resolved title is remembered, so later boots
  resolve instantly. Also the manual-override slot: one entry fixes a
  title forever.
- `session.json` / `playtime.log` — resume window (10 min, cross-restart)
  and the playtime ledger.
