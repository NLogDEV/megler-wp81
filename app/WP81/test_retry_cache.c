/* Portable correctness and relative timing of code generation vs lookup.
 * cc -O2 app/WP81/test_retry_cache.c -o /tmp/cache && /tmp/cache */
#include <assert.h>
#include <stdio.h>
#include <time.h>
#define MG_PAGE 4096
#include "../../core/src/arm/mg_wp81_cache.h"

static wp_retry_page page;
static u8 image[MG_PAGE*2];
static volatile unsigned checksum;

int main(void)
{
    static const u32 cases[]={0xecad0b08,0xe6832006,0xe24bd01c,0xf46e0aad,
                              0xe79f1001,0xe7d1201f,0x0ddf6bb3,0xe1a0e00f};
    u8 code[WP_RETRY_BYTES];
    assert(sizeof(page)<=MG_PAGE);
    for (unsigned i=0;i<sizeof(image);i+=4) mg_wr32(image+i,cases[(i/4)%MG_COUNT(cases)]);
    for (unsigned block=0;block<MG_PAGE;block+=WP_SPAN) {
        size_t left=MG_PAGE-block;
        wp_fill_page(&page,image+block,0x10000+block,block,left);
        for (unsigned pos=0;pos<WP_SPAN;pos+=4) {
            u8 *src=image+block+pos;
            size_t n=wp_retry_block(src,left-pos,0x10000+block+pos,code);
            const u8 *cached=wp_cached_slot(&page,src,pos,block+pos,left-pos);
            assert(page.valid[pos/4]==n && n<=WP_RETRY_BYTES);
            assert(n ? cached && !memcmp(cached,code,n) : !cached);
            src[0]^=1;
            assert(!wp_cached_slot(&page,src,pos,block+pos,left-pos));
            src[0]^=1;
        }
    }
    /* A conditional VLDR straddles the page boundary with its literal. */
    u8 *base=image+MG_PAGE-WP_SPAN;
    u8 *src=base+24;
    wp_fill_page(&page,base,0x11000-WP_SPAN,MG_PAGE-WP_SPAN,WP_SPAN+MG_PAGE);
    assert(!wp_cached_slot(&page,src,24,MG_PAGE-WP_SPAN+24,WP_SPAN-24));
    assert(wp_cached_slot(&page,src,24,MG_PAGE-WP_SPAN+24,WP_SPAN-24+MG_PAGE));
    src[wp_literal_offset(mg_rd32(src))]^=1;
    assert(!wp_cached_slot(&page,src,24,MG_PAGE-WP_SPAN+24,WP_SPAN-24+MG_PAGE));

    /* WebP loads d20 from the preceding page. The copy in the Thumb
       slot lives ahead of PC even though the ARM load points back. */
    u8 *at=image+MG_PAGE+128;
    u32 op=0xed5f4b5c;
    mg_wr32(at,op);
    assert(wp_float_literal(op) && wp_literal_offset(op)==-360);
    assert(!wp_float_literal(op&~0x100000)); /* VSTR */
    assert(!wp_float_literal(op|0xf0000000)); /* unconditional space */
    assert(!wp_retry_block(at,MG_PAGE-128,0x11080,code));
    wp_fill_page(&page,image+MG_PAGE,0x11000,0,MG_PAGE);
    assert(!page.valid[32]);
    wp_fill_page(&page,image+MG_PAGE,0x11000,MG_PAGE,MG_PAGE);
    assert(!wp_cached_slot(&page,at,128,359,MG_PAGE-128));
    const u8 *slot=wp_cached_slot(&page,at,128,360,MG_PAGE-128);
    assert(slot && mg_rd32(slot)==0x4b02eddf && !memcmp(slot+12,at-360,8));
    at[-353]^=1;
    assert(!wp_cached_slot(&page,at,128,360,MG_PAGE-128));
    /* Negative displacement from PC+8 can give a zero byte offset
       or cover part of the instruction itself. */
    mg_wr32(at,0xed1f0a02);
    assert(wp_retry_block(at,4,0x11080,code)==16 && mg_rd32(code+12)==mg_rd32(at));
    assert(!wp_literal_fits(0xed1f0b02,0,4));
    assert(wp_literal_fits(0xed1f0b03,4,4));
    assert(!wp_literal_fits(0xed1f0b03,3,4));
    /* Every instruction in a batched VFP block must remain unchanged. */
    for (unsigned i=0;i<WP_LOOKAHEAD;i+=4) mg_wr32(image+i,0xeeb00a40);
    wp_fill_page(&page,image,0x10000,0,MG_PAGE);
    assert(page.consumed[0]==WP_LOOKAHEAD);
    for (unsigned i=0;i<WP_LOOKAHEAD;i+=4) {
        image[i]^=1;
        assert(!wp_cached_slot(&page,image,0,0,MG_PAGE));
        image[i]^=1;
    }
    assert(!wp_cached_slot(&page,image,0,0,WP_LOOKAHEAD-4));
    assert(wp_cached_slot(&page,image,0,0,WP_LOOKAHEAD));
    /* Dispatch crossing a cache span, then at the end of a guest page. */
    u8 *load=image+WP_SPAN-4;
    mg_wr32(load,0xe79ac00c);
    mg_wr32(load+4,0xe12fff3c);
    wp_fill_page(&page,image,0x10000,0,MG_PAGE);
    assert(page.valid[WP_SLOTS-1]==16);
    load[8]^=1;
    assert(wp_cached_slot(&page,load,WP_SPAN-4,WP_SPAN-4,MG_PAGE-WP_SPAN+4));
    load[4]^=1;
    assert(!wp_cached_slot(&page,load,WP_SPAN-4,WP_SPAN-4,MG_PAGE-WP_SPAN+4));
    wp_fill_page(&page,image,0x10000,0,MG_PAGE);
    assert(page.valid[WP_SLOTS-1]==12);
    mg_wr32(image+MG_PAGE-4,0xe79ac00c);
    mg_wr32(image+MG_PAGE,0xe12fff3c);
    wp_fill_page(&page,base,0x11000-WP_SPAN,MG_PAGE-WP_SPAN,WP_SPAN);
    assert(page.valid[WP_SLOTS-1]==12);
    for (unsigned i=0;i<WP_SPAN+8;i+=4) mg_wr32(image+i,cases[(i/4)%MG_COUNT(cases)]);
    wp_fill_page(&page,image,0x10000,0,MG_PAGE);
    const unsigned iterations=2000000;
    clock_t t0=clock();
    for (unsigned i=0;i<iterations;i++) {
        unsigned pos=(i%WP_SLOTS)*4;
        size_t n=wp_retry_block(image+pos,MG_PAGE-pos,0x10000+pos,code);
        assert(n);
        checksum+=code[0];
    }
    clock_t t1=clock();
    for (unsigned i=0;i<iterations;i++) {
        unsigned pos=(i%WP_SLOTS)*4;
        const u8 *p=wp_cached_slot(&page,image+pos,pos,pos,MG_PAGE-pos);
        assert(p);
        checksum+=p[0];
    }
    clock_t t2=clock();
    printf("Cache boundary and invalidation checks passed. %u operations, emit %.2f ms, lookup %.2f ms\n",
            iterations,1000.0*(t1-t0)/CLOCKS_PER_SEC,1000.0*(t2-t1)/CLOCKS_PER_SEC);
    return 0;
}
