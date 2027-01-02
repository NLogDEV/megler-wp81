#ifndef MG_WP81_TRANSLATE_H
#define MG_WP81_TRANSLATE_H
#include "../mg_base.h"
#include "mg_wp81_extra.h"

/* Compile a bounded A32 leaf into a temporary Thumb-2 buffer. No PC
 * operands, external branches, stack changes or calls. Publish only if
 * every instruction and branch target is accounted for. */
#define WP_LEAF_MAX 128
static inline size_t wp_translate(const u8 *src, size_t bytes, u8 *out)
{
    static const u16 op[] = {0xea00,0xea80,0xeba0,0xebc0,0xeb00,0xeb40,0xeb60,0,
                             0xea00,0xea80,0xeba0,0xeb00,0xea40,0xea4f,0xea20,0xea6f};
    u16 offset[WP_LEAF_MAX];
    if (bytes < 8 || bytes > WP_LEAF_MAX * 4 || bytes % 4 ||
        mg_rd32(src+bytes-4) != 0xe12fff1e) return 0;
    size_t n = bytes/4, used = 0;
    for (size_t i=0; i<n; i++) {
        u32 w=mg_rd32(src+4*i), c=w>>28, x=w&0x0fffffff;
        u32 rn=(w>>16)&15, rd=(w>>12)&15, rm=w&15;
        offset[i]=(u16)used;
        /* Advanced SIMD data processing and structure transfers have
         * identical operands in T32. Move the prefix and U bit. */
        if ((w&0xfe000000u)==0xf2000000u || (w>>24)==0xf4) {
            if ((w>>24)==0xf4 && ((w&0x100000) || rn>=13 || rm==14)) return 0;
            u16 prefix=(w>>24)==0xf4 ? 0xf900 : ((w>>24)==0xf3 ? 0xff00 : 0xef00);
            mg_wr16(out+used,(u16)(prefix|((w>>16)&255)));
            mg_wr16(out+used+2,(u16)w);
            used+=4;
            continue;
        }
        if (c==15) return 0;
        if ((x>>24)==10) {
            /* Local B or Bcc. Resolve displacements after IT expansion. */
            used+=2;
            continue;
        }
        if (c!=14) { mg_wr16(out+used,(u16)(0xbf08|(c<<4))); used+=2; }
        if (x==0x012fff1e) {
            mg_wr16(out+used,0x4770);
            used+=2;
            continue;
        }
        u16 a,b;
        if ((x&0x0fb00000)==0x03000000) {
            /* MOVW/MOVT imm4:i:imm3:imm8 */
            if (!wp_gpr(rd)) return 0;
            a=(u16)(0xf240|((w>>15)&128)|((w>>1)&1024)|rn);
            b=(u16)(((w&0x700)<<4)|(rd<<8)|(w&255));
        } else if ((x&0x0fff0ff0)==0x016f0f10) {
            if (!wp_gpr(rd) || !wp_gpr(rm)) return 0;
            a=(u16)(0xfab0|rm);
            b=(u16)(0xf080|(rd<<8)|rm);
        } else if ((x&0x0ff0f0f0)==0x00000090) {
            u32 rs=(w>>8)&15;
            if (!wp_gpr(rn) || !wp_gpr(rm) || !wp_gpr(rs)) return 0;
            a=(u16)(0xfb00|rm);
            b=(u16)(0xf000|(rn<<8)|rs);
        } else if ((x&0x0ff000d0)==0x07500010 || (x&0x0ff000d0)==0x075000d0) {
            /* SMMUL, SMMLA and SMMLS, including rounded forms. A32
               puts the destination in bits 19:16 and the accumulator in
               bits 15:12. Only the add form allows Ra=15 (no addend). */
            bool subtract=(x&0x80)!=0;
            u32 rs=(x>>8)&15;
            if (!wp_gpr(rn) || !wp_gpr(rm) || !wp_gpr(rs) ||
                (!wp_gpr(rd) && (subtract || rd!=15))) return 0;
            a=(u16)((subtract?0xfb60:0xfb50)|rm);
            b=(u16)((rd<<12)|(rn<<8)|((x>>1)&16)|rs);
        } else if ((x&0x0fa00090)==0x01800090 && (x&0x60)) {
            /* STRH/LDRH/LDRSB/LDRSH, positive offset without writeback.
               The other two store encodings are doubleword transfers. */
            u32 kind=(w>>5)&3, load=(w>>20)&1;
            if (rn==15 || rd==13 || rd==15 || (kind!=1 && !load)) return 0;
            a=(u16)((kind==1?0xf820:kind==2?0xf900:0xf920)|(load<<4)|rn);
            b=(u16)(rd<<12);
            if (w&0x400000) {
                a|=128;
                b|=((w>>4)&0xf0)|rm;
            } else {
                if ((w&0xf00) || rm==13 || rm==15) return 0;
                b|=rm;
            }
        } else if ((x&0x0fa00070)==0x07800000) {
            /* Register-offset word/byte transfers. T32 accepts a positive
               offset with LSL #0..3. Keep SP as a base, never as an index. */
            u32 shift=(w>>7)&31;
            if (rn==15 || rd==13 || rd==15 || rm==13 || rm==15 || shift>3) return 0;
            a=(u16)(0xf800|((w&0x400000)?0:64)|((w>>16)&16)|rn);
            b=(u16)((rd<<12)|(shift<<4)|rm);
        } else if ((x&0x0fa00000)==0x05800000) {
            /* Positive immediate word/byte LDR and STR without writeback. */
            if (rn==15 || rd==13 || rd==15) return 0;
            a=(u16)(0xf880 | ((w&0x400000)?0:64) | ((w>>16)&16) | rn);
            b=(u16)w;
        } else if ((x&0x0fa00000)==0x05000000) {
            /* Negative immediate offset, no writeback. */
            if (rn==15 || rd==13 || rd==15 || (w&0xf00)) return 0;
            a=(u16)(0xf800|((w&0x400000)?0:64)|((w>>16)&16)|rn);
            b=(u16)((rd<<12)|0xc00|(w&255));
        } else if ((x&0x0f200000)==0x04000000) {
            /* Post-indexed word/byte transfers. T32 has an 8-bit offset
               and an explicit writeback bit. Exclude unprivileged forms. */
            if (rn>=13 || rd>=13 || rn==rd || (w&0xf00)) return 0;
            a=(u16)(0xf800 | ((w&0x400000)?0:64) | ((w>>16)&16) | rn);
            b=(u16)((rd<<12)|0x900|((w>>14)&0x200)|(w&255));
        } else if ((x>>26)==0) {
            u32 k=(w>>21)&15, s=(w>>20)&1;
            bool test=k>=8 && k<=11, mov=k==13 || k==15;
            if (!op[k] || (rn==13 && (k!=2 && k!=4 && k!=10)) || rn==15 || rd==13 || rd==15 ||
                (test && (!s || rd)) || (mov && rn)) return 0;
            a=(u16)(op[k]|(s<<4)|rn);
            b=(u16)((test?15:rd)<<8);
            if (w&0x02000000) {
                u32 imm=w&255, rot=(w>>7)&30;
                if (rot) {
                    /* A32 rotates an 8-bit field. T32 normalizes the high
                       bit into bit 7, then rotates by 8..31. A short T32
                       literal preserves C, so refuse it if A32 sets C. */
                    imm=(imm>>rot)|(imm<<(32-rot));
                    if (imm<=255) {
                        if (s && (k<2 || k>=12 || k==8 || k==9)) return 0;
                    } else {
                        u32 shift=24;
                        while (!(imm>>(shift+7))) --shift;
                        if (imm&((1u<<shift)-1)) return 0;
                        imm=((32-shift)<<7)|((imm>>shift)&127);
                    }
                }
                a=(u16)(a+0x600);
                a|=(imm&0x800)>>1;
                b|=((imm&0x700)<<4)|(imm&255);
            } else {
                if ((w&16) || rm==13 || rm==15) return 0;
                u32 sh=(w>>7)&31;
                b|=(u16)(((sh>>2)<<12)|((sh&3)<<6)|((w>>1)&48)|rm);
            }
        } else return 0;
        mg_wr16(out+used,a); mg_wr16(out+used+2,b); used+=4;
    }
    for (size_t i=0; i<n; i++) {
        u32 w=mg_rd32(src+4*i);
        if (((w>>24)&15)!=10) continue;
        int dest=(int)i+2+(int)(w&0x7fffff)- (int)(w&0x800000);
        if (dest<0 || dest>=(int)n) return 0;
        int d=(offset[dest]-offset[i]-4)/2;
        if ((w>>28)!=14 && (d < -128 || d > 127)) return 0;
        mg_wr16(out+offset[i],(u16)((w>>28)==14 ? 0xe000|(d&2047) : 0xd000|((w>>28)<<8)|(d&255)));
    }
    return used;
}

/* On an exception we know the actual instruction boundary, even in a
 * stripped library. Compile the interrupted operation, or a complete
 * counted transfer loop when it fits on this page. Never assume LR is a
 * return address in the middle of a function. The synthetic final BX LR
 * gives the leaf translator a local end label, replaced by an absolute
 * interworking jump to the first unconsumed ARM word. */
#define WP_RETRY_BYTES 48
#define WP_LOOKAHEAD 24
static inline void wp_jump_arm(u8 *out, u32 target)
{
    mg_wr32(out,0xf000f8df); /* ldr.w pc,[pc,#0] */
    mg_wr32(out+4,target);
}

/* These VFP instructions keep the operand fields in Thumb-2. Exclude
   PC-relative operands, invalid register lists and system registers. */
static inline bool wp_vfp(u32 w)
{
    if ((w&0xe00)!=0xa00) return false;
    u32 rn=(w>>16)&15, rd=(w>>12)&15;
    if ((w>>24)==0xee) {
        if (!(w&16)) return true; /* VFP data processing */
        if (wp_gpr(rd) && ((w&0xffe00f7f)==0xee000a10 ||
            ((w&0xff000f10)==0xee000b10 && ((w&0x00900000)!=0x00900000 || (w&0x400020))))) return true; /* VMOV/VDUP */
        return ((w&0xffff0fff)==0xeef10a10 && rd!=13) || /* VMRS, including NZCV */
               ((w&0xffff0fff)==0xeee10a10 && rd!=13 && rd!=15); /* VMSR */
    }
    if ((w&0xfe000000)!=0xec000000 || rn==15) return false;
    if ((w&0xffe00ed0)==0xec400a10) { /* VMOV between two core regs and D or two S */
        return rn!=13 && rd!=13 && rd!=15 && (!(w&0x100000) || rn!=rd) &&
               ((w&256) || (w&0x2f)!=0x2f);
    }
    if ((w&0x01200000)==0x01000000) return true; /* VLDR/VSTR */
    if ((w&0x01800000)!=0x00800000 && (w&0x01a00000)!=0x01200000) return false;
    u32 count=w&255, high=(w>>22)&1;
    if (w&256) {
        u32 first=rd|(high<<4);
        return count && !(count&1) && count<=32 && first+count/2<=32;
    }
    return count && 2*rd+high+count<=32;
}

/* Unconditional LDR ip,[Rn,Rm,LSL #n]. The leaf emitter checks register
   and shift restrictions before this load can be combined with BLX. */
static inline bool wp_dispatch_load(u32 w) { return (w&0xfff0f070)==0xe790c000; }

static inline size_t wp_retry_one(const u8 *src, size_t left, u32 pc, u8 *out, u8 *consumed)
{
    u32 words[6], n=1;
    if (left<4 || (pc&3)) return 0;
    words[0]=mg_rd32(src);
    u32 op=words[0]&0x0fffffffu, cond=words[0]>>28;
    /* BL/BLX must link to guest PC+4, not the translation page. Load
       the original LR and destination without scratch registers or stack.
       In unconditional BLX immediate, bit 24 supplies target bit 1. */
    bool exchange=cond==15 && (op>>25)==5;
    bool indirect=cond!=15 && (op&0x0ffffff0)==0x012fff30;
    if (exchange || indirect || (op>>24)==11) {
        if (indirect && (op&15)>=13) return 0; /* LR may itself be the target */
        u8 *call=out;
        if (cond<14) {
            mg_wr16(out,(u16)(0xd008|((cond^1)<<8))); /* inverse to +20 */
            mg_wr16(out+2,0xbf00);
            call+=4;
        }
        mg_wr32(call,0xe004f8df); /* ldr.w lr,[pc,#4] */
        mg_wr32(call+8,pc+4);
        if (indirect) {
            mg_wr16(call+4,(u16)(0x4700|((op&15)<<3)));
            mg_wr16(call+6,0xbf00);
            mg_wr32(call+12,0);
        } else {
            u32 disp=((op&0x7fffff)-(op&0x800000))*4u;
            u32 dest=pc+8+disp;
            if (exchange) dest|=1|((op>>23)&2);
            mg_wr32(call+4,0xf004f8df); /* ldr.w pc,[pc,#4] */
            mg_wr32(call+12,dest);
        }
        if (cond>=14) return 16;
        wp_jump_arm(out+20,pc+4);
        return 28;
    }
    /* NEON has the unconditional prefix, not a condition to test. The
       leaf emitter already knows these encodings. Batch adjacent vector
       operations but stop at a memory operation or a guest page edge. */
    if (cond==15) {
        size_t len=0;
        while (len<WP_LOOKAHEAD && left>=len+4) {
            u32 w=mg_rd32(src+len);
            bool transfer=(w>>24)==0xf4;
            if ((w&0xfe000000)!=0xf2000000 && !transfer) break;
            if (transfer) {
                /* LR is a valid base (including writeback) inside a
                   function. Only the speculative leaf needs it intact. */
                if (len || (w&0x100000) || ((w>>16)&15)==15) break;
                mg_wr16(out,(u16)(0xf900|((w>>16)&255)));
                mg_wr16(out+2,(u16)w);
                len=4;
                break;
            }
            words[0]=w;
            words[1]=0xe12fff1e;
            if (wp_translate((const u8 *)words,8,out+len)!=6) break;
            len+=4;
        }
        if (!len) return 0;
        *consumed=(u8)len;
        wp_jump_arm(out+len,pc+(u32)len);
        return len+8;
    }
    if (wp_vfp(words[0])) {
        mg_wr16(out,(u16)(words[0]>>16));
        mg_wr16(out+2,(u16)words[0]);
        /* WebView clears stack slots with VSTMIA SP!, CMP SP,Rm, BNE.
           Keep the loop local, including the final comparison flags. */
        if (words[0]==0xecad0b08 && left>=12 && (mg_rd32(src+4)&0xfffffff0)==0xe15d0000 &&
            (mg_rd32(src+4)&15)<13 && mg_rd32(src+8)==0x1afffffc) {
            mg_wr16(out+4,(u16)(0x4585|((mg_rd32(src+4)&15)<<3)));
            mg_wr16(out+6,0xd1fb);
            *consumed=12;
            wp_jump_arm(out+8,pc+12);
            return 16;
        }
        size_t len=4;
        /* Batch adjacent arithmetic/VMOV/VMRS, stopping before memory. */
        while (len<WP_LOOKAHEAD && left>=len+4) {
            u32 next=mg_rd32(src+len);
            if ((next>>24)!=0xee || !wp_vfp(next)) break;
            mg_wr16(out+len,(u16)(next>>16));
            mg_wr16(out+len+2,(u16)next);
            len+=4;
        }
        *consumed=(u8)len;
        wp_jump_arm(out+len,pc+(u32)len);
        return len+8;
    }
    /* Common A32 frame setup and returns, including single-register
       push/pop encodings. Never change SP in a speculative leaf rewrite. */
    if (cond==14) {
        u32 regs=op&65535;
        u32 rd=(op>>12)&15;
        u32 rn=(op>>16)&15, rm=op&15;
        if ((op&0x0fff0fff)==0x01a0000f && wp_gpr(rd)) {
            mg_wr32(out,0x0004f8df|(rd<<28)); /* MOV Rd,PC */
            mg_wr32(out+4,0xf004f8df);
            mg_wr32(out+8,pc+8);
            mg_wr32(out+12,pc+4);
            return 16;
        }
        if (op==0x092dffff) {
            /* WebView's full register snapshot. Save the original SP
               and ARM PC in their slots, then restore temporary LR. */
            wp_add_offset(out,13,13,64,false);
            mg_wr32(out+4,0x1fffe88d);  /* stmia sp,{r0-r12} */
            mg_wr32(out+8,0xe038f8cd);
            wp_add_offset(out+12,14,13,64,true);
            mg_wr32(out+16,0xe034f8cd);
            mg_wr32(out+20,0xe010f8df); /* ldr lr,[pc,#16] */
            mg_wr32(out+24,0xe03cf8cd);
            mg_wr32(out+28,0xe038f8dd);
            wp_jump_arm(out+32,pc+4);
            mg_wr32(out+40,pc+8);
            return 44;
        }
        if ((op>>20)==0x089 && rn<13 && !(regs&0xa000) && (regs&(regs-1))) {
            /* LDMIA without writeback, including LDM fp,{fp,lr}. */
            mg_wr16(out,(u16)(0xe890|rn));
            mg_wr16(out+2,(u16)regs);
            wp_jump_arm(out+4,pc+4);
            return 12;
        }
        if ((op&0x0fe00fff)==0x02e00000 && wp_gpr(rn) && wp_gpr(rd)) {
            /* RSC Rd,Rn,#0 in the high half of 64-bit negation.
               Only ADCS updates flags when requested. */
            mg_wr16(out,0xea6f);
            mg_wr16(out+2,(u16)((rd<<8)|rn));
            mg_wr16(out+4,(u16)(0xf140|((op>>16)&16)|rd));
            mg_wr16(out+6,(u16)(rd<<8));
            wp_jump_arm(out+8,pc+4);
            return 16;
        }
        if ((op&0x0f200010)==0x06000000) {
            /* Register post-index: access the old address, then update
               without flags. A load must leave its index available. */
            if (rn>=13 || rd==13 || rd==15 || rm==13 || rm==15 ||
                rn==rd || ((op&0x100000) && rd==rm)) return 0;
            words[0]=0xe5800000|(op&0x005ff000);
            words[1]=((op&0x800000)?0xe0800000:0xe0400000)|(rn<<16)|(rn<<12)|(op&0xfff);
            words[2]=0xe12fff1e;
            if (wp_translate((const u8 *)words,12,out)!=10) return 0;
            wp_jump_arm(out+8,pc+4);
            return 16;
        }
        bool indexed=(op&0x0fbf0ff0)==0x079f0000; /* LDR{B} Rd,[PC,Rm] */
        bool add=(op&0x0ff00ff0)==0x00800000 && (rn==15 || rm==15);
        u32 base=rn==15 ? rm : rn;
        if ((indexed || add) && wp_gpr(rd) && base!=13 && base!=15) {
            /* Read the original PC+8, even when Rd aliases the input.
               Split it into non-flag-setting ADD immediates, using only
               Rd. Never cache a runtime index or the contents of a GOT. */
            n=0;
            for (u32 shift=0; shift<32; shift+=8) {
                u32 byte=((pc+8)>>shift)&255;
                if (!byte && (shift!=24 || n)) continue;
                words[n++]=0xe2800000|(base<<16)|(rd<<12)|(((32-shift)&31)<<7)|byte;
                base=rd;
            }
            if (indexed) words[n++]=0xe5900000|(op&0x400000)|(rd<<16)|(rd<<12);
            words[n]=0xe12fff1e;
            size_t len=wp_translate((const u8 *)words,(n+1)*4,out);
            if (!len) return 0;
            len-=2;
            if (add && left>=8 && mg_rd32(src+4)==(0xe12fff10|rd)) {
                mg_wr16(out+len,(u16)(0x4700|(rd<<3))); /* WebView ADD + BX */
                *consumed=8;
                return len+2;
            }
            wp_jump_arm(out+len,pc+4);
            return len+8;
        }
        if (rd<13 && ((op>>16)==0x028f || (op>>16)==0x024f)) {
            /* ADR computes from the original PC, including the A32 bias. */
            u32 imm=op&255, rot=(op>>7)&30;
            imm=(imm>>rot)|(imm<<((32-rot)&31));
            mg_wr16(out,0xf8df);
            mg_wr16(out+2,(u16)((rd<<12)|4));
            mg_wr32(out+4,0xf004f8df);
            mg_wr32(out+8,pc+8+((op>>16)==0x028f ? imm : 0u-imm));
            mg_wr32(out+12,pc+4);
            return 16;
        }
        if (rd<13 && !(op&0xf00) && ((op>>16)==0x028d || (op>>16)==0x024d)) {
            /* ADDW/SUBW rd,sp,#imm8 */
            mg_wr16(out,(op>>16)==0x028d ? 0xf20d : 0xf2ad);
            mg_wr16(out+2,(u16)((rd<<8)|(op&255)));
            wp_jump_arm(out+4,pc+4);
            return 12;
        }
        if (op==0x049df004) {
            mg_wr16(out,0xbd00); /* pop {pc} */
            return 2;
        }
        u16 insn=0;
        if (op==0x052de004) insn=0xb500; /* push {lr} */
        else if ((op&0x0ffffff0)==0x015d0000 && rm<13) insn=(u16)(0x4585|(rm<<3)); /* cmp sp,rm */
        else if ((op&0x0ffffff0)==0x01a0d000 && rm<13) insn=(u16)(0x4685|(rm<<3)); /* mov sp,rm */
        else if ((op&0x0fff0fff)==0x01a0000d && wp_gpr(rd))
            insn=(u16)(0x4668|((op>>12)&7)|((op>>8)&128)); /* mov rd,sp */
        else if ((op&0x0fffff03)==0x024dd000) insn=(u16)(0xb080|((op&255)>>2)); /* sub sp */
        else if ((op&0x0fffff03)==0x028dd000) insn=(u16)(0xb000|((op&255)>>2)); /* add sp */
        if (insn) {
            mg_wr16(out,insn);
            mg_wr16(out+2,0xbf00);
            wp_jump_arm(out+4,pc+4);
            return 12;
        }
        bool pop=(op>>16)==0x08bd;
        if ((pop || (op>>16)==0x092d) && (regs&(regs-1)) && !(regs&0x2000) &&
            (!(regs&0x8000) || (pop && !(regs&0x4000)))) {
            mg_wr16(out,(u16)((op>>16)|0xe000));
            mg_wr16(out+2,(u16)regs);
            if (regs&0x8000) return 4;
            wp_jump_arm(out+4,pc+4);
            return 12;
        }
    }
    /* ARM linker veneer: ldr ip,[pc]; add pc,ip,pc; .word delta.
       Both PC reads refer to the original image. Preserve ip, LR and NZCV. */
    if (left>=8 && words[0]==0xe59fc000 &&
        (mg_rd32(src+4)==0xe08cf00f || mg_rd32(src+4)==0xe08ff00c)) {
        if (left<12) return 0;
        u32 delta=mg_rd32(src+8);
        if (delta&3) return 0;
        mg_wr32(out,0xc004f8df);   /* ldr.w ip,[pc,#4] */
        mg_wr32(out+4,0xf004f8df); /* ldr.w pc,[pc,#4] */
        mg_wr32(out+8,delta);
        mg_wr32(out+12,pc+12+delta);
        *consumed=12;
        return 16;
    }
    if (cond==14 && (op&0x0f3f0000)==0x051f0000 && wp_gpr((op>>12)&15)) {
        /* Literal load. Keep the address in the retry page and load the
           value afresh each time, including across guest page boundaries. */
        u32 rd=(op>>12)&15, off=op&4095;
        mg_wr32(out,0x0008f8df|(rd<<28));
        mg_wr16(out+4,(u16)(((op&0x400000)?0xf890:0xf8d0)|rd));
        mg_wr16(out+6,(u16)(rd<<12));
        mg_wr32(out+8,0xf004f8df);
        mg_wr32(out+12,pc+8+((op&0x800000)?off:0u-off));
        mg_wr32(out+16,pc+4);
        return 20;
    }
    /* A32 B and BX use the guest PC or register. */
    if ((op>>24)==10) {
        u32 disp=((op&0x7fffff)-(op&0x800000))*4u;
        if (cond==14) {
            wp_jump_arm(out,pc+8+disp);
            return 8;
        }
        mg_wr16(out,(u16)(0xd004|((cond^1)<<8))); /* inverse condition to +12 */
        mg_wr16(out+2,0xbf00);
        wp_jump_arm(out+4,pc+8+disp);
        wp_jump_arm(out+12,pc+4);
        return 20;
    }
    if ((op&0x0ffffff0)==0x012fff10 && (op&15)!=15) {
        u16 bx=(u16)(0x4700|((op&15)<<3));
        if (cond==14) {
            mg_wr16(out,bx);
            return 2;
        }
        mg_wr16(out,(u16)(0xd000|((cond^1)<<8))); /* inverse condition to +4 */
        mg_wr16(out+2,bx);
        wp_jump_arm(out+4,pc+4);
        return 12;
    }
    if (left>=12 && (words[0]&0xff200000)==0xe4000000 &&
        (mg_rd32(src+4)&0xfff00fff)==0xe2500001 && mg_rd32(src+8)==0x1afffffc) {
        u32 sub=mg_rd32(src+4);
        if (((sub>>16)&15)==((sub>>12)&15) && ((sub>>12)&15)<13) {
            words[1]=sub;
            words[2]=0x1afffffc;
            *consumed=12;
            n=3;
        }
    }
    words[n]=0xe12fff1e;
    size_t len=wp_translate((const u8 *)words,(n+1)*4,out);
    if (!len) return 0;
    len-=2;
    /* WebView dispatch table. Keep the dynamic target in ip, and link
       to the guest instruction after BLX, even if the target is Thumb. */
    if (len==4 && wp_dispatch_load(words[0]) && left>=8 && mg_rd32(src+4)==0xe12fff3c) {
        mg_wr32(out+4,0xe004f8df); /* ldr.w lr,[pc,#4] */
        *consumed=8;
        mg_wr16(out+8,0x4760);     /* bx ip */
        mg_wr16(out+10,0xbf00);
        mg_wr32(out+12,pc+8);
        return 16;
    }
    if (len&2) { mg_wr16(out+len,0xbf00); len+=2; }
    wp_jump_arm(out+len,pc+4*n);
    return len+8;
}

/* A32 VLDR literal. D selects the upper register bit, U chooses the
   direction relative to PC+8. A displacement of zero is valid. */
static inline bool wp_float_literal(u32 w)
{
    return (w>>28)!=15 && (w&0x0f3f0e00)==0x0d1f0a00;
}

static inline int wp_literal_offset(u32 w)
{
    return 8 + ((w&0x00800000) ? 4 : -4)*(int)(w&255);
}

/* Check the whole float or double before forming a guest pointer. */
static inline bool wp_literal_fits(u32 w,size_t before,size_t left)
{
    int offset=wp_literal_offset(w), end=offset+((w&256)?8:4);
    return (offset>=0 || (size_t)-offset<=before) && (end<=0 || (size_t)end<=left);
}

/* WebView generated code compares a value to a root table entry and
   branches on equality. Decode the actual bytes every time. Only the two
   continuations are cached, never the address or the contents of a root. */
static inline bool wp_root_test(const u8 *src, size_t left, u32 pc, u32 base,
                                u32 *address, u64 *destinations)
{
    if (left<12 || (pc&3)) return false;
    u32 load=mg_rd32(src), branch=mg_rd32(src+8);
    if ((load&0xfffff000u)!=0xe51ac000 || mg_rd32(src+4)!=0xe150000c ||
        (branch&0xef000000u)!=0x0a000000) return false;
    u32 disp=((branch&0x7fffff)-(branch&0x800000))*4u;
    u32 taken=pc+16+disp, next=pc+12;
    if (!taken || !next) return false;
    *address=base-(load&4095);
    *destinations=(branch>>28) ? ((u64)taken<<32)|next : ((u64)next<<32)|taken;
    return true;
}

static inline void wp_root_stub(u8 *out)
{
    mg_wr32(out,0xc000f8dc);      /* ldr.w ip,[ip] */
    mg_wr16(out+4,0x4560);        /* cmp r0,ip */
    mg_wr16(out+6,0xd101);        /* bne to second continuation */
    mg_wr32(out+8,0xfffcf8df);    /* ldr.w pc,[pc,#4092] */
    mg_wr32(out+12,0xfffcf8df);
}

/* Record how many guest bytes this translation actually replaces.
   Copied floating point literals are validated separately. */
static inline size_t wp_retry_emit(const u8 *src, size_t before, size_t left, u32 pc, u8 *out, u8 *consumed)
{
    *consumed=4;
    if (left<4 || (pc&3)) return 0;
    u32 w=mg_rd32(src), cond=w>>28;
    if (wp_float_literal(w)) {
        if (!wp_literal_fits(w,before,left)) return 0;
        int offset=wp_literal_offset(w);
        size_t bytes=(w&256)?8:4;
        size_t prefix=cond<14?4:0;
        if (prefix) {
            mg_wr16(out,0xbf00);
            mg_wr16(out+2,(u16)(0xbf08|(cond<<4))); /* IT for the VLDR only */
            out+=4;
        }
        /* The copy is always ahead of the Thumb PC, even for U=0. */
        mg_wr16(out,(u16)(0xe080|((w>>16)&4095)));
        mg_wr16(out+2,(u16)((w&0xff00)|2)); /* VLDR [PC,#8] */
        wp_jump_arm(out+4,pc+4);
        memcpy(out+12,src+offset,bytes);
        return prefix+12+bytes;
    }
    /* Never consume a following instruction if only the first one was
       predicated. Branch around the complete expansion, including literals. */
    if (cond<14 && (w&0x0e000000)!=0x0a000000 &&
        (w&0x0fffffd0)!=0x012fff10) {
        u32 al=(w&0x0fffffff)|0xe0000000;
        if (al==0xe92dffff) return 0;
        size_t n=wp_retry_one((const u8 *)&al,4,pc,out+4,consumed);
        if (!n) {
            n=wp_extra(al,out+4);
            if (!n) return 0;
        }
        if (n&2) { mg_wr16(out+4+n,0xbf00); n+=2; }
        mg_wr16(out,(u16)(0xd000|((cond^1)<<8)|(n/2)));
        mg_wr16(out+2,0xbf00);
        wp_jump_arm(out+4+n,pc+4);
        return n+12;
    }
    size_t n=wp_retry_one(src,left,pc,out,consumed);
    if (n) return n;
    n=wp_extra(w,out);
    if (!n) return 0;
    wp_jump_arm(out+n,pc+4);
    return n+8;
}

static inline size_t wp_retry_block(const u8 *src, size_t left, u32 pc, u8 *out)
{
    u8 consumed;
    return wp_retry_emit(src,0,left,pc,out,&consumed);
}
#endif
