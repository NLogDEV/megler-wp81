/*
 * The host layer over Win32: the Windows 10 Mobile app container (ARM32), and
 * desktop Windows for the x64 build of the tests.
 *
 * In the app container only the app partition of the API exists, so executable
 * memory comes from VirtualAllocFromApp / VirtualProtectFromApp (the package
 * declares codeGeneration), files are opened with CreateFile2, and DLLs with
 * LoadPackagedLibrary. Sockets are Winsock 2's, which an app container may
 * use (the package declares internetClient and internetClientServer).
 */
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
/* (Winsock 2's headers before windows.h, which would otherwise bring the first Winsock's.) */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <mstcpip.h>
#define COBJMACROS
#include <d3d11.h>
#include <dxgi1_4.h>
#include <intrin.h>

#include "mg_host.h"
#ifdef MG_WP81
#include "../../include/megler_wp81_dns.h"
#endif

#include <signal.h>
#include <malloc.h>
#include <stdlib.h>
#include <stdio.h>

#if defined(WINAPI_FAMILY) && (WINAPI_FAMILY == WINAPI_FAMILY_APP)
#define MG_UWP 1
#else
#define MG_UWP 0
#endif

#if defined(MG_WP81)
extern mg_addr mg_wp81_resume_arm(mg_addr);
extern void mg_wp81_retry_release(void);
extern void mg_looper_thread_end(void);
/* NT 6.3 has the original memory API in kernelbase. The SDK app partition
 * hides its declarations. The OS still decides which protections it grants. */
WINBASEAPI LPVOID WINAPI VirtualAlloc(LPVOID, SIZE_T, DWORD, DWORD);
WINBASEAPI BOOL WINAPI VirtualProtect(LPVOID, SIZE_T, DWORD, PDWORD);
#endif

#if MG_UWP
/* Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other. */
WINBASEAPI HMODULE WINAPI GetModuleHandleW(LPCWSTR lpModuleName);
#endif

/* ---------------------------------------------------------------- memory */

static DWORD prot_of(int prot)
{
    switch (prot) {
    case MG_PROT_R: return PAGE_READONLY;
    case MG_PROT_RW: return PAGE_READWRITE;
    case MG_PROT_RX: return PAGE_EXECUTE_READ;
    case MG_PROT_RWX: return PAGE_EXECUTE_READWRITE;
    default: return PAGE_NOACCESS;
    }
}

/*
 * The plain VirtualProtect, for pages writable and executable at once, which VirtualProtectFromApp refuses. It is in the
 * phone's kernelbase, where VirtualProtectFromApp is; the SDK's headers leave it out of the app partition. Found by the
 * address of VirtualProtectFromApp's module (venetium-w10m's finding, after Bashar Astifan's UWP2Win32: the kernel itself
 * grants PAGE_EXECUTE_READWRITE on 15063 and 15254).
 */
typedef BOOL(WINAPI *fn_plain_protect)(LPVOID, SIZE_T, DWORD, PDWORD);
static fn_plain_protect plain_protect(void)
{
    static fn_plain_protect fn;
    static volatile LONG looked;
    if (!InterlockedCompareExchange(&looked, 1, 0)) {
#if MG_UWP && !defined(MG_WP81)
        MEMORY_BASIC_INFORMATION info;
        if (VirtualQuery((LPCVOID)(void *)&VirtualProtectFromApp, &info, sizeof(info)) == sizeof(info) && info.AllocationBase)
            fn = (fn_plain_protect)(void *)GetProcAddress((HMODULE)info.AllocationBase, "VirtualProtect");
#else
        fn = VirtualProtect;
#endif
    }
    return fn;
}

static void *valloc(void *p, size_t size, DWORD type, DWORD prot)
{
#if MG_UWP && !defined(MG_WP81)
    return VirtualAllocFromApp(p, size, type, prot);
#else
    return VirtualAlloc(p, size, type, prot);
#endif
}

static BOOL vprotect(void *p, size_t size, DWORD prot)
{
    DWORD old = 0;
    if (prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY) {
        fn_plain_protect fn = mg_mem_rwx() ? plain_protect() : NULL;
        return fn ? fn(p, size, prot, &old) : FALSE;
    }
#if MG_UWP && !defined(MG_WP81)
    return VirtualProtectFromApp(p, size, prot, &old);
#else
    return VirtualProtect(p, size, prot, &old);
#endif
}

/*
 * The probe of mg_mem_rwx: a page of `movs r0, #42; bx lr`, made writable and executable with the plain VirtualProtect, run;
 * then written `movs r0, #7` while executable, and run again. A fault in the page while it runs (refused after all) returns
 * to the caller with 0, through a handler of its own ahead of the host's. The same on desktop Windows (docs/DESKTOP.md),
 * the same rule -- the plain VirtualProtect, beside VirtualProtectFromApp -- with the processor's own two instructions:
 * `mov eax, 42; ret` on x86_64 and x86, `mov w0, #42; ret` on ARM64. There it matters more than on the phone: a page
 * flipped between writable and executable by a fault (bionic/mg_libc_mem.c) is a fault inside guest code, and on x86_64
 * Windows lays its exception records on the stack right below rsp, over the 128 bytes there that Android's code keeps its
 * locals in without moving rsp (the red zone).
 */
static volatile mg_addr g_probe_page;
static volatile LONG g_probe_faulted;
/* (Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other: see below.) */
WINBASEAPI PVOID WINAPI AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler);
WINBASEAPI ULONG WINAPI RemoveVectoredExceptionHandler(PVOID Handle);

static LONG CALLBACK probe_fault(EXCEPTION_POINTERS *info)
{
#if defined(_M_ARM)
    CONTEXT *c = info->ContextRecord;
    mg_addr page = g_probe_page;
    if (!page || ((c->Pc & ~(DWORD)1) & ~(DWORD)(MG_PAGE - 1)) != page) return EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_probe_faulted, 1);
    c->R0 = 0;
    c->Pc = c->Lr & ~(DWORD)1;
    if (c->Lr & 1) c->Cpsr |= 0x20;
    else c->Cpsr &= ~(DWORD)0x20;
    c->Cpsr &= ~(DWORD)0x0600FC00;     /* no IT block */
    return EXCEPTION_CONTINUE_EXECUTION;
#elif defined(_M_X64)
    CONTEXT *c = info->ContextRecord;
    mg_addr page = g_probe_page;
    if (!page || (c->Rip & ~(DWORD64)(MG_PAGE - 1)) != page) return EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_probe_faulted, 1);
    c->Rax = 0;
    c->Rip = *(const DWORD64 *)c->Rsp;
    c->Rsp += 8;
    return EXCEPTION_CONTINUE_EXECUTION;
#elif defined(_M_IX86)
    CONTEXT *c = info->ContextRecord;
    mg_addr page = g_probe_page;
    if (!page || (c->Eip & ~(DWORD)(MG_PAGE - 1)) != page) return EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_probe_faulted, 1);
    c->Eax = 0;
    c->Eip = *(const DWORD *)c->Esp;
    c->Esp += 4;
    return EXCEPTION_CONTINUE_EXECUTION;
#elif defined(_M_ARM64)
    CONTEXT *c = info->ContextRecord;
    mg_addr page = g_probe_page;
    if (!page || (c->Pc & ~(DWORD64)(MG_PAGE - 1)) != page) return EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_probe_faulted, 1);
    c->X0 = 0;
    c->Pc = c->Lr;
    return EXCEPTION_CONTINUE_EXECUTION;
#else
    (void)info;
    return EXCEPTION_CONTINUE_SEARCH;
#endif
}

#if defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
/* The probe's code for this processor: a function that returns `value`, written at `at`. */
static void probe_code(volatile u8 *at, u8 value)
{
#if defined(_M_ARM64)
    u32 insn[2];
    insn[0] = 0x52800000u | ((u32)value << 5);   /* mov w0, #value */
    insn[1] = 0xd65f03c0u;                       /* ret */
    memcpy((void *)at, insn, sizeof(insn));
#else
    at[0] = 0xb8;                                /* mov eax, value */
    at[1] = value;
    at[2] = at[3] = at[4] = 0;
    at[5] = 0xc3;                                /* ret */
#endif
}
#endif

static bool page_is_rwx(void *p)
{
    MEMORY_BASIC_INFORMATION info;
    return VirtualQuery(p, &info, sizeof(info)) == sizeof(info) && (info.Protect & 0xFF) == PAGE_EXECUTE_READWRITE;
}

static int probe_rwx(void)
{
#if defined(_M_ARM)
    fn_plain_protect fn = plain_protect();
    volatile u16 *code;
    void *page;
    DWORD old = 0;
    int first = 0, second = 0;
    PVOID guard;
    if (!fn) return 0;
    page = valloc(NULL, MG_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!page) return 0;
    code = (volatile u16 *)page;
    code[0] = 0x202a;                  /* movs r0, #42 */
    code[1] = 0x4770;                  /* bx lr */
    if (fn(page, MG_PAGE, PAGE_EXECUTE_READWRITE, &old) && page_is_rwx(page)) {
        int (*run)(void) = (int (*)(void))((mg_addr)page | 1);
        g_probe_faulted = 0;
        g_probe_page = (mg_addr)page;
        guard = AddVectoredExceptionHandler(1, probe_fault);
        if (guard) {
            FlushInstructionCache(GetCurrentProcess(), page, MG_PAGE);
            first = run();
            if (first == 42 && !g_probe_faulted && page_is_rwx(page)) {
                code[0] = 0x2007;      /* movs r0, #7 */
                FlushInstructionCache(GetCurrentProcess(), page, MG_PAGE);
                second = run();
            }
            RemoveVectoredExceptionHandler(guard);
        }
        g_probe_page = 0;
    }
    VirtualFree(page, 0, MEM_RELEASE);
    return first == 42 && second == 7 && !g_probe_faulted;
#elif defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
    fn_plain_protect fn = plain_protect();
    volatile u8 *code;
    void *page;
    DWORD old = 0;
    int first = 0, second = 0;
    PVOID guard;
    if (!fn) return 0;
    page = valloc(NULL, MG_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!page) return 0;
    code = (volatile u8 *)page;
    probe_code(code, 42);
    if (fn(page, MG_PAGE, PAGE_EXECUTE_READWRITE, &old) && page_is_rwx(page)) {
        int (*run)(void) = (int (*)(void))page;
        g_probe_faulted = 0;
        g_probe_page = (mg_addr)page;
        guard = AddVectoredExceptionHandler(1, probe_fault);
        if (guard) {
            FlushInstructionCache(GetCurrentProcess(), page, MG_PAGE);
            first = run();
            if (first == 42 && !g_probe_faulted && page_is_rwx(page)) {
                probe_code(code, 7);
                FlushInstructionCache(GetCurrentProcess(), page, MG_PAGE);
                second = run();
            }
            RemoveVectoredExceptionHandler(guard);
        }
        g_probe_page = 0;
    }
    VirtualFree(page, 0, MEM_RELEASE);
    return first == 42 && second == 7 && !g_probe_faulted;
#else
    return plain_protect() != NULL;
#endif
}

bool mg_mem_rwx(void)
{
    static volatile LONG known = -1;
    LONG k = known;
    if (k < 0) {
        k = probe_rwx() ? 1 : 0;
        InterlockedExchange(&known, k);
        mg_info("host: pages %s be writable and executable at once%s", k ? "may" : "may not",
                k ? " (the plain VirtualProtect): code written while it runs needs no flipping" : ": code is written and run by turns");
    }
    return k > 0;
}

void *mg_mem_reserve(size_t size)
{
    /* PAGE_NOACCESS is refused for a reservation by VirtualAllocFromApp on some builds; read-write is what gecko-w10m reserves with. */
    return valloc(NULL, size, MEM_RESERVE, PAGE_READWRITE);
}

void *mg_mem_reserve_at(void *p, size_t size) { return p ? valloc(p, size, MEM_RESERVE, PAGE_READWRITE) : NULL; }

void *mg_mem_reserve_high(size_t size) { return valloc(NULL, size, MEM_RESERVE | MEM_TOP_DOWN, PAGE_READWRITE); }

void *mg_mem_reserve_largest(size_t size, size_t keep)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    mg_addr at, end, best_lo = 0, best_hi = 0;
    size = (size + 0xFFFF) & ~(size_t)0xFFFF;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        if (info.State == MEM_FREE) {
            /* (On Windows' 64 KB granularity: a free range after a DLL's image may start and end on a page.) */
            mg_addr lo = ((mg_addr)info.BaseAddress + 0xFFFF) & ~(mg_addr)0xFFFF;
            mg_addr hi = ((mg_addr)info.BaseAddress + (mg_addr)info.RegionSize) & ~(mg_addr)0xFFFF;
            if (hi > lo && hi - lo > best_hi - best_lo) {
                best_lo = lo;
                best_hi = hi;
            }
        }
        at = (mg_addr)info.BaseAddress + (mg_addr)info.RegionSize;
    }
    if (best_hi - best_lo < size || best_hi - best_lo - size < keep) return NULL;
    /* (Taken meanwhile by an allocation of anyone's: NULL, and the caller looks again later.) */
    return valloc((void *)(best_hi - size), size, MEM_RESERVE, PAGE_READWRITE);
}

/*
 * Sections: pagefile-backed file mappings, viewed with MapViewOfFile(FromApp), whose offsets are on the 64 KB granularity.
 * A section is made with execute rights where the system grants them (the package's codeGeneration capability), so that a
 * view of it can run code (mg_section_map_code); its other views are read-write or read-only as before. Made with
 * PAGE_READWRITE only, no view of it could ever be made executable: Facebook maps its memfd a second time with PROT_EXEC
 * to run the code it wrote, and faulted executing there.
 */
struct mg_section {
    HANDLE handle;
};

static volatile i32 g_views_kb;

static void views_count(size_t size, int sign) { mg_atomic_add(&g_views_kb, sign * (i32)((size + 1023) >> 10)); }

u32 mg_views_kb(void) { return (u32)g_views_kb; }

/* (Code runs from Windows' sections as they are: mg_section_create's.) */
mg_section *mg_section_create_code(u64 size) { return mg_section_create(size); }

mg_section *mg_section_create(u64 size)
{
    mg_section *s;
    HANDLE h;
    if (!size) return NULL;
#if MG_UWP
    h = CreateFileMappingFromApp(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, size, NULL);
    if (!h) h = CreateFileMappingFromApp(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, size, NULL);
#else
    h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
    if (!h) h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL);
#endif
    if (!h) return NULL;
    s = (mg_section *)calloc(1, sizeof(*s));
    if (!s) {
        CloseHandle(h);
        return NULL;
    }
    s->handle = h;
    return s;
}

/*
 * Views at the top of what is free on a 32-bit host, where the app's own mappings go (bionic/mg_libc_mem.c, "the two
 * ends"): Windows hands out a view, as any allocation, from the bottom up, among Direct3D's memory, the heaps and the
 * threads' stacks, and Chrome's shared memory -- a few megabytes for each buffer between its processes, made and given
 * back by the hundred -- cut up what they left between them. MapViewOfFile(FromApp) takes no such wish; the system call
 * under it does (MEM_TOP_DOWN). NULL where it is not wished for or not had: the view is then made as before.
 */
typedef LONG(NTAPI *nt_map_view_fn)(HANDLE, HANDLE, PVOID *, ULONG_PTR, SIZE_T, PLARGE_INTEGER, PSIZE_T, DWORD, ULONG, ULONG);
static nt_map_view_fn g_nt_map_view;
static volatile LONG g_nt_map_view_looked;
static volatile i32 g_views_high = -1;   /* -1: as the host is (at the top on a 32-bit one); 0 or 1: as the core or the tests set it */
static volatile i32 g_views_high_made;

void mg_views_set_high(int on) { g_views_high = on < 0 ? -1 : on ? 1 : 0; }

u32 mg_views_high_made(void) { return (u32)g_views_high_made; }

static nt_map_view_fn nt_map_view(void)
{
    if (!g_nt_map_view_looked) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        g_nt_map_view = ntdll ? (nt_map_view_fn)(void *)GetProcAddress(ntdll, "NtMapViewOfSection") : NULL;
        InterlockedExchange(&g_nt_map_view_looked, 1);
    }
    return g_nt_map_view;
}

static void *view_high(HANDLE h, bool writable, u64 aligned, size_t size)
{
    PVOID base = NULL;
    SIZE_T view_size = size;
    LARGE_INTEGER at;
    if (g_views_high < 0 ? sizeof(void *) != 4 : !g_views_high) return NULL;
    if (!nt_map_view()) return NULL;
    at.QuadPart = (LONGLONG)aligned;
    /* (2: ViewUnmap, the view not handed to a child process.) */
    if (g_nt_map_view(h, GetCurrentProcess(), &base, 0, 0, &at, &view_size, 2, MEM_TOP_DOWN, writable ? PAGE_READWRITE : PAGE_READONLY) < 0)
        return NULL;
    mg_atomic_add(&g_views_high_made, 1);
    return base;
}

void *mg_section_map(mg_section *s, u64 offset, size_t size, bool writable, void **base)
{
    u64 aligned = offset & ~(u64)0xFFFF;
    size_t delta = (size_t)(offset - aligned);
    void *v;
    if (!s || !size) return NULL;
    v = view_high(s->handle, writable, aligned, size + delta);
#if MG_UWP
    if (!v) v = MapViewOfFileFromApp(s->handle, writable ? FILE_MAP_WRITE : FILE_MAP_READ, aligned, size + delta);
#else
    if (!v) v = MapViewOfFile(s->handle, writable ? FILE_MAP_WRITE : FILE_MAP_READ, (DWORD)(aligned >> 32), (DWORD)aligned, size + delta);
#endif
    if (!v) return NULL;
    views_count(size + delta, 1);
    if (base) *base = v;
    return (u8 *)v + delta;
}

void *mg_section_map_code(mg_section *s, u64 offset, size_t size, void **base)
{
    u64 aligned = offset & ~(u64)0xFFFF;
    size_t delta = (size_t)(offset - aligned);
    void *v;
    if (!s || !size) return NULL;
#if MG_UWP
    v = MapViewOfFileFromApp(s->handle, FILE_MAP_READ | FILE_MAP_EXECUTE, aligned, size + delta);
#else
    v = MapViewOfFile(s->handle, FILE_MAP_READ | FILE_MAP_EXECUTE, (DWORD)(aligned >> 32), (DWORD)aligned, size + delta);
#endif
    if (!v) return NULL;
    views_count(size + delta, 1);
    if (base) *base = v;
    return (u8 *)v + delta;
}

/*
 * A copy-on-write view at exactly `at` (NtMapViewOfSection with a base: Windows 10 Mobile 1703 has no MapViewOfFile3 and no
 * placeholders, so the range must be free), executable and writable as a copy (PAGE_EXECUTE_WRITECOPY), its pages made
 * no-access at once: the loader's library code shared between copies (ld/mg_ld_text.c). A page the copy writes becomes its
 * own, as Linux's MAP_PRIVATE has it; the other views and the section keep theirs.
 */
/*
 * The views mg_section_map_private made, by their base: a page of one that is asked writable becomes a copy of its own
 * (copy_view). Looked at only where a protection was refused; up to COPY_VIEWS of them, a lock of the host's own.
 */
enum { COPY_VIEWS = 4096 };
static void *g_copy_views[COPY_VIEWS];
static int g_ncopy_views;
static SRWLOCK g_copy_views_lock = SRWLOCK_INIT;

static bool copy_view_known(void *base)
{
    int i;
    bool found = false;
    AcquireSRWLockShared(&g_copy_views_lock);
    for (i = 0; i < g_ncopy_views && !found; i++) found = g_copy_views[i] == base;
    ReleaseSRWLockShared(&g_copy_views_lock);
    return found;
}

static void copy_view_note(void *base, bool on)
{
    int i;
    AcquireSRWLockExclusive(&g_copy_views_lock);
    for (i = 0; i < g_ncopy_views && g_copy_views[i] != base; i++) { }
    if (on && i == g_ncopy_views && g_ncopy_views < COPY_VIEWS) g_copy_views[g_ncopy_views++] = base;
    else if (!on && i < g_ncopy_views) g_copy_views[i] = g_copy_views[--g_ncopy_views];
    ReleaseSRWLockExclusive(&g_copy_views_lock);
}

/*
 * Mapped read and execute, not copy-on-write: Windows charges a copy-on-write view's whole size to the process's commit
 * as it is mapped (a 200 MB one, +200 MB at once on Windows 11), where read-execute is charged nothing -- its pages are the
 * section's, whose commit was charged once, to whoever made it. A page asked writable later (an app's hook) is made
 * copy-on-write then, a page at a time (copy_view): Windows takes PAGE_WRITECOPY on such a view's page, and a page so
 * written is a copy of its own, the section's left as it was.
 */
void *mg_section_map_private(mg_section *s, u64 offset, size_t size, void *at)
{
    PVOID base = at;
    SIZE_T view_size = size;
    LARGE_INTEGER off;
    if (!s || !size || !at || ((mg_addr)at & 0xFFFF) || (offset & 0xFFFF) || !nt_map_view()) return NULL;
    off.QuadPart = (LONGLONG)offset;
    /* (2: ViewUnmap, the view not handed to a child process.) */
    if (g_nt_map_view(s->handle, GetCurrentProcess(), &base, 0, 0, &off, &view_size, 2, 0, PAGE_EXECUTE_READ) < 0) return NULL;
    if (base != at || !vprotect(at, size, PAGE_NOACCESS)) {
        UnmapViewOfFile(base);
        return NULL;
    }
    copy_view_note(at, true);
    views_count(size, 1);
    return at;
}

/*
 * Whether such views can run code here: a section made, a view of it at an address of its own as mg_section_map_private
 * makes it, `return 42` written through a writable view of the section, the page made executable and run, as the probe of
 * mg_mem_rwx runs one (a fault there comes back as 0, through probe_fault); then a page of it made writable, written, and
 * the section seen to keep its own byte. Once; said.
 */
static int probe_code_views(void)
{
    mg_section *s = mg_section_create(0x20000);
    u8 *win = NULL, *at = NULL, *v = NULL;
    void *win_base = NULL;
    int result = 0, ran = 0;
    PVOID guard;
    if (!s) return 0;
    win = (u8 *)mg_section_map(s, 0, 0x20000, true, &win_base);
    at = (u8 *)valloc(NULL, 0x20000, MEM_RESERVE, PAGE_READWRITE);
    if (at) VirtualFree(at, 0, MEM_RELEASE);
    v = win && at ? (u8 *)mg_section_map_private(s, 0, 0x20000, at) : NULL;
    if (v) {
#if defined(_M_ARM)
        ((volatile u16 *)win)[0] = 0x202a;     /* movs r0, #42 */
        ((volatile u16 *)win)[1] = 0x4770;     /* bx lr */
#elif defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
        probe_code(win, 42);
#endif
        win[MG_PAGE] = 0x5a;
        if (vprotect(v, MG_PAGE, PAGE_EXECUTE_READ) && mg_mem_protect(v + MG_PAGE, MG_PAGE, MG_PROT_RW)) {
            g_probe_faulted = 0;
            g_probe_page = (mg_addr)v;
            guard = AddVectoredExceptionHandler(1, probe_fault);
            if (guard) {
                FlushInstructionCache(GetCurrentProcess(), v, MG_PAGE);
#if defined(_M_ARM)
                ran = ((int (*)(void))((mg_addr)v | 1))();
#else
                ran = ((int (*)(void))(void *)v)();
#endif
                RemoveVectoredExceptionHandler(guard);
            }
            g_probe_page = 0;
            v[MG_PAGE + 1] = 0x77;
            result = ran == 42 && !g_probe_faulted && v[MG_PAGE] == 0x5a && v[MG_PAGE + 1] == 0x77 && win[MG_PAGE + 1] == 0;
        }
        mg_section_unmap(v, 0x20000);
    }
    if (win) mg_section_unmap(win_base, 0x20000);
    mg_section_close(s);
    return result;
}

bool mg_section_code_views(void)
{
    static volatile LONG known = -1;
    LONG k = known;
    if (k < 0) {
        k = probe_code_views() ? 1 : 0;
        InterlockedExchange(&known, k);
        if (k) mg_info("host: copy-on-write views of a section run code here: libraries' code is one copy for all their copies");
        else mg_warn("host: views of a section cannot run code here (Windows refused one): every library's code is a private copy of its own");
    }
    return k > 0;
}

/*
 * The views of files, each with a handle of its file kept open as long as it is mapped: a view alone does not keep its file
 * (mg_file_map_code says how a rename over it deletes the file under the view). mg_file_map, mg_file_map_holed and
 * mg_file_map_code hold one each -- a duplicate of the caller's, or the file's own -- and mg_section_unmap closes it with the
 * view, whatever unmaps it (an app's munmap of the last page of its mapping, a DEX file's window let go of). A list that
 * grows; a lock of the host's own. g_nheld is read without it in mg_section_unmap: a view is held before its base is handed
 * out, so the unmapping of a held one always sees it.
 */
static struct held_view {
    void *base;
    HANDLE file;
} *g_held;
static volatile LONG g_nheld;
static LONG g_capheld;
static SRWLOCK g_held_lock = SRWLOCK_INIT;

/* The file handle kept with the view at `base` (true), or not (false: no memory; the caller closes it). */
static bool view_hold(void *base, HANDLE file)
{
    bool kept = false;
    AcquireSRWLockExclusive(&g_held_lock);
    if (g_nheld == g_capheld) {
        LONG cap = g_capheld ? g_capheld * 2 : 256;
        struct held_view *grown = (struct held_view *)realloc(g_held, sizeof(*grown) * (size_t)cap);
        if (grown) {
            g_held = grown;
            g_capheld = cap;
        }
    }
    if (g_nheld < g_capheld) {
        g_held[g_nheld].base = base;
        g_held[g_nheld].file = file;
        InterlockedIncrement(&g_nheld);
        kept = true;
    }
    ReleaseSRWLockExclusive(&g_held_lock);
    return kept;
}

/* A duplicate of `file` kept with the view at `base`; nothing where it cannot be had (the view then keeps the mapping alone, as before). */
static void view_hold_dup(void *base, HANDLE file)
{
    HANDLE dup = NULL;
    if (!base || !DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &dup, 0, FALSE, DUPLICATE_SAME_ACCESS)) return;
    if (!view_hold(base, dup)) CloseHandle(dup);
}

/* The handle kept for the view at `base`, taken off the list (NULL for none): closed once the view is unmapped. */
static HANDLE view_let_go(void *base)
{
    HANDLE file = NULL;
    LONG i;
    AcquireSRWLockExclusive(&g_held_lock);
    for (i = g_nheld - 1; i >= 0; i--)
        if (g_held[i].base == base) {
            file = g_held[i].file;
            g_held[i] = g_held[g_nheld - 1];
            InterlockedDecrement(&g_nheld);
            break;
        }
    ReleaseSRWLockExclusive(&g_held_lock);
    return file;
}

bool mg_view_holds_file(const void *base)
{
    bool found = false;
    LONG i;
    AcquireSRWLockShared(&g_held_lock);
    for (i = 0; i < g_nheld && !found; i++) found = g_held[i].base == base;
    ReleaseSRWLockShared(&g_held_lock);
    return found;
}

void mg_section_unmap(void *base, size_t size)
{
    HANDLE held;
    if (!base) return;
    if (g_ncopy_views) copy_view_note(base, false);
    /* (Off the list before the addresses are free: a view made there next by another thread is not taken for this one.) */
    held = g_nheld ? view_let_go(base) : NULL;
    UnmapViewOfFile(base);
    if (held) CloseHandle(held);
    views_count(size, -1);
}

bool mg_section_write(mg_section *s, u64 offset, const void *buf, size_t n)
{
    (void)s; (void)offset; (void)buf; (void)n;
    return false;
}

void mg_section_close(mg_section *s)
{
    if (!s) return;
    CloseHandle(s->handle);
    free(s);
}

/*
 * [p, p + size) one allocation at a time, where it spans several: VirtualAlloc, VirtualProtect and VirtualFree each take
 * the pages of one allocation only, and refuse a range over two whole, changing nothing. A big reservation of the app's is
 * made of pieces, each an allocation of its own (bionic/mg_libc_mem.c, "pieces"), and what is done to its pages -- a
 * library's segments placed in it, Chrome's libchrome.so over a hundred of them -- may cross from one to the next. Only
 * after the call over the whole range failed and where the range does span several: a failure within one is the call's own.
 *
 * With `views`, a part that is a copy-on-write view of the loader's (mg_section_map_private: a library's code its copies
 * share, ld/mg_ld_text.c) is given the access too, as such a view takes it (copy_how: writable only as copies), where
 * the rest of the library's image follows it as memory of its own. An unpacker asks for its library's whole code so: Ark
 * ReCode's libil2cpp.so (its init function's packer) for its first 63 MB, from its first page, in the view, to its last
 * code page, past it (0.1.0.844). The call was refused whole and mprotect said nothing of it; each page the unpacker
 * then wrote (51 MB) faulted and was made writable alone, and each fault asked VirtualQuery of its page five times, which
 * Windows answers by walking the page tables to the end of the run of pages like it -- what was left of the view: some
 * 13000 faults, each a walk of the rest, 96 s on the HP Elite x3 before the unpacked code ran. (On a PC's Windows 11, a
 * view of 16 MB written so takes 0.5 s, of 32 MB 2.0 s, of 64 MB 9.8 s; with its access given once, 0.03 s.)
 */
static bool copy_view_part(const MEMORY_BASIC_INFORMATION *a)
{
    DWORD kind = a->AllocationProtect & 0xFF;
    return a->Type == MEM_MAPPED && a->State == MEM_COMMIT &&
           (kind == PAGE_WRITECOPY || kind == PAGE_EXECUTE_WRITECOPY || copy_view_known(a->AllocationBase));
}

static DWORD copy_how(DWORD how) { return how == PAGE_READWRITE ? PAGE_WRITECOPY : how == PAGE_EXECUTE_READWRITE ? PAGE_EXECUTE_WRITECOPY : how; }

static bool by_allocation(void *p, size_t size, bool (*fn)(u8 *at, size_t n, DWORD how), DWORD how, bool views)
{
    u8 *at = (u8 *)p, *end = at + size;
    MEMORY_BASIC_INFORMATION a, b;
    if (!size || VirtualQuery(at, &a, sizeof(a)) != sizeof(a) || VirtualQuery(end - 1, &b, sizeof(b)) != sizeof(b) || a.State == MEM_FREE ||
        b.State == MEM_FREE || a.AllocationBase == b.AllocationBase)
        return false;
    while (at < end) {
        u8 *stop;
        bool view;
        /* (Private memory, as the pieces are, and the loader's copy-on-write views where asked: never a DLL's image or another view.) */
        if (VirtualQuery(at, &a, sizeof(a)) != sizeof(a) || a.State == MEM_FREE) return false;
        view = a.Type != MEM_PRIVATE;
        if (view && !(views && copy_view_part(&a))) return false;
        stop = (u8 *)a.BaseAddress + a.RegionSize;
        /* (The allocation's regions that follow this one: its pages of other states.) */
        while (stop < end && VirtualQuery(stop, &b, sizeof(b)) == sizeof(b) && b.State != MEM_FREE && b.AllocationBase == a.AllocationBase)
            stop = (u8 *)b.BaseAddress + b.RegionSize;
        if (stop > end) stop = end;
        if (view ? !vprotect(at, (size_t)(stop - at), copy_how(how)) : !fn(at, (size_t)(stop - at), how)) return false;
        at = stop;
    }
    return true;
}

static bool commit_one(u8 *at, size_t n, DWORD how) { return valloc(at, n, MEM_COMMIT, how) != NULL; }
static bool protect_one(u8 *at, size_t n, DWORD how) { return vprotect(at, n, how) != 0; }
static bool decommit_one(u8 *at, size_t n, DWORD how) { (void)how; return VirtualFree(at, n, MEM_DECOMMIT) != 0; }

/*
 * Whether [p, p + size) is all one copy-on-write view (mg_section_map_private): a library's code shared between its copies,
 * whose pages are committed with the section, and which Windows makes writable only as copies (PAGE_WRITECOPY) -- asked
 * PAGE_READWRITE, VirtualProtect refuses (87).
 */
static bool copy_view(void *p, size_t size)
{
    MEMORY_BASIC_INFORMATION a, b;
    DWORD kind;
    if (!size || VirtualQuery(p, &a, sizeof(a)) != sizeof(a) || VirtualQuery((u8 *)p + size - 1, &b, sizeof(b)) != sizeof(b)) return false;
    kind = a.AllocationProtect & 0xFF;
    return a.Type == MEM_MAPPED && a.State == MEM_COMMIT && a.AllocationBase == b.AllocationBase &&
           (kind == PAGE_WRITECOPY || kind == PAGE_EXECUTE_WRITECOPY || copy_view_known(a.AllocationBase));
}

static DWORD copy_prot(int prot) { return prot == MG_PROT_RW ? PAGE_WRITECOPY : prot == MG_PROT_RWX ? PAGE_EXECUTE_WRITECOPY : prot_of(prot); }

bool mg_mem_commit(void *p, size_t size, int prot)
{
    /* An executable commit is never allowed: commit writable, flip later. */
    if (prot == MG_PROT_RX) prot = MG_PROT_RW;
    if (valloc(p, size, MEM_COMMIT, prot_of(prot)) != NULL || by_allocation(p, size, commit_one, prot_of(prot), true)) return true;
    /* (A copy-on-write view's pages are committed: given the access, as a commit would.) */
    return copy_view(p, size) && vprotect(p, size, copy_prot(prot));
}

bool mg_mem_protect(void *p, size_t size, int prot)
{
    if (vprotect(p, size, prot_of(prot)) || by_allocation(p, size, protect_one, prot_of(prot), true)) return true;
    return (prot == MG_PROT_RW || prot == MG_PROT_RWX) && copy_view(p, size) && vprotect(p, size, copy_prot(prot));
}

bool mg_mem_decommit(void *p, size_t size) { return VirtualFree(p, size, MEM_DECOMMIT) != 0 || by_allocation(p, size, decommit_one, 0, false); }

bool mg_mem_stack_end(void *p, size_t size) { return vprotect(p, size, PAGE_READWRITE | PAGE_GUARD) != 0; }

/* Each run of pages of one state in [p, p + size), in turn: `fn` with the run, whether it is committed, and whether it is the process's own (not a view of a file or a section). */
static bool mem_runs(const void *p, size_t size, bool (*fn)(u8 *at, size_t n, bool committed, bool own, void *user), void *user)
{
    const u8 *at = (const u8 *)p, *end = at + size;
    bool ok = true;
    while (at < end) {
        MEMORY_BASIC_INFORMATION info;
        const u8 *next;
        size_t n;
        if (VirtualQuery((LPCVOID)at, &info, sizeof(info)) != sizeof(info) || !info.RegionSize) return false;
        next = (const u8 *)info.BaseAddress + info.RegionSize;
        n = (size_t)((next < end ? next : end) - at);
        if (!fn((u8 *)at, n, info.State == MEM_COMMIT, info.Type == MEM_PRIVATE, user)) ok = false;
        at += n;
    }
    return ok;
}
static bool protect_run(u8 *at, size_t n, bool committed, bool own, void *user)
{
    (void)own;
    return !committed || vprotect(at, n, *(DWORD *)user) != 0;
}
static bool count_run(u8 *at, size_t n, bool committed, bool own, void *user)
{
    (void)at;
    if (committed && own) *(i64 *)user += (i64)n;
    return true;
}
bool mg_mem_protect_committed(void *p, size_t size, int prot)
{
    DWORD native = prot_of(prot);
    return mem_runs(p, size, protect_run, &native);
}
/*
 * The touched pages of a range: NtQueryVirtualMemory's MemoryWorkingSetExInformation (4), an entry a page, its Valid bit
 * set where the page is in the working set -- touched, and kept, Windows 10 Mobile having no pagefile to put a private page
 * in. Looked up once, as NtQueryInformationProcess is (an app's API set has no QueryWorkingSetEx).
 */
typedef LONG(NTAPI *query_vm_fn)(HANDLE process, PVOID base, ULONG what, PVOID out, SIZE_T size, PSIZE_T got);
static query_vm_fn g_query_vm;
static volatile LONG g_query_vm_tried;

i64 mg_mem_touched_from(const void *lo, const void *hi)
{
    struct { PVOID address; ULONG_PTR flags; } e[64];
    const uintptr_t page = 4096;
    uintptr_t a = ((uintptr_t)lo + page - 1) & ~(page - 1), end = (uintptr_t)hi & ~(page - 1);
    if (!g_query_vm_tried) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        g_query_vm = ntdll ? (query_vm_fn)(void *)GetProcAddress(ntdll, "NtQueryVirtualMemory") : NULL;
        g_query_vm_tried = 1;
    }
    if (!g_query_vm) return -1;
    while (a < end) {
        MEMORY_BASIC_INFORMATION info;
        uintptr_t stop;
        if (VirtualQuery((LPCVOID)a, &info, sizeof(info)) != sizeof(info) || !info.RegionSize) return -1;
        stop = (uintptr_t)info.BaseAddress + (uintptr_t)info.RegionSize;
        if (stop > end) stop = end;
        /* (Skip uncommitted and guard regions: a lazy or resting 1 MB stack has 900+ KB reserved below its live top.) */
        if (info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD)) {
            a = stop;
            continue;
        }
        while (a < stop) {
            size_t n = (size_t)((stop - a) / page), i;
            if (n > MG_COUNT(e)) n = MG_COUNT(e);
            for (i = 0; i < n; i++) e[i].address = (PVOID)(a + i * page);
            if (g_query_vm(GetCurrentProcess(), NULL, 4, e, n * sizeof(e[0]), NULL) < 0) return -1;
            for (i = 0; i < n; i++)
                if (e[i].flags & 1) return (i64)((uintptr_t)hi - (a + i * page));
            a += n * page;
        }
    }
    return 0;
}

i64 mg_mem_committed(const void *p, size_t size)
{
    i64 n = 0;
    return mem_runs(p, size, count_run, &n) ? n : -1;
}
size_t mg_mem_discard(void *p, size_t size, void (*fn)(u8 *at, size_t n, void *user), void *user)
{
    u8 *at = (u8 *)p, *end = at + size;
    size_t given = 0;
    while (at < end) {
        MEMORY_BASIC_INFORMATION info;
        u8 *next;
        size_t n;
        if (VirtualQuery((LPCVOID)at, &info, sizeof(info)) != sizeof(info) || !info.RegionSize) break;
        next = (u8 *)info.BaseAddress + info.RegionSize;
        n = (size_t)((next < end ? next : end) - at);
        if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && info.Protect == PAGE_READWRITE) {
            if (fn) fn(at, n, user);
            if (VirtualFree(at, n, MEM_DECOMMIT)) given += n;
        }
        at += n;
    }
    return given;
}

static void (*g_before_system_write)(void *p, size_t size);
void mg_mem_set_before_system_write(void (*fn)(void *p, size_t size)) { g_before_system_write = fn; }

bool mg_mem_page_state(const void *p, bool *committed, int *prot)
{
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(p, &info, sizeof(info)) != sizeof(info)) return false;
    *committed = info.State == MEM_COMMIT;
    switch (info.Protect & 0xFF) {
    case PAGE_NOACCESS: *prot = MG_PROT_NONE; break;
    case PAGE_READONLY: *prot = MG_PROT_R; break;
    case PAGE_READWRITE: *prot = MG_PROT_RW; break;
    case PAGE_EXECUTE_READ: *prot = MG_PROT_RX; break;
#ifdef MG_WP81
    case PAGE_EXECUTE_WRITECOPY:
#endif
    case PAGE_EXECUTE_READWRITE: *prot = MG_PROT_RWX; break;
    default: *prot = -1; break;
    }
    return true;
}
int mg_mem_writable(const void *p)
{
    MEMORY_BASIC_INFORMATION info;
    if (VirtualQuery(p, &info, sizeof(info)) != sizeof(info)) return -1;
    /* (A guard page, a stack's, is written once the system has grown the stack over it.) */
    return info.State == MEM_COMMIT && (info.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}
#define BEFORE_SYSTEM_WRITE(p, n) do { if (g_before_system_write && (n)) g_before_system_write((p), (n)); } while (0)
static void (*g_before_system_read)(const void *p, size_t size);
void mg_mem_set_before_system_read(void (*fn)(const void *p, size_t size)) { g_before_system_read = fn; }
#define BEFORE_SYSTEM_READ(p, n) do { if (g_before_system_read && (n)) g_before_system_read((p), (n)); } while (0)
void mg_mem_release(void *p, size_t size) { (void)size; VirtualFree(p, 0, MEM_RELEASE); }
void mg_icache_flush(void *p, size_t size) { FlushInstructionCache(GetCurrentProcess(), p, size); }
void *mg_mem_alloc(size_t size) { return valloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
void *mg_mem_alloc_watched(size_t size) { return valloc(NULL, size, MEM_RESERVE | MEM_COMMIT | MEM_WRITE_WATCH, PAGE_READWRITE); }
u32 mg_host_last_error(void) { return (u32)GetLastError(); }

/*
 * The smallest free stretch first (mg_mem_alloc_fit, mg_host.h). Windows hands out addresses from the bottom up, the lowest
 * free range that holds an allocation; what it hands out a megabyte at a time -- the Java heap's arenas, the heap's
 * segments, the threads' stacks -- packs the bottom, and once that is full it eats the free stretch above it, the largest,
 * from below, while the stretches of 1 to 16 MB between the system's DLLs and in the DEX files' views (where their code is
 * left out) stay free: Facebook's process (HP Elite x3, 0.1.0.878) had 256 MB free in 84 of them after two minutes of its
 * feed and 100 MB in its largest, which its 182 arenas had helped bring down from 790.
 *
 * The free stretches of 1 MB and more, the largest left out, are found by walking the space (a few milliseconds on a
 * phone) and kept, smallest first; each allocation is made at the bottom of the smallest that holds it, which is then that
 * much shorter. One whose place was taken meanwhile is dropped. When none of those known holds it, the space is walked
 * again, at most once a second (once in ten after a walk that found none); NULL when nothing but the largest does.
 */
#define FIT_LEAST ((SIZE_T)1 << 20)
#define FIT_HOLES 256
#define FIT_WALK_MS 1000
#define FIT_NONE_MS 10000
typedef struct fit_hole {
    mg_addr at;
    SIZE_T size;
} fit_hole;
static fit_hole g_fit[FIT_HOLES];
static int g_nfit;
static ULONGLONG g_fit_walked, g_fit_next;   /* when the space was last walked; when it may be walked again */
static mg_addr g_fit_lo, g_fit_hi;   /* the tests' window (mg_mem_fit_window); 0, 0: the whole space */
static SRWLOCK g_fit_lock = SRWLOCK_INIT;

/* Hole `i`, shorter now, moved down to its place among the shorter ones. */
static void fit_place(int i)
{
    const fit_hole h = g_fit[i];
    while (i > 0 && g_fit[i - 1].size > h.size) {
        g_fit[i] = g_fit[i - 1];
        i--;
    }
    g_fit[i] = h;
}

static void fit_drop(int i)
{
    memmove(&g_fit[i], &g_fit[i + 1], sizeof(*g_fit) * (size_t)(g_nfit - i - 1));
    g_nfit--;
}

/* The free stretches of FIT_LEAST and more, but the largest, smallest first (the FIT_HOLES smallest), with the lock held. */
static void fit_walk(void)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    mg_addr at, end, largest_at = 0;
    SIZE_T largest = 0;
    int i;
    GetNativeSystemInfo(&si);
    at = g_fit_hi ? g_fit_lo : (mg_addr)si.lpMinimumApplicationAddress;
    end = g_fit_hi ? g_fit_hi : (mg_addr)si.lpMaximumApplicationAddress;
    g_nfit = 0;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        mg_addr lo = (mg_addr)info.BaseAddress, hi = lo + (mg_addr)info.RegionSize, start;
        if (lo < at) lo = at;
        if (hi > end) hi = end;
        /* (An allocation starts on Windows' 64 KB granularity; a free range after a DLL's image may start on a page.) */
        start = (lo + 0xFFFF) & ~(mg_addr)0xFFFF;
        if (info.State == MEM_FREE && hi > start && hi - start >= FIT_LEAST) {
            const SIZE_T size = (SIZE_T)(hi - start);
            if (size > largest) {
                largest = size;
                largest_at = start;
            }
            if (g_nfit < FIT_HOLES) {
                g_fit[g_nfit].at = start;
                g_fit[g_nfit].size = size;
                fit_place(g_nfit++);
            } else if (size < g_fit[FIT_HOLES - 1].size) {
                g_fit[FIT_HOLES - 1].at = start;
                g_fit[FIT_HOLES - 1].size = size;
                fit_place(FIT_HOLES - 1);
            }
        }
        at = (mg_addr)info.BaseAddress + (mg_addr)info.RegionSize;
    }
    for (i = 0; i < g_nfit; i++)
        if (g_fit[i].at == largest_at) {
            fit_drop(i);
            break;
        }
}

void *mg_mem_alloc_fit(size_t size, bool watched)
{
    const DWORD type = MEM_RESERVE | MEM_COMMIT | (watched ? MEM_WRITE_WATCH : 0);
    void *p = NULL;
    bool refused = false;
    int pass, i;
    if (size < FIT_LEAST || (sizeof(void *) != 4 && !g_fit_hi)) return NULL;
    size = (size + 0xFFFF) & ~(size_t)0xFFFF;
    AcquireSRWLockExclusive(&g_fit_lock);
    for (pass = 0; pass < 2 && !p && !refused; pass++) {
        const ULONGLONG now = GetTickCount64();
        /* (The space walked at the first, and again when none of the holes known holds it, at most once a second.) */
        if (!g_fit_walked || (pass && now >= g_fit_next)) {
            fit_walk();
            g_fit_walked = now ? now : 1;
            g_fit_next = now + (g_nfit ? FIT_WALK_MS : FIT_NONE_MS);
        } else if (pass) {
            break;
        }
        for (i = 0; i < g_nfit && !p; i++) {
            MEMORY_BASIC_INFORMATION info;
            if (g_fit[i].size < size) continue;
            p = valloc((void *)g_fit[i].at, size, type, PAGE_READWRITE);
            if (p) {
                g_fit[i].at += size;
                g_fit[i].size -= size;
                if (g_fit[i].size < FIT_LEAST) fit_drop(i);
                else fit_place(i);
            } else if (VirtualQuery((LPCVOID)g_fit[i].at, &info, sizeof(info)) == sizeof(info) && info.State == MEM_FREE &&
                       (mg_addr)info.BaseAddress + (mg_addr)info.RegionSize - g_fit[i].at >= size) {
                /* (Refused with the place free: the kind of memory, a write watch where there is none, not the place.) */
                refused = true;
            } else {
                /* Its place taken meanwhile, by an allocation of anyone's. */
                fit_drop(i--);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_fit_lock);
    return p;
}

void mg_mem_fit_window(void *lo, void *hi)
{
    AcquireSRWLockExclusive(&g_fit_lock);
    g_fit_lo = (mg_addr)lo;
    g_fit_hi = (mg_addr)hi;
    g_nfit = 0;
    g_fit_walked = g_fit_next = 0;
    ReleaseSRWLockExclusive(&g_fit_lock);
}

/* (A store into a page Windows watches costs nothing: the watch stays as it is, and the caller takes every page for written.) */
void mg_mem_watch_open(void *p, size_t size)
{
    (void)p;
    (void)size;
}

int mg_mem_written_pages(void *p, size_t size, u32 *out, int max, bool reset)
{
    enum { CHUNK = 256 };
    PVOID pages[CHUNK];
    int n = 0;
    size_t at;
    /* A chunk at a time: GetWriteWatch fills an array of addresses. */
    for (at = 0; at < size; at += (size_t)CHUNK * MG_PAGE) {
        size_t span = size - at < (size_t)CHUNK * MG_PAGE ? size - at : (size_t)CHUNK * MG_PAGE;
        ULONG_PTR count = CHUNK;
        ULONG granularity = 0;
        ULONG_PTR i;
        if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, (u8 *)p + at, span, pages, &count, &granularity) != 0) return -1;
        /* (Pages of the host's granularity, each that many of MG_PAGE.) */
        for (i = 0; i < count; i++) {
            u32 first = (u32)(((u8 *)pages[i] - (u8 *)p) / MG_PAGE), k, each = granularity > MG_PAGE ? granularity / MG_PAGE : 1;
            for (k = 0; k < each; k++) {
                if (n == max) return -1;
                out[n++] = first + k;
            }
        }
    }
    return n;
}

/* kernel32's FlushProcessWriteBuffers (kernelbase's where kernel32 is not loaded, ntdll's NtFlushProcessWriteBuffers else). */
typedef void(WINAPI *flush_writes_fn)(void);
static flush_writes_fn g_flush_writes;
static bool g_flush_writes_tried;

bool mg_mem_flush_writes(void)
{
    if (!g_flush_writes_tried) {
        static const LPCWSTR dlls[] = { L"kernel32.dll", L"kernelbase.dll", L"ntdll.dll" };
        static const char *const names[] = { "FlushProcessWriteBuffers", "FlushProcessWriteBuffers", "NtFlushProcessWriteBuffers" };
        size_t i;
        for (i = 0; i < MG_COUNT(dlls) && !g_flush_writes; i++) {
            HMODULE m = GetModuleHandleW(dlls[i]);
            if (m) g_flush_writes = (flush_writes_fn)(void *)GetProcAddress(m, names[i]);
        }
        g_flush_writes_tried = true;
    }
    if (!g_flush_writes) return false;
    g_flush_writes();
    return true;
}

static u64 (*g_limit)(void), (*g_usage)(void);
void mg_mem_set_probe(u64 (*limit)(void), u64 (*usage)(void)) { g_limit = limit; g_usage = usage; }
u64 mg_mem_limit(void) { return g_limit ? g_limit() : 0; }
u64 mg_mem_usage(void) { return g_usage ? g_usage() : 0; }

/* GlobalMemoryStatusEx's ullAvailPhys, read again after 100 ms: in KB and ms, words a reader cannot see half written. */
static u64 (*g_available_probe)(void);
static volatile u32 g_available_kb, g_available_ms;
void mg_mem_set_available_probe(u64 (*available)(void)) { g_available_probe = available; }
u64 mg_mem_available(void)
{
    const u32 now = (u32)(mg_time_monotonic_ns() / 1000000ull);
    if (g_available_probe) return g_available_probe();
    if (!g_available_ms || now - g_available_ms >= 100) {
        MEMORYSTATUSEX m;
        m.dwLength = sizeof(m);
        g_available_kb = GlobalMemoryStatusEx(&m) ? (u32)(m.ullAvailPhys >> 10) : 0;
        g_available_ms = now ? now : 1;
    }
    return (u64)g_available_kb << 10;
}

u64 mg_mem_physical(void)
{
    static volatile LONG asked;
    static u64 total;
    if (!InterlockedCompareExchange(&asked, 1, 0)) {
        MEMORYSTATUSEX m;
        m.dwLength = sizeof(m);
        total = GlobalMemoryStatusEx(&m) ? (u64)m.ullTotalPhys : 0;
        MemoryBarrier();
        InterlockedExchange(&asked, 2);
    }
    while (asked != 2) Sleep(0);
    return total;
}

/*
 * NtQueryInformationProcess's VM counters (ProcessVmCounters, 3), looked up once: what kernel32's GetProcessMemoryInfo
 * reads, which an app's API set does not have. Nothing in it allocates or locks: the collector reads it with the world
 * stopped.
 */
typedef LONG(NTAPI *query_process_fn)(HANDLE process, ULONG what, PVOID out, ULONG size, PULONG got);
static query_process_fn g_query_process;
static volatile LONG g_query_process_tried;

u64 mg_mem_page_faults(void)
{
    struct {
        SIZE_T peak_virtual, virtual_size;
        ULONG page_faults;
        SIZE_T peak_working_set, working_set, quota_peak_paged, quota_paged, quota_peak_nonpaged, quota_nonpaged, pagefile, peak_pagefile;
    } vm;
    if (!g_query_process_tried) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        g_query_process = ntdll ? (query_process_fn)(void *)GetProcAddress(ntdll, "NtQueryInformationProcess") : NULL;
        g_query_process_tried = 1;
    }
    if (!g_query_process || g_query_process(GetCurrentProcess(), 3, &vm, (ULONG)sizeof(vm), NULL) < 0) return 0;
    return vm.page_faults;
}

/*
 * The process's commit charge as Windows counts it (ProcessVmCounters again, VM_COUNTERS_EX2): its private commit
 * (PrivateUsage), and the commit of the pagefile-backed sections it made, charged to it (SharedCommitUsage: a 200 MB
 * section, +200 MB as it is made, on Windows 11). An older Windows that has no EX2 says the first alone: the second
 * (u64)-1.
 */
bool mg_mem_commit_charge(u64 *private_bytes, u64 *shared_bytes)
{
    struct {
        SIZE_T peak_virtual, virtual_size;
        ULONG page_faults;
        SIZE_T peak_working_set, working_set, quota_peak_paged, quota_paged, quota_peak_nonpaged, quota_nonpaged, pagefile, peak_pagefile;
        SIZE_T private_usage;
        SIZE_T private_working_set;
        ULONGLONG shared_commit;
    } vm;
    if (!g_query_process_tried) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        g_query_process = ntdll ? (query_process_fn)(void *)GetProcAddress(ntdll, "NtQueryInformationProcess") : NULL;
        g_query_process_tried = 1;
    }
    if (!g_query_process) return false;
    memset(&vm, 0, sizeof(vm));
    if (g_query_process(GetCurrentProcess(), 3, &vm, (ULONG)sizeof(vm), NULL) >= 0) {
        *private_bytes = vm.private_usage;
        *shared_bytes = vm.shared_commit;
        return true;
    }
    /* (VM_COUNTERS_EX: up to PrivateUsage.) */
    if (g_query_process(GetCurrentProcess(), 3, &vm, (ULONG)((u8 *)&vm.private_working_set - (u8 *)&vm), NULL) >= 0) {
        *private_bytes = vm.private_usage;
        *shared_bytes = (u64)-1;
        return true;
    }
    return false;
}

bool mg_mem_commit_peak(u64 *peak_bytes)
{
    struct {
        SIZE_T peak_virtual, virtual_size;
        ULONG page_faults;
        SIZE_T peak_working_set, working_set, quota_peak_paged, quota_paged, quota_peak_nonpaged, quota_nonpaged, pagefile, peak_pagefile;
    } vm;
    if (!g_query_process_tried) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        g_query_process = ntdll ? (query_process_fn)(void *)GetProcAddress(ntdll, "NtQueryInformationProcess") : NULL;
        g_query_process_tried = 1;
    }
    if (!g_query_process || g_query_process(GetCurrentProcess(), 3, &vm, (ULONG)sizeof(vm), NULL) < 0) return false;
    *peak_bytes = vm.peak_pagefile;
    return true;
}

/* --------------------------------------------------------------- threads */

struct mg_thread {
    HANDLE h;                          /* the creator's, for joining: closed by a join or a detach */
    HANDLE self;                       /* the thread's own, for interrupting it: there for as long as it runs */
    mg_thread_fn fn;
    void *arg;
    DWORD id;
    /* Other threads using `self` right now (self_take): the thread, ending, closes it only once there are none. */
    volatile LONG users;
    /* An interruption under way (mg_thread_interrupt): what the thread was doing, to go back to. */
    volatile LONG interrupted;
    CONTEXT was;
#if defined(_M_ARM64)
    /* Its TEB, taken as it started: what x18 is in every function of its (x18_check). 0 for one the layer did not see start. */
    DWORD64 teb;
#endif
    /*
     * For the processor's profile (mg_thread_each): its name, its place in the list of the threads mg_thread_start started,
     * how deep it is in the layer's waits now (written by the thread alone, read by the profile as it is), and the profile's
     * word.
     */
    char name[24];
    mg_thread *list_prev, *list_next;
    bool listed;
    volatile LONG waits;
    void *volatile note;
    /* The waits it came out of (mg_thread_wakes): written by the thread alone. */
    volatile LONG wakes;
    /*
     * What it waits on (mg_thread_wait_of), as its latest wait began, and what it said of its next wait (mg_thread_wait_say);
     * written by the thread alone.
     */
    volatile LONG wait_kind;
    const char *volatile wait_what;
    volatile bool wait_said;
    const void *volatile wait_on, *volatile wait_caller;
    const mg_thread *volatile wait_holder;
    const char *wait_say;
    /*
     * What held it up (mg_thread_held_up): its time in the layer's waits (the outermost, in the performance counter's ticks;
     * written by the thread alone), and the stops other threads made of it (mg_thread_suspend to mg_thread_resume).
     */
    LONGLONG wait_from;
    volatile LONGLONG waited;
    volatile LONG stops;
    volatile LONGLONG stop_from, stopped;
    /*
     * Its priority (mg_thread_set_priority, prio_apply): the level asked, whether it is an app's thread the watch of starved
     * threads may lift (mg_thread_runs_app_code), whether it is lifted now and how many times it has been, and the count of
     * changes each application of them goes by. The watch's own (watch_main): the cycles it last read and since when they
     * have not grown.
     */
    volatile LONG prio_level, prio_app, prio_lifted, prio_lifts, prio_seq;
    ULONG64 watch_cycles;
    LONGLONG watch_since;
    /*
     * The level a thread waiting for a lock it holds lifted it to (mg_lock_acquire), PRIO_HELD_BIAS above it (0: none), and
     * how many of the layer's locks it holds (written by the thread alone): it goes back to its own level as it lets go of
     * the last. And since when the watch has seen it lifted so (watch_one), which puts it back after a second at most.
     */
    volatile LONG prio_held;
    LONG locks_held;
    LONGLONG held_since;
};

static MG_THREAD_LOCAL mg_thread *t_current;
/* How many threads the watch of starved threads has lifted now (mg_thread_watch_starved). */
static volatile LONG g_lifted_now;

static LONGLONG qpc_now(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

/*
 * The calling thread waits in one of the layer's waits from here to WAIT_END (mg_thread_waiting): nothing for a thread not
 * ours. WAIT_BEGIN_ON says what it waits on (mg_thread_wait_of): the kind, the lock's name or what the thread said of the wait,
 * the address, the wait's caller and a holder; written before the wait counts, the record of the wait before it overwritten.
 */
#if defined(_MSC_VER)
#define WAIT_CALLER() ((const void *)_ReturnAddress())
#else
#define WAIT_CALLER() ((const void *)__builtin_return_address(0))
#endif
#define WAIT_BEGIN_ON(kind, name, on, holder)                                   \
    mg_thread *const waiter_ = t_current;                                       \
    if (waiter_) {                                                              \
        waiter_->wait_kind = (kind);                                            \
        waiter_->wait_what = waiter_->wait_say ? waiter_->wait_say : (name);    \
        waiter_->wait_said = waiter_->wait_say != NULL;                         \
        waiter_->wait_say = NULL;                                               \
        waiter_->wait_on = (on);                                                \
        waiter_->wait_caller = WAIT_CALLER();                                   \
        waiter_->wait_holder = (holder);                                        \
        if (waiter_->waits++ == 0) waiter_->wait_from = qpc_now();              \
    }
#define WAIT_END()                     \
    if (waiter_ && --waiter_->waits == 0) waiter_->waited += qpc_now() - waiter_->wait_from, waiter_->wakes++

/* A handle of the calling thread's own: GetCurrentThread's means "the caller" to whoever uses it. */
static HANDLE own_handle(void)
{
    HANDLE h = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS)) return NULL;
    return h;
}

/*
 * Another thread's use of a thread's own handle -- to stop it, read its registers or its times, or interrupt it: taken
 * and given back, so that the thread, ending, closes the handle only once nobody is using it. Closed under a user, the
 * handle made the user's next call one on an invalid handle, which an app's process is ended for (or, here, an exception
 * the handler logged from the profiler's thread, which then stood still: urent, on the page after asking for its SMS
 * code), or one on whatever object was given that number next. NULL when the handle has gone.
 */
static HANDLE self_take(mg_thread *t)
{
    HANDLE h;
    InterlockedIncrement(&t->users);
    h = (HANDLE)InterlockedCompareExchangePointer((PVOID volatile *)&t->self, NULL, NULL);
    if (!h) InterlockedDecrement(&t->users);
    return h;
}

static void self_give(mg_thread *t) { InterlockedDecrement(&t->users); }

/* The thread is about to end: nobody interrupts it from here on (the core has stopped asking by now). */
static void close_own_handle(mg_thread *t)
{
    HANDLE h = (HANDLE)InterlockedExchangePointer((PVOID volatile *)&t->self, NULL);
    /* (A use already under way takes a moment: a stop and a read of the registers, or of the times.) */
    while (InterlockedCompareExchange(&t->users, 0, 0) != 0) SwitchToThread();
    if (h) CloseHandle(h);
}

static void (*volatile g_end_hook)(void);
void mg_thread_set_end_hook(void (*fn)(void)) { g_end_hook = fn; }

static volatile LONG g_live_threads;
u32 mg_thread_live_count(void) { return (u32)g_live_threads; }

/*
 * The threads mg_thread_start started that run now, for the processor's profile (mg_thread_each): each joins the list as it
 * starts and leaves it as it ends, before anyone may free it (mg_thread_join returns after that). The list is held only
 * while it is copied (mg_thread_each).
 */
static SRWLOCK g_list_lock = SRWLOCK_INIT;
static mg_thread *g_list;
static void (*volatile g_leave_hook)(mg_thread *t);

void mg_thread_set_leave_hook(void (*fn)(mg_thread *t)) { g_leave_hook = fn; }

static void list_join(mg_thread *t)
{
    AcquireSRWLockExclusive(&g_list_lock);
    t->list_prev = NULL;
    t->list_next = g_list;
    if (g_list) g_list->list_prev = t;
    g_list = t;
    t->listed = true;
    ReleaseSRWLockExclusive(&g_list_lock);
}

/* On the thread itself, as it ends: its last time counted (the leave hook), then off the list. */
static void list_leave(mg_thread *t)
{
    void (*hook)(mg_thread *) = g_leave_hook;
    if (!t || !t->listed) return;
    if (hook) hook(t);
    /* (Lifted as it ends: no longer counted among the lifted, mg_thread_watch_starved.) */
    if (InterlockedExchange(&t->prio_lifted, 0)) InterlockedDecrement(&g_lifted_now);
    AcquireSRWLockExclusive(&g_list_lock);
    if (t->list_prev) t->list_prev->list_next = t->list_next;
    else g_list = t->list_next;
    if (t->list_next) t->list_next->list_prev = t->list_prev;
    t->listed = false;
    ReleaseSRWLockExclusive(&g_list_lock);
}

/*
 * `fn` for each thread of the list, the list not held meanwhile: it is copied under a shared hold, and each thread copied is
 * kept from ending (its users, as self_take: close_own_handle waits for them, and mg_thread_join for that) until `fn` has
 * been called for every one. The profile's round stops threads one after another, and a stop lasts until the thread runs
 * again -- 6 to 30 ms on average for Facebook's threads on the HP Elite x3 (873), a round every 25 ms: with the list held
 * all along, a thread that started (list_join) waited for the round, and so did the main thread in HandlerThread.getLooper
 * for it. A thread that ends meanwhile waits for the round instead, once (close_own_handle); one already gone is passed by.
 */
void mg_thread_each(void (*fn)(mg_thread *t, void *user), void *user)
{
    static SRWLOCK each = SRWLOCK_INIT;  /* the copy's: one caller at a time */
    static mg_thread **copy;
    static size_t cap;
    size_t n = 0, i;
    mg_thread *t;
    AcquireSRWLockExclusive(&each);
    AcquireSRWLockShared(&g_list_lock);
    for (t = g_list; t; t = t->list_next) n++;
    if (n > cap) {
        /* (Grown under the hold, the list's length known.) */
        mg_thread **more = (mg_thread **)realloc(copy, (n + 64) * sizeof(*copy));
        if (more) {
            copy = more;
            cap = n + 64;
        }
    }
    n = 0;
    for (t = g_list; t && n < cap; t = t->list_next)
        if (self_take(t)) copy[n++] = t;
    ReleaseSRWLockShared(&g_list_lock);
    for (i = 0; i < n; i++) fn(copy[i], user);
    for (i = 0; i < n; i++) self_give(copy[i]);
    ReleaseSRWLockExclusive(&each);
}

const char *mg_thread_name(const mg_thread *t) { return t ? t->name : ""; }
bool mg_thread_waiting(const mg_thread *t) { return t && t->waits > 0; }

bool mg_thread_wait_of(const mg_thread *t, mg_thread_wait *w)
{
    memset(w, 0, sizeof(*w));
    if (!t || t->waits <= 0) return false;
    w->kind = (int)t->wait_kind;
    w->what = t->wait_what;
    w->said = t->wait_said;
    w->on = t->wait_on;
    w->from = t->wait_caller;
    w->holder = t->wait_holder;
    return true;
}

void mg_thread_wait_say(const char *what)
{
    if (t_current) t_current->wait_say = what;
}

bool mg_thread_name_if_live(const mg_thread *t, char *out, size_t cap)
{
    mg_thread *x;
    bool found = false;
    if (!cap) return false;
    out[0] = 0;
    if (!t) return false;
    AcquireSRWLockShared(&g_list_lock);
    for (x = g_list; x && x != t; x = x->list_next) {}
    if (x) {
        mg_strlcpy(out, x->name, cap);
        found = true;
    }
    ReleaseSRWLockShared(&g_list_lock);
    return found;
}

bool mg_thread_hold(mg_thread *t) { return t && self_take(t) != NULL; }
void mg_thread_let_go(mg_thread *t)
{
    if (t) self_give(t);
}

static u64 qpc_ns(LONGLONG ticks)
{
    return ticks <= 0 ? 0 : mg_ticks_ns((u64)ticks);
}

void mg_thread_held_up(mg_thread *t, u64 *waited_ns, u32 *stops, u64 *stopped_ns)
{
    if (!t) t = t_current;
    *waited_ns = t ? qpc_ns(t->waited) : 0;
    *stops = t ? (u32)t->stops : 0;
    *stopped_ns = t ? qpc_ns(t->stopped) : 0;
}
void *volatile *mg_thread_note(mg_thread *t) { return &t->note; }
u32 mg_thread_wakes(mg_thread *t) { return t ? (u32)t->wakes : 0; }

static void thread_cleanup(void)
{
    if (g_end_hook) g_end_hook();
#ifdef MG_WP81
    mg_looper_thread_end();
    mg_wp81_retry_release();
#endif
}

static DWORD WINAPI thread_main(LPVOID p)
{
    mg_thread *t = (mg_thread *)p;
    InterlockedIncrement(&g_live_threads);
    t->id = GetCurrentThreadId();
    t->self = own_handle();
#if defined(_M_ARM64)
    t->teb = (DWORD64)(DWORD_PTR)NtCurrentTeb();
#endif
    t_current = t;
    list_join(t);
    t->fn(t->arg);
    thread_cleanup();
    list_leave(t);
    close_own_handle(t);
    InterlockedDecrement(&g_live_threads);
    return 0;
}

/* ------------------------------------------------------------- priorities */

/*
 * The level a starved thread is lifted to (watch_main): above normal, an app's display threads' (nice -4 to -15), which it
 * then takes turns with, and above the collector's markers and the app's threads at normal or below. Not highest: lifted
 * threads above the main thread would keep it from a core as they were kept, a few of them for a round each.
 */
#define PRIO_LIFT 1

static int windows_priority(int level)
{
    static const int levels[] = { THREAD_PRIORITY_LOWEST, THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL,
                                  THREAD_PRIORITY_HIGHEST, THREAD_PRIORITY_TIME_CRITICAL };
    return levels[level < -2 ? 0 : level > 3 ? 5 : level + 2];
}

static LONG read_long(volatile LONG *p) { return InterlockedCompareExchange(p, 0, 0); }

/* (mg_thread.prio_held is the level a lock's waiter lifted it to, this above it: 0 is none.) */
#define PRIO_HELD_BIAS 8
/* The highest a lock's waiter lifts its holder to: highest, not time-critical (the processor's profile, the watch). */
#define PRIO_HELD_MOST 2

/* The level a thread is to run at: as asked, or the watch's while it is lifted, or a lock's waiter's while it holds the lock. */
static int prio_effective(mg_thread *t)
{
    const int level = (int)read_long(&t->prio_level), held = (int)read_long(&t->prio_held);
    int effective = read_long(&t->prio_lifted) && level < PRIO_LIFT ? PRIO_LIFT : level;
    if (held && held - PRIO_HELD_BIAS > effective) effective = held - PRIO_HELD_BIAS;
    return effective;
}

/*
 * A thread's priority as it is now (its level asked, its lift) given to Windows, by whoever changed it, with no lock held: a
 * thread that lowers its own priority loses its core at once to any ready thread above it, and a lock held then would stay
 * held until it got a core again -- the watch, which would lift it, waiting for the lock. Whoever changes it counts the
 * change (prio_seq) after; an application that finds a change made since it began goes again, so that the last one made is
 * of the last state, whichever thread makes it.
 */
static bool prio_apply(mg_thread *t, HANDLE h)
{
    for (;;) {
        const LONG seq = read_long(&t->prio_seq);
        const bool ok = SetThreadPriority(h, windows_priority(prio_effective(t))) != 0;
        if (read_long(&t->prio_seq) == seq) return ok;
    }
}

/*
 * Priority inheritance for the layer's locks. A thread below normal or at the lowest -- an app's pool threads, Facebook's
 * hundred of them -- that holds a lock and loses its core keeps it held for as long as threads above it keep the cores
 * busy: Windows runs the highest ready thread, and lifts a starved one only after about four seconds (the watch of starved
 * threads, after a tenth of a second). Whoever waits meanwhile waits that long: Facebook's main thread waited for the Java
 * heap's lock and the runtime's lock, held by "lowpool[1]", "actvpool[0]", "CombinedTP5", 0.2 to 0.3 s in some ten seconds
 * of its feed (the HP Elite x3, 0.1.0.881), and the collector waited 108 ms before a stop for the locks it takes. Linux's
 * scheduler gives such a thread a share of the processor and it lets go soon. Here a waiter above the holder lifts it to its
 * own level (highest at most) as it begins to wait, and the holder goes back to its own as it lets go of the last lock it
 * holds -- with no lock held, so that losing its core then keeps nobody waiting (prio_apply).
 */
static volatile LONG g_lock_lifts;

u32 mg_thread_lock_lifts(void) { return (u32)read_long(&g_lock_lifts); }

static void lock_holder_lift(mg_thread *holder, mg_thread *waiter)
{
    int mine = prio_effective(waiter), depth;
    if (mine > PRIO_HELD_MOST) mine = PRIO_HELD_MOST;
    /*
     * And the holder's holder, where the holder itself waits for another of the layer's locks (as it said, WAIT_BEGIN_ON): the
     * collector at a stop holds the runtime's lock while it waits for the Java heap's, which a thread at the lowest holds.
     */
    for (depth = 0; holder && holder != waiter && depth < 4; depth++) {
        LONG was;
        HANDLE h;
        if (mine <= prio_effective(holder)) return;
        do {
            was = read_long(&holder->prio_held);
            if (was && was - PRIO_HELD_BIAS >= mine) return;
        } while (InterlockedCompareExchange(&holder->prio_held, mine + PRIO_HELD_BIAS, was) != was);
        InterlockedIncrement(&holder->prio_seq);
        InterlockedIncrement(&g_lock_lifts);
        if (!(h = self_take(holder))) return;
        prio_apply(holder, h);
        self_give(holder);
        holder = holder->waits > 0 && read_long(&holder->wait_kind) == MG_WAIT_LOCK ? (mg_thread *)holder->wait_holder : NULL;
    }
}

/* The calling thread has let go of the last of the layer's locks it held: back to its own level, if a waiter lifted it. */
static void lock_held_end(mg_thread *me)
{
    if (!InterlockedExchange(&me->prio_held, 0)) return;
    InterlockedIncrement(&me->prio_seq);
    prio_apply(me, GetCurrentThread());
}

void mg_thread_runs_app_code(void)
{
    if (t_current) InterlockedExchange(&t_current->prio_app, 1);
    mg_thread_set_priority(NULL, -1);
}

void mg_thread_set_app(mg_thread *t)
{
    if (t) InterlockedExchange(&t->prio_app, 1);
}

/* (Windows' priorities are kept: the watch of starved threads lifts one kept from running.) */
void mg_thread_priorities_off(void) { }
/* (Windows lifts a starved thread itself, and the watch of starved threads does: mg_thread_watch_starved.) */
int mg_thread_lift_begin(void) { return -1; }
void mg_thread_lift_end(int was) { (void)was; }

bool mg_thread_set_priority(mg_thread *t, int level)
{
    HANDLE h;
    bool ok;
    if (!t) t = t_current;
    if (!t) return SetThreadPriority(GetCurrentThread(), windows_priority(level)) != 0;
    /*
     * (The level it has already: nothing to tell Windows. Facebook sets its main thread's again every two seconds. Only for a
     * thread the layer started, which runs at Windows' normal until its first: one it did not start may run at any.)
     */
    if (InterlockedExchange(&t->prio_level, level) == level && t->listed) return true;
    InterlockedIncrement(&t->prio_seq);
    if (t == t_current || t->id == GetCurrentThreadId()) return prio_apply(t, GetCurrentThread());
    h = self_take(t);
    if (!h) return false;
    ok = prio_apply(t, h);
    self_give(t);
    return ok;
}

int mg_thread_priority(mg_thread *t, u32 *lifts)
{
    if (!t) t = t_current;
    if (lifts) *lifts = t ? (u32)read_long(&t->prio_lifts) : 0;
    return t ? (int)read_long(&t->prio_level) : 0;
}

mg_thread *mg_thread_current(void)
{
    if (!t_current) {
        mg_thread *t = (mg_thread *)mg_alloc(sizeof(*t));
        t->id = GetCurrentThreadId();
        t->self = own_handle();
#if defined(_M_ARM64)
        t->teb = (DWORD64)(DWORD_PTR)NtCurrentTeb();
#endif
        t_current = t;
    }
    return t_current;
}

/*
 * The fastest cores' CPU set ids (GetSystemCpuSetInformation, Windows 10: the sets of the highest EfficiencyClass), asked
 * once. None where every core is of one class -- nothing to choose -- or the functions are not there.
 */
typedef BOOL(WINAPI *cpu_set_info_fn)(void *, ULONG, PULONG, HANDLE, ULONG);
typedef BOOL(WINAPI *thread_cpu_sets_fn)(HANDLE, const ULONG *, ULONG);
static ULONG g_fast_sets[64];
static ULONG g_fast_count;
static thread_cpu_sets_fn g_set_thread_sets;
static volatile LONG g_fast_asked;
/* The fastest class's logical processors as an affinity mask, for the flag fast-cores-hard (mg_host_fast_cores_hard). */
static DWORD_PTR g_fast_class_mask;
static volatile LONG g_fast_hard;

static void fast_cores_ask(void)
{
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    cpu_set_info_fn info = kernel ? (cpu_set_info_fn)(void *)GetProcAddress(kernel, "GetSystemCpuSetInformation") : NULL;
    ULONG size = 0, at, n = 0;
    BYTE best = 0, worst = 255;
    BYTE *buf;
    g_set_thread_sets = kernel ? (thread_cpu_sets_fn)(void *)GetProcAddress(kernel, "SetThreadSelectedCpuSets") : NULL;
    if (!info || !g_set_thread_sets) {
        mg_info("host: the cores cannot be chosen: %s is not there", !info ? "GetSystemCpuSetInformation" : "SetThreadSelectedCpuSets");
        return;
    }
    info(NULL, 0, &size, GetCurrentProcess(), 0);
    if (!size || !(buf = (BYTE *)malloc(size))) return;
    if (info(buf, size, &size, GetCurrentProcess(), 0)) {
        /*
         * SYSTEM_CPU_SET_INFORMATION: Size (DWORD), Type (DWORD), then CpuSet: Id (DWORD, +8), Group (WORD, +12),
         * LogicalProcessorIndex (+14), CoreIndex (+15), LastLevelCacheIndex (+16), NumaNodeIndex (+17), EfficiencyClass
         * (+18), AllFlags (+19: Parked 1, Allocated 2, AllocatedToTargetProcess 4, RealTime 8) ... Every set counts, parked
         * or not: which cores are parked or idled by the power driver changes from moment to moment (the Lumia 950 XL's
         * arm64 port idles one or two of its Cortex-A57s at times), the class does not. (Until 0.1.0.912 the flags were
         * read for the class: there the parked cores were taken for the fastest.)
         */
        char said[600];
        size_t used = 0;
        said[0] = 0;
        for (at = 0; at + 24 <= size;) {
            DWORD len = *(DWORD *)(buf + at), type = *(DWORD *)(buf + at + 4);
            if (!len) break;
            if (type == 0) {
                BYTE cls = buf[at + 18], flags = buf[at + 19];
                if (cls > best) best = cls;
                if (cls < worst) worst = cls;
                if (used + 40 < sizeof(said))
                    used += (size_t)snprintf(said + used, sizeof(said) - used, "%s%u class %u%s%s", used ? ", " : "",
                                             (unsigned)buf[at + 14], (unsigned)cls, flags & 1 ? " parked" : "",
                                             flags & 2 ? " allocated" : "");
            }
            at += len;
        }
        mg_info("host: the cores' CPU sets (logical processor, efficiency class, parked now): %s", said);
        if (best > worst) {
            for (at = 0; at + 24 <= size && n < 64;) {
                DWORD len = *(DWORD *)(buf + at), type = *(DWORD *)(buf + at + 4);
                if (!len) break;
                if (type == 0 && buf[at + 18] == best) {
                    g_fast_sets[n++] = *(DWORD *)(buf + at + 8);
                    if (buf[at + 14] < sizeof(DWORD_PTR) * 8 && *(WORD *)(buf + at + 12) == 0)
                        g_fast_class_mask |= (DWORD_PTR)1 << buf[at + 14];
                }
                at += len;
            }
            mg_info("host: the fastest cores are the %lu of efficiency class %u (of classes %u to %u)", (unsigned long)n, (unsigned)best,
                    (unsigned)worst, (unsigned)best);
        } else {
            /*
             * Every core of one class, as Windows 10 Mobile says of a Snapdragon 820's two clusters (2.15 and 1.6 GHz): the
             * fastest by their highest clock instead (NtPowerInformation's ProcessorInformation, MaxMhz), the cores whose
             * clock is the highest of all, each CPU set by its logical processor's index.
             */
            typedef LONG(WINAPI * power_fn)(int, void *, ULONG, void *, ULONG);
            typedef struct { ULONG number, max_mhz, current_mhz, mhz_limit, max_idle, current_idle; } power_info;
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            power_fn power = ntdll ? (power_fn)(void *)GetProcAddress(ntdll, "NtPowerInformation") : NULL;
            power_info cores[64];
            ULONG count = 0, i, top = 0, low = 0xFFFFFFFFu;
            LONG status = -1;
            SYSTEM_INFO system;
            memset(cores, 0, sizeof(cores));
            GetNativeSystemInfo(&system);
            count = system.dwNumberOfProcessors < 64 ? system.dwNumberOfProcessors : 64;
            if (power && count) status = power(11 /* ProcessorInformation */, NULL, 0, cores, (ULONG)(count * sizeof(power_info)));
            if (status < 0) count = 0;
            for (i = 0; i < count; i++) {
                if (cores[i].max_mhz > top) top = cores[i].max_mhz;
                if (cores[i].max_mhz < low) low = cores[i].max_mhz;
            }
            if (count && top > low) {
                for (at = 0; at + 24 <= size && n < 64;) {
                    DWORD len = *(DWORD *)(buf + at), type = *(DWORD *)(buf + at + 4);
                    BYTE logical;
                    if (!len) break;
                    logical = buf[at + 14];
                    if (type == 0 && logical < count && cores[logical].max_mhz == top) g_fast_sets[n++] = *(DWORD *)(buf + at + 8);
                    at += len;
                }
                mg_info("host: every core is of efficiency class %u: the fastest are the %lu at %lu MHz (of %lu cores, %lu to %lu MHz)",
                        (unsigned)best, (unsigned long)n, (unsigned long)top, (unsigned long)count, (unsigned long)low, (unsigned long)top);
            } else {
                mg_info("host: every core is of efficiency class %u%s: no faster ones to choose (NtPowerInformation %s, status 0x%lx, %lu cores, "
                        "%lu to %lu MHz)", (unsigned)best, count ? " and runs at the same highest clock" : "", power ? "there" : "not there",
                        (unsigned long)status, (unsigned long)count, (unsigned long)(count ? low : 0), (unsigned long)top);
            }
        }
    } else {
        mg_info("host: the CPU sets could not be read (error %lu): the cores cannot be chosen", (unsigned long)GetLastError());
    }
    free(buf);
    g_fast_count = n;
}

/*
 * Where there are no CPU sets to choose by -- Windows 10 Mobile: on the HP Elite x3 the flag fast-cores found none, every
 * thread "the cores cannot be chosen here" -- the fastest cores by their highest clock (NtPowerInformation's
 * ProcessorInformation, each processor's MaxMhz), and a thread kept on them by SetThreadAffinityMask, which the phone's
 * kernel32 has (not its kernelbase, which an app's imports name; reVC's Windows 10 Mobile port pinned its threads so). A
 * Snapdragon 820: cores 2 and 3, its Kryo cores at 2.15 GHz, beside 0 and 1 at 1.59. Let go of, a thread may run on any.
 */
typedef DWORD_PTR(WINAPI *thread_affinity_fn)(HANDLE, DWORD_PTR);
typedef LONG(NTAPI *power_information_fn)(int, void *, ULONG, void *, ULONG);

/*
 * A chain of 16 dependent integer operations (an exclusive or and an add, 8 times), each of one cycle on every core this
 * runs on (Cortex-A53/A57/Kryo, x86-64): iterations a second times 16 are the core's clock while the chain runs. The
 * loop's own count and branch go beside the chain, not in it. The constant comes through a volatile so that nothing
 * folds the chain.
 */
static volatile ULONG64 g_clock_chain_key = 0x9e3779b97f4a7c15ull;

static MG_NOINLINE ULONG64 clock_chain(ULONG64 x, ULONG64 key, ULONG iterations)
{
    ULONG i;
    for (i = 0; i < iterations; i++) {
        x = (x ^ key) + 1; x = (x ^ key) + 1; x = (x ^ key) + 1; x = (x ^ key) + 1;
        x = (x ^ key) + 1; x = (x ^ key) + 1; x = (x ^ key) + 1; x = (x ^ key) + 1;
    }
    return x;
}

/*
 * The clock a thread running on the calling thread's core gets, in MHz: the fastest of 8 runs of the chain of 64 000
 * operations each (32 us at 2 GHz), after `warm` seconds of it, so that a core woken from idle has been asked to go
 * faster and a run Windows cut into for another thread does not count. 0 where the counter says nothing.
 */
static ULONG measured_mhz(double warm)
{
    static volatile ULONG64 sink;
    LARGE_INTEGER freq, a, b;
    ULONG64 key = g_clock_chain_key, x = (ULONG64)(uintptr_t)&freq;
    double best = 0;
    int run;
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) return 0;
    QueryPerformanceCounter(&a);
    do { /* the warm-up */
        x = clock_chain(x, key, 2000);
        QueryPerformanceCounter(&b);
    } while ((double)(b.QuadPart - a.QuadPart) / (double)freq.QuadPart < warm);
    for (run = 0; run < 8; run++) {
        double seconds;
        QueryPerformanceCounter(&a);
        x = clock_chain(x, key, 4000);
        QueryPerformanceCounter(&b);
        seconds = (double)(b.QuadPart - a.QuadPart) / (double)freq.QuadPart;
        if (seconds > 0 && 64000.0 / seconds > best) best = 64000.0 / seconds;
    }
    sink = x;
    return (ULONG)(best / 1e6 + 0.5);
}

bool mg_host_core_clocks(char *out, size_t size)
{
    struct { ULONG number, max_mhz, current_mhz, mhz_limit, max_idle_state, current_idle_state; } cores[32];
    static power_information_fn power;
    static thread_affinity_fn affinity;
    static volatile LONG looked;
    SYSTEM_INFO si;
    ULONG n, i;
    size_t at = 0;
    if (!size) return false;
    out[0] = 0;
    if (!looked) {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll"), kernel = GetModuleHandleW(L"kernel32.dll");
        power = nt ? (power_information_fn)(void *)GetProcAddress(nt, "NtPowerInformation") : NULL;
        affinity = kernel ? (thread_affinity_fn)(void *)GetProcAddress(kernel, "SetThreadAffinityMask") : NULL;
        InterlockedExchange(&looked, 1);
    }
    if (!power) return false;
    GetNativeSystemInfo(&si);
    n = si.dwNumberOfProcessors < MG_COUNT(cores) ? si.dwNumberOfProcessors : (ULONG)MG_COUNT(cores);
    if (n > sizeof(DWORD_PTR) * 8) n = sizeof(DWORD_PTR) * 8;
    memset(cores, 0, sizeof(cores));
    /* POWER_INFORMATION_LEVEL ProcessorInformation (11): a PROCESSOR_POWER_INFORMATION for each processor. */
    if (!n || power(11, NULL, 0, cores, (ULONG)(n * sizeof(cores[0]))) < 0) return false;
    for (i = 0; i < n && at + 80 < size; i++) {
        ULONG mhz = 0;
        if (affinity && cores[i].number < sizeof(DWORD_PTR) * 8) {
            DWORD_PTR was = affinity(GetCurrentThread(), (DWORD_PTR)1 << cores[i].number);
            if (was) {
                /*
                 * A cluster's cores share one clock, which the phone raises some tens of milliseconds after one of them
                 * gets busy (the Lumia 950 XL's Cortex-A57s: 959 MHz after 5 ms, 1246 after longer): the first core of each
                 * highest clock (a cluster, as near as Windows says) is kept busy 100 ms first, the others 5 ms.
                 */
                ULONG k;
                bool first = true;
                for (k = 0; k < i; k++)
                    if (cores[k].max_mhz == cores[i].max_mhz) first = false;
                Sleep(0); /* onto that core */
                mhz = measured_mhz(first ? 0.1 : 0.005);
                affinity(GetCurrentThread(), was);
            }
        }
        if (mhz)
            at += (size_t)snprintf(out + at, size - at, "%score %lu %lu MHz (Windows: %lu/%lu/%lu, idle %lu)", i ? ", " : "",
                                   (unsigned long)cores[i].number, (unsigned long)mhz, (unsigned long)cores[i].current_mhz,
                                   (unsigned long)cores[i].mhz_limit, (unsigned long)cores[i].max_mhz,
                                   (unsigned long)cores[i].current_idle_state);
        else
            at += (size_t)snprintf(out + at, size - at, "%score %lu not measured (Windows: %lu/%lu/%lu, idle %lu)", i ? ", " : "",
                                   (unsigned long)cores[i].number, (unsigned long)cores[i].current_mhz,
                                   (unsigned long)cores[i].mhz_limit, (unsigned long)cores[i].max_mhz,
                                   (unsigned long)cores[i].current_idle_state);
    }
    return true;
}
static thread_affinity_fn g_set_affinity;
static DWORD_PTR g_fast_mask, g_any_mask;

static void fast_mask_ask(void)
{
    struct { ULONG number, max_mhz, current_mhz, mhz_limit, max_idle_state, current_idle_state; } cores[32];
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll"), nt = GetModuleHandleW(L"ntdll.dll");
    power_information_fn power = nt ? (power_information_fn)(void *)GetProcAddress(nt, "NtPowerInformation") : NULL;
    ULONG n, i, best = 0, worst = ~0u;
    SYSTEM_INFO si;
    char said[160]; /* 32 numbers of two digits and their commas at most */
    size_t used = 0;
    g_set_affinity = kernel ? (thread_affinity_fn)(void *)GetProcAddress(kernel, "SetThreadAffinityMask") : NULL;
    if (!g_set_affinity || !power) return;
    GetNativeSystemInfo(&si);
    n = si.dwNumberOfProcessors;
    if (n > sizeof(DWORD_PTR) * 8) n = sizeof(DWORD_PTR) * 8;
    if (n > MG_COUNT(cores)) n = MG_COUNT(cores);
    memset(cores, 0, sizeof(cores));
    /* POWER_INFORMATION_LEVEL ProcessorInformation (11): a PROCESSOR_POWER_INFORMATION for each processor. */
    if (power(11, NULL, 0, cores, (ULONG)(n * sizeof(cores[0]))) < 0) return;
    for (i = 0; i < n; i++) {
        if (cores[i].max_mhz > best) best = cores[i].max_mhz;
        if (cores[i].max_mhz < worst) worst = cores[i].max_mhz;
    }
    if (!best || best <= worst) return;
    said[0] = 0;
    for (i = 0; i < n; i++)
        if (cores[i].max_mhz == best && cores[i].number < n) {
            g_fast_mask |= (DWORD_PTR)1 << cores[i].number;
            used += (size_t)snprintf(said + used, used < sizeof(said) ? sizeof(said) - used : 0, "%s%lu", used ? ", " : "",
                                     (unsigned long)cores[i].number);
        }
    g_any_mask = n >= sizeof(DWORD_PTR) * 8 ? ~(DWORD_PTR)0 : (((DWORD_PTR)1 << n) - 1);
    if (g_fast_mask)
        mg_info("host: no CPU sets to choose by: the fastest cores are %s (%lu MHz at most, the others %lu), threads kept on "
                "them with SetThreadAffinityMask", said, (unsigned long)best, (unsigned long)worst);
}

#if defined(_M_ARM)
/*
 * Unwinding on a copy of a stack: RtlVirtualUnwind reads the frames it restores from at sp and from the frame pointer, so
 * both are moved into the copy before each step (and the registers a step brings back that point into the stack are the
 * thread's own addresses again). RtlLookupFunctionEntry takes the loader's tables' lock: this runs after the thread was let
 * go, never while it is stopped, so a thread stopped holding that lock cannot hold the profiler up.
 */
typedef PRUNTIME_FUNCTION(WINAPI *lookup_fn)(DWORD, PDWORD, void *);
typedef PEXCEPTION_ROUTINE(WINAPI *unwind_fn)(DWORD, DWORD, DWORD, PRUNTIME_FUNCTION, PCONTEXT, PVOID *, PDWORD, void *);

int mg_host_unwind(const mg_thread_regs *regs, const void *stack, mg_addr at, size_t len, mg_addr *out, int max)
{
    static lookup_fn lookup;
    static unwind_fn unwind;
    static volatile LONG asked;
    CONTEXT c;
    const mg_addr lo = at, hi = at + (mg_addr)len, copy = (mg_addr)stack;
    int found = 0, step;
    if (!InterlockedExchange(&asked, 1)) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        lookup = ntdll ? (lookup_fn)(void *)GetProcAddress(ntdll, "RtlLookupFunctionEntry") : NULL;
        unwind = ntdll ? (unwind_fn)(void *)GetProcAddress(ntdll, "RtlVirtualUnwind") : NULL;
    }
    if (!lookup || !unwind || !regs || !stack || regs->sp < lo || regs->sp >= hi) return 0;
    memset(&c, 0, sizeof(c));
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    c.R0 = regs->r[0], c.R1 = regs->r[1], c.R2 = regs->r[2], c.R3 = regs->r[3], c.R4 = regs->r[4], c.R5 = regs->r[5];
    c.R6 = regs->r[6], c.R7 = regs->r[7], c.R8 = regs->r[8], c.R9 = regs->r[9], c.R10 = regs->r[10], c.R11 = regs->r[11];
    c.R12 = regs->r[12];
    c.Lr = regs->r[13];
    c.Sp = regs->sp;
    c.Pc = regs->pc;
    c.Cpsr = regs->flags;
    for (step = 0; step <= max && found < max; step++) {
        DWORD base = 0, pc = (DWORD)(c.Pc & ~1u), handler_frame = 0;
        PVOID handler_data = NULL;
        PRUNTIME_FUNCTION f;
        /* (A caller's return address is just after its call: looked up a halfword before, inside the call.) */
        f = lookup(step ? pc - 2 : pc, &base, NULL);
        if (!f) {
            /* A leaf with no unwinding of its own: its caller is in lr, the stack as it was. Only for the frame stopped in. */
            if (step) break;
            c.Pc = c.Lr;
        } else {
            DWORD sp = c.Sp, r11 = c.R11;
            /* Into the copy. */
            if (sp < lo || sp >= hi) break;
            c.Sp = (DWORD)(copy + (sp - lo));
            if (r11 >= lo && r11 < hi) c.R11 = (DWORD)(copy + (r11 - lo));
            unwind(0 /* UNW_FLAG_NHANDLER */, base, step ? pc - 2 : pc, f, &c, &handler_data, &handler_frame, NULL);
            /* And back: the thread's own addresses. */
            if (c.Sp < copy || c.Sp > copy + len) break;
            c.Sp = (DWORD)(lo + (c.Sp - copy));
            if (c.R11 >= copy && c.R11 < copy + len) c.R11 = (DWORD)(lo + (c.R11 - copy));
        }
        if (!(c.Pc & ~1u) || (c.Pc & ~1u) == pc) break;
        out[found++] = (mg_addr)c.Pc;
    }
    return found;
}
#elif defined(_M_X64) || defined(_M_ARM64)
/*
 * The same on x64 and ARM64 (trace-profile-stacks): RtlVirtualUnwind on the copy, sp and the frame pointer (rbp, x29) moved
 * into it before each step and back after. A frame of code with no unwinding table (the core's ELF, an app's library) ends
 * the walk, but for the one the thread was stopped in: a leaf, whose caller is at [rsp] on x64, in lr on ARM64.
 */
typedef PRUNTIME_FUNCTION(WINAPI *lookup_fn)(DWORD64, PDWORD64, void *);
typedef PEXCEPTION_ROUTINE(WINAPI *unwind_fn)(DWORD, DWORD64, DWORD64, PRUNTIME_FUNCTION, PCONTEXT, PVOID *, PDWORD64, void *);

int mg_host_unwind(const mg_thread_regs *regs, const void *stack, mg_addr at, size_t len, mg_addr *out, int max)
{
    static lookup_fn lookup;
    static unwind_fn unwind;
    static volatile LONG asked;
    CONTEXT c;
    const DWORD64 lo = at, hi = at + (DWORD64)len, copy = (DWORD64)(mg_addr)stack;
    int found = 0, step, i;
    if (!InterlockedExchange(&asked, 1)) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        lookup = ntdll ? (lookup_fn)(void *)GetProcAddress(ntdll, "RtlLookupFunctionEntry") : NULL;
        unwind = ntdll ? (unwind_fn)(void *)GetProcAddress(ntdll, "RtlVirtualUnwind") : NULL;
    }
    if (!lookup || !unwind || !regs || !stack || regs->sp < lo || regs->sp >= hi) return 0;
    memset(&c, 0, sizeof(c));
#if defined(_M_X64)
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    c.Rax = regs->r[0], c.Rcx = regs->r[1], c.Rdx = regs->r[2], c.Rbx = regs->r[3], c.Rbp = regs->r[4], c.Rsi = regs->r[5];
    c.Rdi = regs->r[6], c.R8 = regs->r[7], c.R9 = regs->r[8], c.R10 = regs->r[9], c.R11 = regs->r[10], c.R12 = regs->r[11];
    c.R13 = regs->r[12], c.R14 = regs->r[13], c.R15 = regs->r[14];
    c.Rsp = regs->sp;
    c.Rip = regs->pc;
    c.EFlags = regs->flags;
#define UW_SP c.Rsp
#define UW_FP c.Rbp
#define UW_PC c.Rip
#else
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    for (i = 0; i < 29; i++) c.X[i] = regs->r[i];
    c.Fp = regs->r[29];
    c.Lr = regs->r[30];
    c.Sp = regs->sp;
    c.Pc = regs->pc;
    c.Cpsr = regs->flags;
#define UW_SP c.Sp
#define UW_FP c.Fp
#define UW_PC c.Pc
#endif
    (void)i;
    for (step = 0; step <= max && found < max; step++) {
        DWORD64 base = 0, pc = UW_PC, frame = 0;
        PVOID handler_data = NULL;
        PRUNTIME_FUNCTION f;
        /* (A caller's return address is just after its call: looked up a byte -- an instruction on ARM64 -- before.) */
#if defined(_M_X64)
        f = lookup(step ? pc - 1 : pc, &base, NULL);
#else
        f = lookup(step ? pc - 4 : pc, &base, NULL);
#endif
        if (!f) {
            if (step) break;
#if defined(_M_X64)
            if (c.Rsp < lo || c.Rsp + 8 > hi) break;
            c.Rip = *(const DWORD64 *)(copy + (c.Rsp - lo));
            c.Rsp += 8;
#else
            c.Pc = c.Lr;
#endif
        } else {
            DWORD64 sp = UW_SP, fp = UW_FP;
            if (sp < lo || sp >= hi) break;
            UW_SP = copy + (sp - lo);
            if (fp >= lo && fp < hi) UW_FP = copy + (fp - lo);
            unwind(0 /* UNW_FLAG_NHANDLER */, base, pc, f, &c, &handler_data, &frame, NULL);
            if (UW_SP < copy || UW_SP > copy + len) break;
            UW_SP = lo + (UW_SP - copy);
            if (UW_FP >= copy && UW_FP < copy + len) UW_FP = lo + (UW_FP - copy);
        }
        if (!UW_PC || UW_PC == pc) break;
        out[found++] = (mg_addr)UW_PC;
    }
#undef UW_SP
#undef UW_FP
#undef UW_PC
    return found;
}
#else
int mg_host_unwind(const mg_thread_regs *regs, const void *stack, mg_addr at, size_t len, mg_addr *out, int max)
{
    (void)regs;
    (void)stack;
    (void)at;
    (void)len;
    (void)out;
    (void)max;
    return 0;
}
#endif

bool mg_host_has_fast_cores(void)
{
    if (!InterlockedExchange(&g_fast_asked, 1)) {
        fast_cores_ask();
        if (!g_fast_count || !g_set_thread_sets) fast_mask_ask();
    }
    return (g_fast_count > 0 && g_set_thread_sets != NULL) || (g_fast_mask && g_set_affinity);
}

bool mg_host_fast_cores_hard(void)
{
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    SYSTEM_INFO si;
    if (!InterlockedExchange(&g_fast_asked, 1)) {
        fast_cores_ask();
        if (!g_fast_count || !g_set_thread_sets) fast_mask_ask();
    }
    if (!g_set_affinity) g_set_affinity = kernel ? (thread_affinity_fn)(void *)GetProcAddress(kernel, "SetThreadAffinityMask") : NULL;
    if (!g_any_mask) {
        GetNativeSystemInfo(&si);
        g_any_mask = si.dwNumberOfProcessors >= sizeof(DWORD_PTR) * 8 ? ~(DWORD_PTR)0 : (((DWORD_PTR)1 << si.dwNumberOfProcessors) - 1);
    }
    if (!g_set_affinity || !(g_fast_class_mask || g_fast_mask)) return false;
    InterlockedExchange(&g_fast_hard, 1);
    return true;
}

bool mg_thread_prefer_fast_cores(mg_thread *t, bool on)
{
    HANDLE h;
    BOOL ok;
    if (!InterlockedExchange(&g_fast_asked, 1)) {
        fast_cores_ask();
        if (!g_fast_count || !g_set_thread_sets) fast_mask_ask();
    }
    if (g_fast_hard) {
        DWORD_PTR mask = on ? (g_fast_class_mask ? g_fast_class_mask : g_fast_mask) : g_any_mask;
        if (!t || t->id == GetCurrentThreadId()) return g_set_affinity(GetCurrentThread(), mask) != 0;
        h = self_take(t);
        if (!h) return false;
        ok = g_set_affinity(h, mask) != 0;
        self_give(t);
        return ok != 0;
    }
    if ((!g_fast_count || !g_set_thread_sets) && g_fast_mask && g_set_affinity) {
        if (!t || t->id == GetCurrentThreadId()) return g_set_affinity(GetCurrentThread(), on ? g_fast_mask : g_any_mask) != 0;
        h = self_take(t);
        if (!h) return false;
        ok = g_set_affinity(h, on ? g_fast_mask : g_any_mask) != 0;
        self_give(t);
        return ok != 0;
    }
    if (!g_fast_count || !g_set_thread_sets) return false;
    if (!t || t->id == GetCurrentThreadId()) return g_set_thread_sets(GetCurrentThread(), on ? g_fast_sets : NULL, on ? g_fast_count : 0) != 0;
    h = self_take(t);
    if (!h) return false;
    ok = g_set_thread_sets(h, on ? g_fast_sets : NULL, on ? g_fast_count : 0);
    self_give(t);
    return ok != 0;
}

/* GetThreadTimes and GetProcessTimes count in 100 ns; Windows adds to them at each tick of its clock (some 15.6 ms). */
static u64 filetime_100ns(const FILETIME *f) { return (u64)f->dwHighDateTime << 32 | f->dwLowDateTime; }

u64 mg_thread_cpu_ns(mg_thread *t)
{
    FILETIME created, ended, kernel, user;
    HANDLE h = t ? self_take(t) : GetCurrentThread();
    BOOL ok = h && GetThreadTimes(h, &created, &ended, &kernel, &user);
    if (t && h) self_give(t);
    if (!ok) return 0;
    return (filetime_100ns(&kernel) + filetime_100ns(&user)) * 100ull;
}

u64 mg_process_cpu_ns(void)
{
    FILETIME created, ended, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &ended, &kernel, &user)) return 0;
    return (filetime_100ns(&kernel) + filetime_100ns(&user)) * 100ull;
}

/* (Found by name: the app partition's headers may leave it out; kernel32 has it on every Windows 10.) */
typedef BOOL(WINAPI *thread_cycles_fn)(HANDLE, PULONG64);
static thread_cycles_fn g_thread_cycles;
static volatile LONG g_thread_cycles_asked;

u64 mg_thread_cycles(mg_thread *t)
{
    ULONG64 cycles = 0;
    HANDLE h;
    BOOL ok;
    if (!InterlockedCompareExchange(&g_thread_cycles_asked, 1, 0)) {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        g_thread_cycles = kernel ? (thread_cycles_fn)(void *)GetProcAddress(kernel, "QueryThreadCycleTime") : NULL;
        InterlockedExchange(&g_thread_cycles_asked, 2);
    }
    while (g_thread_cycles_asked != 2) SwitchToThread();
    if (!g_thread_cycles) return mg_thread_cpu_ns(t);
    h = t ? self_take(t) : GetCurrentThread();
    ok = h && g_thread_cycles(h, &cycles);
    if (t && h) self_give(t);
    return ok ? (u64)cycles : 0;
}

bool mg_thread_cpu_parts(mg_thread *t, u64 *user_ns, u64 *kernel_ns)
{
    FILETIME created, ended, kernel, user;
    HANDLE h = t ? self_take(t) : GetCurrentThread();
    BOOL ok = h && GetThreadTimes(h, &created, &ended, &kernel, &user);
    if (t && h) self_give(t);
    *user_ns = ok ? filetime_100ns(&user) * 100ull : 0;
    *kernel_ns = ok ? filetime_100ns(&kernel) * 100ull : 0;
    return ok != 0;
}

/* (Found by name, as QueryThreadCycleTime.) */
typedef BOOL(WINAPI *system_times_fn)(FILETIME *, FILETIME *, FILETIME *);
static system_times_fn g_system_times;
static volatile LONG g_system_times_asked;

bool mg_machine_cpu_ns(u64 *idle, u64 *all)
{
    FILETIME fi, fk, fu;
    if (!InterlockedCompareExchange(&g_system_times_asked, 1, 0)) {
        HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
        g_system_times = kernel ? (system_times_fn)(void *)GetProcAddress(kernel, "GetSystemTimes") : NULL;
        InterlockedExchange(&g_system_times_asked, 2);
    }
    while (g_system_times_asked != 2) SwitchToThread();
    *idle = *all = 0;
    if (!g_system_times || !g_system_times(&fi, &fk, &fu)) return false;
    /* (The kernel's time has the idle time in it.) */
    *idle = filetime_100ns(&fi) * 100ull;
    *all = (filetime_100ns(&fk) + filetime_100ns(&fu)) * 100ull;
    return true;
}

/* ------------------------------------------------------- the watch of starved threads */

/*
 * Windows runs the ready threads of the highest priority and no other: a thread below normal gets no core while four threads
 * above it are ready on four cores, until the balance-set manager lifts it after about four seconds. An app's threads run
 * below normal (mg_thread_runs_app_code), its display threads above (nice -4 and below), and the collector's markers,
 * hurried, at normal: Facebook's new threads on the HP Elite x3 (0.1.0.879) waited 0.95 to 2.2 s for a core right where
 * they lowered their own priority, and its main thread waited for them in HandlerThread.getLooper. Linux's scheduler gives
 * a thread of a higher nice value a share of the processor -- a tenth of a nice-0 thread's at nice 10 --, never nothing.
 * Measured on the PC, four cores (prio_bench, a thread made at normal that lowers itself below normal, then 1 ms of work):
 * four busy threads above normal, 4.5 s on average, 6.2 at most; four busy below normal beside it, 1.1 ms; with a watch
 * that lifts it after it has not run for 25 to 50 ms, 141 ms.
 *
 * So every 25 ms the watch reads the cycles of each thread the layer started that is in none of the layer's waits; an
 * app's thread at normal or below that has not run for `g_watch_after` is lifted above normal (PRIO_LIFT), to take turns
 * with the app's display threads and go before everything below them, and put back to its own level as soon as it has
 * run, or is found in a wait: a round or so in every `g_watch_after` while it is starved, about the share Linux gives it.
 * No more threads are lifted at once than the machine has cores (g_lifted_most). A thread found not
 * running and in none of the layer's waits is waiting for a core, stopped, or in a wait of Windows' (a file read, a
 * socket): a lift of the last costs nothing until it wakes, and then a round at most. The cycles read are counted by the
 * level each thread ran at (g_ran), for the log's lines on what ran meanwhile (mg_thread_ran_by_priority).
 */
static volatile LONG g_watch_on;
static LONGLONG g_watch_after;         /* in the performance counter's ticks */
/* How many threads may be lifted at once (g_lifted_now): as many as the machine has cores, the rest waiting for the next rounds. */
static LONG g_lifted_most;
static volatile LONG64 g_ran[MG_PRIO_RAN];

static void watch_lift(mg_thread *t, HANDLE h, bool lift)
{
    if (lift) {
        InterlockedExchange(&t->prio_lifted, 1);
        InterlockedIncrement(&g_lifted_now);
        InterlockedIncrement(&t->prio_lifts);
    } else if (InterlockedExchange(&t->prio_lifted, 0)) {
        InterlockedDecrement(&g_lifted_now);
    }
    InterlockedIncrement(&t->prio_seq);
    prio_apply(t, h);
}

/* How long a lock's waiter's lift of its holder may last (lock_holder_lift), in the performance counter's ticks: a second. */
static LONGLONG g_held_most;

static void watch_one(mg_thread *t, HANDLE h, LONGLONG now)
{
    const bool lifted = read_long(&t->prio_lifted) != 0;
    ULONG64 cycles = 0;
    /*
     * A lift by a lock's waiter that has lasted a second: the thread put back to its own level. Its holder lets go of its last
     * lock long before, as a rule; one that went on holding one (or let go of it on another thread) is not left lifted.
     */
    if (!read_long(&t->prio_held)) {
        t->held_since = 0;
    } else if (!t->held_since) {
        t->held_since = now;
    } else if (now - t->held_since >= g_held_most && InterlockedExchange(&t->prio_held, 0)) {
        t->held_since = 0;
        InterlockedIncrement(&t->prio_seq);
        prio_apply(t, h);
    }
    if (!t->watch_since) t->watch_since = now;
    if (t->waits > 0) {
        /* (In a wait: it ran to get there, and is not waiting for a core; its cycles are read when it is out again.) */
        t->watch_since = now;
        if (lifted) watch_lift(t, h, false);
        return;
    }
    if (!g_thread_cycles(h, &cycles)) return;
    if (cycles != t->watch_cycles) {
        if (cycles > t->watch_cycles) {
            const int level = (int)read_long(&t->prio_level);
            InterlockedExchangeAdd64(&g_ran[lifted ? 6 : level < -2 ? 0 : level > 3 ? 5 : level + 2], (LONG64)(cycles - t->watch_cycles));
        }
        t->watch_cycles = cycles;
        t->watch_since = now;
        if (lifted) watch_lift(t, h, false);
        return;
    }
    if (!lifted && read_long(&t->prio_app) && read_long(&t->prio_level) <= 0 && now - t->watch_since >= g_watch_after &&
        read_long(&g_lifted_now) < g_lifted_most)
        watch_lift(t, h, true);
}

/* (The core's word on the system timer, below: whether the app is seen or heard.) */
static volatile LONG g_timer_want;

static MG_HOSTCB void watch_main(void *unused)
{
    static mg_thread **copy;
    static HANDLE *handles;
    static size_t cap;
    mg_thread *const self = t_current;
    (void)unused;
    /* (Above every thread it lifts, as the processor's profile is above every thread it stops.) */
    mg_thread_set_priority(NULL, 3);
    for (;;) {
        size_t n = 0, i;
        mg_thread *t;
        LONGLONG now;
        /*
         * Every 25 ms while the app is seen or heard; every 250 while it is neither (g_timer_want, the core's word:
         * mg_host_timer_fine), when nothing of it draws or plays and a starving thread costs the user nothing -- its rounds
         * woke the process forty times a second in the background, each a look at all its threads (Spotify's 300).
         */
        Sleep(g_timer_want ? 25 : 250);
        /* The list copied under a shared hold, each thread kept from ending until it has been looked at (as mg_thread_each,
           whose copy the profile's round holds while it stops threads one after another: not waited for here). */
        AcquireSRWLockShared(&g_list_lock);
        for (t = g_list; t; t = t->list_next) n++;
        if (n > cap) {
            mg_thread **more = (mg_thread **)realloc(copy, (n + 64) * sizeof(*copy));
            HANDLE *more_h = more ? (HANDLE *)realloc(handles, (n + 64) * sizeof(*handles)) : NULL;
            if (more) copy = more;
            if (more_h) {
                handles = more_h;
                cap = n + 64;
            }
        }
        n = 0;
        for (t = g_list; t && n < cap; t = t->list_next) {
            HANDLE h;
            if (t == self || !(h = self_take(t))) continue;
            copy[n] = t;
            handles[n++] = h;
        }
        ReleaseSRWLockShared(&g_list_lock);
        now = qpc_now();
        for (i = 0; i < n; i++) {
            watch_one(copy[i], handles[i], now);
            self_give(copy[i]);
        }
    }
}

void mg_thread_watch_starved(u64 after_ns)
{
    static LARGE_INTEGER freq;
    mg_thread *t;
    if (InterlockedCompareExchange(&g_watch_on, 1, 0)) return;
    /* (Its cycles are what says a thread ran: without QueryThreadCycleTime, no watch.) */
    (void)mg_thread_cycles(NULL);
    if (!g_thread_cycles) {
        InterlockedExchange(&g_watch_on, 0);
        return;
    }
    QueryPerformanceFrequency(&freq);
    g_lifted_most = (LONG)mg_cpu_count();
    if (g_lifted_most < 1) g_lifted_most = 1;
    g_watch_after = (LONGLONG)(after_ns / 1000ull) * freq.QuadPart / 1000000;
    g_held_most = freq.QuadPart;
    t = mg_thread_start(watch_main, NULL, (size_t)64 << 10, "starved watch");
    if (!t) {
        InterlockedExchange(&g_watch_on, 0);
        return;
    }
    mg_thread_detach(t);
}

bool mg_thread_ran_by_priority(u64 ran[MG_PRIO_RAN])
{
    int i;
    for (i = 0; i < MG_PRIO_RAN; i++) ran[i] = (u64)InterlockedCompareExchange64(&g_ran[i], 0, 0);
    return read_long(&g_watch_on) != 0;
}

/* -------------------------------------------- x18 of a stopped thread, Windows ARM64 */

/*
 * Every function of Windows' on ARM64 reads the thread's TEB through x18, and KiUserExceptionDispatcher does not put it
 * back: a thread whose x18 is something else ends at its next exception, in RtlDispatchException, before any handler of
 * the core's runs (GitHub issue 4: `ldr x8, [x18, #0x60]` at +0xA0, Spotify on a Snapdragon X Elite). Android's compilers
 * leave x18 alone, and so is the core compiled (-ffixed-x18): where it goes bad is not known. So each time a thread is
 * stopped and its registers read -- the collector's stops (mg_thread_suspend), a signal's (mg_thread_interrupt) -- its
 * X18 is compared with its TEB, taken as it started; a pc where they differ is put in a table, once, and said
 * (mg_thread_set_x18_report) when no thread is stopped: nothing may be logged while one is, it may hold the log's lock.
 * That is after the last mg_thread_resume of the stops under way, and at the end of an interruption. A comparison and,
 * rarely, an interlocked exchange: cheap enough for every stop.
 *
 * Windows gives x18 only when it is asked for by name: CONTEXT_ARM64_X18 is in none of CONTEXT_FULL, CONTEXT_INTEGER and
 * CONTEXT_CONTROL ("in NT user-mode threads, x18 contains a pointer to the TEB and should generally not be set without
 * intending to", winnt.h). From 0.1.0.673, where this came in, to 0.1.0.698 it was not asked for, and what was compared
 * was the zero the context had been cleared to: every stop of every thread counted as one with x18 gone bad -- the
 * ARM64 logs of 0.1.0.678 have "x18 0000000000000000, not its TEB" at ntdll, dwrite, Megler.exe, the core and compiled
 * code alike, 4,400 such stops in three seconds of Spotify -- and no thread in guest code was interrupted for a signal
 * any more, mg_thread_interrupt leaving one whose x18 is bad. Now it is asked for (thread_context, below), into a context
 * whose X18 is first a value no TEB is: one that comes back so was not given, and is not compared (g_x18_not_read). It is
 * read only: a context that is written -- SetThreadContext's, the one NtContinue takes back -- names CONTEXT_FULL alone.
 * (Not run: there is no ARM64 Windows here. The interruptions' report says how many stops had no x18.)
 */
#if defined(_M_ARM64)
#ifndef CONTEXT_ARM64_X18
#define CONTEXT_ARM64_X18 (CONTEXT_ARM64 | 0x10L)
#endif
/* What a context's X18 is before Windows is asked for it: odd, which no TEB's address is. */
#define X18_NOT_READ 0x5831385831385831ull
/* Whether this Windows would not read a context with CONTEXT_ARM64_X18 named, and how many stops had no x18 given. */
static volatile LONG g_x18_no_flag, g_x18_not_read;
enum { X18_PLACES = 32 };
static struct x18_place {
    volatile LONG64 pc;                /* 0: the place is free */
    DWORD64 x18, teb;
    DWORD thread;
    volatile LONG ready, said;
} g_x18_places[X18_PLACES];
static volatile LONG g_x18_stops, g_x18_unsaid, g_stops_out;
static void (*volatile g_x18_report)(mg_addr pc, mg_addr x18, mg_addr teb, u32 thread, u32 stops);

/* `t` stopped, `c` its registers: whether x18 is not its TEB. Nothing allocated or logged here. */
static bool x18_check(const mg_thread *t, const CONTEXT *c)
{
    int i;
    if (!t->teb || c->X18 == t->teb) return false;
    if (c->X18 == X18_NOT_READ) {
        InterlockedIncrement(&g_x18_not_read);
        return false;
    }
    InterlockedIncrement(&g_x18_stops);
    for (i = 0; i < X18_PLACES && c->Pc; i++) {
        struct x18_place *p = &g_x18_places[i];
        LONG64 was = InterlockedCompareExchange64(&p->pc, (LONG64)c->Pc, 0);
        if (was == (LONG64)c->Pc) break;
        if (was) continue;
        p->x18 = c->X18;
        p->teb = t->teb;
        p->thread = t->id;
        InterlockedExchange(&p->ready, 1);
        InterlockedIncrement(&g_x18_unsaid);
        break;
    }
    return true;
}

/* What x18_check found and has not said, said: called where the caller has no thread stopped. */
static void x18_say(void)
{
    void (*report)(mg_addr, mg_addr, mg_addr, u32, u32) = g_x18_report;
    int i;
    if (!g_x18_unsaid || !report) return;
    for (i = 0; i < X18_PLACES; i++) {
        struct x18_place *p = &g_x18_places[i];
        if (!p->ready || InterlockedCompareExchange(&p->said, 1, 0) != 0) continue;
        InterlockedDecrement(&g_x18_unsaid);
        report((mg_addr)p->pc, (mg_addr)p->x18, (mg_addr)p->teb, (u32)p->thread, (u32)g_x18_stops);
    }
}
#endif

void mg_thread_set_x18_report(void (*fn)(mg_addr pc, mg_addr x18, mg_addr teb, u32 thread, u32 stops))
{
#if defined(_M_ARM64)
    g_x18_report = fn;
#else
    (void)fn;
#endif
}

/* -------------------------------------------- interrupting a thread in guest code */

static void (*g_interrupt_fn)(void);
static bool (*g_interrupt_in_guest)(mg_addr pc);

void mg_thread_set_interrupt(void (*fn)(void), bool (*in_guest_code)(mg_addr pc))
{
    g_interrupt_fn = fn;
    g_interrupt_in_guest = in_guest_code;
}

/* Raised by a thread that has finished an interruption, for the vectored handler to put it back where it was. */
#define EXCEPTION_MEGLER_RESUME 0xE04D4701u

#if defined(_M_ARM) || defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
#if WINAPI_FAMILY == WINAPI_FAMILY_APP
/* Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other (see AddVectoredExceptionHandler below). */
WINBASEAPI DWORD WINAPI SuspendThread(HANDLE hThread);
WINBASEAPI BOOL WINAPI GetThreadContext(HANDLE hThread, LPCONTEXT lpContext);
WINBASEAPI BOOL WINAPI SetThreadContext(HANDLE hThread, const CONTEXT *lpContext);
#endif

/*
 * Where an interrupted thread finds itself: on its own stack, below where it
 * was. It runs the function and then asks, through an exception, to be put
 * back; nothing here returns.
 */
/* What became of each request, counted: nothing may be logged while another thread is stopped (it may hold the log's lock). */
static volatile LONG g_int_no_handle, g_int_busy, g_int_suspend_failed, g_int_get_failed, g_int_elsewhere, g_int_in_kernel, g_int_set_failed,
    g_int_redirected, g_int_landed, g_int_resumed, g_int_error;
/* The stopped threads' registers an interruption read (stopped_context, below; the collector's stops read them so too, and
   have a report of their own: mg_thread_suspend_report), the ones of them that said whether the thread was in the kernel,
   and whether Windows would not be asked to say: "0 in the kernel at guest code" means something only with them. */
static volatile LONG g_ctx_read, g_ctx_said, g_ctx_no_request;

/*
 * Whether an interruption asks Windows where it stopped the thread, and leaves one it stopped in the kernel
 * (stopped_in_kernel, below): on x64 and x86, where that was proven (t_fs_access, t_signal_regs). Not on ARM32, which no
 * device has run it on: what its Windows answers CONTEXT_EXCEPTION_REQUEST is not known, and were it to say
 * CONTEXT_SERVICE_ACTIVE of a thread stopped in user mode, every interruption of guest code would be left, for ever. There
 * an interruption reads a thread's registers as 0.1.0.645 did, and takes them; whether ARM32's come back from NtContinue
 * not their own is what t_signal_regs of the phone's Self-test says.
 *
 * On ARM64 too from 0.1.0.699, though no ARM64 Windows has run it either. Its interruptions were all left anyway, from
 * 0.1.0.673 on, by the x18 check's mistake (above): the worst this can do is what was. And with that mended they are
 * back, on the kernel whose NtContinue gave x64 registers not the thread's own; .NET's runtime asks the same of an
 * ARM64 Windows before it sends a thread elsewhere. The report below tells what it answered.
 */
#if defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
#define ASK_WHERE_STOPPED 1
#else
#define ASK_WHERE_STOPPED 0
#endif

void mg_thread_interrupt_report(char *out, size_t size)
{
    snprintf(out, size,
             "%ld redirected, %ld landed, %ld resumed; %ld found the thread elsewhere, %ld in the kernel at guest code, %ld while it was still in one; failures: "
             "%ld no handle, %ld SuspendThread, %ld GetThreadContext, %ld SetThreadContext (last error %ld); %ld of %ld stops said whether the thread "
             "was in the kernel%s",
             (long)g_int_redirected, (long)g_int_landed, (long)g_int_resumed, (long)g_int_elsewhere, (long)g_int_in_kernel, (long)g_int_busy,
             (long)g_int_no_handle, (long)g_int_suspend_failed, (long)g_int_get_failed, (long)g_int_set_failed, (long)g_int_error, (long)g_ctx_said,
             (long)g_ctx_read, !ASK_WHERE_STOPPED ? " (not asked on this processor)" : g_ctx_no_request ? " (GetThreadContext would not be asked to)" : "");
#if defined(_M_ARM64)
    {
        /* (The collector's stops among them: x18_check is theirs too.) */
        size_t n = strlen(out);
        if (n < size)
            snprintf(out + n, size - n, "; x18 was not its TEB at %ld stops, not given by Windows at %ld%s", (long)g_x18_stops, (long)g_x18_not_read,
                     g_x18_no_flag ? " (GetThreadContext would not be asked for it)" : "");
    }
#endif
}

static void *scratch_word(void);
static void scratch_word_set(void *value);

static void interrupt_landing(mg_thread *t)
{
    ULONG_PTR arg = (ULONG_PTR)t;
    /* The patcher's word for a register (mg_guest_scratch_where): the thread may have been stopped in the middle of a piece
       of island that keeps one there, and what it runs here may use the word too. */
    void *scratch = scratch_word();
    InterlockedIncrement(&g_int_landed);
    g_interrupt_fn();
    scratch_word_set(scratch);
    RaiseException(EXCEPTION_MEGLER_RESUME, 0, 1, &arg);
    for (;;) Sleep(INFINITE);
}

#if defined(_M_IX86)
/* (x86 passes an argument on the stack, which is the stopped thread's to write: it finds its own instead.) */
static void interrupt_landing_x86(void) { interrupt_landing(t_current); }
#endif

/* Where a stopped thread is executing. */
static mg_addr context_pc(const CONTEXT *c)
{
#if defined(_M_ARM)
    return (mg_addr)(c->Pc & ~1u);
#elif defined(_M_X64)
    return (mg_addr)c->Rip;
#elif defined(_M_IX86)
    return (mg_addr)c->Eip;
#else
    return (mg_addr)c->Pc;
#endif
}

/* And its stack pointer. */
static mg_addr context_sp(const CONTEXT *c)
{
#if defined(_M_ARM)
    return (mg_addr)c->Sp;
#elif defined(_M_X64)
    return (mg_addr)c->Rsp;
#elif defined(_M_IX86)
    return (mg_addr)c->Esp;
#else
    return (mg_addr)c->Sp;
#endif
}

/*
 * A stopped thread's registers (thread_context: `flags` of them, and on ARM64 x18, to look at), with what Windows says of
 * where it stopped (stopped_context: `what` is CONTEXT_FULL, or less; CONTEXT_EXCEPTION_REQUEST, below) where it is asked
 * (ASK_WHERE_STOPPED). A Windows that would not take the request is asked without it from then on.
 */
static BOOL thread_context(HANDLE h, CONTEXT *ctx, DWORD flags)
{
    memset(ctx, 0, sizeof(*ctx));
#if defined(_M_ARM64)
    /* With x18, which is not among `flags` whatever they are (x18_check's account, above); without, where Windows will not. */
    ctx->X18 = X18_NOT_READ;
    if (!g_x18_no_flag) {
        ctx->ContextFlags = flags | CONTEXT_ARM64_X18;
        if (GetThreadContext(h, ctx)) return TRUE;
        memset(ctx, 0, sizeof(*ctx));
        ctx->X18 = X18_NOT_READ;
        ctx->ContextFlags = flags;
        if (!GetThreadContext(h, ctx)) return FALSE;
        InterlockedExchange(&g_x18_no_flag, 1);
        return TRUE;
    }
#endif
    ctx->ContextFlags = flags;
    return GetThreadContext(h, ctx);
}

static BOOL stopped_context(HANDLE h, CONTEXT *ctx, DWORD what)
{
    BOOL ok;
    bool ask = ASK_WHERE_STOPPED && !g_ctx_no_request;
    ok = thread_context(h, ctx, what | (ask ? CONTEXT_EXCEPTION_REQUEST : 0));
    if (!ok && ask) {
        ok = thread_context(h, ctx, what);
        if (ok) InterlockedExchange(&g_ctx_no_request, 1);
    }
    return ok;
}

/*
 * Whether the thread stopped in the kernel, in the middle of a system call or of an exception's dispatch: Windows says so
 * by CONTEXT_SERVICE_ACTIVE or CONTEXT_EXCEPTION_ACTIVE -- or, as .NET's runtime finds of x86 code on a 64-bit Windows and
 * ARM32 code on ARM64's, by leaving out CONTEXT_EXCEPTION_REPORTING, which is taken so once another context has had it.
 * Its pc may be one in guest code there: NtContinue, which puts a thread back after an interruption (the landing's
 * exception) or a fault, writes it before it returns. Not so the registers a function keeps for its caller: what Windows
 * gives of those on x64 is what the code that called NtContinue had in them. Sent to the landing from there, and put back
 * with them, a thread of t_fs_access spinning in guest code (core/tests/guest/t_basic.c) found rbx 0 and rsi and rdi two
 * addresses on its stack, once in some hundred calls -- each time an interruption had found it between the one before's
 * NtContinue and its return, and only then. Such a thread is left: the signals' pump tells it again a millisecond later
 * (bionic/mg_libc_misc.c). Never so where Windows is not asked (ASK_WHERE_STOPPED).
 */
#if ASK_WHERE_STOPPED
static volatile LONG g_ctx_reports;
#endif

static bool stopped_in_kernel(const CONTEXT *ctx)
{
#if !ASK_WHERE_STOPPED
    (void)ctx;
    return false;
#else
    if (!(ctx->ContextFlags & CONTEXT_EXCEPTION_REPORTING)) return g_ctx_reports != 0;
    if (!g_ctx_reports) InterlockedExchange(&g_ctx_reports, 1);
    return (ctx->ContextFlags & (CONTEXT_SERVICE_ACTIVE | CONTEXT_EXCEPTION_ACTIVE)) != 0;
#endif
}

bool mg_thread_interrupt(mg_thread *t) { return mg_thread_interrupt_on(t, 0, 0); }

bool mg_thread_interrupt_on(mg_thread *t, mg_addr stack_lo, mg_addr stack_hi)
{
    CONTEXT ctx;
    mg_addr sp;
    bool elsewhere;
    bool done = false;
    BOOL read;
    HANDLE h;
#if defined(_M_ARM64)
    bool x18_bad;
#endif
    if (!t || !g_interrupt_fn || !g_interrupt_in_guest || t->id == GetCurrentThreadId()) return false;
    h = self_take(t);
    if (!h) {
        InterlockedIncrement(&g_int_no_handle);
        return false;
    }
    /* One at a time for a thread: the place to go back to is kept in one slot. */
    if (InterlockedCompareExchange(&t->interrupted, 1, 0) != 0) {
        InterlockedIncrement(&g_int_busy);
        self_give(t);
        return false;
    }
    if (SuspendThread(h) == (DWORD)-1) {
        InterlockedExchange(&g_int_error, (LONG)GetLastError());
        InterlockedIncrement(&g_int_suspend_failed);
        InterlockedExchange(&t->interrupted, 0);
        self_give(t);
        return false;
    }
    read = stopped_context(h, &ctx, CONTEXT_FULL);
    if (read) {
        InterlockedIncrement(&g_ctx_read);
        if (ctx.ContextFlags & CONTEXT_EXCEPTION_REPORTING) InterlockedIncrement(&g_ctx_said);
    }
#if defined(_M_ARM64)
    x18_bad = read && x18_check(t, &ctx);
#endif
    if (!read) {
        InterlockedExchange(&g_int_error, (LONG)GetLastError());
        InterlockedIncrement(&g_int_get_failed);
    } else if (!g_interrupt_in_guest(context_pc(&ctx))) {
        InterlockedIncrement(&g_int_elsewhere);
    } else if (stopped_in_kernel(&ctx)) {
        InterlockedIncrement(&g_int_in_kernel);
#if defined(_M_ARM64)
    } else if (x18_bad) {
        /* (Not sent to the landing, whose exception would end the process at once with x18 so, before the table is said.) */
        InterlockedIncrement(&g_int_elsewhere);
#endif
    } else {
        ctx.ContextFlags = CONTEXT_FULL;
        t->was = ctx;
        /*
         * Nothing is written to the thread's stack from here: what lies below its stack pointer may be its guard page, which
         * only the thread itself may touch to grow the stack. It is sent to the landing as if called there, its argument in
         * a register, and writes its stack itself.
         */
        /* On the alternate signal stack asked for, from its top, unless the thread is on it already (mg_host.h). */
        sp = (mg_addr)context_sp(&ctx);
        elsewhere = stack_hi > stack_lo && (sp < stack_lo || sp >= stack_hi);
#if defined(_M_ARM)
        /* Android code keeps nothing below its stack pointer (a signal may land there at any time); the gap is for good measure. */
        ctx.Sp = elsewhere ? (DWORD)(stack_hi & ~(mg_addr)7) : (ctx.Sp - 512) & ~7u;
        ctx.R0 = (DWORD)(DWORD_PTR)t;
        ctx.Lr = 0;
        /* Thumb state both ways it can be said, and out of any IT block the thread was in. */
        ctx.Pc = (DWORD)(DWORD_PTR)interrupt_landing | 1u;
        ctx.Cpsr = (ctx.Cpsr & ~0x0600FC00u) | 0x20u;
#elif defined(_M_X64)
        /* Below the 128 bytes Android's x86_64 code may keep under its stack pointer (System V's red zone) and the gap; then
           as after a call: 8 below a 16-byte boundary, the return address's place, with Windows' shadow space above it. */
        ctx.Rsp = elsewhere ? ((DWORD64)stack_hi & ~(DWORD64)15) - 8 : ((ctx.Rsp - 128 - 512) & ~(DWORD64)15) - 8;
        ctx.Rcx = (DWORD64)(DWORD_PTR)t;
        ctx.Rip = (DWORD64)(DWORD_PTR)interrupt_landing;
#elif defined(_M_IX86)
        ctx.Esp = elsewhere ? ((DWORD)stack_hi & ~(DWORD)15) - 4 : ((ctx.Esp - 512) & ~(DWORD)15) - 4;
        ctx.Eip = (DWORD)(DWORD_PTR)interrupt_landing_x86;
#else
        ctx.Sp = elsewhere ? (DWORD64)stack_hi & ~(DWORD64)15 : (ctx.Sp - 512) & ~(DWORD64)15;
        ctx.X0 = (DWORD64)(DWORD_PTR)t;
        ctx.Lr = 0;
        ctx.Pc = (DWORD64)(DWORD_PTR)interrupt_landing;
#endif
        done = SetThreadContext(h, &ctx) != 0;
        if (done) InterlockedIncrement(&g_int_redirected);
        else {
            InterlockedExchange(&g_int_error, (LONG)GetLastError());
            InterlockedIncrement(&g_int_set_failed);
        }
    }
    if (!done) InterlockedExchange(&t->interrupted, 0);
    ResumeThread(h);
    self_give(t);
#if defined(_M_ARM64)
    /* (The caller, the signals' pump, has no thread stopped; none other may have either.) */
    if (!g_stops_out) x18_say();
#endif
    return done;
}
#else
void mg_thread_interrupt_report(char *out, size_t size) { snprintf(out, size, "not on this processor"); }

bool mg_thread_interrupt(mg_thread *t)
{
    (void)t;
    return false;
}

bool mg_thread_interrupt_on(mg_thread *t, mg_addr stack_lo, mg_addr stack_hi)
{
    (void)stack_lo;
    (void)stack_hi;
    return mg_thread_interrupt(t);
}
#endif

/* ------------------------------------------------------------ hardware breakpoints */

#if defined(_M_ARM)
/* DBGBCR: enabled, user mode only (PMC 0b10), the bytes of the word: a Thumb instruction's halfword, or all four for ARM. */
static DWORD bp_control(mg_addr at, bool thumb)
{
    DWORD bas = thumb ? ((at & 2) ? 0xCu : 0x3u) : 0xFu;
    return (bas << 5) | (2u << 1) | 1u;
}

/*
 * The process's hardware breakpoints (mg_breakpoint_add), as each guest thread's context takes them: Bvr the address,
 * Bcr from bp_control. The probe (megler_probe_breakpoints) found a thread stopped so on the Elite x3, build 15254, Thumb
 * and ARM, given them by SetThreadContext while suspended or through an exception's context, which NtContinue takes back:
 * STATUS_BREAKPOINT at the address, before the instruction. At most BP_MAX: the context has room for eight, and a phone
 * keeps what its processor has (a Snapdragon 820's Kryo, six); arming another thread reads them back.
 */
#define EXCEPTION_MEGLER_ARM_BREAKPOINTS 0xE04D4703u
enum { BP_MAX = 6 };
static mg_lock g_bp_lock = MG_LOCK_INIT;
static DWORD g_bp_bvr[BP_MAX], g_bp_bcr[BP_MAX];
static volatile LONG g_bp_n;

/*
 * A context given the list, every other slot and the watchpoint cleared. (No lock: a slot is written before the count
 * takes it in.) All of them: an exception's context has whatever was on the stack where the debug registers go, and
 * NtContinue sets them all -- slot 7 once held an enabled context-ID breakpoint that matched every instruction, so the
 * thread stopped at the first one of the exception dispatcher, again and again, until its stack ran out (TikTok Lite, 608).
 */
static void bp_fill(CONTEXT *c)
{
    LONG n = g_bp_n, i;
    c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
    memset(c->Bvr, 0, sizeof(c->Bvr));
    memset(c->Bcr, 0, sizeof(c->Bcr));
    memset(c->Wvr, 0, sizeof(c->Wvr));
    memset(c->Wcr, 0, sizeof(c->Wcr));
    for (i = 0; i < n && i < BP_MAX; i++) {
        c->Bvr[i] = g_bp_bvr[i];
        c->Bcr[i] = g_bp_bcr[i];
    }
}

static bool bp_listed(DWORD at)
{
    LONG n = g_bp_n, i;
    for (i = 0; i < n; i++)
        if (g_bp_bvr[i] == at) return true;
    return false;
}

/*
 * How many of the slots, from the first, a breakpoint stops a thread in on this phone (mg_breakpoints_stop), tried once
 * (bp_check, with the probe below) the first time a library to be left as the file has it loads: -1 not yet. The kernel
 * takes the registers from any context it is given and reads them back as given, whatever the processor then does with
 * them, so only a stop says they work. On a Lumia 930 (a Snapdragon 800's Krait, 0.1.0.758) DroidGuard's one svc, put at a
 * breakpoint in the first slot, went to Windows' own dispatcher instead: its exit_group came back, r1 to r3 and r12
 * cleared as Windows' system calls leave them, and the thread ran the data after its call.
 */
static volatile LONG g_bp_works = -1;
static LONG bp_check(void);

bool mg_breakpoints_available(void) { return true; }

bool mg_breakpoints_stop(void)
{
    LONG w = g_bp_works;
    if (w < 0) {
        mg_lock_acquire(&g_bp_lock);
        if (g_bp_works < 0) InterlockedExchange(&g_bp_works, bp_check());
        w = g_bp_works;
        mg_lock_release(&g_bp_lock);
    }
    return w > 0;
}
int mg_breakpoint_count(void) { return (int)g_bp_n; }

bool mg_breakpoint_add(mg_addr at)
{
    DWORD a = (DWORD)(at & ~(mg_addr)1);
    LONG slots;
    bool ok;
    /* (As many as stop a thread here, the first time asked: before the lock, which the check takes.) */
    mg_breakpoints_stop();
    slots = g_bp_works < 0 ? BP_MAX : g_bp_works;
    mg_lock_acquire(&g_bp_lock);
    ok = bp_listed(a);
    if (!ok && g_bp_n < slots && g_bp_n < BP_MAX) {
        g_bp_bvr[g_bp_n] = a;
        g_bp_bcr[g_bp_n] = bp_control(a, (at & 1) != 0);
        InterlockedIncrement(&g_bp_n);
        ok = true;
    }
    mg_lock_release(&g_bp_lock);
    return ok;
}

static char g_bp_why[200];
const char *mg_breakpoints_why(void) { return g_bp_why; }

bool mg_breakpoints_arm(mg_thread *t)
{
    CONTEXT ctx;
    HANDLE h;
    LONG n = g_bp_n, i;
    bool ok;
    DWORD err = 0;
    if (!n) return true;
    if (!t || t->id == GetCurrentThreadId()) {
        RaiseException(EXCEPTION_MEGLER_ARM_BREAKPOINTS, 0, 0, NULL);
        return true;
    }
    h = self_take(t);
    if (!h) {
        snprintf(g_bp_why, sizeof(g_bp_why), "thread %lu has ended", (unsigned long)t->id);
        return false;
    }
    if (SuspendThread(h) == (DWORD)-1) {
        snprintf(g_bp_why, sizeof(g_bp_why), "thread %lu: SuspendThread failed (%lu)", (unsigned long)t->id, (unsigned long)GetLastError());
        self_give(t);
        return false;
    }
    /* Nothing is taken while it is stopped (it may hold a lock): the registers set, and read back. */
    memset(&ctx, 0, sizeof(ctx));
    bp_fill(&ctx);
    ok = SetThreadContext(h, &ctx) != 0;
    if (!ok) {
        err = GetLastError();
        snprintf(g_bp_why, sizeof(g_bp_why), "thread %lu: SetThreadContext failed (%lu)", (unsigned long)t->id, (unsigned long)err);
    } else {
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        ok = GetThreadContext(h, &ctx) != 0;
        if (!ok) snprintf(g_bp_why, sizeof(g_bp_why), "thread %lu: GetThreadContext failed (%lu)", (unsigned long)t->id, (unsigned long)GetLastError());
        for (i = 0; ok && i < n; i++) {
            ok = ctx.Bvr[i] == g_bp_bvr[i] && ctx.Bcr[i] == g_bp_bcr[i];
            if (!ok)
                snprintf(g_bp_why, sizeof(g_bp_why), "thread %lu: read back %08lx %08lx in slot %ld, where %08lx %08lx was set (flags %08lx, pc %08lx)",
                         (unsigned long)t->id, (unsigned long)ctx.Bvr[i], (unsigned long)ctx.Bcr[i], (long)i, (unsigned long)g_bp_bvr[i],
                         (unsigned long)g_bp_bcr[i], (unsigned long)ctx.ContextFlags, (unsigned long)ctx.Pc);
        }
    }
    ResumeThread(h);
    self_give(t);
    return ok;
}
#else
bool mg_breakpoints_available(void) { return false; }
bool mg_breakpoints_stop(void) { return false; }
bool mg_breakpoint_add(mg_addr at)
{
    (void)at;
    return false;
}
int mg_breakpoint_count(void) { return 0; }
bool mg_breakpoints_arm(mg_thread *t)
{
    (void)t;
    return true;
}
const char *mg_breakpoints_why(void) { return ""; }
#endif

/* ------------------------------------------------- stopping a thread for the collector */

#if WINAPI_FAMILY == WINAPI_FAMILY_APP && !defined(_M_ARM)
WINBASEAPI DWORD WINAPI SuspendThread(HANDLE hThread);
WINBASEAPI BOOL WINAPI GetThreadContext(HANDLE hThread, LPCONTEXT lpContext);
#endif
#if WINAPI_FAMILY == WINAPI_FAMILY_APP && (defined(_M_X64) || defined(_M_ARM64))
/* (Left out of the app partition by the SDK's headers too; WindowsApp.lib has it, from the memory api-set.) */
WINBASEAPI BOOL WINAPI ReadProcessMemory(HANDLE hProcess, LPCVOID lpBaseAddress, LPVOID lpBuffer, SIZE_T nSize, SIZE_T *lpNumberOfBytesRead);
#endif

/*
 * What became of the stops that found a thread with registers not its own (below): how many, how many more stops they
 * took in all and at most, and how many were given up on. Counted, not said: nothing may be logged while a thread is stopped.
 */
static volatile LONG g_stop_again, g_stop_retries, g_stop_most, g_stop_gave_up;
/*
 * Whether this is a 64-bit Windows on an x64 processor, where the registers were seen not to be the thread's own
 * (mg_fault_set_handler). Not x86's: on a 64-bit Windows a 32-bit thread's registers are WOW64's copy of them, its own
 * there too -- the tests' thread had them all 513 times it was stopped at its loop's pc with CONTEXT_SERVICE_ACTIVE or
 * CONTEXT_EXCEPTION_ACTIVE. Nor the phone's ARM32: not seen. An ARM64 Windows' are looked at too from 0.1.0.699
 * (regs_not_its_own's ARM64 half), unseen: none has run the tests.
 */
static volatile LONG g_stop_look;

void mg_thread_suspend_report(char *out, size_t size)
{
    if (!g_stop_look) {
        snprintf(out, size, "registers taken as Windows gives them (not looked at on this processor)");
        return;
    }
    snprintf(out, size, "%ld found the thread on its way back through NtContinue and stopped it again (%ld stops more, at most %ld for one), %ld gave up",
             (long)g_stop_again, (long)g_stop_retries, (long)g_stop_most, (long)g_stop_gave_up);
}

#if defined(_M_X64)
/*
 * Whether a thread stopped on x64 has registers Windows does not give right. Stopped inside NtContinue -- on its way back
 * to guest code from an interruption's landing (mg_thread_interrupt, EXCEPTION_MEGLER_RESUME) or from a fault the
 * vectored handler repaired -- a thread is reported with the pc and stack pointer it goes back to, but with rbx, rsi and
 * rdi of the code that called NtContinue: its own are in the context NtContinue was given, which lies below that stack
 * pointer, where the collector does not look (it takes a stopped thread's registers, and its stack from sp up, for all
 * the thread holds: dvm/mg_dvm_gc.c, conservative_roots). The tests' thread (mg_tests.c test_stop_signalled: t_gcr_spin,
 * a mark in each register, sent signals as fast as it handles them) was found so in some 60 of 16,000 stops in its loop:
 * rbx 0, rsi and rdi addresses 0x3a8 and 0x11a8 below its stack pointer -- each time with CONTEXT_SERVICE_ACTIVE at the
 * loop's pc, and no other stop of the 40,000 of all the tests was so. Windows says CONTEXT_SERVICE_ACTIVE also of a thread
 * stopped in an ordinary system call, whose registers are right (those the call keeps for its caller, which is all the
 * caller keeps in registers across it): its pc is then just past the call's instruction in its stub, ntdll's or
 * win32u's -- `syscall` (0f 05), or the stubs' other way in, `int 0x2e` (cd 2e) -- as in all 625 such stops of the
 * tests. (The bytes are read with ReadProcessMemory: a pc whose bytes cannot be read is no stub's, and does not fault.)
 */
static bool regs_not_its_own(const CONTEXT *c)
{
    BYTE before[2] = { 0, 0 };
    SIZE_T got = 0;
    if (!(c->ContextFlags & CONTEXT_EXCEPTION_REPORTING) || !(c->ContextFlags & CONTEXT_SERVICE_ACTIVE)) return false;
    if (!ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(DWORD_PTR)(c->Rip - 2), before, sizeof(before), &got) || got != sizeof(before)) return true;
    return !((before[0] == 0x0f && before[1] == 0x05) || (before[0] == 0xcd && before[1] == 0x2e));
}
#elif defined(_M_ARM64)
/*
 * The same of a thread stopped on ARM64, which is taken to be as x64 without having been seen: no ARM64 Windows has run
 * the tests, but NtContinue and the way a stopped thread's registers are gathered are one kernel's, the registers a
 * function keeps for its caller are x19-x28 there, and what a missed one costs is an object freed while a thread still
 * holds it. (An ARM64 log of 0.1.0.678 has Spotify end on an `aget` that found an Object[] where the code had put an
 * array of numbers, once in some runs; whether that was this is not known.) An ordinary system call's stub there is
 * `svc #n` and its return: the instruction before the pc is the svc (d4000001 with the number in bits 5-20). A system
 * call of guest code is not one: its svc is patched away (arm64/mg_patch_arm64.c). If Windows says otherwise than is
 * supposed here, the stops are given up on and counted (mg_thread_suspend_report), 20 ms or so each.
 */
static bool regs_not_its_own(const CONTEXT *c)
{
    DWORD before = 0;
    SIZE_T got = 0;
    if (!(c->ContextFlags & CONTEXT_EXCEPTION_REPORTING) || !(c->ContextFlags & CONTEXT_SERVICE_ACTIVE)) return false;
    if ((c->Pc & 3) || !ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(DWORD_PTR)(c->Pc - 4), &before, sizeof(before), &got) || got != sizeof(before))
        return true;
    return (before & 0xFFE0001Fu) != 0xD4000001u;
}
#endif

/*
 * A stop that found a thread so lets it go and stops it again: NtContinue does not wait, and the thread is out of the
 * kernel once it has run a little. Not at once: a stop asked for while it has not yet run is taken at the same point of
 * its way out, and finds it as it was (with only SwitchToThread between, four stops in a row did, nearly every time). So
 * it is given 10 us, then twice as long each time up to 320 us, the processor given up meanwhile to whatever is ready on
 * it; then a millisecond each time, for a thread a busy machine does not run at once; after STOP_TRIES the registers are
 * taken as they are (counted: g_stop_gave_up).
 */
#define STOP_TRIES 24

/* A context's general registers in mg_thread_regs' order (mg_host.h): how many. */
static int context_regs(const CONTEXT *c, mg_addr *r)
{
#if defined(_M_ARM)
    r[0] = c->R0; r[1] = c->R1; r[2] = c->R2; r[3] = c->R3; r[4] = c->R4; r[5] = c->R5; r[6] = c->R6; r[7] = c->R7;
    r[8] = c->R8; r[9] = c->R9; r[10] = c->R10; r[11] = c->R11; r[12] = c->R12; r[13] = c->Lr;
    return 14;
#elif defined(_M_X64)
    r[0] = c->Rax; r[1] = c->Rcx; r[2] = c->Rdx; r[3] = c->Rbx; r[4] = c->Rbp; r[5] = c->Rsi; r[6] = c->Rdi; r[7] = c->R8;
    r[8] = c->R9; r[9] = c->R10; r[10] = c->R11; r[11] = c->R12; r[12] = c->R13; r[13] = c->R14; r[14] = c->R15;
    return 15;
#elif defined(_M_ARM64)
    int i;
    for (i = 0; i < 31; i++) r[i] = (mg_addr)c->X[i];     /* x0..x28, fp, lr */
    return 31;
#elif defined(_M_IX86)
    r[0] = c->Eax; r[1] = c->Ecx; r[2] = c->Edx; r[3] = c->Ebx; r[4] = c->Ebp; r[5] = c->Esi; r[6] = c->Edi;
    return 7;
#else
    (void)c;
    (void)r;
    return 0;
#endif
}

/*
 * A stop asked of a thread that is not on a core -- ready but behind busier threads, or in a wait -- is done by the thread
 * itself when it next runs, and GetThreadContext waits for that: on a busy phone a thread of an app's below normal waited
 * tens of milliseconds for a core (the HP Elite x3, 0.1.0.889: a collection took 80 ms to stop 12 threads, 456 ms to stop
 * 79), and the collector's stop with it. So the thread is lifted to the highest level for as long as it takes to stop --
 * it runs nothing of its own meanwhile, only the kernel's stop -- and put back to its own level (prio_apply) before it is
 * let go.
 */
static bool stop_lift(mg_thread *t, HANDLE h)
{
    if (windows_priority(prio_effective(t)) >= THREAD_PRIORITY_HIGHEST) return false;
    if (!SetThreadPriority(h, THREAD_PRIORITY_HIGHEST)) return false;
    return true;
}

bool mg_thread_suspend(mg_thread *t, mg_thread_regs *out)
{
    CONTEXT ctx;
    HANDLE h;
    int tries = 0;
    bool lifted = false;
    LONGLONG from;
    memset(out, 0, sizeof(*out));
    if (!t || t->id == GetCurrentThreadId()) return false;
    /* Given back once it has stopped (or not): stopped, it cannot end, and its handle stays until mg_thread_resume. */
    h = self_take(t);
    if (!h) return false;
    /* (Held up from here, its stop asked, to mg_thread_resume: mg_thread_held_up.) */
    from = qpc_now();
    for (;;) {
        if (SuspendThread(h) == (DWORD)-1) {
            if (lifted) prio_apply(t, h);
            self_give(t);
            return false;
        }
        /* (Lifted for the stop: stop_lift.) */
        if (!lifted) lifted = stop_lift(t, h);
        /* SuspendThread only asks; GetThreadContext returns once the thread has stopped, with its registers. */
#if defined(_M_X64) || defined(_M_ARM64)
        if (!stopped_context(h, &ctx, CONTEXT_INTEGER | CONTEXT_CONTROL)) {
#else
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_INTEGER | CONTEXT_CONTROL;
        if (!GetThreadContext(h, &ctx)) {
#endif
            if (lifted) prio_apply(t, h);
            ResumeThread(h);
            self_give(t);
            return false;
        }
#if defined(_M_X64) || defined(_M_ARM64)
        if (!g_stop_look || !regs_not_its_own(&ctx)) break;
        if (tries == STOP_TRIES) {
            InterlockedIncrement(&g_stop_gave_up);
            break;
        }
        /* (Let run again to get out of where it was: at its own level.) */
        if (lifted) {
            prio_apply(t, h);
            lifted = false;
        }
        ResumeThread(h);
        if (++tries <= 6) {
            u64 until = mg_time_monotonic_ns() + (10000ull << (tries - 1));
            do SwitchToThread();
            while (mg_time_monotonic_ns() < until);
        } else {
            Sleep(1);
        }
#else
        break;
#endif
    }
    /* Stopped: back to its own level before anyone lets it go. */
    if (lifted) prio_apply(t, h);
    if (tries) {
        LONG most = g_stop_most;
        InterlockedIncrement(&g_stop_again);
        InterlockedExchangeAdd(&g_stop_retries, tries);
        while (tries > most && InterlockedCompareExchange(&g_stop_most, tries, most) != most) most = g_stop_most;
    }
    self_give(t);
    /* (Where Windows was asked where it stopped the thread, and said: stopped_context on x64 and ARM64.) */
    out->kernel = -1;
#if (defined(_M_X64) || defined(_M_ARM64)) && ASK_WHERE_STOPPED
    if ((ctx.ContextFlags & CONTEXT_EXCEPTION_REPORTING) || g_ctx_reports) out->kernel = stopped_in_kernel(&ctx) ? 1 : 0;
#endif
#if defined(_M_ARM)
    out->sp = ctx.Sp;
    out->pc = ctx.Pc;
    out->flags = ctx.Cpsr;
#elif defined(_M_X64)
    out->sp = (mg_addr)ctx.Rsp;
    out->pc = (mg_addr)ctx.Rip;
    out->flags = ctx.EFlags;
#elif defined(_M_ARM64)
    out->sp = (mg_addr)ctx.Sp;
    out->pc = (mg_addr)ctx.Pc;
    out->flags = ctx.Cpsr;
#elif defined(_M_IX86)
    out->sp = (mg_addr)ctx.Esp;
    out->pc = (mg_addr)ctx.Eip;
    out->flags = ctx.EFlags;
#else
    ResumeThread(h);
    return false;
#endif
    out->n = context_regs(&ctx, out->r);
#if defined(_M_ARM64)
    /* (Stopped until mg_thread_resume, which says what x18_check found once no thread is.) */
    x18_check(t, &ctx);
    InterlockedIncrement(&g_stops_out);
#endif
    /*
     * A thread in an interruption: from the redirect (mg_thread_interrupt) until the landing's exception has put them into
     * the context NtContinue takes back, on its stack (on_exception, which clears `interrupted` after), the registers of
     * the code it was interrupted in are in t->was alone. The landing and the guest's handler meanwhile use those their
     * callers do not keep -- on x64 rax, rcx (the redirect's mg_thread), rdx and r8-r11, on x86 eax, ecx and edx: at each
     * of 200 stops while a handler waited, test_stop_in_handler (mg_tests.c) found a mark in none of them, and the others
     * on the stack, saved by the functions it ran in. Taken whenever `interrupted` is set, which is from before the
     * redirect: t->was may then be an earlier interruption's, or half written, which only keeps what its words point at
     * for a collection more (a word the collector finds can keep an object, never free one).
     */
    if (InterlockedCompareExchange(&t->interrupted, 0, 0)) {
        out->n_was = context_regs(&t->was, out->was);
        out->was_sp = context_sp(&t->was);
    }
    t->stop_from = from;
    InterlockedIncrement(&t->stops);
    return true;
}

void mg_thread_resume(mg_thread *t)
{
    HANDLE h = t ? self_take(t) : NULL;
    if (h) {
        const LONGLONG from = t->stop_from;
        ResumeThread(h);
        if (from) t->stopped += qpc_now() - from;
        self_give(t);
    }
#if defined(_M_ARM64)
    if (t && InterlockedDecrement(&g_stops_out) <= 0) x18_say();
#endif
}

#if WINAPI_FAMILY == WINAPI_FAMILY_APP
/* Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other. */
WINBASEAPI HANDLE WINAPI OpenThread(DWORD dwDesiredAccess, BOOL bInheritHandle, DWORD dwThreadId);
#endif

int mg_thread_snapshot_id(u32 id, mg_thread_regs *regs, mg_addr *words, int max_words)
{
    mg_thread t;
    MEMORY_BASIC_INFORMATION mbi;
    HANDLE h;
    int n = 0;
    memset(regs, 0, sizeof(*regs));
    if (!id || id == GetCurrentThreadId()) return -1;
    h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
    if (!h) return -1;
    memset(&t, 0, sizeof(t));
    t.self = h;
    t.id = id;
    if (!mg_thread_suspend(&t, regs)) {
        CloseHandle(h);
        return -1;
    }
    if (regs->sp && VirtualQuery((const void *)(DWORD_PTR)regs->sp, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
        mg_addr end = (mg_addr)(DWORD_PTR)mbi.BaseAddress + (mg_addr)mbi.RegionSize, at = regs->sp & ~(mg_addr)(sizeof(mg_addr) - 1);
        n = (int)((end - at) / sizeof(mg_addr) < (mg_addr)max_words ? (end - at) / sizeof(mg_addr) : (mg_addr)max_words);
        memcpy(words, (const void *)(DWORD_PTR)at, (size_t)n * sizeof(mg_addr));
    }
    ResumeThread(h);
    CloseHandle(h);
#if defined(_M_ARM64)
    /* (Its stop counted by mg_thread_suspend, its end here.) */
    if (InterlockedDecrement(&g_stops_out) <= 0) x18_say();
#endif
    return n;
}

mg_thread *mg_thread_start(mg_thread_fn fn, void *arg, size_t stack_size, const char *name)
{
    mg_thread *t = (mg_thread *)mg_alloc(sizeof(*t));
    if (name) mg_strlcpy(t->name, name, sizeof(t->name));
    t->fn = fn;
    t->arg = arg;
    t->h = CreateThread(NULL, stack_size, thread_main, t, stack_size ? STACK_SIZE_PARAM_IS_A_RESERVATION : 0, NULL);
    if (!t->h) {
        free(t);
        return NULL;
    }
    return t;
}

void mg_thread_join(mg_thread *t)
{
    WAIT_BEGIN_ON(MG_WAIT_JOIN, NULL, t, t);
    WaitForSingleObjectEx(t->h, INFINITE, FALSE);
    WAIT_END();
    CloseHandle(t->h);
    free(t);
}

void mg_thread_detach(mg_thread *t)
{
    /* The thread's main still reads t; it is small and lives as long as the process. */
    CloseHandle(t->h);
    t->h = NULL;
}

void mg_thread_exit(void)
{
    thread_cleanup();
    if (t_current) {
        list_leave(t_current);
        close_own_handle(t_current);
#ifdef MG_WP81
        if (t_current->fn) InterlockedDecrement(&g_live_threads);
#endif
    }
    ExitThread(0);
}
u32 mg_thread_self_id(void) { return GetCurrentThreadId(); }
u32 mg_thread_id(const mg_thread *t) { return t ? (u32)t->id : 0; }
void mg_thread_yield(void) { SwitchToThread(); }

/*
 * Windows ends a wait on the next tick of its timer, and the tick is 15.6 ms
 * unless a process asks for a finer one: on the phone a sleep of one
 * millisecond took sixteen, and Android code sleeps for one millisecond all
 * the time. winmm's timeBeginPeriod is what asks, and winmm is not there for
 * an app; the call under it is in ntdll, which every process has. Asked for
 * once, at the first sleep, and said in the log either way.
 */
typedef LONG (NTAPI *set_resolution_fn)(ULONG wanted, BOOLEAN set, PULONG now);
static set_resolution_fn timer_resolution_fn(void)
{
    static set_resolution_fn set;
    static volatile LONG looked;
    if (!looked) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        set = ntdll ? (set_resolution_fn)GetProcAddress(ntdll, "NtSetTimerResolution") : NULL;
        InterlockedExchange(&looked, 1);
    }
    return set;
}

/*
 * The finer tick is the whole phone's, not the process's: Windows 10 Mobile's kernel ticks at the finest any process asks
 * for, on every core, and keeps a process's request while the process is suspended in the background. So it is held only
 * while the app is seen or heard (mg_host_timer_fine, from the core): g_timer_want what the core wants (1 at first), g_timer_held
 * whether the request is made now, under g_timer_lock.
 */
static SRWLOCK g_timer_lock = SRWLOCK_INIT;
static volatile LONG g_timer_want = 1, g_timer_held, g_timer_asked, g_timer_changes;

static void timer_apply(void)
{
    set_resolution_fn set = timer_resolution_fn();
    ULONG now = 0;
    LONG status;
    AcquireSRWLockExclusive(&g_timer_lock);
    if (!g_timer_asked || g_timer_held == g_timer_want || !set) {
        ReleaseSRWLockExclusive(&g_timer_lock);
        return;
    }
    status = set(10000, g_timer_want ? TRUE : FALSE, &now);       /* in units of 100 ns */
    if (status >= 0) InterlockedExchange(&g_timer_held, g_timer_want);
    ReleaseSRWLockExclusive(&g_timer_lock);
    if (InterlockedIncrement(&g_timer_changes) <= 40) {
        if (status < 0) mg_warn("host: the system timer's resolution was refused (status 0x%lx)", (unsigned long)status);
        else if (g_timer_want) mg_info("host: the system timer ticks every %.1f ms now (the app is seen or heard)", (double)now / 10000.0);
        else mg_info("host: the system timer goes back to the phone's own tick (%.1f ms now): the app is neither seen nor heard", (double)now / 10000.0);
    }
}

static void finer_timer(void)
{
    if (!timer_resolution_fn()) {
        mg_warn("host: a finer system timer is not there to ask for: short sleeps take up to 16 ms");
        return;
    }
    InterlockedExchange(&g_timer_asked, 1);
    timer_apply();
}

void mg_host_timer_fine(bool want)
{
    if (InterlockedExchange(&g_timer_want, want ? 1 : 0) == (want ? 1 : 0)) return;
    timer_apply();
}

void mg_sleep_ns(u64 ns)
{
    static volatile LONG asked;
    DWORD ms = (DWORD)((ns + 999999ull) / 1000000ull);
    WAIT_BEGIN_ON(MG_WAIT_SLEEP, NULL, NULL, NULL);
    if (!asked && InterlockedExchange(&asked, 1) == 0) finer_timer();
    Sleep(ms);
    WAIT_END();
}

int mg_cpu_current(void) { return (int)GetCurrentProcessorNumber(); }

int mg_cpu_count(void)
{
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

#if defined(_M_ARM)
/* (Windows's kernel reads it from the processor's ID_ISAR0 for every process: a word of the shared user data.) */
bool mg_cpu_arm_divide(void) { return IsProcessorFeaturePresent(PF_ARM_DIVIDE_INSTRUCTION_AVAILABLE) != 0; }
#endif

void mg_lock_init(mg_lock *l) { InitializeSRWLock((PSRWLOCK)&l->srw); }

/*
 * (A lock another thread holds is a wait, mg_thread_waiting: tried first, as AcquireSRWLockExclusive itself does at once. Who
 * takes it is written down, `owner`: the holder a wait for it names.)
 */
void mg_lock_acquire(mg_lock *l)
{
    mg_thread *const me = t_current;
    if (!TryAcquireSRWLockExclusive((PSRWLOCK)&l->srw)) {
        mg_thread *const holder = (mg_thread *)l->owner;
        int spins;
        /* (A holder that runs lets go within a few hundred cycles, as most do: no lift for it, no system call.) */
        for (spins = 0; spins < 64; spins++) {
            YieldProcessor();
            if (TryAcquireSRWLockExclusive((PSRWLOCK)&l->srw)) goto taken;
        }
        {
            WAIT_BEGIN_ON(MG_WAIT_LOCK, l->name, l, holder);
            /* (Priority inheritance: lock_holder_lift. The holder named may have just let go: lifted until its next let-go then.) */
            if (me && holder && holder != me) lock_holder_lift(holder, me);
            AcquireSRWLockExclusive((PSRWLOCK)&l->srw);
            WAIT_END();
        }
    }
taken:
    l->owner = me;
    if (me) me->locks_held++;
}

bool mg_lock_try(mg_lock *l)
{
    mg_thread *const me = t_current;
    if (!TryAcquireSRWLockExclusive((PSRWLOCK)&l->srw)) return false;
    l->owner = me;
    if (me) me->locks_held++;
    return true;
}

void mg_lock_release(mg_lock *l)
{
    mg_thread *const me = t_current;
    ReleaseSRWLockExclusive((PSRWLOCK)&l->srw);
    if (me && --me->locks_held <= 0) {
        me->locks_held = 0;
        if (me->prio_held) lock_held_end(me);
    }
}
void mg_cond_init(mg_cond *c) { InitializeConditionVariable((PCONDITION_VARIABLE)&c->cv); }

void mg_cond_wait(mg_cond *c, mg_lock *l)
{
    WAIT_BEGIN_ON(MG_WAIT_COND, l->name, c, NULL);
    SleepConditionVariableSRW((PCONDITION_VARIABLE)&c->cv, (PSRWLOCK)&l->srw, INFINITE, 0);
    WAIT_END();
    l->owner = t_current;
}

bool mg_cond_wait_ns(mg_cond *c, mg_lock *l, u64 ns)
{
    u64 ms = (ns + 999999ull) / 1000000ull;
    BOOL woken;
    WAIT_BEGIN_ON(MG_WAIT_COND, l->name, c, NULL);
    if (ms >= 0xFFFFFFFEull) ms = 0xFFFFFFFEull;
    woken = SleepConditionVariableSRW((PCONDITION_VARIABLE)&c->cv, (PSRWLOCK)&l->srw, (DWORD)ms, 0);
    WAIT_END();
    l->owner = t_current;
    return woken != 0;
}

void mg_cond_signal(mg_cond *c) { WakeConditionVariable((PCONDITION_VARIABLE)&c->cv); }
void mg_cond_broadcast(mg_cond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)&c->cv); }

i32 mg_atomic_cas(volatile i32 *p, i32 expect, i32 value) { return (i32)InterlockedCompareExchange((volatile LONG *)p, value, expect); }
i32 mg_atomic_add(volatile i32 *p, i32 delta) { return (i32)InterlockedExchangeAdd((volatile LONG *)p, delta) + delta; }
i32 mg_atomic_xchg(volatile i32 *p, i32 value) { return (i32)InterlockedExchange((volatile LONG *)p, value); }
void *mg_atomic_cas_ptr(void *volatile *p, void *expect, void *value) { return InterlockedCompareExchangePointer(p, value, expect); }
i64 mg_atomic_cas64(volatile i64 *p, i64 expect, i64 value) { return (i64)InterlockedCompareExchange64((volatile LONG64 *)p, value, expect); }

bool mg_futex_wait(volatile i32 *addr, i32 expect, u64 timeout_ns)
{
    u64 ms = (timeout_ns + 999999ull) / 1000000ull;
    BOOL woken;
    WAIT_BEGIN_ON(MG_WAIT_FUTEX, NULL, (const void *)addr, NULL);
    if (ms >= 0xFFFFFFFEull) ms = 0xFFFFFFFEull;
    woken = WaitOnAddress((volatile VOID *)addr, &expect, sizeof(expect), timeout_ns ? (DWORD)ms : INFINITE);
    WAIT_END();
    if (woken) return true;
    return GetLastError() != ERROR_TIMEOUT;
}

void mg_futex_wake(volatile i32 *addr, bool all)
{
    if (all) WakeByAddressAll((PVOID)addr);
    else WakeByAddressSingle((PVOID)addr);
}

void mg_thread_stack_bounds(void **lo, void **hi)
{
    ULONG_PTR low = 0, high = 0;
    GetCurrentThreadStackLimits(&low, &high);
    *lo = (void *)low;
    *hi = (void *)high;
}

void mg_thread_stack_limits(void *lo, void *hi, void **was_lo, void **was_hi)
{
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    if (was_lo) *was_lo = tib->StackLimit;
    if (was_hi) *was_hi = tib->StackBase;
    tib->StackLimit = lo;
    tib->StackBase = hi;
}

void mg_thread_whole_stack(void)
{
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    ULONG_PTR low = 0, high = 0;
    const size_t page = 4096;
    u8 *bottom, *limit, *lowest;
    GetCurrentThreadStackLimits(&low, &high);
    bottom = (u8 *)low;
    limit = (u8 *)tib->StackLimit;
    /*
     * As the stack would be had it grown all the way by itself: its lowest
     * page never given out, the one above that the guard (so running out is
     * still an exception and not a write into whatever lies below), and
     * everything from there up plain memory. Committed, not touched: it
     * costs no memory until used.
     */
    lowest = bottom + 2 * page;
    if (!bottom || limit <= lowest || limit > (u8 *)high) return;
    if (!valloc(lowest, (size_t)(limit - lowest), MEM_COMMIT, PAGE_READWRITE) ||
        !vprotect(lowest, (size_t)(limit - lowest), PAGE_READWRITE) ||
        !valloc(bottom + page, page, MEM_COMMIT, PAGE_READWRITE | PAGE_GUARD)) {
        mg_warn("host: thread %lu's stack could not be made whole (error %lu); Android code with a large frame may end the process",
                (unsigned long)GetCurrentThreadId(), (unsigned long)GetLastError());
        return;
    }
    tib->StackLimit = lowest;
}

/*
 * The TEB's DeallocationStack, the lowest address of the reservation of the thread's stack: what GetCurrentThreadStackLimits
 * says, and what the system frees as the thread ends. The word before its TLS slots, at 0xE0C in the 32-bit TEB and 0x1478
 * in the 64-bit one (where arm/mg_stubs.S and arm64/mg_patch_arm64.c read and write it too).
 */
#if defined(_M_ARM) || defined(_M_IX86)
#define TEB_DEALLOCATION_STACK 0xE0Cu
#else
#define TEB_DEALLOCATION_STACK 0x1478u
#endif

static void **teb_deallocation_stack(void) { return (void **)((u8 *)NtCurrentTeb() + TEB_DEALLOCATION_STACK); }

bool mg_thread_stack_can_tell(void)
{
    static volatile LONG checked;      /* 0 not yet, 1 the words are where they are written, 2 not */
    if (!checked) {
        NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
        ULONG_PTR low = 0, high = 0;
        bool found;
        GetCurrentThreadStackLimits(&low, &high);
        found = low && high && *teb_deallocation_stack() == (void *)low && tib->StackBase == (void *)high;
        if (!found)
            mg_warn("host: the TEB does not say the thread's stack where it is looked for (DeallocationStack %p and StackBase %p, "
                    "Windows says %p and %p): threads' stacks stay Windows' own",
                    *teb_deallocation_stack(), tib->StackBase, (void *)low, (void *)high);
        InterlockedExchange(&checked, found ? 1 : 2);
    }
    return checked == 1;
}

void mg_thread_stack_tell(void *lo, void *limit, void *hi, mg_stack_told *was)
{
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    void **dealloc = teb_deallocation_stack();
    if (was) {
        was->lo = *dealloc;
        was->limit = tib->StackLimit;
        was->hi = tib->StackBase;
    }
    *dealloc = lo;
    tib->StackLimit = limit;
    tib->StackBase = hi;
}

void mg_thread_stack_untell(const mg_stack_told *was) { mg_thread_stack_tell(was->lo, was->limit, was->hi, NULL); }

u32 mg_tls_alloc(void)
{
    DWORD k = TlsAlloc();
    if (k == TLS_OUT_OF_INDEXES) mg_fatal("out of thread-local slots");
    return k;
}
void *mg_tls_get(u32 key) { return TlsGetValue(key); }
void mg_tls_set(u32 key, void *value) { TlsSetValue(key, value); }

/*
 * Fiber-local slots, whose callback Windows calls on every thread that ends with a value in one (and in the core's ELF on
 * x86 the core's function is cdecl where Windows calls stdcall): each slot's through a function of its own here.
 */
static void (*volatile g_ending[4])(void *);
static void WINAPI ending0(PVOID v) { if (v && g_ending[0]) g_ending[0](v); }
static void WINAPI ending1(PVOID v) { if (v && g_ending[1]) g_ending[1](v); }
static void WINAPI ending2(PVOID v) { if (v && g_ending[2]) g_ending[2](v); }
static void WINAPI ending3(PVOID v) { if (v && g_ending[3]) g_ending[3](v); }

u32 mg_tls_alloc_ending(void (*end)(void *value))
{
    static PFLS_CALLBACK_FUNCTION const calls[4] = { ending0, ending1, ending2, ending3 };
    static volatile LONG taken;
    LONG i = InterlockedIncrement(&taken) - 1;
    DWORD k;
    if (i >= 4) mg_fatal("out of thread-local slots with an end");
    g_ending[i] = end;
    k = FlsAlloc(calls[i]);
    if (k == FLS_OUT_OF_INDEXES) mg_fatal("out of fiber-local slots");
    return k;
}
void mg_tls_set_ending(u32 key, void *value) { FlsSetValue(key, value); }

/*
 * The C runtime's malloc is HeapAlloc on the process heap (the UCRT's __acrt_heap), which Windows 10 makes one of two
 * kinds: the NT heap, whose low-fragmentation front end serialises threads that free and allocate blocks of many sizes,
 * or the segment heap (an app's own manifest, a packaged app by default on the desktop). Each has its signature two
 * pointers into its header: 0xffeeffee the NT heap's segment, 0xddeeddee the segment heap's.
 */
const char *mg_heap_kind(void)
{
    const u32 sig = *(const volatile u32 *)((const u8 *)GetProcessHeap() + 2 * sizeof(void *));
    return sig == 0xffeeffeeu ? "the NT heap" : sig == 0xddeeddeeu ? "the segment heap" : "a heap of a kind not known here";
}

/* ------------------------------------------------- the guest thread pointer
 *
 * Windows on ARM keeps the TEB in TPIDRURW (c13, c0, 2), readable from user
 * mode, and the first 64 TlsAlloc slots are an array inside the TEB. So two
 * instructions fetch a slot into any register without a call:
 *
 *     mrc   p15, 0, rX, c13, c0, 2      ; the TEB
 *     ldr.w rX, [rX, #TlsSlots + 4*slot]
 *
 * TlsSlots is at 0xE10 in the 32-bit TEB. That offset is checked against
 * TlsGetValue before it is trusted, so a build of Windows that moved it makes
 * mg_guest_tp_where fail instead of handing guest code a wrong pointer.
 */
/*
 * The same on desktop Windows (docs/DESKTOP.md), where guest code reads its thread pointer through the segment or
 * register Windows keeps its TEB in: gs on x86_64 (the 64-bit TEB's TlsSlots at 0x1480, eight bytes each), fs on x86
 * (the 32-bit TEB's at 0xE10), x18 on ARM64 (0x1480). The patcher (x86/mg_patch_x86.c) makes `mov %fs:0, %rax` into
 * `mov %gs:0x1480+8*slot, %rax`, the same length; and the stack guard, which that code reads at %fs:0x28 (bionic's slot
 * 5), into a load of a second slot that holds it on every guest thread.
 */
#if defined(_M_ARM) || defined(_M_IX86)
#define MG_TEB_TLS_SLOTS 0xE10u
#else
#define MG_TEB_TLS_SLOTS 0x1480u
#endif

static DWORD g_tp_slot = TLS_OUT_OF_INDEXES, g_guard_slot = TLS_OUT_OF_INDEXES, g_scratch_slot = TLS_OUT_OF_INDEXES;
static int g_tp_slot_usable = -1;      /* -1 not checked yet */

static DWORD tp_slot(void)
{
    if (g_tp_slot == TLS_OUT_OF_INDEXES) {
        /* Racing first calls would each allocate; the startup path calls this once before any guest thread exists. */
        g_tp_slot = TlsAlloc();
        if (g_tp_slot == TLS_OUT_OF_INDEXES) mg_fatal("no thread-local slot for the guest thread pointer");
#if !defined(_M_ARM)
        /* (And the stack guard's, at once: both have to be among the first 64, which are in the TEB itself.) */
        g_guard_slot = TlsAlloc();
        if (g_guard_slot == TLS_OUT_OF_INDEXES) mg_fatal("no thread-local slot for the guest stack guard");
#endif
#if defined(_M_X64)
        /* (And the patcher's word for a register, for x86_64's pieces of island alone: without it they are not made.) */
        g_scratch_slot = TlsAlloc();
#endif
    }
    return g_tp_slot;
}

#if !defined(_M_ARM)
/*
 * The slots are taken as the process starts, among the C runtime's initializers, before any of the system's DLLs that
 * come later can take the TEB's 64: in a desktop app's process XAML and what it loads had taken 76 by the time the shell
 * started the core, and the two the core got then were in TlsExpansionSlots, out of reach of a patched instruction.
 */
static int __cdecl take_slots_early(void)
{
    tp_slot();
    return 0;
}
#pragma section(".CRT$XIU", long, read)
#if defined(__clang__)
__attribute__((used))
#endif
__declspec(allocate(".CRT$XIU")) static int(__cdecl *const g_take_slots_early)(void) = take_slots_early;
#endif

#if defined(_M_ARM64)
/*
 * TPIDR_EL0, Android's thread register on ARM64, on Windows ARM64. The kernel keeps it as a part of each thread: 15254's
 * (Windows 10 Mobile on the Lumia 950 XL) saves it to KTHREAD+0x218 as it switches a thread out and loads the next one's
 * from there, and nothing else of its or ntdll's reads or writes it. x18, where the thread pointer's slot was read from
 * until then, is not kept at all: every entry into the kernel from user mode (a system call, an interrupt, an exception)
 * loads x18 with the processor's KPCR before it saves anything, and every return loads it with the thread's TEB
 * (KTHREAD+0xE8) -- so code that uses x18 as a register of its own, which Android's compilers before Android 10 do, leaves
 * something else in it until the thread's next entry into the kernel, and a read of the slot through it in between reads
 * whatever that points at: Unity 6's libunity.so (its PhysX, Enlighten, NvCloth and FMOD write x18 in 2485 instructions)
 * left FMOD's own pointer there, and the stack guard read through the next function's patched `ldr x26, [x18, #0x14b0]`
 * faulted at 0x2980000003d on the Lumia 950 XL. With the guest's thread pointer in TPIDR_EL0 itself, as on Android, its
 * reads need neither x18 nor a rewrite. Whether this Windows keeps it so is tried once (tpidr_kept): a value written on
 * this thread and another written on a second thread at once each stay what was written across waits that switch threads.
 */
#define MG_SYSREG_TPIDR_EL0 0x5E82       /* ARM64_SYSREG(3, 3, 13, 0, 2): MSVC's and clang's _ReadStatusReg/_WriteStatusReg */
static volatile LONG g_tpidr_kept = -1;  /* -1 not tried yet */

typedef struct tpidr_try {
    unsigned __int64 value;
    volatile LONG kept;
} tpidr_try;

static DWORD WINAPI tpidr_other(void *arg)
{
    tpidr_try *t = (tpidr_try *)arg;
    int i;
    _WriteStatusReg(MG_SYSREG_TPIDR_EL0, (__int64)t->value);
    for (i = 0; i < 4; i++) {
        Sleep(1);
        SwitchToThread();
    }
    t->kept = (unsigned __int64)_ReadStatusReg(MG_SYSREG_TPIDR_EL0) == t->value;
    _WriteStatusReg(MG_SYSREG_TPIDR_EL0, 0);
    return 0;
}

static bool tpidr_kept(void)
{
    if (g_tpidr_kept < 0) {
        const unsigned __int64 saved = (unsigned __int64)_ReadStatusReg(MG_SYSREG_TPIDR_EL0);
        const unsigned __int64 mine = 0x5A17C0DE00000000ull | GetCurrentThreadId();
        tpidr_try other;
        HANDLE t;
        bool here;
        int i;
        other.value = 0x0BADF00D00000000ull | (GetCurrentThreadId() + 1);
        other.kept = 0;
        _WriteStatusReg(MG_SYSREG_TPIDR_EL0, (__int64)mine);
        t = CreateThread(NULL, 64 * 1024, tpidr_other, &other, 0, NULL);
        for (i = 0; i < 4; i++) {
            Sleep(1);
            SwitchToThread();
        }
        if (t) {
            WaitForSingleObject(t, 10000);
            CloseHandle(t);
        }
        here = (unsigned __int64)_ReadStatusReg(MG_SYSREG_TPIDR_EL0) == mine;
        _WriteStatusReg(MG_SYSREG_TPIDR_EL0, (__int64)saved);
        InterlockedExchange(&g_tpidr_kept, t && here && other.kept ? 1 : 0);
        if (g_tpidr_kept > 0)
            mg_info("host: TPIDR_EL0 keeps each thread's own value here: it holds the guest's thread pointer, as on Android");
        else
            mg_warn("host: TPIDR_EL0 did not keep a thread's value (%s): the guest's thread pointer is read through x18's TEB",
                    !t ? "no second thread" : !here ? "this thread's changed" : "the second thread's changed");
    }
    return g_tpidr_kept > 0;
}
#endif

void mg_guest_tp_set(void *tp)
{
    TlsSetValue(tp_slot(), tp);
#if defined(_M_ARM64)
    if (tpidr_kept()) _WriteStatusReg(MG_SYSREG_TPIDR_EL0, (__int64)tp);
#endif
}
void *mg_guest_tp_get(void) { return TlsGetValue(tp_slot()); }

bool mg_guest_tp_native(void)
{
#if defined(_M_ARM64)
    return tpidr_kept();
#else
    return false;
#endif
}

#if !defined(_M_ARM)
/* Whether a slot's value is where the patched code will read it: at TlsSlots + slot in the TEB, which is what gs/fs/x18 hold. */
static bool slot_in_teb(DWORD slot)
{
    void *saved = TlsGetValue(slot), *probe = (void *)(uintptr_t)0x5A17C0DEu, *seen;
    bool ok;
    if (slot >= 64) return false;
    TlsSetValue(slot, probe);
#if defined(_M_X64)
    seen = (void *)__readgsqword(MG_TEB_TLS_SLOTS + 8u * slot);
#elif defined(_M_IX86)
    seen = (void *)(uintptr_t)__readfsdword(MG_TEB_TLS_SLOTS + 4u * slot);
#else
    seen = *(void **)((u8 *)NtCurrentTeb() + MG_TEB_TLS_SLOTS + 8u * slot);
#endif
    ok = seen == probe;
    TlsSetValue(slot, saved);
    return ok;
}
#endif

bool mg_guest_tp_where(u32 *opc2, u32 *offset)
{
#if defined(_M_ARM)
    DWORD slot = tp_slot();
    if (g_tp_slot_usable < 0) {
        void *saved = TlsGetValue(slot);
        void *probe = (void *)(uintptr_t)0x5A17C0DEu;
        void **in_teb = (void **)((u8 *)NtCurrentTeb() + MG_TEB_TLS_SLOTS + 4u * slot);
        TlsSetValue(slot, probe);
        g_tp_slot_usable = (slot < 64 && *in_teb == probe) ? 1 : 0;
        TlsSetValue(slot, saved);
        if (!g_tp_slot_usable)
            mg_err("host: TLS slot %lu is not at TEB+0x%X; guest thread-pointer reads cannot be redirected", (unsigned long)slot, MG_TEB_TLS_SLOTS + 4u * slot);
    }
    if (!g_tp_slot_usable) return false;
    *opc2 = 2;
    *offset = MG_TEB_TLS_SLOTS + 4u * slot;
    return true;
#else
    DWORD slot = tp_slot();
#if defined(_M_ARM64)
    /* (Tried here, as the core starts and before any thread runs guest code: mg_guest_tp_set goes by it.) */
    tpidr_kept();
#endif
    if (g_tp_slot_usable < 0) {
        g_tp_slot_usable = slot_in_teb(slot) && slot_in_teb(g_guard_slot) ? 1 : 0;
        if (!g_tp_slot_usable)
            mg_err("host: TLS slots %lu and %lu are not in the TEB at 0x%X; guest thread-pointer reads cannot be redirected", (unsigned long)slot,
                   (unsigned long)g_guard_slot, MG_TEB_TLS_SLOTS);
        else
            mg_info("host: the guest's thread pointer is in TLS slot %lu, its stack guard in slot %lu", (unsigned long)slot,
                    (unsigned long)g_guard_slot);
    }
    if (!g_tp_slot_usable) return false;
#if defined(_M_X64)
    *opc2 = 0x65;                      /* gs */
    *offset = MG_TEB_TLS_SLOTS + 8u * slot;
#elif defined(_M_IX86)
    *opc2 = 0x64;                      /* fs */
    *offset = MG_TEB_TLS_SLOTS + 4u * slot;
#else
    *opc2 = 18;                        /* x18 */
    *offset = MG_TEB_TLS_SLOTS + 8u * slot;
#endif
    return true;
#endif
}

bool mg_guest_guard_where(u32 *opc2, u32 *offset)
{
#if defined(_M_ARM)
    (void)opc2; (void)offset;
    return false;
#else
    u32 tp_offset;
    if (!mg_guest_tp_where(opc2, &tp_offset)) return false;
    *offset = MG_TEB_TLS_SLOTS + (u32)sizeof(void *) * g_guard_slot;
    return true;
#endif
}

void mg_guest_guard_set(mg_addr guard)
{
#if defined(_M_ARM)
    (void)guard;
#else
    tp_slot();
    TlsSetValue(g_guard_slot, (void *)guard);
#endif
}

bool mg_guest_scratch_where(u32 *opc2, u32 *offset)
{
#if defined(_M_X64)
    static int usable = -1;
    u32 tp_offset;
    if (!mg_guest_tp_where(opc2, &tp_offset)) return false;
    if (usable < 0) {
        usable = slot_in_teb(g_scratch_slot) ? 1 : 0;
        if (!usable)
            mg_err("host: TLS slot %lu is not in the TEB: accesses of the thread pointer's segment through a register are left as they are",
                   (unsigned long)g_scratch_slot);
    }
    if (!usable) return false;
    *offset = MG_TEB_TLS_SLOTS + 8u * g_scratch_slot;
    return true;
#else
    (void)opc2;
    (void)offset;
    return false;
#endif
}

/* The word on the calling thread, for an interruption to keep (interrupt_landing). */
static void *scratch_word(void)
{
#if defined(_M_X64)
    if (g_scratch_slot != TLS_OUT_OF_INDEXES) return TlsGetValue(g_scratch_slot);
#endif
    return NULL;
}

static void scratch_word_set(void *value)
{
#if defined(_M_X64)
    if (g_scratch_slot != TLS_OUT_OF_INDEXES) TlsSetValue(g_scratch_slot, value);
#else
    (void)value;
#endif
}

/* ----------------------------------------------------------------- faults */

static mg_fault_handler g_fault_handler;

bool mg_host_module_at(mg_addr address, char *name, size_t size, mg_addr *base);

#if MG_UWP
/* Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other. */
WINBASEAPI LPTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER lpTopLevelExceptionFilter);
WINBASEAPI BOOL WINAPI TerminateProcess(HANDLE hProcess, UINT uExitCode);
#endif

/*
 * One line about an exception, said the moment it is seen. Windows ends the
 * process over an exception nothing handles, and what it leaves behind is
 * for Microsoft, not for a log; an end that this layer said nothing about
 * cost a day once (a phone's shell took the dying app's window away, the
 * app's own UI thread fell over that, and that second fault was all the log
 * had).
 */
static void note_exception(const EXCEPTION_POINTERS *ep, const char *what)
{
    char module[96], line[400];
    mg_addr base = 0, pc = (mg_addr)(DWORD_PTR)ep->ExceptionRecord->ExceptionAddress & ~(mg_addr)1;
    size_t n;
    snprintf(line, sizeof(line), "host: %s: exception 0x%08lx at %08x", what, (unsigned long)ep->ExceptionRecord->ExceptionCode, (unsigned)pc);
    n = strlen(line);
    if (mg_host_module_at(pc, module, sizeof(module), &base)) snprintf(line + n, sizeof(line) - n, " (%s+0x%x)", module, (unsigned)(pc - base));
#if defined(_M_ARM)
    {
        mg_addr lr = (mg_addr)ep->ContextRecord->Lr & ~(mg_addr)1;
        n = strlen(line);
        snprintf(line + n, sizeof(line) - n, ", lr %08x sp %08x", (unsigned)lr, (unsigned)ep->ContextRecord->Sp);
        n = strlen(line);
        if (mg_host_module_at(lr, module, sizeof(module), &base)) snprintf(line + n, sizeof(line) - n, " (lr in %s+0x%x)", module, (unsigned)(lr - base));
    }
#endif
    n = strlen(line);
    snprintf(line + n, sizeof(line) - n, ", thread %lu", (unsigned long)GetCurrentThreadId());
    mg_err("%s", line);
}

/*
 * Who was on the way to here, by what the stack holds that looks like a way
 * back into a module: not an unwinding, but it names the callers. One line.
 */
static void note_callers(mg_addr sp, const char *what)
{
    char module[96], line[900];
    void *lo = NULL, *hi = NULL;
    mg_addr at, last = 0, base = 0;
    size_t n;
    int found = 0;
    mg_thread_stack_bounds(&lo, &hi);
    sp &= ~(mg_addr)3;
    if (sp < (mg_addr)lo || sp >= (mg_addr)hi) return;
    snprintf(line, sizeof(line), "host: %s, on the stack:", what);
    n = strlen(line);
    for (at = sp; at + 4 <= (mg_addr)hi && at < sp + 16384 && found < 24 && n + 60 < sizeof(line); at += 4) {
        mg_addr word = *(const u32 *)at;
#if defined(_M_ARM)
        /* A way back into Thumb code is odd. */
        if (!(word & 1)) continue;
        word &= ~(mg_addr)1;
#endif
        if (word < 0x10000 || word == last) continue;
        if (!mg_host_module_at(word, module, sizeof(module), &base) || word == base) continue;
        snprintf(line + n, sizeof(line) - n, " %s+0x%x", module, (unsigned)(word - base));
        n = strlen(line);
        last = word;
        found++;
    }
    if (found) mg_err("%s", line);
}

#if defined(_M_ARM)
/*
 * A system call refused with STATUS_INVALID_HANDLE comes back through ntdll's KiRaiseUserExceptionDispatcher, which raises
 * the exception from a frame of its own: the exception record at sp, then the caller's r0, r1 and r11 and the way back, which
 * its epilogue restores (add sp, #N ; pop.w {r0, r1, r11, pc}). Continued the ordinary way, the exception goes back through
 * ZwContinue with a CONTEXT kept on that same stack, and the system refuses one that is aligned to four bytes and not eight
 * (STATUS_DATATYPE_MISALIGNMENT, 0x80000002): the thread then ran on into the next function in ntdll with that number for a
 * pointer and faulted. On urent's WebView every such call was made on a stack aligned to four. So the epilogue is done here
 * instead, on a CONTEXT of this layer's own, aligned, given to NtContinue: the system call returns to its caller with the
 * status the system gave it, as it would have. Only when the code there is that epilogue and the record is at sp; false
 * otherwise, and the exception is continued the ordinary way.
 */
typedef LONG(NTAPI *nt_continue_fn)(CONTEXT *context, BOOLEAN test_alert);
static nt_continue_fn g_nt_continue;
static MG_THREAD_LOCAL CONTEXT *t_return_context;

/* The words of the caller's stack, bare, for the log: whose call it was (a guest library's address is told by the ld lines). */
static void note_words(mg_addr sp, const char *what)
{
    char line[600];
    void *lo = NULL, *hi = NULL;
    size_t n;
    int i;
    mg_thread_stack_bounds(&lo, &hi);
    sp &= ~(mg_addr)3;
    if (sp < (mg_addr)lo || sp >= (mg_addr)hi) return;
    snprintf(line, sizeof(line), "host: %s, sp %08x:", what, (unsigned)sp);
    n = strlen(line);
    for (i = 0; i < 40 && sp + (mg_addr)i * 4 + 4 <= (mg_addr)hi && n + 12 < sizeof(line); i++) {
        snprintf(line + n, sizeof(line) - n, " %08x", (unsigned)((const u32 *)sp)[i]);
        n = strlen(line);
    }
    mg_err("%s", line);
}

static bool return_from_raise_user_exception(EXCEPTION_POINTERS *ep, bool say)
{
    const u16 *code = (const u16 *)((DWORD_PTR)ep->ExceptionRecord->ExceptionAddress & ~(DWORD_PTR)1);
    CONTEXT *c = ep->ContextRecord, *to;
    const DWORD *saved;
    DWORD sp;
    MEMORY_BASIC_INFORMATION mbi;
    if (!g_nt_continue) return false;
    if (!VirtualQuery(code, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || !(mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
        return false;
    /* add sp, #imm7*4 ; pop.w {r0, r1, r11, pc} -- and the record where the dispatcher put it, at sp. */
    if ((code[0] & 0xFF80u) != 0xB000u || code[1] != 0xE8BDu || code[2] != 0x8803u) return false;
    if ((DWORD_PTR)ep->ExceptionRecord != c->Sp) return false;
    sp = c->Sp + (DWORD)(code[0] & 0x7Fu) * 4u;
    saved = (const DWORD *)(DWORD_PTR)sp;
    if (!t_return_context) t_return_context = (CONTEXT *)_aligned_malloc(sizeof(CONTEXT), 16);
    if (!t_return_context) return false;
    to = t_return_context;
    *to = *c;
    to->R0 = saved[0];
    to->R1 = saved[1];
    to->R11 = saved[2];
    to->Pc = saved[3];
    to->Lr = saved[3];
    to->Sp = sp + 16;
    /* Its state from bit 0 of Pc, and the T bit to agree. */
    to->Cpsr = (to->Pc & 1u) ? (to->Cpsr | 0x20u) : (to->Cpsr & ~0x20u);
    if (say) note_words(to->Sp, "the caller's stack");
    g_nt_continue(to, FALSE);
    return false; /* (NtContinue does not come back unless it refused the context.) */
}
#endif

/* Not for anyone to handle: C++ exceptions, a thread's name for a debugger, debug output, WinRT's error bookkeeping. */
static bool exception_is_traffic(DWORD code)
{
    /* Bit 29 marks a code as an application's own (0xE06D7363 is the C++ one); the top two bits are its severity. */
    return (code & 0x20000000u) != 0 || (code >> 30) < 2;
}

#if defined(_M_ARM)
/*
 * A thread out of stack cannot report it: the report needs stack. It is sent
 * to a stack kept for the purpose, the first one to need it, and says it
 * from there. It does not come back.
 */
static u8 g_spare_stack[96 * 1024];
static volatile LONG g_spare_stack_taken;
static EXCEPTION_RECORD g_overflow_record;
static CONTEXT g_overflow_context;

static __declspec(noinline) void overflow_report(void)
{
    EXCEPTION_POINTERS ep;
    mg_fault f;
    ep.ExceptionRecord = &g_overflow_record;
    ep.ContextRecord = &g_overflow_context;
    note_exception(&ep, "a thread ran out of stack");
    memset(&f, 0, sizeof(f));
    f.kind = MG_FAULT_OTHER;
    f.code = g_overflow_record.ExceptionCode;
    f.regs = (mg_addr *)&g_overflow_context.R0;
    f.cpsr = (u32 *)&g_overflow_context.Cpsr;
    /* Reports, and keeps a thread of the app's for good. */
    if (g_fault_handler) g_fault_handler(&f);
    /* One of the shell's own threads, then: the process cannot go on without it. */
    TerminateProcess(GetCurrentProcess(), (UINT)EXCEPTION_STACK_OVERFLOW);
    for (;;) Sleep(INFINITE);
}

/* How much of the calling thread's stack lies below `sp`: 0 where sp is not on it. */
static size_t stack_room(DWORD_PTR sp)
{
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    return sp > lo && sp <= hi ? (size_t)(sp - lo) : 0;
}

static void overflow_landing(void)
{
    /* The stack's bounds as Windows knows them, for whatever checks them (stack probes do) from here on. */
    NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
    tib->StackBase = g_spare_stack + sizeof(g_spare_stack);
    tib->StackLimit = g_spare_stack;
    overflow_report();
}
#endif

/* The last word, when nothing took an exception and Windows is about to end the process. */
static LONG WINAPI on_unhandled(EXCEPTION_POINTERS *ep)
{
    note_exception(ep, "nothing handled this and Windows ends the process");
    return EXCEPTION_CONTINUE_SEARCH;
}

/* abort(): the C runtime's way out, terminate()'s too. It ends the process without an exception anyone sees. */
static void on_abort(int sig)
{
    volatile u32 here = 0;
    (void)sig;
    mg_err("host: abort() was called on thread %lu; Windows ends the process now", (unsigned long)GetCurrentThreadId());
    note_callers((mg_addr)(DWORD_PTR)&here, "abort()");
}

/*
 * The C runtime, handed an argument it will not take (a mode string, a
 * descriptor, a time out of range), ends the process on the spot unless
 * told otherwise. Android's does not: the call fails and says why. So does
 * this one from here on, and the log says who asked.
 */
static void on_invalid_parameter(const wchar_t *expression, const wchar_t *function, const wchar_t *file, unsigned int line, uintptr_t reserved)
{
    volatile u32 here = 0;
    static volatile LONG said;
    (void)expression; (void)function; (void)file; (void)line; (void)reserved;
    if (InterlockedIncrement(&said) > 20) return;
    mg_err("host: the C runtime refused an argument on thread %lu (the call fails; it does not end the process)", (unsigned long)GetCurrentThreadId());
    note_callers((mg_addr)(DWORD_PTR)&here, "the refused call");
}

static void on_pure_call(void)
{
    volatile u32 here = 0;
    mg_err("host: a pure virtual function was called on thread %lu (an object used while being made or after being destroyed)",
           (unsigned long)GetCurrentThreadId());
    note_callers((mg_addr)(DWORD_PTR)&here, "the pure call");
}

/* Every exception the process's threads raised, by kind (mg_host_exception_counts): each a trip through the kernel and ntdll's dispatch. */
static volatile LONG g_exceptions[MG_EXC_KINDS];

void mg_host_exception_counts(u32 out[MG_EXC_KINDS])
{
    int i;
    for (i = 0; i < MG_EXC_KINDS; i++) out[i] = (u32)g_exceptions[i];
}

static LONG CALLBACK on_exception(EXCEPTION_POINTERS *ep)
{
    mg_fault f;
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    {
        const DWORD c = er->ExceptionCode;
        InterlockedIncrement(&g_exceptions[c == EXCEPTION_ACCESS_VIOLATION || c == EXCEPTION_IN_PAGE_ERROR ? MG_EXC_ACCESS
                                           : c == EXCEPTION_ILLEGAL_INSTRUCTION ? MG_EXC_ILLEGAL
                                           : c == EXCEPTION_BREAKPOINT ? MG_EXC_BREAKPOINT
                                           : c == EXCEPTION_DATATYPE_MISALIGNMENT ? MG_EXC_ALIGN
                                           : c == 0xE06D7363u ? MG_EXC_CPP
                                           : c == EXCEPTION_MEGLER_RESUME ? MG_EXC_RESUME : exception_is_traffic(c) ? MG_EXC_TRAFFIC : MG_EXC_OTHER]);
    }
#if !defined(_M_ARM)
    if (er->ExceptionCode == EXCEPTION_MEGLER_RESUME && er->NumberParameters == 1) {
        /* A thread back from an interruption: every register as it was (the integer ones, the control ones, the vector ones). */
        mg_thread *t = (mg_thread *)er->ExceptionInformation[0];
        *ep->ContextRecord = t->was;
        InterlockedIncrement(&g_int_resumed);
        InterlockedExchange(&t->interrupted, 0);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
#if defined(_M_ARM)
    if (er->ExceptionCode == EXCEPTION_MEGLER_RESUME && er->NumberParameters == 1) {
        /* A thread back from an interruption: every register as it was. Its state is taken from bit 0 of Pc. */
        mg_thread *t = (mg_thread *)er->ExceptionInformation[0];
        *ep->ContextRecord = t->was;
        if (ep->ContextRecord->Cpsr & 0x20u) ep->ContextRecord->Pc |= 1u;
        else {
            ep->ContextRecord->Pc &= ~1u;
#ifdef MG_WP81
            /* The kernel may force an exception return into Thumb mode.
               Use the same interworking slot as a repaired page fault. */
            ep->ContextRecord->Pc = (DWORD)mg_wp81_resume_arm(ep->ContextRecord->Pc);
            if (ep->ContextRecord->Pc & 1u) ep->ContextRecord->Cpsr |= 0x20u;
#endif
        }
        InterlockedIncrement(&g_int_resumed);
        InterlockedExchange(&t->interrupted, 0);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode == EXCEPTION_MEGLER_ARM_BREAKPOINTS) {
        /* A thread asking for the process's hardware breakpoints (mg_breakpoints_arm): NtContinue gives them to it. */
        bp_fill(ep->ContextRecord);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
    memset(&f, 0, sizeof(f));
    f.code = er->ExceptionCode;
#if defined(_M_ARM)
    if (er->ExceptionCode == EXCEPTION_BREAKPOINT && bp_listed(ep->ContextRecord->Pc & ~(DWORD)1)) {
        /* Stopped at one of the process's hardware breakpoints, before the instruction: the core does it. */
        f.kind = MG_FAULT_BREAKPOINT;
        f.regs = (mg_addr *)&ep->ContextRecord->R0;
        f.cpsr = (u32 *)&ep->ContextRecord->Cpsr;
        if (g_fault_handler && g_fault_handler(&f)) return EXCEPTION_CONTINUE_EXECUTION;
        note_exception(ep, "passed on (a hardware breakpoint the core had nothing for)");
        return EXCEPTION_CONTINUE_SEARCH;
    }
#endif
    switch (er->ExceptionCode) {
    case EXCEPTION_ILLEGAL_INSTRUCTION:
        f.kind = MG_FAULT_ILLEGAL;
        break;
    case EXCEPTION_ACCESS_VIOLATION:
    case EXCEPTION_IN_PAGE_ERROR:
        f.kind = MG_FAULT_ACCESS;
        if (er->NumberParameters >= 2) {
            f.write = er->ExceptionInformation[0] == 1;
            f.exec = er->ExceptionInformation[0] == 8;
            f.address = (mg_addr)er->ExceptionInformation[1];
        }
        break;
    case EXCEPTION_DATATYPE_MISALIGNMENT:
    case EXCEPTION_INT_DIVIDE_BY_ZERO:
    case EXCEPTION_PRIV_INSTRUCTION:
        f.kind = MG_FAULT_OTHER;
        break;
    case 0xC0000008u: /* STATUS_INVALID_HANDLE */
        /*
         * A handle that was not open, used or closed: an app's process has the system check every handle strictly, and
         * says so with this exception, which nothing further down takes -- the search for a handler then went up into
         * Android code, which has no unwinding tables, and ended the process with 0x80000002 (urent's WebView did, on the
         * page after asking for its SMS code). On Linux the same call fails with EBADF and the program goes on. Continued,
         * the exception makes the system call return STATUS_INVALID_HANDLE to its caller, which fails as on Linux. The
         * first few are said, with who called.
         */
        if (!(er->ExceptionFlags & EXCEPTION_NONCONTINUABLE)) {
            static volatile LONG said;
            const bool say = InterlockedIncrement(&said) <= 8;
            if (say) {
                note_exception(ep, "continued (a handle that was not open: the call fails, as Linux's EBADF)");
#if defined(_M_ARM)
                note_callers((mg_addr)ep->ContextRecord->Sp, "the invalid handle");
#endif
            }
#if defined(_M_ARM)
            /* (Returns only when the frame is not the dispatcher's.) */
            return_from_raise_user_exception(ep, say);
#endif
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        f.kind = MG_FAULT_OTHER;
        break;
#if defined(_M_ARM)
    case EXCEPTION_STACK_OVERFLOW:
        /*
         * The page that ends the stack (a guard, mg_mem_stack_end) touched with 16 KB or more of the stack still below sp:
         * no thread out of stack, but a probe of ART's compiled code -- a load 16 KB below sp at a frame's entry -- of the
         * page ART protects (bionic/mg_libc_mem.c, mprotect). Windows says the address; the fault goes to the core as an
         * access, where ART's handler turns it into StackOverflowError (bionic/mg_libc_misc.c, mg_signal_runtime_fault),
         * or it is reported. The guard is off the page now, as off any stack's once touched; ART guards it again after its
         * error. With less below sp a thread out of stack, reported from a stack kept for that (below).
         */
        if (er->NumberParameters >= 2 && stack_room((DWORD_PTR)ep->ContextRecord->Sp) >= 16 * 1024) {
            f.kind = MG_FAULT_ACCESS;
            f.write = er->ExceptionInformation[0] == 1;
            f.address = (mg_addr)er->ExceptionInformation[1];
            break;
        }
        if (InterlockedCompareExchange(&g_spare_stack_taken, 1, 0) != 0) return EXCEPTION_CONTINUE_SEARCH;
        g_overflow_record = *er;
        g_overflow_context = *ep->ContextRecord;
        ep->ContextRecord->Sp = ((DWORD)(DWORD_PTR)(g_spare_stack + sizeof(g_spare_stack)) - 64) & ~7u;
        ep->ContextRecord->Lr = 0;
        ep->ContextRecord->Pc = (DWORD)(DWORD_PTR)overflow_landing | 1u;
        ep->ContextRecord->Cpsr = (ep->ContextRecord->Cpsr & ~0x0600FC00u) | 0x20u;
        return EXCEPTION_CONTINUE_EXECUTION;
#endif
    default:
        if (er->ExceptionCode == 0xE06D7363u) {
            /*
             * A C++ exception, from the shell or from a library. One that is
             * caught is nothing; one that is not, or that meets Android
             * code's frames on its way up (nothing can unwind those), ends
             * in terminate() and a process gone with no other word.
             */
            /*
             * Only on a thread that runs Android code, and only the first
             * few: the system's own libraries throw and catch them all day
             * on the shell's threads (DirectWrite does for every font it
             * looks up), and that is nobody's business.
             */
            {
                static volatile LONG said;
                if (mg_guest_tp_get() && InterlockedIncrement(&said) <= 12) {
                    note_exception(ep, "a C++ exception was thrown on a thread of the app's (harmless if something catches it)");
#if defined(_M_ARM)
                    note_callers((mg_addr)ep->ContextRecord->Sp, "the C++ exception");
#endif
                }
            }
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if (exception_is_traffic(er->ExceptionCode)) return EXCEPTION_CONTINUE_SEARCH;
        /*
         * A breakpoint (what a compiler's trap and an assertion come to),
         * arithmetic, a bad handle... In Android code nothing further down
         * can take it, since that code has no handlers Windows knows of, so
         * it is a fault like any other. Elsewhere something may, so it is
         * noted and passed on.
         */
        f.kind = MG_FAULT_OTHER;
        if (!g_interrupt_in_guest || !g_interrupt_in_guest(MG_ARCH_ARM32 ? (mg_addr)(DWORD_PTR)er->ExceptionAddress & ~(mg_addr)1
                                                                             : (mg_addr)(DWORD_PTR)er->ExceptionAddress)) {
            note_exception(ep, "passed on");
            return EXCEPTION_CONTINUE_SEARCH;
        }
        break;
    }
#if defined(_M_ARM)
    /* R0..R12, Sp, Lr, Pc are sixteen consecutive ULONGs in the ARM CONTEXT, Cpsr the next. */
    f.regs = (mg_addr *)&ep->ContextRecord->R0;
    f.cpsr = (u32 *)&ep->ContextRecord->Cpsr;
#elif defined(_M_X64)
    /* Rax, Rcx, Rdx, Rbx, Rsp, Rbp, Rsi, Rdi, R8..R15 and Rip are seventeen consecutive DWORD64s in the x64 CONTEXT. */
    f.regs = (mg_addr *)&ep->ContextRecord->Rax;
    f.cpsr = (u32 *)&ep->ContextRecord->EFlags;
#elif defined(_M_ARM64)
    /* X0..X30 (Fp and Lr the last two), Sp and Pc are consecutive DWORD64s in the ARM64 CONTEXT. */
    f.regs = (mg_addr *)&ep->ContextRecord->X0;
    f.cpsr = (u32 *)&ep->ContextRecord->Cpsr;
#elif defined(_M_IX86)
    {
        /* The x86 CONTEXT keeps them in an order of its own: copied out in the instructions' order, and back. */
        CONTEXT *c = ep->ContextRecord;
        mg_addr regs[MG_REG_COUNT];
        bool resume;
        regs[0] = c->Eax; regs[1] = c->Ecx; regs[2] = c->Edx; regs[3] = c->Ebx; regs[4] = c->Esp; regs[5] = c->Ebp;
        regs[6] = c->Esi; regs[7] = c->Edi; regs[8] = c->Eip;
        f.regs = regs;
        f.cpsr = (u32 *)&c->EFlags;
        resume = g_fault_handler && g_fault_handler(&f);
        if (!resume) return EXCEPTION_CONTINUE_SEARCH;
        c->Eax = regs[0]; c->Ecx = regs[1]; c->Edx = regs[2]; c->Ebx = regs[3]; c->Esp = regs[4]; c->Ebp = regs[5];
        c->Esi = regs[6]; c->Edi = regs[7]; c->Eip = regs[8];
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
    if (g_fault_handler && g_fault_handler(&f)) {
#if defined(MG_WP81) && defined(_M_ARM)
        /* A repaired lazy page retries the same instruction without
           requesting a new PC. Preserve ARM state on that path too. */
        if (f.regs && f.cpsr && !(*f.cpsr & 0x20u) && !(f.regs[15] & 2))
            mg_fault_resume_at(&f, f.regs[15] & ~1u);
#endif
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void mg_fault_resume_at(mg_fault *f, mg_addr target)
{
    if (!f->regs) return;
#if defined(_M_ARM)
    /* Bit 0 stays in Pc: that, not the T bit, is what the thread's state is taken from when the context is resumed. */
#ifdef MG_WP81
    if (!(target & 1)) target=mg_wp81_resume_arm(target);
#endif
    f->regs[15] = (u32)target;
    if (f->cpsr) *f->cpsr = (target & 1) ? (*f->cpsr | 0x20u) : (*f->cpsr & ~0x20u);
#else
    f->regs[MG_REG_PC] = target;
#endif
}

#if MG_UWP
/*
 * The SDK's headers leave this out of the app partition, but the function is
 * in the phone's kernelbase like any other (OneCoreUAP.lib resolves it). A
 * vectored handler is the only kind that sees a fault in guest code first:
 * guest code has no unwind tables for a frame-based handler to be found by.
 */
WINBASEAPI PVOID WINAPI AddVectoredExceptionHandler(ULONG First, PVECTORED_EXCEPTION_HANDLER Handler);
#endif

void mg_fault_set_handler(mg_fault_handler h)
{
    static bool installed;
    g_fault_handler = h;
    if (!installed) {
        installed = true;
        if (!AddVectoredExceptionHandler(1, on_exception)) mg_err("host: no vectored exception handler; faults in guest code cannot be repaired");
#if defined(_M_ARM)
        {
            HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
            g_nt_continue = ntdll ? (nt_continue_fn)(void *)GetProcAddress(ntdll, "NtContinue") : NULL;
        }
#endif
#if defined(_M_X64)
        {
            /*
             * Whether the collector's stops look at the registers they are given (regs_not_its_own): on an x64 processor's
             * Windows, not an ARM64 one's, which runs an x64 process emulated and makes its contexts up. Asked here, before
             * any thread is stopped: nothing that may take the loader's lock is called while one is.
             */
            typedef BOOL(WINAPI * wow64_process2_fn)(HANDLE, USHORT *, USHORT *);
            HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
            wow64_process2_fn fn = kernel ? (wow64_process2_fn)(void *)GetProcAddress(kernel, "IsWow64Process2") : NULL;
            USHORT process = 0, native = 0;
            if (!fn || (fn(GetCurrentProcess(), &process, &native) && native == IMAGE_FILE_MACHINE_AMD64)) InterlockedExchange(&g_stop_look, 1);
        }
#elif defined(_M_ARM64)
        /* (An ARM64 process runs on an ARM64 processor's Windows alone.) */
        InterlockedExchange(&g_stop_look, 1);
#endif
        SetUnhandledExceptionFilter(on_unhandled);
        signal(SIGABRT, on_abort);
        _set_invalid_parameter_handler(on_invalid_parameter);
        _set_purecall_handler(on_pure_call);
    }
}

/* ------------------------------------------------------------------- time */

static u64 filetime_to_unix_ns(FILETIME ft)
{
    u64 t = ((u64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;     /* 100 ns since 1601 */
    if (t < 116444736000000000ull) return 0;
    return (t - 116444736000000000ull) * 100ull;
}

/*
 * How many nanoseconds a tick of the performance counter is: whole ones, and what is left of one in 2^64ths. Ticks times
 * that are the same nanoseconds as by dividing (one less at times), with no 64-bit division, which a 32-bit ARM processor
 * does by a function of the C runtime's, three to a call: an app asks the time all the while (ART's compiler twice for
 * each method). The same for every thread that finds it out.
 */
typedef struct tick_scale {
    u64 whole, fraction;
} tick_scale;

static const tick_scale *tick_ns(tick_scale *local)
{
    static tick_scale scale;
    static volatile LONG state;
    /* Never wait on a thread interrupted during initialization. Concurrent
       first calls compute an identical local scale until publication. */
#if defined(__clang__)
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2) {
#else
    if (InterlockedCompareExchange(&state, 2, 2) != 2) {
#endif
        tick_scale *out = InterlockedCompareExchange(&state, 1, 0) ? local : &scale;
        LARGE_INTEGER freq;
        u64 rest, fraction = 0;
        int i;
        QueryPerformanceFrequency(&freq);
        rest = 1000000000ull % (u64)freq.QuadPart;
        for (i = 0; i < 64; i++) {
            rest <<= 1;
            fraction <<= 1;
            if (rest >= (u64)freq.QuadPart) {
                rest -= (u64)freq.QuadPart;
                fraction |= 1;
            }
        }
        out->whole = 1000000000ull / (u64)freq.QuadPart;
        out->fraction = fraction;
        if (out == local) return local;
        InterlockedExchange(&state, 2);
    }
    return &scale;
}

/* The upper 64 bits of a product of 64-bit numbers. */
static u64 mul_upper(u64 a, u64 b)
{
#if defined(_M_X64) || defined(_M_ARM64)
    return __umulh(a, b);
#else
    const u32 a0 = (u32)a, a1 = (u32)(a >> 32), b0 = (u32)b, b1 = (u32)(b >> 32);
    const u64 low = (u64)a0 * b0, x = (u64)a0 * b1, y = (u64)a1 * b0;
    return (u64)a1 * b1 + (x >> 32) + (y >> 32) + (((low >> 32) + (u32)x + (u32)y) >> 32);
#endif
}

u64 mg_time_monotonic_ns(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return mg_ticks_ns((u64)now.QuadPart);
}

u64 mg_time_ticks(void)
{
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (u64)now.QuadPart;
}

u64 mg_ticks_ns(u64 ticks)
{
    tick_scale local;
    const tick_scale *ns = tick_ns(&local);
    return ticks * ns->whole + mul_upper(ticks, ns->fraction);
}

u64 mg_time_realtime_ns(void)
{
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    return filetime_to_unix_ns(ft);
}

i32 mg_time_utc_offset(i64 unix_seconds, bool *dst)
{
    /* The zone's rules for the current year, applied to the moment asked about. */
    TIME_ZONE_INFORMATION tz;
    SYSTEMTIME utc, local;
    FILETIME fu, fl;
    u64 t = (u64)(unix_seconds * 10000000ll) + 116444736000000000ull, lt;
    DWORD id = GetTimeZoneInformation(&tz);
    fu.dwLowDateTime = (DWORD)t;
    fu.dwHighDateTime = (DWORD)(t >> 32);
    if (!FileTimeToSystemTime(&fu, &utc) || !SystemTimeToTzSpecificLocalTime(&tz, &utc, &local) ||
        !SystemTimeToFileTime(&local, &fl)) {
        if (dst) *dst = id == TIME_ZONE_ID_DAYLIGHT;
        return -(i32)(tz.Bias + (id == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : tz.StandardBias)) * 60;
    }
    lt = ((u64)fl.dwHighDateTime << 32) | fl.dwLowDateTime;
    {
        i32 off = (i32)(((i64)lt - (i64)t) / 10000000ll);
        if (dst) *dst = off != -(i32)(tz.Bias + tz.StandardBias) * 60;
        return off;
    }
}

/* ------------------------------------------------------------------ files */

struct mg_file {
    HANDLE h;
    bool append;
    bool positioned;
};

void *mg_file_map(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    u64 aligned = offset & ~(u64)0xFFFF;
    size_t delta = (size_t)(offset - aligned);
    HANDLE m;
    void *v;
    if (!f || !size) return NULL;
#if MG_UWP
    m = CreateFileMappingFromApp(f->h, NULL, PAGE_READONLY, 0, NULL);
#else
    m = CreateFileMappingW(f->h, NULL, PAGE_READONLY, 0, 0, NULL);
#endif
    if (!m) return NULL;
    /* (At the top of what is free on a 32-bit host, as the app's other mappings: view_high.) */
    v = view_high(m, false, aligned, size + delta);
#if MG_UWP
    if (!v) v = MapViewOfFileFromApp(m, FILE_MAP_READ, aligned, size + delta);
#else
    if (!v) v = MapViewOfFile(m, FILE_MAP_READ, (DWORD)(aligned >> 32), (DWORD)aligned, size + delta);
#endif
    CloseHandle(m);                    /* the view keeps the mapping */
    if (!v) return NULL;
    view_hold_dup(v, f->h);
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

/*
 * A private view of a file, read-only as it is mapped and copy-on-write where a page is asked writable later
 * (mg_mem_protect, copy_view): the file's section made PAGE_WRITECOPY, its view read-only -- Windows charges a view
 * mapped copy-on-write its whole size at once, a read-only one nothing -- and known among the copy views. MAP_PRIVATE's
 * mapping of a file as Linux has it: the file's pages until written, a page written the process's own.
 */
void *mg_file_map_cow(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    const u64 aligned = offset & ~(u64)0xFFFF;
    const size_t delta = (size_t)(offset - aligned);
    const bool high = g_views_high < 0 ? sizeof(void *) == 4 : g_views_high > 0;
    HANDLE m;
    PVOID v = NULL;
    SIZE_T view_size = size + delta;
    LARGE_INTEGER at;
    if (!f || !size || !nt_map_view()) return NULL;
#if MG_UWP
    m = CreateFileMappingFromApp(f->h, NULL, PAGE_WRITECOPY, 0, NULL);
#else
    m = CreateFileMappingW(f->h, NULL, PAGE_WRITECOPY, 0, 0, NULL);
#endif
    if (!m) return NULL;
    at.QuadPart = (LONGLONG)aligned;
    /* (2: ViewUnmap; at the top of what is free on a 32-bit host, as the app's other views: view_high.) */
    if (g_nt_map_view(m, GetCurrentProcess(), &v, 0, 0, &at, &view_size, 2, high ? MEM_TOP_DOWN : 0, PAGE_READONLY) < 0) v = NULL;
    CloseHandle(m);                    /* the view keeps the mapping */
    if (!v) return NULL;
    view_hold_dup(v, f->h);
    copy_view_note(v, true);
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

/*
 * A writable shared view of a file (mg_host.h): the file's section made PAGE_READWRITE, a view of it read-write -- at the
 * top of what is free on a 32-bit host, as the app's other views (view_high). The file handle is kept with the view, as a
 * read-only one's is (view_hold_dup).
 */
void *mg_file_map_shared(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped)
{
    u64 aligned = offset & ~(u64)0xFFFF;
    size_t delta = (size_t)(offset - aligned);
    HANDLE m;
    void *v;
    if (!f || !size) return NULL;
#if MG_UWP
    m = CreateFileMappingFromApp(f->h, NULL, PAGE_READWRITE, 0, NULL);
#else
    m = CreateFileMappingW(f->h, NULL, PAGE_READWRITE, 0, 0, NULL);
#endif
    if (!m) return NULL;
    v = view_high(m, true, aligned, size + delta);
#if MG_UWP
    if (!v) v = MapViewOfFileFromApp(m, FILE_MAP_WRITE, aligned, size + delta);
#else
    if (!v) v = MapViewOfFile(m, FILE_MAP_WRITE, (DWORD)(aligned >> 32), (DWORD)aligned, size + delta);
#endif
    CloseHandle(m);                    /* the view keeps the mapping */
    if (!v) return NULL;
    view_hold_dup(v, f->h);
    views_count(size + delta, 1);
    *base = v;
    *mapped = size + delta;
    return (u8 *)v + delta;
}

/*
 * (Windows 10 Mobile has no placeholders, and a view goes only where nothing is reserved: the place is found by reserving the
 * whole range -- at the top of what is free where views go there, view_high -- given back, and the two views made at it at
 * once by the system call under MapViewOfFile, which takes a base. Another thread may take some of it in between: then again.)
 */
void *mg_file_map_holed(mg_file *f, u64 offset, size_t size, size_t *hole_lo, size_t *hole_hi, void *bases[2], size_t sizes[2])
{
    const u64 aligned = offset & ~(u64)0xFFFF;
    const size_t delta = (size_t)(offset - aligned), whole = size + delta;
    size_t head, head_room, tail_at;
    const bool high = g_views_high < 0 ? sizeof(void *) == 4 : g_views_high > 0;
    HANDLE m;
    u8 *result = NULL;
    int tries;
    if (!f || !size || *hole_lo >= *hole_hi || *hole_hi >= size || !nt_map_view()) return NULL;
    head = delta + *hole_lo;
    head_room = (head + 0xFFFF) & ~(size_t)0xFFFF;
    tail_at = (delta + *hole_hi) & ~(size_t)0xFFFF;
    if (tail_at <= head_room || tail_at >= whole) return NULL;
#if MG_UWP
    m = CreateFileMappingFromApp(f->h, NULL, PAGE_READONLY, 0, NULL);
#else
    m = CreateFileMappingW(f->h, NULL, PAGE_READONLY, 0, 0, NULL);
#endif
    if (!m) return NULL;
    for (tries = 0; tries < 3 && !result; tries++) {
        u8 *at = (u8 *)valloc(NULL, whole, MEM_RESERVE | (high ? MEM_TOP_DOWN : 0), PAGE_READWRITE);
        PVOID b0, b1;
        SIZE_T s0 = head, s1 = whole - tail_at;
        LARGE_INTEGER o0, o1;
        if (!at) break;
        VirtualFree(at, 0, MEM_RELEASE);
        b0 = at;
        b1 = at + tail_at;
        o0.QuadPart = (LONGLONG)aligned;
        o1.QuadPart = (LONGLONG)(aligned + tail_at);
        /* (2: ViewUnmap, the view not handed to a child process. A base given, the view is there or not at all.) */
        if (g_nt_map_view(m, GetCurrentProcess(), &b0, 0, 0, &o0, &s0, 2, 0, PAGE_READONLY) < 0) continue;
        if (g_nt_map_view(m, GetCurrentProcess(), &b1, 0, 0, &o1, &s1, 2, 0, PAGE_READONLY) < 0) {
            UnmapViewOfFile(b0);
            continue;
        }
        result = at + delta;
    }
    CloseHandle(m);                    /* the views keep the mapping */
    if (!result) return NULL;
    view_hold_dup(result - delta, f->h);
    view_hold_dup(result - delta + tail_at, f->h);
    views_count(head, 1);
    views_count(whole - tail_at, 1);
    bases[0] = result - delta;
    sizes[0] = head;
    bases[1] = result - delta + tail_at;
    sizes[1] = whole - tail_at;
    *hole_lo = ((head + MG_PAGE - 1) & ~(size_t)(MG_PAGE - 1)) - delta;
    *hole_hi = tail_at - delta;
    return result;
}

static int err_of(DWORD e)
{
    switch (e) {
    case ERROR_SUCCESS: return MG_E_OK;
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: case ERROR_BAD_PATHNAME: case ERROR_INVALID_NAME:
        return MG_E_NOENT;
    case ERROR_ACCESS_DENIED: case ERROR_WRITE_PROTECT: return MG_E_ACCESS;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: return MG_E_BUSY;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return MG_E_EXIST;
    case ERROR_DIRECTORY: return MG_E_NOTDIR;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return MG_E_NOSPC;
    case ERROR_DIR_NOT_EMPTY: return MG_E_NOTEMPTY;
    case ERROR_INVALID_PARAMETER: return MG_E_INVAL;
    case ERROR_NOT_SAME_DEVICE: return MG_E_XDEV;
    default: return MG_E_IO;
    }
}
#define SET_ERR() do { if (err) *err = err_of(GetLastError()); } while (0)

/*
 * A drive's absolute path that Win32 would refuse for its length, as "\\?\" and the whole path, which Win32 takes up to
 * 32767 characters: MAX_PATH (260 with the terminating zero) for a file, 12 less for CreateDirectory, which keeps room for
 * an 8.3 name. Apps' own names can be that long: Instagram's Superpack unpacks a library whose path in the app's data folder
 * is 262 characters, and stopped at "could not open file to write". "\\?\" takes every part as a name, so "." and ".." parts
 * are resolved here. Shorter paths, and relative ones, are returned as they were: Win32's own handling of names, which the
 * rest of this file relies on, stays theirs. Frees `w` when it returns another string.
 */
static wchar_t *long_path(wchar_t *w)
{
    size_t n = wcslen(w), i = 2, o;
    wchar_t *l;
    if (n < MAX_PATH - 12 || !((w[0] >= L'A' && w[0] <= L'Z') || (w[0] >= L'a' && w[0] <= L'z')) || w[1] != L':' || w[2] != L'\\')
        return w;
    l = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + 6));
    memcpy(l, L"\\\\?\\", 4 * sizeof(wchar_t));
    l[4] = w[0];
    l[5] = L':';
    o = 6;
    while (i < n) {
        size_t j, len;
        while (i < n && w[i] == L'\\') i++;
        for (j = i; j < n && w[j] != L'\\'; j++) {}
        len = j - i;
        if (len == 2 && w[i] == L'.' && w[i + 1] == L'.') {
            while (o > 6 && l[o - 1] != L'\\') o--;
            if (o > 6) o--;
        } else if (len && !(len == 1 && w[i] == L'.')) {
            l[o++] = L'\\';
            memcpy(l + o, w + i, len * sizeof(wchar_t));
            o += len;
        }
        i = j;
    }
    if (o == 6) l[o++] = L'\\';
    l[o] = 0;
    free(w);
    return l;
}

/* UTF-8 with forward slashes to what Win32 takes, with the names in it that Windows refuses mapped (mg_host.h); malloc'd. */
static wchar_t *wide_path(const char *path)
{
    char *mapped = mg_name_to_host(path, MG_NAME_HOST);
    int n = MultiByteToWideChar(CP_UTF8, 0, mapped, -1, NULL, 0);
    wchar_t *w, *p;
    if (n <= 0) n = 1;
    w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (size_t)(n + 1));
    MultiByteToWideChar(CP_UTF8, 0, mapped, -1, w, n);
    free(mapped);
    for (p = w; *p; p++)
        if (*p == L'/') *p = L'\\';
    /* A trailing separator makes several calls fail ("C:\dir\"); a bare root keeps its own. */
    n = (int)wcslen(w);
    while (n > 3 && w[n - 1] == L'\\') w[--n] = 0;
    return long_path(w);
}

static char *utf8_of(const wchar_t *w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s = (char *)mg_alloc((size_t)(n > 0 ? n : 1) + 1);
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

/* A foreign path's handle (mg_host.h), which the file's owner hands over; NULL with *err set. */
static HANDLE foreign_handle(const char *path, int flags, int kind, int *err)
{
    HANDLE h = (HANDLE)mg_foreign_open(path, flags, kind, err);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = MG_E_IO;
        return NULL;
    }
    return h;
}

/* A path's own handle, as a foreign path's owner hands one out (mg_host.h): the tests' stand-in of the shell's storage. */
static int handle_err(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: return MG_E_NOENT;
    case ERROR_ACCESS_DENIED: return MG_E_ACCESS;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return MG_E_EXIST;
    case ERROR_DIRECTORY: return MG_E_NOTDIR;
    default: return MG_E_IO;
    }
}

void *mg_host_open_handle(const char *path, int flags, int kind, int *err)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    wchar_t *w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (size_t)(n > 0 ? n : 1)), *p;
    CREATEFILE2_EXTENDED_PARAMETERS ex;
    DWORD access = 0, disposition = OPEN_EXISTING;
    HANDLE h;
    void *out = NULL;
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n);
    for (p = w; *p; p++)
        if (*p == L'/') *p = L'\\';
    memset(&ex, 0, sizeof(ex));
    ex.dwSize = sizeof(ex);
    ex.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (kind == MG_FOREIGN_FILE) {
        if (flags & MG_O_READ) access |= GENERIC_READ;
        if (flags & MG_O_WRITE) access |= GENERIC_WRITE;
        if (!access) access = GENERIC_READ;
        if ((flags & MG_O_CREATE) && (flags & MG_O_EXCL)) disposition = CREATE_NEW;
        else if ((flags & MG_O_CREATE) && (flags & MG_O_TRUNC)) disposition = CREATE_ALWAYS;
        else if (flags & MG_O_CREATE) disposition = OPEN_ALWAYS;
        else if (flags & MG_O_TRUNC) disposition = TRUNCATE_EXISTING;
    } else {
        /* The one way Windows opens a directory; a file opens this way too. */
        ex.dwFileFlags = FILE_FLAG_BACKUP_SEMANTICS;
        access = kind == MG_FOREIGN_DIR ? GENERIC_READ : FILE_READ_ATTRIBUTES;
    }
    h = CreateFile2(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition, &ex);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        mg_stat st;
        *err = handle_err(e);
        if (e == ERROR_ACCESS_DENIED && kind == MG_FOREIGN_FILE && mg_path_stat(path, &st, NULL) && st.is_dir) *err = MG_E_ISDIR;
    } else if (kind == MG_FOREIGN_DIR) {
        FILE_STANDARD_INFO si;
        if (GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si)) && si.Directory) {
            out = h;
        } else {
            CloseHandle(h);
            *err = MG_E_NOTDIR;
        }
    } else {
        out = h;
    }
    return out;
}

/* ------------------------------------------------ files by handle (mg_host.h) */

#define HANDLE_FILES 8

static SRWLOCK g_by_handle_lock = SRWLOCK_INIT;
static struct {
    char *path;
    void *(*open)(void *user);
    void *user;
} g_by_handle[HANDLE_FILES];

static bool same_path(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a == '/' ? '\\' : (*a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a);
        char y = *b == '/' ? '\\' : (*b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b);
        if (x != y) return false;
    }
    return !*a && !*b;
}

bool mg_file_by_handle(const char *path, void *(*open)(void *user), void *user)
{
    int i, free_at = -1;
    bool done = false;
    if (!path) return false;
    AcquireSRWLockExclusive(&g_by_handle_lock);
    for (i = 0; i < HANDLE_FILES; i++) {
        if (g_by_handle[i].path && same_path(g_by_handle[i].path, path)) {
            free(g_by_handle[i].path);
            memset(&g_by_handle[i], 0, sizeof(g_by_handle[i]));
        }
        if (!g_by_handle[i].path && free_at < 0) free_at = i;
    }
    if (!open) {
        done = true;
    } else if (free_at >= 0) {
        g_by_handle[free_at].path = mg_strdup(path);
        g_by_handle[free_at].open = open;
        g_by_handle[free_at].user = user;
        done = true;
    }
    ReleaseSRWLockExclusive(&g_by_handle_lock);
    return done;
}

/* A new handle of a file by handle, INVALID_HANDLE_VALUE when it is none, NULL when its owner gave none. */
static HANDLE by_handle(const char *path)
{
    void *(*open)(void *) = NULL;
    void *user = NULL;
    int i;
    AcquireSRWLockShared(&g_by_handle_lock);
    for (i = 0; i < HANDLE_FILES; i++)
        if (g_by_handle[i].path && same_path(g_by_handle[i].path, path)) {
            open = g_by_handle[i].open;
            user = g_by_handle[i].user;
        }
    ReleaseSRWLockShared(&g_by_handle_lock);
    if (!open) return INVALID_HANDLE_VALUE;
    {
        HANDLE h = (HANDLE)open(user);
        return h == INVALID_HANDLE_VALUE ? NULL : h;
    }
}

/*
 * A file's view that runs: the file opened to be read and run (GENERIC_EXECUTE, which PAGE_EXECUTE_READ wants of it), a
 * mapping and a view of the whole of it. In an app container, as a JIT's memory, it needs the codeGeneration capability:
 * refused, it is NULL, and the caller copies.
 *
 * The file's handle stays open as long as the view does (view_hold; closed by mg_section_unmap). A view alone does
 * not keep its file: a rename over a file that is mapped but open nowhere succeeds (MoveFileEx's REPLACE_EXISTING, without
 * POSIX's semantics too: tried on Windows 11), and the file replaced is deleted under the view -- whose pages, once Windows
 * has taken them out of memory, are read again from a file that is no more: zeros, or whatever its clusters hold since.
 * The JIT's caches are written beside the file and renamed over it, by the process that maps it and by every other app;
 * on 0.1.0.850's phones compiled code taken from the view ran into such bytes in an app in the background past its memory
 * limit, or suspended for 39 minutes (ARQ: every thread that came back to its loop faulted at the end of the view), and
 * the cache written after had them under sums made over them, which every start after ran (Settings, the Play Store,
 * WhatsApp; dvm/mg_dvm_jit_cache.c). With a handle open the rename over it is refused, mg_path_rename puts the file aside
 * instead, and it stays whole until the handle closes, as POSIX keeps an unlinked file for whoever has it.
 */
/* (Windows' views fault cheaply: what is read whole is viewed, as before.) */
void *mg_file_read_view(mg_file *f, u64 offset, size_t size, void **base, size_t *mapped) { return mg_file_map(f, offset, size, base, mapped); }
void *mg_file_read_view_holed(mg_file *f, u64 offset, size_t size, size_t *hole_lo, size_t *hole_hi, void *bases[2], size_t sizes[2])
{
    return mg_file_map_holed(f, offset, size, hole_lo, hole_hi, bases, sizes);
}

void *mg_file_map_code(const char *path, size_t *size)
{
    wchar_t *w;
    HANDLE h, m;
    LARGE_INTEGER sz;
    void *v;
    if (!path || mg_path_is_foreign(path)) return NULL;
    w = wide_path(path);
    h = CreateFile2(w, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, NULL);
    free(w);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || (u64)sz.QuadPart > 0x7FFFFFFFu) {
        CloseHandle(h);
        return NULL;
    }
#if MG_UWP
    m = CreateFileMappingFromApp(h, NULL, PAGE_EXECUTE_READ, 0, NULL);
#else
    m = CreateFileMappingW(h, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
#endif
    if (!m) {
        CloseHandle(h);
        return NULL;
    }
#if MG_UWP
    v = MapViewOfFileFromApp(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, (SIZE_T)sz.QuadPart);
#else
    v = MapViewOfFile(m, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, (SIZE_T)sz.QuadPart);
#endif
    CloseHandle(m);
    if (!v || !view_hold(v, h)) CloseHandle(h);
    if (!v) return NULL;
    views_count((size_t)sz.QuadPart, 1);
    *size = (size_t)sz.QuadPart;
    return v;
}

mg_file *mg_file_open(const char *path, int flags, int *err)
{
    wchar_t *w;
    DWORD access = 0, disp;
    HANDLE h;
    mg_file *f;
    h = path ? by_handle(path) : INVALID_HANDLE_VALUE;
    if (h != INVALID_HANDLE_VALUE) {
        if (!h || (flags & (MG_O_WRITE | MG_O_CREATE | MG_O_TRUNC | MG_O_APPEND))) {
            if (h) CloseHandle(h);
            if (err) *err = h ? MG_E_ACCESS : MG_E_IO;
            return NULL;
        }
        f = (mg_file *)mg_alloc(sizeof(*f));
        f->h = h;
        f->append = false;
        f->positioned = (flags & MG_O_POSITIONED) != 0;
        if (err) *err = MG_E_OK;
        return f;
    }
    if (mg_path_is_foreign(path)) {
        h = foreign_handle(path, flags, MG_FOREIGN_FILE, err);
        if (!h) return NULL;
        f = (mg_file *)mg_alloc(sizeof(*f));
        f->h = h;
        f->append = (flags & MG_O_APPEND) != 0;
        f->positioned = (flags & MG_O_POSITIONED) != 0;
        return f;
    }
    w = wide_path(path);
    if (flags & MG_O_READ) access |= GENERIC_READ;
    if (flags & MG_O_WRITE) access |= GENERIC_WRITE;
    if (!access) access = GENERIC_READ;
    if ((flags & MG_O_CREATE) && (flags & MG_O_EXCL)) disp = CREATE_NEW;
    else if ((flags & MG_O_CREATE) && (flags & MG_O_TRUNC)) disp = CREATE_ALWAYS;
    else if (flags & MG_O_CREATE) disp = OPEN_ALWAYS;
    else if (flags & MG_O_TRUNC) disp = TRUNCATE_EXISTING;
    else disp = OPEN_EXISTING;
    h = CreateFile2(w, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disp, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED) {
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(w, GetFileExInfoStandard, &a) && (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                free(w);
                if (err) *err = MG_E_ISDIR;
                return NULL;
            }
        }
        free(w);
        if (err) *err = err_of(e);
        return NULL;
    }
    free(w);
    f = (mg_file *)mg_alloc(sizeof(*f));
    f->h = h;
    f->append = (flags & MG_O_APPEND) != 0;
    f->positioned = (flags & MG_O_POSITIONED) != 0;
    if (err) *err = MG_E_OK;
    return f;
}

void mg_file_close(mg_file *f)
{
    if (!f) return;
    CloseHandle(f->h);
    free(f);
}

i64 mg_file_read(mg_file *f, void *buf, size_t n, int *err)
{
    DWORD got = 0;
    BEFORE_SYSTEM_WRITE(buf, n);
    if (!ReadFile(f->h, buf, (DWORD)n, &got, NULL)) {
        if (GetLastError() == ERROR_HANDLE_EOF || GetLastError() == ERROR_BROKEN_PIPE) return 0;
        SET_ERR();
        return -1;
    }
    return (i64)got;
}

i64 mg_file_write(mg_file *f, const void *buf, size_t n, int *err)
{
    DWORD put = 0;
    BEFORE_SYSTEM_READ(buf, n);
    if (f->append) {
        LARGE_INTEGER zero;
        zero.QuadPart = 0;
        SetFilePointerEx(f->h, zero, NULL, FILE_END);
    }
    if (!WriteFile(f->h, buf, (DWORD)n, &put, NULL)) { SET_ERR(); return -1; }
    return (i64)put;
}

static bool tell(mg_file *f, LARGE_INTEGER *pos)
{
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    return SetFilePointerEx(f->h, zero, pos, FILE_CURRENT) != 0;
}

/*
 * pread and pwrite: the offset goes with the call (OVERLAPPED, on a handle that is not overlapped), so that the read or
 * the write is at it whatever another thread does with the same file meanwhile, as Linux's are. Seeking there first and
 * back after, two threads' reads took each other's offsets: Chromium reads and writes one file from several threads so,
 * and SQLite. The position is put back after, as pread leaves it (Windows moves it past what was read).
 */
static OVERLAPPED at_offset(u64 offset)
{
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)offset;
    ov.OffsetHigh = (DWORD)(offset >> 32);
    return ov;
}

i64 mg_file_pread(mg_file *f, void *buf, size_t n, u64 offset, int *err)
{
    LARGE_INTEGER saved;
    OVERLAPPED ov = at_offset(offset);
    DWORD got = 0;
    BOOL ok;
    DWORD e;
    if (!f->positioned && !tell(f, &saved)) { SET_ERR(); return -1; }
    BEFORE_SYSTEM_WRITE(buf, n);
    ok = ReadFile(f->h, buf, (DWORD)n, &got, &ov);
    e = GetLastError();
    if (!f->positioned) SetFilePointerEx(f->h, saved, NULL, FILE_BEGIN);
    if (!ok) {
        if (e == ERROR_HANDLE_EOF) return 0;
        if (err) *err = err_of(e);
        return -1;
    }
    return (i64)got;
}

i64 mg_file_pwrite(mg_file *f, const void *buf, size_t n, u64 offset, int *err)
{
    LARGE_INTEGER saved;
    OVERLAPPED ov = at_offset(offset);
    DWORD put = 0;
    BOOL ok;
    DWORD e;
    BEFORE_SYSTEM_READ(buf, n);
    if (!f->positioned && !tell(f, &saved)) { SET_ERR(); return -1; }
    ok = WriteFile(f->h, buf, (DWORD)n, &put, &ov);
    e = GetLastError();
    if (!f->positioned) SetFilePointerEx(f->h, saved, NULL, FILE_BEGIN);
    if (!ok) {
        if (err) *err = err_of(e);
        return -1;
    }
    return (i64)put;
}

i64 mg_file_seek(mg_file *f, i64 offset, int whence, int *err)
{
    LARGE_INTEGER to, now;
    to.QuadPart = offset;
    if (!SetFilePointerEx(f->h, to, &now, whence == 0 ? FILE_BEGIN : whence == 1 ? FILE_CURRENT : FILE_END)) {
        if (err) *err = GetLastError() == ERROR_NEGATIVE_SEEK ? MG_E_INVAL : err_of(GetLastError());
        return -1;
    }
    return (i64)now.QuadPart;
}

bool mg_file_truncate(mg_file *f, u64 size, int *err)
{
    LARGE_INTEGER saved, at;
    BOOL ok;
    if (!tell(f, &saved)) { SET_ERR(); return false; }
    at.QuadPart = (LONGLONG)size;
    ok = SetFilePointerEx(f->h, at, NULL, FILE_BEGIN) && SetEndOfFile(f->h);
    if (!ok) SET_ERR();
    SetFilePointerEx(f->h, saved, NULL, FILE_BEGIN);
    return ok != 0;
}

bool mg_file_sync(mg_file *f) { return FlushFileBuffers(f->h) != 0; }

/*
 * Windows' byte-range locks are the handle's and bind every other handle, of any process: what SQLite's own Windows layer
 * locks a database with. They are mandatory -- a range locked by another cannot be read or written through this one --
 * which is why SQLite's lie at 1 GB, past any page it reads or writes.
 */
bool mg_file_lock(mg_file *f, u64 offset, u64 length, bool exclusive, int *err)
{
    OVERLAPPED at;
    DWORD why;
    memset(&at, 0, sizeof(at));
    at.Offset = (DWORD)offset;
    at.OffsetHigh = (DWORD)(offset >> 32);
    if (LockFileEx(f->h, LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, (DWORD)length, (DWORD)(length >> 32), &at)) return true;
    why = GetLastError();
    if (why == ERROR_LOCK_VIOLATION || why == ERROR_IO_PENDING) {
        if (err) *err = MG_E_BUSY;
        return false;
    }
    /* (A file system without locks: as if granted.) */
    if (why == ERROR_INVALID_FUNCTION || why == ERROR_NOT_SUPPORTED) return true;
    if (err) *err = err_of(why);
    return false;
}

void mg_file_unlock(mg_file *f, u64 offset, u64 length)
{
    OVERLAPPED at;
    memset(&at, 0, sizeof(at));
    at.Offset = (DWORD)offset;
    at.OffsetHigh = (DWORD)(offset >> 32);
    UnlockFileEx(f->h, 0, (DWORD)length, (DWORD)(length >> 32), &at);
}

/*
 * A channel's file between two processes (mg_host.h): a handle of its own, overlapped, so that a wait for a lock is an
 * event's (and can end by time) and never holds up the handle's other calls; and the file's temporary attribute, which
 * keeps its pages in memory rather than written out.
 */
struct mg_xfile {
    HANDLE h;
    HANDLE ev;
};

mg_xfile *mg_xfile_open(const char *path, u64 size, int *err)
{
    CREATEFILE2_EXTENDED_PARAMETERS p;
    LARGE_INTEGER now, want;
    mg_xfile *f;
    wchar_t *w = wide_path(path);
    HANDLE h;
    memset(&p, 0, sizeof(p));
    p.dwSize = sizeof(p);
    p.dwFileAttributes = FILE_ATTRIBUTE_TEMPORARY;
    p.dwFileFlags = FILE_FLAG_OVERLAPPED;
    h = CreateFile2(w, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_ALWAYS, &p);
    free(w);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = err_of(GetLastError());
        return NULL;
    }
    want.QuadPart = (LONGLONG)size;
    if (GetFileSizeEx(h, &now) && now.QuadPart < want.QuadPart && (!SetFilePointerEx(h, want, NULL, FILE_BEGIN) || !SetEndOfFile(h))) {
        if (err) *err = err_of(GetLastError());
        CloseHandle(h);
        return NULL;
    }
    f = (mg_xfile *)mg_alloc(sizeof(*f));
    f->h = h;
    f->ev = CreateEventExW(NULL, NULL, CREATE_EVENT_MANUAL_RESET, EVENT_ALL_ACCESS);
    if (!f->ev) {
        if (err) *err = err_of(GetLastError());
        CloseHandle(h);
        free(f);
        return NULL;
    }
    if (err) *err = MG_E_OK;
    return f;
}

void mg_xfile_close(mg_xfile *f)
{
    if (!f) return;
    CloseHandle(f->h);
    CloseHandle(f->ev);
    free(f);
}

bool mg_xfile_take(mg_xfile *f, u64 at, u32 timeout_ms)
{
    OVERLAPPED o;
    DWORD got;
    memset(&o, 0, sizeof(o));
    o.Offset = (DWORD)at;
    o.OffsetHigh = (DWORD)(at >> 32);
    o.hEvent = f->ev;
    ResetEvent(f->ev);
    if (LockFileEx(f->h, LOCKFILE_EXCLUSIVE_LOCK | (timeout_ms ? 0 : LOCKFILE_FAIL_IMMEDIATELY), 0, 1, 0, &o)) return true;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    if (WaitForSingleObjectEx(f->ev, timeout_ms == MG_XFILE_FOREVER ? INFINITE : timeout_ms, FALSE) != WAIT_OBJECT_0) {
        /* (Cancelled, or granted as it was cancelled: which, the result says.) */
        CancelIoEx(f->h, &o);
        return GetOverlappedResult(f->h, &o, &got, TRUE) != 0;
    }
    return GetOverlappedResult(f->h, &o, &got, FALSE) != 0;
}

void mg_xfile_give(mg_xfile *f, u64 at)
{
    OVERLAPPED o;
    memset(&o, 0, sizeof(o));
    o.Offset = (DWORD)at;
    o.OffsetHigh = (DWORD)(at >> 32);
    UnlockFileEx(f->h, 0, 1, 0, &o);
}

void *mg_xfile_map(mg_xfile *f, size_t size)
{
    HANDLE m = CreateFileMappingFromApp(f->h, NULL, PAGE_READWRITE, (ULONG64)size, NULL);
    void *v;
    if (!m) return NULL;
    v = MapViewOfFileFromApp(m, FILE_MAP_READ | FILE_MAP_WRITE, 0, size);
    CloseHandle(m);
    return v;
}

void mg_xfile_unmap(void *at, size_t size)
{
    (void)size;
    if (at) UnmapViewOfFile(at);
}

u32 mg_process_self_id(void) { return (u32)GetCurrentProcessId(); }

bool mg_file_locked_elsewhere(mg_file *f, u64 offset, u64 length)
{
    int err = 0;
    if (!mg_file_lock(f, offset, length, true, &err)) return err == MG_E_BUSY;
    mg_file_unlock(f, offset, length);
    return false;
}

static bool stat_handle(HANDLE h, mg_stat *st)
{
    FILE_BASIC_INFO bi;
    FILE_STANDARD_INFO si;
    FILETIME ft;
    memset(st, 0, sizeof(*st));
    if (!GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof(si))) {
        /*
         * The older call, for a handle that will not answer the newer one:
         * it is the one a phone was seen to answer for a file of the user's
         * music, handed over by Windows' broker.
         */
        BY_HANDLE_FILE_INFORMATION all;
        if (!GetFileInformationByHandle(h, &all)) return false;
        st->is_dir = (all.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        st->read_only = !st->is_dir && (all.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
        st->size = ((u64)all.nFileSizeHigh << 32) | all.nFileSizeLow;
        st->mtime_ns = (i64)filetime_to_unix_ns(all.ftLastWriteTime);
        st->atime_ns = (i64)filetime_to_unix_ns(all.ftLastAccessTime);
        st->ctime_ns = (i64)filetime_to_unix_ns(all.ftCreationTime);
        return true;
    }
    st->is_dir = si.Directory != 0;
    st->size = (u64)si.EndOfFile.QuadPart;
    if (GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof(bi))) {
        ft.dwLowDateTime = bi.LastWriteTime.LowPart; ft.dwHighDateTime = (DWORD)bi.LastWriteTime.HighPart;
        st->mtime_ns = (i64)filetime_to_unix_ns(ft);
        ft.dwLowDateTime = bi.LastAccessTime.LowPart; ft.dwHighDateTime = (DWORD)bi.LastAccessTime.HighPart;
        st->atime_ns = (i64)filetime_to_unix_ns(ft);
        ft.dwLowDateTime = bi.ChangeTime.LowPart; ft.dwHighDateTime = (DWORD)bi.ChangeTime.HighPart;
        st->ctime_ns = (i64)filetime_to_unix_ns(ft);
        st->read_only = !st->is_dir && (bi.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    }
    return true;
}

bool mg_file_stat(mg_file *f, mg_stat *st) { return stat_handle(f->h, st); }

/*
 * chmod's write bits as Windows' read-only attribute: what an app makes read-only stays so across its starts, and Windows
 * itself refuses to open it for writing. (Removing and replacing such a file clear the attribute first: mg_path_remove,
 * mg_path_rename.) A foreign file, one of the phone's own folders, keeps whatever its owner gives it.
 */
bool mg_path_set_writable(const char *path, bool writable, int *err)
{
    wchar_t *w;
    DWORD a, want;
    BOOL ok = TRUE;
    if (mg_path_is_foreign(path)) return true;
    w = wide_path(path);
    a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) {
        SET_ERR();
        free(w);
        return false;
    }
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        want = writable ? (a & ~(DWORD)FILE_ATTRIBUTE_READONLY) : (a | FILE_ATTRIBUTE_READONLY);
        if (want != a) {
            /* (No attribute left is FILE_ATTRIBUTE_NORMAL, which SetFileAttributes wants alone.) */
            ok = SetFileAttributesW(w, want ? want : FILE_ATTRIBUTE_NORMAL);
            if (!ok) SET_ERR();
        }
    }
    free(w);
    return ok != 0;
}

/* A time in nanoseconds since 1970 as a FILETIME (100 ns since 1601). */
static FILETIME unix_ns_to_filetime(i64 ns)
{
    FILETIME ft;
    i64 t = ns / 100 + 116444736000000000ll;
    if (t < 0) t = 0;
    ft.dwLowDateTime = (DWORD)(u64)t;
    ft.dwHighDateTime = (DWORD)((u64)t >> 32);
    return ft;
}

bool mg_path_set_times(const char *path, i64 atime_ns, i64 mtime_ns, int *err)
{
    FILETIME a, m;
    HANDLE h;
    BOOL ok;
    if (mg_path_is_foreign(path)) {
        /* (A handle to write the file through, which the owner's write access includes writing its times with.) */
        h = foreign_handle(path, MG_O_WRITE, MG_FOREIGN_FILE, err);
        if (!h) {
            if (err && *err == MG_E_ISDIR) {
                *err = 0;
                return true;
            }
            return false;
        }
    } else {
        /* (CreateFile2, as every open here: an app container has no CreateFileW. A folder opens with backup semantics.) */
        CREATEFILE2_EXTENDED_PARAMETERS params;
        wchar_t *w = wide_path(path);
        memset(&params, 0, sizeof(params));
        params.dwSize = sizeof(params);
        params.dwFileFlags = FILE_FLAG_BACKUP_SEMANTICS;
        h = CreateFile2(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &params);
        free(w);
        if (h == INVALID_HANDLE_VALUE) {
            SET_ERR();
            return false;
        }
    }
    a = unix_ns_to_filetime(atime_ns);
    m = unix_ns_to_filetime(mtime_ns);
    ok = SetFileTime(h, NULL, atime_ns == MG_TIME_KEEP ? NULL : &a, mtime_ns == MG_TIME_KEEP ? NULL : &m);
    if (!ok) SET_ERR();
    CloseHandle(h);
    return ok != 0;
}

bool mg_path_stat(const char *path, mg_stat *st, int *err)
{
    wchar_t *w;
    WIN32_FILE_ATTRIBUTE_DATA a;
    BOOL ok;
    if (mg_path_is_foreign(path)) {
#ifdef MG_WP81
        bool result;
        if (mg_wp81_gallery_query(path, st, NULL, NULL, NULL, err, &result)) return result;
#endif
        HANDLE h = foreign_handle(path, MG_O_READ, MG_FOREIGN_ANY, err);
        if (!h) return false;
        ok = stat_handle(h, st);
        if (!ok) SET_ERR();
        CloseHandle(h);
        return ok != 0;
    }
    w = wide_path(path);
    ok = GetFileAttributesExW(w, GetFileExInfoStandard, &a);
    if (!ok) SET_ERR();
    free(w);
    if (!ok) return false;
    memset(st, 0, sizeof(*st));
    st->is_dir = (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    st->read_only = !st->is_dir && (a.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    st->size = ((u64)a.nFileSizeHigh << 32) | a.nFileSizeLow;
    st->mtime_ns = (i64)filetime_to_unix_ns(a.ftLastWriteTime);
    st->atime_ns = (i64)filetime_to_unix_ns(a.ftLastAccessTime);
    st->ctime_ns = (i64)filetime_to_unix_ns(a.ftCreationTime);
    return true;
}

bool mg_path_mkdir(const char *path, int *err)
{
    wchar_t *w;
    BOOL ok;
    if (mg_path_is_foreign(path)) return mg_foreign_mkdir(path, err);
    w = wide_path(path);
    ok = CreateDirectoryW(w, NULL);
    if (!ok) SET_ERR();
    free(w);
    return ok != 0;
}

/*
 * POSIX's unlink takes a name away at once, whoever has the file open. Windows's DeleteFile leaves a file someone has open
 * where it was until the last handle and view of it go (on a phone's Windows 10 Mobile: a PC's Windows 10 of 2019 and later
 * deletes as POSIX does), and meanwhile the name can be neither opened nor moved (error 5), nor made again, and its folder
 * can be neither removed nor renamed. TikTok Lite deletes each update of its resources' archive (res.zip, res.zst) as it
 * reads it, then renames the update's folder into place: refused every time on a phone (0.1.0.671 to 680), and its updates
 * never took. A file someone has open is moved first into a folder of Megler's on the same disk (mg_path_add_trash: the
 * app's data, the shared storage), and deleted there: it goes with its last handle. A file nobody has open, or one that
 * cannot be moved there (another disk), is deleted where it is, as before.
 *
 * The folders are named as a file a rename put aside is (is_aside below), so that no listing shows them.
 */
#define TRASH_NAME L".megler-replaced-deleted"
#define TRASH_MAX 4
static wchar_t *g_trash[TRASH_MAX];
static volatile LONG g_ntrash;

void mg_path_add_trash(const char *dir)
{
    WIN32_FIND_DATAW found;
    wchar_t *base, *trash, *pattern;
    size_t n;
    HANDLE h;
    LONG i, k;
    if (!dir || !dir[0]) return;
    base = wide_path(dir);
    n = wcslen(base);
    trash = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + sizeof(TRASH_NAME) / sizeof(wchar_t) + 2));
    memcpy(trash, base, sizeof(wchar_t) * n);
    trash[n] = L'\\';
    memcpy(trash + n + 1, TRASH_NAME, sizeof(TRASH_NAME));
    free(base);
    k = g_ntrash;
    for (i = 0; i < k; i++)
        if (!_wcsicmp(g_trash[i], trash)) {
            free(trash);
            return;
        }
    if (k >= TRASH_MAX) {
        free(trash);
        return;
    }
    /* What an earlier run left there, that its last handle had not let go of yet. */
    n = wcslen(trash);
    pattern = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + 3));
    memcpy(pattern, trash, sizeof(wchar_t) * n);
    memcpy(pattern + n, L"\\*", sizeof(wchar_t) * 3);
    h = FindFirstFileExW(pattern, FindExInfoBasic, &found, FindExSearchNameMatch, NULL, 0);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wchar_t *full;
            size_t m = wcslen(found.cFileName);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            full = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + m + 2));
            memcpy(full, trash, sizeof(wchar_t) * n);
            full[n] = L'\\';
            memcpy(full + n + 1, found.cFileName, sizeof(wchar_t) * (m + 1));
            if (!DeleteFileW(full) && SetFileAttributesW(full, FILE_ATTRIBUTE_NORMAL)) DeleteFileW(full);
            free(full);
        } while (FindNextFileW(h, &found));
        FindClose(h);
    }
    free(pattern);
    g_trash[k] = trash;
    InterlockedExchange(&g_ntrash, k + 1);
}

/* The file `w` moved into a trash folder and deleted there, when someone has it open; false (nothing done) otherwise. */
static bool remove_open(const wchar_t *w)
{
    static volatile LONG counter;
    CREATEFILE2_EXTENDED_PARAMETERS params;
    HANDLE h;
    LONG i, k = g_ntrash;
    if (!k) return false;
    memset(&params, 0, sizeof(params));
    params.dwSize = sizeof(params);
    params.dwFileFlags = FILE_FLAG_OPEN_REPARSE_POINT;
    /* Nobody else has it if it opens with no sharing at all: then it is deleted where it is, and goes at once. */
    h = CreateFile2(w, DELETE, 0, OPEN_EXISTING, &params);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return false;
    }
    if (GetLastError() != ERROR_SHARING_VIOLATION) return false;
    for (i = 0; i < k; i++) {
        size_t n = wcslen(g_trash[i]);
        wchar_t *t = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + 40));
        memcpy(t, g_trash[i], sizeof(wchar_t) * n);
        swprintf(t + n, 40, L"\\%08lx-%08lx-%08lx", (unsigned long)GetCurrentProcessId(),
                 (unsigned long)InterlockedIncrement(&counter), (unsigned long)GetTickCount());
        CreateDirectoryW(g_trash[i], NULL);       /* (there already, mostly: that fails, and does no harm) */
        if (MoveFileExW(w, t, 0)) {
            /* (A read-only one is deleted all the same, as unlink deletes it; one that will not go is the next start's.) */
            if (!DeleteFileW(t) && !(SetFileAttributesW(t, FILE_ATTRIBUTE_NORMAL) && DeleteFileW(t)))
                SetFileAttributesW(t, FILE_ATTRIBUTE_HIDDEN);
            free(t);
            return true;
        }
        free(t);
    }
    return false;
}

bool mg_path_remove(const char *path, int *err)
{
    wchar_t *w;
    BOOL ok;
    if (mg_path_is_foreign(path)) return mg_foreign_remove(path, false, err);
    w = wide_path(path);
    if (remove_open(w)) {
        free(w);
        return true;
    }
    ok = DeleteFileW(w);
    if (!ok) {
        DWORD e = GetLastError();
        if (e == ERROR_ACCESS_DENIED) {
            /* A read-only file: POSIX unlink does not care about the file's own mode. */
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (GetFileAttributesExW(w, GetFileExInfoStandard, &a) && (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                if (err) *err = MG_E_ISDIR;
                free(w);
                return false;
            }
            if (SetFileAttributesW(w, FILE_ATTRIBUTE_NORMAL)) ok = DeleteFileW(w);
            if (!ok) e = GetLastError();
        }
        if (!ok && err) *err = err_of(e);
    }
    free(w);
    return ok != 0;
}

bool mg_path_rmdir(const char *path, int *err)
{
    wchar_t *w;
    BOOL ok;
    if (mg_path_is_foreign(path)) return mg_foreign_remove(path, true, err);
    w = wide_path(path);
    ok = RemoveDirectoryW(w);
    if (!ok) SET_ERR();
    free(w);
    return ok != 0;
}

/*
 * A file that a rename has put aside (replace_in_use) keeps a name that begins so until the last handle and view of it are
 * gone; listings leave such names out.
 */
static const wchar_t ASIDE_PREFIX[] = L".megler-replaced-";

static bool is_aside(const wchar_t *name)
{
    return !wcsncmp(name, ASIDE_PREFIX, sizeof(ASIDE_PREFIX) / sizeof(wchar_t) - 1);
}

/*
 * POSIX rename replaces a file that is open or mapped, and those who have it keep the old one. Windows refuses to replace a
 * file anyone has open, even when every open shared deletion, as every open here does: Google's GmsCore writes its Chimera
 * config so, over the live one it has mapped, and without the new config none of its modules was loaded on the phone. So the
 * file in the way is renamed aside, which an open shared for deletion allows, the move is made, and the file aside is deleted:
 * it goes when its last handle and view do. One that cannot be deleted yet is hidden, and deleted by a later listing of its
 * folder. Whatever fails, the file in the way is put back.
 */
static BOOL replace_in_use(const wchar_t *a, const wchar_t *b)
{
    static volatile LONG counter;
    WIN32_FILE_ATTRIBUTE_DATA from, in_way;
    const wchar_t *slash = wcsrchr(b, L'\\');
    size_t dir = slash ? (size_t)(slash - b) + 1 : 0;
    wchar_t *aside;
    DWORD why;
    BOOL ok;
    if (!GetFileAttributesExW(a, GetFileExInfoStandard, &from) || !GetFileAttributesExW(b, GetFileExInfoStandard, &in_way)
        || (in_way.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return FALSE;
    aside = (wchar_t *)mg_alloc(sizeof(wchar_t) * (dir + 64));
    memcpy(aside, b, sizeof(wchar_t) * dir);
    swprintf(aside + dir, 64, L"%ls%08lx-%08lx-%08lx", ASIDE_PREFIX, (unsigned long)GetCurrentProcessId(),
             (unsigned long)InterlockedIncrement(&counter), (unsigned long)GetTickCount());
    if (!MoveFileExW(b, aside, 0)) {
        free(aside);
        return FALSE;
    }
    ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
    if (!ok) {
        why = GetLastError();
        MoveFileExW(aside, b, 0);
        SetLastError(why);
    } else if (!DeleteFileW(aside)) {
        SetFileAttributesW(aside, in_way.dwFileAttributes | FILE_ATTRIBUTE_HIDDEN);
    }
    free(aside);
    return ok;
}

/*
 * POSIX's rename through the handle of the file moved (Windows 10's FileRenameInfoEx with FILE_RENAME_FLAG_POSIX_SEMANTICS):
 * it replaces a file others have open, as Linux's does. The structure is FILE_RENAME_INFO with its Flags, written out here
 * for SDKs before Windows 10's.
 */
typedef struct mg_rename_info {
    DWORD flags;
    HANDLE root;
    DWORD length;
    WCHAR name[1];
} mg_rename_info;

static BOOL posix_rename(const wchar_t *a, const wchar_t *b)
{
    enum { RENAME_INFO_EX = 22, REPLACE_IF_EXISTS = 1, POSIX_SEMANTICS = 2, IGNORE_READONLY = 0x40 };
    CREATEFILE2_EXTENDED_PARAMETERS params;
    size_t n = wcslen(b);
    mg_rename_info *info;
    HANDLE h;
    BOOL ok;
    DWORD why;
    memset(&params, 0, sizeof(params));
    params.dwSize = sizeof(params);
    params.dwFileFlags = FILE_FLAG_BACKUP_SEMANTICS;
    h = CreateFile2(a, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &params);
    if (h == INVALID_HANDLE_VALUE) return FALSE;
    info = (mg_rename_info *)mg_alloc(sizeof(*info) + sizeof(WCHAR) * n);
    memset(info, 0, sizeof(*info));
    info->flags = REPLACE_IF_EXISTS | POSIX_SEMANTICS | IGNORE_READONLY;
    info->length = (DWORD)(sizeof(WCHAR) * n);
    memcpy(info->name, b, sizeof(WCHAR) * (n + 1));
    ok = SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)RENAME_INFO_EX, info, (DWORD)(sizeof(*info) + sizeof(WCHAR) * n));
    why = GetLastError();
    free(info);
    CloseHandle(h);
    SetLastError(why);
    return ok;
}

/*
 * Linux renames a folder whatever is open in it; Windows refuses one with a file in it open or mapped, whatever the opens
 * shared (error 5). Google Play services stages each module so: its APK written into a folder of its own and opened there
 * (the app's AssetManager keeps it), then the folder renamed to the module's name, or put aside to be removed; each such
 * rename was refused, and no module was staged, so an app's ads, measurement and Cast framework went without theirs
 * (package 576). An open file can be moved, as every open here shares deletion: the folder is moved an entry at a time, a
 * folder of the new name made, each entry moved into it (a folder in it whole, or so in its turn), and the old folder
 * removed. Whatever fails, what was moved is put back.
 */
static wchar_t *path_join(const wchar_t *dir, const wchar_t *name)
{
    size_t a = wcslen(dir), b = wcslen(name);
    wchar_t *w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (a + b + 2));
    memcpy(w, dir, sizeof(wchar_t) * a);
    w[a] = L'\\';
    memcpy(w + a + 1, name, sizeof(wchar_t) * (b + 1));
    return w;
}

static BOOL move_entries(const wchar_t *a, const wchar_t *b, int depth);

/* One entry moved where nothing is; a folder an entry at a time when it cannot be moved whole. */
static BOOL move_entry(const wchar_t *from, const wchar_t *to, int depth)
{
    DWORD why, attributes;
    if (MoveFileExW(from, to, 0)) return TRUE;
    why = GetLastError();
    attributes = GetFileAttributesW(from);
    if (why == ERROR_ACCESS_DENIED && attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) &&
        !(attributes & FILE_ATTRIBUTE_REPARSE_POINT) && move_entries(from, to, depth + 1))
        return TRUE;
    SetLastError(why);
    return FALSE;
}

/*
 * What stopped a folder's move an entry at a time, in the log (the first 30): the rename's own line says only the error.
 * TikTok Lite's "<id>--updating" folders were refused so on a Lumia 650 (0.1.0.671 to 679), the folder in the way not
 * there, and nothing said which of their entries could not be moved.
 */
static void move_entries_failed(const char *what, const wchar_t *path, DWORD error)
{
    static volatile LONG said;
    char *p;
    if (InterlockedIncrement(&said) > 30) return;
    p = utf8_of(path);
    mg_warn("io: a folder moved an entry at a time: %s %s (Windows error %lu); all that was moved is put back", what, p,
            (unsigned long)error);
    free(p);
}

/* The folder `a`'s entries moved into `b`, made for them, and `a` removed; or, whatever fails, all as it was. */
static BOOL move_entries(const wchar_t *a, const wchar_t *b, int depth)
{
    WIN32_FIND_DATAW found;
    wchar_t *pattern, **names = NULL;
    int count = 0, cap = 0, moved = 0, i;
    HANDLE h;
    BOOL ok = TRUE;
    DWORD why = 0;
    if (depth > 32) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    pattern = path_join(a, L"*");
    h = FindFirstFileExW(pattern, FindExInfoBasic, &found, FindExSearchNameMatch, NULL, 0);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) {
        why = GetLastError();
        move_entries_failed("the entries could not be listed of", a, why);
        SetLastError(why);
        return FALSE;
    }
    do {
        if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 16;
            names = (wchar_t **)mg_realloc(names, sizeof(*names) * (size_t)cap);
        }
        names[count] = (wchar_t *)mg_alloc(sizeof(wchar_t) * (wcslen(found.cFileName) + 1));
        memcpy(names[count++], found.cFileName, sizeof(wchar_t) * (wcslen(found.cFileName) + 1));
    } while (FindNextFileW(h, &found));
    FindClose(h);
    if (!CreateDirectoryW(b, NULL)) {
        ok = FALSE;
        why = GetLastError();
        move_entries_failed("the folder of the new name could not be made:", b, why);
    } else {
        for (; moved < count; moved++) {
            wchar_t *from = path_join(a, names[moved]), *to = path_join(b, names[moved]);
            ok = move_entry(from, to, depth);
            if (!ok) {
                why = GetLastError();
                move_entries_failed("could not move", from, why);
            }
            free(from);
            free(to);
            if (!ok) break;
        }
        if (ok && !RemoveDirectoryW(a)) {
            ok = FALSE;
            why = GetLastError();
            move_entries_failed("the folder emptied could not be removed:", a, why);
        }
        if (!ok) {
            for (i = moved - 1; i >= 0; i--) {
                wchar_t *from = path_join(b, names[i]), *to = path_join(a, names[i]);
                move_entry(from, to, depth);
                free(from);
                free(to);
            }
            RemoveDirectoryW(b);
        }
    }
    for (i = 0; i < count; i++) free(names[i]);
    free(names);
    if (!ok) SetLastError(why);
    return ok;
}

/*
 * The folder `a` renamed to `b` an entry at a time (above). A folder in the way is replaced when it is empty, as POSIX's
 * rename replaces one (ENOTEMPTY when it is not; ENOTDIR for a file there). FALSE, with error 5, for what is not a folder.
 */
static BOOL move_dir_in_use(const wchar_t *a, const wchar_t *b)
{
    DWORD from = GetFileAttributesW(a), in_way = GetFileAttributesW(b), why;
    if (from == INVALID_FILE_ATTRIBUTES || !(from & FILE_ATTRIBUTE_DIRECTORY) || (from & FILE_ATTRIBUTE_REPARSE_POINT)) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (in_way == INVALID_FILE_ATTRIBUTES) return move_entries(a, b, 0);
    if (!(in_way & FILE_ATTRIBUTE_DIRECTORY)) {
        SetLastError(ERROR_DIRECTORY);
        return FALSE;
    }
    if (!RemoveDirectoryW(b)) return FALSE;
    if (MoveFileExW(a, b, 0) || move_entries(a, b, 0)) return TRUE;
    why = GetLastError();
    CreateDirectoryW(b, NULL);
    SetLastError(why);
    return FALSE;
}

bool mg_path_rename(const char *from, const char *to, int *err)
{
    static volatile LONG said;
    wchar_t *a, *b;
    BOOL ok;
    DWORD e = 0, posix_e = 0, aside_e = 0, entries_e = 0;
    int tries;
    if (mg_path_is_foreign(from) || mg_path_is_foreign(to)) return mg_foreign_rename(from, to, err);
    a = wide_path(from);
    b = wide_path(to);
    /*
     * A file another opened without sharing deletion (a scanner, a moment's reader) is in the way only for a moment: tried
     * again five times, 20 ms apart. Gosuslugi's DataStore ended the app when its rename of a new settings file over the old
     * one failed, after the PIN was set (package 558); what Windows said is in the log now when one does.
     */
    for (tries = 0; tries < 6; tries++) {
        if (tries) Sleep(20);
        ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
        if (ok) break;
        e = GetLastError();
        if (e == ERROR_ACCESS_DENIED && tries == 0) {
            /* A read-only file in the way (chmod's, mg_path_set_writable), which POSIX's rename replaces all the same. */
            DWORD in_way = GetFileAttributesW(b);
            if (in_way != INVALID_FILE_ATTRIBUTES && !(in_way & FILE_ATTRIBUTE_DIRECTORY) && (in_way & FILE_ATTRIBUTE_READONLY) &&
                SetFileAttributesW(b, (in_way & ~(DWORD)FILE_ATTRIBUTE_READONLY) ? (in_way & ~(DWORD)FILE_ATTRIBUTE_READONLY) : FILE_ATTRIBUTE_NORMAL)) {
                ok = MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING);
                if (ok) break;
                e = GetLastError();
            }
        }
        if (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION && e != ERROR_USER_MAPPED_FILE && e != ERROR_LOCK_VIOLATION) {
            /* (A folder over an empty one, which POSIX's rename replaces, where Windows says one is there.) */
            if (e == ERROR_ALREADY_EXISTS || e == ERROR_FILE_EXISTS) {
                ok = move_dir_in_use(a, b);
                if (!ok && GetLastError() != ERROR_ACCESS_DENIED) e = GetLastError();
            }
            break;
        }
        ok = posix_rename(a, b);
        if (ok) break;
        posix_e = GetLastError();
        ok = replace_in_use(a, b);
        if (ok) break;
        aside_e = GetLastError();
        ok = move_dir_in_use(a, b);
        if (ok) break;
        entries_e = GetLastError();
        /* (A folder in the way with something in it, or a file where a folder is moved, stays so: said at once.) */
        if (GetLastError() == ERROR_DIR_NOT_EMPTY || GetLastError() == ERROR_DIRECTORY) {
            e = GetLastError();
            break;
        }
    }
    if (!ok) {
        SetLastError(e);
        /*
         * With what each way round it said: POSIX's rename (not before Windows 10 1709: a phone's 15063 has none) and the file
         * in the way moved aside first (replace_in_use). TikTok Lite's renames of its stores' "<id>--updating" over "<id>"
         * failed so on a Lumia 650, 28 in two minutes (0.1.0.671 to 676), where Windows 11 replaces even a file mapped.
         */
        if ((e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE || e == ERROR_LOCK_VIOLATION) &&
            InterlockedIncrement(&said) <= 30)
            mg_warn("io: %s could not be renamed to %s (Windows error %lu, after %d tries; POSIX's rename error %lu, the file in the way "
                    "moved aside error %lu, a folder moved an entry at a time error %lu)", from, to, (unsigned long)e, tries,
                    (unsigned long)posix_e, (unsigned long)aside_e, (unsigned long)entries_e);
        SET_ERR();
    }
    free(a);
    free(b);
    return ok != 0;
}

/*
 * A directory read through a handle to it, which is all there is of a
 * foreign one: no pattern, no path. The entries come a bufferful at a time,
 * as FileIdBothDirectoryInfo has them. A file system that does not know that
 * class of its files' ids -- refused at the first call for what is asked (a
 * memory card's driver, through the broker's handle of a folder the user
 * picked on the card) -- is read with FileFullDirectoryInfo, which every one
 * answers; said once.
 */
static bool list_handle(HANDLE h, mg_dir_cb cb, mg_dir_stat_cb stat_cb, void *user, int *err)
{
    enum { LIST_BYTES = 16384 };
    static volatile LONG said;
    /* (Not on the stack: the caller may be a thread of the app's, with a stack of the app's choosing.) */
    u8 *buffer = (u8 *)mg_alloc(LIST_BYTES);
    bool first = true, ok = true, full = false;
    for (;;) {
        const u8 *e = buffer;
        FILE_INFO_BY_HANDLE_CLASS what = full ? (first ? FileFullDirectoryRestartInfo : FileFullDirectoryInfo)
                                              : (first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo);
        if (!GetFileInformationByHandleEx(h, what, buffer, LIST_BYTES)) {
            DWORD why = GetLastError();
            if (first && !full &&
                (why == ERROR_INVALID_PARAMETER || why == ERROR_NOT_SUPPORTED || why == ERROR_INVALID_FUNCTION || why == ERROR_INVALID_LEVEL)) {
                full = true;
                if (InterlockedIncrement(&said) == 1)
                    mg_info("io: a folder's file system refused FileIdBothDirectoryInfo (Windows error %lu): its entries are read with "
                            "FileFullDirectoryInfo, as every such folder's (a memory card's may be so); said once", (unsigned long)why);
                continue;
            }
            /* The end; or, at the first call, a directory with nothing at all in it (a volume's root has not even "."). */
            if (why != ERROR_NO_MORE_FILES && !(first && why == ERROR_FILE_NOT_FOUND)) {
                if (err) *err = err_of(why);
                ok = false;
            }
            break;
        }
        first = false;
        for (;;) {
            /* The two classes' entries alike up to their names, which come after more in FileIdBothDirectoryInfo's. */
            const FILE_ID_BOTH_DIR_INFO *both = (const FILE_ID_BOTH_DIR_INFO *)e;
            const FILE_FULL_DIR_INFO *plain = (const FILE_FULL_DIR_INFO *)e;
            const WCHAR *file = full ? plain->FileName : both->FileName;
            DWORD attributes = full ? plain->FileAttributes : both->FileAttributes, next = full ? plain->NextEntryOffset : both->NextEntryOffset;
            size_t n = (full ? plain->FileNameLength : both->FileNameLength) / sizeof(wchar_t);
            if (!(n == 1 && file[0] == L'.') && !(n == 2 && file[0] == L'.' && file[1] == L'.')) {
                int bytes = WideCharToMultiByte(CP_UTF8, 0, file, (int)n, NULL, 0, NULL, NULL);
                char *name = (char *)mg_alloc((size_t)(bytes > 0 ? bytes : 0) + 1);
                if (bytes > 0) WideCharToMultiByte(CP_UTF8, 0, file, (int)n, name, bytes, NULL, NULL);
                mg_name_from_host(name);
                if (name[0] && stat_cb) {
                    /* (What the entry says of itself: the two classes alike up to the name's length, times and size among it.) */
                    mg_stat st;
                    FILETIME ft;
                    memset(&st, 0, sizeof(st));
                    st.is_dir = (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    st.read_only = !st.is_dir && (attributes & FILE_ATTRIBUTE_READONLY) != 0;
                    st.size = st.is_dir ? 0 : (u64)plain->EndOfFile.QuadPart;
                    ft.dwLowDateTime = plain->LastWriteTime.LowPart; ft.dwHighDateTime = (DWORD)plain->LastWriteTime.HighPart;
                    st.mtime_ns = (i64)filetime_to_unix_ns(ft);
                    ft.dwLowDateTime = plain->LastAccessTime.LowPart; ft.dwHighDateTime = (DWORD)plain->LastAccessTime.HighPart;
                    st.atime_ns = (i64)filetime_to_unix_ns(ft);
                    ft.dwLowDateTime = plain->ChangeTime.LowPart; ft.dwHighDateTime = (DWORD)plain->ChangeTime.HighPart;
                    st.ctime_ns = (i64)filetime_to_unix_ns(ft);
                    st.id = full ? 0 : (u64)both->FileId.QuadPart;
                    if (!(n >= 17 && is_aside(file))) stat_cb(name, &st, user);
                } else if (name[0]) {
                    cb(name, (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0, user);
                }
                free(name);
            }
            if (!next) break;
            e += next;
        }
    }
    free(buffer);
    return ok;
}

bool mg_path_list(const char *path, mg_dir_cb cb, void *user, int *err)
{
    wchar_t *w, *dir;
    size_t len;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (mg_path_is_foreign(path)) {
#ifdef MG_WP81
        bool result;
        if (mg_wp81_gallery_query(path, NULL, cb, NULL, user, err, &result)) return result;
#endif
        bool ok;
        h = foreign_handle(path, MG_O_READ, MG_FOREIGN_DIR, err);
        if (!h) return false;
        ok = list_handle(h, cb, NULL, user, err);
        CloseHandle(h);
        return ok;
    }
    /* The pattern's '*' after the mapping, which would make it a name's. */
    dir = wide_path(path);
    len = wcslen(dir);
    w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (len + 3));
    memcpy(w, dir, sizeof(wchar_t) * len);
    if (len && dir[len - 1] != L'\\') w[len++] = L'\\';
    w[len++] = L'*';
    w[len] = 0;
    free(dir);
    h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(w);
        if (e == ERROR_FILE_NOT_FOUND) {
            /* An existing but empty directory answers this way on some volumes. */
            mg_stat st;
            if (mg_path_stat(path, &st, NULL) && st.is_dir) return true;
        }
        if (err) *err = err_of(e);
        return false;
    }
    do {
        char *name;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (is_aside(fd.cFileName)) {
            /* A file a rename put aside: deleted once nothing has it any more (a delete still pending leaves it listed). */
            size_t n = len - 1, k = wcslen(fd.cFileName);
            wchar_t *full = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + k + 1));
            memcpy(full, w, sizeof(wchar_t) * n);
            memcpy(full + n, fd.cFileName, sizeof(wchar_t) * (k + 1));
            DeleteFileW(full);
            free(full);
            continue;
        }
        name = utf8_of(fd.cFileName);
        mg_name_from_host(name);
        cb(name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, user);
        free(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    free(w);
    return true;
}

bool mg_path_list_stat(const char *path, mg_dir_stat_cb cb, void *user, int *err)
{
    wchar_t *w, *dir;
    size_t len;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (mg_path_is_foreign(path)) {
#ifdef MG_WP81
        bool result;
        if (mg_wp81_gallery_query(path, NULL, NULL, cb, user, err, &result)) return result;
#endif
        bool ok;
        BY_HANDLE_FILE_INFORMATION self;
        h = foreign_handle(path, MG_O_READ, MG_FOREIGN_DIR, err);
        if (!h) return false;
        /* The folder itself: its volume and its index on it, which two handles to it from two paths share. */
        if (GetFileInformationByHandle(h, &self)) {
            mg_stat st;
            memset(&st, 0, sizeof(st));
            st.is_dir = true;
            st.mtime_ns = (i64)filetime_to_unix_ns(self.ftLastWriteTime);
            st.atime_ns = (i64)filetime_to_unix_ns(self.ftLastAccessTime);
            st.ctime_ns = (i64)filetime_to_unix_ns(self.ftCreationTime);
            st.id = (((u64)self.nFileIndexHigh << 32) | self.nFileIndexLow) ^ ((u64)self.dwVolumeSerialNumber << 32);
            if (!st.id) st.id = 1;
            cb(".", &st, user);
        }
        ok = list_handle(h, NULL, cb, user, err);
        CloseHandle(h);
        return ok;
    }
    dir = wide_path(path);
    len = wcslen(dir);
    w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (len + 3));
    memcpy(w, dir, sizeof(wchar_t) * len);
    if (len && dir[len - 1] != L'\\') w[len++] = L'\\';
    w[len++] = L'*';
    w[len] = 0;
    free(dir);
    h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        free(w);
        if (e == ERROR_FILE_NOT_FOUND) {
            mg_stat st;
            if (mg_path_stat(path, &st, NULL) && st.is_dir) return true;
        }
        if (err) *err = err_of(e);
        return false;
    }
    do {
        mg_stat st;
        char *name;
        if (!wcscmp(fd.cFileName, L"..")) continue;
        if (is_aside(fd.cFileName)) {
            /* A file a rename put aside, deleted once nothing has it, as mg_path_list deletes it: the C library's opendir lists
               the app's folders so (bionic/mg_libc_io.c, for the sizes that tell a named pipe), and nothing else would. */
            size_t n = len - 1, k = wcslen(fd.cFileName);
            wchar_t *full = (wchar_t *)mg_alloc(sizeof(wchar_t) * (n + k + 1));
            memcpy(full, w, sizeof(wchar_t) * n);
            memcpy(full + n, fd.cFileName, sizeof(wchar_t) * (k + 1));
            DeleteFileW(full);
            free(full);
            continue;
        }
        /* (The folder itself, ".", with no id: a folder of the app's own data is reached by one path.) */
        memset(&st, 0, sizeof(st));
        st.is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        st.read_only = !st.is_dir && (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
        st.size = st.is_dir ? 0 : ((u64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        st.mtime_ns = (i64)filetime_to_unix_ns(fd.ftLastWriteTime);
        st.atime_ns = (i64)filetime_to_unix_ns(fd.ftLastAccessTime);
        st.ctime_ns = (i64)filetime_to_unix_ns(fd.ftCreationTime);
        name = utf8_of(fd.cFileName);
        mg_name_from_host(name);
        cb(name, &st, user);
        free(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    free(w);
    return true;
}

bool mg_map_open(mg_map *m, const char *path)
{
    HANDLE file, mapping;
    LARGE_INTEGER size;
    void *view;
    FILE_STANDARD_INFO si;
    memset(m, 0, sizeof(*m));
    if (mg_path_is_foreign(path)) {
        file = foreign_handle(path, MG_O_READ, MG_FOREIGN_FILE, NULL);
        if (!file) return false;
    } else {
        wchar_t *w = wide_path(path);
        file = CreateFile2(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, NULL);
        free(w);
        if (file == INVALID_HANDLE_VALUE) return false;
    }
    if (!GetFileInformationByHandleEx(file, FileStandardInfo, &si, sizeof(si)) || si.EndOfFile.QuadPart <= 0) {
        CloseHandle(file);
        return false;
    }
    size = si.EndOfFile;
#if MG_UWP
    mapping = CreateFileMappingFromApp(file, NULL, PAGE_READONLY, 0, NULL);
#else
    mapping = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
#endif
    if (!mapping) {
        CloseHandle(file);
        return false;
    }
#if MG_UWP
    view = MapViewOfFileFromApp(mapping, FILE_MAP_READ, 0, 0);
#else
    view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
#endif
    if (!view) {
        CloseHandle(mapping);
        CloseHandle(file);
        return false;
    }
    m->data = (const u8 *)view;
    m->size = (u64)size.QuadPart;
    m->h1 = file;
    m->h2 = mapping;
    return true;
}

bool mg_path_space(const char *path, u64 *total, u64 *available)
{
    wchar_t *w;
    ULARGE_INTEGER mine, all, unused;
    BOOL ok;
    if (mg_path_is_foreign(path)) return false;
    w = wide_path(path);
    ok = GetDiskFreeSpaceExW(w, &mine, &all, &unused);
    free(w);
    if (!ok) return false;
    *total = all.QuadPart;
    *available = mine.QuadPart;
    return true;
}

void mg_map_close(mg_map *m)
{
    if (m->data) UnmapViewOfFile(m->data);
    if (m->h2) CloseHandle((HANDLE)m->h2);
    if (m->h1) CloseHandle((HANDLE)m->h1);
    memset(m, 0, sizeof(*m));
}

/* ---------------------------------------------------------------- sockets
 *
 * Every socket is non-blocking and has an event Winsock sets on each of its
 * network events (WSAEventSelect), which a wait of the thread pool watches.
 * When it fires the events are taken (WSAEnumNetworkEvents, which resets the
 * event), what they say that select() cannot is kept -- how a connection
 * attempt ended, that the other side closed -- and whoever mg_sock_set_notify
 * named is told. What holds at a given moment is select()'s answer with no
 * wait. WSAPoll is not used: on the Windows these phones have (before 10
 * 2004) it never reports a connection attempt that failed.
 *
 * Winsock's events are edges, and some are armed again only by a call that
 * fails: room to send (FD_WRITE) is announced only after a send that found
 * none. So a send that took part of what it was given is asked again with
 * the rest, until it has taken all of it or found no room (mg_sock_send).
 */
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef TCP_KEEPIDLE
#define TCP_KEEPIDLE 3
#endif
#ifndef TCP_KEEPCNT
#define TCP_KEEPCNT 16
#endif
#ifndef TCP_KEEPINTVL
#define TCP_KEEPINTVL 17
#endif

/*
 * Windows 10 Mobile's network can drop a connection's opening segment to a loopback port nobody listens on (mg_sock_connect
 * bounds the attempt there): every phone's, the 32-bit ARM ones and the ARM64 builds (15254 on the Lumia 950 and 950 XL).
 * An ARM64 Megler asks ntdll which Windows it is on, once: on a PC's it does nothing of the kind, as before.
 */
#if MG_UWP && (defined(_M_ARM) || defined(_M_ARM64))
#define MG_LOOPBACK_BOUND 1
#else
#define MG_LOOPBACK_BOUND 0
#endif

#if MG_LOOPBACK_BOUND
#ifndef DEVICEFAMILYINFOENUM_MOBILE
#define DEVICEFAMILYINFOENUM_MOBILE 0x00000004
#endif
static bool loopback_bounded(void)
{
#if defined(_M_ARM)
    return true;
#else
    static volatile LONG known; /* 0 not asked yet, 1 no, 2 yes */
    LONG k = known;
    if (!k) {
        typedef VOID(WINAPI * device_family_fn)(ULONGLONG *, DWORD *, DWORD *);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        device_family_fn fn = ntdll ? (device_family_fn)(void *)GetProcAddress(ntdll, "RtlGetDeviceFamilyInfoEnum") : NULL;
        ULONGLONG version = 0;
        DWORD family = 0, form = 0;
        if (fn) fn(&version, &family, &form);
        k = family == DEVICEFAMILYINFOENUM_MOBILE ? 2 : 1;
        InterlockedExchange(&known, k);
    }
    return k == 2;
#endif
}
#endif

struct mg_sock {
    SOCKET s;
    WSAEVENT ev;
    PTP_WAIT wait;
    int family, type;
    volatile LONG closing;
    volatile LONG connecting;          /* an attempt is under way: what select() then puts among the exceptions is its failure */
    volatile LONG connect_error;       /* how the last one ended, as FD_CONNECT said, until asked for (a WSA error) */
    volatile LONG failed;              /* an attempt failed: the socket is closed as far as anyone polling it can tell */
    volatile LONG error_pending;       /* ... and its error has not been asked for yet */
    volatile LONG peer_closed;         /* FD_CLOSE: the other side sends no more */
    volatile LONG reset;               /* ... because the connection was reset or aborted */
#if MG_LOOPBACK_BOUND
    volatile LONG loopback_connect;    /* 1: shortened TCP_MAXRT, 2: restored after this attempt */
    DWORD saved_maxrt;
#endif
    int reuseaddr, reuseport;          /* as the app set them; a datagram socket's given to Windows as SO_REUSEADDR (mg_sock_set) */
    int exclusive;                     /* a datagram socket bound to hold its port alone (SO_EXCLUSIVEADDRUSE, mg_sock_bind) */
    struct mg_ping *ping;              /* a ping socket's own (ping_open): no Windows socket then */
};

static void (*volatile g_sock_notify)(void);
void mg_sock_set_notify(void (*changed)(void)) { g_sock_notify = changed; }

static bool wsa_start(void)
{
    static volatile LONG state;        /* 0 not yet, 1 started, -1 refused */
    if (!state) {
        WSADATA d;
        int e = WSAStartup(MAKEWORD(2, 2), &d);
        if (e) mg_err("host: Winsock did not start (error %d): there are no sockets", e);
        InterlockedExchange(&state, e ? -1 : 1);
    }
    return state == 1;
}

static int net_err(int e)
{
    switch (e) {
    case 0: return MG_NE_OK;
    case WSAEWOULDBLOCK: return MG_NE_AGAIN;
    case WSAEINPROGRESS: return MG_NE_INPROGRESS;
    case WSAEALREADY: return MG_NE_ALREADY;
    case WSAEISCONN: return MG_NE_ISCONN;
    case WSAENOTCONN: return MG_NE_NOTCONN;
    case WSAECONNREFUSED: return MG_NE_CONNREFUSED;
    case WSAECONNRESET: return MG_NE_CONNRESET;
    case WSAECONNABORTED: return MG_NE_CONNABORTED;
    case WSAETIMEDOUT: return MG_NE_TIMEDOUT;
    case WSAENETUNREACH: return MG_NE_NETUNREACH;
    case WSAEHOSTUNREACH: case WSAEHOSTDOWN: return MG_NE_HOSTUNREACH;
    case WSAENETDOWN: return MG_NE_NETDOWN;
    case WSAENETRESET: return MG_NE_NETRESET;
    case WSAEADDRINUSE: return MG_NE_ADDRINUSE;
    case WSAEADDRNOTAVAIL: return MG_NE_ADDRNOTAVAIL;
    case WSAEAFNOSUPPORT: case WSAEPFNOSUPPORT: return MG_NE_AFNOSUPPORT;
    case WSAEPROTONOSUPPORT: case WSAEPROTOTYPE: return MG_NE_PROTONOSUPPORT;
    case WSAESOCKTNOSUPPORT: return MG_NE_SOCKTNOSUPPORT;
    case WSAEOPNOTSUPP: return MG_NE_OPNOTSUPP;
    case WSAENOPROTOOPT: return MG_NE_NOPROTOOPT;
    case WSAEINVAL: return MG_NE_INVAL;
    case WSAEACCES: return MG_NE_ACCES;
    case WSAEMSGSIZE: return MG_NE_MSGSIZE;
    case WSAENOBUFS: case WSA_NOT_ENOUGH_MEMORY: return MG_NE_NOBUFS;
    case WSAEMFILE: return MG_NE_MFILE;
    case WSAESHUTDOWN: return MG_NE_SHUTDOWN;
    case WSAEDESTADDRREQ: return MG_NE_DESTADDRREQ;
    case WSAEFAULT: return MG_NE_FAULT;
    default: return MG_NE_IO;
    }
}

static int addr_to_native(const mg_sockaddr *a, SOCKADDR_STORAGE *ss)
{
    memset(ss, 0, sizeof(*ss));
    if (a->family == MG_AF_INET) {
        SOCKADDR_IN *in = (SOCKADDR_IN *)ss;
        in->sin_family = AF_INET;
        in->sin_port = htons(a->port);
        memcpy(&in->sin_addr, a->addr, 4);
        return (int)sizeof(*in);
    }
    if (a->family == MG_AF_INET6) {
        SOCKADDR_IN6 *in6 = (SOCKADDR_IN6 *)ss;
        in6->sin6_family = AF_INET6;
        in6->sin6_port = htons(a->port);
        in6->sin6_flowinfo = a->flowinfo;
        memcpy(&in6->sin6_addr, a->addr, 16);
        in6->sin6_scope_id = a->scope_id;
        return (int)sizeof(*in6);
    }
    return 0;
}

static void addr_from_native(const struct sockaddr *sa, int len, mg_sockaddr *a)
{
    memset(a, 0, sizeof(*a));
    if (!sa) return;
    if (sa->sa_family == AF_INET && len >= (int)sizeof(SOCKADDR_IN)) {
        const SOCKADDR_IN *in = (const SOCKADDR_IN *)sa;
        a->family = MG_AF_INET;
        a->port = ntohs(in->sin_port);
        memcpy(a->addr, &in->sin_addr, 4);
    } else if (sa->sa_family == AF_INET6 && len >= (int)sizeof(SOCKADDR_IN6)) {
        const SOCKADDR_IN6 *in6 = (const SOCKADDR_IN6 *)sa;
        a->family = MG_AF_INET6;
        a->port = ntohs(in6->sin6_port);
        a->flowinfo = in6->sin6_flowinfo;
        memcpy(a->addr, &in6->sin6_addr, 16);
        a->scope_id = in6->sin6_scope_id;
    }
}

#if MG_LOOPBACK_BOUND
static int loopback_connect_finished(mg_sock *k, int error)
{
    LONG state = InterlockedCompareExchange(&k->loopback_connect, 2, 1);
    if (state == 1) {
        static volatile LONG said;
        if (setsockopt(k->s, IPPROTO_TCP, TCP_MAXRT, (const char *)&k->saved_maxrt, sizeof(k->saved_maxrt)) != 0 &&
            !InterlockedExchange(&said, 1))
            mg_log(MG_LOG_WARN, "network: could not restore the TCP retransmission timeout after loopback connect");
    }
    if (state && error == WSAETIMEDOUT) return WSAECONNREFUSED;
    return error;
}
#endif

/* The thread pool's wait fired: the socket's network events, taken and kept as far as select() cannot say them later, and the news passed on. */
static VOID CALLBACK sock_event(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WAIT wait, TP_WAIT_RESULT result)
{
    mg_sock *k = (mg_sock *)context;
    void (*notify)(void) = g_sock_notify;
    WSANETWORKEVENTS ne;
    (void)instance;
    (void)result;
    if (k->closing) return;
    memset(&ne, 0, sizeof(ne));
    if (WSAEnumNetworkEvents(k->s, k->ev, &ne) == 0) {
        if (ne.lNetworkEvents & FD_CONNECT) {
            int e = ne.iErrorCode[FD_CONNECT_BIT];
#if MG_LOOPBACK_BOUND
            e = loopback_connect_finished(k, e);
#endif
            if (e) {
                InterlockedExchange(&k->connect_error, e);
                InterlockedExchange(&k->error_pending, 1);
                InterlockedExchange(&k->failed, 1);
            }
            InterlockedExchange(&k->connecting, 0);
        }
        if (ne.lNetworkEvents & FD_CLOSE) {
            if (ne.iErrorCode[FD_CLOSE_BIT]) InterlockedExchange(&k->reset, 1);
            InterlockedExchange(&k->peer_closed, 1);
        }
    } else {
        WSAResetEvent(k->ev);
    }
    if (notify) notify();
    if (!k->closing) SetThreadpoolWait(wait, k->ev, NULL);
}

static mg_sock *sock_wrap(SOCKET s, int family, int type, int *err)
{
    mg_sock *k = (mg_sock *)mg_alloc(sizeof(*k));
    k->s = s;
    k->family = family;
    k->type = type;
    k->ev = WSACreateEvent();
    k->wait = k->ev != WSA_INVALID_EVENT ? CreateThreadpoolWait(sock_event, k, NULL) : NULL;
    /* (An accepted socket comes with the listening one's events, and its event: this gives it its own.) */
    if (!k->wait || WSAEventSelect(s, k->ev, FD_READ | FD_WRITE | FD_OOB | FD_ACCEPT | FD_CONNECT | FD_CLOSE) != 0) {
        int e = WSAGetLastError();
        *err = e ? net_err(e) : MG_NE_NOBUFS;
        if (k->wait) CloseThreadpoolWait(k->wait);
        if (k->ev != WSA_INVALID_EVENT) WSACloseEvent(k->ev);
        closesocket(s);
        free(k);
        return NULL;
    }
    SetThreadpoolWait(k->wait, k->ev, NULL);
    return k;
}

/*
 * Ping sockets: Linux's socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP) (and AF_INET6 with IPPROTO_ICMPV6), through which a
 * program without privileges sends ICMP echo requests and reads the replies. Android's InetAddress.isReachable tries one
 * first (libcore's Inet6AddressImpl.icmpEcho), then a TCP connection to port 7, which nothing answers; urent asks
 * isReachable of its hosts every few seconds and says "no internet connection" when none answers. Windows has no such
 * socket (ICMP takes a raw one, for administrators), but it sends echoes for an app: IcmpSendEcho2 and Icmp6SendEcho2.
 *
 * So the socket is made here: a request written to it (type 8, or 128 for ICMPv6, then the code, checksum, identifier,
 * sequence and data) becomes an echo sent by Windows on a thread of the pool, a second at most; its reply is kept, and
 * reading the socket gives it as Linux does, the ICMP header and the data with no IP header, the identifier the socket's
 * own (Linux puts its "port" there, which getsockname says) and the sequence the request's. No reply in time: nothing to
 * read, as on Linux. One echo at a time: a request written while one is under way is taken and not sent.
 *
 * A desktop app container gets no echo at all: IcmpCreateFile and Icmp6CreateFile fail there with ERROR_ACCESS_DENIED
 * whatever the package's capabilities. They open no device but register with the NSI service for the echo's replies,
 * which turns an app container away, and the echo itself goes to \\.\Nsi, which refuses any process of Low integrity, as
 * every app container is (Windows 11 26300, 2026-11-05: a probe in app containers with none, each and all of
 * internetClient, internetClientServer and privateNetworkClientServer; outside one the same program pings). Windows 10
 * Mobile's app container is let through. The socket is refused then with EACCES, Linux's answer to a program that may not
 * have one, and isReachable goes on to its TCP connection; the reason is said once.
 */
#define PING_DATA 2048

typedef struct mg_ping {
    HANDLE icmp;                       /* IcmpCreateFile's or Icmp6CreateFile's */
    PTP_WORK work;                     /* the echo under way, on the pool */
    u16 ident;                         /* the identifier Linux gives the socket: its port */
    volatile LONG busy;                /* an echo is under way */
    volatile LONG ready;               /* its reply is in `reply`, not read yet */
    mg_sockaddr to;                    /* where the echo goes */
    mg_sockaddr peer;                  /* connect's; family 0: none */
    u8 request[8 + PING_DATA];
    u32 request_len;
    u8 reply[8 + PING_DATA];
    u32 reply_len;
} mg_ping;

static u16 internet_checksum(const u8 *p, u32 n)
{
    u32 sum = 0, i;
    for (i = 0; i + 1 < n; i += 2) sum += (u32)p[i] << 8 | p[i + 1];
    if (n & 1) sum += (u32)p[n - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (u16)~sum;
}

static VOID CALLBACK ping_work(PTP_CALLBACK_INSTANCE instance, PVOID context, PTP_WORK work)
{
    mg_sock *k = (mg_sock *)context;
    mg_ping *p = k->ping;
    /* Room for a reply structure, the data echoed and an ICMP error's 8 bytes, as the functions ask. */
    u8 replies[sizeof(ICMPV6_ECHO_REPLY) + sizeof(ICMP_ECHO_REPLY) + PING_DATA + 64];
    const u8 *data = p->request + 8;
    WORD size = (WORD)(p->request_len - 8);
    DWORD n;
    bool ok = false;
    (void)instance;
    (void)work;
    if (k->family == MG_AF_INET) {
        IPAddr to;
        memcpy(&to, p->to.addr, 4);
        n = IcmpSendEcho2(p->icmp, NULL, NULL, NULL, to, (LPVOID)data, size, NULL, replies, sizeof(replies), 1000);
        ok = n > 0 && ((const ICMP_ECHO_REPLY *)replies)->Status == IP_SUCCESS;
    } else {
        SOCKADDR_IN6 from, to;
        memset(&from, 0, sizeof(from));
        memset(&to, 0, sizeof(to));
        from.sin6_family = to.sin6_family = AF_INET6;
        memcpy(&to.sin6_addr, p->to.addr, 16);
        to.sin6_scope_id = p->to.scope_id;
        n = Icmp6SendEcho2(p->icmp, NULL, NULL, NULL, &from, &to, (LPVOID)data, size, NULL, replies, sizeof(replies), 1000);
        ok = n > 0 && ((const ICMPV6_ECHO_REPLY *)replies)->Status == IP_SUCCESS;
    }
    if (ok && !k->closing) {
        u16 sum;
        p->reply[0] = k->family == MG_AF_INET ? 0 : 129;   /* an echo reply */
        p->reply[1] = 0;
        p->reply[2] = p->reply[3] = 0;
        p->reply[4] = (u8)(p->ident >> 8);
        p->reply[5] = (u8)p->ident;
        p->reply[6] = p->request[6];
        p->reply[7] = p->request[7];
        memcpy(p->reply + 8, data, size);
        p->reply_len = 8u + size;
        /* (ICMPv6's checksum takes the IP addresses in; nobody reading a ping socket checks it.) */
        if (k->family == MG_AF_INET) {
            sum = internet_checksum(p->reply, p->reply_len);
            p->reply[2] = (u8)(sum >> 8);
            p->reply[3] = (u8)sum;
        }
        InterlockedExchange(&p->ready, 1);
    }
    InterlockedExchange(&p->busy, 0);
    if (ok && g_sock_notify) g_sock_notify();
}

static mg_sock *ping_open(int family, int type, int *err)
{
    static volatile LONG next, said;
    mg_sock *k = (mg_sock *)mg_alloc(sizeof(*k));
    mg_ping *p = (mg_ping *)mg_alloc(sizeof(*p));
    LONG id;
    DWORD error;
    k->s = INVALID_SOCKET;
    k->ev = WSA_INVALID_EVENT;
    k->family = family;
    k->type = type;
    k->ping = p;
    p->icmp = family == MG_AF_INET ? IcmpCreateFile() : Icmp6CreateFile();
    error = GetLastError();
    p->work = p->icmp != INVALID_HANDLE_VALUE ? CreateThreadpoolWork(ping_work, k, NULL) : NULL;
    if (p->icmp == INVALID_HANDLE_VALUE || !p->work) {
        if (p->icmp == INVALID_HANDLE_VALUE && !InterlockedExchange(&said, 1))
            mg_warn("host: no ping socket: %s failed with error %lu%s", family == MG_AF_INET ? "IcmpCreateFile" : "Icmp6CreateFile",
                    (unsigned long)error, error == ERROR_ACCESS_DENIED ? " (Windows gives an app container no ICMP echo)" : "");
        *err = p->icmp != INVALID_HANDLE_VALUE ? MG_NE_NOBUFS : error == ERROR_ACCESS_DENIED ? MG_NE_ACCES : MG_NE_PROTONOSUPPORT;
        if (p->icmp != INVALID_HANDLE_VALUE) IcmpCloseHandle(p->icmp);
        free(p);
        free(k);
        return NULL;
    }
    if (!next) InterlockedCompareExchange(&next, (LONG)((GetCurrentProcessId() * 2654435761u ^ GetTickCount()) & 0xFFFF), 0);
    do id = InterlockedIncrement(&next) & 0xFFFF;
    while (!id);
    p->ident = (u16)id;
    return k;
}

static void ping_close(mg_sock *k)
{
    mg_ping *p = k->ping;
    InterlockedExchange(&k->closing, 1);
    WaitForThreadpoolWorkCallbacks(p->work, FALSE);
    CloseThreadpoolWork(p->work);
    IcmpCloseHandle(p->icmp);
    free(p);
    free(k);
}

static i32 ping_send(mg_sock *k, const void *buf, u32 n, const mg_sockaddr *to, int *err)
{
    mg_ping *p = k->ping;
    const u8 *b = (const u8 *)buf;
    const mg_sockaddr *dest = to ? to : p->peer.family ? &p->peer : NULL;
    if (!dest) {
        *err = MG_NE_DESTADDRREQ;
        return -1;
    }
    if (dest->family != k->family) {
        *err = MG_NE_AFNOSUPPORT;
        return -1;
    }
    /* Linux takes echo requests only, a whole header at least. */
    if (n < 8 || b[0] != (k->family == MG_AF_INET ? 8 : 128) || b[1] != 0) {
        *err = MG_NE_INVAL;
        return -1;
    }
    if (n > 8 + PING_DATA) {
        *err = MG_NE_MSGSIZE;
        return -1;
    }
    if (InterlockedCompareExchange(&p->busy, 1, 0) != 0) return (i32)n;
    p->to = *dest;
    memcpy(p->request, b, n);
    p->request_len = n;
    InterlockedExchange(&p->ready, 0);
    SubmitThreadpoolWork(p->work);
    return (i32)n;
}

static i32 ping_recv(mg_sock *k, void *buf, u32 n, int flags, mg_sockaddr *from, int *said, int *err)
{
    mg_ping *p = k->ping;
    u32 len;
    if (!p->ready) {
        *err = MG_NE_AGAIN;
        return -1;
    }
    len = p->reply_len < n ? p->reply_len : n;
    memcpy(buf, p->reply, len);
    if (said && len < p->reply_len) *said = MG_MSG_TRUNCATED;
    if (from) {
        *from = p->to;
        from->port = 0;
    }
    if (!(flags & MG_MSG_PEEK)) InterlockedExchange(&p->ready, 0);
    return (i32)len;
}

static bool ping_name(mg_sock *k, bool peer, mg_sockaddr *a, int *err)
{
    mg_ping *p = k->ping;
    if (peer) {
        if (!p->peer.family) {
            *err = MG_NE_NOTCONN;
            return false;
        }
        *a = p->peer;
        return true;
    }
    memset(a, 0, sizeof(*a));
    a->family = k->family;
    a->port = p->ident;
    return true;
}

mg_sock *mg_sock_open(int family, int type, int protocol, int *err)
{
    int af = family == MG_AF_INET ? AF_INET : family == MG_AF_INET6 ? AF_INET6 : 0;
    int st = type == MG_SOCK_STREAM ? SOCK_STREAM : type == MG_SOCK_DGRAM ? SOCK_DGRAM : type == MG_SOCK_RAW ? SOCK_RAW : 0;
    SOCKET s;
    if (!wsa_start()) {
        *err = MG_NE_NETDOWN;
        return NULL;
    }
    if (!af || !st) {
        *err = !af ? MG_NE_AFNOSUPPORT : MG_NE_SOCKTNOSUPPORT;
        return NULL;
    }
    if (st == SOCK_DGRAM && ((af == AF_INET && protocol == IPPROTO_ICMP) || (af == AF_INET6 && protocol == IPPROTO_ICMPV6))) return ping_open(family, type, err);
    s = WSASocketW(af, st, protocol, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) {
        *err = net_err(WSAGetLastError());
        return NULL;
    }
    if (af == AF_INET6) {
        /* Linux's default, and Android counts on it: libcore makes every socket an IPv6 one and reaches IPv4 addresses through it. */
        DWORD off = 0;
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof(off));
    }
    if (st == SOCK_DGRAM) {
        /* Windows would answer a later receive with WSAECONNRESET when something sent was refused by its destination (ICMP port unreachable); Linux says nothing of it on a socket with no peer. */
        BOOL no = FALSE;
        DWORD got = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &no, sizeof(no), NULL, 0, &got, NULL, NULL);
    }
    return sock_wrap(s, family, type, err);
}

void mg_sock_close(mg_sock *k)
{
    u_long blocking = 0;
    if (!k) return;
    if (k->ping) {
        ping_close(k);
        return;
    }
    InterlockedExchange(&k->closing, 1);
    /* Twice: a callback still running when the wait was first taken away may have set it again before it saw `closing`. */
    SetThreadpoolWait(k->wait, NULL, NULL);
    WaitForThreadpoolWaitCallbacks(k->wait, TRUE);
    SetThreadpoolWait(k->wait, NULL, NULL);
    WaitForThreadpoolWaitCallbacks(k->wait, TRUE);
    CloseThreadpoolWait(k->wait);
    /* Blocking again for the close itself: with a linger time set, a non-blocking socket refuses to be closed (WSAEWOULDBLOCK) and stays open. */
    WSAEventSelect(k->s, NULL, 0);
    ioctlsocket(k->s, FIONBIO, &blocking);
    closesocket(k->s);
    WSACloseEvent(k->ev);
    free(k);
}

bool mg_sock_bind(mg_sock *k, const mg_sockaddr *a, int *err)
{
    SOCKADDR_STORAGE ss;
    int len;
    if (k->ping) {
        /* (A port asked for is the identifier, as on Linux.) */
        if (a->port) k->ping->ident = a->port;
        return true;
    }
    len = addr_to_native(a, &ss);
    if (!len) {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
    /*
     * A datagram socket that asked for no sharing (neither SO_REUSEADDR nor SO_REUSEPORT) holds its port alone, as on Linux,
     * where a later socket shares a port only if every socket on it asked to. Windows lets a later one of the same user
     * that asks for SO_REUSEADDR share any port that was not bound with SO_EXCLUSIVEADDRUSE (and take its datagrams).
     */
    if (k->type == MG_SOCK_DGRAM && !k->reuseaddr && !k->reuseport && a->port && !k->exclusive) {
        DWORD one = 1;
        if (setsockopt(k->s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof(one)) == 0) k->exclusive = 1;
    }
    if (bind(k->s, (const struct sockaddr *)&ss, len) != 0) {
        int e = WSAGetLastError();
        if (k->exclusive) {
            /* (not bound: free to ask for sharing again before the next bind) */
            DWORD zero = 0;
            if (setsockopt(k->s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&zero, sizeof(zero)) == 0) k->exclusive = 0;
        }
        /*
         * WSAEACCES: the port is held by a socket that keeps it to itself (SO_EXCLUSIVEADDRUSE -- Windows' services bind
         * theirs so, as the Connected Devices Platform's 5040 and 5050), or by another user's while this one asked to share
         * it, or it lies in a range Windows keeps for itself. Linux says EADDRINUSE for each of them -- the port is taken --,
         * never EACCES, which an app reads as "Permission denied" and does not retry (Nearby Sharing's receive, issue #90).
         */
        if (e == WSAEACCES) {
            mg_info("network: binding %s port %u: Windows refused it (WSAEACCES: another program holds the port for itself, or "
                    "Windows keeps it): the app is told EADDRINUSE, as Linux says a port that is taken",
                    k->type == MG_SOCK_DGRAM ? "UDP" : "TCP", (unsigned)a->port);
            *err = MG_NE_ADDRINUSE;
        } else {
            *err = net_err(e);
        }
        return false;
    }
    return true;
}

bool mg_sock_listen(mg_sock *k, int backlog, int *err)
{
    if (k->ping) {
        *err = MG_NE_OPNOTSUPP;
        return false;
    }
    if (backlog < 1) backlog = 1;
    if (listen(k->s, backlog) != 0) {
        int e = WSAGetLastError();
        if (e == WSAEINVAL) {
            /* Not bound: Linux binds it to a port of its choosing first, Windows refuses. */
            mg_sockaddr any;
            memset(&any, 0, sizeof(any));
            any.family = k->family;
            if (mg_sock_bind(k, &any, err) && listen(k->s, backlog) == 0) return true;
            e = WSAGetLastError();
        }
        *err = net_err(e);
        return false;
    }
    return true;
}

mg_sock *mg_sock_accept(mg_sock *k, mg_sockaddr *peer, int *err)
{
    if (k->ping) {
        *err = MG_NE_OPNOTSUPP;
        return NULL;
    }
    SOCKADDR_STORAGE ss;
    int len = (int)sizeof(ss);
    SOCKET n = accept(k->s, (struct sockaddr *)&ss, &len);
    if (n == INVALID_SOCKET) {
        *err = net_err(WSAGetLastError());
        return NULL;
    }
    if (peer) addr_from_native((const struct sockaddr *)&ss, len, peer);
    return sock_wrap(n, k->family, k->type, err);
}

static bool is_loopback(const mg_sockaddr *a)
{
    static const u8 one[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };
    if (a->family == MG_AF_INET) return a->addr[0] == 127;
    return a->family == MG_AF_INET6 && (!memcmp(a->addr, one, 16) || (!memcmp(a->addr, mapped, 12) && a->addr[12] == 127));
}

bool mg_sock_connect(mg_sock *k, const mg_sockaddr *a, int *err)
{
    SOCKADDR_STORAGE ss;
    int len, e;
    if (k->ping) {
        if (a->family && a->family != k->family) {
            *err = MG_NE_AFNOSUPPORT;
            return false;
        }
        k->ping->peer = *a;
        return true;
    }
    if (!a->family) {
        /* No peer any more: Windows takes an address of zeros for that. */
        memset(&ss, 0, sizeof(ss));
        ss.ss_family = (ADDRESS_FAMILY)(k->family == MG_AF_INET6 ? AF_INET6 : AF_INET);
        len = k->family == MG_AF_INET6 ? (int)sizeof(SOCKADDR_IN6) : (int)sizeof(SOCKADDR_IN);
    } else if (!(len = addr_to_native(a, &ss))) {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
#if MG_LOOPBACK_BOUND
    InterlockedExchange(&k->loopback_connect, 0);
#endif
    if (k->type == MG_SOCK_STREAM && a->family && is_loopback(a)) {
        /*
         * Windows answers a connection to a port of this machine that nobody
         * listens on only after sending its opening segment twice more, a
         * second or so later; Linux says ECONNREFUSED at once. With no
         * retransmission of that segment the refusal comes at once here too.
         * Only for this machine's own addresses: on a real network a lost
         * opening segment has to be sent again.
         */
        TCP_INITIAL_RTO_PARAMETERS p;
        DWORD got = 0;
        p.Rtt = TCP_INITIAL_RTO_UNSPECIFIED_RTT;
        p.MaxSynRetransmissions = TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS;
        WSAIoctl(k->s, SIO_TCP_INITIAL_RTO, &p, sizeof(p), NULL, 0, &got, NULL, NULL);
#if MG_LOOPBACK_BOUND
        /*
         * On Windows 10 Mobile a closed loopback port can silently drop the
         * SYN. Bound the attempt at the socket, even if the guest waits in
         * poll. Restore the TCP setting when the attempt completes.
         */
        if (loopback_bounded()) {
            /* (mg_log, not the core's mg_note_once: on an ARM64 Windows this layer is Megler.exe's, the core an ELF apart.) */
            static volatile LONG said;
            DWORD timeout = 2;
            int size = sizeof(k->saved_maxrt);
            if (getsockopt(k->s, IPPROTO_TCP, TCP_MAXRT, (char *)&k->saved_maxrt, &size) == 0 &&
                setsockopt(k->s, IPPROTO_TCP, TCP_MAXRT, (const char *)&timeout, sizeof(timeout)) == 0)
                InterlockedExchange(&k->loopback_connect, 1);
            else if (!InterlockedExchange(&said, 1))
                mg_log(MG_LOG_WARN, "network: could not shorten the loopback TCP connect timeout");
        }
#endif
    }
    if (k->type == MG_SOCK_DGRAM) {
        /*
         * A datagram socket with a peer of its own hears of that peer's refusal (an ICMP port or host unreachable), as
         * Linux's does: its next receive or send fails, with ECONNREFUSED (mg_net.c). Without a peer it hears nothing of it,
         * as on Linux (mg_sock_open turns that off). A QUIC client connects its socket and, told so, goes over to TCP at
         * once; not told, it waited out its handshake's time (Facebook's start, behind a network that refuses UDP).
         */
        BOOL tell = a->family != 0;
        DWORD got = 0;
        WSAIoctl(k->s, SIO_UDP_CONNRESET, &tell, sizeof(tell), NULL, 0, &got, NULL, NULL);
    }
    InterlockedExchange(&k->connect_error, 0);
    InterlockedExchange(&k->connecting, 1);
    if (connect(k->s, (const struct sockaddr *)&ss, len) == 0) {
#if MG_LOOPBACK_BOUND
        loopback_connect_finished(k, 0);
#endif
        InterlockedExchange(&k->connecting, 0);
        return true;
    }
    e = WSAGetLastError();
    if (e == WSAEWOULDBLOCK) {
        *err = MG_NE_INPROGRESS;
        return false;
    }
#if MG_LOOPBACK_BOUND
    e = loopback_connect_finished(k, e);
#endif
    InterlockedExchange(&k->connecting, 0);
    *err = net_err(e);
    return false;
}

static int native_flags(int flags)
{
    return ((flags & MG_MSG_PEEK) ? MSG_PEEK : 0) | ((flags & MG_MSG_OOB) ? MSG_OOB : 0) | ((flags & MG_MSG_DONTROUTE) ? MSG_DONTROUTE : 0);
}

i32 mg_sock_send(mg_sock *k, const void *buf, u32 n, int flags, const mg_sockaddr *to, int *err)
{
    SOCKADDR_STORAGE ss;
    int len = 0, f = native_flags(flags);
    u32 done = 0;
    BEFORE_SYSTEM_READ(buf, n);
    if (k->ping) return ping_send(k, buf, n, to, err);
    if (to && !(len = addr_to_native(to, &ss))) {
        *err = MG_NE_AFNOSUPPORT;
        return -1;
    }
    for (;;) {
        int chunk = n - done > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)(n - done), r;
        r = to ? sendto(k->s, (const char *)buf + done, chunk, f, (const struct sockaddr *)&ss, len) : send(k->s, (const char *)buf + done, chunk, f);
        if (r == SOCKET_ERROR) {
            int e = WSAGetLastError();
            if (done) return (i32)done;
            *err = net_err(e);
            return -1;
        }
        done += (u32)r;
        /* (A datagram is never sent twice.) */
        if (done >= n || k->type != MG_SOCK_STREAM || r == 0) return (i32)done;
    }
}

i32 mg_sock_recv(mg_sock *k, void *buf, u32 n, int flags, mg_sockaddr *from, int *said, int *err)
{
    SOCKADDR_STORAGE ss;
    int len = (int)sizeof(ss), r;
    if (said) *said = 0;
    if (k->ping) return ping_recv(k, buf, n, flags, from, said, err);
    if (from) memset(&ss, 0, sizeof(ss));
    BEFORE_SYSTEM_WRITE(buf, n);
    r = recvfrom(k->s, (char *)buf, n > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)n, native_flags(flags), from ? (struct sockaddr *)&ss : NULL, from ? &len : NULL);
    if (r == SOCKET_ERROR) {
        int e = WSAGetLastError();
        if (e != WSAEMSGSIZE) {
            *err = net_err(e);
            return -1;
        }
        /* A datagram larger than the buffer: Windows fills it and drops the rest, as Linux does, but calls that an error. */
        r = n > 0x7FFFFFFFu ? 0x7FFFFFFF : (int)n;
        if (said) *said = MG_MSG_TRUNCATED;
    }
    if (from) addr_from_native((const struct sockaddr *)&ss, len, from);
    return r;
}

bool mg_sock_shutdown(mg_sock *k, int how, int *err)
{
    if (k->ping) return true;
    if (shutdown(k->s, how == 0 ? SD_RECEIVE : how == 1 ? SD_SEND : SD_BOTH) != 0) {
        *err = net_err(WSAGetLastError());
        return false;
    }
    return true;
}

bool mg_sock_name(mg_sock *k, bool peer, mg_sockaddr *a, int *err)
{
    SOCKADDR_STORAGE ss;
    int len = (int)sizeof(ss), r;
    if (k->ping) return ping_name(k, peer, a, err);
    r = peer ? getpeername(k->s, (struct sockaddr *)&ss, &len) : getsockname(k->s, (struct sockaddr *)&ss, &len);
    if (r != 0) {
        int e = WSAGetLastError();
        if (!peer && e == WSAEINVAL) {
            /* Not bound yet: Linux says its family's wildcard address and port 0, Windows refuses. */
            memset(a, 0, sizeof(*a));
            a->family = k->family;
            return true;
        }
        *err = net_err(e);
        return false;
    }
    addr_from_native((const struct sockaddr *)&ss, len, a);
    return true;
}

int mg_sock_ready(mg_sock *k)
{
    fd_set r, w, x;
    struct timeval none = { 0, 0 };
    int out = 0;
    if (k->ping) return MG_SOCK_OUT | (k->ping->ready ? MG_SOCK_IN : 0);
    /* Winsock sets are counted arrays. With a single socket there
       is no membership search to do on either side of select(). */
    r.fd_count = w.fd_count = x.fd_count = 1;
    r.fd_array[0] = w.fd_array[0] = x.fd_array[0] = k->s;
    if (select(0, &r, &w, &x, &none) > 0) {
        if (r.fd_count) out |= MG_SOCK_IN;
        if (w.fd_count) out |= MG_SOCK_OUT;
        /* Among the exceptions while connecting: the attempt failed (otherwise it is urgent data, which nothing here waits for). */
        if (x.fd_count && k->connecting && !k->failed) {
            InterlockedExchange(&k->error_pending, 1);
            InterlockedExchange(&k->failed, 1);
            InterlockedExchange(&k->connecting, 0);
        }
    }
    /*
     * The end of a stream that select calls readable before the pool's wait has taken its FD_CLOSE (sock_event): readable,
     * nothing to read, and a peek reads 0 -- the peer's FIN is in. Linux says POLLIN and POLLRDHUP together then; this said
     * POLLIN alone until the wait ran (tools/build-desktop.sh x64 tests, test_shutdown, now and then). (WSAEventSelect made
     * the socket non-blocking: the peek never waits. A listening socket's peek fails, and says nothing.)
     */
    if ((out & MG_SOCK_IN) && k->type == MG_SOCK_STREAM && !k->peer_closed) {
        char c;
        if (recv(k->s, &c, 1, MSG_PEEK) == 0) InterlockedExchange(&k->peer_closed, 1);
    }
    /* As Linux has a socket whose attempt failed: closed both ways, the error there until asked for. */
    if (k->failed) out |= MG_SOCK_IN | MG_SOCK_OUT | MG_SOCK_HUP | (k->error_pending ? MG_SOCK_ERR : 0);
    if (k->peer_closed) out |= MG_SOCK_IN | MG_SOCK_RDHUP;
    if (k->reset) out |= MG_SOCK_ERR | MG_SOCK_HUP;
    return out;
}

int mg_sock_error(mg_sock *k)
{
    int e = 0, len = (int)sizeof(e);
    LONG kept;
    if (k->ping) return MG_NE_OK;
    /* Windows says a failed attempt's error every time it is asked; Linux once, and 0 after. */
    if (k->failed && !k->error_pending) return MG_NE_OK;
    kept = InterlockedExchange(&k->connect_error, 0);
    if (getsockopt(k->s, SOL_SOCKET, SO_ERROR, (char *)&e, &len) != 0) e = 0;
    if (!e) e = (int)kept;
#if MG_LOOPBACK_BOUND
    if (e) e = loopback_connect_finished(k, e);
#endif
    if (e) InterlockedExchange(&k->failed, 1);
    InterlockedExchange(&k->error_pending, 0);
    return net_err(e);
}

i32 mg_sock_pending(mg_sock *k)
{
    u_long n = 0;
    if (k->ping) return k->ping->ready ? (i32)k->ping->reply_len : 0;
    if (ioctlsocket(k->s, FIONREAD, &n) != 0) return 0;
    return n > 0x7FFFFFFFu ? 0x7FFFFFFF : (i32)n;
}

/* Windows says only whether urgent data is waiting, not whether the next byte is its mark: never, here. */
bool mg_sock_at_mark(mg_sock *k) { (void)k; return false; }

/* The level and name of an option as Windows has it; 0 for one it has none of. */
static int option_of(int option, int *level)
{
    *level = SOL_SOCKET;
    switch (option) {
    case MG_SO_KEEPALIVE: return SO_KEEPALIVE;
    case MG_SO_BROADCAST: return SO_BROADCAST;
    case MG_SO_OOBINLINE: return SO_OOBINLINE;
    case MG_SO_RCVBUF: return SO_RCVBUF;
    case MG_SO_SNDBUF: return SO_SNDBUF;
    case MG_SO_DONTROUTE: return SO_DONTROUTE;
    case MG_SO_LINGER: return SO_LINGER;
    }
    *level = IPPROTO_TCP;
    switch (option) {
    case MG_TCP_NODELAY: return TCP_NODELAY;
    case MG_TCP_KEEPIDLE: return TCP_KEEPIDLE;
    case MG_TCP_KEEPINTVL: return TCP_KEEPINTVL;
    case MG_TCP_KEEPCNT: return TCP_KEEPCNT;
    case MG_TCP_MAXSEG: return TCP_MAXSEG;
    }
    *level = IPPROTO_IP;
    switch (option) {
    case MG_IP_TOS: return IP_TOS;
    case MG_IP_TTL: return IP_TTL;
    case MG_IP_MULTICAST_TTL: return IP_MULTICAST_TTL;
    case MG_IP_MULTICAST_LOOP: return IP_MULTICAST_LOOP;
    case MG_IP_MULTICAST_IF: return IP_MULTICAST_IF;
    }
    *level = IPPROTO_IPV6;
    switch (option) {
    case MG_IPV6_V6ONLY: return IPV6_V6ONLY;
    case MG_IPV6_UNICAST_HOPS: return IPV6_UNICAST_HOPS;
    case MG_IPV6_MULTICAST_HOPS: return IPV6_MULTICAST_HOPS;
    case MG_IPV6_MULTICAST_LOOP: return IPV6_MULTICAST_LOOP;
    case MG_IPV6_MULTICAST_IF: return IPV6_MULTICAST_IF;
    case MG_IPV6_TCLASS: return IPV6_TCLASS;
    }
    return 0;
}

/* What setsockopt's refusal means: for the options of TCP's keep-alive, which Windows has only from 10 1709, that this one does not know them. */
static int option_err(int option, int e)
{
    if ((option == MG_TCP_KEEPIDLE || option == MG_TCP_KEEPINTVL || option == MG_TCP_KEEPCNT) && (e == WSAEINVAL || e == WSAENOPROTOOPT)) return MG_NE_NOPROTOOPT;
    return net_err(e);
}

bool mg_sock_set(mg_sock *k, int option, int value, int *err)
{
    int level, name;
    DWORD dw = (DWORD)value;
    struct linger lg;
    const char *p = (const char *)&dw;
    int len = (int)sizeof(dw);
    /* A ping socket's options (its time to live, its buffers) are Windows' own for each echo. */
    if (k->ping) return true;
    if (option == MG_SO_REUSEADDR || option == MG_SO_REUSEPORT) {
        /*
         * Linux's SO_REUSEADDR lets a server bind a port that connections of
         * its last run still hold in TIME_WAIT, which Windows allows without
         * being asked. Windows' own lets a second socket take a port another
         * one is listening on, which Linux's never does: for a stream it is
         * kept here and not passed on. For datagrams the two are one: sockets
         * that all ask for it share a port, as multicast receivers do. Google
         * Play services' mDNS discovery (Cast's) binds 5353, which another
         * socket on the phone holds, and failed with EADDRINUSE (YouTube, 576).
         *
         * Linux's SO_REUSEPORT is the same sharing for datagrams (each
         * datagram to one of them, a multicast one to all, as Windows does
         * with SO_REUSEADDR): passed on as SO_REUSEADDR, either of the two
         * asking for it. For a stream it lets several listening sockets of
         * one user take one port's connections, which Windows has no way to
         * do without letting any later socket take the port: kept, not passed
         * on, and a second bind of the port fails with EADDRINUSE. .NET asks
         * for it with every SO_REUSEADDR (Nearby Sharing, issue #90).
         */
        DWORD share;
        if (option == MG_SO_REUSEADDR) k->reuseaddr = value != 0;
        else k->reuseport = value != 0;
        if (k->type != MG_SOCK_DGRAM) {
            static volatile LONG said;
            if (option == MG_SO_REUSEPORT && value && !InterlockedExchange(&said, 1))
                mg_info("network: SO_REUSEPORT on a TCP socket is kept, not passed on: Windows has no listening port shared by several "
                        "sockets; a second bind of a port fails with EADDRINUSE");
            return true;
        }
        /* (A socket bound to hold its port alone stays so: Windows refuses both options at once.) */
        if (k->exclusive) return true;
        share = k->reuseaddr || k->reuseport;
        if (setsockopt(k->s, SOL_SOCKET, SO_REUSEADDR, (const char *)&share, (int)sizeof(share)) != 0) {
            *err = option_err(option, WSAGetLastError());
            return false;
        }
        return true;
    }
    if (!(name = option_of(option, &level))) {
        *err = MG_NE_NOPROTOOPT;
        return false;
    }
    if (option == MG_SO_LINGER) {
        lg.l_onoff = value >= 0;
        lg.l_linger = (u_short)(value < 0 ? 0 : value > 65535 ? 65535 : value);
        p = (const char *)&lg;
        len = (int)sizeof(lg);
    }
    if (setsockopt(k->s, level, name, p, len) != 0) {
        *err = option_err(option, WSAGetLastError());
        return false;
    }
    return true;
}

bool mg_sock_get(mg_sock *k, int option, int *value, int *err)
{
    int level, name, len;
    DWORD dw = 0;
    struct linger lg;
    if (k->ping) {
        *value = 0;
        return true;
    }
    if (option == MG_SO_REUSEADDR || option == MG_SO_REUSEPORT) {
        *value = option == MG_SO_REUSEADDR ? k->reuseaddr : k->reuseport;
        return true;
    }
    if (!(name = option_of(option, &level))) {
        *err = MG_NE_NOPROTOOPT;
        return false;
    }
    if (option == MG_SO_LINGER) {
        memset(&lg, 0, sizeof(lg));
        len = (int)sizeof(lg);
        if (getsockopt(k->s, level, name, (char *)&lg, &len) != 0) {
            *err = net_err(WSAGetLastError());
            return false;
        }
        *value = lg.l_onoff ? (int)lg.l_linger : -1;
        return true;
    }
    len = (int)sizeof(dw);
    if (getsockopt(k->s, level, name, (char *)&dw, &len) != 0) {
        *err = option_err(option, WSAGetLastError());
        return false;
    }
    /* (Some come back as a single byte.) */
    *value = len == 1 ? (int)(dw & 0xFF) : (int)dw;
    return true;
}

bool mg_sock_multicast(mg_sock *k, bool join, const mg_sockaddr *group, const mg_sockaddr *iface, u32 index, int *err)
{
    int r;
    if (k->ping) {
        *err = MG_NE_OPNOTSUPP;
        return false;
    }
    if (group->family == MG_AF_INET) {
        IP_MREQ m;
        memset(&m, 0, sizeof(m));
        memcpy(&m.imr_multiaddr, group->addr, 4);
        if (iface && iface->family == MG_AF_INET) memcpy(&m.imr_interface, iface->addr, 4);
        else if (index) m.imr_interface.s_addr = htonl(index);  /* Windows' way of naming an interface by its index here: 0.0.0.index */
        r = setsockopt(k->s, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, (const char *)&m, sizeof(m));
    } else if (group->family == MG_AF_INET6) {
        IPV6_MREQ m;
        memset(&m, 0, sizeof(m));
        memcpy(&m.ipv6mr_multiaddr, group->addr, 16);
        m.ipv6mr_interface = index;
        r = setsockopt(k->s, IPPROTO_IPV6, join ? IPV6_ADD_MEMBERSHIP : IPV6_DROP_MEMBERSHIP, (const char *)&m, sizeof(m));
    } else {
        *err = MG_NE_AFNOSUPPORT;
        return false;
    }
    if (r != 0) {
        *err = net_err(WSAGetLastError());
        return false;
    }
    return true;
}

/* ---------------------------------------------------- names and interfaces */

static wchar_t *wide_of(const char *s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w = (wchar_t *)mg_alloc(sizeof(wchar_t) * (size_t)(n > 0 ? n : 1));
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static int eai_of(int e)
{
    switch (e) {
    case WSAHOST_NOT_FOUND: return MG_EAI_NONAME;
    case WSATRY_AGAIN: return MG_EAI_AGAIN;
    case WSANO_RECOVERY: return MG_EAI_FAIL;
    case WSANO_DATA: return MG_EAI_NODATA;
    case WSAEAFNOSUPPORT: return MG_EAI_FAMILY;
    case WSA_NOT_ENOUGH_MEMORY: return MG_EAI_MEMORY;
    default: return MG_EAI_FAIL;
    }
}

#ifdef MG_WP81
/* Respect AI_ADDRCONFIG without sending the name to GetAddrInfoW. Use
 * the same one-second snapshot as Android's getifaddrs. If the snapshot
 * is incomplete, leave the caller's requested families alone. */
static void phone_address_families(bool *v4, bool *v6)
{
    mg_netif interfaces[8];
    int n = mg_net_interfaces(interfaces, 8), i, j;
    bool has4 = false, has6 = false;
    if (n < 0 || n > 8) return;
    for (i = 0; i < n; ++i) {
        const mg_netif *f = &interfaces[i];
        if (!(f->flags & MG_IFF_UP) || f->kind == MG_IF_LOOPBACK) continue;
        for (j = 0; j < f->naddrs; ++j) {
            const mg_sockaddr *addr = &f->addrs[j].addr;
            if (addr->family == MG_AF_INET) has4 = true;
            if (addr->family == MG_AF_INET6) has6 = true;
        }
    }
    *v4 = *v4 && has4;
    *v6 = *v6 && has6;
}

/* Return -1 only for a lookup that belongs to Windows. A failed HTTPS
 * request must not send the same public name to the system resolver. */
static int phone_resolve(const char *name, int family, int flags, mg_sockaddr **addrs, int *count, char **canonical)
{
    megler_dns_result result = {0};
    bool v4 = family != MG_AF_INET6, v6 = family != MG_AF_INET;
    int status, n, i;
    if (flags & MG_RESOLVE_ADDRCONFIG) phone_address_families(&v4, &v6);
    status = mg_wp81_dns_lookup(name, v4, v6, &result);
    n = result.count4 + result.count6;
    if (status == MEGLER_DNS_DEFAULT) return -1;
    if (status == MEGLER_DNS_MISSING) return MG_EAI_NONAME;
    if (status == MEGLER_DNS_EMPTY) return MG_EAI_NODATA;
    if (status != MEGLER_DNS_OK || !n) return MG_EAI_AGAIN;
    *addrs = (mg_sockaddr *)mg_alloc(sizeof(**addrs) * (size_t)n);
    *count = n;
    for (i = 0; i < n; ++i) {
        mg_sockaddr *a = &(*addrs)[i];
        memset(a, 0, sizeof(*a));
        if (i < result.count4) {
            a->family = MG_AF_INET;
            memcpy(a->addr, result.v4[i], 4);
        } else {
            a->family = MG_AF_INET6;
            memcpy(a->addr, result.v6[i - result.count4], 16);
        }
    }
    if (canonical && (flags & MG_RESOLVE_CANONICAL)) *canonical = mg_strdup(result.canonical);
    return MG_EAI_OK;
}
#endif

int mg_net_resolve(const char *name, int family, int flags, mg_sockaddr **addrs, int *count, char **canonical)
{
    ADDRINFOW hints, *res = NULL, *ai;
    mg_sockaddr *out = NULL;
    wchar_t *w;
    int e, got = 0, cap = 0, i;
    *addrs = NULL;
    *count = 0;
    if (canonical) *canonical = NULL;
    if (!wsa_start()) return MG_EAI_SYSTEM;
#ifdef MG_WP81
    if (mg_wp81_doh_enabled()) {
        e = phone_resolve(name, family, flags, addrs, count, canonical);
        if (e >= 0) return e;
    }
#endif
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family == MG_AF_INET ? AF_INET : family == MG_AF_INET6 ? AF_INET6 : AF_UNSPEC;
    /* (One answer for each address: with no type every address would come once for each.) */
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = ((flags & MG_RESOLVE_CANONICAL) ? AI_CANONNAME : 0) | ((flags & MG_RESOLVE_ADDRCONFIG) ? AI_ADDRCONFIG : 0);
    w = wide_of(name);
    e = GetAddrInfoW(w, NULL, &hints, &res);
    free(w);
    if (e) return eai_of(e);
    for (ai = res; ai; ai = ai->ai_next) {
        mg_sockaddr a;
        addr_from_native(ai->ai_addr, (int)ai->ai_addrlen, &a);
        if (!a.family) continue;
        for (i = 0; i < got && memcmp(&out[i], &a, sizeof(a)); i++) { }
        if (i < got) continue;
        if (got == cap) {
            cap = cap ? cap * 2 : 8;
            out = (mg_sockaddr *)mg_realloc(out, sizeof(*out) * (size_t)cap);
        }
        out[got++] = a;
    }
    if (canonical && res && res->ai_canonname) *canonical = utf8_of(res->ai_canonname);
    FreeAddrInfoW(res);
    if (!got) {
        free(out);
        if (canonical) {
            free(*canonical);
            *canonical = NULL;
        }
        return MG_EAI_NODATA;
    }
    *addrs = out;
    *count = got;
    return MG_EAI_OK;
}

int mg_net_name_of(const mg_sockaddr *a, char *name, size_t size)
{
    SOCKADDR_STORAGE ss;
    wchar_t host[NI_MAXHOST];
    int len = addr_to_native(a, &ss), e;
    char *u;
    if (!wsa_start()) return MG_EAI_SYSTEM;
    if (!len) return MG_EAI_FAMILY;
    e = GetNameInfoW((const SOCKADDR *)&ss, len, host, NI_MAXHOST, NULL, 0, NI_NAMEREQD);
    if (e) return eai_of(e);
    u = utf8_of(host);
    mg_strlcpy(name, u, size);
    free(u);
    return MG_EAI_OK;
}

static int interfaces_now(mg_netif *out, int max)
{
    ULONG size = 16 * 1024, r = ERROR_BUFFER_OVERFLOW;
    IP_ADAPTER_ADDRESSES *list = NULL, *ad;
    int n = 0, tries;
    for (tries = 0; tries < 4 && r == ERROR_BUFFER_OVERFLOW; tries++) {
        list = (IP_ADAPTER_ADDRESSES *)mg_realloc(list, size);
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_SKIP_FRIENDLY_NAME, NULL, list, &size);
    }
    if (r != NO_ERROR) {
        free(list);
        return r == ERROR_NO_DATA ? 0 : -1;
    }
    for (ad = list; ad; ad = ad->Next) {
        IP_ADAPTER_UNICAST_ADDRESS *u;
        mg_netif *f;
        if (n >= max) {
            n++;
            continue;
        }
        f = &out[n++];
        memset(f, 0, sizeof(*f));
        f->index = ad->IfIndex ? ad->IfIndex : ad->Ipv6IfIndex;
        switch (ad->IfType) {
        case IF_TYPE_SOFTWARE_LOOPBACK: f->kind = MG_IF_LOOPBACK; break;
        case IF_TYPE_IEEE80211: f->kind = MG_IF_WIFI; break;
        case IF_TYPE_ETHERNET_CSMACD: f->kind = MG_IF_ETHERNET; break;
        case IF_TYPE_WWANPP: case IF_TYPE_WWANPP2: f->kind = MG_IF_CELLULAR; break;
        case IF_TYPE_TUNNEL: f->kind = MG_IF_TUNNEL; break;
        default: f->kind = MG_IF_OTHER; break;
        }
        if (ad->OperStatus == IfOperStatusUp) f->flags |= MG_IFF_UP | MG_IFF_RUNNING;
        if (!(ad->Flags & IP_ADAPTER_NO_MULTICAST) && f->kind != MG_IF_LOOPBACK) f->flags |= MG_IFF_MULTICAST;
        if (f->kind == MG_IF_WIFI || f->kind == MG_IF_ETHERNET) f->flags |= MG_IFF_BROADCAST;
        if (ad->IfType == IF_TYPE_PPP || f->kind == MG_IF_CELLULAR) f->flags |= MG_IFF_POINTOPOINT;
        /* (The loopback says it has no limit; Linux's has 65536.) */
        f->mtu = ad->Mtu == 0xFFFFFFFFu ? 65536 : ad->Mtu;
        if (ad->PhysicalAddressLength > 0 && ad->PhysicalAddressLength <= sizeof(f->hw)) {
            memcpy(f->hw, ad->PhysicalAddress, ad->PhysicalAddressLength);
            f->hw_len = (int)ad->PhysicalAddressLength;
        }
        for (u = ad->FirstUnicastAddress; u && f->naddrs < MG_NETIF_ADDRS; u = u->Next) {
            mg_sockaddr a;
            addr_from_native(u->Address.lpSockaddr, u->Address.iSockaddrLength, &a);
            if (!a.family) continue;
            f->addrs[f->naddrs].addr = a;
            f->addrs[f->naddrs].prefix = u->OnLinkPrefixLength;
            f->naddrs++;
        }
    }
    free(list);
    return n;
}

/*
 * The interfaces as they were at most a second ago. GetAdaptersAddresses asks the DHCP client service for each adapter, a
 * call to another process each time: a thread of Yandex Maps' that listed them over and over (getifaddrs, if_nametoindex)
 * took 0.3 to 0.6 of a core in dhcpcsvc.dll and IPHLPAPI.DLL (package 534). An interface that comes or goes is seen a
 * second later at most, as Android's apps see one through its network callbacks a moment after it changed.
 */
#define IFS_KEPT 64
static SRWLOCK g_ifs_lock = SRWLOCK_INIT;
static mg_netif g_ifs[IFS_KEPT];
static int g_nifs = -1;
static ULONGLONG g_ifs_at;

int mg_net_interfaces(mg_netif *out, int max)
{
    ULONGLONG now = GetTickCount64();
    int n;
    AcquireSRWLockExclusive(&g_ifs_lock);
    if (g_nifs < 0 || now - g_ifs_at >= 1000) {
        g_nifs = interfaces_now(g_ifs, IFS_KEPT);
        g_ifs_at = now;
    }
    n = g_nifs;
    if (n > 0 && max > 0) memcpy(out, g_ifs, sizeof(mg_netif) * (size_t)(n < max ? (n < IFS_KEPT ? n : IFS_KEPT) : (max < IFS_KEPT ? max : IFS_KEPT)));
    ReleaseSRWLockExclusive(&g_ifs_lock);
    /* (More than are kept, for a caller that has room for more: listed for it.) A failure is asked about again the next time. */
    if (n > IFS_KEPT && max > IFS_KEPT) n = interfaces_now(out, max);
    return n;
}

/*
 * Windows says fec0:0:0:ffff::1 to ::3, site-local addresses an old draft gave name servers, for an interface that has no
 * IPv6 server of its own: nothing answers there.
 */
static bool dns_placeholder(const SOCKADDR *sa)
{
    static const u8 site[14] = { 0xfe, 0xc0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0, 0, 0 };
    const SOCKADDR_IN6 *in6 = (const SOCKADDR_IN6 *)sa;
    return sa->sa_family == AF_INET6 && !memcmp(in6->sin6_addr.s6_addr, site, sizeof(site)) && in6->sin6_addr.s6_addr[14] == 0
           && in6->sin6_addr.s6_addr[15] >= 1 && in6->sin6_addr.s6_addr[15] <= 3;
}

static int dns_servers_now(char (*out)[48], int max)
{
    ULONG size = 16 * 1024, r = ERROR_BUFFER_OVERFLOW;
    IP_ADAPTER_ADDRESSES *list = NULL, *ad;
    int n = 0, tries, pass, i;
    for (tries = 0; tries < 4 && r == ERROR_BUFFER_OVERFLOW; tries++) {
        list = (IP_ADAPTER_ADDRESSES *)mg_realloc(list, size);
        r = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_FRIENDLY_NAME | GAA_FLAG_INCLUDE_GATEWAYS, NULL,
                                 list, &size);
    }
    if (r != NO_ERROR) {
        free(list);
        return 0;
    }
    /* The interfaces with a way out first (Wi-Fi or the cell network as it is now), then any other that is up. */
    for (pass = 0; pass < 2; pass++)
        for (ad = list; ad; ad = ad->Next) {
            IP_ADAPTER_DNS_SERVER_ADDRESS *d;
            if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if ((ad->FirstGatewayAddress != NULL) != (pass == 0)) continue;
            for (d = ad->FirstDnsServerAddress; d && n < max; d = d->Next) {
                const SOCKADDR *sa = d->Address.lpSockaddr;
                char text[48] = { 0 };
                bool seen = false;
                if (!sa || dns_placeholder(sa)) continue;
                if (sa->sa_family == AF_INET) inet_ntop(AF_INET, &((const SOCKADDR_IN *)sa)->sin_addr, text, sizeof(text));
                else if (sa->sa_family == AF_INET6) inet_ntop(AF_INET6, &((const SOCKADDR_IN6 *)sa)->sin6_addr, text, sizeof(text));
                if (!text[0]) continue;
                for (i = 0; i < n && !seen; i++) seen = !strcmp(out[i], text);
                if (!seen) mg_strlcpy(out[n++], text, sizeof(out[0]));
            }
        }
    free(list);
    return n;
}

/* And they as they were at most a second ago, the same way (mg_net_interfaces): the call is the same one, with more to tell. */
#define DNS_KEPT 8
static SRWLOCK g_dns_lock = SRWLOCK_INIT;
static char g_dns[DNS_KEPT][48];
static int g_ndns = -1;
static ULONGLONG g_dns_at;

int mg_net_dns_servers(char (*out)[48], int max)
{
    ULONGLONG now = GetTickCount64();
    int n;
#ifdef MG_WP81
    /* LinkProperties lists ordinary DNS servers. An HTTPS endpoint is
       not a DNS server an app can send datagrams to. */
    if (mg_wp81_doh_enabled()) return 0;
#endif
    if (max > DNS_KEPT) return dns_servers_now(out, max);
    AcquireSRWLockExclusive(&g_dns_lock);
    if (g_ndns < 0 || now - g_dns_at >= 1000) {
        g_ndns = dns_servers_now(g_dns, DNS_KEPT);
        g_dns_at = now;
    }
    n = g_ndns < max ? g_ndns : max;
    if (n > 0) memcpy(out, g_dns, sizeof(g_dns[0]) * (size_t)n);
    ReleaseSRWLockExclusive(&g_dns_lock);
    return n;
}

/* ------------------------------------------------------ host shared libraries */

#if WINAPI_FAMILY == WINAPI_FAMILY_APP
/* Left out of the app partition by the SDK's headers, in the phone's kernelbase like any other. */
WINBASEAPI BOOL WINAPI GetModuleHandleExW(DWORD dwFlags, LPCWSTR lpModuleName, HMODULE *phModule);
WINBASEAPI DWORD WINAPI GetModuleFileNameW(HMODULE hModule, LPWSTR lpFilename, DWORD nSize);
#endif

/* What the loader's error means, for the log. */
static const char *dl_error_meaning(DWORD e)
{
    switch (e) {
    case ERROR_MOD_NOT_FOUND: return "it, or a DLL it imports, is not here";
    case ERROR_PROC_NOT_FOUND: return "a DLL it imports lacks a function it needs";
    case ERROR_BAD_EXE_FORMAT: return "not an image for this processor";
    case ERROR_ACCESS_DENIED: return "access denied";
    case ERROR_INVALID_IMAGE_HASH: return "its signature is refused";
    case ERROR_DLL_INIT_FAILED: return "its initialisation failed";
    case ERROR_INVALID_PARAMETER: return "a name the loader refuses";
    default: return "see the Windows error";
    }
}

/* `len` bytes of `f` at `at`; false if the file is shorter. */
static bool dl_read_at(HANDLE f, u32 at, void *buf, u32 len)
{
    LARGE_INTEGER to;
    DWORD got = 0;
    to.QuadPart = at;
    return SetFilePointerEx(f, to, NULL, FILE_BEGIN) && ReadFile(f, buf, len, &got, NULL) && got == len;
}

/* The NUL-ended string of `f` at `at` (none at 0), at most `cap` - 1 bytes of it. */
static void dl_read_string(HANDLE f, u32 at, char *out, u32 cap)
{
    LARGE_INTEGER to;
    DWORD got = 0;
    to.QuadPart = at;
    if (!at || !SetFilePointerEx(f, to, NULL, FILE_BEGIN) || !ReadFile(f, out, cap - 1, &got, NULL)) got = 0;
    out[got] = 0;
}

/* A DLL's headers, as far as its import table needs them. */
typedef struct {
    u8 hdr[0x1000];      /* (the headers and the section table are in the first page of any DLL of ours) */
    u32 sections, nsec;
    bool pe64;
} dl_image;

/* An address of the image as a place in its file, through the section that has it; 0 if none has. */
static u32 dl_file_at(const dl_image *im, u32 rva)
{
    u32 s;
    for (s = 0; rva && s < im->nsec; s++) {
        const u8 *h = im->hdr + im->sections + 40 * s;
        u32 vsize, va, rsize, raw;
        memcpy(&vsize, h + 8, 4);
        memcpy(&va, h + 12, 4);
        memcpy(&rsize, h + 16, 4);
        memcpy(&raw, h + 20, 4);
        if (rva >= va && rva - va < (vsize > rsize ? vsize : rsize)) return rva - va + raw;
    }
    return 0;
}

/*
 * Why the package's DLL `name` did not load, as far as its imports tell, for the log: the loader says only that something
 * was not found (126) or lacked a function (127), not what. Each DLL its import table names is asked for by name, as the
 * loader would (the package's own DLLs left out: they are the loader's to find beside it), and of those that load, each
 * function asked for by name. `out` gets "; this process cannot have <DLL> (error <n>), <DLL>!<function>, ..." or
 * nothing. An Xbox has no kernel32.dll for an app, and ANGLE imported its functions from it by that name: neither of
 * ANGLE's DLLs loaded there (0.1.0.679), and nothing said why.
 */
static void dl_missing_imports(const wchar_t *name, char *out, size_t cap)
{
    wchar_t path[MAX_PATH + 64], own[MAX_PATH + 64];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH), got = 0;
    size_t len = wcslen(name), o = 0;
    dl_image *im = NULL;
    HANDLE f;
    u32 pe, opt, dir, rva_imports, at;
    int listed = 0;
    out[0] = 0;
    if (!n || n >= MAX_PATH) return;
    while (n && path[n - 1] != L'\\' && path[n - 1] != L'/') n--;
    if (n + len + 1 >= sizeof(path) / sizeof(path[0])) return;
    memcpy(path + n, name, (len + 1) * sizeof(wchar_t));
    f = CreateFile2(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        snprintf(out, cap, "; its file could not be opened (error %lu)", (unsigned long)GetLastError());
        return;
    }
    im = (dl_image *)calloc(1, sizeof(*im));
    if (!im || !ReadFile(f, im->hdr, sizeof(im->hdr), &got, NULL) || got < 0x200 || im->hdr[0] != 'M' || im->hdr[1] != 'Z') goto done;
    memcpy(&pe, im->hdr + 0x3c, 4);
    if (pe > got - 26 || memcmp(im->hdr + pe, "PE\0\0", 4)) goto done;
    im->nsec = (u32)(im->hdr[pe + 6] | im->hdr[pe + 7] << 8);
    opt = pe + 24;
    im->sections = opt + (u32)(im->hdr[pe + 20] | im->hdr[pe + 21] << 8);
    im->pe64 = (im->hdr[opt] | im->hdr[opt + 1] << 8) == 0x20b;
    dir = opt + (im->pe64 ? 112 : 96) + 8 * 1;           /* the import table's entry of the data directories */
    if (dir + 8 > im->sections || im->sections + 40 * im->nsec > got) goto done;
    memcpy(&rva_imports, im->hdr + dir, 4);
    for (at = 0; rva_imports && at < 20 * 1024; at += 20) {
        u32 desc[5], d = dl_file_at(im, rva_imports + at), thunks, t, step = im->pe64 ? 8 : 4;
        char dll[128];
        wchar_t wdll[128];
        WIN32_FILE_ATTRIBUTE_DATA a;
        HMODULE m = NULL;
        size_t wl;
        if (!d || !dl_read_at(f, d, desc, sizeof(desc)) || !desc[3]) break;
        dl_read_string(f, dl_file_at(im, desc[3]), dll, sizeof(dll));
        if (!dll[0] || !MultiByteToWideChar(CP_UTF8, 0, dll, -1, wdll, 128)) break;
        wl = wcslen(wdll);
        if (n + wl + 1 < sizeof(own) / sizeof(own[0])) {
            memcpy(own, path, n * sizeof(wchar_t));
            memcpy(own + n, wdll, (wl + 1) * sizeof(wchar_t));
            if (GetFileAttributesExW(own, GetFileExInfoStandard, &a)) continue;
        }
        /* (One loaded already is looked at with a reference of its own, given back below as one loaded here is.) */
        if (!GetModuleHandleExW(0, wdll, &m) || !m) m = LoadLibraryExW(wdll, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!m) {
            DWORD e = GetLastError();
            if (listed++ < 8 && o < cap)
                o += (size_t)snprintf(out + o, cap - o, "%s%s (error %lu)", o ? ", " : "; this process cannot have ", dll, (unsigned long)e);
            continue;
        }
        /* Its functions asked for by name (OriginalFirstThunk's list, else FirstThunk's), each looked for in what loaded. */
        thunks = dl_file_at(im, desc[0] ? desc[0] : desc[4]);
        for (t = 0; thunks && t < 8192; t++) {
            u8 entry[8] = { 0 };
            u32 lo, hi;
            char fn[96];
            if (!dl_read_at(f, thunks + t * step, entry, step)) break;
            memcpy(&lo, entry, 4);
            memcpy(&hi, entry + 4, 4);
            if (!lo && !hi) break;
            if (im->pe64 ? (hi & 0x80000000u) : (lo & 0x80000000u)) continue;          /* asked for by ordinal */
            dl_read_string(f, dl_file_at(im, lo + 2), fn, sizeof(fn));
            if (fn[0] && !GetProcAddress(m, fn) && listed++ < 8 && o < cap)
                o += (size_t)snprintf(out + o, cap - o, "%s%s!%s", o ? ", " : "; this process cannot have ", dll, fn);
        }
        FreeLibrary(m);
    }
    if (listed > 8 && o < cap) snprintf(out + o, cap - o, " and %d more", listed - 8);
done:
    free(im);
    CloseHandle(f);
}

void *mg_dl_open(const char *name)
{
    wchar_t *w = wide_path(name);
    HMODULE h;
    DWORD e;
    SetLastError(0);
#if defined(MG_WP81)
    /* ANGLE also imports the system D3D compiler. Keep the search
       restricted to the installation and Windows system directories. */
    h = LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!h) h = LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
#elif MG_UWP
    h = LoadPackagedLibrary(w, 0);
#else
    h = LoadLibraryW(w);
#endif
    e = GetLastError();
    if (!h) {
        char why[768];
        dl_missing_imports(w, why, sizeof(why));
        mg_err("host: %s did not load: Windows error %lu (%s)%s", name, (unsigned long)e, dl_error_meaning(e), why);
    }
    free(w);
    return (void *)h;
}

void *mg_dl_sym(void *lib, const char *name) { return (void *)GetProcAddress((HMODULE)lib, name); }

void *mg_dl_open_file(const char *path)
{
    wchar_t *w = wide_path(path);
    HMODULE h;
    DWORD e;
    SetLastError(0);
    /* (Its own folder searched first for what it imports, as for a program's DLLs: Mesa's two DLLs import its driver.) */
    h = LoadLibraryExW(w, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    e = GetLastError();
    if (!h) mg_err("host: %s did not load: Windows error %lu (%s)", path, (unsigned long)e, dl_error_meaning(e));
    free(w);
    return (void *)h;
}

bool mg_host_setenv(const char *name, const char *value)
{
    wchar_t *n = wide_of(name), *v = wide_of(value);
    BOOL ok = SetEnvironmentVariableW(n, v);
    free(n);
    free(v);
    return ok != 0;
}

bool mg_host_getenv(const char *name, char *out, size_t size)
{
    wchar_t *n = wide_of(name), value[512];
    DWORD got = GetEnvironmentVariableW(n, value, 512);
    free(n);
    if (!got || got >= 512 || !size) return false;
    if (!WideCharToMultiByte(CP_UTF8, 0, value, -1, out, (int)size, NULL, NULL)) {
        out[0] = 0;
        return false;
    }
    return true;
}

/* -------------------------------------------- the host DLLs' standard error */

/* The pipe the DLLs loaded meanwhile take as their standard error, its reading end, and what it was before. */
static HANDLE g_stderr_read = INVALID_HANDLE_VALUE, g_stderr_write = INVALID_HANDLE_VALUE, g_stderr_was;
static char g_stderr_prefix[32];
static void (*volatile g_stderr_watch)(const char *line);

void mg_host_stderr_watch(void (*fn)(const char *line)) { g_stderr_watch = fn; }

/* One line of theirs into the log: the first 2000 of a process, then a count every 1000 more (a DLL that says the same
   every frame does not fill the log). Each one to the watcher first, said or not. */
static void stderr_line(const char *line, unsigned *said, unsigned *left_out)
{
    void (*watch)(const char *) = g_stderr_watch;
    if (!line[0]) return;
    if (watch) watch(line);
    if (*said < 2000) {
        (*said)++;
        mg_warn("%s%s", g_stderr_prefix, line);
    } else if (++*left_out % 1000 == 1) {
        mg_warn("%s(more lines than the log takes of them: %u left out so far)", g_stderr_prefix, *left_out);
    }
}

static DWORD WINAPI stderr_reader(LPVOID unused)
{
    char buf[512], line[512];
    size_t n = 0;
    unsigned said = 0, left_out = 0;
    DWORD got = 0, i;
    (void)unused;
    while (ReadFile(g_stderr_read, buf, sizeof(buf), &got, NULL) && got) {
        for (i = 0; i < got; i++) {
            if (buf[i] == '\r') continue;
            if (buf[i] == '\n' || n == sizeof(line) - 1) {
                line[n] = 0;
                stderr_line(line, &said, &left_out);
                n = 0;
                if (buf[i] == '\n') continue;
            }
            line[n++] = buf[i];
        }
    }
    return 0;
}

bool mg_host_stderr_to_log_begin(const char *prefix)
{
    if (g_stderr_write == INVALID_HANDLE_VALUE) {
        /* (CreatePipe found where SetStdHandle is, the system's kernelbase, rather than imported: an import a phone's
           API sets lacked would keep Megler from starting at all, where this only goes without.) */
        typedef BOOL(WINAPI * create_pipe_fn)(PHANDLE, PHANDLE, LPSECURITY_ATTRIBUTES, DWORD);
        HMODULE base = NULL;
        create_pipe_fn create_pipe = NULL;
        HANDLE r, w, t;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCWSTR)(void *)&SetStdHandle, &base))
            create_pipe = (create_pipe_fn)(void *)GetProcAddress(base, "CreatePipe");
        if (!create_pipe) {
            mg_warn("host: no CreatePipe for the standard error of the DLLs about to load");
            return false;
        }
        if (!create_pipe(&r, &w, NULL, 0)) {
            mg_warn("host: no pipe for the standard error of the DLLs about to load (Windows error %lu)", (unsigned long)GetLastError());
            return false;
        }
        mg_strlcpy(g_stderr_prefix, prefix, sizeof(g_stderr_prefix));
        g_stderr_read = r;
        t = CreateThread(NULL, 0, stderr_reader, NULL, 0, NULL);
        if (!t) {
            mg_warn("host: no thread to read the standard error of the DLLs about to load (Windows error %lu)", (unsigned long)GetLastError());
            CloseHandle(r);
            CloseHandle(w);
            g_stderr_read = INVALID_HANDLE_VALUE;
            return false;
        }
        CloseHandle(t);
        g_stderr_write = w;
    }
    g_stderr_was = GetStdHandle(STD_ERROR_HANDLE);
    if (!SetStdHandle(STD_ERROR_HANDLE, g_stderr_write)) {
        mg_warn("host: the standard error could not be set for the DLLs about to load (Windows error %lu)", (unsigned long)GetLastError());
        return false;
    }
    return true;
}

void mg_host_stderr_to_log_end(void) { SetStdHandle(STD_ERROR_HANDLE, g_stderr_was); }

#if defined(MG_ELF_HOST)
bool mg_core_image(mg_addr *base, size_t *size);
#endif

bool mg_host_module_at(mg_addr address, char *name, size_t size, mg_addr *base)
{
    HMODULE module = NULL;
    wchar_t path[MAX_PATH];
    const wchar_t *file;
    DWORD n;
#if defined(MG_ELF_HOST)
    {
        /* The core's own ELF, which Windows does not know as a module (docs/DESKTOP.md): named as the others are. */
        mg_addr core = 0;
        size_t extent = 0;
        if (mg_core_image(&core, &extent) && address >= core && address < core + extent) {
            mg_strlcpy(name, "megler-core.so", size);
            *base = core;
            return true;
        }
    }
#endif
    /* FROM_ADDRESS | UNCHANGED_REFCOUNT */
    if (!GetModuleHandleExW(0x4 | 0x2, (LPCWSTR)address, &module) || !module) return false;
    n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    for (file = path + n; file > path && file[-1] != L'\\' && file[-1] != L'/'; file--) { }
    WideCharToMultiByte(CP_UTF8, 0, file, -1, name, (int)size, NULL, NULL);
    if (size) name[size - 1] = 0;
    if (base) *base = (mg_addr)module;
    return true;
}

bool mg_host_export_near(mg_addr address, char *name, size_t size, mg_addr *at)
{
    HMODULE module = NULL;
    const u8 *b;
    const IMAGE_DOS_HEADER *dos;
    const IMAGE_NT_HEADERS *nt;
    const IMAGE_DATA_DIRECTORY *dir;
    const IMAGE_EXPORT_DIRECTORY *ex;
    const DWORD *funcs, *names;
    const WORD *ords;
    DWORD rva, best = 0, i, k;
    int best_fn = -1;
    if (!size) return false;
    name[0] = 0;
    /* FROM_ADDRESS | UNCHANGED_REFCOUNT */
    if (!GetModuleHandleExW(0x4 | 0x2, (LPCWSTR)address, &module) || !module) return false;
    b = (const u8 *)module;
    dos = (const IMAGE_DOS_HEADER *)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    nt = (const IMAGE_NT_HEADERS *)(b + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) return false;
    dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir->VirtualAddress || dir->Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return false;
    ex = (const IMAGE_EXPORT_DIRECTORY *)(b + dir->VirtualAddress);
    funcs = (const DWORD *)(b + ex->AddressOfFunctions);
    names = (const DWORD *)(b + ex->AddressOfNames);
    ords = (const WORD *)(b + ex->AddressOfNameOrdinals);
    /* (Thumb code's addresses have bit 0 set; so have the exports'.) */
    rva = (DWORD)((address & ~(mg_addr)1) - (mg_addr)b);
    for (i = 0; i < ex->NumberOfFunctions; i++) {
        DWORD f = funcs[i] & ~1u;
        /* (A forwarder's is a string in the export directory, not code.) */
        if (!f || (f >= dir->VirtualAddress && f < dir->VirtualAddress + dir->Size)) continue;
        if (f <= rva && f >= best) {
            best = f;
            best_fn = (int)i;
        }
    }
    if (best_fn < 0) return false;
    /* Its name: Nt's rather than Zw's where ntdll exports both at one address; an export by ordinal alone is #n. */
    for (k = 0; k < ex->NumberOfNames; k++) {
        /* (Every export at that address: Nt and Zw are two functions of one place.) */
        if (ords[k] >= ex->NumberOfFunctions || (funcs[ords[k]] & ~1u) != best) continue;
        if (!name[0] || (name[0] == 'Z' && name[1] == 'w')) mg_strlcpy(name, (const char *)(b + names[k]), size);
    }
    if (!name[0]) snprintf(name, size, "#%u", (unsigned)(ex->Base + (DWORD)best_fn));
    if (at) *at = (mg_addr)b + best;
    return true;
}

bool mg_host_module_stamp(mg_addr address, u32 *stamp)
{
    HMODULE module = NULL;
    const IMAGE_DOS_HEADER *dos;
    const IMAGE_NT_HEADERS *nt;
    /* FROM_ADDRESS | UNCHANGED_REFCOUNT; the core's own ELF on desktop Windows is no module of Windows' and has none. */
    if (!GetModuleHandleExW(0x4 | 0x2, (LPCWSTR)address, &module) || !module) return false;
    dos = (const IMAGE_DOS_HEADER *)module;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    nt = (const IMAGE_NT_HEADERS *)((const u8 *)module + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    *stamp = (u32)nt->FileHeader.TimeDateStamp;
    return true;
}

/*
 * CoreUIComponents.dll keeps a state for each view (0 to 8, in a field at +0x12c of its object) and changes it in one
 * function, which checks every change: one it does not allow ends the process on the spot, by writing to address 0
 * (str.w r8, [r8], with r8 zero). On Windows 10 Mobile 15254 a view waiting for its window to be shown (state 7, after
 * subscribing to CoreWindow.VisibilityChanged) is asked to go to 6, and the process ends: TikTok Lite's, every time,
 * about three seconds after its start, on the shell's UI thread. Windows' own handler takes nothing there.
 *
 * Such a fault, in that function, is made into the change not happening: the old state is put back if the new one was
 * stored already (the store is the function's 0x42nd byte), and the function returns to its caller through its own
 * epilogue (pop.w {r1-r8, r11, pc}). The function is known by its first sixteen bytes and its epilogue; anywhere else,
 * or with other bytes (another build of Windows), nothing is done and the fault ends the app as before.
 */
bool mg_host_repair_known_fault(mg_fault *f)
{
#if defined(_M_ARM)
    static const u8 prologue[16] = { 0x2d, 0xe9, 0xfe, 0x49, 0x0d, 0xf1, 0x20, 0x0b, 0x50, 0x4b, 0xd0, 0xf8, 0x2c, 0x51, 0x0f, 0x46 };
    static const u8 assertion[4] = { 0xc8, 0xf8, 0x00, 0x80 };      /* str.w r8, [r8] */
    static const u8 epilogue[4] = { 0xbd, 0xe8, 0xfe, 0x89 };       /* pop.w {r1, r2, r3, r4, r5, r6, r7, r8, r11, pc} */
    enum { STORE = 0x42, EPILOGUE = 0x132, STATE = 0x12c };
    static volatile LONG repaired;
    char module[64];
    mg_addr base = 0, pc, start = 0, at;
    u32 *r = f->regs;
    LONG n;
    if (!r || f->kind != MG_FAULT_ACCESS || !f->write || f->address != 0 || r[8] != 0) return false;
    pc = r[15] & ~(mg_addr)1;
    if (memcmp((const void *)pc, assertion, sizeof(assertion))) return false;
    if (!mg_host_module_at(pc, module, sizeof(module), &base) || _stricmp(module, "CoreUIComponents.dll")) return false;
    /* The function's start: no more than its own length back, in its module. */
    for (at = pc & ~(mg_addr)1; at + EPILOGUE >= pc && at >= base; at -= 2)
        if (!memcmp((const void *)at, prologue, sizeof(prologue))) {
            start = at;
            break;
        }
    if (!start || pc >= start + EPILOGUE || memcmp((const void *)(start + EPILOGUE), epilogue, sizeof(epilogue))) return false;
    /* r6 is the view, r5 its state before, r7 the state asked for (the function's first lines put them there). */
    if (pc > start + STORE) {
        u32 *state = (u32 *)(DWORD_PTR)(r[6] + STATE);
        if (!r[6] || *state != r[7]) return false;
        *state = r[5];
    }
    n = InterlockedIncrement(&repaired);
    if (n <= 5 || !(n & (n - 1)))
        mg_warn("host: CoreUIComponents.dll would have ended the process over a change of a view's state from %u to %u "
                "(at +0x%x): the change is left out instead (%ld so far)",
                (unsigned)r[5], (unsigned)r[7], (unsigned)(pc - base), (long)n);
    mg_fault_resume_at(f, (start + EPILOGUE) | 1);
    return true;
#else
    (void)f;
    return false;
#endif
}

bool mg_host_module_dump(const char *name, const char *path, mg_addr *base_out, size_t *size_out)
{
    wchar_t *w = wide_path(name);
    HMODULE module = w ? GetModuleHandleW(w) : NULL;
    const u8 *base;
    const IMAGE_NT_HEADERS *nt;
    size_t size, at;
    u8 *image;
    bool ok;
    free(w);
    if (!module) return false;
    base = (const u8 *)module;
    nt = (const IMAGE_NT_HEADERS *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    size = nt->OptionalHeader.SizeOfImage;
    image = (u8 *)calloc(1, size ? size : 1);
    if (!image) return false;
    /* Region by region: what is committed and readable is copied, the rest stays zeros. */
    for (at = 0; at < size;) {
        MEMORY_BASIC_INFORMATION info;
        size_t end;
        DWORD p;
        if (VirtualQuery(base + at, &info, sizeof(info)) != sizeof(info) || !info.RegionSize) break;
        end = (size_t)((const u8 *)info.BaseAddress - base) + info.RegionSize;
        if (end > size) end = size;
        p = info.Protect & 0xff;
        if (info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD)
            && (p & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            memcpy(image + at, base + at, end - at);
        at = end;
    }
    ok = mg_file_write_all(path, image, size);
    free(image);
    if (base_out) *base_out = (mg_addr)module;
    if (size_out) *size_out = size;
    return ok;
}

/* ------------------------------------------------------------ hardware breakpoints */

#if defined(_M_ARM)
/*
 * The probe of hardware breakpoints (megler_probe_breakpoints, the shell's flag ui-probe-breakpoints): whether the
 * phone's kernel takes a thread's breakpoint registers from its context (Bvr and Bcr: DBGBVR and DBGBCR as the
 * architecture has them) and stops the thread at the address, and with which exception. A library that sums its own
 * code (TikTok Lite's libmetasec_ov.so sums its syscall() stub) cannot have an svc in it made a UDF; a breakpoint on
 * the svc would leave every byte as the file has it.
 *
 * Three tries: a Thumb function on another thread, set with SetThreadContext while that thread is suspended; an ARM one
 * (a page of mov r0, #42; bx lr) the same way; and the Thumb one on the calling thread, set through an exception's
 * context, which NtContinue takes back. A call stopped at its function returns 4242, and the breakpoint goes.
 */
#define EXCEPTION_MEGLER_SET_BREAKPOINT 0xE04D4702u

static volatile mg_addr g_bp_target;
static volatile LONG g_bp_hits;
static volatile DWORD g_bp_code;

__declspec(noinline) static int bp_thumb(int x)
{
    return x + 1;
}

static LONG CALLBACK bp_handler(EXCEPTION_POINTERS *info)
{
    CONTEXT *c = info->ContextRecord;
    EXCEPTION_RECORD *er = info->ExceptionRecord;
    mg_addr t = g_bp_target;
    if (er->ExceptionCode == EXCEPTION_MEGLER_SET_BREAKPOINT && er->NumberParameters >= 2) {
        /* (Every other slot cleared, as bp_fill does: the context has the stack's leavings there.) In slot 0, or the one asked. */
        DWORD slot = er->NumberParameters >= 3 ? (DWORD)er->ExceptionInformation[2] % ARM_MAX_BREAKPOINTS : 0;
        c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
        memset(c->Bvr, 0, sizeof(c->Bvr));
        memset(c->Bcr, 0, sizeof(c->Bcr));
        memset(c->Wvr, 0, sizeof(c->Wvr));
        memset(c->Wcr, 0, sizeof(c->Wcr));
        c->Bvr[slot] = (DWORD)er->ExceptionInformation[0];
        c->Bcr[slot] = (DWORD)er->ExceptionInformation[1];
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!t || (c->Pc & ~(DWORD)1) != (DWORD)(t & ~(mg_addr)1)) return EXCEPTION_CONTINUE_SEARCH;
    InterlockedIncrement(&g_bp_hits);
    g_bp_code = er->ExceptionCode;
    /* As if the function had returned 4242, the state from bit 0 of the return address; and the breakpoint off. */
    c->R0 = 4242;
    c->Pc = c->Lr;
    if (c->Lr & 1) c->Cpsr |= 0x20;
    else c->Cpsr &= ~(DWORD)0x20;
    c->Cpsr &= ~(DWORD)0x0600FC00;
    c->ContextFlags |= CONTEXT_DEBUG_REGISTERS;
    memset(c->Bvr, 0, sizeof(c->Bvr));
    memset(c->Bcr, 0, sizeof(c->Bcr));
    memset(c->Wvr, 0, sizeof(c->Wvr));
    memset(c->Wcr, 0, sizeof(c->Wcr));
    return EXCEPTION_CONTINUE_EXECUTION;
}

typedef struct bp_run {
    HANDLE go;
    int (*fn)(int);
    volatile int result;
} bp_run;

static DWORD WINAPI bp_thread(LPVOID p)
{
    bp_run *r = (bp_run *)p;
    WaitForSingleObjectEx(r->go, INFINITE, FALSE);
    r->result = r->fn(1);
    return 0;
}

static size_t bp_try_thread(char *out, size_t size, const char *what, int (*fn)(int), bool thumb)
{
    mg_addr at = (mg_addr)(DWORD_PTR)fn & ~(mg_addr)1;
    bp_run *r = (bp_run *)calloc(1, sizeof(*r));
    HANDLE th = NULL;
    CONTEXT ctx;
    BOOL got, set;
    DWORD flags_got, bcr_got, bvr_back = 0, bcr_back = 0, err = 0, waited;
    int n;
    if (r) {
        r->fn = fn;
        r->result = -1;
        r->go = CreateEventExW(NULL, NULL, CREATE_EVENT_MANUAL_RESET, EVENT_ALL_ACCESS);
        if (r->go) th = CreateThread(NULL, 0, bp_thread, r, CREATE_SUSPENDED, NULL);
    }
    if (!th) {
        n = snprintf(out, size, "%s: no thread (%lu). ", what, (unsigned long)GetLastError());
        if (r && r->go) CloseHandle(r->go);
        free(r);
        return n > 0 ? (size_t)n : 0;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    got = GetThreadContext(th, &ctx);
    flags_got = ctx.ContextFlags;
    bcr_got = ctx.Bcr[0];
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    ctx.Bvr[0] = (DWORD)at;
    ctx.Bcr[0] = bp_control(at, thumb);
    set = SetThreadContext(th, &ctx);
    if (!set) err = GetLastError();
    memset(&ctx, 0, sizeof(ctx));
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(th, &ctx)) {
        bvr_back = ctx.Bvr[0];
        bcr_back = ctx.Bcr[0];
    }
    g_bp_hits = 0;
    g_bp_code = 0;
    g_bp_target = at;
    ResumeThread(th);
    SetEvent(r->go);
    waited = WaitForSingleObjectEx(th, 5000, FALSE);
    g_bp_target = 0;
    n = snprintf(out, size,
                 "%s at %08x: read %d (flags %08lx, bcr0 %08lx), set %d (error %lu) with bcr0 %08lx, read back bvr0 %08lx bcr0 %08lx; "
                 "the call gave %d (%d unstopped), %ld stops, exception %08lx%s. ",
                 what, (unsigned)at, (int)got, (unsigned long)flags_got, (unsigned long)bcr_got, (int)set, (unsigned long)err,
                 (unsigned long)bp_control(at, thumb), (unsigned long)bvr_back, (unsigned long)bcr_back, (int)r->result,
                 thumb ? 2 : 42, (long)g_bp_hits, (unsigned long)g_bp_code, waited == WAIT_OBJECT_0 ? "" : ", the thread did not end");
    CloseHandle(th);
    /* (A thread that did not end still has them.) */
    if (waited == WAIT_OBJECT_0) {
        CloseHandle(r->go);
        free(r);
    }
    return n > 0 ? (size_t)n : 0;
}

bool mg_host_probe_breakpoints(char *out, size_t size)
{
    int (*volatile thumb)(int) = bp_thumb;
    mg_addr at = (mg_addr)(DWORD_PTR)bp_thumb & ~(mg_addr)1;
    ULONG_PTR args[2];
    PVOID handler;
    void *page;
    size_t n = 0;
    LONG stops = 0;
    int result;
    out[0] = 0;
    handler = AddVectoredExceptionHandler(1, bp_handler);
    if (!handler) {
        snprintf(out, size, "no exception handler");
        return false;
    }
    n += bp_try_thread(out + n, size - n, "Thumb, another thread", thumb, true);
    stops += g_bp_hits;
    page = valloc(NULL, MG_PAGE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (page) {
        ((u32 *)page)[0] = 0xE3A0002Au;     /* mov r0, #42 */
        ((u32 *)page)[1] = 0xE12FFF1Eu;     /* bx lr */
        if (n < size && vprotect(page, MG_PAGE, PAGE_EXECUTE_READ)) {
            FlushInstructionCache(GetCurrentProcess(), page, MG_PAGE);
            n += bp_try_thread(out + n, size - n, "ARM, another thread", (int (*)(int))page, false);
            stops += g_bp_hits;
        }
    }
    if (n < size) {
        g_bp_hits = 0;
        g_bp_code = 0;
        g_bp_target = at;
        args[0] = at;
        args[1] = bp_control(at, true);
        RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 2, args);
        result = thumb(1);
        g_bp_target = 0;
        if (!g_bp_hits) {
            args[1] = 0;
            RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 2, args);
        }
        stops += g_bp_hits;
        snprintf(out + n, size - n, "Thumb, this thread, through an exception's context: the call gave %d, %ld stops, exception %08lx. ",
                 result, (long)g_bp_hits, (unsigned long)g_bp_code);
        n += strlen(out + n);
    }
    if (n < size) {
        /*
         * Which of the context's slots stop the thread, each one alone, as the last try: the processor has as many as it has
         * (a Snapdragon 820's Kryo six; what a Snapdragon 800's Krait gives Windows is what this finds out),
         * and the loader gives at most BP_MAX of them a library's sites (arm/mg_patch.c). One the processor lacks may still
         * read back as it was set.
         */
        ULONG_PTR one[3];
        char list[48];
        size_t used = 0;
        int k;
        list[0] = 0;
        for (k = 0; k < ARM_MAX_BREAKPOINTS; k++) {
            g_bp_hits = 0;
            g_bp_target = at;
            one[0] = at;
            one[1] = bp_control(at, true);
            one[2] = (ULONG_PTR)k;
            RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 3, one);
            result = thumb(1);
            g_bp_target = 0;
            if (!g_bp_hits) {
                one[1] = 0;
                RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 3, one);
            } else if (used + 4 < sizeof(list)) {
                used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%d", used ? " " : "", k);
            }
        }
        snprintf(out + n, size - n, "The slots that stop a thread: %s (of %d in the context; the loader uses %d).", used ? list : "none",
                 (int)ARM_MAX_BREAKPOINTS, (int)BP_MAX);
    }
    RemoveVectoredExceptionHandler(handler);
    /* (The page is kept: a thread that did not end may still be in it.) */
    return stops > 0;
}

/*
 * The check mg_breakpoints_stop makes once, the first time a library to be left as the file has it loads, said in the log:
 * each of the slots the loader gives sites (BP_MAX) tried alone, as the probe's last try does -- a Thumb function of this
 * layer's given a breakpoint in that slot on the calling thread through an exception's context, called, the breakpoint
 * taken off. How many slots, from the first, stop the thread: the loader gives sites those alone (mg_breakpoint_add; the
 * list fills the slots in order, bp_fill). None: such a library's sites that would take one are patched (arm/mg_patch.c,
 * watch_segment), which the core answers, where at a breakpoint that does not stop them a system call went to Windows.
 */
static LONG bp_check(void)
{
    int (*volatile thumb)(int) = bp_thumb;
    mg_addr at = (mg_addr)(DWORD_PTR)bp_thumb & ~(mg_addr)1;
    ULONG_PTR args[3];
    PVOID handler = AddVectoredExceptionHandler(1, bp_handler);
    LONG lead = 0, k;
    DWORD code = 0;
    char list[48];
    size_t used = 0;
    bool gap = false;
    if (!handler) {
        mg_warn("host: hardware breakpoints not tried (no exception handler): taken to work");
        return BP_MAX;
    }
    list[0] = 0;
    for (k = 0; k < BP_MAX; k++) {
        int result;
        g_bp_hits = 0;
        g_bp_code = 0;
        g_bp_target = at;
        args[0] = at;
        args[1] = bp_control(at, true);
        args[2] = (ULONG_PTR)k;
        RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 3, args);
        result = thumb(1);
        g_bp_target = 0;
        if (!g_bp_hits || result != 4242) {
            args[1] = 0;
            RaiseException(EXCEPTION_MEGLER_SET_BREAKPOINT, 0, 3, args);
            gap = true;
            continue;
        }
        if (!code) code = g_bp_code;
        if (!gap) lead++;
        if (used + 4 < sizeof(list)) used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%ld", used ? " " : "", (long)k);
    }
    RemoveVectoredExceptionHandler(handler);
    if (lead) {
        mg_info("host: a hardware breakpoint stops a thread here (exception %08lx) in slots %s of %d: libraries that sum their own "
                "code are left as the file has them, %ld sites given breakpoints at most", (unsigned long)code, list, (int)BP_MAX,
                (long)lead);
        return lead;
    }
    mg_warn("host: a hardware breakpoint does not stop a thread here (in none of the first %d slots%s%s): libraries that sum "
            "their own code have their system calls and the thread-pointer reads that would take one patched as in any other "
            "library", (int)BP_MAX, used ? "; it does in " : "", list);
    return 0;
}
#else
bool mg_host_probe_breakpoints(char *out, size_t size)
{
    snprintf(out, size, "not probed on this processor");
    return false;
}
#endif

/* ------------------------------------------------------------------- misc */

#ifdef MG_WP81
/* The Phone ANGLE build has no EGL_KHR_fence_sync. Native D3D11
 * event queries order the same immediate context without glFinish.
 * Reuse one per texture while the ring lives. */
bool mg_phone_fence_submit(void *device, void **event, void *previous)
{
    ID3D11Device *d = (ID3D11Device *)device;
    ID3D11DeviceContext *ctx;
    if (!d) return false;
    if (!*event) {
        D3D11_QUERY_DESC desc = { D3D11_QUERY_EVENT, 0 };
        ID3D11Query *query = NULL;
        if (FAILED(ID3D11Device_CreateQuery(d, &desc, &query))) return false;
        *event = query;
    }
    ID3D11Device_GetImmediateContext(d, &ctx);
    // Submit this frame once, even if the preceding event is still pending.
    // The same flush advances both events on the immediate context.
    ID3D11Asynchronous *prior = (ID3D11Asynchronous *)previous;
    HRESULT hr = prior ? ID3D11DeviceContext_GetData(ctx, prior, NULL, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) : S_OK;
    ID3D11DeviceContext_End(ctx, (ID3D11Asynchronous *)*event);
    ID3D11DeviceContext_Flush(ctx);
    if (hr == S_FALSE) {
        const u64 start = mg_time_monotonic_ns();
        while ((hr = ID3D11DeviceContext_GetData(ctx, prior, NULL, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
            const u64 elapsed = mg_time_monotonic_ns() - start;
            if (elapsed >= 100000000ull) break;
            if (elapsed < 1000000ull) SwitchToThread();
            else Sleep(1);
        }
    }
    ID3D11DeviceContext_Release(ctx);
    return hr == S_OK;
}

void mg_phone_fence_free(void *event)
{
    if (event) ID3D11Query_Release((ID3D11Query *)event);
}
#endif

int mg_host_d3d11_feature_level(void *device)
{
    return device ? (int)ID3D11Device_GetFeatureLevel((ID3D11Device *)device) : 0;
}

int mg_host_d3d11_hardware_level(void)
{
    /* With no device asked for, Direct3D says the first level of the list the driver offers (S_FALSE) and makes nothing. A
       Windows that does not know 11_1 refuses a list with it (E_INVALIDARG): asked again without. */
    static const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                                D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1 };
    D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, (UINT)MG_COUNT(levels), D3D11_SDK_VERSION, NULL, &level, NULL);
    if (hr == E_INVALIDARG)
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels + 1, (UINT)MG_COUNT(levels) - 1, D3D11_SDK_VERSION, NULL, &level, NULL);
    return SUCCEEDED(hr) ? (int)level : 0;
}

u32 mg_host_d3d11_removed_reason(void *device)
{
    return device ? (u32)ID3D11Device_GetDeviceRemovedReason((ID3D11Device *)device) : 0;
}

bool mg_host_d3d11_options(void *device, bool *constant_buffer_offsets, bool *constant_buffer_partial_updates)
{
    D3D11_FEATURE_DATA_D3D11_OPTIONS o;
    memset(&o, 0, sizeof(o));
    if (!device || FAILED(ID3D11Device_CheckFeatureSupport((ID3D11Device *)device, D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof(o)))) return false;
    *constant_buffer_offsets = o.ConstantBufferOffsetting != FALSE;
    *constant_buffer_partial_updates = o.ConstantBufferPartialUpdate != FALSE;
    return true;
}

bool mg_host_address_space(u32 *free_mb, u32 *largest_free_mb, u32 *reserved_mb, u32 *committed_mb)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    u64 free_bytes = 0, largest = 0, reserved = 0, committed = 0;
    mg_addr at, end;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        if (info.State == MEM_FREE) {
            free_bytes += info.RegionSize;
            if (info.RegionSize > largest) largest = info.RegionSize;
        } else if (info.State == MEM_RESERVE) {
            reserved += info.RegionSize;
        } else {
            committed += info.RegionSize;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    *free_mb = (u32)(free_bytes >> 20);
    *largest_free_mb = (u32)(largest >> 20);
    *reserved_mb = (u32)(reserved >> 20);
    *committed_mb = (u32)(committed >> 20);
    return true;
}

/*
 * The addresses kept in reserve (mg_host.h): each at the top of the largest free stretch when it is taken -- the middle of the
 * space, between what Windows hands out from the bottom up and what the core puts at the top (mg_libc_mem.c, "the two ends"),
 * so that the stretch below it stays whole -- reserved, never committed, given back to an allocation that found no room.
 */
#define RESERVES 4
static struct {
    void *at;
    u32 mb;
} g_reserves[RESERVES];
static u32 g_reserve_count, g_reserve_mb;          /* wanted: how many, of what size */
static SRWLOCK g_reserve_lock = SRWLOCK_INIT;

/* The largest free stretch, where it is. */
static SIZE_T largest_free(mg_addr *where)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    mg_addr at, end;
    SIZE_T best = 0;
    *where = 0;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        if (info.State == MEM_FREE && info.RegionSize > best) {
            *where = (mg_addr)info.BaseAddress;
            best = info.RegionSize;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    return best;
}

/* One more reserve of `mb`, with the lock held: false where there is no slot or no free stretch three times its size. */
static bool reserve_take_locked(u32 mb, bool again)
{
    const size_t size = (size_t)mb << 20;
    mg_addr best = 0;
    SIZE_T best_size;
    void *p;
    int i;
    if (!mb || mb >= 1024) return false;
    for (i = 0; i < RESERVES && g_reserves[i].at; i++) { }
    if (i == RESERVES) return false;
    best_size = largest_free(&best);
    if (best_size < (SIZE_T)size * 3) return false;
    p = valloc((void *)((best + best_size - size) & ~(mg_addr)0xFFFF), size, MEM_RESERVE, PAGE_READWRITE);
    if (!p) return false;
    g_reserves[i].at = p;
    g_reserves[i].mb = mb;
    mg_info("host: %u MB of addresses kept in reserve%s at %p, at the top of the largest free stretch (%u MB): given to an allocation that "
            "finds no room, and it is tried again there (the flag no-address-reserve keeps none)", (unsigned)mb, again ? " again" : "", p,
            (unsigned)(best_size >> 20));
    return true;
}

void mg_host_reserve_want(u32 count, u32 mb)
{
    AcquireSRWLockExclusive(&g_reserve_lock);
    g_reserve_count = count > RESERVES ? RESERVES : count;
    g_reserve_mb = mb;
    ReleaseSRWLockExclusive(&g_reserve_lock);
}

u32 mg_host_reserve_refill(void)
{
    static bool given_once;
    u32 held = 0, taken = 0;
    int i;
    AcquireSRWLockExclusive(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++) held += g_reserves[i].at != NULL;
    while (held + taken < g_reserve_count && reserve_take_locked(g_reserve_mb, given_once)) taken++;
    given_once = true;
    ReleaseSRWLockExclusive(&g_reserve_lock);
    return taken;
}

bool mg_host_reserve_take(u32 mb)
{
    bool ok;
    AcquireSRWLockExclusive(&g_reserve_lock);
    ok = reserve_take_locked(mb, false);
    ReleaseSRWLockExclusive(&g_reserve_lock);
    return ok;
}

bool mg_host_reserve_free_for(u64 bytes, const char *why)
{
    u32 free_mb = 0, largest = 0, reserved = 0, committed = 0, left = 0, mb = 0;
    const u32 want = (u32)((bytes + ((u64)8 << 20) + ((u64)8 << 20) - 1) >> 23) * 8;   /* its size and 8 MB, in 8 MB steps */
    int i, pick = -1;
    void *p = NULL;
    AcquireSRWLockExclusive(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at && ((u64)g_reserves[i].mb << 20) >= bytes && (pick < 0 || g_reserves[i].mb < g_reserves[pick].mb)) pick = i;
    /* (The reserves taken from now on hold an allocation of that size, whether one was given or not.) */
    if (g_reserve_count && want > g_reserve_mb && want < 1024) g_reserve_mb = want;
    if (pick >= 0) {
        p = g_reserves[pick].at;
        mb = g_reserves[pick].mb;
        VirtualFree(p, 0, MEM_RELEASE);
        g_reserves[pick].at = NULL;
        g_reserves[pick].mb = 0;
    }
    for (i = 0; i < RESERVES; i++) left += g_reserves[i].mb;
    ReleaseSRWLockExclusive(&g_reserve_lock);
    if (!p) return false;
    mg_host_address_space(&free_mb, &largest, &reserved, &committed);
    mg_info("host: %u MB of addresses kept in reserve given back for %s (%llu KB): %u MB free now, the largest stretch %u MB; %u MB still kept",
            (unsigned)mb, why ? why : "an allocation", (unsigned long long)(bytes >> 10), (unsigned)free_mb, (unsigned)largest, (unsigned)left);
    return true;
}

void *mg_host_reserve_carve(u64 bytes, const char *why)
{
    const u64 size = (bytes + 0xFFFF) & ~(u64)0xFFFF;
    const u32 want = (u32)((bytes + ((u64)8 << 20) + ((u64)8 << 20) - 1) >> 23) * 8;
    u32 mb = 0, rest_mb = 0, left = 0;
    int i, pick = -1;
    u8 *at = NULL, *p = NULL;
    if (!bytes) return NULL;
    AcquireSRWLockExclusive(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at && ((u64)g_reserves[i].mb << 20) >= size && (pick < 0 || g_reserves[i].mb < g_reserves[pick].mb)) pick = i;
    if (g_reserve_count && want > g_reserve_mb && want < 1024) g_reserve_mb = want;
    if (pick >= 0) {
        at = (u8 *)g_reserves[pick].at;
        mb = g_reserves[pick].mb;
        VirtualFree(at, 0, MEM_RELEASE);
        g_reserves[pick].at = NULL;
        g_reserves[pick].mb = 0;
        /* The block at its top, the whole megabytes below it a reserve again; another thread may take the place between. */
        p = (u8 *)valloc(at + ((size_t)mb << 20) - (size_t)size, (size_t)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        rest_mb = (u32)((((u64)mb << 20) - size) >> 20);
        if (p && rest_mb && valloc(at, (size_t)rest_mb << 20, MEM_RESERVE, PAGE_READWRITE)) {
            g_reserves[pick].at = at;
            g_reserves[pick].mb = rest_mb;
        } else {
            rest_mb = 0;
        }
    }
    for (i = 0; i < RESERVES; i++) left += g_reserves[i].mb;
    ReleaseSRWLockExclusive(&g_reserve_lock);
    if (!at) return NULL;
    if (p)
        mg_info("host: %u MB of addresses kept in reserve given to %s (%llu KB), at its top: %u MB of it kept in reserve still, %u MB in all",
                (unsigned)mb, why ? why : "an allocation", (unsigned long long)(bytes >> 10), (unsigned)rest_mb, (unsigned)left);
    else
        mg_info("host: %u MB of addresses kept in reserve given back for %s (%llu KB), its place taken before the block was made there; "
                "%u MB still kept", (unsigned)mb, why ? why : "an allocation", (unsigned long long)(bytes >> 10), (unsigned)left);
    return p;
}

u32 mg_host_reserve_held(u32 *count)
{
    u32 mb = 0, n = 0;
    int i;
    AcquireSRWLockShared(&g_reserve_lock);
    for (i = 0; i < RESERVES; i++)
        if (g_reserves[i].at) {
            mb += g_reserves[i].mb;
            n++;
        }
    ReleaseSRWLockShared(&g_reserve_lock);
    if (count) *count = n;
    return mb;
}

/* Whether `base` is one of them (the address map names it). */
static bool reserve_at(const void *base)
{
    bool found = false;
    int i;
    AcquireSRWLockShared(&g_reserve_lock);
    for (i = 0; i < RESERVES && !found; i++) found = base && g_reserves[i].at == base;
    ReleaseSRWLockShared(&g_reserve_lock);
    return found;
}

/* A private allocation's owner counted in its size's entry of the census: the first few owners each by name, the rest as none. */
#define CENSUS_OWNERS 6
typedef struct census_size {
    u32 kb, count;
    struct { const char *whose; u32 count; } by[CENSUS_OWNERS];
} census_size;

static void census_owner(census_size *s, const char *whose)
{
    int i;
    for (i = 0; i < CENSUS_OWNERS && s->by[i].count && s->by[i].whose != whose; i++) {}
    if (i == CENSUS_OWNERS) return;
    s->by[i].whose = whose;
    s->by[i].count++;
}

/*
 * Memory mapped write-combined or uncached (PAGE_WRITECOMBINE, PAGE_NOCACHE) that no owner the core knows has: what a graphics
 * driver maps for the processor of the buffers it makes, the kernel's allocations of Mesa's core (D3DKMTCreateAllocation2) and
 * Direct3D's among them where the driver maps them so -- said apart from the rest of the private memory ("others") in the census
 * and on the address map, to see on a phone how much of the addresses they hold.
 */
static const char k_combined[] = "write-combined (a graphics driver's)";

bool mg_host_address_census(mg_host_address_kinds *k, mg_address_whose_fn whose)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    u64 free_bytes = 0, largest = 0, reserved_all = 0, committed_all = 0;
    u64 images = 0, views = 0, priv = 0, priv_reserved = 0, current = 0, current_reserved = 0, others_1mb_reserved = 0;
    void *base = NULL;
    bool guarded = false, combined = false;
    /* The private allocations by size (64 KB steps), how many of each, and whose. */
    census_size seen[96];
    int nseen = 0, i, j, o;
    mg_addr at, end;
    memset(k, 0, sizeof(*k));
    memset(seen, 0, sizeof(seen));
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    for (;;) {
        bool more = at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize;
        /* An allocation of private memory ends where the next region is not of it. */
        if (base && (!more || info.Type != MEM_PRIVATE || info.State == MEM_FREE || info.AllocationBase != base)) {
            u32 kb = (u32)(((current + 0xFFFF) & ~(u64)0xFFFF) >> 10);
            const char *owner = whose ? whose(base, (size_t)current) : NULL;
            /* (A guard page in it and no owner the core knows: a thread's stack, which Windows hands out a page at a time.) */
            if (!owner && guarded) owner = "thread stacks";
            /* (Write-combined or uncached, and no owner the core knows: memory a graphics driver maps for the processor, k_combined.) */
            if (!owner && combined) owner = k_combined;
            /* (One of exactly 1 MB that no one has: the segment heap's segments, where it is the process's heap.) */
            if (!owner && current == ((u64)1 << 20)) {
                k->others_1mb++;
                others_1mb_reserved += current_reserved;
            }
            for (i = 0; i < nseen && seen[i].kb != kb; i++) {}
            if (i == nseen && nseen < (int)MG_COUNT(seen)) seen[nseen++].kb = kb;
            if (i < nseen) {
                seen[i].count++;
                census_owner(&seen[i], owner);
            }
            base = NULL;
            current = 0;
            current_reserved = 0;
            guarded = false;
            combined = false;
        }
        if (!more) break;
        if (info.State == MEM_FREE) {
            free_bytes += info.RegionSize;
            if (info.RegionSize > largest) largest = info.RegionSize;
        } else if (info.State == MEM_RESERVE) {
            reserved_all += info.RegionSize;
        } else {
            committed_all += info.RegionSize;
        }
        if (info.State == MEM_COMMIT) {
            if (info.Type == MEM_IMAGE) images += info.RegionSize;
            else if (info.Type == MEM_MAPPED) views += info.RegionSize;
            else priv += info.RegionSize;
        } else if (info.State == MEM_RESERVE && info.Type == MEM_PRIVATE) {
            priv_reserved += info.RegionSize;
        }
        if (info.State != MEM_FREE && info.Type == MEM_PRIVATE) {
            base = info.AllocationBase;
            current += info.RegionSize;
            if (info.State == MEM_RESERVE) current_reserved += info.RegionSize;
            if (info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD)) guarded = true;
            if (((info.AllocationProtect | info.Protect) & (PAGE_WRITECOMBINE | PAGE_NOCACHE))) combined = true;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    k->images_mb = (u32)(images >> 20);
    k->views_mb = (u32)(views >> 20);
    k->private_mb = (u32)(priv >> 20);
    k->private_reserved_mb = (u32)(priv_reserved >> 20);
    k->has_space = true;
    k->free_mb = (u32)(free_bytes >> 20);
    k->largest_free_mb = (u32)(largest >> 20);
    k->reserved_mb = (u32)(reserved_all >> 20);
    k->committed_mb = (u32)(committed_all >> 20);
    k->others_1mb_reserved_mb = (u32)(others_1mb_reserved >> 20);
    /* The four sizes that hold the most, and of each the owners with the most of them (none named: NULL, said as "others"). */
    for (j = 0; j < 4 && nseen; j++) {
        int best = -1;
        for (i = 0; i < nseen; i++)
            if (seen[i].count && (best < 0 || (u64)seen[i].kb * seen[i].count > (u64)seen[best].kb * seen[best].count)) best = i;
        if (best < 0) break;
        k->sizes[j].kb = seen[best].kb;
        k->sizes[j].count = seen[best].count;
        for (o = 0; o < MG_ADDRESS_OWNERS; o++) {
            int top = -1, b;
            for (b = 0; b < CENSUS_OWNERS; b++)
                if (seen[best].by[b].count && (top < 0 || seen[best].by[b].count > seen[best].by[top].count)) top = b;
            if (top < 0) break;
            k->sizes[j].by[o].whose = seen[best].by[top].whose;
            k->sizes[j].by[o].count = seen[best].by[top].count;
            seen[best].by[top].count = 0;
        }
        seen[best].count = 0;
        k->nsizes = j + 1;
    }
    return true;
}

u64 mg_host_reserved_in(const void *base, size_t size)
{
    MEMORY_BASIC_INFORMATION info;
    mg_addr at = (mg_addr)base, end = (mg_addr)base + size;
    u64 n = 0;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        mg_addr lo = (mg_addr)info.BaseAddress, hi = lo + (mg_addr)info.RegionSize;
        if (lo < at) lo = at;
        if (hi > end) hi = end;
        if (info.State == MEM_RESERVE && hi > lo) n += hi - lo;
        at = (mg_addr)info.BaseAddress + (mg_addr)info.RegionSize;
    }
    return n;
}

bool mg_host_free_stretches(u32 *mb, int n)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    mg_addr at, end;
    int i, k;
    for (i = 0; i < n; i++) mb[i] = 0;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    while (at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize) {
        u32 size = (u32)(info.RegionSize >> 20);
        if (info.State == MEM_FREE && n > 0 && size > mb[n - 1]) {
            /* In its place among the largest so far. */
            for (k = n - 1; k > 0 && mb[k - 1] < size; k--) mb[k] = mb[k - 1];
            mb[k] = size;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    return true;
}

/*
 * The address space as a map, in the log: where the free stretches are and what lies between them. The counts alone
 * ("the largest stretch 12 MB" of 280 free, Chrome in Speedometer, 0.1.0.799) do not say what cut the space up, nor so
 * where what is made next should go; this does. Allocations side by side of one owner are one run ("+12.0 libchrome.so's
 * mappings x48": 48 allocations, 12 MB in all), each run with the address it starts at, and the free stretches between.
 * Said where an allocation found no room (ld's library, Direct3D's texture) at most once in 30 seconds and six times in a
 * process, and under the flag address-map with the memory lines once a minute (drivers/mg_java.c). Owners as the census
 * names them (mg_host_set_address_whose); a view or private memory no one of the core's made is "views" or "others".
 */
static mg_address_whose_fn g_map_whose;
static volatile i32 g_maps_said;
static volatile LONG64 g_map_said_at;

void mg_host_set_address_whose(mg_address_whose_fn whose) { g_map_whose = whose; }

typedef struct map_run {
    mg_addr at;
    u64 size;
    const char *label;
    u32 count;
} map_run;

static const char *map_label(DWORD type, void *base, u64 size, bool guarded, bool combined)
{
    const char *owner = g_map_whose && type != MEM_IMAGE ? g_map_whose(base, (size_t)size) : NULL;
    if (reserve_at(base)) return "the addresses kept in reserve";
    if (owner) return owner;
    if (type == MEM_IMAGE) return "DLLs";
    if (type == MEM_MAPPED) return "views";
    return guarded ? "thread stacks" : combined ? k_combined : "others";
}

void mg_host_address_map(const char *why, bool always)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    map_run *runs;
    int nruns = 0, max = 4096, i, holes[6] = { 0, 0, 0, 0, 0, 0 };
    u64 free_bytes = 0, current = 0;
    void *base = NULL;
    DWORD type = 0;
    bool guarded = false, combined = false;
    mg_addr at, end;
    /* (Each line with its "addresses:   " within the log's 1024 characters, mg_logv: at 1100 the end of each was cut off.) */
    char line[1000];
    size_t used;
    if (!always) {
        const LONG64 now = (LONG64)GetTickCount64(), last = g_map_said_at;
        if ((last && now - last < 30000) || mg_atomic_add(&g_maps_said, 1) > 6) return;
        g_map_said_at = now;
    }
    runs = (map_run *)calloc((size_t)max, sizeof(*runs));
    if (!runs) return;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    for (;;) {
        bool more = at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize;
        const char *label = NULL;
        mg_addr start = 0;
        u64 size = 0;
        /* An allocation ends where the next region is not of it; a free region is a run of its own kind. */
        if (base && (!more || info.State == MEM_FREE || info.AllocationBase != base)) {
            label = map_label(type, base, current, guarded, combined);
            start = (mg_addr)base;
            size = current;
            base = NULL;
            current = 0;
            guarded = false;
            combined = false;
        }
        if (label) {
            if (nruns && runs[nruns - 1].label == label && runs[nruns - 1].at + runs[nruns - 1].size == start) {
                runs[nruns - 1].size += size;
                runs[nruns - 1].count++;
            } else if (nruns < max) {
                runs[nruns].at = start;
                runs[nruns].size = size;
                runs[nruns].label = label;
                runs[nruns].count = 1;
                nruns++;
            }
        }
        if (!more) break;
        if (info.State == MEM_FREE) {
            const u64 mb = info.RegionSize >> 20;
            free_bytes += info.RegionSize;
            holes[mb < 1 ? 0 : mb < 4 ? 1 : mb < 16 ? 2 : mb < 64 ? 3 : mb < 256 ? 4 : 5]++;
            if (info.RegionSize >= 65536 && nruns < max) {
                runs[nruns].at = (mg_addr)info.BaseAddress;
                runs[nruns].size = info.RegionSize;
                runs[nruns].label = NULL;
                runs[nruns].count = 1;
                nruns++;
            }
        } else {
            if (!base) {
                base = info.AllocationBase;
                type = info.Type;
            }
            current += info.RegionSize;
            if (info.State == MEM_COMMIT && (info.Protect & PAGE_GUARD)) guarded = true;
            if (((info.AllocationProtect | info.Protect) & (PAGE_WRITECOMBINE | PAGE_NOCACHE))) combined = true;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    mg_info("addresses, %s: %u MB free in holes of <1 MB %d, 1-4 MB %d, 4-16 MB %d, 16-64 MB %d, 64-256 MB %d, more %d; the map, from "
            "the bottom up (address, MB, whose; \"free\" a stretch no one has, xN allocations side by side):", why ? why : "asked for",
            (unsigned)(free_bytes >> 20), holes[0], holes[1], holes[2], holes[3], holes[4], holes[5]);
    line[0] = 0;
    used = 0;
    for (i = 0; i < nruns; i++) {
        char item[160];
        const double mb = (double)runs[i].size / 1048576.0;
        if (runs[i].label)
            snprintf(item, sizeof(item), "%s%08llx %.1f %s", used ? "; " : "", (unsigned long long)runs[i].at, mb, runs[i].label);
        else
            snprintf(item, sizeof(item), "%s%08llx %.1f free", used ? "; " : "", (unsigned long long)runs[i].at, mb);
        if (runs[i].label && runs[i].count > 1) {
            size_t n = strlen(item);
            snprintf(item + n, sizeof(item) - n, " x%u", (unsigned)runs[i].count);
        }
        if (used + strlen(item) >= sizeof(line) - 1) {
            mg_info("addresses:   %s", line);
            line[0] = 0;
            used = 0;
            if (item[0] == ';') memmove(item, item + 2, strlen(item + 2) + 1);
        }
        memcpy(line + used, item, strlen(item) + 1);
        used += strlen(item);
    }
    if (used) mg_info("addresses:   %s", line);
    if (nruns == max) mg_info("addresses:   (the map ends here: more than %d runs)", max);
    free(runs);
}

/* (Spelled out: the library that holds DXGI's interface ids is not among those the app links.) */
static const GUID g_iid_dxgi_device = { 0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c } };
static const GUID g_iid_dxgi_adapter3 = { 0x645967a4, 0x1392, 0x4310, { 0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd } };

u64 mg_host_combined_bytes(u32 *count)
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO si;
    mg_addr at, end;
    void *base = NULL;
    u64 bytes = 0, current = 0;
    u32 n = 0;
    bool combined = false;
    GetNativeSystemInfo(&si);
    at = (mg_addr)si.lpMinimumApplicationAddress;
    end = (mg_addr)si.lpMaximumApplicationAddress;
    for (;;) {
        bool more = at < end && VirtualQuery((LPCVOID)at, &info, sizeof(info)) == sizeof(info) && info.RegionSize;
        /* (An allocation ends where the next region is not of it: counted whole where any of it is write-combined, as the census has it.) */
        if (base && (!more || info.Type != MEM_PRIVATE || info.State == MEM_FREE || info.AllocationBase != base)) {
            if (combined) {
                bytes += current;
                n++;
            }
            base = NULL;
            current = 0;
            combined = false;
        }
        if (!more) break;
        if (info.State != MEM_FREE && info.Type == MEM_PRIVATE) {
            base = info.AllocationBase;
            current += info.RegionSize;
            if ((info.AllocationProtect | info.Protect) & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) combined = true;
        }
        at = (mg_addr)info.BaseAddress + info.RegionSize;
    }
    if (count) *count = n;
    return bytes;
}

bool mg_host_gpu_memory(void *device, u32 *budget_mb, u32 *used_mb)
{
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIAdapter3 *adapter3 = NULL;
    DXGI_QUERY_VIDEO_MEMORY_INFO info;
    bool ok = false;
    if (!device) return false;
    memset(&info, 0, sizeof(info));
    if (SUCCEEDED(ID3D11Device_QueryInterface((ID3D11Device *)device, &g_iid_dxgi_device, (void **)&dxgi)) && dxgi &&
        SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &adapter)) && adapter &&
        SUCCEEDED(IDXGIAdapter_QueryInterface(adapter, &g_iid_dxgi_adapter3, (void **)&adapter3)) && adapter3 &&
        SUCCEEDED(IDXGIAdapter3_QueryVideoMemoryInfo(adapter3, 0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
        *budget_mb = (u32)(info.Budget >> 20);
        *used_mb = (u32)(info.CurrentUsage >> 20);
        ok = true;
    }
    if (adapter3) IDXGIAdapter3_Release(adapter3);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi) IDXGIDevice_Release(dxgi);
    return ok;
}

bool mg_host_gpu_adapter(char *name, size_t size, u32 *vendor)
{
    ID3D11Device *device = NULL;
    IDXGIDevice *dxgi = NULL;
    IDXGIAdapter *adapter = NULL;
    DXGI_ADAPTER_DESC desc;
    bool ok = false;
    if (size) name[0] = 0;
    *vendor = 0;
    memset(&desc, 0, sizeof(desc));
    if (SUCCEEDED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &device, NULL, NULL)) && device &&
        SUCCEEDED(ID3D11Device_QueryInterface(device, &g_iid_dxgi_device, (void **)&dxgi)) && dxgi && SUCCEEDED(IDXGIDevice_GetAdapter(dxgi, &adapter)) &&
        adapter && SUCCEEDED(IDXGIAdapter_GetDesc(adapter, &desc))) {
        if (size) WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, (int)size, NULL, NULL);
        if (size) name[size - 1] = 0;
        *vendor = (u32)desc.VendorId;
        ok = true;
    }
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi) IDXGIDevice_Release(dxgi);
    if (device) ID3D11Device_Release(device);
    return ok;
}

/* ID3D11Multithread (d3d11_4.h, Windows 10 1703; the same id as ID3D10Multithread), declared here: only its lock is needed. */
static const GUID g_iid_d3d11_device = { 0xdb6f6ddb, 0xac77, 0x4e88, { 0x82, 0x53, 0x81, 0x9d, 0xf9, 0xbb, 0xf1, 0x40 } };
static const GUID g_iid_multithread = { 0x9b7e4e00, 0x342c, 0x4106, { 0xa1, 0x9f, 0x4f, 0x27, 0x04, 0xf6, 0x89, 0xf0 } };
typedef struct mt_vtbl {
    HRESULT(STDMETHODCALLTYPE *QueryInterface)(void *, REFIID, void **);
    ULONG(STDMETHODCALLTYPE *AddRef)(void *);
    ULONG(STDMETHODCALLTYPE *Release)(void *);
    void(STDMETHODCALLTYPE *Enter)(void *);
    void(STDMETHODCALLTYPE *Leave)(void *);
    BOOL(STDMETHODCALLTYPE *SetMultithreadProtected)(void *, BOOL);
    BOOL(STDMETHODCALLTYPE *GetMultithreadProtected)(void *);
} mt_vtbl;
typedef struct mt_object {
    const mt_vtbl *v;
} mt_object;

bool mg_host_keyed_mutex(void *mutex, bool acquire, u32 ms)
{
    IDXGIKeyedMutex *km = (IDXGIKeyedMutex *)mutex;
    ID3D11Device *device = NULL;
    mt_object *mt = NULL;
    HRESULT hr;
    if (!km) return false;
    if (SUCCEEDED(IDXGIKeyedMutex_GetDevice(km, &g_iid_d3d11_device, (void **)&device)) && device &&
        SUCCEEDED(ID3D11Device_QueryInterface(device, &g_iid_multithread, (void **)&mt)) && mt) {
        if (!mt->v->GetMultithreadProtected(mt)) mt->v->SetMultithreadProtected(mt, TRUE);
        mt->v->Enter(mt);
    }
    hr = acquire ? IDXGIKeyedMutex_AcquireSync(km, 0, ms) : IDXGIKeyedMutex_ReleaseSync(km, 0);
    if (mt) {
        mt->v->Leave(mt);
        mt->v->Release(mt);
    }
    if (device) ID3D11Device_Release(device);
    return hr == S_OK;
}

void mg_random(void *buf, size_t n)
{
    if (BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        size_t i;
        u64 x = mg_time_monotonic_ns() ^ ((u64)GetCurrentThreadId() << 32);
        for (i = 0; i < n; i++) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            ((u8 *)buf)[i] = (u8)x;
        }
    }
}

void mg_host_print(const char *line)
{
    /*
     * To a debugger, when one is attached. OutputDebugStringA raises an exception and catches it, for every line: with no
     * debugger that reaches nobody and costs a dispatch, and on the phone the dispatch itself faulted in ntdll (an access
     * at 80000002) on a thread of urent's WebView, inside the log's lock, which stood every other thread still.
     */
    if (IsDebuggerPresent()) {
        OutputDebugStringA(line);
        OutputDebugStringA("\n");
    }
#if !MG_UWP
    fputs(line, stderr);
    fputc('\n', stderr);
#endif
}

const char *mg_host_name(void)
{
#if defined(_M_ARM)
    return "win32-arm";
#elif defined(_M_X64)
    return "win32-x64";
#elif defined(_M_ARM64)
    return "win32-arm64";
#elif defined(_M_IX86)
    return "win32-x86";
#else
    return "win32";
#endif
}

#endif /* _WIN32 */
