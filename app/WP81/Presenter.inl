// Included inside namespace phone. The UI owns the chain during startup,
// overlays and recovery. Only the active owner may copy or submit frames.
struct PresentLog {
    FrameCounts frames;
    LARGE_INTEGER frequency{}, start{}, previous{};
    LONGLONG ticks = 0, longest = 0;
    unsigned produced = 0, gaps = 0, refresh = 0, direct = 0;

    enum class Path { Game, Keyboard, Retry, Worker };
    HRESULT present(Output& out, Path path) {
        const bool worker = path == Path::Worker;
        LARGE_INTEGER before, now;
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&before);
        if (!start.QuadPart) start = before;
        HRESULT hr = worker || path == Path::Retry ? out.submit(worker) : out.present(path == Path::Keyboard);
        QueryPerformanceCounter(&now);
        ticks += now.QuadPart - before.QuadPart;
        if (hr == S_FALSE) ++frames.busy;
        if (hr != S_OK) return hr;
        frames.accepted(out.frameSerial);
        if (previous.QuadPart) {
            auto gap = now.QuadPart - previous.QuadPart;
            if (gap * 40 > frequency.QuadPart) ++gaps;
            if (gap > longest) longest = gap;
        }
        previous = now;
        auto elapsed = now.QuadPart - start.QuadPart;
        if (elapsed < 5 * frequency.QuadPart) return hr;

        // A successful submission does not prove the display scanned it
        // out. Report the driver's last displayed ID separately if available.
        DXGI_FRAME_STATISTICS stats{};
        HRESULT result = out.displayStats(stats);
        char display[80] = "display stats unavailable";
        if (result == S_OK)
            snprintf(display, sizeof(display), "display id %u refresh %u", stats.PresentCount, stats.PresentRefreshCount);
        unsigned end = Output::producedCount();
        double seconds = double(elapsed) / frequency.QuadPart;
        const unsigned drawn = Output::directCount();
        // RefreshCount counts display cycles even when some frames miss a
        // flip. Reject inactive windows and disjoint driver samples.
        if (refresh && result == S_OK && longest * 4 < frequency.QuadPart) {
            const double hz = (stats.PresentRefreshCount - refresh) / seconds;
            if (hz >= 50 && hz <= 75) mg_wp81_refresh(unsigned(hz + 0.5));
        }
        refresh = result == S_OK ? stats.PresentRefreshCount : 0;
        char line[384];
        snprintf(line, sizeof(line),
            "phone: %s %s %.2f s, produced %.1f fps, present %.1f fps (%u accepted, %u repeats), "
            "%u replaced, %u busy, %.2f ms/submit, %u gaps >25 ms, longest %.1f ms, %s, %u direct, slot %.2f ms, lock %.2f ms, %u buffers latency %u",
            worker ? "worker" : "UI", out.latency ? "waitable" : "vsync", seconds,
            (end - produced) / seconds, frames.submitted / seconds, frames.submitted, frames.repeated,
            frames.replaced, frames.busy, 1000.0 * ticks / frequency.QuadPart / frames.submitted,
            gaps, 1000.0 * longest / frequency.QuadPart, display, drawn - direct,
            1000.0 * out.slotTicks / frequency.QuadPart / frames.submitted,
            1000.0 * out.lockTicks / frequency.QuadPart / frames.submitted, out.buffers, out.queueLimit);
        direct = drawn;
        out.slotTicks = out.lockTicks = 0;
        logLine(MEGLER_LOG_INFO, line, nullptr);
        produced = end;
        frames = {frames.last};
        start = now;
        ticks = longest = gaps = 0;
        return hr;
    }
};

class FramePresenter {
    Output* output = nullptr;
    HANDLE wake = nullptr, thread = nullptr;
    SRWLOCK gate = SRWLOCK_INIT;
    volatile LONG enabled = 0, stopping = 0, completed = 0, failure = S_OK;
    bool unavailable = false;

    // No dispatcher calls or XAML objects on this thread. A timeout only
    // schedules a busy retry. An idle or parked player sleeps indefinitely.
    static DWORD WINAPI run(void* context) {
        auto& self = *static_cast<FramePresenter*>(context);
        DWORD delay = INFINITE;
        for (;;) {
            if (delay) WaitForSingleObjectEx(self.wake, delay, FALSE);
            if (InterlockedCompareExchange(&self.stopping, 0, 0)) return 0;
            AcquireSRWLockExclusive(&self.gate);
            delay = self.step();
            ReleaseSRWLockExclusive(&self.gate);
        }
    }

    DWORD step() {
        if (!active()) return INFINITE;
        auto& out = *output;
        if (!out.retries && !Output::frameReady()) return INFINITE;
        if (!out.awaitSlot(20)) return 0;
        if (!active()) return INFINITE;
        if (!out.takeFrame(true) && !out.retries) return INFINITE;
        HRESULT hr = stats.present(out, PresentLog::Path::Worker);
        if (FAILED(hr) || !out.nonblocking) {
            if (FAILED(hr)) InterlockedExchange(&failure, hr);
            InterlockedExchange(&enabled, 0);
            return INFINITE;
        }
        if (hr == S_FALSE) return presentDelay(out.retries);
        if (hr == S_OK) InterlockedIncrement(&completed);
        return Output::frameReady() ? 0 : INFINITE;
    }

public:
    PresentLog stats;
    bool assigned = false; // UI only, remains true until park has succeeded.
    bool active() { return InterlockedCompareExchange(&enabled, 0, 0) != 0; }
    unsigned drain() { return InterlockedExchange(&completed, 0); }
    HRESULT error() { return InterlockedExchange(&failure, S_OK); }

    void resume(Output& out) {
        if (assigned || unavailable) return;
        if (!thread) {
            output = &out;
            wake = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
            if (wake) thread = CreateThread(nullptr, 0, run, this, 0, nullptr);
            if (!thread) {
                if (wake) CloseHandle(wake);
                wake = nullptr;
                unavailable = true;
                logLine(MEGLER_LOG_WARN, "phone: using UI for presentation", nullptr);
                return;
            }
            Output::signalFrames(wake);
        }
        assigned = true;
        InterlockedExchange(&enabled, 1);
        SetEvent(wake); // Include anything published while the UI owned the chain.
    }

    // A DXGI call can depend on the window thread processing messages.
    // Defer the handoff to a later UI tick instead of blocking that thread.
    bool park() {
        if (!assigned) return true;
        InterlockedExchange(&enabled, 0);
        if (!TryAcquireSRWLockExclusive(&gate)) return false;
        ReleaseSRWLockExclusive(&gate);
        if (!Output::reclaimBack()) return false;
        assigned = false;
        return true;
    }

    void stop() {
        if (!thread) return;
        Output::signalFrames(nullptr);
        InterlockedExchange(&enabled, 0);
        InterlockedExchange(&stopping, 1);
        SetEvent(wake);
        WaitForSingleObjectEx(thread, INFINITE, FALSE);
        CloseHandle(thread);
        CloseHandle(wake);
        thread = wake = nullptr;
        assigned = false;
        stopping = completed = failure = 0;
    }
    ~FramePresenter() { stop(); }
};
