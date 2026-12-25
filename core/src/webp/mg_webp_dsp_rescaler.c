/* libwebp's src/dsp/rescaler.c, compiled into the core where the decoder's sources are: see mg_webp.h. */
#if defined(MG_HAVE_WEBP) && MG_HAVE_WEBP
#include "mg_webp_config.h"
#ifdef MG_WP81
/* Preserve scalar rounding for zoomed tiles. The NEON rescaler differed
 * by up to two channel levels on downsampled VP8 with transparency. */
#undef WEBP_HAVE_NEON
#endif
#include "src/dsp/rescaler.c"
#else
typedef int mg_webp_dsp_rescaler_not_built;
#endif
