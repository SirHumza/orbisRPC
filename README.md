<p align="center">
  <img src="config/images/icons/logo.png" width="112" alt="orbisRPC logo">
</p>

<h1 align="center">orbisRPC <sup>1.2</sup></h1>

<p align="center">Your PS4 game, cover art and play timer on Discord.<br>Runs on the console with GoldHEN. No PC left running.</p>

<p align="center">
  <a href="https://github.com/SirHumza/orbisRPC/releases/tag/v1.2"><img src="https://img.shields.io/badge/release-1.2-687fff?style=for-the-badge" alt="Release 1.2"></a>
  <a href="https://github.com/SirHumza/orbisRPC/releases/tag/v1.2"><img src="https://img.shields.io/badge/download-ELF-252a38?style=for-the-badge" alt="Download standalone ELF"></a>
  <a href="https://discord.gg/BWEyfcT7ZQ"><img src="https://img.shields.io/badge/community-Discord-5865F2?style=for-the-badge&logo=discord&logoColor=white" alt="Join Discord"></a>
</p>

<p align="center"><a href="https://github.com/SirHumza/orbisRPC/releases/tag/v1.2">Release</a> · <a href="https://sirhumza.github.io/orbisRPC/guide.html">Setup guide</a> · <a href="https://discord.gg/BWEyfcT7ZQ">Discord</a></p>

<p align="center"><b>Maintainer on Discord:</b> <code>sirhumza</code></p>

<p align="center"><a href="https://www.youtube.com/watch?v=J3kjfGJ-HYk"><img src="docs/orbisrpc-demo-thumbnail.jpg" width="760" alt="Watch the orbisRPC demo on YouTube"></a></p>

## Your Discord profile

<p align="center"><img src="docs/sirhumza-discord-preview.webp" width="760" alt="Animated Discord-style profile card for SirHumza showing Spider-Man Miles Morales on PS4, with the elapsed timer advancing"></p>

<p align="center"><sub>Discord-style mockup based on your profile. The timer loops from 9:15 to 9:30 as a demo.</sub></p>

## 1.2 — reliability fixes

Version 1.2 fixes the biggest causes of 4004 token rejections by making the Discord web client identity configurable (`web_identity`: browser/OS/UA/Sec-CH-UA/build) and matching it across IDENTIFY, the WebSocket upgrade and REST, persists READY token rotation and QoS state, adds TCP-Date/NTP clock fallback and DoH/DNS resilience, hardens the single-instance lock heartbeat, improves title/cover detection and verified self-updates, and ships a `.bin` wrapper so GoldHEN 14+ no longer exits silently on the plain ELF. It also stops shipping the old Setup PKG.

## Install

Download from the [1.2 release page](https://github.com/SirHumza/orbisRPC/releases/tag/v1.2):

- **GoldHEN 14+:** `orbisRPC.bin` → copy to `/data/payloads/orbisRPC.bin` and launch it with the GoldHEN payload loader. The plain ELF can exit silently on newer GoldHEN builds.
- **Older GoldHEN / elfldr:** `orbisRPC.elf` → copy to `/data/payloads/orbisRPC.elf` and launch it.

Only keep **one** copy and **one** launch method (manual launch or one auto-run entry, not both). If `/data/payloads` does not exist, create the folder manually (for example over FTP); GoldHEN does not create it for you. On first launch the daemon creates `/data/orbisRPC/config.json` if needed. Follow [Token setup](docs/TOKEN_SETUP.md): run the browser helper in the same browser that minted the token and paste the copied block into config, or Windows/Edge/Brave tokens can still hit 4004.

For updates, replace the payload and keep `/data/orbisRPC/config.json` so your settings and token remain in place. When `auto_update_install` is true the ELF daemon can also install a verified newer ELF itself; GoldHEN 14+ `.bin` users should replace the `.bin` manually from the release page.

The old Setup PKG is **not shipped** with releases and is unsupported. You do not need an installer app: the payload and `config.json` are the whole installation. To remove orbisRPC, delete the payload (`/data/payloads/orbisRPC.bin` or `orbisRPC.elf`), its auto-run entry, and `/data/orbisRPC/` (back up `config.json` first if you want to keep your token/settings). Do not use Payload Guest for orbisRPC.

## Requirements

- Jailbroken PS4 running GoldHEN.
- Firmware support: **5.05-14.04** in the firmware SDK. Hardware-tested: **9.00-13.52**; 14.02/14.04 includes SDK offsets but still needs tester confirmation.
- Internet access from the console to Discord and title metadata services.

> **Account note:** orbisRPC uses a Discord user session token to set Rich Presence. Discord prohibits automating normal user accounts this way and may invalidate the token or challenge the account. Read [the security notes](SECURITY.md) before use. Never share your token or `config.json`.

## Build and checks

See [Building](docs/BUILDING.md) for the PS4 toolchains and firmware SDK setup.

```sh
make
make -C tests test
make -C tests asan
ORBISRPC_STRICT_SECRETS=1 python3 tests/e2e_consumer.py
```

## Docs

[Setup guide](https://sirhumza.github.io/orbisRPC/guide.html) · [Token setup](docs/TOKEN_SETUP.md) · [Troubleshooting](docs/TROUBLESHOOTING.md) · [Config](docs/CONFIG.md) · [Daemon](docs/DAEMON.md)

## Contributing and credits

Use `python3 scripts/add_custom_title.py` to add title metadata. Include firmware details and relevant redacted logs in bug reports; never include account tokens or other private data. orbisRPC is maintained by SirHumza and CyberMask367, with testing and title metadata contributions from the community.

## License

orbisRPC is licensed under the **GNU Affero General Public License v3.0 or later** (`AGPL-3.0-or-later`). See [LICENSE](LICENSE) for the full license text.

This is a strong copyleft license: if you publish a modified build, distribute a fork, or run a modified version as a network service, you must make the complete corresponding source code available under the same license and preserve the original notices. Additional attribution and citation terms are in [NOTICE](NOTICE).

If you use orbisRPC as a reference in another project, an AI-assisted reimplementation, or a write-up, please cite it as described in [CITATION.cff](CITATION.cff).
