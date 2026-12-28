#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* WP8.1 shell extension. Pixels belong to the core and are bottom row first.
   The consumer must finish copying them before returning. */
typedef bool (*mg_phone_upload)(int layer, const void *pixels, int w, int h, bool bgra);
void mg_wp81_set_gl_upload(mg_phone_upload upload);
void mg_wp81_redraw(void);
#ifdef __cplusplus
}
#endif
