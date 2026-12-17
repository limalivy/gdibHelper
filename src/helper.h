#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helper {
namespace fs = std::filesystem;
using Bytes = std::vector<std::uint8_t>;

struct Error {
    std::wstring message;
};

struct Fingerprint {
    std::uint64_t size;
    std::uint32_t timestamp;
};

struct Game {
    fs::path directory;
    std::wstring version;
    std::optional<std::uint64_t> steam_build;
    Fingerprint game;
    Fingerprint engine;
};

enum class Edition { gdia, gdib };

struct Package {
    Edition edition;
    std::wstring version;
    std::uint64_t steam_build;
    Fingerprint game;
    Fingerprint engine;
    Bytes payload;
    Bytes proxy;
};

inline constexpr auto kMaxDllSize = 64 * 1024 * 1024;
inline constexpr auto kGameExe = L"Grim Dawn.exe";

const wchar_t* EditionName(Edition edition);   // 安装目录和 DLL 使用的名称
const wchar_t* EditionLabel(Edition edition);  // 界面和诊断输出使用的名称
Bytes ReadFile(const fs::path& path, std::size_t limit);
bool IsX64Dll(const Bytes& bytes);
Fingerprint ReadFingerprint(const Bytes& bytes);
std::optional<Edition> ProxyEdition(const Bytes& bytes);
bool IsDottedVersion(std::string_view version);

fs::path FindSteamGame();
Game ReadGame(const fs::path& directory);
std::wstring GameVersionText(const Game& game, const Package* package);
Package ReadPackage(const fs::path& path);
std::vector<std::wstring> CompatibilityIssues(const Game& game, const Package& package);
void CheckInstallTarget(const fs::path& game_directory, Edition edition);
void InstallPackage(const fs::path& game_directory, const Package& package);

// 单独传入用户数据目录，方便对真实复制流程做离线测试。
void DeployFiles(const fs::path& game_directory, const fs::path& local_app_data, const Package& package);

fs::path LocalAppData();

struct MigrationResult {
    std::size_t normal = 0;
    std::size_t hardcore = 0;
    std::size_t empty_stacks = 0;
    fs::path pending;
    bool cancelled = false;
    bool history_saved = false;
};

struct IagdSources {
    fs::path data_directory;
    fs::path database;
    fs::path previous;
};

fs::path FindIagdDatabase(const fs::path& data_directory);
void RequireNoPendingIagd(const fs::path& local_app_data);
IagdSources FindIagdSources(const fs::path& local_app_data, const fs::path& iagd_app_data);
MigrationResult MigrateIagd(const fs::path& source, const fs::path& local_app_data,
                            const std::function<bool()>& confirm_repeat = {});
void ExportFilterRules(const fs::path& destination, const fs::path& local_app_data);
enum class RuleImportResult { imported, unchanged, cancelled };
RuleImportResult ImportFilterRules(const fs::path& source, const fs::path& local_app_data,
                                   const std::function<bool(bool replace)>& confirm);
bool UninstallGdib(const fs::path& game_directory, const fs::path& local_app_data, bool keep_data);
}
