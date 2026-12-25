#ifndef MG_WP81_EXTRA_H
#define MG_WP81_EXTRA_H

/* Thumb-2 forms used at verified A32 fault boundaries only. Unlike
   speculative leaf conversion these may change SP, LR or the flags. */
static inline bool wp_gpr(u32 r) { return r<13 || r==14; }

static inline void wp_add_offset(u8 *out, u32 dst, u32 base, u32 offset, bool add)
{
    mg_wr16(out,(u16)((add?0xf200:0xf2a0)|base|((offset>>1)&0x400)));
    mg_wr16(out+2,(u16)((dst<<8)|((offset&0x700)<<4)|(offset&255)));
}

static inline size_t wp_extra(u32 w, u8 *out)
{
    u32 rn=(w>>16)&15, rd=(w>>12)&15, rs=(w>>8)&15, rm=w&15;
    u32 p=(w>>24)&1, u=(w>>23)&1, wb=(w>>21)&1, l=(w>>20)&1;
    u32 a,b;
    if (w==0xe320f000) {
        a=0xf3af; b=0x8000; /* NOP.W */
    } else if ((w&0xffffffc0)==0xf57ff040 && ((w>>4)&3)!=3) {
        /* DSB, DMB, ISB. Keep the requested domain. */
        a=0xf3bf; b=0x8f00|(w&255);
    } else if ((w&0xff70f010)==0xf750f000 && rn!=15 && wp_gpr(rm) && !(w&0xe60) && u) {
        a=0xf810|rn; b=0xf000|((w>>3)&0x30)|rm; /* PLD [Rn,Rm,LSL #0..3] */
    } else if ((w&0xff70f000)==0xf550f000 && rn!=15 && u) {
        a=0xf890|rn; b=0xf000|(w&4095);
    } else if ((w>>28)!=14) return 0;
    else if ((w&0x0ff0ff03)==0x0240d000 && wp_gpr(rn)) {
        /* SUB SP,FP,#imm8. T32 SUB with SP destination requires SP source. */
        mg_wr16(out,(u16)(0x4685|(rn<<3)));
        mg_wr16(out+2,(u16)(0xb080|((w&255)>>2)));
        return 4;
    } else if ((w&0x0fff0fff)==0x010f0000 && wp_gpr(rd)) {
        a=0xf3ef; b=0x8000|(rd<<8); /* MRS Rd, APSR */
    } else if ((w&0x0ff00090)==0x01000080 || (w&0x0ff0f090)==0x01600080) {
        /* Signed halfword multiply with optional accumulation. */
        u32 acc=(w&0x400000)?15:rd;
        if (!wp_gpr(rn) || !wp_gpr(rm) || !wp_gpr(rs) || (acc!=15 && !wp_gpr(acc))) return 0;
        a=0xfb10|rm; b=(acc<<12)|(rn<<8)|(w&32)|((w>>2)&16)|rs;
    } else if ((w&0x0fa00030)==0x06a00010) {
        u32 shift=(w>>7)&31;
        if (!wp_gpr(rd) || !wp_gpr(rm) || (!shift && (w&64))) return 0;
        a=0xf300|((w>>15)&128)|((w>>1)&32)|rm; /* SSAT/USAT */
        b=((shift>>2)<<12)|(rd<<8)|((shift&3)<<6)|((w>>16)&31);
    } else if ((w&0x0f900ff0)==0x01000050) {
        if (!wp_gpr(rd) || !wp_gpr(rn) || !wp_gpr(rm)) return 0;
        a=0xfa80|rn; b=0xf080|(rd<<8)|((w>>16)&32)|((w>>18)&16)|rm; /* QADD family */
    } else if ((w&0x0fe000f0)==0x00200090 || (w&0x0ff000f0)==0x00600090) {
        /* MLA and MLS */
        if (l || !wp_gpr(rn) || !wp_gpr(rd) || !wp_gpr(rs) || !wp_gpr(rm)) return 0;
        a=0xfb00|rm; b=(rd<<12)|(rn<<8)|((w>>18)&16)|rs;
    } else if ((w&0x0f9000f0)==0x00800090) {
        /* UMULL, UMLAL, SMULL, SMLAL (without S). */
        if (rd==rn || !wp_gpr(rn) || !wp_gpr(rd) || !wp_gpr(rs) || !wp_gpr(rm)) return 0;
        a=0xfb80|(wb<<6)|((~w>>17)&32)|rm; b=(rd<<12)|(rn<<8)|rs;
    } else if ((w&0x0fef0090)==0x01a00010) {
        if (!wp_gpr(rd) || !wp_gpr(rm) || !wp_gpr(rs)) return 0;
        a=0xfa00|(w&0x60)|(l<<4)|rm; b=0xf000|(rd<<8)|rs;
    } else if ((w&0x0fa00070)==0x07a00050 || (w&0x0fe00070)==0x07c00010) {
        /* SBFX/UBFX and BFI/BFC use a split lsb field. */
        bool insert=(w&0x40)==0;
        u32 bit=(w>>7)&31, field=(w>>16)&31;
        if (!wp_gpr(rd) || (!wp_gpr(rm) && !(insert && rm==15)) ||
            (insert ? field<bit : bit+field>=32)) return 0;
        a=(insert?0xf360:(w&0x400000)?0xf3c0:0xf340)|rm;
        b=((bit>>2)<<12)|(rd<<8)|((bit&3)<<6)|field;
    } else if ((w&0x0f8003f0)==0x06800070) {
        /* Extend byte/halfword, optionally rotate and accumulate. */
        static const u8 kind[8]={2,255,4,0,3,255,5,1};
        u32 k=kind[(w>>20)&7];
        if (k==255 || (rn!=15 && !wp_gpr(rn)) || !wp_gpr(rd) || !wp_gpr(rm)) return 0;
        a=0xfa00|(k<<4)|rn; b=0xf080|(rd<<8)|((w>>6)&48)|rm;
    } else if ((w&0x0fbf0f70)==0x06bf0f30) {
        if (!wp_gpr(rd) || !wp_gpr(rm)) return 0;
        a=0xfa90|rm; b=0xf080|(rd<<8)|((w>>17)&32)|((w>>3)&16)|rm;
    } else if ((w&0x0f800ff0)==0x01800f90) {
        /* Exclusives, including the register pair in LDREXD/STREXD. */
        u32 kind=(w>>21)&3, rt=l?rd:rm;
        if (rn==15 || !wp_gpr(rt) || (l && rm!=15) ||
            (!l && (!wp_gpr(rd) || rd==rn || rd==rt))) return 0;
        if (kind==1 && ((rt&1) || rt>=12 || (!l && rd==rt+1))) return 0;
        a=(kind?0xe8c0:0xe840)|(l<<4)|rn;
        if (!kind) b=(rt<<12)|((l?15:rd)<<8);
        else b=(rt<<12)|((kind==1?rt+1:15)<<8)|(kind==1?0x70:kind==2?0x40:0x50)|(l?15:rd);
    } else if (w==0xe92d6000) {
        /* The old SP is the lowest register in this A32 push. */
        mg_wr32(out,0xdc08f84d);
        mg_wr32(out+4,0xec04f84d);
        wp_add_offset(out+8,13,13,8,false);
        return 12;
    } else if ((w&0x0e400000)==0x08000000) {
        /* LDM/STM. IA and DB share their register mask with T32. IB
           and DA become individual word transfers, then writeback. */
        u32 regs=w&65535;
        if (rn==15 || !regs || (regs&0x2000) || (wb && (regs&(1u<<rn))) ||
            ((regs&0x8000) && (!l || (regs&0x4000)))) return 0;
        if (p!=u && (regs&(regs-1))) {
            a=0xe800|((w>>16)&0x1ff); b=regs;
            if (regs&0x8000) {
                mg_wr16(out,(u16)a); mg_wr16(out+2,(u16)b);
                return 4; /* writes PC */
            }
        } else {
            if (regs&0x8000) return 0;
            u32 count=0;
            for (u32 mask=regs;mask;mask&=mask-1) count++;
            if (count>8) return 0;
            int offset=u ? 4*(int)p : -4*((int)count-1+(int)p);
            /* Load the base last, even when it is first in the list. */
            u32 i=0;
            for (u32 r=0;r<15;r++) if (regs&(1u<<r)) {
                u32 pos=(l && r==rn)?count-1:i++;
                mg_wr16(out+4*pos,(u16)((offset<0?0xf840:0xf8c0)|(l<<4)|rn));
                mg_wr16(out+4*pos+2,(u16)((r<<12)|(offset<0?0xc00-offset:offset)));
                offset+=4;
            }
            if (wb) wp_add_offset(out+4*count,rn,rn,count*4,u);
            return (count+wb)*4;
        }
    } else if ((w&0x0f400f90)==0x01000090 && (w&0x60)) {
        u32 kind=(w>>5)&3, tmp=wb?rn:rd;
        if (!wp_gpr(rm) || !wp_gpr(rd) || !wp_gpr(rn) || (wb && rd==rn) ||
            (!l && (kind!=1 || !wb))) return 0;
        mg_wr16(out,(u16)((u?0xeb00:0xeba0)|rn));
        mg_wr16(out+2,(u16)((tmp<<8)|rm));
        mg_wr16(out+4,(u16)((kind==1?0xf8a0:kind==2?0xf980:0xf9a0)|(l<<4)|tmp));
        mg_wr16(out+6,(u16)(rd<<12));
        return 8;
    } else if ((w&0x0e400090)==0x00400090 && (w&0x60)) {
        u32 kind=(w>>5)&3, imm=((w>>4)&240)|rm;
        if (rn==15 || !wp_gpr(rd) || (!p && wb) || ((!p || wb) && rd==rn)) return 0;
        if (!l && kind!=1) {
            /* LDRD/STRD immediate. */
            if ((rd&1) || rd>=12 || (imm&3) || ((!p || wb) && rd+1==rn)) return 0;
            a=0xe840|(p<<8)|(u<<7)|((!p||wb)<<5)|((kind==2)<<4)|rn;
            b=(rd<<12)|((rd+1)<<8)|(imm>>2);
        } else {
            a=(kind==1?0xf820:kind==2?0xf900:0xf920)|(l<<4)|rn;
            b=(rd<<12)|0x800|(p<<10)|(u<<9)|((!p||wb)<<8)|imm;
        }
    } else if ((w&0x0e000000)==0x04000000) {
        bool byte=(w&0x400000)!=0;
        if (rn==15 || (rd==15 && !l) || (rd>=13 && rd!=14 && byte) ||
            (!p && wb) || ((!p || wb) && rn==rd)) return 0;
        a=0xf800|(byte?0:64)|(l<<4)|rn;
        if (p && u && !wb) { a|=128; b=w&65535; }
        else {
            if (w&0xf00) {
                /* Large negative frame offsets and PLT loads with writeback. */
                u32 off=w&4095, tmp=(wb || !p || !l)?rn:rd;
                if (!wp_gpr(rn) || (rd==rn && !l) || (!p && rd==15) || tmp==15) return 0;
                wp_add_offset(out+(p?0:4),tmp,rn,off,u);
                mg_wr16(out+(p?4:0),(u16)((a&~15)|128|tmp));
                mg_wr16(out+(p?6:2),(u16)(rd<<12));
                if (p && !wb && !l) {
                    wp_add_offset(out+8,rn,rn,off,!u);
                    return 12;
                }
                return 8;
            }
            b=(rd<<12)|0x800|(p<<10)|(u<<9)|((!p||wb)<<8)|(w&255);
        }
    } else if ((w&0x0f300010)==0x06100000 && rd==rm && rn!=rd && wp_gpr(rd) && wp_gpr(rn)) {
        /* LDR[B] Rt,[Rn],Rt,shift: reconstruct the old address in Rt. */
        u32 operand=((w&0xe00)<<3)|((w&0x1e0)>>1)|rd;
        mg_wr16(out,(u16)((u?0xeb00:0xeba0)|rn));
        mg_wr16(out+2,(u16)((rn<<8)|operand));
        mg_wr16(out+4,(u16)((u?0xeba0:0xeb00)|rn));
        mg_wr16(out+6,(u16)((rd<<8)|operand));
        mg_wr16(out+8,(u16)(((w&0x400000)?0xf890:0xf8d0)|rd));
        mg_wr16(out+10,(u16)(rd<<12));
        return 12;
    } else if ((w&0x0f000010)==0x07000000 && wp_gpr(rm) && wp_gpr(rd) && wp_gpr(rn)) {
        /* Form a shifted address in the writeback base or load result.
           Never borrow a live scratch register or the guest stack. */
        u32 tmp=(wb || !l)?rn:rd, shift=(w>>7)&31;
        if ((rn==rd && (wb || !l)) || (!wb && !l && rm==rn)) return 0;
        mg_wr16(out,(u16)((u?0xeb00:0xeba0)|rn));
        mg_wr16(out+2,(u16)(((shift>>2)<<12)|(tmp<<8)|((shift&3)<<6)|((w>>1)&48)|rm));
        mg_wr16(out+4,(u16)(0xf880|((w&0x400000)?0:64)|(l<<4)|tmp));
        mg_wr16(out+6,(u16)(rd<<12));
        if (!wb && !l) {
            mg_wr16(out+8,(u16)((u?0xeba0:0xeb00)|rn));
            mg_wr16(out+10,mg_rd16(out+2));
            return 12;
        }
        return 8;
    } else return 0;
    mg_wr16(out,(u16)a); mg_wr16(out+2,(u16)b);
    return 4;
}
#endif
