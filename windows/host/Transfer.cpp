#include "Transfer.h"
#include "I18n.h"
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <wtsapi32.h>
#include "Json.h"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <stdexcept>

namespace tv {
namespace {
using Microsoft::WRL::ComPtr;
inline std::wstring utf8ToWide(std::string_view s) { return i18n::toWide(s); }
inline std::string wideToUtf8(std::wstring_view w) { return i18n::toUtf8(w); }

struct ScopedHGlobal {
    HGLOBAL h = nullptr;
    ScopedHGlobal() = default;
    explicit ScopedHGlobal(HGLOBAL handle) : h(handle) {}
    ~ScopedHGlobal() { if (h) GlobalFree(h); }
    ScopedHGlobal(const ScopedHGlobal&) = delete;
    ScopedHGlobal& operator=(const ScopedHGlobal&) = delete;
    ScopedHGlobal(ScopedHGlobal&& o) noexcept : h(o.h) { o.h = nullptr; }
    ScopedHGlobal& operator=(ScopedHGlobal&& o) noexcept {
        if (this != &o) { if (h) GlobalFree(h); h = o.h; o.h = nullptr; }
        return *this;
    }
    explicit operator bool() const { return h != nullptr; }
    HGLOBAL release() { HGLOBAL out = h; h = nullptr; return out; }
};

bool isLocalSystemProcess() {
    static const int cached = []() -> int {
        HANDLE tok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return -1;
        DWORD needed = 0;
        GetTokenInformation(tok, TokenUser, nullptr, 0, &needed);
        int state = -1;
        if (needed > 0) {
            std::vector<BYTE> buf(needed);
            if (GetTokenInformation(tok, TokenUser, buf.data(), needed, &needed)) {
                auto* user = reinterpret_cast<TOKEN_USER*>(buf.data());
                state = IsWellKnownSid(user->User.Sid, WinLocalSystemSid) ? 1 : 0;
            }
        }
        CloseHandle(tok);
        return state;
    }();
    if (cached < 0) throw std::runtime_error("Could not determine process identity.");
    return cached == 1;
}

HANDLE querySessionUserToken() {
    DWORD sessionId = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sessionId))
        sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) return nullptr;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken)) return nullptr;
    return userToken;
}

// Impersonates the active session user while performing file I/O in user-controlled directories
// when the host worker runs as LocalSystem (--service). No-op in ordinary user mode.
struct SessionUserImpersonation {
    bool impersonating = false;
    bool ok = true;
    explicit SessionUserImpersonation(bool requireInService = true) {
        if (!isLocalSystemProcess()) return;
        HANDLE tok = querySessionUserToken();
        if (!tok) {
            ok = false;
            if (requireInService) throw std::runtime_error("Active user session unavailable for clipboard file access.");
            return;
        }
        impersonating = ImpersonateLoggedOnUser(tok) != FALSE;
        CloseHandle(tok);
        if (!impersonating) {
            ok = false;
            if (requireInService) throw std::runtime_error("Failed to impersonate session user.");
        }
    }
    ~SessionUserImpersonation() {
        if (impersonating && !RevertToSelf()) {
            __fastfail(FAST_FAIL_FATAL_APP_EXIT);
        }
    }
    SessionUserImpersonation(const SessionUserImpersonation&) = delete;
    SessionUserImpersonation& operator=(const SessionUserImpersonation&) = delete;
};

std::filesystem::path knownFolder(REFKNOWNFOLDERID id);

std::filesystem::path clipboardTempDir() {
    if (isLocalSystemProcess()) {
        // In service mode, never silently fall back to C:\Windows\TEMP (unreadable by user apps).
        return knownFolder(FOLDERID_LocalAppData) / L"Temp" / L"TailRemoteClipboard";
    }
    try {
        return knownFolder(FOLDERID_LocalAppData) / L"Temp" / L"TailRemoteClipboard";
    } catch (...) {
        std::error_code ec;
        return std::filesystem::temp_directory_path(ec) / L"TailRemoteClipboard";
    }
}

bool isReparsePoint(const std::filesystem::path& p) {
    DWORD attrs = GetFileAttributesW(p.c_str());
    return attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

void cleanupStaleClipboardTempFilesInDir(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || ec || isReparsePoint(dir)) return;
    const auto now = std::filesystem::file_time_type::clock::now();
    constexpr auto kMaxAge = std::chrono::hours(24);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec) break;
        if (isReparsePoint(entry.path()) || !entry.is_regular_file(ec)) continue;
        auto mtime = entry.last_write_time(ec);
        if (!ec && now - mtime > kMaxAge) {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

void cleanupStaleClipboardTempFiles() {
    std::filesystem::path dir;
    try {
        dir = clipboardTempDir();
    } catch (...) {
        return;
    }
    SessionUserImpersonation impersonate(/*requireInService=*/false);
    if (!impersonate.ok) return;
    cleanupStaleClipboardTempFilesInDir(dir);
}

std::string percentDecode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex(in[i + 1]), lo = hex(in[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

std::string randomToken() {
    GUID g{};
    CoCreateGuid(&g);
    wchar_t buf[40]{};
    StringFromGUID2(g, buf, 40);
    std::string out;
    for (auto c : std::wstring_view(buf).substr(1, 36)) out.push_back(static_cast<char>(c));
    return out;
}

struct ClipboardOwner {
    HWND hwnd = nullptr;
    ClipboardOwner() {
        hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    }
    ~ClipboardOwner() {
        if (hwnd) DestroyWindow(hwnd);
    }
    ClipboardOwner(const ClipboardOwner&) = delete;
    ClipboardOwner& operator=(const ClipboardOwner&) = delete;
};

bool openClipboardRetry(HWND owner = nullptr) {
    for (int i = 0; i < 6; ++i) {
        if (OpenClipboard(owner)) return true;
        Sleep(10);
    }
    return false;
}

std::filesystem::path knownFolder(REFKNOWNFOLDERID id) {
    HANDLE userToken = querySessionUserToken();
    if (isLocalSystemProcess() && !userToken)
        throw std::runtime_error("Could not resolve session user folder");

    PWSTR p = nullptr;
    HRESULT hr = SHGetKnownFolderPath(id, 0, userToken, &p);
    if (FAILED(hr) && userToken && !isLocalSystemProcess())
        hr = SHGetKnownFolderPath(id, 0, nullptr, &p);
    if (userToken) CloseHandle(userToken);
    if (FAILED(hr) || !p)
        throw std::runtime_error("Could not resolve destination folder");
    std::filesystem::path result(p);
    CoTaskMemFree(p);
    return result;
}

std::wstring sanitizeFilename(const std::string& raw) {
    auto decoded = utf8ToWide(percentDecode(raw));
    // Extract leaf component after any '/' or '\\'
    auto pos = decoded.find_last_of(L"/\\");
    if (pos != std::wstring::npos) decoded = decoded.substr(pos + 1);
    for (auto& ch : decoded) {
        if (ch < 32 || wcschr(L"<>:\"/\\|?*", ch) != nullptr) ch = L'_';
    }
    while (!decoded.empty() && (decoded.front() == L' ' || decoded.front() == L'\t')) decoded.erase(decoded.begin());
    while (!decoded.empty() && (decoded.back() == L' ' || decoded.back() == L'\t' || decoded.back() == L'.')) decoded.pop_back();
    if (decoded.empty() || decoded == L"." || decoded == L"..") {
        auto secs = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        return L"file-" + std::to_wstring(secs);
    }
    return decoded;
}

Transfer::UploadFile createExclusiveFile(const std::filesystem::path& dir, const std::wstring& filename) {
    auto tryCreate = [](const std::filesystem::path& candidate) -> HANDLE {
        return CreateFileW(
            candidate.c_str(),
            GENERIC_WRITE | DELETE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
    };
    auto candidate = dir / filename;
    HANDLE h = tryCreate(candidate);
    if (h != INVALID_HANDLE_VALUE) return {h, candidate};
    if (GetLastError() != ERROR_FILE_EXISTS)
        throw std::runtime_error("Could not create destination file");

    auto stem = candidate.stem().wstring();
    auto ext = candidate.extension().wstring();
    for (int i = 1; i <= 999; ++i) {
        auto next = dir / (stem + L" (" + std::to_wstring(i) + L")" + ext);
        h = tryCreate(next);
        if (h != INVALID_HANDLE_VALUE) return {h, next};
        if (GetLastError() != ERROR_FILE_EXISTS)
            throw std::runtime_error("Could not create destination file");
    }
    auto fallback = dir / (utf8ToWide(randomToken()) + L"-" + filename);
    h = tryCreate(fallback);
    if (h == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Could not create destination file");
    return {h, fallback};
}
bool htmlContainsMedia(std::string_view html) {
    std::string lower;
    lower.reserve(html.size());
    for (unsigned char c : html) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    if (lower.find("data:image/") != std::string::npos) return true;
    static constexpr std::string_view kTags[] = {
        "<img", "<svg", "<picture", "<canvas", "<video", "<object"
    };
    for (auto tag : kTags) {
        size_t pos = 0;
        while ((pos = lower.find(tag, pos)) != std::string::npos) {
            size_t end = pos + tag.size();
            if (end >= lower.size()) return true;
            unsigned char next = static_cast<unsigned char>(lower[end]);
            if (!std::isalnum(next) && next != '_' && next != '-') return true;
            pos = end;
        }
    }
    return false;
}

std::string formatCfHtml(const std::string& html) {
    constexpr std::string_view kPrefix = "<!--StartFragment-->";
    constexpr std::string_view kSuffix = "<!--EndFragment-->";
    char header[160];
    int headerLen = std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        size_t{0}, size_t{0}, size_t{0}, size_t{0});
    if (headerLen <= 0) return {};
    const size_t startHtml = static_cast<size_t>(headerLen);
    const size_t startFragment = startHtml + kPrefix.size();
    const size_t endFragment = startFragment + html.size();
    const size_t endHtml = endFragment + kSuffix.size();
    std::snprintf(
        header, sizeof(header),
        "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\nStartFragment:%010zu\r\nEndFragment:%010zu\r\n",
        startHtml, endHtml, startFragment, endFragment);
    std::string out;
    out.reserve(endHtml);
    out.append(header, startHtml);
    out.append(kPrefix);
    out.append(html);
    out.append(kSuffix);
    return out;
}
} // namespace

Transfer::Transfer(const std::filesystem::path& fixtureDirectory)
    : fixtureDirectory_(fixtureDirectory), lastSeq_(GetClipboardSequenceNumber()) {
    if (!fixtureDirectory_.empty()) {
        downloads_.emplace_back("known", DownloadEntry{fixtureDirectory_ / L"文件 café.png", "文件 café.png"});
    } else cleanupStaleClipboardTempFiles();
}

void Transfer::syncSequence() {
    std::lock_guard lock(mutex_);
    lastSeq_ = GetClipboardSequenceNumber();
}

std::string Transfer::clipboardText() const {
    std::lock_guard lock(mutex_);
    if (!openClipboardRetry()) return {};
    struct Close { ~Close() { CloseClipboard(); } } closeGuard;
    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) return {};
    HANDLE h = GetClipboardData(CF_UNICODETEXT);
    if (!h) return {};
    const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h));
    if (!wptr) return {};
    std::wstring wide(wptr);
    GlobalUnlock(h);
    auto text = wideToUtf8(wide);
    if (text.size() > kMaxClipboardTextBytes) return {};
    return text;
}

void Transfer::setClipboardText(const std::string& text) {
    if (text.size() > kMaxClipboardTextBytes)
        throw std::runtime_error("Clipboard text exceeds 2 MB limit.");
    auto wide = utf8ToWide(text);
    const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) throw std::bad_alloc();
    if (void* ptr = GlobalLock(mem)) {
        std::memcpy(ptr, wide.c_str(), bytes);
        GlobalUnlock(mem);
    } else {
        GlobalFree(mem);
        throw std::runtime_error("Clipboard memory lock failed.");
    }
    std::lock_guard lock(mutex_);
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        GlobalFree(mem);
        throw std::runtime_error("Windows clipboard is busy.");
    }
    if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, mem)) {
        CloseClipboard();
        GlobalFree(mem);
        throw std::runtime_error("Failed to write clipboard text.");
    }
    CloseClipboard();
    lastSeq_ = GetClipboardSequenceNumber();
}

void Transfer::setClipboardHtml(const std::string& html, const std::string& text) {
    if (html.size() > kMaxClipboardTextBytes || text.size() > kMaxClipboardTextBytes ||
        html.size() + text.size() > kMaxClipboardTextBytes) {
        throw std::runtime_error("Clipboard content exceeds 2 MB limit.");
    }
    if (html.empty()) {
        setClipboardText(text);
        return;
    }
    const UINT htmlFmt = RegisterClipboardFormatW(L"HTML Format");
    if (htmlFmt == 0) throw std::runtime_error("Failed to register HTML clipboard format.");

    const std::string cfHtml = formatCfHtml(html);
    ScopedHGlobal htmlMem(GlobalAlloc(GMEM_MOVEABLE, cfHtml.size() + 1));
    if (!htmlMem) throw std::bad_alloc();
    if (void* ptr = GlobalLock(htmlMem.h)) {
        std::memcpy(ptr, cfHtml.c_str(), cfHtml.size() + 1);
        GlobalUnlock(htmlMem.h);
    } else {
        throw std::runtime_error("Clipboard memory lock failed.");
    }

    ScopedHGlobal textMem;
    if (!text.empty()) {
        auto wide = utf8ToWide(text);
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        textMem = ScopedHGlobal(GlobalAlloc(GMEM_MOVEABLE, bytes));
        if (!textMem) throw std::bad_alloc();
        if (void* ptr = GlobalLock(textMem.h)) {
            std::memcpy(ptr, wide.c_str(), bytes);
            GlobalUnlock(textMem.h);
        } else {
            throw std::runtime_error("Clipboard memory lock failed.");
        }
    }

    std::lock_guard lock(mutex_);
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        throw std::runtime_error("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        throw std::runtime_error("Failed to empty clipboard.");
    }
    if (!SetClipboardData(htmlFmt, htmlMem.h)) {
        lastSeq_ = GetClipboardSequenceNumber();
        CloseClipboard();
        throw std::runtime_error("Failed to write clipboard HTML.");
    }
    htmlMem.release();
    if (textMem) {
        if (SetClipboardData(CF_UNICODETEXT, textMem.h)) {
            textMem.release();
        }
    }
    lastSeq_ = GetClipboardSequenceNumber();
    CloseClipboard();
}

struct DecodedClipboardImage {
    ScopedHGlobal dibv5;
    ScopedHGlobal png;
    UINT pngFormat = 0;
};

constexpr size_t kMaxEncodedClipboardImageBytes = 32u * 1024u * 1024u;
constexpr uint64_t kMaxDecodedClipboardImageBytes = 64u * 1024u * 1024u;

bool isImageExtension(const std::filesystem::path& path) {
    auto ext = path.extension().wstring();
    for (auto& ch : ext) ch = static_cast<wchar_t>(std::towlower(ch));
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" || ext == L".webp" || ext == L".gif" || ext == L".bmp";
}

std::vector<BYTE> readBoundedFileBytes(const std::filesystem::path& path, size_t maxBytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    struct HandleGuard { HANDLE h; ~HandleGuard() { CloseHandle(h); } } guard{h};
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
        return {};
    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart <= 0 || static_cast<uint64_t>(fileSize.QuadPart) > maxBytes)
        return {};
    const size_t size = static_cast<size_t>(fileSize.QuadPart);
    std::vector<BYTE> buf(size);
    size_t offset = 0;
    while (offset < size) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - offset, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, buf.data() + offset, chunk, &got, nullptr) || got == 0) return {};
        offset += got;
    }
    return buf;
}

DecodedClipboardImage prepareClipboardImage(const std::filesystem::path& path) {
    DecodedClipboardImage out;
    static std::mutex imageDecodeMutex;
    std::lock_guard decodeLock(imageDecodeMutex);

    // Single bounded file open/read used for both WIC decode and optional PNG clipboard publication.
    auto encoded = readBoundedFileBytes(path, kMaxEncodedClipboardImageBytes);
    if (encoded.empty()) return out;

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (coHr == S_OK || coHr == S_FALSE);
    struct CoGuard { bool active; ~CoGuard() { if (active) CoUninitialize(); } } coGuard{uninit};
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE) return out;

    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return out;
    ComPtr<IWICStream> wicStream;
    if (FAILED(factory->CreateStream(&wicStream))) return out;
    if (FAILED(wicStream->InitializeFromMemory(encoded.data(), static_cast<DWORD>(encoded.size()))))
        return out;
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(wicStream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder)))
        return out;
    GUID containerFormat{};
    const bool isPngContainer = SUCCEEDED(decoder->GetContainerFormat(&containerFormat)) &&
                                InlineIsEqualGUID(containerFormat, GUID_ContainerFormatPng);

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return out;
    UINT w = 0, h = 0;
    if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384) return out;
    const uint64_t pixelBytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4u;
    if (pixelBytes > kMaxDecodedClipboardImageBytes) return out;

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(factory->CreateFormatConverter(&converter))) return out;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
        return out;

    ComPtr<IWICBitmapFlipRotator> flipper;
    if (FAILED(factory->CreateBitmapFlipRotator(&flipper))) return out;
    if (FAILED(flipper->Initialize(converter.Get(), WICBitmapTransformFlipVertical))) return out;

    const size_t totalBytes = sizeof(BITMAPV5HEADER) + static_cast<size_t>(pixelBytes);
    ScopedHGlobal mem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes));
    if (!mem) return out;
    auto* hdr = static_cast<BITMAPV5HEADER*>(GlobalLock(mem.h));
    if (!hdr) return out;
    hdr->bV5Size = sizeof(BITMAPV5HEADER);
    hdr->bV5Width = static_cast<LONG>(w);
    hdr->bV5Height = static_cast<LONG>(h); // positive = bottom-up DIBV5
    hdr->bV5Planes = 1;
    hdr->bV5BitCount = 32;
    hdr->bV5Compression = BI_BITFIELDS;
    hdr->bV5SizeImage = static_cast<DWORD>(pixelBytes);
    hdr->bV5RedMask   = 0x00FF0000u;
    hdr->bV5GreenMask = 0x0000FF00u;
    hdr->bV5BlueMask  = 0x000000FFu;
    hdr->bV5AlphaMask = 0xFF000000u;
    hdr->bV5CSType    = LCS_sRGB;
    hdr->bV5Intent    = LCS_GM_IMAGES;
    auto* dst = reinterpret_cast<BYTE*>(hdr + 1);
    const HRESULT copyHr = flipper->CopyPixels(nullptr, w * 4u, static_cast<UINT>(pixelBytes), dst);
    GlobalUnlock(mem.h);
    if (FAILED(copyHr)) return out;

    out.dibv5 = std::move(mem);
    if (isPngContainer) {
        out.pngFormat = RegisterClipboardFormatW(L"PNG");
        if (out.pngFormat != 0) {
            ScopedHGlobal pngMem(GlobalAlloc(GMEM_MOVEABLE, encoded.size()));
            if (pngMem) {
                if (void* ptr = GlobalLock(pngMem.h)) {
                    std::memcpy(ptr, encoded.data(), encoded.size());
                    GlobalUnlock(pngMem.h);
                    out.png = std::move(pngMem);
                }
            }
        }
    }
    return out;
}

void Transfer::setClipboardFiles(const std::vector<std::string>& filenames) {
    const auto dir = fixtureDirectory_.empty() ? clipboardTempDir() : fixtureDirectory_;
    std::vector<std::filesystem::path> filePaths;
    std::vector<std::wstring> paths;
    filePaths.reserve(filenames.size());
    paths.reserve(filenames.size());
    size_t totalChars = 1; // trailing double-null terminator
    DecodedClipboardImage decodedImg;
    {
        SessionUserImpersonation impersonate(/*requireInService=*/fixtureDirectory_.empty());
        for (const auto& raw : filenames) {
            auto wide = utf8ToWide(raw);
            if (wide.empty() || wide == L"." || wide == L".." || wide.find_first_of(L"/\\:") != std::wstring::npos)
                continue;
            auto full = dir / wide;
            std::error_code ec;
            if (std::filesystem::is_symlink(full, ec) || !std::filesystem::is_regular_file(full, ec)) continue;
            auto pathStr = full.wstring();
            totalChars += pathStr.size() + 1;
            filePaths.push_back(full);
            paths.push_back(std::move(pathStr));
        }
        if (paths.empty()) throw std::invalid_argument("No valid clipboard files.");

        // For a single image (e.g. pasted screenshot), also prepare verified PNG + CF_DIBV5
        // while impersonating the session user so browsers, chat apps, Paint, Office paste inline.
        if (filePaths.size() == 1 && isImageExtension(filePaths[0])) {
            decodedImg = prepareClipboardImage(filePaths[0]);
        }
    }

    const size_t bytes = sizeof(DROPFILES) + totalChars * sizeof(wchar_t);
    ScopedHGlobal dropMem(GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes));
    if (!dropMem) throw std::bad_alloc();
    if (auto* df = static_cast<DROPFILES*>(GlobalLock(dropMem.h))) {
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        auto* dst = reinterpret_cast<wchar_t*>(reinterpret_cast<char*>(df) + sizeof(DROPFILES));
        for (const auto& p : paths) {
            std::memcpy(dst, p.c_str(), (p.size() + 1) * sizeof(wchar_t));
            dst += p.size() + 1;
        }
        *dst = L'\0';
        GlobalUnlock(dropMem.h);
    } else {
        throw std::runtime_error("Clipboard memory lock failed.");
    }

    std::lock_guard lock(mutex_);
    ClipboardOwner owner;
    if (!owner.hwnd || !openClipboardRetry(owner.hwnd)) {
        throw std::runtime_error("Windows clipboard is busy.");
    }
    if (!EmptyClipboard()) {
        CloseClipboard();
        throw std::runtime_error("Failed to empty clipboard.");
    }
    // Publish preferred image formats first (Windows synthesizes CF_DIB/CF_BITMAP from CF_DIBV5),
    // then CF_HDROP for File Explorer / file-attachment consumers.
    if (decodedImg.png && decodedImg.pngFormat != 0) {
        if (SetClipboardData(decodedImg.pngFormat, decodedImg.png.h)) decodedImg.png.release();
    }
    if (decodedImg.dibv5) {
        if (SetClipboardData(CF_DIBV5, decodedImg.dibv5.h)) decodedImg.dibv5.release();
    }
    if (!SetClipboardData(CF_HDROP, dropMem.h)) {
        lastSeq_ = GetClipboardSequenceNumber();
        CloseClipboard();
        throw std::runtime_error("Failed to write clipboard files.");
    }
    dropMem.release();
    lastSeq_ = GetClipboardSequenceNumber();
    CloseClipboard();
}

Transfer::UploadFile Transfer::createUploadFile(const std::string& rawFilename, const std::string& destination) const {
    std::filesystem::path dir;
    if (!fixtureDirectory_.empty()) {
        dir = fixtureDirectory_;
        return createExclusiveFile(dir, sanitizeFilename(rawFilename));
    }
    if (destination == "desktop") {
        dir = knownFolder(FOLDERID_Desktop);
    } else if (destination == "clipboard") {
        dir = clipboardTempDir();
    } else {
        dir = knownFolder(FOLDERID_Downloads);
    }
    SessionUserImpersonation impersonate(/*requireInService=*/true);
    if (destination == "clipboard") {
        std::filesystem::create_directories(dir);
    }
    auto created = createExclusiveFile(dir, sanitizeFilename(rawFilename));
    if (destination == "clipboard") {
        cleanupStaleClipboardTempFilesInDir(dir);
    }
    return created;
}

std::optional<Transfer::DownloadEntry> Transfer::lookupDownload(const std::string& token) const {
    std::lock_guard lock(mutex_);
    for (const auto& [key, entry] : downloads_) {
        if (key == token) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(entry.path, ec)) return entry;
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::string> Transfer::pollClipboard() {
    std::lock_guard lock(mutex_);
    DWORD seq = GetClipboardSequenceNumber();
    if (seq == lastSeq_) return std::nullopt;

    if (!openClipboardRetry()) return std::nullopt;
    struct Close { ~Close() { CloseClipboard(); } } closeGuard;
    lastSeq_ = seq;

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        if (HANDLE h = GetClipboardData(CF_HDROP)) {
            auto drop = static_cast<HDROP>(h);
            UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            if (count > 0) {
                UINT len = DragQueryFileW(drop, 0, nullptr, 0);
                if (len > 0 && len < 32768) {
                    std::wstring pathBuf(len + 1, L'\0');
                    if (DragQueryFileW(drop, 0, pathBuf.data(), len + 1)) {
                        pathBuf.resize(len);
                        std::filesystem::path p(pathBuf);
                        std::error_code ec;
                        if (std::filesystem::is_regular_file(p, ec)) {
                            uint64_t sz = std::filesystem::file_size(p, ec);
                            if (!ec && sz > 0) {
                                std::string token = randomToken();
                                std::string name = wideToUtf8(p.filename().wstring());
                                if (downloads_.size() >= 8) downloads_.erase(downloads_.begin());
                                downloads_.emplace_back(token, DownloadEntry{p, name});
                                auto doc = MutJsonDoc::object();
                                doc.root().set("type", "clipboard-file")
                                          .set("name", name)
                                          .set("size", sz)
                                          .set("token", token);
                                return doc.dump();
                            }
                        }
                    }
                }
            }
        }
    }

    static const UINT kFmtPng = RegisterClipboardFormatW(L"PNG");
    static const UINT kFmtJfif = RegisterClipboardFormatW(L"JFIF");
    static const UINT kFmtGif = RegisterClipboardFormatW(L"GIF");
    static const UINT kFmtImagePng = RegisterClipboardFormatW(L"image/png");
    static const UINT kFmtImageJpeg = RegisterClipboardFormatW(L"image/jpeg");
    static const UINT kFmtHtml = RegisterClipboardFormatW(L"HTML Format");

    const bool hasImage =
        IsClipboardFormatAvailable(CF_DIB) ||
        IsClipboardFormatAvailable(CF_DIBV5) ||
        IsClipboardFormatAvailable(CF_BITMAP) ||
        IsClipboardFormatAvailable(CF_ENHMETAFILE) ||
        (kFmtPng != 0 && IsClipboardFormatAvailable(kFmtPng)) ||
        (kFmtJfif != 0 && IsClipboardFormatAvailable(kFmtJfif)) ||
        (kFmtGif != 0 && IsClipboardFormatAvailable(kFmtGif)) ||
        (kFmtImagePng != 0 && IsClipboardFormatAvailable(kFmtImagePng)) ||
        (kFmtImageJpeg != 0 && IsClipboardFormatAvailable(kFmtImageJpeg));

    bool htmlHasMedia = false;
    if (!hasImage && kFmtHtml != 0 && IsClipboardFormatAvailable(kFmtHtml)) {
        if (HANDLE h = GetClipboardData(kFmtHtml)) {
            const SIZE_T maxBytes = GlobalSize(h);
            if (maxBytes > 0) {
                if (const auto* ptr = static_cast<const char*>(GlobalLock(h))) {
                    const size_t len = strnlen(ptr, std::min<size_t>(maxBytes, kMaxClipboardTextBytes));
                    htmlHasMedia = (len == kMaxClipboardTextBytes) || htmlContainsMedia(std::string_view(ptr, len));
                    GlobalUnlock(h);
                }
            }
        }
    }

    std::string text;
    bool hasText = false;
    if (!hasImage && !htmlHasMedia && IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
            if (const auto* wptr = static_cast<const wchar_t*>(GlobalLock(h))) {
                std::wstring wide(wptr);
                GlobalUnlock(h);
                text = wideToUtf8(wide);
                hasText = !text.empty();
            }
        }
    }

    if (hasImage || htmlHasMedia || (CountClipboardFormats() > 0 && !hasText)) {
        auto doc = MutJsonDoc::object();
        doc.root().set("type", "clipboard-rich");
        return doc.dump();
    }

    if (hasText && text.size() <= kMaxClipboardTextBytes) {
        auto doc = MutJsonDoc::object();
        if (text.size() <= kMaxInlineClipboardBytes) {
            doc.root().set("type", "clipboard-text").set("text", text);
        } else {
            doc.root().set("type", "clipboard-text").set("fetch", true);
        }
        return doc.dump();
    }

    return std::nullopt;
}
} // namespace tv
