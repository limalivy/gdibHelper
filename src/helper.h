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
    std::string ascendedAffix;  // 飞升词缀 DBR，可为空
};

// 从完整链接或短码中提取 BD 短码；格式错误时抛出 Error。
std::string GrimToolsIdFromInput(std::wstring_view input);
// 解析 get_build_data.php 的响应，只保留带底材的装备条目。
std::vector<BuildEquipment> ParseGrimToolsBuildData(const Bytes& data);
inline constexpr std::size_t kMaxBuildDataSize = 8 * 1024 * 1024;
inline constexpr std::size_t kMaxRulesSize = 16 * 1024 * 1024;
inline constexpr std::uint64_t kMaxRuleId = (1ULL << 53) - 1;
struct GrimToolsChallenge : Error {};
std::wstring GrimToolsDataUrl(const std::string& id);
// 沿用 Windows 网络设置。仅当服务器明确要求浏览器验证时才切换到交互流程。
Bytes FetchGrimToolsBuildData(const std::string& id, const std::function<bool()>& cancelled = {});
void CheckGrimToolsResponse(unsigned status, const Bytes& data, std::wstring_view mitigation = {});

void ValidateFilterRules(const Bytes& bytes);

struct PrecisionRuleView {
    std::uint64_t id = 0;
    std::string status;
    std::string targets;
    std::string baseName;   // UTF-8，装备名
    std::string affixes;    // UTF-8，词缀要求摘要
    std::string remark;     // UTF-8，备注
};

struct PrecisionRuleList {
    Bytes original;
    std::string profileId;
    std::string profileName;
    bool enabled = false;
    std::vector<PrecisionRuleView> rules;
};

struct BdImportSummary {
    std::size_t equipment = 0;
    std::size_t added = 0;
    std::size_t duplicates = 0;
    std::size_t relics = 0;
    std::size_t unresolved = 0;
    std::vector<std::uint64_t> conflicts;
    std::vector<std::uint64_t> otherActions;
    std::vector<std::uint64_t> disabled;
    std::vector<std::uint64_t> covered;
    std::vector<std::uint64_t> changedTiers;
    std::vector<std::string> skipped;
};

struct BdImportPlan {
    BdImportSummary summary;
    std::string catalogStamp;
    Bytes original;
    Bytes output;
};

// 在后台只生成待确认的修改。提交时在操作锁内再次检查文件及图鉴来源。
PrecisionRuleList LoadPrecisionRules(const fs::path& local_app_data);
BdImportPlan PrepareGrimToolsImport(const fs::path& local_app_data, const PrecisionRuleList& list,
                                    const std::string& remark, const std::function<Bytes()>& fetch);
void ApplyGrimToolsImport(const fs::path& local_app_data, const BdImportPlan& plan);
std::size_t DeletePrecisionRules(const fs::path& local_app_data,
                                 const PrecisionRuleList& list, const std::vector<std::uint64_t>& ids);
}
