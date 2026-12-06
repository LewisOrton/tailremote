#include "WgcTrayBridge.h"
#include "GraphicsCapture.h"

#include <d3d10.h>
#include <d3d11_1.h>
#include <sddl.h>
#include <algorithm>
#include <iterator>
#include <memory>
#include <thread>
#include <vector>

namespace tv {
namespace {
constexpr DWORD attached = 2; // Client opened both named objects.
constexpr DWORD protocol = 0x31434757; // WGC1
enum class Status : DWORD { Starting, Ready, Unsupported, Recreate };
struct StartRequest {
    DWORD version = protocol;
    LUID adapter{};
    UINT width{}, height{};
    DWORD cursor{};
    wchar_t display[CCHDEVICENAME]{};
};
struct Reply {
    Status status = Status::Unsupported;
    GUID resources{};
};
static_assert(sizeof(StartRequest) == 88 && sizeof(Reply) == 20);

struct Security {
    PSECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(attributes)};
    Security() {
        winrt::check_bool(ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:P(A;;GA;;;SY)(A;;GA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr));
        attributes.lpSecurityDescriptor = descriptor;
    }
    ~Security() { LocalFree(descriptor); }
};

std::wstring pipeName() {
    DWORD session{};
    winrt::check_bool(ProcessIdToSessionId(GetCurrentProcessId(), &session));
    return L"\\\\.\\pipe\\TailRemote.WgcBridge." + std::to_wstring(session);
}

std::wstring resourceName(const GUID& id) {
    wchar_t guid[40]{};
    if (!StringFromGUID2(id, guid, static_cast<int>(std::size(guid)))) throw std::runtime_error("Invalid resource ID");
    return std::wstring(L"Local\\TailRemote.WgcBridge.") + guid;
}

bool isLocalTray(HANDLE pipe) {
    ULONG pid{}, session{};
    DWORD ownSession{};
    if (!GetNamedPipeServerProcessId(pipe, &pid) || !GetNamedPipeServerSessionId(pipe, &session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) || session != ownSession) return false;
    winrt::handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return false;
    wchar_t peer[32768], own[32768];
    DWORD peerSize = static_cast<DWORD>(std::size(peer)), ownSize = static_cast<DWORD>(std::size(own));
    return QueryFullProcessImageNameW(process.get(), 0, peer, &peerSize) &&
        QueryFullProcessImageNameW(GetCurrentProcess(), 0, own, &ownSize) && _wcsicmp(peer, own) == 0;
}

enum class IO { Received, Empty, Closed };
template<typename T> IO receive(HANDLE pipe, T& message) {
    DWORD bytes{};
    OVERLAPPED io{};
    if (ReadFile(pipe, &message, sizeof(message), &bytes, &io) ||
        (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(pipe, &io, &bytes, TRUE)))
        return bytes == sizeof(message) ? IO::Received : IO::Closed;
    return GetLastError() == ERROR_NO_DATA ? IO::Empty : IO::Closed;
}

template<typename T> bool send(HANDLE pipe, const T& message) {
    DWORD bytes{};
    OVERLAPPED io{};
    return (WriteFile(pipe, &message, sizeof(message), &bytes, &io) ||
        (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult(pipe, &io, &bytes, TRUE))) && bytes == sizeof(message);
}

struct Target {
    ComPtr<IDXGIAdapter1> adapter;
    HMONITOR monitor{};
};

Target findTarget(const StartRequest& request) {
    for (auto& display : displays()) {
        if (_wcsicmp(display.name.c_str(), request.display) != 0) continue;
        DXGI_ADAPTER_DESC1 adapter{};
        DXGI_OUTPUT_DESC output{};
        winrt::check_hresult(display.adapter->GetDesc1(&adapter));
        if (adapter.AdapterLuid.HighPart != request.adapter.HighPart || adapter.AdapterLuid.LowPart != request.adapter.LowPart)
            continue;
        winrt::check_hresult(display.output->GetDesc(&output));
        return {display.adapter, output.Monitor};
    }
    throw std::runtime_error("Monitor unavailable on requested adapter");
}

void serveCapture(HANDLE pipe, const StartRequest& request, Security& security, const std::atomic_bool& quitting) {
    auto target = findTarget(request);
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    winrt::check_hresult(D3D11CreateDevice(target.adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
    ComPtr<ID3D10Multithread> protection;
    winrt::check_hresult(context.As(&protection));
    protection->SetMultithreadProtected(TRUE);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = request.width;
    desc.Height = request.height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> texture;
    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, &texture));
    ComPtr<IDXGIResource1> resource;
    ComPtr<IDXGIKeyedMutex> mutex;
    winrt::check_hresult(texture.As(&resource));
    winrt::check_hresult(texture.As(&mutex));

    Reply reply{Status::Ready};
    winrt::check_hresult(CoCreateGuid(&reply.resources));
    auto name = resourceName(reply.resources);
    winrt::handle shared;
    winrt::check_hresult(resource->CreateSharedHandle(&security.attributes,
        DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, name.c_str(), shared.put()));
    winrt::handle event(CreateEventW(&security.attributes, FALSE, FALSE, (name + L".Frame").c_str()));
    winrt::check_bool(bool(event));
    if (GetLastError() == ERROR_ALREADY_EXISTS) return;
    GraphicsCapture capture(target.monitor, device.Get(), nullptr, request.cursor != 0, true);
    if (!send(pipe, reply)) return;

    auto attachDeadline = GetTickCount64() + 1000;
    bool clientReady = false;
    while (!quitting) {
        DWORD cursor{};
        auto control = receive(pipe, cursor);
        if (control == IO::Closed) return;
        if (!clientReady) {
            if (control == IO::Received && cursor == attached) clientReady = true;
            else if (control == IO::Received || GetTickCount64() >= attachDeadline) return;
            else Sleep(1);
            continue;
        }
        if (control == IO::Received) {
            if (cursor > 1) return;
            capture.setCursor(cursor != 0);
        }
        bool resized = false;
        capture.read(8, [&](ID3D11Texture2D* frame, auto size) {
            D3D11_TEXTURE2D_DESC actual{};
            frame->GetDesc(&actual);
            resized = UINT(size.Width) != desc.Width || UINT(size.Height) != desc.Height ||
                actual.Width != desc.Width || actual.Height != desc.Height;
            if (resized) return;
            HRESULT acquired = mutex->AcquireSync(0, 50);
            if (acquired == WAIT_TIMEOUT) return;
            if (acquired != S_OK) throw std::runtime_error("Capture texture mutex abandoned");
            context->CopyResource(texture.Get(), frame);
            context->Flush();
            winrt::check_hresult(mutex->ReleaseSync(1));
            winrt::check_bool(SetEvent(event.get()));
        });
        if (resized) {
            if (send(pipe, Reply{Status::Recreate})) SetEvent(event.get());
            return;
        }
    }
}

void servePipe(HANDLE pipe, Security& security, const std::atomic_bool& quitting) {
    StartRequest request{};
    auto deadline = GetTickCount64() + 1000;
    while (!quitting && GetTickCount64() < deadline) {
        auto status = receive(pipe, request);
        if (status == IO::Closed) return;
        if (status == IO::Empty) { Sleep(2); continue; }
        if (request.version != protocol || !request.width || !request.height ||
            request.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            request.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            request.display[CCHDEVICENAME - 1] != 0 || request.cursor > 1) return;
        if (!send(pipe, Reply{Status::Starting})) return;
        try { serveCapture(pipe, request, security, quitting); }
        catch (...) { send(pipe, Reply{Status::Unsupported}); }
        return;
    }
}
}

void runWgcTrayBridgeServer(const std::atomic_bool& quitting) {
    try {
        Security security;
        auto name = pipeName();
        constexpr DWORD kMaxBridgeClients = 8;
        struct Worker {
            std::atomic_bool done{false};
            std::jthread thread;
        };
        std::vector<std::unique_ptr<Worker>> workers;
        auto reapWorkers = [&]() {
            workers.erase(
                std::remove_if(workers.begin(), workers.end(),
                    [](const std::unique_ptr<Worker>& w) { return w->done.load(std::memory_order_acquire); }),
                workers.end());
        };
        auto createInstance = [&](bool first) {
            DWORD openMode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED |
                (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
            return winrt::file_handle(CreateNamedPipeW(name.c_str(), openMode,
                PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_REJECT_REMOTE_CLIENTS,
                kMaxBridgeClients, 4096, 4096, 0, &security.attributes));
        };

        winrt::file_handle pipe = createInstance(true);
        if (!pipe) return;
        while (!quitting) {
            reapWorkers();
            if (!pipe) {
                if (workers.size() >= kMaxBridgeClients) {
                    Sleep(50);
                    continue;
                }
                pipe = createInstance(false);
                if (!pipe) {
                    Sleep(50);
                    continue;
                }
            }
            OVERLAPPED accept{};
            DWORD bytes{};
            if (!ConnectNamedPipe(pipe.get(), &accept)) {
                auto error = GetLastError();
                if (error == ERROR_IO_PENDING) {
                    while (!quitting && WaitForSingleObject(pipe.get(), 100) == WAIT_TIMEOUT) {
                        reapWorkers();
                    }
                    if (quitting) CancelIoEx(pipe.get(), &accept);
                    if (!GetOverlappedResult(pipe.get(), &accept, &bytes, TRUE)) {
                        DisconnectNamedPipe(pipe.get());
                        continue;
                    }
                } else if (error != ERROR_PIPE_CONNECTED) {
                    if (error != ERROR_NO_DATA) break;
                    DisconnectNamedPipe(pipe.get());
                    continue;
                }
            }
            auto clientPipe = std::move(pipe);
            workers.push_back(std::make_unique<Worker>());
            Worker* raw = workers.back().get();
            raw->thread = std::jthread([p = std::move(clientPipe), &security, &quitting, raw]() mutable {
                try {
                    winrt::init_apartment();
                    struct Uninit { ~Uninit() { winrt::uninit_apartment(); } } uninit;
                    DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
                    if (SetNamedPipeHandleState(p.get(), &mode, nullptr, nullptr)) {
                        servePipe(p.get(), security, quitting);
                        // DisconnectNamedPipe discards unread replies. Give the client time to read and close.
                        auto end = GetTickCount64() + 1000;
                        while (!quitting && GetTickCount64() < end &&
                            PeekNamedPipe(p.get(), nullptr, 0, nullptr, nullptr, nullptr)) Sleep(2);
                    }
                    DisconnectNamedPipe(p.get());
                } catch (...) {}
                raw->done.store(true, std::memory_order_release);
            });
        }
    } catch (...) { OutputDebugStringW(L"TailRemote WGC tray bridge unavailable\n"); }
}

struct WgcBridgeClient::State {
    winrt::file_handle pipe;
    winrt::handle event;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<IDXGIKeyedMutex> mutex;
    bool cursor{};
};
WgcBridgeClient::WgcBridgeClient(std::unique_ptr<State> state) : state_(std::move(state)) {}
WgcBridgeClient::~WgcBridgeClient() = default;

std::unique_ptr<WgcBridgeClient> WgcBridgeClient::connect(ID3D11Device* device, LUID adapter,
    const std::wstring& displayName, UINT width, UINT height, bool showCursor) {
    try {
        auto state = std::make_unique<State>();
        state->pipe.attach(CreateFileW(pipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
        if (!state->pipe || !isLocalTray(state->pipe.get())) return {};
        DWORD mode = PIPE_READMODE_MESSAGE | PIPE_NOWAIT;
        if (!SetNamedPipeHandleState(state->pipe.get(), &mode, nullptr, nullptr)) return {};
        StartRequest start{};
        start.adapter = adapter;
        start.width = width;
        start.height = height;
        start.cursor = showCursor;
        if (displayName.size() >= std::size(start.display)) return {};
        std::copy(displayName.begin(), displayName.end(), start.display);
        if (!send(state->pipe.get(), start)) return {};
        Reply reply{};
        auto deadline = GetTickCount64() + 150;
        bool starting = false;
        for (;;) {
            auto status = receive(state->pipe.get(), reply);
            if (status == IO::Received) {
                if (reply.status != Status::Starting || starting) break;
                starting = true;
                // The peer is available. A cold D3D device and WGC session may need longer.
                deadline = GetTickCount64() + 2000;
            }
            if (status == IO::Closed || GetTickCount64() >= deadline) return {};
            Sleep(1);
        }
        if (reply.status != Status::Ready) return {};
        auto name = resourceName(reply.resources);
        ComPtr<ID3D11Device1> device1;
        winrt::check_hresult(device->QueryInterface(IID_PPV_ARGS(&device1)));
        winrt::check_hresult(device1->OpenSharedResourceByName(name.c_str(),
            DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, IID_PPV_ARGS(&state->texture)));
        D3D11_TEXTURE2D_DESC desc{};
        state->texture->GetDesc(&desc);
        if (desc.Width != width || desc.Height != height || desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return {};
        winrt::check_hresult(state->texture.As(&state->mutex));
        state->event.attach(OpenEventW(SYNCHRONIZE, FALSE, (name + L".Frame").c_str()));
        if (!state->event || !send(state->pipe.get(), attached)) return {};
        state->cursor = showCursor;
        return std::unique_ptr<WgcBridgeClient>(new WgcBridgeClient(std::move(state)));
    } catch (...) { return {}; }
}

BridgeResult WgcBridgeClient::read(unsigned timeout, bool showCursor,
    const std::function<void(ID3D11Texture2D*)>& convert) {
    auto& state = *state_;
    bool update = state.cursor != showCursor;
    auto deadline = GetTickCount64() + timeout;
    for (;;) {
        Reply reply{};
        auto status = receive(state.pipe.get(), reply);
        if (status == IO::Closed) return BridgeResult::Disconnected;
        if (status == IO::Received) return reply.status == Status::Recreate ? BridgeResult::Recreate : BridgeResult::Disconnected;
        if (update) {
            if (!send(state.pipe.get(), DWORD(showCursor))) return BridgeResult::Disconnected;
            state.cursor = showCursor;
            update = false;
        }
        auto now = GetTickCount64();
        DWORD wait = DWORD(std::min<ULONGLONG>(now < deadline ? deadline - now : 0, 10));
        auto signaled = WaitForSingleObject(state.event.get(), wait);
        if (signaled == WAIT_OBJECT_0) {
            auto acquired = state.mutex->AcquireSync(1, 0);
            if (acquired == S_OK) {
                try { convert(state.texture.Get()); }
                catch (...) { state.mutex->ReleaseSync(0); throw; }
                return state.mutex->ReleaseSync(0) == S_OK ? BridgeResult::Frame : BridgeResult::Disconnected;
            }
            if (acquired != WAIT_TIMEOUT) return BridgeResult::Disconnected;
        } else if (signaled != WAIT_TIMEOUT) return BridgeResult::Disconnected;
        if (GetTickCount64() >= deadline) return BridgeResult::Timeout;
    }
}
}
