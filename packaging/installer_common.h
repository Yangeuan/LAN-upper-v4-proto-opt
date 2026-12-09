#ifndef PDAQ_INSTALLER_COMMON_H
#define PDAQ_INSTALLER_COMMON_H

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef _WIN32_IE
#define _WIN32_IE 0x0700
#endif

#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <cstdint>
#include <string>
#include <vector>

namespace PdaqPkg {

constexpr wchar_t kAppName[]        = L"\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA"; // 便携数据采集分析仪
constexpr wchar_t kPublisher[]      = L"\u4E91\u7D22\u79D1\u6280";                             // 云索科技
constexpr wchar_t kAppVersion[]     = L"1.0";
constexpr wchar_t kMainExeName[]    = L"\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA.exe";
constexpr wchar_t kUninstExeName[]  = L"\u5378\u8F7D\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA.exe";
constexpr wchar_t kUninstRegSubkey[]= L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\PortableDAQ";
constexpr wchar_t kManifestFile[]   = L"install_manifest.txt";

constexpr char kFooterMagic[8] = {'P','D','A','Q','P','K','G','1'};

#pragma pack(push, 1)
struct PayloadFooter {
    char magic[8];
    uint64_t payloadOffset;
    uint32_t fileCount;
    uint32_t flags;
    uint64_t totalUncompressedBytes;
};

struct PayloadEntryHeader {
    uint32_t pathUtf8Len;
    uint32_t uncompressedSize;
    uint32_t compressedSize;
    uint32_t fileCrc32;
};
#pragma pack(pop)

inline std::wstring utf8ToWide(const std::string &s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &out[0], n);
    return out;
}

inline std::string wideToUtf8(const std::wstring &w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &out[0], n, nullptr, nullptr);
    return out;
}

inline std::wstring normalizeDir(std::wstring dir)
{
    for (wchar_t &ch : dir) {
        if (ch == L'/') ch = L'\\';
    }
    while (dir.size() > 3 && dir.back() == L'\\')
        dir.pop_back();
    return dir;
}

inline std::wstring joinPath(const std::wstring &a, const std::wstring &b)
{
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L'\\' + b;
}

inline bool isElevated()
{
    BOOL admin = FALSE;
    SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
    PSID adminGroup = nullptr;
    if (AllocateAndInitializeSid(&ntAuth, 2, SECURITY_BUILTIN_DOMAIN_RID,
                                 DOMAIN_ALIAS_RID_ADMINS, 0, 0, 0, 0, 0, 0, &adminGroup)) {
        CheckTokenMembership(nullptr, adminGroup, &admin);
        FreeSid(adminGroup);
    }
    return admin == TRUE;
}

inline bool isProcessRunningByName(const wchar_t *exeName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, exeName) == 0) {
                found = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

inline bool createDirsRecursive(const std::wstring &dir)
{
    const std::wstring norm = normalizeDir(dir);
    if (norm.empty()) return false;
    DWORD attr = GetFileAttributesW(norm.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
        return true;

    const size_t slash = norm.find_last_of(L'\\');
    if (slash != std::wstring::npos && slash > 2) {
        if (!createDirsRecursive(norm.substr(0, slash)))
            return false;
    }
    if (CreateDirectoryW(norm.c_str(), nullptr))
        return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

inline std::wstring getKnownFolder(int csidl)
{
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, SHGFP_TYPE_CURRENT, buf)))
        return normalizeDir(buf);
    return {};
}

inline std::wstring getSelfExePath()
{
    wchar_t buf[32768] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, 32767);
    return (n > 0) ? std::wstring(buf, n) : std::wstring();
}

inline bool canWriteToDirectory(const std::wstring &dir, bool *outAccessDenied = nullptr)
{
    if (outAccessDenied) *outAccessDenied = false;
    std::wstring probeDir = normalizeDir(dir);
    // Find nearest existing ancestor directory
    while (!probeDir.empty()) {
        DWORD attr = GetFileAttributesW(probeDir.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY))
            break;
        const size_t slash = probeDir.find_last_of(L'\\');
        if (slash == std::wstring::npos || slash <= 2) {
            if (probeDir.size() >= 2 && probeDir[1] == L':') {
                probeDir = probeDir.substr(0, 2) + L"\\";
            }
            break;
        }
        probeDir = probeDir.substr(0, slash);
    }
    if (probeDir.empty()) return false;
    const std::wstring probeFile = joinPath(probeDir, L".pdaq_write_probe_" + std::to_wstring(GetCurrentProcessId()) + L".tmp");
    HANDLE h = CreateFileW(probeFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        return true;
    }
    if (outAccessDenied && GetLastError() == ERROR_ACCESS_DENIED)
        *outAccessDenied = true;
    return false;
}

inline bool isSafeRelativePath(const std::wstring &rel)
{
    if (rel.empty()) return false;
    if (rel[0] == L'\\' || rel[0] == L'/' || (rel.size() >= 2 && rel[1] == L':'))
        return false;
    if (rel.find(L"..") != std::wstring::npos)
        return false;
    return true;
}

inline bool createShortcutLnk(const std::wstring &lnkPath,
                              const std::wstring &targetExe,
                              const std::wstring &workDir,
                              const std::wstring &desc,
                              const std::wstring &iconPath,
                              int iconIndex = 0)
{
    const size_t slash = lnkPath.find_last_of(L'\\');
    if (slash != std::wstring::npos)
        createDirsRecursive(lnkPath.substr(0, slash));

    IShellLinkW *shellLink = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, reinterpret_cast<void **>(&shellLink));
    if (FAILED(hr) || !shellLink) return false;

    shellLink->SetPath(targetExe.c_str());
    shellLink->SetWorkingDirectory(workDir.c_str());
    shellLink->SetDescription(desc.c_str());
    shellLink->SetIconLocation(iconPath.c_str(), iconIndex);

    IPersistFile *persistFile = nullptr;
    hr = shellLink->QueryInterface(IID_IPersistFile, reinterpret_cast<void **>(&persistFile));
    bool ok = false;
    if (SUCCEEDED(hr) && persistFile) {
        ok = SUCCEEDED(persistFile->Save(lnkPath.c_str(), TRUE));
        persistFile->Release();
    }
    shellLink->Release();
    return ok;
}

} // namespace PdaqPkg

#endif // PDAQ_INSTALLER_COMMON_H
