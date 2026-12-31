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
/* Snapshot of the retained Android views only, premultiplied BGRA,
   top row first. Optional on hosts without a readable composition. */
typedef bool (*mg_phone_views)(void *pixels, int w, int h);
/* Only true during delivery of a fenced, rotating producer texture. */
bool mg_wp81_ring_frame(void *handle);
void mg_wp81_set_adaptive(bool enabled);
void mg_wp81_limit_gl(bool enabled);
void mg_wp81_set_gl_upload(mg_phone_upload upload, mg_phone_views views);
void mg_wp81_redraw(void);
void mg_wp81_refresh(unsigned hz);
unsigned mg_wp81_period_ns(void);
bool mg_wp81_gl_recent(void);
#ifdef __cplusplus
}
#endif
