#ifndef MG_YUV420_H
#define MG_YUV420_H

#include <stdint.h>
#include <stdbool.h>

/* Borrowed video planes in display order. NV12 interleaves UV in u and
 * leaves v null. I420 stores U and V separately with equal row strides. */
typedef struct mg_yuv420 {
    int width, height;
    int stride, chroma_stride;
    const uint8_t *y, *u, *v;
    bool bt709, full_range;
} mg_yuv420;

#ifdef __cplusplus
extern "C" {
#endif

/* Convert the visible rectangle synchronously. No pointers are retained.
 * The default conversion is limited-range BT.601 to opaque BGRA. */
void mg_yuv420_render(const mg_yuv420 *frame, uint8_t *dst, int stride, bool rgba);

#ifdef __cplusplus
}
#endif
#endif
