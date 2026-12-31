#ifndef MG_WP81_CACHE_H
#define MG_WP81_CACHE_H

#include "mg_wp81_translate.h"
#include "mg_wp81_context.h"

/* Branches need only a continuation. A common V8 frame entry also saves
   fp and lr and sets fp to the new sp. Keep stack writes in guest code.
   The PC-relative loads use the corresponding word on the next RW page. */
static inline u32 wp_branch_target(u32 w, u32 pc, u32 flags)
{
    if ((w & 0x0f000000) != 0x0a000000 || (w >> 28) == 15) return 0;
    if (!wp_condition(w >> 28, flags)) return pc + 4;
    return pc + 8 + ((w & 0x7fffff) - (w & 0x800000)) * 4u;
}

static inline bool wp_frame_entry(const u8 *src, size_t left)
{
    return left >= 8 && mg_rd32(src) == 0xe92d4800 && mg_rd32(src+4) == 0xe1a0b00d;
}

static inline void wp_frame_stub(u8 *out)
{
    mg_wr32(out, 0x4800e92d);    /* push.w {fp,lr} */
    mg_wr16(out+4, 0x46eb);      /* mov fp,sp */
    mg_wr16(out+6, 0xbf00);
    mg_wr32(out+8, 0xfffcf8df);  /* ldr.w pc,[pc,#4092] */
    mg_wr32(out+12, 0);
}

/* Immutable after publication. Each slot has a known start address even
   when its neighbours are Thumb code, literals or the middle of a loop.
   Only a fault at a verified guest A32 PC selects that slot. */
#define WP_SLOTS 64
#define WP_SPAN (4*WP_SLOTS)
typedef struct wp_retry_page {
    u8 code[WP_SLOTS][WP_RETRY_BYTES];
    u8 source[WP_SPAN+WP_LOOKAHEAD-4];
    u8 valid[WP_SLOTS];
    u8 consumed[WP_SLOTS];
} wp_retry_page;

static inline void wp_fill_page(wp_retry_page *page,const u8 *base,u32 pc,size_t before,size_t left)
{
    size_t n=MG_PAGE-(pc&(MG_PAGE-1));
    if (n>sizeof(page->source)) n=sizeof(page->source);
    memcpy(page->source,base,n);
    for (u32 i=0;i<WP_SLOTS;i++) {
        size_t pos=4*i;
        u32 w=mg_rd32(page->source+pos);
        /* Normal decoding uses only the snapshot. Floating-point
           constants can be further away in the same readable region. */
        size_t len=wp_float_literal(w)?
            wp_retry_emit(base+pos,before+pos,left-pos,pc+pos,page->code[i],&page->consumed[i]):
            wp_retry_emit(page->source+pos,0,n-pos,pc+pos,page->code[i],&page->consumed[i]);
        page->valid[i]=(u8)len;
    }
}

static inline const u8 *wp_cached_slot(const wp_retry_page *page,const u8 *src,u32 pos,size_t before,size_t left)
{
    u32 i=pos/4;
    /* JITs may patch unrelated code in the same span. Compare only the
       consumed instructions and avoid memcmp for the common single op. */
    size_t bytes=page->consumed[i];
    if (!page->valid[i] || left<bytes) return NULL;
    u32 w=mg_rd32(src);
    if (w!=mg_rd32(page->source+pos)) return NULL;
    if (bytes>4 && memcmp(page->source+pos+4,src+4,bytes-4)) return NULL;
    if (wp_float_literal(w)) {
        if (!wp_literal_fits(w,before,left)) return NULL;
        int off=wp_literal_offset(w);
        size_t size=(w&256)?8:4;
        size_t literal=(w>>28)<14?16:12;
        if (memcmp(src+off,page->code[i]+literal,size)) return NULL;
    }
    return page->code[i];
}
#endif
