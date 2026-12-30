#!/usr/bin/env python3
r"""Bundle the PyInstaller onedir converter into a single self-extracting exe.

Output layout:
    [converter_launcher.exe] + [ZIP of onedir contents] + [24-byte trailer]
    trailer = "APK2PC01"(8) + uint64 zip_size + uint64 bundle_id

The launcher extracts the ZIP to <exe_dir>\APK2PC on first run.
"""
import hashlib
import io
import struct
import sys
import zipfile
from pathlib import Path


def build(launcher: Path, dist_dir: Path, out_exe: Path) -> None:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for p in sorted(dist_dir.rglob("*")):
            if p.is_file():
                zf.write(p, p.relative_to(dist_dir).as_posix())
    zdata = buf.getvalue()
    bundle_id = int.from_bytes(hashlib.sha256(zdata).digest()[:8], "little")
    trailer = b"APK2PC01" + struct.pack("<QQ", len(zdata), bundle_id)
    out_exe.parent.mkdir(parents=True, exist_ok=True)
    out_exe.write_bytes(launcher.read_bytes() + zdata + trailer)
    print(f"WROTE {out_exe}")
    print(f"  total={out_exe.stat().st_size} bytes, zip={len(zdata)} bytes, id={bundle_id:016X}")


if __name__ == "__main__":
    if len(sys.argv) != 4:
        print("usage: pack_converter.py <launcher.exe> <onedir_dist> <out.exe>")
        sys.exit(1)
    build(Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3]))
