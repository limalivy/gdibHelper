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
constexpr std::size_t kMaxTiers = 2048;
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

Bytes ReadRules(const fs::path& root) {
    const auto directory = GdibDirectory(root);
    const auto path = directory / kRulesFile;
    if (!ExistingDirectory(directory) || !ExistingFile(path)) return {};
    auto bytes = ReadFile(path, kMaxRulesSize);
    // 空快照只代表文件不存在，不能将零字节文件当作首次导入。
    if (bytes.empty()) throw Error{L"过滤规则文件为空，请先检查原配置。"};
    return bytes;
}

void CheckOriginal(const fs::path& root, const Bytes& original) {
    if (ReadRules(root) != original)
        throw Error{L"过滤配置或当前方案已经改变，未写入。请刷新列表后重试。"};
}

Bytes SerializeRules(const Json& rules) {
    auto text = rules.dump(2) + "\n";
    if (text.size() > kMaxRulesSize) text = rules.dump();
    if (text.size() > kMaxRulesSize) throw Error{L"保存后过滤配置将超过 16 MiB，已保留原文件。"};
    Bytes bytes(text.begin(), text.end());
    ValidateFilterRules(bytes);
    return bytes;
}

// 调用者持有 OperationLock。用户确认和网络访问都在锁外完成。
void SaveRulesFile(const fs::path& root, const Bytes& original, const Bytes& output) {
    const auto directory = GdibDirectory(root);
    StagedFile staged(directory);
    staged.Write(output);
    RequireGameClosed();
    CheckOriginal(root, original);
    if (!staged.MoveTo(directory / kRulesFile, !original.empty())) {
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

// 新规则只生成无条件或单个指定词缀。按实际参与匹配的字段比较，不比较无关的数值和名称缓存。
bool SameConditions(const Json& existing, const Json& incoming) {
    if (existing.size() != incoming.size()) return false;
    if (existing.empty()) return true;
    const auto& a = existing.front();
    const auto& b = incoming.front();
    return StringField(a, "kind") == "affix" &&
           StringField(a, "affixSlot") == StringField(b, "affixSlot") &&
           a.value("allTiers", true) == b.value("allTiers", true) &&
           a.contains("affixPaths") && StringArray(a["affixPaths"]) == StringArray(b["affixPaths"]);
}

bool SameAction(const Json& action) {
    if (StringField(action, "visibility") != "show") return false;
    for (const auto* field : {"beam", "minimap", "sound"}) {
        if (action.contains(field) && StringField(action, field) != "keep") return false;
    }
    return true;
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
        std::string style;
        std::string slot;
        int kind = -1;
        int grade = -1;
        int level = 0;
        bool found = false;
    };

    explicit Codex(const fs::path& path) {
        const auto utf8 = path.u8string();
        if (sqlite3_open_v2(utf8.c_str(), &database_, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            Close();
            throw Error{L"无法打开盒子的图鉴缓存（codex.db）。请先启动一次盒子并等待图鉴缓存生成。"};
        }
        sqlite3_busy_timeout(database_, 2000);
        sqlite3_stmt* meta = nullptr;
        const bool valid = sqlite3_exec(database_, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK &&
            sqlite3_prepare_v2(database_, "SELECT version,stamp FROM meta", -1, &meta, nullptr) == SQLITE_OK &&
            sqlite3_step(meta) == SQLITE_ROW && sqlite3_column_int(meta, 0) == 11;
        if (valid) stamp = ColumnText(meta, 1);
        const bool single = valid && sqlite3_step(meta) == SQLITE_DONE;
        sqlite3_finalize(meta);
        const auto lang = stamp.find('|');
        const auto end = lang == std::string::npos ? lang : stamp.find('|', lang + 1);
        if (!single || end == std::string::npos || end == lang + 1 || stamp.find('|', end + 1) == std::string::npos ||
            sqlite3_prepare_v2(database_, "SELECT name,family,style,slot,kind,grade,lv FROM entry WHERE path=?",
                               -1, &entry_, nullptr) != SQLITE_OK ||
            sqlite3_prepare_v2(database_, "SELECT path FROM entry WHERE family=? AND kind<>0 ORDER BY lv,itemLv,path",
                               -1, &tiers_, nullptr) != SQLITE_OK) {
            Close();
            throw Error{L"图鉴缓存版本或来源不兼容。请在盒子图鉴页重建索引（需要版本 11）。"};
        }
    }

    std::string stamp;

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
        result.style = ColumnText(entry_, 2);
        result.slot = ColumnText(entry_, 3);
        result.kind = sqlite3_column_int(entry_, 4);
        result.grade = sqlite3_column_int(entry_, 5);
        result.level = sqlite3_column_int(entry_, 6);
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
            auto path = Canonical(ColumnText(tiers_, 0));
            if (path.empty() || path.size() > 512 || result.size() >= kMaxTiers)
                throw Error{L"图鉴中的词缀档位数据异常，请重建图鉴。"};
            result.push_back(std::move(path));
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

std::string DisplayName(const Codex::Entry& entry, const std::string& fallback) {
    const auto& name = entry.name.empty() ? fallback : entry.name;
    return entry.style.empty() ? name : entry.style + " " + name;
}

Json AffixCondition(Codex& codex, const std::string& slot, const std::string& raw_path) {
    const auto path = Canonical(raw_path);
    const auto entry = codex.Find(path);
    const bool correctSlot = (slot == "prefix" && (entry.kind == 1 || entry.kind == 3)) ||
                             (slot == "suffix" && (entry.kind == 2 || entry.kind == 4)) ||
                             (slot == "ascendant" && entry.kind == 5);
    if (!entry.found || !correctSlot) return nullptr;
    auto paths = codex.Tiers(entry.family);
    if (paths.empty()) paths.push_back(path);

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

bool IsRelic(const std::string& path, const Codex::Entry& entry) {
    // 版本 11 的图鉴将 ItemArtifact 单独标成“圣物”，不受游戏地面装备过滤。
    return entry.slot == "圣物" || path.find("/artifacts/") != std::string::npos;
}

// 导入和列表标识共用同一选择顺序。基础版与 upgraded 同时存在时，只标出配方所需的蓝装。
std::string OriginalBase(Codex& codex, const std::string& relative) {
    for (const auto root : {kUpgradedPrefix, kItemsPrefix}) {
        const auto path = std::string(root) + relative;
        const auto entry = codex.Find(path);
        if (entry.found && entry.kind == 0 && entry.grade == 3 && !IsRelic(path, entry)) return path;
    }
    return {};
}

void Skip(BdImportSummary& summary, std::string description) {
    ++summary.unresolved;
    summary.skipped.push_back(std::move(description));
}

std::vector<Json> BuildRules(const std::vector<BuildEquipment>& equipment, const std::string& remark,
                             Codex& codex, BdImportSummary& summary) {
    std::vector<Json> rules;
    summary.equipment = equipment.size();
    for (const auto& item : equipment) {
        const auto base = Canonical(item.item);
        const auto entry = codex.Find(base);
        if (item.slot == "relic" || IsRelic(base, entry)) {
            ++summary.relics;
            continue;
        }
        if (!entry.found || entry.kind != 0) {
            Skip(summary, item.slot + " 未找到底材 " + base);
            continue;
        }
        const auto name = DisplayName(entry, base);
        // 先核对全部指定词缀，避免异常输入被降级为无条件规则。紫装按约定只匹配底材。
        Json prefix, suffix, ascendant;
        if (!item.prefix.empty()) prefix = AffixCondition(codex, "prefix", item.prefix);
        if (!item.suffix.empty()) suffix = AffixCondition(codex, "suffix", item.suffix);
        if (!item.ascendedAffix.empty()) ascendant = AffixCondition(codex, "ascendant", item.ascendedAffix);
        if ((!item.prefix.empty() && prefix.is_null()) || (!item.suffix.empty() && suffix.is_null()) ||
            (!item.ascendedAffix.empty() && ascendant.is_null())) {
            Skip(summary, item.slot + " 词缀缺失或槽位不符 " + name);
            continue;
        }
        if (entry.grade == 4 || (prefix.is_null() && suffix.is_null() && ascendant.is_null())) {
            rules.push_back(MakeRule(remark, name, base, Json::array()));
        } else {
            for (const auto* condition : {&prefix, &suffix, &ascendant}) {
                if (!condition->is_null()) rules.push_back(MakeRule(remark, name, base, Json::array({*condition})));
            }
        }
        if (base.rfind(kAwakenedPrefix, 0) != 0) continue;
        const auto relative = base.substr(kAwakenedPrefix.size());
        const auto path = OriginalBase(codex, relative);
        if (path.empty()) Skip(summary, "未找到觉醒装备的原版蓝装 " + name);
        else rules.push_back(MakeRule(remark, DisplayName(codex.Find(path), path), path, Json::array()));
    }
    return rules;
}

std::vector<std::string> Targets(const Json& rule) {
    std::vector<std::string> paths;
    if (rule.contains("targetBaseRecords")) paths = StringArray(rule["targetBaseRecords"]);
    const auto primary = Canonical(StringField(rule, "primaryBaseRecord"));
    if (paths.empty() && !primary.empty()) paths.push_back(primary);
    return paths;
}

void RecordId(std::vector<std::uint64_t>& ids, std::uint64_t id) {
    if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
}

// GDIB 先查首条路径所属的族，再回退到旧版保存的族名。比较集合时不能改变首路径。
std::string Family(Codex& codex, const std::string& path, const Json& rule, const char* fallback) {
    const auto family = codex.Find(path).family;
    return family.empty() ? StringField(rule, fallback) : family;
}

// 只排除能确定互斥的同槽位条件。隐藏规则还可能要求另一槽或数值属性，保留潜在冲突提示。
bool MayOverlap(const Json& existing, const Json& incoming, Codex& codex) {
    if (incoming.empty()) return true;
    const auto& target = incoming.front();
    const auto paths = StringArray(target["affixPaths"]);
    for (const auto& cond : existing) {
        if (StringField(cond, "kind") != "affix" ||
            StringField(cond, "affixSlot") != StringField(target, "affixSlot") ||
            !cond.contains("affixPaths")) continue;
        const auto other = StringArray(cond["affixPaths"]);
        if (std::any_of(other.begin(), other.end(), [&](const auto& path) {
                return std::binary_search(paths.begin(), paths.end(), path);
            })) continue;
        if (!cond.value("allTiers", true)) return false;
        const auto& raw = cond["affixPaths"];
        const auto anchor = raw.empty() ? std::string{} : Canonical(raw.front().get<std::string>());
        const auto family = Family(codex, anchor, cond, "affixFamily");
        if (family.empty() || family != codex.Find(paths.front()).family) return false;
    }
    return true;
}

bool AlreadyPresent(const Json& precision, const Json& incoming, Codex& codex, BdImportSummary& summary) {
    const auto base = StringField(incoming, "primaryBaseRecord");
    const auto family = codex.Find(base).family;
    for (const auto& old : precision) {
        const auto targets = Targets(old);
        const bool all = old.value("allTiers", false);
        auto primary = Canonical(StringField(old, "primaryBaseRecord"));
        if (primary.empty() && !targets.empty()) primary = Canonical(old["targetBaseRecords"].front().get<std::string>());
        if (std::find(targets.begin(), targets.end(), base) == targets.end() &&
            !(all && !family.empty() && Family(codex, primary, old, "baseFamily") == family)) continue;

        const auto id = UIntField(old, "id", 0);
        const auto& conditions = old["conditions"];
        const auto& requested = incoming["conditions"];
        const bool same = SameConditions(conditions, requested);
        if (!old.at("enabled").get<bool>()) {
            if (same) RecordId(summary.disabled, id);
            continue;
        }
        const auto& action = old["action"];
        if (!SameAction(action)) {
            if (MayOverlap(conditions, requested, codex)) {
                auto& ids = StringField(action, "visibility") == "hide" ? summary.conflicts : summary.otherActions;
                RecordId(ids, id);
            }
            continue;
        }
        if (same) {
            if (!all && targets.size() == 1 && primary == base &&
                StringField(old, "name") == StringField(incoming, "name")) return true;
            RecordId(summary.covered, id);
        } else if (conditions.empty()) {
            RecordId(summary.covered, id);
        }
        if (!same && conditions.size() == 1 && requested.size() == 1 &&
            StringField(conditions.front(), "kind") == "affix" &&
            StringField(conditions.front(), "affixSlot") == StringField(requested.front(), "affixSlot") &&
            MayOverlap(conditions, requested, codex)) RecordId(summary.changedTiers, id);
    }
    return false;
}

void CheckCatalog(const Codex& codex, const std::string& stamp) {
    if (codex.stamp.front() != '|')
        throw Error{L"当前图鉴来自 Mod。请在盒子图鉴页切回“原版及资料片”并重建索引。"};
    if (stamp != codex.stamp)
        throw Error{L"图鉴来源已经改变，未写入。请重试。"};
}
}

BdImportPlan PrepareGrimToolsImport(const fs::path& root, const PrecisionRuleList& list,
                                    const std::string& remark, const std::function<Bytes()>& fetch) {
    RequireGameClosed();
    if (remark.size() > 127) throw Error{L"备注超过盒子可编辑的 127 个 UTF-8 字节，请缩短备注。"};
    CheckOriginal(root, list.original);
    const auto path = GdibDirectory(root) / kCodexFile;
    if (!ExistingFile(path))
        throw Error{L"未找到 codex.db。请在游戏中按 F8 打开图鉴，等待索引生成后退出游戏。"};
    BdImportPlan plan;
    {
        Codex codex(path);
        plan.catalogStamp = codex.stamp;
        CheckCatalog(codex, plan.catalogStamp);
    }
    const auto equipment = ParseGrimToolsBuildData(fetch());
    if (equipment.empty()) throw Error{L"该 BD 中没有可导入的装备。"};
    CheckOriginal(root, list.original);
    auto rules = list.original.empty() ? DefaultRules() : ParseRulesJson(list.original);
    auto* profile = ActiveProfile(rules);
    if (StringField(*profile, "id") != list.profileId) throw Error{L"方案已经改变，请刷新列表。"};
    auto& precision = (*profile)["precisionRules"];
    Codex codex(path);
    CheckCatalog(codex, plan.catalogStamp);
    auto next_id = NextRuleId(rules);
    auto& summary = plan.summary;
    auto generated = BuildRules(equipment, remark, codex, summary);
    for (auto& rule : generated) {
        if (AlreadyPresent(precision, rule, codex, summary)) {
            ++summary.duplicates;
            continue;
        }
        if (next_id >= kMaxRuleId) throw Error{L"可分配的过滤规则编号不足，未写入。"};
        rule["id"] = next_id++;
        precision.push_back(std::move(rule));
        ++summary.added;
    }
    if (summary.added != 0) {
        rules["nextRuleId"] = next_id;
        plan.original = list.original;
        plan.output = SerializeRules(rules);
    }
    return plan;
}

void ApplyGrimToolsImport(const fs::path& root, const BdImportPlan& plan) {
    if (plan.output.empty()) return;
    const OperationLock operation;
    RequireGameClosed();
    CheckOriginal(root, plan.original);
    Codex codex(GdibDirectory(root) / kCodexFile);
    CheckCatalog(codex, plan.catalogStamp);
    ValidateFilterRules(plan.output);
    SaveRulesFile(root, plan.original, plan.output);
}

PrecisionRuleList LoadPrecisionRules(const fs::path& root) {
    PrecisionRuleList list;
    list.original = ReadRules(root);
    if (!list.original.empty()) ValidateFilterRules(list.original);
    auto rules = list.original.empty() ? DefaultRules() : ParseRulesJson(list.original);
    auto* profile = ActiveProfile(rules);
    list.profileId = StringField(*profile, "id");
    list.profileName = StringField(*profile, "name");
    list.enabled = rules.at("enabled").get<bool>();
    std::optional<Codex> codex;
    try {
        const auto path = GdibDirectory(root) / kCodexFile;
        if (ExistingFile(path)) codex.emplace(path);
        if (codex && codex->stamp.front() != '|') codex.reset();
    } catch (const Error&) {
        // 缓存不可用时仍允许核对路径和删除已有规则。
    }
    for (const auto& rule : (*profile)["precisionRules"]) {
        PrecisionRuleView view;
        view.id = UIntField(rule, "id", 0);
        auto base = Canonical(StringField(rule, "primaryBaseRecord"));
        const auto paths = Targets(rule);
        if (base.empty() && !paths.empty()) base = paths.front();
        auto entry = codex ? codex->Find(base) : Codex::Entry{};
        view.baseName = DisplayName(entry, StringField(rule, "baseName"));
        if (view.baseName.empty()) view.baseName = base.empty() ? "未知装备" : base;
        if (base.rfind(kAwakenedPrefix, 0) == 0) view.baseName = "[觉醒版] " + view.baseName;
        else if (codex && entry.grade == 3 && base.rfind(kItemsPrefix, 0) == 0) {
            const auto start = base.rfind(kUpgradedPrefix, 0) == 0 ? kUpgradedPrefix.size() : kItemsPrefix.size();
            const auto relative = base.substr(start);
            if (codex->Find(std::string(kAwakenedPrefix) + relative).found && OriginalBase(*codex, relative) == base)
                view.baseName = "[原版] " + view.baseName;
        }
        if (entry.level > 0) view.baseName += " Lv" + std::to_string(entry.level);
        for (const auto& path : paths) {
            if (!view.targets.empty()) view.targets += " | ";
            view.targets += path;
        }
        const auto vis = StringField(rule["action"], "visibility");
        view.status = "#" + std::to_string(view.id) + (rule["enabled"].get<bool>() ? " " : " 已停用 ");
        view.status += vis == "hide" ? "隐藏" : vis == "show" ? "显示" : "原版";
        view.status += rule.value("allTiers", false) ? " 全档" : " " + std::to_string(paths.size()) + "档";
        view.remark = StringField(rule, "name");
        for (const auto& condition : rule["conditions"]) {
            if (!view.affixes.empty()) view.affixes += " 且 ";
            view.affixes += ConditionSummary(condition);
        }
        if (view.affixes.empty()) view.affixes = "无词缀要求";
        list.rules.push_back(std::move(view));
    }
    return list;
}

std::size_t DeletePrecisionRules(const fs::path& root, const PrecisionRuleList& list,
                                 const std::vector<std::uint64_t>& ids) {
    if (ids.empty()) return 0;
    const OperationLock operation;
    RequireGameClosed();
    CheckOriginal(root, list.original);
    auto rules = ParseRulesJson(list.original);
    auto* profile = ActiveProfile(rules);
    if (StringField(*profile, "id") != list.profileId) throw Error{L"方案已经改变，请刷新列表。"};
    auto& precision = (*profile)["precisionRules"];
    std::set<std::uint64_t> selected(ids.begin(), ids.end());
    auto end = std::remove_if(precision.begin(), precision.end(), [&](const auto& rule) {
        return selected.count(UIntField(rule, "id", 0)) != 0;
    });
    if (static_cast<std::size_t>(precision.end() - end) != selected.size())
        throw Error{L"要删除的精确规则已不存在，请刷新列表后重试。"};
    precision.erase(end, precision.end());
    SaveRulesFile(root, list.original, SerializeRules(rules));
    return selected.size();
}
}
