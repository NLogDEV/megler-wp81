#ifdef MG_WP81
#include "../../WP81/PhoneMedia.h"
#include "../../WP81/PhoneVideoBudget.h"
#include "../../WP81/PhoneAvc.h"
#include "../../WP81/PhoneAvcRecovery.h"
#include "player/CodecHost.h"
#include "player/GfxHost.h"
#else
#include "pch.h"

#include "player/CodecHost.h"

#include "player/GfxHost.h"
#include "shell/Files.h"
#include "shell/Platform.h"
#include "shell/ShellLog.h"
#include "shell/Strings.h"
#endif

#include <d3d10.h> // ID3D10Multithread
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

namespace megler::app {

namespace {

/// A delay-loaded DLL that is not there raises VcppException(ERROR_SEVERITY_ERROR,
/// ERROR_MOD_NOT_FOUND or ERROR_PROC_NOT_FOUND) at the first call into it, as in MediaHost.cpp.
/// (No C++ objects in these frames, for __try.)
bool missingDll(DWORD code) { return code == 0xC06D007E || code == 0xC06D007F; }

HRESULT startMediaFoundation() {
    __try {
        return MFStartup(MF_VERSION, MFSTARTUP_LITE);
    } __except (missingDll(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
    }
}

HRESULT enumerate(const GUID* category, const MFT_REGISTER_TYPE_INFO* input, IMFActivate*** found, UINT32* count) {
    __try {
        return MFTEnumEx(*category, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, input, nullptr, found, count);
    } __except (missingDll(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }
}

/// Media Foundation, started once for the process (MFStartup counts; this is never undone).
bool started() {
    static std::once_flag once;
    static HRESULT result = E_FAIL;
    std::call_once(once, [] {
        result = startMediaFoundation();
        if (FAILED(result)) shellLog::write(format("codec: Media Foundation would not start (0x%08X): no decoders for MediaCodec", unsigned(result)));
    });
    return SUCCEEDED(result);
}

const char* kindName(int kind) {
    switch (kind) {
    case MEGLER_CODEC_H264: return "H.264";
    case MEGLER_CODEC_H265: return "H.265";
    case MEGLER_CODEC_AAC: return "AAC";
    case MEGLER_CODEC_MP3: return "MP3";
    default: return "?";
    }
}

bool isVideo(int kind) { return kind == MEGLER_CODEC_H264 || kind == MEGLER_CODEC_H265; }

/// What MFTEnumEx is asked for a kind: the category and the compressed input type.
bool inputOf(int kind, GUID& category, MFT_REGISTER_TYPE_INFO& input) {
    switch (kind) {
    case MEGLER_CODEC_H264: input = { MFMediaType_Video, MFVideoFormat_H264 }; break;
    case MEGLER_CODEC_H265: input = { MFMediaType_Video, MFVideoFormat_HEVC }; break;
    case MEGLER_CODEC_AAC: input = { MFMediaType_Audio, MFAudioFormat_AAC }; break;
    case MEGLER_CODEC_MP3: input = { MFMediaType_Audio, MFAudioFormat_MP3 }; break;
    default: return false;
    }
    category = isVideo(kind) ? MFT_CATEGORY_VIDEO_DECODER : MFT_CATEGORY_AUDIO_DECODER;
    return true;
}

/// The decoders Windows has for a kind, best first (MFT_ENUM_FLAG_SORTANDFILTER), with their names.
struct Found {
    std::vector<winrt::com_ptr<IMFActivate>> activates;
    std::vector<std::string> names;
};

Found decodersFor(int kind) {
    Found found;
    GUID category = {};
    MFT_REGISTER_TYPE_INFO input = {};
    if (!inputOf(kind, category, input) || !started()) return found;
    IMFActivate** list = nullptr;
    UINT32 count = 0;
    const HRESULT hr = enumerate(&category, &input, &list, &count);
    if (FAILED(hr)) {
        shellLog::write(format("codec: MFTEnumEx for %s failed (0x%08X)", kindName(kind), unsigned(hr)));
        return found;
    }
    for (UINT32 i = 0; i < count; i++) {
        winrt::com_ptr<IMFActivate> activate;
        activate.attach(list[i]);
        wchar_t* name = nullptr;
        UINT32 length = 0;
        std::string text = "(no name)";
        if (SUCCEEDED(activate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, &length)) && name) {
            text = narrow(name);
            CoTaskMemFree(name);
        }
        found.names.push_back(text);
        found.activates.push_back(std::move(activate));
    }
    CoTaskMemFree(list);
    return found;
}

/// How long a decoder's call may take before it is given up on: a decoder that does not return from a call of Media
/// Foundation's (the phone's HEVCVideoExtension did not, from its first sample) would otherwise hold the app's thread
/// for ever. Far longer than any call takes that returns.
constexpr std::chrono::milliseconds callLimit{8000};

/// A thread in COM's multithreaded apartment that runs one piece of work at a time for whoever waits for it. A piece of
/// work that has not returned within its limit is left to the thread, which is given up on: that run and every later
/// one answer false at once, and the worker is never destroyed (its thread may yet come back to it). So what a piece of
/// work uses must outlive the caller's wait: captured by value, or shared.
class Worker {
public:
    Worker() : thread_([this] { loop(); }) {}
    ~Worker() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            quit_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    /// Runs `work` on the thread and returns true when it has run; false when it had not after `limit`, or when an
    /// earlier run had not.
    bool run(std::function<void()> work, std::chrono::milliseconds limit = callLimit) {
        auto job = std::make_shared<Job>();
        job->work = std::move(work);
        std::unique_lock<std::mutex> lock(mutex_);
        if (stuck_) return false;
        idle_.wait(lock, [this] { return !job_ || stuck_; });
        if (stuck_) return false;
        job_ = job;
        wake_.notify_all();
        if (!done_.wait_for(lock, limit, [&job] { return job->finished; })) {
            stuck_ = true;
            idle_.notify_all();
            return false;
        }
        return true;
    }

    bool stuck() {
        std::lock_guard<std::mutex> lock(mutex_);
        return stuck_;
    }

private:
    struct Job {
        std::function<void()> work;
        bool finished = false;
    };

    void loop() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::unique_lock<std::mutex> lock(mutex_);
        for (;;) {
            wake_.wait(lock, [this] { return quit_ || job_; });
            if (quit_ && !job_) break;
            std::shared_ptr<Job> job = job_;
            lock.unlock();
            job->work();
            lock.lock();
            job->finished = true;
            job_ = nullptr;
            done_.notify_all();
            idle_.notify_one();
        }
        lock.unlock();
        if (SUCCEEDED(com)) CoUninitialize();
    }

    std::mutex mutex_;
    std::condition_variable wake_, done_, idle_;
    std::shared_ptr<Job> job_;
    bool quit_ = false, stuck_ = false;
    std::thread thread_;
};

/// Decoders (by name) that did not return from a call (CodecHost::HungMark, a line each in LocalState\codec-hung.txt): on
/// the phone HEVCVideoExtension never came back from its first ProcessOutput, and without the file every app would wait
/// for it again, once a run. What hung in this run is passed over for the rest of it; what an earlier run marked, as its
/// mark says (CodecHost::hungPassedOver): a new Megler tries it again, and a decoder that had decoded is tried again by
/// the next run. Every mark was for good until 0.1.0.943: the Elite x3's Microsoft H265 Video Decoder MFT, its call held
/// by a hung graphics processor (0.1.0.942), was never taken again by TikTok Lite, which decoded H.265 in software from
/// then on. A decoder given up on as its device was lost under it is not marked at all. Deleting the file tries them all
/// again.
std::mutex gHungMutex;
std::vector<CodecHost::HungMark> gHung; // the file's marks
std::vector<std::string> gHungNow;      // what hung in this run: passed over for the rest of it
std::vector<std::string> gHungSaid;     // the marks of earlier runs said in the log in this one
std::vector<std::string> gLostWith;     // given up on in this run with the device lost under them: a second time is a hang
bool gHungRead = false;

std::wstring hungFile() { return platform::localStateDirectory() + L"\\codec-hung.txt"; }

/// The Megler a mark is of: this one's version.
std::string hungBuild() { return platform::packageVersion(); }

bool listed(const std::vector<std::string>& names, const std::string& name) { return std::find(names.begin(), names.end(), name) != names.end(); }

/// With gHungMutex held.
void readHung() {
    if (gHungRead) return;
    gHungRead = true;
    std::string text;
    if (!files::read(hungFile(), text)) return;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        CodecHost::HungMark mark;
        if (CodecHost::parseHungMark(line, &mark)) gHung.push_back(mark);
        at = end + 1;
    }
}

/// With gHungMutex held: the file as gHung has it (none where it has nothing).
void writeHung() {
    std::string text;
    for (const CodecHost::HungMark& m : gHung) text += CodecHost::hungMarkLine(m) + "\r\n";
    files::write(hungFile(), text);
}

/// With gHungMutex held.
CodecHost::HungMark* findHung(const std::string& name) {
    for (CodecHost::HungMark& m : gHung)
        if (m.name == name) return &m;
    return nullptr;
}

/// A mark in words, for the log.
std::string hungSaid(const CodecHost::HungMark& m) {
    return format("%d time%s under %s, %s", m.hangs, m.hangs == 1 ? "" : "s", m.build.empty() ? "an earlier Megler" : ("Megler " + m.build).c_str(),
                  m.worked ? "having decoded in that run" : m.builds > 1 ? format("having given nothing, under %d Meglers", m.builds).c_str() : "having given nothing");
}

bool hung(const std::string& name) {
    std::lock_guard<std::mutex> lock(gHungMutex);
    readHung();
    if (listed(gHungNow, name)) return true;
    const CodecHost::HungMark* m = findHung(name);
    if (!m) return false;
    const bool passed = CodecHost::hungPassedOver(*m, hungBuild());
    if (!listed(gHungSaid, name)) {
        gHungSaid.push_back(name);
        shellLog::write(format("codec: %s did not return from a call %s (LocalState\\codec-hung.txt): %s", name.c_str(), hungSaid(*m).c_str(),
                               passed ? "passed over by this run" : "tried again by this run"));
    }
    return passed;
}

/// A decoder that decoded in this run and closed, all its calls returned: the mark an earlier run gave it taken off.
void forgetHung(const std::string& name, uint64_t pictures, uint64_t blocks) {
    std::lock_guard<std::mutex> lock(gHungMutex);
    readHung();
    if (name.empty() || listed(gHungNow, name)) return;
    for (size_t i = 0; i < gHung.size(); i++) {
        if (gHung[i].name != name) continue;
        const std::string was = hungSaid(gHung[i]);
        gHung.erase(gHung.begin() + std::ptrdiff_t(i));
        writeHung();
        shellLog::write(format("codec: %s decoded (%llu pictures, %llu blocks of sound) and closed: its mark of a call that did not return (%s) is taken off",
                               name.c_str(), (unsigned long long)pictures, (unsigned long long)blocks, was.c_str()));
        return;
    }
}

/// The worker for supports(), which no decoder's thread is there for yet.
Worker& serviceWorker() {
    // Never destroyed: an app's threads may still be in a call when the process ends.
    static Worker* const worker = new Worker();
    return *worker;
}

/// Whether picture decoders are asked for low latency (MF_LOW_LATENCY): unless the flag file
/// codec-no-low-latency is in LocalState\flags, which brings the decoders' own way back, to compare.
bool lowLatencyWanted() {
    static const bool wanted = !files::exists(platform::localStateDirectory() + L"\\flags\\codec-no-low-latency");
    return wanted;
}

std::string subtypeName(const GUID& g) {
#ifdef MG_WP81
    if (g == MFVideoFormat_420O) return "420O";
#endif
    if (g == MFVideoFormat_NV12) return "NV12";
    if (g == MFVideoFormat_P010) return "P010";
    if (g == MFVideoFormat_YV12) return "YV12";
    if (g == MFVideoFormat_IYUV) return "IYUV";
    if (g == MFVideoFormat_I420) return "I420";
    if (g == MFVideoFormat_YUY2) return "YUY2";
    if (g == MFAudioFormat_PCM) return "PCM";
    if (g == MFAudioFormat_Float) return "float";
    return format("%08lX", g.Data1);
}

/// Pictures decoded on the graphics processor, as venetium-w10m's Chromium decodes them on ANGLE's device: the decoder is
/// given the device the app's views are drawn on (GfxHost's, made with the video interfaces) through a DXGI device manager
/// (MFT_MESSAGE_SET_D3D_MANAGER) and decodes there (DXVA); each picture is turned into B8G8R8A8 by the video processor
/// (which feature level 9_3 has: a shader there cannot sample NV12) into a texture of this file's own, and the decoder's
/// sample goes back to it at once, so its pool never runs dry however many pictures an app holds. A TextureView shows such
/// a picture from there (GfxHost::showVideoFrame); only where an app wants it in memory is it read back (read_picture).
/// The device's immediate context is Direct2D's too: every call that may use it is made under GfxHost's lock, and the
/// device is multithread-protected for what the decoder does on threads of its own.
/// One for each of GfxHost's devices (GfxHost::deviceGeneration): a lost one is replaced by a new one (GfxHost.h, "A lost
/// device"), and so is this, with a device manager of its own; a decoder keeps the one it was set up with (Codec::video)
/// and moves to the new one (Codec::move), a picture the one it was made on.
struct GpuVideo {
    bool ok = false;
    unsigned generation = 0;            // which of GfxHost's devices it is on
    std::string described;              // for the log: where, or why not
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> immediate;
    winrt::com_ptr<ID3D11VideoDevice> video;
    winrt::com_ptr<ID3D11VideoContext> videoContext;
    winrt::com_ptr<IMFDXGIDeviceManager> manager;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_9_1;
};

/// The flag file codec-no-gpu in LocalState\flags: pictures decoded in software, as before, to compare.
bool gpuWanted() {
    static const bool wanted = !files::exists(platform::localStateDirectory() + L"\\flags\\codec-no-gpu");
    return wanted;
}

/// Whether a decoder's own calls (Media Foundation's, which use the device's immediate context for its DXVA work) are made
/// under GfxHost's lock, as everything of this file's own that uses the context is (the video processor, read-backs): only
/// with the flag file codec-gpu-locked in LocalState\flags, to compare. Otherwise they are left to the device's
/// multithread protection alone -- the video context's calls change none of the pipeline's state that Direct2D keeps --,
/// so that Direct2D's drawing does not wait for a decode. Under the lock a 1080p H.264 decode held it 3 to 4 s of every
/// 5 s on an HP Elite x3, and every app's drawing waited: YouTube showed some 4 pictures a second, its render thread
/// 123 ms drawing a frame's lists where it took 15 to 50 without (the flag codec-gpu-unlocked then, 0.1.0.704).
bool lockDecoderCalls() {
    static const bool locked = files::exists(platform::localStateDirectory() + L"\\flags\\codec-gpu-locked");
    return locked;
}

uint64_t nowNs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// The pictures' way on GfxHost's device as it is now: made the first time a picture decoder asks after the app's first
/// drawing (GfxHost has its device, or knows it has none, from then on), and again for each new device GfxHost makes after
/// a loss. Null before the first drawing, and while the device is lost and a new one is being made: a decoder made then
/// decodes in software, and the next one asks again. Said in the log once for each device.
std::shared_ptr<GpuVideo> gpuVideo() {
    static std::mutex mutex;
    static std::shared_ptr<GpuVideo>* const current = new std::shared_ptr<GpuVideo>(); // never destroyed: decoders may outlive everything else
    std::lock_guard<std::mutex> lock(mutex);
    GfxHost& gfx = GfxHost::shared();
    const unsigned generation = gfx.deviceGeneration();
    ID3D11Device* device = gfx.device();
    if (*current && (*current)->generation == generation && (!(*current)->ok || device)) return *current;
    if (gpuWanted() && !device) {
        const GfxHost::Counts counts = gfx.counts();
        if (!counts.started) return nullptr; // (no drawing yet: asked again by the next decoder)
        if (counts.gpu && counts.gpuLost && !counts.gaveUp) return nullptr; // (a new device is being made: asked again)
    }
    auto g = std::make_shared<GpuVideo>();
    g->generation = generation;
    if (!gpuWanted()) {
        g->described = "not asked for (the flag codec-no-gpu)";
    } else if (!device) {
        g->described = "no graphics processor's device (the views are drawn in memory)";
    } else if (!gfx.videoSupport()) {
        g->described = "the device has no video interfaces";
    } else {
        g->device.copy_from(device);
        g->device->GetImmediateContext(g->immediate.put());
        g->level = g->device->GetFeatureLevel();
        g->video = g->device.try_as<ID3D11VideoDevice>();
        g->videoContext = g->immediate.try_as<ID3D11VideoContext>();
        UINT token = 0;
        HRESULT hr = g->video && g->videoContext ? MFCreateDXGIDeviceManager(&token, g->manager.put()) : E_NOINTERFACE;
        if (SUCCEEDED(hr)) {
            if (auto mt = g->device.try_as<ID3D10Multithread>()) mt->SetMultithreadProtected(TRUE);
            hr = g->manager->ResetDevice(g->device.get(), token);
        }
        if (FAILED(hr)) {
            g->described = format("the device's video interfaces cannot be had (0x%08X)", unsigned(hr));
            g->manager = nullptr;
        } else {
            g->ok = true;
            g->described = format("on the graphics processor (DXVA, feature level %d_%d), shown from there", int(g->level) >> 12, (int(g->level) >> 8) & 15);
        }
    }
    const bool again = *current != nullptr;
    if (!again || (*current)->ok != g->ok || g->ok)
        shellLog::write(again && g->ok ? format("codec: the graphics processor's device was made again after a loss (device %u): pictures are decoded "
                                                "there, by decoders made from now on and by those decoding now from their next sample",
                                                generation)
                                       : "codec: pictures are decoded " + std::string(g->ok ? "" : "in software: ") + g->described);
    *current = g;
    return g;
}

/// Whether GfxHost's device has gone from under what was set up with `video` (lost, or replaced by a new one).
bool videoGone(const GpuVideo& video) {
    GfxHost& gfx = GfxHost::shared();
    return gfx.deviceGeneration() != video.generation || !gfx.device();
}

/// A call on `video`'s device failed with `hr`: GfxHost told, where that is the device lost (GfxHost::deviceFailed).
void videoFailed(const GpuVideo* video, const char* what, HRESULT hr) {
    if (video && video->device) GfxHost::shared().deviceFailed(what, long(hr), video->device.get());
}

/// GfxHost's lock on the device, held for whatever may use its immediate context; nothing where `on` is false.
class DeviceLock {
public:
    explicit DeviceLock(bool on) : on_(on) {
        if (on_) GfxHost::shared().lockDevice();
    }
    ~DeviceLock() {
        if (on_) GfxHost::shared().unlockDevice();
    }
    DeviceLock(const DeviceLock&) = delete;
    DeviceLock& operator=(const DeviceLock&) = delete;

private:
    bool on_;
};

/// DXVA's decoder profiles for H.264 and H.265 (d3d11.h's D3D11_DECODER_PROFILE_H264_VLD_NOFGT and _HEVC_VLD_MAIN, written
/// out here: d3d11.h only declares them, for dxguid.lib, which the shell does not link).
const GUID kDxvaH264 = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID kDxvaHevcMain = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};

/// What a picture decoder may take, found once for each kind (CodecHost::limitsThunk).
struct VideoLimits {
    bool known = false;  // false: Windows could not be asked (no Direct3D device at all)
    bool profile = false; // the graphics processor has a DXVA decoder for the kind
    int probedWidth = 0, probedHeight = 0; // the largest picture its decoder took, 0 when it took none of them
    std::string adapter;
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_9_1;
};

/// The pictures, landscape, a DXVA decoder is asked for in turn, as Chromium asks (media/gpu/windows'
/// supported_profile_helpers): the largest it takes is its limit.
const int kProbeSizes[][2] = {{1280, 720}, {1920, 1088}, {2560, 1440}, {3840, 2160}, {4096, 2160}, {4096, 2304}};

/// The graphics processor's DXVA decoder for `profile` on `device`: whether there is a supported output format, and the largest
/// of kProbeSizes it takes (GetVideoDecoderConfigCount answers for a size it can decode; the first it refuses ends it).
void probeDecoder(ID3D11Device* device, const GUID& profile, VideoLimits& out) {
    winrt::com_ptr<ID3D11VideoDevice> video;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11VideoDevice), video.put_void())) || !video) return;
    bool there = false;
    const UINT count = video->GetVideoDecoderProfileCount();
    for (UINT i = 0; i < count && !there; i++) {
        GUID g = {};
        if (SUCCEEDED(video->GetVideoDecoderProfile(i, &g)) && g == profile) there = true;
    }
    if (!there) return;
    BOOL supported = FALSE;
    DXGI_FORMAT output = DXGI_FORMAT_NV12;
    if (FAILED(video->CheckVideoDecoderFormat(&profile, output, &supported)) || !supported) {
#ifdef MG_WP81
        output = DXGI_FORMAT_420_OPAQUE;
        if (profile != kDxvaH264 || FAILED(video->CheckVideoDecoderFormat(&profile, output, &supported)) || !supported) return;
#else
        return;
#endif
    }
    out.profile = true;
    for (const auto& size : kProbeSizes) {
        D3D11_VIDEO_DECODER_DESC desc = {};
        desc.Guid = profile;
        desc.SampleWidth = UINT(size[0]);
        desc.SampleHeight = UINT(size[1]);
        desc.OutputFormat = output;
        UINT configs = 0;
        if (FAILED(video->GetVideoDecoderConfigCount(&desc, &configs)) || !configs) break;
        out.probedWidth = size[0];
        out.probedHeight = size[1];
    }
}

/// The adapter's name and feature level of `device`.
void describeDevice(ID3D11Device* device, VideoLimits& out) {
    out.level = device->GetFeatureLevel();
    winrt::com_ptr<IDXGIDevice> dxgi;
    winrt::com_ptr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc = {};
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), dxgi.put_void())) && SUCCEEDED(dxgi->GetAdapter(adapter.put())) &&
        SUCCEEDED(adapter->GetDesc(&desc)))
        out.adapter = narrow(desc.Description);
}

/// What Windows says of this device's decoder of `kind`: on GfxHost's device where it has one with the video interfaces,
/// else on a device made for the question and let go after it.
VideoLimits askWindows(int kind) {
    VideoLimits found;
    winrt::com_ptr<ID3D11Device> device;
    GfxHost& gfx = GfxHost::shared();
    if (gfx.device() && gfx.videoSupport()) {
        device.copy_from(gfx.device());
    } else {
        static const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
                                                   D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
        const UINT n = UINT(sizeof(levels) / sizeof(levels[0]));
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels, n, D3D11_SDK_VERSION, device.put(),
                                       nullptr, nullptr);
        if (hr == E_INVALIDARG)
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels + 1, n - 1, D3D11_SDK_VERSION,
                                   device.put(), nullptr, nullptr);
        if (FAILED(hr)) {
            // (No video interfaces: the adapter is still worth knowing, for its class.)
            device = nullptr;
            hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels + 1, n - 1, D3D11_SDK_VERSION, device.put(), nullptr, nullptr);
            if (FAILED(hr)) return found;
            found.known = true;
            describeDevice(device.get(), found);
            return found;
        }
    }
    found.known = true;
    describeDevice(device.get(), found);
    if (gpuWanted()) probeDecoder(device.get(), kind == MEGLER_CODEC_H265 ? kDxvaHevcMain : kDxvaH264, found);
    return found;
}

/// The Adreno's number in an adapter's name ("Qualcomm(R) Adreno(TM) 530 GPU": 530), 0 when it is not one.
int adrenoNumber(const std::string& adapter) {
    const size_t at = adapter.find("Adreno");
    if (at == std::string::npos) return 0;
    for (size_t i = at + 6; i < adapter.size(); i++) {
        if (adapter[i] >= '0' && adapter[i] <= '9') return atoi(adapter.c_str() + i);
    }
    return 0;
}


/// The bytes of the textures pictures are turned into that are there now, every decoder's (GpuPool): what a held picture
/// costs on the graphics processor, which on a phone is the phone's memory.
std::atomic<int64_t> gPictureBytes{0};

/// How much of that there may be before a decoder's next pictures are read back instead: 64 MB below feature level 10_0
/// (phones of 1 GB, whose apps get about 390 MB), 256 MB above. TikTok Lite holds a few pictures of each of two or three
/// decoders, and its process was at 770 MB on a Lumia 650.
int64_t pictureBudget(D3D_FEATURE_LEVEL level) {
#ifdef MG_WP81
    // Fall back to compact NV12 frames sooner on a 390 MiB process budget.
    return phonePictureBudget;
#else
    return int64_t(level < D3D_FEATURE_LEVEL_10_0 ? 64 : 256) << 20;
#endif
}

/// The textures a decoder's pictures are turned into, B8G8R8A8 of the pictures' visible size: one each while the picture is
/// held, then back here for the next (at most two kept). Shared with the pictures, which may outlive their decoder.
struct GpuPool {
    struct Slot {
        winrt::com_ptr<ID3D11Texture2D> texture;
        winrt::com_ptr<ID3D11VideoProcessorOutputView> view; // made for the decoder's enumerator of that generation
        uint64_t madeFor = 0;
        HRESULT made = S_OK;                                 // CreateTexture2D's answer where no texture could be made
        unsigned generation = 0;                             // the device of GfxHost's it is on (GpuVideo::generation)
    };
    std::mutex mutex;
    int width = 0, height = 0;
    unsigned generation = 0;                 // the device of GfxHost's the kept textures are on (GpuVideo::generation)
    std::vector<Slot> free;
    winrt::com_ptr<ID3D11Texture2D> staging; // for read_picture, under GfxHost's lock

    static int64_t bytes(int w, int h) { return int64_t(w) * int64_t(h) * 4; }

    ~GpuPool() { gPictureBytes -= int64_t(free.size()) * bytes(width, height); }

    /// A slot of width x height on `video`'s device: a kept one, or a new texture; empty when none can be made.
    Slot take(const GpuVideo& video, int w, int h) {
        ID3D11Device* device = video.device.get();
        {
            std::lock_guard<std::mutex> lock(mutex);
            // (Those kept of another size, or on a device lost and replaced since, go.)
            if (w != width || h != height || video.generation != generation) {
                gPictureBytes -= int64_t(free.size()) * bytes(width, height);
                free.clear();
                staging = nullptr;
                width = w;
                height = h;
                generation = video.generation;
            }
            if (!free.empty()) {
                Slot s = std::move(free.back());
                free.pop_back();
                return s;
            }
        }
        Slot s;
        // Reserve across decoders before making the texture. S_FALSE is
        // pool pressure, distinct from an actual D3D allocation failure.
        const auto cost = bytes(w, h);
        auto used = gPictureBytes.load();
        do {
            if (used + cost > pictureBudget(video.level)) {
                s.made = S_FALSE;
                return s;
            }
        } while (!gPictureBytes.compare_exchange_weak(used, used + cost));
        s.generation = video.generation;
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = UINT(w);
        desc.Height = UINT(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        s.made = device->CreateTexture2D(&desc, nullptr, s.texture.put());
        if (FAILED(s.made) || !s.texture) {
            gPictureBytes -= cost;
            s.texture = nullptr;
        }
        return s;
    }

#ifdef MG_WP81
    bool lastSlot() {
        std::lock_guard<std::mutex> lock(mutex);
        return reserveConversionSlot(gPictureBytes.load(), bytes(width, height), !free.empty());
    }
#endif

    void give(Slot&& s) {
        if (!s.texture) return;
        D3D11_TEXTURE2D_DESC desc = {};
        s.texture->GetDesc(&desc);
        std::lock_guard<std::mutex> lock(mutex);
        if (int(desc.Width) == width && int(desc.Height) == height && s.generation == generation && free.size() < 2) {
            free.push_back(std::move(s));
            return;
        }
        gPictureBytes -= bytes(int(desc.Width), int(desc.Height));
        s.texture = nullptr;
    }
};

} // namespace

/// A picture out of a decoder: its buffer held (locked) until the core lets it go, or a copy of it; or, decoded on the
/// graphics processor, a texture of its pool's (MEGLER_CODEC_GPU), and its memory once read_picture has read it there.
struct CodecHost::Picture {
    megler_codec_picture info = {};
    winrt::com_ptr<IMFMediaBuffer> buffer;
    winrt::com_ptr<IMF2DBuffer> planar; // when locked as one
    std::vector<uint8_t> copy;
    std::shared_ptr<GpuPool> pool;
    GpuPool::Slot slot;
    std::shared_ptr<GpuVideo> video; // the device its texture is on
    megler_codec_picture read = {}; // a picture on the graphics processor as read into `copy`

    // Caller holds the immediate-context lock.
    bool readLocked();

    ~Picture() {
        if (planar) planar->Unlock2D();
        else if (buffer) buffer->Unlock();
        if (pool) pool->give(std::move(slot));
    }
};

bool CodecHost::Picture::readLocked() {
    if (!slot.texture || !pool || !video || !video->ok) return false;
    GpuVideo& g = *video;
    const int w = info.width, h = info.height;
    bool ok = false;
    {
        // One staging texture of the pool's, the picture copied into it and mapped (which waits for the copy).
        std::lock_guard<std::mutex> staging(pool->mutex);
        winrt::com_ptr<ID3D11Texture2D>& s = pool->staging;
        D3D11_TEXTURE2D_DESC desc = {};
        if (s) s->GetDesc(&desc);
        if (!s || int(desc.Width) != w || int(desc.Height) != h) {
            s = nullptr;
            desc = {};
            desc.Width = UINT(w);
            desc.Height = UINT(h);
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(g.device->CreateTexture2D(&desc, nullptr, s.put()))) s = nullptr;
        }
        D3D11_MAPPED_SUBRESOURCE mapped = {};
        if (s) {
            g.immediate->CopyResource(s.get(), slot.texture.get());
            if (SUCCEEDED(g.immediate->Map(s.get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                copy.resize(size_t(w) * size_t(h) * 4);
                for (int y = 0; y < h; y++)
                    memcpy(copy.data() + size_t(y) * size_t(w) * 4, static_cast<const uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch, size_t(w) * 4);
                g.immediate->Unmap(s.get(), 0);
                ok = true;
            }
        }
    }
    if (!ok) return false;
    read = info;
    read.format = MEGLER_CODEC_BGRA;
    read.data = copy.data();
    read.stride = w * 4;
    return true;
}

/// One decoder. `transform` and everything about it are the worker's alone; `mutex` guards what is waiting to be pulled.
struct CodecHost::Codec {
    int kind = 0;
    std::unique_ptr<Worker> worker;
    winrt::com_ptr<IMFTransform> transform;
    winrt::com_ptr<IMFActivate> activation;
    megler_codec_format initialFormat = {};
    std::vector<uint8_t> configuration;
    std::string name;
    DWORD in = 0, out = 0;           // stream ids
    bool decoderSamples = false;     // the decoder brings its own output samples
    bool lowLatency = false;         // MF_LOW_LATENCY was taken
    bool p010 = false;               // the pictures come as P010 (ten bits a sample), and are made NV12's eight here
    bool opaque = false;             // 420O decoder texture, usable only by a D3D video processor
    bool tenBitsFirst = false;       // P010 is taken where NV12 is offered too (CodecHost::preferTenBits, for the tests)
    DWORD outSize = 0, outAlign = 0; // of ours
    winrt::com_ptr<IMFSample> spare; // an output sample of ours the decoder did not fill

    // On the graphics processor (gpuVideo()): the decoder took the device, and what turns its pictures into colour there.
    bool gpu = false;
    std::shared_ptr<GpuVideo> video; // the device it took (gpu), as GfxHost had it then
    bool softForLoss = false;        // in software because GfxHost's device was lost as it was set up: moved to the new one (move)
    uint64_t picturesAtMove = 0;     // `pictures` when it was last made again for a lost device
    bool gpuOff = false;             // the video processor failed: pictures read back from the decoder's buffers instead
    bool bigSaid = false;            // pictures too big to keep a copy of each on this feature level, said
    uint64_t overBudget = 0;         // pictures read back because those held on the graphics processor were as many as they may be
    std::string gpuWhy;              // why it decodes in software where the device is there
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> vpEnumerator;
    winrt::com_ptr<ID3D11VideoProcessor> vp;
    uint64_t vpGeneration = 0;       // which enumerator a pool slot's output view was made for
    int vpInWidth = 0, vpInHeight = 0, vpOutWidth = 0, vpOutHeight = 0;
    struct InputView {
        winrt::com_ptr<ID3D11Texture2D> texture;
        UINT slice = 0;
        winrt::com_ptr<ID3D11VideoProcessorInputView> view;
    };
    std::vector<InputView> inputViews; // the decoder's textures' slices, as the video processor reads them
    std::shared_ptr<GpuPool> pool = std::make_shared<GpuPool>();
    uint64_t gpuPictures = 0;
    // Every 5 s while it decodes, what its time went to (sayTimes): the decoder's calls, and the video processor's.
    uint64_t timesFrom = 0, callNs = 0, colourNs = 0, timesSamples = 0, timesPictures = 0, timesGpu = 0;

    // Pictures: what the output type says.
    int frameWidth = 0, frameHeight = 0, cropX = 0, cropY = 0, visibleWidth = 0, visibleHeight = 0, stride = 0;
    int askedWidth = 0, askedHeight = 0; // the app's format's (configure): the most a picture shows where the decoder says no size
    bool sizeLearned = false;           // the size taken from a picture (learnSize), said once
    int learnedWidth = 0, learnedHeight = 0; // the last size so taken, and how many other sizes have been said since
    int relearnedSaid = 0;
    int matrix = 0;
    bool fullRange = false;
    // Sound: what the output type says, and the channels the core is given.
    int rate = 0, channels = 0, outChannels = 0;
    int64_t lastInputUs = 0;

    uint64_t pushed = 0, pictures = 0, blocks = 0, failures = 0;
    std::atomic<const char*> step{"nothing"}; // the call of Media Foundation's being made, for when one does not return

    std::mutex mutex;
    std::deque<Picture*> ready;
    struct Block {
        std::vector<int16_t> samples;
        int frames = 0, rate = 0, channels = 0;
        int64_t timeUs = 0;
    };
    std::deque<Block> sound;
    Block handed; // the block the core was given last: its samples stay until its next call

#ifdef MG_WP81
    PhoneAvcRecovery recovery;
    std::unique_ptr<PhoneAvc> avc;
    bool openAvc() {
        auto decoder = std::make_unique<PhoneAvc>();
        if (!decoder->reset()) return false;
        avc = std::move(decoder);
        name = "OpenH264";
        return true;
    }

    int decodeAvc(const uint8_t* data, size_t size, int64_t timeUs) {
        auto p = std::make_unique<Picture>();
        int result = avc->decode(data,size,timeUs,p->copy,p->info);
        if (result > 0) {
            ++pictures;
            std::lock_guard<std::mutex> lock(mutex);
            ready.push_back(p.release());
        } else if (result < 0) {
            fail("OpenH264 rejected a sample");
        }
        return result;
    }
#endif
    ~Codec() {
        for (Picture* p : ready) delete p;
    }

    void fail(const std::string& what) {
        if (++failures <= 3) shellLog::write(format("codec: %s (%s): %s", kindName(kind), name.c_str(), what.c_str()));
    }

    /// Its worker did not come back from a call: said, with the call, and the decoder given up on. Where the graphics
    /// processor's device it decodes on was lost under it (its removed reason, or GfxHost has replaced it), GfxHost is told,
    /// which makes a new device. A decoder that had decoded in this run then waited on a hung processor, not on itself: it
    /// is not marked -- the next one is made on the new device; given up on so a second time in a run, it is passed over
    /// for the rest of the run. Else -- and a decoder that gave nothing, the device lost or not, which may be what hangs
    /// it, every time -- it is marked (codec-hung.txt: CodecHost::HungMark), and passed over for the rest of this run.
    void gaveUp(const char* doing) {
        const long long limitS = (long long)(callLimit.count() / 1000);
        HRESULT removed = S_OK;
        if (gpu && video && video->device) removed = video->device->GetDeviceRemovedReason();
        const bool lost = FAILED(removed) || (gpu && video && videoGone(*video));
        if (lost && !(pictures > 0 || blocks > 0)) {
            shellLog::write(format("codec: %s (%s): the graphics processor's device it decodes on was lost under it (its reason 0x%08X), before it gave anything",
                                   kindName(kind), name.c_str(), unsigned(removed)));
            if (FAILED(removed)) videoFailed(video.get(), "a decoder's call that did not return", removed);
        } else if (lost) {
            bool again = false;
            {
                std::lock_guard<std::mutex> lock(gHungMutex);
                again = listed(gLostWith, name);
                if (!again) gLostWith.push_back(name);
                else if (!listed(gHungNow, name)) gHungNow.push_back(name);
            }
            shellLog::write(format("codec: %s (%s): %s has not returned from %s after %lld s, the graphics processor's device it decodes on lost under it "
                                   "(its reason 0x%08X): given up on, not marked -- the next decoder is made on a new device%s",
                                   kindName(kind), name.c_str(), doing, step.load(), limitS, unsigned(removed),
                                   again ? "; the second time in this run, so passed over for the rest of it" : ""));
            if (FAILED(removed)) videoFailed(video.get(), "a decoder's call that did not return", removed);
            return;
        }
        const bool worked = pictures > 0 || blocks > 0;
        const std::string build = hungBuild();
        CodecHost::HungMark mark;
        {
            std::lock_guard<std::mutex> lock(gHungMutex);
            readHung();
            CodecHost::HungMark* was = findHung(name);
            mark = CodecHost::hungAgain(was, name, build, worked);
            if (!listed(gHungNow, name)) gHungNow.push_back(name);
            if (!name.empty()) {
                if (was) *was = mark;
                else gHung.push_back(mark);
                writeHung();
            }
        }
        shellLog::write(format("codec: %s (%s): %s has not returned from %s after %lld s; given up on, passed over for the rest of this run, and %s "
                               "(LocalState\\codec-hung.txt: %s)",
                               kindName(kind), name.c_str(), doing, step.load(), limitS,
                               CodecHost::hungPassedOver(mark, build) ? "by the later runs of this Megler" : "tried again by the next run",
                               hungSaid(mark).c_str()));
    }

    /// The decoder given the graphics processor's device (gpuVideo()), where it takes one: it then decodes there (DXVA).
    /// Before its types are set, as Media Foundation asks. Else it decodes in software, as before, and `gpuWhy` says why.
    void useGpu() {
        gpu = gpuOff = softForLoss = false;
        video = nullptr;
        gpuWhy.clear();
        dropProcessor();
        if (!isVideo(kind) || !transform) return;
        std::shared_ptr<GpuVideo> got = gpuVideo();
        if (!got) {
            // (GfxHost's device lost, a new one not made yet; or no drawing yet.)
            const GfxHost::Counts counts = GfxHost::shared().counts();
            if (counts.gpuLost) {
                softForLoss = true;
                gpuWhy = "the graphics processor's device is lost, a new one not made yet";
            }
            return;
        }
        GpuVideo& g = *got;
        if (!g.ok) return;
        winrt::com_ptr<IMFAttributes> attributes;
        if (FAILED(transform->GetAttributes(attributes.put())) || !attributes || !MFGetAttributeUINT32(attributes.get(), MF_SA_D3D11_AWARE, FALSE)) {
            gpuWhy = "it takes no Direct3D 11 device";
            return;
        }
        step = "ProcessMessage(SET_D3D_MANAGER)";
        DeviceLock lock(true);
        const HRESULT hr = transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, ULONG_PTR(g.manager.get()));
        if (FAILED(hr)) {
            gpuWhy = format("it refused the device (0x%08X)", unsigned(hr));
            videoFailed(&g, "the decoder's SET_D3D_MANAGER", hr);
            return;
        }
        gpu = true;
        video = std::move(got);
    }

    /// The decoder in software again, after it would not be set up with the device.
    void leaveGpu(const std::string& why) {
        if (!gpu) return;
        DeviceLock lock(true);
        transform->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
        gpu = false;
        video = nullptr;
        gpuWhy = why;
        dropProcessor();
    }

    void dropProcessor() {
        vp = nullptr;
        vpEnumerator = nullptr;
        inputViews.clear();
        vpInWidth = vpInHeight = vpOutWidth = vpOutHeight = 0;
    }

    /// The video processor for the pictures as the output type has them now: the decoded size in, the visible part out at
    /// its own size, B8G8R8A8; colour as the stream says (BT.601 or BT.709, video or full range, the same defaults as the
    /// core's own conversion), and nothing of the driver's own (no "enhancements"). Under GfxHost's lock.
    bool videoProcessor() {
        if (vp && vpInWidth == frameWidth && vpInHeight == frameHeight && vpOutWidth == visibleWidth && vpOutHeight == visibleHeight) return true;
        dropProcessor();
        if (!video) return false;
        GpuVideo& g = *video;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate = {30, 1};
        desc.InputWidth = UINT(frameWidth);
        desc.InputHeight = UINT(frameHeight);
        desc.OutputFrameRate = {30, 1};
        desc.OutputWidth = UINT(visibleWidth);
        desc.OutputHeight = UINT(visibleHeight);
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        step = "CreateVideoProcessor";
        HRESULT hr = g.video->CreateVideoProcessorEnumerator(&desc, vpEnumerator.put());
        UINT in = 0, out = 0;
        const DXGI_FORMAT input = opaque ? DXGI_FORMAT_420_OPAQUE : DXGI_FORMAT_NV12;
        if (SUCCEEDED(hr)) hr = vpEnumerator->CheckVideoProcessorFormat(input, &in);
        if (SUCCEEDED(hr)) hr = vpEnumerator->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &out);
        if (SUCCEEDED(hr) && (!(in & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) || !(out & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))) hr = E_NOTIMPL;
        if (SUCCEEDED(hr)) hr = g.video->CreateVideoProcessor(vpEnumerator.get(), 0, vp.put());
        if (FAILED(hr)) {
            fail(format("no video processor from %s %dx%d to BGRA %dx%d (0x%08X)", opaque ? "420O" : "NV12",
                        frameWidth, frameHeight, visibleWidth, visibleHeight, unsigned(hr)));
            videoFailed(&g, "CreateVideoProcessor", hr);
            dropProcessor();
            gpuOff = true;
            return false;
        }
        vpGeneration++;
        vpInWidth = frameWidth;
        vpInHeight = frameHeight;
        vpOutWidth = visibleWidth;
        vpOutHeight = visibleHeight;
        const bool b709 = matrix == MEGLER_CODEC_BT709 || (matrix != MEGLER_CODEC_BT601 && visibleHeight >= 720);
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE from = {}, to = {};
        from.YCbCr_Matrix = b709 ? 1 : 0;
        from.Nominal_Range = fullRange ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        to.RGB_Range = 0; // 0 to 255
        g.videoContext->VideoProcessorSetStreamColorSpace(vp.get(), 0, &from);
        g.videoContext->VideoProcessorSetOutputColorSpace(vp.get(), &to);
        g.videoContext->VideoProcessorSetStreamFrameFormat(vp.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        g.videoContext->VideoProcessorSetStreamAutoProcessingMode(vp.get(), 0, FALSE);
        const RECT source = {cropX, cropY, cropX + visibleWidth, cropY + visibleHeight}, whole = {0, 0, visibleWidth, visibleHeight};
        g.videoContext->VideoProcessorSetStreamSourceRect(vp.get(), 0, TRUE, &source);
        g.videoContext->VideoProcessorSetStreamDestRect(vp.get(), 0, TRUE, &whole);
        g.videoContext->VideoProcessorSetOutputTargetRect(vp.get(), TRUE, &whole);
        return true;
    }

    /// The video processor's view of a slice of one of the decoder's textures, made once (the decoder's pool is a few
    /// texture arrays that stay as they are until the output type changes).
    ID3D11VideoProcessorInputView* inputView(ID3D11Texture2D* texture, UINT slice) {
        for (const InputView& v : inputViews)
            if (v.texture.get() == texture && v.slice == slice) return v.view.get();
        if (inputViews.size() >= 64) inputViews.clear();
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc = {};
        desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        desc.Texture2D.ArraySlice = slice;
        InputView v;
        v.texture.copy_from(texture);
        v.slice = slice;
        if (!video || FAILED(video->video->CreateVideoProcessorInputView(texture, vpEnumerator.get(), &desc, v.view.put()))) return nullptr;
        inputViews.push_back(std::move(v));
        return inputViews.back().view.get();
    }

    /// A picture the decoder made on the graphics processor, turned into colour there, into a texture of the pool's, and
    /// queued as MEGLER_CODEC_GPU; the decoder's sample is let go as this returns. False where the sample is not on the
    /// graphics processor or that cannot be done. Only linear formats permit CPU fallback.
    bool takeGpuPicture(IMFSample* sample) {
        winrt::com_ptr<IMFMediaBuffer> buffer;
        if (FAILED(sample->GetBufferByIndex(0, buffer.put()))) return false;
        auto dxgi = buffer.try_as<IMFDXGIBuffer>();
        winrt::com_ptr<ID3D11Texture2D> texture;
        UINT slice = 0;
        if (!dxgi || FAILED(dxgi->GetResource(__uuidof(ID3D11Texture2D), texture.put_void())) ||
            !texture || FAILED(dxgi->GetSubresourceIndex(&slice))) return false;
        if (opaque) {
            D3D11_TEXTURE2D_DESC desc = {};
            texture->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_420_OPAQUE || desc.MipLevels != 1 || slice >= desc.ArraySize ||
                desc.Width < UINT(frameWidth) || desc.Height < UINT(frameHeight)) return false;
        }
        // (The video processor uses the immediate context: under GfxHost's lock, however the decoder's own calls are made.)
        DeviceLock device(true);
        const uint64_t from = nowNs();
        struct Spent {
            uint64_t& into;
            uint64_t from;
            ~Spent() { into += nowNs() - from; }
        } spent{colourNs, from};
        if (!videoProcessor()) return false;
        GpuVideo& g = *video;
        ID3D11VideoProcessorInputView* input = inputView(texture.get(), slice);
        // Let Picture return the slot on every exit, including a failed
        // output view or blit. Leaked slots exhaust the GPU budget.
        auto picture = std::make_unique<Picture>();
        picture->pool = pool;
        if (!input) {
            fail("no video processor input view");
            return false;
        }
        picture->slot = pool->take(g, visibleWidth, visibleHeight);
        auto& out = picture->slot;
        if (!out.texture && out.made == S_FALSE) {
            if (!overBudget++)
                shellLog::write(format("codec: %s: no reusable output within the %lld MB texture budget",
                                       kindName(kind), (long long)(pictureBudget(g.level) >> 20)));
            return false;
        }
        if (out.texture && (!out.view || out.madeFor != vpGeneration)) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC desc = {};
            desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            out.view = nullptr;
            if (FAILED(g.video->CreateVideoProcessorOutputView(out.texture.get(), vpEnumerator.get(), &desc, out.view.put()))) out.view = nullptr;
            out.madeFor = vpGeneration;
        }
        if (!out.texture || !out.view) {
            if (!out.texture) videoFailed(&g, "CreateTexture2D", out.made);
            // (With Direct3D's answer and what the pictures held there take: YouTube's Shorts on an HP Elite x3 (748) had a
            // 720x1280 texture refused after some minutes, at 24 to 31 MB of pictures, the process's free addresses in pieces of
            // 13 MB at the most; from then on a third of the pictures or more came through the memory, drawn among the views.)
            fail(format("a picture of %dx%d on the graphics processor has no %s there%s", visibleWidth, visibleHeight,
                        !out.texture ? "texture to be turned into" : "output view",
                        !out.texture ? format(" (CreateTexture2D 0x%08X; every decoder's pictures there take %lld MB)", unsigned(out.made),
                                                       (long long)(gPictureBytes.load() >> 20)).c_str()
                                              : ""));
            return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = input;
        step = "VideoProcessorBlt";
        const HRESULT hr = g.videoContext->VideoProcessorBlt(vp.get(), out.view.get(), 0, 1, &stream);
        if (FAILED(hr)) {
            fail(format("VideoProcessorBlt 0x%08X", unsigned(hr)));
            videoFailed(&g, "VideoProcessorBlt", hr);
            gpuOff = true;
            return false;
        }
        LONGLONG time = 0;
        if (FAILED(sample->GetSampleTime(&time))) time = lastInputUs * 10;
        picture->video = video;
        megler_codec_picture& p = picture->info;
        p.format = MEGLER_CODEC_GPU;
        p.width = visibleWidth;
        p.height = visibleHeight;
        p.matrix = matrix;
        p.full_range = fullRange;
        p.time_us = time / 10;
#ifdef MG_WP81
        // Convert opaque surfaces on the GPU even during output bursts.
        // Only the last slot is copied out, after the blit, before the
        // frame is published. Never recycle a texture held by the app.
        if (opaque && pool->lastSlot()) {
            if (!picture->readLocked()) {
                fail("cannot read the converted 420O picture");
                return false;
            }
            p = picture->read;
            pool->give(std::move(picture->slot));
            if (!overBudget++)
                shellLog::write("codec: reusing the last 420O output slot via BGRA readback, keeping hardware decode");
        }
#endif
        if (!pictures++)
            shellLog::write(format("codec: the first %s picture from %s, %dx%d on the graphics processor (decoded %dx%d, slice %u of the decoder's texture), at %lld ms",
                                   kindName(kind), name.c_str(), visibleWidth, visibleHeight, frameWidth, frameHeight, slice, (long long)(time / 10000)));
        gpuPictures++;
        std::lock_guard<std::mutex> lock(mutex);
        ready.push_back(picture.release());
        return true;
    }

    /// The first output type of this subtype the decoder offers, or null.
    winrt::com_ptr<IMFMediaType> offeredOutput(const GUID& wanted) {
        for (DWORD i = 0;; i++) {
            winrt::com_ptr<IMFMediaType> type;
            if (FAILED(transform->GetOutputAvailableType(out, i, type.put()))) return nullptr;
            GUID subtype = {};
            type->GetGUID(MF_MT_SUBTYPE, &subtype);
            if (subtype == wanted) return type;
        }
    }

    const char* outputName() const { return opaque ? "420O" : p010 ? "P010" : "NV12"; }

    bool fitsGpu() const {
        return visibleWidth > 0 && visibleHeight > 0 && video &&
               (video->level >= D3D_FEATURE_LEVEL_10_0 || int64_t(visibleWidth) * visibleHeight <= 1280 * 720);
    }

    /// Prefer linear formats. Some Phone H.264 decoders only offer opaque DXVA textures.
    bool chooseVideoOutput() {
        // (A new output type is new textures of the decoder's, maybe of a new size: the video processor is made again.)
        dropProcessor();
        step = "GetOutputAvailableType";
        winrt::com_ptr<IMFMediaType> type = tenBitsFirst ? offeredOutput(MFVideoFormat_P010) : nullptr;
        p010 = type != nullptr;
        if (!type) type = offeredOutput(MFVideoFormat_NV12);
        if (!type) p010 = (type = offeredOutput(MFVideoFormat_P010)) != nullptr;
        opaque = false;
#ifdef MG_WP81
        if (!type && gpu && !gpuOff && video && kind == MEGLER_CODEC_H264) {
            type = offeredOutput(MFVideoFormat_420O);
            opaque = type != nullptr;
        }
#endif
        if (type) {
            step = "SetOutputType";
            const HRESULT hr = transform->SetOutputType(out, type.get(), 0);
            if (FAILED(hr)) {
                fail(format("%s output refused (0x%08X)", outputName(), unsigned(hr)));
                return false;
            }
            UINT32 w = 0, h = 0;
            MFGetAttributeSize(type.get(), MF_MT_FRAME_SIZE, &w, &h);
            if (!w || !h) {
                // (An output offered with no size may have one once it is set: the type the decoder now has is read instead.)
                winrt::com_ptr<IMFMediaType> current;
                UINT32 cw = 0, ch = 0;
                if (SUCCEEDED(transform->GetOutputCurrentType(out, current.put())) && current &&
                    SUCCEEDED(MFGetAttributeSize(current.get(), MF_MT_FRAME_SIZE, &cw, &ch)) && cw && ch) {
                    type = current;
                    w = cw;
                    h = ch;
                }
            }
            frameWidth = int(w);
            frameHeight = int(h);
            cropX = cropY = 0;
            visibleWidth = frameWidth;
            visibleHeight = frameHeight;
            MFVideoArea area = {};
            if ((SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr)) ||
                 SUCCEEDED(type->GetBlob(MF_MT_GEOMETRIC_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr))) &&
                area.Area.cx > 0 && area.Area.cy > 0 && area.OffsetX.value >= 0 && area.OffsetY.value >= 0 &&
                area.OffsetX.value + area.Area.cx <= frameWidth && area.OffsetY.value + area.Area.cy <= frameHeight) {
                cropX = area.OffsetX.value & ~1;
                cropY = area.OffsetY.value & ~1;
                visibleWidth = area.Area.cx;
                visibleHeight = area.Area.cy;
            }
            stride = int(INT32(MFGetAttributeUINT32(type.get(), MF_MT_DEFAULT_STRIDE, 0)));
            if (stride <= 0) stride = frameWidth * (p010 ? 2 : 1);
            const UINT32 m = MFGetAttributeUINT32(type.get(), MF_MT_YUV_MATRIX, MFVideoTransferMatrix_Unknown);
            matrix = m == MFVideoTransferMatrix_BT709 ? MEGLER_CODEC_BT709 : m == MFVideoTransferMatrix_BT601 ? MEGLER_CODEC_BT601 : 0;
            fullRange = MFGetAttributeUINT32(type.get(), MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235) == MFNominalRange_0_255;
            if (!streamInfo()) return false;
            if (opaque) {
                stride = 0; // No CPU-visible plane layout, even on a stream change.
                if (!decoderSamples) {
                    fail("420O needs decoder-provided DXGI samples");
                    return false;
                }
                // Some MFTs report 0x0 until their first DXGI sample.
                if (frameWidth > 0 && frameHeight > 0) {
                    DeviceLock lock(true);
                    if (!fitsGpu() || !videoProcessor()) return false;
                }
                shellLog::write("codec: H.264 420O selected (DXVA, GPU conversion)");
            }
            return true;
        }
        std::string offered;
        for (DWORD i = 0;; i++) {
            winrt::com_ptr<IMFMediaType> other;
            if (FAILED(transform->GetOutputAvailableType(out, i, other.put()))) break;
            GUID subtype = {};
            other->GetGUID(MF_MT_SUBTYPE, &subtype);
            offered += (offered.empty() ? "" : " ") + subtypeName(subtype);
        }
        fail("no usable video format among the outputs it offers (" + (offered.empty() ? std::string("none") : offered) + ")");
        return false;
    }

    /// The sound's output type: 16-bit PCM, two channels where the decoder can mix down to them.
    bool chooseAudioOutput(int wantChannels) {
        winrt::com_ptr<IMFMediaType> best;
        int bestChannels = 0;
        for (DWORD i = 0;; i++) {
            winrt::com_ptr<IMFMediaType> type;
            if (FAILED(transform->GetOutputAvailableType(out, i, type.put()))) break;
            GUID subtype = {};
            type->GetGUID(MF_MT_SUBTYPE, &subtype);
            if (subtype != MFAudioFormat_PCM || MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_BITS_PER_SAMPLE, 0) != 16) continue;
            const int ch = int(MFGetAttributeUINT32(type.get(), MF_MT_AUDIO_NUM_CHANNELS, 0));
            // The one with the channels asked for (at most two), else the fewest above that, else any.
            const auto score = [wantChannels](int c) { return c == wantChannels ? 0 : c > 0 && c <= 2 ? 1 : c > 2 ? 100 + c : 1000; };
            if (!best || score(ch) < score(bestChannels)) {
                best = type;
                bestChannels = ch;
            }
        }
        if (!best) {
            fail("no 16-bit PCM among the outputs it offers");
            return false;
        }
        HRESULT hr = E_FAIL;
        if (bestChannels > 2) {
            // Asked to mix down: the same type with two channels.
            winrt::com_ptr<IMFMediaType> stereo;
            if (SUCCEEDED(MFCreateMediaType(stereo.put())) && SUCCEEDED(best->CopyAllItems(stereo.get()))) {
                const UINT32 r = MFGetAttributeUINT32(best.get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0);
                stereo->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                stereo->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                stereo->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, r * 4);
                stereo->DeleteItem(MF_MT_AUDIO_CHANNEL_MASK);
                hr = transform->SetOutputType(out, stereo.get(), 0);
                if (SUCCEEDED(hr)) best = stereo;
            }
        }
        if (FAILED(hr)) hr = transform->SetOutputType(out, best.get(), 0);
        if (FAILED(hr)) {
            fail(format("PCM output refused (0x%08X)", unsigned(hr)));
            return false;
        }
        rate = int(MFGetAttributeUINT32(best.get(), MF_MT_AUDIO_SAMPLES_PER_SECOND, 0));
        channels = int(MFGetAttributeUINT32(best.get(), MF_MT_AUDIO_NUM_CHANNELS, 0));
        outChannels = channels > 2 ? 2 : channels;
        if (rate <= 0 || channels <= 0) {
            fail("its PCM output says no rate or no channels");
            return false;
        }
        return streamInfo();
    }

    bool streamInfo() {
        MFT_OUTPUT_STREAM_INFO info = {};
        const HRESULT hr = transform->GetOutputStreamInfo(out, &info);
        if (FAILED(hr)) {
            fail(format("GetOutputStreamInfo 0x%08X", unsigned(hr)));
            return false;
        }
        decoderSamples = (info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)) != 0;
        outSize = info.cbSize;
        outAlign = info.cbAlignment;
        spare = nullptr;
        return true;
    }

    /// The decoder set up for `format`; false, said in the log, when it will not be.
    bool configure(const megler_codec_format& f) {
        DeviceLock lock(gpu && lockDecoderCalls());
        DWORD ins = 0, outs = 0;
        if (SUCCEEDED(transform->GetStreamCount(&ins, &outs)) && (ins != 1 || outs != 1)) {
            fail(format("%lu inputs and %lu outputs", ins, outs));
            return false;
        }
        if (transform->GetStreamIDs(1, &in, 1, &out) != S_OK) in = out = 0;
        winrt::com_ptr<IMFMediaType> type;
        MFCreateMediaType(type.put());
        if (isVideo(kind)) {
            // Low latency: a picture comes out as soon as the stream's own reordering allows (on this PC's H.264 decoder,
            // after two units of avc.mgau), not when the decoder's whole picture buffer is full (18 to 24 units, varying with
            // its threads). Android's decoders hand pictures out as soon, and apps seek and start by it.
            winrt::com_ptr<IMFAttributes> attributes;
            lowLatency = lowLatencyWanted() && SUCCEEDED(transform->GetAttributes(attributes.put())) && attributes &&
                         SUCCEEDED(attributes->SetUINT32(MF_LOW_LATENCY, TRUE));
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            type->SetGUID(MF_MT_SUBTYPE, kind == MEGLER_CODEC_H264 ? MFVideoFormat_H264 : MFVideoFormat_HEVC);
            if (f.width > 0 && f.height > 0) MFSetAttributeSize(type.get(), MF_MT_FRAME_SIZE, UINT32(f.width), UINT32(f.height));
            askedWidth = f.width;
            askedHeight = f.height;
            type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_MixedInterlaceOrProgressive);
        } else {
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, UINT32(f.sample_rate));
            type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, UINT32(f.channels));
            if (kind == MEGLER_CODEC_AAC) {
                // MF_MT_USER_DATA: what follows WAVEFORMATEX in a HEAACWAVEINFO (payload 0, raw access units; profile not said),
                // then the AudioSpecificConfig.
                std::vector<uint8_t> data(12, 0);
                data[2] = 0xFE;
                if (f.config && f.config_size) data.insert(data.end(), f.config, f.config + f.config_size);
                type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
                type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
                type->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0xFE);
                type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                type->SetBlob(MF_MT_USER_DATA, data.data(), UINT32(data.size()));
            } else {
                type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_MP3);
            }
        }
        step = "SetInputType";
        HRESULT hr = transform->SetInputType(in, type.get(), 0);
        if (FAILED(hr)) {
            fail(format("the input type was refused (0x%08X)", unsigned(hr)));
            return false;
        }
        if (isVideo(kind) ? !chooseVideoOutput() : !chooseAudioOutput(f.channels > 2 ? 2 : f.channels)) return false;
        step = "ProcessMessage(BEGIN_STREAMING)";
        transform->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    /// The pictures' size where the output type said none (0x0), from the first picture: its texture's size on the graphics
    /// processor, else its rows and its length; shown whole, or the app's format's size where the texture is that padded
    /// (shownSize). The H.265
    /// decoder of the Elite x3's Windows offers its NV12 output with no size when it decodes on the graphics processor, and
    /// every picture was refused for it (0.1.0.680: "a picture of 884736 bytes is not 0x0 NV12"): TikTok Lite showed no
    /// video. In software the same decoder says 576x1024.
    bool learnSize(IMFSample* sample) {
        winrt::com_ptr<IMFMediaBuffer> buffer;
        if (FAILED(sample->GetBufferByIndex(0, buffer.put())) || !buffer) return false;
        int w = 0, h = 0, rows = 0;
        const char* from = "texture";
        if (auto dxgi = buffer.try_as<IMFDXGIBuffer>()) {
            winrt::com_ptr<ID3D11Texture2D> texture;
            D3D11_TEXTURE2D_DESC desc = {};
            if (SUCCEEDED(dxgi->GetResource(__uuidof(ID3D11Texture2D), texture.put_void())) && texture) {
                texture->GetDesc(&desc);
                w = int(desc.Width);
                h = int(desc.Height);
            }
        }
        if ((w <= 0 || h <= 0) && !opaque) {
            from = "rows";
            BYTE* base = nullptr;
            LONG pitch = 0;
            DWORD length = 0;
            if (auto planar = buffer.try_as<IMF2DBuffer>(); planar && SUCCEEDED(planar->Lock2D(&base, &pitch))) {
                planar->Unlock2D();
                if (pitch > 0 && SUCCEEDED(buffer->GetCurrentLength(&length)) && length) {
                    rows = int(length / DWORD(pitch) * 2 / 3);
                    w = int(pitch) / (p010 ? 2 : 1);
                    h = rows;
                }
            }
        }
        if (w <= 0 || h <= 0) return false;
        frameWidth = w;
        frameHeight = h;
        cropX = cropY = 0;
        shownSize(askedWidth, askedHeight, w, h, &visibleWidth, &visibleHeight);
        if (!opaque && stride <= 0) stride = w * (p010 ? 2 : 1);
        if (!sizeLearned)
            shellLog::write(format("codec: %s (%s): its output type says no size; the pictures are %dx%d (the first one's %s), %dx%d of them shown",
                                   kindName(kind), name.c_str(), w, h, from, visibleWidth, visibleHeight));
        else if ((w != learnedWidth || h != learnedHeight) && relearnedSaid++ < 50)
            // (Each later size too, where it is another: a decoder an app keeps from clip to clip -- TikTok Lite's, flushed
            // and fed the next clip -- learns each clip's size so, and only the first was said.)
            shellLog::write(format("codec: %s (%s): its output type again says no size; the pictures are now %dx%d (the first one's %s), %dx%d of them "
                                   "shown, the app having asked for %dx%d",
                                   kindName(kind), name.c_str(), w, h, from, visibleWidth, visibleHeight, askedWidth, askedHeight));
        sizeLearned = true;
        learnedWidth = w;
        learnedHeight = h;
        return true;
    }

    /// An output sample of ours, big enough for what the output type says.
    winrt::com_ptr<IMFSample> outputSample() {
        if (spare) return std::exchange(spare, nullptr);
        winrt::com_ptr<IMFSample> sample;
        winrt::com_ptr<IMFMediaBuffer> buffer;
        DWORD size = outSize;
        if (!size) size = isVideo(kind) ? DWORD(frameWidth) * DWORD(frameHeight) * 3 / 2 : DWORD(rate) * DWORD(channels) * 2;
        if (FAILED(MFCreateSample(sample.put())) || FAILED(MFCreateAlignedMemoryBuffer(size, outAlign ? outAlign - 1 : 0, buffer.put())) ||
            FAILED(sample->AddBuffer(buffer.get())))
            return nullptr;
        return sample;
    }

    /// A decoded picture into the queue: on the graphics processor, where it was decoded there (takeGpuPicture); else its
    /// buffer held, or (a decoder's own buffer, the graphics processor's too) copied.
    void takePicture(IMFSample* sample) {
        if ((frameWidth <= 0 || frameHeight <= 0) && !learnSize(sample)) {
            fail("a picture of a size the output type does not say, nor its buffer");
            return;
        }
        if (gpu && !gpuOff && video) {
            // Below feature level 10_0 every picture held is a B8G8R8A8 copy of its own, four bytes a pixel, as on
            // venetium-w10m: up to 1280x720 there (an app holds up to eight, 30 MB); larger ones are read back as NV12.
            if (!fitsGpu()) {
                if (!bigSaid)
                    shellLog::write(format("codec: %s pictures of %dx%d are decoded on the graphics processor and read back: at feature level 9_3 a copy "
                                           "of each held there would be %d MB",
                                           kindName(kind), visibleWidth, visibleHeight, visibleWidth * visibleHeight * 4 >> 20));
                bigSaid = true;
            } else if (takeGpuPicture(sample)) {
                return;
            }
        }
        auto picture = std::make_unique<Picture>();
        LONGLONG time = 0;
        if (FAILED(sample->GetSampleTime(&time))) time = lastInputUs * 10;
        winrt::com_ptr<IMFMediaBuffer> buffer;
        if (FAILED(sample->ConvertToContiguousBuffer(buffer.put()))) {
            fail("a picture's buffer could not be had");
            return;
        }
        BYTE* base = nullptr;
        LONG pitch = 0;
        DWORD length = 0;
        // The chroma follows the luma of all the rows there are: a picture on the graphics processor (read back here, the
        // buffer mapping its texture) has its texture's height of them, which may be more than the output type's (a
        // decoder's textures are of whole macroblocks).
        size_t lumaRows = size_t(frameHeight);
        if (auto dxgi = buffer.try_as<IMFDXGIBuffer>()) {
            winrt::com_ptr<ID3D11Texture2D> texture;
            D3D11_TEXTURE2D_DESC desc = {};
            if (SUCCEEDED(dxgi->GetResource(__uuidof(ID3D11Texture2D), texture.put_void())) && texture) {
                texture->GetDesc(&desc);
                if (int(desc.Height) > frameHeight) lumaRows = desc.Height;
            }
        }
        if (auto planar = buffer.try_as<IMF2DBuffer>(); planar && SUCCEEDED(planar->Lock2D(&base, &pitch)) && base && pitch > 0) {
            picture->planar = planar;
            length = DWORD(pitch) * DWORD(lumaRows) * 3 / 2;
        } else if (SUCCEEDED(buffer->Lock(&base, nullptr, &length)) && base) {
            pitch = stride;
            lumaRows = size_t(frameHeight);
        } else {
            fail("a picture's buffer could not be locked");
            return;
        }
        picture->buffer = buffer;
        if (DWORD(pitch) * DWORD(frameHeight) * 3 / 2 > length || visibleWidth <= 0 || visibleHeight <= 0) {
            fail(format("a picture of %lu bytes is not %dx%d NV12 with rows of %ld", length, frameWidth, frameHeight, pitch));
            return;
        }
        const size_t bytes = p010 ? 2 : 1; // a sample's
        const BYTE* luma = base + size_t(cropY) * size_t(pitch) + size_t(cropX) * bytes;
        const BYTE* chroma = base + lumaRows * size_t(pitch) + size_t(cropY / 2) * size_t(pitch) + size_t(cropX) * bytes;
        if (decoderSamples || p010) {
            // The decoder's own buffer goes back to it, or P010 is made NV12: the visible part copied out, eight bits a
            // sample (P010 has its ten in the high bits of sixteen: the high byte of each, little-endian).
            const size_t w = size_t(visibleWidth), h = size_t(visibleHeight), ch = (h + 1) / 2, cw = (w + 1) & ~size_t(1);
            picture->copy.resize(w * h + cw * ch);
            uint8_t* to = picture->copy.data();
            for (size_t y = 0; y < h; y++, to += w) {
                const BYTE* from = luma + y * size_t(pitch);
                if (!p010) memcpy(to, from, w);
                else for (size_t x = 0; x < w; x++) to[x] = from[2 * x + 1];
            }
            for (size_t y = 0; y < ch; y++, to += cw) {
                const BYTE* from = chroma + y * size_t(pitch);
                if (!p010) memcpy(to, from, cw);
                else for (size_t x = 0; x < cw; x++) to[x] = from[2 * x + 1];
            }
            if (picture->planar) picture->planar->Unlock2D();
            else picture->buffer->Unlock();
            picture->planar = nullptr;
            picture->buffer = nullptr;
            luma = picture->copy.data();
            chroma = picture->copy.data() + w * h;
            pitch = LONG(w);
            picture->info.chroma_stride = int(cw);
        } else {
            picture->info.chroma_stride = int(pitch);
        }
        megler_codec_picture& p = picture->info;
        p.format = MEGLER_CODEC_NV12;
        p.width = visibleWidth;
        p.height = visibleHeight;
        p.data = luma;
        p.chroma = chroma;
        p.stride = int(pitch);
        p.matrix = matrix;
        p.full_range = fullRange;
        p.time_us = time / 10;
        if (!pictures++)
            shellLog::write(format("codec: the first %s picture from %s, %dx%d (decoded %dx%d, rows of %ld), at %lld ms", kindName(kind), name.c_str(), visibleWidth,
                                   visibleHeight, frameWidth, frameHeight, long(pitch), (long long)(time / 10000)));
        std::lock_guard<std::mutex> lock(mutex);
        ready.push_back(picture.release());
    }

    /// Decoded sound into the queue, as 16-bit PCM in one or two channels.
    void takeSound(IMFSample* sample) {
        LONGLONG time = 0;
        const bool timed = SUCCEEDED(sample->GetSampleTime(&time));
        winrt::com_ptr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        DWORD length = 0;
        if (FAILED(sample->ConvertToContiguousBuffer(buffer.put())) || FAILED(buffer->Lock(&data, nullptr, &length)) || !data) {
            fail("a block of sound could not be read");
            return;
        }
        Block b;
        b.frames = int(length / DWORD(channels * 2));
        b.rate = rate;
        b.channels = outChannels;
        b.timeUs = timed ? time / 10 : lastInputUs;
        const int16_t* from = reinterpret_cast<const int16_t*>(data);
        if (channels == outChannels) {
            b.samples.assign(from, from + size_t(b.frames) * size_t(channels));
        } else {
            b.samples.resize(size_t(b.frames) * 2);
            for (int i = 0; i < b.frames; i++) {
                b.samples[size_t(i) * 2] = from[size_t(i) * size_t(channels)];
                b.samples[size_t(i) * 2 + 1] = from[size_t(i) * size_t(channels) + 1];
            }
        }
        buffer->Unlock();
        if (!b.frames) return;
        if (!blocks++)
            shellLog::write(format("codec: the first %s sound from %s, %d frames at %d Hz in %d channels (%d decoded), at %lld ms", kindName(kind), name.c_str(), b.frames,
                                   rate, outChannels, channels, (long long)(b.timeUs / 1000)));
        std::lock_guard<std::mutex> lock(mutex);
        sound.push_back(std::move(b));
    }

    /// Everything the decoder has to give, into the queues; false when it failed.
    bool takeOutputs() {
        for (int guard = 0; guard < 1000; guard++) {
            winrt::com_ptr<IMFSample> ours;
            if (!decoderSamples) {
                ours = outputSample();
                if (!ours) {
                    fail("no memory for an output sample");
                    return false;
                }
            }
            MFT_OUTPUT_DATA_BUFFER buffer = {};
            buffer.dwStreamID = out;
            buffer.pSample = ours.get();
            DWORD status = 0;
            step = "ProcessOutput";
            const HRESULT hr = transform->ProcessOutput(0, 1, &buffer, &status);
            if (buffer.pEvents) buffer.pEvents->Release();
            winrt::com_ptr<IMFSample> theirs;
            if (decoderSamples && buffer.pSample) theirs.attach(buffer.pSample);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (ours) spare = ours;
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE || (buffer.dwStatus & MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE)) {
                const bool chosen = isVideo(kind) ? chooseVideoOutput() : chooseAudioOutput(outChannels);
                if (!chosen) return false;
                if (isVideo(kind))
                    shellLog::write(format("codec: %s pictures are now %dx%d %s, %dx%d of them shown from %d,%d", kindName(kind), frameWidth,
                                           frameHeight, outputName(), visibleWidth, visibleHeight, cropX, cropY));
                else
                    shellLog::write(format("codec: %s sound is now %d Hz in %d channels", kindName(kind), rate, channels));
                if (hr == MF_E_TRANSFORM_STREAM_CHANGE) continue;
            }
            if (FAILED(hr)) {
                fail(format("ProcessOutput 0x%08X", unsigned(hr)));
                if (gpu) videoFailed(video.get(), "the decoder's ProcessOutput", hr);
                return false;
            }
            IMFSample* sample = decoderSamples ? theirs.get() : ours.get();
            if (!sample || (buffer.dwStatus & MFT_OUTPUT_DATA_BUFFER_NO_SAMPLE)) continue;
            if (opaque) {
                // Never Lock2D, flatten or interpret an opaque surface as NV12.
                if (!gpu || gpuOff || !video || ((frameWidth <= 0 || frameHeight <= 0) && !learnSize(sample)) ||
                    !fitsGpu() || !takeGpuPicture(sample)) return false;
            } else if (isVideo(kind)) takePicture(sample);
            else takeSound(sample);
        }
        fail("it would not stop giving output");
        return false;
    }

    /// Every 5 s of decoding, a line of what the time went to: the decoder's calls (not under GfxHost's lock, or under it: the
    /// flag codec-gpu-locked), and the video processor's turning its pictures into colour; where a picture decoder's time goes
    /// is where an app's drawing waits.
    void sayTimes() {
        const uint64_t now = nowNs();
        if (!timesFrom) timesFrom = now;
        if (now - timesFrom < 5000000000ull || !isVideo(kind)) return;
        const double ms = 1e-6;
        const std::string read = overBudget ? format(" (%llu read back for that so far)", (unsigned long long)overBudget) : std::string();
        shellLog::write(format("codec: %s (%s), %.1f s: %llu samples, %llu pictures (%llu on the graphics processor); %.0f ms in the decoder's calls%s, %.0f ms "
                               "turning pictures into colour; every decoder's pictures there take %lld MB now%s",
                               kindName(kind), name.c_str(), double(now - timesFrom) * 1e-9, (unsigned long long)timesSamples, (unsigned long long)timesPictures,
                               (unsigned long long)timesGpu, double(callNs - std::min(callNs, colourNs)) * ms,
                               gpu ? (lockDecoderCalls() ? " (holding the device's lock)" : " (not holding the device's lock)") : "", double(colourNs) * ms,
                               (long long)(gPictureBytes.load() >> 20), read.c_str()));
        timesFrom = now;
        callNs = colourNs = timesSamples = timesPictures = timesGpu = 0;
    }

    /// The decoder made anew (ShutdownObject, ActivateObject) and set up as it was opened, with the configuration bytes it
    /// was opened with: given GfxHost's device as it is now where `toGpu` (else in software). Its pictures start again from
    /// the stream's next key frame. False where it cannot be made so.
    bool remake(bool toGpu) {
        spare = nullptr;
        transform = nullptr;
        dropProcessor();
        gpu = false;
        video = nullptr;
        step = "ShutdownObject (made again)";
        activation->ShutdownObject();
        step = "ActivateObject (made again)";
        const HRESULT hr = activation->ActivateObject(__uuidof(IMFTransform), transform.put_void());
        initialFormat.config = configuration.empty() ? nullptr : configuration.data();
        initialFormat.config_size = configuration.size();
        if (FAILED(hr)) {
            transform = nullptr;
            return false;
        }
        opaque = false;
        if (toGpu) useGpu();
        bool ok = configure(initialFormat);
        if (!ok && gpu) {
            // (Set up for the graphics processor it would not be: in software, as at its opening.)
            leaveGpu("its types were refused with the device");
            ok = configure(initialFormat);
        }
        if (!ok) {
            transform = nullptr;
            gpu = false;
            video = nullptr;
        }
        return ok;
    }

    /// Before a sample: a picture decoder whose device of GfxHost's has gone (lost, or replaced by a new one) -- whatever it
    /// held there is gone with it -- made anew on GfxHost's device as it is now, or in software while a new one is being
    /// made; and one made so in software, that has given no picture since, made anew on the new device once there is one.
    /// One that decodes in software and has given pictures moves at its next flush.
    void move() {
        if (!isVideo(kind) || !activation) return;
        const bool gone = gpu && video && videoGone(*video);
        const bool back = !gpu && softForLoss && pictures == picturesAtMove && GfxHost::shared().device();
        if (!gone && !back) return;
        const unsigned from = video ? video->generation : 0;
        if (!remake(true)) {
            fail("could not be made again after the graphics processor's device it decoded on was lost");
            return;
        }
        picturesAtMove = pictures;
        shellLog::write(format("codec: %s (%s): %s; made again %s, its pictures from the stream's next key frame", kindName(kind), name.c_str(),
                               gone ? format("the graphics processor's device it decoded on (device %u) was lost", from).c_str()
                                    : "the graphics processor's device is there again",
                               gpu ? format("on the new device (device %u)", video->generation).c_str() : ("in software (" + gpuWhy + ")").c_str()));
    }

    bool push(const uint8_t* data, size_t size, int64_t timeUs) {
#ifdef MG_WP81
        auto send = [this](const uint8_t* unit, size_t bytes, int64_t pts) {
            if (!avc) return pushMft(unit, bytes, pts);
            ++pushed;
            return decodeAvc(unit, bytes, pts) >= 0;
        };
        if (recovery.waiting) return recovery.resume(data, size, timeUs, send);
        if (avc) return send(data, size, timeUs);
#endif
        move();
#ifdef MG_WP81
        const bool wasOpaque = opaque;
        const auto before = pictures;
        if (gpu && kind == MEGLER_CODEC_H264) recovery.remember(data, size, timeUs);
        const bool ok = pushMft(data, size, timeUs);
        if (pictures != before) recovery.finishStartup();
        if (ok || (!wasOpaque && !opaque)) return ok;
        // All output samples and the immediate-context lock have been
        // released by pushMft. Recreate once, off DXVA for this stream.
        return recoverOpaque();
#else
        return pushMft(data, size, timeUs);
#endif
    }

#ifdef MG_WP81
    bool recoverOpaque() {
        shellLog::write("codec: 420O output failed, restarting H.264 in software");
        softForLoss = false;
        gpuWhy = "420O output unavailable";
        if ((!activation || !remake(false)) && !openAvc()) return false;
        return recovery.restart([this](const uint8_t* data, size_t size, int64_t pts) {
            return avc ? decodeAvc(data, size, pts) >= 0 : pushMft(data, size, pts);
        });
    }
#endif

    bool pushMft(const uint8_t* data, size_t size, int64_t timeUs) {
        if (!transform) { fail("no active decoder"); return false; }
        const uint64_t from = nowNs(), picturesBefore = pictures, gpuBefore = gpuPictures;
        struct Said {
            Codec& c;
            uint64_t from, pictures, gpu;
            ~Said() {
                c.callNs += nowNs() - from;
                c.timesSamples++;
                c.timesPictures += c.pictures - pictures;
                c.timesGpu += c.gpuPictures - gpu;
                c.sayTimes();
            }
        } said{*this, from, picturesBefore, gpuBefore};
        // (A decoder on the graphics processor uses the device's immediate context, which Direct2D draws with too.)
        DeviceLock lock(gpu && lockDecoderCalls());
        winrt::com_ptr<IMFSample> sample;
        winrt::com_ptr<IMFMediaBuffer> buffer;
        BYTE* to = nullptr;
        if (FAILED(MFCreateSample(sample.put())) || FAILED(MFCreateMemoryBuffer(DWORD(size), buffer.put())) || FAILED(buffer->Lock(&to, nullptr, nullptr))) {
            fail("no memory for an input sample");
            return false;
        }
        memcpy(to, data, size);
        buffer->Unlock();
        buffer->SetCurrentLength(DWORD(size));
        sample->AddBuffer(buffer.get());
        sample->SetSampleTime(timeUs * 10);
        lastInputUs = timeUs;
        pushed++;
        step = "ProcessInput";
        HRESULT hr = transform->ProcessInput(in, sample.get(), 0);
        if (hr == MF_E_NOTACCEPTING) {
            // Output first, then the sample again.
            if (!takeOutputs()) return false;
            step = "ProcessInput";
            hr = transform->ProcessInput(in, sample.get(), 0);
        }
        if (FAILED(hr)) {
            fail(format("ProcessInput 0x%08X for a sample of %zu bytes at %lld ms", unsigned(hr), size, (long long)(timeUs / 1000)));
            return false;
        }
        return takeOutputs();
    }

#ifdef MG_WP81
    void drainAvc() {
        for (int i = 0; i < 16 && decodeAvc(nullptr, 0, 0) > 0; ++i) {}
    }
#endif

    void drain() {
#ifdef MG_WP81
        if (avc) return drainAvc();
#endif
        if (!transform) return;
#ifdef MG_WP81
        const bool wasOpaque = opaque;
        const auto before = pictures;
        const bool ok = drainMft();
        if (pictures != before) recovery.finishStartup();
        if (!ok && (wasOpaque || opaque) && recoverOpaque()) {
            if (avc) drainAvc();
            else drainMft();
        }
#else
        drainMft();
#endif
    }

    bool drainMft() {
        DeviceLock lock(gpu && lockDecoderCalls());
        step = "ProcessMessage(COMMAND_DRAIN)";
        transform->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        return takeOutputs();
    }

    void flush() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (Picture* p : ready) delete p;
            ready.clear();
            sound.clear();
        }
#ifdef MG_WP81
        recovery = {};
        if (avc) {
            if (!avc->reset()) fail("OpenH264 reset failed");
            return;
        }
#endif
        // On Mobile's Microsoft H265 MFT, COMMAND_FLUSH leaves a black first
        // picture and drops the tail of the next GOP (also on the Lumia 950 XL).
        // Recreate the MFT, with owned configuration bytes, for an independent
        // decode after a seek. All COM work stays on this codec's timed worker.
        // A picture decoder on a device of GfxHost's lost since, or in software for want of a device while it was lost, moves to
        // GfxHost's device as it is now: made anew, as an H.265 decoder is at every flush.
        const bool moving = isVideo(kind) && activation && ((gpu && video && videoGone(*video)) || (softForLoss && GfxHost::shared().device()));
        DeviceLock lock(gpu && lockDecoderCalls());
        if ((kind == MEGLER_CODEC_H265 || moving) && activation) {
            const bool wasGpu = gpu || moving;
            const unsigned from = video ? video->generation : 0;
            if (!remake(wasGpu)) {
                fail(format("could not recreate %s decoder after flush", kindName(kind)));
            } else if (moving) {
                picturesAtMove = pictures;
                shellLog::write(format("codec: %s decoder recreated after flush on the graphics processor's new device%s%s", kindName(kind),
                                       from ? format(" (it decoded on device %u, lost since)", from).c_str() : " (it decoded in software while the device was lost)",
                                       gpu ? "" : (", in software now (" + gpuWhy + ")").c_str()));
            } else {
                shellLog::write(std::string("codec: HEVC decoder recreated after flush") + (wasGpu && !gpu ? ", in software now (" + gpuWhy + ")" : ""));
            }
        } else if (transform) {
            step = "ProcessMessage(COMMAND_FLUSH)";
            transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        }
    }
};

CodecHost& CodecHost::shared() {
    // Never destroyed: an app's threads may still be in a call when the process ends.
    static CodecHost* const host = new CodecHost();
    return *host;
}

megler_codec_host CodecHost::callbacks() {
    megler_codec_host host = {};
    host.user = this;
    host.reorder = 0; // Media Foundation's decoders hand pictures out in display order
    host.supports = &supportsThunk;
    host.open = &openThunk;
    host.push = &pushThunk;
    host.drain = &drainThunk;
    host.pull_picture = &pullPictureThunk;
    host.release_picture = &releasePictureThunk;
    host.pull_sound = &pullSoundThunk;
    host.flush = &flushThunk;
    host.close = &closeThunk;
    host.read_picture = &readPictureThunk;
    host.show_picture = &showPictureThunk;
    host.limits = &limitsThunk;
    return host;
}

namespace {
std::atomic<bool> gTenBitsFirst{false};
}

void CodecHost::preferTenBits(bool prefer) { gTenBitsFirst = prefer; }

void CodecHost::shownSize(int askedWidth, int askedHeight, int width, int height, int* shownWidth, int* shownHeight) {
    const int padding = 64; // H.265's largest coding block; H.264's textures are padded to 16
    bool padded = askedWidth > 0 && askedHeight > 0 && askedWidth <= width && askedHeight <= height && width - askedWidth < padding &&
                  height - askedHeight < padding;
    *shownWidth = padded ? askedWidth : width;
    *shownHeight = padded ? askedHeight : height;
}

bool CodecHost::parseHungMark(const std::string& line, HungMark* mark) {
    HungMark m;
    size_t tab = line.find('\t');
    m.name = line.substr(0, tab);
    if (m.name.empty()) return false;
    // (The name alone: a line of before 0.1.0.943, of a decoder taken as having given nothing, under an earlier Megler.)
    while (tab != std::string::npos) {
        const size_t from = tab + 1;
        tab = line.find('\t', from);
        const std::string field = line.substr(from, tab == std::string::npos ? std::string::npos : tab - from);
        const size_t eq = field.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = field.substr(0, eq), value = field.substr(eq + 1);
        const int number = std::max(0, std::min(1000000, atoi(value.c_str())));
        if (key == "under") m.build = value;
        else if (key == "hangs") m.hangs = std::max(1, number);
        else if (key == "builds") m.builds = number;
        else if (key == "decoded") m.worked = number != 0;
    }
    *mark = m;
    return true;
}

std::string CodecHost::hungMarkLine(const HungMark& mark) {
    return format("%s\tunder=%s\thangs=%d\tbuilds=%d\tdecoded=%d", mark.name.c_str(), mark.build.c_str(), mark.hangs, mark.builds, mark.worked ? 1 : 0);
}

bool CodecHost::hungPassedOver(const HungMark& mark, const std::string& build) {
    if (mark.build == build) return !mark.worked || mark.hangs >= 3;
    return !mark.worked && mark.builds >= 2;
}

CodecHost::HungMark CodecHost::hungAgain(const HungMark* was, const std::string& name, const std::string& build, bool worked) {
    HungMark m;
    m.name = name;
    m.build = build;
    if (was && was->build == build) {
        m.hangs = was->hangs + 1;
        m.worked = worked || was->worked;
        m.builds = m.worked ? 0 : std::max(1, was->builds);
    } else {
        m.hangs = 1;
        m.worked = worked;
        m.builds = worked ? 0 : was && !was->worked ? was->builds + 1 : 1;
    }
    return m;
}

bool CodecHost::checkCallLimit() {
    // Left as a stuck decoder's worker is: never destroyed.
    auto* worker = new Worker();
    const bool quick = worker->run([] {}, std::chrono::milliseconds(2000));
    const bool slow = worker->run([] { Sleep(400); }, std::chrono::milliseconds(50));
    const auto from = std::chrono::steady_clock::now();
    const bool after = worker->run([] {}, std::chrono::milliseconds(2000));
    const bool atOnce = std::chrono::steady_clock::now() - from < std::chrono::milliseconds(100);
    return quick && !slow && !after && atOnce && worker->stuck();
}

std::string CodecHost::summary() {
    auto line = std::make_shared<std::string>();
    serviceWorker().run([line] {
        for (int kind = MEGLER_CODEC_H264; kind <= MEGLER_CODEC_MP3; kind++) {
            const Found found = decodersFor(kind);
            *line += format("%s%s: %s", line->empty() ? "" : "; ", kindName(kind), found.names.empty() ? "none" : found.names[0].c_str());
        }
    });
    return *line;
}

bool CodecHost::supportsThunk(void*, int kind) {
#ifdef MG_WP81
    if (kind == MEGLER_CODEC_H264) return true;
#endif
    // Asked once for each kind by MediaCodecList, and kept: what Windows has does not change while an app runs.
    static std::mutex mutex;
    static int known[8] = {};
    if (kind < 1 || kind > MEGLER_CODEC_MP3) return false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (known[kind]) return known[kind] > 0;
    }
    auto there = std::make_shared<bool>(false);
    serviceWorker().run([kind, there] {
        const Found found = decodersFor(kind);
        std::string names;
        for (size_t i = 0; i < found.activates.size(); i++) {
            std::string refused;
            if (kind == MEGLER_CODEC_H265) {
                // Some phones list an HEVC transform that cannot activate.
                // Probe once so players can select a working stream.
                winrt::com_ptr<IMFTransform> transform;
                const HRESULT hr = found.activates[i]->ActivateObject(__uuidof(IMFTransform), transform.put_void());
                if (FAILED(hr)) refused = format(" (cannot be made, 0x%08X)", unsigned(hr));
                transform = nullptr;
                found.activates[i]->ShutdownObject();
            }
            if (refused.empty()) *there = true;
            names += (names.empty() ? "" : ", ") + found.names[i] + refused;
        }
        shellLog::write(format("codec: %s decoders: %s", kindName(kind), names.empty() ? "none" : names.c_str()));
    });
    std::lock_guard<std::mutex> lock(mutex);
    known[kind] = *there ? 1 : -1;
    return *there;
}

megler_codec_limits CodecHost::decideLimits(const char* adapter, int featureLevel, bool known, bool profile, int probedWidth, int probedHeight, std::string* why) {
    // The class of the device's graphics processor: what its decoder is known to take, as its maker's media_codecs.xml says
    // for Android (Qualcomm's: msm8909's 1080p at 30 for the Snapdragon 210/212's Adreno 304, msm8939's 1080p at 60, msm8974's
    // and msm8994's 4K at 30, msm8996's 4K, taken at 30 here). Below Direct3D 10 a phone's of the first kind.
    const std::string name = adapter ? adapter : "";
    const int adreno = adrenoNumber(name);
    int capW = 1920, capH = 1088, capRate = 30, softW = 1920, softH = 1088, softRate = 30;
    std::string cls;
    if (adreno) {
        if (adreno < 320 || (adreno >= 400 && adreno < 418) || (adreno >= 500 && adreno < 508)) {
            if (adreno >= 400) capRate = 60;
            if (adreno < 320) softW = 1280, softH = 720; // (four Cortex-A7s)
        } else {
            capW = 3840, capH = 2160, capRate = adreno >= 600 ? 60 : 30;
        }
        cls = format("Adreno %d", adreno);
    } else if (known && featureLevel >= D3D_FEATURE_LEVEL_11_0) {
        capW = 4096, capH = 2304, capRate = 60, softRate = 60;
        cls = "a PC's graphics processor";
    } else if (known && featureLevel >= D3D_FEATURE_LEVEL_10_0) {
        capRate = 60;
        cls = "a graphics processor of Direct3D 10";
    } else {
        cls = known ? "a graphics processor below Direct3D 10" : "no graphics processor known";
    }
    megler_codec_limits l = {};
    if (!profile) {
        // Decoded in software (Media Foundation's decoder without DXVA): what the processor of that class decodes.
        l.max_width = softW, l.max_height = softH, l.max_rate = softRate, l.hardware = false;
        if (why) *why = format("in software, %s's class: %dx%d at %d", cls.c_str(), softW, softH, softRate);
        return l;
    }
    l.hardware = true;
    if (probedWidth < 1280 || probedHeight < 720) {
        // DXVA has the decoder but would not say a size: its class says.
        l.max_width = capW, l.max_height = capH, l.max_rate = capRate;
        if (why) *why = format("DXVA says no size; %s's class: %dx%d at %d", cls.c_str(), capW, capH, capRate);
        return l;
    }
    // What DXVA takes, never past the class; as fast as the class's rate at its largest picture lets a smaller one go, up to 60.
    l.max_width = std::min(probedWidth, capW);
    l.max_height = std::min(probedHeight, capH);
    const int64_t capBlocks = int64_t((capW + 15) / 16) * ((capH + 15) / 16), blocks = int64_t((l.max_width + 15) / 16) * ((l.max_height + 15) / 16);
    l.max_rate = int(std::max<int64_t>(capRate, std::min<int64_t>(60, capBlocks * capRate / blocks)));
    if (why) *why = format("DXVA takes up to %dx%d; %s's class: %dx%d at %d", probedWidth, probedHeight, cls.c_str(), capW, capH, capRate);
    return l;
}

bool CodecHost::limitsThunk(void*, int kind, megler_codec_limits* out) {
#ifdef MG_WP81
    if (kind == MEGLER_CODEC_H264 && platform::preferSoftwareAvc) {
        *out = {1280,720,30,false};
        return true;
    }
#endif
    // Asked once for each kind by MediaCodecList, and kept: the device's decoders do not change while an app runs.
    static std::mutex mutex;
    static megler_codec_limits known[3] = {};
    static bool asked[3] = {};
    if (kind != MEGLER_CODEC_H264 && kind != MEGLER_CODEC_H265) return false;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (asked[kind]) {
            *out = known[kind];
            return true;
        }
    }
    // (On the service worker: Direct3D's calls may want more stack than an app's thread has.)
    auto found = std::make_shared<VideoLimits>();
    serviceWorker().run([kind, found] { *found = askWindows(kind); });
    std::string why;
    const megler_codec_limits l = decideLimits(found->adapter.c_str(), int(found->level), found->known, found->profile, found->probedWidth, found->probedHeight, &why);
    shellLog::write(format("codec: %s pictures up to %dx%d at %d frames a second (%s; %s)", kindName(kind), l.max_width, l.max_height, l.max_rate, why.c_str(),
                           found->adapter.empty() ? "no adapter's name" : found->adapter.c_str()));
    std::lock_guard<std::mutex> lock(mutex);
    known[kind] = l;
    asked[kind] = true;
    *out = l;
    return true;
}

void* CodecHost::openThunk(void*, int kind, const megler_codec_format* asked) {
    auto codec = std::make_unique<Codec>();
    codec->kind = kind;
    codec->tenBitsFirst = gTenBitsFirst;
    codec->worker = std::make_unique<Worker>();
    auto ok = std::make_shared<bool>(false);
    Codec* c = codec.get();
    // The format, and the configuration bytes it points at, the work's own: it may outlive this call.
    megler_codec_format wanted = *asked;
    auto config = std::make_shared<std::vector<uint8_t>>(asked->config, asked->config + (asked->config ? asked->config_size : 0));
    const bool ran = c->worker->run([c, kind, wanted, config, ok]() mutable {
#ifdef MG_WP81
        if (kind == MEGLER_CODEC_H264 && platform::preferSoftwareAvc && c->openAvc()) {
            *ok = true;
            return;
        }
#endif
        wanted.config = config->empty() ? nullptr : config->data();
        const Found found = decodersFor(kind);
        for (size_t i = 0; i < found.activates.size() && !*ok; i++) {
            if (hung(found.names[i])) {
                shellLog::write(format("codec: %s (%s) passed over: it did not return from a call before (LocalState\\codec-hung.txt)", kindName(kind),
                                       found.names[i].c_str()));
                continue;
            }
            winrt::com_ptr<IMFTransform> transform;
            c->name = found.names[i];
            c->step = "ActivateObject";
            const HRESULT hr = found.activates[i]->ActivateObject(__uuidof(IMFTransform), transform.put_void());
            if (FAILED(hr)) {
                c->fail(format("not made (0x%08X)", unsigned(hr)));
                continue;
            }
            c->transform = transform;
            c->failures = 0;
            c->useGpu();
            *ok = c->configure(wanted);
            if (!*ok && c->gpu) {
                // (Set up for the graphics processor it would not be: in software, as before.)
                c->leaveGpu("its types were refused with the device");
                c->failures = 0;
                *ok = c->configure(wanted);
            }
            if (*ok) {
                c->activation = found.activates[i];
                c->initialFormat = wanted;
                c->configuration = *config;
                c->initialFormat.config = c->configuration.empty() ? nullptr : c->configuration.data();
            }
            if (!*ok) {
                c->transform = nullptr;
                found.activates[i]->ShutdownObject();
            }
        }
#ifdef MG_WP81
        if (!*ok && kind == MEGLER_CODEC_H264) *ok = c->openAvc();
#endif
        if (*ok) {
            if (isVideo(kind))
                shellLog::write(format("codec: an %s decoder, %s, for %dx%d%s, %s", kindName(kind), c->name.c_str(), wanted.width, wanted.height,
                                       c->lowLatency ? ", low latency" : lowLatencyWanted() ? ", low latency refused" : ", low latency not asked for (flag)",
                                       c->gpu ? "on the graphics processor"
                                       : c->gpuWhy.empty() ? "in software"
                                                           : ("in software: " + c->gpuWhy).c_str()));
            else
                shellLog::write(format("codec: an %s decoder, %s, for %d Hz in %d channels (gives %d Hz in %d)", kindName(kind), c->name.c_str(), wanted.sample_rate,
                                       wanted.channels, c->rate, c->outChannels));
        } else {
            shellLog::write(format("codec: no %s decoder could be made (%zu found)", kindName(kind), found.activates.size()));
        }
    });
    if (!ran) {
        c->gaveUp("opening it");
        codec.release(); // left to its worker's thread, which may yet come back to it
        return nullptr;
    }
    return *ok ? codec.release() : nullptr;
}

bool CodecHost::pushThunk(void*, void* codec, const uint8_t* data, size_t size, int64_t timeUs) {
    auto* c = static_cast<Codec*>(codec);
    if (c->worker->stuck()) return false;
    auto ok = std::make_shared<bool>(false);
    auto unit = std::make_shared<std::vector<uint8_t>>(data, data + size);
    if (!c->worker->run([c, unit, timeUs, ok] { *ok = c->push(unit->data(), unit->size(), timeUs); })) {
        c->gaveUp("a sample");
        return false;
    }
    return *ok;
}

void CodecHost::drainThunk(void*, void* codec) {
    auto* c = static_cast<Codec*>(codec);
    if (!c->worker->stuck() && !c->worker->run([c] { c->drain(); })) c->gaveUp("the end of the stream");
}

void* CodecHost::pullPictureThunk(void*, void* codec, megler_codec_picture* picture) {
    auto* c = static_cast<Codec*>(codec);
    std::lock_guard<std::mutex> lock(c->mutex);
    if (c->ready.empty()) return nullptr;
    Picture* p = c->ready.front();
    c->ready.pop_front();
    *picture = p->info;
    return p;
}

void CodecHost::releasePictureThunk(void*, void* picture) { delete static_cast<Picture*>(picture); }

bool CodecHost::readPictureThunk(void*, void* picture, megler_codec_picture* out) {
    auto* p = static_cast<Picture*>(picture);
    if (p->info.format != MEGLER_CODEC_GPU) {
        *out = p->info;
        return true;
    }
    if (p->read.data) {
        *out = p->read;
        return true;
    }
    DeviceLock lock(true);
    if (!p->readLocked()) return false;
    *out = p->read;
    return true;
}

int CodecHost::showPictureThunk(void*, void* picture, int textureId) {
    auto* p = static_cast<Picture*>(picture);
    if (p->info.format != MEGLER_CODEC_GPU || !p->slot.texture) return 0;
    return GfxHost::shared().showVideoFrame(textureId, p->slot.texture.get(), p->info.width, p->info.height);
}

bool CodecHost::pullSoundThunk(void*, void* codec, megler_codec_sound* sound) {
    auto* c = static_cast<Codec*>(codec);
    std::lock_guard<std::mutex> lock(c->mutex);
    if (c->sound.empty()) return false;
    c->handed = std::move(c->sound.front());
    c->sound.pop_front();
    sound->samples = c->handed.samples.data();
    sound->frames = c->handed.frames;
    sound->sample_rate = c->handed.rate;
    sound->channels = c->handed.channels;
    sound->time_us = c->handed.timeUs;
    return true;
}

void CodecHost::flushThunk(void*, void* codec) {
    auto* c = static_cast<Codec*>(codec);
    if (!c->worker->stuck() && !c->worker->run([c] { c->flush(); })) c->gaveUp("a flush");
}

void CodecHost::closeThunk(void*, void* codec) {
    auto* c = static_cast<Codec*>(codec);
    if (c->worker->stuck()) {
        // Its worker's thread is still in the decoder: it and the decoder are left to it, not freed under it.
        shellLog::write(format("codec: an %s decoder (%s) closed while a call of its had not returned: left as it is", kindName(c->kind), c->name.c_str()));
        return;
    }
    const bool ran = c->worker->run([c] {
        DeviceLock lock(c->gpu && lockDecoderCalls());
        if (c->transform) {
            c->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            c->transform->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        }
        shellLog::write(format("codec: an %s decoder (%s) closed after %llu samples, %llu pictures (%llu of them on the graphics processor), %llu blocks of "
                               "sound, %llu failures",
                               kindName(c->kind), c->name.c_str(), (unsigned long long)c->pushed, (unsigned long long)c->pictures,
                               (unsigned long long)c->gpuPictures, (unsigned long long)c->blocks, (unsigned long long)c->failures));
#ifdef MG_WP81
        c->avc.reset();
#endif
        c->spare = nullptr;
        c->dropProcessor();
        c->transform = nullptr;
        c->activation = nullptr;
    });
    if (!ran) {
        c->gaveUp("closing it");
        return;
    }
    // A decoder that decoded and came back from every call: a mark an earlier run gave it is taken off.
    if (c->pictures > 0 || c->blocks > 0) forgetHung(c->name, c->pictures, c->blocks);
    // The worker's thread is joined here, its work done; the transform was let go where it was made.
    delete c;
}

} // namespace megler::app
