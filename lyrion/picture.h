/* A cover made small for the radio of a remote. stb_image and stb_image_write, by Sean Barrett and others, are
 * public domain or MIT (the text is at their ends); github.com/nothings/stb */
#ifndef LYRION_PICTURE_H
#define LYRION_PICTURE_H
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#define STBI_NO_LINEAR
#define STBI_NO_THREAD_LOCALS
#define STBI_MAX_DIMENSIONS 256
#define STBI_ASSERT(x) ((void)0) /* assert() would put the path of the build into the binary */
#include "../roon/stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_WRITE_NO_STDIO
#define STBIW_ASSERT(x) ((void)0)
#include "../roon/stb_image_write.h"
#pragma GCC diagnostic pop

#define JPEG_QUALITY 40 /* the app has the header of this one (its src/jpeg_head.h) */

static const unsigned char GROUND[3] = {62, 57, 158};

typedef struct { unsigned char *to; size_t n, sz; } jpeg_out_t;

static void jpeg_put(void *ctx, void *data, int len) {
    jpeg_out_t *o = ctx;
    if (o->n + (size_t)len <= o->sz) memcpy(o->to + o->n, data, (size_t)len);
    o->n += (size_t)len;
}

/* The picture as a baseline JPEG with half the colour detail, without its header: that is the same for all of
 * them, but for the size. Returns the bytes, 0: not a JPEG or PNG of up to 256 px, or no room. */
static size_t picture_small(const unsigned char *in, size_t len, unsigned char *to, size_t sz, int *w, int *h) {
    int n;
    unsigned char *px = stbi_load_from_memory(in, (int)len, w, h, &n, 4);
    if (!px) return 0;
    for (int i = 0; i < *w * *h; i++) /* a station's logo may have no ground: the app's colour */
        for (int k = 0; k < 3; k++) px[i * 3 + k] = (unsigned char)((px[i * 4 + k] * px[i * 4 + 3] + GROUND[k] * (255 - px[i * 4 + 3])) / 255);
    jpeg_out_t o = {to, 0, sz};
    int ok = stbi_write_jpg_to_func(jpeg_put, &o, *w, *h, 3, px, JPEG_QUALITY);
    stbi_image_free(px);
    if (!ok || o.n > sz) return 0;
    size_t at = 2;
    while (at + 4 <= o.n && to[at] == 0xFF) {
        int last = to[at + 1] == 0xDA; /* the picture's data comes after this part */
        at += 2 + ((size_t)to[at + 2] << 8 | to[at + 3]);
        if (!last) continue;
        if (at >= o.n) return 0;
        memmove(to, to + at, o.n - at);
        return o.n - at;
    }
    return 0;
}
#endif
