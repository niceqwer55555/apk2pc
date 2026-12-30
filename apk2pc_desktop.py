#!/usr/bin/env python3
"""APK2PC 原生 Windows 桌面 GUI（纯标准库 ctypes + Win32 API，零外部依赖）。

提供真正的桌面窗口：选择/拖放 APK、解析元数据、配置框架与输出、后台异步转换、
实时日志、打开输出目录、加入 SteamVR。全部业务逻辑复用 apk2pc.py。
"""
from __future__ import annotations

import contextlib
import ctypes
import importlib.util
import io
import os
import queue
import re
import sys
import threading
import time
import traceback
from ctypes import wintypes
from pathlib import Path

FROZEN = getattr(sys, "frozen", False)
if FROZEN:
    # In a packaged exe, bundled resources live in _MEIPASS while the user's
    # exe (and its output folder) stays next to the original double-clicked file.
    ROOT = Path(getattr(sys, "_MEIPASS", Path(sys.executable).resolve().parent))
    EXE_DIR = Path(os.environ.get("APK2PC_EXE_DIR", str(Path(sys.executable).resolve().parent)))
else:
    ROOT = Path(__file__).resolve().parent
    EXE_DIR = ROOT
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "src"))
from apk_meta import inspect_apk  # noqa: E402

_spec = importlib.util.spec_from_file_location("apk2pc_core", ROOT / "apk2pc.py")
core = importlib.util.module_from_spec(_spec)  # type: ignore[arg-type]
sys.modules["apk2pc_core"] = core
_spec.loader.exec_module(core)  # type: ignore[union-attr]
if not (core.RUNTIME_DIR / "venture-cli.exe").is_file():
    _alt = ROOT / "apk2pc"
    if (_alt / "runtime" / "venture-cli.exe").is_file():
        core.ROOT = _alt
        core.BIN_DIR = _alt / "bin"
        core.RUNTIME_DIR = _alt / "runtime"

OUTPUT_DIR = EXE_DIR / "output"

user32 = ctypes.WinDLL("user32", use_last_error=True)
gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
comdlg32 = ctypes.WinDLL("comdlg32", use_last_error=True)
shell32 = ctypes.WinDLL("shell32", use_last_error=True)
ole32 = ctypes.WinDLL("ole32", use_last_error=True)
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

# --- Win32 constants ---
WM_CREATE, WM_DESTROY, WM_COMMAND, WM_TIMER, WM_SETFONT, WM_SETTEXT, WM_GETTEXT, \
    WM_GETTEXTLENGTH, WM_CLOSE = 0x0001, 0x0002, 0x0111, 0x0113, 0x0030, 0x000C, 0x000D, 0x000E, 0x0010
WM_DROPFILES = 0x0233
EM_SETSEL, EM_REPLACESEL, EM_SCROLLCARET = 0x00B1, 0x00C2, 0x00B7
CBS_DROPDOWNLIST, CB_ADDSTRING, CB_SETCURSEL, CB_GETCURSEL = 0x0003, 0x0143, 0x014E, 0x0147
BN_CLICKED = 0
SW_SHOW, SW_SHOWNORMAL = 5, 1
WS_OVERLAPPEDWINDOW = 0x00CF0000
WS_VISIBLE = 0x10000000
WS_CHILD = 0x40000000
WS_TABSTOP = 0x00010000
WS_VSCROLL = 0x00200000
WS_BORDER = 0x00800000
ES_LEFT = 0x0000
ES_AUTOHSCROLL = 0x0080
ES_MULTILINE = 0x0004
ES_READONLY = 0x0800
ES_AUTOVSCROLL = 0x0040
BS_PUSHBUTTON = 0x0000
BS_AUTOCHECKBOX = 0x0003
BS_GROUPBOX = 0x0007
BS_DEFPUSHBUTTON = 0x0001
SS_LEFT = 0x0000
SS_SIMPLE = 0x000B
IDI_APPLICATION = 32512
IDC_ARROW = 32512
COLOR_WINDOW = 5
COLOR_BTNFACE = 15
BIF_RETURNONLYFSDIRS = 0x0001
BIF_NEWDIALOGSTYLE = 0x0040
MAX_PATH = 260

# --- Control IDs ---
ID_APK, ID_BROWSE, ID_INSPECT = 1001, 1002, 1003
ID_INFO, ID_FRAMEWORK, ID_OUTDIR, ID_OUTBROWSE = 1004, 1005, 1006, 1007
ID_SINGLE, ID_STEAMVR, ID_CONVERT = 1008, 1009, 1010
ID_LOG, ID_STATUS, ID_FOLDER, ID_STEAM = 1011, 1012, 1013, 1014

# --- Structures ---
class WNDCLASSEXW(ctypes.Structure):
    _fields_ = [
        ("cbSize", wintypes.UINT), ("style", wintypes.UINT),
        ("lpfnWndProc", ctypes.c_void_p), ("cbClsExtra", ctypes.c_int),
        ("cbWndExtra", ctypes.c_int), ("hInstance", wintypes.HINSTANCE),
        ("hIcon", wintypes.HICON), ("hCursor", wintypes.HANDLE),
        ("hbrBackground", wintypes.HBRUSH), ("lpszMenuName", wintypes.LPCWSTR),
        ("lpszClassName", wintypes.LPCWSTR), ("hIconSm", wintypes.HICON),
    ]


class OPENFILENAMEW(ctypes.Structure):
    _fields_ = [
        ("lStructSize", wintypes.DWORD), ("hwndOwner", wintypes.HWND),
        ("hInstance", wintypes.HINSTANCE), ("lpstrFilter", wintypes.LPCWSTR),
        ("lpstrCustomFilter", wintypes.LPWSTR), ("nMaxCustFilter", wintypes.DWORD),
        ("nFilterIndex", wintypes.DWORD), ("lpstrFile", wintypes.LPWSTR),
        ("nMaxFile", wintypes.DWORD), ("lpstrFileTitle", wintypes.LPWSTR),
        ("nMaxFileTitle", wintypes.DWORD), ("lpstrInitialDir", wintypes.LPCWSTR),
        ("lpstrTitle", wintypes.LPCWSTR), ("Flags", wintypes.DWORD),
        ("nFileOffset", wintypes.WORD), ("nFileExtension", wintypes.WORD),
        ("lpstrDefExt", wintypes.LPCWSTR), ("lCustData", wintypes.LPARAM),
        ("lpfnHook", ctypes.c_void_p), ("lpTemplateName", wintypes.LPCWSTR),
        ("pvReserved", ctypes.c_void_p), ("dwReserved", wintypes.DWORD),
        ("FlagsEx", wintypes.DWORD),
    ]


class BROWSEINFOW(ctypes.Structure):
    _fields_ = [
        ("hwndOwner", wintypes.HWND), ("pidlRoot", ctypes.c_void_p),
        ("pszDisplayName", wintypes.LPWSTR), ("lpszTitle", wintypes.LPCWSTR),
        ("ulFlags", wintypes.UINT), ("lpfn", ctypes.c_void_p),
        ("lParam", wintypes.LPARAM), ("iImage", ctypes.c_int),
    ]


# --- Prototypes (critical on 64-bit) ---
LRESULT = ctypes.c_ssize_t
UINT_PTR = ctypes.c_size_t
WNDPROC = ctypes.WINFUNCTYPE(LRESULT, wintypes.HWND, wintypes.UINT,
                             wintypes.WPARAM, wintypes.LPARAM)
user32.RegisterClassExW.argtypes = [ctypes.POINTER(WNDCLASSEXW)]
user32.RegisterClassExW.restype = wintypes.ATOM
user32.CreateWindowExW.argtypes = [
    wintypes.DWORD, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.DWORD,
    ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
    wintypes.HWND, wintypes.HMENU, wintypes.HINSTANCE, wintypes.LPVOID,
]
user32.CreateWindowExW.restype = wintypes.HWND
user32.DefWindowProcW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.DefWindowProcW.restype = LRESULT
user32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.SendMessageW.restype = LRESULT
user32.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
user32.PostMessageW.restype = wintypes.BOOL
user32.GetMessageW.argtypes = [ctypes.POINTER(wintypes.MSG), wintypes.HWND, wintypes.UINT, wintypes.UINT]
user32.GetMessageW.restype = wintypes.BOOL
user32.TranslateMessage.argtypes = [ctypes.POINTER(wintypes.MSG)]
user32.DispatchMessageW.argtypes = [ctypes.POINTER(wintypes.MSG)]
user32.ShowWindow.argtypes = [wintypes.HWND, ctypes.c_int]
user32.UpdateWindow.argtypes = [wintypes.HWND]
user32.SetTimer.argtypes = [wintypes.HWND, UINT_PTR, wintypes.UINT, ctypes.c_void_p]
user32.SetTimer.restype = UINT_PTR
user32.KillTimer.argtypes = [wintypes.HWND, UINT_PTR]
user32.LoadIconW.argtypes = [wintypes.HINSTANCE, wintypes.LPCWSTR]
user32.LoadIconW.restype = wintypes.HICON
user32.LoadCursorW.argtypes = [wintypes.HINSTANCE, wintypes.LPCWSTR]
user32.LoadCursorW.restype = wintypes.HANDLE
user32.GetSysColorBrush.argtypes = [ctypes.c_int]
user32.GetSysColorBrush.restype = wintypes.HBRUSH
shell32.DragAcceptFiles.argtypes = [wintypes.HWND, wintypes.BOOL]
shell32.DragQueryFileW.argtypes = [wintypes.HANDLE, wintypes.UINT, wintypes.LPWSTR, wintypes.UINT]
shell32.DragQueryFileW.restype = wintypes.UINT
shell32.DragFinish.argtypes = [wintypes.HANDLE]
user32.GetDlgItem.argtypes = [wintypes.HWND, ctypes.c_int]
user32.GetDlgItem.restype = wintypes.HWND
kernel32.GetModuleHandleW.argtypes = [wintypes.LPCWSTR]
kernel32.GetModuleHandleW.restype = wintypes.HMODULE
user32.PostQuitMessage.argtypes = [ctypes.c_int]
user32.IsDlgButtonChecked.argtypes = [wintypes.HWND, ctypes.c_int]
user32.IsDlgButtonChecked.restype = wintypes.UINT
user32.CheckDlgButton.argtypes = [wintypes.HWND, ctypes.c_int, wintypes.UINT]
user32.MessageBoxW.argtypes = [wintypes.HWND, wintypes.LPCWSTR, wintypes.LPCWSTR, wintypes.UINT]
user32.SetForegroundWindow.argtypes = [wintypes.HWND]
gdi32.CreateFontW.argtypes = [ctypes.c_int] * 5 + [wintypes.DWORD] * 8 + [wintypes.LPCWSTR]
gdi32.CreateFontW.restype = wintypes.HFONT
comdlg32.GetOpenFileNameW.argtypes = [ctypes.POINTER(OPENFILENAMEW)]
comdlg32.GetOpenFileNameW.restype = wintypes.BOOL
shell32.SHBrowseForFolderW.argtypes = [ctypes.POINTER(BROWSEINFOW)]
shell32.SHBrowseForFolderW.restype = ctypes.c_void_p
shell32.SHGetPathFromIDListW.argtypes = [ctypes.c_void_p, wintypes.LPWSTR]
shell32.SHGetPathFromIDListW.restype = wintypes.BOOL
ole32.CoTaskMemFree.argtypes = [ctypes.c_void_p]

# --- Runtime state ---
UI_QUEUE: "queue.Queue[tuple]" = queue.Queue()
STATE = {"hwnd": None, "font": None, "running": False, "result": None,
         "hCombo": None, "hStatus": None, "hInfo": None, "hLog": None}

FRAMEWORKS = [("自动识别（推荐）", "auto"), ("Quest 模式", "quest"), ("OpenXR 模式", "openxr")]


def set_text(hwnd, s: str) -> None:
    buf = ctypes.create_unicode_buffer(s)
    user32.SendMessageW(hwnd, WM_SETTEXT, 0, ctypes.addressof(buf))


def get_text(hwnd) -> str:
    n = user32.SendMessageW(hwnd, WM_GETTEXTLENGTH, 0, 0)
    buf = ctypes.create_unicode_buffer(n + 1)
    user32.SendMessageW(hwnd, WM_GETTEXT, n + 1, ctypes.addressof(buf))
    return buf.value


def append_text(hwnd, s: str, limit_lines: int = 600) -> None:
    user32.SendMessageW(hwnd, EM_SETSEL, -1, -1)
    buf = ctypes.create_unicode_buffer(s + "\r\n")
    user32.SendMessageW(hwnd, EM_REPLACESEL, 0, ctypes.addressof(buf))
    user32.SendMessageW(hwnd, EM_SCROLLCARET, 0, 0)


def make_ctrl(parent, cls: str, text: str, x, y, w, h, cid, style=WS_CHILD | WS_VISIBLE):
    return user32.CreateWindowExW(0, cls, text, style, x, y, w, h, parent,
                                  ctypes.c_void_p(cid), None, None)


def pick_open_file(hwnd) -> str:
    buf = ctypes.create_unicode_buffer(1024)
    ofn = OPENFILENAMEW()
    ofn.lStructSize = ctypes.sizeof(OPENFILENAMEW)
    ofn.hwndOwner = hwnd
    ofn.lpstrFilter = "APK 文件 (*.apk)\0*.apk\0所有文件 (*.*)\0*.*\0"
    ofn.lpstrFile = ctypes.cast(buf, wintypes.LPWSTR)
    ofn.nMaxFile = 1024
    ofn.lpstrTitle = "选择 APK 文件"
    ofn.Flags = 0x00000008 | 0x00001000  # OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST
    if comdlg32.GetOpenFileNameW(ctypes.byref(ofn)):
        return buf.value
    return ""


def pick_folder(hwnd) -> str:
    bi = BROWSEINFOW()
    bi.hwndOwner = hwnd
    bi.lpszTitle = "选择输出目录"
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE
    pidl = shell32.SHBrowseForFolderW(ctypes.byref(bi))
    if not pidl:
        return ""
    buf = ctypes.create_unicode_buffer(MAX_PATH)
    ok = shell32.SHGetPathFromIDListW(pidl, buf)
    ole32.CoTaskMemFree(pidl)
    return buf.value if ok else ""


def runtime_summary() -> str:
    ready = (core.RUNTIME_DIR / "venture-cli.exe").is_file()
    size = sum(f.stat().st_size for f in core.RUNTIME_DIR.rglob("*") if f.is_file()) / 1048576 \
        if core.RUNTIME_DIR.is_dir() else 0
    tpl = "就绪" if (core.BIN_DIR / "launcher_x64.exe").is_file() else "缺失"
    return (f"离线运行时：{'已就绪' if ready else '未就绪'}（{size:.1f} MB）   |   "
            f"启动器模板：{tpl}   |   免登录 Meta · 全程离线")


def clean_path(raw: str) -> str:
    """清洗路径输入：去引号/空白，并容错修复误输入的多余盘符前缀（如 AF:\\... -> F:\\...）。"""
    s = raw.strip().strip('"').strip("'").strip()
    if not s:
        return ""
    m = re.match(r"^([A-Za-z]+)(:[\\/].*)$", s)
    if m and len(m.group(1)) > 1:
        letters = m.group(1)
        tail = m.group(2)
        # 从右往左尝试每个字母作为盘符，优先返回实际存在的路径
        for i in range(len(letters) - 1, -1, -1):
            cand = letters[i] + tail
            if Path(cand).exists():
                return cand
        # 都不存在时取最后一个字母作为盘符（最常见的真实盘符）
        return letters[-1] + tail
    return s


def do_inspect(hwnd, apk: str) -> None:
    apk = clean_path(apk)
    if apk and hwnd:
        edit = user32.GetDlgItem(hwnd, ID_APK)
        if edit and get_text(edit) != apk:
            set_text(edit, apk)
    if not apk:
        set_text(STATE["hInfo"], "请先选择或输入 APK 路径。")
        return
    try:
        info = inspect_apk(apk)
        lines = [
            f"应用名称：{info.app_name or '(未命名)'}",
            f"包名：{info.package}",
            f"版本：{info.version_name or info.version_code or '-'}",
            f"识别框架：{info.framework}    ARM64：{'是' if info.has_arm64 else '否'}    DEX：{'有' if info.has_dex else '无'}",
            f"ABI：{', '.join(info.abis) or '-'}    SDK：{info.min_sdk or '?'} / {info.target_sdk or '?'}",
            f"VR 启动器：{'是' if info.vr_launcher else '否'}    APK 大小：{Path(apk).stat().st_size/1048576:.1f} MB",
        ]
        if info.warnings:
            lines.append("注意：" + "；".join(info.warnings))
        if info.framework == "hvr" or not info.has_arm64:
            lines.append(">>> 该包非 arm64 或为华为 VR 框架，无法转换为 PC 版。")
        set_text(STATE["hInfo"], "\r\n".join(lines))
        UI_QUEUE.put(("log", f"[信息] 已解析：{info.app_name} | {info.package} | framework={info.framework}"))
    except Exception as e:
        set_text(STATE["hInfo"], f"解析失败：{e}")
        UI_QUEUE.put(("log", f"[错误] 解析失败：{e}"))


class QueueWriter(io.TextIOBase):
    def write(self, s: str) -> int:
        for line in s.rstrip("\r\n").splitlines():
            if line.strip():
                UI_QUEUE.put(("log", line))
        return len(s)

    def flush(self) -> None:
        pass


def do_convert(hwnd, opts: dict) -> None:
    apk = Path(opts["apk"])
    out_dir = Path(opts["out_dir"]) if opts["out_dir"] else OUTPUT_DIR
    out_dir.mkdir(parents=True, exist_ok=True)
    UI_QUEUE.put(("state", ("running", "正在转换，请稍候...")))
    UI_QUEUE.put(("log", f"[信息] 开始转换：{apk}"))
    UI_QUEUE.put(("log", f"[信息] 输出目录：{out_dir}"))
    try:
        UI_QUEUE.put(("log", "[信息] 正在解析 APK 元数据..."))
        info = inspect_apk(str(apk))
        fw = info.framework if opts["framework"] == "auto" else opts["framework"]
        UI_QUEUE.put(("log", f"[信息] 识别：{info.app_name} | {info.package} | framework={fw} | arm64={info.has_arm64}"))
        if fw == "hvr" or not info.has_arm64:
            raise RuntimeError(f"'{info.app_name}' 是 {fw} 框架 / arm64={info.has_arm64}，仅支持 arm64-v8a 的 Quest/OpenXR 包。")
        UI_QUEUE.put(("log", "[信息] 正在打包 Venture 离线运行时（约 162 MB，请稍候）..."))
        t0 = time.time()
        writer = QueueWriter()
        with contextlib.redirect_stdout(writer), contextlib.redirect_stderr(writer):
            res = core.convert(apk, out_dir, None, opts["steamvr"], None, [], False,
                               single_file=opts["single_file"], framework=opts["framework"])
        size_mb = Path(res["exe"]).stat().st_size / 1048576
        for w in res["warnings"]:
            UI_QUEUE.put(("log", f"[注意] {w}"))
        if "steam_error" in res:
            UI_QUEUE.put(("log", f"[提示] SteamVR 入库未完成：{res['steam_error']}"))
        UI_QUEUE.put(("log", f"[完成] 用时 {time.time()-t0:.1f} 秒 · {size_mb:.1f} MB · {res['output']}"))
        UI_QUEUE.put(("result", res))
        UI_QUEUE.put(("state", ("done", "转换完成")))
    except Exception as e:
        UI_QUEUE.put(("log", f"[错误] {e}"))
        UI_QUEUE.put(("log", traceback.format_exc().strip()))
        UI_QUEUE.put(("state", ("error", f"转换失败：{e}")))
    finally:
        STATE["running"] = False


def on_command(hwnd, cid: int, code: int) -> None:
    if cid in (ID_BROWSE, ID_INSPECT, ID_CONVERT, ID_OUTBROWSE, ID_FOLDER, ID_STEAM):
        if code != BN_CLICKED:
            return
    if cid == ID_BROWSE:
        p = pick_open_file(hwnd)
        if p:
            set_text(user32.GetDlgItem(hwnd, ID_APK), p)
            do_inspect(hwnd, p)
    elif cid == ID_INSPECT:
        do_inspect(hwnd, get_text(user32.GetDlgItem(hwnd, ID_APK)))
    elif cid == ID_OUTBROWSE:
        p = pick_folder(hwnd)
        if p:
            set_text(user32.GetDlgItem(hwnd, ID_OUTDIR), p)
    elif cid == ID_CONVERT:
        if STATE["running"]:
            return
        apk = clean_path(get_text(user32.GetDlgItem(hwnd, ID_APK)))
        if apk != get_text(user32.GetDlgItem(hwnd, ID_APK)):
            set_text(user32.GetDlgItem(hwnd, ID_APK), apk)
        if not apk or not Path(apk).is_file():
            user32.MessageBoxW(hwnd, "请先选择一个有效的 APK 文件。", "APK2PC", 0x40)
            return
        if not (core.RUNTIME_DIR / "venture-cli.exe").is_file():
            user32.MessageBoxW(hwnd, "离线运行时未就绪（缺少 runtime/venture-cli.exe）。", "APK2PC", 0x10)
            return
        idx = user32.SendMessageW(STATE["hCombo"], CB_GETCURSEL, 0, 0)
        framework = FRAMEWORKS[idx][1] if 0 <= idx < len(FRAMEWORKS) else "auto"
        opts = {
            "apk": apk,
            "out_dir": get_text(user32.GetDlgItem(hwnd, ID_OUTDIR)).strip(),
            "framework": framework,
            "single_file": bool(user32.IsDlgButtonChecked(hwnd, ID_SINGLE)),
            "steamvr": bool(user32.IsDlgButtonChecked(hwnd, ID_STEAMVR)),
        }
        STATE["running"] = True
        STATE["result"] = None
        set_text(STATE["hLog"], "")
        threading.Thread(target=do_convert, args=(hwnd, opts), daemon=True).start()
    elif cid in (ID_FOLDER, ID_STEAM):
        res = STATE["result"]
        if not res:
            return
        target = res["output"]
        if cid == ID_FOLDER:
            p = Path(target)
            os.startfile(str(p if p.is_dir() else p.parent))
        else:
            try:
                exe = Path(res["exe"])
                name = exe.stem[:-3] if exe.stem.lower().endswith("_pc") else exe.stem
                core.add_steam_shortcut(exe, name, None, None)
                UI_QUEUE.put(("log", "[完成] 已加入 Steam / SteamVR，请重启 Steam。"))
                user32.MessageBoxW(hwnd, "已加入 Steam / SteamVR，请重启 Steam 生效。", "APK2PC", 0x40)
            except Exception as e:
                user32.MessageBoxW(hwnd, f"加入 SteamVR 失败：{e}", "APK2PC", 0x10)


def drain_queue() -> None:
    while True:
        try:
            kind, payload = UI_QUEUE.get_nowait()
        except queue.Empty:
            break
        if kind == "log":
            append_text(STATE["hLog"], payload)
        elif kind == "state":
            st, text = payload
            set_text(STATE["hStatus"], f"状态：{text}")
        elif kind == "result":
            STATE["result"] = payload
        # 完成后启用按钮状态由 running 标志控制，无需额外控件


def wnd_proc(hwnd, msg, wparam, lparam):
    if msg == WM_CREATE:
        font = gdi32.CreateFontW(-13, 0, 0, 0, 400, 0, 0, 0, 134, 0, 0, 0, 0, "Microsoft YaHei")
        STATE["font"] = font
        mono = gdi32.CreateFontW(-12, 0, 0, 0, 400, 0, 0, 0, 134, 0, 0, 0, 0, "Consolas")

        def c(cls, text, x, y, w, h, cid, style=WS_CHILD | WS_VISIBLE):
            hctrl = make_ctrl(hwnd, cls, text, x, y, w, h, cid, style)
            user32.SendMessageW(hctrl, WM_SETFONT, mono if cid == ID_LOG else font, True)
            return hctrl

        c("STATIC", "APK2PC · 离线 APK → 单文件 Windows PC 游戏转换器", 18, 14, 860, 26, 1015)
        STATE["hStatus"] = c("STATIC", "状态：" + runtime_summary(), 18, 44, 860, 22, ID_STATUS)

        c("STATIC", "APK 文件（拖入或选择）：", 18, 78, 200, 22, 1016)
        c("EDIT", "", 18, 102, 660, 26, ID_APK, WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL)
        c("BUTTON", "浏览...", 688, 102, 88, 26, ID_BROWSE, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON)
        c("BUTTON", "解析", 784, 102, 88, 26, ID_INSPECT, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON)

        c("BUTTON", "游戏信息", 18, 140, 854, 156, 1017, WS_CHILD | WS_VISIBLE | BS_GROUPBOX)
        STATE["hInfo"] = c("EDIT", "尚未选择 APK。选择后点击「解析」查看应用名、包名、框架、ABI 与图标信息。",
                           30, 166, 830, 120, ID_INFO,
                           WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL)

        c("BUTTON", "转换设置", 18, 308, 854, 128, 1018, WS_CHILD | WS_VISIBLE | BS_GROUPBOX)
        c("STATIC", "框架模式：", 30, 334, 90, 22, 1019)
        combo = c("COMBOBOX", "", 120, 332, 200, 24, ID_FRAMEWORK,
                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL)
        STATE["hCombo"] = combo
        for label, _ in FRAMEWORKS:
            _buf = ctypes.create_unicode_buffer(label)
            user32.SendMessageW(combo, CB_ADDSTRING, 0, ctypes.addressof(_buf))
        user32.SendMessageW(combo, CB_SETCURSEL, 0, 0)
        c("STATIC", "输出目录（留空默认 output）：", 340, 334, 230, 22, 1020)
        c("EDIT", str(OUTPUT_DIR), 340, 358, 430, 24, ID_OUTDIR,
          WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | ES_LEFT | ES_AUTOHSCROLL)
        c("BUTTON", "浏览...", 780, 358, 80, 24, ID_OUTBROWSE, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON)
        c("BUTTON", "单文件 exe（推荐）", 30, 386, 180, 24, ID_SINGLE, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX)
        user32.CheckDlgButton(hwnd, ID_SINGLE, 1)
        c("BUTTON", "加入 Steam / SteamVR", 220, 386, 200, 24, ID_STEAMVR,
          WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX)
        user32.CheckDlgButton(hwnd, ID_STEAMVR, 1)

        c("BUTTON", "开始转换", 18, 448, 854, 40, ID_CONVERT,
          WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON)
        c("STATIC", "转换日志：", 18, 500, 200, 22, 1021)
        STATE["hLog"] = c("EDIT", "APK2PC 桌面版已就绪。选择 APK 后点击「开始转换」，日志将实时显示在这里。\r\n",
                          18, 524, 854, 158, ID_LOG,
                          WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL)
        c("BUTTON", "打开输出文件夹", 18, 692, 170, 28, ID_FOLDER, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON)
        c("BUTTON", "加入 SteamVR", 200, 692, 150, 28, ID_STEAM, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON)

        shell32.DragAcceptFiles(hwnd, True)
        user32.SetTimer(hwnd, 1, 100, None)
        return 0

    if msg == WM_COMMAND:
        on_command(hwnd, wparam & 0xFFFF, wparam >> 16)
        return 0

    if msg == WM_TIMER:
        drain_queue()
        return 0

    if msg == WM_DROPFILES:
        hdrop = wintypes.HANDLE(lparam)
        count = shell32.DragQueryFileW(hdrop, 0xFFFFFFFF, None, 0)
        if count:
            buf = ctypes.create_unicode_buffer(1024)
            shell32.DragQueryFileW(hdrop, 0, buf, 1024)
            p = buf.value
            set_text(user32.GetDlgItem(hwnd, ID_APK), p)
            do_inspect(hwnd, p)
        shell32.DragFinish(hdrop)
        return 0

    if msg == WM_DESTROY:
        user32.KillTimer(hwnd, 1)
        user32.PostQuitMessage(0)
        return 0

    return user32.DefWindowProcW(hwnd, msg, wparam, lparam)


def main() -> int:
    hinstance = kernel32.GetModuleHandleW(None)
    wnd_proc_ref = WNDPROC(wnd_proc)  # 保持引用避免被 GC
    cls = WNDCLASSEXW()
    cls.cbSize = ctypes.sizeof(WNDCLASSEXW)
    cls.style = 0
    cls.lpfnWndProc = ctypes.cast(wnd_proc_ref, ctypes.c_void_p)
    cls.hInstance = hinstance
    cls.hIcon = user32.LoadIconW(None, wintypes.LPCWSTR(IDI_APPLICATION))
    cls.hCursor = user32.LoadCursorW(None, wintypes.LPCWSTR(IDC_ARROW))
    cls.hbrBackground = user32.GetSysColorBrush(COLOR_BTNFACE)
    cls.lpszClassName = "APK2PCDesktopGUI"
    atom = user32.RegisterClassExW(ctypes.byref(cls))
    if not atom:
        print("窗口类注册失败：", ctypes.get_last_error(), file=sys.stderr)
        return 1

    OUTPUT_DIR.mkdir(parents=True, exist_ok=True)
    hwnd = user32.CreateWindowExW(
        0, "APK2PCDesktopGUI", "APK2PC · 离线 PC 转换器",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        100, 80, 900, 760, None, None, hinstance, None,
    )
    if not hwnd:
        print("窗口创建失败：", ctypes.get_last_error(), file=sys.stderr)
        return 1
    STATE["hwnd"] = hwnd
    user32.ShowWindow(hwnd, SW_SHOWNORMAL)
    user32.UpdateWindow(hwnd)
    user32.SetForegroundWindow(hwnd)

    msg = wintypes.MSG()
    while user32.GetMessageW(ctypes.byref(msg), None, 0, 0) != 0:
        user32.TranslateMessage(ctypes.byref(msg))
        user32.DispatchMessageW(ctypes.byref(msg))
    return 0


if __name__ == "__main__":
    sys.exit(main())
