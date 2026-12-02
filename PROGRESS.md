# Release work progress

- **M0: health-state persistence.** Preserve previous crash state on write
  failure. See [the milestone](docs/M0.md) and [prior art](docs/PRIOR_ART.md).
- **M1: single-instance liveness.** Keep the daemon lock when a second
  process shares its name or the process census cannot establish absence.
  See [the milestone](docs/M1.md).
- **M2: legacy ledger accounting.** Bank confirmed segments once without
  changing the displayed resume timer or legacy line format. See
  [the milestone](docs/M2.md).
- **M3: live privacy stop.** Honor an explicit config disable during active
  use or reconnect backoff. See [the milestone](docs/M3.md).
- **Host evidence:** unit tests and 36 strict E2E gates passed; ASan/UBSan
  passed with LeakSanitizer disabled because this runner blocked it.
- **PS4-target check:** five milestone C files cross-compiled warning-free
  and combined into a non-runnable object. See [target checks](docs/TARGET_CHECKS.md).
- **Not verified:** leak-enabled host run, macOS host run, console linkage,
  physical power loss or firmware compatibility. No credential was used.
