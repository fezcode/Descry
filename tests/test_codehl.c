/* Tests for the fenced-code syntax highlighter (src/codehl.c). */
#include "../src/codehl.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned char out[4096];
static const char*   cur;          /* line last lexed */
static int           failures;

/* Lex one line, returning the state for the next. out[] is pre-filled with a sentinel so
 * bytes the lexer forgot to write show up. */
static int hl(int lang, int state, const char* line)
{
    size_t n = strlen(line);
    assert(n < sizeof out);
    memset(out, 0xEE, sizeof out);
    cur = line;
    return codehl_line(lang, state, line, n, out);
}

/* Offset of the first occurrence of needle in the current line (it must occur). */
static size_t at(const char* needle)
{
    const char* p = strstr(cur, needle);
    if (!p) {
        fprintf(stderr, "needle \"%s\" not in \"%s\"\n", needle, cur);
        assert(p);
    }
    return (size_t)(p - cur);
}

static void expect_at(int line, size_t off, int want)
{
    if (out[off] != want) {
        fprintf(stderr, "test_codehl.c:%d: \"%s\" byte %zu ('%c'): got %d, want %d\n",
                line, cur, off, cur[off], out[off], want);
        ++failures;
    }
}

static void expect_state(int line, int got, int nonzero)
{
    if ((got != 0) != nonzero) {
        fprintf(stderr, "test_codehl.c:%d: \"%s\": state %d, want %s\n",
                line, cur, got, nonzero ? "non-zero" : "0");
        ++failures;
    }
}

#define EXPECT(off, cls)  expect_at(__LINE__, (off), (cls))
#define STATE(st, nz)     expect_state(__LINE__, (st), (nz))
#define LANG(name)        codehl_lang((name), strlen(name))

static void test_lang_ids(void)
{
    assert(LANG("") == 0);
    assert(LANG("   ") == 0);
    assert(LANG("text") == 0);
    assert(LANG("plain") == 0);
    assert(LANG("TXT") == 0);
    assert(LANG("python") != 0);
    assert(LANG("python") == LANG("py"));
    assert(LANG("Python") == LANG("PY3"));
    assert(LANG("c++") == LANG("cpp"));
    assert(LANG("C++") == LANG("hpp"));
    assert(LANG("c") != LANG("cpp"));
    assert(LANG("c#") == LANG("csharp"));
    assert(LANG("js") == LANG("JavaScript"));
    assert(LANG("tsx") == LANG("typescript"));
    assert(LANG("sh {.line-numbers}") == LANG("bash"));
    assert(LANG("zsh") == LANG("shell"));
    assert(LANG("ps1") == LANG("powershell"));
    assert(LANG("yml") == LANG("yaml"));
    assert(LANG("patch") == LANG("diff"));
    assert(LANG("xml") == LANG("html"));
    assert(LANG("scss") == LANG("css"));
    assert(LANG("rs") == LANG("rust"));
    assert(LANG("golang") == LANG("go"));
    assert(LANG("mysql") == LANG("sql"));
    assert(LANG("jsonc") == LANG("json"));
    assert(LANG("cfg") == LANG("ini"));
    assert(LANG("docker") == LANG("dockerfile"));
    assert(LANG("make") == LANG("makefile"));
    assert(LANG("md") == LANG("markdown"));
    assert(LANG("{.python}") == LANG("python"));
    assert(codehl_lang("python3 extra", 7) == LANG("python"));
    assert(codehl_lang("rustacean", 4) == LANG("rust"));   /* only n bytes count */
    /* unknown but non-empty: the generic lexer, distinct from every real language */
    assert(LANG("fortran") != 0);
    assert(LANG("fortran") == LANG("cobol"));
    assert(LANG("fortran") != LANG("c"));
    assert(codehl_lang(NULL, 0) == 0);
}

static void test_c(void)
{
    int c = LANG("c"), st;
    st = hl(c, 0, "#include <stdio.h>");
    EXPECT(0, HL_META);
    EXPECT(at("include"), HL_META);
    EXPECT(at("<stdio"), HL_STRING);
    EXPECT(at(".h>") + 2, HL_STRING);
    STATE(st, 0);

    hl(c, 0, "#define MAX(a, b) ((a) > (b) ? (a) : (b))");
    EXPECT(at("define"), HL_META);
    EXPECT(at(">"), HL_OPERATOR);

    hl(c, 0, "static int count = 0x1F + 10u; // tally");
    EXPECT(at("static"), HL_KEYWORD);
    EXPECT(at("int"), HL_TYPE);
    EXPECT(at("count"), HL_NONE);
    EXPECT(at("="), HL_OPERATOR);
    EXPECT(at("0x1F"), HL_NUMBER);
    EXPECT(at("F +"), HL_NUMBER);
    EXPECT(at("10u") + 2, HL_NUMBER);
    EXPECT(at(";"), HL_NONE);
    EXPECT(at("//"), HL_COMMENT);
    EXPECT(at("tally"), HL_COMMENT);

    hl(c, 0, "float f = 3.0f * 1e-5; size_t n; MyType t;");
    EXPECT(at("3.0f"), HL_NUMBER);
    EXPECT(at("3.0f") + 3, HL_NUMBER);
    EXPECT(at("1e-5") + 2, HL_NUMBER);
    EXPECT(at("1e-5") + 3, HL_NUMBER);
    EXPECT(at("size_t"), HL_TYPE);
    EXPECT(at("MyType"), HL_TYPE);

    hl(c, 0, "printf(\"%d\\n\", 'x'); return NULL;");
    EXPECT(at("printf"), HL_FUNCTION);
    EXPECT(at("\"%d"), HL_STRING);
    EXPECT(at("\\n"), HL_STRING);
    EXPECT(at("\","), HL_STRING);
    EXPECT(at("'x'"), HL_STRING);
    EXPECT(at("x'") + 1, HL_STRING);
    EXPECT(at("return"), HL_KEYWORD);
    EXPECT(at("NULL"), HL_KEYWORD);

    /* block comment across three lines */
    st = hl(c, 0, "int a; /* start");
    EXPECT(at("int"), HL_TYPE);
    EXPECT(at("/*"), HL_COMMENT);
    EXPECT(at("start"), HL_COMMENT);
    STATE(st, 1);
    st = hl(c, st, "   middle if return");
    EXPECT(at("if"), HL_COMMENT);
    EXPECT(0, HL_COMMENT);
    STATE(st, 1);
    st = hl(c, st, "end */ return 1;");
    EXPECT(at("end"), HL_COMMENT);
    EXPECT(at("*/") + 1, HL_COMMENT);
    EXPECT(at("return"), HL_KEYWORD);
    EXPECT(at("1;"), HL_NUMBER);
    STATE(st, 0);

    /* a string ending in a backslash continues */
    st = hl(c, 0, "char* s = \"abc\\");
    STATE(st, 1);
    st = hl(c, st, "def\"; int x;");
    EXPECT(0, HL_STRING);
    EXPECT(at("\";"), HL_STRING);
    EXPECT(at("int"), HL_TYPE);
    STATE(st, 0);
    /* an unterminated plain string does not leak */
    st = hl(c, 0, "char* s = \"abc");
    STATE(st, 0);
}

static void test_cpp_cs_java(void)
{
    int cpp = LANG("cpp"), cs = LANG("cs"), java = LANG("java");
    hl(cpp, 0, "template <typename T> class Foo : public Bar { std::vector<int> v; };");
    EXPECT(at("template"), HL_KEYWORD);
    EXPECT(at("typename"), HL_KEYWORD);
    EXPECT(at("Foo"), HL_TYPE);
    EXPECT(at("public"), HL_KEYWORD);
    EXPECT(at("vector"), HL_TYPE);
    hl(cpp, 0, "auto x = 1'000'000; auto p = nullptr;");
    EXPECT(at("1'000") + 1, HL_NUMBER);
    EXPECT(at("000'000") + 3, HL_NUMBER);
    EXPECT(at("nullptr"), HL_KEYWORD);

    hl(cs, 0, "var path = @\"C:\\dir\\\"; string s = $\"{x}\";");
    EXPECT(at("var"), HL_KEYWORD);
    EXPECT(at("@\""), HL_STRING);
    EXPECT(at("dir"), HL_STRING);
    EXPECT(at("string"), HL_TYPE);
    EXPECT(at("$\""), HL_STRING);
    hl(cs, 0, "#region Helpers");
    EXPECT(0, HL_META);

    hl(java, 0, "@Override public String toString() { return \"x\"; }");
    EXPECT(0, HL_META);
    EXPECT(at("Override"), HL_META);
    EXPECT(at("public"), HL_KEYWORD);
    EXPECT(at("String"), HL_TYPE);
    EXPECT(at("toString"), HL_FUNCTION);
    EXPECT(at("\"x\""), HL_STRING);
}

static void test_js_ts(void)
{
    int js = LANG("js"), ts = LANG("ts"), st;
    hl(js, 0, "const $el = document.querySelector('#a'); let n = 42;");
    EXPECT(at("const"), HL_KEYWORD);
    EXPECT(at("$el"), HL_NONE);
    EXPECT(at("querySelector"), HL_FUNCTION);
    EXPECT(at("'#a'"), HL_STRING);
    EXPECT(at("let"), HL_KEYWORD);
    EXPECT(at("42"), HL_NUMBER);

    /* template literal across lines */
    st = hl(js, 0, "const s = `line one ${x}");
    EXPECT(at("`"), HL_STRING);
    EXPECT(at("${x}") + 2, HL_STRING);
    STATE(st, 1);
    st = hl(js, st, "line two` + 1;");
    EXPECT(0, HL_STRING);
    EXPECT(at("`"), HL_STRING);
    EXPECT(at("+"), HL_OPERATOR);
    EXPECT(at("1"), HL_NUMBER);
    STATE(st, 0);

    hl(js, 0, "class Foo extends Bar { static x = new Baz(); }");
    EXPECT(at("class"), HL_KEYWORD);
    EXPECT(at("Foo"), HL_TYPE);
    EXPECT(at("extends"), HL_KEYWORD);
    EXPECT(at("new"), HL_KEYWORD);
    EXPECT(at("Baz"), HL_TYPE);
    hl(js, 0, "function greet(name) { return name; }");
    EXPECT(at("function"), HL_KEYWORD);
    EXPECT(at("greet"), HL_FUNCTION);

    hl(ts, 0, "@Component() export interface Props { name: string; n?: number }");
    EXPECT(0, HL_META);
    EXPECT(at("export"), HL_KEYWORD);
    EXPECT(at("interface"), HL_KEYWORD);
    EXPECT(at("Props"), HL_TYPE);
    EXPECT(at("string"), HL_TYPE);
    EXPECT(at("number"), HL_TYPE);
}

static void test_rust(void)
{
    int rs = LANG("rust"), st;
    hl(rs, 0, "fn longest<'a>(x: &'a str, c: char) -> &'a str { let q = 'x'; let e = '\\n'; }");
    EXPECT(at("fn"), HL_KEYWORD);
    EXPECT(at("longest"), HL_FUNCTION);
    EXPECT(at("'a>"), HL_TYPE);
    EXPECT(at("'a>") + 1, HL_TYPE);
    EXPECT(at("'a str") + 1, HL_TYPE);
    EXPECT(at("'a str") + 2, HL_NONE);      /* the space after a lifetime */
    EXPECT(at("str,"), HL_TYPE);
    EXPECT(at("char)"), HL_TYPE);
    EXPECT(at("'x'"), HL_STRING);
    EXPECT(at("'x'") + 2, HL_STRING);
    EXPECT(at("'\\n'"), HL_STRING);
    EXPECT(at("'\\n'") + 3, HL_STRING);
    EXPECT(at("let e"), HL_KEYWORD);        /* char literal didn't swallow the line */

    hl(rs, 0, "#[derive(Debug, Clone)] struct Point { x: i32 }");
    EXPECT(0, HL_META);
    EXPECT(at("Debug"), HL_META);
    EXPECT(at("]"), HL_META);
    EXPECT(at("struct"), HL_KEYWORD);
    EXPECT(at("Point"), HL_TYPE);
    EXPECT(at("i32"), HL_TYPE);

    hl(rs, 0, "println!(\"{}\", v); let r = r#\"raw \"q\" \"#; let n = 1_000u64;");
    EXPECT(at("println"), HL_FUNCTION);
    EXPECT(at("!("), HL_FUNCTION);
    EXPECT(at("\"{}\""), HL_STRING);
    EXPECT(at("r#\""), HL_STRING);
    EXPECT(at("\"q\""), HL_STRING);
    EXPECT(at("\"#;") + 1, HL_STRING);
    EXPECT(at("let n"), HL_KEYWORD);
    EXPECT(at("1_000u64"), HL_NUMBER);
    EXPECT(at("u64"), HL_NUMBER);

    /* nested block comments */
    st = hl(rs, 0, "/* outer /* inner */ still");
    EXPECT(at("still"), HL_COMMENT);
    STATE(st, 1);
    st = hl(rs, st, "done */ let");
    EXPECT(at("done"), HL_COMMENT);
    EXPECT(at("let"), HL_KEYWORD);
    STATE(st, 0);
}

static void test_go_swift_kotlin_php(void)
{
    int go = LANG("go"), sw = LANG("swift"), kt = LANG("kotlin"), php = LANG("php"), st;
    st = hl(go, 0, "func main() { s := `raw");
    EXPECT(at("func"), HL_KEYWORD);
    EXPECT(at("main"), HL_FUNCTION);
    EXPECT(at(":="), HL_OPERATOR);
    EXPECT(at("`"), HL_STRING);
    STATE(st, 1);
    st = hl(go, st, "\\n stays` ; var x int");
    EXPECT(0, HL_STRING);
    EXPECT(at("var"), HL_KEYWORD);
    EXPECT(at("int"), HL_TYPE);
    STATE(st, 0);

    hl(sw, 0, "guard let x = y else { return nil }");
    EXPECT(at("guard"), HL_KEYWORD);
    EXPECT(at("nil"), HL_KEYWORD);
    hl(kt, 0, "data class User(val name: String)");
    EXPECT(at("data"), HL_KEYWORD);
    EXPECT(at("User"), HL_TYPE);
    EXPECT(at("val"), HL_KEYWORD);

    hl(php, 0, "<?php echo $name; # note");
    EXPECT(0, HL_META);
    EXPECT(at("php"), HL_META);
    EXPECT(at("echo"), HL_KEYWORD);
    EXPECT(at("$name"), HL_VARIABLE);
    EXPECT(at("name;") + 3, HL_VARIABLE);
    EXPECT(at("# note"), HL_COMMENT);
    hl(php, 0, "IF (TRUE) { $x = strlen('a'); }");
    EXPECT(0, HL_KEYWORD);                  /* PHP keywords ignore case */
    EXPECT(at("TRUE"), HL_KEYWORD);
    EXPECT(at("strlen"), HL_FUNCTION);
}

static void test_python(void)
{
    int py = LANG("python"), st;
    hl(py, 0, "def greet(name: str) -> None:  # say hi");
    EXPECT(at("def"), HL_KEYWORD);
    EXPECT(at("greet"), HL_FUNCTION);
    EXPECT(at("str"), HL_TYPE);
    EXPECT(at("None"), HL_KEYWORD);
    EXPECT(at("# say"), HL_COMMENT);
    EXPECT(at("hi"), HL_COMMENT);

    hl(py, 0, "class Foo(Base): pass");
    EXPECT(at("class"), HL_KEYWORD);
    EXPECT(at("Foo"), HL_TYPE);
    EXPECT(at("pass"), HL_KEYWORD);

    hl(py, 0, "@app.route('/') ");
    EXPECT(0, HL_META);
    EXPECT(at("route"), HL_META);
    EXPECT(at("'/'"), HL_STRING);

    hl(py, 0, "x = f\"{a}\" + rb'\\x00' + True");
    EXPECT(at("f\""), HL_STRING);
    EXPECT(at("{a}"), HL_STRING);
    EXPECT(at("rb'"), HL_STRING);
    EXPECT(at("b'"), HL_STRING);
    EXPECT(at("True"), HL_KEYWORD);
    EXPECT(at("+"), HL_OPERATOR);

    /* triple quotes across lines, both quote kinds */
    st = hl(py, 0, "doc = \"\"\"Summary line");
    EXPECT(at("\"\"\""), HL_STRING);
    EXPECT(at("Summary"), HL_STRING);
    STATE(st, 1);
    st = hl(py, st, "it's here, with 'quotes' and \"one\" def");
    EXPECT(0, HL_STRING);
    EXPECT(at("def"), HL_STRING);
    STATE(st, 1);
    st = hl(py, st, "end\"\"\" + 1");
    EXPECT(at("end"), HL_STRING);
    EXPECT(at("\"\"\"") + 2, HL_STRING);
    EXPECT(at("1"), HL_NUMBER);
    STATE(st, 0);
    st = hl(py, 0, "s = '''a");
    STATE(st, 1);
    st = hl(py, st, "\"\"\" still single-triple");
    EXPECT(at("still"), HL_STRING);
    STATE(st, 1);
    st = hl(py, st, "''' ; return");
    EXPECT(at("return"), HL_KEYWORD);
    STATE(st, 0);
}

static void test_ruby_lua(void)
{
    int rb = LANG("ruby"), lua = LANG("lua"), st;
    hl(rb, 0, "def hi(x) puts @name, :sym, $stdout end # c");
    EXPECT(at("def"), HL_KEYWORD);
    EXPECT(at("hi"), HL_FUNCTION);
    EXPECT(at("@name"), HL_VARIABLE);
    EXPECT(at(":sym"), HL_NUMBER);
    EXPECT(at("$stdout"), HL_VARIABLE);
    EXPECT(at("end"), HL_KEYWORD);
    EXPECT(at("# c"), HL_COMMENT);
    st = hl(rb, 0, "=begin");
    STATE(st, 1);
    st = hl(rb, st, "def not_code");
    EXPECT(0, HL_COMMENT);
    st = hl(rb, st, "=end");
    STATE(st, 0);

    hl(lua, 0, "local function f(t) return #t end -- len");
    EXPECT(at("local"), HL_KEYWORD);
    EXPECT(at("function"), HL_KEYWORD);
    EXPECT(at("f("), HL_FUNCTION);
    EXPECT(at("#t"), HL_NONE);              /* length operator, not a comment */
    EXPECT(at("-- len"), HL_COMMENT);

    /* long comment and long string, level-aware */
    st = hl(lua, 0, "x = 1 --[==[ long");
    EXPECT(at("1"), HL_NUMBER);
    EXPECT(at("--"), HL_COMMENT);
    STATE(st, 1);
    st = hl(lua, st, "still ]] not closed ]=] either");
    EXPECT(at("either"), HL_COMMENT);
    STATE(st, 1);
    st = hl(lua, st, "done ]==] print(1)");
    EXPECT(at("done"), HL_COMMENT);
    EXPECT(at("]==]") + 3, HL_COMMENT);
    EXPECT(at("print"), HL_FUNCTION);
    STATE(st, 0);
    st = hl(lua, 0, "s = [[text");
    EXPECT(at("[["), HL_STRING);
    STATE(st, 1);
    st = hl(lua, st, "more]] .. 'x'");
    EXPECT(0, HL_STRING);
    EXPECT(at("'x'"), HL_STRING);
    STATE(st, 0);
}

static void test_sql(void)
{
    int sql = LANG("sql"), st;
    hl(sql, 0, "SELECT name, COUNT(*) FROM users WHERE age > 21 AND x = 'it''s'; -- c");
    EXPECT(at("SELECT"), HL_KEYWORD);
    EXPECT(at("COUNT"), HL_FUNCTION);
    EXPECT(at("FROM"), HL_KEYWORD);
    EXPECT(at("users"), HL_NONE);
    EXPECT(at("21"), HL_NUMBER);
    EXPECT(at("'it"), HL_STRING);
    EXPECT(at("''s") + 2, HL_STRING);
    EXPECT(at("-- c"), HL_COMMENT);
    hl(sql, 0, "select * from t where id in (1)");
    EXPECT(0, HL_KEYWORD);
    EXPECT(at("from"), HL_KEYWORD);
    EXPECT(at("in ("), HL_KEYWORD);
    hl(sql, 0, "CREATE TABLE t (id INTEGER PRIMARY KEY, s varchar(10))");
    EXPECT(at("INTEGER"), HL_TYPE);
    EXPECT(at("varchar"), HL_TYPE);
    st = hl(sql, 0, "/* multi");
    STATE(st, 1);
    st = hl(sql, st, "line */ SELECT 1");
    EXPECT(at("SELECT"), HL_KEYWORD);
    STATE(st, 0);
}

static void test_misc_code(void)
{
    int r = LANG("r"), hs = LANG("haskell"), zig = LANG("zig"), gen = LANG("fortran"), st;
    hl(r, 0, "f <- function(x) { if (x) TRUE else NULL } # c");
    EXPECT(at("<-"), HL_OPERATOR);
    EXPECT(at("function"), HL_KEYWORD);
    EXPECT(at("TRUE"), HL_KEYWORD);
    EXPECT(at("# c"), HL_COMMENT);

    st = hl(hs, 0, "map' f xs = case xs of {- note");
    EXPECT(at("map'") + 3, HL_NONE);        /* prime is part of the name */
    EXPECT(at("case"), HL_KEYWORD);
    EXPECT(at("{-"), HL_COMMENT);
    STATE(st, 1);
    st = hl(hs, st, "-} [] -> Nothing -- end");
    EXPECT(at("-}"), HL_COMMENT);
    EXPECT(at("Nothing"), HL_TYPE);
    EXPECT(at("-- end"), HL_COMMENT);
    STATE(st, 0);

    hl(zig, 0, "const std = @import(\"std\"); var x: u8 = 0;");
    EXPECT(at("const"), HL_KEYWORD);
    EXPECT(at("@import"), HL_FUNCTION);
    EXPECT(at("\"std\""), HL_STRING);
    EXPECT(at("u8"), HL_TYPE);
    hl(zig, 0, "    \\\\ multi-line string");
    EXPECT(at("multi"), HL_STRING);

    /* generic fallback leaves prose apostrophes alone */
    hl(gen, 0, "it's 42 \"quoted\" # note");
    EXPECT(at("'s"), HL_NONE);
    EXPECT(at("s 42"), HL_NONE);
    EXPECT(at("42"), HL_NUMBER);
    EXPECT(at("\"quoted\""), HL_STRING);
    EXPECT(at("# note"), HL_COMMENT);
    hl(gen, 0, "a-b a#b");
    EXPECT(at("-"), HL_NONE);
    EXPECT(at("#"), HL_NONE);
}

static void test_shell(void)
{
    int sh = LANG("bash"), st;
    st = hl(sh, 0, "#!/bin/bash");
    EXPECT(0, HL_META);
    EXPECT(at("bash"), HL_META);
    STATE(st, 0);

    hl(sh, 0, "echo $# ${#arr[@]} a#b # real comment");
    EXPECT(at("echo"), HL_FUNCTION);
    EXPECT(at("$#"), HL_VARIABLE);
    EXPECT(at("$#") + 1, HL_VARIABLE);
    EXPECT(at("${#"), HL_VARIABLE);
    EXPECT(at("${#") + 2, HL_VARIABLE);
    EXPECT(at("@]}") + 2, HL_VARIABLE);
    EXPECT(at("a#b") + 1, HL_NONE);
    EXPECT(at("# real"), HL_COMMENT);
    EXPECT(at("comment"), HL_COMMENT);

    hl(sh, 0, "if [ -f \"$HOME/x\" ]; then export PATH=$1; fi");
    EXPECT(at("if"), HL_KEYWORD);
    EXPECT(at("\"$HOME"), HL_STRING);
    EXPECT(at("$HOME"), HL_VARIABLE);
    EXPECT(at("/x\""), HL_STRING);
    EXPECT(at("then"), HL_KEYWORD);
    EXPECT(at("export"), HL_KEYWORD);
    EXPECT(at("PATH"), HL_VARIABLE);
    EXPECT(at("$1"), HL_VARIABLE);
    EXPECT(at("fi"), HL_KEYWORD);

    hl(sh, 0, "for f in *.txt; do cat '$f' | wc -l; done");
    EXPECT(at("for"), HL_KEYWORD);
    EXPECT(at("in"), HL_KEYWORD);
    EXPECT(at("do"), HL_KEYWORD);
    EXPECT(at("cat"), HL_FUNCTION);
    EXPECT(at("'$f'") + 1, HL_STRING);     /* no expansion in single quotes */
    EXPECT(at("|"), HL_OPERATOR);
    EXPECT(at("wc"), HL_FUNCTION);
    EXPECT(at("done"), HL_KEYWORD);
    hl(sh, 0, "echo done $? 42");
    EXPECT(at("done"), HL_NONE);            /* an argument, not the keyword */
    EXPECT(at("$?"), HL_VARIABLE);
    EXPECT(at("42"), HL_NUMBER);

    /* heredoc */
    st = hl(sh, 0, "cat <<'EOF' > out.txt");
    EXPECT(at("<<"), HL_OPERATOR);
    EXPECT(at("EOF"), HL_META);
    STATE(st, 1);
    st = hl(sh, st, "body $not_var # not comment");
    EXPECT(0, HL_STRING);
    EXPECT(at("#"), HL_STRING);
    STATE(st, 1);
    st = hl(sh, st, "EOF");
    EXPECT(0, HL_META);
    STATE(st, 0);

    /* multi-line double-quoted string */
    st = hl(sh, 0, "msg=\"first");
    STATE(st, 1);
    st = hl(sh, st, "second $x\" ; ls");
    EXPECT(0, HL_STRING);
    EXPECT(at("$x"), HL_VARIABLE);
    EXPECT(at("ls"), HL_FUNCTION);
    STATE(st, 0);
}

static void test_powershell(void)
{
    int ps = LANG("powershell"), st;
    hl(ps, 0, "Get-ChildItem -Path $env:TEMP | Where-Object { $_.Length -gt 1kb } # c");
    EXPECT(0, HL_FUNCTION);
    EXPECT(at("ChildItem"), HL_FUNCTION);
    EXPECT(at("-Path"), HL_PROPERTY);
    EXPECT(at("$env:TEMP"), HL_VARIABLE);
    EXPECT(at("TEMP"), HL_VARIABLE);
    EXPECT(at("Where-Object"), HL_FUNCTION);
    EXPECT(at("$_"), HL_VARIABLE);
    EXPECT(at("-gt"), HL_OPERATOR);
    EXPECT(at("1kb"), HL_NUMBER);
    EXPECT(at("# c"), HL_COMMENT);

    hl(ps, 0, "function Test([string]$Name) { if ($Name) { return \"Hi $Name\" } }");
    EXPECT(at("function"), HL_KEYWORD);
    EXPECT(at("string"), HL_TYPE);
    EXPECT(at("$Name"), HL_VARIABLE);
    EXPECT(at("if"), HL_KEYWORD);
    EXPECT(at("\"Hi"), HL_STRING);
    EXPECT(at("$Name\"") + 1, HL_VARIABLE);

    st = hl(ps, 0, "<# block");
    EXPECT(0, HL_COMMENT);
    STATE(st, 1);
    st = hl(ps, st, "comment #> $x = 1");
    EXPECT(at("comment"), HL_COMMENT);
    EXPECT(at("#>") + 1, HL_COMMENT);
    EXPECT(at("$x"), HL_VARIABLE);
    EXPECT(at("1"), HL_NUMBER);
    STATE(st, 0);

    st = hl(ps, 0, "$s = @\"");
    STATE(st, 1);
    st = hl(ps, st, "here # text");
    EXPECT(at("#"), HL_STRING);
    st = hl(ps, st, "\"@");
    EXPECT(0, HL_STRING);
    STATE(st, 0);
}

static void test_json_yaml(void)
{
    int json = LANG("json"), yaml = LANG("yaml"), st;
    hl(json, 0, "{\"name\": \"descry\", \"n\": -1.5e3, \"ok\": true, \"v\": null}");
    EXPECT(at("\"name\""), HL_PROPERTY);
    EXPECT(at("name\"") + 4, HL_PROPERTY);
    EXPECT(at("\"descry\""), HL_STRING);
    EXPECT(at("-1.5e3"), HL_NUMBER);
    EXPECT(at("e3"), HL_NUMBER);
    EXPECT(at("true"), HL_NUMBER);
    EXPECT(at("null"), HL_NUMBER);
    EXPECT(at(":"), HL_NONE);
    hl(json, 0, "  \"list\" : [1, \"two\"] // jsonc");
    EXPECT(at("\"list\""), HL_PROPERTY);
    EXPECT(at("1,"), HL_NUMBER);
    EXPECT(at("\"two\""), HL_STRING);
    EXPECT(at("// jsonc"), HL_COMMENT);

    hl(yaml, 0, "---");
    EXPECT(0, HL_META);
    hl(yaml, 0, "name: descry  # the app");
    EXPECT(0, HL_PROPERTY);
    EXPECT(at(":"), HL_OPERATOR);
    EXPECT(at("descry"), HL_NONE);
    EXPECT(at("# the"), HL_COMMENT);
    hl(yaml, 0, "  - key: \"value\"");
    EXPECT(at("-"), HL_OPERATOR);
    EXPECT(at("key"), HL_PROPERTY);
    EXPECT(at("\"value\""), HL_STRING);
    hl(yaml, 0, "count: 42");
    EXPECT(at("42"), HL_NUMBER);
    hl(yaml, 0, "enabled: yes");
    EXPECT(at("yes"), HL_NUMBER);
    hl(yaml, 0, "url: http://x.com/a#b");
    EXPECT(at("http"), HL_NONE);
    EXPECT(at("#b"), HL_NONE);              /* # inside a scalar is not a comment */
    hl(yaml, 0, "base: &base { a: 1, b: [x, 2] }");
    EXPECT(at("&base"), HL_VARIABLE);
    EXPECT(at("a:"), HL_PROPERTY);
    EXPECT(at("1,"), HL_NUMBER);
    EXPECT(at("b:"), HL_PROPERTY);
    EXPECT(at("2]"), HL_NUMBER);
    hl(yaml, 0, "<<: *base");
    EXPECT(at("*base"), HL_VARIABLE);

    st = hl(yaml, 0, "script: |");
    EXPECT(at("|"), HL_OPERATOR);
    STATE(st, 1);
    st = hl(yaml, st, "  echo key: value # not a comment");
    EXPECT(at("key"), HL_STRING);
    EXPECT(at("#"), HL_STRING);
    STATE(st, 1);
    st = hl(yaml, st, "");
    STATE(st, 1);
    st = hl(yaml, st, "next: 1");
    EXPECT(0, HL_PROPERTY);
    STATE(st, 0);
}

static void test_toml_ini(void)
{
    int toml = LANG("toml"), ini = LANG("ini"), st;
    hl(toml, 0, "[package.metadata]");
    EXPECT(0, HL_HEADING);
    EXPECT(at("]"), HL_HEADING);
    hl(toml, 0, "[[bin]]");
    EXPECT(at("]]") + 1, HL_HEADING);
    hl(toml, 0, "name = \"descry\" # comment");
    EXPECT(0, HL_PROPERTY);
    EXPECT(at("="), HL_OPERATOR);
    EXPECT(at("\"descry\""), HL_STRING);
    EXPECT(at("# comment"), HL_COMMENT);
    hl(toml, 0, "date = 1979-05-27T07:32:00Z");
    EXPECT(at("1979"), HL_NUMBER);
    EXPECT(at("Z"), HL_NUMBER);
    hl(toml, 0, "point = { x = 1, y = true }");
    EXPECT(at("x ="), HL_PROPERTY);
    EXPECT(at("y ="), HL_PROPERTY);
    EXPECT(at("true"), HL_NUMBER);
    st = hl(toml, 0, "text = \"\"\"");
    STATE(st, 1);
    st = hl(toml, st, "key = not a key");
    EXPECT(0, HL_STRING);
    st = hl(toml, st, "\"\"\"");
    STATE(st, 0);

    hl(ini, 0, "[core]");
    EXPECT(0, HL_HEADING);
    hl(ini, 0, "; a comment");
    EXPECT(0, HL_COMMENT);
    hl(ini, 0, "# another");
    EXPECT(0, HL_COMMENT);
    hl(ini, 0, "editor = vim");
    EXPECT(0, HL_PROPERTY);
    EXPECT(at("="), HL_OPERATOR);
    EXPECT(at("vim"), HL_NONE);
    hl(ini, 0, "port: 8080");
    EXPECT(0, HL_PROPERTY);
    EXPECT(at("8080"), HL_NUMBER);
}

static void test_diff(void)
{
    int d = LANG("diff");
    hl(d, 0, "diff --git a/x.c b/x.c");
    EXPECT(0, HL_META);
    hl(d, 0, "index 83db48f..bf269f4 100644");
    EXPECT(0, HL_META);
    hl(d, 0, "--- a/x.c");
    EXPECT(0, HL_META);
    hl(d, 0, "+++ b/x.c");
    EXPECT(0, HL_META);
    hl(d, 0, "@@ -1,3 +1,4 @@ int main()");
    EXPECT(0, HL_HEADING);
    EXPECT(at("@@ int") + 1, HL_HEADING);
    hl(d, 0, "+added line");
    EXPECT(0, HL_ADD);
    EXPECT(at("line"), HL_ADD);
    hl(d, 0, "-removed line");
    EXPECT(0, HL_DEL);
    EXPECT(at("line"), HL_DEL);
    hl(d, 0, " context line");
    EXPECT(at("context"), HL_NONE);
    hl(d, 0, "\\ No newline at end of file");
    EXPECT(0, HL_COMMENT);
}

static void test_html_css(void)
{
    int html = LANG("html"), css = LANG("css"), st;
    hl(html, 0, "<!DOCTYPE html>");
    EXPECT(0, HL_META);
    EXPECT(at(">"), HL_META);
    hl(html, 0, "<a href=\"x.html\" class=big>Tom &amp; Jerry</a>");
    EXPECT(0, HL_OPERATOR);
    EXPECT(1, HL_VARIABLE);
    EXPECT(at("href"), HL_PROPERTY);
    EXPECT(at("="), HL_OPERATOR);
    EXPECT(at("\"x.html\""), HL_STRING);
    EXPECT(at("class"), HL_PROPERTY);
    EXPECT(at("big"), HL_STRING);
    EXPECT(at("Tom"), HL_NONE);
    EXPECT(at("&amp;"), HL_NUMBER);
    EXPECT(at("amp;") + 3, HL_NUMBER);
    EXPECT(at("</a") + 2, HL_VARIABLE);

    st = hl(html, 0, "<p>text <!-- a");
    EXPECT(at("<!--"), HL_COMMENT);
    STATE(st, 1);
    st = hl(html, st, "<b>hidden</b>");
    EXPECT(0, HL_COMMENT);
    EXPECT(at("hidden"), HL_COMMENT);
    STATE(st, 1);
    st = hl(html, st, "end --> <i>");
    EXPECT(at("end"), HL_COMMENT);
    EXPECT(at("-->") + 2, HL_COMMENT);
    EXPECT(at("i>"), HL_VARIABLE);
    STATE(st, 0);

    /* a tag whose attributes span lines */
    st = hl(html, 0, "<div");
    STATE(st, 1);
    st = hl(html, st, "  id=\"main\">");
    EXPECT(at("id"), HL_PROPERTY);
    EXPECT(at("\"main\""), HL_STRING);
    STATE(st, 0);

    /* script bodies stay plain */
    st = hl(html, 0, "<script>");
    STATE(st, 1);
    st = hl(html, st, "if (a <b) x = '<i>';");
    EXPECT(at("b)"), HL_NONE);
    EXPECT(at("i>"), HL_NONE);
    STATE(st, 1);
    st = hl(html, st, "</script>");
    EXPECT(at("script"), HL_VARIABLE);
    STATE(st, 0);

    hl(html, 0, "<?xml version=\"1.0\"?>");
    EXPECT(0, HL_META);

    hl(css, 0, ".btn:hover, #main > p { color: #fff; margin: 0 -2px 1.5em; }");
    EXPECT(0, HL_TYPE);
    EXPECT(at("btn"), HL_TYPE);
    EXPECT(at(":hover"), HL_KEYWORD);
    EXPECT(at("#main"), HL_TYPE);
    EXPECT(at(">"), HL_OPERATOR);
    EXPECT(at("p {"), HL_VARIABLE);
    EXPECT(at("color"), HL_PROPERTY);
    EXPECT(at("#fff"), HL_NUMBER);
    EXPECT(at("margin"), HL_PROPERTY);
    EXPECT(at("0 -"), HL_NUMBER);
    EXPECT(at("-2px"), HL_NUMBER);
    EXPECT(at("px"), HL_NUMBER);
    EXPECT(at("1.5em"), HL_NUMBER);

    /* declarations on their own lines inside a block */
    st = hl(css, 0, "@media (max-width: 600px) {");
    EXPECT(0, HL_META);
    EXPECT(at("600px"), HL_NUMBER);
    STATE(st, 1);
    st = hl(css, st, "  a:hover {");
    EXPECT(at("a:"), HL_VARIABLE);
    EXPECT(at(":hover"), HL_KEYWORD);
    st = hl(css, st, "    background: url(img.png) !important; /* note");
    EXPECT(at("background"), HL_PROPERTY);
    EXPECT(at("url"), HL_FUNCTION);
    EXPECT(at("img"), HL_STRING);
    EXPECT(at("!important"), HL_KEYWORD);
    EXPECT(at("note"), HL_COMMENT);
    STATE(st, 1);
    st = hl(css, st, "    still */ font-family: \"Fira\", serif;");
    EXPECT(at("still"), HL_COMMENT);
    EXPECT(at("font-family"), HL_PROPERTY);
    EXPECT(at("\"Fira\""), HL_STRING);
    st = hl(css, st, "  }");
    st = hl(css, st, "}");
    STATE(st, 0);
}

static void test_markdown(void)
{
    int md = LANG("markdown");
    hl(md, 0, "## Title");
    EXPECT(0, HL_HEADING);
    EXPECT(at("Title"), HL_HEADING);
    hl(md, 0, "> quoted");
    EXPECT(at("quoted"), HL_COMMENT);
    hl(md, 0, "- item with `code` and **bold** [link](http://x)");
    EXPECT(0, HL_OPERATOR);
    EXPECT(at("item"), HL_NONE);
    EXPECT(at("`code`"), HL_STRING);
    EXPECT(at("code`") + 4, HL_STRING);
    EXPECT(at("**bold**"), HL_KEYWORD);
    EXPECT(at("http"), HL_STRING);
    hl(md, 0, "12. numbered");
    EXPECT(0, HL_OPERATOR);
    EXPECT(at("."), HL_OPERATOR);
    hl(md, 0, "#hashtag");
    EXPECT(0, HL_NONE);
}

static void test_make_docker(void)
{
    int mk = LANG("makefile"), dk = LANG("dockerfile"), st;
    hl(mk, 0, "CFLAGS := -O2 $(EXTRA) # opts");
    EXPECT(0, HL_PROPERTY);
    EXPECT(at(":="), HL_OPERATOR);
    EXPECT(at("$(EXTRA)"), HL_VARIABLE);
    EXPECT(at(")"), HL_VARIABLE);
    EXPECT(at("# opts"), HL_COMMENT);
    hl(mk, 0, "all: main.o $(OBJS)");
    EXPECT(0, HL_FUNCTION);
    EXPECT(at(":"), HL_OPERATOR);
    EXPECT(at("$(OBJS"), HL_VARIABLE);
    hl(mk, 0, ".PHONY: clean");
    EXPECT(0, HL_META);
    hl(mk, 0, "\t$(CC) -o $@ $^ && echo \"done\"");
    EXPECT(at("$(CC)"), HL_VARIABLE);
    EXPECT(at("$@"), HL_VARIABLE);
    EXPECT(at("$^"), HL_VARIABLE);
    EXPECT(at("echo"), HL_FUNCTION);
    EXPECT(at("\"done\""), HL_STRING);
    hl(mk, 0, "ifeq ($(OS),Windows_NT)");
    EXPECT(0, HL_KEYWORD);

    hl(dk, 0, "FROM node:20 AS build");
    EXPECT(0, HL_KEYWORD);
    EXPECT(at("AS"), HL_KEYWORD);
    hl(dk, 0, "# syntax comment");
    EXPECT(0, HL_COMMENT);
    st = hl(dk, 0, "RUN apt-get update && \\");
    EXPECT(0, HL_KEYWORD);
    EXPECT(at("&&"), HL_OPERATOR);
    STATE(st, 1);
    st = hl(dk, st, "    copy stuff");
    EXPECT(at("copy"), HL_NONE);            /* continuation line, not an instruction */
    STATE(st, 0);
    hl(dk, 0, "COPY --from=build /app/dist /srv");
    EXPECT(0, HL_KEYWORD);
    EXPECT(at("--from"), HL_PROPERTY);
    hl(dk, 0, "ENV PATH=$PATH:/opt/bin");
    EXPECT(at("$PATH"), HL_VARIABLE);
}

/* Random bytes in every language: no crash, every byte written with a valid class, and
 * state threaded through (plus random states, which must be tolerated too). */
static void test_fuzz(void)
{
    static const char* const langs[] = {
        "c", "cpp", "cs", "java", "js", "ts", "rust", "go", "swift", "kotlin", "php", "python",
        "ruby", "lua", "sql", "r", "haskell", "zig", "unknownlang", "bash", "powershell",
        "json", "yaml", "toml", "ini", "diff", "html", "css", "markdown", "dockerfile",
        "makefile"
    };
    static const char alphabet[] =
        "abcXYZ019_ \t\"'`#/*-+=<>!&|?:;.,()[]{}$@%\\\n~^";
    char line[300];
    unsigned rng = 0x12345678u;
    for (size_t l = 0; l < sizeof langs / sizeof langs[0]; ++l) {
        int lang = LANG(langs[l]);
        assert(lang != 0);
        int st = 0;
        for (int iter = 0; iter < 3000; ++iter) {
            rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
            size_t n = rng % (sizeof line);
            for (size_t k = 0; k < n; ++k) {
                rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
                line[k] = (rng & 0x100) ? (char)(rng & 0xFF)
                                        : alphabet[(rng >> 9) % (sizeof alphabet - 1)];
            }
            if (iter % 50 == 0) st = (int)rng;     /* garbage state */
            memset(out, 0xEE, sizeof out);
            st = codehl_line(lang, st, line, n, out);
            for (size_t k = 0; k < n; ++k) {
                if (out[k] >= HL_COUNT) {
                    fprintf(stderr, "fuzz %s: out[%zu] = %d\n", langs[l], k, out[k]);
                    assert(out[k] < HL_COUNT);
                }
            }
            assert(out[n] == 0xEE);                 /* nothing written past n */
        }
        st = codehl_line(lang, 0, NULL, 0, out);    /* empty line */
        assert(st == 0 || lang != 0);
    }
    assert(codehl_line(0, 0, "int x;", 6, out) == 0);
    assert(out[0] == HL_NONE && out[5] == HL_NONE);
    assert(codehl_line(9999, 0, "int x;", 6, out) == 0);
}

int main(void)
{
    test_lang_ids();
    test_c();
    test_cpp_cs_java();
    test_js_ts();
    test_rust();
    test_go_swift_kotlin_php();
    test_python();
    test_ruby_lua();
    test_sql();
    test_misc_code();
    test_shell();
    test_powershell();
    test_json_yaml();
    test_toml_ini();
    test_diff();
    test_html_css();
    test_markdown();
    test_make_docker();
    test_fuzz();
    if (failures) fprintf(stderr, "%d expectation(s) failed\n", failures);
    assert(failures == 0);
    printf("test_codehl: all tests passed\n");
    return 0;
}
