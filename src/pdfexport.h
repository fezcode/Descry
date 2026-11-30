#ifndef DESCRY_PDFEXPORT_H
#define DESCRY_PDFEXPORT_H

#include <stddef.h>

/* PDF export by printing the exported HTML with a Chromium-based browser in
 * headless mode: Microsoft Edge (on every Windows machine), Google Chrome,
 * Chromium or Brave. Writing a PDF typesetter would be a project of its own;
 * the browser already lays out exactly the HTML Descry exports. */

/* Full path of a usable browser into `out`. 1 if found, 0 if none is. */
int pdf_find_browser(char* out, size_t cap);

/* Print `html_path` to `pdf_path` with `browser`, using `profile_dir` as a
 * throwaway browser profile (so a running browser window is not touched).
 * Runs the browser directly (no shell), waits up to `timeout_ms`, and
 * checks that a real PDF came out. Blocking: call from a worker thread.
 * 0 on success; otherwise a message in `err`. */
int pdf_print(const char* browser, const char* html_path, const char* pdf_path,
              const char* profile_dir, int timeout_ms, char* err, size_t errcap);

/* The command line pdf_print runs, minus the browser path (for tests):
 * fills argv[] (up to `max` entries, NULL-terminated) pointing into `buf`. */
int pdf_build_args(const char* html_path, const char* pdf_path,
                   const char* profile_dir, char* buf, size_t bufcap,
                   const char** argv, int max);

#endif
