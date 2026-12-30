"""Pure-Python Android APK metadata reader (binary AXML + resources.arsc).

No external tools (aapt/androguard) are required, so the converter runs on a
fresh Windows install with just Python 3.
"""
from __future__ import annotations

import os
import re
import struct
import zipfile
from dataclasses import dataclass, field

RES_STRING_POOL_TYPE = 0x0001
RES_TABLE_TYPE = 0x0002
RES_XML_TYPE = 0x0003
RES_XML_START_NAMESPACE_TYPE = 0x0100
RES_XML_END_NAMESPACE_TYPE = 0x0101
RES_XML_START_ELEMENT_TYPE = 0x0102
RES_XML_END_ELEMENT_TYPE = 0x0103
RES_XML_CDATA_TYPE = 0x0104
RES_XML_RESOURCE_MAP_TYPE = 0x0180
RES_TABLE_PACKAGE_TYPE = 0x0200
RES_TABLE_TYPE_TYPE = 0x0201
RES_TABLE_TYPE_SPEC_TYPE = 0x0202

TYPE_STRING = 0x03
TYPE_REFERENCE = 0x01
TYPE_DEC = 0x10
TYPE_HEX = 0x11
TYPE_BOOL = 0x12


def _u16(buf: bytes, off: int) -> int:
    return struct.unpack_from("<H", buf, off)[0]


def _u32(buf: bytes, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def _chunk(buf: bytes, off: int) -> tuple[int, int, int]:
    """Return (type, header_size, total_size)."""
    return _u16(buf, off), _u16(buf, off + 2), _u32(buf, off + 4)


def _varint(buf: bytes, off: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while True:
        b = buf[off]
        off += 1
        result |= (b & 0x7F) << shift
        if not (b & 0x80):
            return result, off
        shift += 7


class StringPool:
    def __init__(self):
        self.strings: list[str] = []

    def get(self, index: int) -> str:
        return self.strings[index] if 0 <= index < len(self.strings) else ""


def parse_string_pool(buf: bytes, off: int, size: int) -> StringPool:
    pool = StringPool()
    ctype, hsize, _ = _chunk(buf, off)
    if ctype != RES_STRING_POOL_TYPE or hsize < 28:
        return pool
    count = _u32(buf, off + 8)
    style_count = _u32(buf, off + 12)
    flags = _u32(buf, off + 16)
    strings_start = _u32(buf, off + 20)
    utf8 = bool(flags & 0x100)
    offsets = [ _u32(buf, off + hsize + 4 * i) for i in range(min(count, (size - hsize) // 4)) ]
    base = off + strings_start
    limit = off + size
    for rel in offsets:
        p = base + rel
        if p >= limit:
            pool.strings.append("")
            continue
        try:
            if utf8:
                _, p = _varint(buf, p)  # utf16 length (code units)
                n, p = _varint(buf, p)  # utf8 byte length
                end = min(p + n, limit)
                pool.strings.append(buf[p:end].decode("utf-8", "replace"))
            else:
                n = _u16(buf, p)
                if n & 0x8000:
                    n = ((n & 0x7FFF) << 16) | _u16(buf, p + 2)
                    p += 4
                else:
                    p += 2
                end = min(p + n * 2, limit)
                pool.strings.append(buf[p:end].decode("utf-16-le", "replace"))
        except (IndexError, struct.error):
            pool.strings.append("")
    return pool


@dataclass
class Attr:
    ns: str
    name: str
    raw: str
    data_type: int
    data: int
    resource_id: int = 0


@dataclass
class Element:
    name: str
    attrs: dict[str, Attr] = field(default_factory=dict)
    children: list[Element] = field(default_factory=list)

    def attr(self, name: str) -> Attr | None:
        return self.attrs.get(name)


def _attr_key(ns: str, name: str) -> str:
    return f"{ns}:{name}" if ns else name


def _short_ns(ns: str) -> str:
    """Normalise full namespace URIs (AAPT2) to the short prefix used by lookups."""
    if not ns:
        return ns
    if "schemas.android.com/apk/res/android" in ns:
        return "android"
    if "schemas.horizonos" in ns:
        return "horizonos"
    return ns


def parse_axml(buf: bytes) -> Element | None:
    ctype, hsize, size = _chunk(buf, 0)
    if ctype != RES_XML_TYPE:
        return None
    pool = StringPool()
    res_map: list[int] = []
    off = hsize
    limit = min(len(buf), size)
    root: Element | None = None
    stack: list[Element] = []
    pending_cdata = ""
    while off + 8 <= limit:
        ctype, chsize, csize = _chunk(buf, off)
        if csize < 8 or off + csize > limit:
            break
        if ctype == RES_STRING_POOL_TYPE:
            pool = parse_string_pool(buf, off, csize)
        elif ctype == RES_XML_RESOURCE_MAP_TYPE:
            n = (csize - chsize) // 4
            res_map = [_u32(buf, off + chsize + 4 * i) for i in range(n)]
        elif ctype == RES_XML_START_ELEMENT_TYPE:
            ns = pool.get(_u32(buf, off + chsize))
            name = pool.get(_u32(buf, off + chsize + 4))
            attr_start = _u16(buf, off + chsize + 8)
            attr_size = _u16(buf, off + chsize + 10)
            attr_count = _u16(buf, off + chsize + 12)
            el = Element(name)
            aoff = off + chsize + attr_start
            for i in range(attr_count):
                p = aoff + i * attr_size
                if p + 20 > off + csize:
                    break
                ans_idx = _u32(buf, p)
                aname_idx = _u32(buf, p + 4)
                raw_idx = _u32(buf, p + 8)
                dsize = _u16(buf, p + 12)
                dtype = buf[p + 15]
                data = _u32(buf, p + 16)
                ans = _short_ns(pool.get(ans_idx))
                aname = pool.get(aname_idx)
                rid = res_map[aname_idx] if aname_idx < len(res_map) else 0
                a = Attr(ans, aname, pool.get(raw_idx), dtype, data, rid)
                el.attrs[_attr_key(ans, aname)] = a
                # Also index by bare name for unprefixed attributes.
                if not ans:
                    el.attrs[aname] = a
            if stack:
                stack[-1].children.append(el)
            elif root is None:
                root = el
            stack.append(el)
        elif ctype == RES_XML_END_ELEMENT_TYPE:
            if stack:
                stack.pop()
        elif ctype == RES_XML_CDATA_TYPE:
            pending_cdata = pool.get(_u32(buf, off + chsize))
        off += csize
    return root


class ResourceTable:
    """Resolves @0x7f.. references in resources.arsc to strings or resource files."""

    def __init__(self):
        self.global_pool = StringPool()
        self.packages: dict[int, dict[int, dict[int, tuple[int, int]]]] = {}

    def lookup(self, rid: int, depth: int = 0) -> str:
        if depth > 4:
            return ""
        pkg_id = (rid >> 24) & 0xFF
        type_id = (rid >> 16) & 0xFF
        entry_id = rid & 0xFFFF
        pkg = self.packages.get(pkg_id)
        if not pkg:
            return ""
        entries = pkg.get(type_id)
        if not entries or entry_id not in entries:
            return ""
        dtype, data = entries[entry_id]
        if dtype == TYPE_STRING:
            return self.global_pool.get(data)
        if dtype == TYPE_REFERENCE:
            return self.lookup(data, depth + 1)
        if dtype == TYPE_DEC:
            return str(struct.unpack("<i", struct.pack("<I", data))[0])
        if dtype == TYPE_HEX:
            return hex(data)
        if dtype == TYPE_BOOL:
            return "true" if data else "false"
        return ""

    @staticmethod
    def parse(buf: bytes) -> ResourceTable:
        table = ResourceTable()
        ctype, hsize, size = _chunk(buf, 0)
        if ctype != RES_TABLE_TYPE:
            return table
        off = hsize
        limit = min(len(buf), size)
        while off + 8 <= limit:
            ctype, chsize, csize = _chunk(buf, off)
            if csize < 8 or off + csize > limit:
                break
            if ctype == RES_STRING_POOL_TYPE:
                table.global_pool = parse_string_pool(buf, off, csize)
            elif ctype == RES_TABLE_PACKAGE_TYPE:
                _parse_package(table, buf, off, chsize, csize)
            off += csize
        return table


def _parse_package(table: ResourceTable, buf: bytes, off: int, hsize: int, size: int) -> None:
    pkg_id = _u32(buf, off + 8)
    name_off = off + 12
    # name is uint16[128] = 256 bytes, followed by 5 u32 fields
    fixed = name_off + 256
    if fixed + 20 > off + size:
        return
    type_strings_off = _u32(buf, fixed)
    key_strings_off = _u32(buf, fixed + 8)
    type_pool = parse_string_pool(buf, off + type_strings_off, size - type_strings_off) if type_strings_off else StringPool()
    key_pool = parse_string_pool(buf, off + key_strings_off, size - key_strings_off) if key_strings_off else StringPool()
    table.packages[pkg_id] = {}
    pos = off + hsize
    end = off + size
    while pos + 8 <= end:
        ctype, chsize, csize = _chunk(buf, pos)
        if csize < 8 or pos + csize > end:
            break
        if ctype == RES_TABLE_TYPE_TYPE:
            type_id = buf[pos + 8]
            entry_count = _u32(buf, pos + 12)
            entries_start = _u32(buf, pos + 16)
            type_name = type_pool.get(type_id - 1)
            entries: dict[int, tuple[int, int]] = {}
            offsets_base = pos + chsize
            for i in range(min(entry_count, max(0, (csize - entries_start) // 4))):
                rel = _u32(buf, offsets_base + 4 * i)
                if rel == 0xFFFFFFFF:
                    continue
                p = pos + entries_start + rel
                if p + 12 > pos + csize:
                    continue
                esize = _u16(buf, p)
                flags = _u16(buf, p + 2)
                if esize < 8 or (flags & 0x01):  # skip complex entries
                    continue
                vp = p + 8
                if vp + 8 > pos + csize:
                    continue
                vtype = buf[vp + 3]
                vdata = _u32(buf, vp + 4)
                if vtype == TYPE_STRING:
                    entries[i] = (TYPE_STRING, vdata)
                else:
                    entries[i] = (vtype, vdata)
            target = table.packages[pkg_id].setdefault(type_id, {})
            for idx, val in entries.items():
                target.setdefault(idx, val)
        pos += csize


@dataclass
class ApkInfo:
    path: str
    package: str
    app_name: str
    version_name: str
    version_code: str
    min_sdk: str
    target_sdk: str
    abis: list[str]
    features: list[str]
    icon_name: str
    icon_data: bytes | None
    obb_files: list[str]
    vr_launcher: bool
    framework: str = "generic"
    quest_compatible: bool = False
    has_arm64: bool = False
    has_dex: bool = False
    has_ovr_plugin: bool = False
    has_openxr_loader: bool = False
    has_huawei_loader: bool = False
    warnings: list[str] = field(default_factory=list)


def _clean_label(s: str) -> str:
    if not s:
        return ""
    s = s.strip()
    if s.startswith("@"):
        return ""
    return re.sub(r"\s+", " ", s).strip()


def _label_text(attr: Attr | None, res: ResourceTable) -> str:
    if attr is None:
        return ""
    if attr.data_type == TYPE_STRING:
        raw = _clean_label(attr.raw)
        if raw.startswith("@0x"):
            try:
                return _clean_label(res.lookup(int(raw[1:], 16)))
            except ValueError:
                pass
        return raw
    if attr.data_type == TYPE_REFERENCE and attr.data:
        return _clean_label(res.lookup(attr.data))
    return _clean_label(attr.raw)


def _find_icon(zipf: zipfile.ZipFile, icon_ref: str, res: ResourceTable) -> bytes | None:
    names = zipf.namelist()
    candidates: list[str] = []
    icon_name = ""
    if icon_ref.startswith("@0x") or icon_ref.startswith("@"):
        rid = 0
        m = re.match(r"@\+?(?:0x)?([0-9a-fA-F]{8})$", icon_ref)
        if m:
            rid = int(m.group(1), 16)
        elif "/" in icon_ref:
            _, tail = icon_ref.split("/", 1)
            # Map common drawable/mipmap names to files directly.
            icon_name = tail
        if rid:
            icon_name = res.lookup(rid)
    elif icon_ref:
        icon_name = icon_ref
    if icon_name:
        base = icon_name.split("/")[-1]
        for n in names:
            low = n.lower()
            if low.startswith(("res/mipmap", "res/drawable")) and os.path.basename(low).split(".")[0] == base.lower():
                if low.endswith((".png", ".webp", ".jpg", ".jpeg")):
                    candidates.append(n)
    # Fallback: common launcher icon names, preferring highest density.
    density = {"xxxhdpi": 5, "xxhdpi": 4, "xhdpi": 3, "hdpi": 2, "mdpi": 1, "nodpi": 0}

    def score(n: str) -> tuple[int, int]:
        low = n.lower()
        d = 0
        for k, v in density.items():
            if k in low:
                d = v
                break
        return (1 if "ic_launcher" in low or "icon" in low else 0, d)

    for n in names:
        low = n.lower()
        if low.startswith(("res/mipmap", "res/drawable")) and low.endswith((".png", ".webp", ".jpg", ".jpeg")):
            candidates.append(n)
    seen = set()
    ordered = []
    for n in candidates:
        if n not in seen:
            seen.add(n)
            ordered.append(n)
    ordered.sort(key=score, reverse=True)
    for n in ordered[:20]:
        try:
            return zipf.read(n)
        except (KeyError, RuntimeError):
            continue
    return None


def inspect_apk(path: str) -> ApkInfo:
    with zipfile.ZipFile(path) as zipf:
        names = zipf.namelist()
        manifest_buf = zipf.read("AndroidManifest.xml") if "AndroidManifest.xml" in names else b""
        res = ResourceTable()
        if "resources.arsc" in names:
            try:
                res = ResourceTable.parse(zipf.read("resources.arsc"))
            except Exception:
                pass
        xml = parse_axml(manifest_buf) if manifest_buf else None

        package = ""
        version_name = ""
        version_code = ""
        min_sdk = ""
        target_sdk = ""
        app_name = ""
        icon_ref = ""
        launcher = False
        features: list[str] = []

        def a_of(el: Element, name: str) -> Attr | None:
            return el.attr(name) or el.attr("android:" + name)

        if xml and xml.name == "manifest":
            p_attr = a_of(xml, "package")
            package = p_attr.raw if p_attr else ""
            vc = a_of(xml, "versionCode")
            version_code = str(vc.data) if vc else ""
            vn = a_of(xml, "versionName")
            version_name = (vn.raw if vn and vn.raw and vn.raw != "@" else (str(vn.data) if vn and vn.data_type == TYPE_DEC else "")) if vn else ""
            for child in xml.children:
                if child.name == "uses-sdk":
                    a = a_of(child, "minSdkVersion")
                    if a:
                        min_sdk = str(a.data)
                    a = a_of(child, "targetSdkVersion")
                    if a:
                        target_sdk = str(a.data)
                elif child.name == "uses-feature":
                    a = a_of(child, "name")
                    if a and a.raw:
                        features.append(a.raw)
                elif child.name == "application":
                    lb = a_of(child, "label")
                    app_name = _label_text(lb, res)
                    ic = a_of(child, "icon")
                    if ic:
                        icon_ref = ic.raw if ic.raw and ic.raw != "@" else (f"@0x{ic.data:08x}" if ic.data_type == TYPE_REFERENCE and ic.data else "")
                    for sub in child.children:
                        if sub.name in ("activity", "activity-alias"):
                            sl = _label_text(a_of(sub, "label"), res)
                            if sl and not app_name:
                                app_name = sl
                            sic = a_of(sub, "icon")
                            if sic and not icon_ref:
                                icon_ref = sic.raw if sic.raw and sic.raw != "@" else (f"@0x{sic.data:08x}" if sic.data_type == TYPE_REFERENCE and sic.data else "")
                            for flt in sub.children:
                                if flt.name == "intent-filter":
                                    actions = set()
                                    cats = set()
                                    for sub2 in flt.children:
                                        n_attr = a_of(sub2, "name")
                                        if not n_attr or not n_attr.raw:
                                            continue
                                        if sub2.name == "action":
                                            actions.add(n_attr.raw)
                                        elif sub2.name == "category":
                                            cats.add(n_attr.raw)
                                    if "android.intent.action.MAIN" in actions and (
                                        "android.intent.category.LAUNCHER" in cats
                                        or "com.oculus.intent.category.VR" in cats
                                        or "org.khronos.openxr.intent.category.IMMERSIVE_HMD" in cats
                                    ):
                                        launcher = True

        if not package:
            package = os.path.splitext(os.path.basename(path))[0]
        if not app_name:
            app_name = re.sub(r"[-_.]+", " ", os.path.splitext(os.path.basename(path))[0]).strip()

        abis = sorted({n.split("/")[1] for n in names if n.startswith("lib/") and len(n.split("/")) >= 3})
        obbs = [os.path.basename(n) for n in names if n.lower().endswith(".obb")]
        icon_data = _find_icon(zipf, icon_ref, res)

        manifest_text = ""
        if xml:
            def collect(el: Element) -> None:
                nonlocal manifest_text
                manifest_text += " ".join(str(a.raw) for a in el.attrs.values()) + " "
                for ch in el.children:
                    collect(ch)
            collect(xml)
        has_arm64 = "arm64-v8a" in abis
        has_dex = any(n.startswith("classes") and n.endswith(".dex") for n in names)
        has_ovr_plugin = any("libOVRPlugin.so" in n or "libovrplatformloader.so" in n for n in names)
        has_openxr_loader = any("libopenxr_loader" in n for n in names)
        has_huawei_loader = any("libxr_loader.so" in n for n in names)
        huawei_manifest = any(k in manifest_text for k in (
            "com.huawei.android.vr", "com.huawei.hvr", "com.huawei.vrhandle", "com.huawei.vrlab"))
        openxr_manifest = "org.khronos.openxr" in manifest_text
        quest_compatible = has_ovr_plugin or any(k in manifest_text for k in (
            "com.oculus.", "oculus.software."))

        if huawei_manifest or has_huawei_loader:
            framework = "hvr"
        elif has_ovr_plugin:
            framework = "quest"
        elif openxr_manifest or has_openxr_loader:
            framework = "openxr"
        elif quest_compatible:
            framework = "quest"
        else:
            framework = "generic"

    warnings: list[str] = []
    if not has_arm64:
        warnings.append("未发现 lib/arm64-v8a：离线 PC 转换仅支持 arm64-v8a Quest/OpenXR 包。")
    if framework in ("hvr", "generic") and has_arm64:
        warnings.append(f"识别为 {framework} 框架，非 Quest/OpenXR VR 入口，可能无法在 Venture 中启动。")
    if not manifest_buf:
        warnings.append("未找到 AndroidManifest.xml，无法读取安装包元数据。")
    return ApkInfo(
        path=path,
        package=package,
        app_name=app_name,
        version_name=version_name,
        version_code=version_code,
        min_sdk=min_sdk,
        target_sdk=target_sdk,
        abis=abis,
        features=features,
        icon_name=icon_ref,
        icon_data=icon_data,
        obb_files=obbs,
        vr_launcher=launcher,
        framework=framework,
        quest_compatible=quest_compatible,
        has_arm64=has_arm64,
        has_dex=has_dex,
        has_ovr_plugin=has_ovr_plugin,
        has_openxr_loader=has_openxr_loader,
        has_huawei_loader=has_huawei_loader,
        warnings=warnings,
    )
