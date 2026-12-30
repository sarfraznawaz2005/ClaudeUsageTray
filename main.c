/*
 * Claude Usage Tray - shows Claude plan usage in the Windows system tray.
 *
 * Hover the tray icon to see:
 *   - 5-hour usage % and time until reset
 *   - Weekly (7-day) usage % and time until reset
 *   - Default model (from ~/.claude/settings.json)
 *   - Claude Code version (from `claude --version`)
 *
 * Data source: GET https://api.anthropic.com/api/oauth/usage, authenticated
 * with the OAuth access token that Claude Code stores in
 * ~/.claude/.credentials.json. The token is only read into memory, only sent
 * to api.anthropic.com over HTTPS (normal certificate validation), never
 * logged or written anywhere, and wiped from memory after each request.
 * This app never refreshes or changes the token; Claude Code owns it.
 *
 * Note: /api/oauth/usage is not an officially documented API. It can change.
 *
 * Build: see build.bat
 */
#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <shellapi.h>
#include <winhttp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <time.h>
#ifdef CLI_TEST
#include <assert.h>
#include <fcntl.h>
#include <io.h>
#endif
#include "icon_render.h"

#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif

#ifndef MN_SIZEWINDOW
#define MN_SIZEWINDOW 0x01E2 /* undocumented: a menu window fits itself to its items */
#endif

/* undocumented messages to a menu window */
#ifndef MN_CLOSEHIERARCHY
#define MN_CLOSEHIERARCHY 0x01E4 /* close the submenus opened from it */
#endif
#ifndef MN_SELECTITEM
#define MN_SELECTITEM 0x01E5 /* highlight the item at position wParam */
#endif

#define APP_NAME          L"Claude Usage Tray"
#define WM_TRAY           (WM_APP + 1)
#define WM_FETCH_DONE     (WM_APP + 2)
#define WM_SCAN_DONE      (WM_APP + 3)
#define TIMER_POLL        1
#define TIMER_TICK        2
#define TICK_MS           60000 /* redraw countdowns every minute (no network) */
#define ID_REFRESH        1001
#define ID_SETTINGS       1002
#define ID_EXIT           1003
#define ID_SESSION_FIRST  3000 /* + project * SESSION_SLOTS + slot */
#define IDC_INTERVAL      2001
#define IDC_STARTUP       2002
#define IDI_APP           101
#define RUN_KEY           L"Software\\Microsoft\\Windows\\CurrentVersion\\Run"
#define RUN_VALUE         L"ClaudeUsageTray"
#define DEFAULT_INTERVAL  15
#define MIN_INTERVAL      1
#define MAX_INTERVAL      1440
#define MAX_BODY          (1u << 20)

typedef struct {
    int       ok;
    int       has5h, has7d;
    double    pct5h, pct7d;
    long long reset5h, reset7d; /* unix seconds, 0 = unknown */
    wchar_t   model[64];
    wchar_t   version[64];
    wchar_t   error[128];
    long long fetched_at;
} Usage;

static HWND            g_hwnd;
static HWND            g_settings;
static HFONT           g_font;
static NOTIFYICONDATAW g_nid;
static Usage           g_usage;
static int             g_have_data;
static wchar_t         g_error[128];
static int             g_fetching;
static int             g_interval = DEFAULT_INTERVAL;
static UINT            g_taskbar_created;
static wchar_t         g_config_path[MAX_PATH];

/* ------------------------------------------------------------------ utils */

static void wfmt(wchar_t *buf, size_t cap, const wchar_t *fmt, ...)
{
    va_list ap;
    if (cap == 0) return;
    va_start(ap, fmt);
    _vsnwprintf(buf, cap, fmt, ap);
    va_end(ap);
    buf[cap - 1] = 0;
}

static void utf8_to_wide(const char *s, wchar_t *out, size_t cap)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cap)) out[0] = 0;
    out[cap - 1] = 0;
}

static char *read_file(const wchar_t *path, DWORD *len_out)
{
    HANDLE h = CreateFileW(path, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz;
    DWORD got = 0;
    char *buf;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > (16 << 20)) { CloseHandle(h); return NULL; }
    buf = malloc((size_t)sz.QuadPart + 1);
    if (!buf) { CloseHandle(h); return NULL; }
    if (!ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL)) { free(buf); CloseHandle(h); return NULL; }
    CloseHandle(h);
    buf[got] = 0;
    if (len_out) *len_out = got;
    return buf;
}

static void wipe_free(char *p, size_t n)
{
    if (!p) return;
    SecureZeroMemory(p, n);
    free(p);
}

/* %CLAUDE_CONFIG_DIR% if set, else %USERPROFILE%\.claude */
static int claude_dir(wchar_t *out, size_t cap)
{
    DWORD n = GetEnvironmentVariableW(L"CLAUDE_CONFIG_DIR", out, (DWORD)cap);
    if (n > 0 && n < cap) return 1;
    n = GetEnvironmentVariableW(L"USERPROFILE", out, (DWORD)cap);
    if (n == 0 || n + 9 >= cap) { out[0] = 0; return 0; }
    wcscat(out, L"\\.claude");
    return 1;
}

/* ------------------------------------------------------------ tiny JSON */

static const char *skip_ws(const char *p, const char *e)
{
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *skip_string(const char *p, const char *e) /* p at '"' */
{
    p++;
    while (p < e) {
        if (*p == '\\') { p += 2; continue; }
        if (*p == '"') return p + 1;
        p++;
    }
    return e;
}

static const char *skip_value(const char *p, const char *e)
{
    p = skip_ws(p, e);
    if (p >= e) return e;
    if (*p == '"') return skip_string(p, e);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < e) {
            if (*p == '"') { p = skip_string(p, e); continue; }
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') { if (--depth == 0) return p + 1; }
            p++;
        }
        return e;
    }
    while (p < e && *p != ',' && *p != '}' && *p != ']' &&
           *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
    return p;
}

/* obj must point at '{' (after whitespace). Returns pointer to the value, or NULL. */
static const char *obj_get(const char *obj, const char *e, const char *key)
{
    const char *p = skip_ws(obj, e);
    size_t klen = strlen(key);
    if (p >= e || *p != '{') return NULL;
    p++;
    for (;;) {
        const char *ks, *after;
        size_t len;
        p = skip_ws(p, e);
        if (p >= e || *p != '"') return NULL;
        ks = p + 1;
        after = skip_string(p, e);
        if (after >= e) return NULL;
        len = (size_t)(after - 1 - ks);
        p = skip_ws(after, e);
        if (p >= e || *p != ':') return NULL;
        p = skip_ws(p + 1, e);
        if (len == klen && memcmp(ks, key, klen) == 0) return p;
        p = skip_ws(skip_value(p, e), e);
        if (p < e && *p == ',') { p++; continue; }
        return NULL;
    }
}

static const char *json_path(const char *json, const char *e, const char *const *keys, int n)
{
    const char *p = json;
    int i;
    for (i = 0; i < n && p; i++) p = obj_get(p, e, keys[i]);
    return p;
}

static int json_str(const char *p, const char *e, char *out, size_t cap)
{
    size_t n = 0;
    if (!p || p >= e || *p != '"' || cap == 0) return 0;
    p++;
    while (p < e && *p != '"') {
        char c = *p++;
        if (c == '\\' && p < e) { /* simple unescape; \uXXXX not decoded */
            c = *p++;
            if (c == 'n') c = '\n';
            else if (c == 'r') c = '\r';
            else if (c == 't') c = '\t';
        }
        if (n + 1 >= cap) return 0;
        out[n++] = c;
    }
    out[n] = 0;
    return p < e;
}

static int json_num(const char *p, const char *e, double *out)
{
    char tmp[64];
    size_t n = 0;
    if (!p || p >= e) return 0;
    if (*p != '-' && (*p < '0' || *p > '9')) return 0; /* also rejects null */
    while (p < e && *p && n < sizeof tmp - 1 && strchr("+-0123456789.eE", *p)) tmp[n++] = *p++;
    tmp[n] = 0;
    *out = strtod(tmp, NULL);
    return 1;
}

static const char *skip_bom(const char *s)
{
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) return s + 3;
    return s;
}

/* ------------------------------------------------------------------ time */

static long long days_from_civil(int y, int m, int d)
{
    int era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097 + doe - 719468;
}

/* "2026-11-04T20:00:00.417971+00:00" -> unix seconds; 0 on failure */
static long long parse_iso8601(const char *s)
{
    int y, mo, d, h, mi, sec;
    const char *p;
    long long off = 0;
    if (strlen(s) < 19) return 0;
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    p = s + 19;
    if (*p == '.') { p++; while (*p >= '0' && *p <= '9') p++; }
    if (*p == '+' || *p == '-') {
        int oh = 0, om = 0;
        sscanf(p + 1, "%2d:%2d", &oh, &om);
        off = (oh * 3600LL + om * 60LL) * (*p == '-' ? -1 : 1);
    }
    return days_from_civil(y, mo, d) * 86400LL + h * 3600LL + mi * 60LL + sec - off;
}

static void fmt_left(long long target, wchar_t *out, size_t cap)
{
    long long s = target - (long long)time(NULL);
    int d, h, m;
    if (target <= 0) { wfmt(out, cap, L"?"); return; }
    if (s <= 0) { wfmt(out, cap, L"now"); return; }
    d = (int)(s / 86400); h = (int)((s % 86400) / 3600); m = (int)((s % 3600) / 60);
    if (d > 0)      wfmt(out, cap, L"%dd %dh", d, h);
    else if (h > 0) wfmt(out, cap, L"%dh %dm", h, m);
    else if (m > 0) wfmt(out, cap, L"%dm", m);
    else            wfmt(out, cap, L"<1m");
}

/* ------------------------------------------------------- data gathering */

/* "claude-opus-5-5" -> "Opus 5.5", "claude-sonnet-4-5-20250929" -> "Sonnet 4.5" */
static int format_model_id(const char *id, wchar_t *out, size_t cap)
{
    char buf[96], *tok, *ctx = NULL;
    char res[96] = "";
    int nums = 0;
    if (strncmp(id, "claude-", 7) != 0 || strlen(id) >= sizeof buf) return 0;
    strcpy(buf, id + 7);
    tok = strtok_s(buf, "-", &ctx);
    if (!tok || !tok[0] || (tok[0] >= '0' && tok[0] <= '9')) return 0;
    tok[0] = (char)(tok[0] >= 'a' && tok[0] <= 'z' ? tok[0] - 32 : tok[0]);
    snprintf(res, sizeof res, "%s", tok);
    while ((tok = strtok_s(NULL, "-", &ctx)) != NULL) {
        size_t l = strlen(tok), i;
        int digits = l > 0 && l <= 2;
        for (i = 0; i < l && digits; i++) digits = tok[i] >= '0' && tok[i] <= '9';
        if (!digits) break; /* stop at date suffix or anything else */
        strncat(res, nums++ ? "." : " ", sizeof res - strlen(res) - 1);
        strncat(res, tok, sizeof res - strlen(res) - 1);
    }
    utf8_to_wide(res, out, cap);
    return 1;
}

/* Reads up to `max` bytes from the start (from_end = 0) or the end of a file. */
static char *read_part(const wchar_t *path, int from_end, DWORD max, DWORD *len_out)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, 0, NULL);
    LARGE_INTEGER sz, pos;
    DWORD want, got = 0;
    char *buf;
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &sz)) { CloseHandle(h); return NULL; }
    want = sz.QuadPart > max ? max : (DWORD)sz.QuadPart;
    pos.QuadPart = from_end ? sz.QuadPart - want : 0;
    buf = malloc(want + 1);
    if (!buf || !SetFilePointerEx(h, pos, NULL, FILE_BEGIN) || !ReadFile(h, buf, want, &got, NULL)) {
        free(buf); CloseHandle(h); return NULL;
    }
    CloseHandle(h);
    buf[got] = 0;
    *len_out = got;
    return buf;
}

/*
 * Finds the newest model ID that Claude Code actually used for the given family
 * ("opus", "sonnet", ... or "" for any), by looking at the end of the most
 * recent session logs in <claude dir>\projects\*\*.jsonl. Only the "model"
 * field is read.
 */
#define RECENT_LOGS 5
static int find_used_model(const char *family, char *out, size_t cap)
{
    wchar_t base[MAX_PATH], pat[MAX_PATH], sub[MAX_PATH];
    wchar_t paths[RECENT_LOGS][MAX_PATH];
    FILETIME times[RECENT_LOGS];
    int count = 0, i, found = 0;
    WIN32_FIND_DATAW d, f;
    HANDLE hd, hf;
    char needle[64];

    if (!claude_dir(base, MAX_PATH) || wcslen(base) + 12 >= MAX_PATH) return 0;
    wcscat(base, L"\\projects");
    wfmt(pat, MAX_PATH, L"%ls\\*", base);
    hd = FindFirstFileW(pat, &d);
    if (hd == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || d.cFileName[0] == L'.') continue;
        wfmt(sub, MAX_PATH, L"%ls\\%ls\\*.jsonl", base, d.cFileName);
        hf = FindFirstFileW(sub, &f);
        if (hf == INVALID_HANDLE_VALUE) continue;
        do {
            /* keep the RECENT_LOGS newest files, sorted newest first */
            int slot = count;
            while (slot > 0 && CompareFileTime(&f.ftLastWriteTime, &times[slot - 1]) > 0) slot--;
            if (slot >= RECENT_LOGS) continue;
            for (i = (count < RECENT_LOGS ? count : RECENT_LOGS - 1); i > slot; i--) {
                times[i] = times[i - 1];
                wcscpy(paths[i], paths[i - 1]);
            }
            times[slot] = f.ftLastWriteTime;
            wfmt(paths[slot], MAX_PATH, L"%ls\\%ls\\%ls", base, d.cFileName, f.cFileName);
            if (count < RECENT_LOGS) count++;
        } while (FindNextFileW(hf, &f));
        FindClose(hf);
    } while (FindNextFileW(hd, &d));
    FindClose(hd);

    snprintf(needle, sizeof needle, "\"model\":\"claude-%s", family);
    for (i = 0; i < count && !found; i++) {
        DWORD len = 0;
        char *buf = read_part(paths[i], 1, 512 * 1024, &len), *p, *last = NULL;
        if (!buf) continue;
        for (p = buf; (p = strstr(p, needle)) != NULL; p++) last = p;
        if (last) {
            const char *s = last + 9; /* after "model":" */
            size_t n = 0;
            while (s[n] && s[n] != '"' && n + 1 < cap) n++;
            memcpy(out, s, n);
            out[n] = 0;
            found = 1;
        }
        free(buf);
    }
    return found;
}

static void get_default_model(wchar_t *out, size_t cap)
{
    wchar_t path[MAX_PATH];
    char *buf, model[64] = "", family[32] = "", used[96];
    DWORD len = 0;
    static const char *const key[] = { "model" };
    static const char *const families[] = { "opus", "sonnet", "haiku", "fable" };
    int i;

    if (claude_dir(path, MAX_PATH) && wcslen(path) + 15 < MAX_PATH) {
        wcscat(path, L"\\settings.json");
        buf = read_file(path, &len);
        if (buf) {
            json_str(json_path(skip_bom(buf), buf + len, key, 1), buf + len, model, sizeof model);
            free(buf);
        }
    }

    /* full ID in settings, e.g. "claude-sonnet-4-5" */
    if (format_model_id(model, out, cap)) return;

    /* alias such as "opus", "opus[1m]", "opusplan"; empty = Claude Code default */
    for (i = 0; i < (int)ARRAYSIZE(families); i++)
        if (strstr(model, families[i])) { strcpy(family, families[i]); break; }
    if ((family[0] || !model[0] || strcmp(model, "default") == 0) &&
        find_used_model(family, used, sizeof used) && format_model_id(used, out, cap))
        return;

    /* fallback: show what settings says */
    if (model[0]) utf8_to_wide(model, out, cap);
    else wfmt(out, cap, L"default");
}

/* Gives the quoted path of claude.exe. Returns 0 and gives "claude" for an npm install (claude.cmd needs cmd.exe). */
static int find_claude(wchar_t *out, size_t cap)
{
    wchar_t exe[MAX_PATH] = L"", home[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"USERPROFILE", home, MAX_PATH);
    if (n > 0 && n < MAX_PATH - 32) {
        wfmt(exe, MAX_PATH, L"%ls\\.local\\bin\\claude.exe", home);
        if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) exe[0] = 0;
    }
    if (!exe[0] && !SearchPathW(NULL, L"claude.exe", NULL, MAX_PATH, exe, NULL)) exe[0] = 0;
    if (exe[0]) wfmt(out, cap, L"\"%ls\"", exe);
    else        wfmt(out, cap, L"claude");
    return exe[0] != 0;
}

static void get_claude_version(wchar_t *out, size_t cap)
{
    wchar_t claude[MAX_PATH + 8], cmd[MAX_PATH + 64];
    SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE rd, wr, nul;
    char buf[256], *s, *t;
    DWORD total = 0, got, avail;
    BOOL ok;

    wfmt(out, cap, L"unknown");

    ok = find_claude(claude, ARRAYSIZE(claude));
    wfmt(cmd, ARRAYSIZE(cmd), L"%ls%ls --version", ok ? L"" : L"cmd.exe /d /c ", claude);

    if (!CreatePipe(&rd, &wr, &sa, 0)) return;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);

    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul;
    si.hStdOutput = wr;
    si.hStdError = wr;
    ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return; }

    if (WaitForSingleObject(pi.hProcess, 15000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
    while (total < sizeof buf - 1 &&
           PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0 &&
           ReadFile(rd, buf + total, (DWORD)(sizeof buf - 1 - total), &got, NULL) && got > 0)
        total += got;
    buf[total] = 0;
    CloseHandle(rd);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    /* "2.1.318 (Claude Code)" -> "2.1.318" */
    s = buf;
    while (*s == ' ' || *s == '\r' || *s == '\n') s++;
    t = s;
    while (*t && *t != ' ' && *t != '\r' && *t != '\n') t++;
    *t = 0;
    if (*s >= '0' && *s <= '9') utf8_to_wide(s, out, cap);
}

/* Reads the access token into a new heap buffer. Caller must wipe_free it. */
static char *read_access_token(size_t *cap_out)
{
    wchar_t path[MAX_PATH];
    static const char *const key[] = { "claudeAiOauth", "accessToken" };
    char *buf, *tok;
    DWORD len = 0;
    size_t cap = 4096;
    if (!claude_dir(path, MAX_PATH) || wcslen(path) + 20 >= MAX_PATH) return NULL;
    wcscat(path, L"\\.credentials.json");
    buf = read_file(path, &len);
    if (!buf) return NULL;
    tok = calloc(cap, 1);
    if (tok && !json_str(json_path(skip_bom(buf), buf + len, key, 2), buf + len, tok, cap)) {
        wipe_free(tok, cap);
        tok = NULL;
    }
    if (tok && !tok[0]) { wipe_free(tok, cap); tok = NULL; }
    wipe_free(buf, len);
    *cap_out = cap;
    return tok;
}

static int http_get_usage(const char *token, char **body_out, DWORD *status_out)
{
    HINTERNET s = NULL, c = NULL, r = NULL;
    char *hdr_a = NULL, *body = NULL;
    wchar_t *hdr_w = NULL;
    size_t hcap = strlen(token) + 256;
    DWORD len = 0, st = 0, sz = sizeof st;
    int rc = 0;

    hdr_a = malloc(hcap);
    hdr_w = calloc(hcap, sizeof(wchar_t));
    if (!hdr_a || !hdr_w) goto done;
    snprintf(hdr_a, hcap,
             "Authorization: Bearer %s\r\n"
             "anthropic-beta: oauth-2025-04-20\r\n"
             "Accept: application/json\r\n", token);
    if (!MultiByteToWideChar(CP_UTF8, 0, hdr_a, -1, hdr_w, (int)hcap)) goto done;

    s = WinHttpOpen(L"ClaudeUsageTray/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) goto done;
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 15000);
    c = WinHttpConnect(s, L"api.anthropic.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!c) goto done;
    r = WinHttpOpenRequest(c, L"GET", L"/api/oauth/usage", NULL, WINHTTP_NO_REFERER,
                           WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!r) goto done;
    if (!WinHttpSendRequest(r, hdr_w, (DWORD)-1L, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
    if (!WinHttpReceiveResponse(r, NULL)) goto done;
    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);

    body = malloc(1);
    if (!body) goto done;
    for (;;) {
        DWORD avail = 0, got = 0;
        char *nb;
        if (!WinHttpQueryDataAvailable(r, &avail)) goto done;
        if (avail == 0) break;
        if (len + avail > MAX_BODY) goto done;
        nb = realloc(body, len + avail + 1);
        if (!nb) goto done;
        body = nb;
        if (!WinHttpReadData(r, body + len, avail, &got)) goto done;
        len += got;
    }
    body[len] = 0;
    *body_out = body;
    body = NULL;
    *status_out = st;
    rc = 1;

done:
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    free(body);
    wipe_free(hdr_a, hcap);
    wipe_free((char *)hdr_w, hcap * sizeof(wchar_t));
    return rc;
}

static void parse_window(const char *j, const char *e, const char *name,
                         int *has, double *pct, long long *reset)
{
    const char *k1[2], *k2[2];
    char ts[64];
    double d;
    k1[0] = name; k1[1] = "utilization";
    k2[0] = name; k2[1] = "resets_at";
    if (json_num(json_path(j, e, k1, 2), e, &d)) { *has = 1; *pct = d; }
    if (json_str(json_path(j, e, k2, 2), e, ts, sizeof ts)) *reset = parse_iso8601(ts);
}

static void do_fetch(Usage *u)
{
    char *token, *body = NULL;
    size_t tcap = 0;
    DWORD status = 0;
    int ok;

    get_default_model(u->model, ARRAYSIZE(u->model));
    get_claude_version(u->version, ARRAYSIZE(u->version));

    token = read_access_token(&tcap);
    if (!token) { wfmt(u->error, ARRAYSIZE(u->error), L"Not logged in. Open Claude Code and log in."); return; }
    ok = http_get_usage(token, &body, &status);
    wipe_free(token, tcap);

    if (!ok)                 { wfmt(u->error, ARRAYSIZE(u->error), L"Cannot reach api.anthropic.com."); free(body); return; }
    if (status == 401)       { wfmt(u->error, ARRAYSIZE(u->error), L"Login expired. Open Claude Code once."); free(body); return; }
    if (status == 429)       { wfmt(u->error, ARRAYSIZE(u->error), L"Server busy (HTTP 429). Will retry."); free(body); return; }
    if (status != 200)       { wfmt(u->error, ARRAYSIZE(u->error), L"Server error (HTTP %u).", (unsigned)status); free(body); return; }

    {
        const char *j = skip_bom(body), *e = body + strlen(body);
        parse_window(j, e, "five_hour", &u->has5h, &u->pct5h, &u->reset5h);
        parse_window(j, e, "seven_day", &u->has7d, &u->pct7d, &u->reset7d);
    }
    free(body);
    if (!u->has5h && !u->has7d) { wfmt(u->error, ARRAYSIZE(u->error), L"Unexpected reply from server."); return; }
    u->fetched_at = (long long)time(NULL);
    u->ok = 1;
}

/* ------------------------------------------------------ recent sessions */

#define MAX_PROJECTS     25
#define MAX_SESSIONS     3
#define SLOT_NEW_CHAT    MAX_SESSIONS
#define SLOT_OPEN_FOLDER (MAX_SESSIONS + 1)
#define SESSION_SLOTS    (MAX_SESSIONS + 2)

typedef struct {
    wchar_t dir[MAX_PATH]; /* folder name in <claude dir>\projects */
    wchar_t cwd[MAX_PATH];
    int     count;
    struct { wchar_t id[64], title[64]; } sessions[MAX_SESSIONS];
} Project;

typedef struct { FILETIME time; wchar_t dir[MAX_PATH], file[64]; } SessionLog;

typedef struct { int count; Project items[MAX_PROJECTS]; } ProjectList;

/* Logs of SDK runs (made by other apps). They can be hundreds, so each is opened only once. Used only by the scan. */
static wchar_t (*g_sdk_logs)[64];
static int     g_sdk_count;

static int is_sdk_log(const wchar_t *file)
{
    int i;
    for (i = 0; i < g_sdk_count; i++) if (wcscmp(g_sdk_logs[i], file) == 0) return 1;
    return 0;
}

static void add_sdk_log(const wchar_t *file)
{
    void *more = realloc(g_sdk_logs, (size_t)(g_sdk_count + 1) * sizeof *g_sdk_logs);
    if (!more) return;
    g_sdk_logs = more;
    wcscpy(g_sdk_logs[g_sdk_count++], file);
}

static int newest_first(const void *a, const void *b)
{
    return CompareFileTime(&((const SessionLog *)b)->time, &((const SessionLog *)a)->time);
}

/* "<uuid>.jsonl" -> "<uuid>". Strict, because the ID goes into a command line. */
static int session_id(const wchar_t *file, wchar_t *out, size_t cap)
{
    size_t n = wcsspn(file, L"0123456789abcdefABCDEF-");
    if (n == 0 || n >= cap || _wcsicmp(file + n, L".jsonl") != 0) return 0;
    wmemcpy(out, file, n);
    out[n] = 0;
    return 1;
}

static SessionLog *list_session_logs(const wchar_t *base, int *count)
{
    wchar_t pat[MAX_PATH], id[64];
    WIN32_FIND_DATAW d, f;
    HANDLE hd, hf;
    SessionLog *logs = NULL;
    int n = 0, cap = 0;

    *count = 0;
    wfmt(pat, MAX_PATH, L"%ls\\*", base);
    hd = FindFirstFileW(pat, &d);
    if (hd == INVALID_HANDLE_VALUE) return NULL;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || d.cFileName[0] == L'.') continue;
        wfmt(pat, MAX_PATH, L"%ls\\%ls\\*.jsonl", base, d.cFileName);
        hf = FindFirstFileW(pat, &f);
        if (hf == INVALID_HANDLE_VALUE) continue;
        do {
            if (!session_id(f.cFileName, id, ARRAYSIZE(id)) || wcslen(f.cFileName) >= ARRAYSIZE(logs->file)) continue;
            if (n == cap) {
                SessionLog *more = realloc(logs, (size_t)(cap + 256) * sizeof *logs);
                if (!more) break;
                logs = more;
                cap += 256;
            }
            logs[n].time = f.ftLastWriteTime;
            wcscpy(logs[n].dir, d.cFileName);
            wcscpy(logs[n].file, f.cFileName);
            n++;
        } while (FindNextFileW(hf, &f));
        FindClose(hf);
    } while (FindNextFileW(hd, &d));
    FindClose(hd);
    if (n) qsort(logs, (size_t)n, sizeof *logs, newest_first);
    *count = n;
    return logs;
}

/* Claude names a project folder after its path, with "-" for every character except A-Z, a-z and 0-9. */
static int cwd_matches_dir(const wchar_t *cwd, const wchar_t *dir)
{
    for (; *cwd && *dir; cwd++, dir++) {
        int plain = (*cwd >= L'0' && *cwd <= L'9') || (*cwd >= L'A' && *cwd <= L'Z') || (*cwd >= L'a' && *cwd <= L'z');
        if (towlower(plain ? *cwd : L'-') != towlower(*dir)) return 0;
    }
    return !*cwd && !*dir;
}

/* Finds the first "cwd" in a log part that belongs to the project folder `dir` (NULL = any). */
static int find_cwd(const char *buf, DWORD len, const wchar_t *dir, wchar_t *out, size_t cap)
{
    char cwd[MAX_PATH * 3];
    const char *p;
    for (p = buf; (p = strstr(p, "\"cwd\":\"")) != NULL; p++) {
        if (!json_str(p + 6, buf + len, cwd, sizeof cwd)) continue;
        utf8_to_wide(cwd, out, cap);
        if (!dir || cwd_matches_dir(out, dir)) return 1;
    }
    return 0;
}

/* Folder of the chat. Fails for SDK runs and deleted folders. */
static int session_cwd(const wchar_t *path, const SessionLog *log, wchar_t *out, size_t cap)
{
    DWORD len = 0, tail_len = 0, attr;
    char *buf = read_part(path, 0, 64 * 1024, &len), *tail;
    int ok = 0;
    if (!buf) return 0;
    if (strstr(buf, "\"entrypoint\":\"sdk-")) {
        add_sdk_log(log->file);
    } else if (!(ok = find_cwd(buf, len, log->dir, out, cap))) {
        /* A chat moved to another project starts with its old folder. The new one is near the end. */
        tail = read_part(path, 1, 256 * 1024, &tail_len);
        ok = (tail && find_cwd(tail, tail_len, log->dir, out, cap)) || find_cwd(buf, len, NULL, out, cap);
        free(tail);
    }
    free(buf);
    if (!ok) return 0;
    attr = GetFileAttributesW(out);
    return out[0] && attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

/* Name set by the user, else Claude's own title, else the last prompt. Fails for a chat with no messages. */
static int session_title(const wchar_t *path, wchar_t *out, size_t cap)
{
    static const char *const keys[] = { "\"customTitle\":\"", "\"aiTitle\":\"", "\"lastPrompt\":\"" };
    char text[256] = ""; /* zeroed: json_str leaves a cut-off copy when the text is too long */
    wchar_t wide[256];
    DWORD len = 0;
    char *buf = read_part(path, 1, 256 * 1024, &len), *p, *last;
    size_t i;

    for (i = 0; buf && i < ARRAYSIZE(keys) && !text[0]; i++) {
        last = NULL;
        for (p = buf; (p = strstr(p, keys[i])) != NULL; p++) last = p;
        if (last) json_str(last + strlen(keys[i]) - 1, buf + len, text, sizeof text);
    }
    i = text[0] || (buf && strstr(buf, "\"type\":\"user\""));
    free(buf);
    if (!i) return 0;
    utf8_to_wide(text[0] ? text : "Untitled chat", wide, ARRAYSIZE(wide));
    for (i = 0; wide[i]; i++) if (wide[i] < L' ') wide[i] = L' ';
    if (i >= cap) {
        i = cap - 2;
        if (IS_HIGH_SURROGATE(wide[i - 1])) i--;
        wcscpy(wide + i, L"…");
    }
    wcscpy(out, wide);
    return 1;
}

static void load_projects(ProjectList *list)
{
    wchar_t base[MAX_PATH], path[MAX_PATH], cwd[MAX_PATH], title[64];
    SessionLog *logs;
    int n, i, k;

    list->count = 0;
    if (!claude_dir(base, MAX_PATH) || wcslen(base) + 12 >= MAX_PATH) return;
    wcscat(base, L"\\projects");
    logs = list_session_logs(base, &n);
    for (i = 0; i < n; i++) {
        Project *p;
        for (k = 0; k < list->count && wcscmp(list->items[k].dir, logs[i].dir) != 0; k++) ;
        if (k == MAX_PROJECTS || (k < list->count && list->items[k].count == MAX_SESSIONS)) continue;
        wfmt(path, MAX_PATH, L"%ls\\%ls\\%ls", base, logs[i].dir, logs[i].file);
        if (is_sdk_log(logs[i].file) || !session_cwd(path, &logs[i], cwd, MAX_PATH) ||
            !session_title(path, title, ARRAYSIZE(title))) continue;
        p = &list->items[k];
        if (k == list->count) {
            list->count++;
            p->count = 0;
            wcscpy(p->dir, logs[i].dir);
            wcscpy(p->cwd, cwd);
        }
        session_id(logs[i].file, p->sessions[p->count].id, ARRAYSIZE(p->sessions[0].id));
        wcscpy(p->sessions[p->count].title, title);
        p->count++;
    }
    free(logs);
}

/* "D:\Dev\Youtube\Vocab" -> "Youtube\Vocab"; short paths stay whole. */
static const wchar_t *project_label(const wchar_t *cwd)
{
    const wchar_t *p = cwd + wcslen(cwd);
    int seps = 0;
    while (p > cwd) if (*--p == L'\\' && ++seps == 2) return p + 1;
    return cwd;
}

/* Folder as the "-d" value for wt.exe: ";" starts a new command there, and a last "\" would escape the quote. */
static void wt_folder(const wchar_t *cwd, wchar_t *out, size_t cap)
{
    size_t n = 0;
    for (; *cwd && n + 4 < cap; cwd++) {
        if (*cwd == L';') out[n++] = L'\\';
        out[n++] = *cwd;
    }
    if (n && out[n - 1] == L'\\') out[n++] = L'.';
    out[n] = 0;
}

/* Opens Claude Code in Windows Terminal, or in a plain console if wt.exe is missing. id NULL = new chat. */
static int launch_claude(const wchar_t *cwd, const wchar_t *id)
{
    wchar_t claude[MAX_PATH + 8], shell[MAX_PATH + 160], folder[MAX_PATH * 2], cmd[MAX_PATH * 3 + 192];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;

    find_claude(claude, ARRAYSIZE(claude));
    /* "/k" keeps the window open in the project folder after Claude quits */
    wfmt(shell, ARRAYSIZE(shell), L"cmd.exe /k %ls%ls%ls --dangerously-skip-permissions",
         claude, id ? L" --resume " : L"", id ? id : L"");
    /* full path: with "-d ." Windows Terminal can use the wrong folder when two windows start together */
    wt_folder(cwd, folder, ARRAYSIZE(folder));
    wfmt(cmd, ARRAYSIZE(cmd), L"wt.exe -d \"%ls\" %ls", folder, shell);
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, cwd, &si, &pi) &&
        !CreateProcessW(NULL, shell, NULL, NULL, FALSE, CREATE_NEW_CONSOLE, NULL, cwd, &si, &pi)) return 0;
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 1;
}

#ifndef CLI_TEST

/* ---------------------------------------------------------------- config */

static void config_init(void)
{
    wchar_t dir[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"APPDATA", dir, MAX_PATH);
    if (n == 0 || n + 40 >= MAX_PATH) { g_config_path[0] = 0; return; }
    wcscat(dir, L"\\ClaudeUsageTray");
    CreateDirectoryW(dir, NULL);
    wfmt(g_config_path, MAX_PATH, L"%ls\\config.ini", dir);
}

static int clamp_interval(int v)
{
    if (v < MIN_INTERVAL) return MIN_INTERVAL;
    if (v > MAX_INTERVAL) return MAX_INTERVAL;
    return v;
}

static void config_load(void)
{
    if (!g_config_path[0]) return;
    g_interval = clamp_interval((int)GetPrivateProfileIntW(L"settings", L"interval_minutes",
                                                           DEFAULT_INTERVAL, g_config_path));
}

static void config_save(void)
{
    wchar_t b[16];
    if (!g_config_path[0]) return;
    wfmt(b, ARRAYSIZE(b), L"%d", g_interval);
    WritePrivateProfileStringW(L"settings", L"interval_minutes", b, g_config_path);
}

/* ------------------------------------------------------------------ tray */

/* Tray icon: the app's gauge, ring filled to `pct` in `rgb` (0xRRGGBB). */
static HICON make_icon(unsigned rgb, double pct)
{
    int size = GetSystemMetrics(SM_CXSMICON);
    size_t row = ((size_t)(size + 31) / 32) * 4;
    BITMAPV5HEADER bi;
    void *bits = NULL;
    unsigned char *mask_bits;
    HBITMAP color, mask;
    ICONINFO ii;
    HICON icon = NULL;
    HDC dc;

    ZeroMemory(&bi, sizeof bi);
    bi.bV5Size = sizeof bi;
    bi.bV5Width = size;
    bi.bV5Height = -size; /* top-down */
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000; bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF; bi.bV5AlphaMask = 0xFF000000;

    dc = GetDC(NULL);
    color = CreateDIBSection(dc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, dc);
    if (!color || !bits) return NULL;
    render_gauge((unsigned char *)bits, size, rgb, pct);

    mask_bits = calloc(row * (size_t)size, 1); /* all opaque; alpha does the shape */
    mask = mask_bits ? CreateBitmap(size, size, 1, 1, mask_bits) : NULL;
    free(mask_bits);
    if (mask) {
        ii.fIcon = TRUE; ii.xHotspot = 0; ii.yHotspot = 0;
        ii.hbmMask = mask; ii.hbmColor = color;
        icon = CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(color);
    return icon;
}

/* Higher of 5h and weekly %, or -1 if no data. */
static double worst_pct(void)
{
    double worst = 0;
    if (!g_have_data) return -1;
    if (g_usage.has5h && g_usage.pct5h > worst) worst = g_usage.pct5h;
    if (g_usage.has7d && g_usage.pct7d > worst) worst = g_usage.pct7d;
    return worst;
}

static HICON make_status_icon(void)
{
    double w = worst_pct();
    if (w < 0)  return make_icon(0x8C8C8C, 100); /* gray: no data */
    if (w < 50) return make_icon(0x28B45A, w);   /* green */
    if (w < 80) return make_icon(0xE6B400, w);   /* yellow */
    return make_icon(0xDC3228, w);               /* red */
}

static void fmt_window(wchar_t *out, size_t cap, int has, double pct, long long reset)
{
    wchar_t left[32];
    if (!has) { wfmt(out, cap, L"n/a"); return; }
    fmt_left(reset, left, ARRAYSIZE(left));
    wfmt(out, cap, L"%d%% · resets in %ls", (int)(pct + 0.5), left);
}

/* Windows limits the tray tooltip to 127 characters. */
static void build_tip(wchar_t *tip, size_t cap)
{
    wchar_t a[64], b[64];
    if (!g_have_data) {
        if (g_error[0]) wfmt(tip, cap, L"Claude usage\n%ls", g_error);
        else            wfmt(tip, cap, L"Claude usage: loading…");
        return;
    }
    fmt_window(a, ARRAYSIZE(a), g_usage.has5h, g_usage.pct5h, g_usage.reset5h);
    fmt_window(b, ARRAYSIZE(b), g_usage.has7d, g_usage.pct7d, g_usage.reset7d);
    wfmt(tip, cap, L"5-hour\t%ls\nWeekly\t%ls\nModel\t%ls\nVersion\t%ls%ls%ls",
         a, b, g_usage.model, g_usage.version,
         g_error[0] ? L"\n(!) " : L"", g_error[0] ? g_error : L"");
}

static void tray_update(void)
{
    HICON old = g_nid.hIcon;
    build_tip(g_nid.szTip, ARRAYSIZE(g_nid.szTip));
    g_nid.hIcon = make_status_icon();
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
    if (old) DestroyIcon(old);
}

static void tray_add(void)
{
    g_nid.cbSize = sizeof g_nid;
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_TRAY;
    if (!g_nid.hIcon) g_nid.hIcon = make_status_icon();
    build_tip(g_nid.szTip, ARRAYSIZE(g_nid.szTip));
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

/* ----------------------------------------------------------------- fetch */

static DWORD WINAPI fetch_thread(LPVOID arg)
{
    Usage *u = calloc(1, sizeof *u);
    (void)arg;
    if (u) do_fetch(u);
    if (!PostMessageW(g_hwnd, WM_FETCH_DONE, 0, (LPARAM)u)) free(u);
    return 0;
}

static void start_fetch(void)
{
    HANDLE t;
    if (g_fetching) return;
    g_fetching = 1;
    t = CreateThread(NULL, 0, fetch_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else g_fetching = 0;
}

static void fetch_done(Usage *u)
{
    g_fetching = 0;
    if (!u) { wfmt(g_error, ARRAYSIZE(g_error), L"Out of memory."); tray_update(); return; }
    if (u->ok) {
        g_usage = *u;
        g_have_data = 1;
        g_error[0] = 0;
    } else {
        wfmt(g_error, ARRAYSIZE(g_error), L"%ls", u->error);
        /* model and version are local, so keep them fresh even on error */
        if (g_have_data) {
            wfmt(g_usage.model, ARRAYSIZE(g_usage.model), L"%ls", u->model);
            wfmt(g_usage.version, ARRAYSIZE(g_usage.version), L"%ls", u->version);
        }
    }
    free(u);
    tray_update();
}

static void restart_poll_timer(void)
{
    SetTimer(g_hwnd, TIMER_POLL, (UINT)g_interval * 60000u, NULL);
}

/* ------------------------------------------------------------------ menu */

/* AppendMenu, but "&" in the text is shown and not used as a shortcut-key mark. */
static void append_text(HMENU m, UINT flags, UINT_PTR id, const wchar_t *text)
{
    wchar_t b[MAX_PATH * 2];
    size_t n = 0;
    for (; *text && n + 2 < ARRAYSIZE(b); text++) {
        if (*text == L'&') b[n++] = L'&';
        b[n++] = *text;
    }
    b[n] = 0;
    AppendMenuW(m, flags, id, b);
}

static ProjectList *g_projects;    /* what the menu shows; NULL = nothing loaded */
static HMENU        g_recent_menu; /* "Recent sessions" submenu while the menu is open */
static int          g_scanning;
static wchar_t      g_filter[64];  /* search text typed while "Recent sessions" is open */

static DWORD WINAPI scan_thread(LPVOID arg)
{
    ProjectList *list = calloc(1, sizeof *list);
    (void)arg;
    if (list) load_projects(list);
    if (!PostMessageW(g_hwnd, WM_SCAN_DONE, 0, (LPARAM)list)) free(list);
    return 0;
}

static void start_scan(void)
{
    HANDLE t;
    if (g_scanning) return;
    g_scanning = 1;
    t = CreateThread(NULL, 0, scan_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
    else PostMessageW(g_hwnd, WM_SCAN_DONE, 0, 0);
}

static int contains(const wchar_t *text, const wchar_t *part)
{
    return !*part || FindStringOrdinal(FIND_FROMSTART, text, -1, part, -1, TRUE) >= 0;
}

/* The search text is in the project name or in a chat title. */
static int project_matches(const Project *p)
{
    int k;
    if (contains(project_label(p->cwd), g_filter)) return 1;
    for (k = 0; k < p->count; k++) if (contains(p->sessions[k].title, g_filter)) return 1;
    return 0;
}

#define SEARCH_ROWS 2 /* search row and separator */

/* Returns the number of projects added. */
static int fill_sessions_menu(HMENU m)
{
    wchar_t search[ARRAYSIZE(g_filter) + 16];
    int i, k, shown = 0;

    /* A menu cannot hold an edit box, so this row shows the keys that menu_key_hook catches. */
    wfmt(search, ARRAYSIZE(search), g_filter[0] ? L"Search: %ls|" : L"Type to search…", g_filter);
    append_text(m, MF_STRING | MF_GRAYED, 0, search);
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    if (g_scanning) {
        AppendMenuW(m, MF_STRING | MF_GRAYED, 0, L"Loading sessions…");
        return 0;
    }
    for (i = 0; g_projects && i < g_projects->count; i++) {
        const Project *p = &g_projects->items[i];
        UINT_PTR id = ID_SESSION_FIRST + (UINT_PTR)i * SESSION_SLOTS;
        HMENU sub;
        if (!project_matches(p)) continue;
        sub = CreatePopupMenu();
        AppendMenuW(sub, MF_STRING, id + SLOT_OPEN_FOLDER, L"Open Folder");
        AppendMenuW(sub, MF_STRING, id + SLOT_NEW_CHAT, L"New chat");
        AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
        for (k = 0; k < p->count; k++) append_text(sub, MF_STRING, id + (UINT_PTR)k, p->sessions[k].title);
        append_text(m, MF_POPUP, (UINT_PTR)sub, project_label(p->cwd));
        shown++;
    }
    if (!shown) AppendMenuW(m, MF_STRING | MF_GRAYED, 0, g_filter[0] ? L"No matches" : L"No recent sessions");
    return shown;
}

/* Window of the "Recent sessions" submenu, or NULL if it is not on screen. */
static HWND recent_menu_window(void)
{
    HWND w = NULL;
    while (g_recent_menu && (w = FindWindowExW(NULL, w, L"#32768", NULL)) != NULL) {
        if (GetWindowThreadProcessId(w, NULL) == GetCurrentThreadId() && IsWindowVisible(w) &&
            (HMENU)SendMessageW(w, MN_GETHMENU, 0, 0) == g_recent_menu) return w;
    }
    return NULL;
}

/* Fills the submenu again. It can be on screen. */
static void rebuild_recent_menu(void)
{
    HWND w = recent_menu_window();
    int shown;
    if (w) {
        SendMessageW(w, MN_CLOSEHIERARCHY, 0, 0); /* DeleteMenu destroys the project submenus */
        SendMessageW(w, MN_SELECTITEM, (WPARAM)-1, 0);
    }
    while (DeleteMenu(g_recent_menu, 0, MF_BYPOSITION)) ;
    shown = fill_sessions_menu(g_recent_menu);
    if (!w) return;
    /* Windows does not resize an open menu by itself. */
    SendMessageW(w, MN_SIZEWINDOW, 0, 0);
    InvalidateRect(w, NULL, TRUE);
    if (g_filter[0] && shown) SendMessageW(w, MN_SELECTITEM, SEARCH_ROWS, 0); /* Enter opens the first match */
}

/* Runs on the UI thread, also while the menu is open. */
static void scan_done(ProjectList *list)
{
    g_scanning = 0;
    free(g_projects);
    g_projects = list;
    if (g_recent_menu) rebuild_recent_menu();
}

/* Sees every message of the open menu. Typed text goes to the search row. */
static LRESULT CALLBACK menu_key_hook(int code, WPARAM wp, LPARAM lp)
{
    const MSG *msg = (const MSG *)lp;
    size_t n = wcslen(g_filter);
    if (code == MSGF_MENU && (msg->message == WM_CHAR || (msg->message == WM_KEYDOWN && msg->wParam == VK_ESCAPE)) &&
        recent_menu_window()) {
        wchar_t c = (wchar_t)msg->wParam;
        if (msg->message == WM_KEYDOWN) { /* Esc clears the search first, then closes the menu */
            if (!n) return CallNextHookEx(NULL, code, wp, lp);
            g_filter[0] = 0;
        } else if (c == L'\b' && n) {
            g_filter[n - 1] = 0;
        } else if (c >= L' ' && c != 0x7F && n + 1 < ARRAYSIZE(g_filter) && (n || c != L' ')) {
            g_filter[n] = c;
            g_filter[n + 1] = 0;
        } else {
            return 1;
        }
        rebuild_recent_menu();
        return 1;
    }
    return CallNextHookEx(NULL, code, wp, lp);
}

static void open_session(int index)
{
    const Project *p = &g_projects->items[index / SESSION_SLOTS];
    int slot = index % SESSION_SLOTS;
    if (slot == SLOT_OPEN_FOLDER) {
        if ((INT_PTR)ShellExecuteW(NULL, L"explore", p->cwd, NULL, NULL, SW_SHOWNORMAL) <= 32)
            MessageBoxW(NULL, L"Could not open the folder.", APP_NAME, MB_ICONWARNING);
        return;
    }
    if (!launch_claude(p->cwd, slot < MAX_SESSIONS ? p->sessions[slot].id : NULL))
        MessageBoxW(NULL, L"Could not start Claude Code.", APP_NAME, MB_ICONWARNING);
}

static void show_menu(void)
{
    HMENU m = CreatePopupMenu();
    POINT pt;
    HHOOK hook;

    g_filter[0] = 0;
    g_recent_menu = CreatePopupMenu();
    start_scan();
    fill_sessions_menu(g_recent_menu); /* shows "Loading sessions…" until the scan is done */

    AppendMenuW(m, MF_POPUP, (UINT_PTR)g_recent_menu, L"Recent sessions");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING | (g_fetching ? MF_GRAYED : 0), ID_REFRESH, L"Refresh now");
    AppendMenuW(m, MF_STRING, ID_SETTINGS, L"Settings…");
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    hook = SetWindowsHookExW(WH_MSGFILTER, menu_key_hook, NULL, GetCurrentThreadId());
    TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_hwnd, NULL);
    if (hook) UnhookWindowsHookEx(hook);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    g_recent_menu = NULL;
    DestroyMenu(m);
}

/* -------------------------------------------------------------- settings */

static int g_dpi = 96;
#define S(x) MulDiv((x), g_dpi, 96)

/* Start with Windows: HKCU\...\Run\ClaudeUsageTray = "<path to this exe>" */
static int startup_enabled(void)
{
    return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, RUN_VALUE, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
}

static int startup_set(int enable)
{
    HKEY key;
    LONG rc;
    if (enable) {
        wchar_t exe[MAX_PATH], val[MAX_PATH + 2];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return 0;
        wfmt(val, ARRAYSIZE(val), L"\"%ls\"", exe);
        rc = RegCreateKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL);
        if (rc != ERROR_SUCCESS) return 0;
        rc = RegSetValueExW(key, RUN_VALUE, 0, REG_SZ, (const BYTE *)val,
                            (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
        RegCloseKey(key);
        return rc == ERROR_SUCCESS;
    }
    rc = RegOpenKeyExW(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_SET_VALUE, &key);
    if (rc == ERROR_FILE_NOT_FOUND) return 1;
    if (rc != ERROR_SUCCESS) return 0;
    rc = RegDeleteValueW(key, RUN_VALUE);
    RegCloseKey(key);
    return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
}

static BOOL CALLBACK set_font_cb(HWND child, LPARAM font)
{
    SendMessageW(child, WM_SETFONT, (WPARAM)font, TRUE);
    return TRUE;
}

static LRESULT CALLBACK settings_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        wchar_t cur[16];
        HWND ed;
        wfmt(cur, ARRAYSIZE(cur), L"%d", g_interval);
        CreateWindowExW(0, L"STATIC", L"Refresh every (minutes):", WS_CHILD | WS_VISIBLE,
                        S(16), S(22), S(170), S(20), h, NULL, NULL, NULL);
        ed = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", cur,
                             WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
                             S(190), S(18), S(80), S(24), h, (HMENU)(INT_PTR)IDC_INTERVAL, NULL, NULL);
        SendMessageW(ed, EM_SETLIMITTEXT, 4, 0);
        CreateWindowExW(0, L"STATIC", L"Allowed: 1 to 1440. Default: 15.", WS_CHILD | WS_VISIBLE,
                        S(16), S(50), S(254), S(20), h, NULL, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", L"Start with Windows",
                        WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                        S(16), S(80), S(254), S(22), h, (HMENU)(INT_PTR)IDC_STARTUP, NULL, NULL);
        CheckDlgButton(h, IDC_STARTUP, startup_enabled() ? BST_CHECKED : BST_UNCHECKED);
        CreateWindowExW(0, L"BUTTON", L"Save", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                        S(110), S(118), S(78), S(28), h, (HMENU)(INT_PTR)IDOK, NULL, NULL);
        CreateWindowExW(0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                        S(194), S(118), S(78), S(28), h, (HMENU)(INT_PTR)IDCANCEL, NULL, NULL);
        EnumChildWindows(h, set_font_cb, (LPARAM)g_font);
        SetFocus(ed);
        SendMessageW(ed, EM_SETSEL, 0, -1);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            BOOL ok = FALSE;
            UINT v = GetDlgItemInt(h, IDC_INTERVAL, &ok, FALSE);
            if (!ok || v < MIN_INTERVAL || v > MAX_INTERVAL) {
                MessageBoxW(h, L"Enter a number from 1 to 1440.", APP_NAME, MB_ICONWARNING);
                SetFocus(GetDlgItem(h, IDC_INTERVAL));
                return 0;
            }
            g_interval = (int)v;
            config_save();
            restart_poll_timer();
            if (!startup_set(IsDlgButtonChecked(h, IDC_STARTUP) == BST_CHECKED)) {
                MessageBoxW(h, L"Could not change the \"Start with Windows\" setting.", APP_NAME, MB_ICONWARNING);
                return 0;
            }
            DestroyWindow(h);
        } else if (LOWORD(wp) == IDCANCEL) {
            DestroyWindow(h);
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        g_settings = NULL;
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

static void open_settings(void)
{
    RECT rc, wa;
    DWORD style = WS_CAPTION | WS_SYSMENU, exstyle = WS_EX_TOPMOST;
    int w, hgt;
    if (g_settings) { SetForegroundWindow(g_settings); return; }
    SetRect(&rc, 0, 0, S(288), S(162));
    AdjustWindowRectEx(&rc, style, FALSE, exstyle);
    w = rc.right - rc.left; hgt = rc.bottom - rc.top;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    g_settings = CreateWindowExW(exstyle, L"ClaudeUsageTraySettings", APP_NAME L" - Settings", style,
                                 wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - hgt) / 2,
                                 w, hgt, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (g_settings) {
        ShowWindow(g_settings, SW_SHOW);
        SetForegroundWindow(g_settings);
    }
}

/* ---------------------------------------------------------- main window */

static LRESULT CALLBACK main_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_taskbar_created && g_taskbar_created) { /* Explorer restarted */
        tray_add();
        return 0;
    }
    switch (msg) {
    case WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_LBUTTONUP) show_menu();
        return 0;
    case WM_TIMER:
        if (wp == TIMER_POLL) start_fetch();
        else if (wp == TIMER_TICK) tray_update();
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_REFRESH:  start_fetch(); break;
        case ID_SETTINGS: open_settings(); break;
        case ID_EXIT:     DestroyWindow(h); break;
        default:
            if (g_projects && LOWORD(wp) >= ID_SESSION_FIRST &&
                LOWORD(wp) < ID_SESSION_FIRST + g_projects->count * SESSION_SLOTS)
                open_session(LOWORD(wp) - ID_SESSION_FIRST);
        }
        return 0;
    case WM_FETCH_DONE:
        fetch_done((Usage *)lp);
        return 0;
    case WM_SCAN_DONE:
        scan_done((ProjectList *)lp);
        return 0;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        if (g_nid.hIcon) DestroyIcon(g_nid.hIcon);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
    WNDCLASSEXW wc;
    NONCLIENTMETRICSW ncm;
    HANDLE mutex;
    HDC dc;
    MSG m;
    (void)prev; (void)cmdline; (void)show;

    mutex = CreateMutexW(NULL, TRUE, L"Local\\ClaudeUsageTray.SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(NULL, L"Claude Usage Tray is already running.\nLook in the system tray.", APP_NAME, MB_ICONINFORMATION);
        return 0;
    }

    dc = GetDC(NULL);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(NULL, dc);
    ZeroMemory(&ncm, sizeof ncm);
    ncm.cbSize = sizeof ncm;
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof ncm, &ncm, 0))
        g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    if (!g_font) g_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);

    config_init();
    config_load();

    ZeroMemory(&wc, sizeof wc);
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = main_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"ClaudeUsageTrayMain";
    RegisterClassExW(&wc);

    wc.lpfnWndProc = settings_proc;
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                 GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                   GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ClaudeUsageTraySettings";
    RegisterClassExW(&wc);

    /* Hidden top-level window (not message-only, so it gets TaskbarCreated). */
    g_hwnd = CreateWindowExW(0, L"ClaudeUsageTrayMain", APP_NAME, 0, 0, 0, 0, 0, NULL, NULL, inst, NULL);
    if (!g_hwnd) return 1;
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    tray_add();
    start_fetch();
    start_scan(); /* the first scan is the slow one; do it now, not at the first click */
    restart_poll_timer();
    SetTimer(g_hwnd, TIMER_TICK, TICK_MS, NULL);

    while (GetMessageW(&m, NULL, 0, 0) > 0) {
        if (g_settings && IsDialogMessageW(g_settings, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (mutex) CloseHandle(mutex);
    return 0;
}

#else /* CLI_TEST: console build that runs one fetch and prints the result (never the token).
       * With the argument "sessions" it checks and prints the recent sessions instead. */

static int test_sessions(void)
{
    static ProjectList list;
    wchar_t id[64];
    int i, k;
    assert(session_id(L"12ab-34CD.jsonl", id, 64) && wcscmp(id, L"12ab-34CD") == 0);
    assert(!session_id(L"agent-12.jsonl", id, 64) && !session_id(L"1 & calc.jsonl", id, 64));
    assert(wcscmp(project_label(L"D:\\Dev\\Youtube\\Vocab"), L"Youtube\\Vocab") == 0);
    assert(wcscmp(project_label(L"D:\\Dev"), L"D:\\Dev") == 0 && wcscmp(project_label(L"D:\\"), L"D:\\") == 0);
    assert(cwd_matches_dir(L"D:\\My Apps\\a_b", L"D--My-Apps-a-b") && !cwd_matches_dir(L"D:\\Dev", L"D--Dev-Hey"));
    wt_folder(L"D:\\", id, 64);
    assert(wcscmp(id, L"D:\\.") == 0);
    wt_folder(L"D:\\a;b", id, 64);
    assert(wcscmp(id, L"D:\\a\\;b") == 0);
    _setmode(_fileno(stdout), _O_U8TEXT);
    for (i = 0; i < 2; i++) { /* the second scan must be fast */
        ULONGLONG t = GetTickCount64();
        load_projects(&list);
        wprintf(L"scan %d: %d ms\n", i + 1, (int)(GetTickCount64() - t));
    }
    for (i = 0; i < list.count; i++) {
        const Project *p = &list.items[i];
        wprintf(L"%ls  [%ls]\n", project_label(p->cwd), p->cwd);
        for (k = 0; k < p->count; k++)
            wprintf(L"    %ls  (%ls)\n", p->sessions[k].title, p->sessions[k].id);
    }
    return 0;
}

int main(int argc, char **argv)
{
    Usage u;
    wchar_t a[32], b[32];
    if (argc > 1 && strcmp(argv[1], "sessions") == 0) return test_sessions();
    ZeroMemory(&u, sizeof u);
    do_fetch(&u);
    fmt_left(u.reset5h, a, ARRAYSIZE(a));
    fmt_left(u.reset7d, b, ARRAYSIZE(b));
    wprintf(L"ok=%d\n5h: has=%d pct=%.1f reset_in=%ls\n7d: has=%d pct=%.1f reset_in=%ls\nmodel=%ls\nversion=%ls\nerror=%ls\n",
            u.ok, u.has5h, u.pct5h, a, u.has7d, u.pct7d, b, u.model, u.version, u.error);
    return u.ok ? 0 : 1;
}

#endif
