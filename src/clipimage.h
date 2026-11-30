#ifndef DESCRY_CLIPIMAGE_H
#define DESCRY_CLIPIMAGE_H

#include <stddef.h>

/* An image on the system clipboard, as PNG bytes -- what Ctrl+V saves into
 * the note's images/ folder (see paste_image_into_note in main.c).
 *
 *   Windows  the "PNG" clipboard format when an app offers it (browsers,
 *            Snipping Tool), else CF_DIBV5 / CF_DIB converted to PNG.
 *   macOS    NSPasteboard PNG, else TIFF converted to PNG (clipimage_mac.m).
 *   Linux    `wl-paste --type image/png` on Wayland, else `xclip -selection
 *            clipboard -t image/png -o`, run without a shell.
 *
 * Returns malloc'd bytes and sets *out_len, or NULL when the clipboard holds
 * no image (or it is larger than CLIPIMAGE_MAX_BYTES). */
#define CLIPIMAGE_MAX_BYTES (64u * 1024u * 1024u)
unsigned char* clipboard_image_png(size_t* out_len);

/* ---- the pure parts, exposed for tests ---------------------------------- */

/* A Windows DIB (BITMAPINFOHEADER / V4 / V5 header followed by pixels, as in
 * CF_DIB and CF_DIBV5) -> malloc'd top-down RGBA. Handles 24- and 32-bit,
 * BI_RGB and BI_BITFIELDS, bottom-up and top-down. 32-bit BI_RGB data with
 * an all-zero alpha channel is treated as opaque (most apps leave it 0).
 * Returns NULL for anything else or malformed input. */
unsigned char* clipimage_dib_to_rgba(const unsigned char* dib, size_t len,
                                     int* w, int* h);

/* Top-down RGBA -> malloc'd PNG bytes (libpng). NULL on failure. */
unsigned char* clipimage_png_encode(const unsigned char* rgba, int w, int h,
                                    size_t* out_len);

/* 1 if `data` starts with the PNG signature. */
int clipimage_is_png(const unsigned char* data, size_t len);

#endif
