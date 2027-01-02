#ifndef MG_WP81_CONTEXT_H
#define MG_WP81_CONTEXT_H

#include "../mg_base.h"

/* A fault already supplies the full register file. Use it for integer
   operations with no direct T32 form (notably SQLite's ADD pc,Rn,Rm
   dispatches, frame teardown and register-controlled operand shifts).
   Never dereference guest data or change the context on rejection. */
static inline bool wp_condition(u32 cond,u32 flags)
{
    bool n=(flags>>31)!=0, z=(flags>>30)&1, c=(flags>>29)&1, v=(flags>>28)&1;
    bool pass;
    switch (cond>>1) {
        case 0: pass=z; break;
        case 1: pass=c; break;
        case 2: pass=n; break;
        case 3: pass=v; break;
        case 4: pass=c && !z; break;
        case 5: pass=n==v; break;
        case 6: pass=n==v && !z; break;
        default: pass=true;
    }
    return pass!=(bool)(cond&1);
}

/* A32 UDIV / SDIV in generated WebView code. Use unsigned magnitudes so
   INT_MIN / -1 wraps as on ARM. Neither instruction changes the flags.
   A matching MLS on the same page computes the remainder without another
   fault. Read its inputs after writing the quotient, even for aliases. */
static inline u32 wp_context_div(u32 w,const u8 *src,size_t left,u32 pc,mg_addr *regs,const u32 *flags)
{
    u32 dst=(w>>16)&15, den=(w>>8)&15, num=w&15;
    if ((w&0x0fd0f0f0)!=0x0710f010 || !regs || !flags || (w>>28)==15 || dst==15 || den==15 || num==15) return 0;
    if (!wp_condition(w>>28,*flags)) return pc+4;
    u32 n=(u32)regs[num], d=(u32)regs[den];
    bool sign=!(w&0x00200000), neg=sign && ((n^d)>>31);
    if (sign && (n>>31)) n=0u-n;
    if (sign && (d>>31)) d=0u-d;
    u32 q=d?n/d:0;
    regs[dst]=neg?0u-q:q;
    if (left>=8) {
        u32 m=mg_rd32(src+4), rem=(m>>16)&15;
        if (rem!=15 && (m&0xfff0ffff)==((w&0xf0000000)|0x00600090|(num<<12)|(den<<8)|dst)) {
            regs[rem]=(u32)regs[num]-(u32)regs[dst]*(u32)regs[den];
            return pc+8;
        }
    }
    return pc+4;
}

static inline u32 wp_shift(u32 x,u32 kind,u32 amount,bool by_reg,u32 *carry)
{
    if (!amount) {
        if (by_reg || !kind) return x;
        if (kind==3) {
            u32 result=(*carry<<31)|(x>>1);
            *carry=x&1;
            return result;
        }
        amount=32;
    }
    if (kind==0) {
        *carry=amount>32?0:(x>>(32-amount))&1;
        return amount>=32?0:x<<amount;
    }
    if (kind==1) {
        *carry=amount>32?0:(x>>(amount-1))&1;
        return amount>=32?0:x>>amount;
    }
    if (kind==2) {
        *carry=amount>=32?x>>31:(x>>(amount-1))&1;
        return (u32)((i32)x>>(amount>31?31:amount));
    }
    amount&=31;
    x=(x>>amount)|(x<<((32-amount)&31));
    *carry=x>>31;
    return x;
}

/* Return an interworking target, leaving PC and T to mg_fault_resume_at. */
static inline u32 wp_context_alu(u32 w,u32 pc,mg_addr *regs,u32 *flags)
{
    u32 op=(w>>21)&15, rn=(w>>16)&15, rd=(w>>12)&15, rm=w&15;
    bool immediate=(w&0x02000000)!=0, by_reg=!immediate && (w&16);
    bool set=(w&0x100000)!=0, test=op>=8 && op<=11, move=op==13 || op==15;
    if (!regs || !flags || (w>>28)==15) return 0;
    /* Opera's libom aligns SP before a vector call. T32 BFC cannot use
       SP. Only accept BFC sp,#0,#width and keep the saved flags intact. */
    if ((w&0x0fe0ffff)==0x07c0d01f) {
        if (wp_condition(w>>28,*flags)) regs[13]&=0xfffffffeu<<((w>>16)&31);
        return pc+4;
    }
    /* BLX lr must read the old LR before installing the guest return
       address. An odd target enters Thumb through the normal resume path. */
    if ((w&0x0fffffff)==0x012fff3e) {
        if (!wp_condition(w>>28,*flags)) return pc+4;
        u32 target=(u32)regs[14];
        if (!target || (target&3)==2) return 0;
        regs[14]=pc+4;
        return target;
    }
    if ((w&0x0c000000) ||
        (test && (!set || rd)) || (move && rn) || (rd==15 && set) ||
        (by_reg && ((w&128) || rm==15 || rn==15 || rd==15 || ((w>>8)&15)==15))) return 0;
    if (!wp_condition(w>>28,*flags)) return pc+4;
    u32 a=rn==15?pc+8:(u32)regs[rn], b, result;
    u32 cin=(*flags>>29)&1, carry=cin, overflow=(*flags>>28)&1;
    if (immediate) {
        u32 rot=(w>>7)&30, imm=w&255;
        b=(imm>>rot)|(imm<<((32-rot)&31));
        if (rot) carry=b>>31;
    } else {
        u32 amount=by_reg?(u32)regs[(w>>8)&15]&255:(w>>7)&31;
        b=wp_shift(rm==15?pc+8:(u32)regs[rm],(w>>5)&3,amount,by_reg,&carry);
    }
    switch (op) {
        case 0: case 8: result=a&b; break;
        case 1: case 9: result=a^b; break;
        case 12: result=a|b; break;
        case 13: result=b; break;
        case 14: result=a&~b; break;
        case 15: result=~b; break;
        default: {
            if (op==3 || op==7) { u32 t=a; a=b; b=t; }
            if (op!=4 && op!=5 && op!=11) b=~b;
            if (op<5 || op>7) cin=(op!=4 && op!=11);
            u64 sum=(u64)a+b+cin;
            result=(u32)sum;
            carry=(u32)(sum>>32);
            overflow=(~(a^b)&(a^result))>>31;
            break;
        }
    }
    if (rd==15) return result&1?result:(result&~3u);
    if (!test) regs[rd]=result;
    if (set) *flags=(*flags&0x0fffffff)|(result&0x80000000)|(!result?0x40000000:0)|(carry<<29)|(overflow<<28);
    return pc+4;
}
#endif
