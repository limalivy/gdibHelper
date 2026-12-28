#include "file_ops.h"

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <memory>

namespace helper {
std::wstring WithWinError(std::wstring message, DWORD code) {
    wchar_t buffer[256]{};
    const auto length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                       code, 0, buffer, static_cast<DWORD>(std::size(buffer)), nullptr);
    if (length > 0) {
        std::wstring detail(buffer, length);
        detail.erase(detail.find_last_not_of(L"\r\n ") + 1);
        message += L"\n" + detail;
    }
    return message + L"（Windows 错误 " + std::to_wstring(code) + L"）";
}

namespace {
bool ExistingPath(const fs::path& path, bool directory) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        throw Error{WithWinError(L"无法检查路径：" + path.wstring(), code)};
    }
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory) {
        throw Error{L"路径类型不符或是链接：" + path.wstring()};
    }
    return true;
}
}

bool ExistingFile(const fs::path& path) { return ExistingPath(path, false); }
bool ExistingDirectory(const fs::path& path) { return ExistingPath(path, true); }

fs::path LocalAppData() {
    PWSTR folder = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(folder, CoTaskMemFree);
    if (FAILED(result)) {
        throw Error{L"无法找到当前用户的本机应用数据目录。"};
    }
    return path.get();
}

fs::path GdibDirectory(const fs::path& local_app_data) {
    return fs::canonical(local_app_data) / L"GDIB";
}

namespace {
bool MatchesProxy(const fs::path& path, ProxyKind kind) {
    return ExistingFile(path) && IdentifyProxy(ReadFile(path, kMaxDllSize)) == kind;
}
}

std::wstring UniqueSuffix() {
    GUID id{};
    wchar_t name[39]{};
    if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, name, static_cast<int>(std::size(name))) == 0) {
        throw Error{L"无法生成唯一的临时文件名。"};
    }
    return name;
}

StagedFile::StagedFile(const fs::path& directory)
    : path_(directory / (L".gdibhelper-" + UniqueSuffix() + L".tmp")) {}

StagedFile::~StagedFile() {
    file_.Reset();
    if (owned_) {
        DeleteFileW(path_.c_str());
    }
}

void StagedFile::Append(const Bytes& bytes) {
    if (!file_.valid()) {
        file_.Reset(CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file_.valid()) {
            throw Error{WithWinError(L"无法在目标目录创建临时文件：" + path_.parent_path().wstring(), GetLastError())};
        }
        owned_ = true;
    }
    const auto length = static_cast<DWORD>(bytes.size());
    DWORD written = 0;
    if (length != 0 && (!WriteFile(file_.get(), bytes.data(), length, &written, nullptr) || written != length)) {
        throw Error{WithWinError(L"无法完整写入临时文件：" + path_.wstring(), GetLastError())};
    }
}

void StagedFile::Flush() {
    if (file_.valid() && !FlushFileBuffers(file_.get())) {
        throw Error{WithWinError(L"无法将临时文件写入磁盘：" + path_.wstring(), GetLastError())};
    }
    file_.Reset();
}

void StagedFile::Write(const Bytes& bytes) {
    Append(bytes);
    Flush();
}

bool StagedFile::MoveTo(const fs::path& destination, bool replace) {
    Flush();
    const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
    if (!MoveFileExW(path_.c_str(), destination.c_str(), flags)) {
        return false;
    }
    owned_ = false;
    return true;
}

const fs::path& StagedFile::Preserve() {
    owned_ = false;
    return path_;
}

OperationLock::OperationLock()
    : mutex_(CreateMutexW(nullptr, FALSE, L"Local\\GDIBHelper.Install")) {
    if (!mutex_.valid()) {
        throw Error{WithWinError(L"无法开始盒子管理操作。", GetLastError())};
    }
    switch (WaitForSingleObject(mutex_.get(), 0)) {
    case WAIT_OBJECT_0:
    case WAIT_ABANDONED:
        return;
    case WAIT_TIMEOUT:
        throw Error{L"另一个盒子窗口正在操作，请稍后再试。"};
    default:
        throw Error{WithWinError(L"无法锁定盒子管理操作。", GetLastError())};
    }
}

OperationLock::~OperationLock() { ReleaseMutex(mutex_.get()); }

void RequireGameClosed() {
    const Handle processes(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!processes.valid() || !Process32FirstW(processes.get(), &entry)) {
        throw Error{WithWinError(L"无法确认游戏是否已退出。", GetLastError())};
    }
    do {
        if (_wcsicmp(entry.szExeFile, kGameExe) == 0) {
            throw Error{L"Grim Dawn 正在运行。请退出游戏后重试。"};
        }
    } while (Process32NextW(processes.get(), &entry));
    const auto code = GetLastError();
    if (code != ERROR_NO_MORE_FILES) {
        throw Error{WithWinError(L"无法确认游戏是否已退出。", code)};
    }
}

bool CheckInstallTarget(const fs::path& game_directory) {
    const auto x64 = game_directory / L"x64";
    if (game_directory.empty() || !ExistingDirectory(x64) || !ExistingFile(x64 / kGameExe)) {
        throw Error{L"请选择包含 x64 游戏文件的 Grim Dawn 安装目录。"};
    }
    const auto proxy = x64 / kGdibProxy;
    if (!ExistingFile(proxy)) return false;
    if (IdentifyProxy(ReadFile(proxy, kMaxDllSize)) != ProxyKind::gdibD3dCompiler) {
        throw Error{L"x64\\d3dcompiler_43.dll 由未知或第三方组件提供，安装已停止。"};
    }
    return true;
}

void InstallPackage(const fs::path& game_directory, const fs::path& local_app_data, const Package& package) {
    const OperationLock lock;
    // 再次核对游戏目录和 x64 模块。游戏版本、构建号与指纹只用于界面提示。
    ReadGame(game_directory);
    RequireGameClosed();
    const auto directory = local_app_data / L"GDIB";
    const auto payload = directory / L"GDIB.dll";
    const auto proxy = game_directory / L"x64" / kGdibProxy;
    const bool old_proxy = CheckInstallTarget(game_directory);
    const bool old_payload = ExistingDirectory(directory) && ExistingFile(payload);
    std::error_code error;
    fs::create_directories(directory, error);
    if (error) {
        throw Error{WithWinError(L"无法创建安装目录：" + directory.wstring(), static_cast<DWORD>(error.value()))};
    }

    StagedFile staged_payload(directory);
    StagedFile staged_proxy(proxy.parent_path());
    StagedFile backup(directory);
    staged_payload.Write(package.payload);
    staged_proxy.Write(package.proxy);
    if (old_payload) {
        backup.Write(ReadFile(payload, kMaxDllSize));
    }

    // 先移除旧代理，再将暂存的新版 DLL 移到正式路径。替换失败时恢复原来的组合。
    const auto winmm = proxy.parent_path() / L"winmm.dll";
    StagedFile winmm_backup(proxy.parent_path());
    bool removed_winmm = false;
    if (ExistingFile(winmm)) {
        const auto bytes = ReadFile(winmm, kMaxDllSize);
        if (IsLegacyWinmmProxy(bytes)) {
            winmm_backup.Write(bytes);
            if (!DeleteFileW(winmm.c_str())) {
                const auto code = GetLastError();
                throw Error{WithWinError(L"无法删除旧版 winmm.dll，安装已停止。\n" + winmm.wstring() +
                                         L"\n请关闭占用此文件的程序，检查文件权限后重试。", code)};
            }
            removed_winmm = true;
        }
    }
    const bool installed_payload = staged_payload.MoveTo(payload, old_payload);
    if (installed_payload && staged_proxy.MoveTo(proxy, old_proxy)) {
        return;
    }
    const auto code = GetLastError();
    std::wstring recovery;
    if (installed_payload && old_payload && !backup.MoveTo(payload)) {
        recovery += L"\n原主 DLL 恢复失败，备份在：" + backup.Preserve().wstring();
    } else if (installed_payload && !old_payload && !DeleteFileW(payload.c_str())) {
        recovery += L"\n无法撤销新写入的文件：" + payload.wstring();
    }
    if (removed_winmm && !winmm_backup.MoveTo(winmm, false)) {
        recovery += L"\nwinmm.dll 恢复失败，备份在：" + winmm_backup.Preserve().wstring();
    }
    const auto failed = installed_payload ? proxy.filename() : payload.filename();
    throw Error{WithWinError(L"无法替换 " + failed.wstring() + L"。" +
                             (recovery.empty() ? L"已恢复安装前的 DLL。" : recovery), code)};
}

bool UninstallGdib(const fs::path& game_directory, const fs::path& local_app_data, bool keep_data) {
    const OperationLock lock;
    RequireGameClosed();
    if (game_directory.empty() || !ExistingDirectory(game_directory / L"x64") ||
        !ExistingFile(game_directory / L"x64" / kGameExe)) {
        throw Error{L"请选择包含 x64 游戏文件的 Grim Dawn 安装目录。"};
    }

    const auto x64 = fs::canonical(game_directory / L"x64");
    const auto proxy = x64 / kGdibProxy;
    const auto winmm = x64 / L"winmm.dll";
    const bool remove_proxy = MatchesProxy(proxy, ProxyKind::gdibD3dCompiler);
    const bool remove_winmm = MatchesProxy(winmm, ProxyKind::gdibWinmm);
    const auto directory = GdibDirectory(local_app_data);
    const bool has_directory = ExistingDirectory(directory);
    const auto payload = directory / L"GDIB.dll";
    const bool remove_payload = has_directory && ExistingFile(payload);
    fs::path data_to_remove;
    if (!keep_data && has_directory) {
        data_to_remove = fs::canonical(directory);
        if (data_to_remove.parent_path() != directory.parent_path() ||
            _wcsicmp(data_to_remove.filename().c_str(), L"GDIB") != 0) {
            throw Error{L"无法确认盒子本机数据目录的归属。"};
        }
        for (const auto& entry : fs::recursive_directory_iterator(data_to_remove)) {
            const auto attributes = GetFileAttributesW(entry.path().c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                throw Error{L"无法安全移除盒子数据目录中的文件或文件夹。\n" +
                            entry.path().lexically_relative(data_to_remove).wstring()};
            }
        }
    }

    // 先停用代理。后续文件若被占用，可以释放后再次卸载。
    RequireGameClosed();
    if (remove_proxy && !DeleteFileW(proxy.c_str())) {
        throw Error{WithWinError(L"无法移除盒子的 d3dcompiler_43.dll。", GetLastError())};
    }
    if (remove_winmm && !DeleteFileW(winmm.c_str())) {
        throw Error{WithWinError(L"无法移除盒子的 winmm.dll。", GetLastError())};
    }
    if (remove_payload && !DeleteFileW(payload.c_str())) {
        throw Error{WithWinError(L"无法移除盒子主 DLL。请释放占用后再次卸载。", GetLastError())};
    }
    if (!data_to_remove.empty()) {
        std::error_code error;
        fs::remove_all(data_to_remove, error);
        if (error) {
            throw Error{WithWinError(L"盒子本机数据未能全部移除，请释放占用后再次卸载。",
                                     static_cast<DWORD>(error.value()))};
        }
    }
    return remove_proxy || remove_winmm || remove_payload || !data_to_remove.empty();
}
}
