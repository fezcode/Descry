#ifndef DESCRY_ANIM_H
#define DESCRY_ANIM_H

/* GIF and WebP, still or animated, decoded one frame at a time: only the
 * canvas being shown is held in memory, never the whole animation (a short
 * full-width clip would run to hundreds of megabytes). No SDL, no files.
 *
 * A still picture is simply an animation of one frame. */

#include <stddef.h>
#include <stdint.h>

typedef struct Anim Anim;

/* True if the bytes start like a GIF / WebP file. */
int anim_is_gif (const unsigned char* d, size_t n);
int anim_is_webp(const unsigned char* d, size_t n);

/* Open `data` (malloc'd). On success the Anim owns the buffer; on failure
 * (NULL) it stays the caller's. Refuses a canvas wider or taller than
 * `max_side`, or with more than `max_pixels` pixels, before allocating it. */
Anim* anim_open (unsigned char* data, size_t n,
                 unsigned max_side, uint64_t max_pixels);
void  anim_close(Anim* a);

int   anim_width (const Anim* a);
int   anim_height(const Anim* a);
int   anim_frames(const Anim* a);   /* 1 = a still picture */
int   anim_loops (const Anim* a);   /* times to play it, 0 = for ever */

/* Decode the next frame. Returns the full canvas as straight-alpha RGBA,
 * width * height * 4 bytes, valid until the next call; `delay_ms` gets how
 * long to show it. NULL after the last frame, or where the file breaks off. */
const unsigned char* anim_next(Anim* a, int* delay_ms);

/* Back to before the first frame. */
void  anim_rewind(Anim* a);

#endif
