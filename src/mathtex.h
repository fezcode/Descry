#ifndef DESCRY_MATHTEX_H
#define DESCRY_MATHTEX_H

/* A small self-contained TeX math typesetter for $...$ / $$...$$ spans.
 *
 * math_layout parses the LaTeX source and lays it out once (TeXbook
 * appendix G, simplified) into an opaque box tree; math_draw replays that
 * tree through the host callbacks every frame without parsing or measuring.
 * The engine never touches SDL or fonts itself: the host measures and draws
 * UTF-8 text in its OpenType math font (letters arrive as Unicode
 * Mathematical Alphanumeric Symbols, e.g. U+1D465 for an italic x), so the
 * whole thing can be unit-tested headless with a fake host.
 *
 * No global mutable state: any number of formulas may be laid out, cached
 * and drawn independently. */

#include <stddef.h>
#include <stdbool.h>

typedef struct MathHost {
    void* ud;
    /* Advance width in px of UTF-8 text drawn at font pixel size `px`. */
    int  (*measure)(void* ud, int px, const char* s, size_t n);
    /* Ink extent of the text: pixels above (asc) and below (desc) the baseline, both >= 0. */
    void (*ink)(void* ud, int px, const char* s, size_t n, int* asc, int* desc);
    /* Draw text, baseline at (x, y). rgba = 0xRRGGBBAA. */
    void (*text)(void* ud, int px, const char* s, size_t n, int x, int y, unsigned rgba);
    /* Filled axis-aligned rectangle. */
    void (*rect)(void* ud, int x, int y, int w, int h, unsigned rgba);
    /* Straight line of thickness t (used for radical signs, stretched delimiters, arrows if needed). */
    void (*line)(void* ud, float x0, float y0, float x1, float y1, float t, unsigned rgba);
} MathHost;

typedef struct MathBox MathBox;

/* Parse and lay out `tex` (n bytes, not NUL-terminated necessarily) at base pixel size px.
 * display = true for $$...$$ (display style: limits above/below big operators, full-size fractions).
 * Never returns NULL for valid host/px (an empty or broken formula gives a box, possibly 0-wide). */
MathBox* math_layout(const MathHost* h, const char* tex, size_t n, int px, bool display);
void     math_box_metrics(const MathBox* b, int* w, int* asc, int* desc);
/* Draw with the baseline's left end at (x, baseline). `rgba` = normal ink, `err_rgba` = ink for
 * unknown commands / parse errors (shown as their literal source, like MathJax's red errors). */
void     math_draw(const MathHost* h, const MathBox* b, int x, int baseline, unsigned rgba, unsigned err_rgba);
void     math_free(MathBox* b);

#endif
