// Host validation, user-level command proxy and scoped settings cleanup.
// No Qt dependency, injection or shell execution; consent-gated scoped process closure.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>
#include <sddl.h>
#include <shlobj.h>
#include <filesystem>
#include <string>
#include <vector>

#include "../runtime_compatibility.h"

#include "association_user.h"

#include "install_process.h"
#include "install_paths.h"

namespace {
struct Handle {
    HANDLE value;
    explicit Handle(HANDLE v) : value(v) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

bool fail(const wchar_t* text, wchar_t* out, unsigned capacity) {
    if (out && capacity) wcsncpy_s(out, capacity, text, _TRUNCATE);
    return false;
}

bool regularFile(const std::wstring& path) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

#include "product_adapter.h"

bool safePath(const std::wstring& root) {
    // A host directory, not a drive root, UNC share or Win32 device path.
    if (root.size() < 4 || root[1] != L':' || root[2] != L'\\' ||
        !((root[0] >= L'A' && root[0] <= L'Z') || (root[0] >= L'a' && root[0] <= L'z')) ||
        root.find_first_of(L"\"<>|?*") != std::wstring::npos || root.find(L':', 2) != std::wstring::npos) return false;
    wchar_t full[32768]{};
    const DWORD count = GetFullPathNameW(root.c_str(), 32768, full, nullptr);
    if (!count || count >= 32768 || _wcsicmp(full, root.c_str()) != 0) return false;
    std::filesystem::path current(root);
    while (!current.empty()) {
        const DWORD attributes = GetFileAttributesW(current.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;
        const auto parent = current.parent_path();
        if (current == parent) break;
        current = parent;
    }
    return (GetFileAttributesW(root.c_str()) & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool safeTree(const std::filesystem::path& path, unsigned depth, unsigned& count) {
    const DWORD attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) || depth > 16 || ++count > 10000) return false;
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
    std::error_code error;
    std::filesystem::directory_iterator it(path, error), end;
    if (error) return false;
    while (it != end) {
        if (!safeTree(it->path(), depth + 1, count)) return false;
        it.increment(error);
        if (error) return false;
    }
    return true;
}

std::vector<std::wstring> installProcessPaths(const std::wstring& root) {
    return {root + L"\\" + kHostName, root + L"\\ChineseLauncher\\" + kLauncher};
}
bool hostStopped(const std::wstring& root) {
    return InstallerProcess::state(installProcessPaths(root)) == 0;
}

std::wstring interactiveSid() {
    return InstallerUser::interactiveSid();
}
}

#include "association_proxy.h"

extern "C" __declspec(dllexport) BOOL __stdcall CheckInstallCleanupTree(const wchar_t* directory) {
    try {
        if (InstallPaths::inspect(directory, true, false)) return FALSE;
        unsigned count = 0;
        return safeTree(std::filesystem::path(directory), 0, count);
    } catch (...) { return FALSE; }
}

extern "C" __declspec(dllexport) BOOL __stdcall CheckTargetEx(
    const wchar_t* directory, BOOL checkVersion, BOOL checkRunning, wchar_t* message, unsigned capacity) {
    if (message && capacity) message[0] = L'\0';
    try {
        const std::wstring root(directory ? directory : L"");
        if (!safePath(root)) return fail(L"请选择本地磁盘上真实存在、无目录链接的 Wrap 目录。", message, capacity);
        unsigned count = 0;
        if (!InstallPaths::coreDirectories(root) ||
            (!checkVersion && !safeTree(std::filesystem::path(root) / L"ChineseLauncher", 0, count)))
            return fail(L"ChineseLauncher 的必要路径或安装记录不安全，请检查链接和访问权限。", message, capacity);
        if (checkVersion) {
            const auto host = root + L"\\" + kHostName;
            if (!regularFile(host))
                return fail(L"请选择包含 Wrap.exe 的软件目录，不要选择 ChineseLauncher 子目录。", message, capacity);
            if (!WrapChineseCompatibility::isAmd64Image(host))
                return fail(L"Wrap.exe 不是可兼容的 x64 程序。", message, capacity);
            if (!productQt(root)) return fail(L"目标 Qt5 MinGW x64 组件不完整、ABI 不匹配或组件版本不一致。", message, capacity);
        }
        if (checkRunning && !hostStopped(root))
            return fail(L"Wrap 或中文启动器正在运行，或无法确认进程状态。请保存工程并正常退出后重试。", message, capacity);
        return TRUE;
    } catch (...) { return fail(L"目录检查出现异常，未执行安装或卸载。", message, capacity); }
}

namespace {
bool openProxyUser(const wchar_t* sid, WrapProxy::Key& user, REGSAM access) {
    if (!sid || !*sid || wcslen(sid) > 184) return false;
    PSID parsed = nullptr;
    if (!ConvertStringSidToSidW(sid, &parsed)) return false;
    const bool valid = IsValidSid(parsed) != FALSE;
    LocalFree(parsed);
    return valid && RegOpenKeyExW(HKEY_USERS, sid, 0, access, &user.value) == ERROR_SUCCESS;
}
}

extern "C" __declspec(dllexport) BOOL __stdcall PlanProxy(
    const wchar_t* root, wchar_t* owner, unsigned ownerCapacity, wchar_t* message, unsigned capacity) {
    if (!root || !owner || ownerCapacity < 185) return FALSE;
    owner[0] = L'\0';
    try {
        const auto sid = interactiveSid();
        WrapProxy::Key user;
        if (!openProxyUser(sid.c_str(), user, KEY_READ))
            return fail(L"无法确认当前桌面用户，未接管工程关联。", message, capacity);
        std::vector<WrapProxy::Record> records;
        std::wstring error;
        // Explicit option: redirect the verified official handler to the
        // selected installation, even when its old registration names another
        // Wrap directory. The original registration is never rewritten.
        if (!WrapProxy::prepare(user.value, HKEY_LOCAL_MACHINE, root, records, error, true))
            return fail(error.c_str(), message, capacity);
        wcscpy_s(owner, ownerCapacity, sid.c_str());
        return TRUE;
    } catch (...) { return fail(L"工程关联预检查失败，未修改关联。", message, capacity); }
}

extern "C" __declspec(dllexport) BOOL __stdcall ApplyProxy(
    const wchar_t* root, const wchar_t* owner, wchar_t* message, unsigned capacity) {
    try {
        WrapProxy::Key user;
        if (!root || !openProxyUser(owner, user, KEY_READ | KEY_WRITE))
            return fail(L"无法打开已确认用户的关联配置。", message, capacity);
        std::wstring error;
        if (!WrapProxy::install(user.value, HKEY_LOCAL_MACHINE, root, error, nullptr, true))
            return fail(error.c_str(), message, capacity);
        SHChangeNotify(SHCNE_ASSOCCHANGED, 0, nullptr, nullptr);
        return TRUE;
    } catch (...) { return fail(L"工程关联接管失败；请保留安装目录和日志后重试。", message, capacity); }
}

extern "C" __declspec(dllexport) BOOL __stdcall RemoveProxy(
    const wchar_t* root, const wchar_t* owner, wchar_t* message, unsigned capacity) {
    if (!owner || !*owner) return TRUE;
    try {
        WrapProxy::Key user;
        if (!root || !openProxyUser(owner, user, KEY_READ | KEY_WRITE))
            return fail(L"原安装用户的注册表未加载，请登录该用户后重试卸载。", message, capacity);
        std::wstring error;
        if (!WrapProxy::uninstall(user.value, root, error)) return fail(error.c_str(), message, capacity);
        SHChangeNotify(SHCNE_ASSOCCHANGED, 0, nullptr, nullptr);
        return TRUE;
    } catch (...) { return fail(L"工程关联恢复失败，已停止卸载；请保留备份。", message, capacity); }
}

#define CHINESE_SETTINGS_PRODUCT L"WrapChinese"
#define CHINESE_SETTINGS_FILE L"WrapChinese.ini"
#include "settings_cleanup.h"

// Preserve installed uninstaller ABI; setup can validate separately from running state.
extern "C" __declspec(dllexport) BOOL __stdcall CheckTarget(
    const wchar_t* directory, BOOL checkVersion, wchar_t* message, unsigned capacity) {
    return CheckTargetEx(directory, checkVersion, TRUE, message, capacity);
}
extern "C" __declspec(dllexport) int __stdcall QueryInstallProcesses(const wchar_t* directory) {
    try {
        if (!directory || !safePath(directory)) return -1;
        return InstallerProcess::state(installProcessPaths(directory));
    } catch (...) { return -1; }
}
extern "C" __declspec(dllexport) BOOL __stdcall StopInstallProcesses(
    const wchar_t* directory, DWORD* stopped, wchar_t* message, unsigned capacity) {
    if (stopped) *stopped = 0;
    if (!CheckTargetEx(directory, TRUE, FALSE, message, capacity)) return FALSE;
    try {
        if (!InstallerProcess::stop(installProcessPaths(directory), stopped))
            return fail(L"无法关闭目标进程、进程重新启动或状态无法确认。尚未替换汉化文件，请重新检测。", message, capacity);
        return CheckTargetEx(directory, TRUE, TRUE, message, capacity);
    } catch (...) { return fail(L"关闭目标进程失败，尚未替换汉化文件。", message, capacity); }
}
