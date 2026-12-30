/*
 * APK2PC Launcher - native Windows x64 single-game launcher generated from an APK.
 *
 * Run (double click or from Steam / SteamVR):
 *   import the bundled APK into Venture offline (no Meta account required),
 *   optionally start SteamVR, then launch the game with the "local" account.
 *
 * Switches:
 *   --info            print game metadata and exit
 *   --check           verify APK / Venture CLI without launching
 *   --install         import the APK only, do not start the game
 *   --add-steam       add this launcher to Steam / SteamVR (shortcuts.vdf)
 *   --no-steamvr      do not start SteamVR before the game
 *   --venture PATH    override Venture CLI path
 *   --console         attach a console window and echo output
 *   --dry-run         show commands without executing them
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
#include <direct.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#ifndef MINIZ_NO_ARCHIVE_WRITING_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS
#endif
#include "miniz.h"

#define MAXP 8192
#define BUNDLE_MAGIC "APK2PC01"
#define BUNDLE_TRAILER 24

static wchar_t g_base_dir[MAXP]; /* folder holding config.json, game/ and runtime/ */

/* ------------------------------- UTF-8 / UTF-16 ------------------------- */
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
static void log_line(const char *line);
static void say(const char *fmt, ...) {
  char buf[4096];
  va_list ap;
  va_start(ap, fmt);
  _vsnprintf(buf, sizeof(buf) - 1, fmt, ap);
  va_end(ap);
  buf[sizeof(buf) - 1] = 0;
  log_line(buf);
}

/* ------------------------------- file helpers --------------------------- */
static char *read_all(const wchar_t *path, size_t *out_len) {
  FILE *f = _wfopen(path, L"rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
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
static int copy_file_w(const wchar_t *src, const wchar_t *dst) {
  wchar_t tmp[MAXP];
  _snwprintf(tmp, MAXP - 1, L"%s.apk2pc.tmp", dst);
  tmp[MAXP - 1] = 0;
  if (!CopyFileW(src, tmp, FALSE)) return 0;
  if (!MoveFileExW(tmp, dst, MOVEFILE_REPLACE_EXISTING)) {
    DeleteFileW(tmp);
    return 0;
  }
  return 1;
}
static void path_join(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b) {
  _snwprintf(out, cap - 1, L"%s\\%s", a, b);
  out[cap - 1] = 0;
}
static int write_all_w(const wchar_t *path, const char *data, size_t len) {
  FILE *f = _wfopen(path, L"wb");
  if (!f) return 0;
  size_t got = fwrite(data, 1, len, f);
  fclose(f);
  return got == len;
}
static void ensure_dirs(const wchar_t *dir) {
  wchar_t tmp[MAXP];
  wcscpy_s(tmp, MAXP, dir);
  for (wchar_t *p = tmp + 3; *p; ++p) {
    if (*p == L'\\') { *p = 0; CreateDirectoryW(tmp, NULL); *p = L'\\'; }
  }
  CreateDirectoryW(tmp, NULL);
}

/* ------------------------ self-extracting bundle ------------------------ */
/* A bundled single-file exe ends with:
 *   [zip data] + "APK2PC01"(8) + uint64 zip_size + uint64 bundle_id
 * On first run the zip is extracted once into <exe_dir>\APK2PC_<id>
 * (right next to this exe, NOT into %LOCALAPPDATA%), so subsequent double-clicks
 * start immediately without re-extracting. */
typedef struct { unsigned long long zip_size, bundle_id; } BundleInfo;

static int read_bundle_trailer(const wchar_t *self, BundleInfo *bi, unsigned long long *self_size) {
  FILE *f = _wfopen(self, L"rb");
  if (!f) return 0;
  fseek(f, 0, SEEK_END);
  long long sz = _ftelli64(f);
  if (sz < BUNDLE_TRAILER) { fclose(f); return 0; }
  char tr[BUNDLE_TRAILER];
  _fseeki64(f, sz - BUNDLE_TRAILER, SEEK_SET);
  if (fread(tr, 1, BUNDLE_TRAILER, f) != BUNDLE_TRAILER) { fclose(f); return 0; }
  fclose(f);
  if (memcmp(tr, BUNDLE_MAGIC, 8)) return 0;
  unsigned long long z = 0, id = 0;
  for (int i = 0; i < 8; ++i) {
    z |= (unsigned long long)(unsigned char)tr[8 + i] << (8 * i);
    id |= (unsigned long long)(unsigned char)tr[16 + i] << (8 * i);
  }
  if (!z || z > (unsigned long long)sz - BUNDLE_TRAILER) return 0;
  bi->zip_size = z;
  bi->bundle_id = id;
  if (self_size) *self_size = (unsigned long long)sz;
  return 1;
}

static int extract_bundle(const wchar_t *self, const wchar_t *exe_dir,
                          const BundleInfo *bi,
                          unsigned long long self_size, wchar_t *cache_out) {
  /* Extract right next to the double-clicked exe, into <exe_dir>\APK2PC_<id>. */
  wchar_t id[40];
  _snwprintf(id, 39, L"APK2PC_%016llX", bi->bundle_id);
  id[39] = 0;
  path_join(cache_out, MAXP, exe_dir, id);
  ensure_dirs(cache_out);

  char marker[128];
  _snprintf(marker, sizeof(marker) - 1, "%llu:%llu", self_size, bi->zip_size);
  marker[sizeof(marker) - 1] = 0;
  wchar_t ready[MAXP];
  path_join(ready, MAXP, cache_out, L".ready");
  char *prev = read_all(ready, NULL);
  if (prev) {
    int same = !strcmp(prev, marker);
    free(prev);
    if (same) return 1;
  }

  /* Copy the appended zip out of our own executable. */
  wchar_t tmpzip[MAXP];
  path_join(tmpzip, MAXP, cache_out, L"bundle.zip");
  FILE *src = _wfopen(self, L"rb");
  FILE *dst = _wfopen(tmpzip, L"wb");
  if (!src || !dst) { if (src) fclose(src); if (dst) fclose(dst); return 0; }
  _fseeki64(src, (long long)(self_size - BUNDLE_TRAILER - bi->zip_size), SEEK_SET);
  char *buf = (char *)malloc(256 * 1024);
  if (!buf) { fclose(src); fclose(dst); return 0; }
  unsigned long long left = bi->zip_size;
  size_t chunk_cap = 256 * 1024;
  while (left > 0) {
    size_t want = left < chunk_cap ? (size_t)left : chunk_cap;
    size_t got = fread(buf, 1, want, src);
    if (got != want || fwrite(buf, 1, got, dst) != got) { free(buf); fclose(src); fclose(dst); return 0; }
    left -= got;
  }
  free(buf);
  fclose(src);
  fclose(dst);

  char *zip_u8 = to_utf8(tmpzip);
  mz_zip_archive zip;
  memset(&zip, 0, sizeof(zip));
  int ok = mz_zip_reader_init_file(&zip, zip_u8, 0);
  free(zip_u8);
  if (!ok) { DeleteFileW(tmpzip); return 0; }
  mz_uint count = mz_zip_reader_get_num_files(&zip);
  for (mz_uint i = 0; i < count; ++i) {
    char name[1024];
    if (!mz_zip_reader_get_filename(&zip, i, name, sizeof(name))) continue;
    if (!name[0] || name[0] == '/' || name[0] == '\\' || strstr(name, "..")) continue;
    for (char *p = name; *p; ++p) if (*p == '/') *p = '\\';
    wchar_t *wrel = to_wide(name);
    wchar_t out[MAXP];
    path_join(out, MAXP, cache_out, wrel);
    free(wrel);
    wchar_t parent[MAXP];
    wcscpy_s(parent, MAXP, out);
    PathRemoveFileSpecW(parent);
    ensure_dirs(parent);
    char *out_u8 = to_utf8(out);
    ok = mz_zip_reader_extract_to_file(&zip, i, out_u8, 0);
    free(out_u8);
    if (!ok) break;
  }
  mz_zip_reader_end(&zip);
  if (!ok) { DeleteFileW(tmpzip); return 0; }
  DeleteFileW(tmpzip);
  write_all_w(ready, marker, strlen(marker));
  return 1;
}

/* ------------------------------- config.json ---------------------------- */
typedef struct {
  char app_name[512];
  char package[256];
  char version_name[128];
  char apk[1024];
  char icon[1024];
  char venture_cli[1024];
  char steamvr_hint[2048];
  char framework[32]; /* quest | openxr | hvr | generic */
  int steamvr;
  int prepare; /* first-run JIT / DEX warm-up (Venture --prepare) */
  int android_2d; /* enable Venture Android 2D support (layoutlib) for 2D UI games */
} Config;

static void json_unescape(const char *src, char *dst, size_t cap) {
  size_t j = 0;
  for (size_t i = 0; src[i] && j + 1 < cap; ++i) {
    if (src[i] == '\\' && src[i + 1]) {
      ++i;
      switch (src[i]) {
        case 'n': dst[j++] = '\n'; break;
        case 'r': dst[j++] = '\r'; break;
        case 't': dst[j++] = '\t'; break;
        case '"': dst[j++] = '"'; break;
        case '\\': dst[j++] = '\\'; break;
        case '/': dst[j++] = '/'; break;
        default: dst[j++] = src[i]; break;
      }
    } else dst[j++] = src[i];
  }
  dst[j] = 0;
}
static const char *json_value(const char *json, const char *key) {
  char quoted[128];
  _snprintf(quoted, sizeof(quoted) - 1, "\"%s\"", key);
  quoted[sizeof(quoted) - 1] = 0;
  const char *p = strstr(json, quoted);
  while (p) {
    const char *q = p + strlen(quoted);
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
    if (*q == ':') {
      ++q;
      while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') ++q;
      return q;
    }
    p = strstr(p + 1, quoted);
  }
  return NULL;
}
static void json_string(const char *json, const char *key, char *dst, size_t cap) {
  dst[0] = 0;
  const char *v = json_value(json, key);
  if (!v || *v != '"') return;
  const char *q = v + 1;
  while (*q && *q != '"') {
    if (*q == '\\' && q[1]) ++q;
    ++q;
  }
  size_t n = (size_t)(q - (v + 1));
  char *raw = (char *)malloc(n + 1);
  if (!raw) return;
  memcpy(raw, v + 1, n);
  raw[n] = 0;
  json_unescape(raw, dst, cap);
  free(raw);
}
static int json_bool(const char *json, const char *key, int fallback) {
  const char *v = json_value(json, key);
  if (!v) return fallback;
  if (!strncmp(v, "true", 4)) return 1;
  if (!strncmp(v, "false", 5)) return 0;
  return fallback;
}
static int load_config(const wchar_t *dir, Config *c) {
  memset(c, 0, sizeof(*c));
  wchar_t path[MAXP];
  path_join(path, MAXP, dir, L"config.json");
  char *json = read_all(path, NULL);
  if (!json) return 0;
  json_string(json, "app_name", c->app_name, sizeof(c->app_name));
  json_string(json, "package", c->package, sizeof(c->package));
  json_string(json, "version_name", c->version_name, sizeof(c->version_name));
  json_string(json, "apk", c->apk, sizeof(c->apk));
  json_string(json, "icon", c->icon, sizeof(c->icon));
  json_string(json, "venture_cli", c->venture_cli, sizeof(c->venture_cli));
  json_string(json, "steamvr_hint", c->steamvr_hint, sizeof(c->steamvr_hint));
  json_string(json, "framework", c->framework, sizeof(c->framework));
  c->steamvr = json_bool(json, "steamvr", 1);
  c->prepare = json_bool(json, "prepare", 1);
  c->android_2d = json_bool(json, "android_2d", 0);
  free(json);
  return 1;
}

/* ------------------------------- logging -------------------------------- */
static wchar_t g_log_path[MAXP];
static int g_console = 1; /* show a console by default so double-clicking gives visible feedback */

/* Write UTF-8 text to the console as UTF-16 wide characters via WriteConsoleW,
 * which is immune to the console code page / CRT locale (no more garbled CJK).
 * Falls back to raw UTF-8 bytes if the handle is redirected (pipe/file). */
static void console_write_utf8(const char *s) {
  if (!g_console || !s) return;
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (h != INVALID_HANDLE_VALUE && h) {
    wchar_t *w = to_wide(s);
    DWORD n = (DWORD)wcslen(w), written = 0;
    if (n && WriteConsoleW(h, w, n, &written, NULL)) { free(w); return; }
    free(w);
  }
  fputs(s, stdout);
  fflush(stdout);
}
static void console_line(const char *s) {
  console_write_utf8(s);
  console_write_utf8("\n");
}
/* Pick a font with CJK glyphs so Chinese renders cleanly in conhost. */
static void setup_console_font(void) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (h == INVALID_HANDLE_VALUE || !h) return;
  CONSOLE_FONT_INFOEX cfi;
  memset(&cfi, 0, sizeof(cfi));
  cfi.cbSize = sizeof(cfi);
  if (GetCurrentConsoleFontEx(h, FALSE, &cfi)) {
    wcscpy_s(cfi.FaceName, LF_FACESIZE, L"Microsoft YaHei");
    SetCurrentConsoleFontEx(h, FALSE, &cfi);
  }
}
static void log_line(const char *line) {
  FILE *f = _wfopen(g_log_path, L"a");
  if (f) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_s(&tm, &t);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] %s\n", tm.tm_year + 1900, tm.tm_mon + 1,
            tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, line);
    fclose(f);
  }
  console_line(line);
}
static void error_box(const char *msg) {
  wchar_t *w = to_wide(msg);
  log_line(msg);
  if (g_console) {
    char prefixed[4352];
    _snprintf(prefixed, sizeof(prefixed) - 1, "ERROR: %s", msg);
    prefixed[sizeof(prefixed) - 1] = 0;
    console_line(prefixed);
  } else {
    MessageBoxW(NULL, w, L"APK2PC", MB_OK | MB_ICONERROR);
  }
  free(w);
}

/* ----------------------- console-as-host / job control ------------------ */
static HANDLE g_game_job = NULL;   /* job holding the game process tree */
static HANDLE g_game_proc = NULL;  /* direct handle to the play process */
static int g_hold_console = 0;     /* keep console open after normal exit */

static void hold_console_on_exit(void) {
  if (g_hold_console && g_console) {
    console_line("");
    console_line("--------------------------------------------------------");
    console_line("游戏已结束。按任意键关闭此窗口，或直接点右上角 X 关闭。");
    getchar();
  }
}

static BOOL WINAPI console_ctrl_handler(DWORD type) {
  if (type == CTRL_CLOSE_EVENT || type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
    /* Closing the console window terminates the whole game process tree. */
    g_hold_console = 0; /* user is closing us: do not wait on atexit */
    if (g_game_job) TerminateJobObject(g_game_job, 0);
    if (g_game_proc) TerminateProcess(g_game_proc, 0);
    if (g_console) {
      console_line("");
      console_line("已关闭控制台，正在结束游戏...");
    }
    ExitProcess(0);
  }
  return FALSE;
}

/* ------------------------------- process -------------------------------- */
static int run_process(const wchar_t *exe, const wchar_t *params, const wchar_t *log_file) {
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);

  SECURITY_ATTRIBUTES sa;
  sa.nLength = sizeof(sa);
  sa.lpSecurityDescriptor = NULL;
  sa.bInheritHandle = TRUE;
  HANDLE hlog = CreateFileW(log_file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &sa, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (hlog != INVALID_HANDLE_VALUE) {
    SetFilePointer(hlog, 0, NULL, FILE_END);
    si.dwFlags |= STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = hlog;
    si.hStdError = hlog;
  }
  wchar_t *cmd = (wchar_t *)calloc(MAXP, sizeof(wchar_t));
  _snwprintf(cmd, MAXP - 1, L"\"%s\" %s", exe, params ? params : L"");
  cmd[MAXP - 1] = 0;

  /* Venture resolves java/, json tables and venture-runtime.exe relative to CWD. */
  wchar_t child_cwd[MAXP];
  wcscpy_s(child_cwd, MAXP, exe);
  PathRemoveFileSpecW(child_cwd);
  int use_job = (g_game_job != NULL);
  DWORD flags = CREATE_NO_WINDOW | (use_job ? CREATE_SUSPENDED : 0);
  int ok = CreateProcessW(exe, cmd, NULL, NULL, hlog != INVALID_HANDLE_VALUE,
                          flags, NULL, child_cwd, &si, &pi);
  free(cmd);
  if (hlog != INVALID_HANDLE_VALUE) CloseHandle(hlog);
  if (!ok) {
    char msg[1024], *u = to_utf8(exe);
    snprintf(msg, sizeof(msg) - 1, "CreateProcess failed (GetLastError=%lu) for %s", (unsigned long)GetLastError(), u);
    msg[sizeof(msg) - 1] = 0;
    free(u);
    log_line(msg);
    return -1;
  }
  if (use_job) {
    /* Attach the whole game tree to the job, then start it. */
    if (!AssignProcessToJobObject(g_game_job, pi.hProcess)) {
      char msg[512];
      _snprintf(msg, sizeof(msg) - 1, "AssignProcessToJobObject failed (GetLastError=%lu)",
                (unsigned long)GetLastError());
      msg[sizeof(msg) - 1] = 0;
      log_line(msg);
    }
    g_game_proc = pi.hProcess;
    ResumeThread(pi.hThread);
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return (int)code;
}

/* ------------------------------- Venture lookup ------------------------- */
static int file_exists_w(const wchar_t *p) {
  DWORD a = GetFileAttributesW(p);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int find_venture(const Config *c, const wchar_t *override_path, wchar_t *out) {
  wchar_t envbuf[MAXP];
  const wchar_t *candidates[16];
  int n = 0;
  if (override_path && *override_path) candidates[n++] = override_path;
  if (c->venture_cli[0]) {
    wchar_t *w = to_wide(c->venture_cli);
    for (wchar_t *p = w; *p; ++p) if (*p == L'/') *p = L'\\';
    if (w[0] != L'\\' && (w[1] != L':' || w[0] == 0)) {
      wchar_t full[MAXP];
      path_join(full, MAXP, g_base_dir, w);
      candidates[n++] = _wcsdup(full);
    } else candidates[n++] = w;
  }
  DWORD len = GetEnvironmentVariableW(L"VENTURE_CLI", envbuf, MAXP);
  if (len > 0 && len < MAXP) candidates[n++] = _wcsdup(envbuf);
  {
    wchar_t p[MAXP];
    path_join(p, MAXP, g_base_dir, L"venture-cli.exe");
    candidates[n++] = _wcsdup(p);
    path_join(p, MAXP, g_base_dir, L"runtime\\venture-cli.exe");
    candidates[n++] = _wcsdup(p);
  }
  const wchar_t *programs[] = {
    L"ProgramFiles", L"ProgramFiles(x86)", L"LOCALAPPDATA", L"USERPROFILE"
  };
  const wchar_t *subs[] = {
    L"\\Venture\\venture-cli.exe",
    L"\\Venture\\bin\\venture-cli.exe",
    L"\\Venture Emulator\\venture-cli.exe",
    L"\\Programs\\Venture\\venture-cli.exe"
  };
  for (int i = 0; i < 4; ++i) {
    len = GetEnvironmentVariableW(programs[i], envbuf, MAXP);
    if (len <= 0 || len >= MAXP) continue;
    wchar_t *base = _wcsdup(envbuf);
    for (int j = 0; j < 4; ++j) {
      wchar_t p[MAXP];
      _snwprintf(p, MAXP - 1, L"%s%s", base, subs[j]);
      p[MAXP - 1] = 0;
      candidates[n++] = _wcsdup(p);
    }
    free(base);
  }
  candidates[n++] = L"venture-cli.exe"; /* PATH */
  for (int i = 0; i < n; ++i) {
    if (file_exists_w(candidates[i]) || !wcschr(candidates[i], L'\\')) {
      wcscpy_s(out, MAXP, candidates[i]);
      return 1;
    }
  }
  out[0] = 0;
  return 0;
}

/* ---------------------- Venture first-launch preparation ---------------- */
/* Follows Venture's core performance design: before the first game launch,
 * run `venture-runtime --prepare` at idle priority so native libraries are
 * extracted, APK Java is DEX->class converted and verified, and guest code is
 * translated into the portable block cache. Later runs start warm. */
static int find_install_dir(const wchar_t *games, const char *package, wchar_t *out) {
  if (!games[0] || !package[0]) return 0;
  wchar_t pkgdir[MAXP];
  path_join(pkgdir, MAXP, games, to_wide(package));
  wchar_t pattern[MAXP];
  path_join(pattern, MAXP, pkgdir, L"*");
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pattern, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  unsigned long long best = 0;
  wchar_t best_name[MAXP] = {0};
  do {
    if (fd.cFileName[0] < L'0' || fd.cFileName[0] > L'9') continue;
    wchar_t p[MAXP], plan[MAXP];
    path_join(p, MAXP, pkgdir, fd.cFileName);
    path_join(plan, MAXP, p, L"plan.json");
    if (!file_exists_w(plan)) continue;
    unsigned long long v = _wcstoui64(fd.cFileName, NULL, 10);
    if (v > best || !best_name[0]) { best = v; wcscpy_s(best_name, MAXP, fd.cFileName); }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  if (!best_name[0]) return 0;
  path_join(out, MAXP, pkgdir, best_name);
  return 1;
}

static void prepare_first_launch(const Config *c, const wchar_t *venture_cli, int dry_run) {
  if (!c->prepare || !c->package[0]) return;
  wchar_t runtime_exe[MAXP];
  wcscpy_s(runtime_exe, MAXP, venture_cli);
  PathRemoveFileSpecW(runtime_exe);
  path_join(runtime_exe, MAXP, runtime_exe, L"venture-runtime.exe");
  if (!file_exists_w(runtime_exe)) return;

  wchar_t status_log[MAXP];
  path_join(status_log, MAXP, g_base_dir, L"venture-status.log");
  DeleteFileW(status_log);
  wchar_t params[MAXP];
  wcscpy_s(params, MAXP, L"--json --offline status");
  if (run_process(venture_cli, params, status_log) != 0) {
    say("Venture status query failed; skipping first-launch preparation.");
    return;
  }
  char *status = read_all(status_log, NULL);
  char games_utf8[MAXP];
  games_utf8[0] = 0;
  if (status) json_string(status, "gamesFolder", games_utf8, sizeof(games_utf8));
  free(status);
  wchar_t install[MAXP];
  if (!find_install_dir(to_wide(games_utf8), c->package, install)) {
    say("Installed game directory not found; skipping first-launch preparation.");
    return;
  }

  /* One preparation per runtime bundle + installed version. */
  WIN32_FILE_ATTRIBUTE_DATA rt;
  if (!GetFileAttributesExW(runtime_exe, GetFileExInfoStandard, &rt)) return;
  char marker[512];
  _snprintf(marker, sizeof(marker) - 1, "%llu:%lu:%lu",
            ((unsigned long long)rt.nFileSizeHigh << 32) | rt.nFileSizeLow,
            rt.ftLastWriteTime.dwHighDateTime, rt.ftLastWriteTime.dwLowDateTime);
  marker[sizeof(marker) - 1] = 0;
  wchar_t marker_path[MAXP];
  path_join(marker_path, MAXP, g_base_dir, L".prepared");
  char *prev = read_all(marker_path, NULL);
  if (prev && !strcmp(prev, marker)) { free(prev); return; }
  free(prev);

  wchar_t *w_pkg = to_wide(c->package);
  wchar_t prep_log[MAXP];
  path_join(prep_log, MAXP, g_base_dir, L"venture-prepare.log");
  _snwprintf(params, MAXP - 1,
             L"--game \"%s\" --package \"%s\" --account local --prepare --log \"%s\"",
             install, w_pkg, prep_log);
  params[MAXP - 1] = 0;
  free(w_pkg);
  say("Preparing first launch (DEX conversion + JIT block cache, idle priority)...");
  int rc = 0;
  if (!dry_run) rc = run_process(runtime_exe, params, prep_log);
  say("Preparation finished (exit %d).", rc);
  if (rc == 0) write_all_w(marker_path, marker, strlen(marker));
}

/* ------------------------------- Steam VDF ------------------------------ */
typedef struct Vdf Vdf;
struct Vdf {
  char *key;
  int type; /* 0 = block, 1 = string, 2 = int32 */
  char *str;
  uint32_t num;
  Vdf **kids;
  int nkids, cap;
};
static Vdf *vdf_new(const char *key, int type) {
  Vdf *v = (Vdf *)calloc(1, sizeof(Vdf));
  v->key = strdup(key ? key : "");
  v->type = type;
  return v;
}
static void vdf_add(Vdf *parent, Vdf *kid) {
  if (parent->nkids == parent->cap) {
    parent->cap = parent->cap ? parent->cap * 2 : 16;
    parent->kids = (Vdf **)realloc(parent->kids, (size_t)parent->cap * sizeof(Vdf *));
  }
  parent->kids[parent->nkids++] = kid;
}
static Vdf *vdf_get(const Vdf *v, const char *key) {
  if (!v) return NULL;
  for (int i = 0; i < v->nkids; ++i)
    if (!_stricmp(v->kids[i]->key, key)) return v->kids[i];
  return NULL;
}
static void vdf_free(Vdf *v) {
  if (!v) return;
  for (int i = 0; i < v->nkids; ++i) vdf_free(v->kids[i]);
  free(v->kids); free(v->key); free(v->str); free(v);
}
typedef struct { const char *p; const char *end; } VdfCur;
static void vdf_skip_ws(VdfCur *c) {
  while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n')) ++c->p;
}
static char *vdf_read_str(VdfCur *c) {
  vdf_skip_ws(c);
  if (c->p >= c->end || *c->p != '"') return NULL;
  const char *start = ++c->p;
  char *s = (char *)malloc((size_t)(c->end - start) + 1);
  size_t j = 0;
  while (c->p < c->end && *c->p != '"') {
    if (*c->p == '\\' && c->p + 1 < c->end && c->p[1] == '"') ++c->p;
    s[j++] = *c->p++;
  }
  s[j] = 0;
  if (c->p < c->end) ++c->p;
  (void)start;
  return s;
}
static Vdf *vdf_parse_node(VdfCur *c, char *key) {
  vdf_skip_ws(c);
  if (c->p >= c->end) return NULL;
  unsigned char t = (unsigned char)*c->p;
  if (t == '{') {
    ++c->p;
    Vdf *block = vdf_new(key, 0);
    for (;;) {
      vdf_skip_ws(c);
      if (c->p >= c->end) break;
      if (*c->p == '}') { ++c->p; break; }
      char *k = vdf_read_str(c);
      if (!k) break;
      Vdf *kid = vdf_parse_node(c, k);
      free(k);
      if (kid) vdf_add(block, kid);
      else break;
    }
    return block;
  }
  if (t == 2 || t == 1) {
    ++c->p;
    if (t == 2) {
      if (c->p + 4 > c->end) return NULL;
      const unsigned char *u = (const unsigned char *)c->p;
      uint32_t num = (uint32_t)u[0] | ((uint32_t)u[1] << 8) |
                     ((uint32_t)u[2] << 16) | ((uint32_t)u[3] << 24);
      c->p += 4;
      if (c->p < c->end && *c->p == 8) ++c->p;
      Vdf *v = vdf_new(key, 2);
      v->num = num;
      return v;
    }
    char *s = vdf_read_str(c);
    if (c->p < c->end && *c->p == 0) ++c->p;
    Vdf *v = vdf_new(key, 1);
    v->str = s ? s : strdup("");
    return v;
  }
  char *s = vdf_read_str(c);
  Vdf *v = vdf_new(key, 1);
  v->str = s ? s : strdup("");
  return v;
}
static Vdf *vdf_parse(const char *data, size_t len) {
  VdfCur c = {data, data + len};
  Vdf *root = vdf_new("root", 0);
  while (c.p < c.end) {
    vdf_skip_ws(&c);
    if (c.p >= c.end) break;
    char *k = vdf_read_str(&c);
    if (!k) break;
    Vdf *kid = vdf_parse_node(&c, k);
    free(k);
    if (kid) vdf_add(root, kid);
    else break;
  }
  return root;
}
/* Steam's shortcuts.vdf keeps backslashes literal and only escapes quotes. */
static void vdf_write_str(FILE *f, const char *s) {
  fputc('"', f);
  for (const unsigned char *p = (const unsigned char *)s; *p; ++p)
    if (*p == '"') { fputc('\\', f); fputc(*p, f); }
    else fputc(*p, f);
  fputc('"', f);
}
static void vdf_emit(FILE *f, const Vdf *v, int depth) {
  for (int i = 0; i < depth; ++i) fputs("\t", f);
  vdf_write_str(f, v->key);
  if (v->type == 0) {
    fputs("\n", f);
    for (int i = 0; i < depth; ++i) fputs("\t", f);
    fputs("{\n", f);
    for (int i = 0; i < v->nkids; ++i) vdf_emit(f, v->kids[i], depth + 1);
    for (int i = 0; i < depth; ++i) fputs("\t", f);
    fputs("}\n", f);
  } else if (v->type == 2) {
    fputc(2, f);
    fwrite(&v->num, 4, 1, f);
    fputc(8, f);
    fputc('\n', f);
  } else {
    fputc(1, f);
    vdf_write_str(f, v->str ? v->str : "");
    fputc(0, f);
    fputc('\n', f);
  }
}
static uint32_t steam_appid(const char *exe, const char *name) {
  uint32_t crc = 0xffffffffu;
  const char *parts[2] = {exe, name};
  for (int k = 0; k < 2; ++k)
    for (const unsigned char *p = (const unsigned char *)parts[k]; *p; ++p) {
      crc ^= *p;
      for (int i = 0; i < 8; ++i)
        crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
  return (crc ^ 0xffffffffu) | 0x80000000u;
}
static void vdf_put_str(Vdf *obj, const char *key, const char *val) {
  for (int i = 0; i < obj->nkids; ++i)
    if (!_stricmp(obj->kids[i]->key, key) && obj->kids[i]->type == 1) {
      free(obj->kids[i]->str);
      obj->kids[i]->str = strdup(val);
      return;
    }
  Vdf *v = vdf_new(key, 1);
  v->str = strdup(val);
  vdf_add(obj, v);
}
static void vdf_put_int(Vdf *obj, const char *key, uint32_t num) {
  for (int i = 0; i < obj->nkids; ++i)
    if (!_stricmp(obj->kids[i]->key, key) && obj->kids[i]->type == 2) {
      obj->kids[i]->num = num;
      return;
    }
  Vdf *v = vdf_new(key, 2);
  v->num = num;
  vdf_add(obj, v);
}

static int get_steam_root(wchar_t *out) {
  wchar_t buf[MAXP];
  DWORD len = GetEnvironmentVariableW(L"STEAM_PATH", buf, MAXP);
  if (len > 0 && len < MAXP && PathIsDirectoryW(buf)) { wcscpy_s(out, MAXP, buf); return 1; }
  HKEY key;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", 0, KEY_READ, &key) == ERROR_SUCCESS) {
    len = MAXP * sizeof(wchar_t);
    if (RegQueryValueExW(key, L"SteamPath", NULL, NULL, (LPBYTE)buf, &len) == ERROR_SUCCESS && len < MAXP * sizeof(wchar_t)) {
      RegCloseKey(key);
      if (PathIsDirectoryW(buf)) { wcscpy_s(out, MAXP, buf); return 1; }
    }
    RegCloseKey(key);
  }
  const wchar_t *common[] = {
    L"C:\\Program Files (x86)\\Steam", L"C:\\Program Files\\Steam",
    L"D:\\Steam", L"D:\\Program Files (x86)\\Steam", L"E:\\Steam"
  };
  for (int i = 0; i < 5; ++i)
    if (PathIsDirectoryW(common[i])) { wcscpy_s(out, MAXP, common[i]); return 1; }
  return 0;
}
static int get_steam_userdata(const wchar_t *steam, wchar_t *out) {
  wchar_t env[MAXP];
  DWORD len = GetEnvironmentVariableW(L"APK2PC_STEAM_USERDATA", env, MAXP);
  if (len > 0 && len < MAXP && PathIsDirectoryW(env)) { wcscpy_s(out, MAXP, env); return 1; }
  wchar_t root[MAXP], sub[MAXP], pattern[MAXP];
  path_join(root, MAXP, steam, L"userdata");
  WIN32_FIND_DATAW fd;
  path_join(pattern, MAXP, root, L"*");
  HANDLE h = FindFirstFileW(pattern, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  FILETIME best = {0, 0};
  wchar_t best_path[MAXP];
  best_path[0] = 0;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
    if (!*fd.cFileName || fd.cFileName[0] < L'0' || fd.cFileName[0] > L'9') continue;
    path_join(sub, MAXP, root, fd.cFileName);
    wchar_t cfg[MAXP], shortcuts[MAXP];
    path_join(cfg, MAXP, sub, L"config");
    if (!PathIsDirectoryW(cfg)) continue;
    path_join(shortcuts, MAXP, cfg, L"shortcuts.vdf");
    FILETIME ft = fd.ftLastWriteTime;
    HANDLE f = CreateFileW(shortcuts, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
      GetFileTime(f, NULL, NULL, &ft);
      CloseHandle(f);
    }
    if (!best_path[0] || CompareFileTime(&ft, &best) > 0) {
      best = ft;
      wcscpy_s(best_path, MAXP, cfg);
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  if (!best_path[0]) return 0;
  wcscpy_s(out, MAXP, best_path);
  return 1;
}

static int add_to_steam(const Config *c, const wchar_t *self_exe) {
  wchar_t steam[MAXP], userdata[MAXP], shortcuts[MAXP], grid[MAXP];
  if (!get_steam_root(steam)) {
    error_box("Steam was not found. Set STEAM_PATH or start Steam once, then run --add-steam.");
    return 1;
  }
  if (!get_steam_userdata(steam, userdata)) {
    error_box("Steam userdata/config was not found. Start Steam and sign in, then run --add-steam.");
    return 1;
  }
  path_join(shortcuts, MAXP, userdata, L"shortcuts.vdf");
  path_join(grid, MAXP, userdata, L"grid");
  CreateDirectoryW(grid, NULL);

  char *exe = to_utf8(self_exe);
  char *name = c->app_name[0] ? strdup(c->app_name) : strdup(c->package[0] ? c->package : "APK2PC Game");
  wchar_t self_dir[MAXP];
  wcscpy_s(self_dir, MAXP, self_exe);
  PathRemoveFileSpecW(self_dir);
  char *dir = to_utf8(self_dir);
  wchar_t icon_path[MAXP];
  wchar_t *icon_rel = to_wide(c->icon[0] ? c->icon : "icon.png");
  for (wchar_t *p = icon_rel; *p; ++p) if (*p == L'/') *p = L'\\';
  path_join(icon_path, MAXP, g_base_dir, icon_rel);
  free(icon_rel);
  char *icon = to_utf8(icon_path);
  if (!file_exists_w(icon_path)) { free(icon); icon = strdup(""); }

  size_t len = 0;
  char *data = read_all(shortcuts, &len);
  Vdf *root = data ? vdf_parse(data, len) : vdf_new("root", 0);
  free(data);
  Vdf *list = vdf_get(root, "shortcuts");
  if (!list || list->type != 0) {
    list = vdf_new("shortcuts", 0);
    vdf_add(root, list);
  }
  uint32_t appid = steam_appid(exe, name);
  int next = 0;
  for (int i = 0; i < list->nkids; ++i) {
    Vdf *e = list->kids[i];
    Vdf *v_exe = vdf_get(e, "exe");
    if (v_exe && v_exe->str && !_stricmp(v_exe->str, exe)) {
      Vdf *v_id = vdf_get(e, "appid");
      if (v_id && v_id->type == 2) appid = (uint32_t)v_id->num;
      vdf_put_str(e, "appname", name);
      vdf_put_str(e, "exe", exe);
      vdf_put_str(e, "StartDir", dir);
      if (icon[0]) vdf_put_str(e, "icon", icon);
      vdf_put_int(e, "OpenVR", 1);
      vdf_put_int(e, "AllowOverlay", 1);
      vdf_put_int(e, "AllowDesktopConfig", 1);
      goto saved;
    }
    int n = atoi(e->key);
    if (n >= next) next = n + 1;
  }
  {
    char key[32];
    _snprintf(key, sizeof(key) - 1, "%d", next);
    key[sizeof(key) - 1] = 0;
    Vdf *e = vdf_new(key, 0);
    char idstr[32];
    _snprintf(idstr, sizeof(idstr) - 1, "%u", appid);
    idstr[sizeof(idstr) - 1] = 0;
    vdf_put_int(e, "appid", (uint32_t)appid);
    vdf_put_str(e, "appname", name);
    vdf_put_str(e, "exe", exe);
    vdf_put_str(e, "StartDir", dir);
    vdf_put_str(e, "LaunchOptions", "");
    if (icon[0]) vdf_put_str(e, "icon", icon);
    vdf_put_int(e, "OpenVR", 1);
    vdf_put_int(e, "AllowOverlay", 1);
    vdf_put_int(e, "AllowDesktopConfig", 1);
    Vdf *tags = vdf_new("tags", 0);
    vdf_put_str(tags, "0", "APK2PC");
    vdf_add(e, tags);
    vdf_add(list, e);
  }
saved:
  {
    wchar_t bak[MAXP];
    _snwprintf(bak, MAXP - 1, L"%s.apk2pc.bak", shortcuts);
    bak[MAXP - 1] = 0;
    if (file_exists_w(shortcuts) && !file_exists_w(bak)) CopyFileW(shortcuts, bak, FALSE);
    wchar_t tmp[MAXP];
    _snwprintf(tmp, MAXP - 1, L"%s.apk2pc.tmp", shortcuts);
    tmp[MAXP - 1] = 0;
    FILE *f = _wfopen(tmp, L"wb");
    if (!f) { error_box("Could not write Steam's shortcuts.vdf."); vdf_free(root); return 1; }
    fputs("\"shortcuts\"\n{\n", f);
    for (int i = 0; i < list->nkids; ++i) vdf_emit(f, list->kids[i], 1);
    fputs("}\n", f);
    fclose(f);
    if (!MoveFileExW(tmp, shortcuts, MOVEFILE_REPLACE_EXISTING)) {
      DeleteFileW(tmp);
      error_box("Could not replace Steam's shortcuts.vdf.");
      vdf_free(root);
      return 1;
    }
  }
  if (icon[0]) {
    char id[32];
    _snprintf(id, sizeof(id) - 1, "%u", appid);
    id[sizeof(id) - 1] = 0;
    wchar_t target[MAXP];
    _snwprintf(target, MAXP - 1, L"%s\\%hs_icon.png", grid, id);
    target[MAXP - 1] = 0;
    if (!file_exists_w(target)) copy_file_w(icon_path, target);
    _snwprintf(target, MAXP - 1, L"%s\\%hsp.png", grid, id);
    target[MAXP - 1] = 0;
    if (!file_exists_w(target)) copy_file_w(icon_path, target);
  }
  say("Added '%s' to Steam (AppID %u). Restart Steam to see it in your library and SteamVR.", name, appid);
  vdf_free(root);
  free(exe); free(name); free(dir); free(icon);
  return 0;
}

/* ------------------------------- SteamVR start -------------------------- */
static void start_steamvr(const wchar_t *steam_hint) {
  wchar_t steam[MAXP], exe[MAXP];
  if (get_steam_root(steam)) {
    path_join(exe, MAXP, steam, L"steamapps\\common\\SteamVR\\bin\\win64\\vrstartup.exe");
    if (file_exists_w(exe)) {
      ShellExecuteW(NULL, L"open", exe, NULL, NULL, SW_SHOWNORMAL);
      say("Started SteamVR.");
      return;
    }
  }
  if (steam_hint && *steam_hint && file_exists_w(steam_hint)) {
    ShellExecuteW(NULL, L"open", steam_hint, NULL, NULL, SW_SHOWNORMAL);
    say("Started SteamVR helper.");
    return;
  }
  ShellExecuteW(NULL, L"open", L"steam://run/250820", NULL, NULL, SW_SHOWNORMAL);
  say("Requested SteamVR from Steam.");
}

/* ------------------------------- main ----------------------------------- */
int wmain(int argc, wchar_t **argv) {
  wchar_t self[MAXP];
  GetModuleFileNameW(NULL, self, MAXP);
  wchar_t dir[MAXP];
  wcscpy_s(dir, MAXP, self);
  PathRemoveFileSpecW(dir);

  /* Parse arguments and open the console first, so even the first-run unpack
   * shows visible progress and responds to closing the window. */
  int show_info = 0, check_only = 0, install_only = 0, add_steam = 0, no_steamvr = 0, dry_run = 0, no_prepare = 0;
  const wchar_t *venture_override = NULL;
  for (int i = 1; i < argc; ++i) {
    const wchar_t *a = argv[i];
    if (!wcscmp(a, L"--console")) g_console = 1;
    else if (!wcscmp(a, L"--no-console")) g_console = 0;
    else if (!wcscmp(a, L"--info")) show_info = 1;
    else if (!wcscmp(a, L"--check")) check_only = 1;
    else if (!wcscmp(a, L"--install")) install_only = 1;
    else if (!wcscmp(a, L"--add-steam")) add_steam = 1;
    else if (!wcscmp(a, L"--no-steamvr")) no_steamvr = 1;
    else if (!wcscmp(a, L"--no-prepare")) no_prepare = 1;
    else if (!wcscmp(a, L"--dry-run")) dry_run = 1;
    else if (!wcscmp(a, L"--venture") && i + 1 < argc) venture_override = argv[++i];
  }
  if (getenv("APK2PC_CONSOLE")) g_console = 1;
  if (g_console && !GetConsoleWindow()) {
    AllocConsole();
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    /* Redirect stdio to the newly allocated console when launched with -mwindows. */
    FILE *fp = NULL;
    freopen_s(&fp, "CONOUT$", "w", stdout);
    freopen_s(&fp, "CONOUT$", "w", stderr);
    freopen_s(&fp, "CONIN$", "r", stdin);
    SetConsoleTitleW(L"APK2PC · 游戏启动器");
    setup_console_font();
  }
  if (g_console) {
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
    console_line("========================================================");
    console_line("APK2PC 启动器已运行 · 正在准备游戏，请稍候...");
    console_line("提示：关闭此窗口即可退出游戏。");
    console_line("========================================================");
  }

  BundleInfo bi;
  unsigned long long self_size = 0;
  if (read_bundle_trailer(self, &bi, &self_size)) {
    wchar_t cache[MAXP];
    if (g_console) {
      console_line("首次运行或程序更新，正在解压到 exe 所在目录（约 1.2 GB，请稍候）...");
    }
    if (!extract_bundle(self, dir, &bi, self_size, cache)) {
      MessageBoxW(NULL, L"Failed to unpack the bundled runtime. Check free disk space.",
                  L"APK2PC", MB_OK | MB_ICONERROR);
      return 1;
    }
    wcscpy_s(g_base_dir, MAXP, cache);
  } else {
    wcscpy_s(g_base_dir, MAXP, dir);
  }
  path_join(g_log_path, MAXP, g_base_dir, L"launcher.log");

  Config c;
  if (!load_config(g_base_dir, &c)) {
    error_box("config.json is missing. Re-run the APK2PC converter.");
    return 1;
  }
  /* Only games that use Android 2D-only UI classes (e.g. WindowInsetsAnimation-
   * ControlListener) need Venture's layoutlib framework. Setting this globally
   * would force pure 3D VR games into a 2D panel, so enable it per-game via
   * config.json's android_2d flag. */
  if (c.android_2d) SetEnvironmentVariableW(L"VENTURE_ANDROID_2D", L"1");
  wchar_t apk[MAXP], icon[MAXP];
  path_join(apk, MAXP, g_base_dir, to_wide(c.apk[0] ? c.apk : "game/app.apk"));
  path_join(icon, MAXP, g_base_dir, to_wide(c.icon[0] ? c.icon : "icon.png"));

  if (show_info) {
    say("app_name=%s", c.app_name);
    say("package=%s", c.package);
    say("version=%s", c.version_name);
    say("apk=%s (exists=%d)", c.apk, file_exists_w(apk));
    say("framework=%s", c.framework[0] ? c.framework : "quest");
    say("steamvr=%d prepare=%d android_2d=%d", c.steamvr, c.prepare, c.android_2d);
    return 0;
  }
  if (add_steam) return add_to_steam(&c, self);

  int problems = 0;
  if (!file_exists_w(apk)) { say("ERROR: APK not found: %s", c.apk); ++problems; }
  wchar_t venture[MAXP];
  int has_venture = find_venture(&c, venture_override, venture);
  if (!has_venture) { say("ERROR: venture-cli.exe not found. Set VENTURE_CLI or pass --venture PATH."); ++problems; }
  if (check_only) {
    if (problems) { error_box("Check failed. See launcher.log for details."); return 1; }
    say("Check OK. APK and Venture CLI are ready, no Meta sign-in needed.");
    return 0;
  }
  if (problems) {
    char msg[1024];
    _snprintf(msg, sizeof(msg) - 1,
              "Cannot start '%s'.\nAPK: %s\nVenture CLI: %s\nSee launcher.log for details.",
              c.app_name, file_exists_w(apk) ? "OK" : "missing", has_venture ? "OK" : "missing");
    msg[sizeof(msg) - 1] = 0;
    error_box(msg);
    return 1;
  }

  wchar_t log_venture[MAXP], log_game[MAXP];
  path_join(log_venture, MAXP, g_base_dir, L"venture-import.log");
  path_join(log_game, MAXP, g_base_dir, L"venture-game.log");

  if (!strcmp(c.framework, "hvr")) {
    error_box("This is a 32-bit Huawei VR (HVR) package. Offline PC conversion requires an arm64 Quest or OpenXR build.");
    return 1;
  }

  /* From here on we are really starting the game: keep the console up on exit. */
  if (g_console && !g_hold_console) {
    g_hold_console = 1;
    atexit(hold_console_on_exit);
  }

  /* Step 1: offline import - no Meta account, no network. */
  wchar_t params[MAXP];
  wchar_t *w_pkg = to_wide(c.package);
  wchar_t *w_id = w_pkg[0] ? w_pkg : to_wide(c.app_name);
  /* Absolute path: Venture's CWD is its own runtime folder, not g_base_dir. */
  _snwprintf(params, MAXP - 1, L"--offline import \"%s\" --yes --only \"%s\"", apk, w_id);
  params[MAXP - 1] = 0;
  say("Importing offline (%s, no Meta sign-in): %s", c.framework[0] ? c.framework : "quest", c.apk);
  int rc = 0;
  if (!dry_run) {
    DeleteFileW(log_venture);
    rc = run_process(venture, params, log_venture);
    if (rc != 0) {
      /* Venture returns 1 with "Nothing here can be imported" when this exact
       * package/version is already installed. Treat that as a normal repeat run. */
      char *imp = read_all(log_venture, NULL);
      int already = imp && strstr(imp, "Nothing here can be imported") && strstr(imp, "Installed");
      free(imp);
      if (already) {
        say("Already installed offline; continuing to launch.");
        rc = 0;
      }
    }
    if (rc != 0) {
      char msg[1024];
      _snprintf(msg, sizeof(msg) - 1,
                "Offline import failed (exit %d).\nMake sure '%s' is a valid Quest/OpenXR APK.\nSee venture-import.log.",
                rc, c.apk);
      msg[sizeof(msg) - 1] = 0;
      error_box(msg);
      return rc ? rc : 1;
    }
  }
  /* w_id aliases w_pkg when package is non-empty; never free the same pointer twice. */
  if (w_id != w_pkg) free(w_id);
  free(w_pkg);

  /* Step 2: keep Venture's Steam sync on, disable online lookup for pure offline use. */
  _snwprintf(params, MAXP - 1, L"settings set add-to-steam on");
  params[MAXP - 1] = 0;
  if (!dry_run) (void)run_process(venture, params, log_venture);
  _snwprintf(params, MAXP - 1, L"settings set lookup-imports-online off");
  params[MAXP - 1] = 0;
  if (!dry_run) (void)run_process(venture, params, log_venture);

  /* Step 3: first-launch preparation (DEX->Java conversion + JIT block cache). */
  if (!no_prepare && !dry_run) prepare_first_launch(&c, venture, 0);

  /* Step 4: start SteamVR when requested. */
  wchar_t *hint = c.steamvr_hint[0] ? to_wide(c.steamvr_hint) : NULL;
  if (c.steamvr && !no_steamvr && !dry_run) start_steamvr(hint);
  free(hint);

  if (install_only) {
    say("Install complete. Run this executable again to play.");
    return 0;
  }

  /* Step 4: play with the unauthenticated 'local' account. */
  wchar_t *w_play_id = to_wide(c.package[0] ? c.package : c.app_name);
  _snwprintf(params, MAXP - 1, L"--offline play \"%s\" --as local", w_play_id);
  params[MAXP - 1] = 0;
  say("Launching '%s' in Venture without a Meta account...", c.app_name);
  say("游戏运行中，画面将显示在 VR 头显中。关闭此控制台窗口即可结束游戏。");
  if (dry_run) { say("[dry-run] %s %s", venture, params); free(w_play_id); return 0; }
  /* Create a kill-on-close job so closing the console ends the entire game tree. */
  g_game_job = CreateJobObjectW(NULL, NULL);
  if (g_game_job) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli;
    memset(&jeli, 0, sizeof(jeli));
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_game_job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
  }
  if (g_console) SetConsoleTitleW(L"APK2PC · 游戏运行中（关闭此窗口可结束游戏）");
  DeleteFileW(log_game);
  rc = run_process(venture, params, log_game);
  free(w_play_id);
  if (g_game_job) { CloseHandle(g_game_job); g_game_job = NULL; }
  g_game_proc = NULL;
  if (rc != 0) {
    char *glog = read_all(log_game, NULL);
    int no_xr = glog && (strstr(glog, "OpenXR runtime is unavailable") ||
                         strstr(glog, "Host extension enumeration result=-51"));
    free(glog);
    if (no_xr) {
      error_box("Host OpenXR runtime is unavailable.\nInstall and start SteamVR (or another OpenXR runtime), then run this exe again.");
    } else {
      char msg[1024];
      _snprintf(msg, sizeof(msg) - 1, "'%s' stopped with exit code %d. See venture-game.log.",
                c.app_name, rc);
      msg[sizeof(msg) - 1] = 0;
      error_box(msg);
    }
  }
  return rc;
}
