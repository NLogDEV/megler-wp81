#pragma once
// Included inside namespace phone. The UI opens the brokered file and
// waits for the worker to exit before publishing or deleting its output.
struct ImportCopy {
    ComPtr<S::Streams::IRandomAccessStream> stream;
    wstring staged;
    HRESULT result = E_PENDING;
    const wchar_t* step = L"open source";
    std::atomic<unsigned> mib{0};

    HRESULT transfer(HANDLE out, S::Streams::IInputStream* input, UINT64 size) {
        using namespace S::Streams;
        using Access = ::Windows::Storage::Streams::IBufferByteAccess;
        using Read = F::IAsyncOperationWithProgress<IBuffer*, UINT32>;
        ComPtr<IBufferFactory> factory;
        ComPtr<IBuffer> buffer, block;
        ComPtr<Access> access;
        CHECK(RoGetActivationFactory(HS(L"Windows.Storage.Streams.Buffer"), IID_PPV_ARGS(&factory)));
        CHECK(factory->Create(importChunk, &buffer));

        HRESULT hr = S_OK;
        auto read = [&](const uint8_t*& data, UINT32& length) {
            step = L"read source";
            access.Reset();
            block.Reset();
            ComPtr<Read> op;
            BYTE* bytes = nullptr;
            hr = buffer->put_Length(0);
            if (SUCCEEDED(hr)) hr = input->ReadAsync(buffer.Get(), importChunk, InputStreamOptions_None, &op);
            if (SUCCEEDED(hr)) hr = finishProgress(op.Get(), GetTickCount64()+120000, block.GetAddressOf());
            if (SUCCEEDED(hr) && !block) hr = E_FAIL;
            if (SUCCEEDED(hr)) hr = block->get_Length(&length);
            if (SUCCEEDED(hr) && length) {
                hr = block.As(&access);
                if (SUCCEEDED(hr)) hr = access->Buffer(&bytes);
            }
            data = bytes;
            return SUCCEEDED(hr);
        };
        auto write = [&](const uint8_t* bytes, UINT32 length, UINT32& written) {
            step = L"write file";
            DWORD n = 0;
            if (!WriteFile(out, bytes, length, &n, nullptr)) hr = HRESULT_FROM_WIN32(GetLastError());
            written = n;
            return SUCCEEDED(hr);
        };
        auto progress = [&](uint64_t n) { mib.store(unsigned(n >> 20)); };
        switch (importStream(size, read, write, progress)) {
        case Transfer::Complete: return S_OK;
        case Transfer::WrongSize: return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        default: return FAILED(hr) ? hr : E_FAIL;
        }
    }

    HRESULT copy() {
        UINT64 size = 0;
        ComPtr<S::Streams::IInputStream> input;
        CHECK(stream->get_Size(&size));
        CHECK(stream->GetInputStreamAt(0, &input));
        step = L"create file";
        HANDLE out = CreateFile2(staged.c_str(), GENERIC_WRITE, 0, CREATE_NEW, nullptr);
        if (out == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(GetLastError());
        step = L"allocate buffer";
        HRESULT hr = transfer(out, input.Get(), size);
        if (!CloseHandle(out) && SUCCEEDED(hr)) {
            hr = HRESULT_FROM_WIN32(GetLastError());
            step = L"close file";
        }
        return hr;
    }

    static DWORD WINAPI run(void* context) {
        auto& job = *static_cast<ImportCopy*>(context);
        HRESULT hr = RoInitialize(RO_INIT_MULTITHREADED);
        job.result = SUCCEEDED(hr) ? job.copy() : hr;
        if (SUCCEEDED(hr)) RoUninitialize();
        return 0;
    }
};
