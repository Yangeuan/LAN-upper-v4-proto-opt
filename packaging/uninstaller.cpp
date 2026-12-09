#include "installer_common.h"

#include <shellapi.h>
#include <algorithm>
#include <set>
#include <string>
#include <vector>

using namespace PdaqPkg;

namespace {

bool readWholeUtf8File(const std::wstring &path, std::string &out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (16LL << 20)) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    DWORD got = 0;
    const BOOL ok = ReadFile(h, &out[0], static_cast<DWORD>(out.size()), &got, nullptr);
    CloseHandle(h);
    return ok && got == out.size();
}

void removeDirectoryIfEmptyRecursive(const std::wstring &dir)
{
    RemoveDirectoryW(dir.c_str());
}

void deleteStartMenuFolder(const std::wstring &dir)
{
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    const std::wstring pattern = joinPath(dir, L"*");
    HANDLE hf = FindFirstFileW(pattern.c_str(), &fd);
    if (hf != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
            const std::wstring full = joinPath(dir, fd.cFileName);
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                DeleteFileW(full.c_str());
        } while (FindNextFileW(hf, &fd));
        FindClose(hf);
    }
    RemoveDirectoryW(dir.c_str());
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    bool silent = false;
    int argc = 0;
    if (LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 1; i < argc; ++i) {
            if (_wcsicmp(argv[i], L"/S") == 0 || _wcsicmp(argv[i], L"-S") == 0)
                silent = true;
        }
        LocalFree(argv);
    }

    const std::wstring selfExe = getSelfExePath();
    const size_t slash = selfExe.find_last_of(L'\\');
    if (slash == std::wstring::npos) return 1;
    const std::wstring installDir = selfExe.substr(0, slash);
    const std::wstring manifestPath = joinPath(installDir, kManifestFile);

    std::string rawManifest;
    bool machineScope = false;
    std::wstring desktopLnk;
    std::wstring startMenuDir;
    std::vector<std::wstring> relFiles;

    if (readWholeUtf8File(manifestPath, rawManifest)) {
        size_t pos = 0;
        while (pos < rawManifest.size()) {
            size_t end = rawManifest.find('\n', pos);
            if (end == std::string::npos) end = rawManifest.size();
            std::string line = rawManifest.substr(pos, end - pos);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            pos = end + 1;

            if (line.compare(0, 6, "scope=") == 0) {
                machineScope = (line.substr(6) == "machine");
            } else if (line.compare(0, 8, "desktop=") == 0) {
                desktopLnk = utf8ToWide(line.substr(8));
            } else if (line.compare(0, 10, "startmenu=") == 0) {
                startMenuDir = utf8ToWide(line.substr(10));
            } else if (line.compare(0, 5, "file=") == 0) {
                std::wstring rf = utf8ToWide(line.substr(5));
                if (isSafeRelativePath(rf)) relFiles.push_back(rf);
            }
        }
    }

    // Elevate if installed machine-wide or directory isn't writable
    bool accessDenied = false;
    const bool needElevation = (machineScope && !isElevated()) ||
                               (!canWriteToDirectory(installDir, &accessDenied) && accessDenied && !isElevated());
    if (needElevation) {
        HINSTANCE hi = ShellExecuteW(nullptr, L"runas", selfExe.c_str(), silent ? L"/S" : nullptr, nullptr, SW_SHOWNORMAL);
        return (reinterpret_cast<intptr_t>(hi) > 32) ? 0 : 1;
    }

    if (!silent) {
        const int r = MessageBoxW(
            nullptr,
            L"\u786E\u5B9A\u8981\u5378\u8F7D\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D\u5417\uFF1F",
            kAppName, MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2);
        if (r != IDYES) return 0;
    }

    while (isProcessRunningByName(kMainExeName)) {
        if (silent) return 2;
        const int r = MessageBoxW(
            nullptr,
            L"\u68C0\u6D4B\u5230\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D\u6B63\u5728\u8FD0\u884C\uFF0C\u8BF7\u5148\u5173\u95ED\u540E\u70B9\u51FB\u201C\u91CD\u8BD5\u201D\u3002",
            kAppName, MB_ICONWARNING | MB_RETRYCANCEL);
        if (r != IDRETRY) return 2;
    }

    // Remove shortcuts
    if (!desktopLnk.empty()) DeleteFileW(desktopLnk.c_str());
    deleteStartMenuFolder(startMenuDir);

    // Remove Uninstall registry entries
    RegDeleteKeyW(HKEY_CURRENT_USER, kUninstRegSubkey);
    if (isElevated()) RegDeleteKeyW(HKEY_LOCAL_MACHINE, kUninstRegSubkey);

    // Delete all installed files (except self exe) and collect subdirectories
    std::set<std::wstring> subDirs;
    for (const std::wstring &rf : relFiles) {
        const std::wstring full = joinPath(installDir, rf);
        if (_wcsicmp(full.c_str(), selfExe.c_str()) == 0) continue;
        SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(full.c_str());
        size_t s = rf.find_last_of(L'\\');
        while (s != std::wstring::npos) {
            subDirs.insert(joinPath(installDir, rf.substr(0, s)));
            s = rf.find_last_of(L'\\', s - 1);
        }
    }
    DeleteFileW(manifestPath.c_str());

    // Remove subdirectories deepest-first
    std::vector<std::wstring> dirsVec(subDirs.begin(), subDirs.end());
    std::sort(dirsVec.begin(), dirsVec.end(), [](const std::wstring &a, const std::wstring &b) {
        return a.size() > b.size();
    });
    for (const std::wstring &d : dirsVec)
        removeDirectoryIfEmptyRecursive(d);

    // Schedule silent self-deletion of uninstaller exe + empty install directory
    wchar_t cmdExe[MAX_PATH] = {};
    if (GetSystemDirectoryW(cmdExe, MAX_PATH) == 0)
        lstrcpynW(cmdExe, L"C:\\Windows\\System32", MAX_PATH);
    std::wstring cmdPath = joinPath(cmdExe, L"cmd.exe");
    std::wstring cmdArgs = L"/C ping 127.0.0.1 -n 2 >NUL & del /F /Q \"" + selfExe +
                           L"\" & rmdir /Q \"" + installDir + L"\"";

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cmdLine = L"\"" + cmdPath + L"\" " + cmdArgs;
    if (CreateProcessW(cmdPath.c_str(), &cmdLine[0], nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW, nullptr, L"C:\\", &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    if (!silent) {
        MessageBoxW(nullptr,
                    L"\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D\u5DF2\u5378\u8F7D\u5B8C\u6210\u3002",
                    kAppName, MB_ICONINFORMATION | MB_OK);
    }
    return 0;
}
