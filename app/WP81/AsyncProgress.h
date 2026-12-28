#pragma once
// Keep callback storage alive after a timeout, even if the operation
// delivers its completion while the app is shutting down.
template<class T, class P, class I>
static HRESULT finishProgress(F::IAsyncOperationWithProgress<T,P>* op, ULONGLONG until, I** value) {
    using Handler = F::IAsyncOperationWithProgressCompletedHandler<T,P>;
    HANDLE raw = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!raw) return E_OUTOFMEMORY;
    std::shared_ptr<void> event(raw, CloseHandle);
    auto done = Callback<Handler>([event](F::IAsyncOperationWithProgress<T,P>*, AsyncStatus) -> HRESULT {
        SetEvent(event.get());
        return S_OK;
    });
    if (!done) return E_OUTOFMEMORY;
    CHECK(op->put_Completed(done.Get()));
    auto now = GetTickCount64();
    if (WaitForSingleObjectEx(event.get(), now >= until ? 0 : DWORD(until-now), FALSE) != WAIT_OBJECT_0) {
        ComPtr<IAsyncInfo> info;
        if (SUCCEEDED(op->QueryInterface(IID_PPV_ARGS(&info)))) info->Cancel();
        return E_ABORT;
    }
    return op->GetResults(value);
}
