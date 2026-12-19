#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace installer {
extern std::wstring gVersion;
extern std::wstring gSetupExe;
extern std::wstring gPayloadDir;
extern DWORD gSetupUiPid;

struct DeferredUninstallCleanup {
    std::wstring commandLine;
    std::vector<wchar_t> environmentBlock;
};

inline std::vector<wchar_t> buildChildEnvironmentBlock(
    const wchar_t *parentEnvStrings,
    const std::vector<std::pair<std::wstring, std::wstring>> &overrides) {
    std::vector<std::wstring> entries;
    if (parentEnvStrings) {
        for (const wchar_t *p = parentEnvStrings; *p != L'\0'; p += wcslen(p) + 1) {
            std::wstring entry(p);
            bool overridden = false;
            if (!entry.empty() && entry[0] != L'=') {
                size_t eq = entry.find(L'=');
                if (eq != std::wstring::npos) {
                    std::wstring key = entry.substr(0, eq);
                    for (const auto &ov : overrides) {
                        if (_wcsicmp(key.c_str(), ov.first.c_str()) == 0) {
                            overridden = true;
                            break;
                        }
                    }
                }
            }
            if (!overridden) entries.push_back(std::move(entry));
        }
    }
    for (const auto &ov : overrides) {
        if (ov.first.empty()) continue;
        if (ov.first.find(L'=') != std::wstring::npos || ov.first.find(L'\0') != std::wstring::npos) continue;
        if (ov.second.find(L'\0') != std::wstring::npos) continue;
        entries.push_back(ov.first + L"=" + ov.second);
    }
    std::sort(entries.begin(), entries.end(), [](const std::wstring &a, const std::wstring &b) {
        size_t aEq = (!a.empty() && a[0] == L'=') ? a.size() : a.find(L'=');
        size_t bEq = (!b.empty() && b[0] == L'=') ? b.size() : b.find(L'=');
        int aLen = static_cast<int>(aEq == std::wstring::npos ? a.size() : aEq);
        int bLen = static_cast<int>(bEq == std::wstring::npos ? b.size() : bEq);
        int cmp = CompareStringOrdinal(a.c_str(), aLen, b.c_str(), bLen, TRUE);
        if (cmp != CSTR_EQUAL) return cmp == CSTR_LESS_THAN;
        return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    std::vector<wchar_t> block;
    for (const auto &e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    if (block.empty()) block.push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

inline DeferredUninstallCleanup buildDeferredUninstallCleanup(
    const std::wstring &psExe,
    DWORD waitPid,
    const std::wstring &hostExe,
    const std::wstring &legacyUninstall,
    const std::wstring &targetDir,
    const wchar_t *parentEnvStrings,
    DWORD delayMs = 300) {
    std::wstring script;
    if (waitPid != 0) {
        script += L"Wait-Process -Id " + std::to_wstring(waitPid) + L" -ErrorAction SilentlyContinue; ";
    }
    if (delayMs > 0) {
        script += L"Start-Sleep -Milliseconds " + std::to_wstring(delayMs) + L"; ";
    }
    script +=
        L"if ($env:TR_UNINSTALL_HOST) { Remove-Item -LiteralPath $env:TR_UNINSTALL_HOST -Force -ErrorAction SilentlyContinue }; "
        L"if ($env:TR_UNINSTALL_LEGACY) { Remove-Item -LiteralPath $env:TR_UNINSTALL_LEGACY -Force -ErrorAction SilentlyContinue }; "
        L"if ($env:TR_UNINSTALL_DIR) { try { [System.IO.Directory]::Delete($env:TR_UNINSTALL_DIR, $false) } catch {} }";
    DeferredUninstallCleanup out;
    out.commandLine = L"\"" + psExe + L"\" -NoProfile -NonInteractive -WindowStyle Hidden -Command \"" + script + L"\"";
    out.environmentBlock = buildChildEnvironmentBlock(
        parentEnvStrings,
        {
            {L"TR_UNINSTALL_HOST", hostExe},
            {L"TR_UNINSTALL_LEGACY", legacyUninstall},
            {L"TR_UNINSTALL_DIR", targetDir},
        });
    return out;
}

struct InstallerLaunchArgs {
    bool uninstall = false;
    bool silent = false;
    bool openPanelAfterSilent = false;
    std::optional<bool> silentRemoteUnlock;
    bool runInstallWorker = false;
    bool runUninstallWorker = false;
    std::wstring workerDir;
    bool workerSvc = true;
    bool workerDesk = false;
};

bool isElevated();
bool isServiceInstalled();
bool isSafeInstallDir(const std::wstring &dir, std::wstring &errOut);
std::wstring selfPath();
std::wstring defaultInstallDir();
bool hardenInstallDirAcl(const std::wstring &targetDir, std::wstring &errOut, DWORD *winErrOut = nullptr);
bool extractProtectedPayloadFromSetupExe(const std::wstring &setupExePath, std::wstring &stageDirOut,
                                         std::wstring &errOut, DWORD *winErrOut = nullptr);
bool performInstall(const std::wstring &targetDirStr, bool installService, bool desktopShortcut,
                    std::wstring &errOut, uint32_t *codeOut = nullptr);
bool performUninstall(std::wstring &errOut, uint32_t *codeOut = nullptr);
InstallerLaunchArgs parseInstallerCommandLine(const std::wstring &defaultDir, std::string &langOut);
std::optional<int> runInstallerWorkerOrSilent(const InstallerLaunchArgs &args, const std::wstring &installDir);
bool runElevatedSetupWorker(HWND owner, bool uninstall, const std::wstring &dir, bool svc, bool desk,
                            std::wstring &errOut);
int runInstaller(HINSTANCE instance, int show);
} // namespace installer
