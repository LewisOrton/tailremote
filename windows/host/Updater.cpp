#include "Updater.h"
#include "HttpClient.h"
#include "I18n.h"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wintrust.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include "Json.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

namespace tv::updater {
namespace {

std::filesystem::path selfExecutablePath() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return n ? std::filesystem::path(buf, buf + n) : std::filesystem::path();
}

std::filesystem::path selfExecutableDir() {
    return selfExecutablePath().parent_path();
}

std::string toLowerAscii(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool isValidSha256Hex(const std::string& s) {
    if (s.size() != 64) return false;
    for (unsigned char c : s) {
        if (!std::isxdigit(c)) return false;
    }
    return true;
}

struct SemVer {
    int major = 0, minor = 0, patch = 0;
    std::string prerelease;
    bool valid = false;
};

SemVer parseSemVer(std::string s) {
    SemVer v;
    if (!s.empty() && (s.front() == 'v' || s.front() == 'V')) s.erase(s.begin());
    auto plus = s.find('+');
    if (plus != std::string::npos) s.erase(plus);
    auto dash = s.find('-');
    if (dash != std::string::npos) {
        v.prerelease = s.substr(dash + 1);
        s.erase(dash);
    }
    int a = 0, b = 0, c = 0;
    int count = std::sscanf(s.c_str(), "%d.%d.%d", &a, &b, &c);
    if (count < 2) return v;
    v.major = a;
    v.minor = b;
    v.patch = (count >= 3) ? c : 0;
    v.valid = true;
    return v;
}

bool httpGetToString(const std::wstring& url, std::string& body, std::string& error,
                     int connectTimeoutMs = 10000, int recvTimeoutMs = 15000) {
    return tv::http::getString(url, body, error, L"TailRemote-Updater/1.0",
                               L"Accept: application/json\r\nCache-Control: no-cache\r\n",
                               2 * 1024 * 1024, connectTimeoutMs, recvTimeoutMs);
}

bool httpDownloadToFile(const std::wstring& url, const std::filesystem::path& dest, std::string& error,
                        const std::function<void(uint64_t, uint64_t)>& onProgress = nullptr) {
    return tv::http::downloadFile(url, dest, error, L"TailRemote-Updater/1.0",
                                  512ULL * 1024ULL * 1024ULL, 10000, 15000, onProgress);
}

std::wstring tempUpdateDir() {
    wchar_t tmp[MAX_PATH]{};
    DWORD n = GetTempPathW(ARRAYSIZE(tmp), tmp);
    std::filesystem::path base = n ? std::filesystem::path(tmp) : std::filesystem::temp_directory_path();
    auto dir = base / L"TailRemoteUpdate";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir.wstring();
}

std::wstring regReadString(HKEY root, const wchar_t* subkey, const wchar_t* valueName) {
    DWORD size = 0;
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS || size == 0)
        return {};
    std::wstring out(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, subkey, valueName, RRF_RT_REG_SZ, nullptr, out.data(), &size) != ERROR_SUCCESS)
        return {};
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

bool pathsEquivalent(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) return false;
    std::error_code ec;
    if (std::filesystem::equivalent(a, b, ec) && !ec) return true;
    auto na = a.lexically_normal().wstring();
    auto nb = b.lexically_normal().wstring();
    while (!na.empty() && (na.back() == L'\\' || na.back() == L'/')) na.pop_back();
    while (!nb.empty() && (nb.back() == L'\\' || nb.back() == L'/')) nb.pop_back();
    return _wcsicmp(na.c_str(), nb.c_str()) == 0;
}

std::string archKeyBase() {
    return "windows-x64";
}

bool extractZipWithTar(const std::filesystem::path& zipPath, const std::filesystem::path& destDir, std::string& error) {
    std::error_code ec;
    std::filesystem::remove_all(destDir, ec);
    std::filesystem::create_directories(destDir, ec);

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    auto tarExe = std::filesystem::path(sysDir) / L"tar.exe";
    std::wstring cmd = L"\"" + tarExe.wstring() + L"\" -xf \"" + zipPath.wstring() + L"\" -C \"" + destDir.wstring() + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tarExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        error = "Could not launch tar.exe to extract update";
        return false;
    }
    DWORD wait = WaitForSingleObject(pi.hProcess, 60000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (wait != WAIT_OBJECT_0 || exitCode != 0) {
        error = "Failed to extract update archive";
        return false;
    }
    return true;
}

std::filesystem::path locateExtractedRoot(const std::filesystem::path& stageDir) {
    if (std::filesystem::exists(stageDir / L"TailRemote.exe")) return stageDir;
    if (std::filesystem::exists(stageDir / L"TailRemote" / L"TailRemote.exe")) return stageDir / L"TailRemote";
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(stageDir, ec)) {
        if (entry.is_directory() && std::filesystem::exists(entry.path() / L"TailRemote.exe"))
            return entry.path();
    }
    return {};
}

void waitForPid(DWORD pid, DWORD timeoutMs) {
    if (pid == 0 || pid == GetCurrentProcessId()) return;
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return;
    WaitForSingleObject(h, timeoutMs);
    CloseHandle(h);
}

void waitForTargetDirProcesses(const std::filesystem::path& targetDir, DWORD timeoutMs) {
    const DWORD selfPid = GetCurrentProcessId();
    const DWORD deadline = GetTickCount() + timeoutMs;
    while (GetTickCount() < deadline) {
        bool anyRunning = false;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe)) {
                do {
                    if (pe.th32ProcessID == selfPid) continue;
                    if (_wcsicmp(pe.szExeFile, L"TailRemote.exe") != 0 &&
                        _wcsicmp(pe.szExeFile, L"TailRemote.Panel.exe") != 0)
                        continue;
                    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                    if (!proc) continue;
                    wchar_t pathBuf[MAX_PATH]{};
                    DWORD sz = ARRAYSIZE(pathBuf);
                    if (QueryFullProcessImageNameW(proc, 0, pathBuf, &sz)) {
                        if (pathsEquivalent(std::filesystem::path(pathBuf).parent_path(), targetDir))
                            anyRunning = true;
                    }
                    CloseHandle(proc);
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        if (!anyRunning) return;
        Sleep(200);
    }
}

bool stopTailRemoteServiceIfRunning() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_STOP | SERVICE_QUERY_STATUS);
    bool wasRunning = false;
    if (svc) {
        SERVICE_STATUS_PROCESS ssp{};
        DWORD needed = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) &&
            ssp.dwCurrentState != SERVICE_STOPPED) {
            wasRunning = true;
            SERVICE_STATUS st{};
            ControlService(svc, SERVICE_CONTROL_STOP, &st);
            for (int i = 0; i < 40; ++i) {
                Sleep(250);
                if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp), &needed) &&
                    ssp.dwCurrentState == SERVICE_STOPPED)
                    break;
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return wasRunning;
}

void startTailRemoteService() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_START);
    if (svc) {
        StartServiceW(svc, 0, nullptr);
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
}

bool copyDirectoryWithRetry(const std::filesystem::path& src, const std::filesystem::path& dst) {
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(src, ec)) {
        auto rel = std::filesystem::relative(entry.path(), src, ec);
        if (ec) return false;
        auto target = dst / rel;
        if (entry.is_directory()) {
            std::filesystem::create_directories(target, ec);
            continue;
        }
        std::filesystem::create_directories(target.parent_path(), ec);
        bool copied = false;
        for (int attempt = 0; attempt < 15; ++attempt) {
            if (CopyFileW(entry.path().c_str(), target.c_str(), FALSE)) {
                copied = true;
                break;
            }
            Sleep(300);
        }
        if (!copied) return false;
    }
    return true;
}

bool waitForInstallerProcess(HANDLE proc, std::string& error) {
    if (!proc) {
        error = "Installer process handle unavailable";
        return false;
    }
    DWORD wait = WaitForSingleObject(proc, 180000);
    DWORD exitCode = 1;
    BOOL gotCode = GetExitCodeProcess(proc, &exitCode);
    CloseHandle(proc);
    if (wait == WAIT_TIMEOUT) {
        error = "Update installer timed out";
        return false;
    }
    if (wait != WAIT_OBJECT_0 || !gotCode || exitCode != 0) {
        error = "Update installer failed or was cancelled (exit code " + std::to_string(exitCode) + ")";
        return false;
    }
    return true;
}

} // namespace

std::string currentVersion() {
    auto self = selfExecutablePath();
    if (!self.empty()) {
        DWORD handle = 0;
        DWORD size = GetFileVersionInfoSizeW(self.c_str(), &handle);
        if (size > 0) {
            std::vector<uint8_t> buf(size);
            if (GetFileVersionInfoW(self.c_str(), 0, size, buf.data())) {
                VS_FIXEDFILEINFO* fi = nullptr;
                UINT len = 0;
                if (VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&fi), &len) && fi) {
                    int major = HIWORD(fi->dwFileVersionMS);
                    int minor = LOWORD(fi->dwFileVersionMS);
                    int patch = HIWORD(fi->dwFileVersionLS);
                    return std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
                }
            }
        }
    }
    return "1.0.0";
}

bool isNewerVersion(const std::string& remote, const std::string& current) {
    auto r = parseSemVer(remote);
    auto c = parseSemVer(current);
    if (!r.valid || !c.valid) return false;
    if (r.major != c.major) return r.major > c.major;
    if (r.minor != c.minor) return r.minor > c.minor;
    if (r.patch != c.patch) return r.patch > c.patch;
    // Stable release > prerelease for same numeric version
    if (r.prerelease.empty() != c.prerelease.empty()) return r.prerelease.empty();
    return r.prerelease > c.prerelease;
}

bool isInstalledBuild() {
    auto dir = selfExecutableDir();
    if (dir.empty()) return false;
    if (std::filesystem::exists(dir / L"Uninstall.exe")) return true;
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        auto loc = regReadString(root, L"Software\\TailRemote", L"InstallLocation");
        if (!loc.empty() && pathsEquivalent(loc, dir)) return true;
        auto uninst = regReadString(root, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TailRemote", L"InstallLocation");
        if (!uninst.empty() && pathsEquivalent(uninst, dir)) return true;
    }
    return false;
}

std::string computeFileSha256(const std::wstring& filePath) {
    HANDLE f = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};

    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) {
        CloseHandle(f);
        return {};
    }

    DWORD hashObjSize = 0, cbData = 0, hashLen = 0;
    bool ok = (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(hashObjSize), &cbData, 0) == 0) &&
              (BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(hashLen), &cbData, 0) == 0);
    std::vector<uint8_t> hashObj(hashObjSize);
    std::vector<uint8_t> digest(hashLen);

    if (ok && BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0) {
        char buf[65536];
        for (;;) {
            DWORD got = 0;
            if (!ReadFile(f, buf, sizeof(buf), &got, nullptr)) {
                ok = false;
                break;
            }
            if (got == 0) break;
            if (BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf), got, 0) != 0) {
                ok = false;
                break;
            }
        }
        if (ok) ok = (BCryptFinishHash(hHash, digest.data(), hashLen, 0) == 0);
    } else {
        ok = false;
    }
    CloseHandle(f);

    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    if (!ok || digest.size() != 32) return {};

    static constexpr char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
        out.push_back(hex[b >> 4]);
        out.push_back(hex[b & 0x0f]);
    }
    return out;
}

bool isAuthenticodeSigned(const std::wstring& filePath) {
    auto verifyWithFlags = [&](DWORD provFlags) -> LONG {
        WINTRUST_FILE_INFO fileInfo{};
        fileInfo.cbStruct = sizeof(fileInfo);
        fileInfo.pcwszFilePath = filePath.c_str();

        WINTRUST_DATA wt{};
        wt.cbStruct = sizeof(wt);
        wt.dwUIChoice = WTD_UI_NONE;
        wt.fdwRevocationChecks = WTD_REVOKE_NONE;
        wt.dwUnionChoice = WTD_CHOICE_FILE;
        wt.pFile = &fileInfo;
        wt.dwStateAction = WTD_STATEACTION_VERIFY;
        wt.dwProvFlags = provFlags;

        GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        LONG status = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wt);

        wt.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &wt);
        return status;
    };

    // Omit WTD_SAFER_FLAG: SAFER only handles PE executables and rejects .cat catalog files with TRUST_E_NOSIGNATURE.
    // Try cache-only first for speed; if a fresh Windows install lacks the intermediate/root CA (e.g. SignPath / EV),
    // retry once allowing Windows Automatic Root Update / AIA retrieval.
    LONG status = verifyWithFlags(WTD_CACHE_ONLY_URL_RETRIEVAL);
    if (status == CERT_E_UNTRUSTEDROOT || status == CERT_E_CHAINING) {
        status = verifyWithFlags(0);
    }
    return status == ERROR_SUCCESS;
}

CheckResult checkForUpdates(const std::string& resolvedLang, bool manual,
                            const std::string& skippedVersion,
                            const std::wstring& manifestUrlOverride) {
    CheckResult res;
    res.currentVersion = currentVersion();

    std::string body, err;
    const std::wstring url = manifestUrlOverride.empty() ? std::wstring(kManifestUrl) : manifestUrlOverride;
    if (!httpGetToString(url, body, err)) {
        res.error = err;
        return res;
    }

    auto doc = JsonDoc::parse(body);
    auto j = doc.root();
    if (!j.isObject() || !j["version"].isString()) {
        res.error = "Invalid update manifest";
        return res;
    }

    res.ok = true;
    std::string remoteVer = j.str("version");
    if (!isNewerVersion(remoteVer, res.currentVersion)) {
        return res;
    }
    if (!manual && !skippedVersion.empty() && remoteVer == skippedVersion) {
        return res;
    }

    auto platforms = j["platforms"];
    if (!platforms.isObject()) {
        res.ok = false;
        res.error = "Manifest missing platforms section";
        return res;
    }

    const std::string baseKey = archKeyBase();
    const std::string setupKey = baseKey + "-setup";
    const bool installed = isInstalledBuild();

    JsonVal plat;
    bool chosenSetup = false;
    if (installed && platforms[setupKey].isObject()) {
        plat = platforms[setupKey];
        chosenSetup = true;
    } else if (platforms[baseKey].isObject()) {
        plat = platforms[baseKey];
        chosenSetup = false;
    } else if (platforms[setupKey].isObject()) {
        plat = platforms[setupKey];
        chosenSetup = true;
    } else {
        // No package published for this Windows architecture
        return res;
    }

    std::vector<std::string> urls;
    plat["urls"].forEachArray([&](JsonVal u) {
        if (u.isString()) {
            auto s = u.str();
            if (!s.empty()) urls.push_back(std::move(s));
        }
    });
    std::string sha = plat.str("sha256");
    if (urls.empty() || !isValidSha256Hex(sha)) {
        res.ok = false;
        res.error = "Manifest platform entry is incomplete";
        return res;
    }

    std::string notes;
    if (auto i18nNotes = j["notesI18n"]; i18nNotes.isObject()) {
        if (auto localized = i18nNotes[resolvedLang]; localized.isString())
            notes = localized.str();
    }
    if (notes.empty()) notes = j.str("notes");

    res.updateAvailable = true;
    res.info.version = std::move(remoteVer);
    res.info.notes = std::move(notes);
    res.info.urls = std::move(urls);
    res.info.sha256 = toLowerAscii(std::move(sha));
    res.info.isSetup = chosenSetup;
    return res;
}

ApplyResult downloadAndApplyUpdate(const UpdateInfo& info,
                                   bool relaunchPanel,
                                   unsigned long panelPid,
                                   const std::function<void(ApplyStage)>& onStage,
                                   const std::function<void(double)>& onProgress) {
    ApplyResult res;
    if (info.urls.empty() || !isValidSha256Hex(info.sha256)) {
        res.error = "Invalid update metadata";
        return res;
    }

    const auto updateDir = std::filesystem::path(tempUpdateDir());
    const std::wstring filename = info.isSetup
        ? (L"TailRemote-" + i18n::toWide(info.version) + L"-setup.exe")
        : (L"TailRemote-" + i18n::toWide(info.version) + L"-portable.zip");
    const auto downloadPath = updateDir / filename;

    if (onStage) onStage(ApplyStage::Downloading);
    bool downloaded = false;
    std::string lastErr;
    for (const auto& u : info.urls) {
        std::string err;
        ULONGLONG lastEmit = 0;
        auto progCb = [&](uint64_t got, uint64_t total) {
            if (!onProgress) return;
            const ULONGLONG now = GetTickCount64();
            if (now - lastEmit < 120 && (total == 0 || got < total)) return;
            lastEmit = now;
            double p = total > 0 ? std::clamp(static_cast<double>(got) / static_cast<double>(total), 0.0, 1.0) : 0.0;
            onProgress(p);
        };
        if (httpDownloadToFile(i18n::toWide(u), downloadPath, err, progCb)) {
            if (onProgress) onProgress(1.0);
            downloaded = true;
            break;
        }
        lastErr = err;
    }
    if (!downloaded) {
        res.error = lastErr.empty() ? "All download mirrors failed" : lastErr;
        return res;
    }

    if (onStage) onStage(ApplyStage::Verifying);
    const std::string actualSha = computeFileSha256(downloadPath.wstring());
    if (actualSha.empty() || toLowerAscii(actualSha) != toLowerAscii(info.sha256)) {
        std::error_code ec;
        std::filesystem::remove(downloadPath, ec);
        res.error = "SHA-256 verification failed";
        return res;
    }

    const bool requireSignature = isAuthenticodeSigned(selfExecutablePath().wstring());
    if (info.isSetup) {
        if (requireSignature && !isAuthenticodeSigned(downloadPath.wstring())) {
            std::error_code ec;
            std::filesystem::remove(downloadPath, ec);
            res.error = "Authenticode signature verification failed";
            return res;
        }
        if (onStage) onStage(ApplyStage::Installing);
        const std::wstring setupParams = relaunchPanel ? L"/VERYSILENT --open-panel" : L"/VERYSILENT";
        std::wstring setupCmd = L"\"" + downloadPath.wstring() + L"\" " + setupParams;
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        HANDLE childProc = nullptr;
        if (CreateProcessW(downloadPath.c_str(), setupCmd.data(), nullptr, nullptr, FALSE,
                           DETACHED_PROCESS | CREATE_NO_WINDOW, nullptr, updateDir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            childProc = pi.hProcess;
        } else {
            SHELLEXECUTEINFOW sei{sizeof sei};
            sei.fMask = SEE_MASK_NOCLOSEPROCESS;
            sei.lpVerb = L"open";
            sei.lpFile = downloadPath.c_str();
            sei.lpParameters = setupParams.c_str();
            sei.lpDirectory = updateDir.c_str();
            sei.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&sei)) {
                res.error = GetLastError() == ERROR_CANCELLED ? "Update cancelled." : "Failed to launch installer";
                return res;
            }
            childProc = sei.hProcess;
        }
        if (!waitForInstallerProcess(childProc, res.error)) {
            return res;
        }
        res.ok = true;
        return res;
    }

    // Portable zip update flow
    const auto stageDir = updateDir / (L"stage-" + std::to_wstring(GetCurrentProcessId()));
    std::string extractErr;
    if (!extractZipWithTar(downloadPath, stageDir, extractErr)) {
        std::error_code ec;
        std::filesystem::remove(downloadPath, ec);
        std::filesystem::remove_all(stageDir, ec);
        res.error = extractErr;
        return res;
    }
    const auto sourceRoot = locateExtractedRoot(stageDir);
    if (sourceRoot.empty()) {
        std::error_code ec;
        std::filesystem::remove_all(stageDir, ec);
        res.error = "Extracted archive does not contain TailRemote.exe";
        return res;
    }
    if (requireSignature && !isAuthenticodeSigned((sourceRoot / L"TailRemote.exe").wstring())) {
        std::error_code ec;
        std::filesystem::remove_all(stageDir, ec);
        std::filesystem::remove(downloadPath, ec);
        res.error = "Authenticode signature verification failed";
        return res;
    }

    if (onStage) onStage(ApplyStage::Installing);
    const auto targetDir = selfExecutableDir();
    const auto hostExe = targetDir / L"TailRemote.exe";
    const auto helperExe = updateDir / L"TailRemote-updater.exe";
    if (!CopyFileW(hostExe.c_str(), helperExe.c_str(), FALSE)) {
        res.error = "Could not prepare update helper";
        return res;
    }

    std::wstring cmd = L"\"" + helperExe.wstring() + L"\" --apply-update \"" +
                       sourceRoot.wstring() + L"\" \"" + targetDir.wstring() + L"\" " +
                       (relaunchPanel ? L"1 " : L"0 ") + std::to_wstring(panelPid);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(helperExe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        DETACHED_PROCESS | CREATE_NO_WINDOW, nullptr, updateDir.c_str(), &si, &pi)) {
        res.error = "Could not launch update helper";
        return res;
    }
    CloseHandle(pi.hThread);
    if (!waitForInstallerProcess(pi.hProcess, res.error)) {
        return res;
    }
    res.ok = true;
    return res;
}

int runApplyUpdate(const std::vector<std::wstring>& args) {
    // args: ["--apply-update", sourceDir, targetDir, relaunchPanel, panelPid]
    if (args.size() < 5) return 1;
    std::filesystem::path sourceDir(args[1]);
    std::filesystem::path targetDir(args[2]);
    bool relaunchPanel = (args[3] == L"1");
    DWORD panelPid = 0;
    try { panelPid = std::stoul(args[4]); } catch (...) {}

    // Ask running TailRemoteHost tray window to close gracefully
    if (HWND hostWnd = FindWindowW(L"TailRemoteHost", nullptr)) {
        PostMessageW(hostWnd, WM_CLOSE, 0, 0);
    }
    if (HWND panelWnd = FindWindowW(L"TailRemote.NativePanel", nullptr)) {
        PostMessageW(panelWnd, WM_CLOSE, 0, 0);
    }

    waitForPid(panelPid, 10000);
    waitForTargetDirProcesses(targetDir, 15000);

    bool serviceWasRunning = stopTailRemoteServiceIfRunning();
    bool ok = copyDirectoryWithRetry(sourceDir, targetDir);

    if (serviceWasRunning) {
        startTailRemoteService();
        if (relaunchPanel) {
            auto hostExe = targetDir / L"TailRemote.exe";
            if (std::filesystem::exists(hostExe))
                ShellExecuteW(nullptr, L"open", hostExe.c_str(), L"--panel", targetDir.c_str(), SW_SHOWNORMAL);
        }
    } else {
        auto hostExe = targetDir / L"TailRemote.exe";
        if (std::filesystem::exists(hostExe)) {
            ShellExecuteW(nullptr, L"open", hostExe.c_str(), relaunchPanel ? nullptr : L"--tray",
                          targetDir.c_str(), SW_SHOWNORMAL);
        }
    }

    // Best-effort cleanup of staging directory
    std::error_code ec;
    auto parent = sourceDir.parent_path();
    if (parent.filename().wstring().starts_with(L"stage-"))
        std::filesystem::remove_all(parent, ec);
    else if (sourceDir.filename().wstring().starts_with(L"stage-"))
        std::filesystem::remove_all(sourceDir, ec);

    return ok ? 0 : 1;
}

struct RemoteManager::Impl {
    mutable std::mutex mutex;
    StateCallback onStateChanged;
    RemoteSnapshot state;
    std::optional<UpdateInfo> lastAvailable;
    bool checking = false;
    ULONGLONG lastCheckedAtMs = 0;

    Impl() {
        state.current = currentVersion();
    }

    void notify(const RemoteSnapshot& snap, const StateCallback& cb) const {
        if (cb) cb(snap);
    }
};

RemoteManager::RemoteManager() : impl_(std::make_shared<Impl>()) {}
RemoteManager::~RemoteManager() {
    if (impl_) {
        std::lock_guard lock(impl_->mutex);
        impl_->onStateChanged = nullptr;
    }
}

void RemoteManager::setOnStateChanged(StateCallback cb) {
    std::lock_guard lock(impl_->mutex);
    impl_->onStateChanged = std::move(cb);
}

RemoteSnapshot RemoteManager::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->state;
}

void RemoteManager::checkIfStale(const std::string& resolvedLang, const std::string& skippedVersion,
                                 uint64_t minIntervalMs) {
    {
        std::lock_guard lock(impl_->mutex);
        const ULONGLONG now = GetTickCount64();
        if (impl_->lastCheckedAtMs != 0 && (now - impl_->lastCheckedAtMs) < minIntervalMs) {
            return;
        }
    }
    checkAsync(resolvedLang, skippedVersion);
}

void RemoteManager::checkAsync(const std::string& resolvedLang, const std::string& skippedVersion) {
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->checking ||
            impl_->state.phase == RemotePhase::Downloading ||
            impl_->state.phase == RemotePhase::Verifying ||
            impl_->state.phase == RemotePhase::Installing) {
            return;
        }
        impl_->checking = true;
        impl_->lastCheckedAtMs = GetTickCount64();
    }
    std::weak_ptr<Impl> weak = impl_;
    std::thread([weak, resolvedLang, skippedVersion] {
        auto res = checkForUpdates(resolvedLang, false, skippedVersion);
        auto impl = weak.lock();
        if (!impl) return;
        RemoteSnapshot snap;
        StateCallback cb;
        bool changed = false;
        {
            std::lock_guard lock(impl->mutex);
            impl->checking = false;
            if (impl->state.phase == RemotePhase::Downloading ||
                impl->state.phase == RemotePhase::Verifying ||
                impl->state.phase == RemotePhase::Installing) {
                return;
            }
            if (res.ok && res.updateAvailable) {
                const bool same = impl->state.phase == RemotePhase::Available &&
                                  impl->state.available == res.info.version &&
                                  impl->state.notes == res.info.notes;
                impl->lastAvailable = res.info;
                impl->state.current = res.currentVersion;
                impl->state.available = res.info.version;
                impl->state.notes = res.info.notes;
                impl->state.phase = RemotePhase::Available;
                impl->state.progress = 0.0;
                impl->state.error.clear();
                changed = !same;
            } else if (res.ok && !res.updateAvailable && impl->state.phase != RemotePhase::Idle) {
                impl->lastAvailable.reset();
                impl->state.available.clear();
                impl->state.notes.clear();
                impl->state.phase = RemotePhase::Idle;
                impl->state.progress = 0.0;
                impl->state.error.clear();
                changed = true;
            }
            snap = impl->state;
            cb = impl->onStateChanged;
        }
        if (changed) impl->notify(snap, cb);
    }).detach();
}

CheckResult RemoteManager::checkNow(const std::string& resolvedLang, bool manual,
                                    const std::string& skippedVersion) {
    {
        std::lock_guard lock(impl_->mutex);
        impl_->lastCheckedAtMs = GetTickCount64();
    }
    auto res = checkForUpdates(resolvedLang, manual, skippedVersion);
    RemoteSnapshot snap;
    StateCallback cb;
    bool changed = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->state.phase != RemotePhase::Downloading &&
            impl_->state.phase != RemotePhase::Verifying &&
            impl_->state.phase != RemotePhase::Installing) {
            if (res.ok && res.updateAvailable) {
                const bool same = impl_->state.phase == RemotePhase::Available &&
                                  impl_->state.available == res.info.version &&
                                  impl_->state.notes == res.info.notes;
                impl_->lastAvailable = res.info;
                impl_->state.current = res.currentVersion;
                impl_->state.available = res.info.version;
                impl_->state.notes = res.info.notes;
                impl_->state.phase = RemotePhase::Available;
                impl_->state.progress = 0.0;
                impl_->state.error.clear();
                changed = !same;
            } else if (res.ok && !res.updateAvailable && impl_->state.phase != RemotePhase::Idle) {
                impl_->lastAvailable.reset();
                impl_->state.available.clear();
                impl_->state.notes.clear();
                impl_->state.phase = RemotePhase::Idle;
                impl_->state.progress = 0.0;
                impl_->state.error.clear();
                changed = true;
            }
        }
        snap = impl_->state;
        cb = impl_->onStateChanged;
    }
    if (changed) impl_->notify(snap, cb);
    return res;
}

bool RemoteManager::installAvailable(bool relaunchPanel,
                                     unsigned long panelPid,
                                     const std::string& manualRefreshLang) {
    bool needsManualRefresh = false;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->state.phase == RemotePhase::Downloading ||
            impl_->state.phase == RemotePhase::Verifying ||
            impl_->state.phase == RemotePhase::Installing) {
            return true;
        }
        if (!impl_->lastAvailable && !manualRefreshLang.empty()) {
            needsManualRefresh = true;
        }
    }
    if (needsManualRefresh) {
        auto check = checkForUpdates(manualRefreshLang, true, "");
        if (check.ok && check.updateAvailable) {
            std::lock_guard lock(impl_->mutex);
            if (impl_->state.phase == RemotePhase::Idle || impl_->state.phase == RemotePhase::Error) {
                impl_->lastAvailable = check.info;
                impl_->state.current = check.currentVersion;
                impl_->state.available = check.info.version;
                impl_->state.notes = check.info.notes;
                impl_->state.phase = RemotePhase::Available;
                impl_->state.progress = 0.0;
                impl_->state.error.clear();
            }
        }
    }

    UpdateInfo release;
    RemoteSnapshot snap;
    StateCallback cb;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->state.phase == RemotePhase::Downloading ||
            impl_->state.phase == RemotePhase::Verifying ||
            impl_->state.phase == RemotePhase::Installing) {
            return true;
        }
        if ((impl_->state.phase != RemotePhase::Available && impl_->state.phase != RemotePhase::Error) ||
            !impl_->lastAvailable) {
            return false;
        }
        release = *impl_->lastAvailable;
        impl_->state.available = release.version;
        impl_->state.notes = release.notes;
        impl_->state.phase = RemotePhase::Downloading;
        impl_->state.progress = 0.0;
        impl_->state.error.clear();
        snap = impl_->state;
        cb = impl_->onStateChanged;
    }
    impl_->notify(snap, cb);

    std::weak_ptr<Impl> weak = impl_;
    std::thread([weak, release, relaunchPanel, panelPid] {
        auto emitPhase = [&](RemotePhase phase, double progress, const std::string& err) {
            auto impl = weak.lock();
            if (!impl) return;
            RemoteSnapshot s;
            StateCallback callback;
            {
                std::lock_guard lock(impl->mutex);
                impl->state.phase = phase;
                impl->state.progress = progress;
                impl->state.error = err;
                s = impl->state;
                callback = impl->onStateChanged;
            }
            impl->notify(s, callback);
        };

        auto res = downloadAndApplyUpdate(
            release,
            relaunchPanel,
            panelPid,
            [&](ApplyStage stage) {
                if (stage == ApplyStage::Downloading) {
                    emitPhase(RemotePhase::Downloading, 0.0, {});
                } else if (stage == ApplyStage::Verifying) {
                    emitPhase(RemotePhase::Verifying, 1.0, {});
                } else if (stage == ApplyStage::Installing) {
                    emitPhase(RemotePhase::Installing, 1.0, {});
                    // Allow WebRTC DataChannel to flush installing state before service/host restart.
                    Sleep(150);
                }
            },
            [&](double progress) {
                auto impl = weak.lock();
                if (!impl) return;
                RemoteSnapshot s;
                StateCallback callback;
                {
                    std::lock_guard lock(impl->mutex);
                    if (impl->state.phase != RemotePhase::Downloading) return;
                    impl->state.progress = std::clamp(progress, 0.0, 1.0);
                    s = impl->state;
                    callback = impl->onStateChanged;
                }
                impl->notify(s, callback);
            });

        if (!res.ok) {
            emitPhase(RemotePhase::Error, 0.0, res.error.empty() ? "Update failed." : res.error);
        }
    }).detach();
    return true;
}

} // namespace tv::updater
