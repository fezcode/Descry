#include "markdown.h"

#include <md4c.h>

#include <stdlib.h>
#include <string.h>

typedef struct {
    MdDoc*        doc;
    LineKind      cur_kind;
    int           list_depth;
    int           quote_depth;
    size_t        line_start;
    int           in_text_block;
    int           skip_text;     /* in image span: skip alt text          */
    const char*   embed_skip_until; /* source end of an ![[embed]] already emitted */
    int           after_image;   /* current line continues after an image line */
    /* Ordered lists, by nesting depth (1-based, capped): next number and
     * delimiter, 0 for an unordered list. */
    int           ol_next[17];
    char          ol_delim[17];
    int           pending_num;   /* number for the item being opened */
    char          pending_delim;
    unsigned char style_mask;
    /* Pending task-list info from MD_BLOCK_LI; copied into the next emitted
     * line then cleared. */
    size_t        task_mark_off;
    int           task_pending;  /* 1 = next emitted line is a task line  */
    /* Table parsing state. Cells inside a row get tab-separated. */
    int           in_table;
    int           in_thead;
    int           in_row;
    /* Pending inline `[text](url)` link: start byte in doc->data and the
     * heap-allocated href. Captured on MD_SPAN_A enter, consumed on leave. */
    int           link_pending;
    size_t        link_start;
    char*         link_href;
    /* Source span, for the rendered→source byte map. src_base is the original
     * buffer passed to md_doc_parse (so offsets include any stripped BOM);
     * [src_lo, src_hi) is the valid range md4c text pointers fall within. */
    const char*   src_base;
    const char*   src_lo;
    const char*   src_hi;
} ParseCtx;

/* Source offset of pointer p (relative to src_base), or MD_SRC_NONE when p
 * isn't inside the source span (md4c hands decoded entities/escapes out of a
 * static buffer, not the source). */
static size_t ctx_src_off(const ParseCtx* c, const char* p)
{
    if (p >= c->src_lo && p < c->src_hi) return (size_t)(p - c->src_base);
    return MD_SRC_NONE;
}

static void buffers_reserve(MdDoc* d, size_t extra)
{
    if (d->len + extra + 1 <= d->cap) return;
    size_t nc = d->cap ? d->cap * 2 : 1024;
    while (nc < d->len + extra + 1) nc *= 2;
    d->data    = realloc(d->data,    nc);
    d->style   = realloc(d->style,   nc);
    d->src_map = realloc(d->src_map, nc * sizeof *d->src_map);
    d->cap     = nc;
}

/* Append n bytes with one style, recording a source offset per byte. When
 * per_byte, byte k maps to base+k (verbatim copy of source text); otherwise
 * all bytes map to base (transformed runs like math, or MD_SRC_NONE for
 * synthesized bytes with no source). */
static void data_emit(MdDoc* d, const char* s, size_t n, unsigned char style,
                      size_t base, int per_byte)
{
    buffers_reserve(d, n);
    memcpy(d->data + d->len, s, n);
    memset(d->style + d->len, style, n);
    for (size_t k = 0; k < n; ++k)
        d->src_map[d->len + k] =
            (base == MD_SRC_NONE || !per_byte) ? base : base + k;
    d->len += n;
    d->data[d->len]    = 0;
    d->style[d->len]   = 0;
    d->src_map[d->len] = MD_SRC_NONE;
}

/* Synthesized text with no source origin (separators, placeholders). */
static void data_append_styled(MdDoc* d, const char* s, size_t n,
                               unsigned char style)
{
    data_emit(d, s, n, style, MD_SRC_NONE, 0);
}

static void lines_reserve(MdDoc* d, size_t extra)
{
    if (d->line_count + extra <= d->line_cap) return;
    size_t nc = d->line_cap ? d->line_cap * 2 : 64;
    while (nc < d->line_count + extra) nc *= 2;
    d->lines = realloc(d->lines, nc * sizeof(MdLine));
    d->line_cap = nc;
}

static void emit_line(ParseCtx* c, LineKind kind, int indent,
                      size_t start, size_t len)
{
    lines_reserve(c->doc, 1);
    size_t tmo = 0;
    if (c->task_pending &&
        (kind == LINE_LIST_TASK_OPEN || kind == LINE_LIST_TASK_DONE))
    {
        tmo = c->task_mark_off;
        c->task_pending = 0;
    }
    int num = 0; char delim = 0;
    if (kind == LINE_LIST && c->pending_num > 0) {
        num = c->pending_num; delim = c->pending_delim;
        c->pending_num = 0;
    }
    c->doc->lines[c->doc->line_count++] = (MdLine){
        .kind = kind, .indent = indent, .start = start, .len = len,
        .task_mark_off = tmo, .cached_h = -1,
        .list_num = num, .list_delim = delim,
    };
}

static void finalize_current_line(ParseCtx* c)
{
    if (!c->in_text_block) return;
    size_t start = c->line_start;
    size_t len   = c->doc->len - start;
    LineKind kind = c->cur_kind;
    int indent    = c->list_depth;
    /* The rest of a paragraph or list item after an inline image: nothing
     * at all is no line (an image ending a list item left an empty bullet
     * behind), and text is a continuation, not a second bullet. */
    if (c->after_image) {
        c->after_image = 0;
        if (len == 0) return;
        if (kind == LINE_LIST || kind == LINE_LIST_TASK_OPEN || kind == LINE_LIST_TASK_DONE)
            kind = LINE_NORMAL;
    }
    if (c->quote_depth > 0 && c->list_depth == 0 && kind == LINE_NORMAL)
        kind = LINE_QUOTE;
    emit_line(c, kind, indent, start, len);
    c->line_start = c->doc->len;
}

static void emit_blank(ParseCtx* c)
{
    if (c->doc->line_count > 0 &&
        c->doc->lines[c->doc->line_count - 1].kind == LINE_BLANK) return;
    emit_line(c, LINE_BLANK, 0, c->doc->len, 0);
}

static int cb_enter_block(MD_BLOCKTYPE t, void* detail, void* ud)
{
    ParseCtx* c = ud;
    /* A block opening inside a list item (a nested list, a code fence, a
     * quote, a table) ends the item's own line first. Without this the
     * nested block restarted the line and the item's text vanished:
     * "1. parent" followed by an indented "- child" showed only the child. */
    if (t == MD_BLOCK_UL || t == MD_BLOCK_OL || t == MD_BLOCK_LI ||
        t == MD_BLOCK_CODE || t == MD_BLOCK_QUOTE || t == MD_BLOCK_TABLE ||
        t == MD_BLOCK_H || t == MD_BLOCK_HR) {
        if (c->in_text_block) {
            if (c->doc->len > c->line_start) finalize_current_line(c);
            c->in_text_block = 0;
        }
    }
    switch (t) {
        case MD_BLOCK_DOC: break;
        case MD_BLOCK_QUOTE: c->quote_depth++; break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL: {
            c->list_depth++;
            int dpt = c->list_depth < 16 ? c->list_depth : 16;
            if (t == MD_BLOCK_OL && detail) {
                const MD_BLOCK_OL_DETAIL* od = detail;
                c->ol_next[dpt]  = od->start > 0 ? (int)od->start : 1;
                c->ol_delim[dpt] = od->mark_delimiter ? od->mark_delimiter : '.';
            } else {
                c->ol_next[dpt] = 0;
            }
            break;
        }
        case MD_BLOCK_LI: {
            MD_BLOCK_LI_DETAIL* d = detail;
            {
                int dpt = c->list_depth < 16 ? c->list_depth : 16;
                if (dpt > 0 && c->ol_next[dpt] > 0) {
                    c->pending_num   = c->ol_next[dpt]++;
                    c->pending_delim = c->ol_delim[dpt];
                } else {
                    c->pending_num = 0;
                }
            }
            if (d && d->is_task) {
                c->cur_kind = (d->task_mark == 'x' || d->task_mark == 'X')
                              ? LINE_LIST_TASK_DONE : LINE_LIST_TASK_OPEN;
                c->task_mark_off = d->task_mark_offset;
                c->task_pending  = 1;
            } else {
                c->cur_kind = LINE_LIST;
            }
            c->in_text_block = 1;
            c->line_start = c->doc->len;
            break;
        }
        case MD_BLOCK_H: {
            MD_BLOCK_H_DETAIL* d = detail;
            unsigned lvl = d->level < 1 ? 1 : (d->level > 6 ? 6 : d->level);
            c->cur_kind = (LineKind)(LINE_H1 + (lvl - 1));
            c->in_text_block = 1;
            c->line_start = c->doc->len;
            break;
        }
        case MD_BLOCK_CODE: {
            /* A ```mermaid fence renders as a diagram, not code text. Tag its
             * lines LINE_MERMAID (case-insensitive on the info string). */
            MD_BLOCK_CODE_DETAIL* d = detail;
            int is_mermaid = 0;
            if (d && d->lang.text && d->lang.size == 7) {
                static const char* M = "mermaid";
                is_mermaid = 1;
                for (int k = 0; k < 7; ++k) {
                    char ch = d->lang.text[k];
                    if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                    if (ch != M[k]) { is_mermaid = 0; break; }
                }
            }
            c->cur_kind = is_mermaid ? LINE_MERMAID : LINE_CODE;
            c->in_text_block = 1;
            c->line_start = c->doc->len;
            break;
        }
        case MD_BLOCK_P:
            if (!c->in_text_block) {
                c->cur_kind   = (c->quote_depth > 0) ? LINE_QUOTE : LINE_NORMAL;
                c->in_text_block = 1;
                c->line_start = c->doc->len;
            }
            break;
        case MD_BLOCK_HR:
            /* A rule has no text: emit the line right away, framed by blanks
             * so it doesn't glue itself to the paragraph above or below. */
            emit_blank(c);
            emit_line(c, LINE_HR, 0, c->doc->len, 0);
            break;
        case MD_BLOCK_TABLE:  c->in_table = 1; c->in_thead = 0; break;
        case MD_BLOCK_THEAD:  c->in_thead = 1; break;
        case MD_BLOCK_TBODY:  c->in_thead = 0; break;
        case MD_BLOCK_TR:
            c->in_row = 1;
            c->cur_kind = c->in_thead ? LINE_TABLE_HEAD : LINE_TABLE_ROW;
            c->in_text_block = 1;
            c->line_start = c->doc->len;
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            /* Cell content arrives via cb_text; nothing to do on enter. */
            break;
        default: break;
    }
    return 0;
}

static int cb_leave_block(MD_BLOCKTYPE t, void* detail, void* ud)
{
    (void)detail;
    ParseCtx* c = ud;
    switch (t) {
        case MD_BLOCK_QUOTE:
            c->quote_depth--;
            if (c->quote_depth == 0 && c->list_depth == 0) emit_blank(c);
            break;
        case MD_BLOCK_UL:
        case MD_BLOCK_OL:
            c->list_depth--;
            if (c->list_depth == 0 && c->quote_depth == 0) emit_blank(c);
            break;
        case MD_BLOCK_LI:
            finalize_current_line(c);
            c->in_text_block = 0;
            break;
        case MD_BLOCK_H:
            finalize_current_line(c);
            c->in_text_block = 0;
            emit_blank(c);
            break;
        case MD_BLOCK_CODE:
            finalize_current_line(c);
            c->in_text_block = 0;
            emit_blank(c);
            break;
        case MD_BLOCK_P:
            finalize_current_line(c);
            c->in_text_block = 0;
            if (c->quote_depth == 0 && c->list_depth == 0) emit_blank(c);
            break;
        case MD_BLOCK_HR:
            emit_blank(c);
            break;
        case MD_BLOCK_TABLE:
            c->in_table = 0;
            emit_blank(c);
            break;
        case MD_BLOCK_THEAD:  c->in_thead = 0; break;
        case MD_BLOCK_TBODY:  break;
        case MD_BLOCK_TR:
            /* Strip trailing tab separator from the last cell. */
            if (c->doc->len > c->line_start &&
                c->doc->data[c->doc->len - 1] == '\t') {
                c->doc->len--;
                c->doc->data[c->doc->len]  = 0;
                c->doc->style[c->doc->len] = 0;
            }
            finalize_current_line(c);
            c->in_text_block = 0;
            c->in_row        = 0;
            break;
        case MD_BLOCK_TH:
        case MD_BLOCK_TD:
            /* Append a tab so the renderer can split the row into cells. */
            data_append_styled(c->doc, "\t", 1, 0);
            break;
        default: break;
    }
    return 0;
}

/* ---- LaTeX-math prettifier --------------------------------------------
 * `$…$` / `$$…$$` spans (MD_FLAG_LATEXMATHSPANS) are rendered, not shown raw.
 * This is deliberately a *typographic* pass, not a TeX engine: it swaps common
 * `\command` tokens for their Unicode glyphs and lifts simple `^`/`_` operands
 * into Unicode super/subscripts. Anything it can't map degrades to plain text
 * (minus the backslash / braces). Glyphs are UTF-8 literals (this file, like
 * the rest of the tree, is UTF-8). */

static int math_superscript(char ch, char out[4])
{
    const char* r = NULL;
    switch (ch) {
        case '0': r = "⁰"; break; case '1': r = "¹"; break;
        case '2': r = "²"; break; case '3': r = "³"; break;
        case '4': r = "⁴"; break; case '5': r = "⁵"; break;
        case '6': r = "⁶"; break; case '7': r = "⁷"; break;
        case '8': r = "⁸"; break; case '9': r = "⁹"; break;
        case '+': r = "⁺"; break; case '-': r = "⁻"; break;
        case '=': r = "⁼"; break; case '(': r = "⁽"; break;
        case ')': r = "⁾"; break; case 'n': r = "ⁿ"; break;
        case 'i': r = "ⁱ"; break;
        default: return 0;
    }
    size_t l = strlen(r); memcpy(out, r, l); return (int)l;
}

static int math_subscript(char ch, char out[4])
{
    const char* r = NULL;
    switch (ch) {
        case '0': r = "₀"; break; case '1': r = "₁"; break;
        case '2': r = "₂"; break; case '3': r = "₃"; break;
        case '4': r = "₄"; break; case '5': r = "₅"; break;
        case '6': r = "₆"; break; case '7': r = "₇"; break;
        case '8': r = "₈"; break; case '9': r = "₉"; break;
        case '+': r = "₊"; break; case '-': r = "₋"; break;
        case '=': r = "₌"; break; case '(': r = "₍"; break;
        case ')': r = "₎"; break;
        case 'a': r = "ₐ"; break; case 'e': r = "ₑ"; break;
        case 'o': r = "ₒ"; break; case 'x': r = "ₓ"; break;
        case 'h': r = "ₕ"; break; case 'k': r = "ₖ"; break;
        case 'l': r = "ₗ"; break; case 'm': r = "ₘ"; break;
        case 'n': r = "ₙ"; break; case 'p': r = "ₚ"; break;
        case 's': r = "ₛ"; break; case 't': r = "ₜ"; break;
        case 'i': r = "ᵢ"; break; case 'j': r = "ⱼ"; break;
        default: return 0;
    }
    size_t l = strlen(r); memcpy(out, r, l); return (int)l;
}

/* Map a `\name` control word to a Unicode glyph. Returns "" for tokens we
 * recognize but intentionally drop (grouping/sizing), or NULL if unknown. */
static const char* math_symbol(const char* name, size_t len)
{
    static const struct { const char* k; const char* v; } T[] = {
        {"alpha","α"},{"beta","β"},{"gamma","γ"},{"delta","δ"},
        {"epsilon","ε"},{"varepsilon","ε"},{"zeta","ζ"},{"eta","η"},
        {"theta","θ"},{"iota","ι"},{"kappa","κ"},{"lambda","λ"},
        {"mu","μ"},{"nu","ν"},{"xi","ξ"},{"pi","π"},{"rho","ρ"},
        {"sigma","σ"},{"tau","τ"},{"phi","φ"},{"varphi","ϕ"},
        {"chi","χ"},{"psi","ψ"},{"omega","ω"},
        {"Gamma","Γ"},{"Delta","Δ"},{"Theta","Θ"},{"Lambda","Λ"},
        {"Xi","Ξ"},{"Pi","Π"},{"Sigma","Σ"},{"Phi","Φ"},
        {"Psi","Ψ"},{"Omega","Ω"},
        {"times","×"},{"div","÷"},{"cdot","·"},{"pm","±"},
        {"mp","∓"},{"ast","∗"},{"star","⋆"},{"circ","∘"},
        {"leq","≤"},{"le","≤"},{"geq","≥"},{"ge","≥"},
        {"neq","≠"},{"ne","≠"},{"approx","≈"},{"equiv","≡"},
        {"sim","∼"},{"simeq","≃"},{"cong","≅"},{"propto","∝"},
        {"infty","∞"},{"partial","∂"},{"nabla","∇"},
        {"forall","∀"},{"exists","∃"},{"neg","¬"},
        {"in","∈"},{"notin","∉"},{"ni","∋"},
        {"subset","⊂"},{"supset","⊃"},{"subseteq","⊆"},
        {"supseteq","⊇"},{"cup","∪"},{"cap","∩"},
        {"emptyset","∅"},{"varnothing","∅"},
        {"rightarrow","→"},{"to","→"},{"leftarrow","←"},
        {"gets","←"},{"Rightarrow","⇒"},{"Leftarrow","⇐"},
        {"leftrightarrow","↔"},{"Leftrightarrow","⇔"},{"mapsto","↦"},
        {"sum","∑"},{"prod","∏"},{"int","∫"},{"oint","∮"},
        {"sqrt","√"},{"angle","∠"},{"perp","⊥"},{"parallel","∥"},
        {"langle","⟨"},{"rangle","⟩"},{"lfloor","⌊"},{"rfloor","⌋"},
        {"lceil","⌈"},{"rceil","⌉"},
        {"cdots","⋯"},{"ldots","…"},{"dots","…"},{"vdots","⋮"},
        {"prime","′"},{"oplus","⊕"},{"otimes","⊗"},{"odot","⊙"},
        {"wedge","∧"},{"vee","∨"},{"land","∧"},{"lor","∨"},
        {"hbar","ℏ"},{"ell","ℓ"},{"Re","ℜ"},{"Im","ℑ"},
        {"aleph","ℵ"},{"degree","°"},{"deg","°"},
        /* recognized-but-dropped: sizing / grouping / fonts */
        {"left",""},{"right",""},{"big",""},{"Big",""},{"bigg",""},{"Bigg",""},
        {"displaystyle",""},{"limits",""},{"mathrm",""},{"mathbf",""},
        {"mathbb",""},{"mathcal",""},{"text",""},{"quad"," "},{"qquad","  "},
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; ++i)
        if (strlen(T[i].k) == len && memcmp(T[i].k, name, len) == 0)
            return T[i].v;
    return NULL;
}

/* Read a `{...}` group starting at s[i]=='{'. On success sets inner + inner_n
 * to the contents (braces stripped, nesting balanced) and returns the index
 * just past the closing brace. Returns i unchanged if s[i] isn't '{'. */
static size_t math_group(const char* s, size_t n, size_t i,
                         const char** inner, size_t* inner_n)
{
    if (i >= n || s[i] != '{') return i;
    size_t k = i + 1;
    int depth = 1;
    while (k < n && depth) {
        if (s[k] == '{') depth++;
        else if (s[k] == '}') { depth--; if (!depth) break; }
        k++;
    }
    *inner = s + i + 1;
    *inner_n = k - (i + 1);
    return (k < n) ? k + 1 : k;     /* past the '}' */
}

/* append_math recurses (into \frac groups and super/subscript operands); the
 * name is in scope within its own body, so no separate forward decl needed. */
static void append_math(MdDoc* d, const char* s, size_t n, unsigned char style)
{
    size_t i = 0;
    while (i < n) {
        char ch = s[i];
        if (ch == '\\') {
            size_t j = i + 1;
            while (j < n && ((s[j] >= 'a' && s[j] <= 'z') ||
                             (s[j] >= 'A' && s[j] <= 'Z'))) j++;
            size_t clen = j - (i + 1);
            if (clen == 0) {
                /* backslash + non-letter: \{ \} \_ \% … emit the char escaped;
                 * \, \; \: \space → thin space; other control symbols dropped. */
                if (j < n) {
                    char nx = s[j];
                    if (nx=='{'||nx=='}'||nx=='_'||nx=='%'||nx=='$'||
                        nx=='&'||nx=='#')
                        data_append_styled(d, &nx, 1, style);
                    else if (nx==','||nx==';'||nx==':'||nx==' ')
                        data_append_styled(d, " ", 1, style);
                    j++;
                }
                i = j;
                continue;
            }
            /* \frac{A}{B} → A⁄B (recurse so commands inside A/B expand too). */
            if (clen == 4 && memcmp(s + i + 1, "frac", 4) == 0) {
                size_t k = j;
                while (k < n && s[k] == ' ') k++;
                const char *na = NULL, *nb = NULL; size_t la = 0, lb = 0;
                size_t after_a = math_group(s, n, k, &na, &la);
                if (after_a != k) {
                    size_t m = after_a;
                    while (m < n && s[m] == ' ') m++;
                    size_t after_b = math_group(s, n, m, &nb, &lb);
                    if (after_b != m) {
                        append_math(d, na, la, style);
                        data_append_styled(d, "\xe2\x81\x84", 3, style); /* ⁄ */
                        append_math(d, nb, lb, style);
                        i = after_b;
                        continue;
                    }
                }
                /* malformed \frac: fall through to literal-name handling */
            }
            const char* sym = math_symbol(s + i + 1, clen);
            if (sym) {
                if (*sym) data_append_styled(d, sym, strlen(sym), style);
            } else {
                data_append_styled(d, s + i + 1, clen, style);  /* unknown name */
            }
            i = j;
            continue;
        }
        if (ch == '^' || ch == '_') {
            int sup = (ch == '^');
            size_t j = i + 1;
            const char* op = NULL; size_t opn = 0;
            char single = 0;
            if (j < n && s[j] == '{') {
                j = math_group(s, n, j, &op, &opn);
            } else if (j < n) {
                single = s[j]; op = &single; opn = 1; j++;
            }
            /* Try to lift the operand into Unicode super/subscripts. Works only
             * when every char maps (digits, +-=(), a few letters). */
            int ok = opn > 0;
            char buf[96]; size_t bn = 0;
            for (size_t t = 0; t < opn && ok; ++t) {
                char u[4];
                int ul = sup ? math_superscript(op[t], u)
                             : math_subscript(op[t], u);
                if (ul == 0 || bn + (size_t)ul > sizeof buf) { ok = 0; break; }
                memcpy(buf + bn, u, ul); bn += ul;
            }
            if (ok) {
                data_append_styled(d, buf, bn, style);
            } else {
                /* Fall back to a caret + the prettified operand (so e.g.
                 * `^{\infty}` → `^∞`, `^{i\pi}` → `^iπ`). */
                data_append_styled(d, sup ? "^" : "_", 1, style);
                if (opn) append_math(d, op, opn, style);
            }
            i = j;
            continue;
        }
        if (ch == '{' || ch == '}') { i++; continue; }   /* drop grouping */
        data_append_styled(d, &s[i], 1, style);
        i++;
    }
}

static int cb_enter_span(MD_SPANTYPE t, void* detail, void* ud)
{
    ParseCtx* c = ud;
    switch (t) {
        case MD_SPAN_STRONG: c->style_mask |= STYLE_BOLD;   break;
        case MD_SPAN_EM:     c->style_mask |= STYLE_ITALIC; break;
        case MD_SPAN_CODE:   c->style_mask |= STYLE_CODE;   break;
        case MD_SPAN_DEL:    c->style_mask |= STYLE_STRIKE; break;
        case MD_SPAN_LATEXMATH:
        case MD_SPAN_LATEXMATH_DISPLAY: c->style_mask |= STYLE_MATH; break;
        case MD_SPAN_A: {
            c->style_mask |= STYLE_LINK;
            MD_SPAN_A_DETAIL* d = detail;
            if (d && d->href.text && d->href.size > 0) {
                free(c->link_href);
                c->link_href = malloc(d->href.size + 1);
                memcpy(c->link_href, d->href.text, d->href.size);
                c->link_href[d->href.size] = 0;
                c->link_start   = c->doc->len;
                c->link_pending = 1;
            }
            break;
        }
        case MD_SPAN_IMG: {
            MD_SPAN_IMG_DETAIL* d = detail;
            /* Finalize whatever line is in flight (e.g. text before image). */
            if (c->in_text_block) finalize_current_line(c);
            /* Emit the image as its own LINE_IMAGE; bytes = src URL. */
            size_t s = c->doc->len;
            if (d->src.text && d->src.size > 0)
                data_append_styled(c->doc, d->src.text, d->src.size, 0);
            emit_line(c, LINE_IMAGE, c->list_depth, s, c->doc->len - s);
            /* Re-open a continuation line of the surrounding kind. */
            c->line_start    = c->doc->len;
            c->in_text_block = 1;
            c->after_image   = 1;
            c->skip_text     = 1;       /* skip the alt text inside the span */
            break;
        }
        default: break;
    }
    return 0;
}

/* A link target that names a local image file: no URL scheme (a Windows
 * drive letter is not one), an image extension before any ?query/#frag. */
static int link_is_local_image(const char* h)
{
    if (!h || !*h) return 0;
    const char* p = h;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
           (*p >= '0' && *p <= '9') || *p == '+' || *p == '-' || *p == '.') ++p;
    if (*p == ':' && p - h > 1) return 0;
    size_t n = strcspn(h, "?#");
    return md_has_image_ext(h, n);
}

static int cb_leave_span(MD_SPANTYPE t, void* detail, void* ud)
{
    (void)detail;
    ParseCtx* c = ud;
    switch (t) {
        case MD_SPAN_STRONG: c->style_mask &= ~STYLE_BOLD;   break;
        case MD_SPAN_EM:     c->style_mask &= ~STYLE_ITALIC; break;
        case MD_SPAN_CODE:   c->style_mask &= ~STYLE_CODE;   break;
        case MD_SPAN_DEL:    c->style_mask &= ~STYLE_STRIKE; break;
        case MD_SPAN_LATEXMATH:
        case MD_SPAN_LATEXMATH_DISPLAY: c->style_mask &= ~STYLE_MATH; break;
        case MD_SPAN_A:
            c->style_mask &= ~STYLE_LINK;
            if (c->link_pending) {
                if (c->doc->link_count >= c->doc->link_cap) {
                    c->doc->link_cap = c->doc->link_cap
                                       ? c->doc->link_cap * 2 : 8;
                    c->doc->links = realloc(c->doc->links,
                        c->doc->link_cap * sizeof(MdLink));
                }
                c->doc->links[c->doc->link_count++] = (MdLink){
                    .start = c->link_start,
                    .end   = c->doc->len,
                    .href  = c->link_href,
                };
                c->link_href    = NULL;
                c->link_pending = 0;
                /* `[label](./images/shot.png)` links to a picture rather
                 * than embedding it (that would be `![...]`), but it is
                 * plainly meant to be seen: keep the link and show the
                 * image under it. Local files only -- a web link stays a
                 * link, and so does anything that isn't an image. */
                const char* h = c->doc->links[c->doc->link_count - 1].href;
                if (link_is_local_image(h)) {
                    if (c->in_text_block) finalize_current_line(c);
                    size_t s = c->doc->len;
                    data_append_styled(c->doc, h, strlen(h), 0);
                    emit_line(c, LINE_IMAGE, c->list_depth, s, c->doc->len - s);
                    c->line_start    = c->doc->len;
                    c->in_text_block = 1;
                    c->after_image   = 1;
                }
            }
            break;
        case MD_SPAN_IMG:    c->skip_text = 0;               break;
        default: break;
    }
    return 0;
}

/* An image file extension at the end of name[0..n), case-insensitive. */
int md_has_image_ext(const char* name, size_t n)
{
    static const char* const exts[] = { ".png", ".jpg", ".jpeg", ".svg", ".gif", ".webp", ".bmp" };
    for (size_t i = 0; i < sizeof exts / sizeof exts[0]; ++i) {
        size_t el = strlen(exts[i]);
        if (n <= el) continue;
        size_t k = 0;
        while (k < el) {
            char ch = name[n - el + k];
            if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
            if (ch != exts[i][k]) break;
            ++k;
        }
        if (k == el) return 1;
    }
    return 0;
}

static int cb_text(MD_TEXTTYPE t, const MD_CHAR* text, MD_SIZE size, void* ud)
{
    ParseCtx* c = ud;
    /* Text of a list item that continues after a nested block: a
     * continuation line under the item, not dropped. */
    if (!c->in_text_block && c->list_depth > 0 && !c->in_table &&
        t != MD_TEXT_SOFTBR && t != MD_TEXT_BR) {
        c->cur_kind      = LINE_NORMAL;
        c->in_text_block = 1;
        c->line_start    = c->doc->len;
    }
    if (!c->in_text_block) return 0;
    if (c->skip_text)      return 0;

    /* LaTeX-math span content: prettify `\command`/`^`/`_` to Unicode instead
     * of emitting the raw TeX. (Math spans never carry soft/hard breaks.) */
    if (c->style_mask & STYLE_MATH) {
        append_math(c->doc, text, size, c->style_mask);
        return 0;
    }

    if (t == MD_TEXT_SOFTBR) {
        data_emit(c->doc, " ", 1, c->style_mask, ctx_src_off(c, text), 0);
        return 0;
    }
    if (t == MD_TEXT_BR) {
        finalize_current_line(c);
        c->line_start = c->doc->len;
        return 0;
    }

    /* Obsidian-style image embeds, `![[pic.png]]` / `![[sub/pic.png|300]]`:
     * md4c sees plain text, so find them in the source the text points into
     * and emit a LINE_IMAGE whose src starts with MD_EMBED_MARK ("find this
     * file by name in the vault"). Plain text only -- never inside code or a
     * link -- and the rest of the embed's text, which md4c may hand over in
     * later chunks, is skipped. */
    if (t == MD_TEXT_NORMAL && !(c->style_mask & (STYLE_CODE | STYLE_LINK))) {
        const MD_CHAR* p   = text;
        const MD_CHAR* end = text + size;
        if (c->embed_skip_until) {
            if (p >= c->src_lo && p < c->embed_skip_until) {
                if (end <= c->embed_skip_until) return 0;
                p = c->embed_skip_until;
            }
            c->embed_skip_until = NULL;
        }
        for (const MD_CHAR* q = p; q < end; ++q) {
            if (*q != '!' || q < c->src_lo || q + 3 >= c->src_hi) continue;
            if (q[1] != '[' || q[2] != '[') continue;
            const char* s = q + 3;
            const char* e = s;
            while (e + 1 < c->src_hi && *e != '\n' && *e != '\r' &&
                   !(e[0] == ']' && e[1] == ']')) e++;
            if (!(e + 1 < c->src_hi && e[0] == ']' && e[1] == ']')) continue;
            const char* bar = memchr(s, '|', (size_t)(e - s));
            const char* te  = bar ? bar : e;
            if (!md_has_image_ext(s, (size_t)(te - s))) continue;
            if (q > p) data_emit(c->doc, p, (size_t)(q - p), c->style_mask, ctx_src_off(c, p), 1);
            if (c->in_text_block) finalize_current_line(c);
            size_t st = c->doc->len;
            data_append_styled(c->doc, MD_EMBED_MARK, 1, 0);
            data_append_styled(c->doc, s, (size_t)(te - s), 0);
            emit_line(c, LINE_IMAGE, c->list_depth, st, c->doc->len - st);
            c->line_start    = c->doc->len;
            c->in_text_block = 1;
            c->after_image   = 1;
            const char* after = e + 2;
            if (after > end) { c->embed_skip_until = after; return 0; }
            p = after;
            q = after - 1;
        }
        text = p;
        size = (MD_SIZE)(end - p);
        if (!size) return 0;
    }

    /* CODE blocks may contain embedded \n separating logical code lines. */
    const MD_CHAR* p   = text;
    const MD_CHAR* end = text + size;
    while (p < end) {
        const MD_CHAR* nl = memchr(p, '\n', (size_t)(end - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (n) data_emit(c->doc, p, n, c->style_mask, ctx_src_off(c, p), 1);
        if (nl) {
            finalize_current_line(c);
            c->line_start = c->doc->len;
            p = nl + 1;
        } else break;
    }
    return 0;
}

/* Post-parse pass: scan rendered text for Obsidian-style `[[wiki links]]`,
 * mark their bytes with STYLE_LINK, and record their positions so click
 * navigation can resolve them later. */
static void wikis_post(MdDoc* d)
{
    if (!d->data) return;
    for (size_t i = 0; i + 1 < d->len; ++i) {
        if (d->data[i] != '[' || d->data[i+1] != '[') continue;
        size_t end = i + 2;
        while (end + 1 < d->len &&
               !(d->data[end] == ']' && d->data[end+1] == ']')) {
            if (d->data[end] == '\n') break;     /* don't span line breaks */
            end++;
        }
        if (end + 1 >= d->len ||
            !(d->data[end] == ']' && d->data[end+1] == ']')) continue;

        for (size_t k = i; k < end + 2; ++k) d->style[k] |= STYLE_LINK;

        if (d->wiki_count >= d->wiki_cap) {
            d->wiki_cap = d->wiki_cap ? d->wiki_cap * 2 : 8;
            d->wikis = realloc(d->wikis, d->wiki_cap * sizeof(MdWiki));
        }
        d->wikis[d->wiki_count++] = (MdWiki){
            .start      = i,
            .end        = end + 2,
            .name_start = i + 2,
            .name_len   = end - (i + 2),
        };
        i = end + 1;
    }
}

/* A byte that may appear inside a tag name: word chars plus `-` and `/`,
 * with every non-ASCII byte treated as a word byte so UTF-8 names survive.
 * Kept in step with compute_edit_styles in main.c, which applies the same
 * rule to the raw source in edit mode. */
static int tag_body_byte(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '/' ||
           c >= 0x80;
}

/* `#` only opens a tag at the start of a line or after whitespace or an
 * opening bracket, so `C#` and `foo#bar` stay literal text. */
static int tag_boundary(unsigned char prev)
{
    return prev == 0    || prev == ' ' || prev == '\t' || prev == '\n' ||
           prev == '\r' || prev == '(' || prev == '[';
}

/* Post-parse twin of wikis_post for `#tag` spans. There is no closing sigil:
 * the name runs from after the `#` to the first byte that can't be part of
 * it. The span is marked STYLE_LINK so it picks up the link color, plus
 * STYLE_TAG so the renderer and the click handler can tell the two relation
 * kinds apart.
 *
 * Scanned per rendered line rather than across the whole buffer: paragraph
 * boundaries leave no separator byte in `data`, so the first byte of the
 * next paragraph would otherwise read as a continuation of this one.
 *
 * Heading markers never reach here — md4c consumes them into the line kind,
 * so `## Title` arrives as the text "Title". */
static void tags_post(MdDoc* d)
{
    if (!d->data) return;
    for (size_t li = 0; li < d->line_count; ++li) {
        if (d->lines[li].kind == LINE_CODE) continue;   /* code is literal */
        size_t ls = d->lines[li].start;
        size_t le = ls + d->lines[li].len;
        if (le > d->len) le = d->len;

        for (size_t i = ls; i + 1 < le; ++i) {
            if (d->data[i] != '#') continue;
            unsigned char prev = (i == ls) ? 0 : (unsigned char)d->data[i-1];
            if (!tag_boundary(prev)) continue;
            size_t e = i + 1;
            while (e < le && tag_body_byte((unsigned char)d->data[e])) e++;
            size_t body = e - (i + 1);
            if (body == 0 || body > MD_TAG_MAX_NAME) { i = e; continue; }

            for (size_t b = i; b < e; ++b)
                d->style[b] |= STYLE_LINK | STYLE_TAG;

            if (d->tag_count >= d->tag_cap) {
                d->tag_cap = d->tag_cap ? d->tag_cap * 2 : 8;
                d->tags = realloc(d->tags, d->tag_cap * sizeof(MdTag));
            }
            d->tags[d->tag_count++] = (MdTag){
                .start      = i,
                .end        = e,
                .name_start = i + 1,
                .name_len   = body,
            };
            i = e - 1;
        }
    }
}

int md_doc_parse(const char* src, size_t src_len, MdDoc* out)
{
    memset(out, 0, sizeof *out);
    ParseCtx ctx = { .doc = out };
    const char* md_orig = src;     /* before BOM strip; src_map offsets vs this */

    /* Strip UTF-8 BOM (EF BB BF) — md4c counts those bytes as line content
     * so e.g. "\xef\xbb\xbf# Heading" never matches the H1 production
     * (the '#' is no longer at column 0). Saved files routinely carry one. */
    if (src_len >= 3 &&
        (unsigned char)src[0] == 0xEF &&
        (unsigned char)src[1] == 0xBB &&
        (unsigned char)src[2] == 0xBF) {
        src     += 3;
        src_len -= 3;
    }
    ctx.src_base = md_orig;
    ctx.src_lo   = src;
    ctx.src_hi   = src + src_len;

    MD_PARSER parser = {
        .abi_version = 0,
        .flags       = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS
                     | MD_FLAG_LATEXMATHSPANS,
        .enter_block = cb_enter_block,
        .leave_block = cb_leave_block,
        .enter_span  = cb_enter_span,
        .leave_span  = cb_leave_span,
        .text        = cb_text,
    };
    int rc = md_parse(src, (MD_SIZE)src_len, &parser, &ctx);

    while (out->line_count > 0 &&
           out->lines[out->line_count - 1].kind == LINE_BLANK) {
        out->line_count--;
    }
    wikis_post(out);
    tags_post(out);
    /* If parsing bailed mid-link the orphaned href would leak. */
    free(ctx.link_href);
    return rc;
}

void md_doc_free(MdDoc* d)
{
    if (!d) return;
    free(d->data);
    free(d->style);
    free(d->src_map);
    free(d->lines);
    free(d->wikis);
    free(d->tags);
    for (size_t i = 0; i < d->link_count; ++i) free(d->links[i].href);
    free(d->links);
    memset(d, 0, sizeof *d);
}
