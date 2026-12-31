# Building

## Requirements

- Linux or macOS with `clang-18`, `lld-18`, `llvm-18`.
- Make sure `llvm-config` and `ld.lld` from that LLVM installation are on
  `PATH`; if `llvm-config` has a versioned name, set `LLVM_CONFIG` to its path.
- Optional only for the legacy Setup PKG target (`make installer`, not
  shipped): the [OpenOrbis PS4 toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
  in `OO_PS4_TOOLCHAIN`. The shipped payload does not need it.
- The ps4-payload-sdk **built from git** — never the release ZIP. The
  SDK's CRT gates startup on a per-firmware table (`crt/patch.c`), and the
  v0.9 ZIP predates the 13.52 and 14.xx offsets, so a ZIP-built payload dies before
  `main()` with no log line. Full story:
  [research/sdk-13.52.md](research/sdk-13.52.md).

```bash
export OO_PS4_TOOLCHAIN="$HOME/OpenOrbis-PS4-Toolchain"
export PS4_PAYLOAD_SDK="$HOME/ps4-payload-sdk"
export PS4_SDK_SRC="$HOME/ps4-payload-sdk-src"
./scripts/build_sdk_from_source.sh   # once
```

## Root `Makefile`

| Target | Builds | Output |
|---|---|---|
| `make` / `make all` | daemon payload + GoldHEN `.bin` wrapper | `output/orbisRPC-<version>.elf` + `output/orbisRPC.bin` |
| `make payload` | daemon payload ELF only | `output/orbisRPC-<version>.elf` |
| `make bin` | payload ELF + `.bin` wrapper | `output/orbisRPC-<version>.elf` + `output/orbisRPC.bin` |
| `make installer` | legacy Setup PKG (explicit opt-in, not shipped) | `output/orbisRPC-<version>.pkg` |
| `make pkg` | legacy stage + package, no payload build | — |
| `make elf` | legacy app compile + link, no packaging | — |
| `make gfx` | legacy `installer/artwork/*.png` → `assets/images/*.bmp` | — |
| `make clean` | remove build output, including `output/` | — |

`make`/`make payload`/`make bin` need only the ps4 SDK plus host
`clang`/`ld.lld` (the `.bin` wrapper is assembled by
`scripts/build_bin.py` from `scripts/orbisrpc_bin_stub.S`). The legacy
installer targets need `OO_PS4_TOOLCHAIN`. The Setup PKG was dropped from
releases: releases ship `orbisRPC.bin` (GoldHEN 14+) and `orbisRPC.elf`
(older GoldHEN/elfldr), and `installer/` is kept only so existing work is not
deleted blindly. See [INSTALLER.md](INSTALLER.md).

## Scripts (`scripts/`)

| Script | What |
|---|---|
| `build_sdk_from_source.sh` | Clones `ps4-payload-dev/sdk`, pins the ref, refuses unless `crt/patch.c` has the firmware cases, `make DESTDIR=… clean install`. Run once. |
| `build_sdk.sh` | Compiles the daemon (`orbisrpc/*.c` + vendored mbedTLS) and links `build-sdk/orbisrpc_sdk.elf` with daemon-world libs only. Needs `PS4_PAYLOAD_SDK` (and `PS4_SDK_SRC` for the firmware gate). Called by `make payload`. |
| `build_bin.py` + `orbisrpc_bin_stub.S` | Assembles the 512-byte position-independent ELF loader and wraps `build-sdk/orbisrpc_sdk.elf` into `output/orbisRPC.bin` for GoldHEN 14+. Called by `make bin` / `make`. |
| `build_pkg.sh` | Wrapper that exports `OO_PS4_TOOLCHAIN` and runs `make`. |
| `gfx2bmp.py` | Artwork PNG → BMP, used by `make gfx`. |
| `gen_icon_header.py` | Regenerates `orbisrpc/icon_embedded.h` from the notification icon. |
| `add_custom_title.py` | Adds/removes entries in `config/custom.json`. |
| `build.sh` | Deprecated compatibility wrapper that runs `build_sdk.sh`. |
| `make_ca_bundle.py` | Regenerates the curated CA bundle the daemon pins TLS against. |

## The one rule

Never link `libkernel.so` (or any app-world `.so`). A spawned payload
with unresolvable imports is SIGKILLed before `main()` — silent by
design. Daemon-world set only: `libkernel_web.sprx`,
`libSceLibcInternal.sprx`, `libSceNet.sprx`, plus `libSceSystemService.sprx`
(foreground detection). Why: [research/elf-linkage.md](research/elf-linkage.md).

## CI (`.github/workflows/ci.yml`)

| Job | What |
|---|---|
| `host` | `make -C tests test` (unit), `make -C tests asan` (ASan/UBSan), `python3 tests/e2e_consumer.py` with `ORBISRPC_STRICT_SECRETS=1` (contracts + secret scan). |
| `sdk-payload` | Checks out the SDK from git, pins it, builds it from source, gates 13.50-14.04 offsets, builds the daemon ELF, gates daemon-world linkage, uploads `orbisrpc-test-build` (`orbisrpc_sdk.elf`). |
| `notify` | Push-only: posts the commit to Discord via the `DISCORD_WEBHOOK_URL` repo secret. Forks without the secret skip instead of failing. |

## Host tests (`tests/`)

- `make -C tests test` — unit tests (json, tmdb, updater, art,
  health, cfg, discord builder, …).
- `make -C tests asan` — same suite under ASan/UBSan.
- `python3 tests/e2e_consumer.py` — source-contract checks (no dead
  secrets in shipped files, session/health/clock/art wiring, detection
  shape). Needs no console; the payload-linkage check skips outside the
  SDK job.

