/* Unit tests for lineops.c (and the undo groups it relies on in buffer.c). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buffer.h"
#include "lineops.h"

static Buffer B;

static void set(const char* s, size_t cursor)
{
    buffer_free(&B);
    buffer_init(&B);
    buffer_set_text(&B, s, strlen(s));
    buffer_set_cursor(&B, cursor, false);
}

static void sel(size_t anchor, size_t cursor)
{
    buffer_set_cursor(&B, anchor, false);
    buffer_set_cursor(&B, cursor, true);
}

static int eq(const char* want)
{
    if (B.len == strlen(want) && memcmp(B.data, want, B.len) == 0) return 1;
    fprintf(stderr, "got  [%.*s]\nwant [%s]\n", (int)B.len, B.data, want);
    return 0;
}

static void test_move(void)
{
    set("a\nb\nc", 2);                       /* caret on "b" */
    assert(lineops_move(&B, -1));
    assert(eq("b\na\nc") && B.cursor == 0);
    assert(!lineops_move(&B, -1));           /* already on top */
    assert(lineops_move(&B, +1) && lineops_move(&B, +1));
    assert(eq("a\nc\nb") && B.cursor == 4);
    assert(!lineops_move(&B, +1));           /* last line */

    /* One undo puts a moved line back. */
    buffer_undo(&B);
    assert(eq("a\nb\nc"));
    buffer_redo(&B);
    assert(eq("a\nc\nb"));

    /* A selection over two lines moves both and stays selected. */
    set("1\n2\n3\n4", 0);
    sel(2, 5);                               /* "2\n3" */
    assert(lineops_move(&B, +1));
    assert(eq("1\n4\n2\n3"));
    size_t lo, hi;
    buffer_get_selection(&B, &lo, &hi);
    assert(lo == 4 && hi == 7);

    /* CRLF: each position keeps its line ending, even the unterminated last
     * line moving up. */
    set("a\r\nb\r\nc", 6);
    assert(lineops_move(&B, -1));
    assert(eq("a\r\nc\r\nb"));
}

static void test_duplicate(void)
{
    set("x\ny", 1);
    assert(lineops_duplicate(&B, +1));
    assert(eq("x\nx\ny") && B.cursor == 3);
    set("x\ny", 0);
    assert(lineops_duplicate(&B, -1));
    assert(eq("x\nx\ny") && B.cursor == 0);
    buffer_undo(&B);
    assert(eq("x\ny"));
}

static void test_indent(void)
{
    set("- a\n- b", 2);
    assert(lineops_indent(&B, "    "));
    assert(eq("    - a\n- b") && B.cursor == 6);
    assert(lineops_outdent(&B));
    assert(eq("- a\n- b") && B.cursor == 2);
    assert(!lineops_outdent(&B));

    /* Several lines: blank ones are left alone, one undo step. */
    set("a\n\nb", 0);
    sel(0, 4);
    assert(lineops_indent(&B, "  "));
    assert(eq("  a\n\n  b"));
    buffer_undo(&B);
    assert(eq("a\n\nb"));

    set("\tx\n  y", 0);
    sel(0, 6);
    assert(lineops_outdent(&B));
    assert(eq("x\ny"));
}

static void test_wrap(void)
{
    size_t lo, hi;
    set("say hi now", 4);
    sel(4, 6);
    lineops_toggle_wrap(&B, "**");
    assert(eq("say **hi** now"));
    buffer_get_selection(&B, &lo, &hi);
    assert(lo == 6 && hi == 8);              /* still the word */
    lineops_toggle_wrap(&B, "**");           /* again: removed */
    assert(eq("say hi now"));

    /* Italic inside bold is not mistaken for italic already applied. */
    set("**hi**", 2);
    sel(2, 4);
    lineops_toggle_wrap(&B, "*");
    assert(eq("***hi***"));
    lineops_toggle_wrap(&B, "*");
    assert(eq("**hi**"));

    /* A selection that includes the markers unwraps them. */
    set("`code`", 0);
    sel(0, 6);
    lineops_toggle_wrap(&B, "`");
    assert(eq("code"));

    /* No selection: a pair with the caret inside; pressing again removes it. */
    set("ab", 1);
    lineops_toggle_wrap(&B, "*");
    assert(eq("a**b") && B.cursor == 2);
    lineops_toggle_wrap(&B, "*");
    assert(eq("ab") && B.cursor == 1);
    buffer_undo(&B);
    assert(eq("a**b"));
}

static void test_link(void)
{
    set("see docs", 4);
    sel(4, 8);
    lineops_link(&B, "https://x.io");
    assert(eq("see [docs](https://x.io)") && B.cursor == B.len);
    buffer_undo(&B);
    assert(eq("see docs"));

    set("see docs", 4);
    sel(4, 8);
    lineops_link(&B, NULL);
    assert(eq("see [docs]()") && B.cursor == 11);

    set("", 0);
    lineops_link(&B, NULL);
    assert(eq("[]()") && B.cursor == 1);

    assert(lineops_is_url("https://example.com/a?b=c"));
    assert(lineops_is_url("http://x"));
    assert(!lineops_is_url("https://"));
    assert(!lineops_is_url("https://a b"));
    assert(!lineops_is_url("ftp://x"));
    assert(!lineops_is_url("see https://x"));
}

static void test_queries(void)
{
    set("- a\n  * b\n3. c\n4) d\n-x\ntext\n12.x", 0);
    assert(lineops_is_list_line(&B, 0));
    assert(lineops_is_list_line(&B, 5));
    assert(lineops_is_list_line(&B, 11));
    assert(lineops_is_list_line(&B, 16));
    assert(!lineops_is_list_line(&B, 21));   /* "-x" */
    assert(!lineops_is_list_line(&B, 24));   /* "text" */
    assert(!lineops_is_list_line(&B, 29));   /* "12.x" */

    set("ab\ncd", 0);
    sel(0, 2);
    assert(!lineops_selection_multiline(&B));
    sel(0, 3);                               /* "ab\n": still one line */
    assert(!lineops_selection_multiline(&B));
    sel(0, 4);
    assert(lineops_selection_multiline(&B));
}

static void test_tables(void)
{
    char* t = lineops_table_new(2, 1);
    assert(strcmp(t,
        "| Column 1 | Column 2 |\n"
        "| -------- | -------- |\n"
        "|          |          |\n") == 0);
    free(t);

    /* A spreadsheet paste: tabs, a ragged row, CRLF. */
    const char* tsv = "Name\tQty\r\nApple\t3\r\nPear\r\n";
    t = lineops_table_from_text(tsv, strlen(tsv));
    assert(t && strcmp(t,
        "| Name  | Qty |\n"
        "| ----- | --- |\n"
        "| Apple | 3   |\n"
        "| Pear  |     |\n") == 0);
    free(t);

    /* CSV with quotes, an escaped quote, a pipe, and a non-ASCII name. */
    const char* csv = "city,note\n\"Paris, FR\",\"say \"\"hi\"\"\"\nİzmir,a|b\n";
    t = lineops_table_from_text(csv, strlen(csv));
    assert(t && strcmp(t,
        "| city      | note     |\n"
        "| --------- | -------- |\n"
        "| Paris, FR | say \"hi\" |\n"
        "| İzmir     | a\\|b     |\n") == 0);
    free(t);

    assert(lineops_table_from_text("just words\nhere", 15) == NULL);
}

static void is(const char* want, size_t cursor)
{
    assert(B.len == strlen(want) && memcmp(B.data, want, B.len) == 0);
    assert(B.cursor == cursor);
}

/* Ctrl+Backspace / Ctrl+Delete. */
static void test_word_delete(void)
{
    set("one two  three", 14);
    buffer_delete_word_left(&B);  is("one two  ", 9);
    buffer_delete_word_left(&B);  is("one ", 4);
    buffer_undo(&B);              is("one two  ", 9);   /* a step each */
    buffer_undo(&B);              is("one two  three", 14);
    buffer_redo(&B);              is("one two  ", 9);

    set("one two  three", 3);
    buffer_delete_word_right(&B); is("one  three", 3);
    buffer_undo(&B);              is("one two  three", 3);

    set("a \xc5\x9f" "eker", 8);      /* UTF-8 letters belong to the word */
    buffer_delete_word_left(&B);  is("a ", 2);

    set("ab\ncd", 3);             /* a newline is its own stop */
    buffer_delete_word_left(&B);  is("abcd", 2);
    set("ab\ncd", 2);
    buffer_delete_word_right(&B); is("abcd", 2);

    set("ab", 0);
    buffer_delete_word_left(&B);  is("ab", 0);
    set("ab", 2);
    buffer_delete_word_right(&B); is("ab", 2);

    set("one two", 0);            /* a selection goes instead of a word */
    sel(1, 5);
    buffer_delete_word_left(&B);  is("owo", 1);

    set("ab\ncd ef", 6);
    buffer_delete_line_start(&B); is("ab\nef", 3);
    buffer_undo(&B);              is("ab\ncd ef", 6);
}

static void test_line_commands(void)
{
    set("one\ntwo\nthree", 5);
    assert(lineops_delete(&B));   is("one\nthree", 5);   /* column kept */
    buffer_undo(&B);              assert(B.len == 13);   /* one step */
    set("one\ntwo", 6);
    assert(lineops_delete(&B));   is("one", 2);
    set("a\r\nb", 3);
    assert(lineops_delete(&B));   is("a", 0);
    set("abc\n\xc5\x9f", 1);      /* never lands inside a character */
    assert(lineops_delete(&B));   is("\xc5\x9f", 0);
    set("a\nb\nc", 0); sel(0, 3);
    assert(lineops_delete(&B));   is("c", 1);
    set("", 0);
    assert(!lineops_delete(&B));

    size_t lo, hi;
    set("one\ntwo\nthree", 5);
    lineops_select_line(&B); buffer_get_selection(&B, &lo, &hi);
    assert(lo == 4 && hi == 8);
    lineops_select_line(&B); buffer_get_selection(&B, &lo, &hi);
    assert(lo == 4 && hi == 13);
    lineops_select_line(&B); buffer_get_selection(&B, &lo, &hi);
    assert(lo == 4 && hi == 13);

    set("  one\ntwo", 3);
    lineops_insert_line(&B, +1);  is("  one\n  \ntwo", 8);
    buffer_undo(&B);              assert(B.len == 9);
    buffer_set_cursor(&B, 3, false);
    lineops_insert_line(&B, -1);  is("  \n  one\ntwo", 2);
    set("a\r\nb", 0);
    lineops_insert_line(&B, +1);  is("a\r\n\r\nb", 3);
    set("", 0);
    lineops_insert_line(&B, +1);  is("\n", 1);

    set("one  \n  two\nthree", 1);
    assert(lineops_join(&B));     is("one two\nthree", 3);
    set("a\r\nb\r\nc\r\nd", 0); sel(0, 7);
    assert(lineops_join(&B));     is("a b c\r\nd", 3);
    buffer_undo(&B);              assert(B.len == 10);   /* one step */
    set("a\n\nb", 0);
    assert(lineops_join(&B));     is("a\nb", 1);
    set("only", 2);
    assert(!lineops_join(&B));    is("only", 2);

    set("ab cd\r\nef", 2);
    buffer_delete_line_end(&B);   is("ab\r\nef", 2);
    buffer_delete_line_end(&B);   is("ab\r\nef", 2);
}

int main(void)
{
    buffer_init(&B);
    test_move();
    test_duplicate();
    test_indent();
    test_wrap();
    test_link();
    test_queries();
    test_tables();
    test_word_delete();
    test_line_commands();
    buffer_free(&B);
    printf("lineops: all tests passed\n");
    return 0;
}
