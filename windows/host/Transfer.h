#pragma once
#include <windows.h>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tv {
class Transfer {
public:
    static constexpr size_t kMaxClipboardTextBytes = 2 * 1024 * 1024;
    static constexpr size_t kMaxInlineClipboardBytes = 64 * 1024;

    struct DownloadEntry {
        std::filesystem::path path;
        std::string name;
    };

    struct UploadFile {
        HANDLE handle = INVALID_HANDLE_VALUE;
        std::filesystem::path path;
    };

    // A fixture directory isolates uploads and supplies a known download without clipboard writes.
    explicit Transfer(const std::filesystem::path& fixtureDirectory = {});
    void syncSequence();
    std::string clipboardText() const;
    void setClipboardText(const std::string& text);
    void setClipboardHtml(const std::string& html, const std::string& text = {});
    void setClipboardFiles(const std::vector<std::string>& filenames);
    UploadFile createUploadFile(const std::string& rawFilename, const std::string& destination) const;
    std::optional<DownloadEntry> lookupDownload(const std::string& token) const;
    std::optional<std::string> pollClipboard();

private:
    std::filesystem::path fixtureDirectory_;
    mutable std::mutex mutex_;
    DWORD lastSeq_ = 0;
    std::vector<std::pair<std::string, DownloadEntry>> downloads_;
};
}
