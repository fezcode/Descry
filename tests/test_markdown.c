/* Parser tests for the `#tag` relation spans (markdown.c tags_post).
 *
 * Tags are the loose end of the two relation sigils: `[[` is rare enough in
 * prose that an unpaired one is harmless, but `#` is not — it opens every
 * heading and shows up in `C#`, `issue #12` and colour literals — so the
 * rules that keep it from lighting up ordinary text are what's worth
 * pinning down here. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "markdown.h"

/* Parse `src` and return the doc; caller md_doc_free()s it. */
static MdDoc parse(const char* src)
{
    MdDoc d;
    int rc = md_doc_parse(src, strlen(src), &d);
    assert(rc == 0);
    return d;
}

/* The rendered-text slice a tag covers, as a NUL-terminated string. */
static void tag_name(const MdDoc* d, size_t i, char* out, size_t cap)
{
    size_t n = d->tags[i].name_len;
    if (n >= cap) n = cap - 1;
    memcpy(out, d->data + d->tags[i].name_start, n);
    out[n] = 0;
}

static void test_basic(void)
{
    MdDoc d = parse("Filed under #graph-theory here.\n");
    assert(d.tag_count == 1);
    char nm[80]; tag_name(&d, 0, nm, sizeof nm);
    assert(strcmp(nm, "graph-theory") == 0);
    /* Every byte of the span, the `#` included, is a link AND a tag. */
    for (size_t b = d.tags[0].start; b < d.tags[0].end; ++b) {
        assert(d.style[b] & STYLE_LINK);
        assert(d.style[b] & STYLE_TAG);
    }
    /* The text on either side is neither. */
    assert(!(d.style[0] & STYLE_TAG));
    assert(!(d.style[d.len - 1] & STYLE_TAG));
    md_doc_free(&d);
}

static void test_two_on_one_line(void)
{
    MdDoc d = parse("Two: #alpha and #beta.\n");
    assert(d.tag_count == 2);
    char a[40], b[40];
    tag_name(&d, 0, a, sizeof a);
    tag_name(&d, 1, b, sizeof b);
    assert(strcmp(a, "alpha") == 0);
    assert(strcmp(b, "beta") == 0);
    md_doc_free(&d);
}

/* Nested paths are one tag, not a tag plus a stray slash. */
static void test_nested_path(void)
{
    MdDoc d = parse("Filed under #math/algebra today.\n");
    assert(d.tag_count == 1);
    char nm[40]; tag_name(&d, 0, nm, sizeof nm);
    assert(strcmp(nm, "math/algebra") == 0);
    md_doc_free(&d);
}

/* A `#` needs whitespace or an opening bracket in front of it. */
static void test_boundary_rule(void)
{
    MdDoc d = parse("I write C# and Java.\n");
    assert(d.tag_count == 0);
    md_doc_free(&d);

    d = parse("See (#bracketed) and [#square].\n");
    assert(d.tag_count == 2);
    md_doc_free(&d);
}

/* A `#` with nothing a name can hold after it is just a `#`. */
static void test_empty_name(void)
{
    MdDoc d = parse("A bare # on its own.\n");
    assert(d.tag_count == 0);
    md_doc_free(&d);

    d = parse("Punctuation #! stops it.\n");
    assert(d.tag_count == 0);
    md_doc_free(&d);
}

/* Heading markers are consumed by the block parser, so `## Title` arrives
 * here as the text "Title" and can never read as a tag. */
static void test_headings_are_not_tags(void)
{
    MdDoc d = parse("# Title\n\n## Subtitle\n");
    assert(d.tag_count == 0);
    md_doc_free(&d);
}

/* Paragraph boundaries leave no separator byte in `data`, so a buffer-wide
 * scan could run the last word of one paragraph into the next. */
static void test_paragraphs_stay_separate(void)
{
    MdDoc d = parse("Ends with a #tag\n\nplain follows.\n");
    assert(d.tag_count == 1);
    char nm[40]; tag_name(&d, 0, nm, sizeof nm);
    assert(strcmp(nm, "tag") == 0);
    md_doc_free(&d);
}

static void test_name_length_cap(void)
{
    char src[256];
    int o = snprintf(src, sizeof src, "x #");
    for (int i = 0; i < MD_TAG_MAX_NAME + 1; ++i) src[o++] = 'a';
    o += snprintf(src + o, sizeof src - o, " y\n");
    (void)o;
    MdDoc d = parse(src);
    assert(d.tag_count == 0);
    md_doc_free(&d);

    o = snprintf(src, sizeof src, "x #");
    for (int i = 0; i < MD_TAG_MAX_NAME; ++i) src[o++] = 'a';
    o += snprintf(src + o, sizeof src - o, " y\n");
    d = parse(src);
    assert(d.tag_count == 1);
    assert(d.tags[0].name_len == MD_TAG_MAX_NAME);
    md_doc_free(&d);
}

static void test_wiki_links_still_parse(void)
{
    MdDoc d = parse("Mixed: [[wikis]] plus #markdown.\n");
    assert(d.wiki_count == 1);
    assert(d.tag_count == 1);
    md_doc_free(&d);
}

/* Collect the src strings of every LINE_IMAGE, '|'-joined. */
static void images_of(const MdDoc* d, char* out, size_t cap)
{
    out[0] = 0;
    size_t o = 0;
    for (size_t i = 0; i < d->line_count; ++i) {
        const MdLine* l = &d->lines[i];
        if (l->kind != LINE_IMAGE) continue;
        int w = snprintf(out + o, cap - o, "%s%.*s", o ? "|" : "", (int)l->len, d->data + l->start);
        if (w < 0 || (size_t)w >= cap - o) break;
        o += (size_t)w;
    }
}

static void test_image_embeds(void)
{
    char got[512];
    MdDoc d = parse("Before ![[pic.png]] after.\n");
    images_of(&d, got, sizeof got);
    assert(strcmp(got, MD_EMBED_MARK "pic.png") == 0);
    assert(d.wiki_count == 0);                 /* not left behind as a wiki link */
    md_doc_free(&d);

    /* sub path, size alias, spaces */
    d = parse("![[shots/My Pic.JPG|300]]\n");
    images_of(&d, got, sizeof got);
    assert(strcmp(got, MD_EMBED_MARK "shots/My Pic.JPG") == 0);
    md_doc_free(&d);

    /* two on a line, and a regular ![](...) alongside */
    d = parse("![[a.png]] and ![[b.svg]] and ![](c.png)\n");
    images_of(&d, got, sizeof got);
    assert(strcmp(got, MD_EMBED_MARK "a.png|" MD_EMBED_MARK "b.svg|c.png") == 0);
    md_doc_free(&d);

    /* a note embed is not an image; code is never touched */
    d = parse("![[Some Note]] and `![[x.png]]`\n\n```\n![[y.png]]\n```\n");
    images_of(&d, got, sizeof got);
    assert(got[0] == 0);
    md_doc_free(&d);

    /* unterminated, or broken across lines: plain text */
    d = parse("![[pic.png\n]]\n");
    images_of(&d, got, sizeof got);
    assert(got[0] == 0);
    md_doc_free(&d);

    /* A plain link to a local picture also shows the picture; the link
     * itself is kept. Web links and non-images stay links only. */
    d = parse("4. Issue.\n[The issue #1](./images/ss-2.png)\n");
    images_of(&d, got, sizeof got);
    assert(strcmp(got, "./images/ss-2.png") == 0);
    assert(d.link_count == 1);
    md_doc_free(&d);
    /* An image ending a list item leaves no empty bullet behind. */
    d = parse("- one [pic](a.png)\n- two\n");
    {
        int items = 0, empty_items = 0;
        for (size_t i = 0; i < d.line_count; ++i)
            if (d.lines[i].kind == LINE_LIST) { items++; if (d.lines[i].len == 0) empty_items++; }
        assert(items == 2 && empty_items == 0);
    }
    md_doc_free(&d);
    d = parse("[a](https://example.com/x.png) [b](notes/x.md) [c](C:/v/p.JPG?x=1)\n");
    images_of(&d, got, sizeof got);
    assert(strcmp(got, "C:/v/p.JPG?x=1") == 0);
    md_doc_free(&d);

    /* Ordered lists keep their numbers (as written: 1, 2, 4, 5 stays a run
     * from the start number, as Markdown defines it), bullets get none. */
    d = parse("1. a\n2. b\n\n- x\n\n3) c\n4) d\n");
    {
        int nums[8], n = 0; char delims[8];
        for (size_t i = 0; i < d.line_count && n < 8; ++i)
            if (d.lines[i].kind == LINE_LIST) { delims[n] = d.lines[i].list_delim; nums[n++] = d.lines[i].list_num; }
        assert(n == 5);
        assert(nums[0] == 1 && nums[1] == 2 && delims[0] == '.');
        assert(nums[2] == 0);                       /* the bullet */
        assert(nums[3] == 3 && nums[4] == 4 && delims[3] == ')');
    }
    md_doc_free(&d);

    /* A list item with a nested list keeps its own text (it used to vanish,
     * leaving only the children), at its own depth and number. */
    d = parse("1. parent item\n    - child a\n    - child b\n2. next\n");
    {
        const char* want[] = { "parent item", "child a", "child b", "next" };
        int depth[] = { 1, 2, 2, 1 }, num[] = { 1, 0, 0, 2 };
        int k = 0;
        for (size_t i = 0; i < d.line_count; ++i) {
            if (d.lines[i].kind != LINE_LIST) continue;
            assert(k < 4);
            assert(d.lines[i].len == strlen(want[k]) &&
                   memcmp(d.data + d.lines[i].start, want[k], d.lines[i].len) == 0);
            assert(d.lines[i].indent == depth[k] && d.lines[i].list_num == num[k]);
            k++;
        }
        assert(k == 4);
    }
    md_doc_free(&d);
    /* Same for a code fence inside an item. */
    d = parse("- run this:\n\n  ```\n  make\n  ```\n");
    {
        int found_item = 0, found_code = 0;
        for (size_t i = 0; i < d.line_count; ++i) {
            const MdLine* l = &d.lines[i];
            if (l->kind == LINE_LIST && l->len == 9 && memcmp(d.data + l->start, "run this:", 9) == 0) found_item = 1;
            if (l->kind == LINE_CODE && l->len == 4 && memcmp(d.data + l->start, "make", 4) == 0) found_code = 1;
        }
        assert(found_item && found_code);
    }
    md_doc_free(&d);

    assert(md_has_image_ext("x.PNG", 5) && md_has_image_ext("a.jpeg", 6));
    assert(!md_has_image_ext("png", 3) && !md_has_image_ext("note.md", 7));
}

/* Rendered text of line i, NUL-terminated. */
static void line_text(const MdDoc* d, size_t i, char* out, size_t cap)
{
    size_t n = d->lines[i].len;
    if (n >= cap) n = cap - 1;
    memcpy(out, d->data + d->lines[i].start, n);
    out[n] = 0;
}

static void test_wiki_display(void)
{
    MdDoc d = parse("See [[Some Note|the alias]] and [[Other]] and [[#Head]] "
                    "and [[N#Sub]].\n");
    char t[200]; line_text(&d, 0, t, sizeof t);
    assert(strcmp(t, "See the alias and Other and Head and N#Sub.") == 0);
    assert(d.wiki_count == 4);
    assert(strcmp(d.wikis[0].target, "Some Note") == 0);
    assert(strcmp(d.wikis[1].target, "Other") == 0);
    assert(strcmp(d.wikis[2].target, "#Head") == 0);
    assert(strcmp(d.wikis[3].target, "N#Sub") == 0);
    /* The recorded range covers exactly the shown text, all link-styled. */
    assert(memcmp(d.data + d.wikis[0].start, "the alias", 9) == 0);
    assert(d.wikis[0].end - d.wikis[0].start == 9);
    for (size_t b = d.wikis[0].start; b < d.wikis[0].end; ++b)
        assert(d.style[b] & STYLE_LINK);
    md_doc_free(&d);

    /* Inline code keeps its brackets. */
    d = parse("Code `[[x]]` stays.\n");
    line_text(&d, 0, t, sizeof t);
    assert(strcmp(t, "Code [[x]] stays.") == 0);
    assert(d.wiki_count == 0);
    md_doc_free(&d);
}

static void test_highlight(void)
{
    MdDoc d = parse("A ==marked bit== here, a == b, and `==code==`.\n");
    char t[200]; line_text(&d, 0, t, sizeof t);
    assert(strcmp(t, "A marked bit here, a == b, and ==code==.") == 0);
    const char* m = strstr(d.data, "marked bit");
    for (size_t k = 0; k < 10; ++k)
        assert(d.style[(m - d.data) + k] & STYLE_HIGHLIGHT);
    assert(!(d.style[(m - d.data) + 10] & STYLE_HIGHLIGHT));
    md_doc_free(&d);
}

static void test_comments(void)
{
    MdDoc d = parse("Keep %%drop this%% me.\n\n%%\nwhole hidden\nparagraph\n%%\n\nAfter #tag\n");
    char t[200]; line_text(&d, 0, t, sizeof t);
    assert(strcmp(t, "Keep  me.") == 0);
    size_t texts = 0;
    for (size_t i = 0; i < d.line_count; ++i) {
        if (d.lines[i].kind == LINE_BLANK) continue;
        line_text(&d, i, t, sizeof t);
        assert(!strstr(t, "hidden"));
        texts++;
    }
    assert(texts == 2);
    assert(d.tag_count == 1);              /* tags after the cut still resolve */
    md_doc_free(&d);

    d = parse("Lone 50%% literal.\n");
    line_text(&d, 0, t, sizeof t);
    assert(strcmp(t, "Lone 50%% literal.") == 0);
    md_doc_free(&d);
}

static void test_callouts(void)
{
    MdDoc d = parse("> [!warning]- Be careful\n> Body text here.\n> - item\n\n"
                    "> [!tip]\n> Just body.\n\n> plain quote\n");
    char t[200];
    size_t i = 0;
    assert(d.lines[i].callout == CALLOUT_WARNING && d.lines[i].callout_head);
    assert(d.lines[i].callout_fold == '-');
    line_text(&d, i, t, sizeof t); assert(strcmp(t, "Be careful") == 0);
    i++;
    assert(d.lines[i].callout == CALLOUT_WARNING && !d.lines[i].callout_head);
    assert(d.lines[i].kind == LINE_NORMAL);
    line_text(&d, i, t, sizeof t); assert(strcmp(t, "Body text here.") == 0);
    i++;
    assert(d.lines[i].callout == CALLOUT_WARNING);
    line_text(&d, i, t, sizeof t); assert(strcmp(t, "item") == 0);
    i++;
    assert(d.lines[i].kind == LINE_BLANK && d.lines[i].callout == 0);
    i++;
    assert(d.lines[i].callout == CALLOUT_TIP && d.lines[i].callout_head);
    line_text(&d, i, t, sizeof t); assert(strcmp(t, "Tip") == 0);
    i++;
    line_text(&d, i, t, sizeof t); assert(strcmp(t, "Just body.") == 0);
    i++;
    assert(d.lines[i].kind == LINE_BLANK);
    i++;
    assert(d.lines[i].kind == LINE_QUOTE && d.lines[i].callout == 0);
    md_doc_free(&d);
}

int main(void)
{
    test_image_embeds();
    test_basic();
    test_two_on_one_line();
    test_nested_path();
    test_boundary_rule();
    test_empty_name();
    test_headings_are_not_tags();
    test_paragraphs_stay_separate();
    test_name_length_cap();
    test_wiki_links_still_parse();
    test_wiki_display();
    test_highlight();
    test_comments();
    test_callouts();
    printf("test_markdown: all passed\n");
    return 0;
}
