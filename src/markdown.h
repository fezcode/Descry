#ifndef DESCRY_MARKDOWN_H
#define DESCRY_MARKDOWN_H

#include <stddef.h>

/* v0.6: parse markdown -> per-line metadata + per-byte inline style flags.
 *
 * data[i]  — the i-th UTF-8 byte of the rendered text
 * style[i] — bitmask of inline styles active on byte i
 *
 * style[] is parallel to data[]; multi-byte UTF-8 sequences carry the same
 * style on every byte (we set them in the same cb_text call). */

typedef enum {
    LINE_NORMAL,
    LINE_H1, LINE_H2, LINE_H3, LINE_H4, LINE_H5, LINE_H6,
    LINE_CODE,
    LINE_QUOTE,
    LINE_LIST,
    LINE_LIST_TASK_OPEN,    /* `- [ ] ...` */
    LINE_LIST_TASK_DONE,    /* `- [x] ...` */
    LINE_BLANK,
    LINE_IMAGE,    /* data[start..start+len) holds the src/path string;
                    * a leading MD_EMBED_MARK means an ![[embed]] name */
    /* Table rows. Cells inside data[start..start+len) are tab-separated.
     * align[i] is 'l' / 'c' / 'r' for columns 0..7. The renderer detects
     * consecutive TABLE_HEAD/ROW lines as a single table and computes
     * column widths from the max content width seen. */
    LINE_TABLE_HEAD,
    LINE_TABLE_ROW,
    /* ```mermaid fenced block. Each source line is one LINE_MERMAID; the
     * renderer gathers a consecutive run, rebuilds the source, and draws it
     * as a diagram instead of code text. */
    LINE_MERMAID,
    /* `---` / `***` thematic break: no text, rendered as a rule. */
    LINE_HR,
} LineKind;

typedef enum {
    STYLE_BOLD   = 1 << 0,
    STYLE_ITALIC = 1 << 1,
    STYLE_CODE   = 1 << 2,
    STYLE_STRIKE = 1 << 3,
    STYLE_LINK   = 1 << 4,
    STYLE_MATH   = 1 << 5,   /* inline/display `$…$` LaTeX-math span */
    STYLE_TAG    = 1 << 6,   /* `#tag` span */
    STYLE_HIGHLIGHT = 1 << 7,/* `==highlight==` span (markers hidden) */
    STYLE_KBD    = 1 << 8,   /* <kbd>key</kbd> */
    STYLE_SUP    = 1 << 9,   /* <sup>, a footnote reference */
    STYLE_SUB    = 1 << 10,  /* <sub> */
    STYLE_UNDER  = 1 << 11,  /* <u> / <ins> */
} StyleFlags;

/* The STYLE_* flags of one rendered byte. In a code block the top four
 * bits hold the byte's syntax-highlight class (codehl.h HL_*) instead. */
typedef unsigned short MdStyle;
#define STYLE_HL_SHIFT 12
#define STYLE_HL_MASK  0xF000u
#define MD_STYLE_HL(st) (((st) & STYLE_HL_MASK) >> STYLE_HL_SHIFT)

/* Obsidian callout kinds, `> [!note] Title`. Aliases fold onto these
 * (summary/tldr -> ABSTRACT, hint/important -> TIP, ...); an unknown kind
 * shows as NOTE. 0 means "not a callout". */
typedef enum {
    CALLOUT_NONE = 0,
    CALLOUT_NOTE, CALLOUT_ABSTRACT, CALLOUT_INFO, CALLOUT_TODO, CALLOUT_TIP,
    CALLOUT_SUCCESS, CALLOUT_QUESTION, CALLOUT_WARNING, CALLOUT_FAILURE,
    CALLOUT_DANGER, CALLOUT_BUG, CALLOUT_EXAMPLE, CALLOUT_QUOTE,
    CALLOUT_KIND_COUNT
} CalloutKind;

typedef struct {
    LineKind kind;
    int      indent;
    size_t   start;
    size_t   len;
    /* For LINE_LIST_TASK_OPEN/DONE: byte offset in the SOURCE (the buffer
     * that was passed to md_doc_parse) of the char between the brackets,
     * i.e. the ' ' or 'x' that the click handler must toggle. 0 otherwise. */
    size_t   task_mark_off;
    /* Cached pixel height after the renderer measured this line. -1 means
     * "not yet computed". Lets render_preview skip off-screen lines without
     * paying the per-line layout cost on every frame. The renderer is also
     * responsible for invalidating this when wrap width or fonts change. */
    int      cached_h;
    /* Horizontal scroll offset (px) for a wide table that overflows the
     * preview width. Only meaningful on the FIRST line of a table run; starts
     * at 0 and resets on every re-parse (designated-initializer zero-fill). */
    int      h_scroll;
    /* First line of an ordered-list item: its number (as written, `3.`),
     * and the delimiter '.' or ')'. 0 for bullets and continuation lines. */
    int      list_num;
    char     list_delim;
    /* Callout membership: every line of a `> [!kind]` block carries its
     * CalloutKind. The title row has callout_head set (its text is the
     * title, or the kind's name when none was written); the body rows are
     * re-kinded LINE_NORMAL / LINE_LIST etc. so they read as body text.
     * callout_fold is '+' / '-' when the marker carried one, else 0. */
    unsigned char callout;
    unsigned char callout_head;
    char          callout_fold;
    /* Blockquote nesting depth: 0 outside a quote, 2 for `> > text`. Every
     * kind of line carries it (a heading or list inside a quote too), so
     * the renderer draws one bar per level. */
    unsigned char quote;
    /* LINE_CODE: the fence's language (codehl_lang), 0 for none. Its
     * bytes' token classes sit in the STYLE_HL bits of style[]. */
    unsigned char code_lang;
    /* The line is one `$$...$$` formula and nothing else: drawn as a
     * centred display block. */
    unsigned char math_block;
} MdLine;

/* `[[note-name]]` Obsidian-style wiki link found in the text. The full byte
 * range (including the brackets) gets STYLE_LINK applied; this struct lets
 * a click handler resolve a byte position back to the link's target name. */
typedef struct {
    size_t start;       /* byte offset of the first '['                  */
    size_t end;         /* byte offset just past the second ']'          */
    size_t name_start;  /* start of the inner name (after `[[`)          */
    size_t name_len;    /* length of inner name                          */
    /* The link's target as written, `note` or `note#Heading` (the `|alias`
     * part dropped), heap-allocated. The rendered text shows only the alias
     * (or the target) without the brackets, so resolve through this rather
     * than through name_start/name_len, which now cover the display text. */
    char*  target;
} MdWiki;

/* Longest tag name (bytes) a `#tag` span may carry. */
#define MD_TAG_MAX_NAME 63

/* `#tag` relation. The sibling of MdWiki: where `[[…]]` points at one file,
 * `#…` names a subject any number of notes can share. There is no closing
 * sigil — the name runs to the first byte that can't be part of it. The
 * whole span (the `#` included) gets STYLE_LINK | STYLE_TAG; this struct
 * lets a click handler resolve a byte position back to the tag name. */
typedef struct {
    size_t start;       /* byte offset of the '#'                        */
    size_t end;         /* byte offset just past the last name byte      */
    size_t name_start;  /* start of the name (after the '#')             */
    size_t name_len;    /* length of the name                            */
} MdTag;

/* `[text](url)` inline link. `start`..`end` are the rendered-text byte
 * range that received STYLE_LINK; `href` is a heap-allocated copy of the
 * URL. A Ctrl+click hit-test resolves a clicked byte to this struct to
 * open the URL externally. */
typedef struct {
    size_t start;
    size_t end;
    char*  href;
} MdLink;

/* One math span: data[start, end) shows its TeX; `display` for `$$...$$`. */
typedef struct {
    size_t start, end;
    char*  tex;
    int    display;
} MdMath;

/* src_map[i] is the SOURCE byte offset that produced rendered byte data[i]
 * (relative to the buffer passed to md_doc_parse), or MD_SRC_NONE for bytes
 * with no source origin (synthesized separators, entity-decoded text, etc.).
 * Lets the preview map a source-coordinate decoration onto rendered glyphs. */
#define MD_SRC_NONE ((size_t)-1)

typedef struct {
    char*          data;
    MdStyle*       style;        /* parallel to data, one per byte */
    size_t*        src_map;      /* parallel to data; source offset per byte */
    size_t         len, cap;
    MdLine*        lines;
    size_t         line_count, line_cap;
    MdWiki*        wikis;
    size_t         wiki_count, wiki_cap;
    MdTag*         tags;
    size_t         tag_count, tag_cap;
    MdLink*        links;
    size_t         link_count, link_cap;
    /* `$...$` / `$$...$$` spans: their bytes in data hold the TeX source
     * (STYLE_MATH); the renderer lays each out from `tex`. */
    MdMath*        maths;
    size_t         math_count, math_cap;
    /* Footnotes: index + 1 of the line where the footnotes section starts
     * (its rule), 0 when the note has none. A footnote mark is a link to
     * "#fn-N"; footnote N is the line from here on with list_num == N. */
    size_t         footnotes_line;
} MdDoc;

int  md_doc_parse(const char* src, size_t src_len, MdDoc* out);

/* First byte of a LINE_IMAGE src that came from an Obsidian `![[name]]`
 * embed: the rest is a file name to look up in the vault, not a path. */
#define MD_EMBED_MARK "\x01"

/* 1 if name[0..n) ends in an image extension (.png .jpg .svg ...). */
int  md_has_image_ext(const char* name, size_t n);
void md_doc_free (MdDoc* d);

#endif
