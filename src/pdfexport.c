/* Headless-browser PDF export. See pdfexport.h. */

#include "pdfexport.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <errno.h>
  #include <fcntl.h>
  #include <signal.h>
  #include <spawn.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <time.h>
  #include <unistd.h>
  extern char** environ;
#endif

static int is_file(const char* p)
{
    struct stat st;
    return p && *p && stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

int pdf_build_args(const char* html_path, const char* pdf_path,
                   const char* profile_dir, char* buf, size_t bufcap,
                   const char** argv, int max)
{
    /* --headless=new: the current headless mode (old Chromes ignore "=new").
     * Both header/footer spellings: newer and older Chromium. A private
     * profile and no extensions/first-run/sync, so nothing else gets loaded
     * and a browser the user has open is left alone. */
    const char* fixed[] = {
        "--headless=new", "--disable-gpu", "--no-first-run",
        "--no-default-browser-check", "--disable-extensions", "--disable-sync",
        "--no-pdf-header-footer", "--print-to-pdf-no-header",
    };
    int n = 0;
    size_t used = 0;
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; ++i) {
        if (n + 1 >= max) return -1;
        argv[n++] = fixed[i];
    }
    const char* fmt[2] = { "--user-data-dir=%s", "--print-to-pdf=%s" };
    const char* val[2] = { profile_dir, pdf_path };
    for (int i = 0; i < 2; ++i) {
        int w = snprintf(buf + used, bufcap - used, fmt[i], val[i]);
        if (w < 0 || (size_t)w >= bufcap - used || n + 1 >= max) return -1;
        argv[n++] = buf + used;
        used += (size_t)w + 1;
    }
    if (n + 2 > max) return -1;
    argv[n++] = html_path;
    argv[n] = NULL;
    return n;
}

static int looks_like_pdf(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    char head[5] = { 0 };
    size_t got = fread(head, 1, 5, f);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fclose(f);
    return got == 5 && memcmp(head, "%PDF-", 5) == 0 && sz > 200;
}

#if defined(_WIN32)

static int try_path(char* out, size_t cap, const char* base_env, const char* rel)
{
    const char* base = getenv(base_env);
    if (!base || !*base) return 0;
    char p[MAX_PATH * 2];
    snprintf(p, sizeof p, "%s\\%s", base, rel);
    if (!is_file(p)) return 0;
    snprintf(out, cap, "%s", p);
    return 1;
}

int pdf_find_browser(char* out, size_t cap)
{
    static const struct { const char* env; const char* rel; } c[] = {
        { "ProgramFiles(x86)", "Microsoft\\Edge\\Application\\msedge.exe" },
        { "ProgramFiles",      "Microsoft\\Edge\\Application\\msedge.exe" },
        { "ProgramFiles",      "Google\\Chrome\\Application\\chrome.exe" },
        { "ProgramFiles(x86)", "Google\\Chrome\\Application\\chrome.exe" },
        { "LOCALAPPDATA",      "Google\\Chrome\\Application\\chrome.exe" },
        { "ProgramFiles",      "BraveSoftware\\Brave-Browser\\Application\\brave.exe" },
        { "LOCALAPPDATA",      "BraveSoftware\\Brave-Browser\\Application\\brave.exe" },
        { "LOCALAPPDATA",      "Chromium\\Application\\chrome.exe" },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; ++i)
        if (try_path(out, cap, c[i].env, c[i].rel)) return 1;
    return 0;
}

/* Append one argument to a CreateProcess command line, quoted the way the
 * MSVC runtime (and Chromium) parse it back. */
static int append_arg(wchar_t* cmd, size_t cap, size_t* len, const char* arg)
{
    wchar_t w[4096];
    if (!MultiByteToWideChar(CP_UTF8, 0, arg, -1, w, 4096)) return 0;
    size_t n = *len;
#define PUTC(c) do { if (n + 1 >= cap) return 0; cmd[n++] = (c); } while (0)
    if (n) PUTC(L' ');
    PUTC(L'"');
    for (const wchar_t* p = w; ; ++p) {
        size_t bs = 0;
        while (*p == L'\\') { ++bs; ++p; }
        if (!*p) { for (size_t i = 0; i < bs * 2; ++i) PUTC(L'\\'); break; }
        if (*p == L'"') { for (size_t i = 0; i < bs * 2 + 1; ++i) PUTC(L'\\'); PUTC(L'"'); }
        else { for (size_t i = 0; i < bs; ++i) PUTC(L'\\'); PUTC(*p); }
    }
    PUTC(L'"');
#undef PUTC
    cmd[n] = 0;
    *len = n;
    return 1;
}

int pdf_print(const char* browser, const char* html_path, const char* pdf_path,
              const char* profile_dir, int timeout_ms, char* err, size_t errcap)
{
    char buf[8192];
    const char* argv[24];
    if (pdf_build_args(html_path, pdf_path, profile_dir, buf, sizeof buf, argv, 24) < 0) {
        snprintf(err, errcap, "path too long");
        return -1;
    }
    static wchar_t cmd[32768];
    size_t len = 0;
    cmd[0] = 0;
    if (!append_arg(cmd, 32768, &len, browser)) { snprintf(err, errcap, "path too long"); return -1; }
    for (int i = 0; argv[i]; ++i)
        if (!append_arg(cmd, 32768, &len, argv[i])) { snprintf(err, errcap, "path too long"); return -1; }
    wchar_t wexe[MAX_PATH * 2];
    if (!MultiByteToWideChar(CP_UTF8, 0, browser, -1, wexe, MAX_PATH * 2)) { snprintf(err, errcap, "bad browser path"); return -1; }

    remove(pdf_path);
    STARTUPINFOW si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    memset(&pi, 0, sizeof pi);
    if (!CreateProcessW(wexe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        snprintf(err, errcap, "could not start the browser (error %lu)", (unsigned long)GetLastError());
        return -1;
    }
    DWORD w = WaitForSingleObject(pi.hProcess, (DWORD)timeout_ms);
    if (w != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (w != WAIT_OBJECT_0) { snprintf(err, errcap, "the browser took too long"); return -1; }
    if (!looks_like_pdf(pdf_path)) { snprintf(err, errcap, "the browser produced no PDF"); return -1; }
    return 0;
}

#else  /* POSIX */

int pdf_find_browser(char* out, size_t cap)
{
#if defined(__APPLE__)
    static const char* const apps[] = {
        "Google Chrome.app/Contents/MacOS/Google Chrome",
        "Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
        "Chromium.app/Contents/MacOS/Chromium",
        "Brave Browser.app/Contents/MacOS/Brave Browser",
    };
    const char* home = getenv("HOME");
    for (size_t i = 0; i < sizeof apps / sizeof apps[0]; ++i) {
        char p[1024];
        snprintf(p, sizeof p, "/Applications/%s", apps[i]);
        if (is_file(p)) { snprintf(out, cap, "%s", p); return 1; }
        if (home) {
            snprintf(p, sizeof p, "%s/Applications/%s", home, apps[i]);
            if (is_file(p)) { snprintf(out, cap, "%s", p); return 1; }
        }
    }
    return 0;
#else
    static const char* const names[] = {
        "google-chrome", "google-chrome-stable", "chromium", "chromium-browser",
        "microsoft-edge", "microsoft-edge-stable", "brave-browser",
    };
    const char* path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    for (size_t i = 0; i < sizeof names / sizeof names[0]; ++i) {
        const char* s = path;
        while (*s) {
            const char* e = strchr(s, ':');
            size_t dl = e ? (size_t)(e - s) : strlen(s);
            if (dl > 0 && dl < 900) {
                char p[1024];
                snprintf(p, sizeof p, "%.*s/%s", (int)dl, s, names[i]);
                if (is_file(p) && access(p, X_OK) == 0) { snprintf(out, cap, "%s", p); return 1; }
            }
            if (!e) break;
            s = e + 1;
        }
    }
    return 0;
#endif
}

int pdf_print(const char* browser, const char* html_path, const char* pdf_path,
              const char* profile_dir, int timeout_ms, char* err, size_t errcap)
{
    char buf[8192];
    const char* args[24];
    int n = pdf_build_args(html_path, pdf_path, profile_dir, buf, sizeof buf, args + 1, 23);
    if (n < 0) { snprintf(err, errcap, "path too long"); return -1; }
    args[0] = browser;

    remove(pdf_path);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid;
    int rc = posix_spawn(&pid, browser, &fa, NULL, (char* const*)args, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) { snprintf(err, errcap, "could not start the browser (%s)", strerror(rc)); return -1; }

    int st = 0, done = 0;
    for (int waited = 0; waited < timeout_ms; waited += 100) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) { done = 1; break; }
        if (r < 0 && errno != EINTR) break;
        struct timespec ts = { 0, 100 * 1000000L };
        nanosleep(&ts, NULL);
    }
    if (!done) {
        kill(pid, SIGKILL);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        snprintf(err, errcap, "the browser took too long");
        return -1;
    }
    if (!looks_like_pdf(pdf_path)) { snprintf(err, errcap, "the browser produced no PDF"); return -1; }
    return 0;
}

#endif
