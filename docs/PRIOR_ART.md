# Prior art for orbisRPC

This review compares architectures, not reusable code. Nothing from these
repositories is included in this milestone.

| Project | Problem and architecture | Useful idea | License and PS4 boundary |
|---|---|---|---|
| [PS-JB Rich Presence](https://github.com/tmghd272/ps-jb-rich-presence) | Desktop companion observes PS4/PS5 activity over FTP and sets Discord presence; Electron supplies the UI. | Keep detection, name resolution and delivery separate so a failed resolver does not destabilize the loop. | No license was visible at the reviewed repository root; no source is copied. FTP and a PC runtime are outside orbisRPC's daemon-only scope. |
| [shadPS4 Discord RPC component](https://github.com/shadps4-emu/ext-discord-rpc) | Fork of Discord's RPC library; an emulator on a desktop can publish through the local Discord application over IPC. | Publish an explicit active or absent state, and test that transitions replace rather than accumulate activity. | [MIT-style license and notice](https://github.com/shadps4-emu/ext-discord-rpc/blob/master/LICENSE); no source is copied. A PS4 daemon cannot assume a desktop Discord client or local Discord IPC. |
| [Spotless](https://github.com/abhi245y/spotless) | PS5 music integration with version verification, a backup and a distinct restore artifact. | Version-check an update before installing, and keep recovery independently testable. | GPL-3.0; ideas only. Its PS5 music integration is not a source of PS4 APIs or a presence transport. |

## Decision

Keep orbisRPC's existing daemon and its local crash-state files. Do not create
another aggregate playtime ledger; orbisStats owns aggregation. This milestone
does not change Discord authentication, gateway behavior or platform loading.
