/* Clipboard image -> PNG. See clipimage.h. */

#include "clipimage.h"

#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
  #include <windows.h>
#elif !defined(__APPLE__)
  #include <errno.h>
  #include <fcntl.h>
  #include <poll.h>
  #include <signal.h>
  #include <spawn.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <time.h>
  #include <unistd.h>
  extern char** environ;
#endif

/* Same ceiling as the image decoders (image.c): nothing bigger is pasted. */
#define CLIP_MAX_SIDE   16384
#define CLIP_MAX_PIXELS (40u * 1000u * 1000u)

int clipimage_is_png(const unsigned char* d, size_t n)
{
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
    return d && n >= 8 && memcmp(d, sig, 8) == 0;
}

/* ---------------------------------------------------------------- DIB --- */

static uint32_t rd32(const unsigned char* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const unsigned char* p) { return (uint16_t)(p[0] | p[1] << 8); }

/* Value of `px` under `mask`, scaled to 0..255. */
static unsigned char mask_chan(uint32_t px, uint32_t mask)
{
    if (!mask) return 0;
    int shift = 0;
    while (!(mask & 1u)) { mask >>= 1; ++shift; }
    uint32_t v = (px >> shift) & mask;
    if (mask == 0xFF) return (unsigned char)v;
    return (unsigned char)((v * 255u + mask / 2) / mask);
}

unsigned char* clipimage_dib_to_rgba(const unsigned char* dib, size_t len,
                                     int* w_out, int* h_out)
{
    if (!dib || len < 40) return NULL;
    uint32_t hsize = rd32(dib);
    if (hsize < 40 || hsize > len) return NULL;
    int32_t  w     = (int32_t)rd32(dib + 4);
    int32_t  h     = (int32_t)rd32(dib + 8);
    uint16_t bpp   = rd16(dib + 14);
    uint32_t comp  = rd32(dib + 16);
    uint32_t nclr  = rd32(dib + 32);
    if (w <= 0 || h == 0 || h == INT32_MIN) return NULL;
    int top_down = h < 0;
    if (top_down) h = -h;
    if (w > CLIP_MAX_SIDE || h > CLIP_MAX_SIDE ||
        (uint64_t)w * (uint64_t)h > CLIP_MAX_PIXELS) return NULL;
    if (bpp != 24 && bpp != 32) return NULL;

    enum { BI_RGB_ = 0, BI_BITFIELDS_ = 3, BI_ALPHABITFIELDS_ = 6 };
    uint32_t rm = 0x00FF0000u, gm = 0x0000FF00u, bm = 0x000000FFu, am = 0;
    size_t off = hsize;
    if (comp == BI_BITFIELDS_ || comp == BI_ALPHABITFIELDS_) {
        if (bpp != 32) return NULL;
        if (hsize >= 52) {               /* V4/V5: masks live in the header */
            rm = rd32(dib + 40); gm = rd32(dib + 44); bm = rd32(dib + 48);
            if (hsize >= 56) am = rd32(dib + 52);
        } else {                         /* plain header: masks follow it */
            size_t nm = comp == BI_ALPHABITFIELDS_ ? 4 : 3;
            if (len < off + nm * 4) return NULL;
            rm = rd32(dib + off); gm = rd32(dib + off + 4); bm = rd32(dib + off + 8);
            if (nm == 4) am = rd32(dib + off + 12);
            off += nm * 4;
        }
    } else if (comp != BI_RGB_) {
        return NULL;                     /* RLE, JPEG, PNG-in-DIB: not handled */
    } else if (bpp == 32) {
        am = 0xFF000000u;                /* by convention; checked below */
    }
    if (nclr > 256) return NULL;
    off += (size_t)nclr * 4;             /* no palette at these depths, but skip one if listed */

    size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
    if (off > len || stride * (size_t)h > len - off) return NULL;

    unsigned char* out = malloc((size_t)w * (size_t)h * 4);
    if (!out) return NULL;
    int any_alpha = 0;
    for (int y = 0; y < h; ++y) {
        const unsigned char* src = dib + off + stride * (size_t)(top_down ? y : h - 1 - y);
        unsigned char* dst = out + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; ++x) {
            if (bpp == 24) {
                dst[x*4+0] = src[x*3+2]; dst[x*4+1] = src[x*3+1];
                dst[x*4+2] = src[x*3+0]; dst[x*4+3] = 255;
            } else {
                uint32_t px = rd32(src + x * 4);
                dst[x*4+0] = mask_chan(px, rm);
                dst[x*4+1] = mask_chan(px, gm);
                dst[x*4+2] = mask_chan(px, bm);
                dst[x*4+3] = am ? mask_chan(px, am) : 255;
                if (dst[x*4+3]) any_alpha = 1;
            }
        }
    }
    /* Most apps put 32-bit pixels on the clipboard with the alpha byte left
     * at 0; read literally that is an invisible picture. */
    if (bpp == 32 && am && !any_alpha)
        for (size_t i = 0; i < (size_t)w * (size_t)h; ++i) out[i*4+3] = 255;
    *w_out = w; *h_out = h;
    return out;
}

/* ---------------------------------------------------------- PNG encode --- */

typedef struct { unsigned char* p; size_t n, cap; int oom; } MemOut;

static void mem_write(png_structp png, png_bytep data, png_size_t n)
{
    MemOut* m = (MemOut*)png_get_io_ptr(png);
    if (m->oom) return;
    if (m->n + n > m->cap) {
        size_t nc = m->cap ? m->cap * 2 : 65536;
        while (nc < m->n + n) nc *= 2;
        unsigned char* np = realloc(m->p, nc);
        if (!np) { m->oom = 1; return; }
        m->p = np; m->cap = nc;
    }
    memcpy(m->p + m->n, data, n);
    m->n += n;
}
static void mem_flush(png_structp png) { (void)png; }

unsigned char* clipimage_png_encode(const unsigned char* rgba, int w, int h,
                                    size_t* out_len)
{
    if (!rgba || w <= 0 || h <= 0) return NULL;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return NULL;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_write_struct(&png, NULL); return NULL; }
    MemOut m = { 0 };
    png_bytep* volatile rows = NULL;
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        free((void*)rows); free(m.p);
        return NULL;
    }
    png_set_write_fn(png, &m, mem_write, mem_flush);
    png_set_IHDR(png, info, (png_uint_32)w, (png_uint_32)h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, 6);
    png_write_info(png, info);
    rows = malloc((size_t)h * sizeof *rows);
    if (!rows) png_error(png, "out of memory");
    for (int y = 0; y < h; ++y) rows[y] = (png_bytep)(rgba + (size_t)y * (size_t)w * 4);
    png_write_image(png, rows);
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    free((void*)rows);
    if (m.oom) { free(m.p); return NULL; }
    *out_len = m.n;
    return m.p;
}

/* ------------------------------------------------------------ platforms --- */

#if defined(_WIN32)

static unsigned char* copy_global(HANDLE hg, size_t* n)
{
    SIZE_T sz = GlobalSize(hg);
    if (sz == 0 || sz > CLIPIMAGE_MAX_BYTES) return NULL;
    const void* src = GlobalLock(hg);
    if (!src) return NULL;
    unsigned char* out = malloc(sz);
    if (out) memcpy(out, src, sz);
    GlobalUnlock(hg);
    *n = sz;
    return out;
}

unsigned char* clipboard_image_png(size_t* out_len)
{
    if (!OpenClipboard(NULL)) return NULL;
    unsigned char* result = NULL;
    size_t n = 0;

    /* Browsers, Office and the Snipping Tool also offer real PNG bytes:
     * lossless, and they keep transparency. */
    UINT cf_png = RegisterClipboardFormatA("PNG");
    HANDLE hg;
    if (cf_png && (hg = GetClipboardData(cf_png)) != NULL) {
        unsigned char* raw = copy_global(hg, &n);
        if (raw && clipimage_is_png(raw, n)) { result = raw; *out_len = n; }
        else free(raw);
    }
    if (!result) {
        UINT fmts[2] = { CF_DIBV5, CF_DIB };
        for (int i = 0; i < 2 && !result; ++i) {
            if ((hg = GetClipboardData(fmts[i])) == NULL) continue;
            unsigned char* dib = copy_global(hg, &n);
            if (!dib) continue;
            int w = 0, h = 0;
            unsigned char* rgba = clipimage_dib_to_rgba(dib, n, &w, &h);
            free(dib);
            if (!rgba) continue;
            result = clipimage_png_encode(rgba, w, h, out_len);
            free(rgba);
        }
    }
    CloseClipboard();
    return result;
}

#elif !defined(__APPLE__)

/* Run argv (no shell), collect its stdout up to the size cap, give up after
 * `timeout_ms`. NULL if it cannot run, fails, or prints nothing. */
static unsigned char* run_capture(const char* const argv[], size_t* out_len, int timeout_ms)
{
    int fds[2];
    if (pipe(fds) != 0) return NULL;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, fds[0]);
    posix_spawn_file_actions_addclose(&fa, fds[1]);
    pid_t pid;
    int rc = posix_spawnp(&pid, argv[0], &fa, NULL, (char* const*)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[1]);
    if (rc != 0) { close(fds[0]); return NULL; }

    unsigned char* buf = NULL;
    size_t n = 0, cap = 0;
    int ok = 1;
    struct timespec t0;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000;
        if (elapsed >= timeout_ms) { ok = 0; break; }
        struct pollfd p = { fds[0], POLLIN, 0 };
        int pr = poll(&p, 1, (int)(timeout_ms - elapsed));
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) { ok = 0; break; }
        if (n + 65536 > cap) {
            size_t nc = cap ? cap * 2 : 262144;
            if (nc > CLIPIMAGE_MAX_BYTES + 65536) nc = CLIPIMAGE_MAX_BYTES + 65536;
            if (nc <= n) { ok = 0; break; }            /* over the cap */
            unsigned char* nb = realloc(buf, nc);
            if (!nb) { ok = 0; break; }
            buf = nb; cap = nc;
        }
        ssize_t got = read(fds[0], buf + n, cap - n);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) break;
        n += (size_t)got;
    }
    close(fds[0]);
    if (!ok) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!ok || !WIFEXITED(st) || WEXITSTATUS(st) != 0 || n == 0) { free(buf); return NULL; }
    *out_len = n;
    return buf;
}

unsigned char* clipboard_image_png(size_t* out_len)
{
    static const char* const wl[] = { "wl-paste", "--no-newline", "--type", "image/png", NULL };
    static const char* const xc[] = { "xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL };
    const char* wayland = getenv("WAYLAND_DISPLAY");
    const char* const* order[2] = { (wayland && *wayland) ? wl : xc, (wayland && *wayland) ? xc : wl };
    for (int i = 0; i < 2; ++i) {
        size_t n = 0;
        unsigned char* d = run_capture(order[i], &n, 3000);
        if (d && clipimage_is_png(d, n)) { *out_len = n; return d; }
        free(d);
    }
    return NULL;
}

#endif
