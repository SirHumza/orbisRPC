# PS4-target compile and relocation checks

Tested source: M2, `fdc5dd70432e21ec51f66f2c79348210a1f52d3f`. Tested
on Linux x86-64 with Debian Clang/LLD/LLVM 19.1.7. The application's
five milestone translation units compile against the FreeBSD userland
header tree at the CI's [pinned SDK revision](https://github.com/ps4-payload-dev/sdk/tree/573b4a0d0d5fa8695cfeee5f5e2f0447c550035d).

## Reproduce

Use the repository root, an LLVM 19 installation, and a scratch directory.
Only the header subtree is extracted; no SDK install, startup code, device or
account credentials are needed. For a relocatable check, do not use the
SDK wrapper, which also configures the startup objects for final linkage.

```sh
set -eu
LLVM=/path/to/llvm-19/bin
work=$(mktemp -d)
sdk_ref=573b4a0d0d5fa8695cfeee5f5e2f0447c550035d

git clone --filter=blob:none --no-checkout \
  https://github.com/ps4-payload-dev/sdk.git "$work/sdk"
mkdir -p "$work/headers" "$work/objects"
git -C "$work/sdk" archive "$sdk_ref" include/freebsd-9.3 |
  tar -xf - -C "$work/headers"

for unit in daemon health lock procwalk supervise; do
  "$LLVM/clang" --target=x86_64-scie-ps4 -O2 -Wall -Wextra -Werror \
    -DORBISRPC_SDK_PAYLOAD \
    -isystem "$work/headers/include/freebsd-9.3" \
    -Iorbisrpc -Ithird_party/mbedtls/include \
    -c "orbisrpc/$unit.c" -o "$work/objects/$unit.o"
  printf '%s: PASS\n' "$unit"
done
"$LLVM/ld.lld" -r -o "$work/orbis-m2-compile-check.o" "$work"/objects/*.o
"$LLVM/llvm-readelf" -h "$work/orbis-m2-compile-check.o" |
  grep -E 'Class:|Type:|Machine:'
"$LLVM/llvm-nm" -g --defined-only "$work/orbis-m2-compile-check.o" |
  grep -E 'health_boot_note_crash|daemon_sess_(begin|take)_segment|procwalk_named_records_have_i32'
"$LLVM/llvm-nm" --undefined-only "$work/orbis-m2-compile-check.o" |
  awk '{print $NF}' > "$work/imports.txt"
wc -l < "$work/imports.txt"
grep -E '^(fopen|fsync|rename|sysctl|time)$' "$work/imports.txt"
if grep -E '^(daemon_sess_(begin|take)_segment|procwalk_named_records_have_i32|__patch_init|payload_init|kernel_[[:alnum:]_]+)$' "$work/imports.txt"; then
  exit 1
fi
```

## Observed

```text
daemon: PASS
health: PASS
lock: PASS
procwalk: PASS
supervise: PASS
Class: ELF64
Type: REL (Relocatable file)
Machine: Advanced Micro Devices X86-64
T daemon_sess_begin_segment
T daemon_sess_take_segment
T health_boot_note_crash
T procwalk_named_records_have_i32
88
fopen
fsync
rename
sysctl
time
```

The five files cross-compile warning-free with warnings treated as errors
and combine successfully. All four printed helpers are defined in the
combined object. There are 88 unresolved application/system imports;
this check is not a minimal linked program or a release artifact.
The full SDK build includes startup and firmware patching, which were
not built or inspected beyond the build boundary. Consequently no
final ELF, dynamic library dependency list, firmware matrix, console
behavior, or ability to launch was verified. No console was contacted.
