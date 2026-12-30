r"""Build the single-file, self-extracting APK2PC converter exe.

Steps:
  1. PyInstaller --onedir of apk2pc_desktop.py (with all core dependencies).
  2. Wrap the onedir into a ZIP and append it to converter_launcher.exe.

The resulting exe extracts itself to <exe_dir>\APK2PC on first double-click.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
# Overridable via env vars so the same script works locally and in CI.
BUILD = Path(os.environ.get("APK2PC_BUILD_DIR", r"D:\Personal\Temp\apk2pc_build"))
_DEFAULT_PY = Path(r"D:\Tools\python\3.10\python.exe")
PY = Path(os.environ["APK2PC_PYTHON"]) if os.environ.get("APK2PC_PYTHON") else (
    _DEFAULT_PY if _DEFAULT_PY.is_file() else Path(sys.executable))
GCC = os.environ.get("APK2PC_GCC", r"D:\Tools\mingw64\bin\gcc.exe")
OUT = Path(os.environ.get("APK2PC_OUT_EXE", str(ROOT / "output" / "APK2PC转换器.exe")))

# apk2pc.py is loaded dynamically via spec_from_file_location from bundled data,
# so PyInstaller cannot see its imports -- list them all as hidden imports.
HIDDEN_IMPORTS = [
    "apk_meta",
    "argparse", "base64", "io", "json", "os", "re", "shutil",
    "struct", "subprocess", "sys", "zipfile", "zlib", "winreg",
]


def main() -> None:
    dist = BUILD / "dist" / "APK2PC"
    if dist.exists():
        shutil.rmtree(dist)

    cmd = [
        str(PY), "-m", "PyInstaller",
        "--onedir", "--windowed", "--clean", "-y",
        "--name", "APK2PC",
        "--paths", str(ROOT / "src"),
        "--add-data", f"{ROOT / 'apk2pc.py'};.",
        "--add-data", f"{ROOT / 'src'};src",
        "--add-data", f"{ROOT / 'apk2pc' / 'runtime'};apk2pc/runtime",
        "--add-data", f"{ROOT / 'apk2pc' / 'bin'};apk2pc/bin",
    ]
    for mod in HIDDEN_IMPORTS:
        cmd += ["--hidden-import", mod]
    cmd += [
        "--distpath", str(BUILD / "dist"),
        "--workpath", str(BUILD / "work"),
        "--specpath", str(BUILD),
        str(ROOT / "apk2pc_desktop.py"),
    ]
    print("=== PyInstaller ===", flush=True)
    subprocess.run(cmd, check=True)

    print("=== compile self-extracting shell ===", flush=True)
    launcher = BUILD / "converter_launcher.exe"
    subprocess.run([
        str(GCC), "-O2", "-municode", "-o", str(launcher),
        str(ROOT / "src" / "converter_launcher.c"),
        str(ROOT / "src" / "miniz.c"),
        "-lshlwapi", "-lshell32",
    ], check=True)

    print("=== pack single-file exe ===", flush=True)
    subprocess.run([
        str(PY), str(ROOT / "src" / "pack_converter.py"),
        str(launcher), str(dist), str(OUT),
    ], check=True)


if __name__ == "__main__":
    main()
