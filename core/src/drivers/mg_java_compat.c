/*
 * Compatibility profiles: what Megler tells an app of its own accord where the app is known to do worse with what every app
 * is told (docs/ANDROID.md, "Profiles"). Each is one package's, under a condition of the phone's, and says once in the log
 * what it gives and why. The user's own profile is over it: props.txt, the flags sdk-<N> and string-swap-<old>=<new> win
 * where they say otherwise. The flag no-compat-profile keeps every one off.
 *
 * TikTok Lite (com.zhiliaoapp.musically.go; 48.2.2 as the BlackBerry 10 port found in its classes.dex and call traces):
 *   - its player decodes with MediaCodec only on a model its assets/player/hwdec.json lists (646 of them, Build.MODEL in
 *     lower case: X.3Rn.LCI); Megler's Pixel is not one;
 *   - in its "mini lite" feed every play is forced to software (X.2Mb.LFF) unless the model is on a second list as well
 *     (X.1PB.L, 74 of them) and Build.VERSION.SDK_INT is 31 or 32: three models are on both, the Redmi Note 7S one;
 *   - every request says "x-tt-lite-enable-h265: 1" (a constant of CommonParamsInterceptorTTNet), and for a listed model
 *     its server then sends H.265.
 * A phone whose graphics processor decodes H.265 (an HP Elite x3's Adreno 530) plays TikTok's H.265 and H.264 through
 * Megler's MediaCodec on it, and is left as it is. One that does not (a Lumia 650's Adreno 304) would decode H.265 in
 * software, TikTok's own player's or Media Foundation's: there the app is told of a Redmi Note 7S on API 31 and the
 * header goes under a name its server does not know, and the videos come as H.264, which Megler's MediaCodec decodes on
 * the graphics processor (DXVA). Its first start after the model changed is slow for some minutes: the app registers the
 * device anew. Its native code is told API 28 all the same under ART (mg_java.c, native_level).
 */
#include "../dvm/mg_dvm.h"
#include "../mg_core.h"
#include "mg_java.h"

#include <stdio.h>
#include <string.h>

enum {
    NEEDS_NO_GPU_H265 = 1, /* the phone decodes no H.265 on its graphics processor (mg_mcodec_gpu_decodes says 0) */
};

typedef struct {
    const char *package, *name;
    int needs;
    int sdk;                   /* Build.VERSION.SDK_INT, or 0 */
    const char *const *props;  /* "name=value" system properties, the Build fields among them; NULL-ended */
    const char *const *swaps;  /* "old=new" string constants of its code (mg_dvm_string_swap_add); NULL-ended */
    const char *gives;         /* what it is told, for the log */
    const char *because;       /* why, for the log */
} compat_profile;

/* (The BlackBerry 10 port's props.txt for it, line for line.) */
static const char *const k_tiktok_lite_props[] = {
    "ro.product.model=Redmi Note 7S",
    "ro.product.brand=xiaomi",
    "ro.product.name=lavender",
    "ro.product.device=lavender",
    "ro.product.board=sdm660",
    "ro.product.manufacturer=Xiaomi",
    "ro.hardware=qcom",
    "ro.board.platform=sdm660",
    "ro.build.fingerprint=xiaomi/lavender/lavender:9/PQ3A.190801.002/1:user/release-keys",
    NULL,
};

/* (The same length, a header name its server ignores.) */
static const char *const k_tiktok_lite_swaps[] = { "x-tt-lite-enable-h265=x-tt-lite-enable-h26x", NULL };

static const compat_profile k_profiles[] = {
#ifdef MG_WP81
    /* Usagi 1.2 selects its bundled Conscrypt for Android 9 and older.
       The platform provider in the Phone root supports TLS through 1.2. */
    { "org.draken.usagi", "Usagi", 0, 28, NULL, NULL,
      "of Android 9 (API 28)", "Usagi can use its bundled TLS 1.3 provider with the Android 9 runtime" },
    /* Lite 543 can enable asynchronous Application.onCreate on later launches.
       Its activity factory then waits indefinitely for AppCreate. API 25 uses
       synchronous startup and file-backed secondary DEX (26/27 use buffers). */
    { "com.facebook.lite", "Facebook Lite", 0, 25, NULL, NULL,
      "of Android 7.1 (API 25)", "the first activity can wait forever for asynchronous application startup on Phone" },
    /* Instagram Lite uses the same splitdex StartupAppComponentFactory. */
    { "com.instagram.lite", "Instagram Lite", 0, 25, NULL, NULL,
      "of Android 7.1 (API 25)", "the first activity can block waiting for asynchronous splitdex startup on Phone" },
#endif
    { "com.zhiliaoapp.musically.go", "TikTok Lite", NEEDS_NO_GPU_H265, 31, k_tiktok_lite_props, k_tiktok_lite_swaps,
      "of a Redmi Note 7S (xiaomi lavender) on API 31, its request header x-tt-lite-enable-h265 under another name",
      "this phone decodes no H.265 on its graphics processor: its videos come as H.264 then, which Megler's MediaCodec decodes there" },
};

static const compat_profile *g_applied;

void mg_java_compat_decide(const char *package, int min_sdk)
{
    const compat_profile *p = NULL;
    size_t i;
    g_applied = NULL;
    for (i = 0; i < MG_COUNT(k_profiles) && !p; i++)
        if (package && !strcmp(package, k_profiles[i].package)) p = &k_profiles[i];
    if (!p || (p->sdk && min_sdk > p->sdk)) return;
    if (mg_flag("no-compat-profile")) {
        mg_info("compat: %s's compatibility profile is off (the flag no-compat-profile): it is told what every app is", p->name);
        return;
    }
    if (p->needs == NEEDS_NO_GPU_H265) {
        int gpu = mg_mcodec_gpu_decodes(MEGLER_CODEC_H265);
        if (gpu != 0) {
            mg_info("compat: %s keeps what every app is told: %s", p->name,
                    gpu > 0 ? "this phone decodes H.265 on its graphics processor" : "the shell cannot say whether this phone decodes H.265 on its graphics processor");
            return;
        }
    }
    g_applied = p;
    mg_info("compat: %s gets the profile %s, because %s (the flag no-compat-profile keeps it off)", p->name, p->gives, p->because);
    if (p->swaps) {
        char why[160];
        snprintf(why, sizeof(why), "%s's compatibility profile", p->name);
        for (i = 0; p->swaps[i]; i++) mg_dvm_string_swap_add(p->swaps[i], why);
    }
}

const char *mg_java_compat_name(void) { return g_applied ? g_applied->name : NULL; }

int mg_java_compat_sdk(void) { return g_applied ? g_applied->sdk : 0; }

void mg_java_compat_props_each(void (*fn)(const char *name, const char *value, void *user), void *user)
{
    size_t i;
    if (!g_applied || !g_applied->props) return;
    for (i = 0; g_applied->props[i]; i++) {
        char name[96];
        const char *eq = strchr(g_applied->props[i], '=');
        size_t n = eq ? (size_t)(eq - g_applied->props[i]) : 0;
        if (!n || n >= sizeof(name)) continue;
        memcpy(name, g_applied->props[i], n);
        name[n] = 0;
        mg_info("props: %s=%s (%s's compatibility profile)", name, eq + 1, g_applied->name);
        fn(name, eq + 1, user);
    }
}
