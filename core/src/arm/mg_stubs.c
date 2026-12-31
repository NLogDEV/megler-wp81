/* The assembly stubs (mg_stubs.S), copied into executable memory and wired to the C functions they call. */
#include "mg_stubs.h"

#include "../bionic/mg_bionic.h"
#include "../host/mg_host.h"
#include "mg_stubs_blob.h"

u64 mg_aeabi_uldivmod(u64 n, u64 d, u64 *rem);
i64 mg_aeabi_ldivmod(i64 n, i64 d, i64 *rem);

static u8 *g_code;
static bool g_svc_ready;

#define THUMB(off) ((void *)((mg_addr)(g_code + (off)) | 1u))

#if MG_HOST_ARM32
/*
 * The way out of a library's ARM svc (mg_stub_svc_entry), before the stubs are made executable: its C function, whether
 * the thread's stack is the one its TEB says (Windows), and the guest's thread pointer read as the host keeps it -- the
 * opc2 of the thread register its place is reached from and its offset there (mg_guest_tp_where) -- written into the
 * entry's mrc and ldr.w. False where the thread pointer has no such place: a library's svc then stays a trap.
 */
static bool svc_entry_write(void)
{
    u8 *at = g_code + MG_STUB_SVC_TP_OFFSET;
    u32 opc2 = 0, offset = 0, chain[3];
    mg_addr start = 0;
    int count = 0, i;
    mg_wr32(g_code + MG_SLOT_SVC_CALL_OFFSET, (u32)(mg_addr)mg_arm_svc_call);
    mg_wr32(g_code + MG_SLOT_SVC_TEB_OFFSET, MG_HOST_WINDOWS ? 1u : 0u);
    /* mrc p15, 0, r1, c13, c0, 2 ; ldr.w r1, [r1, #0] ; nop.w x3, as assembled. */
    if (mg_rd16(at) != 0xEE1D || mg_rd16(at + 2) != 0x1F50 || mg_rd16(at + 4) != 0xF8D1 || mg_rd16(at + 6) != 0x1000) return false;
    for (i = 0; i < 3; i++)
        if (mg_rd16(at + 8 + 4 * i) != 0xF3AF || mg_rd16(at + 10 + 4 * i) != 0x8000) return false;
    if (mg_guest_tp_chain(&start, chain, &count) && count == 2) {
        /* movw r1, #lo ; movt r1, #hi ; ldr.w r1, [r1] ; ldr.w r1, [r1, #chain[0]] ; ldr.w r1, [r1, #chain[1]] (20 bytes) */
        u32 lo = (u32)start & 0xFFFF, hi = (u32)start >> 16;
        mg_wr16(at + 0, (u16)(0xF240 | ((lo >> 1) & 0x400) | (lo >> 12)));
        mg_wr16(at + 2, (u16)(((lo << 4) & 0x7000) | (1u << 8) | (lo & 0xFF)));
        mg_wr16(at + 4, (u16)(0xF2C0 | ((hi >> 1) & 0x400) | (hi >> 12)));
        mg_wr16(at + 6, (u16)(((hi << 4) & 0x7000) | (1u << 8) | (hi & 0xFF)));
        mg_wr16(at + 8, 0xF8D1);
        mg_wr16(at + 10, 0x1000);
        mg_wr16(at + 12, 0xF8D1);
        mg_wr16(at + 14, (u16)(0x1000 | chain[0]));
        mg_wr16(at + 16, 0xF8D1);
        mg_wr16(at + 18, (u16)(0x1000 | chain[1]));
        return true;
    }
    if (!mg_guest_tp_where(&opc2, &offset) || (opc2 != 2 && opc2 != 3) || offset > 4095) return false;
    mg_wr16(at + 2, (u16)(0x1F10 | (opc2 << 5)));
    if (MG_GUEST_TP_MASKED) {
        /* bic.w r1, r1, #3 where the ldr.w was, the ldr.w in the first nop.w's place (the register's low bits are not
           the address, mg_host.h) */
        mg_wr16(at + 4, 0xF021);
        mg_wr16(at + 6, 0x0103);
        mg_wr16(at + 8, 0xF8D1);
        mg_wr16(at + 10, (u16)(0x1000 | offset));
    } else
        mg_wr16(at + 6, (u16)(0x1000 | offset));
    return true;
}

/*
 * And on Windows, once the stubs run: the TEB's words of the stack where the entry reads them (NtTib.StackBase at 4,
 * DeallocationStack at 0xE0C), checked against what Windows says of this thread's stack before they are trusted.
 */
static bool svc_entry_teb_checked(void)
{
#if MG_HOST_WINDOWS
    void *lo = NULL, *hi = NULL;
    u32 teb = ((u32(*)(void))THUMB(MG_STUB_READ_TPIDRURW_OFFSET))();
    mg_thread_stack_bounds(&lo, &hi);
    if (!teb || !hi || mg_rd32((const void *)(mg_addr)(teb + 4)) != (u32)(mg_addr)hi || mg_rd32((const void *)(mg_addr)(teb + 0xE0C)) != (u32)(mg_addr)lo) {
        mg_warn("stubs: the TEB does not say the thread's stack where the system calls' way out reads it: a library's svc stays a trap");
        return false;
    }
#endif
    return true;
}
#endif

#ifdef MG_WP81
#include "../ld/mg_ld.h"
#include "mg_wp81_cache.h"
#include "mg_wp81_context.h"

/* Reserve address space, commit only on demand. No waiting on another
   faulting thread. Publish a page only after RX protection and flush. */
static u8 *retry_pages;
/* A sparse index bounds probing even when the committed page budget
   has been spent. Only touched pages consume physical memory. */
#define RETRY_LIMIT 2048
static volatile i32 retry_pc[4096], retry_used;
_Static_assert(sizeof(wp_retry_page)<=MG_PAGE && MG_PAGE%WP_SPAN==0,"retry page layout");

/* Six unused pairs of pages in the original 64 KiB allocation. Each
   immutable Thumb slot reads two aligned PC values from a separate RW
   page. One CAS publishes the pair, including for concurrent callers. */
#define RETURN_CODE 57344
#define ROOT_FIRST (2*MG_PAGE)
#define ROOT_SLOTS ((RETURN_CODE-ROOT_FIRST)/32)
_Static_assert(MG_PAGE==4096 && sizeof(mg_stubs_blob)<=ROOT_FIRST,"root stub layout");

/* Prebuild two banks of immutable Thumb code, 64 KiB each including
   destinations. They are independent of the general translation cache.
   A published destination never changes, even if V8 recycles the PC. */
#define BANK_BYTES (16*MG_PAGE)
static u8 *branch_bank, *frame_bank;

static u8 *make_bank(bool frames)
{
    u8 *bank = (u8 *)mg_mem_alloc(BANK_BYTES);
    if (!bank) return NULL;
    for (size_t i=0; i<BANK_BYTES; i+=2*MG_PAGE) {
        u8 *code=bank+i;
        memset(code+MG_PAGE,0,MG_PAGE);
        for (size_t j=0; j<MG_PAGE; j+=frames?16:4) {
            if (frames) wp_frame_stub(code+j);
            else mg_wr32(code+j,0xfffcf8df);
        }
        if (!mg_mem_protect(code,MG_PAGE,MG_PROT_RX)) {
            mg_mem_release(bank,BANK_BYTES);
            return NULL;
        }
        mg_icache_flush(code,MG_PAGE);
    }
    return bank;
}

static mg_addr bank_slot(u8 *bank,u32 pc,bool frame)
{
    if (!bank || !pc) return 0;
    u32 stride=frame?16:4, slots=BANK_BYTES/(2*stride);
    u32 hash=((pc>>2)*2654435761u)>>(frame?21:19);
    for (u32 probe=0; probe<32; probe++) {
        size_t offset=((hash+probe)&(slots-1))*stride;
        u8 *code=bank+offset+(offset/MG_PAGE)*MG_PAGE;
        volatile i32 *target=(volatile i32 *)(code+MG_PAGE+(frame?8:0));
        u32 old=(u32)mg_atomic_cas(target,0,(i32)pc);
        if (!old || old==pc) return (mg_addr)code|1u;
    }
    return 0;
}

static mg_addr root_slot(u64 destinations)
{
    u32 hash=(u32)(destinations^(destinations>>32))*2654435761u;
    hash^=(u32)destinations>>2;
    for (u32 probe=0;probe<ROOT_SLOTS;probe++) {
        size_t offset=16*((hash+probe)%ROOT_SLOTS);
        u8 *stub=g_code+ROOT_FIRST+offset+(offset/MG_PAGE)*MG_PAGE;
        u64 old=(u64)mg_atomic_cas64((volatile i64 *)(stub+MG_PAGE+8),0,(i64)destinations);
        if (!old || old==destinations) return (mg_addr)stub|1u;
    }
    return 0;
}

/* Never recycle a published shared page: another CPU may be executing it.
   Overflow pages are reached only on exception return on their owning
   thread. Each slot leaves for guest code, without a return address into
   the slot. Only a fresh fault at a guest A32 PC may replace it. */
#define PRIVATE_SPANS 8
#define PRIVATE_BYTES ((PRIVATE_SPANS+2)*MG_PAGE)
typedef struct wp_private_cache {
    u8 *pages;
    u32 base[PRIVATE_SPANS];
    unsigned victim;
    bool busy, return_ready;
} wp_private_cache;
static MG_THREAD_LOCAL wp_private_cache local_retry;

void mg_wp81_retry_release(void)
{
    wp_private_cache *cache=&local_retry;
    if (cache->pages) mg_mem_release(cache->pages,PRIVATE_BYTES);
    memset(cache,0,sizeof(*cache));
}

static bool private_begin(wp_private_cache *cache)
{
    if (cache->busy) return false;
    cache->busy=true;
    if (!cache->pages) cache->pages=(u8 *)mg_mem_reserve(PRIVATE_BYTES);
    if (cache->pages) return true;
    cache->busy=false;
    return false;
}

static mg_addr private_retry(const u8 *src,u32 pos,u32 base,size_t before,size_t left,const char **error)
{
    wp_private_cache *cache=&local_retry;
    const u8 *slot=NULL;
    *error="no private retry space";
    if (!private_begin(cache)) return 0;
    unsigned i=cache->victim;
    for (unsigned j=0;j<PRIVATE_SPANS;j++) {
        if (cache->base[j]!=base) continue;
        i=j;
        const wp_retry_page *hit=(const wp_retry_page *)(cache->pages+i*MG_PAGE);
        slot=wp_cached_slot(hit,src,pos,before,left);
        if (slot) goto done;
        /* A context-only operation needs no repeated code generation. */
        if (!hit->valid[pos/4] && !wp_float_literal(mg_rd32(src)) &&
            mg_rd32(src)==mg_rd32(hit->source+pos)) {
            *error="unsupported instruction";
            goto done;
        }
        break; /* Rebuild a changed JIT span in place. */
    }
    wp_retry_page *page=(wp_retry_page *)(cache->pages+i*MG_PAGE);
    if (!cache->base[i] && !mg_mem_commit(page,MG_PAGE,MG_PROT_RW)) {
        /* Near the process limit, keep going with the pages we have. */
        *error="retry commit failed";
        unsigned j=0;
        while (j<PRIVATE_SPANS && !cache->base[j]) j++;
        if (j==PRIVATE_SPANS) goto done;
        i=j;
        page=(wp_retry_page *)(cache->pages+i*MG_PAGE);
    }
    if (cache->base[i]) {
        *error="retry page not writable";
        if (!mg_mem_protect(page,MG_PAGE,MG_PROT_RW)) goto done;
        cache->base[i]=0;
    }
    wp_fill_page(page,src-pos,base,before-pos,left+pos);
    if (!mg_mem_protect(page,MG_PAGE,MG_PROT_RX)) {
        *error="retry page not executable";
        mg_mem_decommit(page,MG_PAGE);
        goto done;
    }
    mg_icache_flush(page,sizeof(page->code));
    cache->base[i]=base;
    if (i==cache->victim) cache->victim=(i+1)%PRIVATE_SPANS;
    slot=wp_cached_slot(page,src,pos,before,left);
    if (!slot) *error=page->valid[pos/4]?"guest code changed":"unsupported instruction";
done:
    cache->busy=false;
    return slot?((mg_addr)slot|1u):0;
}

/* A guest VLDR can be the first touch of a demand-loaded ELF page.
   Let the loader materialize it and recheck the actual page access. */
static bool literal_page_readable(mg_addr page)
{
    bool committed;
    int prot;
    const void *p=(const void *)page;
    if (!mg_mem_page_state(p,&committed,&prot) || !committed || prot==MG_PROT_NONE) {
        if (!mg_ld_text_fault(page,false,false) ||
            !mg_mem_page_state(p,&committed,&prot) || !committed) return false;
    }
    return prot==MG_PROT_R || prot==MG_PROT_RX;
}

mg_addr mg_wp81_translate_fault(mg_addr pc,mg_addr *regs,u32 *flags,const char **error)
{
    bool committed;
    int prot;
    const u8 *src=(const u8 *)pc;
    size_t left=MG_PAGE-(pc&(MG_PAGE-1));
    *error="invalid or non-executable page";
    if (pc<MG_PAGE || (pc&3) || !mg_mem_page_state(src,&committed,&prot) ||
        !committed || (prot!=MG_PROT_RX && prot!=MG_PROT_RWX)) return 0;
    u32 w=mg_rd32(src);
    u32 next=wp_context_div(w,src,left,(u32)pc,regs,flags);
    if (next) return next;
    if ((w&0x0f000000)==0x0a000000 && flags) {
        mg_addr slot=bank_slot(branch_bank,wp_branch_target(w,(u32)pc,*flags),false);
        if (slot) return slot;
    }
    if (wp_frame_entry(src,left)) {
        mg_addr slot=bank_slot(frame_bank,(u32)pc+8,true);
        if (slot) return slot;
    }
    u32 address;
    u64 destinations;
    if (g_code && regs && (w&0xfffff000u)==0xe51ac000 &&
        wp_root_test(src,left,(u32)pc,(u32)regs[10],&address,&destinations)) {
        mg_addr slot=root_slot(destinations);
        if (slot) {
            regs[12]=address; /* The load overwrites ip. Do not read guest data in the handler. */
            return slot;
        }
    }
    if (left>=8 && w==0xe51ff004 && (mg_rd32(src+4)&1)) return mg_rd32(src+4);
    /* WebP and WebView literal pools can fall on either adjacent page.
       Only extend the readable window for the faulting load. Speculative
       decoding of other slots stays inside those same verified bounds. */
    size_t before=MG_PAGE-left;
    bool literal=wp_float_literal(w);
    if (literal && !wp_literal_fits(w,before,left)) {
        bool back=wp_literal_offset(w)<0;
        mg_addr page=pc-before;
        bool in_range=back ? page>=MG_PAGE : pc<=(mg_addr)-1-left;
        mg_addr adjacent=back ? page-MG_PAGE : page+MG_PAGE;
        if (!in_range || !literal_page_readable(adjacent)) {
            *error="unreadable literal";
            return 0;
        }
        if (back) before+=MG_PAGE;
        else left+=MG_PAGE;
    }
    u32 pos=pc&(WP_SPAN-1), base=(u32)pc-pos;
    size_t start=((base>>8)*2654435761u)>>20;
    if (retry_pages && base) for (size_t probe=0; probe<64; probe++) {
        size_t i=(start+probe)%MG_COUNT(retry_pc);
        wp_retry_page *page=(wp_retry_page *)(retry_pages+i*MG_PAGE);
        i32 old=mg_atomic_cas(retry_pc+i,0,0);
        if (!old) {
            if (retry_used>=RETRY_LIMIT) break;
            old=mg_atomic_cas(retry_pc+i,0,-1);
        }
        if ((u32)old==base) {
            const u8 *slot=wp_cached_slot(page,src,pos,before,left);
            if (slot) return (mg_addr)slot|1u;
            /* Do not spend another shared page every time a JIT patches code. */
            if (!page->valid[pos/4] && !literal && w==mg_rd32(page->source+pos)) {
                *error="unsupported instruction";
                return wp_context_alu(w,(u32)pc,regs,flags);
            }
            break;
        }
        if (old) continue;
        if (mg_atomic_add(&retry_used,1)>RETRY_LIMIT || !mg_mem_commit(page,MG_PAGE,MG_PROT_RW)) {
            mg_atomic_add(&retry_used,-1);
            mg_atomic_xchg(retry_pc+i,0);
            break;
        }
        wp_fill_page(page,src-pos,base,before-pos,left+pos);
        if (!mg_mem_protect(page,MG_PAGE,MG_PROT_RX)) {
            mg_mem_decommit(page,MG_PAGE);
            mg_atomic_add(&retry_used,-1);
            mg_atomic_xchg(retry_pc+i,0);
            break;
        }
        mg_icache_flush(page,sizeof(page->code));
        mg_atomic_xchg(retry_pc+i,(i32)base);
        const u8 *slot=wp_cached_slot(page,src,pos,before,left);
        if (slot) return (mg_addr)slot|1u;
        if (!page->valid[pos/4]) {
            *error="unsupported instruction";
            return wp_context_alu(w,(u32)pc,regs,flags);
        }
        break;
    }
    mg_addr retry=private_retry(src,pos,base,before,left,error);
    if (retry) return retry;
    return wp_context_alu(w,(u32)pc,regs,flags);
}

/* WP resumes exceptions in Thumb. Each immutable Thumb LDR.W pc,[pc,#4092]
 * reads its own aligned destination on the following non-executable page.
 * Claim slots once so concurrent and nested returns cannot race. */
mg_addr mg_wp81_resume_arm(mg_addr pc)
{
    if (!g_code || !pc || (pc & 3)) return pc;
    mg_addr slot=bank_slot(branch_bank,(u32)pc,false);
    if (slot) return slot;
    u32 start=(pc>>2)^(pc>>12);
    for (u32 i=0; i<1024; i++) {
        u8 *stub=g_code+RETURN_CODE+4*((start+i)&1023);
        u32 old=(u32)mg_atomic_cas((volatile i32 *)(stub+4096),0,(i32)pc);
        if (!old || old==pc) return (mg_addr)stub|1u;
    }
    /* Both shared banks are full. Only the destination word changes
       between returns, and only the current thread can use this pair. */
    wp_private_cache *cache=&local_retry;
    if (!private_begin(cache)) return pc;
    u8 *code=cache->pages+PRIVATE_SPANS*MG_PAGE;
    if (!cache->return_ready && mg_mem_commit(code,2*MG_PAGE,MG_PROT_RW)) {
        mg_wr32(code,0xfffcf8df);
        if (mg_mem_protect(code,MG_PAGE,MG_PROT_RX)) {
            mg_icache_flush(code,4);
            cache->return_ready=true;
        } else {
            mg_mem_decommit(code,2*MG_PAGE);
        }
    }
    if (cache->return_ready) {
        mg_atomic_xchg((volatile i32 *)(code+MG_PAGE),(i32)pc);
        pc=(mg_addr)code|1u;
    }
    cache->busy=false;
    return pc;
}
#endif

bool mg_stubs_init(void)
{
#if MG_HOST_ARM32
    static const mg_sym empty[] = { MG_END };
    mg_sym table[8];
    int n = 0;
    bool svc;
    if (g_code) return true;
    g_code = (u8 *)mg_mem_alloc(65536);
    if (!g_code) return false;
    memcpy(g_code, mg_stubs_blob, sizeof(mg_stubs_blob));
    mg_wr32(g_code + MG_SLOT_ULDIVMOD_OFFSET, (u32)(mg_addr)mg_aeabi_uldivmod);
    mg_wr32(g_code + MG_SLOT_LDIVMOD_OFFSET, (u32)(mg_addr)mg_aeabi_ldivmod);
    mg_wr32(g_code + MG_SLOT_ARM_ONCE_OFFSET, (u32)(mg_addr)(g_code + MG_STUB_ARM_ONCE_LANDING_OFFSET) | 1u);
    svc = svc_entry_write();
#ifdef MG_WP81
    for (int i=0; i<4096; i+=4) mg_wr32(g_code+RETURN_CODE+i,0xfffcf8dfu);
    bool ready=mg_mem_protect(g_code,ROOT_FIRST,MG_PROT_RX);
    for (u32 off=ROOT_FIRST; ready && off<RETURN_CODE; off+=2*MG_PAGE) {
        for (u32 pos=0;pos<MG_PAGE;pos+=16) wp_root_stub(g_code+off+pos);
        ready=mg_mem_protect(g_code+off,MG_PAGE,MG_PROT_RX);
        if (ready) mg_icache_flush(g_code+off,MG_PAGE);
    }
    if (!ready || !mg_mem_protect(g_code+RETURN_CODE,MG_PAGE,MG_PROT_RX)) {
#else
    if (!mg_mem_protect(g_code, 65536, MG_PROT_RX)) {
#endif
        mg_err("stubs: executable memory was refused -- is the codeGeneration capability granted?");
        mg_mem_release(g_code, 65536);
        g_code = NULL;
        return false;
    }
    mg_icache_flush(g_code, sizeof(mg_stubs_blob));
#ifdef MG_WP81
    mg_icache_flush(g_code+RETURN_CODE,4096);
    branch_bank=make_bank(false);
    frame_bank=make_bank(true);
    retry_pages=(u8 *)mg_mem_reserve(MG_COUNT(retry_pc)*MG_PAGE);
#endif
    g_svc_ready = svc && svc_entry_teb_checked();
    (void)empty;
    table[n].name = "setjmp"; table[n++].addr = THUMB(MG_STUB_SETJMP_OFFSET);
    table[n].name = "_setjmp"; table[n++].addr = THUMB(MG_STUB_SETJMP_OFFSET);
    table[n].name = "sigsetjmp"; table[n++].addr = THUMB(MG_STUB_SETJMP_OFFSET);
    table[n].name = "longjmp"; table[n++].addr = THUMB(MG_STUB_LONGJMP_OFFSET);
    table[n].name = "_longjmp"; table[n++].addr = THUMB(MG_STUB_LONGJMP_OFFSET);
    table[n].name = "siglongjmp"; table[n++].addr = THUMB(MG_STUB_LONGJMP_OFFSET);
    table[n].name = NULL; table[n].addr = NULL;
    mg_bionic_register(table);
    n = 0;
    table[n].name = "__aeabi_uldivmod"; table[n++].addr = THUMB(MG_STUB_ULDIVMOD_OFFSET);
    table[n].name = "__aeabi_ldivmod"; table[n++].addr = THUMB(MG_STUB_LDIVMOD_OFFSET);
    table[n].name = NULL; table[n].addr = NULL;
    mg_bionic_register(table);
    return true;
#else
    return false;
#endif
}

void *mg_stub(int which)
{
    if (!g_code) return NULL;
    switch (which) {
    case MG_STUB_ARM_SPIN: return THUMB(MG_STUB_ARM_SPIN_OFFSET);
    case MG_STUB_ARM_ONCE: return THUMB(MG_STUB_ARM_ONCE_OFFSET);
    case MG_STUB_ARM_ONCE_ENTRY: return g_code + MG_STUB_ARM_ONCE_ENTRY_OFFSET;
    case MG_STUB_READ_TPIDRURO: return THUMB(MG_STUB_READ_TPIDRURO_OFFSET);
    case MG_STUB_READ_TPIDRURW: return THUMB(MG_STUB_READ_TPIDRURW_OFFSET);
    case MG_STUB_UDF: return THUMB(MG_STUB_UDF_OFFSET);
    case MG_STUB_ARM_UDF: return THUMB(MG_STUB_ARM_UDF_OFFSET);
    case MG_STUB_ARM_UDF_AT: return g_code + MG_STUB_ARM_UDF_AT_OFFSET;
    case MG_STUB_ARM_COUNT: return THUMB(MG_STUB_ARM_COUNT_OFFSET);
    /* (The guest's setjmp and longjmp, for the core's own guarded calls: mg_jni.c, mg_core.c.) */
    case MG_STUB_SETJMP: return THUMB(MG_STUB_SETJMP_OFFSET);
    case MG_STUB_LONGJMP: return THUMB(MG_STUB_LONGJMP_OFFSET);
    /* (on_stack(arg, fn, top): fn(arg) on another stack, for Java called deep in native code: mg_dvm_interp.c.) */
    case MG_STUB_ON_STACK: return THUMB(MG_STUB_ON_STACK_OFFSET);
    /* (The way out of a library's ARM svc, where it could be made: arm/mg_patch.c.) */
    case MG_STUB_SVC_ENTRY: return g_svc_ready ? THUMB(MG_STUB_SVC_ENTRY_OFFSET) : NULL;
    /* (signal_call(handler, sig, info, uc): a guest signal's handler, every register a function keeps kept around it: bionic/mg_libc_misc.c.) */
    case MG_STUB_SIGNAL_CALL: return THUMB(MG_STUB_SIGNAL_CALL_OFFSET);
    default: return NULL;
    }
}

/* The same rescue as for a rewritten PLT entry (mg_ld_plt_target), for the probe's own entry. */
bool mg_stubs_once_target(mg_addr pc, mg_addr *target)
{
    if (!g_code || pc != (mg_addr)(g_code + MG_STUB_ARM_ONCE_ENTRY_OFFSET)) return false;
    *target = mg_rd32(g_code + MG_SLOT_ARM_ONCE_OFFSET);
    return true;
}
