/*
 * APK2PC Converter - self-extracting single-file shell for the converter GUI.
 *
 * The delivered exe is: [this launcher] + [ZIP of the PyInstaller onedir bundle]
 *                       + "APK2PC01"(8) + uint64 zip_size + uint64 bundle_id
 *
 * On first double-click it extracts the bundle into
 *   <exe_dir>\APK2PC
 * (right next to this exe, NOT into %LOCALAPPDATA%), and starts APK2PC.exe
 * from there. APK2PC_EXE_DIR still points at the folder holding the original
 * double-clicked exe (so generated games land in <exe_dir>\output).
 * Subsequent runs skip extraction and start immediately.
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
/* Write UTF-16 wide chars directly to the console (code-page independent). */
static void console_print(const wchar_t *s) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  if (h != INVALID_HANDLE_VALUE && h) {
    DWORD n = (DWORD)wcslen(s), written = 0;
    if (WriteConsoleW(h, s, n, &written, NULL)) return;
  }
  char *u8 = to_utf8(s);
  fputs(u8, stdout);
  fflush(stdout);
  free(u8);
}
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
static void path_join(wchar_t *out, size_t cap, const wchar_t *a, const wchar_t *b) {
  _snwprintf(out, cap - 1, L"%s\\%s", a, b);
  out[cap - 1] = 0;
}
static int file_exists_w(const wchar_t *p) {
  DWORD a = GetFileAttributesW(p);
  return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static void ensure_dirs(const wchar_t *dir) {
  wchar_t tmp[MAXP];
  wcscpy_s(tmp, MAXP, dir);
  for (wchar_t *p = tmp + 3; *p; ++p) {
    if (*p == L'\\') { *p = 0; CreateDirectoryW(tmp, NULL); *p = L'\\'; }
  }
  CreateDirectoryW(tmp, NULL);
}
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
static int write_all_w(const wchar_t *path, const char *data, size_t len) {
  FILE *f = _wfopen(path, L"wb");
  if (!f) return 0;
  size_t got = fwrite(data, 1, len, f);
  fclose(f);
  return got == len;
}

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
  /* Extract right next to the double-clicked exe, into <exe_dir>\APK2PC. */
  path_join(cache_out, MAXP, exe_dir, L"APK2PC");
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

  wchar_t msg[MAXP];
  _snwprintf(msg, MAXP - 1, L"首次运行，正在解压转换器到 exe 所在目录：\n  %ls\n（约 180 MB，请稍候）...\n", cache_out);
  msg[MAXP - 1] = 0;
  console_print(msg);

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
  DeleteFileW(tmpzip);
  if (!ok) return 0;
  write_all_w(ready, marker, strlen(marker));
  console_print(L"解压完成，正在打开转换器...\n");
  return 1;
}

int wmain(int argc, wchar_t **argv) {
  (void)argc; (void)argv;
  wchar_t self[MAXP];
  GetModuleFileNameW(NULL, self, MAXP);
  wchar_t exe_dir[MAXP];
  wcscpy_s(exe_dir, MAXP, self);
  PathRemoveFileSpecW(exe_dir);

  AllocConsole();
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
  FILE *fp = NULL;
  freopen_s(&fp, "CONOUT$", "w", stdout);
  freopen_s(&fp, "CONOUT$", "w", stderr);
  SetConsoleTitleW(L"APK2PC 转换器");
  setup_console_font();
  console_print(L"========================================================\n");
  console_print(L"APK2PC 离线 PC 转换器\n");
  console_print(L"========================================================\n");

  BundleInfo bi;
  unsigned long long self_size = 0;
  if (!read_bundle_trailer(self, &bi, &self_size)) {
    console_print(L"错误：转换器包损坏，请重新下载完整 exe。\n");
    system("pause");
    return 1;
  }
  wchar_t cache[MAXP];
  if (!extract_bundle(self, exe_dir, &bi, self_size, cache)) {
    console_print(L"错误：解压失败，请检查磁盘空间后重试。\n");
    system("pause");
    return 1;
  }

  wchar_t gui[MAXP];
  path_join(gui, MAXP, cache, L"APK2PC.exe");
  if (!file_exists_w(gui)) {
    wchar_t emsg[MAXP];
    _snwprintf(emsg, MAXP - 1, L"错误：找不到转换器主程序 %ls\n", gui);
    emsg[MAXP - 1] = 0;
    console_print(emsg);
    system("pause");
    return 1;
  }

  /* Pass the original exe directory so generated games land next to it. */
  SetEnvironmentVariableW(L"APK2PC_EXE_DIR", exe_dir);

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  wchar_t *cmd = (wchar_t *)calloc(MAXP, sizeof(wchar_t));
  _snwprintf(cmd, MAXP - 1, L"\"%s\"", gui);
  cmd[MAXP - 1] = 0;
  /* FreeConsole before launching the GUI so only the GUI window remains. */
  int ok = CreateProcessW(gui, cmd, NULL, NULL, FALSE, 0, NULL, cache, &si, &pi);
  free(cmd);
  if (!ok) {
    wchar_t emsg[256];
    _snwprintf(emsg, 255, L"错误：启动转换器失败 (GetLastError=%lu)\n", (unsigned long)GetLastError());
    emsg[255] = 0;
    console_print(emsg);
    system("pause");
    return 1;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  FreeConsole();
  return 0;
}
