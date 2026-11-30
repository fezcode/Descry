/* Path containment checks. See pathsafe.h. */

#include "pathsafe.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
  #include <windows.h>
  #include <wchar.h>
#endif

#define PS_MAX 4096

#if defined(_WIN32)
int path_canon_existing(const char* path, char* out, size_t cap)
{
    if (!path || !*path || !out || cap == 0) return 0;
    wchar_t wpath[PS_MAX];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, PS_MAX)) return 0;
    HANDLE f = CreateFileW(wpath, 0,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (f == INVALID_HANDLE_VALUE) return 0;
    wchar_t wfinal[PS_MAX];
    DWORD n = GetFinalPathNameByHandleW(f, wfinal, PS_MAX, VOLUME_NAME_DOS);
    CloseHandle(f);
    if (n == 0 || n >= PS_MAX) return 0;
    const wchar_t* w = wfinal;
    if (wcsncmp(w, L"\\\\?\\UNC\\", 8) == 0) {
        /* \\?\UNC\host\share -> \\host\share */
        wfinal[6] = L'\\';
        w = wfinal + 6;
    } else if (wcsncmp(w, L"\\\\?\\", 4) == 0) {
        w += 4;
    }
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL)) return 0;
    for (char* p = out; *p; ++p) {
        if (*p == '\\') *p = '/';
        else if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    return 1;
}
#else
int path_canon_existing(const char* path, char* out, size_t cap)
{
    if (!path || !*path || !out || cap == 0) return 0;
    char buf[PATH_MAX];
    if (!realpath(path, buf)) return 0;
    size_t n = strlen(buf);
    if (n >= cap) return 0;
    memcpy(out, buf, n + 1);
    return 1;
}
#endif

int path_is_link(const char* path)
{
    if (!path || !*path) return 0;
#if defined(_WIN32)
    wchar_t w[PS_MAX];
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, w, PS_MAX)) return 0;
    DWORD at = GetFileAttributesW(w);
    return at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    struct stat st;
    return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
#endif
}

/* Next '/'-separated component of *p (skipping empty ones): start and
 * length, advancing *p. 0 at the end. */
static int next_comp(const char** p, const char** s, size_t* n)
{
    while (**p == '/') ++*p;
    if (!**p) return 0;
    *s = *p;
    while (**p && **p != '/') ++*p;
    *n = (size_t)(*p - *s);
    return 1;
}

static int comp_eq(const char* a, size_t an, const char* b, size_t bn)
{
    if (an != bn) return 0;
    for (size_t i = 0; i < an; ++i) {
        char x = a[i], y = b[i];
#if defined(_WIN32)
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
#endif
        if (x != y) return 0;
    }
    return 1;
}

int path_relative(const char* dir, const char* target, char* out, size_t cap)
{
    if (!dir || !target || !out || cap == 0) return 0;
    out[0] = 0;
    const char *dp = dir, *tp = target, *ds, *ts;
    size_t dn, tn;
    int shared = 0;
    for (;;) {
        const char* dsave = dp; const char* tsave = tp;
        int hd = next_comp(&dp, &ds, &dn), ht = next_comp(&tp, &ts, &tn);
        if (!hd || !ht || !comp_eq(ds, dn, ts, tn)) { dp = dsave; tp = tsave; break; }
        shared++;
    }
    if (shared == 0) { snprintf(out, cap, "%s", target); return 0; }
    size_t o = 0;
    while (next_comp(&dp, &ds, &dn)) {
        if (o + 3 >= cap) return 0;
        memcpy(out + o, "../", 3); o += 3;
    }
    int first = 1;
    while (next_comp(&tp, &ts, &tn)) {
        if (o + tn + 2 >= cap) return 0;
        if (!first) out[o++] = '/';
        memcpy(out + o, ts, tn); o += tn;
        first = 0;
    }
    out[o] = 0;
    return 1;
}

int path_resolves_under(const char* path, const char* root)
{
    char c[PS_MAX], r[PS_MAX];
    if (!path_canon_existing(path, c, sizeof c)) return 0;
    if (!path_canon_existing(root, r, sizeof r)) return 0;
    size_t rl = strlen(r);
    while (rl > 1 && r[rl - 1] == '/') r[--rl] = 0;
    if (strncmp(c, r, rl) != 0) return 0;
    return c[rl] == 0 || c[rl] == '/' || r[rl - 1] == '/';
}
