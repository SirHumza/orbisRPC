#!/usr/bin/env python3
"""e2e_consumer.py - host verification of the consumer flow for the SDK line.
Checks source contracts + runs the compiled unit tests + gates the payload
linkage (daemon-world libs only). Exit nonzero on any failure.
Honest about what is host-verified (logic/contracts) vs hardware-only
(presence display, loaders, Rest Mode)."""
import os
import json
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
fails = []


def check(name, cond, note=""):
    print(("PASS " if cond else "FAIL ") + name + (" - " + note if note else ""))
    if not cond:
        fails.append(name)


def src(p):
    with open(os.path.join(ROOT, p), encoding="utf-8", errors="replace") as f:
        return f.read()


# 1. unit tests build + pass (covers json, sfo, tmdb, updater, art, health…)
r = subprocess.run(["make", "-C", os.path.join(ROOT, "tests"), "clean"],
                   capture_output=True)
r = subprocess.run(["make", "-C", os.path.join(ROOT, "tests"), "test"],
                   capture_output=True, text=True, errors="replace")
check("host/unit-tests", r.returncode == 0 and "utility tests passed" in r.stdout + r.stderr)
# 2. config template ships no real token, sane defaults, art pack default
cfg = src("config/config.json")
check("install/template-has-no-token", "SET_ME" in cfg)
check("install/art-pack-default", "orbisrpc-host" in cfg)
check("install/update-keys", "auto_update_install" in cfg and "cover_url_template" in cfg and "auto_update_install" in src("installer/carrykeys.h"))
for _rel in ("config/config.json", "installer/assets/config.json"):
    _c = json.loads(open(os.path.join(ROOT, _rel)).read())
    check("install/carry-join-button:" + _rel, _c.get("join_button") is True)
# 2b. no Discord-session-shaped token anywhere the PKG or repo ships.
# Fatal when ORBISRPC_STRICT_SECRETS=1 (CI); a local working copy may hold
# a dev token and gets a warning instead.
tok_re = re.compile(rb"MT[A-Za-z0-9_-]{20,}\.[A-Za-z0-9_-]{5,}\.[A-Za-z0-9_-]{20,}")
leaks = []
for rel in ("installer/installer.c", "installer/config.json",
            "installer/assets/config.json", "config/config.json"):
    try:
        with open(os.path.join(ROOT, rel), "rb") as fh:
            if tok_re.search(fh.read()):
                leaks.append(rel)
    except OSError:
        pass
if leaks:
    _msg = "token-shaped string in " + ", ".join(leaks)
    if os.environ.get("ORBISRPC_STRICT_SECRETS") == "1":
        check("secrets/no-token-in-installer", False, _msg)
    else:
        print("WARN secrets/no-token-in-installer (set ORBISRPC_STRICT_SECRETS=1 "
              "to fail) - " + _msg)
else:
    check("secrets/no-token-in-installer", True)
# 3. single-instance lock with heartbeat staleness (no process-table walk)
lock = src("orbisrpc/lock.c")
check("runtime/single-lock", "lock_acquire" in src("orbisrpc/daemon.c"))
check("runtime/lock-heartbeat", "lock_heartbeat" in lock and "lock_heartbeat" in src("orbisrpc/daemon.c") and "LOCK_STALE_S" in src("orbisrpc/lock.h"))
check("runtime/no-procwalk", not os.path.exists(os.path.join(ROOT, "orbisrpc", "procwalk.c")))
# 4. session: persistence file, resume window, integer ms, since null
d = src("orbisrpc/daemon.c")
check("session/persisted", "session.json" in d)
check("session/resume-window", "SESSION_RESUMED" in d)
check("session/ledger", "playtime.log" in d)
disc = src("orbisrpc/discord.c")
check("discord/ms-integer", "jl_new_int" in disc and "1000LL" in disc)
check("discord/since-null", "jl_new_null" in disc)
check("discord/media-types", "detect_media_type" in disc)
# 5. crash recovery wired
check("health/boot-marker", "health_boot_note_crash" in d)
check("health/safe-mode-gates-updater", "safe_mode" in d)
check("health/no-rollback-path", "health_verify_or_rollback" not in d and "health_rollback" not in d and "stage_activate" not in d)
# 6. time correction
check("clock/sntp", "time_sync" in d and "time_fixed" in d)
check("clock/monotonic-deadlines", "orbis_mono_s" in src("orbisrpc/ws.c"))
# 7. art: mp: proxy path, no raw URLs, pack default
check("art/mp-proxy", "art_resolve_mp" in disc)
check("art/no-raw-urls", "mp:" in src("orbisrpc/art.c"))
check("art/live-tmdb", "https_get_tmdb" in src("orbisrpc/tmdb.c"))
check("art/no-baked-table", "art_table" not in src("orbisrpc/tmdb.c").lower())
check("art/no-plain-http-tmdb-fallback", "http_get" not in src("orbisrpc/tmdb.c") and "TMDB_PORT" not in src("orbisrpc/tmdb.c"))
# 8. home + rest handling
check("home/presence", "presence: home" in d)
check("shutdown/signals", "daemon_on_signal" in d and "lock_release" in d)
check("shutdown/clean-exit-marker", "health_mark_clean" in d)
check("reconnect/jitter-attempts", "reconnect_delay" in d and "attempt %d" in d)
check("reconnect/never-exits", "600" in d and "quiet persistence" in d)
check("metrics/hourly", "HEALTH:" in d)
check("queue/failed-post-retries", "will retry" in d)
check("state/explicit", "pres_set" in d and "STATE: presence" in d)
check("art/mp-cache", "ART_CACHE_SLOTS" in src("orbisrpc/art.c"))
check("cfg/schema-save-checked", "cfg_save" in d and "unwritable" in d)
# 9. verified self-update: check-only mode retained + digest/ELF/allowlist
upd = src("orbisrpc/updater.c")
updu = src("orbisrpc/updater_util.c")
check("update/check-notify-mode", "updater_check_notify" in upd and "auto_update_install" in d)
check("update/verified-install", "updater_check_install" in upd and "updater_verify_elf" in updu and "updater_pick_elf_asset" in updu and "mbedtls_sha256" in updu)
check("update/digest-from-release", "sha256:" in updu and "digest" in updu)
check("update/redirect-host-refused", "refus" in upd.lower() and "upd_host_allowed" in upd and "release-assets.githubusercontent.com" in upd)
check("update/backup-and-atomic", ".bak-" in upd and "orbis_fsync_path" in upd and "rename(" in upd)
check("update/safe-mode-skip", "!safe_mode" in d and "auto_update_install" in src("orbisrpc/cfg.h"))
check("update/no-retry-loop", "UPD_TRIED_PATH" in upd and "upd_recently_tried" in upd)
check("update/restart-path", "execv" in src("orbisrpc/main.c") and "return 2;" in d)
check("update/no-ps4-fileno", "fileno(" not in upd and "fileno(" not in src("orbisrpc/status.c") and "fileno(" not in src("orbisrpc/stats.c"))
# 9b. presence defaults, templates, token-rotation safety
check("presence/official-psn-shape", 'presence_details_game[0] = 0' in src("orbisrpc/cfg.c") and 'show_firmware = 0' in src("orbisrpc/cfg.c") and 'Playing %name%' in src("orbisrpc/daemon.c"))
check("presence/no-small-badge", 'small_image' not in disc)
check("presence/reconcile-configurable", 'g_cfg.presence_reconcile_s' in d and '>= 900' not in d and 'presence_reconcile_s' in src("orbisrpc/cfg.h") and 'presence_reconcile_s' in src("orbisrpc/cfg.c"))
check("presence/template-module", os.path.exists(os.path.join(ROOT, "orbisrpc", "template.c")))
check("presence/platform-header", '"ps4"' in disc)
check("presence/join-button-default", "join_button" in src("orbisrpc/cfg.h") and "join_button = 1" in src("orbisrpc/cfg.c") and "Join orbisRPC" in disc and "discord.gg/BWEyfcT7ZQ" in disc and "button_urls" in disc and "join_button" in cfg)
check("presence/queued-is-accepted", "accepted and queued" in src("orbisrpc/discord.h") and 'pr >= 0' in d and 'hpr >= 0' in d)
check("discord/close-codes-current", "discord_close_code_rc" in disc and disc.count("discord_close_code_rc(code)") == 3 and "rc == -4" in d and "tr == -4" in d and "rc == -5" in d and "tr == -5" in d)
check("auth/caps-web-current", "1767421u" in src("orbisrpc/discord.h") and "700817" in src("orbisrpc/discord.h") and "Chrome/150.0.0.0" in src("orbisrpc/discord.h"))
check("auth/web-identity-configurable", "web_identity" in src("orbisrpc/cfg.c") and "web_user_agent" in src("orbisrpc/cfg.h") and "discord_identity_resolve" in disc and "ws_connect_ex" in src("orbisrpc/ws.c") and "client_heartbeat_session_id" in disc and "Sec-Ch-Ua" in src("orbisrpc/ws.c"))
check("auth/qos-op40-time-spent", "jl_new_int(40)" in disc and "jl_new_int(41)" in disc and "client_heartbeat_session_id" in disc and "ver\", jl_new_int(32)" in disc)
check("release/goldhen-bin-wrapper", os.path.exists(os.path.join(ROOT, "scripts", "build_bin.py")) and os.path.exists(os.path.join(ROOT, "scripts", "orbisrpc_bin_stub.S")) and "build_bin.py" in src("Makefile") and "orbisRPC.bin" in src(".github/workflows/release.yml") and "orbisRPC.bin" in src(".github/workflows/ci.yml"))
check("auth/gateway-v9", "v=9&encoding=json" in disc)
check("auth/ready-drain", "READY drain" in disc and "env_active" in disc)
check("auth/ready-rotation-persisted", "discord_take_rotated_token" in disc and "persist_gateway_credentials" in d and "gw_state_save" in d)
check("auth/qos-token-echo", "discord_wrap_qos_token" in disc and "gw_state_qos_for_token" in d and "qos_token" in src("orbisrpc/ws_env.c") and os.path.exists(os.path.join(ROOT, "orbisrpc", "gwstate.c")))
check("auth/installation-id", "installation_id" in disc and "gw_state_ensure_installation" in d)
check("auth/qos-not-in-config", "qos_token" not in src("orbisrpc/cfg.h"))
check("art/api-v9", "/api/v9/applications/" in src("orbisrpc/art.c") and "X-Installation-ID" in src("orbisrpc/art.c"))
# 10. payload linkage gate (daemon-world libs only)
elf = os.path.join(ROOT, "build-sdk", "orbisrpc_sdk.elf")
if os.path.exists(elf):
    readelf = os.environ.get("LLVM_READELF", "/usr/local/opt/llvm/bin/llvm-readelf")
    try:
        out = subprocess.run([readelf, "-d", elf], capture_output=True,
                             text=True, errors="replace").stdout
    except OSError:
        out = ""
    needed = re.findall(r"\[(.*?)\]", out)
    check("linkage/daemon-libs",
          any("libkernel_web" in n for n in needed) and
          any("SceLibcInternal" in n for n in needed))
    check("linkage/no-app-libs",
          not any(n in ("libkernel.so", "libc.so") for n in needed),
          ",".join(needed))
check("detect/unknown-holds", "scan_unknown" in d)
check("homebrew/tmdb-chain", not os.path.exists(os.path.join(ROOT, "orbisrpc", "sfo.c")) and "sfo_" not in src("orbisrpc/detect.c") and "tmdb_resolve" in src("orbisrpc/detect.c"))
check("media/tmdb-category", "tmdb_parse_ex" in src("orbisrpc/tmdb_crypto.c") and "tmdb_media_type_for" in src("orbisrpc/detect.c") and "CUSA01780" in src("orbisrpc/detect.c"))
check("homebrew/cover-template", "cover_url_template" in src("orbisrpc/cfg.h") and "cover_url_template" in src("orbisrpc/detect.c") and "cover_url_template" in src("config/config.json") and "cover_url_template" in src("installer/assets/config.json"))
check("homebrew/shared-predicate", "return is_homebrew_id(title_id);" in src("orbisrpc/pkgzone.c"))
check("status/receipt", os.path.exists(os.path.join(ROOT, "orbisrpc", "status.c")) and "status_flush" in d and "status_write" in src("orbisrpc/status.c") and "token_hash" in src("orbisrpc/status.c") and "status.json" in src("orbisrpc/status.h"))
check("status/atomic-owner-only", "orbis_fsync_path" in src("orbisrpc/status.c") and "chmod" in src("orbisrpc/status.c") and "rename(" in src("orbisrpc/status.c"))
check("stats/ledger", os.path.exists(os.path.join(ROOT, "orbisrpc", "stats.c")) and "stats_write" in d and "stats_parse_body" in src("orbisrpc/stats.c") and "stats.json" in src("orbisrpc/stats.h"))
check("token/4004-persistent", "g_token_rejected" in d and "token_rejected" in src("orbisrpc/status.c") and "token4004_persist" in d and "notify_throttled(\"token4004\"" in d)
check("custom/presence-overrides", "custom_lookup_local" in d and "ce.details" in d and "ce.state" in d and "ce.tmpl" in d and "\"details\"" in src("orbisrpc/custom.c"))
check("custom/cache-backoff", "CUSTOM_FETCH_BACKOFF_S" in src("orbisrpc/custom.c") and "custom_scan_file" in src("orbisrpc/custom.c") and "custom_lookup_local" in src("orbisrpc/custom.c"))
check("stealth/presence-window", "now - sent < 60" in disc and "now - sent < 20" not in disc)
check("stealth/jittered-reconcile", "Human-like +/-10% jitter" in d and "int64_t due = (int64_t)recon_s + jit;" in d)
check("stealth/art-fail-backoff", "ART_FAIL_BACKOFF_S" in src("orbisrpc/art.c") and "art_mark_failed" in src("orbisrpc/art.c"))
check("stealth/ws-browser-headers", "Pragma: no-cache" in src("orbisrpc/ws.c") and "Cache-Control: no-cache" in src("orbisrpc/ws.c"))
check("stealth/heartbeat-initial-jitter", "random_u32()" in disc and "d->last_heartbeat = orbis_mono_s() + jitter" in disc)
check("ws/no-dead-skip-helper", not os.path.exists(os.path.join(ROOT, "orbisrpc", "ws_skip.c")))
check("custom/issue37-ssbu", "SSBU00001" in src("config/custom.json"))
# NOTE (e35c47b base): eboot fast-switch debounce and atime-identity signals
# are not implemented in this tree, so there is nothing to contract-check.
# Re-add these gates if the features land.
check("detect/no-baked-table", "nametable" not in src("orbisrpc/detect.c").lower())
check("session/validates-restore", "failed validation" in d)
elf = os.path.join(ROOT, "build-sdk", "orbisrpc_sdk.elf")
if not os.path.exists(elf):
    # Host job has no SDK-built payload (sdk-payload job gates linkage
    # separately); skipping here instead of failing keeps CI honest.
    print("SKIP linkage/payload-built - no build-sdk elf in this job")
print(f"{len(fails)} failures" if fails else "E2E host simulation: ALL PASS")
sys.exit(1 if fails else 0)
