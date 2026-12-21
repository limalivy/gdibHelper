#include "file_ops.h"

#include <nlohmann/json.hpp>

#include <unordered_set>

namespace helper {
namespace {
constexpr auto kRulesFile = L"filter_rules.json";
using Json = nlohmann::json;

[[noreturn]] void InvalidRules() {
    throw Error{L"过滤规则文件格式无效。请使用盒子助手导出的过滤规则 JSON 文件。"};
}

void CheckPaths(const Json& object, const char* field) {
    const auto it = object.find(field);
    if (it == object.end()) return;
    if (!it->is_array()) InvalidRules();
    for (const auto& path : *it) {
        if (!path.is_string() || path.get_ref<const std::string&>().empty()) InvalidRules();
    }
}

void CheckConditions(const Json& rule, bool precision, const std::wstring& location) {
    const auto conditions = rule.find("conditions");
    if (!precision && conditions == rule.end()) return;
    if (conditions == rule.end() || !conditions->is_array()) InvalidRules();
    for (const auto& condition : *conditions) {
        if (!condition.is_object()) InvalidRules();
        const auto kind = condition.value("kind", std::string{});
        if (kind != "affix" && kind != "affix_stat" && !(precision && kind == "item_stat")) {
            throw Error{location + L" 的条件类型不受当前盒子支持。"};
        }
        const auto slot = condition.value("affixSlot", "any");
        if (slot != "any" && slot != "prefix" && slot != "suffix" && slot != "ascendant") InvalidRules();
        if (condition.contains("allTiers") && !condition.at("allTiers").is_boolean()) InvalidRules();
        CheckPaths(condition, "affixPaths");
    }
}

void CheckRules(const Bytes& bytes) {
    if (bytes.size() > kMaxRulesSize) throw Error{L"过滤配置超过 16 MiB，已保留原文件。"};
    try {
        const auto root = Json::parse(bytes, [](int depth, Json::parse_event_t, Json&) {
            if (depth > 32) {
                InvalidRules();
            }
            return true;
        });
        const auto& version = root.at("schemaVersion");
        const auto& profiles = root.at("profiles");
        const auto active = root.at("activeProfileId").get<std::string>();
        if (!version.is_number_unsigned() || version != 1) {
            throw Error{L"此过滤规则版本与当前助手不兼容（支持 schemaVersion 1）。"};
        }
        if (!root.at("enabled").is_boolean() || !root.at("nextRuleId").is_number_unsigned() ||
            !profiles.is_array() || profiles.empty()) {
            InvalidRules();
        }
        if (root.at("nextRuleId") == 0 || root.at("nextRuleId") > kMaxRuleId) InvalidRules();
        std::unordered_set<std::string> ids;
        std::unordered_set<std::uint64_t> rule_ids;
        for (const auto& profile : profiles) {
            const auto id = profile.at("id").get<std::string>();
            if (id.empty() || !ids.insert(id).second || !profile.at("name").is_string() ||
                !profile.at("fallback").is_string()) {
                InvalidRules();
            }
            for (const char* list : {"generalRules", "precisionRules"}) {
                const auto& rules = profile.at(list);
                if (!rules.is_array()) {
                    InvalidRules();
                }
                for (const auto& rule : rules) {
                    if (!rule.at("id").is_number_unsigned() || !rule.at("enabled").is_boolean() ||
                        !rule.at("action").is_object()) {
                        InvalidRules();
                    }
                    const auto number = rule.at("id").get<std::uint64_t>();
                    if (!number || number >= kMaxRuleId || !rule_ids.insert(number).second) {
                        throw Error{L"规则编号无效、超出范围或重复，已保留原配置。"};
                    }
                    const bool precision = std::string_view(list) == "precisionRules";
                    if (precision) {
                        CheckPaths(rule, "targetBaseRecords");
                        if (rule.contains("allTiers") && !rule.at("allTiers").is_boolean()) InvalidRules();
                    }
                    CheckConditions(rule, precision, L"方案 " + fs::u8path(id).wstring() +
                                    L" 中规则 #" + std::to_wstring(number));
                }
            }
        }
        if (ids.count(active) == 0) {
            InvalidRules();
        }
    } catch (const Json::exception&) {
        InvalidRules();
    }
}
}

void ValidateFilterRules(const Bytes& bytes) { CheckRules(bytes); }

void ExportFilterRules(const fs::path& destination, const fs::path& local_app_data) {
    const OperationLock operation;
    const auto directory = GdibDirectory(local_app_data);
    const auto source = directory / kRulesFile;
    if (!ExistingDirectory(directory) || !ExistingFile(source)) {
        throw Error{L"没有已保存的过滤规则。请先在盒子中设置并保存规则。"};
    }
    const auto output = fs::absolute(destination);
    if (_wcsicmp(output.extension().c_str(), L".json") != 0) {
        throw Error{L"请使用 .json 作为过滤规则导出文件的扩展名。"};
    }
    const bool replace = ExistingFile(output);
    if (replace && fs::equivalent(source, output)) {
        throw Error{L"导出文件不能覆盖盒子正在使用的过滤配置，请选择其他位置。"};
    }
    const auto bytes = ReadFile(source, kMaxRulesSize);
    CheckRules(bytes);
    StagedFile exported(output.parent_path());
    exported.Write(bytes);
    if (!exported.MoveTo(output, replace)) {
        throw Error{WithWinError(L"无法写入导出的过滤规则。", GetLastError())};
    }
}

RuleImportResult ImportFilterRules(const fs::path& source, const fs::path& local_app_data,
                                   const std::function<bool(bool replace)>& confirm) {
    const OperationLock operation;
    RequireGameClosed();
    const auto bytes = ReadFile(source, kMaxRulesSize);
    CheckRules(bytes);

    const auto directory = GdibDirectory(local_app_data);
    const auto destination = directory / kRulesFile;
    const bool replace = ExistingDirectory(directory) && ExistingFile(destination);
    if (replace && fs::equivalent(source, destination)) {
        return RuleImportResult::unchanged;
    }
    if (!confirm || !confirm(replace)) return RuleImportResult::cancelled;

    // 确认窗口可能长时间打开。重新检查游戏和目标目录，只写入已校验的内容。
    RequireGameClosed();
    if (!ExistingDirectory(directory)) fs::create_directory(directory);
    StagedFile imported(directory);
    imported.Write(bytes);
    if (!imported.MoveTo(destination, replace && ExistingFile(destination))) {
        throw Error{WithWinError(L"无法替换盒子的过滤规则。", GetLastError())};
    }
    return RuleImportResult::imported;
}
}
