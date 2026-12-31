/* Single-threaded ring test. The phone's callback and recorder are driven
   explicitly so a late packet and a recorder takeover are reproducible. */
#define MG_WP81
#include "../../core/src/ndk/mg_mic.c"
#include <stdio.h>
#include <assert.h>

void *mg_alloc(size_t n) { return calloc(1, n); }
void mg_lock_init(mg_lock *l) {}
void mg_lock_acquire(mg_lock *l) {}
void mg_lock_release(mg_lock *l) {}
void mg_cond_init(mg_cond *c) {}
void mg_cond_broadcast(mg_cond *c) {}
bool mg_cond_wait_ns(mg_cond *c, mg_lock *l, u64 ns) { return false; }

static int stops;
static bool start(void *user, int rate, int channels) { return rate == 4000; }
static void stop(void *user) {
    const int16_t late[2] = {99, 100};
    ++stops;
    megler_microphone_push(late, 1);
}

int main(void) {
    megler_microphone_host host = {NULL, start, stop};
    static i16 samples[21000], out[16000];
    for (int i = 0; i < 21000; i++) samples[i] = (i16)i;
    u32 t = mg_mic_start(&host, 4000, 2);
    assert(t);
    megler_microphone_push(samples, 7000);
    assert(mg_mic_read(t, out, 12000, false) == 12000);
    assert(!memcmp(samples, out, 12000 * sizeof(i16)));
    megler_microphone_push(samples+14000, 3500);
    mg_mic_stop(t);
    assert(mg_mic_read(t, out, 16000, true) == 9000);
    assert(!memcmp(samples+12000, out, 9000 * sizeof(i16)));
    assert(!MIC.ring && stops == 1);
    t = mg_mic_start(&host, 4000, 2);
    megler_microphone_push(samples, 10500);
    assert(mg_mic_read(t, out, 16000, false) == 16000);
    assert(!memcmp(samples+5000, out, 16000 * sizeof(i16)));
    u32 next = mg_mic_start(&host, 4000, 1);
    assert(next && stops == 2 && !mg_mic_read(t, out, 1, true));
    assert(!mg_mic_read(next, out, 1, false));
    assert(mg_mic_read(next, out, 8, true) == 8);
    for (int i = 0; i < 8; ++i) assert(!out[i]);
    mg_mic_stop(next);
    assert(!mg_mic_start(&host, 44100, 1) && !MIC.ring);
    puts("Microphone wrap, overflow, drain, takeover, timeout and failed start passed");
}
