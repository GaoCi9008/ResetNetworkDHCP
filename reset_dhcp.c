/* ============================================================================
 * ResetNetworkDHCP - 网卡 DHCP 重置 / 静态 IP 备份恢复工具（C 重写版）
 *
 * 功能：
 *   - 一键把网卡重置为 DHCP（IPv4 地址/DNS、IPv6 DNS、IPv6 自动配置）
 *   - 重置前自动备份静态 IP 配置到 exe 同目录 ip_backup.json
 *   - 一键恢复备份的静态 IP
 *   - 联动校园网认证脚本（login.py）：拿到有效 IP 后自动用 pythonw 后台启动，
 *     并展示登录状态与最近日志（5 秒），恢复静态 IP 时自动停止
 *   - 交互菜单 + 命令行参数
 *
 * 编译（MinGW-w64，x64）：
 *   windres manifest.rc -O coff -o manifest.o
 *   gcc -O2 -s -municode -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0601 \
 *       reset_dhcp.c manifest.o -o ResetNetworkDHCP.exe -liphlpapi -ladvapi32
 *
 * License: MIT
 * ==========================================================================*/

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <wchar.h>
#include <ctype.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>

#define APP_TITLE L"网卡 DHCP 重置 / 静态 IP 恢复工具"
#define CONFIG_FILE "config.json"
#define BACKUP_FILE "ip_backup.json"
#define LOGIN_PID_FILE "campus_login.pid"
#define WATCH_PID_FILE "campus_watch.pid"
#define MAX_DNS 8

static char g_appdir[MAX_PATH + 1];

/* ============================ 基础工具 ============================ */

static char *xmalloc(size_t n) {
    char *p = (char *)malloc(n ? n : 1);
    if (!p) { fprintf(stderr, "内存分配失败\n"); exit(1); }
    return p;
}

static char *xstrdup(const char *s) {
    char *p = xmalloc(strlen(s) + 1);
    strcpy(p, s);
    return p;
}

/* UTF-16 -> UTF-8（新分配） */
static char *w2u(const wchar_t *w) {
    if (!w) return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *u = xmalloc(n);
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, n, NULL, NULL);
    return u;
}

/* UTF-8 -> UTF-16（新分配） */
static wchar_t *u2w(const char *u) {
    if (!u) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, u, -1, NULL, 0);
    wchar_t *w = (wchar_t *)xmalloc(n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, u, -1, w, n);
    return w;
}

/* 本地代码页（GBK） -> UTF-8（新分配） */
static char *ansi2u(const char *a) {
    if (!a) return NULL;
    int n = MultiByteToWideChar(CP_ACP, 0, a, -1, NULL, 0);
    wchar_t *w = (wchar_t *)xmalloc(n * sizeof(wchar_t));
    MultiByteToWideChar(CP_ACP, 0, a, -1, w, n);
    char *u = w2u(w);
    free(w);
    return u;
}

/* 校验字节流是否为合法 UTF-8 */
static int is_valid_utf8(const char *s, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        int extra;
        unsigned cp;
        if ((c & 0xE0) == 0xC0) { extra = 1; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { extra = 2; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { extra = 3; cp = c & 0x07; }
        else return 0;
        if (i + (size_t)extra >= len) return 0;
        for (int k = 1; k <= extra; k++) {
            unsigned char cc = (unsigned char)s[i + k];
            if ((cc & 0xC0) != 0x80) return 0;
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (extra == 1 && cp < 0x80) return 0;
        if (extra == 2 && cp < 0x800) return 0;
        if (extra == 3 && cp < 0x10000) return 0;
        i += (size_t)extra + 1;
    }
    return 1;
}

/* 智能解码子进程输出：已是 UTF-8 直接使用，否则按本地代码页转换 */
static char *decode_output(const char *raw, size_t len) {
    if (is_valid_utf8(raw, len)) {
        char *r = xmalloc(len + 1);
        memcpy(r, raw, len);
        r[len] = 0;
        return r;
    }
    return ansi2u(raw);
}

static int ci_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    return _stricmp(a, b) == 0;
}

static const char *ci_substr(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return NULL;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
            i++;
        if (i == nlen) return p;
    }
    return NULL;
}

/* ---------- 动态字符串 ---------- */
typedef struct { char *d; size_t len, cap; } Str;

static void str_init(Str *s) { s->cap = 256; s->len = 0; s->d = xmalloc(s->cap); s->d[0] = 0; }
static void str_free(Str *s) { free(s->d); s->d = NULL; s->len = s->cap = 0; }

static void str_grow(Str *s, size_t need) {
    if (s->len + need + 1 <= s->cap) return;
    while (s->cap < s->len + need + 1) s->cap *= 2;
    s->d = (char *)realloc(s->d, s->cap);
    if (!s->d) exit(1);
}

static void str_catn(Str *s, const char *p, size_t n) {
    str_grow(s, n);
    memcpy(s->d + s->len, p, n);
    s->len += n;
    s->d[s->len] = 0;
}

static void str_cat(Str *s, const char *p) { str_catn(s, p, strlen(p)); }

static void str_printf(Str *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n < 0) { va_end(ap2); return; }
    str_grow(s, (size_t)n);
    vsnprintf(s->d + s->len, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    s->len += (size_t)n;
}

/* ---------- 文件读写 ---------- */
static char *read_file(const char *path, size_t *out_len) {
    wchar_t *wp = u2w(path);
    FILE *f = _wfopen(wp, L"rb");
    free(wp);
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = xmalloc((size_t)sz + 1);
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = 0;
    if (out_len) *out_len = got;
    return buf;
}

static int write_file(const char *path, const char *data, size_t len) {
    wchar_t *wp = u2w(path);
    FILE *f = _wfopen(wp, L"wb");
    free(wp);
    if (!f) return 0;
    size_t n = fwrite(data, 1, len, f);
    fclose(f);
    return n == len;
}

static size_t file_size_of(const char *path) {
    wchar_t *wp = u2w(path);
    FILE *f = _wfopen(wp, L"rb");
    free(wp);
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    return sz < 0 ? 0 : (size_t)sz;
}

static void sleep_ms(DWORD ms) { Sleep(ms); }

/* 当前时间字符串（本地） */
static void now_str(char *buf, size_t n) {
    time_t t = time(NULL);
    struct tm *tm_ = localtime(&t);
    if (tm_) strftime(buf, n, "%Y-%m-%d %H:%M:%S", tm_);
    else _snprintf(buf, n, "%s", "未知时间");
}

/* ============================ JSON ============================ */

typedef struct JVal JVal;
struct JVal {
    int type;                 /* 'n' null 'b' bool 'd' num 's' str 'a' arr 'o' obj */
    int boolv;
    double numv;
    char *strv;
    JVal **items;             /* 数组元素或对象值 */
    char **keys;              /* 对象键 */
    int count;
};

static JVal *jv_new(int type) {
    JVal *v = (JVal *)calloc(1, sizeof(JVal));
    v->type = type;
    return v;
}

static void jv_free(JVal *v) {
    if (!v) return;
    if (v->type == 's') free(v->strv);
    if (v->type == 'a' || v->type == 'o') {
        for (int i = 0; i < v->count; i++) {
            jv_free(v->items[i]);
            if (v->type == 'o') free(v->keys[i]);
        }
        free(v->items);
        free(v->keys);
    }
    free(v);
}

typedef struct { const char *p; int depth; } JP;

static void json_ws(JP *jp) {
    while (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\r' || *jp->p == '\n') jp->p++;
}

static JVal *json_parse_value(JP *jp);

static char *json_parse_string_raw(JP *jp) {
    if (*jp->p != '"') return NULL;
    jp->p++;
    Str s; str_init(&s);
    while (*jp->p && *jp->p != '"') {
        unsigned char c = (unsigned char)*jp->p;
        if (c == '\\') {
            jp->p++;
            char e = *jp->p;
            switch (e) {
                case '"': str_cat(&s, "\""); break;
                case '\\': str_cat(&s, "\\"); break;
                case '/': str_cat(&s, "/"); break;
                case 'b': str_cat(&s, "\b"); break;
                case 'f': str_cat(&s, "\f"); break;
                case 'n': str_cat(&s, "\n"); break;
                case 'r': str_cat(&s, "\r"); break;
                case 't': str_cat(&s, "\t"); break;
                case 'u': {
                    if (jp->p[1] && jp->p[2] && jp->p[3] && jp->p[4]) {
                        unsigned cp = 0;
                        for (int k = 1; k <= 4; k++) {
                            char h = jp->p[k];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        }
                        char ub[8]; int un = 0;
                        if (cp < 0x80) ub[un++] = (char)cp;
                        else if (cp < 0x800) {
                            ub[un++] = (char)(0xC0 | (cp >> 6));
                            ub[un++] = (char)(0x80 | (cp & 0x3F));
                        } else {
                            ub[un++] = (char)(0xE0 | (cp >> 12));
                            ub[un++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                            ub[un++] = (char)(0x80 | (cp & 0x3F));
                        }
                        str_catn(&s, ub, (size_t)un);
                        jp->p += 4;
                    }
                    break;
                }
                default: { char tmp[2] = { e, 0 }; str_cat(&s, tmp); break; }
            }
            jp->p++;
        } else {
            str_catn(&s, jp->p, 1);
            jp->p++;
        }
    }
    if (*jp->p == '"') jp->p++;
    char *r = xstrdup(s.d);
    str_free(&s);
    return r;
}

static JVal *json_parse_value(JP *jp) {
    if (jp->depth > 40) return NULL;
    jp->depth++;
    json_ws(jp);
    JVal *v = NULL;
    if (*jp->p == '{') {
        jp->p++;
        v = jv_new('o');
        json_ws(jp);
        if (*jp->p == '}') {
            jp->p++;
        } else {
            for (;;) {
                json_ws(jp);
                if (*jp->p != '"') { jv_free(v); v = NULL; break; }
                char *key = json_parse_string_raw(jp);
                if (!key) { jv_free(v); v = NULL; break; }
                json_ws(jp);
                if (*jp->p != ':') { free(key); jv_free(v); v = NULL; break; }
                jp->p++;
                JVal *item = json_parse_value(jp);
                if (!item) { free(key); jv_free(v); v = NULL; break; }
                v->count++;
                v->items = (JVal **)realloc(v->items, v->count * sizeof(JVal *));
                v->keys = (char **)realloc(v->keys, v->count * sizeof(char *));
                v->items[v->count - 1] = item;
                v->keys[v->count - 1] = key;
                json_ws(jp);
                if (*jp->p == ',') { jp->p++; continue; }
                if (*jp->p == '}') { jp->p++; break; }
                jv_free(v); v = NULL; break;
            }
        }
    } else if (*jp->p == '[') {
        jp->p++;
        v = jv_new('a');
        json_ws(jp);
        if (*jp->p == ']') {
            jp->p++;
        } else {
            for (;;) {
                JVal *item = json_parse_value(jp);
                if (!item) { jv_free(v); v = NULL; break; }
                v->count++;
                v->items = (JVal **)realloc(v->items, v->count * sizeof(JVal *));
                v->items[v->count - 1] = item;
                json_ws(jp);
                if (*jp->p == ',') { jp->p++; continue; }
                if (*jp->p == ']') { jp->p++; break; }
                jv_free(v); v = NULL; break;
            }
        }
    } else if (*jp->p == '"') {
        char *s = json_parse_string_raw(jp);
        if (!s) { v = NULL; }
        else { v = jv_new('s'); v->strv = s; }
    } else if (*jp->p == 't' && strncmp(jp->p, "true", 4) == 0) {
        jp->p += 4; v = jv_new('b'); v->boolv = 1;
    } else if (*jp->p == 'f' && strncmp(jp->p, "false", 5) == 0) {
        jp->p += 5; v = jv_new('b'); v->boolv = 0;
    } else if (*jp->p == 'n' && strncmp(jp->p, "null", 4) == 0) {
        jp->p += 4; v = jv_new('n');
    } else if ((*jp->p >= '0' && *jp->p <= '9') || *jp->p == '-' || *jp->p == '+') {
        char *end = NULL;
        double d = strtod(jp->p, &end);
        if (end && end != jp->p) {
            jp->p = end;
            v = jv_new('d');
            v->numv = d;
        }
    }
    jp->depth--;
    return v;
}

static JVal *json_parse(const char *text) {
    if (!text) return NULL;
    while (*text == ' ' || *text == '\t' || *text == '\r' || *text == '\n') text++;
    /* 跳过 UTF-8 BOM */
    if ((unsigned char)text[0] == 0xEF && (unsigned char)text[1] == 0xBB &&
        (unsigned char)text[2] == 0xBF)
        text += 3;
    JP jp = { text, 0 };
    JVal *v = json_parse_value(&jp);
    return v;
}

static JVal *jv_get(JVal *obj, const char *key) {
    if (!obj || obj->type != 'o') return NULL;
    for (int i = 0; i < obj->count; i++)
        if (strcmp(obj->keys[i], key) == 0) return obj->items[i];
    return NULL;
}

static JVal *jv_at(JVal *arr, int i) {
    if (!arr || arr->type != 'a' || i < 0 || i >= arr->count) return NULL;
    return arr->items[i];
}

static const char *jv_str(JVal *v) { return (v && v->type == 's') ? v->strv : NULL; }
static double jv_num(JVal *v) { return (v && v->type == 'd') ? v->numv : 0.0; }
static int jv_bool(JVal *v) { return (v && v->type == 'b') ? v->boolv : 0; }

/* JSON 字符串转义输出 */
static void js_escape(Str *out, const char *s) {
    str_cat(out, "\"");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"': str_cat(out, "\\\""); break;
            case '\\': str_cat(out, "\\\\"); break;
            case '\n': str_cat(out, "\\n"); break;
            case '\r': str_cat(out, "\\r"); break;
            case '\t': str_cat(out, "\\t"); break;
            default:
                if (*p < 0x20) str_printf(out, "\\u%04x", *p);
                else str_catn(out, (const char *)p, 1);
        }
    }
    str_cat(out, "\"");
}

/* ============================ 配置 ============================ */

typedef struct {
    int enabled;
    char pythonw[520];
    char script[1040];
    int wait_ip_seconds;
    int watch_minutes;
} CampusCfg;

static void load_config(CampusCfg *c) {
    memset(c, 0, sizeof(*c));
    strcpy(c->pythonw, "pythonw");
    c->wait_ip_seconds = 15;
    c->watch_minutes = 10;

    char path[MAX_PATH + 32];
    _snprintf(path, sizeof(path), "%s\\%s", g_appdir, CONFIG_FILE);
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return;
    JVal *root = json_parse(text);
    free(text);
    if (!root) {
        printf("[警告] 配置文件无法解析，已忽略：%s\n", path);
        return;
    }
    JVal *cl = jv_get(root, "campus_login");
    if (cl && cl->type == 'o') {
        JVal *v;
        if ((v = jv_get(cl, "enabled"))) {
            if (v->type == 'b') c->enabled = v->boolv;
            else if (v->type == 's' && v->strv) {
                c->enabled = (ci_eq(v->strv, "true") || ci_eq(v->strv, "1") ||
                              ci_eq(v->strv, "yes") || ci_eq(v->strv, "on"));
            }
        }
        if ((v = jv_get(cl, "pythonw")) && jv_str(v)) {
            _snprintf(c->pythonw, sizeof(c->pythonw), "%s", jv_str(v));
        }
        if ((v = jv_get(cl, "script")) && jv_str(v)) {
            _snprintf(c->script, sizeof(c->script), "%s", jv_str(v));
        }
        if ((v = jv_get(cl, "wait_ip_seconds")) && v->type == 'd')
            c->wait_ip_seconds = (int)v->numv;
        if ((v = jv_get(cl, "watch_minutes")) && v->type == 'd')
            c->watch_minutes = (int)v->numv;
    }
    jv_free(root);
    if (c->wait_ip_seconds < 0) c->wait_ip_seconds = 15;
    if (c->watch_minutes < 0) c->watch_minutes = 10;
}

/* ============================ 进程操作 ============================ */

typedef LONG NTSTATUS;

typedef struct {
    PVOID Reserved1;
    PVOID PebBaseAddress;
    PVOID Reserved2[2];
    ULONG_PTR UniqueProcessId;
    PVOID Reserved3;
} PBI;

typedef NTSTATUS (NTAPI *fnNtQueryInformationProcess)(
    HANDLE, ULONG, PVOID, ULONG, PULONG);

/* 读取进程命令行（x64，通过 PEB），返回 UTF-8 */
static char *proc_cmdline_utf8(DWORD pid) {
#ifdef _WIN64
    HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (!h) return NULL;
    char *result = NULL;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    fnNtQueryInformationProcess NtQIP =
        (fnNtQueryInformationProcess)(void *)GetProcAddress(ntdll, "NtQueryInformationProcess");
    if (NtQIP) {
        PBI pbi; memset(&pbi, 0, sizeof(pbi));
        ULONG retlen = 0;
        if (NtQIP(h, 0, &pbi, sizeof(pbi), &retlen) >= 0 && pbi.PebBaseAddress) {
            ULONG_PTR peb = (ULONG_PTR)pbi.PebBaseAddress;
            ULONG_PTR params = 0;
            SIZE_T rd = 0;
            if (ReadProcessMemory(h, (LPCVOID)(peb + 0x20), &params, sizeof(params), &rd) &&
                params) {
                USHORT clen = 0;
                ULONG_PTR cbuf = 0;
                if (ReadProcessMemory(h, (LPCVOID)(params + 0x70), &clen, sizeof(clen), &rd) &&
                    ReadProcessMemory(h, (LPCVOID)(params + 0x78), &cbuf, sizeof(cbuf), &rd) &&
                    cbuf && clen < 32768) {
                    wchar_t *wc = (wchar_t *)xmalloc((size_t)clen + 2);
                    if (ReadProcessMemory(h, (LPCVOID)cbuf, wc, clen, &rd)) {
                        wc[clen / 2] = 0;
                        result = w2u(wc);
                    }
                    free(wc);
                }
            }
        }
    }
    CloseHandle(h);
    return result;
#else
    (void)pid;
    return NULL;
#endif
}

/* 查找 名称匹配 exe 且命令行包含子串 的进程 PID 列表 */
static int find_pids(const wchar_t *exe_name, const char *cmd_substr, DWORD *out, int max_out) {
    int found = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exe_name) != 0) continue;
            char *cmd = proc_cmdline_utf8(pe.th32ProcessID);
            if (cmd) {
                if (ci_substr(cmd, cmd_substr)) {
                    if (found < max_out) out[found] = pe.th32ProcessID;
                    found++;
                }
                free(cmd);
            } else {
                /* 读不到命令行时退回：只按 exe 名匹配（python 场景） */
                if (_wcsicmp(exe_name, L"python.exe") != 0 &&
                    _wcsicmp(exe_name, L"pythonw.exe") != 0) {
                    if (found < max_out) out[found] = pe.th32ProcessID;
                    found++;
                }
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

static int kill_pid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
    if (!h) return 0;
    int ok = TerminateProcess(h, 1);
    CloseHandle(h);
    return ok;
}

static int process_exists(DWORD pid, const wchar_t *exe_name) {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    int found = 0;
    PROCESSENTRY32W pe;
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID == pid && _wcsicmp(pe.szExeFile, exe_name) == 0) {
                found = 1;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

/* 隐藏启动进程，返回 1 成功；*pid 输出 */
static int spawn_hidden(const wchar_t *exe_full, const wchar_t *args, const wchar_t *cwd,
                        DWORD *pid, HANDLE *ph) {
    size_t n = wcslen(exe_full) + (args ? wcslen(args) : 0) + 8;
    wchar_t *cmd = (wchar_t *)xmalloc(n * sizeof(wchar_t));
    if (args && *args) _snwprintf(cmd, n, L"\"%s\" %s", exe_full, args);
    else _snwprintf(cmd, n, L"\"%s\"", exe_full);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    DWORD flags = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | DETACHED_PROCESS;
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, FALSE, flags, NULL, cwd, &si, &pi);
    free(cmd);
    if (!ok) return 0;
    if (pid) *pid = pi.dwProcessId;
    if (ph) *ph = pi.hProcess; else CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return 1;
}

/* 解析 pythonw 路径：绝对路径原样；否则从 PATH 搜索 */
static int resolve_pythonw(const char *cfg_pythonw, wchar_t *out, size_t out_n) {
    if (strchr(cfg_pythonw, '\\') || strchr(cfg_pythonw, '/')) {
        wchar_t *tw = u2w(cfg_pythonw);
        if (GetFileAttributesW(tw) == INVALID_FILE_ATTRIBUTES) { free(tw); return 0; }
        _snwprintf(out, out_n, L"%s", tw);
        free(tw);
        return 1;
    }
    wchar_t name[260];
    wchar_t *w = u2w(cfg_pythonw);
    _snwprintf(name, 260, L"%s", w);
    free(w);
    if (SearchPathW(NULL, name, L".exe", (DWORD)out_n, out, NULL) == 0) return 0;
    return 1;
}

/* ============================ 网卡枚举 ============================ */

typedef struct {
    char name[256];
    char desc[512];
    char guid[64];
    int up;
    int oper;
    int physical;
    int virtual_;
    int ip_dhcp;
    char ip[64];
    int prefix;
    char mask[32];
    char gateway[64];
    int dns_dhcp;
    char dns[MAX_DNS][64];
    int dns_count;
} Adapter;

typedef struct {
    Adapter *items;
    int count;
} AdapterList;

static void prefix_to_mask(int prefix, char *out) {
    if (prefix <= 0 || prefix > 32) { strcpy(out, ""); return; }
    unsigned m = prefix ? (0xFFFFFFFFu << (32 - prefix)) : 0;
    _snprintf(out, 32, "%u.%u.%u.%u", (m >> 24) & 0xFF, (m >> 16) & 0xFF,
              (m >> 8) & 0xFF, m & 0xFF);
}

static int mask_to_prefix(const char *mask) {
    unsigned a, b, c, d;
    if (sscanf(mask, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return -1;
    unsigned m = (a << 24) | (b << 16) | (c << 8) | d;
    int p = 0;
    while (p < 32 && (m & (1u << 31))) { m <<= 1; p++; }
    if (m != 0) return -1;
    return p;
}

static int is_valid_ip(const char *ip) {
    if (!ip || !*ip) return 0;
    if (strcmp(ip, "0.0.0.0") == 0) return 0;
    if (strncmp(ip, "169.254.", 8) == 0) return 0;
    if (strncmp(ip, "127.", 4) == 0) return 0;
    return 1;
}

/* 通过网卡类注册表判断是否物理网卡（NCF_PHYSICAL 0x4） */
typedef struct { char guid[64]; int physical; } PhysEntry;

static int load_physical_map(PhysEntry **out) {
    HKEY hk;
    const wchar_t *cls = L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4D36E972-E325-11CE-BFC1-08002BE10318}";
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, cls, 0, KEY_READ, &hk) != ERROR_SUCCESS)
        return 0;
    PhysEntry *list = NULL;
    int count = 0;
    wchar_t sub[64];
    DWORD idx = 0;
    while (RegEnumKeyExW(hk, idx++, sub, &(DWORD){sizeof(sub) / sizeof(wchar_t)},
                         NULL, NULL, NULL, NULL) == ERROR_SUCCESS) {
        HKEY hsub;
        if (RegOpenKeyExW(hk, sub, 0, KEY_READ, &hsub) == ERROR_SUCCESS) {
            wchar_t guidw[128] = {0};
            DWORD guid_sz = sizeof(guidw);
            DWORD chars = 0, char_sz = sizeof(chars);
            LONG r1 = RegQueryValueExW(hsub, L"NetCfgInstanceId", NULL, NULL,
                                       (LPBYTE)guidw, &guid_sz);
            LONG r2 = RegQueryValueExW(hsub, L"Characteristics", NULL, NULL,
                                       (LPBYTE)&chars, &char_sz);
            RegCloseKey(hsub);
            if (r1 == ERROR_SUCCESS && r2 == ERROR_SUCCESS && guidw[0]) {
                char *g = w2u(guidw);
                list = (PhysEntry *)realloc(list, (count + 1) * sizeof(PhysEntry));
                _snprintf(list[count].guid, sizeof(list[count].guid), "%s", g);
                list[count].physical = (chars & 0x4) ? 1 : 0;
                free(g);
                count++;
            }
        }
    }
    RegCloseKey(hk);
    *out = list;
    return count;
}

static int is_physical_guid(PhysEntry *map, int map_n, const char *guid) {
    for (int i = 0; i < map_n; i++)
        if (ci_eq(map[i].guid, guid)) return map[i].physical;
    return -1; /* 未知 */
}

/* 读注册表 IPv4 配置 */
static void read_ipv4_config(const char *guid, Adapter *a) {
    char key[512];
    _snprintf(key, sizeof(key),
              "SYSTEM\\CurrentControlSet\\Services\\Tcpip\\Parameters\\Interfaces\\%s", guid);
    wchar_t *keyw = u2w(key);
    HKEY hk;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, keyw, 0, KEY_READ, &hk) != ERROR_SUCCESS) {
        free(keyw);
        a->ip_dhcp = 1;
        a->dns_dhcp = 1;
        return;
    }
    free(keyw);

    DWORD dhcp = 1, sz = sizeof(dhcp);
    RegQueryValueExW(hk, L"EnableDHCP", NULL, NULL, (LPBYTE)&dhcp, &sz);
    a->ip_dhcp = dhcp ? 1 : 0;

    char mbuf[1024];
    DWORD msz;
    memset(mbuf, 0, sizeof(mbuf));
    msz = sizeof(mbuf);
    if (RegQueryValueExA(hk, "IPAddress", NULL, NULL, (LPBYTE)mbuf, &msz) == ERROR_SUCCESS && mbuf[0]) {
        _snprintf(a->ip, sizeof(a->ip), "%s", mbuf);
    }
    memset(mbuf, 0, sizeof(mbuf));
    msz = sizeof(mbuf);
    if (RegQueryValueExA(hk, "SubnetMask", NULL, NULL, (LPBYTE)mbuf, &msz) == ERROR_SUCCESS && mbuf[0]) {
        _snprintf(a->mask, sizeof(a->mask), "%s", mbuf);
    }
    memset(mbuf, 0, sizeof(mbuf));
    msz = sizeof(mbuf);
    if (RegQueryValueExA(hk, "DefaultGateway", NULL, NULL, (LPBYTE)mbuf, &msz) == ERROR_SUCCESS && mbuf[0]) {
        char *sp = strchr(mbuf, ' ');
        if (sp) *sp = 0;
        _snprintf(a->gateway, sizeof(a->gateway), "%s", mbuf);
    }
    memset(mbuf, 0, sizeof(mbuf));
    msz = sizeof(mbuf);
    if (RegQueryValueExA(hk, "NameServer", NULL, NULL, (LPBYTE)mbuf, &msz) == ERROR_SUCCESS && mbuf[0]) {
        for (char *tok = strtok(mbuf, ", "); tok && a->dns_count < MAX_DNS;
             tok = strtok(NULL, ", ")) {
            if (strchr(tok, '.') && strspn(tok, "0123456789.") == strlen(tok)) {
                _snprintf(a->dns[a->dns_count], 64, "%s", tok);
                a->dns_count++;
            }
        }
    }
    RegCloseKey(hk);
    a->dns_dhcp = (a->dns_count == 0) ? 1 : 0;

    int p = mask_to_prefix(a->mask);
    if (p >= 0) a->prefix = p;
    else if (a->ip[0]) prefix_to_mask(a->prefix, a->mask);
}

static void enum_adapters(AdapterList *list) {
    memset(list, 0, sizeof(*list));

    PhysEntry *pmap = NULL;
    int pmap_n = load_physical_map(&pmap);

    ULONG size = 0;
    GetAdaptersAddresses(AF_INET,
                         GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                         NULL, NULL, &size);
    PIP_ADAPTER_ADDRESSES aa = (PIP_ADAPTER_ADDRESSES)xmalloc(size);
    if (GetAdaptersAddresses(AF_INET,
                             GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                             NULL, aa, &size) != NO_ERROR) {
        free(pmap);
        free(aa);
        return;
    }

    for (PIP_ADAPTER_ADDRESSES p = aa; p; p = p->Next) {
        Adapter a;
        memset(&a, 0, sizeof(a));
        char *nm = w2u(p->FriendlyName);
        char *ds = w2u(p->Description);
        _snprintf(a.name, sizeof(a.name), "%s", nm ? nm : "");
        _snprintf(a.desc, sizeof(a.desc), "%s", ds ? ds : "");
        _snprintf(a.guid, sizeof(a.guid), "%s", p->AdapterName ? p->AdapterName : "");
        free(nm);
        free(ds);
        if (!a.name[0]) continue;
        if (p->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

        a.up = (p->OperStatus == IfOperStatusUp);
        a.oper = (int)p->OperStatus;

        int phys = is_physical_guid(pmap, pmap_n, a.guid);
        if (phys < 0) {
            /* 兜底：以太网 / WiFi 类型视为物理 */
            phys = (p->IfType == IF_TYPE_ETHERNET_CSMACD || p->IfType == IF_TYPE_IEEE80211) ? 1 : 0;
        }
        a.physical = phys;
        a.virtual_ = !phys;

        read_ipv4_config(a.guid, &a);

        /* 当前地址（含 DHCP 拿到的） */
        for (PIP_ADAPTER_UNICAST_ADDRESS u = p->FirstUnicastAddress; u; u = u->Next) {
            SOCKADDR_IN *sin = (SOCKADDR_IN *)u->Address.lpSockaddr;
            if (!sin || sin->sin_family != AF_INET) continue;
            unsigned char b[4];
            memcpy(b, &sin->sin_addr, 4);
            char cur[16];
            _snprintf(cur, sizeof(cur), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
            if (!a.ip[0] && is_valid_ip(cur)) {
                _snprintf(a.ip, sizeof(a.ip), "%s", cur);
                a.prefix = (int)u->OnLinkPrefixLength;
                if (!a.mask[0]) prefix_to_mask(a.prefix, a.mask);
            }
        }
        if (a.ip_dhcp && a.ip[0] && !a.mask[0])
            prefix_to_mask(a.prefix, a.mask);

        list->items = (Adapter *)realloc(list->items, (list->count + 1) * sizeof(Adapter));
        list->items[list->count++] = a;
    }
    free(pmap);
    free(aa);
}

static int is_usable(const Adapter *a) {
    /* 仅排除 NotPresent（不存在/已卸载），Disconnected 也可处理（如重置未连上的 WLAN） */
    return a->oper != IfOperStatusNotPresent;
}

/* 网卡是否有需要备份的静态配置 */
static int has_static_cfg(const Adapter *a) {
    return ((!a->ip_dhcp) && a->ip[0]) || ((!a->dns_dhcp) && a->dns_count > 0);
}

/* ============================ netsh ============================ */

static int run_netsh(const char *utf8_args, Str *out_utf8, int *exitcode) {
    Str wcmd;
    str_init(&wcmd);
    str_cat(&wcmd, "netsh ");
    str_cat(&wcmd, utf8_args);
    wchar_t *w = u2w(wcmd.d);
    str_free(&wcmd);

    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE ro = NULL, wo = NULL, re = NULL, we = NULL;
    CreatePipe(&ro, &wo, &sa, 0);
    CreatePipe(&re, &we, &sa, 0);

    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wo;
    si.hStdError = we;
    si.hStdInput = NULL;

    BOOL ok = CreateProcessW(NULL, w, NULL, NULL, TRUE, CREATE_NO_WINDOW,
                             NULL, NULL, &si, &pi);
    free(w);
    if (!ok) {
        CloseHandle(ro); CloseHandle(wo); CloseHandle(re); CloseHandle(we);
        if (out_utf8) str_cat(out_utf8, "无法启动 netsh");
        if (exitcode) *exitcode = -1;
        return 0;
    }
    CloseHandle(wo);
    CloseHandle(we);

    char raw[4096];
    DWORD got;
    Str rawout;
    str_init(&rawout);
    while (ReadFile(ro, raw, sizeof(raw), &got, NULL) && got > 0)
        str_catn(&rawout, raw, got);
    while (ReadFile(re, raw, sizeof(raw), &got, NULL) && got > 0)
        str_catn(&rawout, raw, got);
    CloseHandle(ro);
    CloseHandle(re);

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);

    if (out_utf8) {
        char *u = decode_output(rawout.d, rawout.len);
        if (u) str_cat(out_utf8, u), free(u);
    }
    str_free(&rawout);
    if (exitcode) *exitcode = (int)code;
    return code == 0;
}

/* 网卡重置为 DHCP */
static int configure_adapter(const Adapter *a, int dry_run) {
    int ok = 1;
    const char *cmds[4] = {0};
    Str s;
    str_init(&s);
    str_printf(&s, "interface ipv4 set address name=\"%s\" source=dhcp", a->name);
    cmds[0] = xstrdup(s.d); s.len = 0;
    str_printf(&s, "interface ipv4 set dnsservers name=\"%s\" source=dhcp", a->name);
    cmds[1] = xstrdup(s.d); s.len = 0;
    str_printf(&s, "interface ipv6 set dnsservers name=\"%s\" source=dhcp", a->name);
    cmds[2] = xstrdup(s.d); s.len = 0;
    str_printf(&s, "interface ipv6 set interface name=\"%s\" routerdiscovery=enabled", a->name);
    cmds[3] = xstrdup(s.d);
    str_free(&s);

    const char *labels[4] = {
        "IPv4 地址设为自动获取 (DHCP)",
        "IPv4 DNS 设为自动获取",
        "IPv6 DNS 设为自动获取（可选）",
        "IPv6 启用自动配置（可选）",
    };
    for (int i = 0; i < 4; i++) {
        if (dry_run) {
            printf("    [dry-run] netsh %s\n", cmds[i]);
            continue;
        }
        int code = 0;
        Str out;
        str_init(&out);
        int r = run_netsh(cmds[i], &out, &code);
        if (r) {
            printf("    [成功] %s\n", labels[i]);
        } else if (i < 2) {
            printf("    [失败] %s  %s\n", labels[i], out.d);
            ok = 0;
        } else {
            printf("    [跳过] %s（可选步骤未生效）\n", labels[i]);
        }
        str_free(&out);
    }
    for (int i = 0; i < 4; i++) free((void *)cmds[i]);
    return ok;
}

static int restart_adapter(const char *name) {
    Str s;
    str_init(&s);
    int code = 0;
    int r1, r2;
    s.len = 0;
    str_printf(&s, "interface set interface name=\"%s\" admin=disabled", name);
    r1 = run_netsh(s.d, NULL, &code);
    sleep_ms(1500);
    s.len = 0;
    str_printf(&s, "interface set interface name=\"%s\" admin=enabled", name);
    r2 = run_netsh(s.d, NULL, &code);
    str_free(&s);
    return r1 && r2;
}

/* ============================ 备份存储 ============================ */

typedef struct {
    char name[256];
    char desc[512];
    char guid[64];
    char saved_at[32];
    int ip_dhcp;
    char ip[64];
    int prefix;
    char mask[32];
    char gateway[64];
    int dns_dhcp;
    char dns[MAX_DNS][64];
    int dns_count;
} BackupEntry;

typedef struct {
    BackupEntry *items;
    int count;
    char saved_at[32];
} Backup;

static void load_backup(Backup *b) {
    memset(b, 0, sizeof(*b));
    char path[MAX_PATH + 32];
    _snprintf(path, sizeof(path), "%s\\%s", g_appdir, BACKUP_FILE);
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return;
    JVal *root = json_parse(text);
    free(text);
    if (!root) {
        printf("[警告] 备份文件无法解析：%s\n", path);
        return;
    }
    JVal *arr = jv_get(root, "adapters");
    if (arr && arr->type == 'a') {
        for (int i = 0; i < arr->count; i++) {
            JVal *o = jv_at(arr, i);
            if (!o || o->type != 'o') continue;
            BackupEntry e;
            memset(&e, 0, sizeof(e));
            const char *s;
            if ((s = jv_str(jv_get(o, "name")))) _snprintf(e.name, sizeof(e.name), "%s", s);
            if ((s = jv_str(jv_get(o, "desc")))) _snprintf(e.desc, sizeof(e.desc), "%s", s);
            if ((s = jv_str(jv_get(o, "guid")))) _snprintf(e.guid, sizeof(e.guid), "%s", s);
            if ((s = jv_str(jv_get(o, "saved_at")))) _snprintf(e.saved_at, sizeof(e.saved_at), "%s", s);
            JVal *v;
            if ((v = jv_get(o, "ip_dhcp"))) e.ip_dhcp = (v->type == 'b') ? v->boolv : ((int)v->numv != 0);
            if ((s = jv_str(jv_get(o, "ip")))) _snprintf(e.ip, sizeof(e.ip), "%s", s);
            if ((v = jv_get(o, "prefix")) && v->type == 'd') e.prefix = (int)v->numv;
            if ((s = jv_str(jv_get(o, "mask")))) _snprintf(e.mask, sizeof(e.mask), "%s", s);
            if ((s = jv_str(jv_get(o, "gateway")))) _snprintf(e.gateway, sizeof(e.gateway), "%s", s);
            if ((v = jv_get(o, "dns_dhcp"))) e.dns_dhcp = (v->type == 'b') ? v->boolv : ((int)v->numv != 0);
            JVal *dns = jv_get(o, "dns");
            if (dns && dns->type == 'a') {
                for (int k = 0; k < dns->count && e.dns_count < MAX_DNS; k++) {
                    if ((s = jv_str(jv_at(dns, k))))
                        _snprintf(e.dns[e.dns_count++], 64, "%s", s);
                }
            }
            if (!e.name[0]) continue;
            b->items = (BackupEntry *)realloc(b->items, (b->count + 1) * sizeof(BackupEntry));
            b->items[b->count++] = e;
        }
    }
    if ((root->type == 'o')) {
        const char *st = jv_str(jv_get(root, "saved_at"));
        if (st) _snprintf(b->saved_at, sizeof(b->saved_at), "%s", st);
    }
    jv_free(root);
}

static int save_backup(const Backup *b) {
    Str s;
    str_init(&s);
    str_cat(&s, "{\n  \"adapters\": [\n");
    for (int i = 0; i < b->count; i++) {
        const BackupEntry *e = &b->items[i];
        str_cat(&s, "    {\n");
        str_printf(&s, "      \"name\": ");
        js_escape(&s, e->name); str_cat(&s, ",\n");
        str_printf(&s, "      \"desc\": ");
        js_escape(&s, e->desc); str_cat(&s, ",\n");
        str_printf(&s, "      \"guid\": ");
        js_escape(&s, e->guid); str_cat(&s, ",\n");
        str_printf(&s, "      \"saved_at\": ");
        js_escape(&s, e->saved_at); str_cat(&s, ",\n");
        str_printf(&s, "      \"ip_dhcp\": %s,\n", e->ip_dhcp ? "true" : "false");
        str_printf(&s, "      \"ip\": ");
        js_escape(&s, e->ip); str_cat(&s, ",\n");
        str_printf(&s, "      \"prefix\": %d,\n", e->prefix);
        str_printf(&s, "      \"mask\": ");
        js_escape(&s, e->mask); str_cat(&s, ",\n");
        str_printf(&s, "      \"gateway\": ");
        js_escape(&s, e->gateway); str_cat(&s, ",\n");
        str_printf(&s, "      \"dns_dhcp\": %s,\n", e->dns_dhcp ? "true" : "false");
        str_printf(&s, "      \"dns\": [");
        for (int k = 0; k < e->dns_count; k++) {
            if (k) str_cat(&s, ", ");
            js_escape(&s, e->dns[k]);
        }
        str_cat(&s, "]\n");
        str_cat(&s, i == b->count - 1 ? "    }\n" : "    },\n");
    }
    str_cat(&s, "  ],\n");
    str_printf(&s, "  \"saved_at\": ");
    js_escape(&s, b->saved_at);
    str_cat(&s, "\n}\n");

    char path[MAX_PATH + 32];
    _snprintf(path, sizeof(path), "%s\\%s", g_appdir, BACKUP_FILE);
    int ok = write_file(path, s.d, s.len);
    str_free(&s);
    return ok;
}

static void entry_from_adapter(const Adapter *a, BackupEntry *e) {
    memset(e, 0, sizeof(*e));
    _snprintf(e->name, sizeof(e->name), "%s", a->name);
    _snprintf(e->desc, sizeof(e->desc), "%s", a->desc);
    _snprintf(e->guid, sizeof(e->guid), "%s", a->guid);
    now_str(e->saved_at, sizeof(e->saved_at));
    /* 没有实际地址可恢复时按自动获取记录，保证备份始终可恢复 */
    e->ip_dhcp = (a->ip_dhcp || !a->ip[0]) ? 1 : 0;
    _snprintf(e->ip, sizeof(e->ip), "%s", a->ip);
    e->prefix = a->prefix;
    _snprintf(e->mask, sizeof(e->mask), "%s", a->mask);
    _snprintf(e->gateway, sizeof(e->gateway), "%s", a->gateway);
    e->dns_dhcp = (a->dns_dhcp || a->dns_count == 0) ? 1 : 0;
    e->dns_count = a->dns_count;
    for (int i = 0; i < a->dns_count; i++)
        _snprintf(e->dns[i], 64, "%s", a->dns[i]);
}

static void update_backup(Backup *b, const BackupEntry *e) {
    for (int i = 0; i < b->count; i++) {
        int same = 0;
        if (e->guid[0] && b->items[i].guid[0] && ci_eq(e->guid, b->items[i].guid)) same = 1;
        if (!same && ci_eq(e->name, b->items[i].name)) same = 1;
        if (same) {
            b->items[i] = *e;
            return;
        }
    }
    b->items = (BackupEntry *)realloc(b->items, (b->count + 1) * sizeof(BackupEntry));
    b->items[b->count++] = *e;
}

static void describe_entry(Str *out, const BackupEntry *e) {
    if (e->ip_dhcp) {
        str_cat(out, "IP：自动获取");
    } else {
        str_printf(out, "IP：静态 %s/%d", e->ip[0] ? e->ip : "?", e->prefix ? e->prefix : 0);
        if (e->gateway[0]) str_printf(out, "，网关 %s", e->gateway);
    }
    if (e->dns_dhcp || e->dns_count == 0) {
        str_cat(out, "；DNS：自动获取");
    } else {
        str_cat(out, "；DNS：");
        for (int i = 0; i < e->dns_count; i++) {
            if (i) str_cat(out, ", ");
            str_cat(out, e->dns[i]);
        }
    }
}

static void describe_adapter(Str *out, const Adapter *a) {
    if (a->ip_dhcp) {
        if (a->ip[0]) str_printf(out, "IPv4：自动获取（当前 %s/%d）", a->ip, a->prefix);
        else str_cat(out, "IPv4：自动获取（当前无地址）");
    } else {
        if (a->ip[0]) {
            str_printf(out, "IPv4：静态 %s/%d", a->ip, a->prefix);
            if (a->gateway[0]) str_printf(out, "，网关 %s", a->gateway);
        } else {
            str_cat(out, "IPv4：未配置地址（DHCP 已关闭）");
        }
    }
    str_cat(out, "    DNS：");
    if (a->dns_dhcp || a->dns_count == 0) {
        str_cat(out, "自动获取");
    } else {
        for (int i = 0; i < a->dns_count; i++) {
            if (i) str_cat(out, ", ");
            str_cat(out, a->dns[i]);
        }
    }
}

/* 恢复静态配置（netsh） */
static int restore_adapter_netsh(const BackupEntry *e, const char *name, int dry_run) {
    int ok = 1;
    Str s;
    str_init(&s);
    const char *mask = e->mask[0] ? e->mask : NULL;
    char tmpmask[32] = {0};
    if (!mask && e->prefix > 0) {
        prefix_to_mask(e->prefix, tmpmask);
        mask = tmpmask;
    }
    if (e->ip_dhcp) {
        str_printf(&s, "interface ipv4 set address name=\"%s\" source=dhcp", name);
    } else {
        if (!e->ip[0] || !mask) {
            printf("    [失败] 备份数据不完整（缺少 IP 或子网掩码），无法恢复\n");
            str_free(&s);
            return 0;
        }
        str_printf(&s, "interface ipv4 set address name=\"%s\" source=static address=%s mask=%s gateway=%s",
                   name, e->ip, mask, e->gateway[0] ? e->gateway : "none");
    }
    if (dry_run) {
        printf("    [dry-run] netsh %s\n", s.d);
    } else {
        int code = 0;
        Str out;
        str_init(&out);
        if (run_netsh(s.d, &out, &code)) {
            printf("    [成功] %s\n", e->ip_dhcp ? "IPv4 恢复为自动获取"
                   : "恢复静态 IP");
        } else {
            printf("    [失败] %s\n", out.d);
            ok = 0;
        }
        str_free(&out);
    }

    if (e->dns_dhcp || e->dns_count == 0) {
        s.len = 0;
        str_printf(&s, "interface ipv4 set dnsservers name=\"%s\" source=dhcp", name);
        if (dry_run) printf("    [dry-run] netsh %s\n", s.d);
        else {
            int code = 0;
            Str out;
            str_init(&out);
            if (!run_netsh(s.d, &out, &code)) { printf("    [失败] %s\n", out.d); ok = 0; }
            else printf("    [成功] DNS 恢复为自动获取\n");
            str_free(&out);
        }
    } else {
        s.len = 0;
        str_printf(&s, "interface ipv4 set dnsservers name=\"%s\" source=static address=%s register=primary validate=no",
                   name, e->dns[0]);
        if (dry_run) printf("    [dry-run] netsh %s\n", s.d);
        else {
            int code = 0;
            Str out;
            str_init(&out);
            if (!run_netsh(s.d, &out, &code)) { printf("    [失败] %s\n", out.d); ok = 0; }
            else printf("    [成功] 恢复静态 DNS：%s\n", e->dns[0]);
            str_free(&out);
        }
        for (int i = 1; i < e->dns_count; i++) {
            s.len = 0;
            str_printf(&s, "interface ipv4 add dnsservers name=\"%s\" address=%s index=%d validate=no",
                       name, e->dns[i], i + 1);
            if (dry_run) {
                printf("    [dry-run] netsh %s\n", s.d);
                continue;
            }
            int code = 0;
            Str out;
            str_init(&out);
            if (!run_netsh(s.d, &out, &code))
                printf("    [跳过] 添加备用 DNS %s 未生效\n", e->dns[i]);
            else
                printf("    [成功] 添加备用 DNS：%s\n", e->dns[i]);
            str_free(&out);
        }
    }
    str_free(&s);
    return ok;
}

/* 按 GUID / 名称匹配现有网卡 */
static Adapter *find_adapter_for_entry(AdapterList *list, const BackupEntry *e) {
    if (e->guid[0]) {
        for (int i = 0; i < list->count; i++)
            if (ci_eq(list->items[i].guid, e->guid)) return &list->items[i];
    }
    for (int i = 0; i < list->count; i++)
        if (ci_eq(list->items[i].name, e->name)) return &list->items[i];
    return NULL;
}

/* ============================ 校园网认证联动 ============================ */

static void pid_file_path(char *out, size_t n, const char *fname) {
    _snprintf(out, n, "%s\\%s", g_appdir, fname);
}

static int read_pid_file(const char *fname) {
    char path[MAX_PATH + 32];
    pid_file_path(path, sizeof(path), fname);
    size_t len = 0;
    char *text = read_file(path, &len);
    if (!text) return 0;
    int pid = atoi(text);
    free(text);
    return pid;
}

static void remove_pid_file(const char *fname) {
    char path[MAX_PATH + 32];
    pid_file_path(path, sizeof(path), fname);
    DeleteFileA(path);
}

static int write_pid_file(const char *fname, DWORD pid) {
    char path[MAX_PATH + 32];
    pid_file_path(path, sizeof(path), fname);
    char buf[32];
    _snprintf(buf, sizeof(buf), "%lu", pid);
    return write_file(path, buf, strlen(buf));
}

/* 读取 login.py 日志（从 offset 起的新内容） */
static void read_log_since(const char *log_path, size_t *offset, Str *acc) {
    size_t sz = file_size_of(log_path);
    if (sz < *offset) *offset = 0; /* 日志被重建 */
    if (sz <= *offset) return;
    wchar_t *wp = u2w(log_path);
    FILE *f = _wfopen(wp, L"rb");
    free(wp);
    if (!f) return;
    fseek(f, (long)*offset, SEEK_SET);
    size_t want = sz - *offset;
    char *buf = xmalloc(want + 1);
    size_t got = fread(buf, 1, want, f);
    fclose(f);
    buf[got] = 0;
    for (size_t i = 0; i < got; i++)
        if (buf[i] != '\r') str_catn(acc, buf + i, 1);
    free(buf);
    *offset = sz;
}

/* 取文本最后 maxlines 行 */
static void tail_lines(Str *out, const char *text, int maxlines) {
    if (!text) return;
    size_t len = strlen(text);
    int lines = 1;
    size_t start = 0;
    for (size_t i = len; i > 0; i--) {
        if (text[i - 1] == '\n') {
            if (++lines > maxlines) { start = i; break; }
        }
    }
    str_cat(out, text + start);
}

/* 展示登录状态 + 最近日志（5 秒） */
static void show_campus_status(const CampusCfg *cfg) {
    char log_path[MAX_PATH + 32];
    const char *slash = strrchr(cfg->script, '\\');
    const char *slash2 = strrchr(cfg->script, '/');
    const char *s = slash ? slash : slash2;
    if (s) {
        size_t n = (size_t)(s - cfg->script);
        _snprintf(log_path, sizeof(log_path), "%.*s\\campus_login.log", (int)n, cfg->script);
    } else {
        _snprintf(log_path, sizeof(log_path), "campus_login.log");
    }

    size_t offset = 0;
    Str acc;
    str_init(&acc);
    int status = 0; /* 0 运行中/监测 1 成功 2 失败 */

    for (int i = 0; i < 4; i++) { /* 最多轮询 12 秒 */
        sleep_ms(3000);
        read_log_since(log_path, &offset, &acc);
        if (ci_substr(acc.d, "登录成功")) { status = 1; break; }
        if (ci_substr(acc.d, "登录失败")) { status = 2; break; }
    }
    read_log_since(log_path, &offset, &acc);

    printf("\n====== 校园网登录状态 ======\n");
    if (status == 1) printf("状态：登录成功\n");
    else if (status == 2) printf("状态：登录失败，请查看下方日志\n");
    else if (acc.len == 0)
        printf("状态：未检测到登录脚本输出（可能被 Windows 安全软件拦截，请检查 Windows Defender / 杀毒软件是否阻止了 pythonw.exe 或 login.py）\n");
    else
        printf("状态：登录脚本运行中（当前已在线则持续监测，掉线后自动重新登录）\n");

    Str tail;
    str_init(&tail);
    tail_lines(&tail, acc.d, 15);
    printf("------ 登录脚本最近日志 ------\n");
    if (tail.len) printf("%s", tail.d);
    else printf("（暂无输出）\n");
    printf("----------------------------\n");
    printf("（日志展示 5 秒）\n");
    fflush(stdout);
    sleep_ms(5000);
    str_free(&tail);
    str_free(&acc);
}

/* 启动 login.py，返回 1 表示成功启动且存活 */
static int spawn_campus_login(const CampusCfg *cfg) {
    int script_ok = 0;
    if (cfg->script[0]) {
        wchar_t *sw = u2w(cfg->script);
        script_ok = GetFileAttributesW(sw) != INVALID_FILE_ATTRIBUTES;
        free(sw);
    }
    if (!script_ok) {
        printf("\n[警告] config.json 中的校园网认证脚本不存在：%s（未配置），跳过启动。\n",
               cfg->script[0] ? cfg->script : "");
        return 0;
    }
    wchar_t pythonw[600];
    if (!resolve_pythonw(cfg->pythonw, pythonw, 600)) {
        printf("\n[警告] 找不到 pythonw：%s，请检查 config.json 中的 pythonw 路径。\n",
               cfg->pythonw);
        return 0;
    }
    DWORD existing[8];
    int n = find_pids(L"python.exe", "login.py", existing, 8);
    n += find_pids(L"pythonw.exe", "login.py", existing + n, 8 - n);
    if (n > 0) {
        printf("\n校园网自动认证（login.py）已在运行（PID %lu），无需重复启动。\n",
               existing[0]);
        return 1;
    }

    wchar_t *scriptw = u2w(cfg->script);
    wchar_t *cwd = u2w(".");
    const char *slash = strrchr(cfg->script, '\\');
    if (slash) {
        size_t nlen = (size_t)(slash - cfg->script);
        char *dir = xmalloc(nlen + 1);
        memcpy(dir, cfg->script, nlen);
        dir[nlen] = 0;
        free(cwd);
        cwd = u2w(dir);
        free(dir);
    }
    wchar_t args[1600];
    _snwprintf(args, 1600, L"\"%s\"", scriptw);
    free(scriptw);

    DWORD pid = 0;
    HANDLE hp = NULL;
    if (!spawn_hidden(pythonw, args, cwd, &pid, &hp)) {
        printf("\n[警告] 启动校园网自动认证失败（可能被 Windows 安全软件拦截），"
               "请检查 Windows Defender / 杀毒软件是否阻止了 pythonw.exe。\n");
        free(cwd);
        return 0;
    }
    free(cwd);
    write_pid_file(LOGIN_PID_FILE, pid);

    /* 存活确认 */
    DWORD wr = WaitForSingleObject(hp, 2500);
    if (wr == WAIT_OBJECT_0) {
        remove_pid_file(LOGIN_PID_FILE);
        printf("\n校园网自动认证脚本已启动（PID %lu）但随即退出，当前可能不在校园网环境，"
               "或被 Windows 安全软件拦截。\n", pid);
        CloseHandle(hp);
        return 0;
    }
    CloseHandle(hp);

    char *pw = w2u(pythonw);
    printf("\n已后台启动校园网自动认证（pythonw，PID %lu）：\n  %s %s\n",
           pid, pw, cfg->script);
    free(pw);
    return 1;
}

static void stop_campus_login(void) {
    char path[MAX_PATH + 32];
    pid_file_path(path, sizeof(path), LOGIN_PID_FILE);
    if (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) return;
    int pid = read_pid_file(LOGIN_PID_FILE);
    remove_pid_file(LOGIN_PID_FILE);
    if (pid <= 0) {
        printf("\n校园网认证 PID 记录无效，已清理记录。\n");
        return;
    }
    if (!process_exists((DWORD)pid, L"pythonw.exe") &&
        !process_exists((DWORD)pid, L"python.exe")) {
        printf("\n由本工具启动的校园网认证进程已不在运行，已清理记录。\n");
        return;
    }
    if (kill_pid((DWORD)pid))
        printf("\n已停止由本工具启动的校园网认证进程（PID %d）。\n", pid);
    else
        printf("\n[警告] 停止校园网认证进程失败（PID %d）。\n", pid);
}

/* ---------- 后台等待模式 ---------- */

static int find_watchers(DWORD *out, int max_out) {
    int n = find_pids(L"ResetNetworkDHCP.exe", "--campus-watch", out, max_out);
    /* 测试模式：python 运行本程序时同样匹配 */
    return n;
}

static void stop_watchers(int quiet) {
    DWORD pids[8];
    int n = find_watchers(pids, 8);
    remove_pid_file(WATCH_PID_FILE);
    if (n == 0) return;
    for (int i = 0; i < n; i++) kill_pid(pids[i]);
    if (quiet) return;
    if (find_watchers(pids, 8) > 0)
        printf("[警告] 后台等待进程未能全部停止，请手动结束 ResetNetworkDHCP.exe。\n");
    else
        printf("已停止后台等待进程。\n");
}

static int spawn_watcher(int seconds) {
    stop_watchers(1);
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) return 0;
    wchar_t args[64];
    _snwprintf(args, 64, L"--campus-watch %d", seconds);
    DWORD pid = 0;
    if (!spawn_hidden(exe, args, NULL, &pid, NULL)) {
        printf("[警告] 启动后台等待进程失败。\n");
        return 0;
    }
    write_pid_file(WATCH_PID_FILE, pid);
    int minutes = seconds / 60;
    if (minutes < 1) minutes = 1;
    printf("已转入后台等待（PID %lu，最多 %d 分钟）：网卡拿到有效 IP 后会自动启动校园网认证，"
           "无需再次操作。\n", pid, minutes);
    return 1;
}

/* 等待任一物理网卡拿到有效 IP */
static int wait_valid_ip(const char **names, int name_count, int timeout_sec) {
    for (int t = 0; t < timeout_sec; t++) {
        AdapterList list;
        enum_adapters(&list);
        for (int i = 0; i < list.count; i++) {
            Adapter *a = &list.items[i];
            if (!a->physical || !is_usable(a) || !is_valid_ip(a->ip)) continue;
            if (name_count == 0) {
                free(list.items);
                return 1;
            }
            for (int k = 0; k < name_count; k++)
                if (ci_eq(names[k], a->name)) {
                    free(list.items);
                    return 1;
                }
        }
        free(list.items);
        sleep_ms(1000);
    }
    return 0;
}

/* 后台模式入口 */
static int watch_mode(int seconds) {
    time_t deadline = time(NULL) + (seconds > 0 ? seconds : 1);
    while (time(NULL) < deadline) {
        CampusCfg cfg;
        load_config(&cfg);
        if (!cfg.enabled || !cfg.script[0]) return 1;
        AdapterList list;
        enum_adapters(&list);
        int fired = 0;
        for (int i = 0; i < list.count; i++) {
            Adapter *a = &list.items[i];
            if (a->physical && is_usable(a) && is_valid_ip(a->ip)) {
                spawn_campus_login(&cfg);
                fired = 1;
                break;
            }
        }
        free(list.items);
        if (fired) return 0;
        sleep_ms(2000);
    }
    return 1;
}

/* ============================ 业务操作 ============================ */

/* 重置前备份静态配置 */
static void backup_static_configs(Adapter **selected, int sel_count, int dry_run,
                                  Backup *b) {
    int to_backup[MAX_DNS * 16];
    int tb = 0;
    for (int i = 0; i < sel_count; i++)
        if (has_static_cfg(selected[i])) to_backup[tb++] = i;

    if (tb == 0) {
        printf("\n所选网卡当前均为自动获取（DHCP），无需备份静态配置。\n");
        return;
    }
    printf("\n检测到以下网卡正在使用静态配置，重置前自动备份：\n");
    for (int k = 0; k < tb; k++) {
        const Adapter *a = selected[to_backup[k]];
        Str d;
        str_init(&d);
        describe_adapter(&d, a);
        printf("  - %s：%s\n", a->name, d.d);
        str_free(&d);
    }
    if (dry_run) {
        char path[MAX_PATH + 32];
        _snprintf(path, sizeof(path), "%s\\%s", g_appdir, BACKUP_FILE);
        printf("  [dry-run] 将写入备份文件：%s\n", path);
        return;
    }
    BackupEntry e;
    for (int k = 0; k < tb; k++) {
        entry_from_adapter(selected[to_backup[k]], &e);
        update_backup(b, &e);
    }
    now_str(b->saved_at, sizeof(b->saved_at));
    if (save_backup(b)) {
        char path[MAX_PATH + 32];
        _snprintf(path, sizeof(path), "%s\\%s", g_appdir, BACKUP_FILE);
        printf("  已写入备份文件：%s\n", path);
    } else {
        printf("  [警告] 备份文件写入失败，仍将继续重置。\n");
    }
}

static int select_adapters(AdapterList *list, const wchar_t **names, int name_count,
                           int use_all, Adapter **out) {
    int out_n = 0;
    if (name_count > 0) {
        for (int k = 0; k < name_count; k++) {
            char *want = w2u(names[k]);
            int matched = 0;
            /* 先精确匹配网卡名 */
            for (int i = 0; i < list->count; i++) {
                Adapter *a = &list->items[i];
                if (!ci_eq(a->name, want)) continue;
                int dup = 0;
                for (int j = 0; j < out_n; j++) if (out[j] == a) dup = 1;
                if (!dup) out[out_n++] = a;
                matched = 1;
            }
            /* 无精确匹配时按名称/描述子串匹配 */
            if (!matched) {
                for (int i = 0; i < list->count; i++) {
                    Adapter *a = &list->items[i];
                    if (!ci_substr(a->name, want) && !ci_substr(a->desc, want)) continue;
                    int dup = 0;
                    for (int j = 0; j < out_n; j++) if (out[j] == a) dup = 1;
                    if (!dup) out[out_n++] = a;
                    matched = 1;
                }
            }
            if (!matched) printf("  [警告] 未找到匹配的网卡：%s\n", want);
            free(want);
        }
        return out_n;
    }
    for (int i = 0; i < list->count; i++) {
        Adapter *a = &list->items[i];
        if (!is_usable(a)) continue;
        if (use_all || a->physical) out[out_n++] = a;
    }
    return out_n;
}

static void show_ip_summary(Adapter **selected, int sel_count, int wait_ms) {
    if (wait_ms) sleep_ms((DWORD)wait_ms);
    AdapterList list;
    enum_adapters(&list);
    printf("\n当前 IPv4 地址：\n");
    for (int i = 0; i < sel_count; i++) {
        const char *name = selected[i]->name;
        const Adapter *a = NULL;
        for (int j = 0; j < list.count; j++)
            if (ci_eq(list.items[j].name, name)) { a = &list.items[j]; break; }
        if (!a) continue;
        if (!a->ip[0])
            printf("  %s：暂未获取到地址（请稍候几秒再看）\n", name);
        else if (strncmp(a->ip, "169.254.", 8) == 0)
            printf("  %s：%s（169.254 为临时地址，未获取到有效 IP）\n", name, a->ip);
        else
            printf("  %s：%s\n", name, a->ip);
    }
    free(list.items);
}

static int do_reset(AdapterList *list, int use_all, const wchar_t **names, int name_count,
                    int dry_run, int restart_flag) {
    Adapter *selected[128];
    int sel_count = select_adapters(list, names, name_count, use_all, selected);
    if (sel_count == 0) {
        printf("没有可处理的网卡。可用 --list 查看网卡列表，或用 --name 指定网卡。\n");
        return 1;
    }
    printf("\n将重置以下 %d 个网卡为 DHCP（自动获取）：\n", sel_count);
    for (int i = 0; i < sel_count; i++) printf("  - %s\n", selected[i]->name);

    Backup backup;
    load_backup(&backup);
    backup_static_configs(selected, sel_count, dry_run, &backup);

    int success = 0, failed = 0;
    for (int i = 0; i < sel_count; i++) {
        Adapter *a = selected[i];
        printf("\n[%d/%d] 处理网卡：%s\n", i + 1, sel_count, a->name);
        if (configure_adapter(a, dry_run)) success++;
        else failed++;
        if (restart_flag && !dry_run) {
            if (is_usable(a)) {
                printf("    正在重启网卡 ...\n");
                if (restart_adapter(a->name)) printf("    [成功] 网卡已重启\n");
                else printf("    [警告] 网卡重启失败，请手动禁用再启用该网卡\n");
            } else {
                printf("    [跳过] 网卡处于禁用状态，未重启\n");
            }
        }
    }

    CampusCfg cfg;
    load_config(&cfg);
    int camp_on = cfg.enabled && cfg.script[0];

    if (dry_run) {
        printf("\n[dry-run] 以上为将要执行的命令，未做任何修改。\n");
        if (camp_on) {
            printf("[dry-run] 重置成功并获取到 IP 后，将后台启动校园网认证：%s %s\n",
                   cfg.pythonw, cfg.script);
            if (cfg.watch_minutes > 0)
                printf("[dry-run] 若 %d 秒内未拿到 IP，将转入后台等待（最多 %d 分钟）拿到 IP 后再启动\n",
                       cfg.wait_ip_seconds, cfg.watch_minutes);
        }
    } else {
        printf("\n完成：成功 %d 个，失败 %d 个。\n", success, failed);
        if (success > 0 && camp_on) {
            printf("\n等待网卡获取 IPv4 地址（最多 %d 秒）...\n", cfg.wait_ip_seconds);
            int got = wait_valid_ip(NULL, 0, cfg.wait_ip_seconds);
            show_ip_summary(selected, sel_count, 0);
            if (got) {
                spawn_campus_login(&cfg);
                show_campus_status(&cfg);
            } else if (cfg.watch_minutes > 0) {
                printf("\n暂未获取到有效 IPv4 地址（网卡可能还没连上网），转入后台等待 ...\n");
                spawn_watcher(cfg.watch_minutes * 60);
            } else {
                printf("\n未获取到有效 IPv4 地址，跳过启动校园网自动认证。"
                       "请连上网络（插网线 / 连校园网 WiFi）后重新运行本工具或手动运行 login.py。\n");
            }
        } else if (success > 0) {
            show_ip_summary(selected, sel_count, 2000);
        }
    }
    free(backup.items);
    return failed == 0 ? 0 : 1;
}

static int choose_backup_entries(const Backup *b, int *chosen) {
    printf("\n备份记录如下：\n");
    for (int i = 0; i < b->count; i++) {
        Str d;
        str_init(&d);
        describe_entry(&d, &b->items[i]);
        printf("  [%d] %s    %s    备份时间：%s\n", i + 1, b->items[i].name, d.d,
               b->items[i].saved_at[0] ? b->items[i].saved_at : "未知时间");
        str_free(&d);
    }
    printf("提示：输入编号（多个用空格或逗号分隔）；直接回车 = 恢复全部；输入 0 = 取消。\n");
    for (;;) {
        printf("请选择要恢复的备份：");
        fflush(stdout);
        char line[256];
        if (!fgets(line, sizeof(line), stdin)) { printf("\n"); return 0; }
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) {
            for (int i = 0; i < b->count; i++) chosen[i] = 1;
            return b->count;
        }
        if (strcmp(line, "0") == 0) return 0;
        int any = 0, bad = 0;
        for (char *tok = strtok(line, " ,，"); tok; tok = strtok(NULL, " ,，")) {
            char *end = NULL;
            long idx = strtol(tok, &end, 10);
            if (*end || idx < 1 || idx > b->count) { bad = 1; break; }
            chosen[idx - 1] = 1;
            any = 1;
        }
        if (bad || !any) {
            printf("输入无效，请输入 1 ~ %d 之间的编号。\n", b->count);
            memset(chosen, 0, (size_t)b->count * sizeof(int));
            continue;
        }
        int n = 0;
        for (int i = 0; i < b->count; i++) if (chosen[i]) n++;
        return n;
    }
}

static int do_restore(AdapterList *list, const wchar_t **names, int name_count,
                      int dry_run, int interactive) {
    Backup b;
    load_backup(&b);
    if (b.count == 0) {
        char path[MAX_PATH + 32];
        _snprintf(path, sizeof(path), "%s\\%s", g_appdir, BACKUP_FILE);
        printf("\n没有可恢复的备份记录（备份文件：%s）。\n", path);
        printf("请先执行一次“重置为 DHCP”，程序会自动备份重置前的静态 IP 配置。\n");
        return 1;
    }

    int *chosen = (int *)calloc((size_t)b.count, sizeof(int));
    int chosen_n = 0;
    if (name_count > 0) {
        for (int k = 0; k < name_count; k++) {
            char *want = w2u(names[k]);
            int matched = 0;
            /* 先精确匹配 */
            for (int i = 0; i < b.count; i++) {
                if (!ci_eq(b.items[i].name, want)) continue;
                chosen[i] = 1;
                matched = 1;
            }
            /* 无精确匹配时按子串匹配 */
            if (!matched) {
                for (int i = 0; i < b.count; i++) {
                    if (!ci_substr(b.items[i].name, want) && !ci_substr(b.items[i].desc, want)) continue;
                    chosen[i] = 1;
                    matched = 1;
                }
            }
            if (!matched) printf("  [警告] 备份中没有匹配的网卡：%s\n", want);
            free(want);
        }
        for (int i = 0; i < b.count; i++) if (chosen[i]) chosen_n++;
    } else if (interactive) {
        chosen_n = choose_backup_entries(&b, chosen);
    } else {
        for (int i = 0; i < b.count; i++) chosen[i] = 1;
        chosen_n = b.count;
    }

    if (chosen_n == 0) {
        printf("已取消或没有可恢复的备份记录。\n");
        free(chosen);
        free(b.items);
        return 1;
    }

    printf("\n将恢复以下备份配置");
    if (b.saved_at[0]) printf("（备份时间：%s）", b.saved_at);
    printf("：\n");
    for (int i = 0; i < b.count; i++) {
        if (!chosen[i]) continue;
        Str d;
        str_init(&d);
        describe_entry(&d, &b.items[i]);
        printf("  - %s：%s\n", b.items[i].name, d.d);
        str_free(&d);
    }

    int success = 0, failed = 0;
    int shown = 0;
    for (int i = 0; i < b.count; i++) {
        if (!chosen[i]) continue;
        BackupEntry *e = &b.items[i];
        printf("\n[%d/%d] 恢复网卡：%s\n", ++shown, chosen_n, e->name);
        Adapter *a = find_adapter_for_entry(list, e);
        if (!a) {
            printf("    [失败] 当前系统中找不到网卡：%s\n", e->name);
            failed++;
            continue;
        }
        if (!is_usable(a)) {
            printf("    [跳过] 网卡处于禁用状态，请先启用后再恢复\n");
            failed++;
            continue;
        }
        if (restore_adapter_netsh(e, a->name, dry_run)) success++;
        else failed++;
    }

    if (dry_run) {
        printf("\n[dry-run] 以上为将要执行的命令，未做任何修改。\n");
        char path[MAX_PATH + 32];
        pid_file_path(path, sizeof(path), LOGIN_PID_FILE);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
            printf("[dry-run] 恢复成功后将停止由本工具后台启动的校园网认证进程\n");
        pid_file_path(path, sizeof(path), WATCH_PID_FILE);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES)
            printf("[dry-run] 恢复成功后将停止后台等待进程\n");
    } else {
        printf("\n完成：成功 %d 个，失败 %d 个。\n", success, failed);
        if (success > 0) {
            stop_campus_login();
            stop_watchers(0);
        }
    }
    free(chosen);
    free(b.items);
    return failed == 0 ? 0 : 1;
}

static void print_adapter_list(const AdapterList *list) {
    printf("当前网卡列表：\n");
    for (int i = 0; i < list->count; i++) {
        const Adapter *a = &list->items[i];
        const char *kind = a->physical ? "物理网卡" : "虚拟网卡";
        const char *status = a->up ? "Up" : "Disconnected";
        printf("  [%d] %s  (%s，状态：%s)\n", i + 1, a->name, kind, status);
        if (a->desc[0]) printf("      描述：%s\n", a->desc);
        Str d;
        str_init(&d);
        describe_adapter(&d, a);
        printf("      %s\n", d.d);
        str_free(&d);
    }
}

static void interactive_menu(AdapterList *list, int use_all, const wchar_t **names,
                             int name_count, int dry_run, int restart_flag) {
    for (;;) {
        printf("\n请选择操作：\n");
        printf("  [1] 重置网卡为 DHCP（自动获取 IP / DNS，重置前自动备份当前静态配置）\n");
        printf("  [2] 恢复备份的静态 IP 配置\n");
        printf("  [3] 查看当前网卡及 IP 配置\n");
        printf("  [0] 退出\n");
        printf("\n请输入编号并回车：");
        fflush(stdout);
        char line[64];
        if (!fgets(line, sizeof(line), stdin)) { printf("\n"); return; }
        line[strcspn(line, "\r\n")] = 0;
        if (strcmp(line, "0") == 0) return;
        if (strcmp(line, "1") == 0) {
            do_reset(list, use_all, names, name_count, dry_run, restart_flag);
        } else if (strcmp(line, "2") == 0) {
            do_restore(list, names, name_count, dry_run, 1);
        } else if (strcmp(line, "3") == 0) {
            print_adapter_list(list);
        } else if (line[0]) {
            printf("输入无效，请输入 0 ~ 3 的数字。\n");
        }
    }
}

/* ============================ 入口 ============================ */

typedef struct {
    int reset, restore, list, all, dry_run, restart_flag, no_pause;
    const wchar_t **names;
    int name_count;
    int watch_seconds;
    int has_watch;
} Args;

static void print_usage(void) {
    printf("用法：ResetNetworkDHCP.exe [选项]\n"
           "  （无参数）           交互菜单（重置 / 恢复 / 查看网卡）\n"
           "  --reset              直接重置所有物理网卡为 DHCP（先自动备份静态配置）\n"
           "  --restore            恢复备份文件中的静态 IP 配置（默认全部，可配 --name）\n"
           "  --list               列出所有网卡及当前 IP 配置后退出\n"
           "  --all                重置时处理所有已启用的网卡（含虚拟网卡）\n"
           "  --name <网卡名>      只处理指定网卡，可重复使用\n"
           "  --dry-run            只打印将要执行的 netsh 命令，不做任何修改\n"
           "  --restart            重置完成后重启网卡使其立即生效（远程连接时慎用）\n"
           "  --no-pause           结束后不等待按键\n"
           "  --help               显示本帮助\n");
}

static int parse_args(int argc, wchar_t **argv, Args *a) {
    memset(a, 0, sizeof(*a));
    a->watch_seconds = 0;
    a->names = (const wchar_t **)xmalloc((size_t)argc * sizeof(wchar_t *));
    for (int i = 1; i < argc; i++) {
        const wchar_t *arg = argv[i];
        if (wcscmp(arg, L"--reset") == 0) a->reset = 1;
        else if (wcscmp(arg, L"--restore") == 0) a->restore = 1;
        else if (wcscmp(arg, L"--list") == 0) a->list = 1;
        else if (wcscmp(arg, L"--all") == 0) a->all = 1;
        else if (wcscmp(arg, L"--dry-run") == 0) a->dry_run = 1;
        else if (wcscmp(arg, L"--restart") == 0) a->restart_flag = 1;
        else if (wcscmp(arg, L"--no-pause") == 0) a->no_pause = 1;
        else if (wcscmp(arg, L"--help") == 0 || wcscmp(arg, L"-h") == 0) { print_usage(); exit(0); }
        else if (wcscmp(arg, L"--campus-watch") == 0) {
            if (i + 1 < argc) { a->watch_seconds = _wtoi(argv[++i]); a->has_watch = 1; }
        } else if (wcsncmp(arg, L"--campus-watch=", 15) == 0) {
            a->watch_seconds = _wtoi(arg + 15);
            a->has_watch = 1;
        } else if (wcscmp(arg, L"--name") == 0) {
            if (i + 1 < argc) a->names[a->name_count++] = argv[++i];
        } else if (wcsncmp(arg, L"--name=", 7) == 0) {
            a->names[a->name_count++] = arg + 7;
        } else {
            printf("未知参数：%ls\n", arg);
            print_usage();
            return 0;
        }
    }
    return 1;
}

/* 当前进程是否管理员 */
static int is_admin(void) {
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY nt = {SECURITY_NT_AUTHORITY};
    PSID grp = NULL;
    if (AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &grp)) {
        if (!CheckTokenMembership(NULL, grp, &admin)) admin = FALSE;
        FreeSid(grp);
    }
    return admin ? 1 : 0;
}

/* 以管理员身份重新启动自身（弹 UAC），原参数原样传递 */
static int relaunch_as_admin(const wchar_t *self) {
    const wchar_t *cmdline = GetCommandLineW();
    const wchar_t *params = cmdline;
    if (*params == L'"') {
        const wchar_t *end = wcschr(params + 1, L'"');
        if (end) params = end + 1;
    } else {
        const wchar_t *sp = wcschr(params, L' ');
        if (sp) params = sp;
    }
    while (*params == L' ' || *params == L'\t') params++;
    SHELLEXECUTEINFOW sei;
    memset(&sei, 0, sizeof(sei));
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"runas";
    sei.lpFile = self;
    sei.lpParameters = *params ? params : NULL;
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei)) return 0; /* 用户取消 UAC 或失败 */
    if (sei.hProcess) CloseHandle(sei.hProcess);
    return 1;
}

int wmain(int argc, wchar_t **argv) {
    SetConsoleOutputCP(65001);
    SetConsoleCP(65001);
    SetConsoleTitleW(APP_TITLE);

    wchar_t exe_path[MAX_PATH];
    GetModuleFileNameW(NULL, exe_path, MAX_PATH);
    {
        wchar_t dirw[MAX_PATH];
        wcscpy(dirw, exe_path);
        wchar_t *slash = wcsrchr(dirw, L'\\');
        if (slash) *slash = 0;
        char *dir = w2u(dirw);
        _snprintf(g_appdir, sizeof(g_appdir), "%s", dir);
        free(dir);
    }

    Args args;
    if (!parse_args(argc, argv, &args)) return 1;

    printf("==================================================\n");
    printf("  网卡 DHCP 重置 / 静态 IP 恢复工具\n");
    printf("==================================================\n");

    if (args.has_watch)
        return watch_mode(args.watch_seconds);

    /* 除 --list 外都需要管理员权限：非管理员则自动弹 UAC 提权重启（兜底） */
#ifndef TEST_NO_ADMIN
    if (!args.list && !is_admin()) {
        int launched = relaunch_as_admin(exe_path);
        free(args.names);
        if (launched) return 0;
        printf("[提示] 需要管理员权限才能修改网卡配置：请在 UAC 弹窗中点“是”，"
               "或右键选择“以管理员身份运行”。\n");
        if (!args.no_pause) {
            printf("\n按回车键退出 ...\n");
            fflush(stdout);
            char line[16];
            fgets(line, sizeof(line), stdin);
        }
        return 1;
    }
#endif

    AdapterList list;
    enum_adapters(&list);
    if (list.count == 0) {
        printf("未检测到任何网卡，请确认系统环境后重试。\n");
        free(args.names);
        return 1;
    }

    int rc = 0;
    if (args.list) {
        print_adapter_list(&list);
    } else if (argc == 1) {
        interactive_menu(&list, args.all, args.names, args.name_count,
                         args.dry_run, args.restart_flag);
    } else if (args.restore) {
        rc = do_restore(&list, args.names, args.name_count, args.dry_run, 0);
    } else {
        rc = do_reset(&list, args.all, args.names, args.name_count,
                      args.dry_run, args.restart_flag);
    }

    free(list.items);
    free(args.names);

    if (argc > 1 && !args.no_pause) {
        printf("\n按回车键退出 ...\n");
        fflush(stdout);
        char line[16];
        fgets(line, sizeof(line), stdin);
    }
    return rc;
}
