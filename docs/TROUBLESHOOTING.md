# Troubleshooting

Start with the symptom and read the matching log before reinstalling. The daemon
log is `/data/orbisRPC/log.txt`. Remove tokens and personal data before sharing
logs.

## No activity appears in Discord

1. Confirm that GoldHEN is running and the payload is in `/data/payloads/`:
   use `orbisRPC.bin` on GoldHEN 14+ or `orbisRPC.elf` on older GoldHEN /
   elfldr. If `/data/payloads` is missing, create it manually (for example
   over FTP); GoldHEN does not create it.
2. Check `/data/orbisRPC/config.json`. It must be valid JSON and its `token`
   value must not be `SET_ME`.
3. Check `/data/orbisRPC/log.txt` for config errors, TLS failures, gateway
   close codes, and title detection messages.
4. Check that only one instance can run: use either manual launch **or** one
   GoldHEN auto-run entry, not both. The payload takes a single-instance lock;
   if a second copy starts it logs `another daemon holds the lock; standing
   down` and exits. Delete `/data/orbisRPC/daemon.lock` (and
   `/data/orbisRPC/config.lock` if present) only if the first instance is
   definitely not running and the log still reports the lock as held. The lock
   carries a 60 s heartbeat, so a stale lock from a crashed/power-lost payload
   is reclaimed automatically.

There is no installer app. To install manually, place `orbisRPC.bin` (GoldHEN
14+) or `orbisRPC.elf` (older GoldHEN/elfldr) in `/data/payloads/`, create
`/data/orbisRPC/config.json` (or let the first run create it), and edit the
config over FTP or a file editor. Do not use Payload Guest for orbisRPC. A
reboot clears the jailbreak and payload; re-jailbreak and relaunch it.

## Discord reports an invalid login (close 4004)

The gateway rejected the configured credential. The daemon notification says
`Discord token invalid or expired - paste a fresh token in config.json`. A
token can be invalid because it was copied with extra quotes/whitespace, it was
rotated by a browser login/logout, it expired, or the account has a security
hold.

1. Check the account in Discord's official client and follow any security or
   password-reset prompt there.
2. Open Discord in the browser/profile you use, copy a fresh token **and its
   `web_identity` block** with the console helper in
   [Token setup](TOKEN_SETUP.md), and paste both into
   `/data/orbisRPC/config.json`. A token is tied to the browser/OS that minted
   it; using a Windows/Edge token with the default Mac/Chrome identity from a
   different IP is rejected with 4004. The daemon re-reads config every few
   seconds after a 4004 and does not keep identifying with the same rejected
   value.
3. Do not change browser or OS while using the same token, and do not log out
   of the browser you extracted the token from until the daemon has connected:
   logging out rotates/invalidates the session token.
4. GoldHEN 14+ users: make sure you launched the `.bin` payload, not the
   `.elf` (the ELF exits silently on newer GoldHEN).

A rotated token received in a READY event is saved to config. If the save
fails, the daemon keeps the latest accepted value in memory and retries later.
This cannot guarantee Discord will accept a user token or prevent account
security checks. A token has full account access; do not share it or the config.

The gateway IDENTIFY, WebSocket upgrade and `external-assets` REST call all
present the same full web-client fingerprint (`web_identity`: browser OS/version,
user agent, `Sec-CH-UA`, locale/timezone, `X-Super-Properties`,
`capabilities`, launch ID, `client_heartbeat_session_id`, installation ID).
With no `web_identity` in config it falls back to the legacy Mac Chrome
identity. The hop also uses the current web client's OP 40 QoS heartbeat and
OP 41 time-spent message so the session matches the browser that minted the
token. The activity also sends `"platform":"ps4"` so Discord renders the
"Playing on PlayStation" header.

## TLS verification fails

Check the PS4 date and time and the daemon log. A wrong clock can make valid
certificates appear expired or not yet valid. The daemon tries NTP and the HTTP
`Date` header to correct the clock automatically; if both are blocked, restore
the date in PS4 Settings and retry. If the log reports a DNS or connection
failure instead, check the console's network and DNS configuration.

## The game name is a title ID

Names are resolved from config overrides, the local cache, then remote title
services (retro indexes, pkg-zone for homebrew, Sony TMDB for retail, and the
community `custom.json` list). A blocked or unavailable service can leave a new
title unresolved. The daemon logs `UNRESOLVED` and retries every 5 minutes
rather than freezing the raw ID forever. Add a verified name with
`python3 scripts/add_custom_title.py`; see the [contributor guide](../README.md#contributing-and-credits).
Some homebrew apps do not expose the same title metadata as retail games and
still need console-specific investigation.

If names are blocked by DNS, configure nanoDNS (or another DNS) so Sony's title
hosts resolve. If nanoDNS is not installed, create `/data/nanodns/nanodns.ini`
manually and add the relevant hostnames under `[exceptions]`; this is optional
for names (art only) but required for TMDB names/art on some networks. A
`DNS` of `127.0.0.1` without a local DNS server breaks all internet access.

## Name appears, but cover art does not

Artwork may be absent from the metadata source, its URL may no longer work, or
the PS4 may not be able to reach the host. Check the log for `art:` lookup
errors and test the network path. If using nanoDNS, add
`tmdb.np.dl.playstation.net` to its `[exceptions]` list. The daemon waits for a
cover resolve to settle before complaining (failed external-assets URLs back
off for 5 minutes), so a slow network does not immediately produce a warning.
The title can still be shown without artwork. Some custom packages/new titles
are not in any metadata index; `config/custom.json` covers community entries.

## Firmware 14.00 / 14.02 / 14.04

The payload is built against the ps4-payload-sdk with offsets through 14.04
(13.50, 13.52, 14.00, 14.02, 14.04). GoldHEN 14+ must launch `orbisRPC.bin`;
the plain ELF can exit silently there. On 14.02 the daemon should create
`/data/orbisRPC` itself; if it does not appear, confirm you are running the
1.2-beta `.bin` (not a stale copy) and check `/data/orbisRPC/log.txt`. If the
log says `FATAL: cannot create /data/orbisRPC`, create `/data/orbisRPC` (mode
0777) manually over FTP and relaunch. Hardware testing is still primarily on
9.00-13.52, so please report 14.02/14.04 results with a redacted log.

## Timer / presence resets or disappears

- Going to Settings/Home and back keeps the running game's elapsed timer; the
  session is restored from `session.json` across restarts (10 minute window)
  and playtime is appended to `playtime.log`.
- Presence re-posts every `presence_reconcile_s` seconds (default 900) so a
  desynced tile heals; reconnect attempts self-heal without exiting.
- If the timer resets unexpectedly, check that the PS4 clock is correct and
  that `playtime.log`/`session.json` in `/data/orbisRPC/` are writable.

## Report a bug

Include the PS4 firmware, GoldHEN version, orbisRPC build, the exact step or
symptom, and relevant redacted log lines. Do not attach `config.json`, tokens,
webhook URLs, or account-identifying data. See the
[GitHub issue tracker](https://github.com/SirHumza/orbisRPC/issues).
