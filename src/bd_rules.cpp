#include "helper.h"
#include "file_ops.h"

#include <winsqlite/winsqlite3.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace helper {
namespace {
constexpr auto kRulesFile = L"filter_rules.json";
constexpr auto kCodexFile = L"codex.db";
constexpr std::size_t kMaxRulesSize = 16 * 1024 * 1024;
constexpr std::string_view kItemsPrefix = "records/items/";
constexpr std::string_view kUpgradedPrefix = "records/items/upgraded/";
constexpr std::string_view kAwakenedPrefix = "records/items/awakened/";
using Json = nlohmann::ordered_json;

std::string_view TrimAscii(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                              value.front() == '\n')) {
        value.remove_prefix(1);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                              value.back() == '\n')) {
        value.remove_suffix(1);
    }
    return value;
}

std::string Canonical(std::string_view raw) {
    raw = TrimAscii(raw);
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/' && !out.empty() && out.back() == '/') continue;
        out.push_back(c);
    }
    while (!out.empty() && out.front() == '/') out.erase(out.begin());
    return out;
}

std::string StringField(const Json& object, const char* key) {
    if (!object.is_object()) return {};
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

std::uint64_t UIntField(const Json& object, const char* key, std::uint64_t fallback) {
    if (!object.is_object()) return fallback;
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_unsigned()) return fallback;
    return it->get<std::uint64_t>();
}

Json DefaultRules() {
    Json root = Json::object();
    root["schemaVersion"] = 1;
    root["enabled"] = false;
    root["activeProfileId"] = "default";
    root["nextRuleId"] = 1;
    Json profile = Json::object();
    profile["id"] = "default";
    profile["name"] = "默认方案";
    profile["fallback"] = "vanilla";
    profile["precisionRules"] = Json::array();
    profile["generalRules"] = Json::array();
    root["profiles"] = Json::array();
    root["profiles"].push_back(std::move(profile));
    return root;
}

Json ParseRulesJson(const Bytes& bytes) {
    try {
        return Json::parse(bytes, [](int depth, Json::parse_event_t, Json&) {
            if (depth > 32) {
                throw Error{L"过滤规则文件嵌套过深。"};
            }
            return true;
        });
    } catch (const Json::exception&) {
        throw Error{L"过滤规则文件格式无效。"};
    }
}

Json LoadRulesFile(const fs::path& local_app_data, bool allow_missing) {
    const auto path = GdibDirectory(local_app_data) / kRulesFile;
    if (!ExistingFile(path)) {
        if (allow_missing) return DefaultRules();
        throw Error{L"未找到盒子保存的过滤规则文件。"};
    }
    const auto bytes = ReadFile(path, kMaxRulesSize);
    ValidateFilterRules(bytes);
    return ParseRulesJson(bytes);
}

void SaveRulesFile(const fs::path& local_app_data, const Json& rules) {
    const auto directory = GdibDirectory(local_app_data);
    if (!ExistingDirectory(directory)) {
        fs::create_directory(directory);
    }
    const auto text = rules.dump(2) + "\n";
    const Bytes bytes(text.begin(), text.end());
    StagedFile staged(directory);
    staged.Write(bytes);
    if (!staged.MoveTo(directory / kRulesFile, true)) {
        throw Error{WithWinError(L"无法写入盒子的过滤规则。", GetLastError())};
    }
}

Json* ActiveProfile(Json& root) {
    const auto active = StringField(root, "activeProfileId");
    if (root.contains("profiles") && root["profiles"].is_array()) {
        for (auto& profile : root["profiles"]) {
            if (profile.is_object() && StringField(profile, "id") == active) {
                return &profile;
            }
        }
    }
    throw Error{L"过滤规则文件缺少当前生效的方案。"};
}

std::uint64_t NextRuleId(const Json& root) {
    auto next = UIntField(root, "nextRuleId", 1);
    if (next == 0) next = 1;
    const auto bump = [&next](const Json& rules) {
        if (!rules.is_array()) return;
        for (const auto& rule : rules) {
            const auto id = UIntField(rule, "id", 0);
            if (id >= next) next = id + 1;
        }
    };
    if (root.contains("profiles") && root["profiles"].is_array()) {
        for (const auto& profile : root["profiles"]) {
            if (!profile.is_object()) continue;
            if (profile.contains("precisionRules")) bump(profile["precisionRules"]);
            if (profile.contains("generalRules")) bump(profile["generalRules"]);
        }
    }
    return next;
}

std::string SlotLabel(const std::string& slot) {
    if (slot == "prefix") return "前缀";
    if (slot == "suffix") return "后缀";
    if (slot == "ascendant") return "飞升词缀";
    return "词缀";
}

std::string OpLabel(const std::string& op) {
    if (op == "gt" || op == ">") return ">";
    if (op == "ge" || op == ">=") return ">=";
    if (op == "lt" || op == "<") return "<";
    if (op == "le" || op == "<=") return "<=";
    if (op == "eq" || op == "=") return "=";
    if (op == "gt_stash_max") return ">（仓库最大）";
    if (op == "lt_stash_min") return "<（仓库最小）";
    return op.empty() ? ">=" : op;
}

std::vector<std::string> StringArray(const Json& value) {
    std::vector<std::string> result;
    if (!value.is_array()) return result;
    for (const auto& item : value) {
        if (!item.is_string()) continue;
        auto path = Canonical(item.get<std::string>());
        if (!path.empty()) result.push_back(std::move(path));
    }
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

Json NormalizeCondition(const Json& condition) {
    Json normalized = Json::object();
    if (!condition.is_object()) {
        normalized["raw"] = condition;
        return normalized;
    }
    normalized["kind"] = StringField(condition, "kind");
    normalized["affixSlot"] = StringField(condition, "affixSlot");
    normalized["statId"] = StringField(condition, "statId");
    normalized["op"] = StringField(condition, "op");
    normalized["value"] = condition.contains("value") ? condition["value"] : Json(0);
    normalized["allTiers"] = condition.contains("allTiers") && condition["allTiers"].is_boolean()
                                 ? condition["allTiers"].get<bool>()
                                 : true;
    Json paths = Json::array();
    if (condition.contains("affixPaths")) {
        for (const auto& path : StringArray(condition["affixPaths"])) paths.push_back(path);
    }
    normalized["affixPaths"] = std::move(paths);
    return normalized;
}

std::string Signature(const Json& rule) {
    Json signature = Json::object();
    auto base = Canonical(StringField(rule, "primaryBaseRecord"));
    if (base.empty() && rule.contains("targetBaseRecords")) {
        const auto targets = StringArray(rule["targetBaseRecords"]);
        if (!targets.empty()) base = targets.front();
    }
    signature["base"] = std::move(base);
    signature["name"] = StringField(rule, "name");
    Json conditions = Json::array();
    if (rule.contains("conditions") && rule["conditions"].is_array()) {
        for (const auto& condition : rule["conditions"]) {
            conditions.push_back(NormalizeCondition(condition));
        }
    }
    signature["conditions"] = std::move(conditions);
    return signature.dump();
}

std::string ConditionSummary(const Json& condition) {
    const auto kind = StringField(condition, "kind");
    const auto slot = SlotLabel(StringField(condition, "affixSlot"));
    if (kind == "affix") {
        auto name = StringField(condition, "affixName");
        if (name.empty() && condition.contains("affixPaths")) {
            const auto paths = StringArray(condition["affixPaths"]);
            if (!paths.empty()) name = paths.front();
        }
        if (name.empty()) name = "未命名词缀";
        return slot + "：" + name;
    }
    if (kind == "affix_stat") {
        auto label = StringField(condition, "statLabel");
        if (label.empty()) label = StringField(condition, "statId");
        if (label.empty()) label = "未知属性";
        return slot + " 含属性：" + label;
    }
    if (kind == "item_stat") {
        auto label = StringField(condition, "statLabel");
        if (label.empty()) label = StringField(condition, "statId");
        if (label.empty()) label = "数值属性";
        std::string value = condition.contains("value") ? condition["value"].dump() : "0";
        return label + " " + OpLabel(StringField(condition, "op")) + " " + value;
    }
    return "其它条件";
}

class Codex {
public:
    struct Entry {
        std::string name;
        std::string family;
        bool found = false;
    };

    explicit Codex(const fs::path& path) {
        const auto utf8 = path.u8string();
        if (sqlite3_open_v2(utf8.c_str(), &database_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            Close();
            throw Error{L"无法打开盒子的图鉴缓存（codex.db）。请先启动一次盒子并等待图鉴缓存生成。"};
        }
        sqlite3_busy_timeout(database_, 2000);
        if (sqlite3_prepare_v2(database_, "SELECT name, family FROM entry WHERE path=?", -1, &entry_, nullptr) !=
                SQLITE_OK ||
            sqlite3_prepare_v2(database_, "SELECT path FROM entry WHERE family=? ORDER BY path", -1, &tiers_,
                               nullptr) != SQLITE_OK) {
            Close();
            throw Error{L"盒子图鉴缓存 codex.db 无法读取，请先启动盒子并刷新图鉴缓存。"};
        }
    }

    Codex(const Codex&) = delete;
    Codex& operator=(const Codex&) = delete;
    ~Codex() { Close(); }

    Entry Find(const std::string& path) {
        if (!Reset(entry_)) throw Error{L"读取盒子图鉴缓存失败。"};
        if (sqlite3_bind_text(entry_, 1, path.c_str(), static_cast<int>(path.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            throw Error{L"读取盒子图鉴缓存失败。"};
        }
        const auto rc = sqlite3_step(entry_);
        if (rc == SQLITE_DONE) return {};
        if (rc != SQLITE_ROW) throw Error{L"读取盒子图鉴缓存失败。"};
        Entry result;
        result.found = true;
        result.name = ColumnText(entry_, 0);
        result.family = ColumnText(entry_, 1);
        return result;
    }

    std::vector<std::string> Tiers(const std::string& family) {
        std::vector<std::string> result;
        if (family.empty() || !Reset(tiers_)) return result;
        if (sqlite3_bind_text(tiers_, 1, family.c_str(), static_cast<int>(family.size()), SQLITE_TRANSIENT) !=
            SQLITE_OK) {
            throw Error{L"读取盒子图鉴缓存失败。"};
        }
        for (;;) {
            const auto rc = sqlite3_step(tiers_);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) throw Error{L"读取盒子图鉴缓存失败。"};
            result.push_back(ColumnText(tiers_, 0));
        }
        return result;
    }

private:
    static bool Reset(sqlite3_stmt* statement) {
        if (!statement) return false;
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
        return true;
    }

    static std::string ColumnText(sqlite3_stmt* statement, int column) {
        if (sqlite3_column_type(statement, column) == SQLITE_NULL) return {};
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement, column));
        const auto size = sqlite3_column_bytes(statement, column);
        if (!text || size <= 0) return {};
        return std::string(text, static_cast<std::size_t>(size));
    }

    void Close() {
        if (tiers_) sqlite3_finalize(tiers_);
        if (entry_) sqlite3_finalize(entry_);
        if (database_) sqlite3_close(database_);
        tiers_ = nullptr;
        entry_ = nullptr;
        database_ = nullptr;
    }

    sqlite3* database_ = nullptr;
    sqlite3_stmt* entry_ = nullptr;
    sqlite3_stmt* tiers_ = nullptr;
};

Json AffixCondition(Codex& codex, const std::string& slot, const std::string& raw_path) {
    const auto path = Canonical(raw_path);
    const auto entry = codex.Find(path);
    auto paths = entry.found && !entry.family.empty() ? codex.Tiers(entry.family) : std::vector<std::string>{};
    for (auto& item : paths) item = Canonical(item);
    paths.erase(std::remove_if(paths.begin(), paths.end(), [](const std::string& p) { return p.empty(); }),
                paths.end());
    paths.push_back(path);
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());

    Json condition = Json::object();
    condition["kind"] = "affix";
    condition["statId"] = "";
    condition["statLabel"] = "";
    condition["op"] = "ge";
    condition["value"] = 0;
    condition["affixSlot"] = slot;
    condition["affixName"] = entry.name.empty() ? path : entry.name;
    condition["allTiers"] = true;
    condition["affixPaths"] = Json::array();
    for (const auto& item : paths) condition["affixPaths"].push_back(item);
    return condition;
}

Json MakeRule(const std::string& remark, const std::string& base_name, const std::string& base_path,
              Json conditions) {
    Json rule = Json::object();
    rule["id"] = 0;
    rule["name"] = remark;
    rule["enabled"] = true;
    rule["baseName"] = base_name;
    rule["primaryBaseRecord"] = base_path;
    rule["allTiers"] = false;
    rule["targetBaseRecords"] = Json::array();
    rule["targetBaseRecords"].push_back(base_path);
    rule["conditions"] = std::move(conditions);
    Json action = Json::object();
    action["visibility"] = "show";
    action["beam"] = "keep";
    action["minimap"] = "keep";
    action["sound"] = "keep";
    rule["action"] = std::move(action);
    return rule;
}

void AddAwakenedOriginal(std::vector<Json>& rules, const std::string& base, const std::string& remark,
                         Codex& codex) {
    // 游戏里觉醒配方以 artifactName 指向觉醒装备、reagentBaseBaseName 指向原始蓝装。
    // 助手不读取游戏 ARZ 文件；这里使用相对 DBR 路径规则并查询 GDIB 的 codex.db，
    // 优先取 upgraded/<相对路径>，没有时取 items/<相对路径>，不依赖游戏安装目录。
    if (std::string_view(base).rfind(kAwakenedPrefix, 0) != 0) return;
    const auto relative = std::string_view(base).substr(kAwakenedPrefix.size());
    auto original_path = std::string(kUpgradedPrefix) + std::string(relative);
    auto original = codex.Find(original_path);
    if (!original.found) {
        original_path = std::string(kItemsPrefix) + std::string(relative);
        original = codex.Find(original_path);
    }
    if (!original.found) return;
    rules.push_back(MakeRule(remark, original.name.empty() ? original_path : original.name, original_path,
                             Json::array()));
}

std::vector<Json> BuildRules(const std::vector<BuildEquipment>& equipment, const std::string& remark,
                             Codex& codex, std::size_t& equipment_count) {
    std::vector<Json> rules;
    for (const auto& item : equipment) {
        const auto base = Canonical(item.item);
        if (base.empty()) continue;
        ++equipment_count;
        const auto entry = codex.Find(base);
        const auto base_name = entry.name.empty() ? base : entry.name;
        const auto prefix = Canonical(item.prefix);
        const auto suffix = Canonical(item.suffix);
        if (prefix.empty() && suffix.empty()) {
            rules.push_back(MakeRule(remark, base_name, base, Json::array()));
        } else {
            if (!prefix.empty()) {
                Json conditions = Json::array();
                conditions.push_back(AffixCondition(codex, "prefix", prefix));
                rules.push_back(MakeRule(remark, base_name, base, std::move(conditions)));
            }
            if (!suffix.empty()) {
                Json conditions = Json::array();
                conditions.push_back(AffixCondition(codex, "suffix", suffix));
                rules.push_back(MakeRule(remark, base_name, base, std::move(conditions)));
            }
        }
        AddAwakenedOriginal(rules, base, remark, codex);
    }
    return rules;
}
}

BdImportSummary ImportGrimToolsRules(const fs::path& local_app_data,
                                     const std::vector<BuildEquipment>& equipment,
                                     const std::string& remark) {
    RequireGameClosed();
    const OperationLock operation;
    bool has_item = false;
    for (const auto& item : equipment) {
        if (!Canonical(item.item).empty()) {
            has_item = true;
            break;
        }
    }
    if (!has_item) {
        throw Error{L"该 BD 中没有可导入的装备。"};
    }
    const auto directory = GdibDirectory(local_app_data);
    const auto codex_path = directory / kCodexFile;
    if (!ExistingFile(codex_path)) {
        throw Error{L"未找到盒子的图鉴缓存（codex.db）。请先启动一次盒子并等待图鉴缓存生成后再导入。"};
    }
    Json rules = LoadRulesFile(local_app_data, true);
    auto* profile = ActiveProfile(rules);
    std::set<std::string> seen;
    if (profile->contains("precisionRules") && (*profile)["precisionRules"].is_array()) {
        for (const auto& rule : (*profile)["precisionRules"]) seen.insert(Signature(rule));
    }
    Codex codex(codex_path);
    auto next_id = NextRuleId(rules);
    BdImportSummary summary;
    auto generated = BuildRules(equipment, remark, codex, summary.equipment);
    for (auto& rule : generated) {
        const auto signature = Signature(rule);
        if (!seen.insert(signature).second) {
            ++summary.duplicates;
            continue;
        }
        rule["id"] = next_id++;
        (*profile)["precisionRules"].push_back(std::move(rule));
        ++summary.added;
    }
    if (summary.added != 0) {
        rules["nextRuleId"] = next_id;
        SaveRulesFile(local_app_data, rules);
    }
    return summary;
}

std::vector<PrecisionRuleView> LoadPrecisionRuleViews(const fs::path& local_app_data) {
    std::vector<PrecisionRuleView> views;
    const auto rules_path = GdibDirectory(local_app_data) / kRulesFile;
    if (!ExistingFile(rules_path)) return views;
    auto rules = LoadRulesFile(local_app_data, false);
    auto* profile = ActiveProfile(rules);
    if (!profile->contains("precisionRules") || !(*profile)["precisionRules"].is_array()) {
        throw Error{L"过滤规则文件缺少精确规则列表。"};
    }
    const auto& precision = (*profile)["precisionRules"];
    for (std::size_t index = 0; index < precision.size(); ++index) {
        const auto& rule = precision[index];
        if (!rule.is_object()) continue;
        PrecisionRuleView view;
        view.index = index;
        auto base_record = Canonical(StringField(rule, "primaryBaseRecord"));
        if (base_record.empty() && rule.contains("targetBaseRecords")) {
            const auto targets = StringArray(rule["targetBaseRecords"]);
            if (!targets.empty()) base_record = targets.front();
        }
        view.baseName = StringField(rule, "baseName");
        if (view.baseName.empty()) view.baseName = base_record;
        if (view.baseName.empty()) view.baseName = "未知装备";
        view.remark = StringField(rule, "name");
        if (rule.contains("conditions") && rule["conditions"].is_array()) {
            for (const auto& condition : rule["conditions"]) {
                if (!view.affixes.empty()) view.affixes += " 且 ";
                view.affixes += ConditionSummary(condition);
            }
        }
        if (view.affixes.empty()) view.affixes = "无词缀要求";
        views.push_back(std::move(view));
    }
    return views;
}

std::size_t DeletePrecisionRules(const fs::path& local_app_data, const std::vector<std::size_t>& indexes) {
    if (indexes.empty()) return 0;
    RequireGameClosed();
    const OperationLock operation;
    auto rules = LoadRulesFile(local_app_data, false);
    auto* profile = ActiveProfile(rules);
    if (!profile->contains("precisionRules") || !(*profile)["precisionRules"].is_array()) {
        throw Error{L"过滤规则文件缺少精确规则列表。"};
    }
    auto& precision = (*profile)["precisionRules"];
    auto unique = indexes;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    if (!unique.empty() && unique.back() >= precision.size()) {
        throw Error{L"要删除的精确规则已不存在，请刷新列表后重试。"};
    }
    for (auto it = unique.rbegin(); it != unique.rend(); ++it) {
        precision.erase(*it);
    }
    SaveRulesFile(local_app_data, rules);
    return unique.size();
}
}
