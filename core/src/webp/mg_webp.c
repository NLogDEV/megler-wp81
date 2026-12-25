/* WebP pictures decoded in the core: see mg_webp.h. This file is the core's side; libwebp's own files are compiled by mg_webp_*.c. */
#include "mg_webp.h"

bool mg_webp_is(const void *data, size_t size)
{
    const u8 *p = (const u8 *)data;
    return p && size >= 12 && !memcmp(p, "RIFF", 4) && !memcmp(p + 8, "WEBP", 4);
}

#if defined(MG_HAVE_WEBP) && MG_HAVE_WEBP

#include "src/webp/decode.h"
#ifdef MG_WP81
#include "../host/mg_host.h"

/* Large lossy images can split entropy decoding and row reconstruction.
 * Leave two cores for the foreground and rendering. Parallel requests
 * never queue behind another decoder or each spawn their own helper. */
static volatile i32 g_webp_helper;
static bool take_helper(const WebPBitstreamFeatures *f, int rows)
{
    u64 limit;
    if (f->format != 1 || f->width < 512 || (i64)rows * f->width < 512 * 1024 ||
        mg_cpu_count() < 4 || g_webp_helper) return false;
    limit = mg_mem_limit();
    if (limit && mg_mem_usage() + (48ull << 20) >= limit) return false;
    return mg_atomic_cas(&g_webp_helper, 0, 1) == 0;
}
#endif

bool mg_webp_available(void) { return true; }

bool mg_webp_size(const void *data, size_t size, int *width, int *height)
{
    return mg_webp_is(data, size) && WebPGetInfo((const uint8_t *)data, size, width, height) && *width > 0 && *height > 0;
}

/* One still picture, straight into the caller's memory, scaled by the decoder when the size asked for is not its own. */
static bool decode_area(const u8 *data, size_t size, void *pixels, int width, int height, int stride, int x, int y, int w, int h)
{
    WebPDecoderConfig config;
    bool ok;
    if (!WebPInitDecoderConfig(&config) || WebPGetFeatures(data, size, &config.input) != VP8_STATUS_OK) return false;
    config.output.colorspace = MODE_bgrA;          /* B, G, R, A in memory, premultiplied */
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = (uint8_t *)pixels;
    config.output.u.RGBA.stride = stride;
    config.output.u.RGBA.size = (size_t)stride * (size_t)height;
    if (w && h) {
        if (x > config.input.width - w || y > config.input.height - h) return false;
        config.options.use_cropping = 1;
        config.options.crop_left = x;
        config.options.crop_top = y;
        config.options.crop_width = w;
        config.options.crop_height = h;
    } else {
        w = config.input.width;
        h = config.input.height;
    }
    if (width != w || height != h) {
        config.options.use_scaling = 1;
        config.options.scaled_width = width;
        config.options.scaled_height = height;
    }
#ifdef MG_WP81
    config.options.use_threads = take_helper(&config.input, h);
    if (config.options.use_threads) {
        VP8StatusCode result = WebPDecode(data, size, &config);
        mg_atomic_xchg(&g_webp_helper, 0);
        if (result != VP8_STATUS_OUT_OF_MEMORY) {
            WebPFreeDecBuffer(&config.output);
            return result == VP8_STATUS_OK;
        }
        /* A helper needs its own stack and two more rows of macroblocks.
           Retry with the caller's buffer alone if those cannot be made. */
        config.options.use_threads = 0;
    }
#endif
    ok = WebPDecode(data, size, &config) == VP8_STATUS_OK;
    WebPFreeDecBuffer(&config.output);
    return ok;
}

static bool decode_still(const u8 *data, size_t size, void *pixels, int width, int height, int stride)
{
    return decode_area(data, size, pixels, width, height, stride, 0, 0, 0, 0);
}

bool mg_webp_region(const void *data, size_t size, void *pixels, int width, int height, int stride, int x, int y, int w, int h)
{
    int dx = x & 1, dy = y & 1, row, pitch;
    bool ok;
    u8 *tile;
    if (!data || !pixels || width <= 0 || height <= 0 || x < 0 || y < 0 || w < width || h < height ||
        w > 16384 || h > 16384 || stride < width * 4) return false;
    if (dx || dy) {
        /* Lossless (VP8L) has no chroma grid. Its decoder accepts the
           exact rectangle even at odd offsets, with no temporary bitmap. */
        WebPBitstreamFeatures info;
        if (WebPGetFeatures(data, size, &info) != VP8_STATUS_OK) return false;
        if (info.format == 2) return decode_area(data, size, pixels, width, height, stride, x, y, w, h);
    }
    /* VP8 crops on even coordinates. Include the leading chroma pair for
       subsampling, and discard the extra border for pixel-exact 1:1 tiles. */
    if ((!dx && !dy) || (width < w && height < h))
        return decode_area(data, size, pixels, width, height, stride, x - dx, y - dy, w + dx, h + dy);
    pitch = (width + dx) * 4;
    tile = (u8 *)malloc((size_t)pitch * (height + dy));
    if (!tile) return false;
    ok = decode_area(data, size, tile, width + dx, height + dy, pitch, x - dx, y - dy, w + dx, h + dy);
    for (row = 0; ok && row < height; ++row)
        memcpy((u8 *)pixels + (size_t)row * stride, tile + (size_t)(row + dy) * pitch + dx * 4, width * 4);
    free(tile);
    return ok;
}

static u32 le24(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16; }
static u32 le32(const u8 *p) { return le24(p) | (u32)p[3] << 24; }

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
    p[2] = (u8)(v >> 16);
    p[3] = (u8)(v >> 24);
}

/*
 * An animated file: its first frame. The decoder proper does not read
 * animations (that is libwebp's demux library, which is not here), but a
 * frame is an ordinary picture's chunks inside an ANMF chunk, after sixteen
 * bytes that say where on the canvas it goes and how large it is. They are
 * copied out behind a file header of their own -- with a VP8X chunk in front
 * when the frame has an alpha plane, which is what says so -- and decoded as
 * a still. The canvas around a frame that does not fill it stays transparent.
 */
static bool decode_first_frame(const u8 *data, size_t size, void *pixels, int width, int height, int stride, int canvas_w, int canvas_h)
{
    size_t at = 12;
    while (at + 8 <= size) {
        u32 n = le32(data + at + 4);
        const u8 *payload = data + at + 8;
        if (n > size - at - 8) return false;
        if (!memcmp(data + at, "ANMF", 4) && n > 16) {
            int fx = (int)le24(payload) * 2, fy = (int)le24(payload + 3) * 2, fw = (int)le24(payload + 6) + 1, fh = (int)le24(payload + 9) + 1;
            const u8 *chunks = payload + 16;
            size_t chunks_size = n - 16, total;
            bool alpha = chunks_size >= 4 && !memcmp(chunks, "ALPH", 4), ok;
            u8 *file, *frame, *p;
            int x, y;
            total = 12 + (alpha ? 18 : 0) + chunks_size;
            file = (u8 *)mg_alloc(total);
            p = file;
            memcpy(p, "RIFF", 4);
            put32(p + 4, (u32)(total - 8));
            memcpy(p + 8, "WEBP", 4);
            p += 12;
            if (alpha) {
                memcpy(p, "VP8X", 4);
                put32(p + 4, 10);
                put32(p + 8, 0x10);                               /* the alpha flag, and three reserved bytes */
                p[12] = (u8)(fw - 1); p[13] = (u8)((fw - 1) >> 8); p[14] = (u8)((fw - 1) >> 16);
                p[15] = (u8)(fh - 1); p[16] = (u8)((fh - 1) >> 8); p[17] = (u8)((fh - 1) >> 16);
                p += 18;
            }
            memcpy(p, chunks, chunks_size);
            if (fx == 0 && fy == 0 && fw == canvas_w && fh == canvas_h) {
                /* The usual case: the first frame is the whole canvas. */
                ok = decode_still(file, total, pixels, width, height, stride);
                free(file);
                return ok;
            }
            if (fx < 0 || fy < 0 || fw > canvas_w - fx || fh > canvas_h - fy) {
                free(file);
                return false;
            }
            /* A frame smaller than the canvas: decoded at its own size, then the canvas is sampled down to what was asked for. */
            frame = (u8 *)mg_alloc((size_t)fw * 4 * (size_t)fh);
            ok = decode_still(file, total, frame, fw, fh, fw * 4);
            free(file);
            for (y = 0; ok && y < height; y++) {
                u8 *row = (u8 *)pixels + (size_t)y * (size_t)stride;
                int sy = (int)((i64)y * canvas_h / height) - fy;
                for (x = 0; x < width; x++) {
                    int sx = (int)((i64)x * canvas_w / width) - fx;
                    if (sx >= 0 && sy >= 0 && sx < fw && sy < fh) memcpy(row + 4 * x, frame + ((size_t)sy * (size_t)fw + (size_t)sx) * 4, 4);
                    else memset(row + 4 * x, 0, 4);
                }
            }
            free(frame);
            return ok;
        }
        at += 8 + (size_t)n + (n & 1);
    }
    return false;
}

bool mg_webp_decode(const void *data, size_t size, void *pixels, int width, int height, int stride)
{
    WebPBitstreamFeatures features;
    const u8 *bytes = (const u8 *)data;
    if (!mg_webp_is(data, size) || !pixels || width <= 0 || height <= 0 || stride < width * 4) return false;
    if (WebPGetFeatures(bytes, size, &features) != VP8_STATUS_OK) return false;
    if (features.has_animation) return decode_first_frame(bytes, size, pixels, width, height, stride, features.width, features.height);
    return decode_still(bytes, size, pixels, width, height, stride);
}

#else

bool mg_webp_available(void) { return false; }

bool mg_webp_region(const void *data, size_t size, void *pixels, int width, int height, int stride, int x, int y, int w, int h)
{
    (void)data; (void)size; (void)pixels; (void)width; (void)height; (void)stride;
    (void)x; (void)y; (void)w; (void)h;
    return false;
}

bool mg_webp_size(const void *data, size_t size, int *width, int *height)
{
    (void)data; (void)size; (void)width; (void)height;
    return false;
}

bool mg_webp_decode(const void *data, size_t size, void *pixels, int width, int height, int stride)
{
    (void)data; (void)size; (void)pixels; (void)width; (void)height; (void)stride;
    return false;
}

#endif
