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

// ---- GrimTools BD 导入与过滤规则管理
struct BuildEquipment {
    std::string slot;    // 装备槽键，例如 head、ring1
    std::string item;    // 底材 DBR，可为空（空条目会被忽略）
    std::string prefix;  // 前缀 DBR，可为空
    std::string suffix;  // 后缀 DBR，可为空
};

// 从完整链接或短码中提取 BD 短码；格式错误时抛出 Error。
std::string GrimToolsIdFromInput(std::wstring_view input);
// 解析 get_build_data.php 的响应，只保留带底材的装备条目。
std::vector<BuildEquipment> ParseGrimToolsBuildData(const Bytes& data);
// 通过系统代理设置访问 GrimTools 并下载指定 BD 的构建数据。
Bytes FetchGrimToolsBuildData(const std::string& id);

void ValidateFilterRules(const Bytes& bytes);

struct PrecisionRuleView {
    std::size_t index = 0;  // 当前方案 precisionRules 中的顺序下标
    std::string baseName;   // UTF-8，装备名
    std::string affixes;    // UTF-8，词缀要求摘要
    std::string remark;     // UTF-8，备注
};

struct BdImportSummary {
    std::size_t equipment = 0;
    std::size_t added = 0;
    std::size_t duplicates = 0;
};

// 读取 GDIB 图鉴缓存并生成精确规则，追加到当前生效方案。
BdImportSummary ImportGrimToolsRules(const fs::path& local_app_data,
                                     const std::vector<BuildEquipment>& equipment,
                                     const std::string& remark);
// 读取当前生效方案里的全部精确规则，供导入工具窗口展示和筛选。
std::vector<PrecisionRuleView> LoadPrecisionRuleViews(const fs::path& local_app_data);
// 按 precisionRules 下标批量删除精确规则；下标必须属于当前方案。
std::size_t DeletePrecisionRules(const fs::path& local_app_data,
                                 const std::vector<std::size_t>& indexes);
}
