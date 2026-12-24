/*
 * Zapret GUI — zapret.c
 * Core logic: strategy discovery & parsing, bypass launch/stop,
 * Windows service management, filter states, status polling.
 *
 * The behaviour mirrors upstream Flowseal/zapret-discord-youtube:
 *   - general*.bat  : launch winws.exe with a strategy
 *   - service.bat   : install/remove the "zapret" service, filters, etc.
 */
#include <windows.h>
#include <stdio.h>
#include <ctype.h>
#include <wctype.h>
#include <wchar.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shlobj.h>
#include "common.h"
#include "zapret.h"
#include "lang.h"

ZgPaths g_paths;

static HANDLE g_child     = NULL;   /* winws.exe started by this GUI */
static DWORD  g_child_pid = 0;

/* ================================================================== */
/* helpers                                                             */
/* ================================================================== */

static void path_join(wchar_t* dst, size_t cap, const wchar_t* dir, const wchar_t* leaf)
{
    _snwprintf(dst, cap, L"%s\\%s", dir, leaf);
    dst[cap - 1] = 0;
}

/* read a whole file, convert UTF-8 -> UTF-16; caller HeapFree()s result */
wchar_t* zg_read_file_w(const wchar_t* path, DWORD* out_chars)
{
    *out_chars = 0;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(h); return NULL;
    }
    char* buf = (char*)HeapAlloc(GetProcessHeap(), 0, (SIZE_T)sz.QuadPart + 1);
    if (!buf) { CloseHandle(h); return NULL; }
    DWORD rd = 0;
    if (!ReadFile(h, buf, (DWORD)sz.QuadPart, &rd, NULL) || rd == 0) {
        HeapFree(GetProcessHeap(), 0, buf); CloseHandle(h); return NULL;
    }
    CloseHandle(h);
    buf[rd] = 0;
    /* skip UTF-8 BOM */
    char* p = buf;
    if (rd >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF)
        p += 3;
    int need = MultiByteToWideChar(CP_UTF8, 0, p, -1, NULL, 0);
    if (need <= 0) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    wchar_t* w = (wchar_t*)HeapAlloc(GetProcessHeap(), 0, (size_t)need * sizeof(wchar_t));
    if (!w) { HeapFree(GetProcessHeap(), 0, buf); return NULL; }
    MultiByteToWideChar(CP_UTF8, 0, p, -1, w, need);
    HeapFree(GetProcessHeap(), 0, buf);
    *out_chars = (DWORD)wcslen(w);
    return w;
}

static wchar_t* read_file_bytes_as_w(const wchar_t* path, DWORD* out_chars)
{
    /* same as zg_read_file_w — kept as an alias for call sites below */
    return zg_read_file_w(path, out_chars);
}

/* replace all occurrences of `from` with `to` in-place (from/to different length ok) */
static void wstr_replace_all(wchar_t* s, size_t cap, const wchar_t* from, const wchar_t* to)
{
    size_t fl = wcslen(from), tl = wcslen(to);
    if (!fl) return;
    wchar_t* pos = s;
    while ((pos = wcsstr(pos, from)) != NULL) {
        size_t rest_len = wcslen(pos + fl) + 1;              /* incl. NUL */
        if ((size_t)(pos - s) + tl + rest_len > cap) break;  /* won't fit */
        memmove(pos + tl, pos + fl, rest_len * sizeof(wchar_t));
        wcsncpy(pos, to, tl);
        pos += tl;
    }
}

/* ================================================================== */
/* paths: locate the zapret folder                                     */
/* ================================================================== */

/* dirs examined by the last autosearch — shown in the log so the
 * user sees exactly where the app looked before picking manually   */
static wchar_t g_search_report[900] = L"";

static void search_report_add(const wchar_t* dir)
{
    if (!dir || !dir[0]) return;
    size_t used = wcslen(g_search_report);
    size_t need = wcslen(dir) + 4;
    if (used + need + 1 >= sizeof(g_search_report) / sizeof(wchar_t))
        return;  /* report is full — keep the newest entries out, fine */
    if (used) { g_search_report[used++] = L';'; g_search_report[used++] = L' '; }
    wcscpy(g_search_report + used, dir);
}

const wchar_t* zg_search_report(void)
{
    return g_search_report[0] ? g_search_report : zg_str(S_ERR_NO_SEARCH);
}

BOOL zg_dir_has_winws(const wchar_t* dir)
{
    if (!dir || !dir[0]) return FALSE;
    wchar_t p[MAX_PATH];
    _snwprintf(p, MAX_PATH, L"%s\\bin\\winws2.exe", dir);
    p[MAX_PATH - 1] = 0;
    DWORD attr = GetFileAttributesW(p);
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

/* set the effective zapret base dir and all derived paths */
BOOL zg_set_base_dir(const wchar_t* dir)
{
    if (!dir || !dir[0]) return FALSE;
    wcsncpy(g_paths.exe_dir, dir, MAX_PATH - 1);
    g_paths.exe_dir[MAX_PATH - 1] = 0;

    /* strip trailing backslashes (keep "C:\" root as-is is impossible —
     * "C:\" would become "C:", which Windows still resolves fine) */
    size_t n = wcslen(g_paths.exe_dir);
    while (n > 0 && g_paths.exe_dir[n - 1] == L'\\') g_paths.exe_dir[--n] = 0;
    if (n == 0) { g_paths.exe_dir[0] = L'.'; g_paths.exe_dir[1] = 0; }

    _snwprintf(g_paths.bin_dir,   MAX_PATH, L"%s\\bin\\",   g_paths.exe_dir);
    _snwprintf(g_paths.lists_dir, MAX_PATH, L"%s\\lists\\", g_paths.exe_dir);
    _snwprintf(g_paths.lua_dir,  MAX_PATH, L"%s\\lua\\",  g_paths.exe_dir);
    _snwprintf(g_paths.utils_dir, MAX_PATH, L"%s\\utils\\", g_paths.exe_dir);
    _snwprintf(g_paths.winws_path, MAX_PATH, L"%s\\bin\\winws2.exe", g_paths.exe_dir);
    g_paths.bin_dir[MAX_PATH-1] = g_paths.lists_dir[MAX_PATH-1] = g_paths.lua_dir[MAX_PATH-1] = 0;
    g_paths.utils_dir[MAX_PATH-1] = g_paths.winws_path[MAX_PATH-1] = 0;

    g_paths.files_ok = zg_dir_has_winws(g_paths.exe_dir);

    /* local version cache must be re-parsed from the new service.bat */
    zg_local_version_invalidate();
    return g_paths.files_ok;
}

/* ---- remembered dir (%APPDATA%\ZapretGUI\settings.ini, [zapret] dir) ---- */

static void dir_config_path(wchar_t* out, DWORD cap)
{
    wchar_t ad[MAX_PATH];
    if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_APPDATA, NULL, 0, ad)))
        _snwprintf(out, cap, L"%s\\ZapretGUI\\settings.ini", ad);
    else
        _snwprintf(out, cap, L"%s\\gui-settings.ini",
                   g_paths.real_exe_dir[0] ? g_paths.real_exe_dir : L".");
    out[cap - 1] = 0;
}

void zg_save_dir_config(const wchar_t* dir)
{
    wchar_t p[MAX_PATH]; dir_config_path(p, MAX_PATH);
    wchar_t d[MAX_PATH];
    wcsncpy(d, p, MAX_PATH - 1); d[MAX_PATH - 1] = 0;
    wchar_t* slash = wcsrchr(d, L'\\');
    if (slash) { *slash = 0; CreateDirectoryW(d, NULL); }
    WritePrivateProfileStringW(L"zapret", L"dir", dir, p);
}

BOOL zg_load_dir_config(wchar_t* out, DWORD cap)
{
    wchar_t p[MAX_PATH]; dir_config_path(p, MAX_PATH);
    GetPrivateProfileStringW(L"zapret", L"dir", L"", out, cap, p);
    /* drop a possible trailing backslash */
    size_t n = wcslen(out);
    while (n > 0 && out[n - 1] == L'\\') out[--n] = 0;
    return out[0] != 0;
}

/* scan `root`'s immediate subfolders whose name contains "zapret"
 * (covers zapret-discord-youtube-vX.X sitting next to the exe)      */
static BOOL search_zapret_subdirs(const wchar_t* root, wchar_t* out, DWORD cap)
{
    wchar_t pat[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%s\\*zapret*", root);
    pat[MAX_PATH - 1] = 0;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    BOOL ok = FALSE;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;

        wchar_t cand[MAX_PATH];
        _snwprintf(cand, MAX_PATH, L"%s\\%s", root, fd.cFileName);
        cand[MAX_PATH - 1] = 0;
        search_report_add(cand);
        if (zg_dir_has_winws(cand)) {
            wcsncpy(out, cand, cap - 1); out[cap - 1] = 0;
            ok = TRUE;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return ok;
}

/*
 * Full auto-search. Candidate order:
 *   1. dir remembered in %APPDATA%\ZapretGUI\settings.ini
 *   2. the exe dir itself
 *   3. exe dir's parents (up to 3 levels up)
 *   4. each of those dirs' subfolders matching *zapret*
 * A candidate is valid when <dir>\bin\winws.exe exists.
 */
BOOL zg_autosearch_dir(wchar_t* out, DWORD cap)
{
    if (out && cap) out[0] = 0;
    g_search_report[0] = 0;
    if (!out || !cap) return FALSE;

    /* 1) remembered dir */
    wchar_t saved[MAX_PATH];
    if (zg_load_dir_config(saved, MAX_PATH) && saved[0]) {
        search_report_add(saved);
        if (zg_dir_has_winws(saved)) {
            wcsncpy(out, saved, cap - 1); out[cap - 1] = 0;
            return TRUE;
        }
    }

    /* 2-3) exe dir and its parents */
    wchar_t cur[MAX_PATH];
    wcsncpy(cur, g_paths.real_exe_dir, MAX_PATH - 1);
    cur[MAX_PATH - 1] = 0;

    for (int level = 0; level <= 3 && cur[0]; level++) {
        search_report_add(cur);
        if (zg_dir_has_winws(cur)) {
            wcsncpy(out, cur, cap - 1); out[cap - 1] = 0;
            return TRUE;
        }
        /* 4) subfolders with "zapret" in the name */
        if (search_zapret_subdirs(cur, out, cap))
            return TRUE;

        /* go one level up */
        wchar_t* slash = wcsrchr(cur, L'\\');
        if (!slash) break;
        *slash = 0;
        /* "C:\foo" -> "C:" is fine (Windows treats it as the drive),
         * but "\\server" (UNC) must not be cut further — stop there  */
        if (cur[0] == L'\\' && !cur[1]) break;
    }
    return FALSE;
}

void zg_paths_init(void)
{
    ZgPaths zero;
    ZeroMemory(&zero, sizeof(zero));
    g_paths = zero;

    wchar_t self[MAX_PATH];
    GetModuleFileNameW(NULL, self, MAX_PATH);
    wchar_t* slash = wcsrchr(self, L'\\');
    if (slash) *slash = 0;
    wcsncpy(g_paths.real_exe_dir, self, MAX_PATH - 1);
    g_paths.real_exe_dir[MAX_PATH - 1] = 0;

    wchar_t base[MAX_PATH] = L"";
    g_paths.detect = ZG_DET_NONE;

    if (zg_autosearch_dir(base, MAX_PATH)) {
        if (_wcsicmp(base, g_paths.real_exe_dir) == 0)
            g_paths.detect = ZG_DET_AUTO_EXE;
        else {
            wchar_t saved[MAX_PATH];
            if (zg_load_dir_config(saved, MAX_PATH) &&
                _wcsicmp(base, saved) == 0)
                g_paths.detect = ZG_DET_CONFIG;
            else
                g_paths.detect = ZG_DET_AUTO_PARENT;
        }
    } else {
        wcscpy(base, self);   /* fallback: exe dir, files_ok = FALSE */
    }

    zg_set_base_dir(base);
}

/* storage for version string (parsed lazily, reset on rebase) */
static wchar_t g_local_version[32] = L"";

void zg_local_version_invalidate(void)
{
    g_local_version[0] = 0;
}

const wchar_t* zg_local_version(void)
{
    if (g_local_version[0]) return g_local_version;
    wchar_t sb[MAX_PATH]; path_join(sb, MAX_PATH, g_paths.exe_dir, L"service.bat");
    DWORD n;
    wchar_t* txt = read_file_bytes_as_w(sb, &n);
    if (txt) {
        wchar_t* p = wcsstr(txt, L"LOCAL_VERSION=");
        if (p) {
            p += wcslen(L"LOCAL_VERSION=");
            int i = 0;
            while (*p && *p != L'"' && *p != L'\r' && *p != L'\n' && i < 15)
                g_local_version[i++] = *p++;
            g_local_version[i] = 0;
        }
        HeapFree(GetProcessHeap(), 0, txt);
    }
    if (!g_local_version[0]) wcscpy(g_local_version, L"?");
    return g_local_version;
}

/* ================================================================== */
/* strategy discovery (natural sort)                                   */
/* ================================================================== */

static int wnatcmp(const wchar_t* a, const wchar_t* b)
{
    while (*a && *b) {
        if (iswdigit(*a) && iswdigit(*b)) {
            /* compare full digit runs numerically */
            const wchar_t *da = a, *db = b;
            while (iswdigit(*a)) a++;
            while (iswdigit(*b)) b++;
            size_t la = (size_t)(a - da), lb = (size_t)(b - db);
            if (la != lb) return (la < lb) ? -1 : 1;
            int r = CompareStringW(LOCALE_INVARIANT, 0, da, (int)la, db, (int)lb) - CSTR_EQUAL;
            if (r) return r < 0 ? -1 : 1;
        } else {
            if (*a != *b) return (*a < *b) ? -1 : 1;
            a++; b++;
        }
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static int __cdecl strat_cmp(const void* pa, const void* pb)
{
    const wchar_t* a = *(const wchar_t**)pa;
    const wchar_t* b = *(const wchar_t**)pb;
    int r = wnatcmp(a, b);
    if (r) return r;
    return wcscmp(a, b);
}

int zg_find_strategies(wchar_t*** out_list)
{
    *out_list = NULL;
    int cap = 32, count = 0;
    wchar_t** list = (wchar_t**)HeapAlloc(GetProcessHeap(), 0, cap * sizeof(wchar_t*));
    if (!list) return 0;

    wchar_t pattern[MAX_PATH];
    _snwprintf(pattern, MAX_PATH, L"%s\\*.bat", g_paths.exe_dir);
    pattern[MAX_PATH-1] = 0;

    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (_wcsnicmp(fd.cFileName, L"service", 7) == 0) continue;  /* skip service.bat */
            if (count == cap) {
                cap *= 2;
                wchar_t** nl = (wchar_t**)HeapReAlloc(GetProcessHeap(), 0, list, cap * sizeof(wchar_t*));
                if (!nl) break;
                list = nl;
            }
            size_t len = wcslen(fd.cFileName);
            wchar_t* copy = (wchar_t*)HeapAlloc(GetProcessHeap(), 0, (len + 1) * sizeof(wchar_t));
            if (!copy) continue;
            wcscpy(copy, fd.cFileName);
            list[count++] = copy;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    if (count > 1) qsort(list, (size_t)count, sizeof(wchar_t*), strat_cmp);
    *out_list = list;
    return count;
}

void zg_free_strategies(wchar_t** list, int count)
{
    if (!list) return;
    for (int i = 0; i < count; i++) HeapFree(GetProcessHeap(), 0, list[i]);
    HeapFree(GetProcessHeap(), 0, list);
}

/* ================================================================== */
/* youtube ws — mirrors service.bat :youtube_ws_status                  */
/* ================================================================== */

static void utils_path(wchar_t* out, size_t cap, const wchar_t* name);

/*
 * utils/youtube_ws.enabled: "mode=<disabled|ws-fake|ws-disorder|ws-disorder2>".
 * Default (file missing) is ws-disorder, exactly like service.bat.
 * The expanded option/profile strings are substituted into the strategy
 * command line via %YoutubeWSOptions% / %YoutubeWSProfile%.
 */
static void zg_youtube_ws_expand(wchar_t* opts, size_t opts_cap,
                               wchar_t* prof, size_t prof_cap)
{
    opts[0] = 0; prof[0] = 0;
    int mode = zg_youtube_ws_get();
    if (mode == ZG_YTWS_DISABLED) return;

    wchar_t lua_retry[MAX_PATH];
    _snwprintf(lua_retry, MAX_PATH, L"%swssize-retry.lua", g_paths.lua_dir);
    lua_retry[MAX_PATH - 1] = 0;

    _snwprintf(opts, opts_cap,
              L"--wf-tcp-empty=1 --ipcache-hostname=1 --lua-init=@\"%s\"",
              lua_retry);
    if (mode == ZG_YTWS_FAKE)
        wcsncat(opts, L" --blob=gz:0x00000000", opts_cap - wcslen(opts) - 1);

    const wchar_t* actions =
        (mode == ZG_YTWS_FAKE)
            ? L"--lua-desync=fake:blob=gz:tcp_seq=-10000:tcp_ack=-66000:ip_id=zero:repeats=5 "
              L"--lua-desync=multidisorder:pos=1,midsld:ip_id=zero"
        : (mode == ZG_YTWS_DISORDER)
            ? L"--lua-desync=multidisorder:pos=1,midsld-1:ip_id=zero"
            : L"--lua-desync=multidisorder:pos=1,sld+2,midsld+2,endhost-3:ip_id=zero";

    _snwprintf(prof, prof_cap,
              L"--name=GooglevideoWS --filter-tcp=443 "
              L"--hostlist-domains=googlevideo.com --payload=all "
              L"--lua-desync=wssize_first_retry "
              L"--lua-desync=wssize_fixer:wsize=1:scale=1 "
              L"--payload=tls_client_hello %ls --new", actions);
    prof[prof_cap - 1] = 0;
}

int zg_youtube_ws_get(void)
{
    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"youtube_ws.enabled");
    DWORD n;
    wchar_t* txt = read_file_bytes_as_w(p, &n);
    if (!txt) return ZG_YTWS_DISORDER;                 /* upstream default */

    int mode = ZG_YTWS_DISORDER;
    wchar_t* line = txt;
    while (*line) {
        wchar_t* e = line;
        while (*e && *e != L'\r' && *e != L'\n') e++;
        wchar_t saved = *e; *e = 0;
        if (line[0] && line[0] != L';') {
            wchar_t* eq = wcschr(line, L'=');
            if (eq) {
                const wchar_t* v = eq + 1;
                if      (_wcsicmp(v, L"disabled") == 0)   mode = ZG_YTWS_DISABLED;
                else if (_wcsicmp(v, L"ws-fake") == 0)    mode = ZG_YTWS_FAKE;
                else if (_wcsicmp(v, L"ws-disorder") == 0) mode = ZG_YTWS_DISORDER;
                else if (_wcsicmp(v, L"ws-disorder2") == 0) mode = ZG_YTWS_DISORDER2;
            }
        }
        *e = saved;
        while (*e == L'\r' || *e == L'\n') e++;
        line = e;
    }
    HeapFree(GetProcessHeap(), 0, txt);
    return mode;
}

BOOL zg_youtube_ws_set(int mode)
{
    static const wchar_t* names[ZG_YTWS_COUNT] = {
        L"disabled", L"ws-fake", L"ws-disorder", L"ws-disorder2"
    };
    if (mode < 0 || mode >= ZG_YTWS_COUNT) return FALSE;
    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"youtube_ws.enabled");

    char atxt[64];
    int al = _snprintf(atxt, sizeof(atxt), "mode=%ls\r\n", names[mode]);
    if (al <= 1) return FALSE;
    al--;

    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, atxt, (DWORD)al, &wr, NULL) && wr == (DWORD)al;
    CloseHandle(h);
    return ok;
}

/* ================================================================== */
/* windows 7 — use the cross-signed WinDivert 2.2.0-C from bin\win7      */
/* ================================================================== */

BOOL zg_is_windows7(void)
{
    typedef LONG (WINAPI *FN_RtlGetVersion)(PVOID);
    BOOL win7 = FALSE;
    HMODULE hNtdll = GetModuleHandleW(L"ntdll.dll");
    if (hNtdll) {
        FN_RtlGetVersion f = (FN_RtlGetVersion)(void*)GetProcAddress(hNtdll, "RtlGetVersion");
        if (f) {
            OSVERSIONINFOW ov; ZeroMemory(&ov, sizeof(ov)); ov.dwOSVersionInfoSize = sizeof(ov);
            if (f(&ov) == 0 && ov.dwMajorVersion == 6 && ov.dwMinorVersion == 1)
                win7 = TRUE;
        }
    }
    if (!win7) {
        OSVERSIONINFOW ov; ZeroMemory(&ov, sizeof(ov)); ov.dwOSVersionInfoSize = sizeof(ov);
        if (GetVersionExW(&ov) && ov.dwMajorVersion == 6 && ov.dwMinorVersion == 1)
            win7 = TRUE;
    }
    return win7;
}

BOOL zg_ensure_win7_windivert(void)
{
    if (!g_paths.files_ok && !g_paths.exe_dir[0]) return FALSE;
    if (!zg_is_windows7()) return FALSE;

    static int done = 0;
    if (done) return TRUE;
    done = 1;

    wchar_t src_dll[MAX_PATH], src_sys[MAX_PATH], dst_dll[MAX_PATH], dst_sys[MAX_PATH];
    _snwprintf(src_dll, MAX_PATH, L"%swin7\\WinDivert.dll", g_paths.bin_dir);
    _snwprintf(src_sys, MAX_PATH, L"%swin7\\WinDivert64.sys", g_paths.bin_dir);
    _snwprintf(dst_dll, MAX_PATH, L"%sWinDivert.dll", g_paths.bin_dir);
    _snwprintf(dst_sys, MAX_PATH, L"%sWinDivert64.sys", g_paths.bin_dir);
    src_dll[MAX_PATH-1] = src_sys[MAX_PATH-1] = dst_dll[MAX_PATH-1] = dst_sys[MAX_PATH-1] = 0;
    if (GetFileAttributesW(src_dll) == INVALID_FILE_ATTRIBUTES) return FALSE;
    if (GetFileAttributesW(src_sys) == INVALID_FILE_ATTRIBUTES) return FALSE;

    /* failures are ignored: the driver may be loaded right now */
    CopyFileW(src_dll, dst_dll, FALSE);
    CopyFileW(src_sys, dst_sys, FALSE);
    return TRUE;
}

/* ================================================================== */
/* strategy .bat parsing — mirrors service.bat :service_install parser */
/* ================================================================== */

static void expand_vars(wchar_t* tok, size_t cap)
{
    /* game filter ports — same rules as service.bat :game_switch_status:
     *   all -> TCP+UDP ranges, tcp -> TCP range (UDP = 12),
     *   udp -> UDP range (TCP = 12), disabled -> 12 / 12              */
    ZgGameFilter gf;
    zg_gamefilter_load(&gf);
    const wchar_t* gf_tcp = L"12";
    const wchar_t* gf_udp = L"12";
    const wchar_t* gf_any = L"12";
    if (gf.mode == ZG_GAME_ALL)      { gf_tcp = gf.tcp; gf_udp = gf.udp; gf_any = gf.tcp; }
    else if (gf.mode == ZG_GAME_TCP) { gf_tcp = gf.tcp; gf_any = gf.tcp; }
    else if (gf.mode == ZG_GAME_UDP) { gf_udp = gf.udp; gf_any = gf.udp; }

    wstr_replace_all(tok, cap, L"%BIN%", g_paths.bin_dir);
    wstr_replace_all(tok, cap, L"%LISTS%", g_paths.lists_dir);
    wstr_replace_all(tok, cap, L"%LUA%", g_paths.lua_dir);
    wstr_replace_all(tok, cap, L"%GameFilterTCP%", gf_tcp);
    wstr_replace_all(tok, cap, L"%GameFilterUDP%", gf_udp);
    wstr_replace_all(tok, cap, L"%GameFilter%", gf_any);

    /* youtube ws: mirror service.bat :youtube_ws_status */
    {
        wchar_t opts[512], prof[1024];
        zg_youtube_ws_expand(opts, 512, prof, 1024);
        wstr_replace_all(tok, cap, L"%YoutubeWSOptions%", opts);
        wstr_replace_all(tok, cap, L"%YoutubeWSProfile%", prof);
    }
    /* caret-escaped exclamation mark used inside bat strategies */
    wstr_replace_all(tok, cap, L"^!", L"!");
}

BOOL zg_parse_strategy(const wchar_t* bat_name, wchar_t* args, size_t args_cap)
{
    if (!args || args_cap == 0) return FALSE;
    args[0] = 0;
    if (!bat_name || !bat_name[0]) return FALSE;

    wchar_t path[MAX_PATH];
    path_join(path, MAX_PATH, g_paths.exe_dir, bat_name);

    DWORD n;
    wchar_t* txt = read_file_bytes_as_w(path, &n);
    if (!txt) return FALSE;

    /*
     * Do not tokenize this command line here.  The batch files deliberately
     * use quoted values such as --name="Discord Voice" and
     * --hostlist="C:\\path with spaces\\list.txt".  Removing those quotes
     * changes the argument boundaries when CreateProcessW starts winws2.exe.
     * We only need to expand the small set of batch variables understood by
     * expand_vars(), so keep the original quoting intact.
     *
     * Also, upstream strategies put a single empty physical line after some
     * caret-continued lines.  CMD consumes that blank line as part of the
     * continuation; treating it as the end of the command truncates every
     * profile after the initial --wf-* options and leaves winws2 with no
     * useful desync rules.
     */
    wchar_t logical[16384];
    logical[0] = 0;
    const size_t logical_cap = sizeof(logical) / sizeof(logical[0]);
    BOOL capture = FALSE;
    BOOL found = FALSE;
    BOOL overflow = FALSE;

    wchar_t* cur = txt;
    while (*cur && !found && !overflow) {
        wchar_t* eol = wcspbrk(cur, L"\r\n");
        size_t len = eol ? (size_t)(eol - cur) : wcslen(cur);
        wchar_t line[8192];
        if (len >= sizeof(line) / sizeof(line[0])) {
            overflow = TRUE;
            break;
        }
        wmemcpy(line, cur, len);
        line[len] = 0;

        /* Ignore blank lines inside a continued command. */
        wchar_t* begin = line;
        while (*begin == L' ' || *begin == L'\t') begin++;
        if (capture && !*begin) {
            if (!eol) break;
            cur = eol + ((*eol == L'\r' && eol[1] == L'\n') ? 2 : 1);
            continue;
        }

        wchar_t* command_part = line;
        if (!capture) {
            wchar_t* exe = wcsstr(line, L"winws2.exe");
            if (!exe) {
                if (!eol) break;
                cur = eol + ((*eol == L'\r' && eol[1] == L'\n') ? 2 : 1);
                continue;
            }

            capture = TRUE;
            command_part = exe + wcslen(L"winws2.exe");
            if (*command_part == L'"') command_part++;
            while (*command_part == L' ' || *command_part == L'\t') command_part++;
        }

        /* Strip only the final caret used for CMD line continuation. */
        size_t part_len = wcslen(command_part);
        while (part_len > 0 && (command_part[part_len - 1] == L' ' ||
                                command_part[part_len - 1] == L'\t'))
            command_part[--part_len] = 0;
        BOOL continues = (part_len > 0 && command_part[part_len - 1] == L'^');
        if (continues) {
            command_part[--part_len] = 0;
            while (part_len > 0 && (command_part[part_len - 1] == L' ' ||
                                    command_part[part_len - 1] == L'\t'))
                command_part[--part_len] = 0;
        }

        if (part_len > 0) {
            size_t used = wcslen(logical);
            size_t separator = (used > 0) ? 1 : 0;
            if (used + separator + part_len >= logical_cap) {
                overflow = TRUE;
                break;
            }
            if (separator) logical[used++] = L' ';
            wmemcpy(logical + used, command_part, part_len);
            logical[used + part_len] = 0;
        }

        if (!continues) {
            found = TRUE;
            break;
        }

        if (!eol) break;
        cur = eol + ((*eol == L'\r' && eol[1] == L'\n') ? 2 : 1);
    }

    BOOL ok = FALSE;
    if (found && !overflow && logical[0]) {
        size_t logical_len = wcslen(logical);
        if (logical_len < args_cap) {
            wmemcpy(args, logical, logical_len + 1);
            expand_vars(args, args_cap);
            ok = (args[0] != 0);
        }
    }

    HeapFree(GetProcessHeap(), 0, txt);
    return ok;
}

/* ================================================================== */
/* file-backed settings (game filter / ipset / update checks)           */
/* ================================================================== */

static void utils_path(wchar_t* out, size_t cap, const wchar_t* name)
{
    _snwprintf(out, cap, L"%s%s", g_paths.utils_dir, name);
    out[cap - 1] = 0;
}

/*
 * Game filter — utils/game_filter.enabled
 *
 * zapret 1.10.4 format (written by service.bat and by this GUI):
 *     mode=<disabled|all|tcp|udp>
 *     tcp=<ports/ranges>          e.g. 1024-65535 or 1024-1934,1936-65535
 *     udp=<ports/ranges>
 * Legacy format (<= 1.10.3): a single word  all | tcp | udp  — still read.
 * The parser below mirrors service.bat :game_switch_status line by line.
 */

#define ZG_GF_DEFAULT_RANGE L"1024-65535"

/* one comma-separated item: N or N-M, 1..65535, no leading zeros, N <= M
 * (mirrors :gf_validate_item) */
static BOOL gf_item_ok(const wchar_t* s, int len)
{
    if (len <= 0 || len > 11) return FALSE;
    int a = 0, b = 0, digits = 0, part = 0;   /* part 0 = start, 1 = end */
    BOOL seen_dash = FALSE;
    for (int i = 0; i < len; i++) {
        wchar_t c = s[i];
        if (c >= L'0' && c <= L'9') {
            if (digits == 0 && c == L'0') return FALSE;      /* [1-9][0-9]* */
            if (++digits > 5) return FALSE;
            if (part == 0) a = a * 10 + (c - L'0'); else b = b * 10 + (c - L'0');
        } else if (c == L'-' && !seen_dash && digits > 0) {
            seen_dash = TRUE; part = 1; digits = 0;
        } else {
            return FALSE;
        }
    }
    if (digits == 0) return FALSE;                           /* "5-" */
    if (!seen_dash) b = a;
    if (a > 65535 || b > 65535 || a > b) return FALSE;
    return TRUE;
}

/* normalise (strip blanks) and validate a ports string; TRUE + `out` on success */
BOOL zg_gamefilter_range_ok(const wchar_t* in, wchar_t* out, size_t cap)
{
    if (out && cap) out[0] = 0;
    if (!in || !out || cap < 2) return FALSE;

    wchar_t t[ZG_GF_RANGE_MAX + 1];
    size_t n = 0;
    for (const wchar_t* p = in; *p; p++) {
        if (*p == L' ' || *p == L'\t' || *p == L'\r' || *p == L'\n') continue;
        if (n >= ZG_GF_RANGE_MAX - 1) return FALSE;          /* too long */
        t[n++] = *p;
    }
    t[n] = 0;
    if (!n || n >= cap) return FALSE;

    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || t[i] == L',') {
            if (!gf_item_ok(t + start, (int)(i - start))) return FALSE;
            start = i + 1;
        }
    }
    wcscpy(out, t);
    return TRUE;
}

static BOOL gf_value_eq(const wchar_t* a, const wchar_t* b)
{
    return _wcsicmp(a, b) == 0;
}

void zg_gamefilter_load(ZgGameFilter* gf)
{
    gf->mode = ZG_GAME_OFF;
    wcscpy(gf->tcp, ZG_GF_DEFAULT_RANGE);
    wcscpy(gf->udp, ZG_GF_DEFAULT_RANGE);

    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"game_filter.enabled");
    DWORD n;
    wchar_t* txt = read_file_bytes_as_w(p, &n);
    if (!txt) return;

    wchar_t tcp_c[ZG_GF_RANGE_MAX] = L"", udp_c[ZG_GF_RANGE_MAX] = L"";
    int mode = ZG_GAME_OFF;

    wchar_t* line = txt;
    while (*line) {
        wchar_t* e = line;
        while (*e && *e != L'\r' && *e != L'\n') e++;
        wchar_t saved = *e; *e = 0;

        if (line[0] && line[0] != L';') {                    /* for /f eol=; */
            wchar_t* eq = wcschr(line, L'=');
            wchar_t key[32], val[ZG_GF_RANGE_MAX + 16];
            size_t kl = eq ? (size_t)(eq - line) : wcslen(line);
            if (kl < 32) {
                wcsncpy(key, line, kl); key[kl] = 0;
                wcsncpy(val, eq ? eq + 1 : L"", ZG_GF_RANGE_MAX + 15);
                val[ZG_GF_RANGE_MAX + 15] = 0;

                if (gf_value_eq(key, L"mode")) {
                    if      (gf_value_eq(val, L"all")) mode = ZG_GAME_ALL;
                    else if (gf_value_eq(val, L"tcp")) mode = ZG_GAME_TCP;
                    else if (gf_value_eq(val, L"udp")) mode = ZG_GAME_UDP;
                    else                               mode = ZG_GAME_OFF;
                } else if (gf_value_eq(key, L"all")) {
                    mode = ZG_GAME_ALL;
                } else if (gf_value_eq(key, L"udp")) {
                    if (!val[0]) mode = ZG_GAME_UDP;
                    else { wcsncpy(udp_c, val, ZG_GF_RANGE_MAX - 1); udp_c[ZG_GF_RANGE_MAX - 1] = 0; }
                } else if (gf_value_eq(key, L"tcp")) {
                    if (!val[0]) mode = ZG_GAME_TCP;
                    else { wcsncpy(tcp_c, val, ZG_GF_RANGE_MAX - 1); tcp_c[ZG_GF_RANGE_MAX - 1] = 0; }
                }
            }
        }
        *e = saved;
        while (*e == L'\r' || *e == L'\n') e++;
        line = e;
    }
    HeapFree(GetProcessHeap(), 0, txt);

    gf->mode = mode;
    wchar_t ok[ZG_GF_RANGE_MAX];
    if (zg_gamefilter_range_ok(tcp_c, ok, ZG_GF_RANGE_MAX)) wcscpy(gf->tcp, ok);
    if (zg_gamefilter_range_ok(udp_c, ok, ZG_GF_RANGE_MAX)) wcscpy(gf->udp, ok);
}

BOOL zg_gamefilter_save(const ZgGameFilter* gf)
{
    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"game_filter.enabled");

    const wchar_t* m = (gf->mode == ZG_GAME_ALL) ? L"all"
                     : (gf->mode == ZG_GAME_TCP) ? L"tcp"
                     : (gf->mode == ZG_GAME_UDP) ? L"udp" : L"disabled";
    wchar_t tcp[ZG_GF_RANGE_MAX], udp[ZG_GF_RANGE_MAX];
    if (!zg_gamefilter_range_ok(gf->tcp, tcp, ZG_GF_RANGE_MAX)) wcscpy(tcp, ZG_GF_DEFAULT_RANGE);
    if (!zg_gamefilter_range_ok(gf->udp, udp, ZG_GF_RANGE_MAX)) wcscpy(udp, ZG_GF_DEFAULT_RANGE);

    /* the file is read by cmd.exe — plain ASCII, CRLF (digits , - and
     * ASCII words only, so a direct narrowing is lossless) */
    wchar_t wtxt[3 * ZG_GF_RANGE_MAX + 64];
    _snwprintf(wtxt, sizeof(wtxt) / sizeof(wtxt[0]) - 1,
               L"mode=%s\r\ntcp=%s\r\nudp=%s\r\n", m, tcp, udp);
    wtxt[sizeof(wtxt) / sizeof(wtxt[0]) - 1] = 0;

    char atxt[3 * ZG_GF_RANGE_MAX + 64];
    int al = WideCharToMultiByte(CP_ACP, 0, wtxt, -1, atxt, (int)sizeof(atxt), NULL, NULL);
    if (al <= 1) return FALSE;
    al--;                                                    /* without the NUL */

    HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, atxt, (DWORD)al, &wr, NULL) && wr == (DWORD)al;
    CloseHandle(h);
    return ok;
}

int zg_gamefilter_get(void)
{
    ZgGameFilter gf;
    zg_gamefilter_load(&gf);
    return gf.mode;
}

/* switch the mode, keeping the user's port ranges */
BOOL zg_gamefilter_set(int mode)
{
    ZgGameFilter gf;
    zg_gamefilter_load(&gf);
    gf.mode = mode;
    return zg_gamefilter_save(&gf);
}

int zg_ipset_get(void)
{
    wchar_t p[MAX_PATH];
    _snwprintf(p, MAX_PATH, L"%sipset-all.txt", g_paths.lists_dir);
    p[MAX_PATH-1] = 0;
    DWORD n;
    wchar_t* txt = read_file_bytes_as_w(p, &n);
    if (!txt) return ZG_IPSET_ANY;         /* missing file acts like empty => any */

    /* first meaningful line */
    wchar_t* s = txt;
    while (*s == L'\r' || *s == L'\n' || *s == L' ' || *s == L'\t') s++;
    if (!*s) { HeapFree(GetProcessHeap(), 0, txt); return ZG_IPSET_ANY; }

    int lines = 0;
    for (wchar_t* q = txt; *q; q++)
        if (*q == L'\n') lines++;
    if (*txt && txt[wcslen(txt) - 1] != L'\n') lines++;

    int res;
    if (lines == 0) res = ZG_IPSET_ANY;
    else if (lines == 1 && wcsncmp(s, L"203.0.113.113/32", 17) == 0) res = ZG_IPSET_NONE;
    else res = ZG_IPSET_LOADED;

    HeapFree(GetProcessHeap(), 0, txt);
    return res;
}

BOOL zg_ipset_set(int mode)
{
    wchar_t listp[MAX_PATH], backup[MAX_PATH];
    _snwprintf(listp, MAX_PATH, L"%sipset-all.txt", g_paths.lists_dir);
    _snwprintf(backup, MAX_PATH, L"%sipset-all.txt.backup", g_paths.lists_dir);
    listp[MAX_PATH-1] = backup[MAX_PATH-1] = 0;

    int cur = zg_ipset_get();
    if (cur == mode) return TRUE;

    if (mode == ZG_IPSET_NONE) {
        /* keep the loaded list in .backup, write marker */
        if (cur == ZG_IPSET_LOADED) {
            if (!MoveFileW(listp, backup)) {
                /* backup may already exist — replace it */
                DeleteFileW(backup);
                if (!MoveFileW(listp, backup)) return FALSE;
            }
        }
        HANDLE h = CreateFileW(listp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return FALSE;
        DWORD wr;
        BOOL ok = WriteFile(h, "203.0.113.113/32\r\n", 18, &wr, NULL);
        CloseHandle(h);
        return ok;
    }
    if (mode == ZG_IPSET_ANY) {
        HANDLE h = CreateFileW(listp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return FALSE;
        CloseHandle(h);
        return TRUE;
    }
    /* mode == LOADED */
    if (cur == ZG_IPSET_NONE) {
        if (GetFileAttributesW(backup) == INVALID_FILE_ATTRIBUTES) return FALSE;
        DeleteFileW(listp);
        if (!MoveFileW(backup, listp)) return FALSE;
    }
    return TRUE;
}

BOOL zg_checkupdates_enabled(void)
{
    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"check_updates.enabled");
    return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

BOOL zg_checkupdates_set(BOOL enable)
{
    wchar_t p[MAX_PATH]; utils_path(p, MAX_PATH, L"check_updates.enabled");
    if (enable) {
        HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) return FALSE;
        DWORD wr;
        BOOL ok = WriteFile(h, "ENABLED\r\n", 9, &wr, NULL);
        CloseHandle(h);
        return ok;
    }
    return DeleteFileW(p) || GetLastError() == ERROR_FILE_NOT_FOUND;
}

void zg_ensure_user_lists(void)
{
    struct { const wchar_t* name; const char* content; } files[] = {
        { L"ipset-exclude-user.txt", "203.0.113.113/32\r\n" },
        { L"list-general-user.txt",  "# Never leave this file empty\r\ndomain.example.abc\r\n" },
        { L"list-exclude-user.txt",  "domain.example.abc\r\n" },
    };
    for (int i = 0; i < 3; i++) {
        wchar_t p[MAX_PATH];
        _snwprintf(p, MAX_PATH, L"%s%s", g_paths.lists_dir, files[i].name);
        p[MAX_PATH-1] = 0;
        if (GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES) continue;
        HANDLE h = CreateFileW(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
        if (h == INVALID_HANDLE_VALUE) continue;
        DWORD wr;
        WriteFile(h, files[i].content, (DWORD)strlen(files[i].content), &wr, NULL);
        CloseHandle(h);
    }
}

/* ================================================================== */
/* process helpers                                                     */
/* ================================================================== */

void zg_run_hidden(const wchar_t* exe, const wchar_t* params)
{
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    wchar_t cmd[1024];
    _snwprintf(cmd, 1024, L"\"%s\" %s", exe, params ? params : L"");
    cmd[1023] = 0;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                       NULL, g_paths.exe_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

void zg_open_console_bat(const wchar_t* arg)
{
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    wchar_t cmd[2048];
    _snwprintf(cmd, 2048, L"cmd.exe /c \"\"%s\\service.bat\" %s\"", g_paths.exe_dir, arg);
    cmd[2047] = 0;
    if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                       CREATE_NEW_CONSOLE | CREATE_UNICODE_ENVIRONMENT,
                       NULL, g_paths.exe_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

BOOL zg_winws_running(void)
{
    BOOL found = FALSE;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return FALSE;
    PROCESSENTRY32W pe; pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"winws2.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"winws.exe") == 0) { found = TRUE; break; }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

void zg_kill_own_child(void)
{
    if (g_child) {
        TerminateProcess(g_child, 0);
        CloseHandle(g_child);
        g_child = NULL;
        g_child_pid = 0;
    }
}

static void kill_all_winws(void)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe; pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"winws2.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"winws.exe") == 0) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                if (h) {
                    TerminateProcess(h, 0);
                    WaitForSingleObject(h, 3000);
                    CloseHandle(h);
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    zg_kill_own_child();
}

/* ================================================================== */
/* SCM helpers                                                         */
/* ================================================================== */

static SC_HANDLE open_scm(DWORD access)
{
    return OpenSCManagerW(NULL, SERVICES_ACTIVE_DATABASEW, access);
}

static DWORD query_service_state(SC_HANDLE hSvc, BOOL* exists)
{
    *exists = FALSE;
    QUERY_SERVICE_CONFIGW* dummy = NULL; /* not used */
    (void)dummy;
    SERVICE_STATUS_PROCESS ssp; DWORD need = 0;
    if (!QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO,
                              (LPBYTE)&ssp, sizeof(ssp), &need)) {
        DWORD e = GetLastError();
        if (e == ERROR_SERVICE_NOT_ACTIVE || e == ERROR_INVALID_HANDLE) {
            /* service handle valid but not running / stale */
            *exists = TRUE;
            return SERVICE_STOPPED;
        }
        return 0xFFFFFFFF;
    }
    *exists = TRUE;
    return ssp.dwCurrentState;
}

static BOOL wait_service_state(SC_HANDLE hSvc, DWORD target, DWORD timeout_ms)
{
    for (;;) {
        SERVICE_STATUS_PROCESS ssp; DWORD need = 0;
        if (!QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO,
                                  (LPBYTE)&ssp, sizeof(ssp), &need))
            break;
        if (ssp.dwCurrentState == target) return TRUE;
        if (ssp.dwCurrentState == SERVICE_STOPPED && target != SERVICE_STOPPED) return FALSE;
        if (timeout_ms == 0) return FALSE;
        DWORD step = ssp.dwWaitHint;
        if (step == 0 || step > 500) step = 500;
        Sleep(step);
        if (step >= timeout_ms) { timeout_ms = 0; } else { timeout_ms -= step; }
    }
    return FALSE;
}

/* ================================================================== */
/* status                                                              */
/* ================================================================== */

void zg_status_refresh(ZgStatus* st)
{
    ZeroMemory(st, sizeof(*st));
    st->winws_running = zg_winws_running();

    if (g_child && WaitForSingleObject(g_child, 0) == WAIT_TIMEOUT)
        st->own_child_alive = TRUE;

    /* zapret service */
    SC_HANDLE hScm = open_scm(SC_MANAGER_CONNECT);
    if (hScm) {
        SC_HANDLE hSvc = OpenServiceW(hScm, L"zapret", SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_STOP | DELETE);
        if (hSvc) {
            BOOL exists = FALSE;
            DWORD state = query_service_state(hSvc, &exists);
            if (exists) {
                st->svc_installed = TRUE;
                st->svc_running = (state == SERVICE_RUNNING);
            }
            CloseServiceHandle(hSvc);
        }
        /* WinDivert driver */
        const wchar_t* drvNames[2] = { L"WinDivert", L"WinDivert14" };
        for (int i = 0; i < 2 && !st->windivert_running; i++) {
            SC_HANDLE hDrv = OpenServiceW(hScm, drvNames[i], SERVICE_QUERY_STATUS);
            if (hDrv) {
                BOOL ex2 = FALSE;
                DWORD s2 = query_service_state(hDrv, &ex2);
                if (ex2 && s2 == SERVICE_RUNNING) st->windivert_running = TRUE;
                CloseServiceHandle(hDrv);
            }
        }
        CloseServiceHandle(hScm);
    }

    /* strategy name from registry (like :get_strategy_name) */
    HKEY hk;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Services\\zapret",
                      0, KEY_QUERY_VALUE, &hk) == ERROR_SUCCESS) {
        wchar_t buf[80]; DWORD sz = sizeof(buf); DWORD type = 0;
        if (RegQueryValueExW(hk, L"zapret-discord-youtube", NULL, &type,
                             (LPBYTE)buf, &sz) == ERROR_SUCCESS && type == REG_SZ) {
            buf[79] = 0;
            wcsncpy(st->svc_strategy, buf, 79);
            st->svc_strategy[79] = 0;
        }
        RegCloseKey(hk);
    }

    const wchar_t* lv = zg_local_version();
    wcsncpy(st->local_version, lv, 31);
    st->local_version[31] = 0;
}

/* ================================================================== */
/* launch / stop bypass                                                */
/* ================================================================== */

BOOL zg_launch_bypass(const wchar_t* strategy_name, wchar_t* err, size_t err_cap)
{
    err[0] = 0;
    if (!g_paths.files_ok) {
        _snwprintf(err, err_cap, L"%s", zg_str(S_ERR_NO_WINWS));
        return FALSE;
    }

    /* do not run alongside the service (matches general.bat :test_service) */
    ZgStatus st; zg_status_refresh(&st);
    if (st.svc_running) {
        _snwprintf(err, err_cap, L"%s", zg_str(S_ERR_SVC_RUNNING));
        return FALSE;
    }
    if (st.winws_running) {
        _snwprintf(err, err_cap, L"%s", zg_str(S_ERR_WINWS_RUNNING));
        return FALSE;
    }

    zg_ensure_user_lists();
    zg_ensure_win7_windivert();

    /* enable TCP timestamps (like :tcp_enable) — fire and forget */
    zg_run_hidden(L"netsh", L"interface tcp set global timestamps=enabled");

    /* upstream "check_updates soft" run (self-guards on the enabled flag) */
    {
        STARTUPINFOW si; PROCESS_INFORMATION pi;
        ZeroMemory(&si, sizeof(si)); ZeroMemory(&pi, sizeof(pi));
        si.cb = sizeof(si);
        wchar_t cmd[2048];
        _snwprintf(cmd, 2048, L"cmd.exe /c \"\"%s\\service.bat\" check_updates soft\"", g_paths.exe_dir);
        cmd[2047] = 0;
        if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE,
                           CREATE_NO_WINDOW, NULL, g_paths.exe_dir, &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }

    wchar_t args[16384];
    if (!zg_parse_strategy(strategy_name, args, 16384)) {
        _snwprintf(err, err_cap, zg_str(S_ERR_PARSE_STRAT), strategy_name);
        return FALSE;
    }

    wchar_t cmdline[17000];
    _snwprintf(cmdline, 17000, L"\"%s\" --chdir %s", g_paths.winws_path, args);
    cmdline[16999] = 0;

    zg_kill_own_child();

    STARTUPINFOW si; PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof(si)); ZeroMemory(&pi, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmdline, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, g_paths.bin_dir, &si, &pi)) {
        _snwprintf(err, err_cap, zg_str(S_ERR_LAUNCH_WINWS), GetLastError());
        return FALSE;
    }
    CloseHandle(pi.hThread);
    g_child = pi.hProcess;      /* keep to track / terminate later */
    g_child_pid = pi.dwProcessId;
    return TRUE;
}

BOOL zg_stop_bypass(int* pStoppedSvc)
{
    if (pStoppedSvc) *pStoppedSvc = 0;
    BOOL stoppedSvc = FALSE;

    SC_HANDLE hScm = open_scm(SC_MANAGER_ALL_ACCESS);
    if (!hScm) hScm = open_scm(SC_MANAGER_CONNECT);
    if (hScm) {
        SC_HANDLE hSvc = OpenServiceW(hScm, L"zapret",
                                      SERVICE_QUERY_STATUS | SERVICE_STOP);
        if (hSvc) {
            SERVICE_STATUS_PROCESS ssp; DWORD need = 0;
            if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO,
                                     (LPBYTE)&ssp, sizeof(ssp), &need) &&
                ssp.dwCurrentState == SERVICE_RUNNING) {
                SERVICE_STATUS ss;
                if (ControlService(hSvc, SERVICE_CONTROL_STOP, &ss)) {
                    wait_service_state(hSvc, SERVICE_STOPPED, 15000);
                    stoppedSvc = TRUE;
                }
            }
            CloseServiceHandle(hSvc);
        }
        CloseServiceHandle(hScm);
    }

    kill_all_winws();
    if (pStoppedSvc) *pStoppedSvc = stoppedSvc;
    return TRUE;
}

/* ================================================================== */
/* service install / remove / stop                                     */
/* ================================================================== */

static void netsh_timestamps(void)
{
    zg_run_hidden(L"netsh", L"interface tcp set global timestamps=enabled");
}

BOOL zg_service_install(const wchar_t* strategy_name, wchar_t* err, size_t err_cap)
{
    err[0] = 0;
    if (!g_paths.files_ok) {
        _snwprintf(err, err_cap, zg_str(S_ERR_NO_WINWS_DIR), g_paths.exe_dir);
        return FALSE;
    }

    wchar_t args[16384];
    if (!zg_parse_strategy(strategy_name, args, 16384)) {
        _snwprintf(err, err_cap, zg_str(S_ERR_PARSE_STRAT), strategy_name);
        return FALSE;
    }

    netsh_timestamps();
    zg_ensure_user_lists();
    zg_ensure_win7_windivert();

    /* remove any previous instance (like net stop + sc delete in service.bat) */
    zg_kill_own_child();
    {
        SC_HANDLE hScm = open_scm(SC_MANAGER_ALL_ACCESS);
        if (hScm) {
            SC_HANDLE hSvc = OpenServiceW(hScm, L"zapret",
                                          SERVICE_STOP | DELETE | SERVICE_QUERY_STATUS);
            if (hSvc) {
                SERVICE_STATUS_PROCESS ssp; DWORD need = 0;
                if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO,
                                         (LPBYTE)&ssp, sizeof(ssp), &need) &&
                    ssp.dwCurrentState == SERVICE_RUNNING) {
                    SERVICE_STATUS ss;
                    ControlService(hSvc, SERVICE_CONTROL_STOP, &ss);
                    wait_service_state(hSvc, SERVICE_STOPPED, 15000);
                }
                DeleteService(hSvc);
                CloseServiceHandle(hSvc);
                Sleep(300);
            }
            CloseServiceHandle(hScm);
        }
    }
    kill_all_winws();

    wchar_t binpath[17000];
    _snwprintf(binpath, 17000, L"\"%s\" --chdir %s", g_paths.winws_path, args);
    binpath[16999] = 0;

    SC_HANDLE hScm = open_scm(SC_MANAGER_ALL_ACCESS);
    if (!hScm) {
        _snwprintf(err, err_cap, zg_str(S_ERR_SCM_ACCESS), GetLastError());
        return FALSE;
    }

    SC_HANDLE hSvc = CreateServiceW(hScm, L"zapret", L"zapret",
                                    SERVICE_ALL_ACCESS,
                                    SERVICE_WIN32_OWN_PROCESS,
                                    SERVICE_AUTO_START,
                                    SERVICE_ERROR_NORMAL,
                                    binpath,
                                    NULL, NULL, NULL, NULL, NULL);
    if (!hSvc) {
        DWORD e = GetLastError();
        CloseServiceHandle(hScm);
        if (e == ERROR_SERVICE_EXISTS) {
            _snwprintf(err, err_cap, L"%s", zg_str(S_ERR_SVC_EXISTS));
        } else {
            _snwprintf(err, err_cap, zg_str(S_ERR_CREATE_SVC), e);
        }
        return FALSE;
    }

    SERVICE_DESCRIPTIONW sd;
    sd.lpDescription = (LPWSTR)L"Zapret DPI bypass software";
    ChangeServiceConfig2W(hSvc, SERVICE_CONFIG_DESCRIPTION, &sd);

    if (!StartServiceW(hSvc, 0, NULL)) {
        DWORD e = GetLastError();
        if (e != ERROR_SERVICE_ALREADY_RUNNING) {
            /* created but failed to start — remove it to stay consistent */
            DeleteService(hSvc);
            CloseServiceHandle(hSvc);
            CloseServiceHandle(hScm);
            _snwprintf(err, err_cap, zg_str(S_ERR_START_SVC), e);
            return FALSE;
        }
    }
    CloseServiceHandle(hSvc);
    CloseServiceHandle(hScm);

    /* remember strategy name (like reg add ... /v zapret-discord-youtube) */
    wchar_t name_no_ext[80];
    wcsncpy(name_no_ext, strategy_name, 79);
    name_no_ext[79] = 0;
    wchar_t* dot = wcsrchr(name_no_ext, L'.');
    if (dot && _wcsicmp(dot, L".bat") == 0) *dot = 0;

    HKEY hk;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE,
                        L"SYSTEM\\CurrentControlSet\\Services\\zapret",
                        0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(hk, L"zapret-discord-youtube", 0, REG_SZ,
                       (const BYTE*)name_no_ext,
                       (DWORD)((wcslen(name_no_ext) + 1) * sizeof(wchar_t)));
        RegCloseKey(hk);
    }
    return TRUE;
}

static void remove_service_by_name(const wchar_t* name, DWORD access)
{
    SC_HANDLE hScm = open_scm(SC_MANAGER_ALL_ACCESS);
    if (!hScm) hScm = open_scm(SC_MANAGER_CONNECT);
    if (!hScm) return;
    SC_HANDLE hSvc = OpenServiceW(hScm, name, access | SERVICE_QUERY_STATUS | SERVICE_STOP | DELETE);
    if (hSvc) {
        SERVICE_STATUS_PROCESS ssp; DWORD need = 0;
        if (QueryServiceStatusEx(hSvc, SC_STATUS_PROCESS_INFO,
                                 (LPBYTE)&ssp, sizeof(ssp), &need) &&
            ssp.dwCurrentState == SERVICE_RUNNING) {
            SERVICE_STATUS ss;
            ControlService(hSvc, SERVICE_CONTROL_STOP, &ss);
            wait_service_state(hSvc, SERVICE_STOPPED, 10000);
        }
        DeleteService(hSvc);
        CloseServiceHandle(hSvc);
    }
    CloseServiceHandle(hScm);
}

BOOL zg_service_remove(wchar_t* err, size_t err_cap)
{
    (void)err; (void)err_cap;   /* removal steps report via return code */
    err[0] = 0;
    remove_service_by_name(L"zapret", 0);
    kill_all_winws();
    remove_service_by_name(L"WinDivert", 0);
    remove_service_by_name(L"WinDivert14", 0);
    return TRUE;
}

BOOL zg_service_stop_only(void)
{
    int stopped = 0;
    return zg_stop_bypass(&stopped);
}
