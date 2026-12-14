#!/usr/bin/env python3
"""Build patched maptalk.so from an ARM assembly dump.

Usage: python3 tools/build_maptalk.py <source.s> <new.so>

Replaces the 4-byte sequence `mov r4,#0` (0,64,160,227) inside label
`_m_b9b:` with a branch to an appended lookup stub, preserving method
length, then assembles/links with zig cc.
"""
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

EXPECTED_SHA256 = "3482ee69b9eeebfea0cb6a0e44c0d197edca7499029142b9ed94e3c9aa0c5ba3"

OLD_BYTES = ".byte 5,0,160,225,54,0,0,234,0,64,160,227,18,0,0,234,8,32,150,229,2,0,160,225,4,16,160,225,0,224,146,229"
NEW_BYTES = ".byte 5,0,160,225,54,0,0,234\n    b .Lxk_lookup_stub\n    .byte 18,0,0,234,8,32,150,229,2,0,160,225,4,16,160,225,0,224,146,229"

STUB = """
    .text
    .arm
    .align 2
.Lxk_lookup_stub:
    mov r0, r6
    mov r1, r7
    bl xk_lookup
    cmp r0, #0
    beq 1f
    cmp r0, #1
    bne 2f
    mov r4, #0
    b _m_b9b + 0xa8
1:
    b _m_b9b + 0x110
2:
    b _m_b9b + 0x180
"""


def main() -> int:
    if len(sys.argv) != 3:
        print(f"usage: {sys.argv[0]} <source.s> <new.so>", file=sys.stderr)
        return 2
    src = Path(sys.argv[1])
    out = Path(sys.argv[2])

    if out.exists():
        print(f"error: output {out} already exists, refusing to overwrite", file=sys.stderr)
        return 1

    src_bytes = src.read_bytes()
    text = src_bytes.decode()
    digest = hashlib.sha256(src_bytes).hexdigest()
    if digest != EXPECTED_SHA256:
        print(f"error: sha256 mismatch: {digest}", file=sys.stderr)
        return 1

    # locate _m_b9b: .. first ".size" after it; replace exactly once in that span
    label = text.index("_m_b9b:")
    size_kw = text.index(".size", label)
    head, body, tail = text[:label], text[label:size_kw], text[size_kw:]
    if body.count(OLD_BYTES) != 1:
        print(f"error: expected exactly 1 occurrence of target bytes, found {body.count(OLD_BYTES)}", file=sys.stderr)
        return 1
    body = body.replace(OLD_BYTES, NEW_BYTES, 1)
    patched = head + body + tail + STUB

    maptalk_c = Path(__file__).resolve().with_name("maptalk.c")
    if not maptalk_c.exists():
        print(f"error: {maptalk_c} not found", file=sys.stderr)
        return 1

    with tempfile.TemporaryDirectory(prefix="maptalk_build_") as td:
        tmp_s = Path(td) / "patched.s"
        tmp_s.write_text(patched)
        cmd = [
            "zig", "cc", "-target", "arm-linux-gnueabihf", "-marm", "-fPIC", "-O2",
            "-fno-builtin", "-fno-stack-protector", "-shared", "-nostdlib",
            "-fno-unwind-tables", "-fno-asynchronous-unwind-tables",
            "-Wl,--no-undefined",
            "-Wl,-z,notext", "-Wl,-Bsymbolic", "-Wl,-s",
            "-o", str(out), str(tmp_s), str(maptalk_c),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            print(res.stdout, file=sys.stderr)
            print(res.stderr, file=sys.stderr)
            return 1
    print(f"ok: {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
