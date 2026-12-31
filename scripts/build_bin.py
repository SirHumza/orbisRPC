#!/usr/bin/env python3
"""Build orbisRPC.bin: 512-byte x86-64 loader + embedded payload ELF.

Usage: scripts/build_bin.py [input-elf] [output-bin]

The wrapper is assembled from scripts/orbisrpc_bin_stub.S. GoldHEN 14+
executes this raw .bin reliably while the plain ELF can exit silently.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

STUB_OFFSET = 0x200
MESSAGES = (
    b"orbisRPC.bin: jumping to embedded image\n\x00",
    b"orbisRPC.bin: mmap failed\n\x00",
    b"orbisRPC.bin: bad embedded ELF\n\x00",
)
SYMBOLS = ("msg_jump", "msg_mmap", "msg_bad")


def find_tool(names, extra_dirs=()):
    env_override = os.environ.get("ORBISRPC_" + names[0].upper().replace("-", "_"))
    candidates = ([env_override] if env_override else []) + list(names)
    for d in extra_dirs:
        for n in names:
            candidates.append(os.path.join(d, n))
    for c in candidates:
        if not c:
            continue
        p = shutil.which(c) if os.sep not in c else (c if os.access(c, os.X_OK) else None)
        if p:
            return p
    return None


def main():
    root = Path(__file__).resolve().parent.parent
    elf_path = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "build-sdk" / "orbisrpc_sdk.elf"
    out_path = Path(sys.argv[2]) if len(sys.argv) > 2 else root / "output" / "orbisRPC.bin"
    elf = elf_path.read_bytes()
    if len(elf) < 64 or elf[:4] != b"\x7fELF":
        sys.exit(f"FAIL: {elf_path} is not an ELF file")

    extra = [
        "/usr/local/opt/llvm/bin",
        "/opt/homebrew/opt/llvm/bin",
        "/usr/lib/llvm-18/bin",
        "/usr/lib/llvm-19/bin",
        "/usr/lib/llvm-20/bin",
    ]
    clang = find_tool(("clang", "clang-18", "clang-19", "clang-20"), extra)
    lld = find_tool(("ld.lld", "ld.lld-18", "ld.lld-19", "ld.lld-20"), extra)
    if not clang or not lld:
        sys.exit("FAIL: need clang and ld.lld (host LLVM) to assemble the .bin stub")

    suffix_start = STUB_OFFSET + len(elf)
    offsets = {}
    pos = 0
    for sym, msg in zip(SYMBOLS, MESSAGES):
        offsets[sym] = pos
        pos += len(msg)
    suffix = b"".join(MESSAGES)

    with tempfile.TemporaryDirectory(prefix="orbisrpc-bin-") as td:
        obj = Path(td) / "stub.o"
        raw = Path(td) / "stub.bin"
        subprocess.run(
            [clang, "-c", "--target=x86_64-unknown-none-elf", "-nostdlib",
             "-fno-pic", "-o", str(obj), str(root / "scripts" / "orbisrpc_bin_stub.S")],
            check=True,
        )
        cmd = [lld, "--oformat=binary", "-Ttext=0", "-o", str(raw)]
        for sym in SYMBOLS:
            cmd.append(f"--defsym={sym}={suffix_start + offsets[sym]}")
        cmd.append(str(obj))
        subprocess.run(cmd, check=True)
        stub = raw.read_bytes()
    if len(stub) > STUB_OFFSET:
        sys.exit(f"FAIL: stub is {len(stub)} bytes, does not fit in {STUB_OFFSET}")
    stub = stub.ljust(STUB_OFFSET, b"\x00")
    out = stub + elf + suffix
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(out)
    print(f"==> {out_path} ({len(out)} bytes, embedded ELF {len(elf)} bytes)")


if __name__ == "__main__":
    main()
