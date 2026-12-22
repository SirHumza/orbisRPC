# COOKED Audit — Claims Register

> Audit pass 2026-12-21, claims verified by reading; line numbers are pre-remake (commit `88cae76` + tokenfix worktree edits).
> Status column/legend: **FIXED** / **OPEN** / **DROPPED-IN-REMAKE** — to be updated as work lands.
> Every entry below is **OPEN** unless explicitly marked **FIXED**.

## Status after the `cooked` pass (updated 2026-12-22)

**Corrected root cause of the 4004 / logout loop.** The earlier "bit 8
(`AUTH_TOKEN_REFRESH`) causes Discord to kill the desktop token" theory was
wrong: live tests kept dying with capabilities `16125` too. The user token is
*mutable*: the official desktop client advertises capabilities `1734653` on
gateway v9, and when READY carries a replacement `auth_token` it persists and
uses it (plus the wrapped `qos_token`). Ignoring READY rotation leaves a dead
token in config -> 4003 -> 4004. See `docs/research/discord-gateway-spec.md`
(issue #56) and commit `890b21d`.

Fixed in code + pinned by host tests (`make -C tests test`, `make -C tests asan`,
`ORBISRPC_STRICT_SECRETS=1 python3 tests/e2e_consumer.py`):

- **Gateway credentials (890b21d)**: IDENTIFY on gateway v9 with capabilities
  `1734653`, Appendix E properties (`0.0.421` / build `663810` /
  `unfocused` / `COLD_START` / persisted `installation_id` /
  `client_launch_id`), full `client_state`, `presence {status:"online",
  since:0, activities:[], afk:false}`, `compress:false`. `ws_env` captures
  depth-2 `auth_token` AND `qos_token` across arbitrary chunk splits;
  `discord_connect` drains the rest of READY (answering pings/heartbeats)
  before returning; `daemon.c` persists rotated `auth_token` to config.json
  (lineage-checked, retried; also persisted when a later connect step fails)
  and `qos_token` (wrapped QosToken protobuf) + `installation_id` to
  `gateway.json` (`gwstate.c`), bound to the token hash it was issued for.
  4004 parks until the configured token changes.
- **Art/cover**: external-assets POST failures omit the cover instead of
  emitting a dangling asset key; 8-slot `url -> mp:` cache; JSON-escaped
  URLs; HTTP status logged; platform `"ps4"` header; REST moved to `/api/v9`
  with the same desktop fingerprint (X-Super-Properties, Electron UA,
  `X-Installation-ID`).
- **Presence**: default details `Playing %name%`; `template.c` expands
  `%name%`, `%cusacode%`, `%titleid%`, `%firmware%`, `%fwversion%`,
  `%version%`, `%platform%` (single pass, unknown literal); settings/browser
  hold branch fixed; empty `timestamps` no longer emitted; seconds/ms epoch
  handled.
- **Detection/naming**: one shared `resolve_name_chain()` (games_cache ->
  config -> retro/pkgzone/TMDB -> custom.json); gamecache write no longer
  gated on the previous title's status; future `at` rejected; serialize
  budget doubled for escaping; custom.json cached on disk 24 h; retro
  extraction bounded to one entry (no cross-entry borrowing).
- **Lock**: `procwalk.c/.h` deleted; lock is atomic create + heartbeat mtime
  (60 s stale, 5 s rewrite, refreshed from the 1 s sleep loop); release only
  removes a lock that still names this pid; pure `lock_is_stale()` tested.
- **Robustness**: `pkgzone` `&nbsp;` bounds; `jsonstr` surrogate pairs and
  lone surrogates; log rotates at 512 KB keeping `.old`; `supervise` arms the
  jump buffer before installing handlers and stores sigaction state outside
  locals; `fw` packed fallback decodes a 32-bit field; `discord_set_presence`
  dead wrapper removed; daemon dead sleep branch removed; clean-exit
  `health_mark_clean()` called on the normal shutdown path.
- **Issues**: #37 submissions folded into `config/custom.json` (41 entries);
  #49 non-trophy app ids included; #55/#56 gateway credential flow above (#56
  spec doc still lives on `origin/research/discord-gateway-spec`).
- **Tests**: tracked ELF binaries removed; `tests/Makefile` / `build_sdk.sh`
  source lists updated; e2e gates updated for caps 1734653 / v9 / rotation
  persistence / qos echo / installation id / REST v9.

- **Dead-module removal**: `appdb.c/.h` and `sfo.c/.h` deleted (zero daemon callers); `build_sdk.sh` and `tests/Makefile` no longer compile or link SQLite; `detect.c` header documents the real BigApp + name-chain behaviour; duplicate `remember_titleid` calls removed; `pkgzone.c` HARC/ELUA comment aligned with code.
- **Gateway loop hardening (follow-up batch)**: `discord_close_code_rc()`
  classifies closes (4004 park, 4008 >=60 s backoff, 4010-4014 permanent
  stop with daemon exit 1 via `gw_fatal`, others reconnect); presence
  returns 0 sent / 1 queued (latest-wins, flushed from `discord_tick`) / -1
  error, callers treat `>= 0` as accepted and retry a failed clear;
  `config_lock.h` uses bounded `F_SETLK` polling (~2 s) instead of blocking
  `F_SETLKW`; `timesync.c` uses numeric NTP endpoints (no `getaddrinfo`)
  with 2 s socket timeouts; `jsonlite.c` combines surrogate pairs and rejects
  malformed number tokens; `detect.c` name chain is config -> cache ->
  index/custom in both resolvers; `custom.c`/`retro.c` HTTP/2 check compares
  the right length; `ws.c` closes with 1000 and clears `rotated_qos`; stale
  `discord.h`/`discord.c`/`ws.h` comments corrected. Tests:
  `test_close_code_classification`, coalescing latest-wins, jsonlite
  surrogate/number cases.

Still open:

- Live verification of #55/#56 (no 4004 after rotation, REST 200,
  external-assets 200, presence + cover + "Playing on PlayStation") is
  **blocked**: the token in `/data/orbisRPC/config.json` is dead and the
  remaining valid session token must not be used without user approval.
  New ELF (build Dec 22 2026, `890b21d` + follow-ups) is built, not deployed.
- Phase 1/2 aggressive cuts beyond procwalk/dead wrappers (ws_skip,
  updater transport split, support-module folding, LOC ~8k -> ~4k) are not
  done; see `docs/SIMPLIFY_PLAN.md`.
- Entries below are the original audit register (line numbers pre-remake);
  several were fixed in `f92c571`/`890b21d` as listed above — trust the
  status blocks and current code over stale line references.

## 1. Discord gateway / token / WebSocket

- `orbisrpc/discord.c:211`, `orbisrpc/jsonlite.c:316` — IDENTIFY can silently ship without `"token"` (`jl_obj_set` returns early on `!val`; `send_identify` only checks `!root`), yielding gateway close 4004. — **OPEN**
- `orbisrpc/ws.c:538` — Token rotation is scanned only when `message_len >= cap` (2048); smaller READY takes the plain-copy branch, so `ws_env` / `ws_capture_token` never run. — **OPEN**
- `orbisrpc/ws.c:408`, `orbisrpc/ws.c:644`, `orbisrpc/auth_rotation.h:36` — READY is returned before the 12 MB drain reaches `auth_token`; a 4004/close in between runs `ws_close` → `memset(rotated_token)`, the rejected token is never retried, permanent dead-token stall. — **OPEN**
- `orbisrpc/ws_env.c:42` vs `:98` vs `orbisrpc/discord.c:76` — Three hand-rolled JSON lexers with three depth conventions; only `d.auth_token` (depth 2) is capturable. — **OPEN**
- `orbisrpc/ws_env.c:128` — 1-byte out-of-bounds write in the escape path (`out[o++] = ...` twice under a single `o + 1 < out_cap` guard, then `out[o] = 0`). — **OPEN**
- `orbisrpc/ws.c:463` — Oversized fragmented frames are rejected with `-2` before `ws_frag_feed`; the discarding arm in `orbisrpc/ws_frag.c:30-33` is dead; two overlapping discard machines. — **OPEN**
- `orbisrpc/ws.h:22`, `orbisrpc/ws.h:12` — `WS_RBUF_MAX` (32 MB) is unreachable; max buffered frame is 65546 B so rbuf caps at 128 KB; comment claiming rbuf stays at MIN is false (`WS_RBUF_MIN == WS_BODY_MAX == 65536`). — **FIXED**
- `orbisrpc/discord.c:157` — `nr == -3` is retried with a bare `continue` skipping the deadline and `usleep` → busy-spin; the "no READY after identify (timeout)" path can never fire. — **OPEN**
- `orbisrpc/discord.c:351-397` vs `orbisrpc/discord.c:775-833` — Auth frame loop duplicates `discord_tick`; connect ignores op7/op9, tick handles them; close payloads differ. — **OPEN**
- `orbisrpc/discord.c:184` — `make_uuid` ignores short reads; a 0-byte urandom read yields an all-zero UUID for both `client_launch_id` and `launch_signature`. — **OPEN**
- `orbisrpc/discord.c:555-561` — `started_epoch >= 1e11` emits `"timestamps":{}` (empty object). — **OPEN**
- `orbisrpc/discord.h:32-33` vs `orbisrpc/discord.c:628-659` — Header promises `large_image = "<base><lower titleId>.png"`; code requires `application_id` and sends only `mp:` or a bare asset key. — **FIXED**
- `orbisrpc/discord.c:216-218` — Comment claims capability 1734653 includes AUTH_TOKEN_REFRESH "consumed by auth-rotation path", but nothing re-IDENTIFYs with a rotated token. — **OPEN**
- `orbisrpc/ws_skip.c:19`, `orbisrpc/ws.h:58` — 33 lines plus two contradictory doc blocks for `skip_left`; the sole production call passes 0. — **OPEN**
- `orbisrpc/ws.c:292`, `orbisrpc/discord.c:766` — `ws.c` now sends CLOSE code 1000 instead of an empty payload (1005). A >16 KB presence is still refused by `ws_send_text` → -1; title/URL fields are capped far below that, so it is theoretical. — **PARTIAL**
- `orbisrpc/discord.c:263-273` — Heartbeat op1 `d` is an object `{"seq":N,"qos":{...}}`; gateway expects `seq` as integer or null. — **OPEN**
- `orbisrpc/discord.c:252` — IDENTIFY presence sends `"status":"unknown"`, not a Discord status (online/idle/dnd/offline); op3 builders send `"online"`. — **OPEN**
- `orbisrpc/discord.c:257-258` — `qos_token` injected into IDENTIFY and persisted plaintext in config (`orbisrpc/daemon.c:213`); 76 refs across 9 files. — **OPEN**
- `orbisrpc/discord.c:364`, `orbisrpc/discord.c:791` — Only close 4004 is fatal; 4001/4003/4005/4010-4014 return -1 so the daemon hot-loops re-IDENTIFY. — **FIXED**
- **ROOT CAUSE (CORRECTED 2026-12-22) — `orbisrpc/discord.c`** — the user token is mutable. Official desktop IDENTIFY uses capabilities `1734653` on gateway v9; READY may return a replacement `auth_token` and a `qos_token`, and the client must persist the replacement and echo wrapped QoS. The earlier `16125`/bit-8-off theory was disproven by live tests. Fixed in `890b21d` (caps 1734653, v9, READY drain, rotation persistence, qos wrap/echo). — **FIXED** (host-tested; live verification pending)

## 2. Presence / art

- `orbisrpc/discord.c:649-658` — Game-art fallback emits a guaranteed-dangling key when `art_resolve_mp` fails (`large_image = "cusa11995"`). — **OPEN**
- `orbisrpc/discord.c:571-574` vs `orbisrpc/discord.c:650-657` — Comment "dangling keys drop the whole activity" is contradicted by code; the idle branch instead sends no assets. — **OPEN**
- `tests/test_utils.c:1049-1050` — Bug enshrined in CI (asserts `large_image == "cusa11995"` with token `""`). — **OPEN**
- `orbisrpc/art.c:72-73`, `:210-214`, `:225-226` — "Cached per boot" is a single last-URL slot; the daemon alternates large/small URLs so each evicts the other → 2 POSTs per update, zero hits. — **OPEN**
- `orbisrpc/art.c:172`, `:181-182`, `:217-220` — HTTP failures undiagnosable / no backoff; `st != 200` hard-fails; `bl == 0` returns -1 with no log. — **OPEN**
- `orbisrpc/art.c:118` — JSON body `snprintf` without escaping; a quote/backslash in the URL yields 400 and silent no-art. — **OPEN**
- `orbisrpc/discord.c:446-451` — `discord_set_presence` has zero call sites (dead duplicate builder). — **OPEN**
- `orbisrpc/discord.c:536-537` — Dead media branch (`detect_media_type` returns only 0 or 3). — **OPEN**
- `orbisrpc/discord.c:551-554` — Stale comment says `details` mirrors `name`; code sends the `details` param. — **OPEN**
- `orbisrpc/discord.c:564-569` — Dead diagnostic `warn` (requires `application_id` empty AND `art_base_url`/`art_url` empty; defaults are non-empty). — **OPEN**
- `orbisrpc/discord.c:468-476` — Rate-limit coalescing returns 0; caller logs "presence: X" and marks posted though nothing was sent; a single pending slot discards intermediate states. — **FIXED**

## 3. Daemon / support modules

- `orbisrpc/daemon.c:456` — LAN kill switch is comment only; zero `bind`/`listen`/`accept` in repo. — **OPEN**
- `orbisrpc/daemon.c:414-415` — Re-injecting a payload cannot replace the running one (lock held → stand down → return 0 reported as success). — **OPEN**
- `orbisrpc/daemon.h:6-8` — Contract "returns 2 on 4004" is false; no `return 2` exists; 4004 is swallowed at `orbisrpc/daemon.c:583-588` into a silent constant 12 s `sleep_stop` → `continue` loop forever. — **OPEN**
- `orbisrpc/daemon.c:854-857` — Comment says settings poll skips game decision, but the `if/else` chain falls through to `else if(name[0])`; the 15-min reconcile sets `need_post=1` so game presence overwrites "In Settings" every 15 min. — **OPEN**
- `orbisrpc/lock.c:76-89` — Stale reclaim TOCTOU (unconditional remove then reopen; two daemons can both reclaim). — **OPEN**
- `orbisrpc/lock.c:100-101` — `lock_release` removes by path with no pid check; can delete a successor's lock. — **OPEN**
- `orbisrpc/lock.c:32,34,35` — Failure polarity inverted: sysctl error returns 0 (dead, steal) but oversize table returns 1 (live, stand down forever). — **OPEN**
- `orbisrpc/lock.c:45`, `:99-108` — Fallback `procwalk_any_record_has_i32` scans every record for pid as any int32; a uid/size collision reads as live → silent exit 0; half of `procwalk.c` is dead production code. — **OPEN**
- `orbisrpc/daemon.c:374-381`, `:930`, `:944`, `:966`, `:986` — `pres_state_t` machine is write-only; gating is three unrelated booleans = 4 parallel state flags. — **OPEN**
- `orbisrpc/daemon.c:201-240`, `:242-298`, `:531-568` — Three near-identical copies of lock/load/compare/save rotation lineage (~160 lines) + duplicate `auth_rotation_matches` vs `auth_rotation_disk_action`. — **OPEN**
- `orbisrpc/daemon.c:987-988` — Dead condition `if(sleep_stop(...)) break; break;`. — **OPEN**
- `orbisrpc/config_lock.h:23` — `F_SETLKW` blocking with no timeout, entered from the 1 s gateway tick; an external holder freezes heartbeats indefinitely. — **FIXED**
- `orbisrpc/timesync.c:47-48` — 3 s `SO_RCVTIMEO`/`SO_SNDTIMEO` + unbounded `getaddrinfo` inside loop; header's "never stall heartbeats" is false. — **FIXED**
- `orbisrpc/health.c:108-112` — 125 lines of marker/counter machinery guard a 4-line no-op; `daemon_run` normal exit (`:1018-1027`) never calls `health_mark_clean()` (only `!enabled` at `:441`), so sub-60 s boots are counted as a crash next boot. — **OPEN**
- `orbisrpc/supervise.c:64-67`, `:82`, `:86-87` — `siglongjmp` out of SEGV/BUS/ILL/FPE handler leaves malloc/locks inconsistent then the hook does real I/O; `sigsetjmp` is only reached after `sigaction` is armed → early fault longjmps into uninitialized `s_jmp`. — **OPEN**

## 4. Title resolution

- `orbisrpc/detect.c:550` — Cache write is gated on the previous title's status (`detect_last_ok()` returns `s_rs_ok` written in `resolve_remember` at `:356`, called at `:564` after); first success after boot and post-miss resolves are never persisted. — **OPEN**
- `orbisrpc/custom.c:21-25` — Grace-window comment is false; `orbisrpc/detect.c:467-471` retries every source when `cached_ok == 0` and `resolve_remember(..., named=0)` at `:564` resets `s_rs_at` → an unresolvable id re-downloads `custom.json` (≤4 MB) every 1 Hz poll. — **OPEN**
- `orbisrpc/retro.c:111-114` — Cross-entry field borrowing (name/cover scan the whole window, not NUL'd at `have`); an entry missing name/cover inherits the next/stale entry's. — **OPEN**
- `orbisrpc/pkgzone.c:201-206` — 4-byte stack overwrite: `int blen` passed as `(size_t*)&blen` to `upd_parse_response`'s `size_t *out_len` (8-byte store). — **OPEN**
- `orbisrpc/tmdb_crypto.c:133-143` — 1-byte stack overflow: guard `n + 8 <= sizeof up` passes but `memcpy(up + 8, src + 7, n + 1)` writes `n + 9`; and when `n + 8 > 256` `src` stays `http://`. — **OPEN**
- `orbisrpc/retro.c:170-171` (+ `orbisrpc/custom.c:157-158`) — Dead HTTP/2 check: `strncmp(win, "HTTP/2 200", 11)` compares 11 bytes of a 10-char literal → never matches. — **FIXED**
- `orbisrpc/detect.c:478` vs `:487-490`, `:586` — `games_cache` is consulted before `cfg_title` though the comment says hand-edited overrides win; `detect_name_for_title` uses the opposite order. — **FIXED**
- `orbisrpc/detect.c:577-624` — Second divergent resolver (skips `gamecache_get`/`custom_resolve`, runs TMDB first even for retro ids). — **OPEN**
- `orbisrpc/appdb.c:1-147` + `orbisrpc/sfo.c:1-67` — Dead in daemon (zero callers in `orbisrpc/`, only tests); `orbisrpc/detect.c:14` still advertises the app.db tier; `orbisrpc/appdb.c:24` is a third copy of the valid-tid rule. — **FIXED** (modules deleted, `detect.c` header rewritten, SQLite dropped from the SDK build and host test link, tests removed)
- `orbisrpc/bigapp.c:36-41` — `app_id == -1` maps to `BIGAPP_NONE` (home) while other negatives map to `UNKNOWN`; a failed query is treated as game closed. — **OPEN**
- `orbisrpc/bigapp.c:7-15` vs `orbisrpc/pkgzone.c:20-46` — Two divergent homebrew predicates (`is_homebrew_id` accepts any id ≥4 chars incl. HARC/ELUA; `pkgzone_wants` demands 9 chars and rejects HARC/ELUA/ELUS/ELPM despite comment). — **OPEN**
- `orbisrpc/detect.c:54-56` — Unreachable code: `#ifndef ORBISRPC_SDK_PAYLOAD` nested inside `#ifdef ORBISRPC_SDK_PAYLOAD`; `orbisrpc/detect.c:451` `if(fg == 2)` is dead. — **OPEN**
- `orbisrpc/gamecache.c:86-87` (+ `:14`, `:146`, `:229`, `:70-71`) — Per-entry budget 720 B vs escaped worst case ~1300 B → serialize returns NULL, nothing written; `s_loaded_from_file` is a dead flag; a future `at` makes now-when negative so the row never expires. — **OPEN**
- `orbisrpc/tmdb.c:299-303` — Chained transports contradict the design note (22 s TLS then 10 s plain HTTP retry that the comment says is blocked). — **OPEN**
- `orbisrpc/jsonstr.c:29-37` — Surrogate pairs not combined → emoji/astral titles become invalid UTF-8; `orbisrpc/pkgzone.c:77` checks `i + 4 < len` before `strncmp(..., "&nbsp;", 6)` → reads `src[i+5]` when `i + 5 == len`. — **FIXED**

## 5. Config / JSON / TLS / updater / log

- `orbisrpc/cfg.c` — Discord token and `qos_token` stored plaintext in `config.json` (and written to disk); cfg save perms/fsync issues; plaintext token persisted. — **OPEN**
- `orbisrpc/jsonlite.c` — Number parsing/formatting bugs and Unicode handling bugs. — **OPEN**
- `orbisrpc/tls.c` — `tls_free()` fd leak. — **OPEN**
- `orbisrpc/updater.c`, `orbisrpc/updater_http.c`, `orbisrpc/updater_util.c` — Dead self-update code in daemon (only notify is used; docs claim signed self-updates). — **OPEN**
- `orbisrpc/log.c` — Log rotation unbounded (grows without cap). — **OPEN**
- `orbisrpc/fw.c` — `fw` fallback is dead. — **OPEN**
- Docs overclaim: `docs/CONFIG.md:55`, `docs/DAEMON.md:92`, `docs/PRODUCTION.md:25` — "Signed self-updates / boot rollback" (`orbisrpc/updater.h:1,10-12` is notify-only; `orbisrpc/daemon.c:477-492` only calls `updater_check_notify`; `tests/e2e_consumer.py:75` asserts rollback symbols absent; `docs/INSTALLER.md:72-73` says the daemon never replaces itself). — **OPEN**

## 6. Tests / CI / docs

- `tests/.objs/{auth_rotation,gateway_safety,installer_safety,ws_safety}` + `tests/test_icfg` — Compiled ELF x86-64 binaries committed (commit `2e71d9f`); `.gitignore` only ignores `tests/test_utils`. — **OPEN**
- `tests/e2e_consumer.py:93` — "art/disk-cache" gate passes only because `artwork_cache.json` survives as a comment saying the cache was removed. — **OPEN**
- `tests/e2e_consumer.py:95-98` — "signed updates, no unsigned fallback" matches "refus" in `updater.c`'s redirect-host refusal while `orbisrpc/updater.h:14` says "No signature is verified". — **OPEN**
- `docs/CONFIG.md:5-6` — "SET_ME token logs reminder and daemon waits" is false: `orbisrpc/daemon.c:464-471` returns 1, `orbisrpc/supervise.c:83-84` breaks, `orbisrpc/main.c:17` exits. — **OPEN**
- `docs/PRODUCTION.md:15-18` — Detection claims sandbox-mount scan + save/appdir/atime + eboot fast-switch; `docs/DAEMON.md:36-39` says BigApp+TitleId only; `tests/e2e_consumer.py:116-118` admits not implemented. — **OPEN**
- `docs/PRODUCTION.md:3-7`, `:77` — Stale "Verified ALL PASS Production" report for a different build/size; `docs/NATIVE_PROGRESS.md:118` "No console test was run"; `:125-132` gates open. — **OPEN**
- `docs/DAEMON.md:85`, `docs/PRODUCTION.md:23` — "7-day disk cache" is false (`orbisrpc/gamecache.h:28` is 30 days; art cache deleted). — **OPEN**
- `tests/Makefile:20-22` — Host suite omits `daemon.c`, `detect.c`, `lock.c`, `ws.c`, `tls.c`, `updater.c`, `main.c`; rotation persistence, 4004 wait, safe mode, and detection are never compiled in tests. — **OPEN**
- `tests/test_auth_rotation.c:10-11` — "Failed save leaves pending rotation eligible" calls the same pure function twice with identical args; no save/filesystem involved. — **OPEN**
- `tests/test_gateway_safety.c:468-478` — Pins `ws_env` capturing `auth_token` from a non-READY MESSAGE_CREATE; depth-1 READY token is never captured/tested; real `ws.c` feed path is stubbed (`tests/test_gateway_safety.c:49-77`, `tests/test_utils.c:43-47`). — **OPEN**
- `tests/test_utils.c:31-34`, `:757-773` — `detect_media_type` test stub; `art_post` compiles to return -1 on host (`orbisrpc/art.c:101-106`) so `art_resolve_mp == 0` is trivially true; SDK-mode REST/fingerprint code never runs. — **OPEN**
- `tests/e2e_consumer.py:85-94` — "contracts" gates are substring checks on source; linkage gate silently skips when ELF is absent (`:121-125`). — **OPEN**
- `.github/workflows/ci.yml:45-49`, `.github/workflows/release.yml:93`, `README.md:44` — "Firmware support 5.05-14.04" only greps `0x1350..0x1404`; `ci.yml` never builds the Setup PKG/installer; `release.yml:66` builds on tag with no tests after `curl|tar` toolchain and unchecksummed `.deb` unpack (`scripts/setup-pkgtool-openssl.sh:43-46`). — **OPEN**
- `docs/DAEMON.md:24-25` + `docs/NATIVE_PROGRESS.md:31-32`, `:122-123` — Claims "no browser-client fingerprint fields / no impersonation fields" while `orbisrpc/discord.c:212-244` hardcodes Electron UA, capabilities 1734653, `client_build_number 474029`, launch UUIDs; `orbisrpc/art.c:121-148` sends `X-Super-Properties`; `tests/test_gateway_safety.c:112-118` pins them. — **OPEN**

## Remake priorities

1. ~~Token capability bit~~ (superseded: official capabilities `1734653` are correct; the token is mutable and must be refreshed from READY).
2. **READY rotation capture** — capture `auth_token` and `qos_token` from READY, drain the body, persist before REST (done in `890b21d`).
3. **Art dangling key + cache** — never emit a dangling `large_image`; fix the one-slot cache (or drop art entirely) and update the test that pins `"cusa11995"`.
4. ~~`qos_token` removal~~ (superseded: wrap READY `qos_token` as QosToken and store it in `gateway.json`, never config.json).
5. **WS layer rewrite** — one parser, one frame/discard state machine, real bounds, no 1005 closes, correct heartbeat `seq` and status values.
6. **Dead modules removal** — delete `appdb.c`, `sfo.c`, `ws_skip.c`, `procwalk.c` fallback, `discord_set_presence`, dead branches and unreachable blocks.
7. **Lock / procwalk removal** — single-instance via a race-free lock with no procwalk scan, no inverted failure polarity, no path-only release.
8. **Title resolver collapse** — one resolver/order, fix cache write gating and `custom.json` re-download loop, fix stack overflows (`pkgzone.c`, `tmdb_crypto.c`).
9. **Tests / CI honesty** — remove committed ELF binaries, compile daemon/detect/lock/ws/tls/updater in the host suite, replace substring gates with behavioural checks, fix firmware matrix claim.
10. **Docs sync** — align `CONFIG.md`, `DAEMON.md`, `PRODUCTION.md`, `NATIVE_PROGRESS.md`, `README.md` with actual behaviour (updates notify-only, no 7-day cache, real detection scope, no "ALL PASS" claims).
