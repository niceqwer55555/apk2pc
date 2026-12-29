/*
 * APK2PC Converter - native Windows x64 tool that turns a Meta Quest / Android
 * APK into a single self-contained, double-clickable PC executable.
 *
 * Usage:
 *   apk2pc.exe <apk>                 convert into the APK's folder (drag & drop)
 *   apk2pc.exe inspect <apk>         print APK metadata
 *   apk2pc.exe convert <apk> [-o DIR] [--obb FILE]...
 *                          [--steamvr | --no-steamvr] [--no-prepare]
 *                          [--runtime DIR] [--launcher FILE]
 *
 * The produced <Game>_PC.exe embeds the complete Venture offline runtime plus
 * the APK, and follows Venture's core execution model on first run:
 *   venture-cli --offline import / settings / --offline play --as local
 *   venture-runtime --game <install> --package <pkg> --account local --prepare
 * No Python, no Meta sign-in, no network, no external installation required.
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "miniz.h"
#include "default_icon.h"

#define MAXP 8192
#define BUNDLE_MAGIC "APK2PC01"
#define BUNDLE_TRAILER 24

/* ------------------------------- utilities ------------------------------ */
static wchar_t *to_wide(const char *s) {
  if (!s) return _wcsdup(L"");
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  wchar_t *w = (wchar_t *)calloc((size_t)n + 1, sizeof(wchar_t));
  if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
  return w ? w : _wcsdup(L"");
}
static char *to_utf8(const wchar_t *w) {
  if (!w) return strdup("");
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  char *s = (char *)calloc((size_t)n + 1, 1);
  if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
  return s ? s : strdup("");
}
static void path_join(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b) {
  _snwprintf(out, cap - 1, L"%s\\%s", a, b);
  out[cap - 1] = 0;
}
static void ensure_dirs(const wchar_t *dir) {
  wchar_t tmp[MAXP];
  wcscpy_s(tmp, MAXP, dir);
  for (wchar_t *p = tmp + 3; *p; ++p)
    if (*p == L'\\') { *p = 0; CreateDirectoryW(tmp, NULL); *p = L'\\'; }
  CreateDirectoryW(tmp, NULL);
}
static int file_exists_w(const wchar_t *p) {
  DWORD a = GetFileAttributesW(p);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int is_abs_path(const wchar_t *p) {
  return (p[0] == L'\\' && p[1] == L'\\') || (p[0] && p[1] == L':');
}
static void resolve_path(wchar_t *out, const wchar_t *in) {
  if (is_abs_path(in)) { wcscpy_s(out, MAXP, in); return; }
  wchar_t cwd[MAXP];
  GetCurrentDirectoryW(MAXP, cwd);
  path_join(out, MAXP, cwd, in);
}
static char *read_all_w(const wchar_t *path, size_t *out_len) {
  FILE *f = _wfopen(path, L"rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long long n = _ftelli64(f);
  fseek(f, 0, SEEK_SET);
  if (n < 0) { fclose(f); return NULL; }
  char *buf = (char *)malloc((size_t)n + 1);
  if (!buf) { fclose(f); return NULL; }
  size_t got = fread(buf, 1, (size_t)n, f);
  fclose(f);
  buf[got] = 0;
  if (out_len) *out_len = got;
  return buf;
}
static int write_all_w(const wchar_t *path, const void *data, size_t len) {
  FILE *f = _wfopen(path, L"wb");
  if (!f) return 0;
  size_t got = fwrite(data, 1, len, f);
  fclose(f);
  return got == len;
}
static int copy_file_w(const wchar_t *src, const wchar_t *dst) {
  return CopyFileW(src, dst, FALSE);
}
static void say(const char *fmt, ...) {
  char buf[4096];
  va_list ap;
  va_start(ap, fmt);
  _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
  va_end(ap);
  buf[sizeof(buf) - 1] = 0;
  fputs(buf, stdout);
  fputc('\n', stdout);
  fflush(stdout);
}

/* --------------------- binary Android resource parsing ------------------ */
#define RES_STRING_POOL_TYPE       0x0001
#define RES_TABLE_TYPE             0x0002
#define RES_XML_TYPE               0x0003
#define RES_XML_START_ELEMENT_TYPE 0x0102
#define RES_XML_END_ELEMENT_TYPE   0x0103
#define RES_XML_CDATA_TYPE         0x0104
#define RES_XML_RESOURCE_MAP_TYPE  0x0180
#define RES_TABLE_PACKAGE_TYPE     0x0200
#define RES_TABLE_TYPE_TYPE        0x0201
#define TYPE_STRING                0x03
#define TYPE_REFERENCE             0x01
#define TYPE_DEC                   0x10
#define TYPE_HEX                   0x11
#define TYPE_BOOL                  0x12

static uint16_t u16(const unsigned char *b, size_t o) {
  return (uint16_t)((size_t)b[o] | ((size_t)b[o + 1] << 8));
}
static uint32_t u32(const unsigned char *b, size_t o) {
  return (uint32_t)b[o] | ((uint32_t)b[o + 1] << 8) |
         ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
}
static void chunk_info(const unsigned char *b, size_t o, uint16_t *type, uint16_t *hsize, uint32_t *size) {
  *type = u16(b, o); *hsize = u16(b, o + 2); *size = u32(b, o + 4);
}
static void append_utf8(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
  if (!*buf) { *cap = 256; *buf = (char *)malloc(*cap); }
  if (*len + n + 1 > *cap) {
    while (*len + n + 1 > *cap) *cap *= 2;
    *buf = (char *)realloc(*buf, *cap);
  }
  if (n) memcpy(*buf + *len, s, n);
  *len += n;
  (*buf)[*len] = 0;
}
static void utf16le_to_utf8(const unsigned char *p, size_t chars, char **out, size_t *olen, size_t *ocap) {
  *olen = 0;
  for (size_t i = 0; i + 1 < chars * 2; ) {
    uint32_t cp = u16(p, i); i += 2;
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < chars * 2) {
      uint32_t lo = u16(p, i);
      if (lo >= 0xDC00 && lo <= 0xDFFF) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 2; }
    }
    char tmp[4];
    size_t n = 0;
    if (cp < 0x80) tmp[n++] = (char)cp;
    else if (cp < 0x800) { tmp[n++] = (char)(0xC0 | (cp >> 6)); tmp[n++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
      tmp[n++] = (char)(0xE0 | (cp >> 12));
      tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      tmp[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
      tmp[n++] = (char)(0xF0 | (cp >> 18));
      tmp[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      tmp[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      tmp[n++] = (char)(0x80 | (cp & 0x3F));
    }
    append_utf8(out, olen, ocap, tmp, n);
  }
  if (!*out) { *ocap = 1; *out = (char *)calloc(1, 1); }
}

typedef struct { char **s; int n, cap; } Spool;
static const char *spool_get(const Spool *p, int idx) {
  return (idx >= 0 && idx < p->n) ? p->s[idx] : "";
}
static void spool_free(Spool *p) {
  for (int i = 0; i < p->n; ++i) free(p->s[i]);
  free(p->s);
  memset(p, 0, sizeof(*p));
}
static int read_varint(const unsigned char *b, size_t limit, size_t *pos, uint32_t *val) {
  uint32_t r = 0; int shift = 0;
  while (*pos < limit && shift < 35) {
    unsigned char c = b[(*pos)++];
    r |= (uint32_t)(c & 0x7F) << shift;
    if (!(c & 0x80)) { *val = r; return 1; }
    shift += 7;
  }
  return 0;
}
static void spool_parse(Spool *pool, const unsigned char *b, size_t off, size_t size) {
  memset(pool, 0, sizeof(*pool));
  if (off + 8 > size) return;
  uint16_t type, hsize; uint32_t csize;
  chunk_info(b, off, &type, &hsize, &csize);
  if (type != RES_STRING_POOL_TYPE || hsize < 28 || csize > size) return;
  uint32_t count = u32(b, off + 8);
  uint32_t flags = u32(b, off + 16);
  uint32_t strings_start = u32(b, off + 20);
  int utf8 = (flags & 0x100) != 0;
  size_t limit = off + csize;
  size_t obase = off + hsize;
  pool->cap = (int)(count < 200000 ? count + 1 : 200001);
  pool->s = (char **)calloc((size_t)pool->cap, sizeof(char *));
  if (!pool->s) { pool->cap = 0; return; }
  for (uint32_t i = 0; i < count && obase + 4 * (i + 1) <= limit; ++i) {
    uint32_t rel = u32(b, obase + 4 * i);
    size_t p = off + strings_start + rel;
    char *out = NULL; size_t olen = 0, ocap = 0;
    if (p < limit) {
      if (utf8) {
        uint32_t n = 0, n2 = 0;
        if (read_varint(b, limit, &p, &n)) {
          (void)read_varint(b, limit, &p, &n2);
          size_t end = p + n < limit ? p + n : limit;
          append_utf8(&out, &olen, &ocap, (const char *)b + p, end - p);
        }
      } else {
        if (p + 2 <= limit) {
          uint32_t n = u16(b, p); p += 2;
          if (n & 0x8000) {
            if (p + 2 <= limit) { n = ((n & 0x7FFF) << 16) | u16(b, p); p += 2; }
            else n = 0;
          }
          size_t end = p + (size_t)n * 2;
          if (end > limit) end = limit;
          utf16le_to_utf8(b + p, (end - p) / 2, &out, &olen, &ocap);
        }
      }
    }
    if (!out) out = strdup("");
    pool->s[pool->n++] = out;
  }
}

typedef struct {
  uint8_t pkg_id, type_id;
  uint32_t entry_id;
  uint8_t vtype;
  uint32_t vdata;
  char type_name[64];
  char key_name[128];
} ResEntry;

typedef struct {
  Spool global;
  ResEntry *items;
  int n, cap;
} Arsc;

static const char *arsc_lookup(const Arsc *a, uint32_t rid, int depth) {
  if (depth > 4 || !a) return "";
  uint8_t pkg = (uint8_t)((rid >> 24) & 0xFF);
  uint8_t type = (uint8_t)((rid >> 16) & 0xFF);
  uint32_t entry = rid & 0xFFFF;
  for (int i = 0; i < a->n; ++i) {
    const ResEntry *e = &a->items[i];
    if (e->pkg_id != pkg || e->type_id != type || e->entry_id != entry) continue;
    if (e->vtype == TYPE_STRING) return spool_get(&a->global, (int)e->vdata);
    if (e->vtype == TYPE_REFERENCE) return arsc_lookup(a, e->vdata, depth + 1);
    if (e->vtype == TYPE_DEC) {
      static char num[32];
      _snprintf(num, sizeof(num) - 1, "%d", (int32_t)e->vdata);
      num[sizeof(num) - 1] = 0;
      return num;
    }
    if (e->vtype == TYPE_HEX) {
      static char num[32];
      _snprintf(num, sizeof(num) - 1, "0x%x", e->vdata);
      num[sizeof(num) - 1] = 0;
      return num;
    }
    if (e->vtype == TYPE_BOOL) return e->vdata ? "true" : "false";
    return "";
  }
  return "";
}
static const char *arsc_lookup_raw(const Arsc *a, uint32_t rid) {
  if (!a) return "";
  uint8_t pkg = (uint8_t)((rid >> 24) & 0xFF);
  uint8_t type = (uint8_t)((rid >> 16) & 0xFF);
  uint32_t entry = rid & 0xFFFF;
  for (int i = 0; i < a->n; ++i)
    if (a->items[i].pkg_id == pkg && a->items[i].type_id == type && a->items[i].entry_id == entry)
      return a->items[i].vtype == TYPE_STRING ? spool_get(&a->global, (int)a->items[i].vdata) : "";
  return "";
}
static void arsc_add(Arsc *a, const ResEntry *e) {
  if (a->n >= a->cap) { a->cap = a->cap ? a->cap * 2 : 256; a->items = (ResEntry *)realloc(a->items, (size_t)a->cap * sizeof(ResEntry)); }
  a->items[a->n++] = *e;
}
static void arsc_free(Arsc *a) {
  spool_free(&a->global);
  free(a->items);
  memset(a, 0, sizeof(*a));
}
static void arsc_parse(Arsc *a, const unsigned char *b, size_t len) {
  memset(a, 0, sizeof(*a));
  if (len < 8) return;
  uint16_t type, hsize; uint32_t csize;
  chunk_info(b, 0, &type, &hsize, &csize);
  if (type != RES_TABLE_TYPE || csize > len) return;
  size_t off = hsize, limit = csize < len ? csize : len;
  while (off + 8 <= limit) {
    chunk_info(b, off, &type, &hsize, &csize);
    if (csize < 8 || off + csize > limit) break;
    if (type == RES_STRING_POOL_TYPE) spool_parse(&a->global, b, off, csize);
    else if (type == RES_TABLE_PACKAGE_TYPE) {
      uint8_t pkg_id = (uint8_t)u32(b, off + 8);
      size_t fixed = off + 12 + 256;
      if (fixed + 20 > off + csize) { off += csize; continue; }
      uint32_t type_str = u32(b, fixed), key_str = u32(b, fixed + 8);
      Spool tp, kp;
      memset(&tp, 0, sizeof(tp)); memset(&kp, 0, sizeof(kp));
      if (type_str && off + type_str < off + csize) spool_parse(&tp, b, off + type_str, csize - type_str);
      if (key_str && off + key_str < off + csize) spool_parse(&kp, b, off + key_str, csize - key_str);
      size_t pos = off + hsize, end = off + csize;
      while (pos + 8 <= end) {
        uint16_t ttype, thsize; uint32_t tsize;
        chunk_info(b, pos, &ttype, &thsize, &tsize);
        if (tsize < 8 || pos + tsize > end) break;
        if (ttype == RES_TABLE_TYPE_TYPE) {
          uint8_t tid = b[pos + 8];
          uint32_t ecount = u32(b, pos + 12);
          uint32_t entries_start = u32(b, pos + 16);
          const char *tname = spool_get(&tp, tid - 1);
          size_t obase = pos + thsize;
          uint32_t max_entries = entries_start > thsize ? (entries_start - thsize) / 4 : 0;
          if (ecount > max_entries) ecount = max_entries;
          if (ecount > 65535) ecount = 65535;
          for (uint32_t i = 0; i < ecount; ++i) {
            uint32_t rel = u32(b, obase + 4 * i);
            if (rel == 0xFFFFFFFF) continue;
            size_t p = pos + entries_start + rel;
            if (p + 16 > pos + tsize) continue;
            uint16_t esize = u16(b, p), flags = u16(b, p + 2);
            if (esize < 8 || (flags & 0x01)) continue;
            size_t vp = p + 8;
            ResEntry e;
            memset(&e, 0, sizeof(e));
            e.pkg_id = pkg_id; e.type_id = tid; e.entry_id = i;
            e.vtype = b[vp + 3]; e.vdata = u32(b, vp + 4);
            _snprintf(e.type_name, sizeof(e.type_name) - 1, "%s", tname);
            uint32_t kidx = u32(b, p + 4);
            _snprintf(e.key_name, sizeof(e.key_name) - 1, "%s", spool_get(&kp, (int)kidx));
            arsc_add(a, &e);
          }
        }
        pos += tsize;
      }
      spool_free(&tp); spool_free(&kp);
    }
    off += csize;
  }
}

typedef struct {
  char package[256];
  char version_name[128];
  char version_code[64];
  char app_name[512];
  char icon_ref[512];
  char min_sdk[32], target_sdk[32];
  char abis[8][64]; int nabis;
  char features[16][128]; int nfeatures;
  int vr_launcher;
  /* Framework detection for OpenXR / Quest / Huawei VR conversion modes. */
  int quest_compatible;   /* com.oculus.* / libOVRPlugin.so present */
  int openxr_manifest;    /* org.khronos.openxr.* declared in manifest */
  int huawei_manifest;    /* com.huawei.android.vr / hvr / vrhandle */
  int has_arm64;          /* lib/arm64-v8a native library present */
  int has_dex;            /* classes*.dex present */
  int has_ovr_plugin;     /* libOVRPlugin.so / libovrplatformloader.so */
  int has_openxr_loader;  /* libopenxr_loader*.so present */
  int has_huawei_loader;  /* libxr_loader.so (Huawei VR loader) */
  char framework[32];     /* quest | openxr | hvr | generic */
} ApkMeta;

static void clean_label(const char *src, char *dst, size_t cap, const Arsc *arsc) {
  dst[0] = 0;
  if (!src || !*src) return;
  const char *s = src;
  while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') ++s;
  if (*s == '@') {
    unsigned long long rid = 0;
    if (sscanf(s + 1, "%llx", &rid) == 1 && s[1]) {
      const char *val = arsc_lookup(arsc, (uint32_t)rid, 0);
      if (val && *val && *val != '@') {
        _snprintf(dst, cap - 1, "%s", val);
        dst[cap - 1] = 0;
        return;
      }
    }
    return;
  }
  size_t j = 0;
  int space = 0;
  for (; *s && j + 1 < cap; ++s) {
    if (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') { space = 1; continue; }
    if (space && j) dst[j++] = ' ';
    space = 0;
    dst[j++] = *s;
  }
  dst[j] = 0;
}

typedef struct {
  char ns[128], name[128], raw[1024];
  uint8_t dtype;
  uint32_t data;
} Attr;

/* AAPT2 stores the full namespace URI in the string pool (e.g.
 * "http://schemas.android.com/apk/res/android"); older / hand-built manifests
 * may use the short prefix. Normalise both to "android" / "horizonos". */
static const char *short_ns(const char *ns) {
  if (!ns) return "";
  if (strstr(ns, "schemas.android.com/apk/res/android")) return "android";
  if (strstr(ns, "schemas.horizonos")) return "horizonos";
  return ns;
}

static void parse_axml(const unsigned char *b, size_t len, ApkMeta *m, const Arsc *arsc) {
  if (len < 8) return;
  uint16_t type, hsize; uint32_t csize;
  chunk_info(b, 0, &type, &hsize, &csize);
  if (type != RES_XML_TYPE) return;
  Spool pool;
  uint32_t res_map[4096]; int nres = 0;
  memset(&pool, 0, sizeof(pool));
  memset(res_map, 0, sizeof(res_map));
  size_t off = hsize, limit = len < csize ? len : csize;
  char stack[64][128]; int depth = 0;
  while (off + 8 <= limit) {
    chunk_info(b, off, &type, &hsize, &csize);
    if (csize < 8 || off + csize > limit) break;
    if (type == RES_STRING_POOL_TYPE) { spool_free(&pool); spool_parse(&pool, b, off, csize); }
    else if (type == RES_XML_RESOURCE_MAP_TYPE) {
      nres = (int)((csize - hsize) / 4);
      if (nres > 4096) nres = 4096;
      for (int i = 0; i < nres; ++i) res_map[i] = u32(b, off + hsize + 4 * i);
    } else if (type == RES_XML_START_ELEMENT_TYPE) {
      if (off + hsize + 16 > limit) break;
      const char *name = spool_get(&pool, (int)u32(b, off + hsize + 4));
      uint16_t attr_start = u16(b, off + hsize + 8);
      uint16_t attr_size = u16(b, off + hsize + 10) ? u16(b, off + hsize + 10) : 20;
      uint16_t acount = u16(b, off + hsize + 12);
      Attr attrs[64]; int na = 0;
      size_t aoff = off + hsize + attr_start;
      for (uint16_t i = 0; i < acount && na < 64; ++i) {
        size_t p = aoff + i * attr_size;
        if (p + 20 > off + csize) break;
        int ans_idx = (int)u32(b, p), aname_idx = (int)u32(b, p + 4), raw_idx = (int)u32(b, p + 8);
        Attr at;
        memset(&at, 0, sizeof(at));
        _snprintf(at.ns, sizeof(at.ns) - 1, "%s", short_ns(spool_get(&pool, ans_idx)));
        _snprintf(at.name, sizeof(at.name) - 1, "%s", spool_get(&pool, aname_idx));
        _snprintf(at.raw, sizeof(at.raw) - 1, "%s", spool_get(&pool, raw_idx));
        at.dtype = b[p + 15];
        at.data = u32(b, p + 16);
        if (at.dtype == TYPE_STRING && at.raw[0] == '@' && at.raw[1] && aname_idx < nres && res_map[aname_idx]) {
          const char *rv = arsc_lookup(arsc, res_map[aname_idx], 0);
          (void)rv;
        }
        attrs[na++] = at;
      }
      /* Framework markers may appear on any element / attribute. */
      for (int _i = 0; _i < na; ++_i) {
        const char *_s = attrs[_i].raw;
        if (!_s[0]) continue;
        if (strstr(_s, "org.khronos.openxr")) m->openxr_manifest = 1;
        if (strstr(_s, "com.oculus.") || strstr(_s, "oculus.software.")) m->quest_compatible = 1;
        if (strstr(_s, "com.huawei.android.vr") || strstr(_s, "com.huawei.hvr") ||
            strstr(_s, "com.huawei.vrhandle") || strstr(_s, "com.huawei.vrlab"))
          m->huawei_manifest = 1;
      }
#define GET_ATTR(key) ({ Attr *_a = NULL; \
        for (int _pass = 0; _pass < 2 && !_a; ++_pass) { \
          const char *_want = _pass ? ("android:" key) : (key); \
          for (int _i = 0; _i < na; ++_i) { \
            char _k[260]; \
            if (attrs[_i].ns[0]) _snprintf(_k, sizeof(_k)-1, "%s:%s", attrs[_i].ns, attrs[_i].name); \
            else _snprintf(_k, sizeof(_k)-1, "%s", attrs[_i].name); \
            if (!strcmp(_k, _want)) { _a = &attrs[_i]; break; } \
          } \
        } _a; })
      if (!strcmp(name, "manifest")) {
        Attr *a = GET_ATTR("package");
        if (a && a->raw[0]) _snprintf(m->package, sizeof(m->package) - 1, "%s", a->raw);
        a = GET_ATTR("android:versionName");
        if (a) {
          if (a->dtype == TYPE_STRING) clean_label(a->raw, m->version_name, sizeof(m->version_name), arsc);
          else if (a->dtype == TYPE_DEC) _snprintf(m->version_name, sizeof(m->version_name) - 1, "%d", (int32_t)a->data);
        }
        a = GET_ATTR("android:versionCode");
        if (a) _snprintf(m->version_code, sizeof(m->version_code) - 1, "%d", (int32_t)a->data);
      } else if (!strcmp(name, "uses-sdk")) {
        Attr *a = GET_ATTR("android:minSdkVersion");
        if (a) _snprintf(m->min_sdk, sizeof(m->min_sdk) - 1, "%d", (int32_t)a->data);
        a = GET_ATTR("android:targetSdkVersion");
        if (a) _snprintf(m->target_sdk, sizeof(m->target_sdk) - 1, "%d", (int32_t)a->data);
      } else if (!strcmp(name, "uses-feature")) {
        Attr *a = GET_ATTR("android:name");
        if (a && a->raw[0] && m->nfeatures < 16) {
          _snprintf(m->features[m->nfeatures++], 127, "%s", a->raw);
          if (strstr(a->raw, "VR_LAUNCHER") || strstr(a->raw, "handtracking")) m->vr_launcher = 1;
        }
      } else if (!strcmp(name, "category")) {
        Attr *a = GET_ATTR("android:name");
        if (a && (strstr(a->raw, "com.oculus.intent.category.VR") ||
                  strstr(a->raw, "org.khronos.openxr.intent.category.IMMERSIVE_HMD") ||
                  strstr(a->raw, "VR_LAUNCHER")))
          m->vr_launcher = 1;
      } else if (!strcmp(name, "application") || !strcmp(name, "activity") || !strcmp(name, "activity-alias")) {
        int is_app = !strcmp(name, "application");
        Attr *lb = GET_ATTR("android:label");
        if (lb && !(is_app && m->app_name[0])) {
          char tmp[1024];
          if (lb->dtype == TYPE_STRING) {
            if (lb->raw[0] == '@' && strncmp(lb->raw, "@0x", 3) == 0)
              clean_label(lb->raw, tmp, sizeof(tmp), arsc);
            else clean_label(lb->raw, tmp, sizeof(tmp), arsc);
          } else if (lb->dtype == TYPE_REFERENCE && lb->data) {
            clean_label(NULL, tmp, sizeof(tmp), arsc);
            const char *v = arsc_lookup(arsc, lb->data, 0);
            _snprintf(tmp, sizeof(tmp) - 1, "%s", v ? v : "");
          } else _snprintf(tmp, sizeof(tmp) - 1, "%s", lb->raw);
          if (tmp[0] && !m->app_name[0]) _snprintf(m->app_name, sizeof(m->app_name) - 1, "%s", tmp);
        }
        Attr *ic = GET_ATTR("android:icon");
        if (ic && !m->icon_ref[0]) {
          if (ic->raw[0] == '@' && ic->raw[1]) _snprintf(m->icon_ref, sizeof(m->icon_ref) - 1, "%s", ic->raw);
          else if (ic->dtype == TYPE_REFERENCE && ic->data)
            _snprintf(m->icon_ref, sizeof(m->icon_ref) - 1, "@0x%08x", ic->data);
        }
      }
#undef GET_ATTR
      if (depth < 64) _snprintf(stack[depth++], 127, "%s", name);
    } else if (type == RES_XML_END_ELEMENT_TYPE) {
      if (depth > 0) --depth;
    } else if (type == RES_XML_CDATA_TYPE) {
      (void)u32(b, off + hsize);
    }
    off += csize;
  }
  (void)stack;
  (void)depth;
  spool_free(&pool);
}

/* --------------------------- APK file inspection ------------------------ */
static char *zip_read(mz_zip_archive *zip, const char *name, size_t *out_len) {
  int idx = mz_zip_reader_locate_file(zip, name, NULL, 0);
  if (idx < 0) { if (out_len) *out_len = 0; return NULL; }
  mz_zip_archive_file_stat st;
  if (!mz_zip_reader_file_stat(zip, (mz_uint)idx, &st) || st.m_uncomp_size > (64u << 20)) {
    if (out_len) *out_len = 0;
    return NULL;
  }
  size_t n = (size_t)st.m_uncomp_size;
  char *buf = (char *)malloc(n + 1);
  if (!buf) { if (out_len) *out_len = 0; return NULL; }
  int ok = mz_zip_reader_extract_to_mem(zip, idx, buf, n, 0);
  if (!ok) { free(buf); if (out_len) *out_len = 0; return NULL; }
  buf[n] = 0;
  if (out_len) *out_len = n;
  return buf;
}
static int zip_has_prefix(mz_zip_archive *zip, const char *prefix) {
  mz_uint count = mz_zip_reader_get_num_files(zip);
  size_t plen = strlen(prefix);
  for (mz_uint i = 0; i < count; ++i) {
    char name[1024];
    if (!mz_zip_reader_get_filename(zip, i, name, sizeof(name))) continue;
    if (!strncmp(name, prefix, plen)) return 1;
  }
  return 0;
}
static const char *base_name(const char *p) {
  const char *s = strrchr(p, '/');
  return s ? s + 1 : p;
}
static int density_score(const char *name) {
  if (strstr(name, "xxxhdpi")) return 5;
  if (strstr(name, "xxhdpi")) return 4;
  if (strstr(name, "xhdpi")) return 3;
  if (strstr(name, "hdpi")) return 2;
  if (strstr(name, "mdpi")) return 1;
  return 0;
}
static int is_png_name(const char *n) {
  size_t l = strlen(n);
  return l >= 4 && !_stricmp(n + l - 4, ".png");
}

/* Resolve the launcher icon to a PNG inside the APK (or the built-in icon). */
static void extract_icon(mz_zip_archive *zip, const char *icon_ref, const Arsc *arsc,
                         unsigned char **icon_out, size_t *icon_len) {
  *icon_out = NULL; *icon_len = 0;
  char icon_name[512];
  icon_name[0] = 0;
  uint32_t rid = 0;
  if (icon_ref && icon_ref[0]) {
    unsigned long long v = 0;
    if (sscanf(icon_ref, "@0x%llx", &v) == 1) rid = (uint32_t)v;
    else if (sscanf(icon_ref, "@+%llx", &v) == 1) rid = (uint32_t)v;
    else if (strchr(icon_ref, '/')) _snprintf(icon_name, sizeof(icon_name) - 1, "%s", strchr(icon_ref, '/') + 1);
    else if (icon_ref[0] != '@') _snprintf(icon_name, sizeof(icon_name) - 1, "%s", base_name(icon_ref));
  }
  if (rid) {
    const char *r = arsc_lookup_raw(arsc, rid);
    if (r && r[0]) _snprintf(icon_name, sizeof(icon_name) - 1, "%s", base_name(r));
  }
  /* Lower the base name (resource names are ASCII identifiers). */
  for (char *p = icon_name; *p; ++p) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);

  mz_uint count = mz_zip_reader_get_num_files(zip);
  int best = -1, best_score = -1;
  for (mz_uint i = 0; i < count; ++i) {
    char name[1024];
    if (!mz_zip_reader_get_filename(zip, i, name, sizeof(name))) continue;
    char low[1024];
    _snprintf(low, sizeof(low) - 1, "%s", name);
    for (char *p = low; *p; ++p) if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    if (!strstr(low, "res/mipmap") && !strstr(low, "res/drawable")) continue;
    if (!is_png_name(low)) continue;
    const char *bn = base_name(low);
    char stem[512];
    size_t sl = strlen(bn) - 4;
    if (sl >= sizeof(stem)) sl = sizeof(stem) - 1;
    memcpy(stem, bn, sl); stem[sl] = 0;
    int score = density_score(low) * 2;
    if (icon_name[0] && !strcmp(stem, icon_name)) score += 1000;
    else if (icon_name[0]) continue;
    if (strstr(low, "ic_launcher") || strstr(low, "icon")) score += 5;
    if (strstr(low, ".9.png")) score -= 3;
    if (score > best_score) { best_score = score; best = (int)i; }
  }
  if (best >= 0) {
    mz_zip_archive_file_stat st;
    if (mz_zip_reader_file_stat(zip, (mz_uint)best, &st) && st.m_uncomp_size <= (4u << 20)) {
      size_t n = (size_t)st.m_uncomp_size;
      unsigned char *buf = (unsigned char *)malloc(n);
      if (buf && mz_zip_reader_extract_to_mem(zip, (mz_uint)best, buf, n, 0) && n > 8 &&
          !memcmp(buf, "\x89PNG\r\n\x1a\n", 8)) {
        *icon_out = buf; *icon_len = n;
        return;
      }
      free(buf);
    }
  }
  *icon_out = (unsigned char *)malloc(kDefaultIconSize);
  memcpy(*icon_out, kDefaultIcon, kDefaultIconSize);
  *icon_len = kDefaultIconSize;
}

/* Classify the VR framework baked into the APK. Venture executes every ARM64
 * VR APK through Host OpenXR, but Quest-native (OVRPlugin) and OpenXR-native
 * payloads need different preparation and runtime guidance. Huawei VR (HVR)
 * packages are 32-bit armeabi-v7a and cannot run in Venture's ARM64 translator. */
static const char *detect_framework(const ApkMeta *m, const char *override) {
  if (override && *override && strcmp(override, "auto")) return override;
  if (m->huawei_manifest || m->has_huawei_loader) return "hvr";
  if (m->has_ovr_plugin) return "quest";
  if (m->openxr_manifest || m->has_openxr_loader) return "openxr";
  if (m->quest_compatible) return "quest";
  return "generic";
}

static int inspect_apk(const wchar_t *apk_path, ApkMeta *m,
                       unsigned char **icon_out, size_t *icon_len) {
  memset(m, 0, sizeof(*m));
  *icon_out = NULL; *icon_len = 0;
  char *u8 = to_utf8(apk_path);
  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  if (!mz_zip_reader_init_file(&zip, u8, 0)) { free(u8); return 0; }
  free(u8);
  size_t mlen = 0, rlen = 0;
  char *manifest = zip_read(&zip, "AndroidManifest.xml", &mlen);
  char *arsc_buf = zip_read(&zip, "resources.arsc", &rlen);
  Arsc arsc;
  arsc_parse(&arsc, (const unsigned char *)arsc_buf, rlen);
  if (manifest) parse_axml((const unsigned char *)manifest, mlen, m, &arsc);
  free(manifest); free(arsc_buf);

  /* Name fallback from APK filename. */
  if (!m->app_name[0]) {
    char *name = to_utf8(PathFindFileNameW(apk_path));
    char *dot = strrchr(name, '.');
    if (dot) *dot = 0;
    _snprintf(m->app_name, sizeof(m->app_name) - 1, "%s", name);
    free(name);
  }
  /* Collect ABIs and framework/native-library markers. */
  mz_uint count = mz_zip_reader_get_num_files(&zip);
  for (mz_uint i = 0; i < count; ++i) {
    char name[1024];
    if (!mz_zip_reader_get_filename(&zip, i, name, sizeof(name))) continue;
    if (!strncmp(name, "classes", 7) && strstr(name, ".dex")) m->has_dex = 1;
    if (strncmp(name, "lib/", 4)) continue;
    const char *slash = strchr(name + 4, '/');
    if (!slash) continue;
    size_t alen = (size_t)(slash - (name + 4));
    if (!alen || alen >= 64) continue;
    char abi[64];
    memcpy(abi, name + 4, alen); abi[alen] = 0;
    if (!strcmp(abi, "arm64-v8a")) m->has_arm64 = 1;
    int exists = 0;
    for (int j = 0; j < m->nabis; ++j) if (!strcmp(m->abis[j], abi)) { exists = 1; break; }
    if (!exists && m->nabis < 8) _snprintf(m->abis[m->nabis++], 63, "%s", abi);
    if (strstr(name + 4, "libOVRPlugin.so") || strstr(name + 4, "libovrplatformloader.so")) {
      m->has_ovr_plugin = 1;
      m->quest_compatible = 1;
    }
    if (strstr(name + 4, "libopenxr_loader")) m->has_openxr_loader = 1;
    if (strstr(name + 4, "libxr_loader.so")) {
      m->has_huawei_loader = 1;
      m->huawei_manifest = 1;
    }
  }
  const char *fw = detect_framework(m, NULL);
  _snprintf(m->framework, sizeof(m->framework) - 1, "%s", fw);
  extract_icon(&zip, m->icon_ref, &arsc, icon_out, icon_len);
  arsc_free(&arsc);
  mz_zip_reader_end(&zip);
  return 1;
}

/* ------------------------------- packaging ----------------------------- */
static void safe_filename(const char *src, char *dst, size_t cap) {
  size_t j = 0;
  for (const unsigned char *p = (const unsigned char *)src; *p && j + 1 < cap; ++p) {
    unsigned char c = *p;
    if (c < 0x20 || strchr("<>:\"/\\|?*", c)) c = '_';
    dst[j++] = (char)c;
  }
  while (j > 0 && (dst[j - 1] == ' ' || dst[j - 1] == '.')) --j;
  dst[j] = 0;
  if (!j) _snprintf(dst, cap - 1, "Game");
}
static void json_quote(FILE *f, const char *s) {
  fputc('"', f);
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
    if (*p == '"' || *p == '\\') { fputc('\\', f); fputc(*p, f); }
    else if (*p < 0x20) fprintf(f, "\\u%04x", *p);
    else fputc(*p, f);
  }
  fputc('"', f);
}
static int add_file_to_zip(mz_zip_archive *zw, const wchar_t *disk_path, const char *zip_name) {
  char *p = to_utf8(disk_path);
  int ok = mz_zip_writer_add_file(zw, zip_name, p, NULL, 0, MZ_NO_COMPRESSION);
  free(p);
  return ok;
}
typedef struct { wchar_t *dir; char *prefix; } DirTask;
static int add_dir_to_zip(mz_zip_archive *zw, const wchar_t *root) {
  DirTask *tasks = NULL;
  int ntasks = 0, cap = 0;
  tasks = (DirTask *)realloc(tasks, (cap = 16) * sizeof(DirTask));
  tasks[ntasks].dir = _wcsdup(root);
  tasks[ntasks++].prefix = strdup("");
  int ok = 1;
  while (ntasks > 0 && ok) {
    DirTask t = tasks[--ntasks];
    wchar_t pattern[MAXP];
    path_join(pattern, MAXP, t.dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        wchar_t full[MAXP];
        path_join(full, MAXP, t.dir, fd.cFileName);
        char *leaf = to_utf8(fd.cFileName);
        char *zname = (char *)malloc(strlen(t.prefix) + strlen(leaf) + 2);
        sprintf(zname, "%s%s", t.prefix, leaf);
        for (char *p = zname; *p; ++p) if (*p == '\\') *p = '/';
        free(leaf);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
          if (ntasks >= cap) tasks = (DirTask *)realloc(tasks, (cap *= 2) * sizeof(DirTask));
          char *zdir = (char *)malloc(strlen(zname) + 2);
          sprintf(zdir, "%s/", zname);
          free(zname);
          tasks[ntasks].dir = _wcsdup(full);
          tasks[ntasks++].prefix = zdir;
        } else {
          ok = add_file_to_zip(zw, full, zname);
          free(zname);
        }
      } while (FindNextFileW(h, &fd) && ok);
      FindClose(h);
    }
    free(t.dir); free(t.prefix);
  }
  for (int i = 0; i < ntasks; ++i) { free(tasks[i].dir); free(tasks[i].prefix); }
  free(tasks);
  return ok;
}
static unsigned long long bundle_hash(const wchar_t *apk) {
  FILE *f = _wfopen(apk, L"rb");
  unsigned long long h = 14695981039346656037ull;
  if (!f) return (unsigned long long)time(NULL);
  unsigned char buf[65536];
  size_t n = fread(buf, 1, sizeof(buf), f);
  for (size_t i = 0; i < n; ++i) { h ^= buf[i]; h *= 1099511628211ull; }
  long long sz = _ftelli64(f);
  fclose(f);
  h ^= (unsigned long long)sz;
  return h * 1099511628211ull;
}
static int append_bundle(const wchar_t *launcher, const wchar_t *zip_path,
                         const wchar_t *out_exe, unsigned long long bundle_id,
                         unsigned long long *zip_size_out) {
  FILE *src = _wfopen(launcher, L"rb");
  FILE *zs = _wfopen(zip_path, L"rb");
  FILE *dst = _wfopen(out_exe, L"wb");
  if (!src || !zs || !dst) {
    if (src) fclose(src);
    if (zs) fclose(zs);
    if (dst) fclose(dst);
    return 0;
  }
  char buf[1024 * 1024];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), src)) > 0)
    if (fwrite(buf, 1, n, dst) != n) goto fail;
  unsigned long long zsize = 0;
  while ((n = fread(buf, 1, sizeof(buf), zs)) > 0) {
    if (fwrite(buf, 1, n, dst) != n) goto fail;
    zsize += n;
  }
  char tr[BUNDLE_TRAILER];
  memcpy(tr, BUNDLE_MAGIC, 8);
  for (int i = 0; i < 8; ++i) {
    tr[8 + i] = (char)((zsize >> (8 * i)) & 0xFF);
    tr[16 + i] = (char)((bundle_id >> (8 * i)) & 0xFF);
  }
  if (fwrite(tr, 1, BUNDLE_TRAILER, dst) != BUNDLE_TRAILER) goto fail;
  fclose(src); fclose(zs); fclose(dst);
  if (zip_size_out) *zip_size_out = zsize;
  return 1;
fail:
  fclose(src); fclose(zs); fclose(dst);
  return 0;
}
static int steam_exists(void) {
  HKEY key;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &key) == ERROR_SUCCESS) {
    wchar_t buf[MAXP]; DWORD len = sizeof(buf);
    LONG rc = RegQueryValueExW(key, L"SteamPath", NULL, NULL, (LPBYTE)buf, &len);
    RegCloseKey(key);
    if (rc == ERROR_SUCCESS && GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES) return 1;
  }
  const wchar_t *common[] = { L"C:\\Program Files (x86)\\Steam", L"C:\\Program Files\\Steam", L"D:\\Steam" };
  for (int i = 0; i < 3; ++i)
    if (GetFileAttributesW(common[i]) != INVALID_FILE_ATTRIBUTES) return 1;
  return 0;
}
static void run_add_steam(const wchar_t *exe) {
  wchar_t cmd[MAXP];
  _snwprintf(cmd, MAXP - 1, L"\"%s\" --add-steam", exe);
  cmd[MAXP - 1] = 0;
  STARTUPINFOW si; PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si)); memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
    WaitForSingleObject(pi.hProcess, 30000);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
  }
}

/* --------------------------------- main -------------------------------- */
int wmain(int argc, wchar_t **argv) {
  SetConsoleOutputCP(CP_UTF8);
  wchar_t self[MAXP];
  GetModuleFileNameW(NULL, self, MAXP);
  wchar_t exe_dir[MAXP];
  wcscpy_s(exe_dir, MAXP, self);
  PathRemoveFileSpecW(exe_dir);

  int inspect = 0, steamvr = 1, prepare = -1; /* -1: choose by framework */
  const wchar_t *apk_arg = NULL, *out_arg = NULL, *runtime_arg = NULL, *launcher_arg = NULL;
  const wchar_t *framework_arg = NULL;
  const wchar_t *obbs[32]; int nobbs = 0;

  for (int i = 1; i < argc; ++i) {
    const wchar_t *a = argv[i];
    if (!wcscmp(a, L"inspect")) inspect = 1;
    else if (!wcscmp(a, L"convert")) inspect = 0;
    else if (!wcscmp(a, L"-o") || !wcscmp(a, L"--out")) { if (i + 1 < argc) out_arg = argv[++i]; }
    else if (!wcscmp(a, L"--runtime")) { if (i + 1 < argc) runtime_arg = argv[++i]; }
    else if (!wcscmp(a, L"--launcher")) { if (i + 1 < argc) launcher_arg = argv[++i]; }
    else if (!wcscmp(a, L"--framework") || !wcscmp(a, L"--mode")) {
      if (i + 1 < argc) framework_arg = argv[++i];
    }
    else if (!wcscmp(a, L"--obb")) { if (i + 1 < argc && nobbs < 32) obbs[nobbs++] = argv[++i]; }
    else if (!wcscmp(a, L"--steamvr")) steamvr = 1;
    else if (!wcscmp(a, L"--no-steamvr")) steamvr = 0;
    else if (!wcscmp(a, L"--prepare")) prepare = 1;
    else if (!wcscmp(a, L"--no-prepare")) prepare = 0;
    else if (a[0] == L'-') { say("Unknown option: %ls", a); return 2; }
    else apk_arg = a;
  }
  char fw_override[32] = {0};
  if (framework_arg) {
    char *f = to_utf8(framework_arg);
    _snprintf(fw_override, sizeof(fw_override) - 1, "%s", f ? f : "");
    free(f);
    if (strcmp(fw_override, "auto") && strcmp(fw_override, "quest") &&
        strcmp(fw_override, "openxr") && strcmp(fw_override, "hvr") &&
        strcmp(fw_override, "generic")) {
      say("ERROR: unknown --framework '%s' (use auto|quest|openxr)", fw_override);
      return 2;
    }
  }
  if (!apk_arg) {
    say("APK2PC - convert a Quest / OpenXR APK into a single offline Windows PC executable.\n"
        "Usage:\n"
        "  drag an APK onto apk2pc.exe, or:\n"
        "  apk2pc.exe inspect <apk> [--framework auto|quest|openxr]\n"
        "  apk2pc.exe convert <apk> [-o DIR] [--framework auto|quest|openxr] [--obb FILE]\n"
        "                          [--steamvr|--no-steamvr] [--prepare|--no-prepare]");
    return 2;
  }
  wchar_t apk[MAXP];
  resolve_path(apk, apk_arg);
  if (!file_exists_w(apk)) { say("APK not found: %ls", apk); return 1; }

  ApkMeta m;
  unsigned char *icon = NULL; size_t icon_len = 0;
  if (!inspect_apk(apk, &m, &icon, &icon_len)) { say("Cannot open APK (invalid zip?): %ls", apk); return 1; }
  if (fw_override[0]) _snprintf(m.framework, sizeof(m.framework) - 1, "%s", detect_framework(&m, fw_override));
  say("app_name=%s", m.app_name);
  say("package=%s", m.package);
  say("version=%s (code %s)", m.version_name[0] ? m.version_name : "-", m.version_code[0] ? m.version_code : "-");
  say("framework=%s (arm64=%d dex=%d quest=%d vr_launcher=%d)", m.framework,
      m.has_arm64, m.has_dex, m.quest_compatible, m.vr_launcher);
  say("min_sdk=%s target_sdk=%s", m.min_sdk[0] ? m.min_sdk : "-",
      m.target_sdk[0] ? m.target_sdk : "-");
  for (int i = 0; i < m.nabis; ++i) say("abi=%s", m.abis[i]);
  say("icon=%s (%u bytes)", m.icon_ref[0] ? m.icon_ref : "(default)", (unsigned)icon_len);
  if (!m.package[0]) { say("ERROR: package name not found in AndroidManifest.xml"); free(icon); return 1; }
  if (inspect) { free(icon); return 0; }

  /* Offline Venture runs ARM64 VR payloads only. Reject HVR/32-bit early with
   * actionable guidance instead of producing an .exe that cannot start. */
  if (!strcmp(m.framework, "hvr") || !m.has_arm64) {
    say("ERROR: '%s' is %s (arm64=%d); offline PC conversion supports arm64-v8a Quest/OpenXR APKs only.",
        m.app_name, m.framework, m.has_arm64);
    say("Hint: use an arm64 Quest/OpenXR build, or port this HVR/32-bit package to arm64 OpenXR first.");
    free(icon); return 1;
  }
  int do_prepare = prepare >= 0 ? prepare : !(!strcmp(m.framework, "openxr") && !m.has_dex);

  wchar_t runtime_dir[MAXP], launcher[MAXP];
  if (runtime_arg) wcscpy_s(runtime_dir, MAXP, runtime_arg);
  else path_join(runtime_dir, MAXP, exe_dir, L"runtime");
  if (GetFileAttributesW(runtime_dir) == INVALID_FILE_ATTRIBUTES) {
    wchar_t combined[MAXP];
    PathCombineW(combined, exe_dir, L"..\\runtime");
    wcscpy_s(runtime_dir, MAXP, combined);
  }
  if (GetFileAttributesW(runtime_dir) == INVALID_FILE_ATTRIBUTES) {
    say("ERROR: Venture offline runtime folder not found: %ls", runtime_dir); free(icon); return 1;
  }
  if (launcher_arg) wcscpy_s(launcher, MAXP, launcher_arg);
  else {
    path_join(launcher, MAXP, exe_dir, L"bin\\launcher_x64.exe");
    if (!file_exists_w(launcher)) path_join(launcher, MAXP, exe_dir, L"launcher_x64.exe");
  }
  if (!file_exists_w(launcher)) { say("ERROR: launcher_x64.exe not found: %ls", launcher); free(icon); return 1; }

  wchar_t out_dir[MAXP];
  if (out_arg) resolve_path(out_dir, out_arg);
  else {
    wcscpy_s(out_dir, MAXP, apk);
    PathRemoveFileSpecW(out_dir);
  }
  ensure_dirs(out_dir);

  char title[MAXP];
  safe_filename(m.app_name, title, sizeof(title));
  wchar_t out_exe[MAXP], out_bat[MAXP], tmpzip[MAXP], cfgpath[MAXP], iconpath[MAXP];
  _snwprintf(out_exe, MAXP - 1, L"%s\\%s_PC.exe", out_dir, to_wide(title));
  _snwprintf(out_bat, MAXP - 1, L"%s\\\u6dfb\u52a0\u81f3SteamVR.bat", out_dir);
  _snwprintf(tmpzip, MAXP - 1, L"%s\\%s_PC.zip.tmp", out_dir, to_wide(title));
  _snwprintf(cfgpath, MAXP - 1, L"%s\\config.json", out_dir);
  _snwprintf(iconpath, MAXP - 1, L"%s\\icon.png", out_dir);
  out_exe[MAXP - 1] = out_bat[MAXP - 1] = tmpzip[MAXP - 1] = cfgpath[MAXP - 1] = iconpath[MAXP - 1] = 0;

  unsigned long long bundle_id = bundle_hash(apk);
  /* Zip payload: complete Venture runtime + game APK + icon + config.json. */
  char *zip_u8 = to_utf8(tmpzip);
  mz_zip_archive zw;
  memset(&zw, 0, sizeof(zw));
  say("Packing Venture offline runtime + APK (this may take a few seconds)...");
  if (!mz_zip_writer_init_file(&zw, zip_u8, 0)) { free(zip_u8); free(icon); return 1; }
  free(zip_u8);
  int ok = add_dir_to_zip(&zw, runtime_dir);
  if (ok) ok = write_all_w(iconpath, icon, icon_len);
  if (ok) ok = add_file_to_zip(&zw, iconpath, "icon.png");
  if (ok) {
    char *apku8 = to_utf8(apk);
    char entry[2048];
    _snprintf(entry, sizeof(entry) - 1, "game/%s", to_utf8(PathFindFileNameW(apk)));
    entry[sizeof(entry) - 1] = 0;
    ok = mz_zip_writer_add_file(&zw, entry, apku8, NULL, 0, MZ_NO_COMPRESSION);
    free(apku8);
  }
  for (int i = 0; i < nobbs && ok; ++i) {
    wchar_t obb[MAXP];
    resolve_path(obb, obbs[i]);
    if (!file_exists_w(obb)) { say("WARNING: OBB not found: %ls", obbs[i]); continue; }
    char entry[2048];
    _snprintf(entry, sizeof(entry) - 1, "game/%s", to_utf8(PathFindFileNameW(obb)));
    entry[sizeof(entry) - 1] = 0;
    ok = add_file_to_zip(&zw, obb, entry);
  }

  /* config.json consumed by launcher_x64.exe after extraction. */
  char *apk_leaf = to_utf8(PathFindFileNameW(apk));
  FILE *cf = NULL;
  if (ok) {
    cf = _wfopen(cfgpath, L"wb");
    if (cf) {
      fprintf(cf, "{\n  \"app_name\": "); json_quote(cf, m.app_name);
      fprintf(cf, ",\n  \"package\": "); json_quote(cf, m.package);
      fprintf(cf, ",\n  \"version_name\": "); json_quote(cf, m.version_name[0] ? m.version_name : m.version_code);
      char apk_entry[1024];
      _snprintf(apk_entry, sizeof(apk_entry) - 1, "game/%s", apk_leaf);
      apk_entry[sizeof(apk_entry) - 1] = 0;
      fprintf(cf, ",\n  \"apk\": "); json_quote(cf, apk_entry);
      fprintf(cf, ",\n  \"icon\": \"icon.png\",\n  \"venture_cli\": \"venture-cli.exe\",\n  \"framework\": ");
      json_quote(cf, m.framework);
      fprintf(cf, ",\n  \"steamvr\": %s,\n  \"prepare\": %s\n}\n",
              steamvr ? "true" : "false", do_prepare ? "true" : "false");
      fclose(cf); cf = NULL;
    } else ok = 0;
  }
  free(apk_leaf);
  if (ok) ok = add_file_to_zip(&zw, cfgpath, "config.json");
  mz_zip_writer_finalize_archive(&zw);
  mz_zip_writer_end(&zw);
  if (!ok) { say("ERROR: failed to pack runtime payload."); DeleteFileW(tmpzip); free(icon); return 1; }

  unsigned long long zsize = 0;
  if (!append_bundle(launcher, tmpzip, out_exe, bundle_id, &zsize)) {
    say("ERROR: failed to write %ls", out_exe); DeleteFileW(tmpzip); free(icon); return 1;
  }
  DeleteFileW(tmpzip);

  /* Convenience batch for adding to Steam / SteamVR later. */
  FILE *bf = _wfopen(out_bat, L"wb");
  if (bf) {
    fprintf(bf, "@echo off\r\nchcp 65001 >nul\r\n\"%%~dp0");
    char *exe_leaf = to_utf8(PathFindFileNameW(out_exe));
    fputs(exe_leaf, bf);
    fputs("\" --add-steam\r\npause\r\n", bf);
    free(exe_leaf);
    fclose(bf);
  }
  free(icon);
  say("Created: %ls (framework=%s, prepare=%d, %.1f MB)", out_exe, m.framework,
      do_prepare, (double)(zsize + 352 * 1024) / (1024.0 * 1024.0));
  if (steamvr) {
    if (steam_exists()) { say("Adding to Steam / SteamVR..."); run_add_steam(out_exe); }
    else say("Steam not detected; run the generated 添加至SteamVR.bat after installing Steam.");
  }
  return 0;
}
