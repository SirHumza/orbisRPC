# OrbisRPC aggressive simplification + Discord token fix plan

Status: 2026-12-21. Measured from `orbisrpc/*.c` (8,053 LOC) and `orbisrpc/*.h`
excluding generated `icon_embedded.h` (9,087) and `ca_bundle_pem.h` (546).
Tests: 2,993 LOC across 6 files.

## 0. Brutal diagnosis

The daemon does four things: poll the foreground title, resolve a name/cover,
send one Discord gateway presence, keep state on disk. That is a ~2,000-line
program. It is currently 8,053 lines of C because every layer is hand-rolled
and every failure grew a second state machine.

Where the complexity lives (and why bugs keep landing there):

| Area | LOC | Problem |
| --- | --- | --- |
| `ws.c` + `ws_env.c` + `ws_frame.c` + `ws_frag.c` + `ws_skip.c` + headers | 1,250 | Hand-rolled WebSocket + streaming JSON envelope/token scraper. Token rotation capture lives here. |
| `daemon.c` | 1,028 | Two loops' worth of state: rotation lineage, pending QoS token, rejected-hash, safe mode, health, notifier, art, 4004 wait. |
| `discord.c` | 835 | Duplicate presence builders (`discord_set_presence` and `_ex`), QoS plumbing, art fallback that emits a non-existent asset key. |
| `detect.c` | 623 | Multiple probes and legacy paths for one foreground query. |
| Parallel title resolvers (`retro.c` 248, `custom.c` 219, `pkgzone.c` 231, `tmdb.c` 320, `tmdb_crypto.c` 150, `appdb.c` 147, `gamecache.c` 229) | 1,544 | Four separate fetch/parse/cache stacks for "what is this title called". |
| `updater*.c` | 434 | Daemon self-update, skipped in safe mode, duplicates the installer. |
| `procwalk.c` + `lock.c` | 213 | Process-table walker for lock liveness, sensitive to firmware offsets. |
| `health.c` + `supervise.c` + `timesync.c` + `notify.c` | 522 | Four support daemons around one loop. |
| `qos_token` | 109 references in 12 files | Dead state: empty on console, bound to old token, adds a second credential lineage to every connect/READY/save path. |

### What actually killed the token (corrected 2026-12-22)

Earlier attempts assumed the capabilities bitfield (`16125` vs `1734653`,
bit 8 `AUTH_TOKEN_REFRESH`) was the cause. Live testing disproved that: tokens
died with `16125` too.

Authoritative research (`docs/research/discord-gateway-spec.md`, issue #56)
shows the user token is **mutable**:

- The official desktop client IDENTIFYs on gateway `v=9` with capabilities
  `1734653` and the full Appendix E properties / `client_state` / `presence`.
- READY may return a replacement `auth_token`; the client must persist it and
  use it for the next IDENTIFY and REST calls. Our old code ignored it, so the
  old token stayed in config and died -> `4003` then `4004`.
- READY also returns `qos_token` (base64 `DerivedQosData`). IDENTIFY must echo
  it wrapped as `QosToken{client_provided:{is_active}, derived}` and bound to
  the token it was issued for.
- A 12 MB READY streams for seconds; the old code returned on the envelope
  before `auth_token` arrived, then closed and discarded the capture.

This is implemented in `890b21d` (drain READY, capture/persist rotation and
QoS, gateway v9, official IDENTIFY). Live token survival on a console IP is
still the remaining gate.

## Phase 0 — Token truth (done in `890b21d`)

Implemented:
- Gateway v9, capabilities `1734653`, Appendix E properties with persisted
  `installation_id` and per-launch `client_launch_id`, full `client_state`.
- Streamed capture of depth-2 `auth_token` + `qos_token` in `ws_env.c` /
  `ws.c`; READY drain (with ping/heartbeat replies) before returning.
- `gwstate.c`: `/data/orbisRPC/gateway.json` holds `installation_id`,
  `qos_token` and the FNV-1a `token_hash` it is bound to (atomic save);
  rotation goes to `config.json` lineage-checked and is persisted even when
  a later connect step fails.
- REST (`art.c`) on `/api/v9` with the same super-properties/UA and
  `X-Installation-ID`.

Remaining:
- Live acceptance gate: a fresh token survives 3 reconnect cycles and a
  daemon restart, or we drop user-token auth in favour of a supported path.

## Phase 1 — Delete (target -2,500 LOC, no feature loss)

1. ~~Remove `qos_token` everywhere~~ — **superseded**: `qos_token` now lives
   only in `gateway.json` (never config.json) and is small (gwstate.c).
2. **Remove `procwalk.c/.h`** (111 + 82) — lock liveness becomes PID +
   heartbeat mtime (`touch` each tick, stale after 60 s). No firmware-specific
   process walk.
3. **Remove daemon self-update** (`updater.c` 315, `updater_http.c` 94,
   `updater_util.c` 25). Keep one small `http.c` response parser (~60 LOC)
   shared by art and TMDB. Installer owns updates. -350.
4. **Collapse title resolution to one chain** — appdb (SQLite) -> games_cache
   -> TMDB (HTTPS) -> optional single overrides JSON. Delete `retro.c`,
   `custom.c`, `pkgzone.c` (698) and the legacy `tmdb_crypto.c` path (150)
   unless a live test proves it is still required. -800.
5. **Fold support modules** — `supervise.c` (96) and `health.c` (125) into
   `daemon.c` boot/exit; `timesync.c` (138) into a 30-line NTP helper. -300.
6. **Rewrite the WS layer as one file** — `ws.c` owns connect, frame header,
   control frames, payload read, close. Delete `ws_env.c`, `ws_frame.c`,
   `ws_frag.c`, `ws_skip.c` as separate machines. One 80-line streaming
   scanner handles envelope + depth 1/2 token capture. Target 1,250 -> 550.

## Phase 2 — Merge the core (target -1,500 LOC)

- `daemon.c` 1,028 -> ~450: one explicit state enum
  (`BOOT/CONNECTING/READY/REJECTED_4004/WAITING_FOR_TOKEN_CHANGE`), one loop,
  one token persistence function. Delete rotation-lineage and pending-token
  machinery (`auth_rotation.h`).
- `discord.c` 835 -> ~450: one presence builder, one IDENTIFY builder, one
  activity builder. Art: never send a non-uploaded asset key; cache
  `url -> mp:` in `games_cache.json`; on POST failure omit `assets` and log
  HTTP status.
- `detect.c` 623 -> ~300: one `detect_foreground()` call.
- `cfg.c` 337 -> ~200: strict reader/writer, atomic save, no duplicate-key
  repair paths; inline `jsonstr.c` (66).
- Keep `jsonlite.c` (330) and `tls.c` (252); they are bounded and tested.

Net target: **~3,800-4,200 LOC of C** (from 8,053), tests smaller but with
golden protocol fixtures.

## Phase 3 — Bugs to zero (protocol hardening)

- Golden fixtures committed: exact IDENTIFY JSON (token redacted), a real
  ~3.3 MB READY (redacted) replayed at every chunk boundary, external-assets
  200/401/429/chunked responses, WS control frames and close codes.
- Fuzz the WS frame parser and streaming scanner on host; run ASAN/UBSAN on
  every test.
- No silent fallbacks: every dropped feature logs a reason + status; presence
  never references an unknown asset key; 4004 writes `rejected_hash` and
  stops until the config token changes; rotated token is atomically saved
  before the next reconnect.
- CI gates: LOC budget (fail if `orbisrpc/*.c` > 4,500), IDENTIFY golden diff
  against the XeCord shape, READY rotation fixture, art-fallback test, and a
  manual token-survival script (3 reconnects + restart) as the release gate.

## Order

1. Phase 0 (blocking; needs one fresh token from the user, supplied locally).
2. Phase 1 deletes, one commit each, tests green after each.
3. Phase 2 merges.
4. Phase 3 hardening + CI budgets.
