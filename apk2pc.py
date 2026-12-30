#!/usr/bin/env python3
"""APK2PC - offline converter that turns a Meta Quest / Android APK into a
SINGLE self-contained Windows x64 .exe you can double-click to play.

Everything needed to run is bundled inside that .exe: the original APK, the
Venture offline runtime (ARM64 translation + OpenXR), icon and config. No Meta
sign-in, no network, no separate Venture installation, no companion folder.

Usage:
  python apk2pc.py prepare-runtime "Venture-windows64.zip" --cli venture-cli.exe
  python apk2pc.py inspect <game.apk>
  python apk2pc.py convert <game.apk> [-o DIR] [--steamvr | --no-steamvr]
                            [--steam PATH] [--obb FILE ...] [--folder]
  python apk2pc.py install-steam <GAME.exe | PC_GAME_DIR> [--steam PATH]

How it works:
  1. Parse the APK's binary AndroidManifest.xml / resources.arsc in pure Python.
  2. Compile a native launcher with the game's icon and version info.
  3. Append a ZIP containing the Venture runtime + APK + config to that exe,
     plus a 24-byte trailer. On first double-click the launcher unpacks once
     into %LOCALAPPDATA%\\APK2PC and runs entirely offline:
       venture-cli.exe --offline import <apk> --yes --only <package>
       venture-cli.exe --offline play <package> --as local
  4. Steam / SteamVR integration writes a non-Steam shortcut pointing to the
     single-file exe into Steam's shortcuts.vdf (OpenVR=1 + game icon).
"""
from __future__ import annotations

import argparse
import base64
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "src"))
from apk_meta import ApkInfo, inspect_apk  # noqa: E402

ROOT = Path(__file__).resolve().parent
BIN_DIR = ROOT / "bin"
SRC_DIR = ROOT / "src"
RUNTIME_DIR = ROOT / "runtime"
BUNDLE_MAGIC = b"APK2PC01"
BUNDLE_TRAILER = 24


# --------------------------------------------------------------------------- #
# Steam shortcuts.vdf (compatible with Venture's / Steam's binary VDF format)
# --------------------------------------------------------------------------- #
def steam_appid(exe: str, name: str) -> int:
    crc = 0xFFFFFFFF
    for part in (exe, name):
        for b in part.encode("utf-8"):
            crc ^= b
            for _ in range(8):
                crc = (crc >> 1) ^ (0xEDB88320 if crc & 1 else 0)
    return (crc ^ 0xFFFFFFFF) | 0x80000000


def vdf_quote(s: str) -> bytes:
    # Steam keeps backslashes literal in shortcuts.vdf and escapes quotes only.
    return b'"' + s.replace('"', '\\"').encode("utf-8") + b'"'


def vdf_emit(node: dict, depth: int = 1) -> bytes:
    out = bytearray()
    pad = b"\t" * depth
    out += pad + vdf_quote(node["key"])
    if node["type"] == 0:
        out += b"\n" + pad + b"{\n"
        for kid in node["kids"]:
            out += vdf_emit(kid, depth + 1)
        out += pad + b"}\n"
    elif node["type"] == 2:
        out += b"\x02" + struct.pack("<I", node["num"] & 0xFFFFFFFF) + b"\x08\n"
    else:
        out += b"\x01" + vdf_quote(node["str"]) + b"\x00\n"
    return bytes(out)


def vdf_scan_str(data: bytes, pos: int) -> tuple[str, int]:
    while pos < len(data) and data[pos] in (32, 9, 13, 10):
        pos += 1
    if pos >= len(data) or data[pos] != 34:
        return "", pos
    pos += 1
    chars = bytearray()
    while pos < len(data) and data[pos] != 34:
        if data[pos] == 92 and pos + 1 < len(data) and data[pos + 1] == 34:
            chars.append(34)
            pos += 2
            continue
        chars.append(data[pos])
        pos += 1
    if pos < len(data):
        pos += 1
    return chars.decode("utf-8", "replace"), pos


def vdf_parse_block(data: bytes, pos: int) -> tuple[dict, int]:
    node = {"key": "", "type": 0, "kids": []}
    while pos < len(data):
        while pos < len(data) and data[pos] in (32, 9, 13, 10):
            pos += 1
        if pos >= len(data):
            break
        if data[pos] == ord("}"):
            return node, pos + 1
        k, pos = vdf_scan_str(data, pos)
        if not k:
            break
        while pos < len(data) and data[pos] in (32, 9, 13, 10):
            pos += 1
        if pos >= len(data):
            break
        t = data[pos]
        if t == ord("{"):
            child, pos = vdf_parse_block(data, pos + 1)
            child["key"] = k
            node["kids"].append(child)
        elif t == 2:
            num = struct.unpack_from("<I", data, pos + 1)[0]
            pos += 5
            if pos < len(data) and data[pos] == 8:
                pos += 1
            node["kids"].append({"key": k, "type": 2, "num": num})
        elif t == 1:
            pos += 1
            s, pos = vdf_scan_str(data, pos)
            if pos < len(data) and data[pos] == 0:
                pos += 1
            node["kids"].append({"key": k, "type": 1, "str": s})
        else:
            s, pos = vdf_scan_str(data, pos)
            node["kids"].append({"key": k, "type": 1, "str": s})
    return node, pos


def vdf_parse_full(data: bytes) -> dict:
    node = {"key": "root", "type": 0, "kids": []}
    pos = 0
    if data.startswith(b"\xef\xbb\xbf"):
        pos = 3
    while True:
        while pos < len(data) and data[pos] in (32, 9, 13, 10):
            pos += 1
        if pos >= len(data):
            break
        k, pos = vdf_scan_str(data, pos)
        if not k:
            break
        while pos < len(data) and data[pos] in (32, 9, 13, 10):
            pos += 1
        if pos >= len(data) or data[pos] != ord("{"):
            break
        child, pos = vdf_parse_block(data, pos + 1)
        child["key"] = k
        node["kids"].append(child)
    return node


def vdf_get(node: dict, key: str) -> dict | None:
    for kid in node.get("kids", []):
        if kid["key"].lower() == key.lower():
            return kid
    return None


def vdf_put(node: dict, key: str, value) -> None:
    for kid in node["kids"]:
        if kid["key"].lower() == key.lower():
            if isinstance(value, int):
                kid.update(type=2, num=value)
            else:
                kid.update(type=1, str=str(value))
            return
    if isinstance(value, int):
        node["kids"].append({"key": key, "type": 2, "num": value})
    else:
        node["kids"].append({"key": key, "type": 1, "str": str(value)})


def find_steam_root(explicit: str | None = None) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_dir() else None
    env = os.environ.get("STEAM_PATH")
    if env and Path(env).is_dir():
        return Path(env)
    if sys.platform == "win32":
        import winreg
        try:
            with winreg.OpenKey(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam") as k:
                val, _ = winreg.QueryValueEx(k, "SteamPath")
                if Path(val).is_dir():
                    return Path(val)
        except OSError:
            pass
    for cand in [
        r"C:\Program Files (x86)\Steam",
        r"C:\Program Files\Steam",
        r"D:\Steam",
        r"D:\Program Files (x86)\Steam",
    ]:
        if Path(cand).is_dir():
            return Path(cand)
    return None


def find_steam_config(steam: Path) -> Path | None:
    if sys.platform != "win32":
        env = os.environ.get("APK2PC_STEAM_USERDATA")
        if env and Path(env).is_dir():
            return Path(env)
    userdata = steam / "userdata"
    if not userdata.is_dir():
        return None
    best, best_time = None, -1.0
    for child in userdata.iterdir():
        if not child.is_dir() or not child.name.isdigit():
            continue
        cfg = child / "config"
        if not cfg.is_dir():
            continue
        t = 0.0
        for name in ("shortcuts.vdf", "localconfig.vdf"):
            f = cfg / name
            if f.exists():
                t = max(t, f.stat().st_mtime)
        if best is None or t > best_time:
            best, best_time = cfg, t
    return best


def add_steam_shortcut(launcher_exe: Path, app_name: str, icon_png: Path | None,
                       steam: Path | None = None, quiet: bool = False) -> dict:
    steam = find_steam_root(str(steam) if steam else None)
    if not steam:
        raise RuntimeError("未找到 Steam 安装目录（可传 --steam 或设置 STEAM_PATH）")
    cfg = find_steam_config(steam)
    if not cfg:
        raise RuntimeError("未找到 Steam userdata/config（请先启动 Steam 并登录一次）")
    shortcuts = cfg / "shortcuts.vdf"
    grid = cfg / "grid"
    grid.mkdir(exist_ok=True)
    exe = str(launcher_exe.resolve())
    name = app_name or launcher_exe.stem
    doc = vdf_parse_full(shortcuts.read_bytes()) if shortcuts.exists() else {"key": "root", "type": 0, "kids": []}
    root = vdf_get(doc, "shortcuts")
    if not root or root["type"] != 0:
        root = {"key": "shortcuts", "type": 0, "kids": []}
        doc["kids"].append(root)
    appid = steam_appid(exe, name)
    existing = None
    for entry in root["kids"]:
        e = vdf_get(entry, "exe")
        if e and e.get("str", "").lower() == exe.lower():
            existing = entry
            break
    if existing:
        i = int(existing["key"]) if existing["key"].isdigit() else 0
        appid_field = vdf_get(existing, "appid")
        if appid_field and appid_field.get("type") == 2:
            appid = appid_field["num"]
        entry = existing
        vdf_put(entry, "appname", name)
        vdf_put(entry, "exe", exe)
        vdf_put(entry, "StartDir", str(launcher_exe.resolve().parent))
    else:
        i = 0
        for entry in root["kids"]:
            if entry["key"].isdigit():
                i = max(i, int(entry["key"]) + 1)
        entry = {"key": str(i), "type": 0, "kids": []}
        vdf_put(entry, "appid", appid)
        vdf_put(entry, "appname", name)
        vdf_put(entry, "exe", exe)
        vdf_put(entry, "StartDir", str(launcher_exe.resolve().parent))
        vdf_put(entry, "LaunchOptions", "")
        vdf_put(entry, "OpenVR", 1)
        vdf_put(entry, "AllowOverlay", 1)
        vdf_put(entry, "AllowDesktopConfig", 1)
        tags = {"key": "tags", "type": 0, "kids": []}
        vdf_put(tags, "0", "APK2PC")
        entry["kids"].append(tags)
        root["kids"].append(entry)
    if icon_png and icon_png.is_file():
        vdf_put(entry, "icon", str(icon_png.resolve()))
        for suffix in ("_icon.png", "p.png"):
            target = grid / f"{appid}{suffix}"
            if not target.exists():
                shutil.copy2(icon_png, target)
    elif icon_png:
        vdf_put(entry, "icon", str(icon_png))
    if shortcuts.exists():
        bak = shortcuts.with_name(shortcuts.name + ".apk2pc.bak")
        if not bak.exists():
            shutil.copy2(shortcuts, bak)
    body = b'"shortcuts"\n{\n' + b"".join(vdf_emit(e, 1) for e in root["kids"]) + b"}\n"
    tmp = shortcuts.with_name(shortcuts.name + ".apk2pc.tmp")
    tmp.write_bytes(body)
    os.replace(tmp, shortcuts)
    result = {"steam": str(steam), "config": str(cfg), "appid": appid, "shortcut": name}
    if not quiet:
        print(f"  已添加到 Steam / SteamVR：{name} (AppID {appid})")
        print("  重启 Steam 后即可在库和 SteamVR 中看到它。")
    return result


# --------------------------------------------------------------------------- #
# Icon handling
# --------------------------------------------------------------------------- #
def prepare_icon(info: ApkInfo, target_dir: Path) -> Path:
    """Write a 256x256 icon.png (and icon.ico when Pillow is available)."""
    out_png = target_dir / "icon.png"
    data = info.icon_data
    if data:
        try:
            from PIL import Image, ImageDraw, ImageFont
            img = Image.open(io.BytesIO(data)).convert("RGBA")
            # Resize preserving aspect ratio onto transparent canvas.
            img.thumbnail((256, 256), Image.Resampling.LANCZOS)
            canvas = Image.new("RGBA", (256, 256), (0, 0, 0, 0))
            canvas.alpha_composite(img, ((256 - img.width) // 2, (256 - img.height) // 2))
            canvas.save(out_png, "PNG")
            canvas.save(target_dir / "icon.ico", "ICO", sizes=[(16, 16), (32, 32), (48, 48), (64, 64), (128, 128), (256, 256)])
            return out_png
        except Exception:
            pass
        out_png.write_bytes(data)
        return out_png
    # Generate a simple fallback icon with the first character of the title.
    try:
        from PIL import Image, ImageDraw, ImageFont
        img = Image.new("RGBA", (256, 256), (26, 32, 48, 255))
        draw = ImageDraw.Draw(img)
        draw.rounded_rectangle([8, 8, 247, 247], radius=48, fill=(43, 55, 82, 255))
        ch = (info.app_name or "A")[0]
        font = None
        for fp in (r"C:\Windows\Fonts\segoeuib.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf"):
            if Path(fp).is_file():
                font = ImageFont.truetype(fp, 140)
                break
        draw.text((128, 122), ch, font=font, anchor="mm", fill=(240, 245, 255, 255))
        img.save(out_png, "PNG")
        img.save(target_dir / "icon.ico", "ICO", sizes=[(32, 32), (48, 48), (256, 256)])
    except Exception:
        pass
    return out_png


# --------------------------------------------------------------------------- #
# Native launcher compilation (optional, for per-game icon + version info)
# --------------------------------------------------------------------------- #
def mingw_compiler() -> str | None:
    return shutil.which("x86_64-w64-mingw32-gcc")


def windres() -> str | None:
    return shutil.which("x86_64-w64-mingw32-windres")


def build_template() -> Path:
    cc = mingw_compiler()
    if not cc:
        raise RuntimeError("需要 x86_64-w64-mingw32-gcc 来编译启动器模板")
    BIN_DIR.mkdir(exist_ok=True)
    out = BIN_DIR / "launcher_x64.exe"
    subprocess.run([cc, "-municode", "-mwindows", "-O2", "-s", "-static",
                    "-DMINIZ_NO_ARCHIVE_WRITING_APIS", "-o", str(out),
                    str(SRC_DIR / "launcher.c"), str(SRC_DIR / "miniz.c"),
                    "-lshlwapi", "-lshell32", "-ladvapi32"], check=True)
    return out


def rc_escape(s: str) -> str:
    return s.replace("\\", "\\\\").replace('"', '\\"')


def build_game_exe(exe_path: Path, name: str, version: str, package: str, icon_ico: Path | None) -> bool:
    cc, wr = mingw_compiler(), windres()
    if not cc or not wr or not icon_ico or not icon_ico.is_file():
        return False
    rc = exe_path.parent / "launcher.rc"
    ver = version or "1.0.0"
    ver_nums = [int(x) for x in re.findall(r"\d+", ver)[:4]]
    while len(ver_nums) < 4:
        ver_nums.append(0)
    vstr = ".".join(str(x) for x in ver_nums)
    content = f'''#include <windows.h>
1 ICON "{rc_escape(str(icon_ico.resolve()))}"
VS_VERSION_INFO VERSIONINFO
FILEVERSION {ver_nums[0]},{ver_nums[1]},{ver_nums[2]},{ver_nums[3]}
PRODUCTVERSION {ver_nums[0]},{ver_nums[1]},{ver_nums[2]},{ver_nums[3]}
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_APP
FILESUBTYPE 0x0L
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "APK2PC"
      VALUE "FileDescription", "{rc_escape(name)} (Quest PC Launcher)"
      VALUE "FileVersion", "{vstr}"
      VALUE "InternalName", "{rc_escape(package)}"
      VALUE "OriginalFilename", "{rc_escape(exe_path.name)}"
      VALUE "ProductName", "{rc_escape(name)}"
      VALUE "ProductVersion", "{vstr}"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
'''
    rc.write_text(content, encoding="utf-8")
    res = exe_path.parent / "launcher.res"
    tmp_exe = exe_path.parent / "launcher.tmp.exe"
    try:
        subprocess.run([wr, "-O", "coff", "-I", str(SRC_DIR), "-o", str(res), str(rc)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        subprocess.run([cc, "-municode", "-mwindows", "-O2", "-s", "-static",
                        "-DMINIZ_NO_ARCHIVE_WRITING_APIS", "-o", str(tmp_exe),
                        str(SRC_DIR / "launcher.c"), str(SRC_DIR / "miniz.c"), str(res),
                        "-lshlwapi", "-lshell32", "-ladvapi32"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        os.replace(tmp_exe, exe_path)
        return True
    except (subprocess.CalledProcessError, OSError):
        return False
    finally:
        rc.unlink(missing_ok=True)
        res.unlink(missing_ok=True)
        tmp_exe.unlink(missing_ok=True)


# --------------------------------------------------------------------------- #
# Conversion
# --------------------------------------------------------------------------- #
def safe_filename(name: str) -> str:
    name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', "_", name).strip(" .")
    return name[:80] or "Game"


def prepare_runtime(zip_path: Path, cli_path: Path | None = None) -> Path:
    """Install Venture's official portable Windows runtime into RUNTIME_DIR so
    all later conversions work without any network or Meta account."""
    if not zip_path.is_file():
        raise FileNotFoundError(f"Venture 便携包不存在：{zip_path}")
    tmp = ROOT / "runtime.tmp"
    if tmp.exists():
        shutil.rmtree(tmp)
    tmp.mkdir(parents=True)
    found_cli: Path | None = None
    with zipfile.ZipFile(zip_path) as z:
        for entry in z.infolist():
            if entry.is_dir():
                continue
            parts = Path(entry.filename).parts
            rel = Path(*parts[1:]) if parts and parts[0].lower() == "venture" else Path(entry.filename)
            dst = (tmp / rel).resolve()
            if not str(dst).startswith(str(tmp.resolve())):
                continue
            dst.parent.mkdir(parents=True, exist_ok=True)
            with z.open(entry) as src, dst.open("wb") as out:
                shutil.copyfileobj(src, out, 1024 * 1024)
            if dst.name.lower() == "venture-cli.exe":
                found_cli = dst
    cli = cli_path or found_cli
    if cli is None or not cli.is_file():
        raise FileNotFoundError(
            "未提供 venture-cli.exe。请把编译好的 venture-cli.exe 通过 --cli 传入。")
    shutil.copy2(cli, tmp / "venture-cli.exe")
    if RUNTIME_DIR.exists():
        shutil.rmtree(RUNTIME_DIR)
    tmp.rename(RUNTIME_DIR)
    return RUNTIME_DIR


def bundle_single_exe(exe_path: Path, stage_dir: Path, runtime_dir: Path, package: str) -> Path:
    """Append a ZIP of the full offline runtime + game to the launcher exe,
    followed by a 24-byte trailer recognized by launcher.c."""
    bundle_id = zlib.crc32(package.encode("utf-8")) & 0xFFFFFFFFFFFFFFFF
    zip_tmp = stage_dir.parent / f"{exe_path.stem}.bundle.zip"
    fixed = (2024, 1, 1, 0, 0, 0)
    with zipfile.ZipFile(zip_tmp, "w", allowZip64=True) as z:
        for f in sorted(stage_dir.rglob("*")):
            if not f.is_file() or f == exe_path:
                continue
            zi = zipfile.ZipInfo(f.relative_to(stage_dir).as_posix(), date_time=fixed)
            zi.compress_type = zipfile.ZIP_STORED
            z.writestr(zi, f.read_bytes())
        for f in sorted(runtime_dir.rglob("*")):
            if not f.is_file():
                continue
            zi = zipfile.ZipInfo("runtime/" + f.relative_to(runtime_dir).as_posix(), date_time=fixed)
            zi.compress_type = zipfile.ZIP_STORED
            with z.open(zi, "w") as out, f.open("rb") as src:
                shutil.copyfileobj(src, out, 1024 * 1024)
    zip_size = zip_tmp.stat().st_size
    trailer = BUNDLE_MAGIC + struct.pack("<QQ", zip_size, bundle_id)
    with exe_path.open("ab") as out:
        with zip_tmp.open("rb") as src:
            shutil.copyfileobj(src, out, 1024 * 1024)
        out.write(trailer)
    zip_tmp.unlink(missing_ok=True)
    return exe_path


def needs_android_2d(apk: Path) -> bool:
    """Detect whether the APK uses Android 2D-only UI classes that require
    Venture's Android 2D support (layoutlib).

    Venture's standard 3D OpenXR framework lacks certain Android 2D window/UI
    classes (listed in android-2d-index.txt). When a game's launch Activity
    touches one — e.g. android/view/WindowInsetsAnimationControlListener, the
    exact class ChinaWander crashed on — Venture refuses to start unless
    VENTURE_ANDROID_2D=1 is set and layoutlib is bundled. Checking these
    specific 2D-window markers avoids false positives on pure 3D VR games that
    merely reference camera2/Toast/etc. in their dex.
    """
    markers = (
        b"android/view/WindowInsetsAnimationControlListener",
        b"android/view/WindowInsetsController",
    )
    try:
        with zipfile.ZipFile(apk) as z:
            for name in z.namelist():
                if re.match(r"classes\d*\.dex$", name):
                    data = z.read(name)
                    if any(m in data for m in markers):
                        return True
    except (OSError, zipfile.BadZipFile):
        return False
    return False


def convert(apk: Path, out_root: Path | None, venture_cli: str | None,
            steamvr: bool, steam: str | None, obb_files: list[Path], no_copy: bool,
            single_file: bool = True, framework: str = "auto") -> dict:
    if not apk.is_file():
        raise FileNotFoundError(f"APK 不存在：{apk}")
    if single_file and not (RUNTIME_DIR / "venture-cli.exe").is_file():
        raise RuntimeError("离线运行时未就绪：先执行 python apk2pc.py prepare-runtime <Venture-windows64.zip> --cli <venture-cli.exe>")
    info = inspect_apk(str(apk))
    fw = info.framework if framework == "auto" else framework
    if fw not in ("quest", "openxr", "hvr", "generic"):
        raise ValueError(f"未知框架模式：{fw}（使用 auto|quest|openxr）")
    if fw == "hvr" or not info.has_arm64:
        raise RuntimeError(
            f"'{info.app_name}' 是 {fw} 框架 / arm64={info.has_arm64}；离线 PC 转换仅支持 arm64-v8a 的 Quest/OpenXR 包。")
    do_prepare = not (fw == "openxr" and not info.has_dex)
    android_2d = needs_android_2d(apk)
    title = safe_filename(info.app_name)
    target = (out_root or Path.cwd()) / f"{title}_PC"
    if target.exists():
        shutil.rmtree(target)
    game_dir = target / "game"
    game_dir.mkdir(parents=True, exist_ok=True)

    apk_name = "app.apk" if single_file else apk.name
    apk_rel = f"game/{apk_name}"
    apk_dst = game_dir / apk_name
    if not no_copy:
        shutil.copy2(apk, apk_dst)
    else:
        apk_dst = apk.resolve()

    copied_obbs = []
    for obb in obb_files:
        if not obb.is_file():
            raise FileNotFoundError(f"OBB 不存在：{obb}")
        shutil.copy2(obb, game_dir / obb.name)
        copied_obbs.append(obb.name)
    # Also pick up OBBs placed next to the APK by convention, including the
    # standard Android/obb layout: <apk_dir>/<package>/main.*.<package>.obb
    obb_dirs = [apk.parent, apk.parent / info.package]
    for pat in (f"main.*.{info.package}.obb", f"patch.*.{info.package}.obb"):
        for d in obb_dirs:
            if not d.is_dir():
                continue
            for obb in sorted(d.glob(pat)):
                if obb.name not in copied_obbs and not no_copy:
                    shutil.copy2(obb, game_dir / obb.name)
                    copied_obbs.append(obb.name)

    icon_png = prepare_icon(info, target)
    icon_ico = target / "icon.ico"
    exe_name = f"{title}.exe"
    exe_path = target / exe_name
    template = BIN_DIR / "launcher_x64.exe"
    custom = False
    if template.is_file():
        shutil.copy2(template, exe_path)
        custom = build_game_exe(exe_path, info.app_name, info.version_name, info.package, icon_ico)
    else:
        if not build_template():
            raise RuntimeError("没有预编译启动器模板，也无法调用 mingw 编译")
        shutil.copy2(template, exe_path)

    config = {
        "format": 1,
        "generator": "APK2PC",
        "app_name": info.app_name,
        "package": info.package,
        "version_name": info.version_name,
        "version_code": info.version_code,
        "apk": apk_rel,
        "icon": "icon.png",
        "venture_cli": "runtime/venture-cli.exe" if single_file else (venture_cli or ""),
        "steamvr": steamvr,
        "steamvr_hint": "",
        "obb_files": copied_obbs,
        "abis": info.abis,
        "framework": fw,
        "prepare": do_prepare,
        "android_2d": android_2d,
    }
    (target / "config.json").write_text(json.dumps(config, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    (target / "添加至SteamVR.bat").write_text(
        '@echo off\r\nchcp 65001 >nul\r\n"%~dp0' + exe_name + '" --add-steam\r\npause\r\n',
        encoding="utf-8")
    readme = f"""# {info.app_name} — PC 版启动器

由 APK2PC 从 `{apk.name}` 转换生成。

## 运行（无需登录 Meta）
双击 `{exe_name}`。首次运行会把 APK 离线导入 Venture，然后以本地（local）身份直接启动游戏；
全程使用 `venture-cli --offline`，不请求 Meta 账号、不联网下载游戏。
需要安装 Venture（https://github.com/Villagers654/Venture）以及可用的 OpenXR / SteamVR 运行时。

- 首次使用若提示找不到 Venture CLI：可设置环境变量 `VENTURE_CLI` 指向 `venture-cli.exe`，
  或运行 `{exe_name} --venture "C:\\...\\venture-cli.exe"`。
- 仅导入不启动：`{exe_name} --install`
- 查看元数据：`{exe_name} --info`
- 检查环境：`{exe_name} --check`

## 添加到 Steam / SteamVR
双击 `添加至SteamVR.bat`（或运行 `{exe_name} --add-steam`），会把本启动器写入 Steam 的非 Steam 游戏库，
并设置 OpenVR=1，SteamVR 会为其单独保存手柄绑定。完成后**重启 Steam**即可在库和 SteamVR 中看到。

## 文件
- `{apk_rel}` — 原始 APK
- `config.json` — 游戏配置（包名、版本、Venture 路径、SteamVR 开关）
- `icon.png` / `icon.ico` — 从 APK 提取的图标
- `launcher.log` / `venture-import.log` / `venture-game.log` — 运行日志

游戏信息：包名 `{info.package}`，版本 `{info.version_name or info.version_code or '未知'}`，ABI: {', '.join(info.abis) or '未知'}
"""
    (target / "README.txt").write_text(readme, encoding="utf-8")

    exe_for_steam = exe_path
    final_output = target
    if single_file:
        bundle_single_exe(exe_path, target, RUNTIME_DIR, info.package)
        final_exe = (out_root or Path.cwd()) / f"{title}_PC.exe"
        shutil.move(str(exe_path), str(final_exe))
        exe_for_steam = final_exe
        final_output = final_exe

    result = {
        "app_name": info.app_name,
        "package": info.package,
        "version": info.version_name or info.version_code,
        "abis": info.abis,
        "framework": fw,
        "prepare": do_prepare,
        "android_2d": android_2d,
        "output": str(final_output),
        "exe": str(exe_for_steam),
        "single_file": single_file,
        "custom_icon_exe": custom,
        "warnings": info.warnings,
    }
    if steamvr:
        try:
            result["steam"] = add_steam_shortcut(exe_for_steam, info.app_name, icon_png, steam)
        except Exception as e:
            result["steam_error"] = str(e)
    if single_file:
        shutil.rmtree(target, ignore_errors=True)
    return result


# --------------------------------------------------------------------------- #
# CLI
# --------------------------------------------------------------------------- #
def main() -> int:
    ap = argparse.ArgumentParser(description="APK2PC - 离线 APK→单文件 Windows PC 游戏转换器（免登录 + SteamVR）")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_rt = sub.add_parser("prepare-runtime", help="导入 Venture 离线运行时（一次准备，之后永久离线转换）")
    p_rt.add_argument("zip", help="Venture-windows64.zip 路径（或任意本地便携包）")
    p_rt.add_argument("--cli", help="编译好的 venture-cli.exe 路径（若 zip 内未包含）")

    p_ins = sub.add_parser("inspect", help="解析 APK 信息")
    p_ins.add_argument("apk")
    p_ins.add_argument("--framework", choices=["auto", "quest", "openxr", "hvr"], default="auto")

    p_conv = sub.add_parser("convert", help="把 APK 转换成可直接双击运行的单个 exe")
    p_conv.add_argument("apk")
    p_conv.add_argument("--framework", "--mode", dest="framework",
                        choices=["auto", "quest", "openxr"], default="auto",
                        help="指定 VR 框架模式（默认自动识别 quest / openxr）")
    p_conv.add_argument("-o", "--out", help="输出父目录（默认当前目录）")
    p_conv.add_argument("--venture", help="venture-cli.exe 路径（仅 --folder 模式使用）")
    p_conv.add_argument("--steamvr", dest="steamvr", action="store_true", default=True)
    p_conv.add_argument("--no-steamvr", dest="steamvr", action="store_false")
    p_conv.add_argument("--steam", help="Steam 安装目录（默认自动查找）")
    p_conv.add_argument("--obb", nargs="*", default=[], help="附加 OBB 文件")
    p_conv.add_argument("--no-copy", action="store_true", help="不复制 APK，仅引用原路径")
    p_conv.add_argument("--folder", action="store_true", help="输出文件夹而非单文件 exe（旧模式）")

    p_steam = sub.add_parser("install-steam", help="把已有单文件 exe 或 PC 目录加入 Steam/SteamVR")
    p_steam.add_argument("dir")
    p_steam.add_argument("--steam")

    sub.add_parser("build-template", help="重新编译通用 Windows 启动器模板（需 mingw-w64）")

    args = ap.parse_args()
    if args.cmd == "inspect":
        info = inspect_apk(args.apk)
        print(json.dumps({
            "app_name": info.app_name, "package": info.package,
            "version_name": info.version_name, "version_code": info.version_code,
            "min_sdk": info.min_sdk, "target_sdk": info.target_sdk,
            "abis": info.abis, "features": info.features,
            "icon_ref": info.icon_name, "has_icon": bool(info.icon_data),
            "obb_files": info.obb_files, "vr_launcher": info.vr_launcher,
            "framework": info.framework, "quest_compatible": info.quest_compatible,
            "has_arm64": info.has_arm64, "has_dex": info.has_dex,
            "warnings": info.warnings,
        }, ensure_ascii=False, indent=2))
        return 0
    if args.cmd == "prepare-runtime":
        rt = prepare_runtime(Path(args.zip), Path(args.cli) if args.cli else None)
        size_mb = sum(f.stat().st_size for f in rt.rglob("*") if f.is_file()) / 1048576
        print(f"离线运行时已就绪：{rt} ({size_mb:.1f} MB)")
        print("以后所有转换都不再需要联网、不需要 Meta 登录、不需要单独安装 Venture。")
        return 0
    if args.cmd == "build-template":
        print("已编译：", build_template())
        return 0
    if args.cmd == "install-steam":
        d = Path(args.dir)
        if d.is_file() and d.suffix.lower() == ".exe":
            name = d.stem[:-3] if d.stem.lower().endswith("_pc") else d.stem
            add_steam_shortcut(d, name, None, args.steam)
            return 0
        cfg = json.loads((d / "config.json").read_text(encoding="utf-8"))
        exes = [d / f"{safe_filename(cfg['app_name'])}.exe", *(d.glob("*.exe"))]
        exe = next((e for e in exes if e.is_file()), None)
        if not exe:
            raise FileNotFoundError(f"{d} 中没有启动器 exe")
        add_steam_shortcut(exe, cfg.get("app_name", exe.stem), d / "icon.png", args.steam)
        return 0
    if args.cmd == "convert":
        res = convert(Path(args.apk), Path(args.out) if args.out else None, args.venture,
                      args.steamvr, args.steam, [Path(p) for p in args.obb], args.no_copy,
                      single_file=not args.folder, framework=args.framework)
        print(f"转换完成：{res['app_name']} ({res['package']}) [framework={res['framework']}, prepare={res['prepare']}]")
        print(f"  输出：{res['output']}")
        if res["single_file"]:
            print("  这是单文件 exe：内含 APK + 完整 Venture 离线运行时，双击即可运行")
        print(f"  大小：{Path(res['exe']).stat().st_size / 1048576:.1f} MB")
        if res["custom_icon_exe"]:
            print("  已生成带游戏图标和版本信息的专属 exe")
        for w in res["warnings"]:
            print(f"  注意：{w}")
        if "steam_error" in res:
            print(f"  SteamVR 入库未完成：{res['steam_error']}（可稍后运行 {res['exe']} --add-steam）")
        return 0
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as e:
        print(f"错误：{e}", file=sys.stderr)
        sys.exit(1)
