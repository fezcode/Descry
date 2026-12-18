/* Headless tests for the TeX math layout engine: a fake host measures every
 * codepoint as half an em wide with a fixed ink box, and counts draw calls. */

#include "../src/mathtex.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct Fake {
    int texts, rects, lines;
    int err_texts;          /* text calls drawn in the error colour */
    unsigned err_rgba;
    int max_paren_px;       /* largest px a "(" was drawn at */
    char last[256];         /* concatenation of drawn text (truncated) */
    size_t lastn;
} Fake;

static size_t cps(const char* s, size_t n)
{
    size_t k = 0;
    for (size_t i = 0; i < n; i++)
        if (((unsigned char)s[i] & 0xC0) != 0x80) k++;
    return k;
}

static int f_measure(void* ud, int px, const char* s, size_t n)
{
    (void)ud;
    return (int)(cps(s, n) * (size_t)px / 2);
}

static void f_ink(void* ud, int px, const char* s, size_t n, int* asc, int* desc)
{
    (void)ud;
    (void)s;
    (void)n;
    *asc = px * 7 / 10;
    *desc = px * 2 / 10;
}

static void f_text(void* ud, int px, const char* s, size_t n, int x, int y, unsigned rgba)
{
    Fake* f = ud;
    (void)x;
    (void)y;
    f->texts++;
    if (rgba == f->err_rgba) f->err_texts++;
    if (n == 1 && s[0] == '(' && px > f->max_paren_px) f->max_paren_px = px;
    for (size_t i = 0; i < n && f->lastn + 1 < sizeof f->last; i++) f->last[f->lastn++] = s[i];
    f->last[f->lastn] = 0;
}

static void f_rect(void* ud, int x, int y, int w, int h, unsigned rgba)
{
    Fake* f = ud;
    (void)x; (void)y; (void)w; (void)h; (void)rgba;
    f->rects++;
}

static void f_line(void* ud, float x0, float y0, float x1, float y1, float t, unsigned rgba)
{
    Fake* f = ud;
    (void)x0; (void)y0; (void)x1; (void)y1; (void)t; (void)rgba;
    f->lines++;
}

static Fake g_fake;
static MathHost g_host = { &g_fake, f_measure, f_ink, f_text, f_rect, f_line };

#define PX 20
#define INK 0x112233FFu
#define ERR 0xFF0000FFu

typedef struct Dim { int w, asc, desc; } Dim;

static Dim dims(const char* tex, bool display)
{
    MathBox* b = math_layout(&g_host, tex, strlen(tex), PX, display);
    assert(b);
    Dim d;
    math_box_metrics(b, &d.w, &d.asc, &d.desc);
    math_free(b);
    return d;
}

/* Lays out and draws; the fake's counters describe that one draw. */
static Dim draw(const char* tex, bool display)
{
    memset(&g_fake, 0, sizeof g_fake);
    g_fake.err_rgba = ERR;
    MathBox* b = math_layout(&g_host, tex, strlen(tex), PX, display);
    assert(b);
    Dim d;
    math_box_metrics(b, &d.w, &d.asc, &d.desc);
    math_draw(&g_host, b, 10, 50, INK, ERR);
    math_free(b);
    return d;
}

static int height(Dim d) { return d.asc + d.desc; }

static void test_basics(void)
{
    Dim e = draw("", false);
    assert(e.w == 0);
    assert(g_fake.texts == 0);
    Dim ws = dims("   % only a comment", true);
    assert(ws.w == 0);

    assert(dims("x", false).w < dims("xyz", false).w);

    /* letters become math italic: x -> U+1D465, h -> U+210E */
    draw("x", false);
    assert(strcmp(g_fake.last, "\xF0\x9D\x91\xA5") == 0);
    draw("h", false);
    assert(strcmp(g_fake.last, "\xE2\x84\x8E") == 0);
    draw("\\mathbb{R}", false);
    assert(strcmp(g_fake.last, "\xE2\x84\x9D") == 0);
    draw("\\alpha", false);
    assert(strcmp(g_fake.last, "\xF0\x9D\x9B\xBC") == 0);   /* U+1D6FC */
    draw("\\Gamma", false);
    assert(strcmp(g_fake.last, "\xCE\x93") == 0);           /* upright U+0393 */
    draw("\\mathbf{A}", false);
    assert(strcmp(g_fake.last, "\xF0\x9D\x90\x80") == 0);   /* U+1D400 */

    /* adjacent ords merge into one draw call; a number is one run */
    draw("xyz", false);
    assert(g_fake.texts == 1);
    draw("3.14", false);
    assert(g_fake.texts == 1);
    assert(strcmp(g_fake.last, "3.14") == 0);

    /* minus is U+2212; a leading bin gets no spacing, an infix one does */
    draw("-x", false);
    assert(strstr(g_fake.last, "\xE2\x88\x92"));
    int w_unary = dims("-x", false).w;
    assert(w_unary == PX);   /* two glyphs of half an em, no space */
    int w_bin = dims("a-b", false).w;
    assert(w_bin > 3 * PX / 2);   /* medium spaces around the binary minus */
    int w_rel = dims("a=-b", false).w;
    int w_plain = dims("a=b", false).w;
    assert(w_rel - w_plain <= PX / 2 + 1);   /* "-" after "=" is unary */
}

static void test_fractions_scripts(void)
{
    Dim a = dims("a", false);
    Dim f = dims("\\frac{a}{b}", false);
    assert(height(f) > height(a));
    Dim fd = dims("\\frac{a}{b}", true);
    assert(height(fd) > height(f));        /* display fractions are full size */
    draw("\\frac{a}{b}", false);
    assert(g_fake.rects == 1);             /* the bar */
    draw("\\binom{n}{k}", false);
    assert(g_fake.rects == 0);

    Dim x2 = dims("x^2", false);
    assert(x2.asc > a.asc);
    Dim xi = dims("x_i", false);
    assert(xi.desc > a.desc);
    Dim both = dims("x_i^2", false);
    assert(both.asc >= x2.asc && both.desc >= a.desc);   /* rule 18e may lift the sub */
    assert(dims("f'", false).w > dims("f", false).w);
    assert(dims("f''''", false).w > dims("f''", false).w);   /* '' is one glyph (″), '''' two (‴′) */
    assert(dims("x^{a+b}", false).w > dims("x^a", false).w);
    assert(dims("{a \\over b}", false).asc == f.asc);
}

static void test_operators(void)
{
    Dim dsum = dims("\\sum_{i=1}^n i", true);
    Dim tsum = dims("\\sum_{i=1}^n i", false);
    assert(height(dsum) > height(tsum));
    Dim plain = dims("\\sum", true);
    assert(height(dsum) > height(plain));
    /* limits go above/below in display: narrower than side scripts */
    Dim side = dims("\\sum\\nolimits_{i=1}^n i", true);
    assert(height(side) < height(dsum));
    /* integrals keep side scripts even in display */
    Dim di = dims("\\int_0^1 x", true);
    Dim dil = dims("\\int\\limits_0^1 x", true);
    assert(height(dil) > height(di));
    Dim lim = dims("\\lim_{x \\to 0} f", true);
    assert(lim.desc > dims("\\lim", true).desc);
    draw("\\sin x", false);
    assert(strstr(g_fake.last, "sin"));
}

static void test_envs_and_roots(void)
{
    Dim one = dims("\\begin{aligned} a&=b \\end{aligned}", true);
    Dim two = dims("\\begin{aligned} a&=b \\\\ c&=d \\end{aligned}", true);
    double ratio = (double)height(two) / height(one);
    assert(ratio > 1.6 && ratio < 2.6);
    /* a trailing \\ adds no row */
    Dim tr = dims("\\begin{aligned} a&=b \\\\ c&=d \\\\ \\end{aligned}", true);
    assert(height(tr) == height(two));
    Dim top = dims("a \\\\ b", true);
    assert(height(top) > height(dims("a", true)) * 3 / 2);

    Dim pm = draw("\\begin{pmatrix} 1 & 2 \\\\ 3 & 4 \\end{pmatrix}", true);
    assert(pm.w > 0 && height(pm) > PX);
    draw("\\begin{cases} 1 & x > 0 \\\\ 0 & \\text{otherwise} \\end{cases}", true);
    assert(g_fake.lines > 0);              /* stroked brace */
    assert(strstr(g_fake.last, "otherwise"));
    draw("\\begin{array}{lc|r} a & b & c \\\\ \\hline d & e & f \\end{array}", true);
    assert(g_fake.texts >= 6);

    draw("\\sqrt{x}", false);
    assert(g_fake.lines >= 3 && g_fake.rects >= 1);
    Dim r1 = dims("\\sqrt{x}", false);
    Dim r2 = dims("\\sqrt{\\frac{a}{b}}", true);
    assert(height(r2) > height(r1));
    assert(dims("\\sqrt[3]{x}", false).w >= r1.w);
}

static void test_delims_errors_misc(void)
{
    Dim paren = dims("(", false);
    Dim lr = draw("\\left( \\frac{a}{b} \\right)", true);
    assert(height(lr) > height(paren));
    assert(g_fake.lines > 0 || g_fake.max_paren_px > PX);
    draw("\\left. x \\middle| y \\right\\}", true);
    draw("\\bigl( x \\bigr) \\Bigg[ \\Big\\langle", false);
    assert(g_fake.texts > 0);

    Dim u = draw("\\foo", false);
    assert(u.w > 0);
    assert(g_fake.err_texts == 1);
    assert(strcmp(g_fake.last, "\\foo") == 0);
    draw("a \\foo b", false);
    assert(g_fake.err_texts == 1 && g_fake.texts == 3);

    /* colour */
    memset(&g_fake, 0, sizeof g_fake);
    g_fake.err_rgba = 0xFF0000FFu;   /* \color{red} is FF0000: counts as "red" here */
    MathBox* b = math_layout(&g_host, "\\color{red} x", 13, PX, false);
    math_draw(&g_host, b, 0, 20, INK, ERR + 1);
    assert(g_fake.err_texts == 1);
    math_free(b);
    memset(&g_fake, 0, sizeof g_fake);
    g_fake.err_rgba = 0x0000FFFFu;
    b = math_layout(&g_host, "a \\textcolor{blue}{b} c", 23, PX, false);
    math_draw(&g_host, b, 0, 20, INK, ERR);
    assert(g_fake.err_texts == 1);
    math_free(b);

    /* accents, boxes, spacing, phantoms, arrows */
    draw("\\hat{x} \\vec{v} \\overline{AB} \\widetilde{xyz} \\dot{y} \\ddot{y}", false);
    assert(g_fake.lines > 0 && g_fake.rects > 0);
    assert(dims("a\\quad b", false).w > dims("a\\,b", false).w);
    assert(dims("a\\!b", false).w < dims("ab", false).w);
    draw("\\phantom{xyz}", false);
    assert(g_fake.texts == 0);
    assert(dims("\\phantom{xyz}", false).w == dims("xyz", false).w);
    assert(dims("\\hspace{2em}", false).w == 2 * PX);
    draw("\\boxed{E=mc^2}", true);
    assert(g_fake.rects == 4);
    draw("\\xrightarrow{f} \\overbrace{a+b}^{n} \\underbrace{c}_{k} \\cancel{x}", true);
    assert(g_fake.lines > 0);
    assert(dims("\\displaystyle\\frac{a}{b}", false).asc == dims("\\frac{a}{b}", true).asc);
    assert(dims("\\mathstrut", false).w == 0);
    draw("\\text{if } x \\in \\mathbb{N}, \\operatorname{rank} A \\pmod{3}", false);
    assert(g_fake.err_texts == 0);
    draw("\\stackrel{def}{=} \\overset{!}{=} \\underset{x}{\\arg\\max} \\not= \\not\\in", true);
    assert(g_fake.err_texts == 0);
    draw("\\sum_{\\substack{0<i<m \\\\ 0<j<n}} P(i,j)", true);
    assert(g_fake.err_texts == 0);
    draw("x = 1 % comment \\foo\n + 2", false);
    assert(g_fake.err_texts == 0);
}

/* ---- fuzz ---- */

static unsigned long long g_rng = 12345;

static unsigned rnd(void)
{
    g_rng = g_rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return (unsigned)(g_rng >> 33);
}

static void run(const char* s, size_t n, bool display)
{
    MathBox* b = math_layout(&g_host, s, n, 1 + (int)(rnd() % 40), display);
    assert(b);
    int w, a, d;
    math_box_metrics(b, &w, &a, &d);
    assert(w >= 0 && a >= 0 && d >= 0);
    math_draw(&g_host, b, 0, 0, INK, ERR);
    math_free(b);
}

static void test_fuzz(void)
{
    static const char* toks[] = {
        "\\", "{", "}", "^", "_", "&", "\\\\", "x", "1", " ", "\\frac", "\\sqrt", "[", "]",
        "\\left(", "\\right)", "\\middle|", "\\begin{matrix}", "\\end{matrix}", "\\begin{aligned}",
        "\\end{aligned}", "\\over", "\\color{red}", "\\text{", "\\sum", "\\limits", "'", "%",
        "\\hat", "\\overbrace", "\\not", "\\mathbf", "\\left", "\\right", "\\end", "\\begin{",
        "\\displaystyle", "\\xrightarrow[", "\\substack{", "\\int", "\\binom", "\\boxed",
        "\\operatorname*", "\\hspace{", "\\kern", "\\big", "\\cases", "\\begin{array}{", "$",
        "\xF0\x9D", "\xCE\xB1", "\xFF",
    };
    char buf[512];
    for (int iter = 0; iter < 3000; iter++) {
        size_t n = 0;
        int ntok = (int)(rnd() % 40);
        for (int k = 0; k < ntok; k++) {
            const char* t = toks[rnd() % (sizeof toks / sizeof toks[0])];
            size_t tl = strlen(t);
            if (n + tl >= sizeof buf) break;
            memcpy(buf + n, t, tl);
            n += tl;
        }
        run(buf, n, iter & 1);
    }
    for (int iter = 0; iter < 2000; iter++) {
        size_t n = rnd() % 64;
        for (size_t k = 0; k < n; k++) buf[k] = (char)(rnd() & 0xFF);
        run(buf, n, iter & 1);
    }

    /* deep nesting, both braces and argument chains */
    static char deep[4096];
    memset(deep, '{', 1000);
    run(deep, 1000, true);
    memset(deep, '}', 1000);
    run(deep, 1000, true);
    size_t n = 0;
    for (int k = 0; k < 500; k++) { memcpy(deep + n, "\\sqrt", 5); n += 5; }
    run(deep, n, true);
    n = 0;
    for (int k = 0; k < 500; k++) { memcpy(deep + n, "\\left(", 6); n += 6; }
    run(deep, n, true);
    n = 0;
    for (int k = 0; k < 400; k++) { memcpy(deep + n, "x^{", 3); n += 3; }
    run(deep, n, false);
    n = 0;
    for (int k = 0; k < 300; k++) { memcpy(deep + n, "\\color{red}", 11); n += 11; }
    run(deep, n, false);

    const char* bad[] = {
        "\\frac", "\\frac{a}", "\\sqrt[", "\\begin{pmatrix} a & b", "\\left( x", "x \\right)",
        "\\end{aligned}", "\\begin{nope} x \\end{nope}", "}}}{", "\\", "x^", "_", "^^^",
        "\\left", "\\middle", "\\text{unterminated", "\\color", "\\begin", "\\begin{array}",
        "a & b \\\\ c & d", "\\over", "\\over\\over", "\\\\\\\\\\\\", "&&&&", "\\hspace{",
        "\\xrightarrow", "\\overset{a}", "\\substack", "\\kern", "\\big", "\\not",
        "\\operatorname", "x''''''''''''''''''''''", "\\mathbb{\\alpha}",
    };
    for (size_t k = 0; k < sizeof bad / sizeof bad[0]; k++) {
        run(bad[k], strlen(bad[k]), true);
        run(bad[k], strlen(bad[k]), false);
    }
    /* embedded NULs and an exact-length (non-terminated) buffer */
    run("a\0b\0\\frac", 9, true);

    /* long inputs: the size cap, and a long run of letters (linear merge) */
    size_t big = 70 * 1024;
    char* s = malloc(big);
    assert(s);
    memset(s, 'x', big);
    Dim d;
    MathBox* b = math_layout(&g_host, s, big, PX, false);
    math_box_metrics(b, &d.w, &d.asc, &d.desc);
    assert(d.w > 0);
    math_free(b);
    b = math_layout(&g_host, s, 60 * 1024, PX, false);
    math_draw(&g_host, b, 0, 0, INK, ERR);
    math_free(b);
    free(s);

    /* API edges */
    assert(math_layout(NULL, "x", 1, PX, false) == NULL);
    assert(math_layout(&g_host, "x", 1, 0, false) == NULL);
    math_free(NULL);
    math_draw(&g_host, NULL, 0, 0, INK, ERR);
    MathHost empty = {0};
    b = math_layout(&empty, "\\frac{a}{b}", 11, PX, true);
    assert(b);
    math_draw(&empty, b, 0, 0, INK, ERR);
    math_free(b);
}

int main(void)
{
    test_basics();
    test_fractions_scripts();
    test_operators();
    test_envs_and_roots();
    test_delims_errors_misc();
    test_fuzz();
    printf("test_mathtex: all tests passed\n");
    return 0;
}
