#pragma once
#include "megler.h"
#include "../../core/src/drivers/mg_yuv420.h"
#include <codec_api.h>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#endif

namespace megler::app {
// The core feeds one Annex B access unit per call, with SPS and PPS on
// the first frame and again after a flush.
class PhoneAvc {
    ISVCDecoder* decoder = nullptr;
    void close() {
        if (decoder) {
            decoder->Uninitialize();
            WelsDestroyDecoder(decoder);
            decoder = nullptr;
        }
    }
public:
    PhoneAvc() = default;
    PhoneAvc(const PhoneAvc&) = delete;
    PhoneAvc& operator=(const PhoneAvc&) = delete;
    ~PhoneAvc() { close(); }

    bool reset() {
        close();
        if (WelsCreateDecoder(&decoder) || !decoder) return false;
        int quiet = WELS_LOG_QUIET;
        decoder->SetOption(DECODER_OPTION_TRACE_LEVEL, &quiet);
        SDecodingParam options{};
        options.uiTargetDqLayer = 255;
        options.eEcActiveIdc = ERROR_CON_DISABLE;
        options.sVideoProperty.size = sizeof(SVideoProperty);
        options.sVideoProperty.eVideoBsType = VIDEO_BITSTREAM_AVC;
        if (decoder->Initialize(&options)) { close(); return false; }
        return true;
    }

    // A null input drains one delayed picture. Returns -1 on failure, 0
    // when no output is ready, or 1 with a frame in presentation order.
    // The planes belong to OpenH264 until the next decode, reset or close.
    int decodePlanes(const uint8_t* unit, size_t size, int64_t pts,
                     mg_yuv420& image, int64_t& timeUs) {
        if (!decoder || size > (8u << 20) || (unit && !size)) return -1;
        SBufferInfo info{};
        info.uiInBsTimeStamp = static_cast<unsigned long long>(pts);
        unsigned char* planes[3]{};
        auto status = unit ? decoder->DecodeFrameNoDelay(unit, int(size), planes, &info)
                           : decoder->FlushFrame(planes, &info);
        if (!info.iBufferStatus) return (status & ~dsFramePending) ? -1 : 0;
        const auto& buf = info.UsrData.sSystemBuffer;
        const int w = buf.iWidth, h = buf.iHeight;
        if (w <= 0 || h <= 0 || w > 1920 || h > 1920 || w*h > 1920*1088 ||
            !planes[0] || !planes[1] || !planes[2] || buf.iStride[0] < w ||
            buf.iStride[1] < (w+1)/2) return -1;
        image = {w, h, buf.iStride[0], buf.iStride[1], planes[0], planes[1], planes[2], false, false};
        timeUs = static_cast<int64_t>(info.uiOutYuvTimeStamp);
        return 1;
    }

    // MediaCodec may queue or reorder frames after another decode. Give it
    // an independent NV12 picture, unlike the synchronous MediaPlayer path.
    int decode(const uint8_t* unit, size_t size, int64_t pts,
               std::vector<uint8_t>& bytes, megler_codec_picture& frame) {
        mg_yuv420 image{};
        int64_t timeUs = 0;
        const int result = decodePlanes(unit, size, pts, image, timeUs);
        if (result != 1) return result;
        const int w = image.width, h = image.height;
        const int pitch = (w+1)&~1;
        bytes.resize(size_t(w)*h + size_t(pitch)*((h+1)/2));
        uint8_t* uv = bytes.data()+w*h;
        for (int y=0; y<h; ++y)
            std::memcpy(bytes.data()+y*w, image.y + size_t(y) * image.stride, w);
        for (int y=0; y<(h+1)/2; ++y) {
            auto* dst = uv+y*pitch;
            const auto* u = image.u + size_t(y) * image.chroma_stride;
            const auto* v = image.v + size_t(y) * image.chroma_stride;
            int x=0;
#if defined(__ARM_NEON) || defined(_M_ARM)
            for (; x+16<=pitch/2; x+=16) {
                uint8x16x2_t pair;
                pair.val[0]=vld1q_u8(u+x);
                pair.val[1]=vld1q_u8(v+x);
                vst2q_u8(dst+2*x,pair);
            }
#endif
            for (; x<pitch/2; ++x) { dst[2*x]=u[x]; dst[2*x+1]=v[x]; }
        }
        frame = {};
        frame.format = MEGLER_CODEC_NV12;
        frame.width = frame.stride = w;
        frame.height = h;
        frame.chroma_stride = pitch;
        frame.data = bytes.data();
        frame.chroma = uv;
        frame.time_us = timeUs;
        return 1;
    }
};
}
