#ifndef DESCRY_LINEOPS_H
#define DESCRY_LINEOPS_H

/* Editor commands that rewrite whole lines or wrap the selection: move and
 * duplicate lines, indent and outdent, toggle Markdown emphasis, insert a
 * link. Each works on a Buffer only (no UI), is a single undo step, and keeps
 * the caret and selection on the same text. CRLF files keep their line
 * endings. */

#include <stdbool.h>
#include "buffer.h"

/* Move the lines touched by the caret or selection up (dir < 0) or down
 * (dir > 0) past their neighbour. False at the top / bottom. */
bool lineops_move(Buffer* b, int dir);

/* Copy the touched lines below (dir > 0, the caret follows the copy) or
 * above (dir < 0, the caret stays on the upper copy). */
bool lineops_duplicate(Buffer* b, int dir);

/* Remove the touched lines. The caret keeps its column on the line that
 * takes their place. False when the text is empty. */
bool lineops_delete(Buffer* b);

/* Select the touched lines whole, line break included. Repeating it takes
 * in one more line each time. */
void lineops_select_line(Buffer* b);

/* Open an empty line below (dir > 0) or above (dir < 0) the touched lines,
 * with the same indentation, and put the caret on it. */
void lineops_insert_line(Buffer* b, int dir);

/* Join the touched lines into one (a single line joins the next), with one
 * space in place of each break and the blanks around it. False when there
 * is no line to join. */
bool lineops_join(Buffer* b);

/* Prefix every touched line with `unit` (blank lines are skipped when
 * several lines are touched). */
bool lineops_indent(Buffer* b, const char* unit);

/* Remove one level of indentation (a tab, or up to 4 spaces) from every
 * touched line. False when no line had any. */
bool lineops_outdent(Buffer* b);

/* Toggle a symmetric Markdown marker ("**", "*", "`", "~~") around the
 * selection: removes it when the selection is already wrapped (just outside
 * or just inside it), adds it otherwise and keeps the text selected. With no
 * selection, inserts a pair with the caret between (or removes an empty
 * pair around the caret). */
void lineops_toggle_wrap(Buffer* b, const char* mark);

/* Make a Markdown link of the selection: [text](url), or [text]() with the
 * caret between the parentheses when url is NULL. With no selection,
 * inserts [](url) / []() with the caret inside the brackets. */
void lineops_link(Buffer* b, const char* url);

/* True for an http(s) URL with no whitespace: what pasting over a selection
 * turns into a link. */
bool lineops_is_url(const char* s);

/* True if the line holding `pos` is a list item (`- `, `* `, `+ `, `1. `,
 * `1) `, including task items). */
bool lineops_is_list_line(const Buffer* b, size_t pos);

/* True if the selection spans more than one line. */
bool lineops_selection_multiline(const Buffer* b);

/* A blank Markdown table, cols x rows body rows, header cells "Column N",
 * padded so the pipes line up. NULL-free malloc'd text with a trailing
 * newline; NULL only when out of memory. cols/rows are clamped to 1..64. */
char* lineops_table_new(int cols, int rows);

/* Turn tab- or comma-separated rows (a spreadsheet paste, a CSV, with
 * "quoted, cells" and "" escapes) into an aligned Markdown table whose
 * first row is the header. NULL if the text has no separators. */
char* lineops_table_from_text(const char* s, size_t n);

#endif
