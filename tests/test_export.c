/* Clipboard-image conversion (clipimage.c) and the PDF browser command line
 * (pdfexport.c). The OS clipboard and the browser are not involved: the DIB
 * parser and PNG encoder are pure, and pdf_build_args only builds argv. */

#include <assert.h>
#include <png.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "clipimage.h"
#include "pdfexport.h"
#include "pathsafe.h"

static void put32(unsigned char* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void put16(unsigned char* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }

/* A BITMAPINFOHEADER DIB, w x h, given bpp/compression; height < 0 = top-down. */
static unsigned char* make_dib(int w, int h, int bpp, uint32_t comp, size_t extra, size_t* len)
{
    int ah = h < 0 ? -h : h;
    size_t stride = (((size_t)w * bpp + 31) / 32) * 4;
    *len = 40 + extra + stride * (size_t)ah;
    unsigned char* d = calloc(1, *len);
    put32(d, 40); put32(d + 4, (uint32_t)w); put32(d + 8, (uint32_t)h);
    put16(d + 12, 1); put16(d + 14, (uint16_t)bpp); put32(d + 16, comp);
    return d;
}

/* Decode PNG bytes with libpng; returns RGBA and size. */
typedef struct { const unsigned char* p; size_t n, off; } MemIn;
static void mem_read(png_structp png, png_bytep out, png_size_t n)
{
    MemIn* m = (MemIn*)png_get_io_ptr(png);
    assert(m->off + n <= m->n);
    memcpy(out, m->p + m->off, n);
    m->off += n;
}
static unsigned char* png_decode(const unsigned char* data, size_t n, int* w, int* h)
{
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    png_infop info = png_create_info_struct(png);
    assert(png && info);
    if (setjmp(png_jmpbuf(png))) { assert(!"png decode failed"); }
    MemIn m = { data, n, 0 };
    png_set_read_fn(png, &m, mem_read);
    png_read_info(png, info);
    *w = (int)png_get_image_width(png, info);
    *h = (int)png_get_image_height(png, info);
    assert(png_get_color_type(png, info) == PNG_COLOR_TYPE_RGBA);
    unsigned char* px = malloc((size_t)*w * *h * 4);
    png_bytep* rows = malloc(sizeof *rows * (size_t)*h);
    for (int y = 0; y < *h; ++y) rows[y] = px + (size_t)y * *w * 4;
    png_read_image(png, rows);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    return px;
}

static void test_dib_24_bottom_up(void)
{
    /* 3x2, bottom-up: the first stored row is the BOTTOM row. */
    size_t len; unsigned char* d = make_dib(3, 2, 24, 0, 0, &len);
    unsigned char* row0 = d + 40;            /* bottom row on screen */
    unsigned char* row1 = d + 40 + 12;       /* stride 12 (9 rounded to 4) */
    for (int x = 0; x < 3; ++x) {
        row0[x*3+0] = 10; row0[x*3+1] = 20; row0[x*3+2] = 30;       /* B G R */
        row1[x*3+0] = 200; row1[x*3+1] = 100; row1[x*3+2] = 50;
    }
    int w, h;
    unsigned char* rgba = clipimage_dib_to_rgba(d, len, &w, &h);
    assert(rgba && w == 3 && h == 2);
    /* top row of the result = second stored row */
    assert(rgba[0] == 50 && rgba[1] == 100 && rgba[2] == 200 && rgba[3] == 255);
    assert(rgba[12] == 30 && rgba[13] == 20 && rgba[14] == 10 && rgba[15] == 255);
    free(rgba); free(d);
}

static void test_dib_32_zero_alpha_is_opaque(void)
{
    /* 32-bit BI_RGB, top-down, alpha bytes all 0 (what most apps do). */
    size_t len; unsigned char* d = make_dib(2, -1, 32, 0, 0, &len);
    put32(d + 40, 0x00112233u); put32(d + 44, 0x00445566u);
    int w, h;
    unsigned char* rgba = clipimage_dib_to_rgba(d, len, &w, &h);
    assert(rgba && w == 2 && h == 1);
    assert(rgba[0] == 0x11 && rgba[1] == 0x22 && rgba[2] == 0x33 && rgba[3] == 255);
    assert(rgba[4] == 0x44 && rgba[7] == 255);
    free(rgba); free(d);

    /* ...but real alpha is kept. */
    d = make_dib(2, -1, 32, 0, 0, &len);
    put32(d + 40, 0x80112233u); put32(d + 44, 0x00445566u);
    rgba = clipimage_dib_to_rgba(d, len, &w, &h);
    assert(rgba && rgba[3] == 0x80 && rgba[7] == 0);
    free(rgba); free(d);
}

static void test_dib_bitfields(void)
{
    /* 32-bit BI_BITFIELDS with masks after a 40-byte header: R=low byte. */
    size_t len; unsigned char* d = make_dib(1, 1, 32, 3, 12, &len);
    put32(d + 40, 0x000000FFu); put32(d + 44, 0x0000FF00u); put32(d + 48, 0x00FF0000u);
    put32(d + 52, 0x00CCBBAAu);
    int w, h;
    unsigned char* rgba = clipimage_dib_to_rgba(d, len, &w, &h);
    assert(rgba && rgba[0] == 0xAA && rgba[1] == 0xBB && rgba[2] == 0xCC && rgba[3] == 255);
    free(rgba); free(d);
}

static void test_dib_rejects_bad_input(void)
{
    int w, h;
    size_t len; unsigned char* d = make_dib(4, 4, 24, 0, 0, &len);
    assert(!clipimage_dib_to_rgba(d, len - 1, &w, &h));      /* truncated pixels */
    assert(!clipimage_dib_to_rgba(d, 20, &w, &h));           /* truncated header */
    put32(d + 4, 100000);                                    /* absurd width */
    assert(!clipimage_dib_to_rgba(d, len, &w, &h));
    free(d);
    d = make_dib(4, 4, 8, 0, 0, &len);                       /* paletted: not handled */
    assert(!clipimage_dib_to_rgba(d, len, &w, &h));
    free(d);
    d = make_dib(4, 4, 24, 1, 0, &len);                      /* RLE: not handled */
    assert(!clipimage_dib_to_rgba(d, len, &w, &h));
    free(d);
    assert(!clipimage_dib_to_rgba(NULL, 0, &w, &h));
}

static void test_png_roundtrip(void)
{
    int w = 7, h = 5;
    unsigned char* px = malloc((size_t)w * h * 4);
    for (int i = 0; i < w * h * 4; ++i) px[i] = (unsigned char)(i * 37 + 11);
    size_t n = 0;
    unsigned char* png = clipimage_png_encode(px, w, h, &n);
    assert(png && n > 8 && clipimage_is_png(png, n));
    int w2, h2;
    unsigned char* back = png_decode(png, n, &w2, &h2);
    assert(w2 == w && h2 == h && memcmp(back, px, (size_t)w * h * 4) == 0);
    free(back); free(png); free(px);
    assert(!clipimage_is_png((const unsigned char*)"GIF89a..", 8));
}

static void test_pdf_args(void)
{
    char buf[4096];
    const char* argv[24];
    int n = pdf_build_args("C:/v/My Note.html", "C:/v/My Note.pdf", "C:/data/pdf-profile",
                           buf, sizeof buf, argv, 24);
    assert(n > 0 && argv[n] == NULL);
    int headless = 0, out = 0, prof = 0, nohdr = 0;
    for (int i = 0; i < n; ++i) {
        if (strcmp(argv[i], "--headless=new") == 0) headless = 1;
        if (strcmp(argv[i], "--print-to-pdf=C:/v/My Note.pdf") == 0) out = 1;
        if (strcmp(argv[i], "--user-data-dir=C:/data/pdf-profile") == 0) prof = 1;
        if (strcmp(argv[i], "--no-pdf-header-footer") == 0) nohdr = 1;
    }
    assert(headless && out && prof && nohdr);
    assert(strcmp(argv[n - 1], "C:/v/My Note.html") == 0);   /* the page, last */
    /* Too small a buffer or argv fails cleanly. */
    assert(pdf_build_args("a", "b", "c", buf, 8, argv, 24) < 0);
    assert(pdf_build_args("a", "b", "c", buf, sizeof buf, argv, 4) < 0);
}

static void rel(const char* d, const char* t, const char* want)
{
    char out[512];
    path_relative(d, t, out, sizeof out);
    if (strcmp(out, want) != 0) { fprintf(stderr, "rel(%s, %s) = %s, want %s\n", d, t, out, want); assert(0); }
}

static void test_path_relative(void)
{
    rel("C:/v",        "C:/v/a.png",              "a.png");
    rel("C:/v",        "C:/v/images/a.png",       "images/a.png");
    rel("C:/v/notes",  "C:/v/images/a.png",       "../images/a.png");
    rel("C:/v/a/b",    "C:/v/c/d/e.png",          "../../c/d/e.png");
    rel("C:/v/notes",  "C:/v/notes/sub/x.md",     "sub/x.md");
    rel("C:/v/note",   "C:/v/notes/x.md",         "../notes/x.md");   /* not a prefix match */
    rel("/home/u/v",   "/home/u/v/i/p.png",       "i/p.png");
    rel("C:/v",        "D:/w/p.png",              "D:/w/p.png");      /* other drive */
#if defined(_WIN32)
    rel("C:/V/Notes",  "c:/v/images/a.png",       "../images/a.png"); /* case-insensitive */
#endif
}

int main(void)
{
    test_path_relative();
    test_dib_24_bottom_up();
    test_dib_32_zero_alpha_is_opaque();
    test_dib_bitfields();
    test_dib_rejects_bad_input();
    test_png_roundtrip();
    test_pdf_args();
    printf("test_export: all passed\n");
    return 0;
}
