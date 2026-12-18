#ifndef DESCRY_CODEHL_H
#define DESCRY_CODEHL_H
#include <stddef.h>

/* Token classes, one per byte. Must stay < 16 (stored in 4 bits). */
enum {
    HL_NONE = 0,    /* plain text / identifiers */
    HL_KEYWORD,     /* if, return, def, SELECT, ... */
    HL_STRING,      /* string and char literals, including quotes; heredoc bodies */
    HL_COMMENT,
    HL_NUMBER,      /* numeric literals, also true/false/null/nil/None in data langs */
    HL_TYPE,        /* built-in types (int, str, Vec), and Capitalised type names in C-like langs */
    HL_FUNCTION,    /* identifier immediately followed by '(' */
    HL_META,        /* #include / #define / decorators @x / shebang / attributes #[...] / <!DOCTYPE> */
    HL_PROPERTY,    /* JSON/YAML/TOML keys, CSS properties, HTML attribute names */
    HL_VARIABLE,    /* $var / ${var} in shell & PHP & PowerShell; HTML/XML tag names */
    HL_ADD,         /* diff: + lines */
    HL_DEL,         /* diff: - lines */
    HL_OPERATOR,    /* operator characters = + - * / % < > ! & | ^ ~ ? : (brackets and , ; . stay
                     * HL_NONE to keep code from looking noisy); also tag brackets and list markers */
    HL_HEADING,     /* diff @@ hunk headers, markdown headings, ini [sections] */
    HL_COUNT
};

/* Language id for a fence info string such as "python", "js", "C++", "sh {.line-numbers}" (only
 * the first word counts, case-insensitive). 0 = no highlighting (empty / "text" / "plain" /
 * unknown). Unknown-but-nonempty languages map to a cautious generic lexer: double-quoted
 * strings, numbers, and # or // comments that start a word. */
int  codehl_lang(const char* info, size_t n);

/* Classify one line s[0..n) (no '\n') of a code block in language `lang`, writing one class per
 * byte into out[0..n). `state` carries multi-line constructs (block comments, triple-quoted
 * strings, template literals, heredocs, Lua long brackets, HTML comments, ...) from the previous
 * line of the same block; pass 0 for a block's first line. Returns the state for the next line.
 * Must be safe for any bytes (UTF-8 passes through as HL_NONE or whatever class it sits in). */
int  codehl_line(int lang, int state, const char* s, size_t n, unsigned char* out);
#endif
