/* vault_scan ordering: the sidebar tree is drawn straight from v->items, so
 * every item must come after its parent folder and before any sibling of
 * that folder, even when a sibling's name extends the folder's name with a
 * character that sorts below '/' ("ASTR-400" vs "ASTR-400-2026-10-07"). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(_WIN32)
  #include <direct.h>
  #define MKDIR(p) _mkdir(p)
#else
  #include <unistd.h>
  #define MKDIR(p) mkdir((p), 0755)
#endif
#include "vault.h"

static char root[512];

static void mk(const char* rel, int dir)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    if (dir) { assert(MKDIR(p) == 0); return; }
    FILE* f = fopen(p, "w"); assert(f); fputs("x\n", f); fclose(f);
}

static void rm(const char* rel, int dir)
{
    char p[1024];
    snprintf(p, sizeof p, "%s/%s", root, rel);
    if (dir) rmdir(p); else remove(p);
}

static const char* rel(const Vault* v, size_t i)
{
    return v->items[i].path + strlen(root) + 1;
}

/* argc/argv: vault.h pulls in SDL, and SDL's Windows build flags rename
 * main to SDL_main(int, char**) and supply the real entry point. */
int main(int argc, char** argv)
{
    (void)argc; (void)argv;
    const char* tmp = getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = getenv("TEMP");
    if (!tmp || !*tmp) tmp = "/tmp";
    snprintf(root, sizeof root, "%s/descry_test_vault_%ld", tmp, (long)getpid());
    assert(MKDIR(root) == 0);

    mk("ASTR-400", 1);
    mk("ASTR-400/insights-pr1590-commits.txt", 0);
    mk("ASTR-400-2026-10-07", 1);
    mk("ASTR-400-2026-10-07/README.md", 0);
    mk("ASTR-400 old", 1);
    mk("ASTR-400 old/a.md", 0);
    mk("ASTR-400.md", 0);
    mk("ASTR-400/insights-pr1590.diff", 0);
    mk("ASTR-400-2026-10-07/monitor.json", 0);

    Vault v; vault_init(&v);
    assert(vault_scan(&v, root) == 9);

    const char* want[] = {
        "ASTR-400",
        "ASTR-400/insights-pr1590-commits.txt",
        "ASTR-400/insights-pr1590.diff",
        "ASTR-400 old",
        "ASTR-400 old/a.md",
        "ASTR-400-2026-10-07",
        "ASTR-400-2026-10-07/README.md",
        "ASTR-400-2026-10-07/monitor.json",
        "ASTR-400.md",
    };
    for (size_t i = 0; i < v.count; ++i) {
        if (strcmp(rel(&v, i), want[i]) != 0) {
            fprintf(stderr, "item %zu: got '%s', want '%s'\n",
                    i, rel(&v, i), want[i]);
            assert(0);
        }
    }
    /* Every file is listed; only notes and images are openable. */
    for (size_t i = 0; i < v.count; ++i) {
        const char* r = rel(&v, i);
        int other = strstr(r, ".diff") || strstr(r, ".json");
        assert(v.items[i].is_other == (other && !v.items[i].is_dir));
        assert(v.items[i].is_dir || vault_path_openable(r) == !other);
    }
    assert(vault_path_openable("a/b.MD") && vault_path_openable("x.png") &&
           vault_path_openable("n.txt") && !vault_path_openable("x.json") &&
           !vault_path_openable("README") && !vault_path_openable(NULL));

    /* Structural check too: each item's parent is the nearest earlier
     * folder one level up. */
    for (size_t i = 0; i < v.count; ++i) {
        if (v.items[i].depth == 0) continue;
        size_t j = i;
        while (j-- > 0 && v.items[j].depth >= v.items[i].depth) {}
        assert(v.items[j].is_dir && v.items[j].depth == v.items[i].depth - 1);
        size_t n = strlen(v.items[j].path);
        assert(strncmp(v.items[i].path, v.items[j].path, n) == 0 &&
               v.items[i].path[n] == '/');
    }
    vault_free(&v);

    rm("ASTR-400.md", 0);
    rm("ASTR-400/insights-pr1590.diff", 0);
    rm("ASTR-400-2026-10-07/monitor.json", 0);
    rm("ASTR-400 old/a.md", 0);           rm("ASTR-400 old", 1);
    rm("ASTR-400-2026-10-07/README.md", 0); rm("ASTR-400-2026-10-07", 1);
    rm("ASTR-400/insights-pr1590-commits.txt", 0); rm("ASTR-400", 1);
    rmdir(root);
    puts("test_vault: ok");
    return 0;
}
