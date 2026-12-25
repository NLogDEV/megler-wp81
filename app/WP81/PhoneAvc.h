#pragma once
#include "megler.h"
#include <codec_api.h>
#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__ARM_NEON) || defined(_M_ARM)
#include <arm_neon.h>
#endif

namespace megler::app {
// The core feeds one Annex B access unit per call, with SPS and PPS on
// the first frame and again after a flush. OpenH264 owns its output until
// the next call. Hand independent NV12 frames to the Android bitmap path.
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
    int decode(const uint8_t* unit, size_t size, int64_t pts,
               std::vector<uint8_t>& bytes, megler_codec_picture& frame) {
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
        const int pitch = (w+1)&~1;
        bytes.resize(size_t(w)*h + size_t(pitch)*((h+1)/2));
        uint8_t* uv = bytes.data()+w*h;
        for (int y=0; y<h; ++y)
            std::memcpy(bytes.data()+y*w, planes[0]+size_t(y)*buf.iStride[0], w);
        for (int y=0; y<(h+1)/2; ++y) {
            auto* dst = uv+y*pitch;
            const auto* u = planes[1]+size_t(y)*buf.iStride[1];
            const auto* v = planes[2]+size_t(y)*buf.iStride[1];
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
        frame.time_us = static_cast<int64_t>(info.uiOutYuvTimeStamp);
        return 1;
    }
};
}
