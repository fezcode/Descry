/* See mathtex.h. Three stages, all inside math_layout:
 *
 *   source --parse--> Node tree --layout--> MathBox tree
 *
 * The Node tree is TeX's "math list": one list per group, each item an
 * atom (ord/op/bin/rel/open/close/punct/inner) with an optional nucleus,
 * superscript and subscript, plus fractions, radicals, delimiters and so on.
 * Layout turns it into positioned boxes following the TeXbook appendix G
 * rules in simplified form. TeX reads its spacing parameters (sigma/xi)
 * from the math fonts; we use the Computer Modern values as fractions of the
 * em, while glyph boxes come from the host's real ink extents (a math
 * font's ascent/descent include huge line gaps and would make every box far
 * too tall).
 *
 * Node memory lives in a per-call arena dropped at the end of math_layout;
 * the box tree lives in its own arena owned by the root box, so math_free
 * is one walk over a few blocks and math_draw only follows pointers. */

#include "mathtex.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MT_MAX_INPUT (64 * 1024)
#define MT_MAX_DEPTH 64
#define MT_MAX_PX    1000
#define MT_MIN_PX    6

/* Big-operator glyph scales relative to the current style's size. TeX
 * picks a larger font variant in display style; we can only scale. */
#define OP_SCALE_T   1.15f
#define OP_SCALE_D   1.6f
#define INT_SCALE_D  2.0f

#define NODELIM 0xFFFFFFFFu   /* "no \middle after this segment" */

/* ======================================================================= *
 * Arena
 * ======================================================================= */

typedef struct ABlock { struct ABlock* next; size_t used, cap; } ABlock;
typedef struct Arena { ABlock* head; } Arena;
#define AB_HDR ((sizeof(ABlock) + 15) & ~(size_t)15)

static void* ar_alloc(Arena* a, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    if (n == 0) n = 16;
    ABlock* b = a->head;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 32768 ? n : 32768;
        b = malloc(AB_HDR + cap);
        if (!b) abort();   /* out of memory: nothing sensible to draw */
        b->next = a->head;
        b->used = 0;
        b->cap = cap;
        a->head = b;
    }
    void* p = (unsigned char*)b + AB_HDR + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

static void ar_free(Arena* a)
{
    ABlock* b = a->head;
    while (b) {
        ABlock* nx = b->next;
        free(b);
        b = nx;
    }
    a->head = NULL;
}

/* ======================================================================= *
 * UTF-8
 * ======================================================================= */

static int utf8_enc(uint32_t c, char* o)
{
    if (c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) c = 0xFFFD;
    if (c < 0x80) { o[0] = (char)c; return 1; }
    if (c < 0x800) {
        o[0] = (char)(0xC0 | (c >> 6));
        o[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        o[0] = (char)(0xE0 | (c >> 12));
        o[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        o[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | (c >> 18));
    o[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    o[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    o[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

/* Decodes one codepoint from s (n >= 1). Malformed input yields U+FFFD and
 * consumes one byte, so every caller always makes progress. */
static size_t utf8_dec(const char* s, size_t n, uint32_t* out)
{
    const unsigned char* u = (const unsigned char*)s;
    unsigned c = u[0];
    size_t len;
    uint32_t cp, min;
    if (c < 0x80) { *out = c; return 1; }
    if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; min = 0x80; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; min = 0x800; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; min = 0x10000; }
    else { *out = 0xFFFD; return 1; }
    if (len > n) { *out = 0xFFFD; return 1; }
    for (size_t k = 1; k < len; k++) {
        if ((u[k] & 0xC0) != 0x80) { *out = 0xFFFD; return 1; }
        cp = (cp << 6) | (u[k] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000)) { *out = 0xFFFD; return 1; }
    *out = cp;
    return len;
}

/* Copy of s with any malformed UTF-8 replaced, so the host never sees
 * broken text even when we echo raw source back as an error. */
static char* ar_utf8(Arena* a, const char* s, size_t n, size_t* outn)
{
    char* d = ar_alloc(a, n * 3 + 1);
    size_t o = 0, i = 0;
    while (i < n) {
        uint32_t cp;
        i += utf8_dec(s + i, n - i, &cp);
        if (cp < 0x20) cp = ' ';
        o += (size_t)utf8_enc(cp, d + o);
    }
    d[o] = 0;
    *outn = o;
    return d;
}

static bool is_alpha(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool is_digit(int c) { return c >= '0' && c <= '9'; }

static bool nm_eq(const char* a, size_t n, const char* lit)
{
    size_t k = strlen(lit);
    return k == n && memcmp(a, lit, n) == 0;
}

/* ======================================================================= *
 * Atom classes, fonts, symbol tables
 * ======================================================================= */

enum { C_ORD, C_OP, C_BIN, C_REL, C_OPEN, C_CLOSE, C_PUNCT, C_INNER };

/* Math alphabets (\mathrm, \mathbf, ...). F_MATH is the default: italic
 * Latin letters and lowercase Greek, upright everything else. */
enum { F_MATH, F_RM, F_IT, F_BF, F_BI, F_BB, F_CAL, F_FRAK, F_SF, F_TT };

typedef struct Exc { char c; uint32_t cp; } Exc;

/* Letters the Mathematical Alphanumeric block leaves out because they
 * already existed in Letterlike Symbols (the "holes"). */
static const Exc k_script_exc[] = {
    {'B',0x212C},{'E',0x2130},{'F',0x2131},{'H',0x210B},{'I',0x2110},{'L',0x2112},
    {'M',0x2133},{'R',0x211B},{'e',0x212F},{'g',0x210A},{'o',0x2134},{0,0}
};
static const Exc k_frak_exc[] = {
    {'C',0x212D},{'H',0x210C},{'I',0x2111},{'R',0x211C},{'Z',0x2128},{0,0}
};
static const Exc k_bb_exc[] = {
    {'C',0x2102},{'H',0x210D},{'N',0x2115},{'P',0x2119},{'Q',0x211A},{'R',0x211D},{'Z',0x2124},{0,0}
};

static uint32_t exc_find(const Exc* e, uint32_t c)
{
    for (; e->c; e++) if ((uint32_t)(unsigned char)e->c == c) return e->cp;
    return 0;
}

/* Index of a Greek letter inside the math Greek blocks, which all share one
 * layout: 25 capitals (with theta-symbol in the gap), nabla, 25 lowercase,
 * then partial and the six "var" shapes. -1 for anything else. */
static int greek_index(uint32_t c)
{
    if (c >= 0x391 && c <= 0x3A9) return c == 0x3A2 ? -1 : (int)(c - 0x391);
    if (c >= 0x3B1 && c <= 0x3C9) return 26 + (int)(c - 0x3B1);
    switch (c) {
    case 0x3F4: return 17;
    case 0x2207: return 25;
    case 0x2202: return 51;
    case 0x3F5: return 52;
    case 0x3D1: return 53;
    case 0x3F0: return 54;
    case 0x3D5: return 55;
    case 0x3F1: return 56;
    case 0x3D6: return 57;
    default: return -1;
    }
}

/* Maps a source codepoint through the current alphabet. *italic tells the
 * layout the glyph leans (it wants a little italic correction before a
 * superscript and a skew for accents). */
static uint32_t map_cp(uint32_t c, int font, bool* italic)
{
    *italic = false;
    if (c < 0x80 && is_alpha((int)c)) {
        bool up = c <= 'Z';
        uint32_t i = up ? c - 'A' : c - 'a';
        uint32_t e;
        switch (font) {
        case F_MATH: case F_IT:
            *italic = true;
            if (c == 'h') return 0x210E;
            return (up ? 0x1D434 : 0x1D44E) + i;
        case F_BF: return (up ? 0x1D400 : 0x1D41A) + i;
        case F_BI: *italic = true; return (up ? 0x1D468 : 0x1D482) + i;
        case F_CAL:
            if ((e = exc_find(k_script_exc, c))) return e;
            return (up ? 0x1D49C : 0x1D4B6) + i;
        case F_FRAK:
            if ((e = exc_find(k_frak_exc, c))) return e;
            return (up ? 0x1D504 : 0x1D51E) + i;
        case F_BB:
            if ((e = exc_find(k_bb_exc, c))) return e;
            return (up ? 0x1D538 : 0x1D552) + i;
        case F_SF: return (up ? 0x1D5A0 : 0x1D5BA) + i;
        case F_TT: return (up ? 0x1D670 : 0x1D68A) + i;
        default: return c;
        }
    }
    if (c < 0x80 && is_digit((int)c)) {
        uint32_t i = c - '0';
        switch (font) {
        case F_BF: case F_BI: return 0x1D7CE + i;
        case F_BB: return 0x1D7D8 + i;
        case F_SF: return 0x1D7E2 + i;
        case F_TT: return 0x1D7F6 + i;
        default: return c;
        }
    }
    int g = greek_index(c);
    if (g >= 0) {
        switch (font) {
        case F_MATH:
            /* TeX convention: lowercase Greek italic, capitals upright. */
            if (g >= 26 && g != 51) { *italic = true; return 0x1D6E2 + (uint32_t)g; }
            return c;
        case F_IT:
            if (g != 25 && g != 51) { *italic = true; return 0x1D6E2 + (uint32_t)g; }
            return c;
        case F_BF: return 0x1D6A8 + (uint32_t)g;
        case F_BI: *italic = true; return 0x1D71C + (uint32_t)g;
        default: return c;
        }
    }
    return c;
}

typedef struct Sym { const char* name; uint32_t cp; unsigned char cls; } Sym;

static const Sym k_syms[] = {
    /* Greek */
    {"alpha",0x3B1,C_ORD},{"beta",0x3B2,C_ORD},{"gamma",0x3B3,C_ORD},{"delta",0x3B4,C_ORD},
    {"epsilon",0x3F5,C_ORD},{"varepsilon",0x3B5,C_ORD},{"zeta",0x3B6,C_ORD},{"eta",0x3B7,C_ORD},
    {"theta",0x3B8,C_ORD},{"vartheta",0x3D1,C_ORD},{"iota",0x3B9,C_ORD},{"kappa",0x3BA,C_ORD},
    {"varkappa",0x3F0,C_ORD},{"lambda",0x3BB,C_ORD},{"mu",0x3BC,C_ORD},{"nu",0x3BD,C_ORD},
    {"xi",0x3BE,C_ORD},{"omicron",0x3BF,C_ORD},{"pi",0x3C0,C_ORD},{"varpi",0x3D6,C_ORD},
    {"rho",0x3C1,C_ORD},{"varrho",0x3F1,C_ORD},{"sigma",0x3C3,C_ORD},{"varsigma",0x3C2,C_ORD},
    {"tau",0x3C4,C_ORD},{"upsilon",0x3C5,C_ORD},{"phi",0x3D5,C_ORD},{"varphi",0x3C6,C_ORD},
    {"chi",0x3C7,C_ORD},{"psi",0x3C8,C_ORD},{"omega",0x3C9,C_ORD},{"digamma",0x3DD,C_ORD},
    {"Gamma",0x393,C_ORD},{"Delta",0x394,C_ORD},{"Theta",0x398,C_ORD},{"Lambda",0x39B,C_ORD},
    {"Xi",0x39E,C_ORD},{"Pi",0x3A0,C_ORD},{"Sigma",0x3A3,C_ORD},{"Upsilon",0x3A5,C_ORD},
    {"Phi",0x3A6,C_ORD},{"Psi",0x3A8,C_ORD},{"Omega",0x3A9,C_ORD},
    /* relations */
    {"le",0x2264,C_REL},{"leq",0x2264,C_REL},{"ge",0x2265,C_REL},{"geq",0x2265,C_REL},
    {"ne",0x2260,C_REL},{"neq",0x2260,C_REL},{"approx",0x2248,C_REL},{"equiv",0x2261,C_REL},
    {"sim",0x223C,C_REL},{"simeq",0x2243,C_REL},{"cong",0x2245,C_REL},{"propto",0x221D,C_REL},
    {"ll",0x226A,C_REL},{"gg",0x226B,C_REL},{"lll",0x22D8,C_REL},{"ggg",0x22D9,C_REL},
    {"subset",0x2282,C_REL},{"supset",0x2283,C_REL},{"subseteq",0x2286,C_REL},
    {"supseteq",0x2287,C_REL},{"subsetneq",0x228A,C_REL},{"supsetneq",0x228B,C_REL},
    {"sqsubset",0x228F,C_REL},{"sqsupset",0x2290,C_REL},{"sqsubseteq",0x2291,C_REL},
    {"sqsupseteq",0x2292,C_REL},{"in",0x2208,C_REL},{"notin",0x2209,C_REL},{"ni",0x220B,C_REL},
    {"owns",0x220B,C_REL},{"perp",0x27C2,C_REL},{"parallel",0x2225,C_REL},
    {"nparallel",0x2226,C_REL},{"mid",0x2223,C_REL},{"nmid",0x2224,C_REL},{"models",0x22A8,C_REL},
    {"vdash",0x22A2,C_REL},{"dashv",0x22A3,C_REL},{"vDash",0x22A8,C_REL},{"prec",0x227A,C_REL},
    {"succ",0x227B,C_REL},{"preceq",0x2AAF,C_REL},{"succeq",0x2AB0,C_REL},{"asymp",0x224D,C_REL},
    {"doteq",0x2250,C_REL},{"coloneqq",0x2254,C_REL},{"eqqcolon",0x2255,C_REL},
    {"coloneq",0x2254,C_REL},{"Coloneqq",0x2A74,C_REL},{"leqslant",0x2A7D,C_REL},
    {"geqslant",0x2A7E,C_REL},{"lesssim",0x2272,C_REL},{"gtrsim",0x2273,C_REL},
    {"approxeq",0x224A,C_REL},{"nleq",0x2270,C_REL},{"ngeq",0x2271,C_REL},{"nless",0x226E,C_REL},
    {"ngtr",0x226F,C_REL},{"nsim",0x2241,C_REL},{"ncong",0x2247,C_REL},{"triangleq",0x225C,C_REL},
    {"bowtie",0x22C8,C_REL},{"smile",0x2323,C_REL},{"frown",0x2322,C_REL},{"lessgtr",0x2276,C_REL},
    {"gtrless",0x2277,C_REL},{"backsim",0x223D,C_REL},{"therefore",0x2234,C_REL},
    {"because",0x2235,C_REL},{"Join",0x2A1D,C_REL},{"nsubseteq",0x2288,C_REL},
    {"nsupseteq",0x2289,C_REL},{"vartriangleleft",0x22B2,C_REL},{"vartriangleright",0x22B3,C_REL},
    {"trianglelefteq",0x22B4,C_REL},{"trianglerighteq",0x22B5,C_REL},{"bumpeq",0x224F,C_REL},
    {"Bumpeq",0x224E,C_REL},{"eqsim",0x2242,C_REL},{"circeq",0x2257,C_REL},
    /* arrows */
    {"to",0x2192,C_REL},{"rightarrow",0x2192,C_REL},{"leftarrow",0x2190,C_REL},
    {"gets",0x2190,C_REL},{"Rightarrow",0x21D2,C_REL},{"Leftarrow",0x21D0,C_REL},
    {"leftrightarrow",0x2194,C_REL},{"Leftrightarrow",0x21D4,C_REL},{"iff",0x27FA,C_REL},
    {"implies",0x27F9,C_REL},{"impliedby",0x27F8,C_REL},{"mapsto",0x21A6,C_REL},
    {"longrightarrow",0x27F6,C_REL},{"longleftarrow",0x27F5,C_REL},
    {"longleftrightarrow",0x27F7,C_REL},{"Longrightarrow",0x27F9,C_REL},
    {"Longleftarrow",0x27F8,C_REL},{"Longleftrightarrow",0x27FA,C_REL},
    {"longmapsto",0x27FC,C_REL},{"uparrow",0x2191,C_REL},{"downarrow",0x2193,C_REL},
    {"updownarrow",0x2195,C_REL},{"Uparrow",0x21D1,C_REL},{"Downarrow",0x21D3,C_REL},
    {"Updownarrow",0x21D5,C_REL},{"nearrow",0x2197,C_REL},{"searrow",0x2198,C_REL},
    {"nwarrow",0x2196,C_REL},{"swarrow",0x2199,C_REL},{"hookrightarrow",0x21AA,C_REL},
    {"hookleftarrow",0x21A9,C_REL},{"rightharpoonup",0x21C0,C_REL},
    {"rightharpoondown",0x21C1,C_REL},{"leftharpoonup",0x21BC,C_REL},
    {"leftharpoondown",0x21BD,C_REL},{"leftrightarrows",0x21C6,C_REL},
    {"rightleftarrows",0x21C4,C_REL},{"rightleftharpoons",0x21CC,C_REL},
    {"leftrightharpoons",0x21CB,C_REL},{"leadsto",0x21DD,C_REL},{"rightsquigarrow",0x21DD,C_REL},
    {"twoheadrightarrow",0x21A0,C_REL},{"twoheadleftarrow",0x219E,C_REL},
    {"circlearrowleft",0x21BA,C_REL},{"circlearrowright",0x21BB,C_REL},
    {"curvearrowleft",0x21B6,C_REL},{"curvearrowright",0x21B7,C_REL},{"Rrightarrow",0x21DB,C_REL},
    {"Lleftarrow",0x21DA,C_REL},{"nrightarrow",0x219B,C_REL},{"nleftarrow",0x219A,C_REL},
    {"nRightarrow",0x21CF,C_REL},{"nLeftarrow",0x21CD,C_REL},{"nLeftrightarrow",0x21CE,C_REL},
    {"nleftrightarrow",0x21AE,C_REL},{"upharpoonright",0x21BE,C_REL},
    {"downharpoonright",0x21C2,C_REL},{"rightarrowtail",0x21A3,C_REL},
    {"looparrowright",0x21AC,C_REL},{"dashrightarrow",0x21E2,C_REL},{"dashleftarrow",0x21E0,C_REL},
    /* binary operators */
    {"pm",0xB1,C_BIN},{"mp",0x2213,C_BIN},{"times",0xD7,C_BIN},{"div",0xF7,C_BIN},
    {"cdot",0x22C5,C_BIN},{"ast",0x2217,C_BIN},{"star",0x22C6,C_BIN},{"circ",0x2218,C_BIN},
    {"bullet",0x2219,C_BIN},{"oplus",0x2295,C_BIN},{"ominus",0x2296,C_BIN},
    {"otimes",0x2297,C_BIN},{"oslash",0x2298,C_BIN},{"odot",0x2299,C_BIN},{"cup",0x222A,C_BIN},
    {"cap",0x2229,C_BIN},{"setminus",0x2216,C_BIN},{"smallsetminus",0x2216,C_BIN},
    {"wedge",0x2227,C_BIN},{"land",0x2227,C_BIN},{"vee",0x2228,C_BIN},{"lor",0x2228,C_BIN},
    {"sqcup",0x2294,C_BIN},{"sqcap",0x2293,C_BIN},{"dagger",0x2020,C_BIN},
    {"ddagger",0x2021,C_BIN},{"amalg",0x2A3F,C_BIN},{"wr",0x2240,C_BIN},{"uplus",0x228E,C_BIN},
    {"diamond",0x22C4,C_BIN},{"bigtriangleup",0x25B3,C_BIN},{"bigtriangledown",0x25BD,C_BIN},
    {"triangleleft",0x25C3,C_BIN},{"triangleright",0x25B9,C_BIN},{"lhd",0x22B2,C_BIN},
    {"rhd",0x22B3,C_BIN},{"unlhd",0x22B4,C_BIN},{"unrhd",0x22B5,C_BIN},{"ltimes",0x22C9,C_BIN},
    {"rtimes",0x22CA,C_BIN},{"boxplus",0x229E,C_BIN},{"boxminus",0x229F,C_BIN},
    {"boxtimes",0x22A0,C_BIN},{"boxdot",0x22A1,C_BIN},{"intercal",0x22BA,C_BIN},
    {"divideontimes",0x22C7,C_BIN},{"dotplus",0x2214,C_BIN},{"centerdot",0x22C5,C_BIN},
    {"bigcirc",0x25EF,C_BIN},{"circledast",0x229B,C_BIN},{"circledcirc",0x229A,C_BIN},
    {"curlyvee",0x22CE,C_BIN},{"curlywedge",0x22CF,C_BIN},
    /* ordinary symbols */
    {"infty",0x221E,C_ORD},{"partial",0x2202,C_ORD},{"nabla",0x2207,C_ORD},
    {"forall",0x2200,C_ORD},{"exists",0x2203,C_ORD},{"nexists",0x2204,C_ORD},
    {"neg",0xAC,C_ORD},{"lnot",0xAC,C_ORD},{"emptyset",0x2205,C_ORD},{"varnothing",0x2205,C_ORD},
    {"aleph",0x2135,C_ORD},{"beth",0x2136,C_ORD},{"gimel",0x2137,C_ORD},{"daleth",0x2138,C_ORD},
    {"hbar",0x210F,C_ORD},{"hslash",0x210F,C_ORD},{"ell",0x2113,C_ORD},{"wp",0x2118,C_ORD},
    {"Re",0x211C,C_ORD},{"Im",0x2111,C_ORD},{"angle",0x2220,C_ORD},
    {"measuredangle",0x2221,C_ORD},{"sphericalangle",0x2222,C_ORD},{"triangle",0x25B3,C_ORD},
    {"square",0x25A1,C_ORD},{"Box",0x25A1,C_ORD},{"blacksquare",0x25A0,C_ORD},
    {"top",0x22A4,C_ORD},{"bot",0x22A5,C_ORD},{"prime",0x2032,C_ORD},{"backprime",0x2035,C_ORD},
    {"surd",0x221A,C_ORD},{"flat",0x266D,C_ORD},{"natural",0x266E,C_ORD},{"sharp",0x266F,C_ORD},
    {"clubsuit",0x2663,C_ORD},{"diamondsuit",0x2662,C_ORD},{"heartsuit",0x2661,C_ORD},
    {"spadesuit",0x2660,C_ORD},{"checkmark",0x2713,C_ORD},{"degree",0xB0,C_ORD},
    {"ldots",0x2026,C_INNER},{"dots",0x2026,C_INNER},{"dotsc",0x2026,C_INNER},
    {"dotso",0x2026,C_INNER},{"cdots",0x22EF,C_INNER},{"dotsb",0x22EF,C_INNER},
    {"dotsm",0x22EF,C_INNER},{"dotsi",0x22EF,C_INNER},{"vdots",0x22EE,C_ORD},
    {"ddots",0x22F1,C_INNER},{"iddots",0x22F0,C_INNER},{"cdotp",0x22C5,C_PUNCT},
    {"ldotp",0x2E,C_PUNCT},{"colon",0x3A,C_PUNCT},
    {"lbrace",0x7B,C_OPEN},{"rbrace",0x7D,C_CLOSE},{"langle",0x27E8,C_OPEN},
    {"rangle",0x27E9,C_CLOSE},{"lfloor",0x230A,C_OPEN},{"rfloor",0x230B,C_CLOSE},
    {"lceil",0x2308,C_OPEN},{"rceil",0x2309,C_CLOSE},{"lbrack",0x5B,C_OPEN},
    {"rbrack",0x5D,C_CLOSE},{"lgroup",0x27EE,C_OPEN},{"rgroup",0x27EF,C_CLOSE},
    {"llbracket",0x27E6,C_OPEN},{"rrbracket",0x27E7,C_CLOSE},
    {"vert",0x7C,C_ORD},{"Vert",0x2016,C_ORD},{"lvert",0x7C,C_OPEN},{"rvert",0x7C,C_CLOSE},
    {"lVert",0x2016,C_OPEN},{"rVert",0x2016,C_CLOSE},{"backslash",0x5C,C_ORD},
    {"imath",0x1D6A4,C_ORD},{"jmath",0x1D6A5,C_ORD},{"complement",0x2201,C_ORD},
    {"mho",0x2127,C_ORD},{"eth",0xF0,C_ORD},{"diagup",0x2571,C_ORD},{"diagdown",0x2572,C_ORD},
    {"lozenge",0x25CA,C_ORD},{"blacklozenge",0x29EB,C_ORD},{"bigstar",0x2605,C_ORD},
    {"blacktriangle",0x25B4,C_ORD},{"triangledown",0x25BF,C_ORD},
    {"blacktriangledown",0x25BE,C_ORD},{"S",0xA7,C_ORD},{"P",0xB6,C_ORD},
    {"copyright",0xA9,C_ORD},{"pounds",0xA3,C_ORD},{"circledR",0xAE,C_ORD},
    {"dag",0x2020,C_ORD},{"ddag",0x2021,C_ORD},{"yen",0xA5,C_ORD},{"euro",0x20AC,C_ORD},
    {"smallint",0x222B,C_OP},{"textbackslash",0x5C,C_ORD},{"Finv",0x2132,C_ORD},
    {"Game",0x2141,C_ORD},{"varkappa",0x3F0,C_ORD},{"circledS",0x24C8,C_ORD},
    {"nexists",0x2204,C_ORD},{"varpropto",0x221D,C_REL},{"maltese",0x2720,C_ORD},
};

static const Sym* find_sym(const char* nm, size_t nl)
{
    for (size_t i = 0; i < sizeof k_syms / sizeof k_syms[0]; i++)
        if (nm_eq(nm, nl, k_syms[i].name)) return &k_syms[i];
    return NULL;
}

static const Sym* find_sym_cp(uint32_t cp)
{
    for (size_t i = 0; i < sizeof k_syms / sizeof k_syms[0]; i++)
        if (k_syms[i].cp == cp) return &k_syms[i];
    return NULL;
}

/* Big operators. Sum-like ones take limits above/below in display style;
 * integrals keep their scripts at the side unless \limits says otherwise. */
enum { OPK_SUM, OPK_INT, OPK_TEXT };

typedef struct OpSym { const char* name; uint32_t cp; unsigned char kind; } OpSym;

static const OpSym k_ops[] = {
    {"sum",0x2211,OPK_SUM},{"prod",0x220F,OPK_SUM},{"coprod",0x2210,OPK_SUM},
    {"bigcup",0x22C3,OPK_SUM},{"bigcap",0x22C2,OPK_SUM},{"bigoplus",0x2A01,OPK_SUM},
    {"bigotimes",0x2A02,OPK_SUM},{"bigodot",0x2A00,OPK_SUM},{"bigvee",0x22C1,OPK_SUM},
    {"bigwedge",0x22C0,OPK_SUM},{"bigsqcup",0x2A06,OPK_SUM},{"biguplus",0x2A04,OPK_SUM},
    {"int",0x222B,OPK_INT},{"intop",0x222B,OPK_INT},{"iint",0x222C,OPK_INT},
    {"iiint",0x222D,OPK_INT},{"iiiint",0x2A0C,OPK_INT},{"oint",0x222E,OPK_INT},
    {"oiint",0x222F,OPK_INT},{"oiiint",0x2230,OPK_INT},
};

/* Upright named operators. `limits` ones (lim, max, ...) put their scripts
 * underneath in display style; the function names (sin, log, ...) never do. */
typedef struct TextOp { const char* name; const char* text; bool limits; } TextOp;

static const TextOp k_textops[] = {
    {"lim","lim",true},{"limsup","lim sup",true},{"liminf","lim inf",true},
    {"max","max",true},{"min","min",true},{"sup","sup",true},{"inf","inf",true},
    {"det","det",true},{"gcd","gcd",true},{"Pr","Pr",true},{"injlim","inj lim",true},
    {"projlim","proj lim",true},{"argmax","arg max",true},{"argmin","arg min",true},
    {"arg","arg",false},{"sin","sin",false},{"cos","cos",false},{"tan","tan",false},
    {"cot","cot",false},{"sec","sec",false},{"csc","csc",false},{"arcsin","arcsin",false},
    {"arccos","arccos",false},{"arctan","arctan",false},{"sinh","sinh",false},
    {"cosh","cosh",false},{"tanh","tanh",false},{"coth","coth",false},{"log","log",false},
    {"ln","ln",false},{"lg","lg",false},{"exp","exp",false},{"ker","ker",false},
    {"dim","dim",false},{"hom","hom",false},{"deg","deg",false},
};

/* Accents. Every one is drawn with strokes rather than an accent glyph:
 * ink() only reports extents relative to the baseline, so we could not find
 * where a floating accent glyph's ink starts, and strokes stretch freely for
 * the wide variants. */
enum {
    A_HAT, A_CHECK, A_TILDE, A_BAR, A_VEC, A_DOT, A_DDOT, A_DDDOT, A_BREVE, A_ACUTE,
    A_GRAVE, A_RING, A_OVERLINE, A_UNDERLINE, A_OARROW_R, A_OARROW_L, A_OARROW_LR,
    A_UARROW_R, A_UARROW_L, A_UARROW_LR, A_OBRACE, A_UBRACE
};

typedef struct AccDef { const char* name; unsigned char kind, wide; } AccDef;

static const AccDef k_accents[] = {
    {"hat",A_HAT,0},{"widehat",A_HAT,1},{"check",A_CHECK,0},{"widecheck",A_CHECK,1},
    {"tilde",A_TILDE,0},{"widetilde",A_TILDE,1},{"bar",A_BAR,0},{"overline",A_OVERLINE,1},
    {"underline",A_UNDERLINE,1},{"vec",A_VEC,0},{"overrightarrow",A_OARROW_R,1},
    {"overleftarrow",A_OARROW_L,1},{"overleftrightarrow",A_OARROW_LR,1},
    {"underrightarrow",A_UARROW_R,1},{"underleftarrow",A_UARROW_L,1},
    {"underleftrightarrow",A_UARROW_LR,1},{"dot",A_DOT,0},{"ddot",A_DDOT,0},
    {"dddot",A_DDDOT,0},{"breve",A_BREVE,0},{"acute",A_ACUTE,0},{"grave",A_GRAVE,0},
    {"mathring",A_RING,0},{"overbrace",A_OBRACE,1},{"underbrace",A_UBRACE,1},
};

/* Delimiters accepted after \left, \right, \middle and \big & co. */
typedef struct DelimName { const char* name; uint32_t cp; } DelimName;

static const DelimName k_delims[] = {
    {"{",'{'},{"}",'}'},{"lbrace",'{'},{"rbrace",'}'},{"|",0x2016},{"vert",'|'},
    {"Vert",0x2016},{"lvert",'|'},{"rvert",'|'},{"lVert",0x2016},{"rVert",0x2016},
    {"langle",0x27E8},{"rangle",0x27E9},{"lfloor",0x230A},{"rfloor",0x230B},
    {"lceil",0x2308},{"rceil",0x2309},{"backslash",'\\'},{"lbrack",'['},{"rbrack",']'},
    {"uparrow",0x2191},{"downarrow",0x2193},{"updownarrow",0x2195},{"Uparrow",0x21D1},
    {"Downarrow",0x21D3},{"Updownarrow",0x21D5},{"lgroup",0x27EE},{"rgroup",0x27EF},
    {"llbracket",0x27E6},{"rrbracket",0x27E7},
};

/* Environments. */
enum { E_MATRIX, E_CASES, E_ALIGNED, E_GATHERED, E_ARRAY, E_SMALL, E_SUBSTACK };
#define EF_ALT  1   /* dcases: display cells; alignat: no gap between pairs */
#define EF_SPEC 2   /* takes a column spec argument */

typedef struct EnvDef { const char* name; unsigned char kind, flags; uint32_t l, r; } EnvDef;

static const EnvDef k_envs[] = {
    {"matrix",E_MATRIX,0,0,0},{"pmatrix",E_MATRIX,0,'(',')'},{"bmatrix",E_MATRIX,0,'[',']'},
    {"Bmatrix",E_MATRIX,0,'{','}'},{"vmatrix",E_MATRIX,0,'|','|'},
    {"Vmatrix",E_MATRIX,0,0x2016,0x2016},{"smallmatrix",E_SMALL,0,0,0},
    {"psmallmatrix",E_SMALL,0,'(',')'},{"bsmallmatrix",E_SMALL,0,'[',']'},
    {"cases",E_CASES,0,'{',0},{"dcases",E_CASES,EF_ALT,'{',0},{"rcases",E_CASES,0,0,'}'},
    {"aligned",E_ALIGNED,0,0,0},{"align",E_ALIGNED,0,0,0},{"align*",E_ALIGNED,0,0,0},
    {"alignat",E_ALIGNED,EF_ALT,0,0},{"alignat*",E_ALIGNED,EF_ALT,0,0},
    {"alignedat",E_ALIGNED,EF_ALT,0,0},{"split",E_ALIGNED,0,0,0},{"flalign",E_ALIGNED,0,0,0},
    {"flalign*",E_ALIGNED,0,0,0},{"eqnarray",E_ALIGNED,0,0,0},{"eqnarray*",E_ALIGNED,0,0,0},
    {"gathered",E_GATHERED,0,0,0},{"gather",E_GATHERED,0,0,0},{"gather*",E_GATHERED,0,0,0},
    {"equation",E_GATHERED,0,0,0},{"equation*",E_GATHERED,0,0,0},
    {"multline",E_GATHERED,0,0,0},{"multline*",E_GATHERED,0,0,0},
    {"displaymath",E_GATHERED,0,0,0},{"array",E_ARRAY,EF_SPEC,0,0},
    {"darray",E_ARRAY,EF_SPEC,0,0},{"subarray",E_SUBSTACK,EF_SPEC,0,0},
};

/* ======================================================================= *
 * Parse tree
 * ======================================================================= */

enum {
    N_LIST, N_SYM, N_TEXT, N_ERR, N_OP, N_SCRIPT, N_FRAC, N_SQRT, N_LEFTRIGHT,
    N_BIGDELIM, N_ENV, N_ROW, N_ACCENT, N_SPACE, N_PHANTOM, N_STYLE, N_STRUT,
    N_BOXED, N_CANCEL, N_NOT, N_OVERUNDER, N_XARROW
};

typedef struct Node Node;
struct Node {
    unsigned char type, cls;
    signed char limits;     /* -1: limits in display style only, 0: never, 1: always */
    bool italic, has_color;
    unsigned rgba;
    int ival, ival2;        /* per-type: op kind, frac bar, accent kind, style... */
    uint32_t d1, d2;        /* delimiters */
    float fval;             /* space width (em), extra row space */
    char* text;
    size_t tn;
    Node *a, *b, *c;        /* nucleus/sup/sub, num/den, body/index, ... */
    Node *kids, *next;      /* N_LIST items, N_ENV rows, N_ROW cells */
    MathBox* box;           /* scratch for the env layout */
};

typedef struct P {
    const char* s;
    size_t n, i;
    Arena* ar;
    int depth;
    bool too_deep;
    int font;               /* current math alphabet */
    bool has_color;         /* current \color */
    unsigned rgba;
} P;

enum { T_EOF, T_RBRACE, T_AMP, T_ROW, T_END, T_RIGHT, T_MIDDLE, T_RBRACK };
enum { S_ROWS = 1, S_RIGHT = 2, S_RBRACK = 4, S_TOP = 8 };

static Node* parse_list(P* p, unsigned stop, int* term);
static Node* parse_arg(P* p);
static Node* parse_item(P* p, bool single);

static Node* nnew(P* p, int type)
{
    Node* n = ar_alloc(p->ar, sizeof *n);
    n->type = (unsigned char)type;
    n->cls = C_ORD;
    n->limits = -1;
    n->has_color = p->has_color;
    n->rgba = p->rgba;
    return n;
}

static Node* nstr(P* p, int type, const char* s, size_t len, int cls)
{
    Node* n = nnew(p, type);
    n->text = ar_utf8(p->ar, s, len, &n->tn);
    n->cls = (unsigned char)cls;
    return n;
}

static Node* nsym(P* p, uint32_t cp, int cls)
{
    char buf[4];
    int k = utf8_enc(cp, buf);
    return nstr(p, N_SYM, buf, (size_t)k, cls);
}

/* Italic corrections of the math italic letters in hundredths of an em
 * (cmmi10 values, scaled down a little). The host only reports vertical
 * ink, so this is how a superscript after `f` or `V` clears the overhang
 * while `a^2` stays tight. */
static const unsigned char k_ic_upper[26] = {
    0, 4, 6, 2, 5, 11, 0, 6, 6, 8, 6, 0, 9, 9, 2, 11, 0, 1, 5, 11, 9, 18, 11, 6, 18, 6
};
static const unsigned char k_ic_lower[26] = {
    0, 0, 0, 0, 0, 9, 3, 0, 0, 5, 2, 2, 0, 0, 0, 0, 3, 2, 0, 0, 0, 3, 2, 0, 3, 3
};

/* A symbol run through the current alphabet; fval keeps its italic
 * correction (em). */
static Node* nsym_font(P* p, uint32_t cp, int cls, int font)
{
    bool it;
    Node* n = nsym(p, map_cp(cp, font, &it), cls);
    n->italic = it;
    if (it && cp < 0x80 && is_alpha((int)cp))
        n->fval = (cp <= 'Z' ? k_ic_upper[cp - 'A'] : k_ic_lower[cp - 'a']) / 100.0f;
    else if (it)
        n->fval = 0.02f;
    return n;
}

static Node* nspace(P* p, float em)
{
    Node* n = nnew(p, N_SPACE);
    n->fval = em;
    return n;
}

/* Unknown or misplaced command, shown as its own source (MathJax style). */
static Node* nerr2(P* p, const char* a, size_t an, const char* b, size_t bn)
{
    char buf[160];
    if (an > 80) an = 80;
    if (bn > 70) bn = 70;
    memcpy(buf, a, an);
    memcpy(buf + an, b, bn);
    return nstr(p, N_ERR, buf, an + bn, C_ORD);
}

static Node* nerr_cmd(P* p, const char* nm, size_t nl)
{
    return nerr2(p, "\\", 1, nm, nl);
}

static Node* nlist_of(P* p, Node* only)
{
    Node* l = nnew(p, N_LIST);
    l->kids = only;
    return l;
}

/* ---- tokenizer ---- */

/* Whitespace (any control byte counts) and %-comments are insignificant
 * in math mode. */
static void skip_ws(P* p)
{
    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '%') {
            while (p->i < p->n && p->s[p->i] != '\n') p->i++;
            continue;
        }
        if (c <= ' ' || c == 0x7F) { p->i++; continue; }
        break;
    }
}

/* At a backslash: consumes the control sequence and returns its name: a run
 * of letters, or one (whole UTF-8) character. Empty at end of input. */
static size_t read_cmd(P* p, const char** name)
{
    p->i++;
    size_t st = p->i;
    *name = p->s + st;
    if (p->i >= p->n) return 0;
    if (is_alpha((unsigned char)p->s[p->i])) {
        while (p->i < p->n && is_alpha((unsigned char)p->s[p->i])) p->i++;
    } else {
        uint32_t cp;
        p->i += utf8_dec(p->s + p->i, p->n - p->i, &cp);
    }
    return p->i - st;
}

/* Name of the control sequence at p->i without consuming it, or 0. */
static size_t peek_cmd(P* p, const char** name)
{
    if (p->i >= p->n || p->s[p->i] != '\\') return 0;
    size_t save = p->i;
    size_t nl = read_cmd(p, name);
    p->i = save;
    return nl;
}

static bool eat_star(P* p)
{
    if (p->i < p->n && p->s[p->i] == '*') { p->i++; return true; }
    return false;
}

/* Raw text of the next argument: the inside of a balanced {...}, or one
 * token. For arguments that are not math: colours, env names, lengths. */
static void read_raw_arg(P* p, const char** out, size_t* outn)
{
    skip_ws(p);
    *out = p->s + p->i;
    *outn = 0;
    if (p->i >= p->n) return;
    char c = p->s[p->i];
    if (c == '{') {
        size_t st = ++p->i;
        int depth = 1;
        while (p->i < p->n) {
            char d = p->s[p->i];
            if (d == '\\' && p->i + 1 < p->n) { p->i += 2; continue; }
            if (d == '{') depth++;
            else if (d == '}' && --depth == 0) break;
            p->i++;
        }
        if (p->i > p->n) p->i = p->n;
        *out = p->s + st;
        *outn = p->i - st;
        if (p->i < p->n) p->i++;
        return;
    }
    if (c == '}' || c == '&') return;
    size_t st = p->i;
    if (c == '\\') {
        const char* nm;
        read_cmd(p, &nm);
    } else {
        uint32_t cp;
        p->i += utf8_dec(p->s + p->i, p->n - p->i, &cp);
    }
    *out = p->s + st;
    *outn = p->i - st;
}

/* Optional [..] argument (no nesting); false when absent. */
static bool read_opt_raw(P* p, const char** out, size_t* outn)
{
    skip_ws(p);
    if (p->i >= p->n || p->s[p->i] != '[') return false;
    size_t st = ++p->i;
    while (p->i < p->n && p->s[p->i] != ']') p->i++;
    *out = p->s + st;
    *outn = p->i - st;
    if (p->i < p->n) p->i++;
    return true;
}

static void trim(const char** s, size_t* n)
{
    while (*n && (unsigned char)(*s)[0] <= ' ') { (*s)++; (*n)--; }
    while (*n && (unsigned char)(*s)[*n - 1] <= ' ') (*n)--;
}

/* "1.5em", "-3mu", "10pt" ... -> em (mu = 1/18 em, pt = 1/10 em as at 10pt).
 * Returns false when there is no number. */
static bool parse_len(const char* s, size_t n, float* em)
{
    size_t i = 0;
    while (i < n && (unsigned char)s[i] <= ' ') i++;
    float sign = 1;
    while (i < n && (s[i] == '-' || s[i] == '+')) { if (s[i] == '-') sign = -sign; i++; }
    double v = 0, scale = 0;
    int digits = 0;
    while (i < n && (is_digit((unsigned char)s[i]) || s[i] == '.' || s[i] == ',')) {
        if (s[i] == '.' || s[i] == ',') { if (scale == 0) scale = 0.1; else break; }
        else if (scale == 0) { if (v < 1e6) v = v * 10 + (s[i] - '0'); digits++; }
        else { v += (s[i] - '0') * scale; scale *= 0.1; digits++; }
        i++;
    }
    if (!digits) return false;
    while (i < n && (unsigned char)s[i] <= ' ') i++;
    char u0 = i < n ? s[i] : 0, u1 = i + 1 < n ? s[i + 1] : 0;
    double f;
    if (u0 == 'e' && u1 == 'm') f = 1;
    else if (u0 == 'e' && u1 == 'x') f = 0.43;
    else if (u0 == 'm' && u1 == 'u') f = 1.0 / 18;
    else if (u0 == 'p' && u1 == 'x') f = 1.0 / 16;
    else if (u0 == 'm' && u1 == 'm') f = 0.2845;
    else if (u0 == 'c' && u1 == 'm') f = 2.845;
    else if (u0 == 'i' && u1 == 'n') f = 7.227;
    else if (u0 == 'p' && u1 == 'c') f = 1.2;
    else if (u0 == 'b' && u1 == 'p') f = 0.1004;
    else if (u0 == 'd' && u1 == 'd') f = 0.107;
    else if (u0 == 's' && u1 == 'p') f = 0.0;
    else f = 0.1;   /* pt, or no unit */
    double r = sign * v * f;
    if (r > 50) r = 50;
    if (r < -50) r = -50;
    *em = (float)r;
    return true;
}

/* Length directly in the token stream (\kern1em, \mskip 3mu plus 1fil). */
static float read_inline_len(P* p)
{
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == '{') {
        const char* s;
        size_t n;
        float em = 0;
        read_raw_arg(p, &s, &n);
        parse_len(s, n, &em);
        return em;
    }
    size_t st = p->i;
    while (p->i < p->n && (is_digit((unsigned char)p->s[p->i]) || p->s[p->i] == '.' ||
                           p->s[p->i] == ',' || p->s[p->i] == '-' || p->s[p->i] == '+' ||
                           p->s[p->i] == ' '))
        p->i++;
    while (p->i < p->n && is_alpha((unsigned char)p->s[p->i])) p->i++;
    float em = 0;
    parse_len(p->s + st, p->i - st, &em);
    /* glue stretch/shrink: "plus 1fil minus 2pt" is read and dropped */
    for (int k = 0; k < 2; k++) {
        size_t save = p->i;
        skip_ws(p);
        if (p->i + 4 <= p->n && (memcmp(p->s + p->i, "plus", 4) == 0 ||
                                 (p->i + 5 <= p->n && memcmp(p->s + p->i, "minus", 5) == 0))) {
            while (p->i < p->n && is_alpha((unsigned char)p->s[p->i])) p->i++;
            skip_ws(p);
            while (p->i < p->n && (is_digit((unsigned char)p->s[p->i]) || p->s[p->i] == '.' ||
                                   p->s[p->i] == '-'))
                p->i++;
            while (p->i < p->n && is_alpha((unsigned char)p->s[p->i])) p->i++;
        } else {
            p->i = save;
            break;
        }
    }
    return em;
}

/* ---- colours ---- */

typedef struct ColorName { const char* name; unsigned rgb; } ColorName;

static const ColorName k_colors[] = {
    {"red",0xFF0000},{"green",0x008000},{"blue",0x0000FF},{"black",0x000000},
    {"white",0xFFFFFF},{"gray",0x808080},{"grey",0x808080},{"orange",0xFFA500},
    {"purple",0x800080},{"magenta",0xFF00FF},{"cyan",0x00FFFF},{"yellow",0xFFFF00},
    {"brown",0xA52A2A},{"teal",0x008080},{"lime",0x00FF00},{"pink",0xFFC0CB},
    {"olive",0x808000},{"violet",0xEE82EE},{"navy",0x000080},{"maroon",0x800000},
    {"darkgray",0x404040},{"lightgray",0xBFBFBF},{"silver",0xC0C0C0},{"gold",0xFFD700},
    {"indigo",0x4B0082},{"aqua",0x00FFFF},{"fuchsia",0xFF00FF},
};

static int hexv(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_hex(const char* s, size_t n, unsigned* rgb)
{
    if (n && s[0] == '#') { s++; n--; }
    if (n != 6 && n != 3) return false;
    unsigned v = 0;
    for (size_t i = 0; i < n; i++) {
        int h = hexv(s[i]);
        if (h < 0) return false;
        v = (v << 4) | (unsigned)h;
        if (n == 3) v = (v << 4) | (unsigned)h;
    }
    *rgb = v;
    return true;
}

/* Colour spec (with optional xcolor model) -> 0xRRGGBBAA. */
static bool parse_color(const char* s, size_t n, const char* model, size_t mn, unsigned* rgba)
{
    trim(&s, &n);
    unsigned rgb = 0;
    if (mn && (nm_eq(model, mn, "rgb") || nm_eq(model, mn, "RGB"))) {
        float div = nm_eq(model, mn, "rgb") ? 1.0f : 255.0f;
        float c[3] = {0, 0, 0};
        size_t i = 0;
        for (int k = 0; k < 3 && i < n; k++) {
            size_t st = i;
            while (i < n && s[i] != ',') i++;
            float v = 0;
            /* reuse the length parser: a bare number is v * 0.1 */
            if (parse_len(s + st, i - st, &v)) v *= 10.0f;
            c[k] = v / div;
            if (c[k] < 0) c[k] = 0;
            if (c[k] > 1) c[k] = 1;
            if (i < n) i++;
        }
        rgb = ((unsigned)lroundf(c[0] * 255) << 16) | ((unsigned)lroundf(c[1] * 255) << 8) |
              (unsigned)lroundf(c[2] * 255);
    } else if (mn && nm_eq(model, mn, "gray")) {
        float v = 0;
        if (parse_len(s, n, &v)) v *= 10.0f;
        if (v < 0) v = 0;
        if (v > 1) v = 1;
        unsigned g = (unsigned)lroundf(v * 255);
        rgb = (g << 16) | (g << 8) | g;
    } else if ((mn && nm_eq(model, mn, "HTML")) || (n && s[0] == '#')) {
        if (!parse_hex(s, n, &rgb)) return false;
    } else {
        size_t k = 0;
        while (k < n && s[k] != '!') k++;   /* xcolor "red!50": take the base name */
        bool found = false;
        for (size_t i = 0; i < sizeof k_colors / sizeof k_colors[0]; i++) {
            if (nm_eq(s, k, k_colors[i].name)) { rgb = k_colors[i].rgb; found = true; break; }
        }
        if (!found && !parse_hex(s, n, &rgb)) return false;
    }
    *rgba = (rgb << 8) | 0xFF;
    return true;
}

/* Reads [model]{spec}; false if the colour is unknown (the caller then
 * leaves the colour unchanged). */
static bool read_color(P* p, unsigned* rgba)
{
    const char* m = NULL;
    size_t mn = 0;
    if (!read_opt_raw(p, &m, &mn)) mn = 0;
    const char* s;
    size_t n;
    read_raw_arg(p, &s, &n);
    return parse_color(s, n, m, mn, rgba);
}

/* ---- text mode ---- */

/* \text{...} contents to UTF-8: spaces kept (collapsed like TeX), braces
 * dropped, the usual escapes and ligatures (-- ---, `` '') honoured, other
 * commands dropped (so \text{\textbf{x}} still shows x). */
static char* text_convert(P* p, const char* s, size_t n, int font, size_t* outn)
{
    char* d = ar_alloc(p->ar, n * 4 + 4);
    size_t o = 0, i = 0;
    bool sp = false;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t cp;
        if (c <= ' ') {
            if (!sp) d[o++] = ' ';
            sp = true;
            i++;
            continue;
        }
        sp = false;
        if (c == '{' || c == '}' || c == '$') { i++; continue; }
        if (c == '~') { d[o++] = ' '; i++; continue; }
        if (c == '-') {
            if (i + 2 < n && s[i + 1] == '-' && s[i + 2] == '-') { o += (size_t)utf8_enc(0x2014, d + o); i += 3; }
            else if (i + 1 < n && s[i + 1] == '-') { o += (size_t)utf8_enc(0x2013, d + o); i += 2; }
            else { d[o++] = '-'; i++; }
            continue;
        }
        if (c == '`' || c == '\'') {
            bool dbl = i + 1 < n && s[i + 1] == (char)c;
            cp = c == '`' ? (dbl ? 0x201C : 0x2018) : (dbl ? 0x201D : 0x2019);
            o += (size_t)utf8_enc(cp, d + o);
            i += dbl ? 2 : 1;
            continue;
        }
        if (c == '\\') {
            i++;
            if (i >= n) break;
            if (is_alpha((unsigned char)s[i])) {
                size_t st = i;
                while (i < n && is_alpha((unsigned char)s[i])) i++;
                const char* nm = s + st;
                size_t nl = i - st;
                if (nm_eq(nm, nl, "textbackslash") || nm_eq(nm, nl, "backslash")) d[o++] = '\\';
                else if (nm_eq(nm, nl, "ldots") || nm_eq(nm, nl, "dots")) o += (size_t)utf8_enc(0x2026, d + o);
                else if (nm_eq(nm, nl, "quad") || nm_eq(nm, nl, "qquad")) { d[o++] = ' '; d[o++] = ' '; }
                else if (nm_eq(nm, nl, "S")) o += (size_t)utf8_enc(0xA7, d + o);
                /* skip the space TeX swallows after a control word */
                while (i < n && s[i] == ' ') i++;
                continue;
            }
            i += utf8_dec(s + i, n - i, &cp);
            if (cp == '{' || cp == '}' || cp == '$' || cp == '&' || cp == '%' || cp == '#' || cp == '_')
                d[o++] = (char)cp;
            else if (cp == ' ' || cp == ',' || cp == ';' || cp == ':' || cp == '\\' || cp == '>')
                d[o++] = ' ';
            continue;
        }
        i += utf8_dec(s + i, n - i, &cp);
        bool it;
        if (cp < 0x20) cp = ' ';
        o += (size_t)utf8_enc(font == F_RM ? cp : map_cp(cp, font, &it), d + o);
    }
    d[o] = 0;
    *outn = o;
    return d;
}

static Node* parse_text(P* p, int font, int type, int cls)
{
    const char* s;
    size_t n;
    read_raw_arg(p, &s, &n);
    Node* t = nnew(p, type);
    t->cls = (unsigned char)cls;
    t->text = text_convert(p, s, n, font, &t->tn);
    return t;
}

/* ---- delimiters ---- */

/* The delimiter after \left etc. Returns 0 for '.' (null delimiter) and for
 * anything that is not a delimiter, which is then left unconsumed. */
static uint32_t parse_delim(P* p)
{
    skip_ws(p);
    if (p->i >= p->n) return 0;
    unsigned char c = (unsigned char)p->s[p->i];
    switch (c) {
    case '(': case ')': case '[': case ']': case '|': case '/':
        p->i++;
        return c;
    case '.': p->i++; return 0;
    case '<': p->i++; return 0x27E8;
    case '>': p->i++; return 0x27E9;
    default: break;
    }
    if (c == '\\') {
        size_t save = p->i;
        const char* nm;
        size_t nl = read_cmd(p, &nm);
        for (size_t k = 0; k < sizeof k_delims / sizeof k_delims[0]; k++)
            if (nm_eq(nm, nl, k_delims[k].name)) return k_delims[k].cp;
        p->i = save;
        return 0;
    }
    if (c >= 0x80) {
        uint32_t cp;
        size_t len = utf8_dec(p->s + p->i, p->n - p->i, &cp);
        if (cp == 0x27E8 || cp == 0x27E9 || cp == 0x2016 || (cp >= 0x2308 && cp <= 0x230B)) {
            p->i += len;
            return cp;
        }
    }
    return 0;
}

/* ---- composite constructs ---- */

static Node* parse_leftright(P* p)
{
    Node* n = nnew(p, N_LEFTRIGHT);
    n->cls = C_INNER;
    n->d1 = parse_delim(p);
    Node** tail = &n->kids;
    for (;;) {
        int t;
        Node* seg = parse_list(p, S_RIGHT, &t);
        seg->d1 = NODELIM;
        *tail = seg;
        tail = &seg->next;
        if (p->too_deep) break;
        if (t == T_MIDDLE) {
            const char* nm;
            read_cmd(p, &nm);
            seg->d1 = parse_delim(p);
            continue;
        }
        if (t == T_RIGHT) {
            const char* nm;
            read_cmd(p, &nm);
            n->d2 = parse_delim(p);
        } else {
            n->d2 = 0;   /* missing \right: behave as \right. */
        }
        break;
    }
    return n;
}

/* `\\[2pt]`: extra row space, accepted only if it really is a length so
 * `\\ [a,b]` in a row of interval notation is left alone. */
static float read_row_extra(P* p)
{
    size_t save = p->i;
    const char* s;
    size_t n;
    float em = 0;
    if (read_opt_raw(p, &s, &n) && parse_len(s, n, &em)) return em;
    p->i = save;
    return 0;
}

/* Cells and rows of an environment body (or of the whole formula): `&`
 * separates cells, `\\` rows. Returns the terminator that stopped it. */
static int parse_rows(P* p, Node* env, unsigned stop)
{
    Node** rtail = &env->kids;
    int t = T_EOF;
    for (;;) {
        Node* row = nnew(p, N_ROW);
        *rtail = row;
        rtail = &row->next;
        Node** ctail = &row->kids;
        for (;;) {
            Node* cell = parse_list(p, stop, &t);
            *ctail = cell;
            ctail = &cell->next;
            if (t == T_AMP && !p->too_deep) { p->i++; continue; }
            break;
        }
        if (t == T_ROW && !p->too_deep) {
            const char* nm;
            read_cmd(p, &nm);
            row->fval = read_row_extra(p);
            continue;
        }
        break;
    }
    return t;
}

/* Column spec of \begin{array}{...}: keeps l/c/r, ignores rules and @{}. */
static void parse_colspec(P* p, Node* env)
{
    const char* s;
    size_t n;
    read_raw_arg(p, &s, &n);
    char* d = ar_alloc(p->ar, n + 1);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == 'l' || c == 'c' || c == 'r') d[o++] = c;
        else if (c == 'p' || c == 'm' || c == 'b' || c == '@' || c == '!' || c == '*' || c == '>' || c == '<') {
            if (c == 'p' || c == 'm' || c == 'b') d[o++] = 'l';
            /* skip the braced argument(s) that follow */
            int groups = c == '*' ? 2 : 1;
            while (groups-- > 0) {
                while (i + 1 < n && s[i + 1] == ' ') i++;
                if (i + 1 < n && s[i + 1] == '{') {
                    int depth = 0;
                    for (i = i + 1; i < n; i++) {
                        if (s[i] == '{') depth++;
                        else if (s[i] == '}' && --depth == 0) break;
                    }
                }
            }
        }
    }
    env->text = d;
    env->tn = o;
}

static Node* parse_env(P* p)
{
    const char* nm;
    size_t nl;
    read_raw_arg(p, &nm, &nl);
    trim(&nm, &nl);
    const EnvDef* d = NULL;
    for (size_t k = 0; k < sizeof k_envs / sizeof k_envs[0]; k++)
        if (nm_eq(nm, nl, k_envs[k].name)) { d = &k_envs[k]; break; }
    Node* err = NULL;
    if (!d) {
        err = nerr2(p, "\\begin{", 7, nm, nl);
        d = &k_envs[0];
    }
    Node* n = nnew(p, N_ENV);
    n->ival = d->kind;
    n->ival2 = d->flags;
    n->d1 = d->l;
    n->d2 = d->r;
    if (d->flags & EF_SPEC) {
        const char* s;
        size_t sn;
        read_opt_raw(p, &s, &sn);   /* [t]/[b] position: ignored */
        parse_colspec(p, n);
    } else if (d->kind == E_ALIGNED && (d->flags & EF_ALT)) {
        const char* s;
        size_t sn;
        read_raw_arg(p, &s, &sn);   /* alignat column count */
    }
    int t = parse_rows(p, n, S_ROWS);
    if (t == T_END && !p->too_deep) {
        const char* e;
        size_t en;
        read_cmd(p, &e);
        read_raw_arg(p, &e, &en);
    }
    if (err) {
        err->next = n;
        return nlist_of(p, err);
    }
    return n;
}

static Node* parse_substack(P* p)
{
    Node* n = nnew(p, N_ENV);
    n->ival = E_SUBSTACK;
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == '{') {
        p->i++;
        int t = parse_rows(p, n, S_ROWS);
        if (t == T_RBRACE) p->i++;
    } else {
        Node* row = nnew(p, N_ROW);
        row->kids = parse_arg(p);
        n->kids = row;
    }
    return n;
}

/* Class of a group as amsmath's \binrel@ sees it: a single bin/rel atom
 * lends its class to \overset and friends. */
static int group_class(Node* g)
{
    if (g && g->type == N_LIST && g->kids && !g->kids->next) return g->kids->cls;
    if (g && g->type != N_LIST) return g->cls;
    return C_ORD;
}

static Node* as_list(P* p, Node* n)
{
    if (n && n->type == N_LIST) return n;
    return nlist_of(p, n);
}

/* `\not X`: a ready-made negated glyph when Unicode has one, else X with a
 * slash drawn through it. */
static Node* parse_not(P* p)
{
    static const uint32_t pairs[][2] = {
        {'=',0x2260},{0x2208,0x2209},{0x2282,0x2284},{0x2283,0x2285},{0x2286,0x2288},
        {0x2287,0x2289},{'<',0x226E},{'>',0x226F},{0x2264,0x2270},{0x2265,0x2271},
        {0x2261,0x2262},{0x223C,0x2241},{0x2248,0x2249},{0x2223,0x2224},{0x2225,0x2226},
        {0x2203,0x2204},{0x2245,0x2247},{0x2243,0x2244},{0x227A,0x2280},{0x227B,0x2281},
        {0x220B,0x220C},{0x22A2,0x22AC},{0x22A8,0x22AD},
    };
    Node* t = parse_arg(p);
    Node* one = t;
    if (one && one->type == N_LIST && one->kids && !one->kids->next) one = one->kids;
    if (one && one->type == N_SYM) {
        uint32_t cp;
        char tmp[4];
        size_t used = one->tn ? utf8_dec(one->text, one->tn, &cp) : 0;
        if (used && used == one->tn && (size_t)utf8_enc(cp, tmp) == used) {
            for (size_t k = 0; k < sizeof pairs / sizeof pairs[0]; k++) {
                if (pairs[k][0] == cp) {
                    Node* r = nsym(p, pairs[k][1], one->cls);
                    return r;
                }
            }
        }
    }
    Node* n = nnew(p, N_NOT);
    n->a = t;
    n->cls = (unsigned char)group_class(t);
    if (n->cls == C_ORD && one) n->cls = one->cls;
    return n;
}

/* \xrightarrow[below]{above} & co. */
static Node* parse_xarrow(P* p, int kind)
{
    Node* n = nnew(p, N_XARROW);
    n->cls = C_REL;
    n->ival = kind;
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == '[') {
        p->i++;
        int t;
        n->b = parse_list(p, S_RBRACK, &t);
        if (t == T_RBRACK) p->i++;
    }
    n->a = parse_arg(p);
    return n;
}

static int font_from_name(const char* nm, size_t nl)
{
    if (nm_eq(nm, nl, "mathrm") || nm_eq(nm, nl, "rm") || nm_eq(nm, nl, "mathup")) return F_RM;
    if (nm_eq(nm, nl, "mathit") || nm_eq(nm, nl, "it")) return F_IT;
    if (nm_eq(nm, nl, "mathbf") || nm_eq(nm, nl, "bf") || nm_eq(nm, nl, "Bold")) return F_BF;
    if (nm_eq(nm, nl, "boldsymbol") || nm_eq(nm, nl, "bm") || nm_eq(nm, nl, "pmb") ||
        nm_eq(nm, nl, "mathbfit") || nm_eq(nm, nl, "bold")) return F_BI;
    if (nm_eq(nm, nl, "mathbb") || nm_eq(nm, nl, "Bbb") || nm_eq(nm, nl, "doublestruck")) return F_BB;
    if (nm_eq(nm, nl, "mathcal") || nm_eq(nm, nl, "mathscr") || nm_eq(nm, nl, "cal") ||
        nm_eq(nm, nl, "scr")) return F_CAL;
    if (nm_eq(nm, nl, "mathfrak") || nm_eq(nm, nl, "frak")) return F_FRAK;
    if (nm_eq(nm, nl, "mathsf") || nm_eq(nm, nl, "sf")) return F_SF;
    if (nm_eq(nm, nl, "mathtt") || nm_eq(nm, nl, "tt")) return F_TT;
    if (nm_eq(nm, nl, "mathnormal")) return F_MATH;
    return -1;
}

static Node* parse_cmd(P* p)
{
    const char* nm;
    size_t nl = read_cmd(p, &nm);
    if (nl == 0) return nerr2(p, "\\", 1, "", 0);

    /* control symbols */
    if (nl == 1 && !is_alpha((unsigned char)nm[0])) {
        switch (nm[0]) {
        case ',': return nspace(p, 3.0f / 18);
        case ':': case '>': return nspace(p, 4.0f / 18);
        case ';': return nspace(p, 5.0f / 18);
        case '!': return nspace(p, -3.0f / 18);
        case ' ': case '\t': case '\n': case '\r': return nspace(p, 0.333f);
        case '{': return nsym(p, '{', C_OPEN);
        case '}': return nsym(p, '}', C_CLOSE);
        case '|': return nsym(p, 0x2016, C_ORD);
        case '%': case '$': case '&': case '#': case '_': return nsym(p, (unsigned char)nm[0], C_ORD);
        case '\\': case '/': return NULL;
        default: return nerr_cmd(p, nm, nl);
        }
    }

    const Sym* sy = find_sym(nm, nl);
    if (sy) {
        Node* n = nsym_font(p, sy->cp, sy->cls, p->font);
        if (nm_eq(nm, nl, "iff") || nm_eq(nm, nl, "implies") || nm_eq(nm, nl, "impliedby")) {
            /* amsmath pads these with \; on both sides */
            Node* l = nnew(p, N_LIST);
            l->cls = C_REL;
            Node* s1 = nspace(p, 5.0f / 18);
            Node* s2 = nspace(p, 5.0f / 18);
            s1->next = n;
            n->next = s2;
            l->kids = s1;
            return l;
        }
        return n;
    }
    /* \varGamma ... : italic capitals */
    if (nl > 3 && memcmp(nm, "var", 3) == 0) {
        const Sym* g = find_sym(nm + 3, nl - 3);
        if (g && g->cp >= 0x391 && g->cp <= 0x3A9) return nsym_font(p, g->cp, C_ORD, F_IT);
    }
    for (size_t k = 0; k < sizeof k_ops / sizeof k_ops[0]; k++) {
        if (nm_eq(nm, nl, k_ops[k].name)) {
            Node* n = nsym(p, k_ops[k].cp, C_OP);
            n->type = N_OP;
            n->ival = k_ops[k].kind;
            n->limits = k_ops[k].kind == OPK_INT ? 0 : -1;
            return n;
        }
    }
    for (size_t k = 0; k < sizeof k_textops / sizeof k_textops[0]; k++) {
        if (nm_eq(nm, nl, k_textops[k].name)) {
            Node* n = nstr(p, N_OP, k_textops[k].text, strlen(k_textops[k].text), C_OP);
            n->ival = OPK_TEXT;
            n->limits = k_textops[k].limits ? -1 : 0;
            return n;
        }
    }
    for (size_t k = 0; k < sizeof k_accents / sizeof k_accents[0]; k++) {
        if (nm_eq(nm, nl, k_accents[k].name)) {
            Node* n = nnew(p, N_ACCENT);
            n->ival = k_accents[k].kind;
            n->ival2 = k_accents[k].wide;
            n->a = parse_arg(p);
            if (n->ival == A_OBRACE || n->ival == A_UBRACE) {
                /* TeX: \overbrace is a \mathop with \limits, so a following
                 * ^{label} / _{label} lands above / below the brace */
                n->cls = C_OP;
                n->limits = 1;
            }
            return n;
        }
    }

    int f = font_from_name(nm, nl);
    if (f >= 0) {
        if (nm_eq(nm, nl, "rm") || nm_eq(nm, nl, "it") || nm_eq(nm, nl, "bf") ||
            nm_eq(nm, nl, "cal") || nm_eq(nm, nl, "sf") || nm_eq(nm, nl, "tt") ||
            nm_eq(nm, nl, "scr") || nm_eq(nm, nl, "frak")) {
            p->font = f;   /* old-style switch: rest of the group */
            return NULL;
        }
        int save = p->font;
        p->font = f;
        Node* a = parse_arg(p);
        p->font = save;
        return a;
    }

#define IS(lit) nm_eq(nm, nl, lit)
    if (IS("frac") || IS("dfrac") || IS("tfrac") || IS("cfrac")) {
        Node* n = nnew(p, N_FRAC);
        n->ival = 1;
        n->ival2 = (IS("dfrac") || IS("cfrac")) ? 0 : IS("tfrac") ? 2 : -1;
        n->a = parse_arg(p);
        n->b = parse_arg(p);
        return n;
    }
    if (IS("binom") || IS("dbinom") || IS("tbinom")) {
        Node* n = nnew(p, N_FRAC);
        n->ival = 0;
        n->ival2 = IS("dbinom") ? 0 : IS("tbinom") ? 2 : -1;
        n->d1 = '(';
        n->d2 = ')';
        n->a = parse_arg(p);
        n->b = parse_arg(p);
        return n;
    }
    if (IS("sqrt")) {
        Node* n = nnew(p, N_SQRT);
        skip_ws(p);
        if (p->i < p->n && p->s[p->i] == '[') {
            p->i++;
            int t;
            n->b = parse_list(p, S_RBRACK, &t);
            if (t == T_RBRACK) p->i++;
        }
        n->a = parse_arg(p);
        return n;
    }
    if (IS("left")) return parse_leftright(p);
    if (IS("right") || IS("middle")) {
        Node* e = nerr_cmd(p, nm, nl);
        parse_delim(p);
        return e;
    }
    {
        /* \big( \Bigl[ \biggr\} \Biggm| ... */
        static const char* bigs[] = {"big", "Big", "bigg", "Bigg"};
        for (int k = 3; k >= 0; k--) {
            size_t bl = strlen(bigs[k]);
            if (nl >= bl && nl <= bl + 1 && memcmp(nm, bigs[k], bl) == 0) {
                int cls = C_ORD;
                if (nl == bl + 1) {
                    char s = nm[bl];
                    if (s == 'l') cls = C_OPEN;
                    else if (s == 'r') cls = C_CLOSE;
                    else if (s == 'm') cls = C_REL;
                    else continue;
                }
                Node* n = nnew(p, N_BIGDELIM);
                n->cls = (unsigned char)cls;
                n->ival = k + 1;
                n->d1 = parse_delim(p);
                return n;
            }
        }
    }
    if (IS("begin")) return parse_env(p);
    if (IS("end")) {
        const char* s;
        size_t n;
        read_raw_arg(p, &s, &n);
        return nerr2(p, "\\end{", 5, s, n);
    }
    if (IS("text") || IS("textrm") || IS("textnormal") || IS("mbox") || IS("hbox") ||
        IS("textup") || IS("textmd"))
        return parse_text(p, F_RM, N_TEXT, C_ORD);
    if (IS("textbf")) return parse_text(p, F_BF, N_TEXT, C_ORD);
    if (IS("textit") || IS("emph") || IS("textsl")) return parse_text(p, F_IT, N_TEXT, C_ORD);
    if (IS("textsf")) return parse_text(p, F_SF, N_TEXT, C_ORD);
    if (IS("texttt")) return parse_text(p, F_TT, N_TEXT, C_ORD);
    if (IS("operatorname") || IS("operatornamewithlimits")) {
        bool star = eat_star(p) || IS("operatornamewithlimits");
        Node* n = parse_text(p, F_RM, N_OP, C_OP);
        n->ival = OPK_TEXT;
        n->limits = star ? -1 : 0;
        return n;
    }
    if (IS("quad")) return nspace(p, 1.0f);
    if (IS("qquad")) return nspace(p, 2.0f);
    if (IS("enspace") || IS("enskip")) return nspace(p, 0.5f);
    if (IS("thinspace")) return nspace(p, 3.0f / 18);
    if (IS("medspace")) return nspace(p, 4.0f / 18);
    if (IS("thickspace")) return nspace(p, 5.0f / 18);
    if (IS("negthinspace")) return nspace(p, -3.0f / 18);
    if (IS("negmedspace")) return nspace(p, -4.0f / 18);
    if (IS("negthickspace")) return nspace(p, -5.0f / 18);
    if (IS("space") || IS("nobreakspace")) return nspace(p, 0.333f);
    if (IS("hspace")) {
        eat_star(p);
        const char* s;
        size_t n;
        float em = 0;
        read_raw_arg(p, &s, &n);
        parse_len(s, n, &em);
        return nspace(p, em);
    }
    if (IS("kern") || IS("mkern") || IS("hskip") || IS("mskip") || IS("mspace"))
        return nspace(p, read_inline_len(p));
    if (IS("phantom") || IS("hphantom") || IS("vphantom") || IS("smash")) {
        Node* n = nnew(p, N_PHANTOM);
        n->ival = IS("phantom") ? 0 : IS("hphantom") ? 1 : IS("vphantom") ? 2 : 3;
        if (n->ival == 3) {
            const char* s;
            size_t sn;
            read_opt_raw(p, &s, &sn);
        }
        n->a = parse_arg(p);
        return n;
    }
    if (IS("mathstrut") || IS("strut")) {
        Node* n = nnew(p, N_STRUT);
        n->ival = IS("mathstrut");
        return n;
    }
    if (IS("displaystyle") || IS("textstyle") || IS("scriptstyle") || IS("scriptscriptstyle")) {
        Node* n = nnew(p, N_STYLE);
        n->ival = IS("displaystyle") ? 0 : IS("textstyle") ? 2 : IS("scriptstyle") ? 4 : 6;
        return n;
    }
    if (IS("color")) {
        unsigned c;
        if (read_color(p, &c)) { p->has_color = true; p->rgba = c; }
        return NULL;
    }
    if (IS("textcolor")) {
        unsigned c;
        bool ok = read_color(p, &c);
        bool hc = p->has_color;
        unsigned rg = p->rgba;
        if (ok) { p->has_color = true; p->rgba = c; }
        Node* a = parse_arg(p);
        p->has_color = hc;
        p->rgba = rg;
        return a;
    }
    if (IS("colorbox")) {
        unsigned c;
        read_color(p, &c);
        return parse_text(p, F_RM, N_TEXT, C_ORD);
    }
    if (IS("boxed")) {
        Node* n = nnew(p, N_BOXED);
        n->a = parse_arg(p);
        return n;
    }
    if (IS("fbox") || IS("framebox")) {
        Node* n = nnew(p, N_BOXED);
        n->a = parse_text(p, F_RM, N_TEXT, C_ORD);
        return n;
    }
    if (IS("cancel") || IS("bcancel") || IS("xcancel") || IS("sout")) {
        Node* n = nnew(p, N_CANCEL);
        n->ival = IS("cancel") ? 0 : IS("bcancel") ? 1 : IS("xcancel") ? 2 : 3;
        n->a = parse_arg(p);
        return n;
    }
    if (IS("not")) return parse_not(p);
    if (IS("stackrel") || IS("overset") || IS("underset")) {
        Node* n = nnew(p, N_OVERUNDER);
        Node* first = parse_arg(p);
        n->a = parse_arg(p);
        if (IS("underset")) n->c = first;
        else n->b = first;
        n->cls = IS("stackrel") ? C_REL : (unsigned char)group_class(n->a);
        return n;
    }
    if (IS("substack")) return parse_substack(p);
    if (IS("xrightarrow")) return parse_xarrow(p, 0);
    if (IS("xleftarrow")) return parse_xarrow(p, 1);
    if (IS("xleftrightarrow")) return parse_xarrow(p, 2);
    if (IS("xRightarrow")) return parse_xarrow(p, 3);
    if (IS("xLeftarrow")) return parse_xarrow(p, 4);
    if (IS("xLeftrightarrow")) return parse_xarrow(p, 5);
    if (IS("xmapsto")) return parse_xarrow(p, 6);
    if (IS("xhookrightarrow")) return parse_xarrow(p, 0);
    if (IS("xhookleftarrow")) return parse_xarrow(p, 1);
    {
        static const struct { const char* n; int c; } cls[] = {
            {"mathord",C_ORD},{"mathop",C_OP},{"mathbin",C_BIN},{"mathrel",C_REL},
            {"mathopen",C_OPEN},{"mathclose",C_CLOSE},{"mathpunct",C_PUNCT},
            {"mathinner",C_INNER},{"ensuremath",C_ORD},
        };
        for (size_t k = 0; k < sizeof cls / sizeof cls[0]; k++) {
            if (IS(cls[k].n)) {
                Node* g = as_list(p, parse_arg(p));
                g->cls = (unsigned char)cls[k].c;
                g->limits = -1;
                return g;
            }
        }
    }
    if (IS("bmod")) return nstr(p, N_TEXT, "mod", 3, C_BIN);
    if (IS("mod") || IS("pmod") || IS("pod")) {
        /* amsmath: \mod = 18mu "mod" 6mu; \pmod{n} = 18mu (mod n); \pod{n} = 18mu (n) */
        Node* l = nnew(p, N_LIST);
        Node** t = &l->kids;
        *t = nspace(p, 1.0f); t = &(*t)->next;
        if (!IS("mod")) { *t = nsym(p, '(', C_OPEN); t = &(*t)->next; }
        if (!IS("pod")) {
            *t = nstr(p, N_TEXT, "mod", 3, C_ORD); t = &(*t)->next;
            *t = nspace(p, 6.0f / 18); t = &(*t)->next;
        }
        if (!IS("mod")) {
            *t = parse_arg(p); t = &(*t)->next;
            *t = nsym(p, ')', C_CLOSE);
        }
        return l;
    }
    if (IS("label") || IS("tag") || IS("eqref") || IS("ref")) {
        const char* s;
        size_t n;
        eat_star(p);
        read_raw_arg(p, &s, &n);
        return NULL;
    }
    if (IS("nonumber") || IS("notag") || IS("relax") || IS("limits") || IS("nolimits") ||
        IS("displaylimits") || IS("hline") || IS("hdashline") || IS("allowbreak") ||
        IS("nobreak") || IS("tiny") || IS("scriptsize") || IS("footnotesize") ||
        IS("small") || IS("normalsize") || IS("large") || IS("Large") || IS("LARGE") ||
        IS("huge") || IS("Huge") || IS("nolinebreak") || IS("over") ||
        IS("atop") || IS("choose") || IS("brack") || IS("brace") || IS("newline") || IS("cr"))
        return NULL;
#undef IS
    return nerr_cmd(p, nm, nl);
}

/* One atom: a group, a command or a character. `single` stops digit runs
 * (`x^23` raises only the 2, as in TeX). May return NULL for commands that
 * produce nothing; always consumes input. */
static Node* parse_item(P* p, bool single)
{
    skip_ws(p);
    if (p->i >= p->n) return NULL;
    unsigned char c = (unsigned char)p->s[p->i];
    if (c == '{') {
        p->i++;
        int t;
        Node* g = parse_list(p, 0, &t);
        if (t == T_RBRACE) p->i++;
        return g;
    }
    if (c == '\\') return parse_cmd(p);
    if (c == '}' || c == '&' || c == '^' || c == '_' || c == '$') { p->i++; return NULL; }
    if (c == '~') { p->i++; return nspace(p, 0.333f); }
    if (is_digit(c)) {
        /* a number is one ord: digits and a decimal point between digits */
        size_t st = p->i++;
        if (!single) {
            while (p->i < p->n) {
                char d = p->s[p->i];
                if (is_digit((unsigned char)d)) p->i++;
                else if (d == '.' && p->i + 1 < p->n && is_digit((unsigned char)p->s[p->i + 1])) p->i++;
                else break;
            }
        }
        char* buf = ar_alloc(p->ar, (p->i - st) * 4 + 1);
        size_t o = 0;
        for (size_t k = st; k < p->i; k++) {
            bool it;
            o += (size_t)utf8_enc(map_cp((unsigned char)p->s[k], p->font, &it), buf + o);
        }
        Node* n = nnew(p, N_SYM);
        n->text = buf;
        n->tn = o;
        return n;
    }
    if (is_alpha(c)) {
        p->i++;
        return nsym_font(p, c, C_ORD, p->font);
    }
    if (c < 0x80) {
        p->i++;
        switch (c) {
        case '+': return nsym(p, '+', C_BIN);
        case '-': return nsym(p, 0x2212, C_BIN);
        case '*': return nsym(p, 0x2217, C_BIN);
        case '=': case '<': case '>': case ':': return nsym(p, c, C_REL);
        case ',': case ';': return nsym(p, c, C_PUNCT);
        case '(': case '[': return nsym(p, c, C_OPEN);
        case ')': case ']': case '!': case '?': return nsym(p, c, C_CLOSE);
        case '\'': return nsym(p, 0x2032, C_ORD);
        default: return nsym(p, c, C_ORD);
        }
    }
    uint32_t cp;
    p->i += utf8_dec(p->s + p->i, p->n - p->i, &cp);
    for (size_t k = 0; k < sizeof k_ops / sizeof k_ops[0]; k++) {
        if (k_ops[k].cp == cp) {
            Node* n = nsym(p, cp, C_OP);
            n->type = N_OP;
            n->ival = k_ops[k].kind;
            n->limits = k_ops[k].kind == OPK_INT ? 0 : -1;
            return n;
        }
    }
    const Sym* sy = find_sym_cp(cp);
    if (cp == 0x2212) return nsym(p, cp, C_BIN);
    return nsym_font(p, cp, sy ? sy->cls : C_ORD, p->font);
}

/* An argument: a braced group or a single atom. A missing argument (end of
 * input, a closing brace, `&`, a row break, ...) gives an empty list and
 * consumes nothing, so the caller's loop sees the terminator. */
static Node* parse_arg(P* p)
{
    skip_ws(p);
    if (p->i >= p->n) return nnew(p, N_LIST);
    char c = p->s[p->i];
    if (c == '}' || c == '&' || c == '^' || c == '_') return nnew(p, N_LIST);
    if (c == '\\') {
        const char* nm;
        size_t nl = peek_cmd(p, &nm);
        if (nm_eq(nm, nl, "\\") || nm_eq(nm, nl, "cr") || nm_eq(nm, nl, "end") ||
            nm_eq(nm, nl, "right") || nm_eq(nm, nl, "middle"))
            return nnew(p, N_LIST);
    }
    if (++p->depth > MT_MAX_DEPTH) {
        p->too_deep = true;
        p->depth--;
        return nnew(p, N_LIST);
    }
    Node* r = parse_item(p, true);
    p->depth--;
    return r ? r : nnew(p, N_LIST);
}

/* A math list up to a terminator (left unconsumed; reported in *term).
 * `stop` says which terminators apply here: S_ROWS for `&` and `\\` (env
 * cells, top level), S_RIGHT for \right/\middle, S_RBRACK for `]` (optional
 * args); S_TOP makes stray `}` and \end harmless. Group-local state (\color,
 * old-style font switches) is restored on exit. */
static Node* parse_list(P* p, unsigned stop, int* term_out)
{
    Node* list = nnew(p, N_LIST);
    int term = T_EOF;
    if (++p->depth > MT_MAX_DEPTH) {
        p->too_deep = true;
        p->depth--;
        if (term_out) *term_out = T_EOF;
        return list;
    }
    int save_font = p->font;
    bool save_hc = p->has_color;
    unsigned save_rgba = p->rgba;

    Node* head = NULL;
    Node** tail = &head;
    Node** last_slot = NULL;   /* slot holding the last atom, for scripts */
    Node* over_num = NULL;
    int over_kind = -1;

    while (!p->too_deep) {
        skip_ws(p);
        if (p->i >= p->n) { term = T_EOF; break; }
        unsigned char c = (unsigned char)p->s[p->i];
        if (c == '}') {
            if (stop & S_TOP) { p->i++; continue; }
            term = T_RBRACE;
            break;
        }
        if (c == ']' && (stop & S_RBRACK)) { term = T_RBRACK; break; }
        if (c == '&') {
            if (stop & S_ROWS) { term = T_AMP; break; }
            p->i++;
            continue;
        }
        if (c == '^' || c == '_' || c == '\'') {
            /* scripts attach to the previous atom; with none (or a second
             * superscript) they hang off an empty one, like {}^2 */
            Node* last = last_slot ? *last_slot : NULL;
            int slot = c == '^' ? 1 : c == '_' ? 2 : 0;
            Node* sc = NULL;
            if (last && last->type == N_SCRIPT &&
                ((slot == 1 && !last->b) || (slot == 2 && !last->c) || (slot == 0 && !last->b)))
                sc = last;
            if (!sc) {
                sc = nnew(p, N_SCRIPT);
                if (last && last->type != N_SCRIPT && last->type != N_SPACE && last->type != N_STYLE) {
                    sc->a = last;
                    sc->cls = last->cls;
                    *last_slot = sc;
                    tail = &sc->next;
                } else {
                    sc->a = nnew(p, N_LIST);
                    *tail = sc;
                    last_slot = tail;
                    tail = &sc->next;
                }
            }
            p->i++;
            if (slot == 0) {
                sc->ival++;
                while (p->i < p->n && p->s[p->i] == '\'') { sc->ival++; p->i++; }
            } else if (slot == 1) {
                sc->b = parse_arg(p);
            } else {
                sc->c = parse_arg(p);
            }
            continue;
        }
        if (c == '\\') {
            size_t save = p->i;
            const char* nm;
            size_t nl = read_cmd(p, &nm);
            if (nm_eq(nm, nl, "\\") || nm_eq(nm, nl, "cr") || nm_eq(nm, nl, "newline")) {
                if (stop & S_ROWS) { p->i = save; term = T_ROW; break; }
                read_row_extra(p);
                continue;
            }
            if (nm_eq(nm, nl, "end")) {
                if (stop & S_TOP) {
                    const char* s;
                    size_t n;
                    read_raw_arg(p, &s, &n);
                    *tail = nerr2(p, "\\end{", 5, s, n);
                    last_slot = tail;
                    tail = &(*tail)->next;
                    continue;
                }
                p->i = save;
                term = T_END;
                break;
            }
            if ((nm_eq(nm, nl, "right") || nm_eq(nm, nl, "middle")) && (stop & S_RIGHT)) {
                p->i = save;
                term = nm_eq(nm, nl, "right") ? T_RIGHT : T_MIDDLE;
                break;
            }
            if (nm_eq(nm, nl, "limits") || nm_eq(nm, nl, "nolimits") || nm_eq(nm, nl, "displaylimits")) {
                Node* last = last_slot ? *last_slot : NULL;
                if (last && last->type == N_SCRIPT) last = last->a;
                if (last && last->cls == C_OP)
                    last->limits = (signed char)(nm_eq(nm, nl, "limits") ? 1 : nm_eq(nm, nl, "nolimits") ? 0 : -1);
                continue;
            }
            int ok = nm_eq(nm, nl, "over") ? 0 : nm_eq(nm, nl, "atop") ? 1 :
                     nm_eq(nm, nl, "choose") ? 2 : nm_eq(nm, nl, "brack") ? 3 :
                     nm_eq(nm, nl, "brace") ? 4 : nm_eq(nm, nl, "above") ? 5 : -1;
            if (ok >= 0) {
                if (ok == 5) read_inline_len(p);
                if (over_kind < 0) {
                    /* generalized fraction: everything so far is the numerator */
                    over_num = nnew(p, N_LIST);
                    over_num->kids = head;
                    over_kind = ok;
                    head = NULL;
                    tail = &head;
                    last_slot = NULL;
                }
                continue;
            }
            p->i = save;
        }
        Node* it = parse_item(p, false);
        if (it) {
            *tail = it;
            last_slot = tail;
            while (*tail) tail = &(*tail)->next;   /* items are single nodes, but be safe */
        }
    }

    if (over_kind >= 0) {
        Node* den = nnew(p, N_LIST);
        den->kids = head;
        Node* f = nnew(p, N_FRAC);
        f->a = over_num;
        f->b = den;
        f->ival = (over_kind == 0 || over_kind == 5) ? 1 : 0;
        f->ival2 = -1;
        if (over_kind == 2) { f->d1 = '('; f->d2 = ')'; }
        if (over_kind == 3) { f->d1 = '['; f->d2 = ']'; }
        if (over_kind == 4) { f->d1 = '{'; f->d2 = '}'; }
        head = f;
    }
    list->kids = head;
    p->font = save_font;
    p->has_color = save_hc;
    p->rgba = save_rgba;
    p->depth--;
    if (term_out) *term_out = term;
    return list;
}

/* Whole formula: rows/cells like an environment. One cell is just a list;
 * several rows without `&` stack centred (what MathJax effectively shows
 * for `a \\ b`), and stray `&` make it an aligned block. */
static Node* parse_top(P* p)
{
    Node* env = nnew(p, N_ENV);
    parse_rows(p, env, S_ROWS | S_TOP);
    int rows = 0, cols = 0;
    for (Node* r = env->kids; r; r = r->next) {
        int k = 0;
        for (Node* c = r->kids; c; c = c->next) k++;
        if (k > cols) cols = k;
        rows++;
    }
    if (rows == 1 && cols == 1) return env->kids->kids;
    env->ival = cols > 1 ? E_ALIGNED : E_GATHERED;
    return env;
}

/* ======================================================================= *
 * Boxes
 * ======================================================================= */

enum { BX_HLIST, BX_TEXT, BX_RULE, BX_LINES };

struct MathBox {
    unsigned char kind, err, has_color, merge;
    unsigned rgba;
    float w, asc, desc;     /* asc/desc may be negative for raised/lowered content */
    float dx, dy;           /* offset of the origin within the parent (dy down) */
    int px;                 /* BX_TEXT */
    char* text;
    size_t tn;
    MathBox** kids;         /* BX_HLIST */
    int nk, kcap;
    float* seg;             /* BX_LINES: x0 y0 x1 y1 t, relative to the origin */
    int nseg, scap;
    Arena* arena;           /* root only */
};

typedef struct Met { int px; float em, xh, axis, rule; } Met;

typedef struct L {
    const MathHost* h;
    Arena* ar;
    int base;
    Met fi[3];
    bool fi_ok[3];
} L;

/* Styles: D, D', T, T', S, S', SS, SS' (odd = cramped, TeX's C'). */
enum { ST_D = 0, ST_T = 2, ST_S = 4, ST_SS = 6 };

static int st_sup(int s) { return s < 4 ? 4 + (s & 1) : 6 + (s & 1); }
static int st_sub(int s) { return st_sup(s) | 1; }
static int st_num(int s) { return s < 2 ? 2 + (s & 1) : s < 4 ? 4 + (s & 1) : 6 + (s & 1); }
static int st_den(int s) { return st_num(s) | 1; }
static int st_cramp(int s) { return s | 1; }

static float hmeasure(L* l, int px, const char* s, size_t n)
{
    if (!l->h->measure || n == 0) return 0;
    int w = l->h->measure(l->h->ud, px, s, n);
    return w > 0 ? (float)w : 0;
}

static void hink(L* l, int px, const char* s, size_t n, float* asc, float* desc)
{
    int a = 0, d = 0;
    if (l->h->ink && n) l->h->ink(l->h->ud, px, s, n, &a, &d);
    *asc = a > 0 ? (float)a : 0;
    *desc = d > 0 ? (float)d : 0;
}

/* Font metrics per size (D/T share one, S, SS), measured once from the host
 * font so the axis lines up with its actual minus/plus. */
static Met mets(L* l, int st)
{
    int k = st < 4 ? 0 : st < 6 ? 1 : 2;
    if (!l->fi_ok[k]) {
        static const float scale[3] = {1.0f, 0.7f, 0.5f};
        int px = l->base;
        if (k > 0) {
            px = (int)lroundf((float)l->base * scale[k]);
            if (px < MT_MIN_PX) px = MT_MIN_PX;
            if (px > l->base) px = l->base;
        }
        Met m;
        m.px = px;
        m.em = (float)px;
        char buf[4];
        int bn = utf8_enc(0x1D465, buf);
        float a, d;
        hink(l, px, buf, (size_t)bn, &a, &d);
        m.xh = (a > 0.2f * m.em && a < 0.8f * m.em) ? a : 0.43f * m.em;
        hink(l, px, "+", 1, &a, &d);
        float ax = (a - d) * 0.5f;
        m.axis = (ax > 0.15f * m.em && ax < 0.4f * m.em) ? ax : 0.25f * m.em;
        m.rule = fmaxf(1.0f, roundf(0.04f * m.em));
        l->fi[k] = m;
        l->fi_ok[k] = true;
    }
    return l->fi[k];
}

static MathBox* bx_new(L* l, int kind)
{
    MathBox* b = ar_alloc(l->ar, sizeof *b);
    b->kind = (unsigned char)kind;
    return b;
}

/* Places `k` at (dx, dy) inside hlist `g`, growing g's extents. */
static void bx_add(L* l, MathBox* g, MathBox* k, float dx, float dy)
{
    if (!k) return;
    if (g->nk == g->kcap) {
        int cap = g->kcap ? g->kcap * 2 : 4;
        MathBox** nk = ar_alloc(l->ar, sizeof *nk * (size_t)cap);
        if (g->nk) memcpy(nk, g->kids, sizeof *nk * (size_t)g->nk);
        g->kids = nk;
        g->kcap = cap;
    }
    k->dx = dx;
    k->dy = dy;
    if (g->nk == 0) {
        g->asc = k->asc - dy;
        g->desc = k->desc + dy;
    } else {
        g->asc = fmaxf(g->asc, k->asc - dy);
        g->desc = fmaxf(g->desc, k->desc + dy);
    }
    g->w = fmaxf(g->w, dx + k->w);
    g->kids[g->nk++] = k;
}

static MathBox* bx_text(L* l, const char* s, size_t n, int px)
{
    MathBox* b = bx_new(l, BX_TEXT);
    b->text = ar_alloc(l->ar, n + 1);
    memcpy(b->text, s, n);
    b->tn = n;
    b->px = px;
    b->w = hmeasure(l, px, s, n);
    hink(l, px, s, n, &b->asc, &b->desc);
    return b;
}

static MathBox* bx_cp(L* l, uint32_t cp, int px)
{
    char buf[4];
    int k = utf8_enc(cp, buf);
    return bx_text(l, buf, (size_t)k, px);
}

static MathBox* bx_space(L* l, float w)
{
    MathBox* b = bx_new(l, BX_HLIST);
    b->w = w;
    return b;
}

/* Filled rectangle from ytop down h px, as a rule child of g. */
static void add_rect(L* l, MathBox* g, float x, float ytop, float w, float h)
{
    MathBox* r = bx_new(l, BX_RULE);
    r->w = w;
    r->asc = h;
    r->desc = 0;
    bx_add(l, g, r, x, ytop + h);
}

static void seg_add(L* l, MathBox* b, float x0, float y0, float x1, float y1, float t)
{
    if (b->nseg == b->scap) {
        int cap = b->scap ? b->scap * 2 : 16;
        float* ns = ar_alloc(l->ar, sizeof *ns * 5 * (size_t)cap);
        if (b->nseg) memcpy(ns, b->seg, sizeof *ns * 5 * (size_t)b->nseg);
        b->seg = ns;
        b->scap = cap;
    }
    float* s = b->seg + 5 * b->nseg++;
    s[0] = x0; s[1] = y0; s[2] = x1; s[3] = y1; s[4] = t;
}

/* Extents of a stroke box from its segments (origin stays at 0,0). */
static void lines_fit(MathBox* b)
{
    float mny = 0, mxy = 0, mxx = 0;
    for (int i = 0; i < b->nseg; i++) {
        float* s = b->seg + 5 * i;
        float h = s[4] * 0.5f;
        mny = fminf(mny, fminf(s[1], s[3]) - h);
        mxy = fmaxf(mxy, fmaxf(s[1], s[3]) + h);
        mxx = fmaxf(mxx, fmaxf(s[0], s[2]));
    }
    b->asc = -mny;
    b->desc = mxy;
    b->w = mxx;
}

/* Polyline helper for the curves (parens, braces, tildes...). */
typedef struct Pen { L* l; MathBox* b; float x, y; bool down; } Pen;

static void pen_to(Pen* pn, float x, float y, float t)
{
    if (pn->down) seg_add(pn->l, pn->b, pn->x, pn->y, x, y, t);
    pn->x = x;
    pn->y = y;
    pn->down = true;
}

/* ======================================================================= *
 * Layout
 * ======================================================================= */

static MathBox* lay_node(L* l, Node* n, int st);
static MathBox* lay_list(L* l, Node* list, int st, bool lead_ord);

/* Inter-atom spacing, TeXbook ch. 18: 0 none, 1 thin (3mu), 2 medium (4mu),
 * 3 thick (5mu); +4 = only in display/text style (dropped in scripts). */
static const unsigned char k_space[8][8] = {
    /*            ord op bin rel open close punct inner */
    /* ord   */ { 0,  1,  6,  7,  0,  0,  0,  5 },
    /* op    */ { 1,  1,  0,  7,  0,  0,  0,  5 },
    /* bin   */ { 6,  6,  0,  0,  6,  0,  0,  6 },
    /* rel   */ { 7,  7,  0,  0,  7,  0,  0,  7 },
    /* open  */ { 0,  0,  0,  0,  0,  0,  0,  0 },
    /* close */ { 0,  1,  6,  7,  0,  0,  0,  5 },
    /* punct */ { 5,  5,  0,  5,  5,  5,  5,  5 },
    /* inner */ { 5,  1,  6,  7,  5,  0,  5,  5 },
};

static float space_mu(int a, int b, int st)
{
    int v = k_space[a & 7][b & 7];
    if (v >= 4) {
        if (st >= 4) return 0;
        v -= 4;
    }
    static const float mu[4] = {0, 3, 4, 5};
    return mu[v];
}

static int node_class(Node* n)
{
    if (!n) return C_ORD;
    if (n->type == N_SCRIPT) return n->a ? n->a->cls : C_ORD;
    return n->cls;
}

/* A box for a delimiter `cp` covering at least `need` px, centred on the
 * axis (TeX rule 19). Small sizes scale the glyph; beyond that (where a
 * scaled glyph turns heavy and blobby) the common shapes are stroked. */
static MathBox* draw_delim(L* l, uint32_t cp, float H, int st);

static MathBox* make_delim(L* l, uint32_t cp, float need, int st)
{
    Met m = mets(l, st);
    if (cp == 0) return bx_space(l, 0.12f * m.em);   /* \nulldelimiterspace */
    MathBox* gl = bx_cp(l, cp, m.px);
    float h0 = gl->asc + gl->desc;
    if (h0 > 0 && h0 < need) {
        float f = need / h0;
        bool curvy = cp == '(' || cp == ')' || cp == '{' || cp == '}';
        float lim = curvy ? 1.8f : 1.25f;
        if (f > lim) {
            MathBox* d = draw_delim(l, cp, need, st);
            if (d) return d;
        }
        int maxpx = m.px * 6;
        int px = (int)ceilf((float)m.px * f);
        if (px > maxpx) px = maxpx;
        gl = bx_cp(l, cp, px);
        /* hinting and optical sizes are not linear: one corrective step */
        float h1 = gl->asc + gl->desc;
        if (h1 > 0 && h1 < need && px < maxpx) {
            px = (int)ceilf((float)px * need / h1) + 1;
            if (px > maxpx) px = maxpx;
            gl = bx_cp(l, cp, px);
        }
    }
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, gl, 0, (gl->asc - gl->desc) * 0.5f - m.axis);
    g->w = gl->w;
    return g;
}

/* Brace in local coordinates: s runs along its length (0..len), n across
 * it with the tip at n = 0 and the arm ends at n = dep. The caller's
 * orientation maps (s, n) to the page. */
typedef struct BraceT { int orient; float x0, y0, len, dep; } BraceT;

static void brace_map(const BraceT* t, float s, float n, float* x, float* y)
{
    switch (t->orient) {
    case 0: *x = t->x0 + n; *y = t->y0 + s; break;            /* {  */
    case 1: *x = t->x0 + t->dep - n; *y = t->y0 + s; break;   /* }  */
    case 2: *x = t->x0 + s; *y = t->y0 + n; break;            /* overbrace, tip up */
    default: *x = t->x0 + s; *y = t->y0 + t->dep - n; break;  /* underbrace, tip down */
    }
}

static void brace_strokes(L* l, MathBox* b, const BraceT* t, float thick, float thin)
{
    float len = t->len, d = t->dep, hl = len * 0.5f;
    float c = fminf(d * 1.1f, hl * 0.45f);   /* curl length along the brace */
    const int K = 8;
    for (int half = 0; half < 2; half++) {
        Pen pn = {l, b, 0, 0, false};
        float x, y;
        /* arm end -> spine */
        for (int k = 0; k <= K; k++) {
            float a = (float)k / K * 1.5707963f;
            float s = c * (1 - cosf(a)), n = d - d * 0.5f * sinf(a);
            if (half) s = len - s;
            brace_map(t, s, n, &x, &y);
            pen_to(&pn, x, y, thin + (thick - thin) * (float)k / K);
        }
        /* spine */
        {
            float s = hl - c;
            if (half) s = len - s;
            brace_map(t, s, d * 0.5f, &x, &y);
            pen_to(&pn, x, y, thick);
        }
        /* spine -> tip */
        for (int k = 1; k <= K; k++) {
            float a = (float)k / K * 1.5707963f;
            float s = hl - c + c * sinf(a), n = d * 0.5f - d * 0.5f * (1 - cosf(a));
            if (half) s = len - s;
            brace_map(t, s, n, &x, &y);
            pen_to(&pn, x, y, thick - (thick - thin) * 0.4f * (float)k / K);
        }
    }
}

static MathBox* draw_delim(L* l, uint32_t cp, float H, int st)
{
    Met m = mets(l, st);
    float em = m.em;
    float top = -(m.axis + H * 0.5f), bot = H * 0.5f - m.axis;
    float thick = fmaxf(1.2f, 0.07f * em), thin = fmaxf(1.0f, m.rule);
    MathBox* g = bx_new(l, BX_HLIST);
    MathBox* ln = bx_new(l, BX_LINES);
    float sb = 0.1f * em, W;
    switch (cp) {
    case '(': case ')': {
        W = fminf(fmaxf(0.1f * H + 0.15f * em, 0.3f * em), 0.6f * em);
        /* exponent < 1 flattens the middle: tall parens are mostly straight */
        float ex = fminf(fmaxf(1.5f * em / H, 0.35f), 0.8f);
        const int N = 28;
        Pen pn = {l, ln, 0, 0, false};
        for (int k = 0; k <= N; k++) {
            float u = (1 - cosf(3.14159265f * (float)k / N)) * 0.5f;   /* denser at the ends */
            float s = sinf(3.14159265f * u);
            float bulge = powf(fmaxf(s, 0), ex);
            float x = cp == '(' ? sb + W * (1 - bulge) : sb + W * bulge;
            pen_to(&pn, x, top + u * H, thin * 0.8f + (thick - thin * 0.8f) * s);
        }
        break;
    }
    case '{': case '}': {
        W = fminf(fmaxf(0.08f * H + 0.25f * em, 0.35f * em), 0.55f * em);
        BraceT t = {cp == '{' ? 0 : 1, sb, top, H, W};
        brace_strokes(l, ln, &t, thick, thin * 0.8f);
        break;
    }
    case '[': case ']': case 0x2308: case 0x2309: case 0x230A: case 0x230B: {
        W = fminf(0.28f * em + 0.02f * H, 0.45f * em);
        bool left = cp == '[' || cp == 0x2308 || cp == 0x230A;
        bool hasTop = cp == '[' || cp == ']' || cp == 0x2308 || cp == 0x2309;
        bool hasBot = cp == '[' || cp == ']' || cp == 0x230A || cp == 0x230B;
        float vx = left ? sb : sb + W - thick;
        add_rect(l, g, vx, top, thick, H);
        if (hasTop) add_rect(l, g, sb, top, W, thin);
        if (hasBot) add_rect(l, g, sb, bot - thin, W, thin);
        break;
    }
    case '|':
        W = 0.12f * em;
        add_rect(l, g, sb + (W - thin) * 0.5f, top, thin, H);
        break;
    case 0x2016:
        W = 0.3f * em;
        add_rect(l, g, sb + 0.04f * em, top, thin, H);
        add_rect(l, g, sb + W - 0.04f * em - thin, top, thin, H);
        break;
    case 0x27E8: case 0x27E9: case '<': case '>': {
        W = fminf(fmaxf(0.1f * H + 0.2f * em, 0.3f * em), 0.55f * em);
        float t = fmaxf(1.0f, 0.05f * em);
        float xa = cp == 0x27E8 ? sb + W : sb, xb = cp == 0x27E8 ? sb : sb + W;
        seg_add(l, ln, xa, top, xb, (top + bot) * 0.5f, t);
        seg_add(l, ln, xb, (top + bot) * 0.5f, xa, bot, t);
        break;
    }
    case '/': case '\\': {
        W = fminf(0.3f * H, 1.5f * em);
        float t = fmaxf(1.0f, 0.05f * em);
        if (cp == '/') seg_add(l, ln, sb, bot, sb + W, top, t);
        else seg_add(l, ln, sb, top, sb + W, bot, t);
        break;
    }
    default:
        return NULL;
    }
    if (ln->nseg) {
        lines_fit(ln);
        bx_add(l, g, ln, 0, 0);
    }
    g->w = W + 2 * sb;
    g->asc = -top;
    g->desc = bot;
    return g;
}

/* Stroked arrow from x0 to x1 at height y. heads: 1 = left, 2 = right. */
static void draw_arrow(L* l, MathBox* b, float x0, float x1, float y, int heads, bool dbl, float em)
{
    float t = fmaxf(1.0f, 0.045f * em);
    float hl = (dbl ? 0.28f : 0.24f) * em, hh = (dbl ? 0.22f : 0.15f) * em;
    if (!dbl) {
        seg_add(l, b, x0, y, x1, y, t);
    } else {
        float g = 0.09f * em;
        float a = (heads & 1) ? x0 + hl * 0.45f : x0, z = (heads & 2) ? x1 - hl * 0.45f : x1;
        seg_add(l, b, a, y - g, z, y - g, t);
        seg_add(l, b, a, y + g, z, y + g, t);
    }
    if (heads & 2) {
        seg_add(l, b, x1, y, x1 - hl, y - hh, t);
        seg_add(l, b, x1, y, x1 - hl, y + hh, t);
    }
    if (heads & 1) {
        seg_add(l, b, x0, y, x0 + hl, y - hh, t);
        seg_add(l, b, x0, y, x0 + hl, y + hh, t);
    }
}

/* ---- scripts and limits ---- */

/* TeX rule 13a: limits centred above/below an operator. */
static MathBox* limits_box(L* l, MathBox* nb, MathBox* sup, MathBox* sub, int st)
{
    Met m = mets(l, st);
    float em = m.em;
    float w = nb->w;
    if (sup) w = fmaxf(w, sup->w);
    if (sub) w = fmaxf(w, sub->w);
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, nb, (w - nb->w) * 0.5f, 0);
    if (sup) {
        float gap = fmaxf(0.111f * em, 0.2f * em - sup->desc);
        bx_add(l, g, sup, (w - sup->w) * 0.5f, -(nb->asc + gap + sup->desc));
        g->asc += 0.1f * em;
    }
    if (sub) {
        float gap = fmaxf(0.167f * em, 0.6f * em - sub->asc);
        bx_add(l, g, sub, (w - sub->w) * 0.5f, nb->desc + gap + sub->asc);
        g->desc += 0.1f * em;
    }
    g->w = w;
    return g;
}

/* TeX rule 18: superscript/subscript shifts. `single` = the nucleus is a
 * plain character (shifts start from 0 instead of from the box edges);
 * supk/subk shift the scripts horizontally (italic correction, integrals). */
static MathBox* attach_scripts(L* l, MathBox* nb, MathBox* sup, MathBox* sub, int st,
                               bool single, float supk, float subk)
{
    if (!sup && !sub) return nb;
    Met m = mets(l, st), ms = mets(l, st_sup(st));
    float em = m.em, xh = m.xh;
    float u = 0, v = 0;
    if (!single) {
        u = nb->asc - 0.386f * ms.em;
        v = nb->desc + 0.05f * ms.em;
    }
    float pmin = (st & 1) ? 0.289f : st < 2 ? 0.413f : 0.363f;
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, nb, 0, 0);
    float w = nb->w;
    if (sup && !sub) {
        u = fmaxf(fmaxf(u, pmin * em), sup->desc + 0.25f * xh);
    } else if (sub && !sup) {
        v = fmaxf(fmaxf(v, 0.15f * em), sub->asc - 0.8f * xh);
    } else {
        u = fmaxf(fmaxf(u, pmin * em), sup->desc + 0.25f * xh);
        v = fmaxf(v, 0.247f * em);
        /* keep at least 4 rule widths between the two scripts, preferring
         * to push the subscript down, then lift both together */
        float gap = (u - sup->desc) - (sub->asc - v);
        if (gap < 4 * m.rule) {
            v += 4 * m.rule - gap;
            float psi = 0.8f * xh - (u - sup->desc);
            if (psi > 0) { u += psi; v -= psi; }
        }
    }
    if (sup) {
        bx_add(l, g, sup, nb->w + supk, -u);
        w = fmaxf(w, nb->w + supk + sup->w);
    }
    if (sub) {
        bx_add(l, g, sub, nb->w + subk, v);
        w = fmaxf(w, nb->w + subk + sub->w);
    }
    g->w = w + 0.05f * em;   /* \scriptspace */
    return g;
}

static MathBox* lay_op(L* l, Node* n, int st)
{
    Met m = mets(l, st);
    if (n->ival == OPK_TEXT) return bx_text(l, n->text, n->tn, m.px);
    bool integral = n->ival == OPK_INT;
    float sc = st < 2 ? (integral ? INT_SCALE_D : OP_SCALE_D) : OP_SCALE_T;
    int px = (int)lroundf((float)m.px * sc);
    MathBox* gl = bx_text(l, n->text, n->tn, px);
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, gl, 0, (gl->asc - gl->desc) * 0.5f - m.axis);   /* centre on the axis */
    g->w = gl->w;
    return g;
}

static MathBox* lay_script(L* l, Node* n, int st)
{
    Node* nuc = n->a;
    Met m = mets(l, st);
    bool limits = nuc && nuc->cls == C_OP && nuc->type != N_SCRIPT &&
                  (nuc->limits == 1 || (nuc->limits < 0 && st < 2));
    MathBox* nb = lay_node(l, nuc, st);
    MathBox* sup = NULL;
    MathBox* sub = NULL;
    float supk = 0, subk = 0;
    if (nuc && nuc->type == N_SYM && nuc->italic) supk = nuc->fval * m.em;
    if (n->ival > 0) {
        /* Primes: Unicode math fonts draw U+2032 already raised and sized
         * like a superscript, so it goes right after the nucleus at full
         * size (f′ as MathJax shows it); ″ and ‴ for two and three. */
        static const uint32_t pcp[4] = {0, 0x2032, 0x2033, 0x2034};
        int k = n->ival > 16 ? 16 : n->ival;
        char buf[64];
        size_t bn = 0;
        while (k > 0) {
            int take = k >= 3 ? 3 : k;
            bn += (size_t)utf8_enc(pcp[take], buf + bn);
            k -= take;
        }
        MathBox* g = bx_new(l, BX_HLIST);
        MathBox* pr = bx_text(l, buf, bn, m.px);
        bx_add(l, g, nb, 0, 0);
        bx_add(l, g, pr, nb->w + supk * 0.5f, 0);
        g->w = nb->w + supk * 0.5f + pr->w;
        nb = g;
        supk = 0;
    }
    if (n->b) sup = lay_node(l, n->b, st_sup(st));
    if (n->c) sub = lay_node(l, n->c, st_sub(st));
    if (limits) return limits_box(l, nb, sup, sub, st);
    bool single = nuc && (nuc->type == N_SYM || nuc->type == N_ERR || nuc->type == N_TEXT);
    if (nuc && nuc->type == N_OP && nuc->ival == OPK_INT) {
        /* the slanted integral's top hook overhangs its advance, the bottom
         * tail sits well left of it */
        supk = 0.05f * nb->w;
        subk = -0.35f * nb->w;
    }
    return attach_scripts(l, nb, sup, sub, st, single, supk, subk);
}

/* ---- fractions (TeX rule 15) ---- */

static MathBox* lay_frac(L* l, Node* n, int st)
{
    int fst = n->ival2 >= 0 ? (n->ival2 | (st & 1)) : st;
    Met m = mets(l, fst);
    float em = m.em, th = m.rule;
    MathBox* num = lay_node(l, n->a, st_num(fst));
    MathBox* den = lay_node(l, n->b, st_den(fst));
    bool D = fst < 2, bar = n->ival != 0;
    float u = (D ? 0.677f : bar ? 0.394f : 0.444f) * em;
    float v = (D ? 0.686f : 0.345f) * em;
    if (bar) {
        float phi = D ? 3 * th : th;
        float a = (u - num->desc) - (m.axis + th * 0.5f);
        if (a < phi) u += phi - a;
        float b = (m.axis - th * 0.5f) - (den->asc - v);
        if (b < phi) v += phi - b;
    } else {
        float phi = D ? 7 * th : 3 * th;
        float psi = (u - num->desc) - (den->asc - v);
        if (psi < phi) { u += (phi - psi) * 0.5f; v += (phi - psi) * 0.5f; }
    }
    bool delims = n->d1 || n->d2;
    float pad = delims ? 0 : 0.12f * em;   /* \nulldelimiterspace on both sides */
    float w = fmaxf(num->w, den->w);
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, num, pad + (w - num->w) * 0.5f, -u);
    bx_add(l, g, den, pad + (w - den->w) * 0.5f, v);
    if (bar && w > 0) add_rect(l, g, pad, -m.axis - th * 0.5f, w, th);
    g->w = w + 2 * pad;
    if (!delims) return g;
    float delta = fmaxf(g->asc - m.axis, g->desc + m.axis);
    float need = fmaxf(2 * delta, (D ? 2.39f : 1.01f) * em * 0.85f);
    MathBox* h = bx_new(l, BX_HLIST);
    MathBox* ld = make_delim(l, n->d1, need, fst);
    MathBox* rd = make_delim(l, n->d2, need, fst);
    bx_add(l, h, ld, 0, 0);
    bx_add(l, h, g, ld->w, 0);
    bx_add(l, h, rd, ld->w + g->w, 0);
    h->w = ld->w + g->w + rd->w;
    return h;
}

/* ---- radicals (TeX rule 11, with a stroked sign) ---- */

static MathBox* lay_sqrt(L* l, Node* n, int st)
{
    Met m = mets(l, st);
    float em = m.em, th = m.rule;
    MathBox* b = lay_node(l, n->a, st_cramp(st));
    float basc = fmaxf(b->asc, 0), bdesc = fmaxf(b->desc, 0);
    float phi = st < 2 ? th + m.xh * 0.25f : th + th * 0.25f;
    float need = basc + bdesc + phi + th;
    /* a real surd glyph is never shorter than about an em: TeX splits the
     * excess evenly between the clearance above and the depth below */
    float minh = 0.9f * em;
    if (need < minh) {
        phi += (minh - need) * 0.5f;
        need = minh;
    }
    float ytop = -(basc + phi + th);
    float ybot = ytop + need;
    float total = ybot - ytop;
    float thick = fmaxf(1.3f, 0.08f * em), thin = th;
    float upw = fminf(fmaxf(0.22f * total, 0.3f * em), 0.6f * em);
    float rw = 0.3f * em + upw;
    float tickh = fminf(0.45f * em, total * 0.5f);

    /* room for the index, which sits over the tick */
    MathBox* ix = NULL;
    float shift = 0, iend = 0.32f * em;
    if (n->b) {
        ix = lay_node(l, n->b, ST_SS);
        if (ix->w + 0.08f * em > iend) shift = ix->w + 0.08f * em - iend;
    }
    MathBox* ln = bx_new(l, BX_LINES);
    float x = shift;
    seg_add(l, ln, x + 0.02f * em, ybot - tickh * 0.8f, x + 0.12f * em, ybot - tickh, thin);
    seg_add(l, ln, x + 0.12f * em, ybot - tickh, x + 0.30f * em, ybot, thick);
    seg_add(l, ln, x + 0.30f * em, ybot, x + rw, ytop + th * 0.5f, thin);
    lines_fit(ln);
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, ln, 0, 0);
    float bx0 = x + rw + 0.04f * em;
    bx_add(l, g, b, bx0, 0);
    add_rect(l, g, x + rw - thin * 0.5f, ytop, b->w + 0.04f * em + 0.08f * em + thin * 0.5f, th);
    if (ix) {
        /* TeX raises the index by 60% of the sign's height minus depth;
         * keep it clear of the tick as well */
        float iy = -0.6f * ((-ytop) - ybot);
        iy = fminf(iy, ybot - tickh - 0.05f * em - ix->desc);
        bx_add(l, g, ix, x + iend - ix->w, iy);
    }
    g->w = bx0 + b->w + 0.08f * em;
    g->asc = fmaxf(g->asc, -ytop + th);
    return g;
}

/* ---- \left ... \middle ... \right ---- */

static MathBox* lay_leftright(L* l, Node* n, int st)
{
    Met m = mets(l, st);
    float asc = 0, desc = 0;
    for (Node* s = n->kids; s; s = s->next) {
        s->box = lay_list(l, s, st, false);
        asc = fmaxf(asc, s->box->asc);
        desc = fmaxf(desc, s->box->desc);
    }
    /* TeX rule 19: cover the content symmetrically about the axis, allowing
     * a 10% / 0.5em shortfall (\delimiterfactor, \delimitershortfall) */
    float delta = fmaxf(asc - m.axis, desc + m.axis);
    float need = fmaxf(2 * delta * 0.901f, 2 * delta - 0.5f * m.em);
    MathBox* g = bx_new(l, BX_HLIST);
    float x = 0;
    MathBox* d = make_delim(l, n->d1, need, st);
    bx_add(l, g, d, x, 0);
    x += d->w;
    float mid = 4.0f / 18 * m.em;
    for (Node* s = n->kids; s; s = s->next) {
        bx_add(l, g, s->box, x, 0);
        x += s->box->w;
        if (s->d1 != NODELIM) {
            x += mid;
            d = make_delim(l, s->d1, need, st);
            bx_add(l, g, d, x, 0);
            x += d->w + mid;
        }
    }
    d = make_delim(l, n->d2, need, st);
    bx_add(l, g, d, x, 0);
    x += d->w;
    g->w = x;
    return g;
}

/* ---- environments ---- */

static MathBox* lay_env(L* l, Node* n, int st)
{
    int kind = n->ival;
    int cst;
    float sa, sd, gap, colgap;   /* strut asc/desc, row gap, column gap (cell em) */
    switch (kind) {
    case E_ALIGNED: case E_GATHERED:
        cst = st < 4 ? ST_D : st;
        sa = 0.8f; sd = 0.35f; gap = 0.35f; colgap = 2.0f;
        break;
    case E_CASES:
        cst = (n->ival2 & EF_ALT) && st < 4 ? ST_D : st < 4 ? ST_T : st;
        sa = 0.85f; sd = 0.4f; gap = 0.2f; colgap = 1.0f;
        break;
    case E_SMALL:
        cst = st < 4 ? ST_S : ST_SS;
        sa = 0.7f; sd = 0.3f; gap = 0.15f; colgap = 0.5f;
        break;
    case E_SUBSTACK:
        cst = st;
        sa = 0.7f; sd = 0.25f; gap = 0.05f; colgap = 0.5f;
        break;
    default:
        cst = st < 4 ? ST_T : st;
        sa = 0.8f; sd = 0.35f; gap = 0.1f; colgap = 1.0f;
        break;
    }
    Met m = mets(l, st), mc = mets(l, cst);
    int nr = 0, nc = 0;
    Node* lastrow = NULL;
    for (Node* r = n->kids; r; r = r->next) {
        int k = 0;
        for (Node* c = r->kids; c; c = c->next) k++;
        if (k > nc) nc = k;
        nr++;
        lastrow = r;
    }
    /* LaTeX ignores a trailing \\ (a last row holding one empty cell) */
    if (nr > 1 && lastrow->kids && !lastrow->kids->next && !lastrow->kids->kids) nr--;
    if (nr == 0 || nc == 0) return bx_new(l, BX_HLIST);

    float* colw = calloc((size_t)nc, sizeof *colw);
    float* colx = calloc((size_t)nc, sizeof *colx);
    float* rasc = calloc((size_t)nr, sizeof *rasc);
    float* rdesc = calloc((size_t)nr, sizeof *rdesc);
    float* ybase = calloc((size_t)nr, sizeof *ybase);
    if (!colw || !colx || !rasc || !rdesc || !ybase) abort();

    int i = 0;
    for (Node* r = n->kids; r && i < nr; r = r->next, i++) {
        float ra = sa * mc.em, rd = sd * mc.em;
        int j = 0;
        for (Node* c = r->kids; c; c = c->next, j++) {
            /* aligned: right-hand cells start as if after an empty {}, so
             * `&= b` keeps the relation's thick space (amsmath does this) */
            bool lead = kind == E_ALIGNED && (j & 1);
            c->box = lay_list(l, c, cst, lead);
            colw[j] = fmaxf(colw[j], c->box->w);
            ra = fmaxf(ra, c->box->asc);
            rd = fmaxf(rd, c->box->desc);
        }
        rasc[i] = ra;
        rdesc[i] = rd;
    }
    float x = 0;
    for (int j = 0; j < nc; j++) {
        colx[j] = x;
        x += colw[j];
        if (j + 1 < nc) {
            float gw = colgap;
            if (kind == E_ALIGNED) gw = (j & 1) ? ((n->ival2 & EF_ALT) ? 0 : colgap) : 0;
            x += gw * mc.em;
        }
    }
    float W = x;
    i = 0;
    float y = 0;
    for (Node* r = n->kids; r && i < nr; r = r->next, i++) {
        if (i == 0) y = rasc[0];
        else y += rasc[i];
        ybase[i] = y;
        y += rdesc[i];
        if (i + 1 < nr) y += gap * mc.em + r->fval * mc.em;
    }
    float H = y;
    float top = -(m.axis + H * 0.5f);   /* vertically centred on the axis */
    MathBox* g = bx_new(l, BX_HLIST);
    i = 0;
    for (Node* r = n->kids; r && i < nr; r = r->next, i++) {
        int j = 0;
        for (Node* c = r->kids; c; c = c->next, j++) {
            char al = 'c';
            if (n->text && (size_t)j < n->tn) al = n->text[j];
            else if (n->text && n->tn) al = n->text[n->tn - 1];
            else if (kind == E_ALIGNED) al = (j & 1) ? 'l' : 'r';
            else if (kind == E_CASES) al = 'l';
            float cx = colx[j];
            if (al == 'r') cx += colw[j] - c->box->w;
            else if (al == 'c') cx += (colw[j] - c->box->w) * 0.5f;
            bx_add(l, g, c->box, cx, top + ybase[i]);
        }
    }
    g->w = W;
    g->asc = -top;
    g->desc = top + H;
    free(colw);
    free(colx);
    free(rasc);
    free(rdesc);
    free(ybase);
    if (!n->d1 && !n->d2) return g;
    float delta = fmaxf(g->asc - m.axis, g->desc + m.axis);
    float need = fmaxf(2 * delta * 0.901f, 2 * delta - 0.5f * m.em);
    MathBox* h = bx_new(l, BX_HLIST);
    float hx = 0;
    if (n->d1) {
        MathBox* d = make_delim(l, n->d1, need, st);
        bx_add(l, h, d, 0, 0);
        hx = d->w;
        if (kind == E_CASES) hx += 0.1f * m.em;
    }
    bx_add(l, h, g, hx, 0);
    hx += g->w;
    if (n->d2) {
        if (kind == E_CASES) hx += 0.1f * m.em;
        MathBox* d = make_delim(l, n->d2, need, st);
        bx_add(l, h, d, hx, 0);
        hx += d->w;
    }
    h->w = hx;
    return h;
}

/* ---- accents ---- */

static bool italic_single(Node* n)
{
    if (n && n->type == N_LIST && n->kids && !n->kids->next) n = n->kids;
    return n && n->type == N_SYM && n->italic;
}

static MathBox* lay_accent(L* l, Node* n, int st)
{
    int k = n->ival;
    bool wide = n->ival2 != 0;
    bool under = k == A_UNDERLINE || k == A_UARROW_R || k == A_UARROW_L || k == A_UARROW_LR ||
                 k == A_UBRACE;
    MathBox* b = lay_node(l, n->a, under ? st : st_cramp(st));
    Met m = mets(l, st);
    float em = m.em, th = m.rule;
    float t = fmaxf(1.0f, 0.045f * em);
    float top = fmaxf(b->asc, 0), bot = fmaxf(b->desc, 0), bw = b->w;
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, b, 0, 0);
    MathBox* ln = bx_new(l, BX_LINES);
    switch (k) {
    case A_OVERLINE:
        add_rect(l, g, 0, -(top + 4 * th), bw, th);
        g->asc = fmaxf(g->asc, top + 5 * th);
        break;
    case A_UNDERLINE:
        add_rect(l, g, 0, bot + 3 * th, bw, th);
        g->desc = fmaxf(g->desc, bot + 5 * th);
        break;
    case A_OBRACE: case A_UBRACE: {
        float d = fminf(fmaxf(0.2f * em + 0.03f * bw, 0.25f * em), 0.45f * em);
        float y0 = k == A_OBRACE ? -(top + 0.12f * em + d) : bot + 0.12f * em;
        BraceT bt = {k == A_OBRACE ? 2 : 3, 0, y0, fmaxf(bw, 0.5f * em), d};
        brace_strokes(l, ln, &bt, fmaxf(1.2f, 0.065f * em), fmaxf(0.8f, 0.03f * em));
        break;
    }
    case A_OARROW_R: case A_OARROW_L: case A_OARROW_LR:
    case A_UARROW_R: case A_UARROW_L: case A_UARROW_LR: {
        int heads = (k == A_OARROW_R || k == A_UARROW_R) ? 2 : (k == A_OARROW_L || k == A_UARROW_L) ? 1 : 3;
        float aw = fmaxf(bw, 0.6f * em), x0 = (bw - aw) * 0.5f;
        float y = under ? bot + 0.12f * em + 0.15f * em : -(top + 0.12f * em + 0.15f * em);
        draw_arrow(l, ln, x0, x0 + aw, y, heads, false, em);
        break;
    }
    default: {
        /* small accents, centred over the nucleus (skewed right a little
         * over a slanted letter), bottom a hair above its ink */
        float cx = bw * 0.5f + (italic_single(n->a) ? 0.06f * em : 0);
        float yb = -(fmaxf(top, m.xh) + 0.08f * em);
        float aw, ah;
        switch (k) {
        case A_HAT: case A_CHECK:
            aw = 0.32f * em;
            ah = 0.12f * em;
            if (wide && bw > aw) {
                aw = bw;
                ah = fminf(0.12f * em + 0.03f * bw, 0.3f * em);
            }
            if (k == A_HAT) {
                seg_add(l, ln, cx - aw * 0.5f, yb, cx, yb - ah, t);
                seg_add(l, ln, cx, yb - ah, cx + aw * 0.5f, yb, t);
            } else {
                seg_add(l, ln, cx - aw * 0.5f, yb - ah, cx, yb, t);
                seg_add(l, ln, cx, yb, cx + aw * 0.5f, yb - ah, t);
            }
            break;
        case A_TILDE: {
            aw = 0.36f * em;
            ah = 0.1f * em;
            if (wide && bw > aw) {
                aw = bw;
                ah = fminf(0.1f * em + 0.02f * bw, 0.25f * em);
            }
            Pen pn = {l, ln, 0, 0, false};
            const int N = 16;
            for (int i = 0; i <= N; i++) {
                float u = (float)i / N;
                pen_to(&pn, cx - aw * 0.5f + aw * u, yb - ah * 0.5f - ah * 0.5f * sinf(6.2831853f * u), t);
            }
            break;
        }
        case A_BAR:
            aw = fmaxf(0.36f * em, fminf(bw, 0.5f * em));
            add_rect(l, g, cx - aw * 0.5f, yb - th, aw, th);
            break;
        case A_VEC:
            aw = 0.42f * em;
            draw_arrow(l, ln, cx - aw * 0.5f, cx + aw * 0.5f, yb - 0.1f * em, 2, false, em * 0.7f);
            break;
        case A_DOT: case A_DDOT: case A_DDDOT: {
            float d = fmaxf(1.5f, 0.1f * em), y = yb - d * 0.5f;
            int cnt = k == A_DOT ? 1 : k == A_DDOT ? 2 : 3;
            float sp = 0.18f * em, x0 = cx - sp * (float)(cnt - 1) * 0.5f;
            for (int i = 0; i < cnt; i++) {
                float xx = x0 + sp * (float)i;
                seg_add(l, ln, xx - d * 0.5f, y, xx + d * 0.5f, y, d);
            }
            break;
        }
        case A_BREVE: {
            aw = 0.3f * em;
            ah = 0.11f * em;
            Pen pn = {l, ln, 0, 0, false};
            for (int i = 0; i <= 12; i++) {
                float u = (float)i / 12;
                pen_to(&pn, cx - aw * 0.5f + aw * u, yb - ah * (1 - sinf(3.14159265f * u)), t);
            }
            break;
        }
        case A_ACUTE:
            seg_add(l, ln, cx - 0.06f * em, yb, cx + 0.1f * em, yb - 0.17f * em, t * 1.3f);
            break;
        case A_GRAVE:
            seg_add(l, ln, cx + 0.06f * em, yb, cx - 0.1f * em, yb - 0.17f * em, t * 1.3f);
            break;
        case A_RING: {
            float r = 0.075f * em;
            Pen pn = {l, ln, 0, 0, false};
            for (int i = 0; i <= 16; i++) {
                float a = 6.2831853f * (float)i / 16;
                pen_to(&pn, cx + r * cosf(a), yb - r - r * sinf(a), t);
            }
            break;
        }
        default:
            break;
        }
        break;
    }
    }
    if (ln->nseg) {
        lines_fit(ln);
        bx_add(l, g, ln, 0, 0);
    }
    g->w = bw;
    return g;
}

/* ---- the rest ---- */

static MathBox* lay_xarrow(L* l, Node* n, int st)
{
    Met m = mets(l, st);
    float em = m.em;
    MathBox* up = lay_node(l, n->a, st_sup(st));
    MathBox* dn = n->b ? lay_node(l, n->b, st_sub(st)) : NULL;
    float lw = fmaxf(up->w, dn ? dn->w : 0);
    float W = fmaxf(lw + 0.7f * em, 1.3f * em);
    int kind = n->ival;
    int heads = (kind == 1 || kind == 4) ? 1 : (kind == 2 || kind == 5) ? 3 : 2;
    bool dbl = kind >= 3 && kind <= 5;
    float y = -m.axis;
    MathBox* ln = bx_new(l, BX_LINES);
    float x0 = 0.08f * em, x1 = W - 0.08f * em;
    draw_arrow(l, ln, x0, x1, y, heads, dbl, em);
    if (kind == 6) seg_add(l, ln, x0, y - 0.12f * em, x0, y + 0.12f * em, fmaxf(1.0f, 0.045f * em));
    lines_fit(ln);
    MathBox* g = bx_new(l, BX_HLIST);
    bx_add(l, g, ln, 0, 0);
    float hh = (dbl ? 0.22f : 0.15f) * em;
    bx_add(l, g, up, (W - up->w) * 0.5f, y - hh - 0.1f * em - up->desc);
    if (dn) bx_add(l, g, dn, (W - dn->w) * 0.5f, y + hh + 0.1f * em + dn->asc);
    g->w = W;
    return g;
}

static MathBox* lay_node(L* l, Node* n, int st)
{
    if (!n) return bx_new(l, BX_HLIST);
    Met m = mets(l, st);
    MathBox* b = NULL;
    switch (n->type) {
    case N_LIST:
        b = lay_list(l, n, st, false);
        break;
    case N_SYM: case N_TEXT: case N_ERR:
        b = bx_text(l, n->text, n->tn, m.px);
        b->merge = 1;
        b->err = n->type == N_ERR;
        break;
    case N_OP:
        b = lay_op(l, n, st);
        break;
    case N_SCRIPT:
        b = lay_script(l, n, st);
        break;
    case N_FRAC:
        b = lay_frac(l, n, st);
        break;
    case N_SQRT:
        b = lay_sqrt(l, n, st);
        break;
    case N_LEFTRIGHT:
        b = lay_leftright(l, n, st);
        break;
    case N_BIGDELIM: {
        static const float sz[5] = {1.0f, 1.2f, 1.8f, 2.4f, 3.0f};
        int k = n->ival < 0 ? 0 : n->ival > 4 ? 4 : n->ival;
        b = make_delim(l, n->d1, sz[k] * m.em, st);
        break;
    }
    case N_ENV:
        b = lay_env(l, n, st);
        break;
    case N_ACCENT:
        b = lay_accent(l, n, st);
        break;
    case N_PHANTOM: {
        MathBox* a = lay_node(l, n->a, st);
        b = bx_new(l, BX_HLIST);
        if (n->ival == 3) {
            /* \smash: drawn, but no height or depth */
            bx_add(l, b, a, 0, 0);
            b->asc = b->desc = 0;
            b->w = a->w;
        } else {
            b->w = n->ival == 2 ? 0 : a->w;
            b->asc = n->ival == 1 ? 0 : a->asc;
            b->desc = n->ival == 1 ? 0 : a->desc;
        }
        break;
    }
    case N_STRUT:
        b = bx_new(l, BX_HLIST);
        if (n->ival) {
            hink(l, m.px, "(", 1, &b->asc, &b->desc);
        } else {
            b->asc = 0.7f * m.em;
            b->desc = 0.3f * m.em;
        }
        break;
    case N_BOXED: {
        MathBox* a = lay_node(l, n->a, st < 4 ? (ST_D | (st & 1)) : st);
        float pad = 0.3f * m.em, th = m.rule;
        float asc = fmaxf(a->asc, 0) + pad + th, desc = fmaxf(a->desc, 0) + pad + th;
        float w = a->w + 2 * (pad + th);
        b = bx_new(l, BX_HLIST);
        bx_add(l, b, a, pad + th, 0);
        add_rect(l, b, 0, -asc, w, th);
        add_rect(l, b, 0, desc - th, w, th);
        add_rect(l, b, 0, -asc, th, asc + desc);
        add_rect(l, b, w - th, -asc, th, asc + desc);
        b->w = w;
        break;
    }
    case N_CANCEL: {
        MathBox* a = lay_node(l, n->a, st);
        b = bx_new(l, BX_HLIST);
        bx_add(l, b, a, 0, 0);
        MathBox* ln = bx_new(l, BX_LINES);
        float t = fmaxf(1.0f, 0.05f * m.em), o = 0.05f * m.em;
        float x0 = -o, x1 = a->w + o, y0 = fmaxf(a->desc, 0) + o, y1 = -fmaxf(a->asc, 0) - o;
        if (n->ival == 3) {
            seg_add(l, ln, x0, -m.axis, x1, -m.axis, t);
        } else {
            if (n->ival == 0 || n->ival == 2) seg_add(l, ln, x0, y0, x1, y1, t);
            if (n->ival == 1 || n->ival == 2) seg_add(l, ln, x0, y1, x1, y0, t);
        }
        float w = a->w;
        lines_fit(ln);
        bx_add(l, b, ln, 0, 0);
        b->w = w;
        break;
    }
    case N_NOT: {
        MathBox* a = lay_node(l, n->a, st);
        b = bx_new(l, BX_HLIST);
        bx_add(l, b, a, 0, 0);
        MathBox* ln = bx_new(l, BX_LINES);
        float cx = a->w * 0.5f;
        seg_add(l, ln, cx - 0.14f * m.em, -m.axis + 0.38f * m.em, cx + 0.14f * m.em,
                -m.axis - 0.38f * m.em, fmaxf(1.0f, 0.05f * m.em));
        lines_fit(ln);
        bx_add(l, b, ln, 0, 0);
        b->w = a->w;
        break;
    }
    case N_OVERUNDER: {
        MathBox* base = lay_node(l, n->a, st);
        MathBox* ov = n->b ? lay_node(l, n->b, st_sup(st)) : NULL;
        MathBox* un = n->c ? lay_node(l, n->c, st_sub(st)) : NULL;
        b = limits_box(l, base, ov, un, st);
        break;
    }
    case N_XARROW:
        b = lay_xarrow(l, n, st);
        break;
    case N_SPACE:
        b = bx_space(l, n->fval * m.em);
        break;
    default:
        b = bx_new(l, BX_HLIST);
        break;
    }
    if (n->has_color) {
        b->has_color = 1;
        b->rgba = n->rgba;
    }
    return b;
}

typedef struct Item { MathBox* b; float x, glue; int cls, st; bool atom; } Item;

static bool can_merge(const MathBox* a, const MathBox* b)
{
    return a->merge && b->merge && a->kind == BX_TEXT && b->kind == BX_TEXT && a->px == b->px &&
           a->err == b->err && a->has_color == b->has_color && (!a->has_color || a->rgba == b->rgba);
}

/* A math list to an hlist (TeX rules 5, 6 and the inter-atom spacing of
 * ch. 18). lead_ord pretends an empty ord precedes the list. */
static MathBox* lay_list(L* l, Node* list, int st, bool lead_ord)
{
    size_t cap = 0, cnt = 0;
    Item* it = NULL;
    int cur = st;
    for (Node* n = list ? list->kids : NULL; n; n = n->next) {
        if (n->type == N_STYLE) {
            cur = n->ival | (st & 1);
            continue;
        }
        if (cnt == cap) {
            cap = cap ? cap * 2 : 16;
            Item* ni = realloc(it, cap * sizeof *ni);
            if (!ni) abort();
            it = ni;
        }
        Item* e = &it[cnt++];
        memset(e, 0, sizeof *e);
        e->st = cur;
        if (n->type == N_SPACE) {
            e->glue = n->fval * mets(l, cur).em;
            continue;
        }
        e->atom = true;
        e->b = lay_node(l, n, cur);
        e->cls = node_class(n);
    }

    /* a bin with nothing to operate on is an ord: at the start, or after
     * op/bin/rel/open/punct, or before rel/close/punct or the end (so `-x`,
     * `= -1` and `(+)` get no binary spacing) */
    int prev = lead_ord ? C_ORD : -1;
    Item* pit = NULL;
    for (size_t i = 0; i < cnt; i++) {
        Item* e = &it[i];
        if (!e->atom) continue;
        if (e->cls == C_BIN && (prev < 0 || prev == C_BIN || prev == C_OP || prev == C_REL ||
                                prev == C_OPEN || prev == C_PUNCT))
            e->cls = C_ORD;
        if (pit && pit->cls == C_BIN && (e->cls == C_REL || e->cls == C_CLOSE || e->cls == C_PUNCT))
            pit->cls = C_ORD;
        prev = e->cls;
        pit = e;
    }
    if (pit && pit->cls == C_BIN) pit->cls = C_ORD;

    float x = 0;
    int pc = lead_ord ? C_ORD : -1;
    for (size_t i = 0; i < cnt; i++) {
        Item* e = &it[i];
        if (!e->atom) { x += e->glue; continue; }
        if (pc >= 0) x += space_mu(pc, e->cls, e->st) * mets(l, e->st).em / 18.0f;
        e->x = x;
        x += e->b->w;
        pc = e->cls;
    }

    /* place, merging runs of adjacent plain glyphs into one text box so a
     * word like `xyz` or `123` is a single draw call */
    MathBox* g = bx_new(l, BX_HLIST);
    size_t i = 0;
    while (i < cnt) {
        Item* e = &it[i];
        if (!e->atom) { i++; continue; }
        size_t j = i + 1;
        size_t len = e->b->tn;
        while (j < cnt && it[j].atom && can_merge(e->b, it[j].b) &&
               fabsf(it[j].x - (it[j - 1].x + it[j - 1].b->w)) < 0.01f) {
            len += it[j].b->tn;
            j++;
        }
        if (j - i == 1) {
            bx_add(l, g, e->b, e->x, 0);
        } else {
            MathBox* r = bx_new(l, BX_TEXT);
            *r = *e->b;
            r->text = ar_alloc(l->ar, len + 1);
            r->tn = 0;
            for (size_t k = i; k < j; k++) {
                MathBox* s = it[k].b;
                memcpy(r->text + r->tn, s->text, s->tn);
                r->tn += s->tn;
                r->asc = fmaxf(r->asc, s->asc);
                r->desc = fmaxf(r->desc, s->desc);
            }
            r->w = it[j - 1].x + it[j - 1].b->w - e->x;
            bx_add(l, g, r, e->x, 0);
        }
        i = j;
    }
    g->w = fmaxf(x, 0);
    free(it);
    return g;
}

/* ======================================================================= *
 * Public API
 * ======================================================================= */

MathBox* math_layout(const MathHost* h, const char* tex, size_t n, int px, bool display)
{
    if (!h || px <= 0) return NULL;
    if (px > MT_MAX_PX) px = MT_MAX_PX;
    if (!tex) n = 0;

    Arena* out = calloc(1, sizeof *out);
    if (!out) return NULL;
    Arena pa = {NULL};
    P p;
    memset(&p, 0, sizeof p);
    p.s = tex ? tex : "";
    p.n = n;
    p.ar = &pa;
    p.font = F_MATH;

    Node* top;
    if (n > MT_MAX_INPUT) {
        top = nstr(&p, N_ERR, "[formula too long]", 18, C_ORD);
    } else {
        top = parse_top(&p);
        if (p.too_deep) {
            /* nested past the limit: show the source as an error, like
             * MathJax does for formulas it cannot typeset */
            p.has_color = false;
            top = nstr(&p, N_ERR, tex, n > 200 ? 200 : n, C_ORD);
        }
    }

    L l;
    memset(&l, 0, sizeof l);
    l.h = h;
    l.ar = out;
    l.base = px;
    MathBox* root = lay_node(&l, top, display ? ST_D : ST_T);
    root->dx = root->dy = 0;
    root->arena = out;
    ar_free(&pa);
    return root;
}

void math_box_metrics(const MathBox* b, int* w, int* asc, int* desc)
{
    if (w) *w = b ? (int)ceilf(fmaxf(b->w, 0)) : 0;
    if (asc) *asc = b ? (int)ceilf(fmaxf(b->asc, 0)) : 0;
    if (desc) *desc = b ? (int)ceilf(fmaxf(b->desc, 0)) : 0;
}

static void draw_box(const MathHost* h, const MathBox* b, float x, float y, unsigned col, unsigned err)
{
    x += b->dx;
    y += b->dy;
    if (b->err) col = err;
    else if (b->has_color) col = b->rgba;
    switch (b->kind) {
    case BX_TEXT:
        if (h->text && b->tn)
            h->text(h->ud, b->px, b->text, b->tn, (int)lroundf(x), (int)lroundf(y), col);
        break;
    case BX_RULE: {
        if (!h->rect || b->w <= 0 || b->asc + b->desc <= 0) break;
        int x0 = (int)lroundf(x), x1 = (int)lroundf(x + b->w);
        int y0 = (int)lroundf(y - b->asc), y1 = (int)lroundf(y + b->desc);
        if (x1 <= x0) x1 = x0 + 1;
        if (y1 <= y0) y1 = y0 + 1;
        h->rect(h->ud, x0, y0, x1 - x0, y1 - y0, col);
        break;
    }
    case BX_LINES:
        if (!h->line) break;
        for (int i = 0; i < b->nseg; i++) {
            const float* s = b->seg + 5 * i;
            h->line(h->ud, x + s[0], y + s[1], x + s[2], y + s[3], s[4], col);
        }
        break;
    default:
        for (int i = 0; i < b->nk; i++) draw_box(h, b->kids[i], x, y, col, err);
        break;
    }
}

void math_draw(const MathHost* h, const MathBox* b, int x, int baseline, unsigned rgba, unsigned err_rgba)
{
    if (!h || !b) return;
    draw_box(h, b, (float)x, (float)baseline, rgba, err_rgba);
}

void math_free(MathBox* b)
{
    if (!b || !b->arena) return;
    Arena* a = b->arena;
    ar_free(a);
    free(a);
}
