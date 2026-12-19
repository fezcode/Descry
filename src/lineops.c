/* lineops.c -- line and selection rewrites for the editor. See lineops.h. */
#include "lineops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t lo_line_start(const Buffer* b, size_t pos)
{
    while (pos > 0 && b->data[pos - 1] != '\n') pos--;
    return pos;
}

static size_t lo_line_end(const Buffer* b, size_t pos)
{
    while (pos < b->len && b->data[pos] != '\n') pos++;
    return pos;
}

/* The block of whole lines the caret or selection touches: [*ls, *le), where
 * *le sits on the last line's '\n' (or at the end of the text). A selection
 * that ends at the very start of a line does not take that line along. */
static void lo_block(const Buffer* b, size_t* ls, size_t* le)
{
    size_t lo = b->cursor, hi = b->cursor;
    if (buffer_has_selection(b)) buffer_get_selection(b, &lo, &hi);
    if (hi > lo && b->data[hi - 1] == '\n') hi--;
    *ls = lo_line_start(b, lo);
    *le = lo_line_end(b, hi);
}

/* Replace [from, to) with text[0..n). */
static void lo_replace(Buffer* b, size_t from, size_t to, const char* text, size_t n)
{
    buffer_set_cursor(b, from, false);
    if (to > from) {
        buffer_set_cursor(b, to, true);
        buffer_delete_selection(b);
    }
    if (n) buffer_insert(b, text, n);
}

/* Put the selection back: anchor (or none when < 0) and caret. */
static void lo_select(Buffer* b, long anchor, size_t cursor)
{
    if (anchor >= 0 && (size_t)anchor != cursor) {
        buffer_set_cursor(b, (size_t)anchor, false);
        buffer_set_cursor(b, cursor, true);
    } else {
        buffer_set_cursor(b, cursor, false);
    }
}

/* ---- move / duplicate ---------------------------------------------------- */

typedef struct {
    size_t ls, bl, b0;      /* old block start, raw length, length sans '\r' */
    size_t nstart;          /* new block start */
    size_t after;           /* new start of the line after the block */
} LoMap;

static size_t lo_map(const LoMap* m, size_t pos)
{
    size_t rel = pos - m->ls;
    if (rel <= m->b0) return m->nstart + rel;
    if (rel <= m->bl) return m->nstart + m->b0;
    return m->after;
}

bool lineops_move(Buffer* b, int dir)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    const char* d = b->data;
    long   anc = buffer_has_selection(b) ? b->sel_anchor : -1;
    size_t cur = b->cursor;
    size_t bl = le - ls;
    bool   crB = bl > 0 && d[le - 1] == '\r';
    size_t b0 = bl - crB;
    LoMap  m = { .ls = ls, .bl = bl, .b0 = b0 };
    char*  out;
    size_t n = 0, from, to;

    if (dir < 0) {
        if (ls == 0) return false;
        size_t ps = lo_line_start(b, ls - 1);
        size_t al = ls - 1 - ps;
        bool   crA = al > 0 && d[ls - 2] == '\r';
        size_t a0 = al - crA;
        out = malloc(bl + al + 2);
        if (!out) return false;
        memcpy(out + n, d + ls, b0); n += b0;
        if (crA) out[n++] = '\r';
        out[n++] = '\n';
        memcpy(out + n, d + ps, a0); n += a0;
        if (crB) out[n++] = '\r';
        from = ps; to = le;
        m.nstart = ps;
        m.after  = ps + b0 + crA + 1;
    } else {
        if (le >= b->len) return false;
        size_t ns = le + 1, ne = lo_line_end(b, ns);
        size_t cl = ne - ns;
        bool   crC = cl > 0 && d[ne - 1] == '\r';
        size_t c0 = cl - crC;
        out = malloc(bl + cl + 2);
        if (!out) return false;
        memcpy(out + n, d + ns, c0); n += c0;
        if (crB) out[n++] = '\r';
        out[n++] = '\n';
        memcpy(out + n, d + ls, b0); n += b0;
        if (crC) out[n++] = '\r';
        from = ls; to = ne;
        m.nstart = ls + c0 + crB + 1;
        m.after  = ne < b->len ? ne + 1 : ne;
    }
    size_t new_cur = lo_map(&m, cur);
    long   new_anc = anc >= 0 ? (long)lo_map(&m, (size_t)anc) : -1;

    buffer_group_begin(b);
    lo_replace(b, from, to, out, n);
    buffer_group_end(b);
    free(out);
    lo_select(b, new_anc, new_cur);
    return true;
}

bool lineops_duplicate(Buffer* b, int dir)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    long   anc = buffer_has_selection(b) ? b->sel_anchor : -1;
    size_t cur = b->cursor;
    size_t bl = le - ls;
    char*  out = malloc(bl + 1);
    if (!out) return false;
    buffer_group_begin(b);
    if (dir > 0) {
        out[0] = '\n';
        memcpy(out + 1, b->data + ls, bl);
        lo_replace(b, le, le, out, bl + 1);
        cur += bl + 1;
        if (anc >= 0) anc += (long)(bl + 1);
    } else {
        memcpy(out, b->data + ls, bl);
        out[bl] = '\n';
        lo_replace(b, ls, ls, out, bl + 1);
    }
    buffer_group_end(b);
    free(out);
    lo_select(b, anc, cur);
    return true;
}

/* ---- delete / select / insert / join ------------------------------------- */

bool lineops_delete(Buffer* b)
{
    if (b->len == 0) return false;
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t col  = b->cursor - lo_line_start(b, b->cursor);
    size_t from = ls, to = le;
    if (le < b->len) {
        to = le + 1;
    } else if (ls > 0) {        /* last line: its break is the one before it */
        from = ls - 1;
        if (from > 0 && b->data[from - 1] == '\r') from--;
    }
    buffer_group_begin(b);
    lo_replace(b, from, to, NULL, 0);
    buffer_group_end(b);

    size_t s = lo_line_start(b, b->cursor), e = lo_line_end(b, s);
    if (e > s && b->data[e - 1] == '\r') e--;
    size_t pos = col < e - s ? s + col : e;
    while (pos > s && pos < b->len &&
           ((unsigned char)b->data[pos] & 0xC0) == 0x80) pos--;
    buffer_set_cursor(b, pos, false);
    return true;
}

void lineops_select_line(Buffer* b)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t end = le < b->len ? le + 1 : le;
    if (buffer_has_selection(b)) {
        size_t lo, hi;
        buffer_get_selection(b, &lo, &hi);
        if (lo == ls && hi == end && end < b->len) {
            end = lo_line_end(b, end);
            if (end < b->len) end++;
        }
    }
    lo_select(b, (long)ls, end);
}

void lineops_insert_line(Buffer* b, int dir)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t ref = dir > 0 ? lo_line_start(b, le) : ls;    /* line to copy from */
    size_t ind = ref;
    while (ind < b->len && (b->data[ind] == ' ' || b->data[ind] == '\t')) ind++;
    size_t in  = ind - ref;
    size_t re  = lo_line_end(b, ref);
    bool   cr  = re > ref && b->data[re - 1] == '\r';
    char*  out = malloc(in + 2);
    if (!out) return;
    size_t n = 0, at, caret;
    if (dir > 0) {
        if (cr) out[n++] = '\r';
        out[n++] = '\n';
        memcpy(out + n, b->data + ref, in); n += in;
        at    = le - cr;
        caret = at + n;
    } else {
        memcpy(out, b->data + ref, in); n = in;
        if (cr) out[n++] = '\r';
        out[n++] = '\n';
        at    = ls;
        caret = ls + in;
    }
    buffer_group_begin(b);
    lo_replace(b, at, at, out, n);
    buffer_group_end(b);
    free(out);
    buffer_set_cursor(b, caret, false);
}

bool lineops_join(Buffer* b)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t joins = 0;
    for (size_t i = ls; i < le; ++i) if (b->data[i] == '\n') joins++;
    if (joins == 0) joins = 1;
    if (le >= b->len && lo_line_start(b, le) == ls) return false;

    size_t pos = ls;
    buffer_group_begin(b);
    while (joins-- > 0) {
        size_t e = lo_line_end(b, pos);
        if (e >= b->len) break;
        size_t from = e, to = e + 1;
        while (from > ls && (b->data[from - 1] == ' ' || b->data[from - 1] == '\t' ||
                             b->data[from - 1] == '\r')) from--;
        while (to < b->len && (b->data[to] == ' ' || b->data[to] == '\t')) to++;
        bool gap = from > ls && to < b->len &&
                   b->data[to] != '\n' && b->data[to] != '\r';
        lo_replace(b, from, to, " ", gap ? 1 : 0);
        pos = from;
    }
    buffer_group_end(b);
    buffer_set_cursor(b, pos, false);
    return true;
}

/* ---- indent / outdent ---------------------------------------------------- */

/* Starts of the lines in the block, top to bottom. Caller frees. */
static size_t* lo_line_starts(const Buffer* b, size_t ls, size_t le, size_t* count)
{
    size_t cap = 16, n = 0;
    size_t* v = malloc(cap * sizeof *v);
    if (!v) { *count = 0; return NULL; }
    size_t p = ls;
    for (;;) {
        if (n == cap) {
            size_t* nv = realloc(v, (cap *= 2) * sizeof *v);
            if (!nv) break;
            v = nv;
        }
        v[n++] = p;
        size_t e = lo_line_end(b, p);
        if (e >= le || e >= b->len) break;
        p = e + 1;
    }
    *count = n;
    return v;
}

static bool lo_line_blank(const Buffer* b, size_t s)
{
    for (size_t i = s; i < b->len && b->data[i] != '\n'; ++i)
        if (b->data[i] != ' ' && b->data[i] != '\t' && b->data[i] != '\r')
            return false;
    return true;
}

bool lineops_indent(Buffer* b, const char* unit)
{
    size_t ul = strlen(unit);
    if (ul == 0) return false;
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t n = 0;
    size_t* starts = lo_line_starts(b, ls, le, &n);
    if (!starts) return false;
    bool   has_sel = buffer_has_selection(b);
    long   anc = has_sel ? b->sel_anchor : -1;
    size_t cur = b->cursor;
    bool   changed = false;

    buffer_group_begin(b);
    for (size_t k = n; k-- > 0; ) {
        size_t s = starts[k];
        if (n > 1 && lo_line_blank(b, s)) continue;
        lo_replace(b, s, s, unit, ul);
        changed = true;
        /* A caret moves with its text; a selection edge at the very start
         * of a line stays put so the selection keeps the new indentation. */
        if (cur > s || (cur == s && !has_sel)) cur += ul;
        if (anc >= 0 && (size_t)anc > s) anc += (long)ul;
    }
    buffer_group_end(b);
    free(starts);
    lo_select(b, anc, cur);
    return changed;
}

bool lineops_outdent(Buffer* b)
{
    size_t ls, le;
    lo_block(b, &ls, &le);
    size_t n = 0;
    size_t* starts = lo_line_starts(b, ls, le, &n);
    if (!starts) return false;
    long   anc = buffer_has_selection(b) ? b->sel_anchor : -1;
    size_t cur = b->cursor;
    bool   changed = false;

    buffer_group_begin(b);
    for (size_t k = n; k-- > 0; ) {
        size_t s = starts[k], r = 0;
        if (s < b->len && b->data[s] == '\t') r = 1;
        else while (r < 4 && s + r < b->len && b->data[s + r] == ' ') r++;
        if (r == 0) continue;
        lo_replace(b, s, s + r, NULL, 0);
        changed = true;
        if (cur >= s + r) cur -= r; else if (cur > s) cur = s;
        if (anc >= 0) {
            size_t ap = (size_t)anc;
            if (ap >= s + r) ap -= r; else if (ap > s) ap = s;
            anc = (long)ap;
        }
    }
    buffer_group_end(b);
    free(starts);
    lo_select(b, anc, cur);
    return changed;
}

/* ---- emphasis / links ---------------------------------------------------- */

/* Length of the run of `c` ending just before `pos` (dir < 0) or starting
 * at `pos` (dir > 0), looking no further than `limit` bytes. */
static size_t lo_run(const Buffer* b, size_t pos, int dir, char c, size_t limit)
{
    size_t k = 0;
    if (dir < 0) { while (k < limit && pos > k && b->data[pos - 1 - k] == c) k++; }
    else         { while (k < limit && pos + k < b->len && b->data[pos + k] == c) k++; }
    return k;
}

/* Does a run of k marker chars on both sides mean `mark` is applied? A lone
 * `*` is italic, `**` bold, `***` both; other markers just need the run. */
static bool lo_mark_present(const char* mark, size_t ml, size_t k)
{
    if (mark[0] == '*' && ml == 1) return k == 1 || k == 3;
    if (mark[0] == '*' && ml == 2) return k == 2 || k == 3;
    return k >= ml;
}

void lineops_toggle_wrap(Buffer* b, const char* mark)
{
    size_t ml = strlen(mark);
    if (ml == 0) return;
    char c = mark[0];

    if (!buffer_has_selection(b)) {
        size_t cur = b->cursor;
        buffer_group_begin(b);
        if (cur >= ml && cur + ml <= b->len &&
            memcmp(b->data + cur - ml, mark, ml) == 0 &&
            memcmp(b->data + cur, mark, ml) == 0) {
            lo_replace(b, cur - ml, cur + ml, NULL, 0);     /* empty pair */
        } else {
            lo_replace(b, cur, cur, mark, ml);
            lo_replace(b, cur + ml, cur + ml, mark, ml);
            buffer_set_cursor(b, cur + ml, false);
        }
        buffer_group_end(b);
        return;
    }

    size_t lo, hi;
    buffer_get_selection(b, &lo, &hi);
    bool caret_at_hi = b->cursor == hi;
    size_t kl = lo_run(b, lo, -1, c, 3), kr = lo_run(b, hi, +1, c, 3);
    size_t k_out = kl < kr ? kl : kr;
    size_t il = lo_run(b, lo, +1, c, 3), ir = lo_run(b, hi, -1, c, 3);
    size_t k_in = il < ir ? il : ir;
    size_t nlo, nhi;

    buffer_group_begin(b);
    if (k_out > 0 && lo_mark_present(mark, ml, k_out)) {
        lo_replace(b, hi, hi + ml, NULL, 0);                 /* just outside */
        lo_replace(b, lo - ml, lo, NULL, 0);
        nlo = lo - ml; nhi = hi - ml;
    } else if (hi - lo > 2 * ml && k_in > 0 && lo_mark_present(mark, ml, k_in)) {
        lo_replace(b, hi - ml, hi, NULL, 0);                 /* just inside */
        lo_replace(b, lo, lo + ml, NULL, 0);
        nlo = lo; nhi = hi - 2 * ml;
    } else {
        lo_replace(b, hi, hi, mark, ml);
        lo_replace(b, lo, lo, mark, ml);
        nlo = lo + ml; nhi = hi + ml;
    }
    buffer_group_end(b);
    if (caret_at_hi) lo_select(b, (long)nlo, nhi);
    else             lo_select(b, (long)nhi, nlo);
}

void lineops_link(Buffer* b, const char* url)
{
    size_t lo = b->cursor, hi = b->cursor;
    if (buffer_has_selection(b)) buffer_get_selection(b, &lo, &hi);
    size_t tl = hi - lo, ul = url ? strlen(url) : 0;
    char* out = malloc(tl + ul + 5);
    if (!out) return;
    size_t n = 0;
    out[n++] = '[';
    memcpy(out + n, b->data + lo, tl); n += tl;
    out[n++] = ']';
    out[n++] = '(';
    if (ul) { memcpy(out + n, url, ul); n += ul; }
    out[n++] = ')';
    buffer_group_begin(b);
    lo_replace(b, lo, hi, out, n);
    buffer_group_end(b);
    free(out);
    size_t caret;
    if (tl == 0)  caret = lo + 1;               /* type the label */
    else if (ul)  caret = lo + n;               /* done: after the link */
    else          caret = lo + n - 1;           /* type the URL */
    buffer_set_cursor(b, caret, false);
}

bool lineops_is_url(const char* s)
{
    if (!s) return false;
    size_t skip;
    if      (strncmp(s, "https://", 8) == 0) skip = 8;
    else if (strncmp(s, "http://", 7) == 0)  skip = 7;
    else return false;
    if (!s[skip]) return false;
    size_t n = 0;
    for (const char* p = s; *p; ++p, ++n) {
        unsigned char ch = (unsigned char)*p;
        if (ch <= ' ' || ch == 0x7f) return false;
        if (n > 4096) return false;
    }
    return true;
}

bool lineops_is_list_line(const Buffer* b, size_t pos)
{
    size_t i = lo_line_start(b, pos);
    const char* d = b->data;
    while (i < b->len && (d[i] == ' ' || d[i] == '\t')) i++;
    if (i >= b->len) return false;
    if (d[i] == '-' || d[i] == '*' || d[i] == '+')
        return i + 1 < b->len && (d[i + 1] == ' ' || d[i + 1] == '\t');
    size_t j = i;
    while (j < b->len && j - i < 9 && d[j] >= '0' && d[j] <= '9') j++;
    if (j == i || j + 1 >= b->len) return false;
    return (d[j] == '.' || d[j] == ')') && (d[j + 1] == ' ' || d[j + 1] == '\t');
}

/* ---- tables -------------------------------------------------------------- */

typedef struct {
    char** cells;           /* rows * cols, malloc'd strings ("" when missing) */
    int    rows, cols;
} LoGrid;

static void lo_grid_free(LoGrid* g)
{
    if (g->cells)
        for (int i = 0; i < g->rows * g->cols; ++i) free(g->cells[i]);
    free(g->cells);
}

/* Display width in characters (UTF-8 lead bytes), for alignment. */
static size_t lo_width(const char* s)
{
    size_t w = 0;
    for (; *s; ++s) if (((unsigned char)*s & 0xC0) != 0x80) w++;
    return w;
}

/* Render the grid as an aligned GFM table. */
static char* lo_grid_render(const LoGrid* g)
{
    size_t width[64] = {0};
    for (int c = 0; c < g->cols; ++c) {
        width[c] = 3;                                   /* "---" minimum */
        for (int r = 0; r < g->rows; ++r) {
            size_t w = lo_width(g->cells[r * g->cols + c]);
            if (w > width[c]) width[c] = w;
        }
    }
    size_t cap = 1;
    for (int r = 0; r < g->rows + 1; ++r)
        for (int c = 0; c < g->cols; ++c) {
            const char* cell = r == 0 ? g->cells[c] : r == 1 ? "" : g->cells[(r - 1) * g->cols + c];
            cap += strlen(cell) + width[c] + 4;
        }
    cap += (size_t)(g->rows + 1) * 3;
    char* out = malloc(cap);
    if (!out) return NULL;
    size_t n = 0;
    for (int r = 0; r <= g->rows; ++r) {          /* row 1 is the divider */
        for (int c = 0; c < g->cols; ++c) {
            out[n++] = '|'; out[n++] = ' ';
            if (r == 1) {
                memset(out + n, '-', width[c]); n += width[c];
            } else {
                const char* cell = g->cells[(r == 0 ? 0 : r - 1) * g->cols + c];
                size_t l = strlen(cell), w = lo_width(cell);
                memcpy(out + n, cell, l); n += l;
                memset(out + n, ' ', width[c] - w); n += width[c] - w;
            }
            out[n++] = ' ';
        }
        out[n++] = '|';
        out[n++] = '\n';
    }
    out[n] = 0;
    return out;
}

char* lineops_table_new(int cols, int rows)
{
    if (cols < 1) cols = 1;
    if (cols > 64) cols = 64;
    if (rows < 1) rows = 1;
    if (rows > 64) rows = 64;
    LoGrid g = { calloc((size_t)(rows + 1) * cols, sizeof(char*)), rows + 1, cols };
    if (!g.cells) return NULL;
    for (int i = 0; i < g.rows * g.cols; ++i) {
        char tmp[24] = "";
        if (i < cols) snprintf(tmp, sizeof tmp, "Column %d", i + 1);
        if (!(g.cells[i] = strdup(tmp))) { lo_grid_free(&g); return NULL; }
    }
    char* out = lo_grid_render(&g);
    lo_grid_free(&g);
    return out;
}

/* One cell, trimmed, with '|' escaped so it can't split the Markdown row. */
static char* lo_cell(const char* s, size_t n)
{
    while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
    char* out = malloc(n * 2 + 1);
    if (!out) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; ++i) {
        if (s[i] == '|') out[k++] = '\\';
        out[k++] = s[i];
    }
    out[k] = 0;
    return out;
}

char* lineops_table_from_text(const char* s, size_t n)
{
    /* The separator: tabs if the first line has any, else commas. */
    size_t first = 0;
    while (first < n && s[first] != '\n') first++;
    char sep = memchr(s, '\t', first) ? '\t' : memchr(s, ',', first) ? ',' : 0;
    if (!sep) return NULL;

    /* Pass 1 counts rows and columns, pass 2 fills the grid. */
    LoGrid g = { NULL, 0, 0 };
    for (int pass = 0; pass < 2; ++pass) {
        int r = 0;
        size_t i = 0;
        while (i < n) {
            size_t ls = i;
            int c = 0;
            /* skip blank lines */
            size_t e = ls;
            while (e < n && s[e] != '\n') e++;
            bool blank = true;
            for (size_t k = ls; k < e; ++k)
                if (s[k] != ' ' && s[k] != '\t' && s[k] != '\r') { blank = false; break; }
            if (blank) { i = e + 1; continue; }
            while (i <= n) {
                /* one field, quoted (CSV) or plain */
                char* cell = NULL;
                if (sep == ',' && i < n && s[i] == '"') {
                    size_t cap = 16, k = 0;
                    char* q = malloc(cap);
                    if (!q) { lo_grid_free(&g); return NULL; }
                    i++;
                    while (i < n) {
                        if (s[i] == '"') {
                            if (i + 1 < n && s[i + 1] == '"') { i++; }
                            else { i++; break; }
                        }
                        if (k + 2 >= cap) {
                            char* nq = realloc(q, cap *= 2);
                            if (!nq) { free(q); lo_grid_free(&g); return NULL; }
                            q = nq;
                        }
                        q[k++] = (s[i] == '\n' || s[i] == '\r') ? ' ' : s[i];
                        i++;
                    }
                    q[k] = 0;
                    while (i < n && s[i] != sep && s[i] != '\n') i++;
                    if (pass == 1) { cell = lo_cell(q, k); free(q); } else free(q);
                } else {
                    size_t fs = i;
                    while (i < n && s[i] != sep && s[i] != '\n') i++;
                    if (pass == 1) cell = lo_cell(s + fs, i - fs);
                }
                if (pass == 1) {
                    if (c < g.cols) {
                        free(g.cells[r * g.cols + c]);
                        g.cells[r * g.cols + c] = cell ? cell : strdup("");
                    } else {
                        free(cell);
                    }
                }
                c++;
                if (i < n && s[i] == sep) { i++; continue; }
                break;                                  /* end of line / text */
            }
            if (pass == 0 && c > g.cols) g.cols = c;
            r++;
            i++;                                        /* past the '\n' */
        }
        if (pass == 0) {
            g.rows = r;
            if (g.cols > 64) g.cols = 64;
            if (g.rows == 0 || g.cols == 0) return NULL;
            g.cells = calloc((size_t)g.rows * g.cols, sizeof(char*));
            if (!g.cells) return NULL;
            for (int k = 0; k < g.rows * g.cols; ++k) g.cells[k] = strdup("");
        }
    }
    /* A lone header row still gets one empty body row. */
    char* out;
    if (g.rows == 1) {
        LoGrid h = { calloc((size_t)2 * g.cols, sizeof(char*)), 2, g.cols };
        if (!h.cells) { lo_grid_free(&g); return NULL; }
        for (int c = 0; c < g.cols; ++c) { h.cells[c] = strdup(g.cells[c]); h.cells[g.cols + c] = strdup(""); }
        out = lo_grid_render(&h);
        lo_grid_free(&h);
    } else {
        out = lo_grid_render(&g);
    }
    lo_grid_free(&g);
    return out;
}

bool lineops_selection_multiline(const Buffer* b)
{
    if (!buffer_has_selection(b)) return false;
    size_t lo, hi;
    buffer_get_selection(b, &lo, &hi);
    if (hi > lo && b->data[hi - 1] == '\n') hi--;
    return memchr(b->data + lo, '\n', hi - lo) != NULL;
}
