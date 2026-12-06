#pragma once
#include <windows.h>
#include <filesystem>
#include <string>

namespace installer {
extern std::wstring gVersion;
extern std::wstring gSetupExe;
extern std::wstring gPayloadDir;
extern DWORD gSetupUiPid;
bool isElevated();
bool isServiceInstalled();
bool isSafeInstallDir(const std::filesystem::path &dir, std::wstring &errOut);
std::filesystem::path selfPath();
std::wstring defaultInstallDir();
bool performInstall(const std::wstring &targetDirStr, bool installService, bool desktopShortcut, std::wstring &errOut);
bool performUninstall(std::wstring &errOut);
int runInstaller(HINSTANCE instance, int show);
} // namespace installer
