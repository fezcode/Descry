/* lineops.c -- line and selection rewrites for the editor. See lineops.h. */
#include "lineops.h"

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

bool lineops_selection_multiline(const Buffer* b)
{
    if (!buffer_has_selection(b)) return false;
    size_t lo, hi;
    buffer_get_selection(b, &lo, &hi);
    if (hi > lo && b->data[hi - 1] == '\n') hi--;
    return memchr(b->data + lo, '\n', hi - lo) != NULL;
}
