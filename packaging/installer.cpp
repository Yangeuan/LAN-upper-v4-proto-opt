#include "installer_common.h"

#include <commctrl.h>
#include <shellapi.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace PdaqPkg;

namespace {

constexpr int IDI_APP_ICON     = 101;
constexpr int IDC_EDIT_DIR     = 1001;
constexpr int IDC_BTN_BROWSE   = 1002;
constexpr int IDC_CHK_DESKTOP  = 1003;
constexpr int IDC_CHK_STARTMENU= 1004;
constexpr int IDC_CHK_LAUNCH   = 1005;
constexpr int IDC_PROGRESS     = 1006;
constexpr int IDC_LBL_STATUS   = 1007;
constexpr int IDC_LBL_SPACE    = 1008;
constexpr int IDC_BTN_INSTALL  = 1009;
constexpr int IDC_BTN_CANCEL   = 1010;

constexpr UINT WM_APP_PROGRESS = WM_APP + 1;
constexpr UINT WM_APP_DONE     = WM_APP + 2;

struct InstallOptions {
    std::wstring installDir;
    bool createDesktop = true;
    bool createStartMenu = true;
    bool launchAfter = true;
    bool silent = false;
    bool autoStartGui = false;
};

struct ProgressMsg {
    int percent = 0;
    std::wstring status;
};

struct DoneMsg {
    bool success = false;
    std::wstring message;
};

struct AppState {
    HINSTANCE hInst = nullptr;
    HWND hwnd = nullptr;
    HWND hEditDir = nullptr;
    HWND hBtnBrowse = nullptr;
    HWND hChkDesktop = nullptr;
    HWND hChkStartMenu = nullptr;
    HWND hChkLaunch = nullptr;
    HWND hProgress = nullptr;
    HWND hLblStatus = nullptr;
    HWND hLblSpace = nullptr;
    HWND hBtnInstall = nullptr;
    HWND hBtnCancel = nullptr;
    HFONT hFontTitle = nullptr;
    HFONT hFontSub = nullptr;
    HFONT hFontBody = nullptr;
    HFONT hFontBold = nullptr;
    HICON hBannerIcon = nullptr;
    HBRUSH hWhiteBrush = nullptr;
    HBRUSH hFooterBrush = nullptr;

    InstallOptions opts;
    PayloadFooter footer{};
    bool payloadValid = false;
    bool installing = false;
    bool installed = false;
    std::atomic<bool> cancelRequested{false};
};

AppState g_state;

bool readPayloadFooter(const std::wstring &exePath, PayloadFooter &outFooter)
{
    HANDLE h = CreateFileW(exePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < static_cast<LONGLONG>(sizeof(PayloadFooter))) {
        CloseHandle(h);
        return false;
    }
    LARGE_INTEGER pos{};
    pos.QuadPart = sz.QuadPart - static_cast<LONGLONG>(sizeof(PayloadFooter));
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        CloseHandle(h);
        return false;
    }
    DWORD got = 0;
    PayloadFooter f{};
    const BOOL ok = ReadFile(h, &f, sizeof(f), &got, nullptr);
    CloseHandle(h);
    if (!ok || got != sizeof(f)) return false;
    if (std::memcmp(f.magic, kFooterMagic, 8) != 0) return false;
    if (f.fileCount == 0 || f.payloadOffset >= static_cast<uint64_t>(pos.QuadPart)) return false;
    outFooter = f;
    return true;
}

bool readExact(HANDLE h, void *buf, size_t len)
{
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t left = len;
    while (left > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1u << 20));
        DWORD got = 0;
        if (!ReadFile(h, p, chunk, &got, nullptr) || got == 0)
            return false;
        p += got;
        left -= got;
    }
    return true;
}

bool writeExact(HANDLE h, const void *buf, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t left = len;
    while (left > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(left, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(h, p, chunk, &written, nullptr) || written == 0)
            return false;
        p += written;
        left -= written;
    }
    return true;
}

bool inflateBuffer(const std::vector<uint8_t> &compressed, uint32_t expectedSize,
                   std::vector<uint8_t> &out)
{
    out.resize(expectedSize);
    if (expectedSize == 0) return true;
    uLongf destLen = expectedSize;
    const int rc = uncompress(out.data(), &destLen, compressed.data(),
                              static_cast<uLong>(compressed.size()));
    return (rc == Z_OK && destLen == expectedSize);
}

void writeRegStr(HKEY hKey, const wchar_t *name, const std::wstring &val)
{
    RegSetValueExW(hKey, name, 0, REG_SZ,
                   reinterpret_cast<const BYTE *>(val.c_str()),
                   static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
}

void writeRegDword(HKEY hKey, const wchar_t *name, DWORD val)
{
    RegSetValueExW(hKey, name, 0, REG_DWORD,
                   reinterpret_cast<const BYTE *>(&val), sizeof(val));
}

bool runInstallation(const InstallOptions &opts, HWND notifyHwnd, std::wstring &errOut)
{
    const std::wstring selfPath = getSelfExePath();
    PayloadFooter footer{};
    if (!readPayloadFooter(selfPath, footer)) {
        errOut = L"\u5B89\u88C5\u5305\u6570\u636E\u4E0D\u5B8C\u6574\u6216\u5DF2\u635F\u574F\u3002"; // 安装包数据不完整或已损坏。
        return false;
    }

    const std::wstring targetDir = normalizeDir(opts.installDir);
    if (targetDir.size() < 3) {
        errOut = L"\u8BF7\u9009\u62E9\u6709\u6548\u7684\u5B89\u88C5\u76EE\u5F55\u3002"; // 请选择有效的安装目录。
        return false;
    }

    if (!createDirsRecursive(targetDir)) {
        errOut = L"\u65E0\u6CD5\u521B\u5EFA\u5B89\u88C5\u76EE\u5F55\uFF0C\u8BF7\u68C0\u67E5\u6743\u9650\u6216\u66F4\u6362\u8DEF\u5F84\u3002";
        return false;
    }

    auto postProgress = [&](int pct, const std::wstring &status) {
        if (!notifyHwnd) return;
        auto *msg = new ProgressMsg{pct, status};
        PostMessageW(notifyHwnd, WM_APP_PROGRESS, 0, reinterpret_cast<LPARAM>(msg));
    };

    HANDLE hIn = CreateFileW(selfPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (hIn == INVALID_HANDLE_VALUE) {
        errOut = L"\u65E0\u6CD5\u8BFB\u53D6\u5B89\u88C5\u5305\u6587\u4EF6\u3002";
        return false;
    }

    LARGE_INTEGER seekPos{};
    seekPos.QuadPart = static_cast<LONGLONG>(footer.payloadOffset);
    if (!SetFilePointerEx(hIn, seekPos, nullptr, FILE_BEGIN)) {
        CloseHandle(hIn);
        errOut = L"\u5B9A\u4F4D\u5B89\u88C5\u5305\u5185\u5BB9\u5931\u8D25\u3002";
        return false;
    }

    std::vector<std::wstring> installedRelFiles;
    installedRelFiles.reserve(footer.fileCount);
    uint64_t writtenBytes = 0;

    for (uint32_t i = 0; i < footer.fileCount; ++i) {
        if (g_state.cancelRequested.load()) {
            CloseHandle(hIn);
            errOut = L"\u5B89\u88C5\u5DF2\u53D6\u6D88\u3002";
            return false;
        }

        PayloadEntryHeader eh{};
        if (!readExact(hIn, &eh, sizeof(eh)) || eh.pathUtf8Len == 0 || eh.pathUtf8Len > 4096) {
            CloseHandle(hIn);
            errOut = L"\u5B89\u88C5\u5305\u6761\u76EE\u5934\u635F\u574F\u3002";
            return false;
        }

        std::string pathUtf8(eh.pathUtf8Len, '\0');
        if (!readExact(hIn, &pathUtf8[0], eh.pathUtf8Len)) {
            CloseHandle(hIn);
            errOut = L"\u8BFB\u53D6\u6587\u4EF6\u8DEF\u5F84\u5931\u8D25\u3002";
            return false;
        }
        std::wstring relPath = utf8ToWide(pathUtf8);
        for (wchar_t &c : relPath) { if (c == L'/') c = L'\\'; }
        if (!isSafeRelativePath(relPath)) {
            CloseHandle(hIn);
            errOut = L"\u68C0\u6D4B\u5230\u975E\u6CD5\u5B89\u88C5\u8DEF\u5F84\u3002";
            return false;
        }

        const int pct = footer.totalUncompressedBytes > 0
            ? static_cast<int>((writtenBytes * 90ULL) / footer.totalUncompressedBytes)
            : static_cast<int>(((i + 1) * 90u) / footer.fileCount);
        postProgress(pct, L"\u6B63\u5728\u91CA\u653E\uFF1A" + relPath); // 正在释放：

        std::vector<uint8_t> comp(eh.compressedSize);
        if (eh.compressedSize > 0 && !readExact(hIn, comp.data(), eh.compressedSize)) {
            CloseHandle(hIn);
            errOut = L"\u8BFB\u53D6\u538B\u7F29\u6570\u636E\u5931\u8D25\u3002";
            return false;
        }

        std::vector<uint8_t> raw;
        if (!inflateBuffer(comp, eh.uncompressedSize, raw)) {
            CloseHandle(hIn);
            errOut = L"\u89E3\u538B\u6587\u4EF6\u5931\u8D25\uFF1A" + relPath;
            return false;
        }

        const uint32_t actualCrc = static_cast<uint32_t>(
            crc32(0L, raw.empty() ? Z_NULL : raw.data(), static_cast<uInt>(raw.size())));
        if (actualCrc != eh.fileCrc32) {
            CloseHandle(hIn);
            errOut = L"\u6587\u4EF6\u6821\u9A8C\u5931\u8D25 (CRC32)\uFF1A" + relPath;
            return false;
        }

        const std::wstring destPath = joinPath(targetDir, relPath);
        const size_t slash = destPath.find_last_of(L'\\');
        if (slash != std::wstring::npos) {
            if (!createDirsRecursive(destPath.substr(0, slash))) {
                CloseHandle(hIn);
                errOut = L"\u521B\u5EFA\u5B50\u76EE\u5F55\u5931\u8D25\uFF1A" + relPath;
                return false;
            }
        }

        HANDLE hOut = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut == INVALID_HANDLE_VALUE) {
            CloseHandle(hIn);
            errOut = L"\u65E0\u6CD5\u5199\u5165\u6587\u4EF6\uFF08\u8BF7\u786E\u8BA4\u7A0B\u5E8F\u5DF2\u5173\u95ED\uFF09\uFF1A" + relPath;
            return false;
        }
        const bool wok = raw.empty() || writeExact(hOut, raw.data(), raw.size());
        CloseHandle(hOut);
        if (!wok) {
            CloseHandle(hIn);
            errOut = L"\u5199\u5165\u78C1\u76D8\u5931\u8D25\uFF08\u8BF7\u68C0\u67E5\u5269\u4F59\u7A7A\u95F4\uFF09\uFF1A" + relPath;
            return false;
        }

        writtenBytes += raw.size();
        installedRelFiles.push_back(relPath);
    }
    CloseHandle(hIn);

    postProgress(94, L"\u6B63\u5728\u521B\u5EFA\u5FEB\u6377\u65B9\u5F0F\u4E0E\u5378\u8F7D\u4FE1\u606F..."); // 正在创建快捷方式与卸载信息...

    const bool machineScope = isElevated();
    const std::wstring mainExePath = joinPath(targetDir, kMainExeName);
    const std::wstring uninstExePath = joinPath(targetDir, kUninstExeName);

    std::wstring desktopLnkPath;
    std::wstring startMenuDir;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (opts.createDesktop) {
        const std::wstring desk = getKnownFolder(machineScope ? CSIDL_COMMON_DESKTOPDIRECTORY : CSIDL_DESKTOPDIRECTORY);
        if (!desk.empty()) {
            desktopLnkPath = joinPath(desk, std::wstring(kAppName) + L".lnk");
            createShortcutLnk(desktopLnkPath, mainExePath, targetDir,
                              std::wstring(kAppName), mainExePath, 0);
        }
    }
    if (opts.createStartMenu) {
        const std::wstring progs = getKnownFolder(machineScope ? CSIDL_COMMON_PROGRAMS : CSIDL_PROGRAMS);
        if (!progs.empty()) {
            startMenuDir = joinPath(progs, kAppName);
            createDirsRecursive(startMenuDir);
            createShortcutLnk(joinPath(startMenuDir, std::wstring(kAppName) + L".lnk"),
                              mainExePath, targetDir, std::wstring(kAppName), mainExePath, 0);
            createShortcutLnk(joinPath(startMenuDir, std::wstring(L"\u5378\u8F7D") + kAppName + L".lnk"),
                              uninstExePath, targetDir,
                              std::wstring(L"\u5378\u8F7D ") + kAppName, uninstExePath, 0);
        }
    }
    CoUninitialize();

    // Write install_manifest.txt (UTF-8) for clean uninstallation
    {
        std::ostringstream oss;
        oss << "scope=" << (machineScope ? "machine" : "user") << "\n";
        if (!desktopLnkPath.empty()) oss << "desktop=" << wideToUtf8(desktopLnkPath) << "\n";
        if (!startMenuDir.empty()) oss << "startmenu=" << wideToUtf8(startMenuDir) << "\n";
        for (const std::wstring &rf : installedRelFiles)
            oss << "file=" << wideToUtf8(rf) << "\n";
        const std::string data = oss.str();
        const std::wstring mfPath = joinPath(targetDir, kManifestFile);
        HANDLE hm = CreateFileW(mfPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hm != INVALID_HANDLE_VALUE) {
            writeExact(hm, data.data(), data.size());
            CloseHandle(hm);
        }
    }

    // Register in Control Panel -> Programs and Features (Windows 7/8/10/11)
    HKEY hRoot = machineScope ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER;
    HKEY hUninst = nullptr;
    if (RegCreateKeyExW(hRoot, kUninstRegSubkey, 0, nullptr, 0, KEY_WRITE, nullptr, &hUninst, nullptr) == ERROR_SUCCESS) {
        writeRegStr(hUninst, L"DisplayName", kAppName);
        writeRegStr(hUninst, L"DisplayVersion", kAppVersion);
        writeRegStr(hUninst, L"Publisher", kPublisher);
        writeRegStr(hUninst, L"InstallLocation", targetDir);
        writeRegStr(hUninst, L"DisplayIcon", mainExePath + L",0");
        writeRegStr(hUninst, L"UninstallString", L"\"" + uninstExePath + L"\"");
        writeRegStr(hUninst, L"QuietUninstallString", L"\"" + uninstExePath + L"\" /S");
        writeRegDword(hUninst, L"EstimatedSize", static_cast<DWORD>(std::max<uint64_t>(1, footer.totalUncompressedBytes / 1024ULL)));
        writeRegDword(hUninst, L"NoModify", 1);
        writeRegDword(hUninst, L"NoRepair", 1);
        RegCloseKey(hUninst);
    }

    postProgress(100, L"\u5B89\u88C5\u5B8C\u6210\uFF01"); // 安装完成！
    return true;
}

DWORD WINAPI installWorkerThread(LPVOID)
{
    std::wstring err;
    const bool ok = runInstallation(g_state.opts, g_state.hwnd, err);
    auto *done = new DoneMsg{ok, ok ? L"\u5B89\u88C5\u5DF2\u6210\u529F\u5B8C\u6210\u3002" : err};
    PostMessageW(g_state.hwnd, WM_APP_DONE, 0, reinterpret_cast<LPARAM>(done));
    return 0;
}

void setControlsEnabled(bool enabled)
{
    EnableWindow(g_state.hEditDir, enabled);
    EnableWindow(g_state.hBtnBrowse, enabled);
    EnableWindow(g_state.hChkDesktop, enabled);
    EnableWindow(g_state.hChkStartMenu, enabled);
    EnableWindow(g_state.hChkLaunch, enabled);
    EnableWindow(g_state.hBtnInstall, enabled);
}

std::wstring getEditText(HWND hEdit)
{
    const int len = GetWindowTextLengthW(hEdit);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len) + 1, L'\0');
    GetWindowTextW(hEdit, &s[0], len + 1);
    s.resize(static_cast<size_t>(len));
    return s;
}

void browseInstallDirectory(HWND hwnd)
{
    BROWSEINFOW bi{};
    bi.hwndOwner = hwnd;
    bi.lpszTitle = L"\u8BF7\u9009\u62E9\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D\u7684\u5B89\u88C5\u76EE\u5F55\uFF1A";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH] = {};
    if (SHGetPathFromIDListW(pidl, path)) {
        std::wstring chosen = normalizeDir(path);
        const std::wstring appSuffix = std::wstring(L"\\") + kAppName;
        if (chosen.size() < appSuffix.size() ||
            _wcsicmp(chosen.c_str() + chosen.size() - appSuffix.size(), appSuffix.c_str()) != 0) {
            chosen = joinPath(chosen, kAppName);
        }
        SetWindowTextW(g_state.hEditDir, chosen.c_str());
    }
    CoTaskMemFree(pidl);
}

void startGuiInstall()
{
    if (g_state.installing) return;
    if (g_state.installed) {
        if (SendMessageW(g_state.hChkLaunch, BM_GETCHECK, 0, 0) == BST_CHECKED) {
            const std::wstring exe = joinPath(g_state.opts.installDir, kMainExeName);
            ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, g_state.opts.installDir.c_str(), SW_SHOWNORMAL);
        }
        DestroyWindow(g_state.hwnd);
        return;
    }

    g_state.opts.installDir = normalizeDir(getEditText(g_state.hEditDir));
    g_state.opts.createDesktop = (SendMessageW(g_state.hChkDesktop, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_state.opts.createStartMenu = (SendMessageW(g_state.hChkStartMenu, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_state.opts.launchAfter = (SendMessageW(g_state.hChkLaunch, BM_GETCHECK, 0, 0) == BST_CHECKED);

    if (g_state.opts.installDir.size() < 3) {
        MessageBoxW(g_state.hwnd, L"\u8BF7\u8F93\u5165\u6709\u6548\u7684\u5B89\u88C5\u76EE\u5F55\u3002", kAppName, MB_ICONWARNING | MB_OK);
        return;
    }

    while (isProcessRunningByName(kMainExeName)) {
        const int r = MessageBoxW(
            g_state.hwnd,
            L"\u68C0\u6D4B\u5230\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D\u6B63\u5728\u8FD0\u884C\uFF0C\u8BF7\u5148\u5173\u95ED\u7A0B\u5E8F\u540E\u70B9\u51FB\u201C\u91CD\u8BD5\u201D\u3002",
            kAppName, MB_ICONWARNING | MB_RETRYCANCEL);
        if (r != IDRETRY) return;
    }

    // If directory needs elevation and we aren't elevated yet, re-launch elevated cleanly
    bool accessDenied = false;
    if (!canWriteToDirectory(g_state.opts.installDir, &accessDenied) && accessDenied && !isElevated()) {
        std::wstring args = L"/AUTOSTART /D=\"" + g_state.opts.installDir + L"\"";
        if (!g_state.opts.createDesktop) args += L" /NODESKTOP";
        if (!g_state.opts.createStartMenu) args += L" /NOSTARTMENU";
        if (!g_state.opts.launchAfter) args += L" /NOLAUNCH";
        const std::wstring self = getSelfExePath();
        HINSTANCE hi = ShellExecuteW(g_state.hwnd, L"runas", self.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<intptr_t>(hi) > 32) {
            DestroyWindow(g_state.hwnd);
        } else {
            MessageBoxW(g_state.hwnd,
                        L"\u5B89\u88C5\u5230\u6B64\u76EE\u5F55\u9700\u8981\u7BA1\u7406\u5458\u6743\u9650\uFF0C\u60A8\u53EF\u6388\u6743\u7BA1\u7406\u5458\u6743\u9650\u6216\u66F4\u6362\u4E3A\u5176\u4ED6\u76EE\u5F55\uFF08\u5982 D:\\\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\uFF09\u3002",
                        kAppName, MB_ICONINFORMATION | MB_OK);
        }
        return;
    }

    g_state.installing = true;
    g_state.cancelRequested.store(false);
    setControlsEnabled(false);
    SetWindowTextW(g_state.hLblStatus, L"\u6B63\u5728\u51C6\u5907\u5B89\u88C5...");
    SendMessageW(g_state.hProgress, PBM_SETPOS, 2, 0);

    HANDLE hThread = CreateThread(nullptr, 0, installWorkerThread, nullptr, 0, nullptr);
    if (hThread) {
        CloseHandle(hThread);
    } else {
        g_state.installing = false;
        setControlsEnabled(true);
        MessageBoxW(g_state.hwnd, L"\u542F\u52A8\u5B89\u88C5\u7EBF\u7A0B\u5931\u8D25\u3002", kAppName, MB_ICONERROR | MB_OK);
    }
}

HFONT makeUiFont(int pxHeight, int weight)
{
    LOGFONTW lf{};
    lf.lfHeight = -pxHeight;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lstrcpynW(lf.lfFaceName, L"Microsoft YaHei", LF_FACESIZE);
    return CreateFontIndirectW(&lf);
}

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE: {
        g_state.hwnd = hwnd;
        g_state.hFontTitle = makeUiFont(20, FW_BOLD);
        g_state.hFontSub   = makeUiFont(13, FW_NORMAL);
        g_state.hFontBody  = makeUiFont(14, FW_NORMAL);
        g_state.hFontBold  = makeUiFont(14, FW_BOLD);
        g_state.hWhiteBrush  = CreateSolidBrush(RGB(250, 252, 255));
        g_state.hFooterBrush = CreateSolidBrush(RGB(238, 243, 249));
        g_state.hBannerIcon  = static_cast<HICON>(LoadImageW(g_state.hInst, MAKEINTRESOURCEW(IDI_APP_ICON),
                                                             IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR));

        auto mk = [&](const wchar_t *cls, const wchar_t *txt, DWORD style, DWORD exStyle,
                      int x, int y, int w, int h, int id, HFONT font) -> HWND {
            HWND c = CreateWindowExW(exStyle, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                     x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<intptr_t>(id)),
                                     g_state.hInst, nullptr);
            SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
            return c;
        };

        mk(L"STATIC", L"\u5B89\u88C5\u4F4D\u7F6E\uFF1A", 0, 0, 24, 96, 90, 22, 0, g_state.hFontBold);
        g_state.hEditDir = mk(L"EDIT", g_state.opts.installDir.c_str(),
                              ES_AUTOHSCROLL | WS_TABSTOP, WS_EX_CLIENTEDGE,
                              24, 122, 396, 28, IDC_EDIT_DIR, g_state.hFontBody);
        g_state.hBtnBrowse = mk(L"BUTTON", L"\u6D4F\u89C8...", BS_PUSHBUTTON | WS_TABSTOP, 0,
                                428, 121, 88, 30, IDC_BTN_BROWSE, g_state.hFontBody);

        wchar_t spaceBuf[128] = {};
        const double mb = g_state.payloadValid ? (static_cast<double>(g_state.footer.totalUncompressedBytes) / (1024.0 * 1024.0)) : 35.0;
        std::swprintf(spaceBuf, 128, L"\u6240\u9700\u78C1\u76D8\u7A7A\u95F4\uFF1A\u7EA6 %.1f MB\uFF08\u652F\u6301 Windows 7 SP1 / 8 / 10 / 11 64\u4F4D\uFF09", mb);
        g_state.hLblSpace = mk(L"STATIC", spaceBuf, 0, 0, 24, 156, 492, 20, IDC_LBL_SPACE, g_state.hFontSub);

        g_state.hChkDesktop = mk(L"BUTTON", L"\u521B\u5EFA\u684C\u9762\u5FEB\u6377\u65B9\u5F0F",
                                 BS_AUTOCHECKBOX | WS_TABSTOP, 0, 24, 188, 220, 24, IDC_CHK_DESKTOP, g_state.hFontBody);
        g_state.hChkStartMenu = mk(L"BUTTON", L"\u521B\u5EFA\u5F00\u59CB\u83DC\u5355\u5FEB\u6377\u65B9\u5F0F",
                                   BS_AUTOCHECKBOX | WS_TABSTOP, 0, 260, 188, 240, 24, IDC_CHK_STARTMENU, g_state.hFontBody);
        g_state.hChkLaunch = mk(L"BUTTON", L"\u5B89\u88C5\u5B8C\u6210\u540E\u7ACB\u5373\u542F\u52A8\u300C\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA\u300D",
                                BS_AUTOCHECKBOX | WS_TABSTOP, 0, 24, 218, 460, 24, IDC_CHK_LAUNCH, g_state.hFontBody);

        SendMessageW(g_state.hChkDesktop, BM_SETCHECK, g_state.opts.createDesktop ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_state.hChkStartMenu, BM_SETCHECK, g_state.opts.createStartMenu ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(g_state.hChkLaunch, BM_SETCHECK, g_state.opts.launchAfter ? BST_CHECKED : BST_UNCHECKED, 0);

        g_state.hLblStatus = mk(L"STATIC",
                                L"\u51C6\u5907\u5C31\u7EEA\uFF0C\u70B9\u51FB\u201C\u7ACB\u5373\u5B89\u88C5\u201D\u5F00\u59CB\u90E8\u7F72\u3002",
                                SS_ENDELLIPSIS, 0, 24, 256, 492, 20, IDC_LBL_STATUS, g_state.hFontSub);
        g_state.hProgress = CreateWindowExW(0, PROGRESS_CLASSW, nullptr,
                                            WS_CHILD | WS_VISIBLE | PBS_SMOOTH,
                                            24, 280, 492, 20, hwnd,
                                            reinterpret_cast<HMENU>(static_cast<intptr_t>(IDC_PROGRESS)),
                                            g_state.hInst, nullptr);
        SendMessageW(g_state.hProgress, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
        SendMessageW(g_state.hProgress, PBM_SETPOS, 0, 0);

        mk(L"STATIC", L"\u4E91\u7D22\u79D1\u6280 \x00B7 V1.0 (64 \u4F4D)", 0, 0, 24, 336, 220, 20, 0, g_state.hFontSub);
        g_state.hBtnInstall = mk(L"BUTTON", L"\u7ACB\u5373\u5B89\u88C5", BS_DEFPUSHBUTTON | WS_TABSTOP, 0,
                                 312, 326, 104, 34, IDC_BTN_INSTALL, g_state.hFontBold);
        g_state.hBtnCancel = mk(L"BUTTON", L"\u53D6\u6D88", BS_PUSHBUTTON | WS_TABSTOP, 0,
                                424, 326, 92, 34, IDC_BTN_CANCEL, g_state.hFontBody);

        if (g_state.opts.autoStartGui) {
            PostMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDC_BTN_INSTALL, BN_CLICKED), 0);
        }
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);

        // Main white body
        FillRect(hdc, &rc, g_state.hWhiteBrush);

        // Top industrial dark header banner
        RECT banner{0, 0, rc.right, 78};
        HBRUSH hDark = CreateSolidBrush(RGB(13, 22, 36));
        FillRect(hdc, &banner, hDark);
        DeleteObject(hDark);

        // Cyan bottom accent stripe on header
        RECT accent{0, 76, rc.right, 79};
        HBRUSH hCyan = CreateSolidBrush(RGB(42, 168, 216));
        FillRect(hdc, &accent, hCyan);
        DeleteObject(hCyan);

        if (g_state.hBannerIcon) {
            DrawIconEx(hdc, 22, 15, g_state.hBannerIcon, 48, 48, 0, nullptr, DI_NORMAL);
        }

        SetBkMode(hdc, TRANSPARENT);
        HGDIOBJ oldFont = SelectObject(hdc, g_state.hFontTitle);
        SetTextColor(hdc, RGB(240, 248, 255));
        RECT rTitle{84, 15, rc.right - 20, 44};
        DrawTextW(hdc, L"\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA", -1, &rTitle, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

        SelectObject(hdc, g_state.hFontSub);
        SetTextColor(hdc, RGB(126, 203, 232));
        RECT rSub{84, 45, rc.right - 20, 66};
        DrawTextW(hdc, L"\u5B89\u88C5\u5411\u5BFC \x00B7 \u9002\u7528\u4E8E Windows 7 SP1 / 8 / 10 / 11 (64 \u4F4D)", -1, &rSub, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oldFont);

        // Footer panel
        RECT footer{0, 314, rc.right, rc.bottom};
        FillRect(hdc, &footer, g_state.hFooterBrush);
        RECT sep{0, 313, rc.right, 314};
        HBRUSH hSep = CreateSolidBrush(RGB(210, 220, 232));
        FillRect(hdc, &sep, hSep);
        DeleteObject(hSep);

        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        HWND ctrl = reinterpret_cast<HWND>(lp);
        RECT cr{};
        GetWindowRect(ctrl, &cr);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<LPPOINT>(&cr), 2);
        SetBkMode(hdc, TRANSPARENT);
        if (cr.top >= 314) {
            SetTextColor(hdc, RGB(96, 112, 130));
            return reinterpret_cast<LRESULT>(g_state.hFooterBrush);
        }
        if (ctrl == g_state.hLblSpace || ctrl == g_state.hLblStatus)
            SetTextColor(hdc, RGB(78, 96, 118));
        else
            SetTextColor(hdc, RGB(24, 36, 52));
        return reinterpret_cast<LRESULT>(g_state.hWhiteBrush);
    }

    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wp);
        SetBkMode(hdc, TRANSPARENT);
        return reinterpret_cast<LRESULT>(g_state.hWhiteBrush);
    }

    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id == IDC_BTN_BROWSE) {
            browseInstallDirectory(hwnd);
            return 0;
        }
        if (id == IDC_BTN_INSTALL) {
            startGuiInstall();
            return 0;
        }
        if (id == IDC_BTN_CANCEL) {
            if (g_state.installing) {
                g_state.cancelRequested.store(true);
                SetWindowTextW(g_state.hLblStatus, L"\u6B63\u5728\u53D6\u6D88...");
            } else {
                DestroyWindow(hwnd);
            }
            return 0;
        }
        break;
    }

    case WM_APP_PROGRESS: {
        auto *p = reinterpret_cast<ProgressMsg *>(lp);
        if (p) {
            SendMessageW(g_state.hProgress, PBM_SETPOS, p->percent, 0);
            SetWindowTextW(g_state.hLblStatus, p->status.c_str());
            delete p;
        }
        return 0;
    }

    case WM_APP_DONE: {
        auto *d = reinterpret_cast<DoneMsg *>(lp);
        g_state.installing = false;
        if (d) {
            if (d->success) {
                g_state.installed = true;
                SendMessageW(g_state.hProgress, PBM_SETPOS, 100, 0);
                SetWindowTextW(g_state.hLblStatus, L"\u5B89\u88C5\u5B8C\u6210\uFF01\u70B9\u51FB\u201C\u5B8C\u6210\u201D\u5373\u53EF\u9000\u51FA\u5411\u5BFC\u3002");
                EnableWindow(g_state.hChkLaunch, TRUE);
                EnableWindow(g_state.hBtnInstall, TRUE);
                SetWindowTextW(g_state.hBtnInstall, L"\u5B8C\u6210");
                EnableWindow(g_state.hBtnCancel, FALSE);
            } else {
                setControlsEnabled(true);
                SetWindowTextW(g_state.hLblStatus, d->message.c_str());
                MessageBoxW(hwnd, d->message.c_str(), kAppName, MB_ICONERROR | MB_OK);
            }
            delete d;
        }
        return 0;
    }

    case WM_CLOSE:
        if (g_state.installing) {
            g_state.cancelRequested.store(true);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_state.hFontTitle) DeleteObject(g_state.hFontTitle);
        if (g_state.hFontSub) DeleteObject(g_state.hFontSub);
        if (g_state.hFontBody) DeleteObject(g_state.hFontBody);
        if (g_state.hFontBold) DeleteObject(g_state.hFontBold);
        if (g_state.hWhiteBrush) DeleteObject(g_state.hWhiteBrush);
        if (g_state.hFooterBrush) DeleteObject(g_state.hFooterBrush);
        if (g_state.hBannerIcon) DestroyIcon(g_state.hBannerIcon);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void parseCommandLine(InstallOptions &opts)
{
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (_wcsicmp(a.c_str(), L"/S") == 0 || _wcsicmp(a.c_str(), L"-S") == 0) {
            opts.silent = true;
            opts.launchAfter = false;
        } else if (_wcsicmp(a.c_str(), L"/AUTOSTART") == 0) {
            opts.autoStartGui = true;
        } else if (_wcsicmp(a.c_str(), L"/NODESKTOP") == 0) {
            opts.createDesktop = false;
        } else if (_wcsicmp(a.c_str(), L"/NOSTARTMENU") == 0) {
            opts.createStartMenu = false;
        } else if (_wcsicmp(a.c_str(), L"/NOLAUNCH") == 0) {
            opts.launchAfter = false;
        } else if (_wcsnicmp(a.c_str(), L"/D=", 3) == 0) {
            std::wstring p = a.substr(3);
            if (p.size() >= 2 && p.front() == L'"' && p.back() == L'"')
                p = p.substr(1, p.size() - 2);
            opts.installDir = normalizeDir(p);
        }
    }
    LocalFree(argv);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nCmdShow)
{
    g_state.hInst = hInst;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    // Default install directory: C:\Program Files\便携数据采集分析仪
    std::wstring pf = getKnownFolder(CSIDL_PROGRAM_FILES);
    if (pf.empty()) pf = L"C:\\Program Files";
    g_state.opts.installDir = joinPath(pf, kAppName);
    parseCommandLine(g_state.opts);

    g_state.payloadValid = readPayloadFooter(getSelfExePath(), g_state.footer);
    if (!g_state.payloadValid) {
        if (!g_state.opts.silent) {
            MessageBoxW(nullptr, L"\u5B89\u88C5\u5305\u6570\u636E\u672A\u627E\u5230\u6216\u5DF2\u635F\u574F\u3002", kAppName, MB_ICONERROR | MB_OK);
        }
        return 2;
    }

    if (g_state.opts.silent) {
        std::wstring err;
        return runInstallation(g_state.opts, nullptr, err) ? 0 : 1;
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInst;
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"PortableDAQInstallerWnd";
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr{0, 0, 540, 376};
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int winW = wr.right - wr.left;
    const int winH = wr.bottom - wr.top;
    const int scrW = GetSystemMetrics(SM_CXSCREEN);
    const int scrH = GetSystemMetrics(SM_CYSCREEN);
    const int posX = std::max(0, (scrW - winW) / 2);
    const int posY = std::max(0, (scrH - winH) / 2);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName,
        L"\u4FBF\u643A\u6570\u636E\u91C7\u96C6\u5206\u6790\u4EEA - \u5B89\u88C5\u5411\u5BFC",
        style, posX, posY, winW, winH, nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return static_cast<int>(msg.wParam);
}
