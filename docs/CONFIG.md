# Config reference (`/data/orbisRPC/config.json`)

Only `token` is required. Everything else ships with working defaults
(see `cfg_defaults()` in `orbisrpc/cfg.c`). Junk values are clamped
(`poll_interval_s` is forced into 5–300); a `SET_ME` token logs a
reminder and the daemon waits instead of exiting.
When the daemon or setup app writes the config, it uses owner-only file
permissions (`0600`) because the token grants full account access.

## Auth

| Key | Default | Meaning |
|---|---|---|
| `token` | `"SET_ME"` | Discord user session token (**required**). Full account access — never share it, never commit it. A gateway `4004` means Discord rejected the login; check Discord's account recovery prompts, then enter a fresh token if the account is healthy. |
| `qos_token` | `""` | Server-issued Gateway session data. Managed automatically, stored with the same owner-only permissions as the config, and cleared when the account token changes. |
| `application_id` | `"1536977374795538532"` | Only needed for custom uploaded-asset images. |
| `enabled` | `true` | Master switch. Set the JSON boolean to `false` to stop the daemon without a reboot. |

A running daemon looks for an explicit `"enabled": false` about every five
seconds during normal polling and reconnect backoff. It tries to clear the
published activity, disconnects, and exits. Temporarily invalid edits do not
stop it; make sure the complete file was saved. Five seconds is the polling cadence, not a shutdown deadline: an
in-progress socket, resolver or disk call is not interrupted and the daemon
checks again when control returns. To start again, set `"enabled": true` and
launch the daemon normally.

## Presence text

Discord shows three lines: name, details, state (+ timer). Details says
what you're doing; state carries the firmware.

| Key | Default | Meaning |
|---|---|---|
| `presence_state` | `"On PS4"` | State line for games and home. |
| `presence_details_game` | `"Playing on PlayStation 4"` | Details line while a game is open. |
| `presence_details_home` | `"Idling on Home Menu"` | Details line on home. |
| `presence_settings_text` | `"In Settings"` | Activity name while Settings is open (replaces the whole presence; the game timer underneath is kept). |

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
| `auto_update` | `1` | Signed self-updates with boot rollback. |
| `debug` | `false` | Verbose per-poll logging. |

## Self-learned state (daemon-written, don't hand-edit)

- `titles` map — every resolved title is remembered, so later boots
  resolve instantly. Also the manual-override slot: one entry fixes a
  title forever.
- `session.json` / `playtime.log` — resume window (10 min, cross-restart)
  and the playtime ledger.
