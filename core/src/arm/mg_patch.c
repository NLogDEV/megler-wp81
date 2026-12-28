/*
 * What is rewritten in a library's code before it is made executable.
 *
 * Android's 32-bit ARM code runs on the phone's CPU as it is, with two
 * exceptions that every library has:
 *
 * 1. Reads of the thread pointer. bionic keeps its thread pointer in TPIDRURO
 *    and compiled code fetches it inline: `mrc p15, 0, rX, c13, c0, 3`. On the
 *    host that register is the operating system's. Each such instruction is
 *    replaced by a branch to a few instructions in the library's island that
 *    load the guest's thread pointer from host thread-local storage into the
 *    same register, and branch back. No other register or flag changes, which
 *    is what the original instruction promised.
 *
 * 2. PLT entries. A linker writes them in ARM mode even in a library that is
 *    otherwise Thumb, and Thumb callers reach them with `blx`. Windows on ARM
 *    runs Thumb code only: a thread that is interrupted in ARM state comes
 *    back in Thumb state (the kernel sets the T bit when it rebuilds a
 *    thread's context), and whatever it was executing is then decoded as
 *    Thumb. So an entry is rewritten into a single ARM instruction and a
 *    literal:
 *
 *        ldr pc, [pc, #-4]      ; E51FF004
 *        .word thunk | 1        ; Thumb code in the island: jump through the GOT slot
 *
 *    One instruction leaves no place to be interrupted "in the middle" of ARM
 *    code -- only before it. And these four bytes read as Thumb are
 *    `F004 E51F`, a BLX with its low bit set, which the architecture defines
 *    as UNDEFINED: a thread resumed there in Thumb state takes an
 *    illegal-instruction exception at once, deterministically, and the fault
 *    handler (mg_ld_plt_target) finishes the jump. The entry works in either
 *    state.
 *
 * ARM-mode function bodies are not rewritten here; docs/ARCHITECTURE.md, "ARM
 * mode", says what happens to them.
 */
#include "../mg_core.h"
#include "../bionic/mg_bionic.h"
#include "../host/mg_host.h"
#include "../ld/mg_ld_internal.h"
#include "mg_stubs.h"

/* (32-bit ARM's alone: x86/mg_patch_x86.c is the x86 processors'.) */
#if MG_ARCH_ARM32
#ifdef MG_WP81
#include "mg_wp81_scan.h"
#endif

/* ---------------------------------------------------------------- encoders */

/* Thumb-2 B.W (encoding T4): 16 MB either way. `from` is where the instruction is, `to` a Thumb address without its low bit. */
static bool t32_b_w(u8 *at, mg_addr from, mg_addr to)
{
    i32 off = (i32)(to - (from + 4));
    u32 s, i1, i2, j1, j2;
    if (off < -(1 << 24) || off >= (1 << 24) || (off & 1)) return false;
    s = ((u32)off >> 24) & 1;
    i1 = ((u32)off >> 23) & 1;
    i2 = ((u32)off >> 22) & 1;
    j1 = (~i1 ^ s) & 1;
    j2 = (~i2 ^ s) & 1;
    mg_wr16(at, (u16)(0xF000 | (s << 10) | (((u32)off >> 12) & 0x3FF)));
    mg_wr16(at + 2, (u16)(0x9000 | (j1 << 13) | (j2 << 11) | (((u32)off >> 1) & 0x7FF)));
    return true;
}

/* ARM B: 32 MB either way. */
static bool a32_b(u8 *at, mg_addr from, mg_addr to)
{
    i32 off = (i32)(to - (from + 8));
    if (off < -(1 << 25) || off >= (1 << 25) || (off & 3)) return false;
    mg_wr32(at, 0xEA000000u | (((u32)off >> 2) & 0x00FFFFFFu));
    return true;
}

/*
 * Far from every island. A library larger than a branch reaches has its islands below and above its image, and an ARM
 * site more than 32 MB from both cannot branch to either: Haven's libgojni.so (148 MB, Go's runtime with its cgo) has its
 * three thread-pointer reads 43 MB in, and they were left as they were -- the guest's thread pointer never read, Go's g
 * nil, and the app ended writing to address 8 as its runtime started (0.1.0.734, issue #42). In a library of Go's the
 * site and the instruction after it become
 *
 *         ldr   pc, [pc, #-4]
 *         .word <a piece of the island>
 *
 * and the piece, wherever it is, does what the site did, then that instruction, then jumps back past the two. Only where
 * the instruction after the site can be moved (a32_moved), and only in Go's libraries: a branch to that instruction would
 * land on the address, and Go's assembly has these sites where none does (save_g, load_g and _initcgo read the thread
 * pointer first thing; its system calls are followed by the store of their result or a compare).
 */

/*
 * The ARM instruction `w`, which was at `from`, written at `out` to do the same there: as it is, one that neither reads nor
 * writes pc -- data processing, a load or a store by an immediate or a register offset; or a word or byte loaded from a
 * literal by pc, as a load of the literal's address, kept in the piece's word `lit`, and a load through it. The bytes
 * written, 4 or 8; 0 for an instruction that cannot be moved so.
 */
static u32 a32_moved(u8 *out, u32 w, mg_addr from, u8 *lit)
{
    u32 rn = (w >> 16) & 15, rd = (w >> 12) & 15, rm = w & 15;
    if ((w >> 28) == 15) return 0;
    switch ((w >> 25) & 7) {
    case 0:
        /* Multiplies, the extra loads and stores, swp; mrs, msr, bx and the other miscellaneous ones: not moved. */
        if ((w & 0x90u) == 0x90u || (w & 0x01900000u) == 0x01000000u) return 0;
        if (rd == 15 || rn == 15 || rm == 15 || ((w & 0x10u) && ((w >> 8) & 15) == 15)) return 0;
        break;
    case 1:
        if ((w & 0x01B00000u) == 0x01200000u) return 0;                 /* msr by an immediate, hints */
        if ((w & 0x01B00000u) == 0x01000000u) {                         /* movw, movt: their bits 16..19 are the value's */
            if (rd == 15) return 0;
            break;
        }
        if (rd == 15 || rn == 15) return 0;
        break;
    case 2:
        if (rd == 15) return 0;
        if (rn == 15) {
            /* ldr{b} rt, [pc, #+/-imm], no writeback: ldr rt, [pc, #to lit] ; ldr{b} rt, [rt] (the condition on both). */
            u32 imm = w & 0xFFFu, to;
            if ((w & 0x01300000u) != 0x01100000u || (mg_addr)lit < (mg_addr)out + 8) return 0;
            to = (u32)((mg_addr)lit - ((mg_addr)out + 8));
            if (to > 0xFFFu) return 0;
            mg_wr32(lit, (u32)((w & (1u << 23)) ? from + 8 + imm : from + 8 - imm));
            mg_wr32(out, (w & 0xF0000000u) | 0x059F0000u | (rd << 12) | to);
            mg_wr32(out + 4, (w & 0xF0400000u) | 0x05900000u | (rd << 16) | (rd << 12));
            return 8;
        }
        break;
    case 3:
        if ((w & 0x10u) || rd == 15 || rn == 15 || rm == 15) return 0;  /* (the media instructions, not moved) */
        break;
    default:
        return 0;
    }
    mg_wr32(out, w);
    return 4;
}

/* The site's two words made the jump to `piece` (the second the piece's address): the site last, the piece being whole. */
static void a32_far_jump(u8 *site, const u8 *piece)
{
    mg_wr32(site + 4, (u32)(mg_addr)piece);
    mg_wr32(site, 0xE51FF004u);                 /* ldr pc, [pc, #-4] */
}

/* -------------------------------------------------- thread-pointer reads */

/* Whether the register the host's thread block is read from carries other bits to clear first (mg_host.h). */
#define TP_MASKED MG_GUEST_TP_MASKED

static bool is_t32_tp_read(const u8 *p, int *reg)
{
    u16 hw2;
    if (mg_rd16(p) != 0xEE1D) return false;
    hw2 = mg_rd16(p + 2);
    if ((hw2 & 0x0FFF) != 0x0F70) return false;
    *reg = hw2 >> 12;
    return *reg != 13 && *reg != 15;
}

static bool is_a32_tp_read(const u8 *p, int *reg)
{
    u32 w = mg_rd32(p);
    if ((w & 0xFFFF0FFFu) != 0xEE1D0F70u) return false;
    *reg = (int)((w >> 12) & 15);
    return *reg != 13 && *reg != 15;
}

#if defined(__QNXNTO__)
/* SWP or SWPB (`swp{b}<cond> Rt, Rt2, [Rn]`, ARM) under a condition, none of its registers pc. */
static bool is_cond_swp(u32 w)
{
    return (w & 0x0fb00ff0u) == 0x01000090u && (w >> 28) < 14 && ((w >> 16) & 15) != 15 && ((w >> 12) & 15) != 15 && (w & 15) != 15;
}

#endif

/*
 * Island space the loader keeps for a library (ld/mg_ld.c, island_estimate, 16 bytes for each one counted): a thread
 * pointer's read its 12 bytes, and an ARM svc 0 the 32 of its way out, whether or not the library is one whose calls are
 * led out (that is not known yet).
 */
u32 mg_patch_count_tp_reads(const u8 *bytes, size_t size)
{
    u32 n = 0;
    size_t i;
    int reg;
    for (i = 0; i + 4 <= size; i += 2) {
#ifdef MG_WP81
        /* Island sizing scans the file before mapping. Thumb starts with
           EE1D, ARM ends with EE1D or EF00. Include the trailing halfword
           when checking the last window, even at a piece boundary. */
        if (wp_no_island_sites(bytes + i, size - i)) {
            i += 30;
            continue;
        }
#endif
        if (is_t32_tp_read(bytes + i, &reg)) n++;
        else if (!(i & 3) && is_a32_tp_read(bytes + i, &reg)) n++;
        else if (!(i & 3) && mg_rd32(bytes + i) == 0xEF000000u) n += 2;
#if defined(__QNXNTO__)
        else if (!(i & 3) && is_cond_swp(mg_rd32(bytes + i))) n++;     /* (patch_cond_swp's 8 bytes) */
#endif
    }
    return n;
}

/* Whether [at, at + n) lies in one of the library's executable sections (mg_lib's code); anywhere, when none are known. */
static bool in_code(const mg_lib *lib, const u8 *at, size_t n)
{
    u32 v = (u32)(at - lib->base);
    int k;
    if (!lib->ncode) return true;
    for (k = 0; k < lib->ncode; k++)
        if (v >= lib->code[k][0] && v + n <= lib->code[k][1]) return true;
    return false;
}

/*
 * The same through a chain of loads from a fixed address (mg_guest_tp_chain: QNX), `count` offsets after the first load:
 *
 *     movw reg, #lo(start) ; movt reg, #hi(start) ; ldr reg, [reg] ; ldr reg, [reg, #offsets[i]]... ; b back
 *
 * Only `reg` changes, as with the coprocessor read: no flags, no other register.
 */
static bool patch_tp_read_chain(mg_lib *lib, u8 *site, bool thumb, int reg, mg_addr start, const u32 *offsets, int count)
{
    u32 lo = (u32)start & 0xFFFF, hi = (u32)start >> 16, r = (u32)reg;
    size_t size = 8 + 4 * (size_t)(count + 1) + 4;
    u8 *tr = mg_island_alloc(lib, (mg_addr)site, size, thumb ? (1u << 24) - 32 : (1u << 25) - 32);
    u8 *p;
    int i;
    if (!tr) return false;
    p = tr;
    if (thumb) {
        /* movw (T3) / movt (T1): imm16 = imm4:i:imm3:imm8 */
        mg_wr16(p + 0, (u16)(0xF240 | ((lo >> 1) & 0x400) | (lo >> 12)));
        mg_wr16(p + 2, (u16)(((lo << 4) & 0x7000) | (r << 8) | (lo & 0xFF)));
        mg_wr16(p + 4, (u16)(0xF2C0 | ((hi >> 1) & 0x400) | (hi >> 12)));
        mg_wr16(p + 6, (u16)(((hi << 4) & 0x7000) | (r << 8) | (hi & 0xFF)));
        p += 8;
        for (i = -1; i < count; i++) {
            mg_wr16(p, (u16)(0xF8D0 | r));                         /* ldr.w reg, [reg, #imm12] */
            mg_wr16(p + 2, (u16)((r << 12) | (i < 0 ? 0 : offsets[i])));
            p += 4;
        }
        return t32_b_w(p, (mg_addr)p, (mg_addr)site + 4) && t32_b_w(site, (mg_addr)site, (mg_addr)tr);
    }
    mg_wr32(p + 0, 0xE3000000u | ((lo >> 12) << 16) | (r << 12) | (lo & 0xFFF));  /* movw */
    mg_wr32(p + 4, 0xE3400000u | ((hi >> 12) << 16) | (r << 12) | (hi & 0xFFF));  /* movt */
    p += 8;
    for (i = -1; i < count; i++) {
        mg_wr32(p, 0xE5900000u | (r << 16) | (r << 12) | (i < 0 ? 0 : offsets[i]));  /* ldr reg, [reg, #imm12] */
        p += 4;
    }
    return a32_b(p, (mg_addr)p, (mg_addr)site + 4) && a32_b(site, (mg_addr)site, (mg_addr)tr);
}

/* One read made a branch to the island, which reads the guest's thread pointer: false when it could not be. */
/* The tests' way to the far form without a library of 64 MB: no island taken to be in a branch's reach. */
static bool g_far_only;
void mg_patch_set_far_only(bool on) { g_far_only = on; }

static bool patch_tp_read(mg_lib *lib, u8 *site, bool thumb, int reg)
{
    u32 opc2 = 0, offset = 0, offsets[3];
    mg_addr start = 0;
    int count = 0;
    u8 *tr;
    u8 *at;
    if (mg_guest_tp_chain(&start, offsets, &count) && count >= 0 && count <= 3)
        return patch_tp_read_chain(lib, site, thumb, reg, start, offsets, count);
    if (!mg_guest_tp_where(&opc2, &offset) || g_far_only) return false;
    tr = mg_island_alloc(lib, (mg_addr)site, TP_MASKED ? 16 : 12, thumb ? (1u << 24) - 16 : (1u << 25) - 16);
    if (!tr) return false;
    at = tr;
    if (thumb) {
        /* mrc p15, 0, reg, c13, c0, opc2 ; [bic.w reg, reg, #3 ;] ldr.w reg, [reg, #offset] ; b.w back */
        mg_wr16(at + 0, 0xEE1D);
        mg_wr16(at + 2, (u16)((reg << 12) | 0x0F10 | (opc2 << 5)));
        at += 4;
        if (TP_MASKED) {
            mg_wr16(at + 0, (u16)(0xF020 | reg));
            mg_wr16(at + 2, (u16)((reg << 8) | 3));
            at += 4;
        }
        mg_wr16(at + 0, (u16)(0xF8D0 | reg));
        mg_wr16(at + 2, (u16)((reg << 12) | offset));
        at += 4;
        /* The site is untouched when its own branch could not be encoded (it is written last). */
        return t32_b_w(at, (mg_addr)at, (mg_addr)site + 4) && t32_b_w(site, (mg_addr)site, (mg_addr)tr);
    }
    mg_wr32(at, 0xEE1D0F10u | ((u32)reg << 12) | (opc2 << 5));
    at += 4;
    if (TP_MASKED) {
        mg_wr32(at, 0xE3C00003u | ((u32)reg << 16) | ((u32)reg << 12));   /* bic reg, reg, #3 */
        at += 4;
    }
    mg_wr32(at, 0xE5900000u | ((u32)reg << 16) | ((u32)reg << 12) | offset);
    at += 4;
    return a32_b(at, (mg_addr)at, (mg_addr)site + 4) && a32_b(site, (mg_addr)site, (mg_addr)tr);
}

/*
 * An ARM read no island is in reach of, in a library of Go's (see "Far from every island"): the piece
 *
 *         mrc   p15, 0, reg, c13, c0, opc2   ; the host's register
 *         ldr   reg, [reg, #offset]           ; the guest's thread pointer
 *         <the instruction after the site>
 *         ldr   pc, [pc, #-4]
 *         .word <the site + 8>
 *         .word <a literal of the moved instruction's, if it has one>
 *
 * True when made; the caller then skips the instruction after the site as well.
 */
static bool patch_tp_read_far(mg_lib *lib, u8 *site, int reg)
{
    u32 opc2 = 0, offset = 0, n;
    u8 *piece;
    if (!lib->go || !in_code(lib, site, 8) || !mg_guest_tp_where(&opc2, &offset)) return false;
    u8 *body;
    piece = mg_island_alloc(lib, 0, TP_MASKED ? 32 : 28, 0);
    if (!piece) return false;
    body = piece;
    mg_wr32(body, 0xEE1D0F10u | ((u32)reg << 12) | (opc2 << 5));
    body += 4;
    if (TP_MASKED) {
        mg_wr32(body, 0xE3C00003u | ((u32)reg << 16) | ((u32)reg << 12));   /* bic reg, reg, #3: iOS's TPIDRURO */
        body += 4;
    }
    mg_wr32(body, 0xE5900000u | ((u32)reg << 16) | ((u32)reg << 12) | offset);
    body += 4;
    n = a32_moved(body, mg_rd32(site + 4), (mg_addr)site + 4, body + 16);
    /* (A piece not used stays in the island: a few bytes nothing jumps to.) */
    if (!n) return false;
    mg_wr32(body + n, 0xE51FF004u);             /* ldr pc, [pc, #-4] */
    mg_wr32(body + 4 + n, (u32)(mg_addr)site + 8);
    a32_far_jump(site, piece);
    /* (Addresses of this copy's own, which another copy's differ in: ld/mg_ld_text.c.) */
    mg_patch_abs(lib, body + 4 + n);
    if (n == 8) mg_patch_abs(lib, body + 16);
    mg_patch_abs(lib, site + 4);
    lib->stats.far_sites++;
    return true;
}

/*
 * A read no island is in reach of, and no far form for (any library's Thumb read, an ARM one outside Go's): made a trap the
 * fault handler answers, as a system call's -- udf #0xa8 (in Thumb followed by a nop, the read's second halfword), the
 * register made the guest's thread pointer there, and the thread on after the read (mg_patch_tp_target). Each read so is a
 * fault, which is slow, but it reads what it must. Left as it was, it read the host's TPIDRURO, a processor's number on
 * Windows: Roblox's libroblox.so (76 MB, Thumb, whose reads in its middle no branch from the islands below and above it
 * reaches) read through 0 + 8 as it started (issue #82, 0.1.0.850). The library's other copies have it where this one has
 * (ld/mg_ld_text.c keeps each trap's register).
 */
static bool trap_tp_read(mg_lib *lib, u8 *site, bool thumb, int reg)
{
    mg_svc_site *s = (mg_svc_site *)malloc(sizeof(*s));
    if (!s) return false;
    s->pc = (mg_addr)site | (thumb ? 1u : 0u);
    s->watched = false;
    s->tp_reg = (i8)reg;
    s->use = 0;
    s->use_offset = 0;
    s->next = lib->svc_sites;
    lib->svc_sites = s;
    if (thumb) {
        mg_wr16(site, 0xDEA8);
        mg_wr16(site + 2, 0xBF00);
    } else {
        mg_wr32(site, 0xE7F00AF8u);
    }
    lib->stats.tp_trapped++;
    return true;
}

static void patch_tp_reads(mg_lib *lib, u8 *seg, size_t size)
{
    size_t i;
    int reg;
    for (i = 0; i + 4 <= size; i += 2) {
#ifdef MG_WP81
        /* EE1D is the first Thumb halfword or the second ARM halfword.
           Include the halfword after the block for an ARM candidate. */
        if (size - i >= 34 && wp_absent32(seg + i, 0xee1d, 0xee1d) && mg_rd16(seg + i + 32) != 0xee1d) {
            i += 30;
            continue;
        }
#endif
        u8 *site = seg + i;
        bool thumb = is_t32_tp_read(site, &reg);
        if (!thumb && ((i & 3) || !is_a32_tp_read(site, &reg))) continue;
        if (!in_code(lib, site, 4)) continue;
        if (!patch_tp_read(lib, site, thumb, reg)) {
            if (!thumb && patch_tp_read_far(lib, site, reg)) {
                lib->stats.tp_reads++;
                i += 6;
                continue;
            }
            if (trap_tp_read(lib, site, thumb, reg)) {
                lib->stats.tp_reads++;
                i += 2;
                continue;
            }
            lib->stats.tp_reads_failed++;
            continue;
        }
        lib->stats.tp_reads++;
        i += 2;
    }
}

/* ------------------------------------------------------------ PLT entries */

static int by_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static bool is_jump_slot(const u32 *slots, u32 n, u32 vaddr)
{
    u32 lo = 0, hi = n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (slots[mid] == vaddr) return true;
        if (slots[mid] < vaddr) lo = mid + 1;
        else hi = mid;
    }
    return false;
}

static u32 arm_imm(u32 w)
{
    u32 v = w & 0xFF, r = ((w >> 8) & 15) * 2;
    return r ? (v >> r) | (v << (32 - r)) : v;
}

/* The GOT slot an ARM PLT entry at `p` jumps through, by the shapes linkers write; false when `p` is not one. */
static bool plt_entry_slot(const u8 *p, size_t left, mg_addr *slot)
{
    u32 w0, w1, w2;
    if (left < 12) return false;
    w0 = mg_rd32(p);
    w1 = mg_rd32(p + 4);
    w2 = mg_rd32(p + 8);
    /* add ip, pc, #a ; add ip, ip, #b ; ldr pc, [ip, #c]! */
    if ((w0 & 0xFFFFF000u) == 0xE28FC000u && (w1 & 0xFFFFF000u) == 0xE28CC000u && (w2 & 0xFFFFF000u) == 0xE5BCF000u) {
        *slot = (mg_addr)p + 8 + arm_imm(w0) + arm_imm(w1) + (w2 & 0xFFF);
        return true;
    }
    /* ldr ip, [pc, #4] ; add ip, ip, pc (or add ip, pc, ip) ; ldr pc, [ip] ; .word offset */
    if (left >= 16 && w0 == 0xE59FC004u && (w1 == 0xE08CC00Fu || w1 == 0xE08FC00Cu) && w2 == 0xE59CF000u) {
        *slot = (mg_addr)p + 12 + mg_rd32(p + 12);
        return true;
    }
    return false;
}

static void patch_plt(mg_lib *lib, u8 *seg, size_t size)
{
    u32 n = lib->pltrelsz / sizeof(Elf32_Rel), i, count = 0;
    u32 *slots;
#ifdef MG_WP81
    u32 *entries, written = 0;
#endif
    size_t off;
    char flag[96];
    if (!n) return;
    /* The flags no-plt-rewrite and no-plt-rewrite-<library>: its PLT left as the linker wrote it (ARM), for finding out
       whether a library minds its entries rewritten. (One left as the file has it, below, has none rewritten.) */
    snprintf(flag, sizeof(flag), "no-plt-rewrite-%s", lib->name);
    if (mg_flag("no-plt-rewrite") || mg_flag(flag)) return;
    slots = (u32 *)mg_alloc(sizeof(u32) * n);
    for (i = 0; i < n; i++)
        if (ELF_R_TYPE(lib->jmprel[i].r_info) == R_ARM_JUMP_SLOT) slots[count++] = lib->jmprel[i].r_offset;
    qsort(slots, count, sizeof(u32), by_u32);
#ifdef MG_WP81
    entries = (u32 *)mg_alloc(sizeof(u32) * n);
#endif
    off = (size_t)(MG_ALIGN_UP((mg_addr)seg, 4) - (mg_addr)seg);
    for (; off + 12 <= size; off += 4) {
        u8 *p = seg + off;
        mg_addr slot;
        u8 *th;
#ifdef MG_WP81
        if (size - off >= 32 && wp_absent32(p, 0xe28f, 0xe59f)) {
            off += 28;
            continue;
        }
#endif
        if (!plt_entry_slot(p, size - off, &slot)) continue;
        /* Only an entry whose slot a JUMP_SLOT relocation fills: three words that merely look like one are left alone. */
        if (slot < (mg_addr)lib->base || !is_jump_slot(slots, count, (u32)(slot - (mg_addr)lib->base))) continue;
        th = mg_island_alloc(lib, 0, 12, 0);
        if (!th) {
            mg_err("ld: %s: island full; a PLT entry stays in ARM mode", lib->name);
            break;
        }
        mg_wr16(th + 0, 0xF8DF);       /* ldr.w ip, [pc, #4] */
        mg_wr16(th + 2, 0xC004);
        mg_wr16(th + 4, 0xF8DC);       /* ldr.w pc, [ip] */
        mg_wr16(th + 6, 0xF000);
        mg_wr32(th + 8, (u32)slot);
        mg_wr32(p, 0xE51FF004u);       /* ldr pc, [pc, #-4] */
        mg_wr32(p + 4, (u32)(mg_addr)th | 1u);
        /* (Addresses of this copy's own, which another copy's differ in: ld/mg_ld_text.c.) */
        mg_patch_abs(lib, th + 8);
        mg_patch_abs(lib, p + 4);
#ifdef MG_WP81
        if (written < n) entries[written++] = (u32)off;
#endif
        lib->stats.plt_entries++;
        off += 8;
    }
#ifdef MG_WP81
    /* Some linkers put a Thumb-to-ARM veneer in front of the PLT.
       On WP8.1 the ARM ldr after bx pc can fault (libcrypto.so+0x99ac0).
       Link the Thumb entry directly to our matching Thumb thunk. Leave
       the separate ARM entry at +4 intact for callers already in ARM. */
    if (written) {
        off = (size_t)(MG_ALIGN_UP((mg_addr)seg, 4) - (mg_addr)seg);
        for (; off + 16 <= size; off += 4) {
            u8 *p = seg + off, *entry;
            mg_addr th;
            u32 target;
            if (size - off >= 32 && wp_absent32(p, 0x4778, 0x4778)) {
                off += 28;
                continue;
            }
            if (mg_rd32(p) != 0x46C04778u || mg_rd32(p + 4) != 0xE59FC000u ||
                mg_rd32(p + 8) != 0xE08CF00Fu) continue;
            /* ARM add pc, ip, pc sees the address of the veneer + 16. */
            target = (u32)off + 16u + mg_rd32(p + 12);
            if ((target & 3) || target > size - 12) continue;
            entry = seg + target;
            if (mg_rd32(entry) != 0xE51FF004u) continue;
            th = mg_rd32(entry + 4);
            if (!(th & 1)) continue;
            /* Validate against the recorded PLT rewrites before using th. */
            if (!is_jump_slot(entries, written, target)) continue;
            t32_b_w(p, (mg_addr)p, th - 1);
        }
    }
    free(entries);
#endif
    free(slots);
}

/* ---------------------------------------------------------- system calls */

/*
 * Never execute a recognised Linux SVC on the host. Replace it with UDF and
 * record its exact address so the fault handler can dispatch r7/r0..r5 and
 * resume after it. Windows lays the trap's records below the guest's sp,
 * aligned even when the guest used push {r7}, and the handler runs below them:
 * room enough on a thread's own stack, none on a goroutine's, whence a library
 * of Go's has its ARM svc led out to the core instead (lead_out_svc, below).
 *
 * Executable segments also contain literal pools and Thumb-2 second halves.
 * Keep the Thumb r7-producer check instead of replacing every DF00 halfword.
 * In particular Chromium's cacheflush uses a literal load, not movw, and
 * compiler-rt's __clear_cache (Facebook's libdexload.so) ends with movt:
 * movs r7,#2; movs r2,#0; movt r7,#15; svc 0. Left unpatched, that svc went
 * to Windows, failed, and __clear_cache's assertion aborted the app.
 *
 * The number may be set a few instructions back: Chromium's own syscall()
 * (mov r7, r0; ldr r0, [r6]; svc 0; pop {r7, pc}), bionic's (mov r7, r0, three
 * moves, ldmia ip, {r3-r6}; svc 0). Up to eight halfwords before the svc are
 * looked at, back to an instruction after which straight-line code ends
 * (mov pc, rN; bx rN; b; pop {..., pc}): an svc right behind one is not reached
 * by falling through to it. TikTok Lite's libmetasec_ov.so has 554 such in its
 * anti-disassembly stubs (mov pc, r1; mov r0, pc; svc 0; pop {r0-r3, r7}),
 * which jump over them, and it sums code that holds some of them: one of its
 * init functions sends the thread to 0x4000 with sp 0x2b, and the process
 * ends, when a byte of that code has changed. They stay as the file has them.
 *
 * Only the library's executable sections are looked at, when its section
 * headers say which they are (mg_lib's code): read-only data shares the
 * segment, and a table in libmetasec_ov.so's .rodata holds 0xEF000000, the
 * word of an ARM svc 0, which was patched into a UDF before.
 * trap-svc retains its diagnostic meaning: stop at the site without dispatch.
 */
static volatile i32 g_trap_svc = -1;

void mg_patch_set_trap_svc(bool on) { g_trap_svc = on ? 1 : 0; }

/* A registered svc trap at `at` (its UDF written by the caller): mg_patch_svc_target answers it. NULL on allocation failure. */
static mg_svc_site *record_svc_site(mg_lib *lib, u8 *at, bool thumb)
{
    mg_svc_site *site = (mg_svc_site *)malloc(sizeof(*site));
    if (!site) return NULL;
    site->pc = (mg_addr)at | (thumb ? 1u : 0u);
    site->watched = false;
    site->tp_reg = -1;
    site->use = 0;
    site->use_offset = 0;
    site->next = lib->svc_sites;
    lib->svc_sites = site;
    return site;
}

static void patch_svc_site(mg_lib *lib, u8 *at, bool thumb, bool trap)
{
    mg_svc_site *site = trap ? NULL : record_svc_site(lib, at, thumb);
    lib->stats.svc_sites++;
    /* Fail closed: never leave a host system call behind on allocation failure. */
    if (!site && !trap) mg_err("ld: %s: cannot record direct system call; it will fault", lib->name);
    if (thumb) mg_wr16(at, site ? 0xDEA6 : 0xDEA5);
    else mg_wr32(at, site ? 0xE7F00AF6u : 0xE7F00AF5u);
}

/*
 * An ARM svc 0 of a library of Go's, led out of its code to the core rather than made a trap. A trap's handler runs on
 * the stack the svc was made on, below its sp: Windows lays the exception's records there (it has no other stack for
 * them) and the core's fault handler its frame of 5.6 KB, then the call's own. Go's runtime makes its calls by number on
 * its goroutines' stacks, of two to eight kilobytes, cut from its heap: the trap's handler wrote far below such a stack,
 * into the goroutine stacks and heap beneath it, or ran into memory that is not there, and the process ended with no word
 * of the core's. MCO Advanced's libgojni.so (Go 1.27.2, its Tailscale) died so about a tenth of a second into its runtime's
 * start, twice (package 669): under qemu-arm its first seconds make 53 calls on such stacks, with 1448 to 7164 bytes
 * below sp.
 *
 * The site becomes a branch to a piece of the library's island,
 *
 *         push  {r12, lr}
 *         ldr   r12, [pc, #16]          ; mg_stub_svc_entry (arm/mg_stubs.S), Thumb
 *         blx   r12
 *         b     1f                      ; its way back
 *         udf                           ; the trap, where a thread with no stack for the call is sent back to
 *     1:  pop   {r12, lr}
 *         b     <the site + 4>
 *         .word mg_stub_svc_entry + 1
 *
 * which writes eight bytes below the guest's sp, as the kernel would write none; the entry makes the call on the thread's
 * stack for system calls (ld/mg_tls.c, MG_TCB_SYSCALL), or on its own stack where the guest's sp already is. Every register
 * but r0, the flags and the VFP registers are as they were after it, as the kernel keeps them. Only Go's libraries'
 * (mg_ld_lib_is_go), whose code is all ARM: elsewhere an svc runs on the thread's own stack, and stays the trap it was.
 * With no island within a branch's reach of the site, the far form (see "Far from every island"): the site and the
 * instruction after it the jump to the piece, which after its pop has that instruction and the jump back past the two,
 * its words at the end; `*far` says so, and the caller skips that instruction. False where it cannot be done (no entry;
 * no island in reach and the instruction after not one to be moved): the site is then made a trap.
 */
static bool lead_out_svc_far(mg_lib *lib, u8 *at, void *entry)
{
    u8 *piece;
    u32 n;
    if (!in_code(lib, at, 8) || !(piece = mg_island_alloc(lib, 0, 52, 0))) return false;
    mg_wr32(piece + 0, 0xE92D5000u);            /* push {r12, lr} */
    mg_wr32(piece + 4, 0xE59FC000u | (44 - 12));   /* ldr r12, [pc, #32]: the word at 44 */
    mg_wr32(piece + 8, 0xE12FFF3Cu);            /* blx r12 */
    mg_wr32(piece + 12, 0xEA000000u);           /* b piece + 20 */
    mg_wr32(piece + 16, 0xE7F00AF6u);           /* the registered trap */
    mg_wr32(piece + 20, 0xE8BD5000u);           /* pop {r12, lr} */
    n = a32_moved(piece + 24, mg_rd32(at + 4), (mg_addr)at + 4, piece + 48);
    if (!n) return false;
    mg_wr32(piece + 24 + n, 0xE51FF004u);       /* ldr pc, [pc, #-4] */
    mg_wr32(piece + 28 + n, (u32)(mg_addr)at + 8);
    mg_wr32(piece + 44, (u32)(mg_addr)entry);
    if (!record_svc_site(lib, piece + 16, false)) return false;
    a32_far_jump(at, piece);
    /* (Addresses of this copy's own, which another copy's differ in: ld/mg_ld_text.c. The entry is the core's, one for all.) */
    mg_patch_abs(lib, piece + 28 + n);
    if (n == 8) mg_patch_abs(lib, piece + 48);
    mg_patch_abs(lib, at + 4);
    lib->stats.svc_sites++;
    lib->stats.svc_led_out++;
    lib->stats.far_sites++;
    return true;
}

static bool lead_out_svc(mg_lib *lib, u8 *at, bool *far)
{
    void *entry = mg_stub(MG_STUB_SVC_ENTRY);
    u8 *piece;
    *far = false;
    if (!entry) return false;
    piece = g_far_only ? NULL : mg_island_alloc(lib, (mg_addr)at, 32, (1u << 25) - 64);
    if (!piece) return (*far = lead_out_svc_far(lib, at, entry));
    mg_wr32(piece + 0, 0xE92D5000u);           /* push {r12, lr} */
    mg_wr32(piece + 4, 0xE59FC010u);           /* ldr r12, [pc, #16] */
    mg_wr32(piece + 8, 0xE12FFF3Cu);           /* blx r12 */
    mg_wr32(piece + 12, 0xEA000000u);          /* b piece + 20 */
    mg_wr32(piece + 16, 0xE7F00AF6u);          /* the registered trap */
    mg_wr32(piece + 20, 0xE8BD5000u);          /* pop {r12, lr} */
    mg_wr32(piece + 28, (u32)(mg_addr)entry);
    if (!a32_b(piece + 24, (mg_addr)piece + 24, (mg_addr)at + 4) || !record_svc_site(lib, piece + 16, false)) return false;
    /* (The site last: untouched until the piece is whole, made a trap by the caller otherwise.) */
    if (!a32_b(at, (mg_addr)at, (mg_addr)piece)) {
        mg_svc_site *site = lib->svc_sites;
        lib->svc_sites = site->next;
        free(site);
        return false;
    }
    lib->stats.svc_sites++;
    lib->stats.svc_led_out++;
    return true;
}

/*
 * A thread's stack for system calls led out (MG_TCB_SYSCALL, mg_stubs.h's MG_SC_* words at its top, the stack below
 * them): 128 KB reserved and committed, its lowest page left out, as a guard.
 */
enum { SC_STACK = 128 * 1024 };

void *mg_patch_syscall_stack_new(void *own_lo, void *own_hi, void *host_block)
{
    u8 *base = (u8 *)mg_mem_reserve(SC_STACK);
    mg_addr *block;
    (void)host_block;
    if (!base || !mg_mem_commit(base + MG_PAGE, SC_STACK - MG_PAGE, MG_PROT_RW)) {
        if (base) mg_mem_release(base, SC_STACK);
        mg_err("ld: no stack for a thread's system calls: its calls of a library's own are traps on the stack they are made on");
        return NULL;
    }
    block = (mg_addr *)(base + SC_STACK - MG_SC_WORDS * sizeof(mg_addr));
    block[MG_SC_OWN_LO] = (mg_addr)own_lo;
    block[MG_SC_OWN_HI] = (mg_addr)own_hi;
    block[MG_SC_LIMIT] = (mg_addr)(base + MG_PAGE);
    block[MG_SC_BASE] = (mg_addr)base;
    return block;
}

void mg_patch_syscall_stack_free(void *block) { mg_mem_release((u8 *)block + MG_SC_WORDS * sizeof(mg_addr) - SC_STACK, SC_STACK); }

/* The first halfword of a 32-bit Thumb instruction. */
static bool is_t32_first(u16 h) { return (h >> 11) >= 0x1D; }
/* 16-bit instructions that set r7: movs r7,#n; ldr r7,[pc,#n]; mov r7,rN. */
static bool t16_sets_r7(u16 h) { return (h & 0xFF00) == 0x2700 || (h & 0xFF00) == 0x4F00 || (h & 0xFF87) == 0x4607; }
/* 32-bit ones, f the first halfword and s the second: mov.w/movw/movt r7,#n; ldr.w r7,[pc,+/-n]. */
static bool t32_sets_r7(u16 f, u16 s)
{
    return (((f & 0xFBF0) == 0xF040 || (f & 0xFBF0) == 0xF240 || (f & 0xFBF0) == 0xF2C0) && (s & 0x8F00) == 0x0700)
        || ((f == 0xF8DF || f == 0xF85F) && (s & 0xF000) == 0x7000);
}
/* 16-bit instructions after which straight-line code ends: mov pc, rN; bx rN; b; pop {..., pc}. */
static bool t16_ends_flow(u16 h)
{
    return (h & 0xFF87) == 0x4687 || (h & 0xFF87) == 0x4700 || (h & 0xF800) == 0xE000 || (h & 0xFF00) == 0xBD00;
}

/*
 * Whether the Thumb svc at seg + i makes a system call: r7 set within the eight halfwords before it, and no instruction
 * between after which straight-line code ends. A first half of a 32-bit instruction is never taken for one that ends
 * it (they are 0xE800 and up); a second half may be, which leaves such an svc as it is.
 */
static bool t_svc_numbered(const u8 *seg, size_t i)
{
    size_t k;
    if (is_t32_first(mg_rd16(seg + i - 2))) return false;   /* DF00 the second half of a 32-bit instruction */
    for (k = 2; k <= 16 && k <= i; k += 2) {
        u16 s = mg_rd16(seg + i - k), f = k + 2 <= i ? mg_rd16(seg + i - k - 2) : 0;
        if (t16_ends_flow(s)) return false;
        if (t16_sets_r7(s) || t32_sets_r7(f, s)) return true;
    }
    return false;
}

static void patch_svc(mg_lib *lib, u8 *seg, size_t size)
{
    size_t i;
    bool trap;
    u32 led_out = lib->stats.svc_led_out;
    if (g_trap_svc < 0) g_trap_svc = mg_flag("trap-svc") ? 1 : 0;
    trap = g_trap_svc > 0;
    for (i = 2; i + 2 <= size; i += 2) {
#ifdef MG_WP81
        if (size - i >= 32 && wp_absent32(seg + i, 0xdf00, 0xdf00)) {
            i += 30;
            continue;
        }
#endif
        if (mg_rd16(seg + i) == 0xDF00 && t_svc_numbered(seg, i) && in_code(lib, seg + i, 2)) patch_svc_site(lib, seg + i, true, trap);
    }
    for (i = (size_t)(MG_ALIGN_UP((mg_addr)seg, 4) - (mg_addr)seg); i + 4 <= size; i += 4) {
        bool far = false;
#ifdef MG_WP81
        if (size - i >= 32 && wp_absent32(seg + i, 0xef00, 0xef00)) {
            i += 28;
            continue;
        }
#endif
        if (mg_rd32(seg + i) != 0xEF000000u || !in_code(lib, seg + i, 4)) continue;
        if (!trap && lib->go && lead_out_svc(lib, seg + i, &far)) {
            if (far) i += 4;
            continue;
        }
        patch_svc_site(lib, seg + i, false, trap);
    }
    /* Every thread a stack for them from now on: those there already, and each one made later (ld/mg_tls.c). */
    if (lib->stats.svc_led_out != led_out) mg_tls_syscall_stacks();
}

static bool written_svc_target(mg_addr pc, mg_addr *target);
static bool copied_svc_target(mg_addr pc, mg_addr *target);

bool mg_patch_svc_target(mg_addr pc, mg_addr *target)
{
    mg_lib *lib = mg_ld_lib_of((const void *)pc);
    mg_svc_site *site;
    if (!lib) return written_svc_target(pc, target) || copied_svc_target(pc, target);
    for (site = lib->svc_sites; site; site = site->next) {
        bool thumb = (site->pc & 1) != 0;
        if ((site->pc & ~(mg_addr)1) != pc || site->tp_reg >= 0) continue;
        /* A watched one is as the file has it, a patched one the registered UDF. */
        if (site->watched ? (thumb ? mg_rd16((const void *)pc) != 0xDF00 : mg_rd32((const void *)pc) != 0xEF000000u)
                          : (thumb ? mg_rd16((const void *)pc) != 0xDEA6 : mg_rd32((const void *)pc) != 0xE7F00AF6u))
            return false;
        *target = (pc + (thumb ? 2 : 4)) | (thumb ? 1u : 0u);
        return true;
    }
    /* (A site in code its init function unpacked, walked as code an app writes: kept by address, mg_patch_unpacked; or a
       copy of one of ours, below.) */
    return written_svc_target(pc, target) || copied_svc_target(pc, target);
}

bool mg_patch_tp_target(mg_addr pc, int *reg, mg_addr *target)
{
    mg_lib *lib = mg_ld_lib_of((const void *)pc);
    mg_svc_site *site;
    if (!lib) return false;
    for (site = lib->svc_sites; site; site = site->next) {
        bool thumb = (site->pc & 1) != 0;
        if ((site->pc & ~(mg_addr)1) != pc || site->tp_reg < 0 || (!site->watched && site->use)) continue;
        /* A watched one at its breakpoint, as the file has it; a trapped one where its trap still is (trap_tp_read). */
        if (!site->watched && (thumb ? mg_rd16((const void *)pc) != 0xDEA8 : mg_rd32((const void *)pc) != 0xE7F00AF8u)) return false;
        *reg = site->tp_reg;
        *target = (pc + 4) | (site->pc & 1);
        return true;
    }
    return false;
}

static volatile i32 g_tp_at_use;       /* sites answered at their use, in any library (none: no fault is looked at) */
static volatile i32 g_tp_use_faults;

bool mg_patch_tp_use_fault(mg_addr pc, bool thumb, mg_addr address, mg_addr *regs, mg_addr *resume)
{
    mg_lib *lib;
    mg_svc_site *site;
    if (!g_tp_at_use || !regs) return false;
    /* (Cheap first, as every access fault comes here once such a site is known: a number under 64 KB plus or minus 4 KB.) */
    if ((u32)address >= 0x11000u && (u32)address < 0xFFFFF000u) return false;
    lib = mg_ld_lib_of((const void *)pc);
    if (!lib) return false;
    for (site = lib->svc_sites; site; site = site->next) {
        u32 v, near;
        if (!site->use || (site->use & ~(mg_addr)1) != pc || ((site->use & 1) != 0) != thumb) continue;
        /* What the host's register gave, a processor's number, is no address of anything: the access touched it plus the
           offset (or within a few bytes, an unaligned one's page said), in the first 64 KB, which Windows never maps. */
        v = (u32)regs[site->tp_reg];
        near = (u32)address - (v + (u32)site->use_offset) + 8u;
        if (v >= 0x10000u || near >= 16u) return false;
        regs[site->tp_reg] = (mg_addr)mg_guest_tp_get();
        *resume = site->use;
        if (mg_atomic_add(&g_tp_use_faults, 1) == 1) {
            /* (mg_atomic_add gives the new value.) */
            mg_info("ld: %s: a thread-pointer read left as the file has it was answered at its value's first use, +0x%x (each such use "
                    "is a fault, the access made again with the guest's thread pointer)",
                    lib->name, (unsigned)(pc - (mg_addr)lib->base));
        }
        return true;
    }
    return false;
}

/* ------------------------------------------- code the app writes into memory of its own */

/*
 * System calls by number in code an app writes into anonymous memory of its own and then makes executable: a protection
 * that unpacks its real code at run time. T-Bank's libprotector.ydsb.so and Mir Pay's libgp.so (one packer, its soname
 * liblinker.so) map 400 KB with no access, make it writable, inflate their code into it, make it executable (mprotect,
 * PROT_READ | PROT_EXEC) and run it, and that code makes some 240 Linux system calls of its own by svc 0 (readlinkat,
 * openat, read, mmap2, prctl, ioctl...), none through the libc. On Android each reaches the kernel. The loader leads out
 * the svc of a library's file (patch_svc, above), but no library holds these: on Windows each went to Windows' own
 * dispatcher, which knows no Linux number and answered with a status, and under qemu to Linux. The code reads
 * /proc/self/exe so, then the executable's program headers and /proc/self/maps, for the linker's r_debug; it found none,
 * kept a null for it, and read through that (T-Bank's content provider of the Mir payment SDK, AGHFcxs, and Mir Pay's
 * Application.onCreate, kH, both at their +0x4 on 0.1.0.778).
 *
 * So, where the app makes pages of its anonymous memory executable (bionic/mg_libc_mem.c, mprotect), what they hold is
 * walked as the loader walks a file's code: a Thumb svc 0 with r7 set within the eight halfwords before it
 * (t_svc_numbered) and an ARM svc 0 with r7 set within the six words before it (a_svc_numbered) are made the registered
 * trap, as patch_svc makes them, the fault handler makes the call (mg_patch_svc_target), and the thread goes on after it,
 * as the kernel would answer it. There are no sections to say what is code, hence the r7 producer for ARM too: a word
 * of a literal pool that is 0xEF000000 is left as it is. The sites are kept by address (written_svc), not by library,
 * and let go as the app unmaps them (mg_patch_code_forget); a site whose trap the app has written over is no longer one
 * (its bytes are looked at, as a library's are).
 *
 * The code this changes is the app's, and that protection sums it. Its JNI_OnLoad takes a SipHash of its unpacked code
 * (+0x102f0 to +0x566ec of T-Bank's, where 237 of the 238 sites are) and compares it with the one it was built with, as
 * TikTok Lite's libmetasec_ov.so sums its own: with the traps there the sums would differ, which the protection keeps
 * (read in its code at +0x3abf8; under qemu it stops at an earlier check of its own, so the comparison has not been
 * seen made). A library that sums itself is left as the file has it, its sites at hardware breakpoints
 * (mg_patch_lib_pristine); a phone has six of those, this code 238 sites. So it was done only with the flag written-svc
 * at first, and without it the calls went to Windows. But there no such code gets further than its first calls: Windows
 * answers each with a status of its own, which the code takes for Linux's answer -- T-Bank's and Mir Pay's read through
 * the null they then kept for r_debug (0.1.0.778), and Avito's (DexProtector's code, unpacked by libdexprotector.*.so
 * for its fingerprint library com.avito.security.libfp) took 0xC000001C, STATUS_INVALID_SYSTEM_SERVICE, for an address
 * and wrote to it (+0x4fdd6 of its 342 KB, a NEON store of its decompressor into what its mmap2 stub answered: the
 * stub's `cmn r0, #4096` takes only -4095..-1 for an error; the HP Elite x3 on 0.1.0.799, Avito 238.0's code the same
 * under qemu; on 0.1.0.735 the library had stopped before that, at a /proc/self/exe it could not read, and the app went
 * on without it). With the flag T-Bank's got as far as under qemu, and the app to its sign-in screen (0.1.0.782 on, the
 * HP Elite x3); Avito's makes its 11 calls through the core under qemu and goes on. Left as written, such code cannot
 * work on Windows at all; with the traps it works as on Android, unless it gets to a sum of its own bytes and acts on
 * it (T-Bank's does not get that far; Avito's library stops before, at a DexFile constructor of Android 10's this
 * runtime does not have).
 *
 * So by default (MG_WRITTEN_SVC_DEFAULT) a site is made a trap where it has a system call stub's shape: r7 set by the
 * instruction just before the svc and set again by the one just after it -- bionic's stubs (mov ip, r7; ldr r7, =NR;
 * svc 0; mov r7, ip), a compiler's inline call where r7 is the frame pointer (mov r7, rN; svc 0; mov r7, rM), a stub
 * that saved r7 with the registers of a six-argument call (mov r7, #NR; svc 0; pop {r4-r7}). Each of T-Bank's 238 sites
 * (237 Thumb, one ARM) and Avito's 11 ARM ones has it. A JIT's code makes no system call (V8's, whose context register
 * is r7, calls into the runtime), and data among it that looked like one would need an svc with r7 set on both sides of
 * it. The flag written-svc makes every site found a trap (MG_WRITTEN_SVC_ALWAYS), and no-written-svc none
 * (MG_WRITTEN_SVC_NEVER): the code as the app wrote it, its calls where an svc goes on the host (on Windows, Windows'
 * own dispatcher; under qemu, Linux).
 */
static volatile i32 g_written_svc = -1;

void mg_patch_set_written_svc(int mode) { g_written_svc = mode; }

static mg_lock g_written_lock = MG_LOCK_INIT;
static mg_addr *g_written;             /* the sites' addresses, ascending; bit 0 set for a Thumb one */
static u32 g_written_n, g_written_cap;

/* The index of the first site at or after `pc` (its ISA bit aside); the caller holds g_written_lock. */
static u32 written_at(mg_addr pc)
{
    u32 lo = 0, hi = g_written_n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if ((g_written[mid] & ~(mg_addr)1) < pc) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool written_svc_target(mg_addr pc, mg_addr *target)
{
    bool found = false, thumb = false;
    u32 i;
    mg_lock_acquire(&g_written_lock);
    i = written_at(pc);
    if (i < g_written_n && (g_written[i] & ~(mg_addr)1) == pc) {
        found = true;
        thumb = (g_written[i] & 1) != 0;
    }
    mg_lock_release(&g_written_lock);
    if (!found || (thumb ? mg_rd16((const void *)pc) != 0xDEA6 : mg_rd32((const void *)pc) != 0xE7F00AF6u)) return false;
    *target = (pc + (thumb ? 2 : 4)) | (thumb ? 1u : 0u);
    return true;
}

/* Sites of [p, p + size) let go: all of them (`all`), or those whose trap is no longer there; the caller holds the lock. */
static void written_drop(const u8 *p, size_t size, bool all)
{
    u32 i = written_at((mg_addr)p), k = i;
    for (; i < g_written_n && (g_written[i] & ~(mg_addr)1) < (mg_addr)p + size; i++) {
        mg_addr at = g_written[i] & ~(mg_addr)1;
        bool kept = !all && ((g_written[i] & 1) ? mg_rd16((const void *)at) == 0xDEA6 : mg_rd32((const void *)at) == 0xE7F00AF6u);
        if (kept) g_written[k++] = g_written[i];
    }
    if (k != i) {
        memmove(g_written + k, g_written + i, (g_written_n - i) * sizeof(*g_written));
        g_written_n -= i - k;
    }
}

/* A site added in its place; false where there is no memory for it (the caller holds the lock). */
static bool written_add(mg_addr site)
{
    u32 i = written_at(site & ~(mg_addr)1);
    if (g_written_n == g_written_cap) {
        u32 cap = g_written_cap ? g_written_cap * 2 : 256;
        mg_addr *grown = (mg_addr *)realloc(g_written, cap * sizeof(*g_written));
        if (!grown) return false;
        g_written = grown;
        g_written_cap = cap;
    }
    memmove(g_written + i + 1, g_written + i, (g_written_n - i) * sizeof(*g_written));
    g_written[i] = site;
    g_written_n++;
    return true;
}

/* ARM instructions that set r7: mov, mvn (an immediate or a register), movw, movt, ldr (any form). */
static bool a_sets_r7(u32 w)
{
    if (((w >> 12) & 0xF) != 7) return false;
    return (w & 0x0DEF0000u) == 0x01A00000u || (w & 0x0DEF0000u) == 0x01E00000u || (w & 0x0FF00000u) == 0x03000000u ||
           (w & 0x0FF00000u) == 0x03400000u || (w & 0x0C500000u) == 0x04100000u;
}

/* ARM instructions after which straight-line code ends: b, bx, a load of pc (ldm/pop with pc, ldr pc), a move into pc. */
static bool a_ends_flow(u32 w)
{
    return (w & 0x0F000000u) == 0x0A000000u || (w & 0x0FFFFFF0u) == 0x012FFF10u || (w & 0x0E108000u) == 0x08108000u ||
           (w & 0x0C50F000u) == 0x0410F000u || (w & 0x0DEFF000u) == 0x01A0F000u;
}

/* Whether the ARM svc at seg + i makes a system call: r7 set within the six words before it, none between ending the flow. */
static bool a_svc_numbered(const u8 *seg, size_t i)
{
    size_t k;
    for (k = 4; k <= 24 && k <= i; k += 4) {
        u32 w = mg_rd32(seg + i - k);
        if (a_ends_flow(w)) return false;
        if (a_sets_r7(w)) return true;
    }
    return false;
}

/* What is at p + i: 1 a Thumb svc that makes a system call, 2 an ARM one, 0 neither. */
static int written_site(const u8 *p, size_t size, size_t i)
{
    if (mg_rd16(p + i) == 0xDF00 && t_svc_numbered(p, i)) return 1;
    if (!(((mg_addr)p + i) & 3) && i + 4 <= size && mg_rd32(p + i) == 0xEF000000u && a_svc_numbered(p, i)) return 2;
    return 0;
}

/* ARM instructions that load r7 from memory with others (ldm/pop with r7 in the list). */
static bool a_loads_r7(u32 w) { return (w & 0x0E100000u) == 0x08100000u && (w & 0x80u); }

/*
 * Whether the system call at p + i (`site`: 1 Thumb, 2 ARM) has a stub's shape: r7 set by the instruction just before it
 * and by the one just after it (mg_patch_code_written says why). Thumb after: mov r7, rN; movs r7, #n; ldr r7, [pc]; ldr r7,
 * [sp, #n]; pop with r7; and their 32-bit forms.
 */
static bool written_stub_shape(const u8 *p, size_t size, size_t i, int site)
{
    if (site == 1) {
        u16 b1 = mg_rd16(p + i - 2), b2 = i >= 4 ? mg_rd16(p + i - 4) : 0, a1, a2;
        bool before = (t16_sets_r7(b1) && !is_t32_first(b2)) || (i >= 4 && is_t32_first(b2) && t32_sets_r7(b2, b1));
        if (!before || i + 4 > size) return false;
        a1 = mg_rd16(p + i + 2);
        a2 = i + 6 <= size ? mg_rd16(p + i + 4) : 0;
        return t16_sets_r7(a1) || (a1 & 0xFF00) == 0x9F00 || (a1 & 0xFE80) == 0xBC80 || t32_sets_r7(a1, a2) ||
               (a1 == 0xE8BD && (a2 & 0x80)) || (a1 == 0xF85D && (a2 & 0xF000) == 0x7000);
    }
    if (i < 4 || i + 8 > size || !a_sets_r7(mg_rd32(p + i - 4))) return false;
    return a_sets_r7(mg_rd32(p + i + 4)) || a_loads_r7(mg_rd32(p + i + 4));
}

u32 mg_patch_code_written(u8 *p, size_t size)
{
    static volatile i32 said;
    u32 svc = 0, failed = 0;
    u8 *writable = NULL;
    bool diag;
    size_t i;
    if (g_written_svc < 0)
        g_written_svc = mg_flag("written-svc")      ? MG_WRITTEN_SVC_ALWAYS
                        : mg_flag("no-written-svc") ? MG_WRITTEN_SVC_NEVER
                                                    : MG_WRITTEN_SVC_DEFAULT;
    if (g_written_svc == MG_WRITTEN_SVC_NEVER || !p || size < 4) return 0;
    if (g_trap_svc < 0) g_trap_svc = mg_flag("trap-svc") ? 1 : 0;
    diag = g_trap_svc > 0;
    mg_lock_acquire(&g_written_lock);
    written_drop(p, size, false);
    for (i = 2; i + 2 <= size; i += 2) {
        int site = written_site(p, size, i);
        bool thumb = site == 1, arm = site == 2;
        u8 *page = (u8 *)MG_ALIGN_DOWN((mg_addr)(p + i), (mg_addr)MG_PAGE);
        bool kept;
        if (!site) continue;
        if (g_written_svc == MG_WRITTEN_SVC_DEFAULT && !written_stub_shape(p, size, i, site)) {
            if (arm) i += 2;
            continue;
        }
        /* (The caller makes the pages executable after this: until then they may be written.) */
        if (page != writable) {
            mg_mem_protect(page, MG_PAGE, MG_PROT_RW);
            writable = page;
        }
        /* Fail closed, as patch_svc_site: a site with no room to be kept is the plain trap, never a host system call. */
        kept = !diag && written_add((mg_addr)(p + i) | (thumb ? 1u : 0u));
        if (!diag && !kept) failed++;
        if (thumb) mg_wr16(p + i, kept ? 0xDEA6 : 0xDEA5);
        else mg_wr32(p + i, kept ? 0xE7F00AF6u : 0xE7F00AF5u);
        svc++;
        if (arm) i += 2;
    }
    mg_lock_release(&g_written_lock);
    if (svc && mg_atomic_add(&said, 1) <= 16)
        mg_info("mprotect: code the app wrote at %p (%u KB) made executable: %u system calls of its own by svc made traps the core "
                "answers%s%s", (void *)p, (unsigned)(size >> 10), (unsigned)svc,
                g_written_svc == MG_WRITTEN_SVC_ALWAYS ? " (the flag written-svc)" : "", diag ? " (trap-svc: not done)" : "");
    if (failed) mg_err("mprotect: %u system calls of code the app wrote could not be kept: they will fault", (unsigned)failed);
    return svc;
}

void mg_patch_code_forget(const u8 *p, size_t size)
{
    if (!g_written_n) return;
    mg_lock_acquire(&g_written_lock);
    written_drop(p, size, true);
    mg_lock_release(&g_written_lock);
}


/*
 * A trap of ours where no site of it was recorded: code an app copied out of its library, after the loader had made the
 * library's svc the trap, into memory of its own, and ran there. A packer's stub copies itself so before it maps over its
 * own image to unpack what it holds there: APKPure's libapi_cfas.so and Siralim Ultimate's libSignatureKiller.so (one
 * packer, the same bytes: movs r7, #0xc0; udf #0xa6 -- the copy's mmap2 of the library's own pages, MAP_FIXED) mapped 140
 * to 480 KB read, write and execute, copied, and stopped at the trap's SIGILL, which no recorded site answered (issues
 * #41 and #97, 0.1.0.850). The memory was never made executable by mprotect, which would have had it walked
 * (mg_patch_code_written): it was so from its mmap, and what it holds there is ours.
 *
 * So a trap at an address no site has is answered as the site it is a copy of: one of a library's recorded traps (not a
 * watched svc, not a thread-pointer read) of the same instruction set whose bytes around it -- up to twelve before and
 * four after, within the copy's page -- are the copy's, the trap among them. An app's own udf #0xa6 with sixteen bytes of
 * our code around it is no app's. And as the copy's first call may be the one that maps over the library (that one is),
 * after which the library's bytes are no longer there to compare with, every other site of the library is looked for at
 * the same distance at once, and each found so is kept too. The copies are kept as sites written there (written_add) and
 * let go as the app unmaps them or writes over their traps, as such sites are.
 */

/* Whether the page at `page` can be read: committed and not PROT_NONE (where the host cannot tell, whether it can be written). */
static bool copy_page_readable(const u8 *page)
{
    bool committed = false;
    int prot = -1;
    if (mg_mem_page_state(page, &committed, &prot)) return committed && prot > 0;
    return mg_mem_writable(page) == 1;
}

/* Whether the trap at `c` (readable, `len` bytes) is a copy of the one at `s`, a site of `lib`'s: their bytes around them alike. */
static bool copy_of_site(const mg_lib *lib, const u8 *s, const u8 *c, u32 len)
{
    u32 in_page = (u32)((mg_addr)c & (MG_PAGE - 1)), before, after;
    if (in_page + len > MG_PAGE) return false;
    before = in_page < 12 ? in_page : 12;
    after = MG_PAGE - in_page - len < 4 ? (u32)(MG_PAGE - in_page - len) : 4;
    if (before + after < 8 || s - before < lib->map || s + len + after > lib->map + lib->map_size) return false;
    return !memcmp(s - before, c - before, before + len + after);
}

/*
 * A trap of ours that no recorded trap's surroundings match, where the code before it numbers a system call as a stub does:
 * r7 set within the instructions just before it, nothing between that ends the flow (t_svc_numbered, a_svc_numbered).
 * Siralim Ultimate's libSignatureKiller.so (0.1.0.884, compatibility report #163) copied its stub, ARM code, and its first
 * trap there was matched and three others found at the same distance -- but its cacheflush (mov r7, #2; orr r7, r7,
 * #0xf0000; udf #0xa6), run once the stub had mapped over the library and unpacked into it, was none of them, and with the
 * library's bytes gone no site could be matched any more: an illegal instruction, and the app ended. On Android the copy
 * holds the svc, which makes the call; such a trap is answered as one too (the number in r7, as for every trap), kept as a
 * site written there. An app's own udf #0xa6 just after setting r7 is no app's.
 */
static bool copied_numbered_trap(const u8 *p, bool thumb, mg_addr *target)
{
    const u8 *page = (const u8 *)MG_ALIGN_DOWN((mg_addr)p, (mg_addr)MG_PAGE), *base = page;
    bool numbered, kept;
    static volatile i32 said;
    if ((size_t)(p - page) < 32 && copy_page_readable(page - MG_PAGE)) base = page - MG_PAGE;
    if (p - base < 4) return false;
    numbered = thumb ? t_svc_numbered(base, (size_t)(p - base)) : a_svc_numbered(base, (size_t)(p - base));
    if (!numbered) return false;
    mg_lock_acquire(&g_written_lock);
    {
        u32 i = written_at((mg_addr)p);
        kept = (i < g_written_n && (g_written[i] & ~(mg_addr)1) == (mg_addr)p) || written_add((mg_addr)p | (thumb ? 1u : 0u));
    }
    mg_lock_release(&g_written_lock);
    if (mg_atomic_add(&said, 1) <= 4)
        mg_info("ld: a trap of ours at %p, in code no library's site of it was found copied to, after a system call's number: "
                "answered as the system call it was%s", (const void *)p, kept ? "" : " (not kept: no memory)");
    *target = ((mg_addr)p + (thumb ? 2 : 4)) | (thumb ? 1u : 0u);
    return true;
}

static bool copied_svc_target(mg_addr pc, mg_addr *target)
{
    const u8 *p = (const u8 *)pc;
    bool thumb;
    u32 len, added = 0;
    mg_lib *lib, *from = NULL;
    const u8 *of = NULL;
    if (mg_rd16(p) == 0xDEA6) thumb = true;
    else if (!(pc & 3) && mg_rd32(p) == 0xE7F00AF6u) thumb = false;
    else return false;
    len = thumb ? 2 : 4;
    for (lib = mg_ld_first_lib(); lib && !from; lib = lib->next) {
        mg_svc_site *site;
        for (site = lib->svc_sites; site && !from; site = site->next) {
            const u8 *s = (const u8 *)(site->pc & ~(mg_addr)1);
            if (site->watched || site->tp_reg >= 0 || ((site->pc & 1) != 0) != thumb || s == p) continue;
            if (copy_of_site(lib, s, p, len)) {
                from = lib;
                of = s;
            }
        }
    }
    if (!from) return copied_numbered_trap(p, thumb, target);
    mg_lock_acquire(&g_written_lock);
    {
        mg_svc_site *site;
        const u8 *seen = NULL;
        bool readable = false;
        mg_addr delta = (mg_addr)(p - of);
        for (site = from->svc_sites; site; site = site->next) {
            const u8 *s = (const u8 *)(site->pc & ~(mg_addr)1), *c = (const u8 *)((mg_addr)s + delta), *page = (const u8 *)MG_ALIGN_DOWN((mg_addr)c, (mg_addr)MG_PAGE);
            bool t = (site->pc & 1) != 0;
            u32 n = t ? 2 : 4, i;
            if (site->watched || site->tp_reg >= 0) continue;
            if (page != seen) {
                seen = page;
                readable = c == p || copy_page_readable(page);
            }
            if (!readable || (t ? mg_rd16(c) != 0xDEA6 : ((mg_addr)c & 3) || mg_rd32(c) != 0xE7F00AF6u) || !copy_of_site(from, s, c, n)) continue;
            i = written_at((mg_addr)c);
            if (i < g_written_n && (g_written[i] & ~(mg_addr)1) == (mg_addr)c) continue;
            if (written_add((mg_addr)c | (t ? 1u : 0u))) added++;
        }
    }
    mg_lock_release(&g_written_lock);
    {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) <= 4)
            mg_info("ld: %s: its system call at +0x%x, our trap and all, copied to %p and run there: answered as in the library, and %u of "
                    "its traps found copied likewise", from->name, (unsigned)(of - from->base), (void *)p, (unsigned)added);
    }
    *target = (pc + len) | (thumb ? 1u : 0u);
    return true;
}

/* ------------------------------------------------ libraries left as the file has them */

/*
 * A library that sums its own code and ends the process when a byte of it has changed. TikTok Lite's libmetasec_ov.so,
 * ByteDance's protection, sums its syscall() stub (+0x86e7c, 13 words, by the function at +0x86d54) and code around its
 * anti-disassembly stubs (an init function, +0x6e9a4 to +0x6ea56), among others: a sum that differs sends the thread to
 * 0x1000, 0x4000 or 0x8000 with sp 0x2b, and the process ends with no report. Nothing in such a library is written. Its
 * PLT stays the linker's, ARM code, which threads keep on the phones tried ("ARM mode" in docs/ARCHITECTURE.md), and
 * its system calls and thread-pointer reads stop at hardware breakpoints (mg_breakpoint_add), where the fault handler does
 * them as it does a patched one's. A phone has few of those (a Snapdragon 820, six), shared by the process: a site past
 * them is patched as in any other library, and said. A sigreturn's svc is neither: a handler returns to this layer here,
 * never through its restorer. Where the host has no breakpoints (qemu's Linux), such a library is patched as any other.
 * The flag pristine-<library> makes another library so.
 *
 * Six were too few for TikTok Lite 47.8.2's libmetasec_ov.so (1291976 bytes, unpacked by Zoin from libtiktok.so): five
 * thread-pointer reads, its vfork's svc and its syscall() stub's (+0xe9fbc, 13 words, the svc at +0xe9fdc). The reads
 * took the first five and the vfork the sixth, and the stub's svc was patched; the function at +0xe9ef4, called before
 * ten of the stub's 66 callers, sums those 13 words from 0x20210523 and wants 0x8106df74 (the file's bytes give it, the
 * trap 0x8b03dd84), else calls +0xf0770, which puts 0x2b in sp and jumps to 0x8000 in ARM state: the app's log stopped
 * in its System.load, with no report (0.1.0.758 on a Lumia 930). So the system calls are given breakpoints first, and a
 * read whose value is only the base of a load or a store a few instructions on takes none (mg_patch_pristine_sites, "at
 * its use", below): three of metasec's five, which leaves it four breakpoints, and the process two for another such
 * library (DroidGuard's, which loads beside it).
 */
bool mg_patch_lib_pristine(const mg_lib *lib)
{
    char flag[96];
    if (!strcmp(lib->name, "libmetasec_ov.so")) return true;
    /*
     * NetEase's NIS (Yidun) protection, libnesec.so (its soname libsecexe.so), unpacks the library's real code as it loads,
     * with a key it takes from its own code: with its code patched where it makes its four system calls, IT之家's
     * (com.ruanmei.ithome) did not inflate, its error path freed the buffer, and its destructor freed it again (issue #35).
     * Left as the file has it (under qemu, its system calls run as they were), it unpacked and went on to map its own file
     * over its code (bionic/mg_libc_mem.c, over_image). Its four system calls stop at hardware breakpoints on a phone.
     */
    if (!strcmp(lib->name, "libnesec.so") || (lib->soname && !strcmp(lib->soname, "libsecexe.so"))) return true;
    /*
     * DroidGuard returns a shorter result if its code changes, including when its ARM syscall stub becomes a UDF.
     * The server can send a VM with another library name. Both VMs export these same JNI functions.
     */
    if (mg_ld_exports_function(lib, "Java_com_google_ccc_abuse_droidguard_DroidGuard_initNative") &&
        mg_ld_exports_function(lib, "Java_com_google_ccc_abuse_droidguard_DroidGuard_closeNative")) return true;
    snprintf(flag, sizeof(flag), "pristine-%s", lib->name);
    return mg_flag(flag);
}

/* A site recorded and a breakpoint put on it: tp_reg the register a thread-pointer read sets, -1 for an svc. */
static bool watch_site(mg_lib *lib, u8 *at, bool thumb, int tp_reg)
{
    mg_svc_site *site = (mg_svc_site *)mg_alloc(sizeof(*site));
    site->pc = (mg_addr)at | (thumb ? 1u : 0u);
    site->watched = true;
    site->tp_reg = (i8)tp_reg;
    site->next = lib->svc_sites;
    /* Recorded before the breakpoint is there: a thread that stops at it finds it. */
    lib->svc_sites = site;
    if (mg_breakpoint_add(site->pc)) return true;
    lib->svc_sites = site->next;
    free(site);
    return false;
}

/* A sigreturn's svc: 119 or 173 put in r7 just before it, a signal restorer's. */
static bool t_svc_sigreturn(const u8 *seg, size_t i)
{
    u16 a = mg_rd16(seg + i - 2);
    return a == 0x2777 || a == 0x27AD;
}
static bool a_svc_sigreturn(const u8 *seg, size_t i)
{
    u32 a = i >= 4 ? mg_rd32(seg + i - 4) : 0;
    return a == 0xE3A07077u || a == 0xE3A070ADu;
}

/*
 * A thread-pointer read "at its use". Windows keeps a processor's number in TPIDRURO (0 to 3 on the phones; docs/STATUS.md),
 * so a read left as it is gives that, and code that then takes the register as the base of a load or a store, with an
 * immediate offset, touches the first 64 KB, which Windows never maps: an access fault, at that instruction, before
 * anything has used the value. There the fault handler (mg_core.c) puts the guest's thread pointer in the register and has
 * the thread make the access again (mg_patch_tp_use_fault) -- what the read and the access would have done on Android,
 * with no breakpoint and no byte changed. A read qualifies when that use comes within four instructions in straight-line
 * code and nothing between reads the register or writes it: what is between may be loads and stores of other registers
 * only, any other instruction (a branch, an IT, arithmetic, a move) and a read whose value goes elsewhere (returned, as
 * `mrc; bx lr` does, compared, stored) needs a breakpoint. ARM: an unconditional LDR, STR, LDRB or STRB with a 12-bit
 * offset, not written back. Thumb: the 16-bit forms with a 5-bit offset (the SP- and PC-relative ones and those with a
 * register offset between, when they leave it alone), the 32-bit ones with a 12-bit offset; none in an IT block.
 * metasec 47.8.2's three: +0xbc6d8 (Thumb, mrc r0; ldr r0, [r0, #28]), +0xbc9ec (Thumb, mrc r1; ldr r0, [r0, #8];
 * ldr r1, [r1, #28]), both ART's Thread* where the API level is 30, and its vfork's +0xe9b34 (ARM, mrc r3; ldr r3,
 * [r3, #4]); its two `mrc r0; bx lr` helpers (+0x83674, +0xeb374), whose callers compare the thread's slot with
 * pthread_self, keep breakpoints.
 */
enum { TP_USE_LOOK = 4 };

/* What the Thumb instruction at seg + j (n its size) does with `reg`: 1 a load or a store with it as its base and the
   immediate *offset, 0 a load or a store of other registers, -1 anything else. */
static int t_tp_step(const u8 *seg, size_t size, size_t j, int reg, size_t *n, i32 *offset)
{
    u16 h = mg_rd16(seg + j), s;
    int rn, rt;
    *n = 2;
    if ((h & 0xFF00) == 0xBF00 && (h & 0xF)) return -1;            /* IT */
    if (is_t32_first(h)) {
        if (j + 4 > size) return -1;
        s = mg_rd16(seg + j + 2);
        *n = 4;
        /* STRB/LDRB/STRH/LDRH/STR/LDR.W and LDRSB/LDRSH with a 12-bit offset (Rn 15: a literal's, added) */
        if (!(((h & 0xFF80) == 0xF880 && ((h >> 4) & 7) <= 5) || (h & 0xFFD0) == 0xF990)) return -1;
        rn = h & 15;
        rt = s >> 12;
        if (rt == 15) return -1;
        if (rn == reg) {
            *offset = (i32)(s & 0xFFF);
            return 1;
        }
        return rt == reg ? -1 : 0;
    }
    if (h >= 0x6000 && h < 0x9000) {
        /* STR/LDR, STRB/LDRB, STRH/LDRH with a 5-bit offset: in words, bytes, halfwords */
        u32 imm = (h >> 6) & 31;
        rn = (h >> 3) & 7;
        rt = h & 7;
        if (rn == reg) {
            *offset = (i32)(h < 0x7000 ? imm * 4 : h < 0x8000 ? imm : imm * 2);
            return 1;
        }
        return rt == reg ? -1 : 0;
    }
    if ((h & 0xF000) == 0x9000 || (h & 0xF800) == 0x4800) return ((h >> 8) & 7) == reg ? -1 : 0;     /* SP-relative; literal */
    if ((h & 0xF000) == 0x5000) return ((h >> 6) & 7) == reg || ((h >> 3) & 7) == reg || (h & 7) == reg ? -1 : 0;
    return -1;
}

/* The same for an ARM word. */
static int a_tp_step(u32 w, int reg, i32 *offset)
{
    int rn = (int)((w >> 16) & 15), rt = (int)((w >> 12) & 15);
    if ((w >> 28) != 0xEu || (w & 0x0E000000u) != 0x04000000u || rt == 15) return -1;
    if (rn == 15) return rt == reg ? -1 : 0;
    if (!(w & (1u << 24)) || (w & (1u << 21))) return rn == reg || rt == reg ? -1 : 0;      /* post-indexed, written back */
    if (rn == reg) {
        *offset = (w & (1u << 23)) ? (i32)(w & 0xFFF) : -(i32)(w & 0xFFF);
        return 1;
    }
    return rt == reg ? -1 : 0;
}

/* Whether the read at seg + i (Thumb or ARM) is answered at its use: where that is, in *use, and its offset. */
static bool tp_use(const u8 *seg, size_t size, size_t i, bool thumb, int reg, size_t *use, i32 *offset)
{
    size_t j = i + 4, n = 4;
    int k;
    if (thumb) {
        /* An IT up to three instructions before could make the read conditional, and its use another condition's: any
           halfword like an IT's in the 14 bytes before it says no (the second half of an instruction too, to be safe). */
        for (k = 2; k <= 14 && (size_t)k <= i; k += 2) {
            u16 h = mg_rd16(seg + i - k);
            if ((h & 0xFF00) == 0xBF00 && (h & 0xF)) return false;
        }
    }
    for (k = 0; k < TP_USE_LOOK && j + (thumb ? 2 : 4) <= size; k++, j += n) {
        int r = thumb ? t_tp_step(seg, size, j, reg, &n, offset) : a_tp_step(mg_rd32(seg + j), reg, offset);
        if (r < 0) return false;
        if (r > 0) {
            *use = j;
            return true;
        }
    }
    return false;
}

u32 mg_patch_pristine_sites(const mg_lib *lib, const u8 *seg, size_t size, mg_pristine_site *out, u32 cap)
{
    u32 n = 0;
    size_t i;
    int pass, reg;
    for (i = 2; i + 2 <= size; i += 2) {
        if (mg_rd16(seg + i) != 0xDF00 || !t_svc_numbered(seg, i) || !in_code(lib, seg + i, 2) || t_svc_sigreturn(seg, i)) continue;
        if (n < cap) {
            memset(&out[n], 0, sizeof(out[n]));
            out[n].at = (u32)i;
            out[n].thumb = out[n].svc = true;
            out[n].reg = -1;
        }
        n++;
    }
    for (i = (size_t)(MG_ALIGN_UP((mg_addr)seg, 4) - (mg_addr)seg); i + 4 <= size; i += 4) {
        if (mg_rd32(seg + i) != 0xEF000000u || !in_code(lib, seg + i, 4) || a_svc_sigreturn(seg, i)) continue;
        if (n < cap) {
            memset(&out[n], 0, sizeof(out[n]));
            out[n].at = (u32)i;
            out[n].svc = true;
            out[n].reg = -1;
        }
        n++;
    }
    /* The reads whose value goes elsewhere, then those answered at their use. */
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i + 4 <= size; i += 2) {
            const u8 *at = seg + i;
            bool thumb = is_t32_tp_read(at, &reg), at_use;
            size_t use = 0;
            i32 offset = 0;
            if (!thumb && ((i & 3) || !is_a32_tp_read(at, &reg))) continue;
            if (!in_code(lib, at, 4)) continue;
            at_use = tp_use(seg, size, i, thumb, reg, &use, &offset);
            if (at_use == (pass == 1)) {
                if (n < cap) {
                    memset(&out[n], 0, sizeof(out[n]));
                    out[n].at = (u32)i;
                    out[n].thumb = thumb;
                    out[n].reg = (i8)reg;
                    out[n].at_use = at_use;
                    out[n].use = (u32)use;
                    out[n].offset = offset;
                }
                n++;
            }
            i += 2;
        }
    }
    return n;
}

void mg_patch_record_tp_at_use(mg_lib *lib, u8 *site, bool thumb, int reg, mg_addr use, i32 offset)
{
    mg_svc_site *s = (mg_svc_site *)mg_alloc(sizeof(*s));
    s->pc = (mg_addr)site | (thumb ? 1u : 0u);
    s->watched = false;
    s->tp_reg = (i8)reg;
    s->use = use;
    s->use_offset = offset;
    s->next = lib->svc_sites;
    lib->svc_sites = s;
    mg_atomic_add(&g_tp_at_use, 1);
}

/*
 * `stops`: whether a hardware breakpoint stops a thread on this host (mg_breakpoints_stop). Where none does, the sites that
 * would take one -- system calls, reads whose value goes elsewhere -- are patched as in any other library, for at a
 * breakpoint that does not stop them a system call goes to Windows' own dispatcher and a read gives the processor's
 * number; what needs none stays as the file has it: the reads answered at their use, the PLT.
 */
static void watch_segment(mg_lib *lib, u8 *seg, size_t size, bool stops)
{
    u32 svc = 0, tp = 0, at_use = 0, patched = 0, n, k;
    mg_pristine_site *sites;
    bool trap;
    if (g_trap_svc < 0) g_trap_svc = mg_flag("trap-svc") ? 1 : 0;
    trap = g_trap_svc > 0;
    n = mg_patch_pristine_sites(lib, seg, size, NULL, 0);
    sites = (mg_pristine_site *)mg_alloc((n ? n : 1) * sizeof(*sites));
    mg_patch_pristine_sites(lib, seg, size, sites, n);
    /* System calls first, then the reads that need breakpoints; those answered at their use take none. */
    for (k = 0; k < n; k++) {
        const mg_pristine_site *s = &sites[k];
        u8 *at = seg + s->at;
        if (s->at_use) {
            mg_patch_record_tp_at_use(lib, at, s->thumb, s->reg, (mg_addr)(seg + s->use) | (s->thumb ? 1u : 0u), s->offset);
            at_use++;
        } else if (stops && watch_site(lib, at, s->thumb, s->svc ? -1 : s->reg)) {
            if (s->svc) svc++;
            else tp++;
        } else if (s->svc) {
            patch_svc_site(lib, at, s->thumb, trap);
            patched++;
        } else if (patch_tp_read(lib, at, s->thumb, s->reg)) {
            lib->stats.tp_reads++;
            patched++;
        } else {
            lib->stats.tp_reads_failed++;
        }
    }
    free(sites);
    if (!stops) {
        mg_warn("ld: %s sums its own code, but no hardware breakpoint stops a thread here: its %u system calls and thread-pointer "
                "reads that would take one are patched as in any other library (if it sums them, it ends the process), %u "
                "thread-pointer reads are answered at their value's first use, and the rest, its PLT too, is as the file has it",
                lib->name, (unsigned)patched, (unsigned)at_use);
        return;
    }
    mg_info("ld: %s is left as the file has it, as it sums its own code: %u system calls and %u thread-pointer reads stop at "
            "hardware breakpoints (%d of the process's), %u thread-pointer reads are answered at their value's first use",
            lib->name, (unsigned)svc, (unsigned)tp, mg_breakpoint_count(), (unsigned)at_use);
    if (patched)
        mg_warn("ld: %s: %u more patched as in any other library, past the hardware breakpoints the phone has: if it sums them, "
                "it ends the process", lib->name, (unsigned)patched);
    /* Every guest thread, this one first, which is about to run the library's init functions. */
    if (svc || tp) mg_gthreads_arm_breakpoints();
}

#if defined(__QNXNTO__)
/*
 * SWP under a condition. On QNX the processor runs SWP itself (the core's emulation is never reached) and exchanges even
 * when the condition fails (probe/swpprobe.c: swpne after a compare of a register with itself still exchanged). So each
 * conditional one becomes a branch under its condition to the island, where the same SWP stands unconditional, and a
 * branch back: a failed condition skips it, as the architecture says.
 */
/*
 * Whether `at` is inside a function of the library's in ARM state, as its symbols say (an even address, a size). A word of
 * Thumb code or of data can read as a conditional SWP -- libjavacore.so's Thumb code had four such, and rewriting them
 * broke ICU's code under it (a stack check failed in libicuuc.so) -- so only ARM functions' words are taken as SWPs.
 */
static bool in_arm_function(const mg_lib *lib, const u8 *at)
{
    u32 v = (u32)(at - lib->base), i;
    if (!lib->symtab) return false;
    for (i = 1; i < lib->nsyms; i++) {
        const ElfW(Sym) *s = &lib->symtab[i];
        if (s->st_shndx == SHN_UNDEF || ELF_ST_TYPE(s->st_info) != STT_FUNC || (s->st_value & 1) || !s->st_size) continue;
        if (v >= s->st_value && v - s->st_value < s->st_size) return true;
    }
    return false;
}

static void patch_cond_swp(mg_lib *lib, u8 *seg, size_t size)
{
    size_t i;
    u32 done = 0;
    for (i = (size_t)(MG_ALIGN_UP((mg_addr)seg, 4) - (mg_addr)seg); i + 4 <= size; i += 4) {
        u8 *site = seg + i, *tr;
        u32 w = mg_rd32(site);
        i32 off;
        if (!is_cond_swp(w) || !in_code(lib, site, 4) || !in_arm_function(lib, site)) continue;
        tr = mg_island_alloc(lib, (mg_addr)site, 8, (1u << 25) - 16);
        if (!tr) continue;
        mg_wr32(tr, (w & 0x0fffffffu) | 0xE0000000u);
        if (!a32_b(tr + 4, (mg_addr)tr + 4, (mg_addr)site + 4)) continue;
        off = (i32)((mg_addr)tr - ((mg_addr)site + 8));
        mg_wr32(site, (w & 0xF0000000u) | 0x0A000000u | (((u32)off >> 2) & 0x00FFFFFFu));
        done++;
    }
    if (done) mg_info("ld: %s: %u SWP under a condition made a branch under it (QNX runs SWP whatever its condition)", lib->name, (unsigned)done);
}
#endif
/* What the patch of a library depends on beside its bytes (ld/mg_ld_text.c: copies share it only where it is the same). */
u32 mg_patch_env(const mg_lib *lib)
{
    char flag[96];
    if (g_trap_svc < 0) g_trap_svc = mg_flag("trap-svc") ? 1 : 0;
    snprintf(flag, sizeof(flag), "no-plt-rewrite-%s", lib->name);
    return (g_trap_svc > 0 ? 1u : 0u) | (g_far_only ? 2u : 0u) | (mg_flag("no-plt-rewrite") || mg_flag(flag) ? 4u : 0u);
}

/*
 * Whether `lib` is left as the file has it where it can be: one to be (mg_patch_lib_pristine) on a host with hardware
 * breakpoints. Its sites take breakpoints there where one has been seen to stop a thread (mg_breakpoints_stop, tried the
 * first time such a library loads); where none stops -- its system calls went to Windows' dispatcher, which answered them
 * with a status of its own, and DroidGuard's exit_group came back on a Lumia 930 -- those sites are patched, and what
 * needs no breakpoint stays as the file has it (watch_segment). Either way its private copy is patched after relocation
 * (ld/mg_ld_text.c).
 */
bool mg_patch_lib_watched(const mg_lib *lib)
{
    return mg_breakpoints_available() && mg_patch_lib_pristine(lib);
}

/* ------------------------------------------------ code a library's init function unpacks */

/*
 * A library whose init function unpacks its code in place as it loads: a packer's stub, in an executable segment of its
 * own past the library's data, named its DT_INIT -- UPX's layout for a shared library, and that of Ark ReCode's
 * libil2cpp.so (Bangcle's mark in its stub: "__b_a_n_g_c_l_e__check1234567_"). Until the stub has run, the library's
 * other code is the packer's bytes: in libil2cpp.so 1.4 MB compressed at +0xc1a730, which the stub copies out and inflates
 * there into 5 MB of code, and 46 MB past that XORed with a key, all between an mprotect of 63 MB read-write-execute and
 * one back to read-execute. Walked as code when the library loaded, those bytes held two "system calls" (a Thumb svc 0
 * with r7 set before it, at +0xcee960 and +0x37c1bfc), which were made traps: the first in the compressed bytes the stub
 * copies before it asks for anything, the second in what it XORs, and what the unpacking gave was garbled at both (0.1.0.844;
 * Android's linker writes nothing into a library's code). So such a library's other executable segments are not walked as
 * it loads: their pages are marked packed (mg_lib's packed) and walked, as code an app writes into memory of its own is
 * (mg_patch_code_written: its system calls with a stub's shape made traps), once the app has made them executable again
 * (mg_patch_unpacked, from mprotect). The stub's own segment is walked as any library's. Its thread-pointer reads and PLT
 * are not looked for in what it unpacks: libil2cpp.so's code (Unity's IL2CPP, built for API 24) reads its thread-local
 * data through emutls and calls through its PLT as ARM code, which the phones keep running ("ARM mode" in
 * docs/ARCHITECTURE.md).
 *
 * `phdr` the library's program headers, `init` its DT_INIT (0 for none): whether its executable PT_LOAD at `vaddr` is such
 * a packer's bytes. The tests' mg_patch_set_packed_test makes every executable segment of the library it names so.
 */
static char g_packed_test[64];
void mg_patch_set_packed_test(const char *name) { mg_strlcpy(g_packed_test, name ? name : "", sizeof(g_packed_test)); }

bool mg_patch_packed_by_init(const ElfW(Phdr) *phdr, int phnum, mg_addr init, mg_addr vaddr)
{
    int i, stub = -1;
    bool data_before = false;
    if (!init) return false;
    for (i = 0; i < phnum; i++)
        if (phdr[i].p_type == PT_LOAD && (phdr[i].p_flags & PF_X) && init >= phdr[i].p_vaddr && init - phdr[i].p_vaddr < phdr[i].p_memsz) stub = i;
    if (stub < 0 || phdr[stub].p_vaddr <= vaddr) return false;
    for (i = 0; i < phnum; i++)
        if (phdr[i].p_type == PT_LOAD && (phdr[i].p_flags & PF_W) && phdr[i].p_vaddr < phdr[stub].p_vaddr) data_before = true;
    if (!data_before) return false;
    for (i = 0; i < phnum; i++)
        if (i != stub && phdr[i].p_type == PT_LOAD && (phdr[i].p_flags & PF_X) && phdr[i].p_vaddr == vaddr) return true;
    return false;
}

static size_t packed_index(const mg_lib *lib, const u8 *p) { return (size_t)(p - lib->base) / MG_PAGE; }
static bool packed_at(const mg_lib *lib, const u8 *p)
{
    size_t i = packed_index(lib, p);
    return lib->packed && (lib->packed[i >> 3] >> (i & 7)) & 1;
}

/* The pages of [seg, seg + size) marked packed, and said once for the library: false where they could not be (then walked as before). */
static bool mark_packed(mg_lib *lib, u8 *seg, size_t size)
{
    u8 *page;
    u32 before = lib->stats.packed_pages;
    if (!lib->packed && !(lib->packed = (u8 *)calloc((size_t)(lib->vmax / MG_PAGE) / 8 + 1, 1))) return false;
    for (page = (u8 *)MG_ALIGN_DOWN((mg_addr)seg, (mg_addr)MG_PAGE); page < seg + size; page += MG_PAGE) {
        size_t i = packed_index(lib, page);
        if (packed_at(lib, page)) continue;
        lib->packed[i >> 3] |= (u8)(1u << (i & 7));
        lib->stats.packed_pages++;
    }
    mg_info("ld: %s: its init function (+0x%x) is a packer's, in a segment of its own past its data: the %u KB of code at +0x%x are its "
            "bytes until it has unpacked them, walked once it makes them executable again", lib->name, (unsigned)lib->init_fn,
            (unsigned)((lib->stats.packed_pages - before) * (MG_PAGE / 1024)), (unsigned)(seg - lib->base));
    return true;
}

void mg_patch_unpacked(mg_lib *lib, u8 *p, size_t size)
{
    u8 *page, *run = NULL, *lo = lib->base, *hi = lib->base + lib->vmax, *end = p + size;
    u32 pages = 0, svc = 0;
    static volatile i32 said;
    if (!lib->packed || !size) return;
    if (p < lo) p = lo;
    if (end > hi) end = hi;
    for (page = (u8 *)MG_ALIGN_DOWN((mg_addr)p, (mg_addr)MG_PAGE);; page += MG_PAGE) {
        bool packed = page < end && packed_at(lib, page);
        if (packed) {
            size_t i = packed_index(lib, page);
            lib->packed[i >> 3] &= (u8)~(1u << (i & 7));
            if (!run) run = page;
            pages++;
            continue;
        }
        if (run) svc += mg_patch_code_written(run, (size_t)(page - run));
        run = NULL;
        if (page >= end) break;
    }
    lib->stats.unpacked_pages += pages;
    if (pages && (mg_atomic_add(&said, 1) <= 6 || lib->stats.unpacked_pages == lib->stats.packed_pages))
        mg_info("ld: %s: %u KB of the code its init function unpacked made executable, walked now: %u system calls by svc made traps "
                "(%u of its %u packed pages so far)", lib->name, (unsigned)(pages * (MG_PAGE / 1024)), (unsigned)svc,
                (unsigned)lib->stats.unpacked_pages, (unsigned)lib->stats.packed_pages);
}

#ifdef MG_WP81
#include "mg_wp81_barrier.h"
#include "mg_wp81_div.h"
#include "mg_wp81_translate.h"

static void phone_translate(mg_lib *lib, u8 *seg, size_t size)
{
    u8 code[WP_LEAF_MAX * 6];
    size_t start=(size_t)(seg-lib->base), total=0;
    unsigned count=0;
    if (!lib->symtab) return;
    for (u32 i=1; i<lib->nsyms && total<8192; i++) {
        const ElfW(Sym) *s=&lib->symtab[i];
        if (!s->st_shndx || ELF_ST_TYPE(s->st_info)!=STT_FUNC || (s->st_value&3) ||
            s->st_value<start || s->st_value-start>=size || s->st_size>size-(s->st_value-start)) continue;
        u8 *at=seg+(s->st_value-start);
        size_t len=wp_translate(at,s->st_size,code);
        if (!len) continue;
        u8 *tr=mg_island_alloc(lib,(mg_addr)at,8+len,(1u<<25)-32);
        if (!tr) break;
        mg_wr32(tr,0xe51ff004);
        mg_wr32(tr+4,(u32)(mg_addr)(tr+8)|1u);
        mg_patch_abs(lib,tr+4); /* Rebase the Thumb address in shared text clones. */
        memcpy(tr+8,code,len);
        if (a32_b(at,(mg_addr)at,(mg_addr)tr)) count++;
        total+=8+len;
    }
    if (count) mg_info("ld: %s: translated %u ARM leaf functions to Thumb-2",lib->name,count);
}

/* WebView 128 embeds compiler-rt's ARM __udivmoddi4. The long division
   loop at +0xd9da80 can lose ARM state across a phone interrupt. Its
   fifth argument is optional, unlike our Thumb EABI helper's. */
extern u64 mg_aeabi_uldivmod(u64, u64, u64 *);
static u64 phone_udivmod(u64 n, u64 d, u64 *out)
{
    u64 rem;
    u64 q = mg_aeabi_uldivmod(n, d, &rem);
    if (out) memcpy(out, &rem, sizeof(rem));
    return q;
}

/* WebView 128 embeds compiler-rt's ARM __emutls_get_address. Keep
   per-thread objects on the host, indexed by their control address.
   No guest code runs at thread teardown. */
typedef struct phone_control { u32 size, alignment, index; const void *initial; } phone_control;
typedef struct phone_var {
    struct phone_var *next;
    const phone_control *key;
    void *value;
} phone_var;
typedef struct phone_vars { phone_var *bucket[32]; } phone_vars;
static MG_THREAD_LOCAL phone_vars *phone_local;
static u32 phone_end_key;
static bool phone_end_ready;

static void phone_vars_free(void *data)
{
    phone_vars *t = (phone_vars *)data;
    for (unsigned i = 0; i < 32; ++i) {
        phone_var *p = t->bucket[i];
        while (p) { phone_var *next = p->next; free(p); p = next; }
    }
    free(t);
    phone_local = NULL;
}

static void *phone_tls_address(const phone_control *c)
{
    if (!phone_local) {
        phone_local = (phone_vars *)mg_alloc(sizeof(phone_vars));
        memset(phone_local, 0, sizeof(phone_vars));
        mg_tls_set_ending(phone_end_key, phone_local);
    }
    phone_var **head = &phone_local->bucket[((mg_addr)c >> 4) & 31];
    for (phone_var *p = *head; p; p = p->next)
        if (p->key == c) return p->value;
    size_t align = c->alignment < 4 ? 4 : c->alignment;
    if ((align & (align - 1)) || c->size > SIZE_MAX - align - sizeof(phone_var))
        mg_fatal("invalid thread-local layout");
    phone_var *p = (phone_var *)mg_alloc(sizeof(*p) + align + c->size);
    p->key = c;
    p->value = (void *)MG_ALIGN_UP((mg_addr)(p + 1), align);
    if (c->initial) memcpy(p->value, c->initial, c->size);
    else memset(p->value, 0, c->size);
    p->next = *head;
    *head = p;
    return p->value;
}

static void phone_runtime(mg_lib *lib, u8 *seg, size_t size)
{
    /* Only the packaged builds with these exact entry and fault bytes.
       The first RX load in libcrypto starts at virtual address 0x6000. */
    if (size == 0xaef74 && seg == lib->base + 0x6000 && !strcmp(lib->name, "libcrypto.so") &&
        mg_rd32(seg + 0x8e000) == 0xf4248a2d && mg_rd32(seg + 0x8e004) == 0xe28370f0 &&
        mg_rd32(seg + 0x8eef0) == 0xe2832090 && mg_rd32(seg + 0x8eef4) == 0xf2d985f8) {
        /* BoringSSL has a portable Thumb path for each X25519 operation.
           Select it at both CPU dispatch sites even if the PLT resolves a
           different feature probe. Keep the original zero-test and both
           operations' return/error handling. No change to TLS policy. */
        if (mg_rd32(seg + 0x854d4) == 0xee3af798 && mg_rd16(seg + 0x854d8) == 0xb180 &&
            mg_rd32(seg + 0x85692) == 0xed5cf798 && mg_rd16(seg + 0x85696) == 0xb130) {
            mg_wr32(seg + 0x854d4, 0xbf002000); /* movs r0,#0; nop */
            mg_wr32(seg + 0x85692, 0xbf002000);
            mg_info("ld: WP8.1: libcrypto using portable X25519");
        }
        if (mg_rd32(seg + 0x2feec) == 0x44784803 && mg_rd32(seg + 0x2fef0) == 0x68006800)
            mg_wr32(seg + 0x2feec, 0x47702000); /* runtime NEON probe: false */
    }
    if (size == 0x4382e90 && seg == lib->base && !strcmp(lib->name, "libwebviewchromium.so") &&
        mg_rd32(seg + 0xd9d1c4) == 0xe92d4bf0 && mg_rd32(seg + 0xd9d1c8) == 0xe5906008 &&
        mg_rd32(seg + 0xd9d2ec) == 0xe2466001 && mg_rd32(seg + 0xd9d2f0) == 0xe2857008) {
        static mg_lock lock = MG_LOCK_INIT;
        mg_lock_acquire(&lock);
        if (!phone_end_ready) {
            phone_end_key = mg_tls_alloc_ending(phone_vars_free);
            phone_end_ready = true;
        }
        mg_lock_release(&lock);
        mg_wr32(seg + 0xd9d1c4, 0xe51ff004);
        mg_wr32(seg + 0xd9d1c8, (u32)(mg_addr)phone_tls_address | 1u);
    }
}

extern i64 mg_aeabi_ldivmod(i64, i64, i64 *);
static i64 phone_sdivmod(i64 n, i64 d, i64 *out)
{
    i64 rem;
    i64 q = mg_aeabi_ldivmod(n, d, &rem);
    if (out) memcpy(out, &rem, sizeof(rem));
    return q;
}

/* The two-argument helpers have no stack argument. Do not let a caller's
   stack word become a spurious remainder pointer. */
static u64 phone_udiv(u64 n, u64 d) { return phone_udivmod(n,d,NULL); }
static i64 phone_sdiv(i64 n, i64 d) { return phone_sdivmod(n,d,NULL); }

static void phone_div_abs(void *ctx, u8 *literal)
{
    mg_patch_abs((mg_lib *)ctx,literal);
}

static void phone_division(mg_lib *lib, u8 *seg, size_t size)
{
    const u32 target[WP_DIV_COUNT] = {
        (u32)(mg_addr)phone_udiv | 1u, (u32)(mg_addr)phone_sdiv | 1u,
        (u32)(mg_addr)phone_udivmod | 1u, (u32)(mg_addr)phone_sdivmod | 1u,
        (u32)(mg_addr)mg_bionic_find("__aeabi_uldivmod"),
        (u32)(mg_addr)mg_bionic_find("__aeabi_uidiv"),
        (u32)(mg_addr)mg_bionic_find("__aeabi_uidivmod")
    };
    unsigned mask=wp_div_patch(seg,size,target,(u32)(mg_addr)seg,phone_div_abs,lib);
    if (mask) mg_info("ld: %s: Thumb division helpers (mask %x)",lib->name,mask);
}

/* Use Megler's Thumb EABI stubs for callers which expect a remainder
   in r2:r3. Direct calls to the C helpers use an output pointer instead. */
static void phone_div_entry(u8 *p, const char *name)
{
    static const u32 entry[] = {0xe92d4040, 0xe24dd010, 0xe28d6008, 0xe58d6000, 0xeb000003,
                                0xe59d2008, 0xe59d300c, 0xe28dd010, 0xe8bd8040};
    if (memcmp(p, entry, sizeof(entry))) return;
    mg_addr target = (mg_addr)mg_bionic_find(name);
    if (!(target & 1)) return;
    mg_wr32(p, 0xe51ff004);
    mg_wr32(p+4, (u32)target);
}

static void phone_webview_div(mg_lib *lib, u8 *seg, size_t size)
{
    static const u32 prologue[] = {0xe92d4ff0, 0xe24dd004, 0xe59da028, 0xe1a06000, 0xe3510000};
    static const u32 loop[] = {0xe1a07088, 0xe1a00089, 0xe1877fab, 0xe1800fa8, 0xe0578002};
    if (seg != lib->base || size != 0x4382e90 || strcmp(lib->name, "libwebviewchromium.so") ||
        memcmp(seg + 0xd9d8f0, prologue, sizeof(prologue)) ||
        memcmp(seg + 0xd9da80, loop, sizeof(loop)) || mg_rd32(seg + 0xd9dac8) != 0x1affffec) return;
    phone_div_entry(seg + 0xd9d8cc, "__aeabi_uldivmod");
    /* Signed compiler-rt helper, including the instruction at the reported PC. */
    if (mg_rd32(seg+0xdc6324) == 0xe92d4830 && mg_rd32(seg+0xdc6328) == 0xe24dd010 &&
        mg_rd32(seg+0xdc6340) == 0xe0222fc3 && mg_rd32(seg+0xdc635c) == 0xebff5d63 &&
        mg_rd32(seg+0xdc639c) == 0xe8bd8830) {
        phone_div_entry(seg + 0xdc6300, "__aeabi_ldivmod");
        mg_wr32(seg+0xdc6324, 0xe51ff004);
        mg_wr32(seg+0xdc6328, (u32)(mg_addr)phone_sdivmod | 1u);
        mg_info("ld: WP8.1: WebView signed and unsigned division in Thumb mode");
    }
    /* ldr pc,[pc,#-4]. Process-wide host address, never image-relative. */
    mg_wr32(seg + 0xd9d8f0, 0xe51ff004);
    mg_wr32(seg + 0xd9d8f4, (u32)(mg_addr)phone_udivmod | 1u);
}
#endif

void mg_patch_segment(mg_lib *lib, u8 *seg, size_t size)
{
    if (mg_patch_lib_watched(lib)) {
        watch_segment(lib, seg, size, mg_breakpoints_stop());
        return;
    }
    if ((mg_patch_packed_by_init(lib->phdr, lib->phnum, lib->init_fn, (mg_addr)(seg - lib->base)) ||
         (g_packed_test[0] && !strcmp(lib->name, g_packed_test))) &&
        mark_packed(lib, seg, size))
        return;
#ifdef MG_WP81
    if (mg_wp81_barrier(seg, size))
        mg_info("ld: %s using native ARMv7 memory barrier",lib->name);
    phone_division(lib, seg, size);
    phone_webview_div(lib, seg, size);
    phone_runtime(lib, seg, size);
#endif
    patch_plt(lib, seg, size);
    patch_tp_reads(lib, seg, size);
    patch_svc(lib, seg, size);
#ifdef MG_WP81
    phone_translate(lib, seg, size);
#endif
#if defined(__QNXNTO__)
    patch_cond_swp(lib, seg, size);
#endif
}

/* ------------------------------------------------------ unresolved imports */

static u32 unresolved_called(const char *name)
{
    mg_note_once("guest code called %s, which nothing provides", name);
    return 0;
}

mg_addr mg_patch_unresolved_stub(mg_lib *lib, const char *name)
{
#if MG_HOST_ARM32
    u8 *st = mg_island_alloc(lib, 0, 16, 0);
    if (!st) return 0;
    mg_wr16(st + 0, 0xF8DF);           /* ldr.w r0, [pc, #4] */
    mg_wr16(st + 2, 0x0004);
    mg_wr16(st + 4, 0xF8DF);           /* ldr.w pc, [pc, #4] */
    mg_wr16(st + 6, 0xF004);
    mg_wr32(st + 8, (u32)(mg_addr)name);
    mg_wr32(st + 12, (u32)(mg_addr)mg_host_entry((void *)unresolved_called));
    return (mg_addr)st | 1u;
#else
    (void)lib; (void)name; (void)unresolved_called;
    return 0;
#endif
}

#endif /* MG_ARCH_ARM32 */
