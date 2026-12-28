/* The Java driver's own interface to the rest of the core and to the tests (mg_java.c). */
#ifndef MG_JAVA_H
#define MG_JAVA_H

#include "../../include/megler.h"
#include "../mg_base.h"
#include "../jni/mg_jni.h"

#ifdef __cplusplus
extern "C" {
#endif

/* What the running Java app has done so far: pictures handed to the shell, and turns of its main loop that asked for input. */
typedef struct mg_java_stats {
    volatile i32 frames;
    volatile i32 polls;
} mg_java_stats;
void mg_java_get_stats(mg_java_stats *out);
/*
 * For the tests: every frame a window draws in part (its dirty region) is checked against the same frame drawn whole, and a
 * difference is a line in the log ("ViewRoot: ... drawn in part missed"). Set before the app starts. Costs a second drawing
 * of the screen per frame.
 */
void mg_java_check_partial(bool on);
/*
 * Whether the app's main thread has ended, and how: the status and the
 * reason mg_run_ended was given. For a test that starts the driver itself, on
 * a host where megler_run refuses every app because guest code cannot run
 * there -- which a Java app without native libraries does not need.
 */
bool mg_java_ended(int *status, const char **reason);
/* The app is being suspended (megler_settle_files): what the JIT compiled since its caches were last written, written now. */
void mg_java_suspending(void);
/*
 * One of the APKs by the framework's number (megler.Native.addApk's answer; 0 the app's): NULL for a number that names
 * none. For mg_java_ndk.c's AAssetManager_fromJava, which gives native code the APKs of another package's AssetManager.
 * An APK once opened stays open while the app runs.
 */
struct mg_zip;
const struct mg_zip *mg_java_apk(int number);

/*
 * The shell's keyboard (megler.h, megler_keyboard_host): text, editing keys, the keyboard put away by the user, and how much of
 * the surface it covers. From any thread; queued for the app's main thread. Nothing happens when no Java app runs.
 */
void mg_java_text(const char *utf8);
/* megler_sms_received, megler_call_logged: queued for the app's main thread (megler.Phone, Native.pollPhone). */
void mg_java_phone_sms(const char *from, const char *body, i64 time_ms);
void mg_java_phone_call(const char *number, i64 time_ms, int type, int duration_s);
/* megler_pick_done: the answer of the phone's picker or camera, queued for the app's main thread (megler.Pickers, Native.pickAnswer). */
void mg_java_picked(unsigned id, int status, int count, const char *const *names);
void mg_java_text_key(int key);
void mg_java_keyboard_closed(void);
/* An activity of the app another app asks for (megler_start_activity): started from the main loop. */
void mg_java_start_activity(const char *activity_class);
void mg_java_keyboard_height(int pixels);
/* How much of each edge of the surface the phone's bars cover (megler.h, megler_set_insets). Kept for the next app when none runs. */
void mg_java_set_insets(int left, int top, int right, int bottom);
/* The phone's accent colour and night (megler.h, megler_set_theme), for the next app to read as it starts. */
bool mg_java_night(void);
void mg_java_set_theme(uint32_t accent_argb, bool night);
/*
 * Memory running short, told to the app as Android tells it (mg_java.c, memory_look): the onTrimMemory level for the
 * addresses free and their largest stretch (where `addresses`: a 32-bit host) and the use against the limit (where there is
 * one) -- 0, 5, 10 or 15 -- and whether memory is back, the level to be forgotten. And for the tests, the measures it goes
 * by, in MB (-1: as measured; the limit's -1 leaves the use measured too).
 */
int mg_java_trim_level(bool addresses, u32 free_mb, u32 largest_mb, u64 used, u64 limit, bool *recovered);
void mg_java_memory_measures_test(int free_mb, int largest_mb, int used_mb, int limit_mb);
/*
 * The threads by name, as the census says them ("java: threads by name"): the runtime's by their java.lang.Thread's names,
 * the app's native threads by the names native code gave them, each run of digits made '#', the most first.
 */
bool mg_java_threads_by_name(char *out, size_t cap);

/* mg_java_sqlite.c: megler.Sqlite's native methods, on the SQLite compiled into the core -- or, in a build without it, their refusal. */
const mg_jhle *mg_java_sqlite_natives(void);
/* android.app.NativeActivity and android.view.InputQueue: an app's own activity on top of NativeActivity (mg_java_ndk.c). */
const mg_jhle *mg_java_ndk_natives(void);
/* megler.Audio: AudioTrack, MediaPlayer and SoundPool (mg_java_audio.c). */
const mg_jhle *mg_java_audio_natives(void);

/*
 * megler.MediaCodecNative: the decoders behind MediaCodec, over the shell's (megler_codec_host; mg_java_media.c). The host
 * is copied; NULL or one left zero lists no decoder. Set it before the app's code runs.
 */
const mg_jhle *mg_java_media_natives(void);
void mg_java_media_set_host(const megler_codec_host *host);
/*
 * The same decoders without Java, as the natives use them, for the tests. A codec is made for a MIME type and configured
 * with what MediaFormat says (csd-0 to csd-2: NULL or empty when not there); each decode is one queued buffer with
 * MediaCodec's flags (2 codec-specific data, 4 the end of the stream). Frames come in display order with info = { time,
 * width, height }; sound as 16-bit PCM in a block to free(), info = { time, rate, channels }.
 */
typedef struct mg_mcodec mg_mcodec;
typedef struct mg_mframe mg_mframe;
bool mg_mcodec_supported(const char *mime);
/* How large and how fast a picture decoder's pictures may be (megler_codec_host.limits), the longer side first; 1920 x
   1088 at 30 where the shell cannot say. */
void mg_mcodec_limits(const char *mime, megler_codec_limits *out);
/*
 * Whether the phone decodes MEGLER_CODEC_H264 or _H265 on its graphics processor, by the shell's limits (their `hardware`:
 * on Windows, a DXVA decoder profile of that kind): 1 yes, 0 no, -1 where the shell cannot say (no limits from it). Said
 * once in the log ("media: the phone decodes H.265 on its graphics processor: no"). After mg_java_media_set_host.
 */
int mg_mcodec_gpu_decodes(int kind);
/*
 * Compatibility profiles (mg_java_compat.c): what Megler tells a known app of its own accord on a phone where it needs it
 * (TikTok Lite where no H.265 is decoded on the graphics processor). Decided for the app's package before its runtime
 * starts, after mg_java_media_set_host and the flags string-swap- (its string swaps follow theirs); said in the log; off
 * with the flag no-compat-profile. Then the name of the one applied (NULL: none), its API level (0: none) and its system
 * properties, the user's props.txt to go over them.
 */
void mg_java_compat_decide(const char *package, int min_sdk);
#ifdef MG_WP81
bool mg_java_facebook_lite(void);
#endif
const char *mg_java_compat_name(void);
int mg_java_compat_sdk(void);
void mg_java_compat_props_each(void (*fn)(const char *name, const char *value, void *user), void *user);
mg_mcodec *mg_mcodec_create(const char *mime);
bool mg_mcodec_configure(mg_mcodec *c, i32 width, i32 height, i32 rate, i32 channels, const u8 *const csd[3], const size_t csd_size[3]);
/* AAC's DRC keys (aac-target-ref-level, aac-encoded-target-level, aac-drc-cut-level, aac-drc-boost-level,
   aac-drc-heavy-compression, aac-drc-effect-type), before configure; INT32_MIN for one the format has not. */
void mg_mcodec_set_drc(mg_mcodec *c, const i32 v[6]);
void mg_mcodec_decode(mg_mcodec *c, const u8 *data, size_t size, i64 time_us, i32 flags);
mg_mframe *mg_mcodec_next_frame(mg_mcodec *c, i64 info[3]);
u8 *mg_mcodec_next_pcm(mg_mcodec *c, i64 info[3], size_t *bytes);
/* The frame's picture in memory: one on the graphics processor is read into it the first time (NULL where it cannot be). */
const megler_codec_picture *mg_mcodec_frame_picture(mg_mframe *f);
/* Whether the frame's picture is on the graphics processor (MEGLER_CODEC_GPU), until it is read into memory. */
bool mg_mcodec_frame_on_gpu(const mg_mframe *f);
/* The frame's picture shown as the newest of the gfx host's texture `texture_id`, where it is on the graphics processor:
   megler_codec_host.show_picture's 0 (not), 1 (for the view to draw) or 2 (shown already, under the views). */
int mg_mcodec_frame_show(mg_mframe *f, i32 texture_id);
/* A picture into memory of the core's bitmaps (B, G, R, A, top row first), as much of it as fits. */
bool mg_mcodec_render(const megler_codec_picture *p, void *bgra, i32 width, i32 height, i32 stride);
void mg_mcodec_free_frame(mg_mframe *f);
void mg_mcodec_flush(mg_mcodec *c);
/* Whether the codec has failed for good (its AAC decoder could not be made again at a flush): MediaCodec's error state. */
bool mg_mcodec_failed(mg_mcodec *c);
void mg_mcodec_destroy(mg_mcodec *c);
/* width << 16 | height: as configured, then the latest picture's. */
i32 mg_mcodec_size(mg_mcodec *c);

/*
 * megler.CameraNative: the cameras behind android.hardware.Camera, over the shell's (megler_camera_host; mg_java_camera.c). The
 * host is copied; NULL or one left zero has no camera. Set it before the app's code runs. When the app ends, whatever it left
 * open is closed (mg_java_camera_close_all).
 */
const mg_jhle *mg_java_camera_natives(void);
void mg_java_camera_set_host(const megler_camera_host *host);
/*
 * megler.LocationNative: the phone's location behind android.location.LocationManager, over the shell's (megler_location_host;
 * mg_java_location.c). The host is copied; NULL or one left zero finds nothing. The same without Java for the tests:
 * whether the app may have it (MEGLER_LOCATION_*, the user asked first with `ask`), start and stop, the newest fix.
 */
const mg_jhle *mg_java_location_natives(void);
void mg_java_location_set_host(const megler_location_host *host);
int mg_jlocation_access(bool ask);
bool mg_jlocation_start(int interval_ms);
void mg_jlocation_stop(void);
bool mg_jlocation_last(megler_location *fix);
/* megler.Sensors: the phone's sensors behind android.hardware.SensorManager, over ndk/mg_sensors.c (mg_java_sensors.c). */
const mg_jhle *mg_java_sensors_natives(void);
/* megler.Bluetooth: the phone's Bluetooth LE radio behind android.bluetooth, over run/mg_bluetooth.c (mg_java_bluetooth.c). */
const mg_jhle *mg_java_bluetooth_natives(void);
/* megler.Nfc: the phone's NFC for android.nfc (mg_java_nfc.c, over run/mg_nfc.c). */
const mg_jhle *mg_java_nfc_natives(void);
/*
 * megler.WifiNative: the phone's Wi-Fi behind android.net.wifi.WifiManager, over the shell's (megler_wifi_host;
 * mg_java_wifi.c). The host is copied; NULL or one left zero has no Wi-Fi. The same without Java for the tests: whether the
 * phone can scan (MEGLER_WIFI_*; Windows asked first with `ask`), a scan (the networks' number, -1 for none; what it finds
 * said in the log, the first scans one by one and then once a minute), and the network the phone is connected to.
 */
const mg_jhle *mg_java_wifi_natives(void);
void mg_java_wifi_set_host(const megler_wifi_host *host);
int mg_jwifi_state(bool ask);
int mg_jwifi_scan(megler_wifi_network *out, int max, long long *time_ns);
bool mg_jwifi_connection(megler_wifi_network *out);
void mg_java_camera_close_all(void);
/*
 * The same without Java, as the natives use them, for the tests. A camera is opened by its number and started at one of its
 * sizes; mg_jcamera_wait waits for news, and MG_JCAMERA_FRAME in it means a new picture is held, which the calls after it
 * read until the next: copied as NV21 or YV12 (Android's ImageFormat numbers, 17 and 0x32315659; -1 when `size` is too
 * small), or drawn into memory of the core's bitmaps mirrored and turned as a preview is shown.
 */
enum { MG_JCAMERA_FRAME = 1, MG_JCAMERA_FOCUSED = 2, MG_JCAMERA_NOT_FOCUSED = 4, MG_JCAMERA_GONE = 8 };
enum { MG_JCAMERA_ANY = 1, MG_JCAMERA_HAS_BACK = 2, MG_JCAMERA_HAS_FRONT = 4, MG_JCAMERA_HAS_AUTOFOCUS = 8, MG_JCAMERA_HAS_FLASH = 16 };
typedef struct mg_jcamera mg_jcamera;
int mg_jcamera_count(void);
bool mg_jcamera_info(int index, megler_camera_info *out);
int mg_jcamera_features(void);
mg_jcamera *mg_jcamera_open(int index, int *error);
const megler_camera_caps *mg_jcamera_caps(mg_jcamera *c);
bool mg_jcamera_start(mg_jcamera *c, int width, int height, int fps);
void mg_jcamera_stop(mg_jcamera *c);
int mg_jcamera_wait(mg_jcamera *c, int ms);
/* The picture held: width << 16 | height, and when it was taken. */
i32 mg_jcamera_size(mg_jcamera *c);
i64 mg_jcamera_time(mg_jcamera *c);
size_t mg_jcamera_frame_bytes(i32 width, i32 height, int format);
i32 mg_jcamera_copy(mg_jcamera *c, u8 *dst, size_t size, int format);
bool mg_jcamera_render(mg_jcamera *c, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror);
/* The same from any NV21 picture of w x h. */
bool mg_jcamera_render_nv21(const u8 *nv21, i32 w, i32 h, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror);
/* The picture held copied for a view, and drawn from there on another thread while the camera's goes on (its size, 0: none). */
bool mg_jcamera_hold_view(mg_jcamera *c);
bool mg_jcamera_render_view(mg_jcamera *c, void *bgra, i32 width, i32 height, i32 stride, int rotation, bool mirror);
i32 mg_jcamera_view_size(mg_jcamera *c);
/* Since it was last started: the pictures kept, and those dropped for coming sooner than the rate it was started at. */
void mg_jcamera_counts(mg_jcamera *c, i64 *kept, i64 *dropped);
bool mg_jcamera_focus(mg_jcamera *c, int mode);
void mg_jcamera_torch(mg_jcamera *c, bool on);
void mg_jcamera_close(mg_jcamera *c);

/* mg_java_webview.c: what Android's platform gives the WebView besides Java (its library loader, its platform support). */
const mg_jhle *mg_java_webview_natives(void);
/*
 * For the tests: the draw functor's table (AwDrawFnFunctionTable), whether or not Chromium would be given it; a functor drawn
 * as megler.WebFunctors.draw has it drawn, on the render thread (the shell's id of its picture | the pbuffer's width << 32 |
 * its height << 48; 0 where it could not be drawn; -1 where the render thread did not take the request, which was
 * withdrawn, or has not answered since one was); how long a draw is waited for before it is withdrawn or said to be slow,
 * in place of the four seconds (0: those again); and the render thread's EGL forgotten, for a test that gives the core
 * another OpenGL ES, while no functor is drawn.
 */
const void *mg_java_webview_draw_fn_table(void);
i64 mg_java_webview_draw_functor(i32 functor, int left, int top, int width, int height);
void mg_java_webview_wait_ms(int ms);
void mg_java_webview_forget_egl(void);

#ifdef __cplusplus
}
#endif

#endif
