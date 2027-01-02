#ifndef MG_WP81_DIV_H
#define MG_WP81_DIV_H
#include "mg_wp81_scan.h"

/* libgcc's A32 division routines call shift helpers and save registers,
 * so the leaf translator cannot handle them. Match executable code even
 * in stripped objects. Branch displacements depend on the library layout.
 * Never redirect the EABI divide-by-zero handler or change its checks. */
enum wp_div_kind { WP_UDIV, WP_SDIV, WP_UDIVREM, WP_SDIVREM, WP_EABI_UDIVREM, WP_UIDIV32, WP_UIDIVMOD32, WP_DIV_COUNT };

static inline bool wp_div_steps(const u8 *p)
{
    for (u32 i=0; i<32; ++i) {
        const u8 *step=p+12*i;
        u32 shift=31-i, add=mg_rd32(step+4);
        /* cmp r0,r1,lsl #shift; addhs r3,r3,#(1<<shift); subhs r0,r0,r1,lsl #shift */
        u32 imm=add&255, rot=(add>>7)&30;
        if (mg_rd32(step)!=(0xe1500001u|(shift<<7)) || (add>>12)!=0x22833 ||
            ((imm>>rot)|(imm<<((32-rot)&31)))!=(1u<<shift) ||
            mg_rd32(step+8)!=(0x20400001u|(shift<<7))) return false;
    }
    return true;
}

static inline int wp_div_kind_at(const u8 *p, size_t left)
{
    if (left < 60) return -1;
    switch (mg_rd32(p)) {
    case 0xe52de004: {
        /* compiler-rt __aeabi_uidivmod. The signed wrapper has the same
           prologue, so also verify the entire unsigned helper it calls. */
        static const u32 head[] = {
            0xe52de004,0xe24dd004,0xe1a0200d,0xeb000002,0xe59d1000,0xe28dd004,0xe49df004,
            0xe3510001,0x3a000073,0x0a00006f,0xe1500001,0x3a00006a,0xe16fcf10,0xe16f3f11,
            0xe043300c,0xe28fcd06,0xe04cc103,0xe04cc183,0xe3a03000,0xe12fff1c
        };
        static const u32 tail[] = {
            0xe5820000,0xe1a00003,0xe12fff1e,0xe5820000,0xe3a00000,0xe12fff1e,
            0xe3a03000,0xe5823000,0xe12fff1e,0xe3a00000,0xeaffffff,0xe12fff1e
        };
        if (left>=512 && !memcmp(p,head,sizeof(head)) && wp_div_steps(p+80) &&
            !memcmp(p+464,tail,sizeof(tail))) return WP_UIDIVMOD32;
        break;
    }
    case 0xe3510001: {
        /* compiler-rt __udivsi3, including its computed jump into 32
           unrolled subtraction steps. The zero handler may move. */
        static const u32 head[] = {
            0xe3510001,0x3a00000b,0x012fff1e,0xe1500001,0x33a00000,0x312fff1e,
            0xe16fcf10,0xe16f3f11,0xe043300c,0xe28fce19,0xe04cc103,0xe04cc183,
            0xe3a03000,0xe12fff1c,0xe3b00000,0xe92d4080
        };
        if (left<464 || memcmp(p,head,sizeof(head)) || (mg_rd32(p+64)>>24)!=0xeb ||
            mg_rd32(p+68)!=0xe8bd8080 || mg_rd32(p+456)!=0xe1a00003 ||
            mg_rd32(p+460)!=0xe12fff1e) return -1;
        if (!wp_div_steps(p+72)) return -1;
        return WP_UIDIV32;
    }
    case 0xe3530000:
        /* GCC __aeabi_uldivmod can have a zero-sized dynamic symbol.
           Check the complete wrapper, allowing only the branch destinations
           for __aeabi_ldiv0 and __gnu_uldivmod_helper to vary. */
        if (mg_rd32(p+4)==0x03520000 && mg_rd32(p+8)==0x1a000004 &&
            mg_rd32(p+12)==0xe3510000 && mg_rd32(p+16)==0x03500000 &&
            mg_rd32(p+20)==0x13e01000 && mg_rd32(p+24)==0x13e00000 &&
            (mg_rd32(p+28)>>24)==0xea && mg_rd32(p+32)==0xe24dd008 &&
            mg_rd32(p+36)==0xe92d6000 && (mg_rd32(p+40)>>24)==0xeb &&
            mg_rd32(p+44)==0xe59de004 && mg_rd32(p+48)==0xe28dd008 &&
            mg_rd32(p+52)==0xe8bd000c && mg_rd32(p+56)==0xe12fff1e)
            return WP_EABI_UDIVREM;
        break;
    case 0xe1530001:
        if (left >= 268 && mg_rd32(p+4)==0x01520000 && mg_rd32(p+8)==0xe92d4ff8 &&
            mg_rd32(p+20)==0x8a000039 && mg_rd32(p+0xa4)==0xe2988001 &&
            mg_rd32(p+0xa8)==0xe2a99000 && mg_rd32(p+0xac)==0xe0962006 &&
            mg_rd32(p+0xb0)==0xe0a73007 && mg_rd32(p+0xd0)==0x1affffef &&
            mg_rd32(p+264)==0xe8bd8ff8) return WP_UDIV;
        break;
    case 0xe3510000:
        if (left >= 380 && mg_rd32(p+4)==0xe1a0c003 && mg_rd32(p+8)==0xe92d4ff7 &&
            mg_rd32(p+12)==0xe1a0e002 && mg_rd32(p+0x108)==0xe0940004 &&
            mg_rd32(p+0x10c)==0xe0a51005 && mg_rd32(p+0x12c)==0x1affffef &&
            mg_rd32(p+372)==0xe28dd00c && mg_rd32(p+376)==0xe8bd8ff0) return WP_SDIV;
        break;
    case 0xe92d40f8:
        if ((mg_rd32(p+20)>>24)!=0xeb || mg_rd32(p+24)!=0xe59dc018 ||
            mg_rd32(p+52)!=0xe1cc20f0 || mg_rd32(p+56)!=0xe8bd80f8) break;
        if (mg_rd32(p+4)==0xe1a07002 && mg_rd32(p+8)==0xe1a04000 &&
            mg_rd32(p+16)==0xe1a06003 && mg_rd32(p+48)==0xe0c53003) return WP_UDIVREM;
        if (mg_rd32(p+4)==0xe1a04002 && mg_rd32(p+8)==0xe1a06000 &&
            mg_rd32(p+16)==0xe1a05003 && mg_rd32(p+48)==0xe0c73003) return WP_SDIVREM;
        break;
    }
    return -1;
}

static inline unsigned wp_div_patch(u8 *seg, size_t size, const u32 target[WP_DIV_COUNT],
                                    u32 address, void (*record)(void *, u8 *), void *ctx)
{
    unsigned mask=0;
    for (size_t i=(0u-(uintptr_t)seg)&3u; i<size && size-i>=60; i+=4) {
#if defined(__ARM_NEON) || defined(_M_ARM)
        /* Bits common to every first word in wp_div_kind_at. Only the
           exact decoder may match a helper. Check 16 words per branch
           on the large, mostly Thumb, WebView and game text segments. */
        if (size-i >= 64) {
            const uint32x4_t mask=vdupq_n_u32(0xf1811f02), key=vdupq_n_u32(0xe1010000);
            uint32x4_t hit=vdupq_n_u32(0);
            for (unsigned j=0;j<64;j+=16) {
                uint32x4_t x=vreinterpretq_u32_u8(vld1q_u8(seg+i+j));
                hit=vorrq_u32(hit,vceqq_u32(vandq_u32(x,mask),key));
            }
            if (!vget_lane_u64(vreinterpret_u64_u32(vorr_u32(vget_low_u32(hit),vget_high_u32(hit))),0)) {
                i+=60;
                continue;
            }
        }
#endif
        /* Every supported helper begins with unconditional ARM code. */
        if ((seg[i+3] & 0xf0) != 0xe0) continue;
        int kind=wp_div_kind_at(seg+i,size-i);
        if (kind<0 || !(target[kind]&1)) continue;
        if (kind==WP_UIDIV32 || kind==WP_UIDIVMOD32) {
            u8 *p=seg+i;
            mg_wr32(p,0xe51ff004);       /* A32 ldr pc,[pc,#-4] */
            mg_wr32(p+4,address+(u32)i+9);
            mg_wr32(p+8,0xbf00b911);     /* cbnz r1,+16; nop */
            mg_wr32(p+12,0xf004f8df);    /* ldr.w pc,[pc,#4] -> +20 */
            mg_wr32(p+16,0xf004f8df);    /* ldr.w pc,[pc,#4] -> +24 */
            mg_wr32(p+20,address+(u32)i+(kind==WP_UIDIV32 ? 56 : 500)); /* original divide-by-zero path */
            mg_wr32(p+24,target[kind]);
            record(ctx,p+4);
            record(ctx,p+20);
            mask |= 1u<<kind;
            i+=24;
            continue;
        }
        if (kind==WP_EABI_UDIVREM) {
            /* Switch to Thumb before the first comparison. Preserve the
               original zero-divisor path at +12, including its PLT branch.
               The EABI stub returns the remainder in r2:r3, not on stack. */
            u8 *p=seg+i;
            mg_wr32(p,0xe51ff004);
            mg_wr32(p+4,address+(u32)i+33);
            mg_wr32(p+32,0xb90bb912); /* cbnz r2,+40; cbnz r3,+40 */
            mg_wr32(p+36,0xf004f8df); /* ldr.w pc,[pc,#4] -> +44 */
            mg_wr32(p+40,0xf004f8df); /* ldr.w pc,[pc,#4] -> +48 */
            mg_wr32(p+44,address+(u32)i+12);
            mg_wr32(p+48,target[kind]);
            record(ctx,p+4);
            record(ctx,p+44);
            mask |= 1u<<kind;
            i+=56;
            continue;
        }
        mg_wr32(seg+i,0xe51ff004); /* ldr pc,[pc,#-4], interworking */
        mg_wr32(seg+i+4,target[kind]);
        mask |= 1u<<kind;
        i+=4;
    }
    return mask;
}
#endif
