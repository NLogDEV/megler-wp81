/* libwebp's src/utils/thread_utils.c, compiled into the core where the decoder's sources are: see mg_webp.h. */
#if defined(MG_HAVE_WEBP) && MG_HAVE_WEBP
#include "mg_webp_config.h"
#if defined(MG_WP81) && defined(_WIN32)
#include <windows.h>
/* The Windows Store branch in libwebp uses its _beginthreadex signature
   for CreateThread too. UINT and DWORD are both 32-bit on Phone ARM. */
#define CreateThread(sa, bytes, start, arg, flags, id) \
    CreateThread(sa, bytes, (LPTHREAD_START_ROUTINE)(start), arg, flags, id)
#endif
#include "src/utils/thread_utils.c"
#if defined(MG_WP81) && defined(_WIN32)
#undef CreateThread
#endif
#else
typedef int mg_webp_utils_thread_utils_not_built;
#endif
