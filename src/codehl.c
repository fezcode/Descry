/* codehl.c - small line-at-a-time syntax highlighter for fenced code blocks.
 *
 * Every language is a hand-written lexer that classifies one line at a time and hands an int
 * of state to the next line. The C-like/scripting family (C, C++, C#, Java, JS, TS, Rust, Go,
 * Swift, Kotlin, PHP, Python, Ruby, Lua, SQL, R, Haskell, Zig and the generic fallback) shares
 * one table-driven lexer (lex_code) configured by a CodeDef; shell, PowerShell, the data
 * formats, diff, HTML, CSS, Markdown, Makefile and Dockerfile have their own small lexers.
 *
 * State layout: the low 4 bits name the open construct (ST_*), the rest (ST_ARG) is a
 * lexer-specific argument such as a nesting depth, a Lua bracket level, string flags or a
 * heredoc delimiter hash. A lexer ignores state kinds it doesn't own, so a stale or foreign
 * state can't do more than mis-colour one line.
 *
 * Operators: the characters = + - * / % < > ! & | ^ ~ ? : get HL_OPERATOR; brackets and
 * , ; . stay HL_NONE, which keeps dense code from looking noisy.
 *
 * Cost: every lexer is a single forward scan per line (a few lookaheads are bounded by the
 * line), keyword lookup is a binary search in small sorted tables, nothing allocates. */
#include "codehl.h"

#include <string.h>

/* ---- language ids ------------------------------------------------------------------------ */

enum {
    L_NONE = 0,
    /* lex_code family (index into CODE_DEFS) */
    L_C, L_CPP, L_CSHARP, L_JAVA, L_JS, L_TS, L_RUST, L_GO, L_SWIFT, L_KOTLIN, L_PHP,
    L_PYTHON, L_RUBY, L_LUA, L_SQL, L_R, L_HASKELL, L_ZIG, L_GENERIC,
    /* dedicated lexers */
    L_BASH, L_POWERSHELL, L_JSON, L_YAML, L_TOML, L_INI, L_DIFF, L_HTML, L_CSS,
    L_MARKDOWN, L_DOCKERFILE, L_MAKEFILE,
    L_COUNT
};

/* ---- state ---------------------------------------------------------------------------------- */

enum {
    ST_BLOCK = 1,   /* block comment; arg = nesting depth (CSS: depth<<1 | in-value)        */
    ST_STR,         /* string continues; arg = SF_* flags                                     */
    ST_LUASTR,      /* Lua [[ ]] string; arg = bracket level                                   */
    ST_LUACMT,      /* Lua --[[ ]] comment; arg = bracket level                                */
    ST_HEREDOC,     /* shell heredoc body; arg = delimiter hash                                */
    ST_HTMLCMT,     /* <!-- -->                                                                */
    ST_TAG,         /* inside an HTML tag; arg = open quote (2 bits) | raw-text kind << 2      */
    ST_RAWTEXT,     /* inside <script>/<style>; arg = 1 script, 2 style                        */
    ST_PSCMT,       /* PowerShell <# #>                                                        */
    ST_RUBYDOC,     /* Ruby =begin/=end                                                        */
    ST_YAMLBLOCK,   /* YAML | or > block scalar; arg = indent of the owning line               */
    ST_CONT         /* Dockerfile line continued with a backslash                              */
};

#define ST_KIND(s)    ((s) & 15)
#define ST_ARG(s)     ((int)((unsigned)(s) >> 4))
#define ST_MAKE(k, a) ((int)((unsigned)(k) | ((unsigned)(a) << 4)))

/* String flags (the ST_STR argument). */
#define SF_QMASK   3        /* 0 = ", 1 = ', 2 = `                       */
#define SF_TRIPLE  (1 << 2) /* closes on three quotes                    */
#define SF_RAW     (1 << 3) /* backslash is not an escape                */
#define SF_ML      (1 << 4) /* may span lines without a trailing \       */
#define SF_HSHIFT  5        /* Rust raw-string hash count, 4 bits        */
#define SF_MASK    0x1FF

/* ---- character helpers ---------------------------------------------------------------------- */

static int is_digit(unsigned c) { return c >= '0' && c <= '9'; }
static int is_upper(unsigned c) { return c >= 'A' && c <= 'Z'; }
static int is_lower(unsigned c) { return c >= 'a' && c <= 'z'; }
static int is_alpha(unsigned c) { return is_upper(c) || is_lower(c); }
static int is_hex(unsigned c)   { return is_digit(c) || ((c | 32) >= 'a' && (c | 32) <= 'f'); }
static int id_start(unsigned c) { return is_alpha(c) || c == '_' || c >= 0x80; }
static int id_char(unsigned c)  { return id_start(c) || is_digit(c); }
static int is_space(unsigned c) { return c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v'; }
static unsigned char to_lower(unsigned c) { return (unsigned char)(is_upper(c) ? c + 32 : c); }

/* c is a (non-NUL) member of set. */
static int in_set(unsigned c, const char* set)
{
    return c != 0 && strchr(set, (int)c) != NULL;
}

static int is_op(unsigned c)
{
    return in_set(c, "=+-*/%<>!&|^~?:");
}

static void paint(unsigned char* o, size_t a, size_t b, int cls)
{
    if (b > a) memset(o + a, cls, b - a);
}

static size_t skip_ws(const unsigned char* s, size_t n, size_t i)
{
    while (i < n && is_space(s[i])) ++i;
    return i;
}

static int starts_at(const unsigned char* s, size_t n, size_t i, const char* lit)
{
    size_t k = strlen(lit);
    return i <= n && n - i >= k && memcmp(s + i, lit, k) == 0;
}

/* Case-insensitive equality of s[0..len) with a lowercase literal. */
static int eq_ci(const unsigned char* s, size_t len, const char* lit)
{
    if (strlen(lit) != len) return 0;
    for (size_t k = 0; k < len; ++k)
        if (to_lower(s[k]) != (unsigned char)lit[k]) return 0;
    return 1;
}

/* First index >= i where lit starts, or n. */
static size_t find(const unsigned char* s, size_t n, size_t i, const char* lit)
{
    size_t k = strlen(lit);
    for (; i + k <= n; ++i)
        if (s[i] == (unsigned char)lit[0] && memcmp(s + i, lit, k) == 0) return i;
    return n;
}

/* As find, but lit is lowercase and the match ignores case. */
static size_t find_ci(const unsigned char* s, size_t n, size_t i, const char* lit)
{
    size_t k = strlen(lit);
    for (; i + k <= n; ++i)
        if (eq_ci(s + i, k, lit)) return i;
    return n;
}

static size_t utf8_len(unsigned c)
{
    if (c < 0xC0) return 1;
    if (c < 0xE0) return 2;
    if (c < 0xF0) return 3;
    return 4;
}

/* ---- sorted word tables ------------------------------------------------------------------- */

#define WORDS(a) a, (int)(sizeof a / sizeof a[0])

/* strcmp of the NUL-terminated w against s[0..len). */
static int word_cmp(const char* w, const unsigned char* s, size_t len)
{
    for (size_t k = 0; k < len; ++k) {
        unsigned char a = (unsigned char)w[k];
        if (a == 0) return -1;
        if (a != s[k]) return a < s[k] ? -1 : 1;
    }
    return w[len] ? 1 : 0;
}

/* Binary search in a strcmp-sorted table; ci lowercases the word first (tables are then
 * lowercase). */
static int in_words(const char* const* w, int nw, const unsigned char* s, size_t len, int ci)
{
    unsigned char buf[32];
    if (len == 0 || len >= sizeof buf || nw == 0) return 0;
    if (ci) {
        for (size_t k = 0; k < len; ++k) buf[k] = to_lower(s[k]);
        s = buf;
    }
    int lo = 0, hi = nw - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        int c = word_cmp(w[mid], s, len);
        if (c == 0) return 1;
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

/* Keywords after which the next identifier names a function / a type. */
static const char* const FN_INTRO[] = { "def", "fn", "fun", "func", "function", "sub" };
static const char* const TYPE_INTRO[] = {
    "class", "data", "enum", "impl", "interface", "new", "newtype", "object", "record",
    "struct", "trait", "type", "union"
};

static const char* const C_KW[] = {
    "NULL", "_Alignas", "_Alignof", "_Atomic", "_Generic", "_Noreturn", "_Static_assert",
    "_Thread_local", "alignas", "alignof", "auto", "break", "case", "const", "constexpr",
    "continue", "default", "do", "else", "enum", "extern", "false", "for", "goto", "if",
    "inline", "nullptr", "register", "restrict", "return", "sizeof", "static",
    "static_assert", "struct", "switch", "thread_local", "true", "typedef", "typeof", "union",
    "volatile", "while"
};
static const char* const C_TY[] = {
    "FILE", "_Bool", "_Complex", "bool", "char", "double", "float", "int", "long", "short",
    "signed", "unsigned", "void"
};
static const char* const CPP_KW[] = {
    "NULL", "alignas", "alignof", "and", "asm", "auto", "break", "case", "catch", "class",
    "co_await", "co_return", "co_yield", "concept", "const", "const_cast", "consteval",
    "constexpr", "constinit", "continue", "decltype", "default", "delete", "do",
    "dynamic_cast", "else", "enum", "explicit", "export", "extern", "false", "final", "for",
    "friend", "goto", "if", "inline", "mutable", "namespace", "new", "noexcept", "not",
    "nullptr", "operator", "or", "override", "private", "protected", "public", "register",
    "reinterpret_cast", "requires", "return", "sizeof", "static", "static_assert",
    "static_cast", "struct", "switch", "template", "this", "thread_local", "throw", "true",
    "try", "typedef", "typeid", "typename", "union", "using", "virtual", "volatile", "while"
};
static const char* const CPP_TY[] = {
    "array", "bool", "char", "char16_t", "char32_t", "char8_t", "double", "float", "int",
    "long", "map", "optional", "pair", "set", "shared_ptr", "short", "signed", "string",
    "unique_ptr", "unordered_map", "unsigned", "vector", "void", "wchar_t"
};
static const char* const CS_KW[] = {
    "abstract", "as", "async", "await", "base", "break", "case", "catch", "checked", "class",
    "const", "continue", "default", "delegate", "do", "else", "enum", "event", "explicit",
    "extern", "false", "finally", "fixed", "for", "foreach", "get", "goto", "if", "implicit",
    "in", "init", "interface", "internal", "is", "lock", "namespace", "new", "null",
    "operator", "out", "override", "params", "partial", "private", "protected", "public",
    "readonly", "record", "ref", "return", "sealed", "set", "sizeof", "stackalloc", "static",
    "struct", "switch", "this", "throw", "true", "try", "typeof", "unchecked", "unsafe",
    "using", "value", "var", "virtual", "volatile", "when", "where", "while", "yield"
};
static const char* const CS_TY[] = {
    "bool", "byte", "char", "decimal", "double", "dynamic", "float", "int", "long", "nint",
    "nuint", "object", "sbyte", "short", "string", "uint", "ulong", "ushort", "void"
};
static const char* const JAVA_KW[] = {
    "abstract", "assert", "break", "case", "catch", "class", "const", "continue", "default",
    "do", "else", "enum", "extends", "false", "final", "finally", "for", "goto", "if",
    "implements", "import", "instanceof", "interface", "native", "new", "null", "package",
    "permits", "private", "protected", "public", "record", "return", "sealed", "static",
    "strictfp", "super", "switch", "synchronized", "this", "throw", "throws", "transient",
    "true", "try", "var", "volatile", "while", "yield"
};
static const char* const JAVA_TY[] = {
    "boolean", "byte", "char", "double", "float", "int", "long", "short", "void"
};
static const char* const JS_KW[] = {
    "as", "async", "await", "break", "case", "catch", "class", "const", "continue",
    "debugger", "default", "delete", "do", "else", "export", "extends", "false", "finally",
    "for", "from", "function", "get", "if", "import", "in", "instanceof", "let", "new", "null",
    "of", "return", "set", "static", "super", "switch", "this", "throw", "true", "try",
    "typeof", "undefined", "var", "void", "while", "with", "yield"
};
static const char* const TS_KW[] = {
    "abstract", "as", "asserts", "async", "await", "break", "case", "catch", "class", "const",
    "continue", "debugger", "declare", "default", "delete", "do", "else", "enum", "export",
    "extends", "false", "finally", "for", "from", "function", "get", "if", "implements",
    "import", "in", "infer", "instanceof", "interface", "is", "keyof", "let", "module",
    "namespace", "new", "null", "of", "override", "private", "protected", "public",
    "readonly", "return", "satisfies", "set", "static", "super", "switch", "this", "throw",
    "true", "try", "type", "typeof", "undefined", "unique", "var", "void", "while", "with",
    "yield"
};
static const char* const TS_TY[] = {
    "any", "bigint", "boolean", "never", "number", "object", "string", "symbol", "unknown"
};
static const char* const RS_KW[] = {
    "Self", "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else",
    "enum", "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match", "mod",
    "move", "mut", "pub", "ref", "return", "self", "static", "struct", "super", "trait",
    "true", "type", "union", "unsafe", "use", "where", "while", "yield"
};
static const char* const RS_TY[] = {
    "bool", "char", "f32", "f64", "i128", "i16", "i32", "i64", "i8", "isize", "str", "u128",
    "u16", "u32", "u64", "u8", "usize"
};
static const char* const GO_KW[] = {
    "break", "case", "chan", "const", "continue", "default", "defer", "else", "fallthrough",
    "false", "for", "func", "go", "goto", "if", "import", "interface", "iota", "map", "nil",
    "package", "range", "return", "select", "struct", "switch", "true", "type", "var"
};
static const char* const GO_TY[] = {
    "any", "bool", "byte", "complex128", "complex64", "error", "float32", "float64", "int",
    "int16", "int32", "int64", "int8", "rune", "string", "uint", "uint16", "uint32", "uint64",
    "uint8", "uintptr"
};
static const char* const SWIFT_KW[] = {
    "Self", "as", "associatedtype", "async", "await", "break", "case", "catch", "class",
    "continue", "default", "defer", "deinit", "do", "else", "enum", "extension",
    "fallthrough", "false", "fileprivate", "for", "func", "guard", "if", "import", "in",
    "init", "inout", "internal", "is", "let", "mutating", "nil", "open", "operator",
    "override", "private", "protocol", "public", "repeat", "rethrows", "return", "self",
    "some", "static", "struct", "subscript", "super", "switch", "throw", "throws", "true",
    "try", "typealias", "var", "where", "while"
};
static const char* const KT_KW[] = {
    "abstract", "as", "break", "by", "catch", "class", "companion", "const", "continue",
    "crossinline", "data", "do", "else", "enum", "external", "false", "final", "finally",
    "for", "fun", "get", "if", "import", "in", "infix", "init", "inline", "inner",
    "interface", "internal", "is", "lateinit", "noinline", "null", "object", "open",
    "operator", "out", "override", "package", "private", "protected", "public", "reified",
    "return", "sealed", "set", "super", "suspend", "this", "throw", "true", "try",
    "typealias", "val", "var", "vararg", "when", "where", "while"
};
static const char* const PHP_KW[] = {   /* PHP keywords are case-insensitive */
    "abstract", "and", "array", "as", "break", "callable", "case", "catch", "class", "clone",
    "const", "continue", "declare", "default", "do", "echo", "else", "elseif", "empty",
    "enddeclare", "endfor", "endforeach", "endif", "endswitch", "endwhile", "enum",
    "extends", "false", "final", "finally", "fn", "for", "foreach", "function", "global",
    "goto", "if", "implements", "include", "include_once", "instanceof", "insteadof",
    "interface", "isset", "list", "match", "namespace", "new", "null", "or", "print",
    "private", "protected", "public", "readonly", "require", "require_once", "return",
    "static", "switch", "throw", "trait", "true", "try", "unset", "use", "var", "while",
    "xor", "yield"
};
static const char* const PHP_TY[] = {
    "bool", "float", "int", "iterable", "mixed", "never", "object", "string", "void"
};
static const char* const PY_KW[] = {
    "False", "None", "True", "and", "as", "assert", "async", "await", "break", "case",
    "class", "continue", "def", "del", "elif", "else", "except", "finally", "for", "from",
    "global", "if", "import", "in", "is", "lambda", "match", "nonlocal", "not", "or", "pass",
    "raise", "return", "try", "while", "with", "yield"
};
static const char* const PY_TY[] = {
    "bool", "bytearray", "bytes", "complex", "dict", "float", "frozenset", "int", "list",
    "object", "set", "str", "tuple"
};
static const char* const RB_KW[] = {
    "BEGIN", "END", "__FILE__", "__LINE__", "__method__", "alias", "and", "attr_accessor",
    "attr_reader", "attr_writer", "begin", "break", "case", "class", "def", "do", "else",
    "elsif", "end", "ensure", "extend", "false", "for", "if", "in", "include", "lambda",
    "loop", "module", "next", "nil", "not", "or", "private", "proc", "protected", "public",
    "raise", "redo", "require", "require_relative", "rescue", "retry", "return", "self",
    "super", "then", "true", "undef", "unless", "until", "when", "while", "yield"
};
static const char* const LUA_KW[] = {
    "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if",
    "in", "local", "nil", "not", "or", "repeat", "return", "self", "then", "true", "until",
    "while"
};
static const char* const SQL_KW[] = {   /* lowercase; SQL matches case-insensitively */
    "add", "all", "alter", "and", "any", "as", "asc", "autoincrement", "begin", "between",
    "by", "cascade", "case", "check", "column", "commit", "conflict", "constraint", "create",
    "cross", "database", "declare", "default", "delete", "desc", "distinct", "do", "drop",
    "else", "end", "except", "exec", "execute", "exists", "explain", "false", "foreign",
    "from", "full", "function", "grant", "group", "having", "if", "ilike", "in", "index",
    "inner", "insert", "intersect", "into", "is", "join", "key", "language", "left", "like",
    "limit", "materialized", "merge", "natural", "not", "nothing", "null", "offset", "on",
    "or", "order", "outer", "over", "partition", "primary", "procedure", "recursive",
    "references", "replace", "returning", "returns", "revoke", "right", "rollback", "row",
    "rows", "schema", "select", "sequence", "set", "table", "temp", "temporary", "then",
    "to", "transaction", "trigger", "true", "truncate", "union", "unique", "update", "using",
    "values", "view", "when", "where", "window", "with"
};
static const char* const SQL_TY[] = {
    "bigint", "binary", "bit", "blob", "bool", "boolean", "char", "date", "datetime",
    "decimal", "double", "float", "int", "integer", "interval", "json", "jsonb", "money",
    "nchar", "numeric", "nvarchar", "real", "serial", "smallint", "text", "time",
    "timestamp", "tinyint", "uuid", "varbinary", "varchar"
};
static const char* const R_KW[] = {
    "FALSE", "Inf", "NA", "NA_character_", "NA_integer_", "NA_real_", "NULL", "NaN", "TRUE",
    "break", "else", "for", "function", "if", "in", "library", "next", "repeat", "require",
    "return", "while"
};
static const char* const HS_KW[] = {
    "as", "case", "class", "data", "default", "deriving", "do", "else", "forall", "foreign",
    "hiding", "if", "import", "in", "infix", "infixl", "infixr", "instance", "let", "module",
    "newtype", "of", "qualified", "then", "type", "where"
};
static const char* const ZIG_KW[] = {
    "addrspace", "align", "allowzero", "and", "anyframe", "anytype", "asm", "async", "await",
    "break", "callconv", "catch", "comptime", "const", "continue", "defer", "else", "enum",
    "errdefer", "error", "export", "extern", "false", "fn", "for", "if", "inline",
    "linksection", "noalias", "noinline", "nosuspend", "null", "opaque", "or", "orelse",
    "packed", "pub", "resume", "return", "struct", "suspend", "switch", "test",
    "threadlocal", "true", "try", "undefined", "union", "unreachable", "usingnamespace",
    "var", "volatile", "while"
};
static const char* const ZIG_TY[] = {
    "anyerror", "anyopaque", "bool", "c_char", "c_int", "c_long", "comptime_float",
    "comptime_int", "f128", "f16", "f32", "f64", "f80", "i128", "i16", "i32", "i64", "i8",
    "isize", "noreturn", "type", "u128", "u16", "u32", "u64", "u8", "usize", "void"
};

static const char* const SH_KW[] = {
    "break", "case", "continue", "declare", "do", "done", "elif", "else", "esac", "exit",
    "export", "fi", "for", "function", "if", "in", "local", "readonly", "return", "select",
    "then", "typeset", "unset", "until", "while"
};
static const char* const SH_BUILTIN[] = {
    "alias", "awk", "basename", "bg", "cat", "cd", "chmod", "chown", "command", "cp", "curl",
    "cut", "date", "dirname", "echo", "env", "eval", "exec", "false", "fg", "find", "getopts",
    "git", "grep", "head", "jobs", "kill", "ln", "ls", "make", "mkdir", "mv", "printf", "pwd",
    "read", "rm", "rmdir", "sed", "set", "shift", "sleep", "sort", "source", "sudo", "tail",
    "tar", "tee", "test", "touch", "tr", "trap", "true", "type", "ulimit", "umask", "uname",
    "uniq", "wait", "wc", "wget", "xargs"
};
static const char* const PS_KW[] = {   /* lowercase; matched case-insensitively */
    "begin", "break", "catch", "class", "continue", "data", "default", "do", "dynamicparam",
    "else", "elseif", "end", "enum", "exit", "filter", "finally", "for", "foreach",
    "function", "hidden", "if", "in", "param", "process", "return", "static", "switch",
    "throw", "trap", "try", "until", "using", "while", "workflow"
};
static const char* const PS_OPS[] = {
    "and", "as", "band", "bnot", "bor", "bxor", "ceq", "cge", "cgt", "cle", "clike", "clt",
    "cmatch", "cne", "cnotlike", "cnotmatch", "contains", "eq", "f", "ge", "gt", "ieq", "in",
    "is", "isnot", "join", "le", "like", "lt", "match", "ne", "not", "notcontains", "notin",
    "notlike", "notmatch", "or", "replace", "shl", "shr", "split", "xor"
};
static const char* const DOCKER_KW[] = {
    "add", "arg", "cmd", "copy", "entrypoint", "env", "expose", "from", "healthcheck",
    "label", "maintainer", "onbuild", "run", "shell", "stopsignal", "user", "volume",
    "workdir"
};
static const char* const MAKE_KW[] = {
    "-include", "define", "else", "endef", "endif", "export", "ifdef", "ifeq", "ifndef",
    "ifneq", "include", "override", "private", "sinclude", "undefine", "unexport", "vpath"
};
static const char* const DATA_CONST[] = {   /* YAML/INI scalars shown as constants */
    "false", "no", "null", "off", "on", "true", "yes", "~"
};

/* ---- the C-like / scripting family ----------------------------------------------------------- */

#define F_SLASHCMT  (1u << 0)  /* // line comments                                  */
#define F_BLOCKCMT  (1u << 1)  /* slash-star block comments                         */
#define F_NESTCMT   (1u << 2)  /* block comments nest (Rust, Swift, Kotlin, Haskell) */
#define F_HASHCMT   (1u << 3)  /* # line comments                                   */
#define F_DASHCMT   (1u << 4)  /* -- line comments                                  */
#define F_HSCMT     (1u << 5)  /* {- -} block comments instead of slash-star        */
#define F_PREPROC   (1u << 6)  /* # directives at line start                        */
#define F_TRIPLE    (1u << 7)  /* triple-quoted strings                             */
#define F_TEMPLATE  (1u << 8)  /* `template` literals (multi-line)                  */
#define F_BTRAW     (1u << 9)  /* `raw` strings (Go)                                */
#define F_DECOR     (1u << 10) /* @decorator / @Annotation                          */
#define F_ATVAR     (1u << 11) /* @ivar (Ruby)                                      */
#define F_ATFN      (1u << 12) /* @builtin() (Zig)                                  */
#define F_DOLLARVAR (1u << 13) /* $var (PHP, Ruby globals)                          */
#define F_DOLLARID  (1u << 14) /* $ is an identifier character (JS)                 */
#define F_CI        (1u << 15) /* case-insensitive keywords                         */
#define F_RUST      (1u << 16) /* lifetimes, macro!, raw strings                    */
#define F_HASHATTR  (1u << 17) /* #[attribute]                                      */
#define F_LUA       (1u << 18) /* [[long]] brackets                                 */
#define F_CAPTYPE   (1u << 19) /* Capitalised identifiers are types                 */
#define F_TSUFFIX   (1u << 20) /* identifiers ending in _t are types                */
#define F_MLSTR     (1u << 21) /* "strings" may span lines                          */
#define F_NOESC     (1u << 22) /* no backslash escapes (SQL)                        */
#define F_PFXPY     (1u << 23) /* f"" r"" b"" u"" prefixes                          */
#define F_PFXRS     (1u << 24) /* b"" r#""# b'' prefixes                            */
#define F_PFXC      (1u << 25) /* L"" u8"" prefixes                                 */
#define F_CSHARP    (1u << 26) /* @"verbatim" and $"interpolated"                   */
#define F_PHP       (1u << 27) /* <?php ?> markers                                  */
#define F_RUBY      (1u << 28) /* :symbols, =begin/=end                             */
#define F_ZIG       (1u << 29) /* \\ multi-line string lines                        */
#define F_PRIME     (1u << 30) /* ' after an identifier is part of it (Haskell)     */
#define F_GENERIC   (1u << 31) /* cautious fallback: no ' strings, no operators     */

typedef struct {
    const char* const* kw;
    int                nkw;
    const char* const* ty;
    int                nty;
    unsigned           flags;
} CodeDef;

#define CFAM (F_SLASHCMT | F_BLOCKCMT)

static const CodeDef CODE_DEFS[L_GENERIC + 1] = {
    [L_C]       = { WORDS(C_KW), WORDS(C_TY),
                    CFAM | F_PREPROC | F_PFXC | F_CAPTYPE | F_TSUFFIX },
    [L_CPP]     = { WORDS(CPP_KW), WORDS(CPP_TY),
                    CFAM | F_PREPROC | F_PFXC | F_CAPTYPE | F_TSUFFIX },
    [L_CSHARP]  = { WORDS(CS_KW), WORDS(CS_TY),
                    CFAM | F_PREPROC | F_CSHARP | F_TRIPLE | F_CAPTYPE },
    [L_JAVA]    = { WORDS(JAVA_KW), WORDS(JAVA_TY), CFAM | F_TRIPLE | F_DECOR | F_CAPTYPE },
    [L_JS]      = { WORDS(JS_KW), NULL, 0,
                    CFAM | F_TEMPLATE | F_DECOR | F_DOLLARID | F_CAPTYPE },
    [L_TS]      = { WORDS(TS_KW), WORDS(TS_TY),
                    CFAM | F_TEMPLATE | F_DECOR | F_DOLLARID | F_CAPTYPE },
    [L_RUST]    = { WORDS(RS_KW), WORDS(RS_TY),
                    CFAM | F_NESTCMT | F_RUST | F_HASHATTR | F_PFXRS | F_MLSTR | F_CAPTYPE },
    [L_GO]      = { WORDS(GO_KW), WORDS(GO_TY), CFAM | F_BTRAW | F_CAPTYPE },
    [L_SWIFT]   = { WORDS(SWIFT_KW), NULL, 0,
                    CFAM | F_NESTCMT | F_TRIPLE | F_DECOR | F_CAPTYPE },
    [L_KOTLIN]  = { WORDS(KT_KW), NULL, 0,
                    CFAM | F_NESTCMT | F_TRIPLE | F_DECOR | F_CAPTYPE },
    [L_PHP]     = { WORDS(PHP_KW), WORDS(PHP_TY),
                    CFAM | F_HASHCMT | F_HASHATTR | F_DOLLARVAR | F_PHP | F_CI | F_CAPTYPE },
    [L_PYTHON]  = { WORDS(PY_KW), WORDS(PY_TY),
                    F_HASHCMT | F_TRIPLE | F_DECOR | F_PFXPY | F_CAPTYPE },
    [L_RUBY]    = { WORDS(RB_KW), NULL, 0,
                    F_HASHCMT | F_ATVAR | F_DOLLARVAR | F_RUBY | F_MLSTR | F_CAPTYPE },
    [L_LUA]     = { WORDS(LUA_KW), NULL, 0, F_DASHCMT | F_LUA },
    [L_SQL]     = { WORDS(SQL_KW), WORDS(SQL_TY), F_DASHCMT | F_BLOCKCMT | F_CI | F_NOESC },
    [L_R]       = { WORDS(R_KW), NULL, 0, F_HASHCMT },
    [L_HASKELL] = { WORDS(HS_KW), NULL, 0, F_DASHCMT | F_HSCMT | F_NESTCMT | F_PRIME | F_CAPTYPE },
    [L_ZIG]     = { WORDS(ZIG_KW), WORDS(ZIG_TY), F_SLASHCMT | F_ZIG | F_ATFN | F_CAPTYPE },
    [L_GENERIC] = { NULL, 0, NULL, 0, F_GENERIC },
};

/* Number literal starting at s[i]: 0x/0b/0o forms, digits with _ separators, one fraction,
 * an exponent, then any alphanumeric suffix (10u, 3.0f, 1_000i64, 12n). */
static size_t scan_number(const unsigned char* s, size_t n, size_t i, unsigned f)
{
    size_t j = i;
    if (s[j] == '0' && j + 1 < n && in_set(s[j + 1] | 32, "xbo")) {
        j += 2;
        while (j < n && (is_hex(s[j]) || s[j] == '_')) ++j;
    } else {
        int dot = 0, exp = 0;
        while (j < n) {
            unsigned char c = s[j];
            if (is_digit(c) || c == '_') {
                ++j;
            } else if (c == '\'' && (f & F_PREPROC) && j > i && j + 1 < n && is_hex(s[j + 1])) {
                ++j;                                    /* C++14 1'000'000 */
            } else if (c == '.' && !dot && !exp &&
                       !(j + 1 < n && (s[j + 1] == '.' || id_start(s[j + 1])))) {
                dot = 1;                                /* not a range 1..2 or 1.method() */
                ++j;
            } else if ((c | 32) == 'e' && !exp) {
                size_t k = j + 1;
                if (k < n && (s[k] == '+' || s[k] == '-')) ++k;
                if (k < n && is_digit(s[k])) { j = k; exp = 1; }
                else break;
            } else {
                break;
            }
        }
    }
    while (j < n && id_char(s[j])) ++j;
    return j;
}

/* Body of a block comment from s[i]; *depth counts open comments and is 0 once closed. */
static size_t block_cmt(unsigned f, const unsigned char* s, size_t n, unsigned char* o,
                        size_t i, int* depth)
{
    unsigned char open = (f & F_HSCMT) ? '{' : '/';
    unsigned char mid  = (f & F_HSCMT) ? '-' : '*';
    unsigned char shut = (f & F_HSCMT) ? '}' : '/';
    while (i < n) {
        if (s[i] == mid && i + 1 < n && s[i + 1] == shut) {
            paint(o, i, i + 2, HL_COMMENT);
            i += 2;
            if (--*depth <= 0) { *depth = 0; return i; }
            continue;
        }
        if ((f & F_NESTCMT) && s[i] == open && i + 1 < n && s[i + 1] == mid) {
            paint(o, i, i + 2, HL_COMMENT);
            i += 2;
            if (*depth < 0xFFFF) ++*depth;
            continue;
        }
        o[i++] = HL_COMMENT;
    }
    return n;
}

/* String body from s[i] (after the opening delimiter). Returns the index past the closing
 * delimiter; *ns is the continuation state when the string runs off the line, else 0. */
static size_t code_str(const unsigned char* s, size_t n, unsigned char* o, size_t i, int st,
                       int* ns)
{
    static const unsigned char quotes[4] = { '"', '\'', '`', '"' };
    unsigned char q = quotes[st & SF_QMASK];
    size_t hashes = (size_t)((st >> SF_HSHIFT) & 15);
    int esc_eol = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c == '\\' && !(st & SF_RAW)) {
            o[i++] = HL_STRING;
            if (i < n) o[i++] = HL_STRING;
            else esc_eol = 1;
            continue;
        }
        if (c == q) {
            if (st & SF_TRIPLE) {
                if (i + 2 < n && s[i + 1] == q && s[i + 2] == q) {
                    paint(o, i, i + 3, HL_STRING);
                    *ns = 0;
                    return i + 3;
                }
            } else {
                size_t k = 0;
                while (k < hashes && i + 1 + k < n && s[i + 1 + k] == '#') ++k;
                if (k == hashes) {
                    paint(o, i, i + 1 + k, HL_STRING);
                    *ns = 0;
                    return i + 1 + k;
                }
            }
        }
        o[i++] = HL_STRING;
    }
    *ns = ((st & SF_ML) || esc_eol) ? ST_MAKE(ST_STR, st & SF_MASK) : 0;
    return n;
}

/* Open a string whose quote is s[i]; prefix bytes before i are already painted. */
static size_t code_open_str(unsigned f, const unsigned char* s, size_t n, unsigned char* o,
                            size_t i, int st, int* ns)
{
    unsigned char q = s[i];
    st |= q == '\'' ? 1 : q == '`' ? 2 : 0;
    if ((f & F_TRIPLE) && q != '`' && i + 2 < n && s[i + 1] == q && s[i + 2] == q) {
        st |= SF_TRIPLE | SF_ML;
        paint(o, i, i + 3, HL_STRING);
        i += 3;
    } else {
        o[i++] = HL_STRING;
    }
    if (q == '"' && (f & F_MLSTR)) st |= SF_ML;
    if (f & F_NOESC) st |= SF_RAW;
    return code_str(s, n, o, i, st, ns);
}

/* Lua long bracket [[ / [==[ at s[i]: its level, or -1. */
static int lua_level(const unsigned char* s, size_t n, size_t i)
{
    if (i >= n || s[i] != '[') return -1;
    size_t j = i + 1;
    while (j < n && s[j] == '=') ++j;
    if (j < n && s[j] == '[' && j - i - 1 < 256) return (int)(j - i - 1);
    return -1;
}

/* Body of a Lua long bracket from s[i] up to ]=*] of the same level. */
static size_t lua_long(const unsigned char* s, size_t n, unsigned char* o, size_t i, int lv,
                       int cls, int* closed)
{
    while (i < n) {
        if (s[i] == ']') {
            size_t j = i + 1;
            int k = 0;
            while (j < n && s[j] == '=') { ++j; ++k; }
            if (k == lv && j < n && s[j] == ']') {
                paint(o, i, j + 1, cls);
                *closed = 1;
                return j + 1;
            }
        }
        o[i++] = (unsigned char)cls;
    }
    *closed = 0;
    return n;
}

/* Rust ' : a char literal ('a', '\n', '\u{1F600}', multi-byte 'é') or a lifetime ('a). */
static size_t rust_quote(const unsigned char* s, size_t n, unsigned char* o, size_t i)
{
    size_t j = i + 1;
    if (j >= n) return i + 1;
    if (s[j] == '\\') {
        size_t k = j + 2;
        while (k < n && s[k] != '\'' && k - i < 16) ++k;
        if (k < n && s[k] == '\'') { paint(o, i, k + 1, HL_STRING); return k + 1; }
        return i + 1;
    }
    size_t cl = utf8_len(s[j]);
    if (j + cl < n && s[j + cl] == '\'') { paint(o, i, j + cl + 1, HL_STRING); return j + cl + 1; }
    if (id_start(s[j])) {
        size_t k = j + 1;
        while (k < n && id_char(s[k])) ++k;
        paint(o, i, k, HL_TYPE);
        return k;
    }
    return i + 1;
}

/* C preprocessor line starting with '#' at s[b]: directive as meta, <path> as string. */
static size_t preproc(const unsigned char* s, size_t n, unsigned char* o, size_t b)
{
    size_t e = skip_ws(s, n, b + 1), w = e;
    while (e < n && id_char(s[e])) ++e;
    paint(o, b, e, HL_META);
    if (eq_ci(s + w, e - w, "include") || eq_ci(s + w, e - w, "import") ||
        eq_ci(s + w, e - w, "include_next")) {
        size_t k = skip_ws(s, n, e);
        if (k < n && s[k] == '<') {
            size_t m = k;
            while (m < n && s[m] != '>') ++m;
            if (m < n) ++m;
            paint(o, k, m, HL_STRING);
            return m;
        }
    }
    return e;
}

/* Class of the identifier s[i..*pe). h is the hint left by the previous keyword (1 = names a
 * function, 2 = names a type); *hint receives the hint for the next identifier. */
static int classify(const CodeDef* d, const unsigned char* s, size_t n, size_t i, size_t* pe,
                    int h, int* hint)
{
    size_t e = *pe, len = e - i;
    const unsigned char* w = s + i;
    unsigned f = d->flags;
    int ci = (f & F_CI) != 0;

    if ((f & F_RUST) && e < n && s[e] == '!' && !(e + 1 < n && s[e + 1] == '=')) {
        *pe = e + 1;                                    /* macro!        */
        return HL_FUNCTION;
    }
    if (in_words(d->kw, d->nkw, w, len, ci)) {
        if (in_words(WORDS(FN_INTRO), w, len, 1)) *hint = 1;
        else if (in_words(WORDS(TYPE_INTRO), w, len, 1)) *hint = 2;
        return HL_KEYWORD;
    }
    if (in_words(d->ty, d->nty, w, len, ci)) return HL_TYPE;
    if (h) {
        if (e < n && s[e] == '.') { *hint = h; return HL_NONE; }   /* function M.name() */
        return h == 1 ? HL_FUNCTION : HL_TYPE;
    }
    if (e < n && s[e] == '(') return HL_FUNCTION;
    if ((f & F_CAPTYPE) && is_upper(w[0])) {
        for (size_t k = 1; k < len; ++k)                /* ALL_CAPS stays plain */
            if (is_lower(w[k])) return HL_TYPE;
    }
    if ((f & F_TSUFFIX) && len > 2 && w[len - 2] == '_' && w[len - 1] == 't') return HL_TYPE;
    return HL_NONE;
}

/* Identifier s[i..e) directly before a quote (or Rust '#'): if it is a string prefix of this
 * language, lex the prefixed literal and return its end; else return 0. */
static size_t prefixed_string(unsigned f, const unsigned char* s, size_t n, unsigned char* o,
                              size_t i, size_t e, int* ns)
{
    size_t len = e - i;
    unsigned char q = s[e];
    *ns = 0;
    if ((f & F_PFXPY) && len <= 2 && q != '#') {
        for (size_t k = i; k < e; ++k)
            if (!in_set(s[k], "rRbBuUfF")) return 0;
        paint(o, i, e, HL_STRING);
        return code_open_str(f, s, n, o, e, 0, ns);
    }
    if (f & F_PFXRS) {
        int raw = eq_ci(s + i, len, "r") || eq_ci(s + i, len, "br") || eq_ci(s + i, len, "cr");
        int pfx = raw || eq_ci(s + i, len, "b") || eq_ci(s + i, len, "c");
        if (!pfx || is_upper(s[i])) return 0;
        if (raw) {
            size_t k = e;
            while (k < n && s[k] == '#') ++k;
            if (k >= n || s[k] != '"' || k - e > 15) return 0;
            paint(o, i, k, HL_STRING);
            return code_open_str(f, s, n, o, k,
                                 SF_RAW | SF_ML | (int)((k - e) << SF_HSHIFT), ns);
        }
        if (q == '#') return 0;
        paint(o, i, e, HL_STRING);
        if (q == '\'') {                                /* b'x' byte literal */
            size_t r = rust_quote(s, n, o, e);
            if (r > e + 1) paint(o, e, r, HL_STRING);
            return r;
        }
        return code_open_str(f, s, n, o, e, 0, ns);
    }
    if ((f & F_PFXC) && q != '#' &&
        (eq_ci(s + i, len, "u8") || (len == 1 && in_set(s[i], "LuUR")))) {
        paint(o, i, e, HL_STRING);
        return code_open_str(f, s, n, o, e, s[i] == 'R' ? SF_RAW : 0, ns);
    }
    return 0;
}

static int lex_code(int lang, int state, const unsigned char* s, size_t n, unsigned char* o)
{
    const CodeDef* d = &CODE_DEFS[lang];
    const unsigned f = d->flags;
    size_t i = 0;
    int ns = 0, hint = 0, resumed = 0;

    switch (ST_KIND(state)) {
    case ST_BLOCK:
        if (f & (F_BLOCKCMT | F_HSCMT)) {
            int depth = ST_ARG(state);
            if (depth < 1) depth = 1;
            i = block_cmt(f, s, n, o, 0, &depth);
            if (depth) return ST_MAKE(ST_BLOCK, depth);
            resumed = 1;
        }
        break;
    case ST_STR:
        i = code_str(s, n, o, 0, ST_ARG(state) & SF_MASK, &ns);
        if (ns) return ns;
        resumed = 1;
        break;
    case ST_LUASTR:
    case ST_LUACMT:
        if (f & F_LUA) {
            int closed;
            i = lua_long(s, n, o, 0, ST_ARG(state),
                         ST_KIND(state) == ST_LUACMT ? HL_COMMENT : HL_STRING, &closed);
            if (!closed) return state;
            resumed = 1;
        }
        break;
    case ST_RUBYDOC:
        if (f & F_RUBY) {
            paint(o, 0, n, HL_COMMENT);
            return starts_at(s, n, 0, "=end") ? 0 : state;
        }
        break;
    default:
        break;
    }

    if (!resumed) {
        size_t b = skip_ws(s, n, 0);
        if (n >= 2 && s[0] == '#' && s[1] == '!' && !(n >= 3 && s[2] == '[')) {
            paint(o, 0, n, HL_META);                    /* shebang */
            return 0;
        }
        if ((f & F_RUBY) && starts_at(s, n, 0, "=begin")) {
            paint(o, 0, n, HL_COMMENT);
            return ST_MAKE(ST_RUBYDOC, 0);
        }
        if ((f & F_PREPROC) && b < n && s[b] == '#') i = preproc(s, n, o, b);
    }

    while (i < n) {
        unsigned char c = s[i];
        unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
        int h = hint;
        if (is_space(c)) { ++i; continue; }
        hint = 0;

        /* comments */
        if (c == '/' && c1 == '/' &&
            ((f & F_SLASHCMT) || ((f & F_GENERIC) && (i == 0 || is_space(s[i - 1]))))) {
            paint(o, i, n, HL_COMMENT);
            return 0;
        }
        if ((c == '/' && c1 == '*' && (f & F_BLOCKCMT)) || (c == '{' && c1 == '-' && (f & F_HSCMT))) {
            int depth = 1;
            paint(o, i, i + 2, HL_COMMENT);
            i = block_cmt(f, s, n, o, i + 2, &depth);
            if (depth) return ST_MAKE(ST_BLOCK, depth);
            continue;
        }
        if (c == '#') {
            if ((f & F_HASHATTR) && (c1 == '[' || (c1 == '!' && i + 2 < n && s[i + 2] == '['))) {
                size_t e = i + 1;                       /* #[attr(...)] to the matching ] */
                int depth = 0;
                while (e < n) {
                    if (s[e] == '[') ++depth;
                    else if (s[e] == ']' && --depth == 0) { ++e; break; }
                    ++e;
                }
                paint(o, i, e, HL_META);
                i = e;
                continue;
            }
            if ((f & F_HASHCMT) || ((f & F_GENERIC) && (i == 0 || is_space(s[i - 1])))) {
                paint(o, i, n, HL_COMMENT);
                return 0;
            }
        }
        if (c == '-' && c1 == '-' && (f & F_DASHCMT)) {
            if (f & F_LUA) {
                int lv = lua_level(s, n, i + 2);
                if (lv >= 0) {
                    int closed;
                    size_t e = i + 2 + (size_t)lv + 2;
                    paint(o, i, e, HL_COMMENT);
                    i = lua_long(s, n, o, e, lv, HL_COMMENT, &closed);
                    if (!closed) return ST_MAKE(ST_LUACMT, lv);
                    continue;
                }
            }
            paint(o, i, n, HL_COMMENT);
            return 0;
        }

        /* strings */
        if (c == '[' && (f & F_LUA)) {
            int lv = lua_level(s, n, i);
            if (lv >= 0) {
                int closed;
                size_t e = i + (size_t)lv + 2;
                paint(o, i, e, HL_STRING);
                i = lua_long(s, n, o, e, lv, HL_STRING, &closed);
                if (!closed) return ST_MAKE(ST_LUASTR, lv);
                continue;
            }
        }
        if (c == '\\' && c1 == '\\' && (f & F_ZIG)) {
            paint(o, i, n, HL_STRING);                  /* \\ multi-line string line */
            return 0;
        }
        if (c == '"' || c == '\'' || c == '`') {
            int fl = 0;
            if (c == '\'') {
                if (f & F_RUST) { i = rust_quote(s, n, o, i); continue; }
                if ((f & F_GENERIC) || ((f & F_PRIME) && i > 0 && id_char(s[i - 1]))) {
                    ++i;
                    continue;
                }
            }
            if (c == '`') {
                if (f & F_TEMPLATE) fl = SF_ML;
                else if (f & F_BTRAW) fl = SF_ML | SF_RAW;
                else { ++i; continue; }
            }
            i = code_open_str(f, s, n, o, i, fl, &ns);
            if (ns) return ns;
            continue;
        }

        /* numbers */
        if (is_digit(c) || (c == '.' && is_digit(c1) && (i == 0 || !id_char(s[i - 1])))) {
            size_t e = scan_number(s, n, i, f);
            paint(o, i, e, HL_NUMBER);
            i = e;
            continue;
        }

        /* identifiers, keywords, prefixed strings */
        if (id_start(c) || (c == '$' && (f & F_DOLLARID))) {
            size_t e = i + 1;
            while (e < n && (id_char(s[e]) || (s[e] == '$' && (f & F_DOLLARID)))) ++e;
            if (e < n && (s[e] == '"' || s[e] == '\'' || s[e] == '#') &&
                (f & (F_PFXPY | F_PFXRS | F_PFXC))) {
                size_t r = prefixed_string(f, s, n, o, i, e, &ns);
                if (r) {
                    if (ns) return ns;
                    i = r;
                    continue;
                }
            }
            int cls = classify(d, s, n, i, &e, h, &hint);
            paint(o, i, e, cls);
            i = e;
            continue;
        }

        /* sigils */
        if (c == '@') {
            if ((f & F_CSHARP) && (c1 == '"' || (c1 == '$' && i + 2 < n && s[i + 2] == '"'))) {
                size_t q = c1 == '"' ? i + 1 : i + 2;   /* @"verbatim" */
                paint(o, i, q, HL_STRING);
                i = code_open_str(f & ~(unsigned)F_TRIPLE, s, n, o, q, SF_RAW | SF_ML, &ns);
                if (ns) return ns;
                continue;
            }
            if (id_start(c1) || (c1 == '@' && (f & F_ATVAR))) {
                size_t e = i + 1;
                if (s[e] == '@') ++e;
                while (e < n && (id_char(s[e]) ||
                                 ((f & F_DECOR) && s[e] == '.' && e + 1 < n && id_start(s[e + 1]))))
                    ++e;
                int cls = (f & F_DECOR) ? HL_META : (f & F_ATVAR) ? HL_VARIABLE
                        : (f & F_ATFN) ? HL_FUNCTION : HL_NONE;
                paint(o, i, e, cls);
                i = e;
                continue;
            }
        }
        if (c == '$') {
            if ((f & F_CSHARP) && (c1 == '"' || (c1 == '@' && i + 2 < n && s[i + 2] == '"'))) {
                size_t q = c1 == '"' ? i + 1 : i + 2;   /* $"interpolated" */
                paint(o, i, q, HL_STRING);
                i = code_open_str(f & ~(unsigned)F_TRIPLE, s, n, o, q,
                                  c1 == '@' ? SF_RAW | SF_ML : 0, &ns);
                if (ns) return ns;
                continue;
            }
            if ((f & F_DOLLARVAR) && (id_start(c1) || c1 == '$')) {
                size_t e = i + 1;
                while (e < n && (id_char(s[e]) || s[e] == '$')) ++e;
                paint(o, i, e, HL_VARIABLE);
                i = e;
                continue;
            }
        }
        if ((f & F_PHP) && c == '<' && c1 == '?') {
            size_t e = i + 2;
            while (e < n && is_alpha(s[e])) ++e;
            if (e == i + 2 && e < n && s[e] == '=') ++e;
            paint(o, i, e, HL_META);
            i = e;
            continue;
        }
        if ((f & F_PHP) && c == '?' && c1 == '>') {
            paint(o, i, i + 2, HL_META);
            i += 2;
            continue;
        }
        if ((f & F_RUBY) && c == ':' && id_start(c1) && (i == 0 || (s[i - 1] != ':' && !id_char(s[i - 1])))) {
            size_t e = i + 1;                           /* :symbol */
            while (e < n && id_char(s[e])) ++e;
            paint(o, i, e, HL_NUMBER);
            i = e;
            continue;
        }
        if (is_op(c) && !(f & F_GENERIC)) o[i] = HL_OPERATOR;
        ++i;
    }
    return 0;
}

/* ---- shell -------------------------------------------------------------------------------- */

/* FNV-1a, folded to fit a state argument. */
static int word_hash(const unsigned char* s, size_t n)
{
    unsigned h = 2166136261u;
    for (size_t k = 0; k < n; ++k) h = (h ^ s[k]) * 16777619u;
    return (int)(h & 0x3FFFFF);
}

/* $name ${name} $1 $? ... at s[i]: paints the reference and returns its end, or i when s[i]
 * starts no reference. mk (Makefile recipes) also takes $(VAR) and $@ $< $^. */
static size_t sh_dollar(const unsigned char* s, size_t n, unsigned char* o, size_t i, int mk)
{
    unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
    size_t e;
    if (c1 == '{' || (mk && c1 == '(')) {
        unsigned char open = c1, close = c1 == '{' ? '}' : ')';
        int depth = 0;
        for (e = i + 1; e < n; ++e) {
            if (s[e] == open) ++depth;
            else if (s[e] == close && --depth == 0) { ++e; break; }
        }
    } else if (id_start(c1)) {
        e = i + 2;
        while (e < n && id_char(s[e])) ++e;
    } else if (is_digit(c1) || in_set(c1, "?#@*$!-_") || (mk && in_set(c1, "<^%+|"))) {
        e = i + 2;
    } else {
        return i;
    }
    paint(o, i, e, HL_VARIABLE);
    return e;
}

/* Shell string body from s[i]; single = '...'. */
static size_t sh_str(const unsigned char* s, size_t n, unsigned char* o, size_t i, int single,
                     int* ns)
{
    unsigned char q = single ? '\'' : '"';
    while (i < n) {
        unsigned char c = s[i];
        if (c == q) { o[i] = HL_STRING; *ns = 0; return i + 1; }
        if (!single && c == '\\') {
            o[i++] = HL_STRING;
            if (i < n) o[i++] = HL_STRING;
            continue;
        }
        if (!single && c == '$' && i + 1 < n && s[i + 1] != '(') {
            size_t e = sh_dollar(s, n, o, i, 0);
            if (e > i) { i = e; continue; }
        }
        o[i++] = HL_STRING;
    }
    *ns = ST_MAKE(ST_STR, single);
    return n;
}

/* Ends a shell word. */
static int sh_stop(unsigned c)
{
    return is_space(c) || in_set(c, ";|&()<>\"'`$\\=");
}

static int lex_sh(int state, const unsigned char* s, size_t n, unsigned char* o, int mk)
{
    size_t i = 0;
    int cmd = 1;            /* the next word is in command position */
    int heredoc = -1;       /* delimiter hash of a heredoc opened on this line */
    int ns;

    if (ST_KIND(state) == ST_HEREDOC) {
        size_t a = skip_ws(s, n, 0), b = n;
        while (b > a && is_space(s[b - 1])) --b;
        if (word_hash(s + a, b - a) == ST_ARG(state)) {
            paint(o, a, b, HL_META);
            return 0;
        }
        paint(o, 0, n, HL_STRING);
        return state;
    }
    if (ST_KIND(state) == ST_STR) {
        i = sh_str(s, n, o, 0, ST_ARG(state) & 1, &ns);
        if (ns) return ns;
        cmd = 0;
    } else if (!mk && n >= 2 && s[0] == '#' && s[1] == '!') {
        paint(o, 0, n, HL_META);
        return 0;
    }

    while (i < n) {
        unsigned char c = s[i];
        unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
        if (is_space(c)) { ++i; continue; }
        /* # starts a comment only at the start of a word: not in $# ${#x} or a#b */
        if (c == '#' && (i == 0 || is_space(s[i - 1]) || in_set(s[i - 1], ";|&("))) {
            paint(o, i, n, HL_COMMENT);
            break;
        }
        if (c == '\\') { i += 2; continue; }
        if (c == '$') {
            if (!mk && c1 == '(') {
                size_t e = i + 2;
                if (e < n && s[e] == '(') ++e;
                paint(o, i, e, HL_OPERATOR);
                i = e;
                cmd = 1;
                continue;
            }
            size_t e = sh_dollar(s, n, o, i, mk);
            i = e > i ? e : i + 1;
            cmd = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            o[i] = HL_STRING;
            i = sh_str(s, n, o, i + 1, c == '\'', &ns);
            if (ns) return mk ? 0 : ns;
            cmd = 0;
            continue;
        }
        if (c == '`') {
            size_t e = i + 1;
            while (e < n && s[e] != '`') ++e;
            if (e < n) ++e;
            paint(o, i, e, HL_STRING);
            i = e;
            continue;
        }
        if (c == '<' && c1 == '<' && !mk) {
            if (i + 2 < n && s[i + 2] == '<') {         /* <<< here-string */
                paint(o, i, i + 3, HL_OPERATOR);
                i += 3;
                continue;
            }
            size_t j = i + 2;
            if (j < n && s[j] == '-') ++j;
            j = skip_ws(s, n, j);
            unsigned char q = 0;
            if (j < n && (s[j] == '\'' || s[j] == '"')) q = s[j++];
            size_t w = j;
            while (j < n && (id_char(s[j]) || s[j] == '-' || s[j] == '.')) ++j;
            if (j > w) {
                heredoc = word_hash(s + w, j - w);
                if (q && j < n && s[j] == q) ++j;
                paint(o, i, i + 2, HL_OPERATOR);
                paint(o, i + 2, j, HL_META);
                i = j;
                continue;
            }
            paint(o, i, i + 2, HL_OPERATOR);
            i += 2;
            continue;
        }
        if (in_set(c, ";|&()<>=!{}[]")) {
            if (in_set(c, ";|&<>=!")) o[i] = HL_OPERATOR;
            if (in_set(c, ";|&({")) cmd = 1;
            ++i;
            continue;
        }

        size_t e = i;
        while (e < n && !sh_stop(s[e])) ++e;
        if (e == i) { ++i; continue; }
        size_t len = e - i;
        int name = id_start(s[i]);
        for (size_t k = i; k < e && name; ++k) name = id_char(s[k]);
        int digits = 1;
        for (size_t k = i; k < e && digits; ++k) digits = is_digit(s[k]);

        if (name && cmd && e < n && s[e] == '=') {
            paint(o, i, e, HL_VARIABLE);                /* NAME=value */
        } else if (name && (cmd || eq_ci(s + i, len, "in")) && in_words(WORDS(SH_KW), s + i, len, 0)) {
            paint(o, i, e, HL_KEYWORD);
            cmd = 1;
            i = e;
            continue;
        } else if (name && e < n && s[e] == '(') {
            paint(o, i, e, HL_FUNCTION);                /* name() { ... } */
        } else if (cmd && in_words(WORDS(SH_BUILTIN), s + i, len, 0)) {
            paint(o, i, e, HL_FUNCTION);
        } else if (digits) {
            paint(o, i, e, HL_NUMBER);
        }
        cmd = 0;
        i = e;
    }
    if (heredoc >= 0) return ST_MAKE(ST_HEREDOC, heredoc);
    return 0;
}

/* ---- PowerShell --------------------------------------------------------------------------- */

static size_t ps_dollar(const unsigned char* s, size_t n, unsigned char* o, size_t i)
{
    unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
    size_t e;
    if (c1 == '{') {
        e = i + 2;
        while (e < n && s[e] != '}') ++e;
        if (e < n) ++e;
    } else if (id_start(c1)) {
        e = i + 2;                                      /* $name, $env:PATH */
        while (e < n && (id_char(s[e]) || (s[e] == ':' && e + 1 < n && id_start(s[e + 1])))) ++e;
    } else if (in_set(c1, "_?$^")) {
        e = i + 2;
    } else {
        return i;
    }
    paint(o, i, e, HL_VARIABLE);
    return e;
}

/* PowerShell string body; "..." uses ` escapes and expands $vars; '' and "" are doubled quotes. */
static size_t ps_str(const unsigned char* s, size_t n, unsigned char* o, size_t i, unsigned char q,
                     int* ns)
{
    while (i < n) {
        unsigned char c = s[i];
        if (c == q) {
            if (i + 1 < n && s[i + 1] == q) { paint(o, i, i + 2, HL_STRING); i += 2; continue; }
            o[i] = HL_STRING;
            *ns = 0;
            return i + 1;
        }
        if (q == '"' && c == '`') {
            o[i++] = HL_STRING;
            if (i < n) o[i++] = HL_STRING;
            continue;
        }
        if (q == '"' && c == '$') {
            size_t e = ps_dollar(s, n, o, i);
            if (e > i) { i = e; continue; }
        }
        o[i++] = HL_STRING;
    }
    *ns = ST_MAKE(ST_STR, q == '\'');
    return n;
}

static int lex_ps(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    size_t i = 0;
    int arg = ST_ARG(state), ns;

    if (ST_KIND(state) == ST_PSCMT) {
        size_t k = find(s, n, 0, "#>");
        if (k == n) { paint(o, 0, n, HL_COMMENT); return state; }
        paint(o, 0, k + 2, HL_COMMENT);
        i = k + 2;
    } else if (ST_KIND(state) == ST_STR) {
        unsigned char q = (arg & 1) ? '\'' : '"';
        if (arg & 2) {                                  /* here-string ends with "@ at col 0 */
            if (n >= 2 && s[0] == q && s[1] == '@') {
                paint(o, 0, 2, HL_STRING);
                i = 2;
            } else {
                paint(o, 0, n, HL_STRING);
                return state;
            }
        } else {
            i = ps_str(s, n, o, 0, q, &ns);
            if (ns) return ns;
        }
    }

    while (i < n) {
        unsigned char c = s[i];
        unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
        if (is_space(c)) { ++i; continue; }
        if (c == '<' && c1 == '#') {
            size_t k = find(s, n, i + 2, "#>");
            if (k == n) { paint(o, i, n, HL_COMMENT); return ST_MAKE(ST_PSCMT, 0); }
            paint(o, i, k + 2, HL_COMMENT);
            i = k + 2;
            continue;
        }
        if (c == '#' && (i == 0 || is_space(s[i - 1]) || in_set(s[i - 1], ";|({"))) {
            paint(o, i, n, HL_COMMENT);
            break;
        }
        if (c == '@' && (c1 == '"' || c1 == '\'') && skip_ws(s, n, i + 2) == n) {
            paint(o, i, n, HL_STRING);
            return ST_MAKE(ST_STR, (c1 == '\'') | 2);
        }
        if (c == '"' || c == '\'') {
            o[i] = HL_STRING;
            i = ps_str(s, n, o, i + 1, c, &ns);
            if (ns) return ns;
            continue;
        }
        if (c == '$') {
            size_t e = ps_dollar(s, n, o, i);
            i = e > i ? e : i + 1;
            continue;
        }
        if (c == '-' && is_alpha(c1) && (i == 0 || is_space(s[i - 1]) || s[i - 1] == '(')) {
            size_t e = i + 1;                           /* -Parameter or -eq */
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, in_words(WORDS(PS_OPS), s + i + 1, e - i - 1, 1) ? HL_OPERATOR : HL_PROPERTY);
            i = e;
            continue;
        }
        if (c == '[' && id_start(c1)) {                 /* [type] literal */
            size_t e = i + 1;
            while (e < n && (id_char(s[e]) || s[e] == '.')) ++e;
            if (e < n && (s[e] == ']' || s[e] == '[')) {
                paint(o, i + 1, e, HL_TYPE);
                i = e;
                continue;
            }
        }
        if (is_digit(c)) {
            size_t e = scan_number(s, n, i, 0);
            paint(o, i, e, HL_NUMBER);
            i = e;
            continue;
        }
        if (id_start(c)) {
            size_t e = i + 1;
            int dash = 0;
            while (e < n && id_char(s[e])) ++e;
            while (e + 1 < n && s[e] == '-' && is_alpha(s[e + 1])) {   /* Verb-Noun */
                dash = 1;
                e += 2;
                while (e < n && id_char(s[e])) ++e;
            }
            int cls = dash ? HL_FUNCTION
                    : in_words(WORDS(PS_KW), s + i, e - i, 1) ? HL_KEYWORD
                    : (e < n && s[e] == '(') ? HL_FUNCTION : HL_NONE;
            paint(o, i, e, cls);
            i = e;
            continue;
        }
        if (is_op(c)) o[i] = HL_OPERATOR;
        ++i;
    }
    return 0;
}

/* ---- JSON ----------------------------------------------------------------------------------- */

/* Quoted string at s[i] on one line, with backslash escapes; returns the end. */
static size_t quoted(const unsigned char* s, size_t n, size_t i)
{
    unsigned char q = s[i];
    size_t j = i + 1;
    while (j < n) {
        if (s[j] == '\\') { j += 2; continue; }
        if (s[j] == q) return j + 1;
        ++j;
    }
    return n;
}

static int lex_json(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    size_t i = 0;
    if (ST_KIND(state) == ST_BLOCK) {
        size_t k = find(s, n, 0, "*/");
        if (k == n) { paint(o, 0, n, HL_COMMENT); return state; }
        paint(o, 0, k + 2, HL_COMMENT);
        i = k + 2;
    }
    while (i < n) {
        unsigned char c = s[i];
        unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
        if (is_space(c)) { ++i; continue; }
        if (c == '/' && c1 == '/') { paint(o, i, n, HL_COMMENT); break; }
        if (c == '/' && c1 == '*') {
            size_t k = find(s, n, i + 2, "*/");
            if (k == n) { paint(o, i, n, HL_COMMENT); return ST_MAKE(ST_BLOCK, 1); }
            paint(o, i, k + 2, HL_COMMENT);
            i = k + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            size_t e = quoted(s, n, i), k = skip_ws(s, n, e);
            paint(o, i, e, k < n && s[k] == ':' ? HL_PROPERTY : HL_STRING);
            i = e;
            continue;
        }
        if (is_digit(c) || ((c == '-' || c == '+' || c == '.') && (is_digit(c1) || c1 == '.'))) {
            size_t e = scan_number(s, n, is_digit(c) ? i : i + 1, 0);
            paint(o, i, e, HL_NUMBER);
            i = e;
            continue;
        }
        if (id_start(c)) {
            size_t e = i + 1;
            while (e < n && id_char(s[e])) ++e;
            size_t k = skip_ws(s, n, e), len = e - i;
            int lit = eq_ci(s + i, len, "true") || eq_ci(s + i, len, "false") ||
                      eq_ci(s + i, len, "null") || (len == 8 && memcmp(s + i, "Infinity", 8) == 0) ||
                      (len == 3 && memcmp(s + i, "NaN", 3) == 0);
            paint(o, i, e, lit ? HL_NUMBER : (k < n && s[k] == ':') ? HL_PROPERTY : HL_NONE);
            i = e;
            continue;
        }
        ++i;
    }
    return 0;
}

/* ---- YAML / INI scalars --------------------------------------------------------------------- */

/* true/false/yes/no/null/~, a number, .inf/.nan. */
static int data_const(const unsigned char* s, size_t len)
{
    if (len == 0) return 0;
    if (in_words(WORDS(DATA_CONST), s, len, 1)) return 1;
    if (eq_ci(s, len, ".inf") || eq_ci(s, len, "-.inf") || eq_ci(s, len, ".nan")) return 1;
    size_t k = 0;
    if (s[k] == '-' || s[k] == '+') ++k;
    if (k >= len) return 0;
    if (!is_digit(s[k]) && !(s[k] == '.' && k + 1 < len && is_digit(s[k + 1]))) return 0;
    return scan_number(s, len, k, 0) == len;
}

/* YAML quoted scalar at s[i]: "..." with escapes, '...' with '' doubling. */
static size_t yaml_quoted(const unsigned char* s, size_t n, size_t i)
{
    unsigned char q = s[i];
    size_t j = i + 1;
    while (j < n) {
        if (q == '"' && s[j] == '\\') { j += 2; continue; }
        if (s[j] == q) {
            if (q == '\'' && j + 1 < n && s[j + 1] == '\'') { j += 2; continue; }
            return j + 1;
        }
        ++j;
    }
    return n;
}

static int lex_yaml(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    size_t ind = 0;
    while (ind < n && s[ind] == ' ') ++ind;
    if (ST_KIND(state) == ST_YAMLBLOCK) {
        /* block scalar: blank and more-indented lines belong to it */
        if (ind == n) return state;
        if (ind > (size_t)ST_ARG(state)) { paint(o, ind, n, HL_STRING); return state; }
    }
    size_t i = ind;
    int keypos = 1, flow = 0, block = 0;
    if (ind == 0 && n >= 3 && (starts_at(s, n, 0, "---") || starts_at(s, n, 0, "...")) &&
        (n == 3 || is_space(s[3]))) {
        paint(o, 0, 3, HL_META);
        i = 3;
    } else if (ind == 0 && n > 0 && s[0] == '%') {
        paint(o, 0, n, HL_META);                        /* %YAML directive */
        return 0;
    }
    while (i < n) {
        unsigned char c = s[i];
        if (is_space(c)) { ++i; continue; }
        if (c == '#' && (i == 0 || is_space(s[i - 1]))) { paint(o, i, n, HL_COMMENT); break; }
        if (keypos && (c == '-' || c == '?') && (i + 1 == n || is_space(s[i + 1]))) {
            o[i++] = HL_OPERATOR;                       /* "- item", "- key: v" */
            continue;
        }
        if (c == '"' || c == '\'') {
            size_t e = yaml_quoted(s, n, i), k = skip_ws(s, n, e);
            int key = keypos && k < n && s[k] == ':' && (k + 1 == n || is_space(s[k + 1]) || flow);
            paint(o, i, e, key ? HL_PROPERTY : HL_STRING);
            i = e;
            keypos = 0;
            if (key) { o[k] = HL_OPERATOR; i = k + 1; }
            continue;
        }
        if (c == '{' || c == '[') { ++flow; keypos = c == '{'; ++i; continue; }
        if (c == '}' || c == ']') { if (flow) --flow; ++i; continue; }
        if (c == ',' && flow) { keypos = 1; ++i; continue; }
        if ((c == '&' || c == '*') && i + 1 < n && !is_space(s[i + 1])) {
            size_t e = i + 1;                           /* &anchor *alias */
            while (e < n && !is_space(s[e]) && !(flow && in_set(s[e], ",]}"))) ++e;
            paint(o, i, e, HL_VARIABLE);
            i = e;
            continue;
        }
        if (c == '!') {
            size_t e = i + 1;                           /* !tag !!str */
            while (e < n && !is_space(s[e])) ++e;
            paint(o, i, e, HL_TYPE);
            i = e;
            keypos = 0;
            continue;
        }
        if (!keypos && (c == '|' || c == '>')) {
            size_t e = i + 1;
            while (e < n && (is_digit(s[e]) || s[e] == '-' || s[e] == '+')) ++e;
            size_t k = skip_ws(s, n, e);
            if (k == n || s[k] == '#') {
                paint(o, i, e, HL_OPERATOR);
                block = 1;
                i = e;
                continue;
            }
        }

        /* plain scalar, which is a key when ": " follows */
        size_t e = i;
        int colon = 0;
        while (e < n) {
            unsigned char d = s[e];
            if (d == ':' && (e + 1 == n || is_space(s[e + 1]) || (flow && in_set(s[e + 1], ",]}")))) {
                colon = 1;
                break;
            }
            if (d == '#' && e > i && is_space(s[e - 1])) break;
            if (flow && in_set(d, ",[]{}")) break;
            ++e;
        }
        size_t te = e;
        while (te > i && is_space(s[te - 1])) --te;
        if (colon && keypos) {
            paint(o, i, te, HL_PROPERTY);
            o[e] = HL_OPERATOR;
            i = e + 1;
            keypos = 0;
            continue;
        }
        if (data_const(s + i, te - i)) paint(o, i, te, HL_NUMBER);
        i = e > i ? e : i + 1;
        keypos = 0;
    }
    if (block) return ST_MAKE(ST_YAMLBLOCK, ind > 0xFFFFF ? 0xFFFFF : ind);
    return 0;
}

/* ---- TOML / INI ----------------------------------------------------------------------------- */

static int toml_values(const unsigned char* s, size_t n, unsigned char* o, size_t i)
{
    int keypos = 0, table = 0, ns;
    while (i < n) {
        unsigned char c = s[i];
        if (is_space(c)) { ++i; continue; }
        if (c == '#') { paint(o, i, n, HL_COMMENT); return 0; }
        if (c == '"' || c == '\'') {
            size_t a = i;
            int st = c == '\'' ? (1 | SF_RAW) : 0;
            if (i + 2 < n && s[i + 1] == c && s[i + 2] == c) {
                st |= SF_TRIPLE | SF_ML;
                paint(o, i, i + 3, HL_STRING);
                i += 3;
            } else {
                o[i++] = HL_STRING;
            }
            i = code_str(s, n, o, i, st, &ns);
            if (ns) return ns;
            size_t k = skip_ws(s, n, i);
            if (keypos && k < n && s[k] == '=') paint(o, a, i, HL_PROPERTY);
            keypos = 0;
            continue;
        }
        if (c == '{') { ++table; keypos = 1; ++i; continue; }
        if (c == '}') { if (table) --table; ++i; continue; }
        if (c == ',') { keypos = table > 0; ++i; continue; }
        if (c == '=') { o[i++] = HL_OPERATOR; continue; }
        if (is_digit(c) || ((c == '+' || c == '-') && i + 1 < n && is_digit(s[i + 1]))) {
            size_t e = i + 1;                           /* numbers and dates */
            while (e < n && (id_char(s[e]) || in_set(s[e], ".:+-"))) ++e;
            paint(o, i, e, HL_NUMBER);
            i = e;
            keypos = 0;
            continue;
        }
        if (id_char(c) || c == '-') {
            size_t e = i + 1;
            while (e < n && (id_char(s[e]) || s[e] == '-' || s[e] == '.')) ++e;
            size_t k = skip_ws(s, n, e), len = e - i;
            if (keypos && k < n && s[k] == '=') paint(o, i, e, HL_PROPERTY);
            else if (eq_ci(s + i, len, "true") || eq_ci(s + i, len, "false") ||
                     eq_ci(s + i, len, "inf") || eq_ci(s + i, len, "nan"))
                paint(o, i, e, HL_NUMBER);
            i = e;
            keypos = 0;
            continue;
        }
        ++i;
    }
    return 0;
}

static int lex_conf(int toml, int state, const unsigned char* s, size_t n, unsigned char* o)
{
    int ns;
    if (toml && ST_KIND(state) == ST_STR) {
        size_t i = code_str(s, n, o, 0, ST_ARG(state) & SF_MASK, &ns);
        if (ns) return ns;
        return toml_values(s, n, o, i);
    }
    size_t i = skip_ws(s, n, 0);
    if (i >= n) return 0;
    if (s[i] == '#' || (!toml && s[i] == ';')) { paint(o, i, n, HL_COMMENT); return 0; }
    if (s[i] == '[') {
        size_t e = n;
        while (e > i && s[e - 1] != ']') --e;
        if (e == i) e = n;
        paint(o, i, e, HL_HEADING);
        size_t k = skip_ws(s, n, e);
        if (k < n && (s[k] == '#' || s[k] == ';')) paint(o, k, n, HL_COMMENT);
        return 0;
    }
    /* key up to the first = (or : in INI) outside quotes */
    size_t k = i;
    unsigned char q = 0;
    while (k < n) {
        unsigned char c = s[k];
        if (q) { if (c == q) q = 0; }
        else if (toml && (c == '"' || c == '\'')) q = c;
        else if (c == '=' || (!toml && c == ':')) break;
        else if (toml && (c == '#' || c == '[' || c == '{' || c == ',')) { k = n; break; }
        ++k;
    }
    if (k < n) {
        size_t ke = k;
        while (ke > i && is_space(s[ke - 1])) --ke;
        paint(o, i, ke, HL_PROPERTY);
        o[k] = HL_OPERATOR;
        i = k + 1;
    } else if (!toml) {
        return 0;
    }
    if (toml) return toml_values(s, n, o, i);

    /* INI value: a trailing " ;comment", then a quoted, constant or plain value */
    size_t v = skip_ws(s, n, i), e = n;
    for (size_t j = v; j < n; ++j)
        if ((s[j] == ';' || s[j] == '#') && j > v && is_space(s[j - 1])) {
            paint(o, j, n, HL_COMMENT);
            e = j;
            break;
        }
    while (e > v && is_space(s[e - 1])) --e;
    if (e > v + 1 && (s[v] == '"' || s[v] == '\'') && s[e - 1] == s[v]) paint(o, v, e, HL_STRING);
    else if (data_const(s + v, e - v)) paint(o, v, e, HL_NUMBER);
    return 0;
}

/* ---- diff --------------------------------------------------------------------------------- */

static int lex_diff(const unsigned char* s, size_t n, unsigned char* o)
{
    static const char* const META_PREFIX[] = {
        "diff ", "index ", "Index: ", "new file mode", "deleted file mode", "similarity index",
        "dissimilarity index", "rename from", "rename to", "copy from", "copy to", "old mode",
        "new mode", "Binary files", "Only in ", "====", "*** "
    };
    if (n == 0) return 0;
    if (starts_at(s, n, 0, "+++ ") || starts_at(s, n, 0, "--- ") ||
        (n == 3 && (starts_at(s, n, 0, "+++") || starts_at(s, n, 0, "---")))) {
        paint(o, 0, n, HL_META);
        return 0;
    }
    if (starts_at(s, n, 0, "@@")) {
        size_t k = find(s, n, 2, "@@");
        paint(o, 0, k < n ? k + 2 : n, HL_HEADING);
        return 0;
    }
    if (s[0] == '+' || s[0] == '>') { paint(o, 0, n, HL_ADD); return 0; }
    if (s[0] == '-' || s[0] == '<') { paint(o, 0, n, HL_DEL); return 0; }
    if (s[0] == '\\') { paint(o, 0, n, HL_COMMENT); return 0; }   /* \ No newline at end */
    for (size_t k = 0; k < sizeof META_PREFIX / sizeof META_PREFIX[0]; ++k)
        if (starts_at(s, n, 0, META_PREFIX[k])) { paint(o, 0, n, HL_META); return 0; }
    return 0;
}

/* ---- HTML / XML ----------------------------------------------------------------------------- */

static int lex_html(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    enum { TEXT, TAG, COMMENT, RAW };
    int kind = ST_KIND(state), arg = ST_ARG(state);
    int mode = TEXT, q = 0, raw = 0, after_eq = 0;
    size_t i = 0;

    if (kind == ST_HTMLCMT) mode = COMMENT;
    else if (kind == ST_TAG) { mode = TAG; q = arg & 3; raw = (arg >> 2) & 3; }
    else if (kind == ST_RAWTEXT && (arg & 3) && (arg & 3) < 3) { mode = RAW; raw = arg & 3; }
    if (q == 3) q = 0;
    if (raw == 3) raw = 0;

    while (i < n) {
        if (mode == COMMENT) {
            size_t k = find(s, n, i, "-->");
            if (k == n) { paint(o, i, n, HL_COMMENT); return ST_MAKE(ST_HTMLCMT, 0); }
            paint(o, i, k + 3, HL_COMMENT);
            i = k + 3;
            mode = TEXT;
            continue;
        }
        if (mode == RAW) {
            /* <script>/<style> bodies stay plain up to their closing tag */
            size_t k = find_ci(s, n, i, raw == 1 ? "</script" : "</style");
            if (k == n) return ST_MAKE(ST_RAWTEXT, raw);
            i = k;
            mode = TEXT;
            raw = 0;
            continue;
        }
        unsigned char c = s[i];
        if (mode == TAG) {
            if (q) {
                unsigned char qc = q == 1 ? '"' : '\'';
                size_t k = i;
                while (k < n && s[k] != qc) ++k;
                if (k == n) { paint(o, i, n, HL_STRING); return ST_MAKE(ST_TAG, q | (raw << 2)); }
                paint(o, i, k + 1, HL_STRING);
                i = k + 1;
                q = 0;
                continue;
            }
            if (is_space(c)) { ++i; continue; }
            if (c == '>') { o[i++] = HL_OPERATOR; mode = raw ? RAW : TEXT; continue; }
            if ((c == '/' || c == '?') && i + 1 < n && s[i + 1] == '>') {
                paint(o, i, i + 2, HL_OPERATOR);
                i += 2;
                mode = TEXT;
                raw = 0;
                continue;
            }
            if (c == '=') { o[i++] = HL_OPERATOR; after_eq = 1; continue; }
            if (c == '"' || c == '\'') {
                o[i++] = HL_STRING;
                q = c == '"' ? 1 : 2;
                after_eq = 0;
                continue;
            }
            size_t e = i;
            while (e < n && !is_space(s[e]) && !in_set(s[e], "=>\"'") &&
                   !(s[e] == '/' && e + 1 < n && s[e + 1] == '>'))
                ++e;
            if (e == i) e = i + 1;
            paint(o, i, e, after_eq ? HL_STRING : HL_PROPERTY);
            after_eq = 0;
            i = e;
            continue;
        }

        /* text */
        if (c == '<') {
            if (starts_at(s, n, i, "<!--")) {
                paint(o, i, i + 4, HL_COMMENT);
                i += 4;
                mode = COMMENT;
                continue;
            }
            if (i + 1 < n && (s[i + 1] == '!' || s[i + 1] == '?')) {
                size_t k = i;                           /* <!DOCTYPE>, <?xml ?> */
                while (k < n && s[k] != '>') ++k;
                if (k < n) ++k;
                paint(o, i, k, HL_META);
                i = k;
                continue;
            }
            size_t j = i + 1;
            int closing = 0;
            if (j < n && s[j] == '/') { closing = 1; ++j; }
            if (j < n && is_alpha(s[j])) {
                size_t e = j;
                while (e < n && (id_char(s[e]) || in_set(s[e], ":-."))) ++e;
                paint(o, i, j, HL_OPERATOR);
                paint(o, j, e, HL_VARIABLE);
                raw = 0;
                if (!closing && eq_ci(s + j, e - j, "script")) raw = 1;
                else if (!closing && eq_ci(s + j, e - j, "style")) raw = 2;
                mode = TAG;
                after_eq = 0;
                i = e;
                continue;
            }
        }
        if (c == '&') {
            size_t e = i + 1;
            while (e < n && (is_alpha(s[e]) || is_digit(s[e]) || s[e] == '#')) ++e;
            if (e > i + 1 && e < n && s[e] == ';') {
                paint(o, i, e + 1, HL_NUMBER);
                i = e + 1;
                continue;
            }
        }
        ++i;
    }
    if (mode == COMMENT) return ST_MAKE(ST_HTMLCMT, 0);
    if (mode == TAG) return ST_MAKE(ST_TAG, q | (raw << 2));
    if (mode == RAW) return ST_MAKE(ST_RAWTEXT, raw);
    return 0;
}

/* ---- CSS / SCSS / Less ---------------------------------------------------------------------- */

/* Does the statement from s[k] open a block ({ before ; or })? Then "a:hover" is a selector. */
static int css_opens_block(const unsigned char* s, size_t n, size_t k)
{
    for (; k < n; ++k) {
        if (s[k] == '{') return 1;
        if (s[k] == ';' || s[k] == '}') return 0;
    }
    return 0;
}

static int lex_css(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    int kind = ST_KIND(state), arg = ST_ARG(state);
    int depth = arg >> 1, val = arg & 1;
    size_t i = 0;
    int stmt = !val;

    if (kind == ST_BLOCK) {
        size_t k = find(s, n, 0, "*/");
        if (k == n) { paint(o, 0, n, HL_COMMENT); return state; }
        paint(o, 0, k + 2, HL_COMMENT);
        i = k + 2;
    }
    while (i < n) {
        unsigned char c = s[i];
        unsigned char c1 = i + 1 < n ? s[i + 1] : 0;
        if (is_space(c)) { ++i; continue; }
        if (c == '/' && c1 == '*') {
            size_t k = find(s, n, i + 2, "*/");
            if (k == n) {
                paint(o, i, n, HL_COMMENT);
                return ST_MAKE(ST_BLOCK, (depth << 1) | val);
            }
            paint(o, i, k + 2, HL_COMMENT);
            i = k + 2;
            continue;
        }
        if (c == '/' && c1 == '/' && (i == 0 || is_space(s[i - 1]) || in_set(s[i - 1], ";{}"))) {
            paint(o, i, n, HL_COMMENT);                 /* SCSS/Less line comment */
            break;
        }
        if (c == '{') { if (depth < 4096) ++depth; stmt = 1; val = 0; ++i; continue; }
        if (c == '}') { if (depth) --depth; stmt = 1; val = 0; ++i; continue; }
        if (c == ';') { stmt = 1; val = 0; ++i; continue; }
        if (c == '@' && id_start(c1)) {
            size_t e = i + 1;                           /* @media, @import, ... */
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, HL_META);
            stmt = 0;
            val = 1;
            i = e;
            continue;
        }
        if (stmt) {
            stmt = 0;
            if (depth > 0 || c == '$' || (c == '-' && c1 == '-')) {
                size_t e = i;                           /* property: value */
                while (e < n && (id_char(s[e]) || s[e] == '-' || s[e] == '$')) ++e;
                size_t k = skip_ws(s, n, e);
                if (e > i && k < n && s[k] == ':' && !css_opens_block(s, n, k)) {
                    paint(o, i, e, c == '$' ? HL_VARIABLE : HL_PROPERTY);
                    o[k] = HL_OPERATOR;
                    i = k + 1;
                    val = 1;
                    continue;
                }
            }
        }
        if (val) {
            if (c == '"' || c == '\'') {
                size_t e = quoted(s, n, i);
                paint(o, i, e, HL_STRING);
                i = e;
            } else if (c == '#' && is_hex(c1)) {
                size_t e = i + 1;                       /* #fff colour */
                while (e < n && id_char(s[e])) ++e;
                paint(o, i, e, HL_NUMBER);
                i = e;
            } else if ((is_digit(c) || (in_set(c, "-+.") && (is_digit(c1) || (c1 == '.' && i + 2 < n && is_digit(s[i + 2]))))) &&
                       (i == 0 || (!id_char(s[i - 1]) && s[i - 1] != '-'))) {
                size_t e = i + 1;                       /* 12px 1.5em -2% */
                while (e < n && (is_digit(s[e]) || s[e] == '.')) ++e;
                while (e < n && (is_alpha(s[e]) || s[e] == '%')) ++e;
                paint(o, i, e, HL_NUMBER);
                i = e;
            } else if (c == '!' && id_start(c1)) {
                size_t e = i + 1;                       /* !important */
                while (e < n && id_char(s[e])) ++e;
                paint(o, i, e, HL_KEYWORD);
                i = e;
            } else if (c == '$') {
                size_t e = i + 1;
                while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
                paint(o, i, e, HL_VARIABLE);
                i = e;
            } else if (id_start(c) || c == '-') {
                size_t e = i + 1;
                while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
                if (e < n && s[e] == '(') {
                    paint(o, i, e, HL_FUNCTION);
                    if (eq_ci(s + i, e - i, "url") && e + 1 < n && s[e + 1] != '"' && s[e + 1] != '\'') {
                        size_t k = e + 1;               /* url(unquoted) */
                        while (k < n && s[k] != ')') ++k;
                        paint(o, e + 1, k, HL_STRING);
                        e = k;
                    }
                }
                i = e;
            } else {
                ++i;
            }
            continue;
        }

        /* selector */
        if ((c == '.' || c == '#') && (id_start(c1) || c1 == '-')) {
            size_t e = i + 1;                           /* .class #id */
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, HL_TYPE);
            i = e;
        } else if (c == ':') {
            size_t e = i + 1;                           /* :hover ::before */
            if (e < n && s[e] == ':') ++e;
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, HL_KEYWORD);
            i = e;
        } else if (c == '[') {
            size_t e = i + 1;                           /* [attr="value"] */
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i + 1, e, HL_PROPERTY);
            while (e < n && s[e] != ']') {
                if (s[e] == '"' || s[e] == '\'') {
                    size_t k = quoted(s, n, e);
                    paint(o, e, k, HL_STRING);
                    e = k;
                } else {
                    ++e;
                }
            }
            i = e;
        } else if (c == '$') {
            size_t e = i + 1;
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, HL_VARIABLE);
            i = e;
        } else if (in_set(c, ">+~&*")) {
            o[i++] = HL_OPERATOR;
        } else if (id_start(c)) {
            size_t e = i + 1;                           /* element names, like HTML tags */
            while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
            paint(o, i, e, HL_VARIABLE);
            i = e;
        } else {
            ++i;
        }
    }
    return (depth || val) ? ST_MAKE(0, (depth << 1) | val) : 0;
}

/* ---- Markdown ------------------------------------------------------------------------------- */

static int lex_md(const unsigned char* s, size_t n, unsigned char* o)
{
    size_t i = skip_ws(s, n, 0);
    if (i >= n) return 0;
    unsigned char c = s[i];
    if (c == '#') {
        size_t k = i;
        while (k < n && s[k] == '#') ++k;
        if (k - i <= 6 && (k == n || is_space(s[k]))) { paint(o, i, n, HL_HEADING); return 0; }
    }
    if (c == '>') { paint(o, i, n, HL_COMMENT); return 0; }
    if (starts_at(s, n, i, "```") || starts_at(s, n, i, "~~~")) { paint(o, i, n, HL_META); return 0; }
    if (c == '-' || c == '*' || c == '_') {             /* thematic break --- *** ___ */
        size_t cnt = 0, k;
        for (k = i; k < n && (s[k] == c || is_space(s[k])); ++k) cnt += s[k] == c;
        if (k == n && cnt >= 3) { paint(o, i, n, HL_META); return 0; }
    }
    if (in_set(c, "-*+") && i + 1 < n && is_space(s[i + 1])) {
        o[i] = HL_OPERATOR;
        i += 2;
    } else if (is_digit(c)) {
        size_t k = i;
        while (k < n && is_digit(s[k])) ++k;
        if (k < n && (s[k] == '.' || s[k] == ')') && (k + 1 == n || is_space(s[k + 1]))) {
            paint(o, i, k + 1, HL_OPERATOR);
            i = k + 1;
        }
    }
    i = skip_ws(s, n, i);
    if (i + 2 < n && s[i] == '[' && in_set(s[i + 1], " xX") && s[i + 2] == ']') {
        paint(o, i, i + 3, HL_OPERATOR);                /* task box */
        i += 3;
    }

    while (i < n) {
        c = s[i];
        if (c == '\\') { i += 2; continue; }
        if (c == '`') {
            size_t r = i;
            while (r < n && s[r] == '`') ++r;
            size_t run = r - i, k = r, end = 0;
            while (k < n) {                             /* closing run of the same length */
                if (s[k] != '`') { ++k; continue; }
                size_t m = k;
                while (m < n && s[m] == '`') ++m;
                if (m - k == run) { end = m; break; }
                k = m;
            }
            if (end) { paint(o, i, end, HL_STRING); i = end; }
            else i = r;
            continue;
        }
        if ((c == '*' || c == '_') && i + 1 < n && s[i + 1] == c) {
            size_t k = i + 2;                           /* **bold** */
            while (k + 1 < n && !(s[k] == c && s[k + 1] == c)) ++k;
            if (k + 1 < n && k > i + 2) { paint(o, i, k + 2, HL_KEYWORD); i = k + 2; }
            else i += 2;
            continue;
        }
        if (c == ']' && i + 1 < n && s[i + 1] == '(') {
            size_t k = i + 2;                           /* [text](url) */
            while (k < n && s[k] != ')') ++k;
            if (k < n) { paint(o, i + 2, k, HL_STRING); i = k + 1; continue; }
        }
        if (c == '<' && (starts_at(s, n, i + 1, "http://") || starts_at(s, n, i + 1, "https://"))) {
            size_t k = i;
            while (k < n && s[k] != '>') ++k;
            if (k < n) { paint(o, i, k + 1, HL_STRING); i = k + 1; continue; }
        }
        ++i;
    }
    return 0;
}

/* ---- Makefile ------------------------------------------------------------------------------- */

/* Make text s[a..b): $(refs) as variables, # comments, everything else as cls. */
static void mk_tokens(const unsigned char* s, size_t n, unsigned char* o, size_t a, size_t b, int cls)
{
    size_t i = a;
    while (i < b) {
        unsigned char c = s[i];
        if (c == '#' && (i == 0 || s[i - 1] != '\\')) { paint(o, i, n, HL_COMMENT); return; }
        if (c == '$') {
            size_t e = sh_dollar(s, n, o, i, 1);
            if (e > i) { i = e; continue; }
        }
        if (!is_space(c)) o[i] = (unsigned char)cls;
        ++i;
    }
}

static int lex_make(const unsigned char* s, size_t n, unsigned char* o)
{
    if (n > 0 && s[0] == '\t') {                        /* recipe: shell */
        lex_sh(0, s + 1, n - 1, o + 1, 1);
        return 0;
    }
    size_t i = skip_ws(s, n, 0);
    if (i >= n) return 0;
    if (s[i] == '#') { paint(o, i, n, HL_COMMENT); return 0; }

    size_t e = i;
    while (e < n && (id_char(s[e]) || s[e] == '-')) ++e;
    if (e > i && (e == n || is_space(s[e])) && in_words(WORDS(MAKE_KW), s + i, e - i, 0)) {
        paint(o, i, e, HL_KEYWORD);
        i = skip_ws(s, n, e);
    }

    /* first = or : outside $( ) decides between an assignment and a rule */
    size_t k = i;
    int depth = 0;
    while (k < n) {
        unsigned char c = s[k];
        if (c == '$' && k + 1 < n && (s[k + 1] == '(' || s[k + 1] == '{')) { ++depth; k += 2; continue; }
        if (depth && (c == ')' || c == '}')) --depth;
        else if (!depth && (c == '=' || c == ':' || c == '#')) break;
        ++k;
    }
    if (k >= n || s[k] == '#') {
        mk_tokens(s, n, o, i, n, HL_NONE);
        return 0;
    }
    int assign = s[k] == '=' || (k + 1 < n && s[k + 1] == '=') ||
                 (k + 2 < n && s[k + 1] == ':' && s[k + 2] == '=');
    if (assign) {
        size_t ne = k, oe = k;
        if (s[k] == '=' && ne > i && in_set(s[ne - 1], "?+!")) --ne;       /* ?= += != */
        while (oe < n && in_set(s[oe], ":=")) ++oe;
        size_t te = ne;
        while (te > i && is_space(s[te - 1])) --te;
        mk_tokens(s, n, o, i, te, HL_PROPERTY);
        paint(o, ne, oe, HL_OPERATOR);
        mk_tokens(s, n, o, oe, n, HL_NONE);
    } else {
        mk_tokens(s, n, o, i, k, s[i] == '.' ? HL_META : HL_FUNCTION);      /* targets */
        size_t oe = k + 1;
        if (oe < n && s[oe] == ':') ++oe;
        paint(o, k, oe, HL_OPERATOR);
        mk_tokens(s, n, o, oe, n, HL_NONE);
    }
    return 0;
}

/* ---- Dockerfile ----------------------------------------------------------------------------- */

static int lex_docker(int state, const unsigned char* s, size_t n, unsigned char* o)
{
    int cont = ST_KIND(state) == ST_CONT;
    size_t i = skip_ws(s, n, 0);
    if (i >= n) return cont ? state : 0;
    if (s[i] == '#') { paint(o, i, n, HL_COMMENT); return cont ? state : 0; }

    int from = 0;
    if (!cont) {
        size_t e = i;
        while (e < n && is_alpha(s[e])) ++e;
        if (e > i && in_words(WORDS(DOCKER_KW), s + i, e - i, 1)) {
            paint(o, i, e, HL_KEYWORD);
            from = eq_ci(s + i, e - i, "from");
            i = e;
        }
    }
    for (;;) {                                          /* --flag=value */
        i = skip_ws(s, n, i);
        if (!(i + 1 < n && s[i] == '-' && s[i + 1] == '-')) break;
        size_t e = i;
        while (e < n && !is_space(s[e]) && s[e] != '=') ++e;
        paint(o, i, e, HL_PROPERTY);
        if (e < n && s[e] == '=') {
            o[e++] = HL_OPERATOR;
            while (e < n && !is_space(s[e])) ++e;
        }
        i = e;
    }
    if (i < n) lex_sh(0, s + i, n - i, o + i, 0);
    if (from) {
        for (size_t k = i; k + 2 <= n; ++k)             /* FROM image AS name */
            if ((k == 0 || is_space(s[k - 1])) && eq_ci(s + k, 2, "as") &&
                (k + 2 == n || is_space(s[k + 2])))
                paint(o, k, k + 2, HL_KEYWORD);
    }
    size_t b = n;
    while (b > 0 && is_space(s[b - 1])) --b;
    return (b > 0 && s[b - 1] == '\\') ? ST_MAKE(ST_CONT, 0) : 0;
}

/* ---- public API ------------------------------------------------------------------------------ */

typedef struct {
    const char* name;
    int         lang;
} Alias;

static const Alias ALIASES[] = {
    { "c", L_C }, { "h", L_C }, { "objc", L_C }, { "objective-c", L_C },
    { "cpp", L_CPP }, { "c++", L_CPP }, { "cc", L_CPP }, { "cxx", L_CPP }, { "hpp", L_CPP },
    { "hxx", L_CPP }, { "hh", L_CPP }, { "cuda", L_CPP },
    { "csharp", L_CSHARP }, { "c#", L_CSHARP }, { "cs", L_CSHARP },
    { "java", L_JAVA }, { "groovy", L_JAVA }, { "gradle", L_JAVA },
    { "javascript", L_JS }, { "js", L_JS }, { "jsx", L_JS }, { "mjs", L_JS }, { "cjs", L_JS },
    { "node", L_JS }, { "dataviewjs", L_JS },
    { "typescript", L_TS }, { "ts", L_TS }, { "tsx", L_TS }, { "mts", L_TS }, { "cts", L_TS },
    { "rust", L_RUST }, { "rs", L_RUST },
    { "go", L_GO }, { "golang", L_GO },
    { "swift", L_SWIFT },
    { "kotlin", L_KOTLIN }, { "kt", L_KOTLIN }, { "kts", L_KOTLIN }, { "scala", L_KOTLIN },
    { "php", L_PHP },
    { "python", L_PYTHON }, { "py", L_PYTHON }, { "python3", L_PYTHON }, { "py3", L_PYTHON },
    { "ruby", L_RUBY }, { "rb", L_RUBY },
    { "lua", L_LUA },
    { "sql", L_SQL }, { "mysql", L_SQL }, { "postgresql", L_SQL }, { "postgres", L_SQL },
    { "psql", L_SQL }, { "pgsql", L_SQL }, { "sqlite", L_SQL }, { "plsql", L_SQL },
    { "tsql", L_SQL }, { "mssql", L_SQL }, { "dataview", L_SQL },
    { "r", L_R },
    { "haskell", L_HASKELL }, { "hs", L_HASKELL },
    { "zig", L_ZIG },
    { "bash", L_BASH }, { "sh", L_BASH }, { "shell", L_BASH }, { "zsh", L_BASH },
    { "ksh", L_BASH }, { "console", L_BASH }, { "shellsession", L_BASH },
    { "powershell", L_POWERSHELL }, { "ps1", L_POWERSHELL }, { "pwsh", L_POWERSHELL },
    { "ps", L_POWERSHELL }, { "psm1", L_POWERSHELL },
    { "json", L_JSON }, { "jsonc", L_JSON }, { "json5", L_JSON }, { "geojson", L_JSON },
    { "yaml", L_YAML }, { "yml", L_YAML },
    { "toml", L_TOML },
    { "ini", L_INI }, { "cfg", L_INI }, { "conf", L_INI }, { "properties", L_INI },
    { "dosini", L_INI }, { "editorconfig", L_INI }, { "env", L_INI }, { "dotenv", L_INI },
    { "diff", L_DIFF }, { "patch", L_DIFF }, { "udiff", L_DIFF },
    { "html", L_HTML }, { "htm", L_HTML }, { "xml", L_HTML }, { "svg", L_HTML },
    { "xhtml", L_HTML }, { "vue", L_HTML }, { "xsl", L_HTML }, { "plist", L_HTML },
    { "css", L_CSS }, { "scss", L_CSS }, { "less", L_CSS },
    { "markdown", L_MARKDOWN }, { "md", L_MARKDOWN }, { "mdx", L_MARKDOWN },
    { "dockerfile", L_DOCKERFILE }, { "docker", L_DOCKERFILE }, { "containerfile", L_DOCKERFILE },
    { "makefile", L_MAKEFILE }, { "make", L_MAKEFILE }, { "mk", L_MAKEFILE }, { "mak", L_MAKEFILE },
    /* explicitly unhighlighted */
    { "text", 0 }, { "txt", 0 }, { "plain", 0 }, { "plaintext", 0 }, { "none", 0 },
    { "nohighlight", 0 }, { "output", 0 }, { "log", 0 }, { "raw", 0 }, { "query", 0 },
    { "mermaid", 0 }, { "math", 0 }, { "latex", 0 }, { "tex", 0 },
};

int codehl_lang(const char* info, size_t n)
{
    char w[32];
    size_t i = 0, k = 0;
    if (!info) return 0;
    while (i < n && (is_space((unsigned char)info[i]) || info[i] == '{' || info[i] == '.')) ++i;
    while (i < n) {
        unsigned char c = (unsigned char)info[i];
        if (c == 0 || is_space(c) || c == '{' || c == '}' || c == ',') break;
        if (k >= sizeof w - 1) return L_GENERIC;
        w[k++] = (char)to_lower(c);
        ++i;
    }
    if (k == 0) return 0;
    w[k] = 0;
    for (size_t a = 0; a < sizeof ALIASES / sizeof ALIASES[0]; ++a)
        if (strcmp(ALIASES[a].name, w) == 0) return ALIASES[a].lang;
    if (k > 3 && memcmp(w, "ad-", 3) == 0) return 0;   /* Obsidian admonitions hold prose */
    return L_GENERIC;
}

int codehl_line(int lang, int state, const char* str, size_t n, unsigned char* out)
{
    const unsigned char* s = (const unsigned char*)str;
    if (!out || (!s && n)) return 0;
    if (n) memset(out, HL_NONE, n);
    if (!s) s = (const unsigned char*)"";
    if (lang >= L_C && lang <= L_GENERIC) return lex_code(lang, state, s, n, out);
    switch (lang) {
    case L_BASH:       return lex_sh(state, s, n, out, 0);
    case L_POWERSHELL: return lex_ps(state, s, n, out);
    case L_JSON:       return lex_json(state, s, n, out);
    case L_YAML:       return lex_yaml(state, s, n, out);
    case L_TOML:       return lex_conf(1, state, s, n, out);
    case L_INI:        return lex_conf(0, state, s, n, out);
    case L_DIFF:       return lex_diff(s, n, out);
    case L_HTML:       return lex_html(state, s, n, out);
    case L_CSS:        return lex_css(state, s, n, out);
    case L_MARKDOWN:   return lex_md(s, n, out);
    case L_DOCKERFILE: return lex_docker(state, s, n, out);
    case L_MAKEFILE:   return lex_make(s, n, out);
    default:           return 0;
    }
}
