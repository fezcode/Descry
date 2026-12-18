#ifndef DESCRY_FONT_H
#define DESCRY_FONT_H

#include <SDL.h>
#include <stddef.h>

typedef struct Font Font;

typedef enum {
    FONT_STYLE_REGULAR     = 0,
    FONT_STYLE_BOLD        = 1 << 0,
    FONT_STYLE_ITALIC      = 1 << 1,
    FONT_STYLE_BOLD_ITALIC = FONT_STYLE_BOLD | FONT_STYLE_ITALIC,
} FontStyle;

Font* font_create(SDL_Renderer* r, const char* ttf_path,
                  int pixel_size, FontStyle style);
/* Same, from a font file held in memory (which must outlive the font). */
Font* font_create_mem(SDL_Renderer* r, const void* data, size_t len,
                      int pixel_size, FontStyle style);
void  font_destroy(Font* f);

/* Set the device render scale for HiDPI (Retina). Fonts created AFTER this
 * call rasterize their glyphs at `scale`x the requested point size, but report
 * metrics and advances in logical points (÷scale), so callers keep laying out
 * in points while text stays crisp. 1.0 = standard DPI (the default, and an
 * exact no-op). Call this before (re)loading the app's fonts. */
void  font_set_render_scale(float scale);

/* Append a fallback font to the chain. Loaded at the same pixel size as the
 * primary, always FONT_STYLE_REGULAR (degrading bold/italic for missing
 * glyphs is preferable to tofu rectangles). */
void  font_add_fallback(Font* f, const char* ttf_path);

int   font_draw_line(Font* f, const char* utf8, size_t len,
                     int x_baseline, int y_baseline, SDL_Color color);

int   font_measure(Font* f, const char* utf8, size_t len);

/* How far the glyphs of utf8 actually reach above (asc) and below (desc)
 * the baseline, in points: tighter than the font's ascent/descent, which
 * include line gap. Both >= 0; 0/0 for blank text. */
void  font_ink(Font* f, const char* utf8, size_t len, int* asc, int* desc);

int   font_line_height(const Font* f);
int   font_ascent     (const Font* f);
int   font_descent    (const Font* f);     /* >= 0; below baseline */

/* Print to stderr: for a small fixed set of diagnostic codepoints, which
 * font in the fallback chain claims to have the glyph (gi != 0). Useful
 * for debugging "this character tofus" complaints. */
void  font_diag(Font* f);

#endif
