/*
 * The runtime's heap: the memory every object lives in (alloc_raw, mg_dvm_object.c). It is the runtime's own rather than
 * the C library's, so that the collector (docs/JAVA.md, "The collector") can tell a word that points into an object from
 * any other word, keep mark bits beside the objects instead of in them, and free them.
 *
 * Small objects, up to 2 KB, are cells in blocks of 64 KB. Each block holds one size class, and keeps a bitmap of the
 * cells in use, a bitmap of marks, a free list and how far it has handed out cells from its start. Blocks come sixteen at a
 * time in arenas of 1 MB from the host. Large objects are one allocation each from the C heap, kept in an array sorted by
 * address. An address's arena is found from a table of the megabytes of addresses (g_arena_starting), a large object by
 * binary search.
 *
 * A block a collection leaves empty is a spare one; past the first SPARE_COMMITTED of them, a spare block's memory after
 * its first page (which has its header, all that the lists and the collector read of a spare block) is given back to the
 * host, and committed again, zero, when the block is given a class. The arenas stayed committed whole before, at the most
 * the heap had ever had: 350 MB in Play Store with Google Play services, which a collection had brought down to 200.
 * Blocks are handed out lowest first (the lists a sweep makes), so that what lives gathers low and the arenas high up
 * empty; an arena left empty past what the next collection's budget wants is given back whole, its addresses too
 * (mg_dvm_heap_trim). The addresses stayed taken before, at the most the heap had ever had: 565 MB of WhatsApp's 2 GB for
 * some 95 MB that lived, until its process could not get a megabyte more (HP Elite x3, 0.1.0.671).
 *
 * What never moves (string constants, Class objects, the objects of classes that never move: mg_dvm_heap_alloc_fixed) is
 * made in arenas of its own, the fixed space, which the compaction never empties and mg_dvm_heap_trim never gives back.
 *
 * One lock covers it all. The collector takes it before it stops the other threads, so no thread can be stopped halfway
 * through the lists.
 */
#include "mg_dvm_internal.h"
#include "../mg_core.h"

#include <stdio.h>

#define BLOCK_SIZE 65536u
#define ARENA_BLOCKS 16u
#define ARENA_SIZE (BLOCK_SIZE * ARENA_BLOCKS)
#define BLOCK_MAGIC 0x4B4C4248u        /* "HBLK" */
#define MAX_SMALL 2048u
#define MAX_CELLS (BLOCK_SIZE / 16u)
#define BITMAP_WORDS (MAX_CELLS / 32u)

/* The sizes a cell can have, in bytes: finer where objects are many. */
static const u16 k_classes[] = { 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 640, 768, 896, 1024, 1280, 1536, 2048 };
#define NCLASSES ((int)(sizeof(k_classes) / sizeof(k_classes[0])))

typedef struct free_cell {
    struct free_cell *next;
} free_cell;

typedef struct block {
    u32 magic;
    i32 cls;                           /* index into k_classes; -1: not in use yet */
    u32 cell, ncells, used, bump;      /* bytes a cell, cells it holds, cells in use, cells handed out from the start */
    u32 recip;                         /* 2^32 / cell, rounded up: a cell's index without a division (cell_index) */
    u8 *first;                         /* the first cell */
    free_cell *free;                   /* cells given back, to hand out again */
    u32 nfree;                         /* how many (the compaction's plan counts what a block can still hand out) */
    bool bare;                         /* a spare block whose memory past its first page went back to the host */
    bool unwatched;                    /* its arena's pages are not watched for writes: every page counts as written (add_arena) */
    /* The compaction's (below): its arena is to be emptied; something holds an object of it where no reference is rewritten. */
    bool evac, pinned;
    /* Of an arena of the space for objects that never move (mg_dvm_heap_alloc_fixed): nothing else is made there. */
    bool fixed;
    /* The first block's: its arena is in one of the smaller free stretches, not where Windows would have put it (add_arena). */
    bool fitted;
    u8 pin_why;
    struct block *next;                /* the next block of the same class that has room */
    u32 inuse[BITMAP_WORDS];
    /*
     * The marks, BITMAP_WORDS of them, in memory of the arena's own outside its pages (add_arena): the collector writes them
     * while it marks alongside the app, and a page of the arena written then is one it looks at again (the write watch).
     */
    u32 *mark;
} block;
#define MARK_BYTES (BITMAP_WORDS * sizeof(u32))

typedef struct large {
    u8 *start;
    size_t size;
    volatile i32 mark;
} large;

static mg_lock g_heap_lock = MG_LOCK_NAMED("the Java heap's lock");
/*
 * The list of large objects, for the collector's threads that mark while the app makes them (mg_dvm_heap_alloc_black):
 * held over a lookup and its mark, and over an insertion, which moves the list's entries and may move the list.
 */
static mg_lock g_large_lock = MG_LOCK_NAMED("the large objects' lock");
/* New objects are made marked: the collector is marking alongside the app, and what is made meanwhile lives. */
static volatile i32 g_black;
/* Whether every arena's pages are watched for writes (mg_mem_alloc_watched), and whether that was tried. */
static bool g_watch, g_watch_tried;
/* Every page is taken for written until the next watch_restart: a watch was started again for pages not looked at (mg_dvm_heap_all_written). */
static volatile bool g_all_written;
static u8 **g_arenas;                  /* sorted by address */
static u32 g_narenas, g_arenas_cap;
static block *g_spare;                 /* blocks of arenas not yet given a class */
static block *g_room[NCLASSES];        /* per class: blocks that may have room, the one in use first */
/*
 * The same for the space of objects that never move (mg_dvm_heap_alloc_fixed): arenas of their own, so that what never moves
 * -- string constants, Class objects, reflection's members, Threads -- keeps no arena of the others from being emptied by
 * the compaction. Those were everywhere: a string constant is made when code first runs it, a Class object when first asked
 * for, all through an app's life, and the data app's compactions found 36 to 48 blocks of the arenas they chose fixed so.
 */
static block *g_spare_fixed;
static block *g_room_fixed[NCLASSES];
static large *g_large;                 /* sorted by start */
static u32 g_nlarge, g_large_cap;
static u8 g_class_of[MAX_SMALL / 16 + 1];
static volatile i32 g_classes_ready;
static u64 g_small_bytes, g_large_bytes, g_reserved, g_bare;
/* Arenas given back to the host so far (mg_dvm_heap_trim); bytes made marked since the collector last turned that on. */
static u32 g_released;
/* The arenas now in the smaller free stretches (add_arena), and whether arenas go there (-1: not asked yet; the flag arenas-low: no). */
static u32 g_fitted;
static i32 g_fit = -1;
static u64 g_black_bytes;
/* Spare blocks kept committed, ready for the next classes asked for (8 MB); the others' memory goes back (see the top). */
#ifdef MG_WP81
#define SPARE_COMMITTED 48u /* 3 MiB on Phone 8.1 */
#else
#define SPARE_COMMITTED 128u
#endif
static u32 g_objects;                  /* cells in use and large objects */
/* No mark is set: from a sweep, which clears every block's as it goes, until a marking starts (mg_dvm_heap_clear_marks). */
static bool g_marks_clear = true;
static mg_addr g_lo = ~(mg_addr)0, g_hi;   /* every object lies in [g_lo, g_hi) */

/*
 * Which arena an address is in, without a search: the arena that starts in each megabyte of 32-bit addresses (an arena is
 * a megabyte long, so no two start in the same one), and an address is in the one that starts in its own megabyte, below
 * it, or in the one that starts in the megabyte before. The collector asks for every reference it follows and every word
 * of the stacks it scans; the binary search over Yandex Maps' 160 arenas took eight steps each time.
 *
 * A 64-bit process has the same of its first 256 TB (more than Windows gives one, 128 TB), in parts of 16 GB of addresses
 * made as an arena first starts in one and never given back (128 KB of slots each; x64 and ARM64 Windows put the heap at
 * 0x1xx'xxxx'xxxx and up). Such a host searched the sorted list of arenas instead -- without a lock, as the collector's
 * threads look up what they mark while the app runs -- and add_arena shifts that list's entries up to put a new arena in:
 * until the list's length grew, the highest arena was past it, its objects taken for no objects, not marked, and freed
 * while still held (the stops' test, mg_dvm_tests_gc.c test_gc_stops_heap: an array of a row; the parallel test: 0xDB
 * read through a freed array; the Windows and x64 suites, one run in a few). An arena no table has (a part with no memory
 * to be made, or addresses past what the table covers) is searched for as before (g_arenas_high).
 */
#define ARENA_SHIFT 20
_Static_assert(ARENA_SIZE == 1u << ARENA_SHIFT, "an arena is a megabyte");
#if UINTPTR_MAX > 0xFFFFFFFFu
#define START_BITS 48u                 /* the addresses the table covers */
#define PART_SHIFT 14u                 /* megabytes to a part */
static u8 **volatile g_start_parts[1u << (START_BITS - ARENA_SHIFT - PART_SHIFT)];
#else
static u8 *g_arena_starting[1u << (32 - ARENA_SHIFT)];
#endif
static bool g_arenas_high;

/*
 * The slot of the arena that starts in megabyte `m` of addresses; NULL where the table has none for it: past what it
 * covers, or (64-bit) its part not made yet -- made here when `make` (add_arena, with the heap's lock held), and NULL where
 * there is no memory for it. Read without a lock: a part is whole before it is put in, and a slot is a word.
 */
static inline u8 **start_slot(u64 m, bool make)
{
#if UINTPTR_MAX > 0xFFFFFFFFu
    u8 **part;
    if (m >> (START_BITS - ARENA_SHIFT)) return NULL;
    part = g_start_parts[m >> PART_SHIFT];
    if (!part && make) {
        part = (u8 **)calloc((size_t)1 << PART_SHIFT, sizeof(*part));
        if (!part) return NULL;
        mg_atomic_cas_ptr((void *volatile *)&g_start_parts[m >> PART_SHIFT], NULL, part);
    }
    return part ? &part[m & ((1u << PART_SHIFT) - 1)] : NULL;
#else
    (void)make;
    return m >> (32 - ARENA_SHIFT) ? NULL : &g_arena_starting[m];
#endif
}

static void widen(mg_addr start, size_t size)
{
    if (start < g_lo) g_lo = start;
    if (start + size > g_hi) g_hi = start + size;
}

void mg_dvm_heap_lock(void) { mg_lock_acquire(&g_heap_lock); }
void mg_dvm_heap_unlock(void) { mg_lock_release(&g_heap_lock); }

static void classes_init(void)
{
    u32 s;
    int c = 0;
    for (s = 0; s <= MAX_SMALL / 16; s++) {
        while (c < NCLASSES - 1 && k_classes[c] < s * 16) c++;
        g_class_of[s] = (u8)c;
    }
    mg_atomic_xchg(&g_classes_ready, 1);
}

/*
 * Where an arena goes, on a 32-bit host: at the bottom of the smallest free stretch that holds it, the largest left out
 * (mg_mem_alloc_fit), and where Windows puts it only when nothing smaller holds it. Windows takes the lowest free range,
 * and once the bottom of the space was full that was the largest free stretch, from below: Facebook's 182 arenas helped
 * bring it from 790 MB to 75 in two minutes of its feed (HP Elite x3, 0.1.0.878), while 256 MB lay free in stretches of 1
 * to 16 MB higher up, between the system's DLLs and in the DEX files' views, where no allocation of a megabyte went. An
 * arena is the allocation that fits those best: a megabyte, made once and kept. The flag arenas-low puts them where
 * Windows does, as before, to compare.
 */
static u8 *arena_fitted(bool watched)
{
    if (g_fit < 0) g_fit = mg_flag("arenas-low") ? 0 : 1;
    return g_fit ? (u8 *)mg_mem_alloc_fit(ARENA_SIZE, watched) : NULL;
}

/* A new arena: its blocks to the spare list (the fixed space's), its address into the sorted list. False when the host had no memory. */
static bool add_arena(bool fixed)
{
    u8 *a = NULL, **slot;
    u32 *marks, error = 0;
    u32 i, at;
    bool unwatched = false, fitted = false;
    /*
     * Watched for writes, where the host can, from the first arena on. One that cannot be is had unwatched, and every page
     * of it counts as written at a second stop (mg_dvm_heap_written_in); the next is watched again. The first such arena
     * took the watch from every arena before, for good: each second stop of WhatsApp's after it looked at every marked
     * object of a heap of 400 MB again, 1.4 to 1.6 s with the app stopped (0.1.0.671).
     */
    /* (The flag no-write-watch: none, every collection stopping the app while it marks, as before a host had one.) */
    if (!g_watch_tried && mg_flag("no-write-watch")) {
        g_watch_tried = true;
        g_watch = false;
        mg_info("heap: the arenas' pages are not watched for writes (the flag no-write-watch): every collection stops the app while it marks");
    }
    if (!g_watch_tried || g_watch) {
        a = arena_fitted(true);
        fitted = a != NULL;
        if (!a) a = (u8 *)mg_mem_alloc_watched(ARENA_SIZE);
        if (!a) error = mg_host_last_error();
    }
    if (!g_watch_tried) {
        g_watch_tried = true;
        g_watch = a != NULL;
        mg_info("heap: %s", g_watch ? "the arenas' pages are watched for writes: the collector can mark alongside the app"
                                    : "the host does not watch the arenas' pages for writes: every collection stops the app while it marks");
    } else if (g_watch && !a) {
        static volatile i32 said;
        if (mg_atomic_add(&said, 1) < 4)
            mg_warn("heap: an arena could not be watched for writes (error %u): every page of it counts as written at each second stop "
                    "of a collection alongside the app", (unsigned)error);
        unwatched = true;
    }
    if (!a && (a = arena_fitted(false)) != NULL) fitted = true;
    if (!a) a = (u8 *)mg_mem_alloc(ARENA_SIZE);
    /* (No room: one of the reserves of addresses given back for it, and once more there, mg_host.h.) */
    if (!a && mg_host_reserve_free_for(ARENA_SIZE, "an arena of the Java heap that found no room")) a = (u8 *)mg_mem_alloc(ARENA_SIZE);
    if (!a) return false;
    marks = (u32 *)calloc(ARENA_BLOCKS, MARK_BYTES);
    if (!marks) {
        mg_mem_release(a, ARENA_SIZE);
        return false;
    }
    if (g_narenas == g_arenas_cap) {
        u32 cap = g_arenas_cap ? g_arenas_cap * 2 : 64;
        u8 **grown = (u8 **)realloc(g_arenas, sizeof(*grown) * cap);
        if (!grown) {
            mg_mem_release(a, ARENA_SIZE);
            free(marks);
            return false;
        }
        g_arenas = grown;
        g_arenas_cap = cap;
    }
    for (at = g_narenas; at > 0 && g_arenas[at - 1] > a; at--) g_arenas[at] = g_arenas[at - 1];
    g_arenas[at] = a;
    g_narenas++;
    slot = start_slot((u64)(mg_addr)a >> ARENA_SHIFT, true);
    if (slot) *slot = a;
    else g_arenas_high = true;
    g_reserved += ARENA_SIZE;
    if (fitted) g_fitted++;
    widen((mg_addr)a, ARENA_SIZE);
    /* Spare blocks are handed out lowest first. */
    for (i = ARENA_BLOCKS; i > 0; i--) {
        block *b = (block *)(void *)(a + (size_t)(i - 1) * BLOCK_SIZE);
        b->magic = BLOCK_MAGIC;
        b->cls = -1;
        b->unwatched = unwatched;
        b->fixed = fixed;
        b->fitted = fitted && i == 1;
        b->mark = marks + (size_t)(i - 1) * BITMAP_WORDS;
        if (fixed) {
            b->next = g_spare_fixed;
            g_spare_fixed = b;
        } else {
            b->next = g_spare;
            g_spare = b;
        }
    }
    return true;
}

/* Whether arena `a` has no block in use. */
static bool arena_empty(u8 *a)
{
    u32 k;
    for (k = 0; k < ARENA_BLOCKS; k++)
        if (((block *)(void *)(a + (size_t)k * BLOCK_SIZE))->cls >= 0) return false;
    return true;
}

/* Arena `i` of the sorted list given back to the host, an empty one: off the lists first (the caller makes the spare list again). */
static void arena_release(u32 i)
{
    u8 *a = g_arenas[i], **slot;
    u32 k;
    for (k = 0; k < ARENA_BLOCKS; k++) {
        block *b = (block *)(void *)(a + (size_t)k * BLOCK_SIZE);
        if (b->bare) g_bare -= BLOCK_SIZE - MG_PAGE;
    }
    /* (The marks of its sixteen blocks are one allocation, the first block's: add_arena.) */
    free(((block *)(void *)a)->mark);
    slot = start_slot((u64)(mg_addr)a >> ARENA_SHIFT, false);
    if (slot && *slot == a) *slot = NULL;
    memmove(&g_arenas[i], &g_arenas[i + 1], sizeof(*g_arenas) * (g_narenas - i - 1));
    g_narenas--;
    g_reserved -= ARENA_SIZE;
    g_released++;
    if (((block *)(void *)a)->fitted) g_fitted--;
    mg_mem_release(a, ARENA_SIZE);
}

/*
 * The spare lists made again, every spare block on them lowest first, but those of arenas the compaction empties (evac):
 * the fixed space's to its own.
 */
static void spare_list_listed(void)
{
    block *b;
    u32 i, k;
    g_spare = g_spare_fixed = NULL;
    for (i = g_narenas; i-- > 0;)
        for (k = ARENA_BLOCKS; k-- > 0;) {
            b = (block *)(void *)(g_arenas[i] + (size_t)k * BLOCK_SIZE);
            if (b->cls >= 0 || b->evac) continue;
            if (b->fixed) {
                b->next = g_spare_fixed;
                g_spare_fixed = b;
            } else {
                b->next = g_spare;
                g_spare = b;
            }
        }
}

/*
 * The spare list made again, every spare block on it lowest first, and past the first SPARE_COMMITTED of them each one's
 * memory after its header's page given back to the host (see the top). With the heap's lock held.
 */
static void spare_list_made(void)
{
    block *b;
    u32 n = 0;
    u32 warm = SPARE_COMMITTED;
#ifdef MG_WP81
    // Keep fewer spare blocks as the app approaches its process limit.
    const u64 cap = mg_mem_limit(), used = cap ? mg_mem_usage() : 0;
    if (cap && used + (48ull << 20) >= cap) warm = 0;
    else if (cap && used + (80ull << 20) >= cap) warm = 8;
    else if (cap && used + (104ull << 20) >= cap) warm = 24;
#endif
    spare_list_listed();
    block *lists[] = {g_spare,
#ifdef MG_WP81
        // Fixed objects stay put. Unused blocks in their arenas can still
        // release everything past the header (spare_taken_from recommits).
        g_spare_fixed,
#endif
    };
    for (u32 i = 0; i < MG_COUNT(lists); ++i)
        for (b = lists[i]; b; b = b->next)
            if (!b->bare && ++n > warm && mg_mem_decommit((u8 *)b + MG_PAGE, BLOCK_SIZE - MG_PAGE)) {
                b->bare = true;
                g_bare += BLOCK_SIZE - MG_PAGE;
            }
}

u32 mg_dvm_heap_trim(u64 keep)
{
    u32 i, spare = 0, released = 0;
    u64 keep_blocks = keep / BLOCK_SIZE + SPARE_COMMITTED;
#ifdef MG_WP81
    /* Limit empty arena retention on low-memory phones.
       Empty arenas past this point cost both metadata and address space. */
    const u64 cap = mg_mem_limit();
    if (cap && cap <= (512ull << 20)) {
        const u64 used = mg_mem_usage();
        if (used + (48ull << 20) >= cap) keep_blocks = 0;
        else if (used + (80ull << 20) >= cap) keep_blocks = ARENA_BLOCKS;
        else if (used + (96ull << 20) >= cap && keep_blocks > 4 * ARENA_BLOCKS)
            keep_blocks = 4 * ARENA_BLOCKS;
        else if (keep_blocks > 12 * ARENA_BLOCKS) keep_blocks = 12 * ARENA_BLOCKS;
    }
#endif
    block *b;
    for (b = g_spare; b; b = b->next) spare++;
    /* The highest first: blocks are handed out lowest first, and what lives gathers low. */
    for (i = g_narenas; i-- > 0 && spare >= keep_blocks + ARENA_BLOCKS;) {
        /* (The fixed space's arenas stay: what is made there lives long, and they are not counted in `spare`.) */
        if (((block *)(void *)g_arenas[i])->fixed || !arena_empty(g_arenas[i])) continue;
        arena_release(i);
        spare -= ARENA_BLOCKS;
        released++;
    }
    if (released) spare_list_made();
    return released;
}

/*
 * The index of the cell an offset into a block's cells falls in: the offset times the cell size's reciprocal, which is
 * exact for offsets under a block's 64 KB and cells of 16 bytes and more (every offset and size was tried). A division
 * is a call of the C library's on 32-bit ARM, and this is done for every allocation and every object a collection marks.
 */
static inline u32 cell_index(const block *b, size_t off) { return (u32)(((u64)(u32)off * b->recip) >> 32); }

/* The first spare block of a list, committed whole now, off the list and given class `c`, first on the class's list of `room`. */
static block *spare_taken_from(block **spare, block **room, int c)
{
    block *b = *spare;
    u32 header;
    if (b->bare) {
        if (!mg_mem_commit((u8 *)b + MG_PAGE, BLOCK_SIZE - MG_PAGE, MG_PROT_RW)) return NULL;
        b->bare = false;
        g_bare -= BLOCK_SIZE - MG_PAGE;
    }
    *spare = b->next;
    header = (u32)MG_ALIGN_UP(sizeof(block), (size_t)16);
    b->cls = c;
    b->cell = k_classes[c];
    b->recip = (u32)(0xFFFFFFFFu / b->cell) + 1u;
    b->ncells = (BLOCK_SIZE - header) / b->cell;
    b->used = b->bump = 0;
    b->first = (u8 *)b + header;
    b->free = NULL;
    b->nfree = 0;
    memset(b->inuse, 0, sizeof(b->inuse));
    memset(b->mark, 0, MARK_BYTES);
    b->next = room[c];
    room[c] = b;
    return b;
}

static block *spare_taken(int c) { return spare_taken_from(&g_spare, g_room, c); }

/* A spare block made into one of class `c`, of the fixed space or not; a new arena when there is none. */
static block *new_block(int c, bool fixed)
{
    if (fixed) {
        if (!g_spare_fixed && !add_arena(true)) return NULL;
        return spare_taken_from(&g_spare_fixed, g_room_fixed, c);
    }
    if (!g_spare && !add_arena(false)) return NULL;
    return spare_taken(c);
}

static void *small_alloc(size_t size, bool fixed)
{
    int c;
    block *b, **room = fixed ? g_room_fixed : g_room;
    u8 *cell = NULL;
    u32 index;
    if (!g_classes_ready) classes_init();
    c = g_class_of[(size + 15) / 16];
    mg_lock_acquire(&g_heap_lock);
    for (;;) {
        b = room[c];
        if (!b) b = new_block(c, fixed);
        if (!b) break;
        if (b->free) {
            cell = (u8 *)b->free;
            b->free = b->free->next;
            b->nfree--;
            index = cell_index(b, (size_t)(cell - b->first));
            break;
        }
        if (b->bump < b->ncells) {
            index = b->bump++;
            cell = b->first + (size_t)index * b->cell;
            break;
        }
        /* Full: off the list of blocks with room, until a sweep gives it some. */
        room[c] = b->next;
        b->next = NULL;
    }
    if (cell) {
        /*
         * Zeroed before it is in use: the collector stops a thread wherever it is, and one stopped between the two left a
         * cell marked in use with what an object of another size had left in it, which the second stop of marking alongside
         * followed (TikTok Lite, after nine minutes: a "class" of two UTF-16 digits). A cell part made has zeros where its
         * header is not written yet, which the collector passes over.
         */
#ifdef MG_WP81
        /* Constant-size clears inline on ARM. Keep the entire cell clear
           before publishing the in-use bit, including recycled objects. */
        switch (b->cell) {
        case 48: memset(cell, 0, 48); break;
        case 64: memset(cell, 0, 64); break;
        case 80: memset(cell, 0, 80); break;
        default: memset(cell, 0, b->cell); break;
        }
#else
        memset(cell, 0, b->cell);
#endif
        b->inuse[index >> 5] |= 1u << (index & 31);
        if (g_black) {
            /* (The collector's threads set marks of the same word meanwhile: an interlocked OR.) */
            volatile i32 *word = (volatile i32 *)&b->mark[index >> 5];
            u32 old;
            do old = (u32)*word;
            while ((u32)mg_atomic_cas(word, (i32)old, (i32)(old | (1u << (index & 31)))) != old);
            g_black_bytes += b->cell;
        }
        b->used++;
        g_objects++;
        g_small_bytes += b->cell;
    }
    mg_lock_release(&g_heap_lock);
    return cell;
}

/*
 * A large object of 512 KB or more is a big block (mg_base.c, "big blocks"): in a 32-bit process at the top of the free
 * addresses, as a bitmap's pixels are, away from the heap's segments and the arenas at the bottom. The encoded pictures
 * Facebook's feed copies into arrays (BitmapFactory.decodeStream) came and went there by the hundred, and each such block
 * given back was the lowest free stretch for the next segment of 1 MB (0.1.0.876).
 */
#define LARGE_BIG ((size_t)512 << 10)

static void large_free(u8 *p, size_t size)
{
    if (size >= LARGE_BIG) mg_big_free(p);
    else free(p);
}

static void *large_alloc(size_t size)
{
    u8 *p = size >= LARGE_BIG ? (u8 *)mg_big_alloc(size, "the Java heap's large objects") : (u8 *)calloc(1, size);
    u32 lo, hi;
    if (!p) return NULL;
    mg_lock_acquire(&g_heap_lock);
    mg_lock_acquire(&g_large_lock);
    if (g_nlarge == g_large_cap) {
        u32 cap = g_large_cap ? g_large_cap * 2 : 256;
        large *grown = (large *)realloc(g_large, sizeof(*grown) * cap);
        if (!grown) {
            mg_lock_release(&g_large_lock);
            mg_lock_release(&g_heap_lock);
            large_free(p, size);
            return NULL;
        }
        g_large = grown;
        g_large_cap = cap;
    }
    /* Where it goes in address order. */
    lo = 0;
    hi = g_nlarge;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (g_large[mid].start < p) lo = mid + 1;
        else hi = mid;
    }
    memmove(&g_large[lo + 1], &g_large[lo], sizeof(*g_large) * (g_nlarge - lo));
    g_large[lo].start = p;
    g_large[lo].size = size;
    g_large[lo].mark = g_black ? 1 : 0;
    if (g_black) g_black_bytes += size;
    g_nlarge++;
    mg_lock_release(&g_large_lock);
    g_objects++;
    g_large_bytes += size;
    widen((mg_addr)p, size);
    mg_lock_release(&g_heap_lock);
    return p;
}

void *mg_dvm_heap_alloc(size_t size)
{
    return size <= MAX_SMALL ? small_alloc(size, false) : large_alloc(size);
}

/* (A large object never moves: one is the C heap's, wherever it is made.) */
void *mg_dvm_heap_alloc_fixed(size_t size)
{
    return size <= MAX_SMALL ? small_alloc(size, true) : large_alloc(size);
}

/* The block an address is in, or NULL. With the heap's lock held. */
static inline block *block_in(u8 *a, mg_addr p)
{
    block *b = (block *)(void *)(a + ((p - (mg_addr)a) / BLOCK_SIZE) * BLOCK_SIZE);
    return b->magic == BLOCK_MAGIC && b->cls >= 0 ? b : NULL;
}

static block *block_of(mg_addr p)
{
    u32 lo = 0, hi = g_narenas;
    const u64 m = (u64)p >> ARENA_SHIFT;
    u8 **slot = start_slot(m, false), *a = slot ? *slot : NULL;
    if (a && p >= (mg_addr)a) return block_in(a, p);
    slot = m ? start_slot(m - 1, false) : NULL;
    a = slot ? *slot : NULL;
    if (a && p < (mg_addr)a + ARENA_SIZE) return block_in(a, p);
    if (!g_arenas_high) return NULL;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        const mg_addr at = (mg_addr)g_arenas[mid];
        if (p < at) hi = mid;
        else if (p >= at + ARENA_SIZE) lo = mid + 1;
        else return block_in(g_arenas[mid], p);
    }
    return NULL;
}

#if defined(MG_WP81) && UINTPTR_MAX == 0xffffffffu
/* Include both boundary regions even when a large allocation starts or
 * ends partway through one. Stack roots can point into array elements. */
static void include_regions(mg_heap_regions *map, const u8 *start, size_t bytes)
{
    const u32 last = ((mg_addr)start + (bytes - 1)) >> 16;
    for (u32 i = (mg_addr)start >> 16; i <= last; ++i)
        map->bits[i >> 5] |= 1u << (i & 31);
}

void mg_dvm_heap_regions(mg_heap_regions *out)
{
    memset(out, 0, sizeof(*out));
    for (u32 i = 0; i < g_narenas; ++i) include_regions(out, g_arenas[i], ARENA_SIZE);
    for (u32 i = 0; i < g_nlarge; ++i) include_regions(out, g_large[i].start, g_large[i].size);
}
#endif

/* With the heap's lock held (the collector's). */
void *mg_dvm_heap_find(mg_addr p)
{
    block *b;
    u32 lo, hi;
    if (p < g_lo || p >= g_hi) return NULL;
    b = block_of(p);
    if (b) {
        u32 index;
        if (p < (mg_addr)b->first) return NULL;
        index = cell_index(b, (size_t)(p - (mg_addr)b->first));
        if (index >= b->bump || !(b->inuse[index >> 5] & (1u << (index & 31)))) return NULL;
        return b->first + (size_t)index * b->cell;
    }
    lo = 0;
    hi = g_nlarge;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        const large *l = &g_large[mid];
        if (p < (mg_addr)l->start) hi = mid;
        else if (p >= (mg_addr)l->start + l->size) lo = mid + 1;
        else return l->start;
    }
    return NULL;
}

/* The large object that starts at `p`, or NULL. With the lock held. */
static large *large_at(const void *p)
{
    u32 lo = 0, hi = g_nlarge;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if ((const u8 *)p < g_large[mid].start) hi = mid;
        else if ((const u8 *)p > g_large[mid].start) lo = mid + 1;
        else return &g_large[mid];
    }
    return NULL;
}

/* Only an object's start in use is marked: anything else (a stale or made-up reference) is not an object, and false. */
bool mg_dvm_heap_set_mark(void *o)
{
    block *b;
    if ((mg_addr)o < g_lo || (mg_addr)o >= g_hi) return false;
    b = block_of((mg_addr)o);
    if (b) {
        u32 index, bit;
        if ((u8 *)o < b->first) return false;
        index = cell_index(b, (size_t)((u8 *)o - b->first));
        if ((size_t)index * b->cell != (size_t)((u8 *)o - b->first)) return false;
        bit = 1u << (index & 31);
        if (index >= b->bump || !(b->inuse[index >> 5] & bit) || (b->mark[index >> 5] & bit)) return false;
        b->mark[index >> 5] |= bit;
        return true;
    } else {
        large *l = large_at(o);
        if (!l || l->mark) return false;
        l->mark = 1;
        return true;
    }
}

bool mg_dvm_heap_set_mark_shared(void *o)
{
    block *b;
    if ((mg_addr)o < g_lo || (mg_addr)o >= g_hi) return false;
    b = block_of((mg_addr)o);
    if (b) {
        u32 index, bit, old;
        volatile i32 *word;
        if ((u8 *)o < b->first) return false;
        index = cell_index(b, (size_t)((u8 *)o - b->first));
        if ((size_t)index * b->cell != (size_t)((u8 *)o - b->first)) return false;
        bit = 1u << (index & 31);
        if (index >= b->bump || !(b->inuse[index >> 5] & bit)) return false;
        word = (volatile i32 *)&b->mark[index >> 5];
        for (;;) {
            old = (u32)*word;
            if (old & bit) return false;
            if ((u32)mg_atomic_cas(word, (i32)old, (i32)(old | bit)) == old) return true;
        }
    } else {
        large *l;
        bool set;
        mg_lock_acquire(&g_large_lock);
        l = large_at(o);
        set = l && !l->mark && mg_atomic_cas(&l->mark, 0, 1) == 0;
        mg_lock_release(&g_large_lock);
        return set;
    }
}

bool mg_dvm_heap_is_marked(const void *o)
{
    block *b = block_of((mg_addr)o);
    if (b) {
        u32 index = cell_index(b, (size_t)((const u8 *)o - b->first));
        return (b->mark[index >> 5] & (1u << (index & 31))) != 0;
    } else {
        large *l;
        bool marked;
        mg_lock_acquire(&g_large_lock);
        l = large_at(o);
        marked = l && l->mark;
        mg_lock_release(&g_large_lock);
        return marked;
    }
}

void mg_dvm_heap_alloc_black(bool on)
{
    /* (Turned on with the world stopped and the heap's lock held, at a first stop: nothing is being made.) */
    if (on) g_black_bytes = 0;
    mg_atomic_xchg(&g_black, on ? 1 : 0);
}
bool mg_dvm_heap_black(void) { return g_black != 0; }
u64 mg_dvm_heap_black_made(void) { return g_black_bytes; }
bool mg_dvm_heap_watched(void) { return g_watch; }

/*
 * Every arena's write watch started again: before the first stop of a collection alongside the app, the app running (a
 * page written between this and that stop is looked at again at the second stop, for nothing). It was done with the world
 * stopped, for every page the app had written since the last collection, in each first stop of Spotify's on a Lumia 650:
 * 85 to 105 ms each, every 3 to 5 s (package 664). The arenas are listed under the heap's lock and watched again outside
 * it, so that what allocates does not wait meanwhile; one made after it is watched from its start.
 */
void mg_dvm_heap_all_written(bool on) { g_all_written = on; }

void mg_dvm_heap_watch_restart(void)
{
    u32 pages[ARENA_SIZE / MG_PAGE], i, n;
    u8 **arenas;
    g_all_written = false;
    if (!g_watch) return;
    mg_lock_acquire(&g_heap_lock);
    n = g_narenas;
    arenas = n ? (u8 **)malloc(sizeof(*arenas) * n) : NULL;
    if (arenas) memcpy(arenas, g_arenas, sizeof(*arenas) * n);
    mg_lock_release(&g_heap_lock);
    if (!arenas) return;
    for (i = 0; i < n; i++)
        if (!((block *)(void *)arenas[i])->unwatched) mg_mem_written_pages(arenas[i], ARENA_SIZE, pages, (int)MG_COUNT(pages), true);
    free(arenas);
}

/*
 * Every arena's watch let go, every page taken for written until mg_dvm_heap_watch_restart: after the second stop, before
 * the sweep, which writes nearly every page of the heap (the marks cleared, the free cells linked), and before the app's
 * own writes between collections -- where the watch is made of page protection each was a fault into the host. Nobody asks
 * what was written from here to the next first stop. With the heap's lock held (the arenas stay as they are).
 */
void mg_dvm_heap_watch_open(void)
{
    u32 i;
    if (!g_watch) return;
    g_all_written = true;
    for (i = 0; i < g_narenas; i++)
        if (!((block *)(void *)g_arenas[i])->unwatched) mg_mem_watch_open(g_arenas[i], ARENA_SIZE);
}

/* The marked objects of block `b` any of whose bytes lie in [lo, hi). */
static void marked_in(block *b, u8 *lo, u8 *hi, void (*fn)(void *o))
{
    u8 *end = b->first + (size_t)b->bump * b->cell;
    u32 c, last;
    if (lo < b->first) lo = b->first;
    if (hi > end) hi = end;
    if (lo >= hi) return;
    c = cell_index(b, (size_t)(lo - b->first));
    last = cell_index(b, (size_t)(hi - 1 - b->first));
    for (; c <= last; c++)
        if (b->mark[c >> 5] & b->inuse[c >> 5] & (1u << (c & 31))) fn(b->first + (size_t)c * b->cell);
}

/* The arenas the heap has now (with the heap's lock held, or the world stopped): what mg_dvm_heap_written_in takes. */
u32 mg_dvm_heap_arenas(void) { return g_narenas; }

/* `fn` for every marked object any of whose bytes lie in [lo, lo + MG_PAGE) of block `b` (in use). */
static void marked_on(block *b, u8 *lo, void (*fn)(void *o, void *user), void *user)
{
    u8 *end = b->first + (size_t)b->bump * b->cell, *hi = lo + MG_PAGE;
    u32 c, last;
    if (lo < b->first) lo = b->first;
    if (hi > end) hi = end;
    if (lo >= hi) return;
    c = cell_index(b, (size_t)(lo - b->first));
    last = cell_index(b, (size_t)(hi - 1 - b->first));
    for (; c <= last; c++)
        if (b->mark[c >> 5] & b->inuse[c >> 5] & (1u << (c & 31))) fn(b->first + (size_t)c * b->cell, user);
}

/*
 * `fn` for every marked object on the pages of arena `i`'s blocks in use written since the watch was started again --
 * every page of them where the arena is not watched -- for the collector's threads to share an arena at a time, with
 * nothing allocated (it was a list of every page the heap had, made at each second stop); how many pages. The world
 * stopped. Large objects are not in it (mg_dvm_heap_marked_large_batch).
 */
u32 mg_dvm_heap_written_in(u32 i, void (*fn)(void *o, void *user), void *user)
{
    u32 pages[ARENA_SIZE / MG_PAGE], got = 0;
    u8 *a;
    int n, k;
    if (i >= g_narenas) return 0;
    a = g_arenas[i];
    n = g_watch && !g_all_written && !((block *)(void *)a)->unwatched ? mg_mem_written_pages(a, ARENA_SIZE, pages, (int)MG_COUNT(pages), false) : -1;
    if (n < 0) {
        for (k = 0; k < (int)(ARENA_SIZE / MG_PAGE); k++) {
            block *b = (block *)(void *)(a + ((size_t)k * MG_PAGE / BLOCK_SIZE) * BLOCK_SIZE);
            if (b->cls < 0) continue;
            marked_on(b, a + (size_t)k * MG_PAGE, fn, user);
            got++;
        }
        return got;
    }
    for (k = 0; k < n; k++) {
        block *b = (block *)(void *)(a + ((size_t)pages[k] * MG_PAGE / BLOCK_SIZE) * BLOCK_SIZE);
        if (b->cls < 0) continue;
        marked_on(b, a + (size_t)pages[k] * MG_PAGE, fn, user);
        got++;
    }
    return got;
}

/*
 * The pages written since the watch was last started again, the watch started again for them, every watched arena's: the
 * arenas listed under the heap's lock and asked outside it, as mg_dvm_heap_watch_restart does. An arena made meanwhile is
 * not in the list: its pages are the second stop's. None is given back while a collection marks (mg_dvm_heap_trim runs
 * after its sweep, the compaction at a stop of its own after that).
 */
u32 mg_dvm_heap_written_reset(void ***pages, u32 *cap)
{
    u32 got[ARENA_SIZE / MG_PAGE], i, n, total = 0;
    u8 **arenas;
    int k, w;
    if (!g_watch) return 0;
    mg_lock_acquire(&g_heap_lock);
    n = g_narenas;
    arenas = n ? (u8 **)malloc(sizeof(*arenas) * n) : NULL;
    if (arenas) memcpy(arenas, g_arenas, sizeof(*arenas) * n);
    mg_lock_release(&g_heap_lock);
    if (!arenas) return 0;
    /* Room for every page first: a page whose watch was started again is looked at now or never. None: none is asked. */
    if (*cap < n * (ARENA_SIZE / MG_PAGE)) {
        const u32 want = (n + n / 4 + 4) * (ARENA_SIZE / MG_PAGE);
        void **grown = (void **)malloc(sizeof(void *) * want);
        if (!grown) {
            free(arenas);
            return 0;
        }
        free(*pages);
        *pages = grown;
        *cap = want;
    }
    for (i = 0; i < n; i++) {
        if (((block *)(void *)arenas[i])->unwatched) continue;
        w = mg_mem_written_pages(arenas[i], ARENA_SIZE, got, (int)MG_COUNT(got), true);
        if (w < 0) {
            /* (The host could not say, its watch perhaps started again for part of it: every page of it.) */
            for (k = 0; k < (int)(ARENA_SIZE / MG_PAGE); k++) (*pages)[total++] = arenas[i] + (size_t)k * MG_PAGE;
            continue;
        }
        for (k = 0; k < w; k++) (*pages)[total++] = arenas[i] + (size_t)got[k] * MG_PAGE;
    }
    free(arenas);
    return total;
}

static void put_cell(void *o, void *user)
{
    void ***at = (void ***)user;
    *(*at)++ = o;
}

u32 mg_dvm_heap_marked_on_page(void *page, void **out, u32 max)
{
    void **at = out;
    block *b;
    mg_lock_acquire(&g_heap_lock);
    b = block_of((mg_addr)page);
    /* (At most a page's worth of the smallest cells, and one that began on the page before.) */
    if (b && max >= MG_PAGE / k_classes[0] + 2) marked_on(b, (u8 *)page, put_cell, &at);
    mg_lock_release(&g_heap_lock);
    return (u32)(at - out);
}

/* The world is stopped, so the sorted large-object table stays fixed.
   Each worker owns one batch at a time and pushes onto its own mark stack. */
bool mg_dvm_heap_marked_large_batch(u32 batch, void (*fn)(void *o, void *user), void *user)
{
    const u32 count = 16;
    u32 i = batch * count, end = i + count;
    if (i >= g_nlarge) return false;
    if (end > g_nlarge) end = g_nlarge;
    for (; i < end; i++)
        if (g_large[i].mark) fn(g_large[i].start, user);
    return true;
}

u32 mg_dvm_heap_each_written(void (*fn)(void *o))
{
    u32 pages[ARENA_SIZE / MG_PAGE], i, written = 0;
    int n, k;
    for (i = 0; i < g_narenas; i++) {
        u8 *a = g_arenas[i];
        /* (The watch is not started again here: the next collection does, before its first stop.) */
        n = g_watch && !g_all_written && !((block *)(void *)a)->unwatched ? mg_mem_written_pages(a, ARENA_SIZE, pages, (int)MG_COUNT(pages), false) : -1;
        if (n < 0) {
            /* Not watched (or the host would not say): every page of it. */
            for (k = 0; k < (int)ARENA_BLOCKS; k++) {
                block *b = (block *)(void *)(a + (size_t)k * BLOCK_SIZE);
                if (b->cls >= 0) marked_in(b, (u8 *)b, (u8 *)b + BLOCK_SIZE, fn);
            }
            written += ARENA_SIZE / MG_PAGE;
            continue;
        }
        for (k = 0; k < n; k++) {
            u8 *page = a + (size_t)pages[k] * MG_PAGE;
            block *b = (block *)(void *)(a + ((size_t)pages[k] * MG_PAGE / BLOCK_SIZE) * BLOCK_SIZE);
            if (b->cls >= 0) marked_in(b, page, page + MG_PAGE, fn);
        }
        written += (u32)n;
    }
    /* The large objects are the C heap's memory, which nothing watches: every marked one. */
    for (i = 0; i < g_nlarge; i++)
        if (g_large[i].mark) fn(g_large[i].start);
    return written;
}

/*
 * Every mark cleared, for a marking that starts now: nothing to do after a sweep, which cleared them; otherwise (a census
 * marked, or a collection alongside the app was given up) every block's and every large object's. It went over every block
 * of the heap at each first stop of a collection alongside the app, Spotify's 3,000 and more (package 664).
 */
void mg_dvm_heap_clear_marks(void)
{
    u32 i, k;
    if (!g_marks_clear) {
        for (i = 0; i < g_narenas; i++)
            for (k = 0; k < ARENA_BLOCKS; k++) {
                block *b = (block *)(void *)(g_arenas[i] + (size_t)k * BLOCK_SIZE);
                if (b->cls >= 0) memset(b->mark, 0, MARK_BYTES);
            }
        for (i = 0; i < g_nlarge; i++) g_large[i].mark = 0;
    }
    g_marks_clear = false;
}

u32 mg_dvm_heap_objects(void) { return g_objects; }

/*
 * The sweep of the blocks, shared among the collector's threads (mg_dvm_gc_share): each takes the next block until there is
 * none, and finds its dead cells a word of the bitmaps at a time (in use and not marked). What each freed is its own count,
 * added up after. `dying` frees only C memory an object owns, which any thread may.
 */
typedef struct sweep_share {
    u64 objects, bytes;
} sweep_share;

static struct {
    void (*dying)(void *o);
    bool poison;
    volatile i32 next;
    u32 total;
    sweep_share share[MG_DVM_GC_WORKERS];
} S;

static void sweep_block(block *b, sweep_share *s)
{
    u32 words = (b->bump + 31) / 32, w, j;
    for (w = 0; w < words; w++) {
        u32 dead = b->inuse[w] & ~b->mark[w];
        if (!dead) continue;
        b->inuse[w] &= ~dead;
        for (j = 0; dead; j++, dead >>= 1) {
            u8 *cell;
            if (!(dead & 1)) continue;
            cell = b->first + (size_t)(w * 32 + j) * b->cell;
            S.dying(cell);
            b->used--;
            s->objects++;
            s->bytes += b->cell;
            if (S.poison) {
                /* Not in use, and not on the free list: never handed out again. */
                memset(cell, 0xDB, b->cell);
            } else {
                ((free_cell *)(void *)cell)->next = b->free;
                b->free = (free_cell *)(void *)cell;
                b->nfree++;
            }
        }
    }
    memset(b->mark, 0, MARK_BYTES);
}

static void sweep_some(void *arg, int worker)
{
    sweep_share *s = &S.share[worker];
    (void)arg;
    for (;;) {
        u32 at = (u32)(mg_atomic_add(&S.next, 1) - 1);
        block *b;
        if (at >= S.total) return;
        b = (block *)(void *)(g_arenas[at / ARENA_BLOCKS] + (size_t)(at % ARENA_BLOCKS) * BLOCK_SIZE);
        if (b->cls >= 0) sweep_block(b, s);
    }
}

/*
 * The lists of blocks with room made again from the highest block down, so that each hands out its lowest first: what lives
 * gathers low, and the arenas high up empty, to be given back whole (mg_dvm_heap_trim). An empty block is a spare one, for
 * any class (spare_list_made); a block of an arena the compaction empties is on no list (evac).
 */
static void room_lists_made(bool poison)
{
    u32 i, k;
    int cl;
    for (cl = 0; cl < NCLASSES; cl++) g_room[cl] = g_room_fixed[cl] = NULL;
    for (i = g_narenas; i-- > 0;)
        for (k = ARENA_BLOCKS; k-- > 0;) {
            block *b = (block *)(void *)(g_arenas[i] + (size_t)k * BLOCK_SIZE);
            if (b->cls < 0) continue;
            if (b->used == 0 && !poison && !b->evac) {
                b->cls = -1;
            } else if (!b->evac && (b->free || b->bump < b->ncells)) {
                block **room = b->fixed ? g_room_fixed : g_room;
                b->next = room[b->cls];
                room[b->cls] = b;
            } else {
                b->next = NULL;
            }
        }
}

/*
 * The sweep, with the heap's lock held: every object in use and not marked is handed to `dying` (which frees what it owns
 * besides itself) and its memory is freed -- a cell to its block's free list, a large object to the C heap -- and every
 * mark is cleared for the next collection. Then the lists of blocks with room are made again, and a block left empty
 * becomes a spare one, for any class. `poison`: freed memory is filled with 0xDB and never handed out again, so that a use
 * after it is freed shows (the tests' way to find a root the collector missed). Yandex Maps' sweeps took 30 to 45 ms on
 * one thread, the heap locked meanwhile.
 */
u32 mg_dvm_heap_sweep(void (*dying)(void *o), bool poison, u64 *freed_objects, u64 *freed_bytes)
{
    u32 i, kept = 0, workers;
    int w;
    memset(&S, 0, sizeof(S));
    S.dying = dying;
    S.poison = poison;
    S.total = g_narenas * ARENA_BLOCKS;
    workers = (u32)mg_dvm_gc_share(sweep_some, NULL);
    *freed_objects = *freed_bytes = 0;
    for (w = 0; w < MG_DVM_GC_WORKERS; w++) {
        *freed_objects += S.share[w].objects;
        *freed_bytes += S.share[w].bytes;
    }
    g_objects -= (u32)*freed_objects;
    g_small_bytes -= *freed_bytes;
    room_lists_made(poison);
    for (i = 0; i < g_nlarge; i++) {
        large *l = &g_large[i];
        if (l->mark) {
            l->mark = 0;
            g_large[kept++] = *l;
            continue;
        }
        dying(l->start);
        g_objects--;
        g_large_bytes -= l->size;
        (*freed_objects)++;
        *freed_bytes += l->size;
        if (poison) memset(l->start, 0xDB, l->size);
        else large_free(l->start, l->size);
    }
    g_nlarge = kept;
    g_marks_clear = true;
    /* The spare blocks, lowest first; past the first few, their memory past the header's page back to the host. */
    spare_list_made();
    return workers;
}

/*
 * What the large objects are when they take more than 32 MB: their bytes by class, the most first, the first `top` of
 * them ("[B 120.3 MB in 310, ..."). False, and nothing written, below that. With the heap's lock held.
 */
bool mg_dvm_heap_large_report(char *out, size_t cap, int top)
{
    struct {
        const mg_dvm_class *c;
        u64 bytes;
        u32 n;
    } k[64];
    u32 nk = 0, i, j;
    size_t n = 0;
    if (!cap) return false;
    out[0] = 0;
    if (g_large_bytes < ((u64)32 << 20)) return false;
    for (i = 0; i < g_nlarge; i++) {
        const mg_dvm_class *c = mg_dvm_class_of((const mg_jobj *)(const void *)g_large[i].start);
        for (j = 0; j < nk && k[j].c != c; j++) {}
        if (j == nk) {
            if (nk == MG_COUNT(k)) continue;
            k[nk].c = c;
            k[nk].bytes = 0;
            k[nk].n = 0;
            nk++;
        }
        k[j].bytes += g_large[i].size;
        k[j].n++;
    }
    for (; top > 0 && nk && n + 80 < cap; top--) {
        u32 best = 0;
        for (j = 1; j < nk; j++)
            if (k[j].bytes > k[best].bytes) best = j;
        n += (size_t)snprintf(out + n, cap - n, "%s%s %.1f MB in %u", n ? ", " : "", k[best].c && k[best].c->name ? k[best].c->name : "?",
                              (double)k[best].bytes / 1048576.0, (unsigned)k[best].n);
        k[best] = k[--nk];
    }
    return true;
}

/*
 * What the live objects are, all of them, small and large: their bytes by class, the most first, the first `top` of them, and
 * what is left ("[B 31.2 MB in 840, java/lang/String 6.1 MB in 98012, ...; 2310 other classes 20.4 MB"), just after a
 * collection's sweep, when every object still in use is one that lived (the sweep cleared the marks). False, and nothing
 * written, while the objects take less than `min_bytes`. With the heap's lock held, by the collector (its table is one of
 * its own). TikTok Lite's live objects went from 5 to 105 MB in its first minute on a Lumia 650 (0.1.0.675), and nothing
 * said what they were: the large objects' report named 29 MB of them.
 */
typedef struct class_tally { const mg_dvm_class *c; u64 bytes; u32 n; } class_tally;
static class_tally g_tally[4096];
static u32 g_ntally;

static void tally(const mg_dvm_class *c, u64 bytes, u64 *rest_bytes)
{
    u32 h = (u32)(((uintptr_t)c >> 3) * 2654435761u) & (MG_COUNT(g_tally) - 1);
    while (g_tally[h].c && g_tally[h].c != c) h = (h + 1) & (MG_COUNT(g_tally) - 1);
    if (!g_tally[h].c) {
        /* (Three quarters full at most: the rest, past that, said together.) */
        if (g_ntally >= MG_COUNT(g_tally) / 4 * 3) {
            *rest_bytes += bytes;
            return;
        }
        g_tally[h].c = c;
        g_ntally++;
    }
    g_tally[h].bytes += bytes;
    g_tally[h].n++;
}

bool mg_dvm_heap_class_report(char *out, size_t cap, int top, u64 min_bytes)
{
    u64 rest = 0, untallied = 0;
    u32 i, k, c, classes;
    size_t n = 0;
    if (!cap) return false;
    out[0] = 0;
    if (g_small_bytes + g_large_bytes < min_bytes) return false;
    memset(g_tally, 0, sizeof(g_tally));
    g_ntally = 0;
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            const block *b = (const block *)(const void *)(g_arenas[i] + (size_t)k * BLOCK_SIZE);
            if (b->cls < 0) continue;
            for (c = 0; c < b->bump; c++)
                if (b->inuse[c >> 5] & (1u << (c & 31)))
                    tally(mg_dvm_class_of((const mg_jobj *)(const void *)(b->first + (size_t)c * b->cell)), b->cell, &untallied);
        }
    for (i = 0; i < g_nlarge; i++) tally(mg_dvm_class_of((const mg_jobj *)(const void *)g_large[i].start), g_large[i].size, &untallied);
    classes = g_ntally;
    for (; top > 0 && n + 96 < cap; top--) {
        u32 best = MG_COUNT(g_tally);
        for (i = 0; i < MG_COUNT(g_tally); i++)
            if (g_tally[i].c && g_tally[i].n && (best == MG_COUNT(g_tally) || g_tally[i].bytes > g_tally[best].bytes)) best = i;
        if (best == MG_COUNT(g_tally)) break;
        n += (size_t)snprintf(out + n, cap - n, "%s%s %.1f MB in %u", n ? ", " : "", g_tally[best].c->name ? g_tally[best].c->name : "?",
                              (double)g_tally[best].bytes / 1048576.0, (unsigned)g_tally[best].n);
        g_tally[best].n = 0;
        classes--;
    }
    for (i = 0; i < MG_COUNT(g_tally); i++)
        if (g_tally[i].c && g_tally[i].n) rest += g_tally[i].bytes;
    rest += untallied;
    if (n + 64 < cap && rest)
        snprintf(out + n, cap - n, "; %u other classes%s %.1f MB", (unsigned)classes, untallied ? " and more" : "", (double)rest / 1048576.0);
    return n > 0;
}

void mg_dvm_heap_each_marked(void (*fn)(void *o))
{
    u32 i, k, c;
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            block *b = (block *)(void *)(g_arenas[i] + (size_t)k * BLOCK_SIZE);
            if (b->cls < 0) continue;
            for (c = 0; c < b->bump; c++)
                if (b->mark[c >> 5] & b->inuse[c >> 5] & (1u << (c & 31))) fn(b->first + (size_t)c * b->cell);
        }
    for (i = 0; i < g_nlarge; i++)
        if (g_large[i].mark) fn(g_large[i].start);
}

u64 mg_dvm_live_bytes(void) { return g_small_bytes + g_large_bytes; }

void mg_dvm_heap_stats(mg_dvm_heap_info *out)
{
    mg_lock_acquire(&g_heap_lock);
    out->small_bytes = g_small_bytes;
    out->large_bytes = g_large_bytes;
    out->reserved = g_reserved - g_bare;
    out->addresses = g_reserved;
    out->arenas = g_narenas;
    out->released = g_released;
    out->fitted = g_fitted;
    out->large_objects = g_nlarge;
    out->objects = g_objects;
    mg_lock_release(&g_heap_lock);
}

bool mg_dvm_heap_in_block(const void *p) { return block_of((mg_addr)p) != NULL; }

bool mg_dvm_heap_arena_at(const void *p)
{
    mg_addr a = (mg_addr)p;
    u32 lo = 0, hi;
    mg_lock_acquire(&g_heap_lock);
    hi = g_narenas;
    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        if (a < (mg_addr)g_arenas[mid]) hi = mid;
        else if (a > (mg_addr)g_arenas[mid]) lo = mid + 1;
        else break;
    }
    mg_lock_release(&g_heap_lock);
    return lo < hi;
}

/* ----------------------------------------------------------- the compaction */

/*
 * The heap's half of the compaction (mg_dvm_gc.c, "the compaction"), all with the heap's lock held: the arenas least in use
 * are chosen, as many as the rest of the heap has room for what they hold (mg_dvm_heap_compact_plan); with the world stopped,
 * the blocks of theirs that nothing pins have their objects copied into cells of the other arenas, each old cell's first
 * word the new address and its mark bit set -- "moved": the marks are clear between a sweep and the next marking, and an
 * arena being emptied hands out nothing (mg_dvm_heap_evacuate); the references are rewritten (the collector's walk over
 * mg_dvm_heap_fixup, mg_dvm_heap_moved); and, the world going on, the old cells are freed and the blocks left empty become
 * spare ones (mg_dvm_heap_compact_done), whole arenas of which mg_dvm_heap_trim gives back.
 */
mg_addr mg_dvm_evac_lo = ~(mg_addr)0, mg_dvm_evac_span;

typedef struct arena_load {
    u64 bytes;
    u32 i;
} arena_load;

/* The least in use first; of two alike, the higher one (what lives gathers low). */
static int load_order(const void *a, const void *b)
{
    const arena_load *x = (const arena_load *)a, *y = (const arena_load *)b;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? -1 : 1;
    return x->i > y->i ? -1 : x->i < y->i ? 1 : 0;
}

/*
 * Cells a block can still hand out: those never handed out and those freed onto its list (a cell freed under the poison is
 * on none, and is never handed out again -- the tests turn the poison off and on).
 */
static u32 block_room(const block *b, bool poison)
{
    (void)poison;
    return b->ncells - b->bump + b->nfree;
}

static u32 class_cells(int c) { return (BLOCK_SIZE - (u32)MG_ALIGN_UP(sizeof(block), (size_t)16)) / k_classes[c]; }

/* Whether arena `a` holds an object `fixed` says never moves (it cannot be emptied, whatever else moves out of it). */
static bool arena_fixed(u8 *a, int (*fixed)(void *o))
{
    u32 k, n;
    for (k = 0; k < ARENA_BLOCKS; k++) {
        const block *b = (const block *)(const void *)(a + (size_t)k * BLOCK_SIZE);
        if (b->cls < 0) continue;
        for (n = 0; n < b->bump; n++)
            if ((b->inuse[n >> 5] & (1u << (n & 31))) && fixed(b->first + (size_t)n * b->cell)) return true;
    }
    return false;
}

static block *arena_block(u8 *a, u32 k) { return (block *)(void *)(a + (size_t)k * BLOCK_SIZE); }

/* The spare blocks needed beyond what the other arenas' blocks of each class have room for. */
static u32 blocks_short(const u64 *need, const u64 *room)
{
    u32 n = 0;
    int c;
    for (c = 0; c < NCLASSES; c++)
        if (need[c] > room[c]) n += (u32)((need[c] - room[c] + class_cells(c) - 1) / class_cells(c));
    return n;
}

u32 mg_dvm_heap_compact_plan(mg_dvm_compact_plan *p)
{
    arena_load *load;
    u64 need[NCLASSES], room[NCLASSES], lo = ~(u64)0, hi = 0;
    u32 i, k, n, spare = 0, blocks = 0, commit;
    block *b;
    int c;
    p->arenas = p->arenas_empty = p->blocks = p->arenas_fixed = 0;
    p->objects = p->bytes = p->hashed = 0;
    if (!g_narenas || !g_classes_ready) return 0;
    load = (arena_load *)malloc(sizeof(*load) * g_narenas);
    if (!load) return 0;
    memset(need, 0, sizeof(need));
    memset(room, 0, sizeof(room));
    for (i = 0; i < g_narenas; i++) {
        u64 bytes = 0;
        load[i].i = i;
        /* (The fixed space's: never chosen -- as if full -- and no room for copies.) */
        if (arena_block(g_arenas[i], 0)->fixed) {
            load[i].bytes = ARENA_SIZE;
            continue;
        }
        for (k = 0; k < ARENA_BLOCKS; k++) {
            b = arena_block(g_arenas[i], k);
            if (b->cls < 0) {
                spare++;
                continue;
            }
            bytes += (u64)b->used * b->cell;
            room[b->cls] += block_room(b, p->poison);
        }
        load[i].bytes = bytes;
    }
    qsort(load, g_narenas, sizeof(*load), load_order);
    /* Arenas below the share asked for, the least in use first, each while the others have room for what they hold. */
    for (n = 0; n < g_narenas; n++) {
        u64 add_need[NCLASSES], add_room[NCLASSES];
        u32 add_spare = 0, j;
        u8 *a = g_arenas[load[n].i];
        if (load[n].bytes * 100 >= (u64)p->occupancy * ARENA_SIZE) break;
        if (p->max_bytes && p->bytes + load[n].bytes > p->max_bytes) break;
        /*
         * (An arena an interned string, a Class object or another object that never moves keeps is not emptied by moving
         * the rest: passed over where that is asked. The data app's compactions moved some hundred objects each and gave
         * nothing back, 36 to 48 of their blocks fixed so.)
         */
        if (p->fixed && load[n].bytes && arena_fixed(a, p->fixed)) {
            p->arenas_fixed++;
            continue;
        }
        memset(add_need, 0, sizeof(add_need));
        memset(add_room, 0, sizeof(add_room));
        for (k = 0; k < ARENA_BLOCKS; k++) {
            b = arena_block(a, k);
            if (b->cls < 0) {
                add_spare++;
            } else {
                add_need[b->cls] += b->used;
                add_room[b->cls] += block_room(b, p->poison);
            }
        }
        for (c = 0; c < NCLASSES; c++) {
            need[c] += add_need[c];
            room[c] -= add_room[c];
        }
        /*
         * No room for it: passed over, and the next tried. (It stopped the plan before: an arena that held the only other
         * blocks of a size class, with no spare block to be had, ended it at the first arena -- 804 objects of 25,000 moved.)
         */
        if (blocks_short(need, room) > spare - add_spare) {
            for (c = 0; c < NCLASSES; c++) {
                need[c] -= add_need[c];
                room[c] += add_room[c];
            }
            continue;
        }
        spare -= add_spare;
        p->bytes += load[n].bytes;
        if (load[n].bytes) p->arenas++;
        else p->arenas_empty++;
        for (j = 0; j < ARENA_BLOCKS; j++) {
            b = arena_block(a, j);
            b->evac = true;
            b->pinned = false;
            b->pin_why = 0;
        }
        if ((u64)(mg_addr)a < lo) lo = (u64)(mg_addr)a;
        if ((u64)(mg_addr)a + ARENA_SIZE > hi) hi = (u64)(mg_addr)a + ARENA_SIZE;
    }
    commit = blocks_short(need, room) + 2;
    free(load);
    if (!p->arenas || p->arenas < p->min_arenas) {
        for (i = 0; i < g_narenas; i++)
            for (k = 0; k < ARENA_BLOCKS; k++) arena_block(g_arenas[i], k)->evac = false;
        p->arenas = p->arenas_empty = 0;
        p->bytes = 0;
        return 0;
    }
    /* What they hold, and of it what has had its identity hash asked for (the collector's table must have room for those). */
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            b = arena_block(g_arenas[i], k);
            if (!b->evac || b->cls < 0 || !b->used) continue;
            blocks++;
            p->objects += b->used;
            for (n = 0; n < b->bump; n++)
                if (b->inuse[n >> 5] & (1u << (n & 31))) {
                    const mg_jobj *o = (const mg_jobj *)(const void *)(b->first + (size_t)n * b->cell);
                    if (o->gc & (MG_JOBJ_HASHED | MG_JOBJ_HASH_KEPT)) p->hashed++;
                }
        }
    p->blocks = blocks;
    mg_dvm_evac_lo = (mg_addr)lo;
    mg_dvm_evac_span = (mg_addr)(hi - lo);
    /* The lists without the arenas being emptied; and the spare blocks the copies will want, committed now, before the stop. */
    room_lists_made(p->poison);
    spare_list_listed();
    for (b = g_spare; b && commit; b = b->next, commit--)
        if (b->bare && mg_mem_commit((u8 *)b + MG_PAGE, BLOCK_SIZE - MG_PAGE, MG_PROT_RW)) {
            b->bare = false;
            g_bare -= BLOCK_SIZE - MG_PAGE;
        }
    return blocks;
}

void mg_dvm_heap_compact_pin(const void *o, int why)
{
    block *b;
    if ((mg_addr)o - mg_dvm_evac_lo >= mg_dvm_evac_span) return;
    b = block_of((mg_addr)o);
    if (b && b->evac && !b->pinned) {
        b->pin_why = (u8)why;
        b->pinned = true;
    }
}

void mg_dvm_heap_compact_kinds(int (*fixed)(void *o))
{
    u32 i, k, n;
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            block *b = arena_block(g_arenas[i], k);
            if (!b->evac || b->pinned || b->cls < 0) continue;
            for (n = 0; n < b->bump; n++) {
                int why;
                if (!(b->inuse[n >> 5] & (1u << (n & 31)))) continue;
                why = fixed(b->first + (size_t)n * b->cell);
                if (why) {
                    b->pin_why = (u8)why;
                    b->pinned = true;
                    break;
                }
            }
        }
}

/* A cell of class `c` outside the arenas being emptied, for a copy: from the lists the plan made, never a new arena. */
static u8 *copy_cell(int c)
{
    block *b;
    u8 *cell;
    u32 index;
    for (;;) {
        b = g_room[c];
        /* (The plan committed the spare blocks it reckoned with; one left bare is not committed with the world stopped.) */
        if (!b && (!g_spare || g_spare->bare || !(b = spare_taken(c)))) return NULL;
        if (b->free) {
            cell = (u8 *)b->free;
            b->free = b->free->next;
            b->nfree--;
            break;
        }
        if (b->bump < b->ncells) {
            cell = b->first + (size_t)b->bump * b->cell;
            b->bump++;
            break;
        }
        g_room[c] = b->next;
        b->next = NULL;
    }
    index = cell_index(b, (size_t)(cell - b->first));
    b->inuse[index >> 5] |= 1u << (index & 31);
    b->used++;
    return cell;
}

/* The copy's pointers into itself -- an array's elements, a string's characters -- moved with it. */
static void rebased(mg_jobj *to, const u8 *from, u32 cell)
{
    const u8 *at;
    switch (to->kind) {
    case MG_J_PRIM_ARRAY:
        at = (const u8 *)to->u.arr.data;
        if (at >= from && at <= from + cell) to->u.arr.data = (u8 *)to + (at - from);
        break;
    case MG_J_OBJ_ARRAY:
        at = (const u8 *)(const void *)to->u.oarr.v;
        if (at >= from && at <= from + cell) to->u.oarr.v = (mg_jobj **)(void *)((u8 *)to + (at - from));
        break;
    case MG_J_STRING:
        at = (const u8 *)(const void *)to->u.str.u16;
        if (at >= from && at <= from + cell) to->u.str.u16 = (u16 *)(void *)((u8 *)to + (at - from));
        break;
    default:
        break;
    }
}

bool mg_dvm_heap_evacuate(bool (*may)(void *o), void (*moved)(void *from, void *to), mg_dvm_compact_moved *out)
{
    u32 i, k, n;
    memset(out, 0, sizeof(*out));
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            block *b = arena_block(g_arenas[i], k);
            bool any = false;
            if (!b->evac || b->cls < 0 || !b->used) continue;
            if (b->pinned) {
                out->pinned_blocks++;
                if (b->pin_why < MG_COUNT(out->pinned_by)) out->pinned_by[b->pin_why]++;
                continue;
            }
            for (n = 0; n < b->bump; n++) {
                const u32 bit = 1u << (n & 31);
                u8 *from, *to;
                if (!(b->inuse[n >> 5] & bit)) continue;
                from = b->first + (size_t)n * b->cell;
                if (!may(from)) {
                    out->kept++;
                    continue;
                }
                to = copy_cell(b->cls);
                if (!to) {
                    /* No room after all: what is moved is moved, the rest stays (references are rewritten cell by cell). */
                    out->full = true;
                    if (any) out->blocks++;
                    return out->objects != 0;
                }
                memcpy(to, from, b->cell);
                rebased((mg_jobj *)(void *)to, from, b->cell);
                moved(from, to);
                *(u8 **)(void *)from = to;
                b->mark[n >> 5] |= bit;
                b->inuse[n >> 5] &= ~bit;
                b->used--;
                out->objects++;
                out->bytes += b->cell;
                any = true;
            }
            if (any) out->blocks++;
        }
    return out->objects != 0;
}

void *mg_dvm_heap_moved(void *p)
{
    block *b;
    u32 index;
    size_t off;
    if ((mg_addr)p - mg_dvm_evac_lo >= mg_dvm_evac_span) return p;
    b = block_of((mg_addr)p);
    if (!b || !b->evac || (u8 *)p < b->first) return p;
    off = (size_t)((u8 *)p - b->first);
    index = cell_index(b, off);
    if ((size_t)index * b->cell != off || !(b->mark[index >> 5] & (1u << (index & 31)))) return p;
    return *(void **)p;
}

/* The objects in use, a block at a time and the large ones in pieces, shared among the collector's threads (mg_dvm_gc_share). */
#define FIX_LARGE 64u
static struct {
    void (*fix)(void *o);
    volatile i32 next;
    u32 blocks, large_parts;
} FX;

static void fix_some(void *arg, int worker)
{
    (void)arg;
    (void)worker;
    for (;;) {
        u32 at = (u32)(mg_atomic_add(&FX.next, 1) - 1);
        if (at < FX.blocks) {
            block *b = arena_block(g_arenas[at / ARENA_BLOCKS], at % ARENA_BLOCKS);
            u32 words, w, j;
            if (b->cls < 0) continue;
            words = (b->bump + 31) / 32;
            for (w = 0; w < words; w++) {
                u32 live = b->inuse[w] & ~b->mark[w];
                for (j = 0; live; j++, live >>= 1)
                    if (live & 1) FX.fix(b->first + (size_t)(w * 32 + j) * b->cell);
            }
        } else if (at < FX.blocks + FX.large_parts) {
            u32 l = (at - FX.blocks) * FIX_LARGE, end = l + FIX_LARGE;
            if (end > g_nlarge) end = g_nlarge;
            for (; l < end; l++) FX.fix(g_large[l].start);
        } else {
            return;
        }
    }
}

u32 mg_dvm_heap_fixup(void (*fix)(void *o))
{
    FX.fix = fix;
    FX.next = 0;
    FX.blocks = g_narenas * ARENA_BLOCKS;
    FX.large_parts = (g_nlarge + FIX_LARGE - 1) / FIX_LARGE;
    return (u32)mg_dvm_gc_share(fix_some, NULL);
}

/* The plan's flags cleared and the lists made again; the moved cells freed first when `moved` (poisoned under the poison). */
static void compact_end(bool moved, bool poison)
{
    u32 i, k, w, j;
    for (i = 0; i < g_narenas; i++)
        for (k = 0; k < ARENA_BLOCKS; k++) {
            block *b = arena_block(g_arenas[i], k);
            if (!b->evac) continue;
            b->evac = b->pinned = false;
            b->pin_why = 0;
            if (b->cls < 0) continue;
            if (moved)
                for (w = 0; w < (b->bump + 31) / 32; w++) {
                    u32 gone = b->mark[w];
                    for (j = 0; gone; j++, gone >>= 1) {
                        u8 *cell;
                        if (!(gone & 1)) continue;
                        cell = b->first + (size_t)(w * 32 + j) * b->cell;
                        if (poison) {
                            memset(cell, 0xDB, b->cell);
                        } else {
                            ((free_cell *)(void *)cell)->next = b->free;
                            b->free = (free_cell *)(void *)cell;
                            b->nfree++;
                        }
                    }
                }
            memset(b->mark, 0, MARK_BYTES);
        }
    mg_dvm_evac_lo = ~(mg_addr)0;
    mg_dvm_evac_span = 0;
    room_lists_made(poison);
    spare_list_made();
}

void mg_dvm_heap_compact_done(bool poison) { compact_end(true, poison); }
void mg_dvm_heap_compact_drop(bool poison) { compact_end(false, poison); }
