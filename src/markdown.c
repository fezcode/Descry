#include "markdown.h"
#include "codehl.h"

#include <md4c.h>

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    MdDoc*        doc;
    LineKind      cur_kind;
    int           list_depth;
    int           quote_depth;
    int           code_lang;     /* codehl language of the open fence     */
    /* Raw HTML (blocks and inline tags): which STYLE_* bits tags opened,
     * whether a tag or comment is still open across text chunks, and the
     * kind a <hN> temporarily switched the line to. */
    size_t        math_start;    /* data offset of the open math span     */
    int           math_display;
    int           in_html_block;
    MdStyle       html_bits;
    int           html_skip;     /* 1 inside <...>, 2 inside <!-- -->     */
    LineKind      html_kind_saved;
    int           html_heading;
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
    MdStyle       style_mask;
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
    d->style   = realloc(d->style,   nc * sizeof *d->style);
    d->src_map = realloc(d->src_map, nc * sizeof *d->src_map);
    d->cap     = nc;
}

/* Append n bytes with one style, recording a source offset per byte. When
 * per_byte, byte k maps to base+k (verbatim copy of source text); otherwise
 * all bytes map to base (transformed runs like math, or MD_SRC_NONE for
 * synthesized bytes with no source). */
static void data_emit(MdDoc* d, const char* s, size_t n, MdStyle style,
                      size_t base, int per_byte)
{
    buffers_reserve(d, n);
    memcpy(d->data + d->len, s, n);
    for (size_t k = 0; k < n; ++k) d->style[d->len + k] = style;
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
                               MdStyle style)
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
        .quote = (unsigned char)(c->quote_depth > 9 ? 9 : c->quote_depth),
        .code_lang = (unsigned char)(kind == LINE_CODE ? c->code_lang : 0),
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
    /* A paragraph that is a single `$$...$$` and nothing else displays as
     * a centred block. */
    MdDoc* d = c->doc;
    if (d->math_count > 0 && (kind == LINE_NORMAL || kind == LINE_QUOTE ||
                              kind == LINE_LIST)) {
        const MdMath* m = &d->maths[d->math_count - 1];
        int alone = m->display && m->start >= start && m->end <= start + len;
        for (size_t k = start; alone && k < start + len; ++k)
            if ((k < m->start || k >= m->end) && d->data[k] != ' ') alone = 0;
        if (alone) d->lines[d->line_count - 1].math_block = 1;
    }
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
            c->code_lang = (d && d->lang.text)
                         ? codehl_lang(d->lang.text, d->lang.size) : 0;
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
        case MD_BLOCK_HTML:
            /* Raw HTML renders like Obsidian's reading view: tags become
             * styles and line breaks (html_feed), text shows. */
            if (c->in_text_block && c->doc->len > c->line_start)
                finalize_current_line(c);
            c->cur_kind      = (c->quote_depth > 0) ? LINE_QUOTE : LINE_NORMAL;
            c->in_text_block = 1;
            c->in_html_block = 1;
            c->line_start    = c->doc->len;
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
        case MD_BLOCK_HTML:
            if (c->doc->len > c->line_start) finalize_current_line(c);
            c->in_text_block = 0;
            c->in_html_block = 0;
            /* Tags left open (a <b> never closed) end with their block. */
            c->style_mask &= (MdStyle)~c->html_bits;
            c->html_bits    = 0;
            c->html_skip    = 0;
            c->html_heading = 0;
            if (c->quote_depth == 0 && c->list_depth == 0) emit_blank(c);
            break;
        default: break;
    }
    return 0;
}

/* ---- math spans ----------------------------------------------------------
 * `$...$` / `$$...$$` (MD_FLAG_LATEXMATHSPANS) keep their TeX in data, styled
 * STYLE_MATH, and are listed in doc->maths; the renderer typesets them
 * (mathtex.c). */

static void math_span_open(ParseCtx* c, int display)
{
    c->math_start   = c->doc->len;
    c->math_display = display;
}

static void math_span_close(ParseCtx* c)
{
    MdDoc* d = c->doc;
    size_t s = c->math_start, e = d->len;
    if (e <= s) return;
    if (d->math_count >= d->math_cap) {
        size_t nc = d->math_cap ? d->math_cap * 2 : 8;
        MdMath* nv = realloc(d->maths, nc * sizeof *nv);
        if (!nv) return;
        d->maths = nv; d->math_cap = nc;
    }
    char* tex = malloc(e - s + 1);
    if (!tex) return;
    memcpy(tex, d->data + s, e - s);
    tex[e - s] = 0;
    d->maths[d->math_count++] = (MdMath){ s, e, tex, c->math_display };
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
        case MD_SPAN_LATEXMATH_DISPLAY:
            c->style_mask |= STYLE_MATH;
            math_span_open(c, t == MD_SPAN_LATEXMATH_DISPLAY);
            break;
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
        case MD_SPAN_LATEXMATH_DISPLAY:
            c->style_mask &= (MdStyle)~STYLE_MATH;
            math_span_close(c);
            break;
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

/* ASCII case-insensitive strncmp (no locale). */
static int strncasecmp_ascii(const char* a, const char* b, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        char x = a[i], y = b[i];
        if (x >= 'A' && x <= 'Z') x = (char)(x - 'A' + 'a');
        if (y >= 'A' && y <= 'Z') y = (char)(y - 'A' + 'a');
        if (x != y) return (unsigned char)x - (unsigned char)y;
        if (!x) return 0;
    }
    return 0;
}

/* ---- raw HTML ------------------------------------------------------------
 * Obsidian's reading view renders the HTML people put in notes. We do the
 * common part: inline tags become styles (<b> <i> <s> <u> <mark> <code>
 * <kbd> <sup> <sub>), block tags become line breaks (<p> <div> <br> <li>
 * <details> <summary> <hN> ...), <hr> a rule, <img src> an image, and
 * comments vanish. Everything else (<span>, <font>, attributes) drops its
 * tags and keeps its text. md4c hands HTML over in chunks (a block arrives
 * line by line), so an unfinished tag or comment carries over in html_skip. */

/* Decode one HTML entity at s[0..n) (s[0] == '&') into out; returns the
 * bytes written (0 when it isn't one we know) and the entity length. */
static size_t html_entity(const char* s, size_t n, char out[8], size_t* used)
{
    static const struct { const char* name; const char* utf8; } E[] = {
        {"amp","&"},{"lt","<"},{"gt",">"},{"quot","\""},{"apos","'"},
        {"nbsp","\xc2\xa0"},{"copy","\xc2\xa9"},{"reg","\xc2\xae"},
        {"trade","\xe2\x84\xa2"},{"hellip","\xe2\x80\xa6"},{"mdash","\xe2\x80\x94"},
        {"ndash","\xe2\x80\x93"},{"larr","\xe2\x86\x90"},{"rarr","\xe2\x86\x92"},
        {"uarr","\xe2\x86\x91"},{"darr","\xe2\x86\x93"},{"times","\xc3\x97"},
        {"divide","\xc3\xb7"},{"deg","\xc2\xb0"},{"middot","\xc2\xb7"},
        {"bull","\xe2\x80\xa2"},{"laquo","\xc2\xab"},{"raquo","\xc2\xbb"},
        {"ldquo","\xe2\x80\x9c"},{"rdquo","\xe2\x80\x9d"},{"lsquo","\xe2\x80\x98"},
        {"rsquo","\xe2\x80\x99"},{"euro","\xe2\x82\xac"},{"pound","\xc2\xa3"},
        {"yen","\xc2\xa5"},{"sect","\xc2\xa7"},{"para","\xc2\xb6"},
        {"plusmn","\xc2\xb1"},{"check","\xe2\x9c\x93"},{"hearts","\xe2\x99\xa5"},
    };
    size_t e = 1;
    while (e < n && e < 32 && s[e] != ';' && s[e] != ' ' && s[e] != '&' && s[e] != '<') e++;
    if (e >= n || s[e] != ';' || e < 2) return 0;
    *used = e + 1;
    if (s[1] == '#') {                          /* &#123; / &#x1F600; */
        unsigned long cp = 0;
        size_t k = 2;
        int hex = k < e && (s[k] == 'x' || s[k] == 'X');
        if (hex) k++;
        if (k >= e) return 0;
        for (; k < e; ++k) {
            char ch = s[k];
            int v = ch >= '0' && ch <= '9' ? ch - '0'
                  : hex && ch >= 'a' && ch <= 'f' ? ch - 'a' + 10
                  : hex && ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
            if (v < 0) return 0;
            cp = cp * (hex ? 16 : 10) + (unsigned long)v;
            if (cp > 0x10FFFF) return 0;
        }
        if (cp == 0 || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        if (cp < 0x80) { out[0] = (char)cp; return 1; }
        if (cp < 0x800) {
            out[0] = (char)(0xC0 | (cp >> 6));
            out[1] = (char)(0x80 | (cp & 0x3F));
            return 2;
        }
        if (cp < 0x10000) {
            out[0] = (char)(0xE0 | (cp >> 12));
            out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
            out[2] = (char)(0x80 | (cp & 0x3F));
            return 3;
        }
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
    for (size_t i = 0; i < sizeof E / sizeof E[0]; ++i) {
        size_t l = strlen(E[i].name);
        if (l == e - 1 && !memcmp(s + 1, E[i].name, l)) {
            size_t ol = strlen(E[i].utf8);
            memcpy(out, E[i].utf8, ol);
            return ol;
        }
    }
    return 0;
}

/* Emit text with its entities decoded; per-byte source mapping where the
 * bytes are copied verbatim. `collapse` turns newlines/tabs into spaces
 * (HTML whitespace), as inside an HTML block. */
static void html_text(ParseCtx* c, const char* p, size_t n, int collapse)
{
    size_t i = 0, run = 0;
    while (i < n) {
        char ch = p[i];
        if (ch == '&' || (collapse && (ch == '\n' || ch == '\r' || ch == '\t'))) {
            if (i > run) data_emit(c->doc, p + run, i - run, c->style_mask,
                                   ctx_src_off(c, p + run), 1);
            if (ch == '&') {
                char out[8]; size_t used = 0;
                size_t ol = html_entity(p + i, n - i, out, &used);
                if (ol) {
                    data_emit(c->doc, out, ol, c->style_mask, ctx_src_off(c, p + i), 0);
                    i += used;
                } else {
                    data_emit(c->doc, "&", 1, c->style_mask, ctx_src_off(c, p + i), 1);
                    i++;
                }
            } else {
                /* Collapse a whitespace run to one space, none at a line start. */
                size_t len = c->doc->len;
                if (len > c->line_start && c->doc->data[len - 1] != ' ')
                    data_emit(c->doc, " ", 1, c->style_mask, ctx_src_off(c, p + i), 0);
                i++;
            }
            run = i;
            continue;
        }
        i++;
    }
    if (n > run) data_emit(c->doc, p + run, n - run, c->style_mask,
                           ctx_src_off(c, p + run), 1);
}

/* End the line in flight (if it has text) and start a new one. */
static void html_break(ParseCtx* c)
{
    if (!c->in_text_block) return;
    /* A trailing space from collapsed whitespace isn't text. */
    while (c->doc->len > c->line_start && c->doc->data[c->doc->len - 1] == ' ') {
        c->doc->len--;
        c->doc->data[c->doc->len] = 0;
    }
    if (c->doc->len > c->line_start) finalize_current_line(c);
    c->line_start = c->doc->len;
}

/* Value of attribute `name` inside tag text t[0..n), into out. */
static int html_attr(const char* t, size_t n, const char* name, char* out, size_t cap)
{
    size_t nl = strlen(name);
    for (size_t i = 0; i + nl < n; ++i) {
        if ((i == 0 || t[i - 1] == ' ' || t[i - 1] == '\t' || t[i - 1] == '\n') &&
            !strncasecmp_ascii(t + i, name, nl))
        {
            size_t k = i + nl;
            while (k < n && t[k] == ' ') k++;
            if (k >= n || t[k] != '=') continue;
            k++;
            while (k < n && t[k] == ' ') k++;
            char q = (k < n && (t[k] == '"' || t[k] == '\'')) ? t[k++] : 0;
            size_t v = k;
            while (k < n && (q ? t[k] != q : (t[k] != ' ' && t[k] != '>' && t[k] != '/'))) k++;
            size_t vl = k - v;
            if (vl >= cap) vl = cap - 1;
            memcpy(out, t + v, vl);
            out[vl] = 0;
            return 1;
        }
    }
    return 0;
}

/* Act on one tag; t[0..n) is the text between '<' and '>'. */
static void html_tag(ParseCtx* c, const char* t, size_t n)
{
    int close = n > 0 && t[0] == '/';
    size_t i = close ? 1 : 0;
    char name[16];
    size_t k = 0;
    while (i < n && k + 1 < sizeof name &&
           ((t[i] >= 'a' && t[i] <= 'z') || (t[i] >= 'A' && t[i] <= 'Z') ||
            (t[i] >= '0' && t[i] <= '9'))) {
        char ch = t[i++];
        name[k++] = (ch >= 'A' && ch <= 'Z') ? (char)(ch - 'A' + 'a') : ch;
    }
    name[k] = 0;
    if (!k) return;

    static const struct { const char* tag; MdStyle st; } INLINE[] = {
        {"b",STYLE_BOLD},{"strong",STYLE_BOLD},{"i",STYLE_ITALIC},{"em",STYLE_ITALIC},
        {"cite",STYLE_ITALIC},{"var",STYLE_ITALIC},{"dfn",STYLE_ITALIC},
        {"s",STYLE_STRIKE},{"del",STYLE_STRIKE},{"strike",STYLE_STRIKE},
        {"u",STYLE_UNDER},{"ins",STYLE_UNDER},{"mark",STYLE_HIGHLIGHT},
        {"code",STYLE_CODE},{"tt",STYLE_CODE},{"samp",STYLE_CODE},
        {"kbd",STYLE_KBD},{"sup",STYLE_SUP},{"sub",STYLE_SUB},
    };
    for (size_t j = 0; j < sizeof INLINE / sizeof INLINE[0]; ++j) {
        if (strcmp(name, INLINE[j].tag)) continue;
        if (close) { c->style_mask &= (MdStyle)~INLINE[j].st; }
        else       { c->style_mask |= INLINE[j].st; c->html_bits |= INLINE[j].st; }
        return;
    }
    if (!strcmp(name, "br")) { html_break(c); return; }
    if (!strcmp(name, "hr")) {
        html_break(c);
        emit_line(c, LINE_HR, 0, c->doc->len, 0);
        c->line_start = c->doc->len;
        return;
    }
    if (!strcmp(name, "img") && !close) {
        char src[1024];
        if (!html_attr(t, n, "src", src, sizeof src) || !src[0]) return;
        html_break(c);
        size_t st = c->doc->len;
        data_append_styled(c->doc, src, strlen(src), 0);
        emit_line(c, LINE_IMAGE, c->list_depth, st, c->doc->len - st);
        c->line_start = c->doc->len;
        return;
    }
    if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
        html_break(c);
        if (!close) {
            c->html_kind_saved = c->cur_kind;
            c->cur_kind = (LineKind)(LINE_H1 + (name[1] - '1'));
            c->html_heading = 1;
        } else if (c->html_heading) {
            c->cur_kind = c->html_kind_saved;
            c->html_heading = 0;
        }
        return;
    }
    /* <summary> reads as the bold title of a (here always open) <details>. */
    if (!strcmp(name, "summary")) {
        html_break(c);
        if (!close) {
            data_append_styled(c->doc, "\xe2\x96\xbe ", 4, STYLE_BOLD);   /* ▾ */
            c->style_mask |= STYLE_BOLD;
            c->html_bits  |= STYLE_BOLD;
        } else {
            c->style_mask &= (MdStyle)~STYLE_BOLD;
        }
        return;
    }
    static const char* const BLOCK[] = {
        "p","div","details","li","ul","ol","dl","dt","dd","table","tr",
        "blockquote","pre","section","article","header","footer","nav",
        "aside","main","figure","figcaption","center","address","fieldset",
        "form","hgroup","caption","thead","tbody","tfoot",
    };
    for (size_t j = 0; j < sizeof BLOCK / sizeof BLOCK[0]; ++j)
        if (!strcmp(name, BLOCK[j])) { html_break(c); return; }
    /* Anything else (span, font, a, td, ...): tags drop, text stays. A cell
     * boundary still needs a gap between words. */
    if (!strcmp(name, "td") || !strcmp(name, "th")) {
        size_t len = c->doc->len;
        if (len > c->line_start && c->doc->data[len - 1] != ' ')
            data_append_styled(c->doc, " ", 1, c->style_mask);
    }
}

/* Feed a chunk of raw HTML (MD_TEXT_HTML). `block`: it comes from an HTML
 * block, where whitespace collapses; inline HTML is one tag per chunk. */
static void html_feed(ParseCtx* c, const char* p, size_t n, int block)
{
    size_t i = 0;
    while (i < n) {
        if (c->html_skip == 2) {                         /* in a comment */
            const char* e = NULL;
            for (size_t k = i; k + 3 <= n; ++k)
                if (p[k] == '-' && p[k + 1] == '-' && p[k + 2] == '>') { e = p + k; break; }
            if (!e) return;
            i = (size_t)(e - p) + 3;
            c->html_skip = 0;
            continue;
        }
        if (c->html_skip == 1) {                         /* rest of a tag */
            const char* e = memchr(p + i, '>', n - i);
            if (!e) return;
            i = (size_t)(e - p) + 1;
            c->html_skip = 0;
            continue;
        }
        if (p[i] == '<') {
            if (i + 3 < n && p[i + 1] == '!' && p[i + 2] == '-' && p[i + 3] == '-') {
                c->html_skip = 2;
                i += 4;
                continue;
            }
            const char* e = memchr(p + i, '>', n - i);
            if (!e) { c->html_skip = 1; return; }
            size_t tl = (size_t)(e - p) - i - 1;
            if (i + 1 < n && p[i + 1] != '!' && p[i + 1] != '?')
                html_tag(c, p + i + 1, tl);
            i = (size_t)(e - p) + 1;
            continue;
        }
        size_t s = i;
        while (i < n && p[i] != '<') i++;
        html_text(c, p + s, i - s, block);
    }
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

    if (t == MD_TEXT_HTML) {
        html_feed(c, text, size, c->in_html_block);
        return 0;
    }
    if (t == MD_TEXT_ENTITY && !(c->style_mask & STYLE_MATH)) {
        html_text(c, text, size, 0);
        return 0;
    }

    /* Math: the TeX source as written, a line break inside it a space.
     * (The renderer typesets it from doc->maths.) */
    if (c->style_mask & STYLE_MATH) {
        if (t == MD_TEXT_SOFTBR || t == MD_TEXT_BR)
            data_emit(c->doc, " ", 1, c->style_mask, ctx_src_off(c, text), 0);
        else
            data_emit(c->doc, text, size, c->style_mask, ctx_src_off(c, text), 1);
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

/* ------------------------------------------------------------------------
 * Obsidian reading-view pass.
 *
 * md4c hands us CommonMark; Obsidian's own syntax arrives as plain text and
 * is finished here, once per parse, so the per-frame renderer never sees it:
 *
 *   [[note]]  [[note|alias]]  [[#Heading]]   brackets / target hidden
 *   ==text==                                  STYLE_HIGHLIGHT, markers hidden
 *   %%comment%%  (inline or across lines)     hidden
 *   > [!kind] Title                           callout block (MdLine.callout)
 *
 *   text[^1]                                  footnote mark (the number)
 *
 * Every pass only records byte ranges to remove or replace ("cuts"); one
 * compaction at the end shifts data/style/src_map and remaps every stored
 * offset. Linear in the document, and nothing is allocated when a note
 * uses none of it.
 * ---------------------------------------------------------------------- */

/* A cut removes data[at, at+n) and puts rep[0..rep_n) (styled rep_st) in
 * its place: plain cuts have rep_n == 0, footnote marks replace
 * `[^label]` with their number. */
typedef struct {
    size_t        at, n;
    char          rep[8];
    unsigned char rep_n;
    MdStyle       rep_st;
} Cut;
/* del[i] / ins[i]: bytes removed / inserted by the cuts before cut i. */
typedef struct { Cut* v; size_t n, cap; size_t* del; size_t* ins; size_t grow; } Cuts;

static void cuts_put(Cuts* c, size_t at, size_t n, const char* rep, size_t rep_n,
                     MdStyle rep_st)
{
    if (n == 0 && rep_n == 0) return;
    if (c->n == c->cap) {
        size_t nc = c->cap ? c->cap * 2 : 32;
        Cut* nv = realloc(c->v, nc * sizeof *nv);
        if (!nv) return;
        c->v = nv; c->cap = nc;
    }
    Cut k = { at, n, { 0 }, 0, rep_st };
    if (rep_n > sizeof k.rep) rep_n = sizeof k.rep;
    if (rep_n) memcpy(k.rep, rep, rep_n);
    k.rep_n = (unsigned char)rep_n;
    c->v[c->n++] = k;
}

static void cuts_add(Cuts* c, size_t at, size_t n)
{
    cuts_put(c, at, n, NULL, 0, 0);
}

static int cut_cmp(const void* x, const void* y)
{
    const Cut* a = x; const Cut* b = y;
    return a->at < b->at ? -1 : a->at > b->at ? 1 : 0;
}

/* Sort, merge overlapping / touching cuts (the first one's replacement
 * wins), and build the prefix sums the remap needs. */
static int cuts_finish(Cuts* c)
{
    if (c->n == 0) return 1;
    qsort(c->v, c->n, sizeof *c->v, cut_cmp);
    size_t o = 0;
    for (size_t i = 0; i < c->n; ++i) {
        if (o > 0 && c->v[i].at <= c->v[o - 1].at + c->v[o - 1].n &&
            !(c->v[i].rep_n && c->v[i].at == c->v[o - 1].at + c->v[o - 1].n)) {
            size_t e = c->v[i].at + c->v[i].n;
            size_t pe = c->v[o - 1].at + c->v[o - 1].n;
            if (e > pe) c->v[o - 1].n = e - c->v[o - 1].at;
            if (!c->v[o - 1].rep_n && c->v[i].rep_n) {
                memcpy(c->v[o - 1].rep, c->v[i].rep, sizeof c->v[i].rep);
                c->v[o - 1].rep_n  = c->v[i].rep_n;
                c->v[o - 1].rep_st = c->v[i].rep_st;
            }
        } else {
            c->v[o++] = c->v[i];
        }
    }
    c->n = o;
    c->del = malloc((c->n + 1) * sizeof *c->del);
    c->ins = malloc((c->n + 1) * sizeof *c->ins);
    if (!c->del || !c->ins) return 0;
    c->del[0] = c->ins[0] = 0;
    for (size_t i = 0; i < c->n; ++i) {
        c->del[i + 1] = c->del[i] + c->v[i].n;
        c->ins[i + 1] = c->ins[i] + c->v[i].rep_n;
    }
    c->grow = c->ins[c->n];
    return 1;
}

/* New offset of old offset `off`. An offset inside a cut lands where the
 * cut's replacement starts, so a range end that falls in a cut still
 * closes the range. */
static size_t cuts_map(const Cuts* c, size_t off)
{
    size_t lo = 0, hi = c->n;              /* first cut with at >= off */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (c->v[mid].at < off) lo = mid + 1; else hi = mid;
    }
    if (lo == 0) return off;
    const Cut* k = &c->v[lo - 1];
    if (off < k->at + k->n)                /* inside the cut */
        return k->at - c->del[lo - 1] + c->ins[lo - 1];
    return off - c->del[lo] + c->ins[lo];
}

static void cuts_apply(MdDoc* d, const Cuts* c)
{
    /* Replacements can make the text longer: then build fresh arrays. */
    char*    data = d->data;
    MdStyle* style = d->style;
    size_t*  smap = d->src_map;
    size_t   cap = d->cap;
    if (c->grow) {
        cap   = d->len + c->grow + 1;
        data  = malloc(cap);
        style = malloc(cap * sizeof *style);
        smap  = malloc(cap * sizeof *smap);
        if (!data || !style || !smap) { free(data); free(style); free(smap); return; }
    }
    size_t w = 0, ci = 0;
    for (size_t r = 0; r < d->len; ) {
        if (ci < c->n && r == c->v[ci].at) {
            const Cut* k = &c->v[ci];
            size_t so = d->src_map[r];
            for (size_t j = 0; j < k->rep_n; ++j) {
                data[w] = k->rep[j]; style[w] = k->rep_st; smap[w] = so; w++;
            }
            r += k->n; ci++;
            continue;
        }
        data[w]  = d->data[r];
        style[w] = d->style[r];
        smap[w]  = d->src_map[r];
        w++; r++;
    }
    /* A replacement at the very end of the text. */
    while (ci < c->n && c->v[ci].at >= d->len) {
        const Cut* k = &c->v[ci++];
        for (size_t j = 0; j < k->rep_n; ++j) {
            data[w] = k->rep[j]; style[w] = k->rep_st; smap[w] = MD_SRC_NONE; w++;
        }
    }
    if (c->grow) {
        free(d->data); free(d->style); free(d->src_map);
        d->data = data; d->style = style; d->src_map = smap; d->cap = cap;
    }
    d->len = w;
    d->data[w] = 0;
    d->style[w] = 0;
    d->src_map[w] = MD_SRC_NONE;

    for (size_t i = 0; i < d->line_count; ++i) {
        MdLine* l = &d->lines[i];
        size_t s = cuts_map(c, l->start), e = cuts_map(c, l->start + l->len);
        l->start = s;
        l->len   = e - s;
    }
    for (size_t i = 0; i < d->wiki_count; ++i) {
        MdWiki* k = &d->wikis[i];
        size_t ns = cuts_map(c, k->name_start);
        size_t ne = cuts_map(c, k->name_start + k->name_len);
        k->start      = ns;
        k->end        = ne;
        k->name_start = ns;
        k->name_len   = ne - ns;
    }
    for (size_t i = 0; i < d->link_count; ++i) {
        d->links[i].start = cuts_map(c, d->links[i].start);
        d->links[i].end   = cuts_map(c, d->links[i].end);
    }
    for (size_t i = 0; i < d->math_count; ++i) {
        d->maths[i].start = cuts_map(c, d->maths[i].start);
        d->maths[i].end   = cuts_map(c, d->maths[i].end);
    }
}

/* Lines whose text the pass can touch: not code, diagrams, images, rules. */
static int obs_text_line(LineKind k)
{
    return k != LINE_CODE && k != LINE_MERMAID && k != LINE_IMAGE &&
           k != LINE_BLANK && k != LINE_HR;
}

static int obs_raw(MdStyle st) { return (st & (STYLE_CODE | STYLE_MATH)) != 0; }

/* ---- callouts ---- */

static const struct { const char* name; unsigned char kind; } CALLOUT_NAMES[] = {
    { "note", CALLOUT_NOTE },
    { "abstract", CALLOUT_ABSTRACT }, { "summary", CALLOUT_ABSTRACT },
    { "tldr", CALLOUT_ABSTRACT },
    { "info", CALLOUT_INFO },
    { "todo", CALLOUT_TODO },
    { "tip", CALLOUT_TIP }, { "hint", CALLOUT_TIP }, { "important", CALLOUT_TIP },
    { "success", CALLOUT_SUCCESS }, { "check", CALLOUT_SUCCESS },
    { "done", CALLOUT_SUCCESS },
    { "question", CALLOUT_QUESTION }, { "help", CALLOUT_QUESTION },
    { "faq", CALLOUT_QUESTION },
    { "warning", CALLOUT_WARNING }, { "caution", CALLOUT_WARNING },
    { "attention", CALLOUT_WARNING },
    { "failure", CALLOUT_FAILURE }, { "fail", CALLOUT_FAILURE },
    { "missing", CALLOUT_FAILURE },
    { "danger", CALLOUT_DANGER }, { "error", CALLOUT_DANGER },
    { "bug", CALLOUT_BUG },
    { "example", CALLOUT_EXAMPLE },
    { "quote", CALLOUT_QUOTE }, { "cite", CALLOUT_QUOTE },
};

static unsigned char callout_kind_of(const char* s, size_t n)
{
    for (size_t i = 0; i < sizeof CALLOUT_NAMES / sizeof CALLOUT_NAMES[0]; ++i) {
        const char* nm = CALLOUT_NAMES[i].name;
        if (strlen(nm) != n) continue;
        size_t k = 0;
        while (k < n && (s[k] | 0x20) == nm[k]) k++;
        if (k == n) return CALLOUT_NAMES[i].kind;
    }
    return CALLOUT_NOTE;
}

/* Parse a `[!kind]±` marker at data[s..e). On success fills the kind word's
 * range, the fold char and where the title starts. */
static int callout_marker(const MdDoc* d, size_t s, size_t e,
                          size_t* ks, size_t* ke, char* fold, size_t* ts)
{
    while (s < e && d->data[s] == ' ') s++;
    if (s + 3 >= e || d->data[s] != '[' || d->data[s + 1] != '!') return 0;
    if (obs_raw(d->style[s])) return 0;
    size_t k = s + 2;
    while (k < e && (((d->data[k] | 0x20) >= 'a' && (d->data[k] | 0x20) <= 'z') ||
                     (d->data[k] >= '0' && d->data[k] <= '9') ||
                     d->data[k] == '-' || d->data[k] == '_')) k++;
    if (k == s + 2 || k >= e || d->data[k] != ']') return 0;
    *ks = s + 2; *ke = k;
    k++;
    *fold = 0;
    if (k < e && (d->data[k] == '+' || d->data[k] == '-')) *fold = d->data[k++];
    while (k < e && d->data[k] == ' ') k++;
    *ts = k;
    return 1;
}

/* The soft-break space md4c turned a quote's line end into. md4c hands a
 * soft break over from a static buffer (no source offset), so it is found
 * as a ' ' whose neighbours' source bytes straddle a newline. */
static size_t soft_break_in(const MdDoc* d, const char* src, size_t src_len,
                            size_t s, size_t e)
{
    for (size_t j = s; j < e; ++j) {
        if (d->data[j] != ' ') continue;
        size_t so = d->src_map[j];
        if (so != MD_SRC_NONE && so < src_len &&
            (src[so] == '\n' || src[so] == '\r')) return j;
        if (so != MD_SRC_NONE || j == 0 || j + 1 >= d->len) continue;
        size_t pv = d->src_map[j - 1], nx = d->src_map[j + 1];
        if (pv == MD_SRC_NONE || nx == MD_SRC_NONE || nx <= pv + 1 ||
            nx > src_len) continue;
        if (memchr(src + pv + 1, '\n', nx - pv - 1)) return j;
    }
    return (size_t)-1;
}

static void callouts_pass(MdDoc* d, const char* src, size_t src_len, Cuts* cuts)
{
    /* Count heads first: each may split its line in two (title / body). */
    size_t heads = 0;
    for (size_t i = 0; i < d->line_count; ++i) {
        const MdLine* l = &d->lines[i];
        size_t ks, ke, ts; char fold;
        if (l->kind == LINE_QUOTE &&
            callout_marker(d, l->start, l->start + l->len, &ks, &ke, &fold, &ts))
            heads++;
    }
    if (heads == 0) return;

    size_t out_cap = d->line_count + heads;
    MdLine* out = malloc(out_cap * sizeof *out);
    if (!out) return;
    size_t o = 0;
    unsigned char cur = 0;          /* kind of the callout being continued */
    for (size_t i = 0; i < d->line_count; ++i) {
        MdLine l = d->lines[i];
        size_t ks, ke, ts; char fold;
        if (l.kind == LINE_QUOTE &&
            callout_marker(d, l.start, l.start + l.len, &ks, &ke, &fold, &ts))
        {
            size_t e  = l.start + l.len;
            size_t sb = soft_break_in(d, src, src_len, ke + 1, e);
            size_t te = (sb == (size_t)-1) ? e : sb;
            if (ts > te) ts = te;      /* no title: don't run into the body */
            cur = callout_kind_of(d->data + ks, ke - ks);

            MdLine head = l;
            head.callout      = cur;
            head.callout_head = 1;
            head.callout_fold = fold;
            if (te > ts) {
                cuts_add(cuts, l.start, ts - l.start);   /* `[!kind]± ` */
            } else {
                /* No title: the kind's own name is the title. */
                cuts_add(cuts, l.start, ks - l.start);
                cuts_add(cuts, ke, ts - ke);
                if (d->data[ks] >= 'a' && d->data[ks] <= 'z') d->data[ks] -= 32;
            }
            head.len = te - l.start;
            out[o++] = head;
            if (sb != (size_t)-1) {
                cuts_add(cuts, sb, 1);
                MdLine body = l;
                body.kind     = LINE_NORMAL;
                body.start    = sb + 1;
                body.len      = e - (sb + 1);
                body.callout  = cur;
                body.cached_h = -1;
                out[o++] = body;
            }
            continue;
        }
        if (l.kind == LINE_BLANK) cur = 0;
        if (cur) {
            l.callout = cur;
            if (l.kind == LINE_QUOTE) l.kind = LINE_NORMAL;
        }
        out[o++] = l;
    }
    free(d->lines);
    d->lines      = out;
    d->line_count = o;
    d->line_cap   = out_cap;       /* what was allocated, not o + heads */
}

/* ---- %%comments%% ---- */

static void comments_pass(MdDoc* d, Cuts* cuts)
{
    int    open = 0;
    size_t from = 0;
    for (size_t li = 0; li < d->line_count; ++li) {
        const MdLine* l = &d->lines[li];
        if (!obs_text_line(l->kind)) continue;
        size_t e = l->start + l->len;
        for (size_t i = l->start; i + 1 < e; ++i) {
            if (d->data[i] != '%' || d->data[i + 1] != '%' ||
                obs_raw(d->style[i])) continue;
            if (!open) { open = 1; from = i; }
            else       { open = 0; cuts_add(cuts, from, i + 2 - from); }
            i++;
        }
    }
    /* An unclosed `%%` hides nothing (it is probably literal). */
}

/* ---- ==highlights== ---- */

static void highlights_pass(MdDoc* d, Cuts* cuts)
{
    for (size_t li = 0; li < d->line_count; ++li) {
        const MdLine* l = &d->lines[li];
        if (!obs_text_line(l->kind)) continue;
        size_t e = l->start + l->len;
        for (size_t i = l->start; i + 2 < e; ++i) {
            if (d->data[i] != '=' || d->data[i + 1] != '=' ||
                obs_raw(d->style[i])) continue;
            char after = d->data[i + 2];
            if (after == ' ' || after == '=') { i++; continue; }
            if (i > l->start && d->data[i - 1] == '=') continue;
            size_t j = i + 2;
            while (j + 1 < e &&
                   !(d->data[j] == '=' && d->data[j + 1] == '=' &&
                     d->data[j - 1] != ' ' && !obs_raw(d->style[j])))
                j++;
            if (j + 1 >= e) break;
            for (size_t k = i + 2; k < j; ++k) d->style[k] |= STYLE_HIGHLIGHT;
            cuts_add(cuts, i, 2);
            cuts_add(cuts, j, 2);
            i = j + 1;
        }
    }
}

/* ---- [[wiki links]] ---- */

static char* dup_trim(const char* s, size_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t')) n--;
    char* r = malloc(n + 1);
    if (!r) return NULL;
    memcpy(r, s, n);
    r[n] = 0;
    return r;
}

static void wikis_post(MdDoc* d, Cuts* cuts)
{
    if (!d->data) return;
    for (size_t li = 0; li < d->line_count; ++li) {
        const MdLine* l = &d->lines[li];
        if (!obs_text_line(l->kind)) continue;
        size_t le = l->start + l->len;
        for (size_t i = l->start; i + 1 < le; ++i) {
            if (d->data[i] != '[' || d->data[i + 1] != '[' ||
                obs_raw(d->style[i])) continue;
            size_t end = i + 2;
            while (end + 1 < le &&
                   !(d->data[end] == ']' && d->data[end + 1] == ']')) end++;
            if (end + 1 >= le) continue;

            size_t is = i + 2;
            const char* bar = memchr(d->data + is, '|', end - is);
            size_t te = bar ? (size_t)(bar - d->data) : end;

            for (size_t k = i; k < end + 2; ++k) d->style[k] |= STYLE_LINK;

            if (d->wiki_count >= d->wiki_cap) {
                size_t nc = d->wiki_cap ? d->wiki_cap * 2 : 8;
                MdWiki* nw = realloc(d->wikis, nc * sizeof(MdWiki));
                if (!nw) return;
                d->wikis = nw; d->wiki_cap = nc;
            }
            /* What stays on screen: the alias, else the target (a bare
             * `#Heading` shows as the heading). */
            size_t ds = bar ? te + 1 : is;
            if (!bar && ds < end && d->data[ds] == '#') ds++;
            cuts_add(cuts, i, ds - i);
            cuts_add(cuts, end, 2);
            /* `![[note]]` that isn't an image (those became LINE_IMAGE):
             * no transclusion here, so it reads as a plain link. */
            if (i > l->start && d->data[i - 1] == '!') cuts_add(cuts, i - 1, 1);

            d->wikis[d->wiki_count++] = (MdWiki){
                .start      = ds,
                .end        = end,
                .name_start = ds,
                .name_len   = end - ds,
                .target     = dup_trim(d->data + is, te - is),
            };
            i = end + 1;
        }
    }
}

/* Lines a cut emptied (a comment-only paragraph) are dropped, and the
 * blank rows around them folded into one. */
static void drop_emptied_lines(MdDoc* d, const size_t* old_len)
{
    size_t o = 0;
    for (size_t i = 0; i < d->line_count; ++i) {
        MdLine* l = &d->lines[i];
        int emptied = old_len[i] > 0 && l->len == 0 && !l->callout_head &&
                      (l->kind == LINE_NORMAL || l->kind == LINE_QUOTE);
        if (emptied) continue;
        if (l->kind == LINE_BLANK && o > 0 && d->lines[o - 1].kind == LINE_BLANK)
            continue;
        d->lines[o++] = *l;
    }
    while (o > 0 && d->lines[o - 1].kind == LINE_BLANK) o--;
    d->line_count = o;
}

/* ---- footnotes -------------------------------------------------------------
 * md4c has no footnotes, so `[^label]: text` definitions are lifted out of
 * the source before parsing (blanked in a same-length copy, so every source
 * offset stays valid), each mark `[^label]` becomes its number in
 * superscript, and the referenced definitions are parsed on their own and
 * appended as a numbered list under a rule -- what Obsidian shows. */

typedef struct {
    char    label[64];
    char*   text;       /* the definition, indentation removed            */
    size_t* src;        /* source offset of each byte of text             */
    size_t  len, cap;
    int     num;        /* 1-based in order of first mark; 0 = unreferenced */
} FnDef;
typedef struct { FnDef* v; size_t n, cap; } FnDefs;

static void fn_put(FnDef* f, const char* s, size_t n, size_t src_off, int per_byte)
{
    if (f->len + n + 1 > f->cap) {
        size_t nc = f->cap ? f->cap * 2 : 128;
        while (nc < f->len + n + 1) nc *= 2;
        char* nt = realloc(f->text, nc);
        if (!nt) return;
        f->text = nt;
        size_t* ns = realloc(f->src, nc * sizeof *ns);
        if (!ns) return;
        f->src = ns;
        f->cap = nc;
    }
    memcpy(f->text + f->len, s, n);
    for (size_t k = 0; k < n; ++k) f->src[f->len + k] = per_byte ? src_off + k : src_off;
    f->len += n;
    f->text[f->len] = 0;
}

/* Columns of leading whitespace (tab = 4) and the bytes they take. */
static int fn_indent(const char* s, size_t n, size_t* bytes)
{
    int col = 0;
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) {
        col = s[i] == '\t' ? (col / 4 + 1) * 4 : col + 1;
        i++;
    }
    *bytes = i;
    return col;
}

/* `[^label]:` at the start of s (after <= 3 spaces): the label's range and
 * where the definition text starts. */
static int fn_def_head(const char* s, size_t n, size_t* ls, size_t* le, size_t* body)
{
    size_t ib;
    if (fn_indent(s, n, &ib) > 3) return 0;
    size_t i = ib;
    if (i + 4 > n || s[i] != '[' || s[i + 1] != '^') return 0;
    size_t k = i + 2;
    while (k < n && s[k] != ']' && s[k] != ' ' && s[k] != '\t' && s[k] != '[') k++;
    if (k >= n || s[k] != ']' || k == i + 2 || k - (i + 2) >= 64) return 0;
    if (k + 1 >= n || s[k + 1] != ':') return 0;
    *ls = i + 2; *le = k;
    size_t b = k + 2;
    while (b < n && (s[b] == ' ' || s[b] == '\t')) b++;
    *body = b;
    return 1;
}

static int fn_blank(const char* s, size_t n)
{
    for (size_t i = 0; i < n; ++i) if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r') return 0;
    return 1;
}

/* Find every definition in src[0..len) (offsets relative to base), outside
 * code fences. Fills defs and returns a same-length copy with the
 * definitions blanked (NULL when there are none). */
static char* fn_scan(const char* src, size_t len, size_t base, FnDefs* defs)
{
    char*  copy = NULL;
    int    fence = 0;            /* open fence: its char, 0 = none */
    size_t fence_n = 0;
    size_t i = 0;
    while (i < len) {
        size_t ls = i;
        while (i < len && src[i] != '\n') i++;
        size_t le = i;
        if (i < len) i++;
        size_t ll = le - ls;
        const char* L = src + ls;

        /* ``` / ~~~ fences: definitions inside code are code. */
        size_t ib;
        int ind = fn_indent(L, ll, &ib);
        if (ind <= 3 && ib + 3 <= ll && (L[ib] == '`' || L[ib] == '~')) {
            size_t k = ib;
            while (k < ll && L[k] == L[ib]) k++;
            if (k - ib >= 3) {
                if (!fence) { fence = L[ib]; fence_n = k - ib; }
                else if (L[ib] == fence && k - ib >= fence_n) fence = 0;
                continue;
            }
        }
        if (fence) continue;

        size_t lbs, lbe, body;
        if (!fn_def_head(L, ll, &lbs, &lbe, &body)) continue;
        if (defs->n == defs->cap) {
            size_t nc = defs->cap ? defs->cap * 2 : 8;
            FnDef* nv = realloc(defs->v, nc * sizeof *nv);
            if (!nv) break;
            defs->v = nv; defs->cap = nc;
        }
        FnDef* f = &defs->v[defs->n++];
        memset(f, 0, sizeof *f);
        memcpy(f->label, L + lbs, lbe - lbs);
        f->label[lbe - lbs] = 0;
        size_t te = le;
        if (te > ls && src[te - 1] == '\r') te--;
        fn_put(f, src + ls + body, te - (ls + body), base + ls + body, 1);
        fn_put(f, "\n", 1, MD_SRC_NONE, 0);
        size_t def_end = i;

        /* Continuation: indented lines (4+ columns, blank lines between
         * them kept), or a lazy line right under text that doesn't open
         * another block or definition. */
        int prev_blank = 0;
        while (i < len) {
            size_t ns = i, ne = i;
            while (ne < len && src[ne] != '\n') ne++;
            size_t nn = ne - ns;
            const char* N = src + ns;
            size_t next = ne < len ? ne + 1 : ne;
            size_t nb;
            if (fn_blank(N, nn)) {
                /* Blank: part of the footnote only if indented text follows. */
                size_t j = next;
                while (j < len) {
                    size_t js = j;
                    while (j < len && src[j] != '\n') j++;
                    if (!fn_blank(src + js, j - js)) {
                        size_t jb;
                        if (fn_indent(src + js, j - js, &jb) < 4) j = len + 1;
                        break;
                    }
                    if (j < len) j++;
                }
                if (j > len || j >= len) break;
                fn_put(f, "\n", 1, MD_SRC_NONE, 0);
                prev_blank = 1;
                i = next;
                continue;
            }
            int nind = fn_indent(N, nn, &nb);
            size_t d0 = 0, d1 = 0, d2 = 0;
            if (nind >= 4) {
                /* Strip four columns of indentation. */
                size_t k = 0; int col = 0;
                while (k < nn && col < 4 && (N[k] == ' ' || N[k] == '\t')) {
                    col = N[k] == '\t' ? (col / 4 + 1) * 4 : col + 1;
                    k++;
                }
                size_t te2 = nn;
                if (te2 > k && N[te2 - 1] == '\r') te2--;
                fn_put(f, N + k, te2 - k, base + ns + k, 1);
                fn_put(f, "\n", 1, MD_SRC_NONE, 0);
            } else if (!prev_blank && !fn_def_head(N, nn, &d0, &d1, &d2) &&
                       !strchr("#>-*+|`~=_", N[nb]) &&
                       !(N[nb] >= '0' && N[nb] <= '9')) {
                size_t te2 = nn;
                if (te2 > nb && N[te2 - 1] == '\r') te2--;
                fn_put(f, N + nb, te2 - nb, base + ns + nb, 1);
                fn_put(f, "\n", 1, MD_SRC_NONE, 0);
            } else {
                break;
            }
            prev_blank = 0;
            i = next;
            def_end = i;
        }
        i = def_end;

        /* Blank the definition out of the copy md4c will parse. */
        if (!copy) {
            copy = malloc(len + 1);
            if (!copy) break;
            memcpy(copy, src, len);
            copy[len] = 0;
        }
        for (size_t k = ls; k < def_end; ++k)
            if (copy[k] != '\n' && copy[k] != '\r') copy[k] = ' ';
    }
    return copy;
}

static void fn_free(FnDefs* defs)
{
    for (size_t i = 0; i < defs->n; ++i) { free(defs->v[i].text); free(defs->v[i].src); }
    free(defs->v);
    memset(defs, 0, sizeof *defs);
}

static FnDef* fn_find(FnDefs* defs, const char* s, size_t n)
{
    for (size_t i = 0; i < defs->n; ++i)
        if (strlen(defs->v[i].label) == n && !memcmp(defs->v[i].label, s, n))
            return &defs->v[i];
    return NULL;
}

/* Marks `[^label]` with a definition become their number, superscript and
 * linked to "#fn-N". */
static void footnote_marks_pass(MdDoc* d, FnDefs* defs, Cuts* cuts)
{
    if (!defs || defs->n == 0) return;
    int next = 0;
    for (size_t li = 0; li < d->line_count; ++li) {
        const MdLine* l = &d->lines[li];
        if (!obs_text_line(l->kind)) continue;
        size_t e = l->start + l->len;
        for (size_t i = l->start; i + 3 < e; ++i) {
            if (d->data[i] != '[' || d->data[i + 1] != '^' || obs_raw(d->style[i])) continue;
            size_t k = i + 2;
            while (k < e && d->data[k] != ']' && d->data[k] != ' ' && d->data[k] != '[') k++;
            if (k >= e || d->data[k] != ']' || k == i + 2) continue;
            FnDef* f = fn_find(defs, d->data + i + 2, k - (i + 2));
            if (!f) continue;
            if (!f->num) f->num = ++next;
            char num[8];
            int nl = snprintf(num, sizeof num, "%d", f->num);
            MdStyle st = (MdStyle)((d->style[i] & ~(STYLE_HL_MASK | STYLE_SUB)) |
                                   STYLE_SUP | STYLE_LINK);
            cuts_put(cuts, i, k + 1 - i, num, (size_t)nl, st);
            if (d->link_count >= d->link_cap) {
                size_t nc = d->link_cap ? d->link_cap * 2 : 8;
                MdLink* nv = realloc(d->links, nc * sizeof *nv);
                if (!nv) return;
                d->links = nv; d->link_cap = nc;
            }
            char href[24];
            snprintf(href, sizeof href, "#fn-%d", f->num);
            char* h = malloc(strlen(href) + 1);
            if (h) strcpy(h, href);
            d->links[d->link_count++] = (MdLink){ .start = i, .end = k + 1, .href = h };
            i = k;
        }
    }
}

static void doc_append_bytes(MdDoc* d, const MdDoc* s, const FnDef* f)
{
    buffers_reserve(d, s->len);
    memcpy(d->data + d->len, s->data, s->len);
    for (size_t k = 0; k < s->len; ++k) {
        d->style[d->len + k] = s->style[k];
        size_t so = s->src_map[k];
        d->src_map[d->len + k] = (so != MD_SRC_NONE && so < f->len) ? f->src[so] : MD_SRC_NONE;
    }
    d->len += s->len;
    d->data[d->len] = 0;
    d->style[d->len] = 0;
    d->src_map[d->len] = MD_SRC_NONE;
}

/* The referenced definitions, in number order, under a rule at the end. */
static void footnotes_append(MdDoc* d, FnDefs* defs)
{
    int count = 0;
    for (size_t i = 0; i < defs->n; ++i) if (defs->v[i].num > count) count = defs->v[i].num;
    if (!count) return;

    /* The rule above the footnotes, unless the note already ends in one. */
    size_t last = d->line_count;
    while (last > 0 && d->lines[last - 1].kind == LINE_BLANK) last--;
    lines_reserve(d, 2);
    if (last > 0 && d->lines[last - 1].kind == LINE_HR) {
        d->line_count = last;
        d->footnotes_line = last;
    } else {
        d->lines[d->line_count++] = (MdLine){ .kind = LINE_BLANK, .start = d->len, .cached_h = -1 };
        d->footnotes_line = d->line_count + 1;
        d->lines[d->line_count++] = (MdLine){ .kind = LINE_HR, .start = d->len, .cached_h = -1 };
    }

    for (int num = 1; num <= count; ++num) {
        FnDef* f = NULL;
        for (size_t i = 0; i < defs->n; ++i) if (defs->v[i].num == num) f = &defs->v[i];
        if (!f) continue;
        MdDoc sub;
        md_doc_parse(f->text ? f->text : "", f->len, &sub);
        size_t base = d->len;
        doc_append_bytes(d, &sub, f);
        lines_reserve(d, sub.line_count + 1);
        int first = 1;
        for (size_t k = 0; k < sub.line_count; ++k) {
            MdLine L = sub.lines[k];
            L.start += base;
            L.task_mark_off = 0;
            L.cached_h = -1;
            if (first && L.kind != LINE_BLANK) {
                if (L.kind == LINE_NORMAL || L.kind == LINE_QUOTE) {
                    L.kind = LINE_LIST;
                    L.list_num = num;
                    L.list_delim = '.';
                    L.indent = 1;
                } else {
                    /* A footnote that opens with a block: number it on a
                     * line of its own. */
                    MdLine head = { .kind = LINE_LIST, .indent = 1, .start = L.start,
                                    .cached_h = -1, .list_num = num, .list_delim = '.' };
                    d->lines[d->line_count++] = head;
                    lines_reserve(d, sub.line_count - k + 1);
                    L.indent += 1;
                }
                first = 0;
            } else {
                L.indent += 1;
            }
            d->lines[d->line_count++] = L;
        }
        /* Links and wiki links inside the footnote move with its text. */
        for (size_t k = 0; k < sub.wiki_count; ++k) {
            if (d->wiki_count >= d->wiki_cap) {
                size_t nc = d->wiki_cap ? d->wiki_cap * 2 : 8;
                MdWiki* nv = realloc(d->wikis, nc * sizeof *nv);
                if (!nv) break;
                d->wikis = nv; d->wiki_cap = nc;
            }
            MdWiki w = sub.wikis[k];
            w.start += base; w.end += base; w.name_start += base;
            d->wikis[d->wiki_count++] = w;
            sub.wikis[k].target = NULL;
        }
        for (size_t k = 0; k < sub.link_count; ++k) {
            if (d->link_count >= d->link_cap) {
                size_t nc = d->link_cap ? d->link_cap * 2 : 8;
                MdLink* nv = realloc(d->links, nc * sizeof *nv);
                if (!nv) break;
                d->links = nv; d->link_cap = nc;
            }
            MdLink lk = sub.links[k];
            lk.start += base; lk.end += base;
            d->links[d->link_count++] = lk;
            sub.links[k].href = NULL;
        }
        for (size_t k = 0; k < sub.math_count; ++k) {
            if (d->math_count >= d->math_cap) {
                size_t nc = d->math_cap ? d->math_cap * 2 : 8;
                MdMath* nv = realloc(d->maths, nc * sizeof *nv);
                if (!nv) break;
                d->maths = nv; d->math_cap = nc;
            }
            MdMath m = sub.maths[k];
            m.start += base; m.end += base;
            d->maths[d->math_count++] = m;
            sub.maths[k].tex = NULL;
        }
        md_doc_free(&sub);
    }
}

/* ---- code highlighting ----------------------------------------------------
 * Each fenced block's lines are classified once here (codehl.c); the class
 * rides in the top bits of style[] so the renderer only picks a colour. */
static void code_hl_post(MdDoc* d)
{
    unsigned char* cls = NULL;
    size_t cap = 0;
    int state = 0, prev_lang = -1;
    for (size_t i = 0; i < d->line_count; ++i) {
        const MdLine* l = &d->lines[i];
        if (l->kind != LINE_CODE || !l->code_lang) { prev_lang = -1; continue; }
        if (prev_lang != l->code_lang) state = 0;
        prev_lang = l->code_lang;
        if (l->len > cap) {
            size_t nc = l->len + 64;
            unsigned char* nb = realloc(cls, nc);
            if (!nb) break;
            cls = nb; cap = nc;
        }
        if (!l->len) { state = codehl_line(l->code_lang, state, "", 0, cls); continue; }
        state = codehl_line(l->code_lang, state, d->data + l->start, l->len, cls);
        for (size_t k = 0; k < l->len; ++k)
            d->style[l->start + k] = (MdStyle)((d->style[l->start + k] & ~STYLE_HL_MASK) |
                                               ((MdStyle)(cls[k] & 0xF) << STYLE_HL_SHIFT));
    }
    free(cls);
}

static void obsidian_post(MdDoc* d, const char* src, size_t src_len, FnDefs* defs)
{
    if (!d->data || d->len == 0) return;
    Cuts cuts = { 0 };
    callouts_pass(d, src, src_len, &cuts);
    comments_pass(d, &cuts);
    highlights_pass(d, &cuts);
    wikis_post(d, &cuts);
    footnote_marks_pass(d, defs, &cuts);
    if (cuts.n > 0 && cuts_finish(&cuts)) {
        size_t* old_len = malloc((d->line_count + 1) * sizeof *old_len);
        if (old_len) {
            for (size_t i = 0; i < d->line_count; ++i) old_len[i] = d->lines[i].len;
            cuts_apply(d, &cuts);
            drop_emptied_lines(d, old_len);
            free(old_len);
        }
    }
    free(cuts.v);
    free(cuts.del);
    free(cuts.ins);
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
            if (d->data[i] != '#' || obs_raw(d->style[i])) continue;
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
    size_t      md_orig_len = src_len;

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
    /* Footnote definitions come out of the text md4c sees (blanked in a
     * same-length copy, so offsets into it are offsets into the source). */
    FnDefs defs = { 0 };
    char* fn_copy = fn_scan(src, src_len, (size_t)(src - md_orig), &defs);
    char* parse_buf = NULL;
    if (fn_copy) {
        size_t pre = (size_t)(src - md_orig);
        parse_buf = malloc(md_orig_len + 1);
        if (parse_buf) {
            memcpy(parse_buf, md_orig, pre);
            memcpy(parse_buf + pre, fn_copy, src_len);
            parse_buf[md_orig_len] = 0;
            md_orig = parse_buf;
            src     = parse_buf + pre;
        }
        free(fn_copy);
    }

    ctx.src_base = md_orig;
    ctx.src_lo   = src;
    ctx.src_hi   = src + src_len;

    MD_PARSER parser = {
        .abi_version = 0,
        .flags       = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS
                     | MD_FLAG_LATEXMATHSPANS | MD_FLAG_PERMISSIVEURLAUTOLINKS,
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
    obsidian_post(out, md_orig, md_orig_len, &defs);
    footnotes_append(out, &defs);
    fn_free(&defs);
    free(parse_buf);
    code_hl_post(out);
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
    for (size_t i = 0; i < d->wiki_count; ++i) free(d->wikis[i].target);
    free(d->wikis);
    free(d->tags);
    for (size_t i = 0; i < d->link_count; ++i) free(d->links[i].href);
    free(d->links);
    for (size_t i = 0; i < d->math_count; ++i) free(d->maths[i].tex);
    free(d->maths);
    memset(d, 0, sizeof *d);
}
