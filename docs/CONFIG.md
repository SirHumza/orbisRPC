# Config reference (`/data/orbisRPC/config.json`)

Only `token` is required. Everything else ships with working defaults
(see `cfg_defaults()` in `orbisrpc/cfg.c`). Junk values are clamped
(`poll_interval_s` is forced into 5–300, `presence_reconcile_s` into
0–86400); a missing or `SET_ME` token makes the daemon log a reminder and
exit (the supervisor leaves the payload stopped until relaunched).
When the daemon or setup app writes the config, it uses owner-only file
permissions (`0600`) because the token grants full account access.

## Auth

| Key | Default | Meaning |
|---|---|---|
| `token` | `"SET_ME"` | Discord user session token (**required**). Full account access — never share it, never commit it. A gateway `4004` means Discord rejected the login; check Discord's account recovery prompts, then enter a fresh token if the account is healthy. |
| `application_id` | `"1536977374795538532"` | Only needed for custom uploaded-asset images. |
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

## Sources & art

| Key | Default | Meaning |
|---|---|---|
| `poll_interval_s` | `12` | Detection cadence (clamped 5–300). |
| `pkgzone_enabled` | `true` | Homebrew **cover** URL (`https://pkg-zone.com/images/<TID>/cover.png`) and, when a title's local param.sfo is unreadable, ask pkg-zone.com for its name. Sends the title id to pkg-zone via Discord's external-assets fetch; one boolean away from off. Retail titles never reach it. |
| `local param.sfo` | always on | Every installed app has `/system_data/priv/appmeta/<TID>/param.sfo` on the console. Homebrew names come from its `TITLE` field automatically — no manual `custom.json` entry needed — and retail titles fall back to it when TMDB is unreachable/offline. |
| `retro_enabled` | `true` | PS1/PS2/PSP names + covers from the retro indexes. |
| `art_base_url` | project icon pack | Per-title art source, resolved through Discord's `mp:` proxy at post time. |
| `large_art` / `small_art` / `browser_art` | project logos | Fallback artwork (large falls back to `home_art`, small to large). Raw `https` only renders via the `mp:` proxy — a typo here blanks the tile, nothing else. |
| `asset_idle` / `asset_playing` | empty | Uploaded Discord asset keys. A key needs no network; empty means the URLs above get used. |
| `home_art` | project logo | Legacy idle-tile fallback (predates `large_art`). |
| `custom_enabled` | `true` | Community `config/custom.json` fallback for titles nothing else resolved (currently 42 entries, including issue #37 submissions). Cached on disk for a day. |
| `auto_update` | `1` | Once-per-boot update **check**; only raises a notification. The setup app installs updates. |
| `debug` | `false` | Verbose per-poll logging. |

## Self-learned state (daemon-written, don't hand-edit)

- `titles` map — every resolved title is remembered, so later boots
  resolve instantly. Also the manual-override slot: one entry fixes a
  title forever.
- `session.json` / `playtime.log` — resume window (10 min, cross-restart)
  and the playtime ledger.
