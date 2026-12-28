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

enum class ProxyKind { unknown, gdiaWinmm, gdibWinmm, gdibD3dCompiler };

struct Package {
    std::wstring version;
    std::uint64_t steam_build;
    Fingerprint game;
    Fingerprint engine;
    Bytes payload;
    Bytes proxy;
};

inline constexpr auto kMaxDllSize = 64 * 1024 * 1024;
inline constexpr auto kGameExe = L"Grim Dawn.exe";
inline constexpr auto kGdibProxy = L"d3dcompiler_43.dll";

Bytes ReadFile(const fs::path& path, std::size_t limit);
bool IsX64Dll(const Bytes& bytes);
Fingerprint ReadFingerprint(const Bytes& bytes);
ProxyKind IdentifyProxy(const Bytes& bytes);
bool IsLegacyWinmmProxy(const Bytes& bytes);
bool IsDottedVersion(std::string_view version);

fs::path FindSteamGame();
Game ReadGame(const fs::path& directory);
std::wstring GameVersionText(const Game& game, const Package* package);
std::wstring GameFingerprintText(const Game& game);
Package ReadPackage(const fs::path& path);
bool MatchesBaseline(const Game& game, const Package& package);
// 已有可更新的 GDIB 代理返回 true，空位返回 false，冲突时抛出 Error。
bool CheckInstallTarget(const fs::path& game_directory);
// 单独传入用户数据目录，方便对真实复制流程做离线测试。
void InstallPackage(const fs::path& game_directory, const fs::path& local_app_data, const Package& package);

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
bool UninstallGdib(const fs::path& game_directory, const fs::path& local_app_data, bool keep_data);
}
