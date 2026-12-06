#include "InstallerInternal.h"
#include "I18n.h"
#include "LzmaBcj.h"
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <optional>
#include <set>
#include <vector>

namespace installer {
using Microsoft::WRL::ComPtr;
constexpr int kPayloadResId = 201;
std::wstring gVersion = L"1.0.0";
std::wstring gSetupExe;
std::wstring gPayloadDir;
DWORD gSetupUiPid = 0;

bool isElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev{};
    DWORD sz = sizeof(elev);
    bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz) && elev.TokenIsElevated != 0;
    CloseHandle(tok);
    return ok;
}

bool isServiceInstalled() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_QUERY_STATUS);
    bool exists = svc != nullptr;
    if (svc) CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return exists;
}

std::filesystem::path selfPath() {
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return n ? std::filesystem::path(buf, buf + n) : std::filesystem::path();
}

std::wstring defaultInstallDir() {
    // Reuse existing install location if already installed
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        wchar_t buf[MAX_PATH]{};
        DWORD sz = sizeof(buf);
        if (RegGetValueW(root, L"Software\\TailRemote", L"InstallLocation", RRF_RT_REG_SZ, nullptr, buf, &sz) ==
                ERROR_SUCCESS &&
            wcslen(buf) > 0) {
            return buf;
        }
    }
    PWSTR pf = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &pf)) && pf) {
        auto p = (std::filesystem::path(pf) / L"TailRemote").wstring();
        CoTaskMemFree(pf);
        return p;
    }
    return L"C:\\Program Files\\TailRemote";
}

static std::wstring normalizeDirPath(const std::filesystem::path &p) {
    std::error_code ec;
    auto norm = std::filesystem::weakly_canonical(p, ec);
    std::wstring s = (ec ? p.lexically_normal() : norm).wstring();
    while (s.size() > 3 && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
    return s;
}

static bool isRegisteredInstallDir(const std::filesystem::path &candidate) {
    std::wstring candNorm = normalizeDirPath(candidate);
    if (candNorm.empty()) return false;
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        wchar_t buf[MAX_PATH]{};
        DWORD sz = sizeof(buf);
        if (RegGetValueW(root, L"Software\\TailRemote", L"InstallLocation", RRF_RT_REG_SZ, nullptr, buf, &sz) ==
                ERROR_SUCCESS &&
            wcslen(buf) > 0) {
            if (_wcsicmp(candNorm.c_str(), normalizeDirPath(buf).c_str()) == 0)
                return true;
        }
    }
    return false;
}

bool isSafeInstallDir(const std::filesystem::path &dir, std::wstring &errOut) {
    if (dir.empty() || !dir.is_absolute()) {
        errOut = L"Please choose a valid absolute install folder.";
        return false;
    }
    auto norm = dir.lexically_normal();
    if (norm == norm.root_path()) {
        errOut = L"Cannot install directly into a drive root.";
        return false;
    }
    std::error_code ec;
    if (!std::filesystem::exists(norm, ec)) return true;
    if (!std::filesystem::is_directory(norm, ec)) {
        errOut = L"Selected path is not a folder.";
        return false;
    }
    if (std::filesystem::is_empty(norm, ec) && !ec) return true;
    if (isRegisteredInstallDir(norm)) return true;
    errOut = L"Selected folder is not empty. Choose an empty folder or the existing TailRemote folder.";
    return false;
}

static bool runHidden(const std::wstring &exe, const std::wstring &cmdLine, DWORD timeoutMs = 45000, DWORD *exitOut = nullptr) {
    std::wstring cmd = cmdLine;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.empty() ? nullptr : exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    DWORD wait = WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitOut) *exitOut = code;
    return wait == WAIT_OBJECT_0;
}

static void updateSystemPath(const std::wstring &dir, bool add) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment", 0,
                      KEY_READ | KEY_WRITE, &key) != ERROR_SUCCESS)
        return;
    DWORD type = 0, size = 0;
    if (RegQueryValueExW(key, L"Path", nullptr, &type, nullptr, &size) == ERROR_SUCCESS && size > 0) {
        std::wstring cur(size / sizeof(wchar_t), L'\0');
        if (RegQueryValueExW(key, L"Path", nullptr, &type, reinterpret_cast<LPBYTE>(cur.data()), &size) ==
            ERROR_SUCCESS) {
            while (!cur.empty() && cur.back() == L'\0') cur.pop_back();
            std::vector<std::wstring> parts;
            size_t pos = 0;
            bool exists = false;
            while (pos <= cur.size()) {
                size_t semi = cur.find(L';', pos);
                std::wstring item = cur.substr(pos, semi == std::wstring::npos ? std::wstring::npos : semi - pos);
                if (!item.empty()) {
                    if (_wcsicmp(item.c_str(), dir.c_str()) == 0) {
                        exists = true;
                        if (!add) {
                            if (semi == std::wstring::npos) break;
                            pos = semi + 1;
                            continue;
                        }
                    }
                    parts.push_back(item);
                }
                if (semi == std::wstring::npos) break;
                pos = semi + 1;
            }
            if ((add && !exists) || (!add && exists)) {
                if (add) parts.push_back(dir);
                std::wstring joined;
                for (size_t i = 0; i < parts.size(); ++i) {
                    if (i) joined += L';';
                    joined += parts[i];
                }
                RegSetValueExW(key, L"Path", 0, REG_EXPAND_SZ, reinterpret_cast<const BYTE *>(joined.c_str()),
                               DWORD((joined.size() + 1) * sizeof(wchar_t)));
                SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"),
                                    SMTO_ABORTIFHUNG, 1000, nullptr);
            }
        }
    }
    RegCloseKey(key);
}

static void createShortcutAt(const KNOWNFOLDERID &folderId, const std::filesystem::path &targetExe) {
    PWSTR folder = nullptr;
    if (FAILED(SHGetKnownFolderPath(folderId, 0, nullptr, &folder)) || !folder)
        return;
    auto linkPath = std::filesystem::path(folder) / L"TailRemote.lnk";
    CoTaskMemFree(folder);

    ComPtr<IShellLinkW> link;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))))
        return;
    link->SetPath(targetExe.c_str());
    link->SetWorkingDirectory(targetExe.parent_path().c_str());
    link->SetDescription(L"TailRemote Remote Desktop");
    link->SetIconLocation(targetExe.c_str(), 0);
    ComPtr<IPersistFile> pf;
    if (SUCCEEDED(link.As(&pf))) {
        pf->Save(linkPath.c_str(), TRUE);
    }
}

static void removeShortcutAt(const KNOWNFOLDERID &folderId) {
    PWSTR folder = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(folderId, 0, nullptr, &folder)) && folder) {
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path(folder) / L"TailRemote.lnk", ec);
        CoTaskMemFree(folder);
    }
}

static void createStartMenuShortcut(const std::filesystem::path &targetExe) {
    createShortcutAt(FOLDERID_CommonPrograms, targetExe);
}

static void createDesktopShortcut(const std::filesystem::path &targetExe) {
    createShortcutAt(FOLDERID_PublicDesktop, targetExe);
}

static void removeShortcuts() {
    removeShortcutAt(FOLDERID_CommonPrograms);
    removeShortcutAt(FOLDERID_PublicDesktop);
    removeShortcutAt(FOLDERID_Desktop);
}

static void stopRunningInstances() {
    if (HWND h = FindWindowW(L"TailRemote.NativePanel", nullptr)) PostMessageW(h, WM_CLOSE, 0, 0);
    if (HWND h = FindWindowW(L"TailRemoteHost", nullptr)) PostMessageW(h, WM_CLOSE, 0, 0);
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        SC_HANDLE svc = OpenServiceW(scm, L"TailRemote", SERVICE_STOP | SERVICE_QUERY_STATUS);
        if (svc) {
            SERVICE_STATUS st{};
            ControlService(svc, SERVICE_CONTROL_STOP, &st);
            for (int i = 0; i < 30; ++i) {
                Sleep(200);
                SERVICE_STATUS_PROCESS ssp{};
                DWORD needed = 0;
                if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&ssp), sizeof(ssp),
                                         &needed) &&
                    ssp.dwCurrentState == SERVICE_STOPPED)
                    break;
            }
            CloseServiceHandle(svc);
        }
        CloseServiceHandle(scm);
    }
    const DWORD selfPid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe{};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (pe.th32ProcessID == selfPid || (gSetupUiPid && pe.th32ProcessID == gSetupUiPid)) continue;
                if (_wcsicmp(pe.szExeFile, L"TailRemote.Panel.exe") == 0 ||
                    _wcsicmp(pe.szExeFile, L"TailRemote.exe") == 0) {
                    if (HANDLE proc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID)) {
                        TerminateProcess(proc, 1);
                        WaitForSingleObject(proc, 3000);
                        CloseHandle(proc);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
    Sleep(250);
}

static void enableProcessPrivilege(const wchar_t *privName) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    LUID luid{};
    if (LookupPrivilegeValueW(nullptr, privName, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    }
    CloseHandle(tok);
}

static bool hardenInstallDirAcl(const std::filesystem::path &targetDir, std::wstring &errOut) {
    enableProcessPrivilege(SE_TAKE_OWNERSHIP_NAME);
    enableProcessPrivilege(SE_RESTORE_NAME);

    // Owner: BUILTIN\Administrators; Protected DACL (no inheritance, replaces all existing ACEs):
    //   SYSTEM: Full Control (OI)(CI)
    //   Administrators: Full Control (OI)(CI)
    //   Users: Read & Execute only (OI)(CI)
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)", SDDL_REVISION_1, &sd, nullptr)) {
        errOut = L"Could not build security descriptor for install directory (err " +
                 std::to_wstring(GetLastError()) + L").";
        return false;
    }

    PSID ownerSid = nullptr;
    BOOL ownerDefaulted = FALSE;
    PACL dacl = nullptr;
    BOOL daclPresent = FALSE, daclDefaulted = FALSE;
    bool ok = GetSecurityDescriptorOwner(sd, &ownerSid, &ownerDefaulted) && ownerSid != nullptr &&
              GetSecurityDescriptorDacl(sd, &daclPresent, &dacl, &daclDefaulted) && daclPresent && dacl != nullptr;
    DWORD secErr = ok ? ERROR_SUCCESS : GetLastError();
    if (ok) {
        std::wstring pathStr = targetDir.wstring();
        secErr = SetNamedSecurityInfoW(
            pathStr.data(), SE_FILE_OBJECT,
            OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
            ownerSid, nullptr, dacl, nullptr);
        ok = (secErr == ERROR_SUCCESS);
    }
    LocalFree(sd);
    if (!ok) {
        errOut = L"Could not secure install directory permissions (err " + std::to_wstring(secErr) + L").";
        return false;
    }
    return true;
}

static std::vector<std::filesystem::path> readManifestLines(const std::filesystem::path &manifestPath) {
    std::vector<std::filesystem::path> out;
    HANDLE f = CreateFileW(manifestPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER sz{};
    std::string raw;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart <= 4 * 1024 * 1024) {
        raw.resize(static_cast<size_t>(sz.QuadPart));
        size_t done = 0;
        while (done < raw.size()) {
            DWORD got = 0;
            DWORD want = static_cast<DWORD>(std::min<size_t>(raw.size() - done, 1024u * 1024u));
            if (!ReadFile(f, raw.data() + done, want, &got, nullptr) || got == 0) {
                raw.resize(done);
                break;
            }
            done += got;
        }
    }
    CloseHandle(f);
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos) nl = raw.size();
        size_t end = nl;
        while (end > pos && (raw[end - 1] == '\r' || raw[end - 1] == '\n')) --end;
        if (end > pos) out.emplace_back(tv::i18n::toWide(std::string_view(raw.data() + pos, end - pos)));
        pos = (nl < raw.size()) ? (nl + 1) : raw.size();
    }
    return out;
}

static bool hasReparsePoint(const std::filesystem::path &p) {
    DWORD attr = GetFileAttributesW(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static bool parseTarNumStrict(const uint8_t *field, size_t len, uint64_t &out) {
    if (len > 0 && (field[0] & 0x80) != 0) {
        if ((field[0] & 0x40) != 0) return false;
        uint64_t v = field[0] & 0x7Fu;
        for (size_t i = 1; i < len; ++i) {
            if (v > (UINT64_MAX >> 8)) return false;
            v = (v << 8) | field[i];
        }
        out = v;
        return true;
    }
    size_t i = 0;
    while (i < len && (field[i] == ' ' || field[i] == '\0')) ++i;
    uint64_t v = 0;
    for (; i < len; ++i) {
        uint8_t c = field[i];
        if (c == ' ' || c == '\0') break;
        if (c < '0' || c > '7') return false;
        if (v > (UINT64_MAX >> 3)) return false;
        v = (v << 3) | static_cast<uint64_t>(c - '0');
    }
    out = v;
    return true;
}

static bool isReservedDosSegment(std::string_view part) {
    auto dot = part.find('.');
    std::string_view base = (dot == std::string_view::npos) ? part : part.substr(0, dot);
    if (base.size() < 3 || base.size() > 4) return false;
    char up[4]{};
    for (size_t i = 0; i < base.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(base[i]);
        up[i] = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : static_cast<char>(c);
    }
    std::string_view u(up, base.size());
    if (u == "CON" || u == "PRN" || u == "AUX" || u == "NUL") return true;
    if (u.size() == 4 && u[3] >= '1' && u[3] <= '9') {
        auto pfx = u.substr(0, 3);
        if (pfx == "COM" || pfx == "LPT") return true;
    }
    return false;
}

static bool sanitizeTarPathStrict(const std::string &raw, std::filesystem::path &relOut) {
    if (raw.empty() || raw[0] == '/' || raw[0] == '\\' || raw.find('\0') != std::string::npos) return false;
    std::filesystem::path built;
    size_t pos = 0;
    while (pos < raw.size()) {
        while (pos < raw.size() && (raw[pos] == '/' || raw[pos] == '\\')) ++pos;
        if (pos >= raw.size()) break;
        size_t end = pos;
        while (end < raw.size() && raw[end] != '/' && raw[end] != '\\') ++end;
        std::string_view seg(raw.data() + pos, end - pos);
        pos = end;
        if (seg == ".") continue;
        if (seg == ".." || seg.back() == '.' || seg.back() == ' ') return false;
        if (isReservedDosSegment(seg)) return false;
        for (unsigned char c : seg) {
            if (c < 0x20 || c == ':' || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*')
                return false;
        }
        built /= tv::i18n::toWide(std::string(seg));
    }
    if (built.empty() || built.is_absolute()) return false;
    relOut = std::move(built);
    return true;
}

static bool extractTarStrict(const uint8_t *data, size_t size, const std::filesystem::path &stageDir,
                             std::wstring &errOut) {
    size_t off = 0;
    std::string paxPath, gnuName;
    std::optional<uint64_t> paxSize;
    std::error_code ec;
    while (off + 512 <= size) {
        const uint8_t *hdr = data + off;
        bool allZero = true;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) { allZero = false; break; }
        }
        if (allZero) break;

        uint64_t entryLen = 0;
        if (!parseTarNumStrict(hdr + 124, 12, entryLen) || entryLen > UINT64_MAX - 511u) {
            errOut = L"Corrupted tar header size.";
            return false;
        }
        char type = static_cast<char>(hdr[156]);
        size_t dataOff = off + 512;
        uint64_t padded = (entryLen + 511u) & ~uint64_t(511u);
        if (entryLen > size || dataOff > size - static_cast<size_t>(entryLen) || padded > size - dataOff) {
            errOut = L"Truncated tar payload.";
            return false;
        }
        size_t nextOff = dataOff + static_cast<size_t>(padded);

        if (type == 'L') {
            size_t n = static_cast<size_t>(entryLen);
            while (n > 0 && data[dataOff + n - 1] == 0) --n;
            if (n == 0 || n > 4096) { errOut = L"Invalid GNU longname."; return false; }
            gnuName.assign(reinterpret_cast<const char *>(data + dataOff), n);
            off = nextOff;
            continue;
        }
        if (type == 'x') {
            size_t p = 0;
            while (p < static_cast<size_t>(entryLen)) {
                size_t numStart = p;
                size_t rem = static_cast<size_t>(entryLen) - numStart;
                uint64_t recLen = 0;
                while (p < static_cast<size_t>(entryLen) && data[dataOff + p] >= '0' && data[dataOff + p] <= '9') {
                    uint64_t d = static_cast<uint64_t>(data[dataOff + p] - '0');
                    if (recLen > (rem - d) / 10u) { errOut = L"PAX record length overflow."; return false; }
                    recLen = recLen * 10u + d;
                    ++p;
                }
                if (p == numStart || p >= static_cast<size_t>(entryLen) || data[dataOff + p] != ' ' ||
                    recLen < static_cast<uint64_t>(p - numStart) + 2u || recLen > rem ||
                    data[dataOff + numStart + static_cast<size_t>(recLen) - 1] != '\n') {
                    errOut = L"Malformed PAX extended header.";
                    return false;
                }
                ++p;
                size_t kvEnd = numStart + static_cast<size_t>(recLen) - 1;
                size_t eq = p;
                while (eq < kvEnd && data[dataOff + eq] != '=') ++eq;
                if (eq < kvEnd) {
                    std::string_view k(reinterpret_cast<const char *>(data + dataOff + p), eq - p);
                    std::string_view v(reinterpret_cast<const char *>(data + dataOff + eq + 1), kvEnd - (eq + 1));
                    if (k == "path") {
                        if (v.empty() || v.size() > 4096) { errOut = L"Invalid PAX path."; return false; }
                        paxPath.assign(v);
                    } else if (k == "size") {
                        if (v.empty()) { errOut = L"Invalid PAX size."; return false; }
                        uint64_t sz = 0;
                        for (char c : v) {
                            if (c < '0' || c > '9') { errOut = L"Invalid PAX size."; return false; }
                            uint64_t d = static_cast<uint64_t>(c - '0');
                            if (sz > (UINT64_MAX - d) / 10u) { errOut = L"PAX size overflow."; return false; }
                            sz = sz * 10u + d;
                        }
                        paxSize = sz;
                    }
                }
                p = numStart + static_cast<size_t>(recLen);
            }
            off = nextOff;
            continue;
        }
        if (type == 'g') { off = nextOff; continue; }
        if (type != '0' && type != '\0' && type != '5') {
            errOut = L"Unsupported tar entry type.";
            return false;
        }

        if (paxSize.has_value()) {
            entryLen = *paxSize;
            if (entryLen > UINT64_MAX - 511u) { errOut = L"Invalid PAX entry size."; return false; }
            padded = (entryLen + 511u) & ~uint64_t(511u);
            if (entryLen > size || dataOff > size - static_cast<size_t>(entryLen) || padded > size - dataOff) {
                errOut = L"Truncated PAX tar payload.";
                return false;
            }
            nextOff = dataOff + static_cast<size_t>(padded);
        }

        std::string rawPath;
        if (!paxPath.empty()) rawPath = paxPath;
        else if (!gnuName.empty()) rawPath = gnuName;
        else {
            size_t prefLen = 0;
            while (prefLen < 155 && hdr[345 + prefLen] != '\0') ++prefLen;
            size_t nameLen = 0;
            while (nameLen < 100 && hdr[nameLen] != '\0') ++nameLen;
            if (prefLen > 0) {
                rawPath.assign(reinterpret_cast<const char *>(hdr + 345), prefLen);
                rawPath.push_back('/');
                rawPath.append(reinterpret_cast<const char *>(hdr), nameLen);
            } else {
                rawPath.assign(reinterpret_cast<const char *>(hdr), nameLen);
            }
        }
        paxPath.clear();
        gnuName.clear();
        paxSize.reset();

        std::filesystem::path relPath;
        if (!sanitizeTarPathStrict(rawPath, relPath)) {
            errOut = L"Unsafe path in installer payload.";
            return false;
        }
        auto outPath = stageDir / relPath;
        if (type == '5') {
            std::filesystem::create_directories(outPath, ec);
            if (ec) { errOut = L"Could not create staged directory."; return false; }
        } else {
            std::filesystem::create_directories(outPath.parent_path(), ec);
            if (ec) { errOut = L"Could not create staged parent directory."; return false; }
            HANDLE f = CreateFileW(outPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f == INVALID_HANDLE_VALUE) { errOut = L"Could not write staged file."; return false; }
            size_t writtenTotal = 0;
            while (writtenTotal < static_cast<size_t>(entryLen)) {
                DWORD chunk = static_cast<DWORD>(std::min<size_t>(static_cast<size_t>(entryLen) - writtenTotal, 1024u * 1024u));
                DWORD written = 0;
                if (!WriteFile(f, data + dataOff + writtenTotal, chunk, &written, nullptr) || written != chunk) {
                    CloseHandle(f);
                    errOut = L"Failed writing staged payload file.";
                    return false;
                }
                writtenTotal += written;
            }
            CloseHandle(f);
        }
        off = nextOff;
    }
    if (!paxPath.empty() || paxSize.has_value() || !gnuName.empty()) {
        errOut = L"Dangling tar extended header.";
        return false;
    }
    return true;
}

static bool extractProtectedPayloadFromSetupExe(const std::wstring &setupExePath,
                                                std::filesystem::path &stageDirOut,
                                                std::wstring &errOut) {
    HMODULE mod = LoadLibraryExW(setupExePath.c_str(), nullptr, LOAD_LIBRARY_AS_DATAFILE);
    if (!mod) {
        errOut = L"Could not open installer package (err " + std::to_wstring(GetLastError()) + L").";
        return false;
    }
    struct ModuleGuard {
        HMODULE h = nullptr;
        ~ModuleGuard() { if (h) FreeLibrary(h); }
    } modGuard{mod};
    HRSRC res = FindResourceW(mod, MAKEINTRESOURCEW(kPayloadResId), RT_RCDATA);
    HGLOBAL loaded = res ? LoadResource(mod, res) : nullptr;
    DWORD resSize = res ? SizeofResource(mod, res) : 0;
    const void *resData = loaded ? LockResource(loaded) : nullptr;
    if (!resData || resSize == 0) {
        errOut = L"Installer package payload missing.";
        return false;
    }

    TrLzmaHeader hdr{};
    if (!TrLzmaParseHeader(static_cast<const uint8_t *>(resData), resSize, &hdr)) {
        errOut = L"Corrupted installer payload.";
        return false;
    }
    std::vector<uint8_t> tarData(static_cast<size_t>(hdr.uncompressedSize));
    std::vector<uint16_t> probs((hdr.probsBytes + 1u) / sizeof(uint16_t));
    int okDecomp = TrLzmaBcjDecode(static_cast<const uint8_t *>(resData), resSize,
                                   tarData.data(), tarData.size(),
                                   probs.data(), probs.size() * sizeof(uint16_t));
    FreeLibrary(modGuard.h);
    modGuard.h = nullptr;
    if (!okDecomp) {
        errOut = L"Failed to decompress installer payload.";
        return false;
    }
    SIZE_T actualSize = tarData.size();

    wchar_t tmp[MAX_PATH]{};
    GetTempPathW(ARRAYSIZE(tmp), tmp);
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    uint64_t nonce = (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^
                     static_cast<uint64_t>(qpc.QuadPart) ^ static_cast<uint64_t>(GetTickCount64());
    std::filesystem::path stageDir;
    bool created = false;
    for (uint64_t attempt = 0; attempt < 32; ++attempt) {
        stageDir = std::filesystem::path(tmp) /
                   (L"TailRemote-elev-" + std::to_wstring(nonce + attempt * 0x9E3779B97F4A7C15ULL));
        if (CreateDirectoryW(stageDir.c_str(), nullptr)) {
            created = true;
            break;
        }
        if (GetLastError() != ERROR_ALREADY_EXISTS) break;
    }
    if (!created) {
        errOut = L"Could not create protected staging directory.";
        return false;
    }
    std::error_code ec;
    if (!hardenInstallDirAcl(stageDir, errOut) ||
        !extractTarStrict(tarData.data(), actualSize, stageDir, errOut)) {
        std::filesystem::remove_all(stageDir, ec);
        return false;
    }
    stageDirOut = std::move(stageDir);
    return true;
}

bool performInstall(const std::wstring &targetDirStr, bool installService, bool desktopShortcut, std::wstring &errOut) {
    std::filesystem::path targetDir(targetDirStr);
    if (!isSafeInstallDir(targetDir, errOut)) {
        return false;
    }

    std::filesystem::path ownedStageDir;
    std::filesystem::path sourceRoot;
    if (!gSetupExe.empty()) {
        if (!extractProtectedPayloadFromSetupExe(gSetupExe, ownedStageDir, errOut)) {
            return false;
        }
        sourceRoot = ownedStageDir;
    } else {
        sourceRoot = gPayloadDir.empty() ? selfPath().parent_path() : std::filesystem::path(gPayloadDir);
    }
    auto cleanupOwned = [&] {
        if (!ownedStageDir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(ownedStageDir, ec);
        }
    };

    if (hasReparsePoint(sourceRoot)) {
        cleanupOwned();
        errOut = L"Refusing to install from a symlinked staging directory.";
        return false;
    }
    if (std::filesystem::exists(sourceRoot / L"TailRemote" / L"TailRemote.exe"))
        sourceRoot = sourceRoot / L"TailRemote";
    if (hasReparsePoint(sourceRoot) || !std::filesystem::exists(sourceRoot / L"TailRemote.exe")) {
        cleanupOwned();
        errOut = L"Installer payload directory does not contain TailRemote.exe.";
        return false;
    }

    stopRunningInstances();

    std::error_code ec;
    std::filesystem::create_directories(targetDir, ec);
    if (ec || hasReparsePoint(targetDir)) {
        cleanupOwned();
        errOut = L"Could not create install directory.";
        return false;
    }

    // Lock directory owner & ACL (protected DACL, no non-admin write) so LocalSystem service is
    // protected even on custom paths (e.g. D:\) or pre-created empty folders.
    if (!hardenInstallDirAcl(targetDir, errOut)) {
        cleanupOwned();
        return false;
    }

    // Read previous install manifest (if upgrading) so retired files can be cleaned up after copy
    std::vector<std::filesystem::path> previousRelPaths;
    auto manifestPath = targetDir / L"install-manifest.txt";
    if (std::filesystem::is_regular_file(manifestPath, ec)) {
        previousRelPaths = readManifestLines(manifestPath);
    }

    std::vector<std::wstring> installedRelPaths;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(sourceRoot, ec)) {
        if (hasReparsePoint(entry.path())) {
            cleanupOwned();
            errOut = L"Refusing to copy symlink/reparse point from payload.";
            return false;
        }
        auto rel = std::filesystem::relative(entry.path(), sourceRoot, ec);
        auto dst = targetDir / rel;
        if (entry.is_directory()) {
            std::filesystem::create_directories(dst, ec);
            continue;
        }
        std::filesystem::create_directories(dst.parent_path(), ec);
        bool copied = false;
        for (int attempt = 0; attempt < 12; ++attempt) {
            if (CopyFileW(entry.path().c_str(), dst.c_str(), FALSE)) { copied = true; break; }
            Sleep(250);
        }
        if (!copied) {
            cleanupOwned();
            errOut = L"Could not copy " + rel.wstring() + L" (file in use).";
            return false;
        }
        installedRelPaths.push_back(rel.wstring());
    }
    cleanupOwned();

    installedRelPaths.push_back(L"install-manifest.txt");

    // Remove retired files from previous manifest that are no longer in the new package
    if (!previousRelPaths.empty()) {
        auto lowerW = [](std::wstring s) {
            std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return wchar_t(towlower(c)); });
            return s;
        };
        std::set<std::wstring> currentSet;
        for (const auto &rel : installedRelPaths) {
            currentSet.insert(lowerW(std::filesystem::path(rel).lexically_normal().wstring()));
        }
        std::set<std::filesystem::path> candidateDirs;
        for (const auto &oldRel : previousRelPaths) {
            if (oldRel.empty() || oldRel.is_absolute()) continue;
            bool safe = true;
            for (const auto &part : oldRel) {
                if (part == L".." || part == L".") { safe = false; break; }
            }
            if (!safe) continue;
            auto normRel = oldRel.lexically_normal();
            if (currentSet.count(lowerW(normRel.wstring())) != 0) continue;
            auto full = (targetDir / normRel).lexically_normal();
            std::filesystem::remove(full, ec);
            for (auto p = full.parent_path(); p != targetDir && p != p.parent_path(); p = p.parent_path()) {
                candidateDirs.insert(p);
            }
        }
        std::vector<std::filesystem::path> sortedDirs(candidateDirs.begin(), candidateDirs.end());
        std::sort(sortedDirs.begin(), sortedDirs.end(),
                  [](const auto &a, const auto &b) { return a.wstring().size() > b.wstring().size(); });
        for (const auto &d : sortedDirs) {
            std::filesystem::remove(d, ec);
        }
    }

    {
        std::string buf;
        for (const auto &rel : installedRelPaths) {
            buf += tv::i18n::toUtf8(rel);
            buf.push_back('\n');
        }
        HANDLE f = CreateFileW(manifestPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            size_t done = 0;
            while (done < buf.size()) {
                DWORD written = 0;
                DWORD want = static_cast<DWORD>(std::min<size_t>(buf.size() - done, 1024u * 1024u));
                if (!WriteFile(f, buf.data() + done, want, &written, nullptr) || written == 0) break;
                done += written;
            }
            CloseHandle(f);
        }
    }

    auto hostExe = targetDir / L"TailRemote.exe";

    // Add Windows Defender Firewall allow rule for TailRemote.exe
    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    auto netsh = (std::filesystem::path(sysDir) / L"netsh.exe").wstring();
    runHidden(netsh, L"\"" + netsh + L"\" advfirewall firewall delete rule name=\"TailRemote\"", 10000);
    runHidden(netsh,
              L"\"" + netsh + L"\" advfirewall firewall add rule name=\"TailRemote\" dir=in action=allow program=\"" +
                  hostExe.wstring() + L"\" enable=yes profile=any",
              10000);

    // Start Menu shortcut (always) + optional Desktop shortcut & system PATH
    createStartMenuShortcut(hostExe);
    if (desktopShortcut) createDesktopShortcut(hostExe);
    updateSystemPath(targetDir.wstring(), true);

    // Registry metadata + Add/Remove Programs
    auto setRegSz = [](HKEY root, const wchar_t *sub, const wchar_t *name, const std::wstring &val) {
        RegSetKeyValueW(root, sub, name, REG_SZ, val.c_str(), DWORD((val.size() + 1) * sizeof(wchar_t)));
    };
    auto setRegDw = [](HKEY root, const wchar_t *sub, const wchar_t *name, DWORD val) {
        RegSetKeyValueW(root, sub, name, REG_DWORD, &val, sizeof(val));
    };
    constexpr auto kAppKey = L"Software\\TailRemote";
    constexpr auto kUninstKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TailRemote";
    setRegSz(HKEY_LOCAL_MACHINE, kAppKey, L"InstallLocation", targetDir.wstring());
    setRegSz(HKEY_LOCAL_MACHINE, kAppKey, L"Version", gVersion);
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"DisplayName", L"TailRemote");
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"DisplayVersion", gVersion);
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"Publisher", L"TailRemote");
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"DisplayIcon", hostExe.wstring());
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"InstallLocation", targetDir.wstring());
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"UninstallString",
             L"\"" + hostExe.wstring() + L"\" --setup --uninstall");
    setRegSz(HKEY_LOCAL_MACHINE, kUninstKey, L"QuietUninstallString",
             L"\"" + hostExe.wstring() + L"\" --setup --uninstall /VERYSILENT");
    setRegDw(HKEY_LOCAL_MACHINE, kUninstKey, L"NoModify", 1);
    setRegDw(HKEY_LOCAL_MACHINE, kUninstKey, L"NoRepair", 1);

    if (installService) {
        DWORD svcCode = 1;
        if (!runHidden(hostExe.wstring(), L"\"" + hostExe.wstring() + L"\" --install-service", 20000, &svcCode) ||
            svcCode != 0) {
            errOut = L"Could not install or start the Remote Unlock service (code " + std::to_wstring(svcCode) + L").";
            return false;
        }
    } else if (isServiceInstalled()) {
        DWORD svcCode = 1;
        if (!runHidden(hostExe.wstring(), L"\"" + hostExe.wstring() + L"\" --uninstall-service", 15000, &svcCode) ||
            svcCode != 0) {
            errOut = L"Could not remove the existing Remote Unlock service (code " + std::to_wstring(svcCode) + L").";
            return false;
        }
    }
    return true;
}

bool performUninstall(std::wstring &errOut) {
    std::filesystem::path targetDir(defaultInstallDir());
    auto hostExe = targetDir / L"TailRemote.exe";
    if (std::filesystem::exists(hostExe)) {
        runHidden(hostExe.wstring(), L"\"" + hostExe.wstring() + L"\" --uninstall-service", 15000);
    }
    stopRunningInstances();

    wchar_t sysDir[MAX_PATH]{};
    GetSystemDirectoryW(sysDir, ARRAYSIZE(sysDir));
    auto netsh = (std::filesystem::path(sysDir) / L"netsh.exe").wstring();
    runHidden(netsh, L"\"" + netsh + L"\" advfirewall firewall delete rule name=\"TailRemote\"", 10000);

    removeShortcuts();
    updateSystemPath(targetDir.wstring(), false);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"TailRemote");
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\TailRemote");
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\TailRemote");
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, L"Software\\TailRemote");

    // Remove only TailRemote-installed files (manifest-driven, never recursive delete of user files)
    std::error_code ec;
    if (!targetDir.empty() && targetDir.is_absolute() && targetDir.lexically_normal() != targetDir.root_path() &&
        std::filesystem::is_directory(targetDir, ec)) {
        std::vector<std::filesystem::path> relFiles;
        auto manifestPath = targetDir / L"install-manifest.txt";
        if (std::filesystem::is_regular_file(manifestPath, ec)) {
            relFiles = readManifestLines(manifestPath);
        } else {
            // Fallback for legacy installs predating install-manifest.txt
            relFiles = {
                L"TailRemote.exe", L"tailremote.com", L"LICENSE", L"THIRD_PARTY_LICENSES.md",
                L"Uninstall.exe", L"install-manifest.txt",
            };
            auto webDir = targetDir / L"Web";
            if (std::filesystem::is_directory(webDir, ec)) {
                for (const auto &entry : std::filesystem::recursive_directory_iterator(webDir, ec)) {
                    if (entry.is_regular_file(ec)) {
                        relFiles.push_back(std::filesystem::relative(entry.path(), targetDir, ec));
                    }
                }
            }
        }

        std::set<std::filesystem::path> candidateDirs;
        auto isSafeRelative = [](const std::filesystem::path &rel) -> bool {
            if (rel.empty() || rel.is_absolute()) return false;
            for (const auto &part : rel) {
                if (part == L".." || part == L".") return false;
            }
            return true;
        };
        auto selfNorm = selfPath().lexically_normal();
        for (const auto &rel : relFiles) {
            if (!isSafeRelative(rel)) continue;
            auto full = (targetDir / rel).lexically_normal();
            if (_wcsicmp(full.wstring().c_str(), selfNorm.wstring().c_str()) == 0) continue;
            std::filesystem::remove(full, ec);
            for (auto p = full.parent_path(); p != targetDir && p != p.parent_path(); p = p.parent_path()) {
                candidateDirs.insert(p);
            }
        }
        std::filesystem::remove(manifestPath, ec);

        // Remove empty subdirectories bottom-up (deepest first; remove() refuses non-empty dirs)
        std::vector<std::filesystem::path> sortedDirs(candidateDirs.begin(), candidateDirs.end());
        std::sort(sortedDirs.begin(), sortedDirs.end(),
                  [](const auto &a, const auto &b) { return a.wstring().size() > b.wstring().size(); });
        for (const auto &d : sortedDirs) {
            std::filesystem::remove(d, ec);
        }

        // Elevated deferred cleanup: wait for the setup UI (or self) to exit, then delete
        // TailRemote.exe / legacy Uninstall.exe and remove targetDir only if empty.
        auto psSingleQuote = [](const std::wstring &s) {
            std::wstring out = L"'";
            for (wchar_t c : s) {
                if (c == L'\'') out += L"''";
                else out.push_back(c);
            }
            out.push_back(L'\'');
            return out;
        };
        auto legacyUninstall = (targetDir / L"Uninstall.exe").wstring();
        MoveFileExW(hostExe.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
        MoveFileExW(legacyUninstall.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);

        DWORD waitPid = gSetupUiPid ? gSetupUiPid : GetCurrentProcessId();
        auto psExe = (std::filesystem::path(sysDir) / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe").wstring();
        std::wstring script =
            L"Wait-Process -Id " + std::to_wstring(waitPid) + L" -ErrorAction SilentlyContinue; "
            L"Start-Sleep -Milliseconds 300; "
            L"Remove-Item -LiteralPath " + psSingleQuote(hostExe.wstring()) + L"," + psSingleQuote(legacyUninstall) +
            L" -Force -ErrorAction SilentlyContinue; "
            L"try { [System.IO.Directory]::Delete(" + psSingleQuote(targetDir.wstring()) + L", $false) } catch {}";
        std::wstring cleanup = L"\"" + psExe + L"\" -NoProfile -NonInteractive -WindowStyle Hidden -Command \"" + script + L"\"";
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (CreateProcessW(psExe.c_str(), cleanup.data(), nullptr, nullptr, FALSE,
                           DETACHED_PROCESS | CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    (void)errOut;
    return true;
}

} // namespace installer
