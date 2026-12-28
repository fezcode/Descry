#ifndef DESCRY_IMAGE_H
#define DESCRY_IMAGE_H

#include <SDL.h>

typedef struct ImageCache ImageCache;

/* Load status reported by image_cache_get via its `status` out-param. */
enum {
    IMG_READY   = 0,   /* texture is ready to draw */
    IMG_LOADING = 1,   /* remote URL still downloading (no texture yet) */
    IMG_FAILED  = 2,   /* damaged or too large, or the download failed */
    IMG_MISSING = 3,   /* no such local file */
    IMG_UNSUPPORTED = 4, /* the file is there, but in a format we don't read */
};

ImageCache*  image_cache_create (SDL_Renderer* r);
void         image_cache_destroy(ImageCache* c);

/* Whether http(s) images are fetched at all (setting `remote_images`, on by
 * default). Off: remote images show as failed, and no request is made. */
void         image_cache_set_remote(ImageCache* c, int on);

/* Load (or fetch from cache) the image at `src`, which may be a local file
 * path OR an http(s):// URL. On success returns the SDL_Texture and writes
 * native dimensions to w and h.
 *
 * Local files (png/jpg/svg/webp/gif/bmp) decode synchronously, exactly as before.
 *
 * Remote URLs are downloaded on a background thread: the first call returns
 * NULL with *status = IMG_LOADING and kicks off the fetch; once the bytes
 * land (an SDL user event wakes the main loop) a later call decodes them on
 * the calling thread and returns the texture. Downloads are cached on disk
 * so reloads are instant. Failures are cached too, so we don't retry every
 * frame. `status` may be NULL if the caller doesn't care. */
SDL_Texture* image_cache_get(ImageCache* c, const char* src,
                             int* w, int* h, int* status);

/* ---- animated images ----------------------------------------------------
 * Only pictures on screen play. Call image_cache_begin_frame before drawing
 * a frame, and image_cache_play for each picture actually drawn: it moves an
 * animated one on to its next frame when that is due (same texture, so the
 * pointer from image_cache_get stays good) and does nothing for a still.
 * image_cache_next_due then says in how many ms the first of the pictures
 * drawn wants another redraw: 0 = now, -1 = nothing is playing. */
void image_cache_begin_frame(ImageCache* c);
void image_cache_play       (ImageCache* c, const char* src);
int  image_cache_next_due   (const ImageCache* c);

#endif
