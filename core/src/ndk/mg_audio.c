#include "mg_audio.h"

#include "../mg_core.h"
#include "../host/mg_host.h"
#include "../run/mg_run.h"

/* NEON where the compiler has it, as in mg_java_gfx.c and mg_java_camera.c. */
#if (MG_ARCH_ARM32 && defined(_MSC_VER)) || (defined(__GNUC__) && (defined(__ARM_NEON) || defined(__ARM_NEON__)))
#define MG_AUDIO_NEON 1
#include <arm_neon.h>
#else
#define MG_AUDIO_NEON 0
#endif

const char *megler_data_dir(void);

#define MAX_QUEUE 64

typedef struct queued {
    const u8 *data;
    u32 frames;
} queued;

struct mg_voice {
    int rate, channels, bits;
    bool is_float, playing, dead;
    u32 frame_bytes;
    queued queue[MAX_QUEUE];
    u32 head, count;
    u32 max_queue;                     /* buffers that may wait at once (mg_voice_set_queue_max), at most MAX_QUEUE */
    u32 pos;                           /* frame within the buffer being played */
    u32 frac;                          /* 16.16 fraction between that frame and the next */
    u32 step;                          /* source frames per output frame, 16.16 */
    float gain, gain_l, gain_r;
    int stream;                        /* Android's stream (STREAM_*), whose gain the mix applies too */
    u32 played;
    u64 position;
    mg_voice_done_fn done;
    void *done_user;
    u32 mixed_to;                      /* frames of the chunk being mixed it has given; less than a chunk: it ran dry there */
    bool resume;                       /* it stopped in the chunk for its callbacks, and the rest of the chunk is its still */
    bool carried;                      /* the frame being played is carry_l, carry_r: the last of a buffer that has ended */
    float carry_l, carry_r;
    u32 dry;                           /* frames of silence since it ran dry while playing (0: it has not) */
    bool edge;                         /* it played to the end of the last chunk and had no more then */
    struct mg_voice *next;
};

/*
 * A voice that ran dry while playing and was given more within two seconds: a gap in its sound, its feeding thread late
 * (as Android's "underrun" of a track). Said every ten seconds there was one: the mixer's own writes never run short,
 * the output's count of underruns does not see these.
 */
static u32 g_gaps, g_gap_frames, g_gap_longest;
static u64 g_gaps_said;

static void gaps_note(mg_voice *v)
{
    /* Under g_lock, before a chunk's mixing: the voice has something again. */
    if (v->dry && v->dry < 2 * MG_AUDIO_RATE) {
        g_gaps++;
        g_gap_frames += v->dry;
        if (v->dry > g_gap_longest) g_gap_longest = v->dry;
    }
    v->dry = 0;
    v->edge = false;
}

static void gaps_said(void)
{
    u64 now = mg_time_monotonic_ns();
    if (!g_gaps_said) g_gaps_said = now;
    if (now - g_gaps_said < 10000000000ull) return;
    if (g_gaps)
        mg_info("audio: 10 s: %u gaps in the app's sound, %.0f ms in all, the longest %.0f ms: a track ran dry, the thread that feeds it late",
                g_gaps, g_gap_frames * 1000.0 / MG_AUDIO_RATE, g_gap_longest * 1000.0 / MG_AUDIO_RATE);
    g_gaps = g_gap_frames = g_gap_longest = 0;
    g_gaps_said = now;
}

static mg_lock g_lock = MG_LOCK_INIT;
static mg_voice *g_voices;
/* Each Android stream's volume as a gain (mg_audio_stream_gain): 1 until Android's Settings lowers one. */
static float g_stream_gain[16] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 };
static mg_thread *g_mixer;
static bool g_host_open;
/* What hears each chunk as it is mixed, before the limiter (mg_audio_tap): the tests. */
static void (*volatile g_tap)(void *user, const float *mix, int frames);
static void *volatile g_tap_user;
/*
 * How many chunks in a row the mix has been silence -- no sample that is not zero in the 16 bits the output takes --
 * counted by the mixer's thread alone and read by anyone (mg_audio_heard_within). All ones: nothing has been heard yet.
 */
#define NEVER_HEARD 0xFFFFFFFFu
static volatile u32 g_silent_chunks = NEVER_HEARD;

/* One sample of a voice's own format as a float in -1..1. */
static float sample_at(const mg_voice *v, const u8 *frame, int channel)
{
    const u8 *p = frame + (size_t)channel * (size_t)(v->bits / 8);
    if (v->bits == 16) return (float)(i16)mg_rd16(p) / 32768.0f;
    if (v->bits == 8) return ((float)*p - 128.0f) / 128.0f;
    if (v->is_float) return mg_f(mg_rd32(p));
    return (float)(i32)mg_rd32(p) / 2147483648.0f;
}

/*
 * The mix to 16 bits (mg_audio.h): a limiter, not a hard clip, where voices summed go past full scale -- cut flat at 32767
 * they crackled (Kingdom Rush Vengeance's effects, many at once: peak 32766). A mix within full scale passes as it is.
 *
 * The gain moves across the chunk, from where the last chunk left it to what this one's peak allows: down by the chunk's
 * end, up over about a quarter of a second; what goes past full scale meanwhile is bent softly towards it. Before, the gain
 * came down at the chunk's first frame to keep its peak under 0.95, came back up a step at each chunk's start, and
 * everything over 0.9 was bent: harmless while an app's sound stayed low, but a song mastered near full scale set the gain
 * stepping a hundred times a second -- Spotify's music on 0.1.0.952, no longer 9.6 dB under it once Android's media volume
 * became Windows' own, sounded "as if too loud" at any volume, a buzz in it.
 */
void mg_audio_limit(const float *mix, i16 *out, int frames, float *gain)
{
    const int n = frames * 2;
    const float from = *gain;
    float peak = 0.0f, want, to;
    int i = 0;
#if MG_AUDIO_NEON
    {
        float32x4_t vp = vdupq_n_f32(0.0f);
        for (; i + 4 <= n; i += 4) vp = vmaxq_f32(vp, vabsq_f32(vld1q_f32(mix + i)));
        {
            float32x2_t p2 = vmax_f32(vget_low_f32(vp), vget_high_f32(vp));
            p2 = vpmax_f32(p2, p2);
            peak = vget_lane_f32(p2, 0);
        }
    }
#endif
    for (; i < n; i++) {
        const float a = mix[i] < 0 ? -mix[i] : mix[i];
        if (a > peak) peak = a;
    }
    want = peak > 1.0f ? 1.0f / peak : 1.0f;
    to = want < from ? want : from + (want - from) * 0.04f;
    if (from == 1.0f && to == 1.0f && peak <= 0.98f) {
        /* Common case: within 0.98 full scale and unity gain, convert directly to 16-bit PCM. */
        i = 0;
#if MG_AUDIO_NEON
        {
            const float32x4_t scale = vdupq_n_f32(32767.0f);
            for (; i + 8 <= n; i += 8) {
                const int32x4_t a = vcvtq_s32_f32(vmulq_f32(vld1q_f32(mix + i), scale));
                const int32x4_t b = vcvtq_s32_f32(vmulq_f32(vld1q_f32(mix + i + 4), scale));
                vst1q_s16(out + i, vcombine_s16(vqmovn_s32(a), vqmovn_s32(b)));
            }
        }
#endif
        for (; i < n; i++) out[i] = (i16)(i32)(mix[i] * 32767.0f);
    } else {
        const float dg = frames > 0 ? (to - from) / (float)frames : 0.0f;
        for (i = 0; i < n; i++) {
            const float g = from + dg * (float)(i / 2 + 1);
            float x = mix[i] * g, a = x < 0 ? -x : x, s;
            if (a > 0.98f) {
                /* (0.98 to 1 and beyond into 0.98 to 1: a + k / (1 + k) with k the excess over 0.98, scaled.) */
                const float k = (a - 0.98f) * 50.0f;
                a = 0.98f + 0.02f * k / (1.0f + k);
                x = x < 0 ? -a : a;
            }
            s = x * 32767.0f;
            out[i] = (i16)(s > 32767.0f ? 32767 : s < -32768.0f ? -32768 : (i32)s);
        }
    }
    *gain = to;
}

/* The first buffer leaves the queue, played (or, its last frame kept, as good as played). Called with the lock held. */
static void dequeue(mg_voice *v)
{
    v->pos -= v->queue[v->head].frames;
    v->head = (v->head + 1) % MAX_QUEUE;
    v->count--;
    v->played++;
}

/*
 * Adds a voice to the mix from frame `from` of the chunk to `frames`, or to where its queue runs dry (v->mixed_to). Returns
 * how many of its buffers ended. Called with the lock held.
 *
 * With `tell_first`, it stops where a buffer has ended and before anything of the next is read, for the mixer to call the
 * app's callbacks first and come back: Android's player copies a buffer out of the app's memory before it says the buffer
 * is done, and it says so before it reads a byte of the next (libwilhelm's audioTrack_callBack_pullFromBuffQueue: the
 * callback pending from the last pull is called at the start of the next). An app may rely on that and hand the same
 * memory to the queue again and again, filled anew in each callback -- the GameMaker runner of UNDERTALE's port, with a
 * queue of two buffers. Here, where the app's buffers are read in place and the callbacks came only once the chunk was
 * mixed, the next buffer's start was the old sound up to the chunk's end, and the new from there: a jump at almost every
 * buffer's end and at the mixer's 10 ms chunks after it, the sound played twice in pieces (0.1.0.884 on a Lumia 640 XL,
 * a crackle, issue #85). Between two frames of a voice of another rate, where the next frame is the next buffer's, this
 * buffer's last is kept (v->carried) and the buffer ends before the next is read, as the copy Android's resampler reads.
 */
static u32 mix_voice(mg_voice *v, float *mix, int from, int frames, bool tell_first)
{
    const float gl = v->gain * v->gain_l * g_stream_gain[v->stream], gr = v->gain * v->gain_r * g_stream_gain[v->stream];
    u32 ended = 0, step;
    int i = from;
    /* Fast path for 16-bit PCM at the mixer's own rate (44.1 kHz stereo or mono): contiguous runs without per-sample dispatch. */
    if (v->bits == 16 && v->step == 0x10000u && v->frac == 0u && !v->carried && (v->channels == 1 || v->channels == 2)) {
        const float sl = gl * (1.0f / 32768.0f), sr = gr * (1.0f / 32768.0f);
        while (i < frames) {
            u32 avail, run;
            while (v->count && v->pos >= v->queue[v->head].frames) {
                dequeue(v);
                ended++;
            }
            if ((ended && tell_first) || !v->count) break;
            avail = v->queue[v->head].frames - v->pos;
            run = (u32)(frames - i) < avail ? (u32)(frames - i) : avail;
            if (v->channels == 2) {
                const i16 *s = (const i16 *)(const void *)(v->queue[v->head].data + (size_t)v->pos * 4u);
                float *d = mix + (size_t)i * 2u;
                u32 k = 0;
#if MG_AUDIO_NEON
                {
                    const float gains[4] = { sl, sr, sl, sr };
                    const float32x4_t vg = vld1q_f32(gains);
                    for (; k + 4u <= run; k += 4u) {
                        const int16x8_t raw = vld1q_s16(s + k * 2u);
                        const float32x4_t f0 = vcvtq_f32_s32(vmovl_s16(vget_low_s16(raw)));
                        const float32x4_t f1 = vcvtq_f32_s32(vmovl_s16(vget_high_s16(raw)));
                        vst1q_f32(d + k * 2u, vmlaq_f32(vld1q_f32(d + k * 2u), f0, vg));
                        vst1q_f32(d + k * 2u + 4u, vmlaq_f32(vld1q_f32(d + k * 2u + 4u), f1, vg));
                    }
                }
#endif
                for (; k < run; k++) {
                    d[k * 2u] += (float)s[k * 2u] * sl;
                    d[k * 2u + 1u] += (float)s[k * 2u + 1u] * sr;
                }
            } else {
                const i16 *s = (const i16 *)(const void *)(v->queue[v->head].data + (size_t)v->pos * 2u);
                float *d = mix + (size_t)i * 2u;
                u32 k;
                for (k = 0; k < run; k++) {
                    const float x = (float)s[k];
                    d[k * 2u] += x * sl;
                    d[k * 2u + 1u] += x * sr;
                }
            }
            i += (int)run;
            v->pos += run;
            v->position += run;
        }
        if (i == frames)
            while (v->count && v->pos >= v->queue[v->head].frames) {
                dequeue(v);
                ended++;
            }
        if (!v->count) v->pos = v->frac = 0;
        v->mixed_to = (u32)i;
        return ended;
    }
    for (; i < frames; i++) {
        float l, r;
        if (!v->carried) {
            while (v->count && v->pos >= v->queue[v->head].frames) {
                dequeue(v);
                ended++;
            }
            if ((ended && tell_first) || !v->count) break;
            /* Fast inner run for resampled 16-bit stereo PCM while pos + 1 stays inside the current buffer. */
            if (v->bits == 16 && v->channels == 2 && v->pos + 1 < v->queue[v->head].frames) {
                const i16 *s = (const i16 *)(const void *)v->queue[v->head].data;
                const u32 limit = v->queue[v->head].frames - 1u;
                const float sl = gl * (1.0f / 32768.0f), sr = gr * (1.0f / 32768.0f);
                const float inv65536 = 1.0f / 65536.0f;
                u32 pos = v->pos, frac = v->frac;
                const u32 vstep = v->step;
                u64 moved = 0;
                for (; i < frames && pos < limit; i++) {
                    const float t = (float)frac * inv65536;
                    const float l0 = (float)s[pos * 2u], r0 = (float)s[pos * 2u + 1u];
                    const float l1 = (float)s[pos * 2u + 2u], r1 = (float)s[pos * 2u + 3u];
                    mix[i * 2] += (l0 + (l1 - l0) * t) * sl;
                    mix[i * 2 + 1] += (r0 + (r1 - r0) * t) * sr;
                    frac += vstep;
                    step = frac >> 16;
                    frac &= 0xFFFFu;
                    pos += step;
                    moved += step;
                }
                v->pos = pos;
                v->frac = frac;
                v->position += moved;
                if (i >= frames) break;
                /* Re-evaluate the boundary frame i with the general path (carry / dequeue). */
                i--;
                continue;
            }
            {
                const u8 *frame = v->queue[v->head].data + (size_t)v->pos * v->frame_bytes;
                l = sample_at(v, frame, 0);
                r = v->channels > 1 ? sample_at(v, frame, 1) : l;
            }
        } else {
            l = v->carry_l;
            r = v->carry_r;
        }
        if (v->frac) {
            /*
             * Between two frames of a voice of another rate: the line from this one to the next (in the next buffer, at the
             * end of this one), where the nearest frame alone dropped or doubled one in every dozen of a 48 kHz voice's at
             * 44.1 and Kingdom Rush Vengeance's music crackled.
             */
            const float t = (float)v->frac / 65536.0f;
            const u8 *next;
            float nl, nr;
            if (v->carried) {
                if (!v->count) break;              /* (the next buffer has not come yet) */
                next = v->queue[v->head].data;
            } else if (v->pos + 1 < v->queue[v->head].frames) {
                next = v->queue[v->head].data + (size_t)(v->pos + 1) * v->frame_bytes;
            } else {
                v->carry_l = l;
                v->carry_r = r;
                v->carried = true;
                v->pos = v->queue[v->head].frames; /* (dequeue leaves 0) */
                dequeue(v);
                ended++;
                if (tell_first || !v->count) break;
                next = v->queue[v->head].data;
            }
            nl = sample_at(v, next, 0);
            nr = v->channels > 1 ? sample_at(v, next, 1) : nl;
            l += (nl - l) * t;
            r += (nr - r) * t;
        }
        mix[i * 2] += l * gl;
        mix[i * 2 + 1] += r * gr;
        v->frac += v->step;
        step = v->frac >> 16;
        v->frac &= 0xFFFF;
        v->position += step;
        if (v->carried && step) {
            v->carried = false;
            v->pos = step - 1;
        } else if (!v->carried) {
            v->pos += step;
        }
    }
    /* A buffer played to its last frame with the chunk is done now: its callback is called with this chunk's. */
    if (i == frames && !v->carried)
        while (v->count && v->pos >= v->queue[v->head].frames) {
            dequeue(v);
            ended++;
        }
    if (!v->count && !v->carried) v->pos = v->frac = 0;
    v->mixed_to = (u32)i;
    return ended;
}

/*
 * The flag "record-audio": what the mixer puts out, from the first sound on
 * and for half a minute, written to megler-audio.wav in the data folder. With
 * "record-film" instead, the half minute starts as a film's sound does. Nobody
 * at the PC hears a phone; a file can be fetched and looked at (is it music
 * or noise, is it clipped, are there gaps).
 */
enum { RECORD_SECONDS = 30 };
static i16 *g_record;
static u32 g_record_frames;
static int g_recording = -1;           /* -1 not asked yet, 0 no (or done), 1 waiting for sound or recording, 2 waiting for a film */
static bool g_record_silence;          /* a film's half minute starts at once, quiet or not */

static void record_asked(void)
{
    if (g_recording < 0) g_recording = mg_flag("record-audio") ? 1 : mg_flag("record-film") ? 2 : 0;
}

void mg_audio_film_begins(void)
{
    record_asked();
    if (g_recording == 2) {
        g_record_silence = true;
        g_recording = 1;
    }
}

static void record(const i16 *out, u32 frames)
{
    const u32 want = RECORD_SECONDS * MG_AUDIO_RATE;
    u32 i, n;
    bool loud = false;
    record_asked();
    if (g_recording != 1) return;
    for (i = 0; i < frames * 2 && !loud; i++) loud = out[i] > 64 || out[i] < -64;
    if (!g_record_frames && !loud && !g_record_silence) return;
    if (!g_record) g_record = (i16 *)mg_alloc((size_t)want * 4);
    n = frames < want - g_record_frames ? frames : want - g_record_frames;
    memcpy(g_record + (size_t)g_record_frames * 2, out, (size_t)n * 4);
    g_record_frames += n;
    if (g_record_frames == want) {
        const char *dir = megler_data_dir();
        char *path = mg_sprintf("%s/megler-audio.wav", dir && dir[0] ? dir : ".");
        u32 bytes = want * 4;
        u8 *wav = (u8 *)mg_alloc(44 + (size_t)bytes);
        static const u8 head[44] = { 'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0,
                                     0, 0, 0, 0, 0, 0, 0, 0, 4, 0, 16, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0 };
        u32 v;
        memcpy(wav, head, 44);
        v = 36 + bytes;
        memcpy(wav + 4, &v, 4);
        v = MG_AUDIO_RATE;
        memcpy(wav + 24, &v, 4);
        v = MG_AUDIO_RATE * 4;
        memcpy(wav + 28, &v, 4);
        memcpy(wav + 40, &bytes, 4);
        memcpy(wav + 44, g_record, bytes);
        mg_info("audio: %d seconds of the mixer's output %s %s", RECORD_SECONDS, mg_file_write_all(path, wav, 44 + (size_t)bytes) ? "written to" : "could NOT be written to",
                path);
        free(wav);
        free(path);
        free(g_record);
        g_record = NULL;
        g_recording = 0;
    }
}

static MG_HOSTCB void mixer_thread(void *arg)
{
    static float mix[MG_AUDIO_CHUNK * 2];
    static i16 out[MG_AUDIO_CHUNK * 2];
    u64 next = mg_time_monotonic_ns();
    (void)arg;
    for (;;) {
        const megler_run_config *run = mg_run_config();
        struct { mg_voice *v; u32 ended; mg_voice_done_fn fn; void *user; } done[32];
        int ndone = 0, i;
        bool mixed = false, heard = false;
        mg_voice *v, **link;
        memset(mix, 0, sizeof(mix));
        /*
         * A voice whose queue runs dry within the chunk has its callbacks called, and what they queued is mixed into the rest of
         * the same chunk. An app that keeps one buffer queued and gives the next from its callback (cocos2d-x's mixer: 512
         * frames at a time) was heard for 512 frames of every 882, the rest of the second chunk silent until the next one
         * began: Kingdom Rush Vengeance's crackle, 50 gaps a second. Android's audio thread asks for the next buffer as the
         * last one runs out, and plays on. And a voice stops where each of its buffers ends, for its callback to be called
         * before the next is read, as Android's player does (mix_voice): a round for each buffer that ends in the chunk; in
         * the last round they are played on, the callbacks after (buffers of fewer than fourteen frames).
         */
        {
            enum { ROUNDS = 32 };
            int round;
            for (round = 0; round < ROUNDS; round++) {
                bool again = false;
                ndone = 0;
                mg_lock_acquire(&g_lock);
                for (link = &g_voices; (v = *link) != NULL;) {
                    if (v->dead) {
                        *link = v->next;
                        free(v);
                        continue;
                    }
                    if (round == 0) {
                        v->mixed_to = 0;
                        v->resume = true;
                        if ((v->dry || v->edge) && (v->count || v->carried || !v->playing)) gaps_note(v);
                    }
                    if (v->resume && v->playing && (v->count || v->carried) && v->mixed_to < MG_AUDIO_CHUNK) {
                        const u32 from = v->mixed_to;
                        u32 ended = mix_voice(v, mix, (int)from, MG_AUDIO_CHUNK, round < ROUNDS - 1);
                        if (v->mixed_to > from) mixed = true;
                        v->resume = ended && v->mixed_to < MG_AUDIO_CHUNK;
                        if (v->resume) again = true;
                        if (ended && v->done && ndone < (int)MG_COUNT(done)) {
                            done[ndone].v = v;
                            done[ndone].ended = ended;
                            done[ndone].fn = v->done;
                            done[ndone].user = v->done_user;
                            ndone++;
                        }
                    } else {
                        v->resume = false;              /* (nothing more of it in this chunk) */
                    }
                    link = &v->next;
                }
                mg_lock_release(&g_lock);
                /* The app refills its queue from here, as it does from Android's audio thread. */
                for (i = 0; i < ndone; i++) {
                    u32 k;
                    for (k = 0; k < done[i].ended; k++) done[i].fn(done[i].v, done[i].user);
                }
                if (!again) break;
            }
            mg_lock_acquire(&g_lock);
            for (v = g_voices; v; v = v->next)
                if (!v->dead && v->playing && !v->count && !v->carried) {
                    /* (Ran dry in this chunk after some of it, or silent all of it since.) */
                    if (v->dry) v->dry += MG_AUDIO_CHUNK;
                    else if (v->mixed_to > 0 && v->mixed_to < MG_AUDIO_CHUNK) v->dry = MG_AUDIO_CHUNK - v->mixed_to;
                    else if (v->mixed_to == MG_AUDIO_CHUNK) v->edge = true;
                    else if (v->edge) v->dry = MG_AUDIO_CHUNK, v->edge = false;
                    if (v->dry > 4 * MG_AUDIO_RATE) v->dry = 4 * MG_AUDIO_RATE;
                }
            mg_lock_release(&g_lock);
            gaps_said();
        }
        if (g_tap) g_tap(g_tap_user, mix, MG_AUDIO_CHUNK);
        /*
         * Whether anything of this chunk is heard: a voice playing zeroes, or too low for 16 bits (a sample is cut towards
         * zero below), is silence.
         */
        for (i = 0; mixed && !heard && i < MG_AUDIO_CHUNK * 2; i++) heard = mix[i] * 32767.0f >= 1.0f || mix[i] * 32767.0f <= -1.0f;
        if (heard) {
            g_silent_chunks = 0;
            /* (Heard in the background: the system timer's finer tick back, mg_run_timer_check.) */
            if (mg_run_paused()) mg_run_timer_check();
        }
        else if (g_silent_chunks < NEVER_HEARD - 1) g_silent_chunks++;
        /*
         * An app that has ended is heard no more, and the shell's output is given nothing of it: YouTube, ended, had the mixer
         * hand the output a hundred blocks of silence a second for five hours, to Windows an app playing, never suspended, and
         * an Elite x3's battery went from 90% to 1% (0.1.0.695). What its threads still queue is consumed at the mixer's own
         * pace, as with no output.
         */
        if (g_host_open && run->audio.write && !mg_run_over()) {
            static float limit_gain = 1.0f;
            mg_audio_limit(mix, out, MG_AUDIO_CHUNK, &limit_gain);
            record(out, MG_AUDIO_CHUNK);
            /* Silence is written too: the output paces the mixer, and write returns when there is room for more. */
            run->audio.write(run->audio.user, out, MG_AUDIO_CHUNK);
        } else {
            u64 now;
            next += 10000000ull;
            now = mg_time_monotonic_ns();
            if (next > now) mg_sleep_ns(next - now);
            else if (now - next > 200000000ull) next = now;
        }
    }
}

bool mg_audio_heard_within(u32 ms)
{
    const u32 silent = g_silent_chunks;
    return silent != NEVER_HEARD && (u64)silent * (MG_AUDIO_CHUNK * 1000 / MG_AUDIO_RATE) < ms;
}

/*
 * The mixer's thread, started with the first voice, and the run's output, opened then. An output the run names later
 * (another run in the same process: the tests) is opened when the next voice is made; the one tried is not tried again.
 */
static bool g_open_asked;
static bool (MEGLER_CB *g_open_tried)(void *user, int rate);

static void ensure_mixer(void)
{
    const megler_run_config *run = mg_run_config();
    if (g_mixer && g_open_asked && run->audio.open == g_open_tried) return;
    mg_lock_acquire(&g_lock);
    if (!g_open_asked || run->audio.open != g_open_tried) {
        g_open_asked = true;
        g_open_tried = run->audio.open;
        g_host_open = run->audio.open && run->audio.open(run->audio.user, MG_AUDIO_RATE);
        if (!g_host_open) mg_warn("audio: no output; the app's sound is consumed silently");
    }
    /*
     * The apps' own code runs on this thread: OpenSL ES buffer queues' callbacks and AAudio's data callbacks, where a
     * game mixes its sound. Android has them on a thread with pthread's default stack, a megabyte, and a game's frames
     * there are what it likes: Smash Hit's QiAudio::fillBuffer and QiAudioChannel::fillBuffer take 128 KB each, the
     * second inside the first once a channel plays. On the 256 KB this thread had, the second's first store was below
     * the stack -- a fault Windows has no stack to dispatch, so the process ended with nothing said, when the game's
     * first channel played (0.1.0.690: closed after the splash screen).
     */
    if (!g_mixer) g_mixer = mg_thread_start(mixer_thread, NULL, ((size_t)1 << 20) + MG_STACK_FAULT_ROOM, "audio-mixer");
    mg_lock_release(&g_lock);
}

mg_voice *mg_voice_create(int rate, int channels, int bits, bool is_float)
{
    mg_voice *v;
    if (rate < 4000 || rate > 192000 || channels < 1 || channels > 8 || (bits != 8 && bits != 16 && bits != 32)) return NULL;
    v = (mg_voice *)mg_alloc(sizeof(*v));
    v->rate = rate;
    v->channels = channels;
    v->bits = bits;
    v->is_float = is_float;
    v->frame_bytes = (u32)(channels * bits / 8);
    v->step = (u32)(((u64)rate << 16) / MG_AUDIO_RATE);
    v->gain = v->gain_l = v->gain_r = 1.0f;
    v->stream = 3;
    v->max_queue = MAX_QUEUE;
    ensure_mixer();
    mg_lock_acquire(&g_lock);
    v->next = g_voices;
    g_voices = v;
    mg_lock_release(&g_lock);
    return v;
}

void mg_voice_destroy(mg_voice *v)
{
    if (!v) return;
    mg_lock_acquire(&g_lock);
    v->playing = false;
    v->done = NULL;
    v->dead = true;                    /* the mixer frees it: it may be in the middle of this voice's callbacks */
    mg_lock_release(&g_lock);
}

bool mg_voice_enqueue(mg_voice *v, const void *data, u32 bytes)
{
    bool ok = false;
    mg_lock_acquire(&g_lock);
    if (v->count < v->max_queue && bytes >= v->frame_bytes) {
        queued *q = &v->queue[(v->head + v->count) % MAX_QUEUE];
        q->data = (const u8 *)data;
        q->frames = bytes / v->frame_bytes;
        v->count++;
        ok = true;
    }
    mg_lock_release(&g_lock);
    return ok;
}

void mg_voice_set_queue_max(mg_voice *v, u32 max)
{
    mg_lock_acquire(&g_lock);
    v->max_queue = max && max < MAX_QUEUE ? max : MAX_QUEUE;
    mg_lock_release(&g_lock);
}

void mg_voice_clear(mg_voice *v)
{
    mg_lock_acquire(&g_lock);
    v->head = v->count = v->pos = v->frac = 0;
    v->carried = false;
    v->played = 0;
    mg_lock_release(&g_lock);
}

void mg_voice_set_playing(mg_voice *v, bool playing)
{
    mg_lock_acquire(&g_lock);
    v->playing = playing;
    mg_lock_release(&g_lock);
}

void mg_voice_set_gain(mg_voice *v, float gain) { v->gain = gain < 0 ? 0 : gain; }

void mg_voice_set_gains(mg_voice *v, float left, float right)
{
    v->gain_l = left < 0 ? 0 : left;
    v->gain_r = right < 0 ? 0 : right;
}

void mg_voice_set_stream(mg_voice *v, int stream) { v->stream = stream >= 0 && stream < 16 ? stream : 3; }

int mg_voice_stream(const mg_voice *v) { return v ? v->stream : 3; }
float mg_audio_stream_gain_of(int stream) { return stream >= 0 && stream < 16 ? g_stream_gain[stream] : 1.0f; }

void mg_audio_stream_gain(int stream, float gain)
{
    if (stream < 0 || stream >= 16) return;
    g_stream_gain[stream] = gain < 0 ? 0 : gain > 1 ? 1 : gain;
}

void mg_voice_set_rate(mg_voice *v, int rate)
{
    if (rate < 1000 || rate > 400000) return;
    mg_lock_acquire(&g_lock);
    v->rate = rate;
    v->step = (u32)(((u64)rate << 16) / MG_AUDIO_RATE);
    mg_lock_release(&g_lock);
}

void mg_voice_set_done(mg_voice *v, mg_voice_done_fn fn, void *user)
{
    mg_lock_acquire(&g_lock);
    v->done = fn;
    v->done_user = user;
    mg_lock_release(&g_lock);
}

u32 mg_voice_queued(mg_voice *v) { return v->count; }
u32 mg_voice_played(mg_voice *v) { return v->played; }
u64 mg_voice_position(mg_voice *v) { return v->position; }

void mg_audio_tap(void (*fn)(void *user, const float *mix, int frames), void *user)
{
    g_tap = NULL;
    g_tap_user = user;
    g_tap = fn;
}
