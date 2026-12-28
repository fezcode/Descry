#include "image.h"

#include <png.h>
#include <jpeglib.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* nanosvg is header-only; the IMPLEMENTATION lives in icons.c, so here we
 * include the headers WITHOUT the impl macros — declarations only, no
 * duplicate symbols at link time. */
#include "nanosvg.h"
#include "nanosvgrast.h"

#include "anim.h"
#include "svg_extra.h"

#if defined(_WIN32)
  #include <windows.h>
  #include <wininet.h>
#endif

/* ----------------------------------------------------------------------- *
 * Cache entry / job model
 *
 * Entries are append-only until image_cache_destroy, so a pointer handed to
 * the download worker stays valid for the worker's lifetime. Only the main
 * (render) thread traverses/extends the entry list; the worker touches just
 * the single entry carried by its job, and communicates back through the
 * atomic `state`. SDL textures are created exclusively on the main thread.
 * ----------------------------------------------------------------------- */

typedef enum {
    ST_READY,        /* tex valid */
    ST_LOADING,      /* URL fetch in flight (or queued) */
    ST_DOWNLOADED,   /* bytes on disk at temp_path, awaiting main-thread decode */
    ST_FAILED,       /* gave up */
} EntryState;

typedef struct ImageEntry {
    char*               key;        /* original src: local path or URL */
    char*               temp_path;  /* URL only: on-disk cache file */
    SDL_Texture*        tex;
    int                 w, h;
    SDL_atomic_t        state;      /* EntryState, shared with worker */
    int                 is_url;
    int                 why;        /* ST_FAILED: the IMG_* status to report */
    /* Animated pictures only (NULL = a still, or played to its end). */
    Anim*               anim;
    int                 plays_left; /* loops still to go, 0 = for ever */
    Uint32              due;        /* tick at which the next frame shows */
    Uint32              drawn;      /* frame serial it was last on screen */
    struct ImageEntry*  next;
} ImageEntry;

typedef struct Job {
    ImageEntry*  entry;             /* stable pointer (never freed pre-destroy) */
    char*        url;
    char*        temp_path;
    struct Job*  next;
} Job;

struct ImageCache {
    SDL_Renderer* renderer;
    ImageEntry*   head;

    SDL_Thread*   worker;
    SDL_mutex*    lock;
    SDL_cond*     cond;
    Job*          jobs_head;
    Job*          jobs_tail;
    int           shutting_down;
    Uint32        wake_event;       /* user event type used to wake the loop */
    int           remote;           /* fetch http(s) images (setting remote_images) */
    Uint32        serial;           /* bumped by image_cache_begin_frame */
};

/* ----------------------------------------------------------------------- *
 * PNG / JPEG decoders (unchanged) — return malloc'd RGBA (R,G,B,A bytes).
 * ----------------------------------------------------------------------- */

/* Upper bounds on what a decoder will allocate for. A hostile header can
 * declare 100000x100000 in a few bytes; GPUs top out at 16384 a side anyway,
 * and 40 Mpx (160 MB of RGBA) is well past any photo worth previewing. */
#define IMG_MAX_SIDE   16384u
#define IMG_MAX_PIXELS (40u * 1000u * 1000u)

static unsigned char* load_png(const char* path, int* w, int* h)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    png_byte header[8];
    if (fread(header, 1, 8, fp) != 8 ||
        png_sig_cmp(header, 0, 8) != 0) { fclose(fp); return NULL; }

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return NULL; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(fp); return NULL; }

    /* volatile: assigned after setjmp and read after longjmp. */
    unsigned char* volatile pixels = NULL;
    png_bytep* volatile rows = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free((void*)pixels); free((void*)rows);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return NULL;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    {
        png_uint_32 pw = png_get_image_width(png, info);
        png_uint_32 ph = png_get_image_height(png, info);
        /* A few bytes of header can claim any size; refuse anything we
         * would not show anyway before allocating for it. */
        if (pw == 0 || ph == 0 || pw > IMG_MAX_SIDE || ph > IMG_MAX_SIDE ||
            (uint64_t)pw * ph > IMG_MAX_PIXELS)
            png_error(png, "image too large");
        *w = (int)pw; *h = (int)ph;
    }

    int color_type = png_get_color_type(png, info);
    int bit_depth  = png_get_bit_depth(png, info);

    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8)
        png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color_type == PNG_COLOR_TYPE_RGB ||
        color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);

    png_read_update_info(png, info);
    int row_size = (int)png_get_rowbytes(png, info);
    if (row_size <= 0 || (size_t)row_size < (size_t)(*w) * 4)
        png_error(png, "unexpected row size");
    pixels = malloc((size_t)(*h) * row_size);
    rows   = malloc((size_t)(*h) * sizeof(png_bytep));
    if (!pixels || !rows) png_error(png, "out of memory");
    for (int y = 0; y < *h; ++y) rows[y] = pixels + (size_t)y * row_size;
    png_read_image(png, rows);
    free((void*)rows); rows = NULL;

    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);
    return pixels;
}

struct jpeg_err_jmp {
    struct jpeg_error_mgr pub;
    jmp_buf               jmp;
};

static void jpeg_err_exit(j_common_ptr cinfo)
{
    longjmp(((struct jpeg_err_jmp*)cinfo->err)->jmp, 1);
}

static unsigned char* load_jpg(const char* path, int* w, int* h)
{
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_err_jmp           err;
    /* volatile: assigned after setjmp and read after longjmp. */
    unsigned char* volatile       pixels = NULL;
    JSAMPLE* volatile             row    = NULL;

    cinfo.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jpeg_err_exit;
    if (setjmp(err.jmp)) {
        free((void*)pixels); free((void*)row);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return NULL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    if (cinfo.image_width == 0 || cinfo.image_height == 0 ||
        cinfo.image_width > IMG_MAX_SIDE || cinfo.image_height > IMG_MAX_SIDE ||
        (uint64_t)cinfo.image_width * cinfo.image_height > IMG_MAX_PIXELS)
        longjmp(err.jmp, 1);
    jpeg_start_decompress(&cinfo);

    *w = (int)cinfo.output_width;
    *h = (int)cinfo.output_height;
    int comps = cinfo.output_components;

    pixels = malloc((size_t)(*w) * (*h) * 4);
    row    = malloc((size_t)(*w) * comps);
    if (!pixels || !row || comps < 1) longjmp(err.jmp, 1);

    int y = 0;
    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPLE* rp = row;
        jpeg_read_scanlines(&cinfo, &rp, 1);
        unsigned char* dst = pixels + (size_t)y * (*w) * 4;
        for (int x = 0; x < *w; ++x) {
            dst[x*4 + 0] = row[x*comps + 0];
            dst[x*4 + 1] = comps >= 2 ? row[x*comps + 1] : row[x*comps + 0];
            dst[x*4 + 2] = comps >= 3 ? row[x*comps + 2] : row[x*comps + 0];
            dst[x*4 + 3] = 0xFF;
        }
        y++;
    }
    free((void*)row); row = NULL;

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);
    return pixels;
}

/* Read a whole file. Caller frees. NUL-terminated so parsers that want a
 * C string (nanosvg) can take it as-is. */
static char* slurp(const char* path, size_t* out_n)
{
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    /* 32 MB is far past any sane document and keeps a corrupt/hostile file
     * from asking for an allocation we cannot serve. */
    if (sz < 0 || sz > 32L * 1024 * 1024) { fclose(f); return NULL; }
    rewind(f);
    char* buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = 0;
    *out_n = n;
    return buf;
}

/* SVG → malloc'd RGBA. nanosvg renders vector shapes only: it ignores
 * <script>, CSS, and external references, so there's no remote code
 * execution or hidden network fetch from rasterizing untrusted SVG.
 *
 * It also ignores <text>, <image> and <clipPath>, which between them are most
 * of a README badge — svg_extra.c does a second pass over the same source and
 * composites those onto the buffer nanosvg hands back. */
static unsigned char* load_svg(const char* path, int* w, int* h)
{
    size_t src_n = 0;
    char* src = slurp(path, &src_n);
    if (!src) return NULL;

    /* nsvgParse writes into the string it is given, so it gets the copy. */
    char* scratch = malloc(src_n + 1);
    if (!scratch) { free(src); return NULL; }
    memcpy(scratch, src, src_n + 1);
    NSVGimage* img = nsvgParse(scratch, "px", 96.0f);
    free(scratch);
    if (!img) { free(src); return NULL; }

    SvgExtra* extra = svg_extra_parse(src, src_n);
    free(src);

    /* Range-check before converting: width="1e40" or NaN is undefined
     * behaviour as an int cast. */
    int iw = (img->width  >= 1.0f && img->width  < 1e7f) ? (int)(img->width  + 0.5f) : 0;
    int ih = (img->height >= 1.0f && img->height < 1e7f) ? (int)(img->height + 0.5f) : 0;
    /* Some SVGs declare only a viewBox and no width/height → nanosvg leaves
     * width/height 0. Fall back to a sane default canvas. */
    if (iw <= 0 || ih <= 0) { iw = 512; ih = 512; }
    /* Clamp absurd sizes so a malformed viewBox can't ask for gigabytes. */
    const int MAXDIM = 4096;
    float scale = 1.0f;
    if (iw > MAXDIM || ih > MAXDIM) {
        scale = (float)MAXDIM / (iw > ih ? iw : ih);
        iw = (int)(iw * scale);
        ih = (int)(ih * scale);
        if (iw <= 0) iw = 1;
        if (ih <= 0) ih = 1;
    }

    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) { nsvgDelete(img); svg_extra_free(extra); return NULL; }

    unsigned char* px = calloc((size_t)iw * ih * 4, 1);
    if (!px) {
        nsvgDeleteRasterizer(rast); nsvgDelete(img); svg_extra_free(extra);
        return NULL;
    }

    nsvgRasterize(rast, img, 0, 0, scale, px, iw, ih, iw * 4);
    nsvgDeleteRasterizer(rast);
    nsvgDelete(img);

    /* No un-premultiply pass here: nsvgRasterize ends with its own
     * nsvg__unpremultiplyAlpha + defringe, so what it hands back is already
     * the straight alpha SDL_BLENDMODE_BLEND wants. Dividing by alpha a
     * second time inflated every antialiased edge pixel — for an ordinary
     * logo it tinted the fringe, and on a badge it pushed the channels past
     * 255 and wrapped them (a cyan gopher came out green). */
    if (!svg_extra_empty(extra))
        svg_extra_render(extra, px, iw, ih, scale);
    svg_extra_free(extra);

    *w = iw; *h = ih;
    return px;
}

static SDL_Texture* upload(SDL_Renderer* r, const unsigned char* px, int w, int h)
{
    /* RGBA byte order in our buffer matches SDL_PIXELFORMAT_ABGR8888 on
     * little-endian. (Byte 0 = R, 1 = G, 2 = B, 3 = A.) */
    SDL_Texture* tex = SDL_CreateTexture(r,
        SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
    if (!tex) return NULL;
    SDL_UpdateTexture(tex, NULL, px, w * 4);
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    return tex;
}

static int has_ext(const char* path, const char* ext)
{
    size_t pn = strlen(path), en = strlen(ext);
    if (pn < en) return 0;
    for (size_t i = 0; i < en; ++i) {
        char p = path[pn - en + i], e = ext[i];
        if (p >= 'A' && p <= 'Z') p = (char)(p - 'A' + 'a');
        if (p != e) return 0;
    }
    return 1;
}

/* ----------------------------------------------------------------------- *
 * Format detection: by content, so a WebP saved as x.png or a URL with no
 * extension still decodes; the extension decides only when that says nothing
 * (an SVG with a long comment before its <svg> tag).
 * ----------------------------------------------------------------------- */

typedef enum { FMT_UNKNOWN, FMT_PNG, FMT_JPG, FMT_SVG, FMT_ANIM, FMT_BMP } ImgFmt;

static ImgFmt fmt_from_ext(const char* path)
{
    if (has_ext(path, ".png"))                          return FMT_PNG;
    if (has_ext(path, ".jpg") || has_ext(path, ".jpeg")) return FMT_JPG;
    if (has_ext(path, ".svg"))                          return FMT_SVG;
    return FMT_UNKNOWN;
}

static ImgFmt fmt_sniff(const char* path)
{
    FILE* f = fopen(path, "rb");
    if (!f) return FMT_UNKNOWN;
    unsigned char b[256];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G')
        return FMT_PNG;
    if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
        return FMT_JPG;
    if (anim_is_webp(b, n) || anim_is_gif(b, n))
        return FMT_ANIM;
    if (n >= 30 && b[0] == 'B' && b[1] == 'M')
        return FMT_BMP;
    /* SVG: an "<svg" tag within the first chunk (skips any XML prolog / BOM). */
    for (size_t i = 0; i + 4 <= n; ++i) {
        if (b[i] == '<' &&
            (b[i+1] == 's' || b[i+1] == 'S') &&
            (b[i+2] == 'v' || b[i+2] == 'V') &&
            (b[i+3] == 'g' || b[i+3] == 'G'))
            return FMT_SVG;
    }
    return FMT_UNKNOWN;
}

static ImgFmt fmt_of(const char* path)
{
    ImgFmt f = fmt_sniff(path);
    return f != FMT_UNKNOWN ? f : fmt_from_ext(path);
}

/* BMP through SDL. The size is checked first, before SDL allocates for it. */
static unsigned char* load_bmp(const char* path, int* w, int* h)
{
    size_t n = 0;
    unsigned char* d = (unsigned char*)slurp(path, &n);
    if (!d) return NULL;
    unsigned char* px = NULL;
    if (n >= 54) {
        #define LE32(p) ((uint32_t)(p)[0] | (uint32_t)(p)[1] << 8 | \
                         (uint32_t)(p)[2] << 16 | (uint32_t)(p)[3] << 24)
        uint32_t iw = LE32(d + 18), ih = LE32(d + 22);
        #undef LE32
        if (ih > 0x80000000u) ih = 0u - ih;             /* top-down rows */
        if (iw > 0 && ih > 0 && iw <= IMG_MAX_SIDE && ih <= IMG_MAX_SIDE &&
            (uint64_t)iw * ih <= IMG_MAX_PIXELS)
        {
            SDL_Surface* s = SDL_LoadBMP_RW(SDL_RWFromConstMem(d, (int)n), 1);
            SDL_Surface* c = s ? SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0) : NULL;
            if (c && (px = malloc((size_t)c->w * c->h * 4)) != NULL) {
                for (int y = 0; y < c->h; ++y)
                    memcpy(px + (size_t)y * c->w * 4,
                           (unsigned char*)c->pixels + (size_t)y * c->pitch,
                           (size_t)c->w * 4);
                *w = c->w; *h = c->h;
            }
            SDL_FreeSurface(c);
            SDL_FreeSurface(s);
        }
    }
    free(d);
    return px;
}

/* GIF and WebP. Uploads the first frame; when there are more, the decoder
 * stays open in the entry for image_cache_play. */
static SDL_Texture* load_anim(SDL_Renderer* r, ImageEntry* e, const char* path)
{
    size_t n = 0;
    unsigned char* data = (unsigned char*)slurp(path, &n);
    if (!data) return NULL;
    Anim* a = anim_open(data, n, IMG_MAX_SIDE, IMG_MAX_PIXELS);
    if (!a) { free(data); return NULL; }
    int delay = 0;
    const unsigned char* px = anim_next(a, &delay);
    SDL_Texture* tex = px ? upload(r, px, anim_width(a), anim_height(a)) : NULL;
    if (tex) {
        e->w = anim_width(a);
        e->h = anim_height(a);
        if (anim_frames(a) > 1) {
            e->anim       = a;
            e->plays_left = anim_loops(a);
            /* Start on a shared 50 ms beat, so several pictures with the same
             * frame time change together and cost one redraw, not one each. */
            Uint32 now = SDL_GetTicks();
            e->due = now + (50 - now % 50) + (Uint32)delay;
            a = NULL;
        }
    }
    anim_close(a);
    return tex;
}

/* Decode the file at `path` into e->tex / e->w / e->h; on failure e->why
 * says what went wrong. */
static SDL_Texture* decode_file(SDL_Renderer* r, ImageEntry* e, const char* path)
{
    unsigned char* px = NULL;
    int iw = 0, ih = 0;
    /* Regular files only: a FIFO or device named x.png would block the UI
     * thread forever in fopen/fread. */
    struct stat st;
    e->why = IMG_MISSING;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return NULL;
    e->why = IMG_FAILED;
    switch (fmt_of(path)) {
        case FMT_PNG: px = load_png(path, &iw, &ih); break;
        case FMT_JPG: px = load_jpg(path, &iw, &ih); break;
        case FMT_SVG: px = load_svg(path, &iw, &ih); break;
        case FMT_BMP: px = load_bmp(path, &iw, &ih); break;
        case FMT_ANIM: return e->tex = load_anim(r, e, path);
        default: e->why = IMG_UNSUPPORTED; break;
    }
    SDL_Texture* tex = px ? upload(r, px, iw, ih) : NULL;
    free(px);
    if (tex) { e->w = iw; e->h = ih; }
    return e->tex = tex;
}

/* ----------------------------------------------------------------------- *
 * URL helpers + disk cache pathing
 * ----------------------------------------------------------------------- */

static int is_http_url(const char* s)
{
    return strncmp(s, "http://", 7) == 0 || strncmp(s, "https://", 8) == 0;
}

static const char* temp_dir(void)
{
#if defined(_WIN32)
    const char* t = getenv("TEMP");
    if (!t || !t[0]) t = getenv("TMP");
    if (!t || !t[0]) t = ".";
    return t;
#else
    const char* t = getenv("TMPDIR");
    if (!t || !t[0]) t = "/tmp";
    return t;
#endif
}

static void ensure_cache_dir(char* out, size_t cap)
{
    const char* t = temp_dir();
#if defined(_WIN32)
    snprintf(out, cap, "%s\\descry_cache", t);
    CreateDirectoryA(out, NULL);
#else
    snprintf(out, cap, "%s/descry_cache", t);
    mkdir(out, 0755);
#endif
}

static unsigned long long fnv1a(const char* s)
{
    unsigned long long h = 1469598103934665603ULL;
    for (; *s; ++s) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

/* Lowercased known-image extension from the URL path (ignoring ?query/#frag),
 * or "" if none recognized (decoder will sniff). */
static void url_ext(const char* url, char* out, size_t cap)
{
    out[0] = 0;
    const char* end = url + strlen(url);
    for (const char* p = url; p < end; ++p)
        if (*p == '?' || *p == '#') { end = p; break; }
    const char* dot = NULL; const char* slash = NULL;
    for (const char* p = url; p < end; ++p) {
        if (*p == '.') dot = p;
        else if (*p == '/') slash = p;
    }
    if (dot && (!slash || dot > slash)) {
        size_t n = (size_t)(end - dot);
        if (n > 0 && n < cap) {
            for (size_t i = 0; i < n; ++i) {
                char c = dot[i];
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                out[i] = c;
            }
            out[n] = 0;
        }
    }
    if (!(strcmp(out, ".png") == 0 || strcmp(out, ".jpg") == 0 ||
          strcmp(out, ".jpeg") == 0 || strcmp(out, ".svg") == 0))
        out[0] = 0;
}

static char* build_cache_path(const char* url)
{
    char dir[1024];
    ensure_cache_dir(dir, sizeof dir);
    char ext[16];
    url_ext(url, ext, sizeof ext);
    unsigned long long h = fnv1a(url);
    char path[1280];
#if defined(_WIN32)
    snprintf(path, sizeof path, "%s\\%016llx%s", dir, h, ext);
#else
    snprintf(path, sizeof path, "%s/%016llx%s", dir, h, ext);
#endif
    return strdup(path);
}

static int file_exists(const char* p)
{
    FILE* f = fopen(p, "rb");
    if (f) { fclose(f); return 1; }
    return 0;
}

/* Download `url` to `out_path` (via a .part temp + atomic rename, so a file
 * that exists is always complete). GET only — no script execution, ever.
 * Returns 0 on success. Without WinINet (non-Windows) remote images are
 * unsupported and this always fails. */
static int download_url(const char* url, const char* out_path)
{
#if defined(_WIN32)
    HINTERNET hi = InternetOpenA("Descry/1.0", INTERNET_OPEN_TYPE_PRECONFIG,
                                 NULL, NULL, 0);
    if (!hi) return -1;

    DWORD timeout = 10000;   /* 10s connect + receive */
    InternetSetOptionA(hi, INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof timeout);
    InternetSetOptionA(hi, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof timeout);

    /* NO_AUTH: never answer an auth challenge with the user's Windows
     * credentials (WinINet would, silently, for intranet-zone hosts).
     * NO_COOKIES: an image fetch carries no session from the browser. */
    DWORD flags = INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_CACHE_WRITE |
                  INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_AUTH |
                  INTERNET_FLAG_NO_COOKIES;
    HINTERNET h = InternetOpenUrlA(hi, url, NULL, 0, flags, 0);
    if (!h) { InternetCloseHandle(hi); return -1; }

    char part[1280];
    snprintf(part, sizeof part, "%s.part", out_path);
    FILE* f = fopen(part, "wb");
    if (!f) { InternetCloseHandle(h); InternetCloseHandle(hi); return -1; }

    const size_t MAX_BYTES = 25u * 1024 * 1024;   /* 25 MB cap */
    char buf[16384];
    DWORD got = 0;
    size_t total = 0;
    int ok = 1;
    while (InternetReadFile(h, buf, sizeof buf, &got) && got > 0) {
        total += got;
        if (total > MAX_BYTES)            { ok = 0; break; }
        if (fwrite(buf, 1, got, f) != got){ ok = 0; break; }
    }
    fclose(f);
    InternetCloseHandle(h);
    InternetCloseHandle(hi);

    if (!ok || total == 0) { remove(part); return -1; }
    remove(out_path);                       /* clear any stale file */
    if (rename(part, out_path) != 0) { remove(part); return -1; }
    return 0;
#else
    (void)url; (void)out_path;
    return -1;
#endif
}

/* ----------------------------------------------------------------------- *
 * Background download worker
 * ----------------------------------------------------------------------- */

static int worker_main(void* ud)
{
    ImageCache* c = (ImageCache*)ud;
    for (;;) {
        SDL_LockMutex(c->lock);
        while (!c->shutting_down && !c->jobs_head)
            SDL_CondWait(c->cond, c->lock);
        if (c->shutting_down) { SDL_UnlockMutex(c->lock); break; }
        Job* j = c->jobs_head;
        c->jobs_head = j->next;
        if (!c->jobs_head) c->jobs_tail = NULL;
        SDL_UnlockMutex(c->lock);

        int rc = download_url(j->url, j->temp_path);
        SDL_AtomicSet(&j->entry->state, rc == 0 ? ST_DOWNLOADED : ST_FAILED);

        /* Wake the (possibly idle) main loop so it re-renders and decodes. */
        if (c->wake_event != (Uint32)-1) {
            SDL_Event ev;
            SDL_zero(ev);
            ev.type = c->wake_event;
            SDL_PushEvent(&ev);
        }

        free(j->url); free(j->temp_path); free(j);
    }
    return 0;
}

static void enqueue_job(ImageCache* c, ImageEntry* e,
                        const char* url, const char* temp)
{
    Job* j = calloc(1, sizeof *j);
    j->entry     = e;
    j->url       = strdup(url);
    j->temp_path = strdup(temp);
    SDL_LockMutex(c->lock);
    if (c->jobs_tail) c->jobs_tail->next = j; else c->jobs_head = j;
    c->jobs_tail = j;
    SDL_CondSignal(c->cond);
    SDL_UnlockMutex(c->lock);
}

/* ----------------------------------------------------------------------- *
 * Public API
 * ----------------------------------------------------------------------- */

ImageCache* image_cache_create(SDL_Renderer* r)
{
    ImageCache* c = calloc(1, sizeof *c);
    c->renderer   = r;
    c->lock       = SDL_CreateMutex();
    c->cond       = SDL_CreateCond();
    c->wake_event = SDL_RegisterEvents(1);   /* (Uint32)-1 if unavailable */
    c->remote     = 1;
    c->worker     = SDL_CreateThread(worker_main, "descry-img", c);
    return c;
}

void image_cache_set_remote(ImageCache* c, int on)
{
    if (c) c->remote = on ? 1 : 0;
}

void image_cache_destroy(ImageCache* c)
{
    if (!c) return;
    if (c->worker) {
        SDL_LockMutex(c->lock);
        c->shutting_down = 1;
        SDL_CondSignal(c->cond);
        SDL_UnlockMutex(c->lock);
        SDL_WaitThread(c->worker, NULL);
    }
    for (Job* j = c->jobs_head; j; ) {
        Job* n = j->next;
        free(j->url); free(j->temp_path); free(j);
        j = n;
    }
    for (ImageEntry* e = c->head; e; ) {
        ImageEntry* n = e->next;
        free(e->key);
        free(e->temp_path);
        if (e->tex) SDL_DestroyTexture(e->tex);
        anim_close(e->anim);
        free(e);
        e = n;
    }
    if (c->cond) SDL_DestroyCond(c->cond);
    if (c->lock) SDL_DestroyMutex(c->lock);
    free(c);
}

SDL_Texture* image_cache_get(ImageCache* c, const char* src,
                             int* w, int* h, int* status)
{
    int dummy_status;
    if (!status) status = &dummy_status;

    for (ImageEntry* e = c->head; e; e = e->next) {
        if (strcmp(e->key, src) != 0) continue;
        int st = SDL_AtomicGet(&e->state);
        if (st == ST_READY)   { *w = e->w; *h = e->h; *status = IMG_READY; return e->tex; }
        if (st == ST_FAILED)  { *status = e->why;      return NULL; }
        if (st == ST_LOADING) { *status = IMG_LOADING; return NULL; }
        /* ST_DOWNLOADED: bytes are on disk; decode + upload on this (main)
         * thread now. */
        SDL_Texture* tex = decode_file(c->renderer, e, e->temp_path);
        if (tex) {
            SDL_AtomicSet(&e->state, ST_READY);
            *w = e->w; *h = e->h; *status = IMG_READY;
            return tex;
        }
        SDL_AtomicSet(&e->state, ST_FAILED);
        *status = e->why;
        return NULL;
    }

    /* New entry. */
    ImageEntry* e = calloc(1, sizeof *e);
    e->key    = strdup(src);
    e->is_url = is_http_url(src);
    e->why    = IMG_FAILED;
    e->drawn  = c->serial - 1;      /* not on screen yet */
    e->next   = c->head;
    c->head   = e;

    if (!e->is_url) {
        /* Local file: decode synchronously, exactly like before. */
        SDL_Texture* tex = decode_file(c->renderer, e, src);
        if (tex) {
            SDL_AtomicSet(&e->state, ST_READY);
            *w = e->w; *h = e->h; *status = IMG_READY;
            return tex;
        }
        SDL_AtomicSet(&e->state, ST_FAILED);
        *status = e->why;
        return NULL;
    }

    /* Remote URL. Only Windows has a downloader; elsewhere the cache folder
     * could only hold files someone else planted, so don't look in it. */
#if !defined(_WIN32)
    SDL_AtomicSet(&e->state, ST_FAILED);
    *status = IMG_FAILED;
    return NULL;
#endif
    if (!c->remote) {
        SDL_AtomicSet(&e->state, ST_FAILED);
        *status = IMG_FAILED;
        return NULL;
    }
    /* Reuse a prior on-disk download if present, else queue one. */
    e->temp_path = build_cache_path(src);
    if (file_exists(e->temp_path)) {
        SDL_AtomicSet(&e->state, ST_DOWNLOADED);
    } else {
        SDL_AtomicSet(&e->state, ST_LOADING);
        enqueue_job(c, e, src, e->temp_path);
    }
    *status = IMG_LOADING;
    return NULL;
}

/* ----------------------------------------------------------------------- *
 * Animated images
 * ----------------------------------------------------------------------- */

void image_cache_begin_frame(ImageCache* c)
{
    if (c) c->serial++;
}

void image_cache_play(ImageCache* c, const char* src)
{
    ImageEntry* e = c->head;
    while (e && strcmp(e->key, src) != 0) e = e->next;
    if (!e || SDL_AtomicGet(&e->state) != ST_READY || !e->anim) return;
    e->drawn = c->serial;

    Uint32 now  = SDL_GetTicks();
    Sint32 late = (Sint32)(now - e->due);
    if (late < 0) return;

    int delay = 0;
    const unsigned char* px = anim_next(e->anim, &delay);
    if (!px && e->plays_left != 1) {            /* the end: go round again */
        if (e->plays_left > 1) e->plays_left--;
        anim_rewind(e->anim);
        px = anim_next(e->anim, &delay);
    }
    if (!px) {                                  /* played out: rest here */
        anim_close(e->anim);
        e->anim = NULL;
        return;
    }
    SDL_UpdateTexture(e->tex, NULL, px, e->w * 4);
    /* Keep to the beat, but after a pause (scrolled away, minimized, a slow
     * frame) carry on from here instead of racing to catch up. */
    e->due = late < delay ? e->due + (Uint32)delay : now + (Uint32)delay;
}

int image_cache_next_due(const ImageCache* c)
{
    if (!c) return -1;
    Uint32 now  = SDL_GetTicks();
    int    best = -1;
    for (const ImageEntry* e = c->head; e; e = e->next) {
        if (!e->anim || e->drawn != c->serial) continue;
        Sint32 left = (Sint32)(e->due - now);
        if (left < 0) left = 0;
        if (best < 0 || left < best) best = left;
    }
    return best;
}
