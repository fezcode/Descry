/* anim.c -- frame-by-frame GIF and WebP decoding. See anim.h.
 *
 * WebP goes through libwebp's animation decoder. GIF is decoded here: the
 * format is small, and nothing already linked reads it. Both take untrusted
 * files, so every read is bounds-checked against the buffer. */
#include "anim.h"

#include <stdlib.h>
#include <string.h>

#include <webp/decode.h>
#include <webp/demux.h>

struct Anim {
    unsigned char* data;
    size_t         n;
    int            w, h;
    int            frames;
    int            loops;

    /* WebP */
    WebPAnimDecoder* webp;
    int              last_ts;

    /* GIF */
    size_t         start;       /* first block after the global palette */
    size_t         pos;         /* read position */
    size_t         gct;         /* offset of the global palette, 0 = none */
    int            gct_n;
    unsigned char* canvas;
    unsigned char* saved;       /* canvas before a "restore previous" frame */
    int            disposal;    /* how to clear the frame now on the canvas */
    int            fx, fy, fw, fh;   /* its rectangle, clipped to the canvas */
};

/* Browsers play frames that ask for 10 ms or less at 100 ms: such files were
 * made when nothing could keep up, and expect to be slowed down. */
static int sane_delay(int ms) { return ms <= 10 ? 100 : ms; }

int anim_is_gif(const unsigned char* d, size_t n)
{
    return n >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0);
}

int anim_is_webp(const unsigned char* d, size_t n)
{
    return n >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0;
}

/* ------------------------------------------------------------------ GIF -- */

static int u16le(const unsigned char* p) { return p[0] | (p[1] << 8); }

/* Step over a chain of length-prefixed sub-blocks. */
static size_t skip_blocks(const Anim* a, size_t p)
{
    while (p < a->n && a->data[p] != 0) p += (size_t)a->data[p] + 1;
    return p < a->n ? p + 1 : a->n;
}

/* Step over an image descriptor at `p` (just past the 0x2C) with its palette
 * and pixel data. */
static size_t skip_image(const Anim* a, size_t p)
{
    if (a->n - p < 10) return a->n;
    int flags = a->data[p + 8];
    p += 9;
    if (flags & 0x80) p += (size_t)3 << ((flags & 7) + 1);
    if (p >= a->n) return a->n;
    return skip_blocks(a, p + 1);           /* +1: LZW code size */
}

/* Count the frames and find the loop count without decoding anything. */
static void gif_scan(Anim* a)
{
    size_t p = a->start;
    a->frames = 0;
    a->loops  = 1;
    while (p < a->n) {
        int c = a->data[p++];
        if (c == 0x2C) {
            if (a->n - p < 10) break;
            a->frames++;
            p = skip_image(a, p);
        } else if (c == 0x21) {
            if (p >= a->n) break;
            int label = a->data[p++];
            /* NETSCAPE2.0 / ANIMEXTS1.0: 11-byte name, then 03 01 lo hi. */
            if (label == 0xFF && a->n - p >= 16 && a->data[p] == 11 &&
                (memcmp(a->data + p + 1, "NETSCAPE2.0", 11) == 0 ||
                 memcmp(a->data + p + 1, "ANIMEXTS1.0", 11) == 0) &&
                a->data[p + 12] == 3 && a->data[p + 13] == 1)
            {
                int again = u16le(a->data + p + 14);   /* repeats after the first */
                a->loops = again ? again + 1 : 0;
            }
            p = skip_blocks(a, p);
        } else if (c == 0x3B) {
            break;
        }                                   /* anything else: stray padding */
    }
}

static int gif_open(Anim* a)
{
    if (a->n < 13) return 0;
    a->w = u16le(a->data + 6);
    a->h = u16le(a->data + 8);
    int flags = a->data[10];
    a->start = 13;
    if (flags & 0x80) {
        a->gct   = 13;
        a->gct_n = 1 << ((flags & 7) + 1);
        a->start += (size_t)a->gct_n * 3;
        if (a->start > a->n) return 0;
    }
    gif_scan(a);
    a->pos = a->start;
    return a->frames > 0;
}

/* Reads LZW codes out of the sub-block chain, least significant bit first. */
typedef struct {
    const unsigned char* d;
    size_t   n, p;
    unsigned left;              /* bytes left in the current sub-block */
    uint32_t bits;
    int      nbits;
    int      done;
} GifBits;

static int gif_code(GifBits* b, int size)
{
    while (b->nbits < size) {
        if (b->left == 0) {
            if (b->done || b->p >= b->n || b->d[b->p] == 0) { b->done = 1; return -1; }
            b->left = b->d[b->p++];
        }
        if (b->p >= b->n) { b->done = 1; return -1; }
        b->bits |= (uint32_t)b->d[b->p++] << b->nbits;
        b->nbits += 8;
        b->left--;
    }
    int code = (int)(b->bits & ((1u << size) - 1));
    b->bits >>= size;
    b->nbits -= size;
    return code;
}

/* Where the next decoded pixel of the frame goes. */
typedef struct {
    Anim*                a;
    const unsigned char* pal;
    int                  pal_n, transparent;
    int                  x0, y0, w, h;      /* frame rectangle, unclipped */
    int                  x, y, pass, interlaced;
} GifOut;

static int gif_put(GifOut* o, int idx)      /* 0 once the frame is full */
{
    if (o->y >= o->h) return 0;
    int cx = o->x0 + o->x, cy = o->y0 + o->y;
    if (idx != o->transparent && idx < o->pal_n && cx < o->a->w && cy < o->a->h) {
        unsigned char* px = o->a->canvas + ((size_t)cy * o->a->w + cx) * 4;
        px[0] = o->pal[idx * 3];
        px[1] = o->pal[idx * 3 + 1];
        px[2] = o->pal[idx * 3 + 2];
        px[3] = 0xFF;
    }
    if (++o->x < o->w) return 1;
    o->x = 0;
    if (!o->interlaced) { o->y++; return o->y < o->h; }
    static const int step[4] = { 8, 8, 4, 2 }, from[4] = { 0, 4, 2, 1 };
    o->y += step[o->pass];
    while (o->y >= o->h) {
        if (++o->pass > 3) { o->y = o->h; return 0; }
        o->y = from[o->pass];
    }
    return 1;
}

static void gif_lzw(GifBits* in, int min_size, GifOut* out)
{
    enum { MAXC = 4096 };
    uint16_t prefix[MAXC];
    uint8_t  suffix[MAXC], first[MAXC];
    uint8_t  stack[MAXC];
    int clear = 1 << min_size, eoi = clear + 1;
    int size = min_size + 1, next = clear + 2, prev = -1;
    for (int i = 0; i < clear; ++i) { prefix[i] = 0; suffix[i] = first[i] = (uint8_t)i; }

    for (;;) {
        int code = gif_code(in, size);
        if (code < 0 || code == eoi) return;
        if (code == clear) { size = min_size + 1; next = clear + 2; prev = -1; continue; }
        if (prev < 0) {
            if (code >= clear) return;                  /* corrupt */
            if (!gif_put(out, code)) return;
            prev = code;
            continue;
        }
        if (code > next || (code == next && next >= MAXC)) return;    /* corrupt */

        /* The string for `code`, last pixel first. A code not in the table
         * yet is the previous string followed by its own first pixel. */
        int sp = 0, c = code;
        if (code == next) { stack[sp++] = first[prev]; c = prev; }
        while (c >= clear) { stack[sp++] = suffix[c]; c = prefix[c]; }
        stack[sp++] = (uint8_t)c;

        if (next < MAXC) {
            prefix[next] = (uint16_t)prev;
            suffix[next] = (uint8_t)c;
            first [next] = first[prev];
            next++;
            if (next == (1 << size) && size < 12) size++;
        }
        prev = code;
        while (sp > 0) if (!gif_put(out, stack[--sp])) return;
    }
}

/* Clear the frame on the canvas the way it asked to be cleared. */
static void gif_dispose(Anim* a)
{
    size_t row = (size_t)a->w * 4;
    if (a->disposal == 2) {                 /* to background: transparent */
        for (int y = 0; y < a->fh; ++y)
            memset(a->canvas + (size_t)(a->fy + y) * row + (size_t)a->fx * 4, 0,
                   (size_t)a->fw * 4);
    } else if (a->disposal == 3 && a->saved) {
        memcpy(a->canvas, a->saved, row * a->h);
    }
    a->disposal = 0;
}

static const unsigned char* gif_next(Anim* a, int* delay_ms)
{
    int delay = 0, transparent = -1, disposal = 0;
    while (a->pos < a->n) {
        int c = a->data[a->pos++];
        if (c == 0x3B) break;
        if (c == 0x21) {
            if (a->pos >= a->n) break;
            int label = a->data[a->pos++];
            const unsigned char* e = a->data + a->pos;
            if (label == 0xF9 && a->n - a->pos >= 5 && e[0] >= 4) {
                disposal    = (e[1] >> 2) & 7;
                delay       = u16le(e + 2) * 10;
                transparent = (e[1] & 1) ? e[4] : -1;
            }
            a->pos = skip_blocks(a, a->pos);
            continue;
        }
        if (c != 0x2C) continue;
        if (a->n - a->pos < 10) break;

        const unsigned char* d = a->data + a->pos;
        size_t end = skip_image(a, a->pos);
        int    flags = d[8];
        size_t p = a->pos + 9;
        GifOut out = { .a = a, .transparent = transparent,
                       .x0 = u16le(d), .y0 = u16le(d + 2),
                       .w = u16le(d + 4), .h = u16le(d + 6),
                       .interlaced = (flags & 0x40) != 0 };
        a->pos = end;
        if (a->gct) { out.pal = a->data + a->gct; out.pal_n = a->gct_n; }
        if (flags & 0x80) {
            out.pal_n = 1 << ((flags & 7) + 1);
            out.pal   = a->data + p;
            p += (size_t)out.pal_n * 3;
        }
        if (p >= a->n) break;
        int min_size = a->data[p++];

        gif_dispose(a);
        if (disposal == 3) {
            size_t bytes = (size_t)a->w * a->h * 4;
            if (!a->saved) a->saved = malloc(bytes);
            if (a->saved) memcpy(a->saved, a->canvas, bytes);
        }
        a->disposal = disposal;
        a->fx = out.x0 < a->w ? out.x0 : a->w;
        a->fy = out.y0 < a->h ? out.y0 : a->h;
        a->fw = out.w < a->w - a->fx ? out.w : a->w - a->fx;
        a->fh = out.h < a->h - a->fy ? out.h : a->h - a->fy;

        if (min_size >= 1 && min_size <= 8 && out.pal && out.w > 0 && out.h > 0) {
            GifBits in = { .d = a->data, .n = a->n, .p = p };
            gif_lzw(&in, min_size, &out);
        }
        *delay_ms = sane_delay(delay);
        return a->canvas;
    }
    a->pos = a->n;
    return NULL;
}

/* ---------------------------------------------------------------- public -- */

Anim* anim_open(unsigned char* data, size_t n,
                unsigned max_side, uint64_t max_pixels)
{
    int webp = anim_is_webp(data, n);
    if (!webp && !anim_is_gif(data, n)) return NULL;
    Anim* a = calloc(1, sizeof *a);
    if (!a) return NULL;
    a->data = data;
    a->n    = n;

    int ok;
    if (webp) {
        WebPBitstreamFeatures f;
        ok = WebPGetFeatures(data, n, &f) == VP8_STATUS_OK;
        if (ok) { a->w = f.width; a->h = f.height; }
    } else {
        ok = gif_open(a);
    }
    if (ok) ok = a->w > 0 && a->h > 0 &&
                 (unsigned)a->w <= max_side && (unsigned)a->h <= max_side &&
                 (uint64_t)a->w * a->h <= max_pixels;
    if (ok && webp) {
        WebPAnimDecoderOptions opt;
        WebPAnimInfo           info;
        WebPData               wd = { data, n };
        ok = WebPAnimDecoderOptionsInit(&opt);
        opt.color_mode  = MODE_RGBA;
        opt.use_threads = 0;
        if (ok) a->webp = WebPAnimDecoderNew(&wd, &opt);
        ok = a->webp && WebPAnimDecoderGetInfo(a->webp, &info) &&
             info.canvas_width == (uint32_t)a->w && info.canvas_height == (uint32_t)a->h;
        if (ok) { a->frames = (int)info.frame_count; a->loops = (int)info.loop_count; }
    } else if (ok) {
        a->canvas = calloc((size_t)a->w * a->h, 4);
        ok = a->canvas != NULL;
    }
    if (!ok) { a->data = NULL; anim_close(a); return NULL; }
    return a;
}

void anim_close(Anim* a)
{
    if (!a) return;
    if (a->webp) WebPAnimDecoderDelete(a->webp);
    free(a->canvas);
    free(a->saved);
    free(a->data);
    free(a);
}

int anim_width (const Anim* a) { return a->w; }
int anim_height(const Anim* a) { return a->h; }
int anim_frames(const Anim* a) { return a->frames; }
int anim_loops (const Anim* a) { return a->loops; }

const unsigned char* anim_next(Anim* a, int* delay_ms)
{
    if (!a->webp) return gif_next(a, delay_ms);
    uint8_t* px = NULL;
    int      ts = 0;            /* when this frame ends, from the start */
    if (!WebPAnimDecoderHasMoreFrames(a->webp) ||
        !WebPAnimDecoderGetNext(a->webp, &px, &ts)) return NULL;
    *delay_ms  = sane_delay(ts - a->last_ts);
    a->last_ts = ts;
    return px;
}

void anim_rewind(Anim* a)
{
    if (a->webp) {
        WebPAnimDecoderReset(a->webp);
        a->last_ts = 0;
        return;
    }
    a->pos      = a->start;
    a->disposal = 0;
    memset(a->canvas, 0, (size_t)a->w * a->h * 4);
}
