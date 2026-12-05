#include "helper.h"

#include <windows.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <memory>

namespace helper {
namespace {
class Handle {
public:
    explicit Handle(HANDLE value) : value_(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() {
        if (valid()) {
            CloseHandle(value_);
        }
    }
    HANDLE get() const { return value_; }
    bool valid() const { return value_ != nullptr && value_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE value_;
};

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

bool ExistingFile(const fs::path& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return false;
        }
        throw Error{WithWinError(L"无法检查安装目标：" + path.wstring(), code)};
    }
    if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        throw Error{L"安装目标是目录或链接：" + path.wstring()};
    }
    return true;
}

fs::path LocalAppData() {
    PWSTR folder = nullptr;
    const auto result = SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(folder, CoTaskMemFree);
    if (FAILED(result)) {
        throw Error{L"无法找到当前用户的 LocalAppData 安装目录。"};
    }
    return path.get();
}

void CheckTarget(const fs::path& proxy, const fs::path& local_app_data, Edition edition) {
    const auto has_proxy = ExistingFile(proxy);
    const auto proxy_edition = has_proxy ? ProxyEdition(ReadFile(proxy, kMaxDllSize)) : std::nullopt;
    if (edition == Edition::gdia &&
        (proxy_edition == Edition::gdib || ExistingFile(local_app_data / L"GDIB" / L"GDIB.dll"))) {
        throw Error{L"已检测到 GDIB 安装，禁止降级到 GDIA。请选择 GDIB 安装包。"};
    }
    if (has_proxy && !proxy_edition) {
        throw Error{L"x64\\winmm.dll 由未知或第三方组件提供，安装已停止。"};
    }
}

class StagedFile {
public:
    explicit StagedFile(const fs::path& directory) {
        GUID id{};
        wchar_t name[39]{};
        if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, name, static_cast<int>(std::size(name))) == 0) {
            throw Error{L"无法生成安装临时文件名。"};
        }
        path_ = directory / (std::wstring(L".gdibhelper-") + name + L".tmp");
    }

    StagedFile(const StagedFile&) = delete;
    StagedFile& operator=(const StagedFile&) = delete;
    ~StagedFile() {
        if (owned_) {
            DeleteFileW(path_.c_str());
        }
    }

    void Write(const Bytes& bytes) {
        const Handle file(CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                     FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file.valid()) {
            throw Error{WithWinError(L"无法在目标目录创建临时文件：" + path_.parent_path().wstring(), GetLastError())};
        }
        owned_ = true;
        const auto length = static_cast<DWORD>(bytes.size());
        DWORD written = 0;
        if (!WriteFile(file.get(), bytes.data(), length, &written, nullptr) || written != length ||
            !FlushFileBuffers(file.get())) {
            throw Error{WithWinError(L"无法完整写入临时文件：" + path_.wstring(), GetLastError())};
        }
    }

    bool MoveTo(const fs::path& destination) {
        if (!MoveFileExW(path_.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            return false;
        }
        owned_ = false;
        return true;
    }

    const fs::path& Preserve() {
        owned_ = false;
        return path_;
    }

private:
    fs::path path_;
    bool owned_ = false;
};

bool GameIsRunning() {
    const Handle processes(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!processes.valid() || !Process32FirstW(processes.get(), &entry)) {
        throw Error{WithWinError(L"无法确认游戏是否已退出。", GetLastError())};
    }
    do {
        if (_wcsicmp(entry.szExeFile, kGameExe) == 0) {
            return true;
        }
    } while (Process32NextW(processes.get(), &entry));
    const auto code = GetLastError();
    if (code != ERROR_NO_MORE_FILES) {
        throw Error{WithWinError(L"无法确认游戏是否已退出。", code)};
    }
    return false;
}
}

void CheckInstallTarget(const fs::path& game_directory, Edition edition) {
    CheckTarget(game_directory / L"x64" / L"winmm.dll", LocalAppData(), edition);
}

void DeployFiles(const fs::path& game_directory, const fs::path& local_app_data, const Package& package) {
    const std::wstring edition = EditionName(package.edition);
    const auto directory = local_app_data / edition;
    const auto payload = directory / (edition + L".dll");
    const auto proxy = game_directory / L"x64" / L"winmm.dll";
    CheckTarget(proxy, local_app_data, package.edition);
    const bool old_payload = ExistingFile(payload);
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
    if (!staged_payload.MoveTo(payload)) {
        throw Error{WithWinError(L"无法替换 " + edition + L".dll。", GetLastError())};
    }
    if (!staged_proxy.MoveTo(proxy)) {
        const auto code = GetLastError();
        const bool recovered = old_payload ? backup.MoveTo(payload) : DeleteFileW(payload.c_str()) != 0;
        std::wstring message = L"无法替换 winmm.dll。";
        if (recovered) {
            message += L"已恢复安装前的 DLL。";
        } else if (old_payload) {
            message += L"自动恢复失败，原 DLL 备份在：\n" + backup.Preserve().wstring();
        } else {
            message += L"无法撤销新写入的文件：\n" + payload.wstring();
        }
        throw Error{WithWinError(std::move(message), code)};
    }
}

void InstallPackage(const fs::path& game_directory, const Package& package) {
    const Handle lock(CreateMutexW(nullptr, TRUE, L"Local\\GDIBHelper.Install"));
    const auto code = GetLastError();
    if (!lock.valid()) {
        throw Error{WithWinError(L"无法开始安装。", code)};
    }
    if (code == ERROR_ALREADY_EXISTS) {
        throw Error{L"另一个 GDIB Helper 窗口正在安装，请稍后再试。"};
    }
    const auto issues = CompatibilityIssues(ReadGame(game_directory), package);
    if (!issues.empty()) {
        throw Error{L"安装前的版本复核未通过。\n" + issues.front()};
    }
    if (GameIsRunning()) {
        throw Error{L"Grim Dawn 正在运行。请退出游戏后再点击安装。"};
    }
    DeployFiles(game_directory, LocalAppData(), package);
}
}
