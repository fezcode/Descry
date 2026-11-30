/* macOS half of clipimage.h: the general pasteboard's image as PNG. */

#import <AppKit/AppKit.h>
#include <stdlib.h>
#include <string.h>
#include "clipimage.h"

unsigned char* clipboard_image_png(size_t* out_len)
{
    @autoreleasepool {
        NSPasteboard* pb = [NSPasteboard generalPasteboard];
        NSData* png = [pb dataForType:NSPasteboardTypePNG];
        if (!png) {
            /* Screenshots and most apps put TIFF on the pasteboard. */
            NSData* tiff = [pb dataForType:NSPasteboardTypeTIFF];
            if (tiff) {
                NSBitmapImageRep* rep = [NSBitmapImageRep imageRepWithData:tiff];
                if (rep) png = [rep representationUsingType:NSBitmapImageFileTypePNG
                                                 properties:@{}];
            }
        }
        if (!png || png.length == 0 || png.length > CLIPIMAGE_MAX_BYTES) return NULL;
        unsigned char* out = malloc(png.length);
        if (!out) return NULL;
        memcpy(out, png.bytes, png.length);
        if (!clipimage_is_png(out, png.length)) { free(out); return NULL; }
        *out_len = png.length;
        return out;
    }
}
