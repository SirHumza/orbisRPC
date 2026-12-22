# Release work progress

- **M0: health-state persistence.** Preserve previous crash state on write
  failure. See [the milestone](docs/M0.md) and [prior art](docs/PRIOR_ART.md).
- **Host evidence:** unit tests and 36 strict E2E gates passed; ASan/UBSan
  passed with LeakSanitizer disabled because this runner blocked it.
- **Not verified:** leak-enabled host run, macOS host run, console linkage,
  physical power loss or firmware compatibility. No credential was used.
