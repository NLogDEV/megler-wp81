/*
 * libandroid.so: the NDK's own objects -- the native window, the looper, the
 * input queue, the asset manager, the configuration -- for the drivers and
 * for EGL. Guest code reaches them through the functions in mg_ndk.c's table.
 */
#ifndef MG_NDK_H
#define MG_NDK_H

#include "../mg_base.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ----------------------------------------------------------- ANativeWindow */

typedef struct mg_nwindow_ops mg_nwindow_ops;

/*
 * A layer of surface control's (mg_ndk.c) as it is drawn into its window: its hardware buffer (an AHardwareBuffer *), the
 * part of the buffer drawn, and where in the window -- left, top, right, bottom, in pixels, rows top first, as the buffer's
 * and the window's are.
 */
typedef struct mg_nwindow_layer {
    void *buffer;
    i32 src[4], dst[4];
} mg_nwindow_layer;

typedef struct mg_nwindow {
    volatile i32 refs;
    int width, height;             /* the surface, in pixels */
    int buffer_width, buffer_height;   /* what the app asked to render at (ANativeWindow_setBuffersGeometry); 0: the surface's size */
    int format;
    const mg_nwindow_ops *ops;     /* a window that is not a driver's (a SurfaceView's: drivers/mg_java_ndk.c); NULL for a driver's */
    i32 dataspace;                 /* what ANativeWindow_setBuffersDataSpace said (ADataSpace); 0, UNKNOWN, before */
} mg_nwindow;

/*
 * A window of someone else's than the driver that drew the app's whole surface: the Java driver's windows of a SurfaceView's
 * Surface (drivers/mg_java_ndk.c). Its size follows its surface, it can go (surfaceDestroyed) while native code still holds
 * it, and EGL window surfaces and software buffers on it are its own; the NDK's functions and EGL (ndk/mg_egl.c) ask it.
 */
struct mg_nwindow_ops {
    /* Its surface's size now. */
    void (*size)(const mg_nwindow *w, int *width, int *height);
    /* Whether its surface is still there: false from surfaceDestroyed on, for good, as on Android. */
    bool (*valid)(const mg_nwindow *w);
    /* ANativeWindow_lock and ANativeWindow_unlockAndPost: buffer an ANativeWindow_Buffer, dirty an ARect or NULL; 0 or Android's negative error. */
    int (*lock)(mg_nwindow *w, void *buffer, i32 *dirty);
    int (*unlock)(mg_nwindow *w);
#if MG_MOBILE_GRAPHICS
    /*
     * An EGL window surface on it (eglCreateWindowSurface), made with the first of `configs` (EGL configurations) that works:
     * its object, NULL when none can be made. Then for that object: the EGLSurface of EGL's own it is now and its size, which
     * the app's surface stands for in every EGL call (it is another after a swap that found the window resized); a swap on the
     * calling thread, the surface current there (false: the window is gone); and its end.
     */
    void *(*egl_create)(mg_nwindow *w, void *const *configs, int count);
    void *(*egl_handle)(void *surface, int *width, int *height);
    bool (*egl_swap)(void *surface);
#else
    /*
     * An EGL window surface on it (eglCreateWindowSurface), made with the first of `configs` (EGL configurations) that works:
     * its object, NULL when none can be made. Then for that object: the EGLSurface of EGL's own it is now and its size, which
     * the app's surface stands for in every EGL call (it is another after a swap that found the window resized); a swap on the
     * calling thread, the surface current there (0 on success, otherwise an EGL error); and its end.
     */
    void *(*egl_create)(mg_nwindow *w, void *const *configs, int count);
    void *(*egl_handle)(void *surface, int *width, int *height);
    i32 (*egl_swap)(void *surface);
#endif
    void (*egl_destroy)(void *surface);
    /* The last reference went. */
    void (*gone)(mg_nwindow *w);
    /*
     * Surface control's layers, the lowest first, drawn into the window's frame of width x height on the graphics processor
     * and shown as its next frame, nothing read back; false where that cannot be done, and the layers are copied into its
     * software buffer instead (lock, unlock). NULL: always so.
     */
    bool (*compose)(mg_nwindow *w, const mg_nwindow_layer *layers, int n, int width, int height);
    /*
     * The size an EGL window surface on it renders at from its next swap on, the window as it is now: what eglQuerySurface
     * says of the surface's width and height, as Android's EGL asks the window each time. NULL: the surface's own size.
     */
    void (*egl_size)(mg_nwindow *w, int *width, int *height);
};

mg_nwindow *mg_nwindow_create(int width, int height);
void mg_nwindow_acquire(mg_nwindow *w);
void mg_nwindow_release(mg_nwindow *w);
/* The size frames are rendered at: what ANativeWindow_setBuffersGeometry asked for, else the surface's now. */
void mg_nwindow_buffer_size(const mg_nwindow *w, int *width, int *height);
/* The surface's own size, whatever ANativeWindow_setBuffersGeometry asked for: what EGL surfaces on a view's window render at. */
void mg_nwindow_surface_size(const mg_nwindow *w, int *width, int *height);
/* Whether the window can still be drawn on (a driver's always can). */
bool mg_nwindow_valid(const mg_nwindow *w);

/* ------------------------------------------------------------- AInputQueue */

typedef struct mg_input_queue mg_input_queue;

mg_input_queue *mg_input_queue_create(void);
/* A touch in surface pixels; phase: 0 down, 1 move, 2 up, 3 cancel. Builds the Android motion event, multi-touch included. */
void mg_input_queue_touch(mg_input_queue *q, int phase, int pointer_id, float x, float y);
void mg_input_queue_key(mg_input_queue *q, int keycode, bool down);
/*
 * One whole event as the framework has it (android.view.InputQueue.meglerSend, for an app that reads its window's input
 * itself): a key with its device, source, meta state, repeat count and flags, or a pointer's event -- a touch, a mouse, a
 * game controller's sticks -- with its source, device, buttons and each pointer's id, tool and axes (Android's axis numbers,
 * the first MG_INPUT_AXES of them). The getters (AMotionEvent_getAxisValue, AInputEvent_getSource...) answer what it says.
 */
#define MG_INPUT_POINTERS 10
#define MG_INPUT_AXES 32
typedef struct mg_input_desc {
    bool key;
    int action, source, device, meta, flags;
    int keycode, scancode, repeat;
    int button_state, action_button, edge_flags, pointer_count;
    i64 down_ago_ns;                   /* how long before now the gesture (or the key's first down) began */
    int ids[MG_INPUT_POINTERS], tools[MG_INPUT_POINTERS];
    float axes[MG_INPUT_POINTERS][MG_INPUT_AXES];
} mg_input_desc;
void mg_input_queue_event(mg_input_queue *q, const mg_input_desc *d);
/*
 * A key native code finishes without handling it (AInputQueue_finishEvent with handled 0) is given to `fn`, on the thread that
 * finished it: the Java driver's queue of a window's input passes it on to the window's activity, as Android does.
 */
void mg_input_queue_on_unhandled_key(mg_input_queue *q, void (*fn)(void *ctx, int keycode, bool down), void *ctx);
/* The queue and the events still in it freed, its descriptor closed: once native code has let go of it (onInputQueueDestroyed). */
void mg_input_queue_destroy(mg_input_queue *q);

/* ----------------------------------------------------------------- ALooper */

/*
 * A thread that runs a Java Looper. On Android such a thread has a native
 * looper under its message queue, which is what ALooper_forThread gives
 * native code there, and descriptors native code adds to it have their
 * callbacks run between the thread's messages. Here the Java message loop says
 * of its thread that it is one (mg_looper_java_thread, once), and asks every
 * turn for what is ready to be run (mg_looper_poll_thread, which never
 * waits). The looper itself is made only when native code first asks for it,
 * so a message loop nobody's native code is interested in costs nothing;
 * mg_looper_poll_thread answers whether the thread has one.
 */
#ifdef MG_WP81
void mg_looper_thread_end(void);
void mg_looper_retain(void *looper);
void mg_looper_release(void *looper);
#endif
void mg_looper_java_thread(void);
bool mg_looper_poll_thread(void);
/* ALooper_addFd and ALooper_removeFd, for the NDK's other objects that watch a descriptor on an app's looper (mg_sensors.c's event queues). */
int mg_looper_add_fd(void *looper, int fd, int ident, int events, mg_addr callback, void *data);
int mg_looper_remove_fd(void *looper, int fd);

/* ----------------------------------------------------------- AAssetManager */

/* The app's asset manager: the "assets/" folders of the app's APKs. */
void *mg_asset_manager(void);
/*
 * An asset manager of other APKs than the app's, in the order they are looked in: what AAssetManager_fromJava gives for
 * the framework's AssetManager of another package (drivers/mg_java_ndk.c: Google Play services' inside an app that hosts
 * them). The same manager for the same APKs each time, and it lasts as long as the process does, as the APKs do.
 */
struct mg_zip;
void *mg_asset_manager_of(const struct mg_zip *const *apks, int count);

/* ----------------------------------------------------------- AConfiguration */

void mg_configuration_set(int width, int height, int density_dpi);

#ifdef __cplusplus
}
#endif

#endif
