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

### What actually killed the token on 2026-12-21

Observed with a fresh Vesktop token and XeCord-identical IDENTIFY
(capabilities 1734653, Electron UA, full properties):

- 18:46:29 UTC — IDENTIFY accepted, READY, gateway alive 12 min, presence
  confirmed (`Minecraft`, `platform: "ps4"`, `details: "Playing on PlayStation 4"`).
- 18:51 UTC — same token on REST (`/users/@me`, `external-assets`) -> HTTP 401
  while the existing WS was still up.
- 18:58 UTC — restart, same token -> close 4004. Same 4004 from the Mac.
- No `Discord token rotation saved` was ever logged, although the IDENTIFY now
  advertises `AUTH_TOKEN_REFRESH` (bit 8 of 1734653).

So the fingerprint fix did not prevent invalidation. Three candidate causes,
in order of likelihood, each testable with one fresh token:

1. **Same session token used concurrently from two IPs.** Vesktop (Mac) and
   orbisRPC (PS4) both hold the token. Vesktop's leveldb still contains the
   same token; if Vesktop was logged out too, Discord revoked the session.
   This also explains stef's "auto logs me out after 5 seconds" and matches
   Discord's cross-IP session revocation behaviour.
2. **Discord rotated the token in READY and orbisRPC missed it.** The
   streaming scraper only accepts `auth_token` at JSON depth 2 and only when
   the envelope already knows `t == "READY"`. A rotated token at depth 1, or a
   capture/persist bug, leaves the old token in `config.json` and dead on the
   next connect.
3. **Discord anti-abuse flag on the unofficial client.** If a single clean
   session (Vesktop closed) still dies after reconnect, this is it and no
   fingerprint tuning fixes it.

## Phase 0 — Token truth (blocking, before any refactor)

1. Instrument, never guess:
   - Log READY shape without secrets: which of `d`'s top-level keys exist,
     whether `auth_token`/`qos_token` appeared at depth 1 or 2, captured token
     length + sha256 prefix, and whether `persist_rotated_token` wrote it.
   - Log the exact IDENTIFY JSON with the token redacted (one line).
   - Log every REST call's HTTP status (art.c already does; extend to
     TMDB/notify).
   - Make `gateway.json` actually update on connect (it still shows Dec 19
     state after a successful connect).
2. Controlled experiments with one fresh token supplied locally (never chat):
   - **Exp A** — Vesktop/desktop Discord fully closed, PS4 connects, then
     daemon restart after 2 min. Token survives re-IDENTIFY => concurrent
     session/IP was the killer. Fix: dedicated PS4 session token (not the
     live desktop token) and document "close desktop client"; or capture a
     rotated token on first READY and use it from then on.
   - **Exp B** — if READY contains `auth_token`, confirm it is persisted to
     `config.json` (hash changes, log line appears) and used on reconnect.
     Fix `ws_env` depth handling + chunk splitting; pin with a real redacted
     READY fixture at every byte boundary.
   - **Exp C** — clean single session still gets 4004 after rotation is
     handled => user-token gateway on PS4 is not survivable. Stop tuning
     fingerprints. Switch to a supported path: Discord's official PSN
     integration for the native "Playing on PlayStation" header, or a PC
     companion. Remove the token from config entirely.

Acceptance gate for Phase 0: a fresh token survives 3 consecutive
disconnect/reconnect cycles and at least one daemon restart with rotation
persisted and logged, or the project officially drops user-token auth.

## Phase 1 — Delete (target -2,500 LOC, no feature loss)

1. **Remove `qos_token` everywhere** — cfg, discord, ws_env, ws, daemon,
   tests. 109 references, ~250 LOC, one whole credential lineage gone.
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
