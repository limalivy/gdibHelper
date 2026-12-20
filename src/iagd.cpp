#include "iagd.h"

#include <winsqlite/winsqlite3.h>

#include <fstream>
#include <memory>

namespace helper {
namespace {
class IasReader {
public:
    explicit IasReader(const fs::path& source) : stream_(source, std::ios::binary) {
        if (!stream_) {
            throw Error{L"无法打开 IAGD 存档：" + source.wstring()};
        }
    }

    template <typename T>
    T Number() {
        T value{};
        Read(reinterpret_cast<char*>(&value), sizeof(value));
        return value;
    }

    std::string String() {
        std::string value(Number<std::uint8_t>(), '\0');
        Read(value.data(), value.size());
        return value;
    }

    bool End() { return stream_.peek() == std::char_traits<char>::eof() && stream_.eof() && !stream_.bad(); }

private:
    void Read(char* data, std::size_t size) {
        if (!stream_.read(data, static_cast<std::streamsize>(size))) {
            throw Error{L"IAGD 的 .ias 存档读取失败或已截断。"};
        }
    }

    std::ifstream stream_;
};

void ReadIas(const fs::path& source, const std::function<void(const IagdItem&)>& consume) {
    IasReader input(source);
    const auto version = input.Number<std::uint16_t>();
    const auto count = input.Number<std::int32_t>();
    if (version < 1 || version > 7 || count < 0) {
        throw Error{L"不支持该 .ias 存档版本或记录数（支持版本 1–7）。"};
    }
    for (std::int32_t index = 0; index < count; ++index) {
        IagdItem item;
        item.base = input.String();
        item.prefix = input.String();
        item.suffix = input.String();
        item.modifier = input.String();
        item.transmute = input.String();
        item.seed = input.Number<std::uint32_t>();
        item.materia = input.String();
        item.relic_bonus = input.String();
        item.relic_seed = input.Number<std::uint32_t>();
        item.enchantment = input.String();
        item.unknown = input.Number<std::uint32_t>();
        item.enchantment_seed = input.Number<std::uint32_t>();
        item.materia_combines = input.Number<std::uint16_t>();
        item.count = input.Number<std::uint32_t>();
        const auto hardcore = input.Number<std::uint8_t>();
        if (hardcore > 1) {
            throw Error{L".ias 存档包含无效的普通 / 专家模式标记。"};
        }
        item.hardcore = hardcore != 0;
        input.Number<std::uint8_t>();  // 旧资料片标记
        item.mod = input.String();
        if (version == 1) {
            input.Number<std::uint64_t>();  // 旧 OID
        } else {
            input.String();  // 旧 Azure 分区
            item.cloud_id = input.String();
        }
        if (version >= 3) {
            input.Number<std::uint8_t>();  // IAGD 同步状态
        }
        if (version >= 6) {
            item.ascendant1 = input.String();
            item.ascendant2 = input.String();
            item.seed_rerolls = input.Number<std::uint32_t>();
        }
        if (version >= 7) {
            item.affix_rerolls = input.Number<std::uint32_t>();
        }
        consume(item);
    }
    if (!input.End()) {
        throw Error{L".ias 存档的文件长度与记录数不一致。"};
    }
}

using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Statement Prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* raw = nullptr;
    const auto result = sqlite3_prepare_v2(db, sql, -1, &raw, nullptr);
    Statement statement(raw, sqlite3_finalize);
    if (result != SQLITE_OK) {
        throw Error{L"无法读取 IAGD 装备表（SQLite 错误 " + std::to_wstring(result) + L"）。"};
    }
    return statement;
}

int Column(sqlite3_stmt* statement, const char* name) {
    for (int index = 0; index < sqlite3_column_count(statement); ++index) {
        if (_stricmp(sqlite3_column_name(statement, index), name) == 0) {
            return index;
        }
    }
    return -1;
}

std::string Text(sqlite3_stmt* row, int index) {
    if (index < 0 || sqlite3_column_type(row, index) == SQLITE_NULL) {
        return {};
    }
    if (sqlite3_column_type(row, index) != SQLITE_TEXT) {
        throw Error{L"IAGD 装备表包含无效的文本字段。"};
    }
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(row, index));
    const auto size = sqlite3_column_bytes(row, index);
    if (!text || size > 255) {
        throw Error{L"IAGD 装备表包含盒子无法读取的文本字段，请检查文本是否超过 255 字节。"};
    }
    return {text, static_cast<std::size_t>(size)};
}

std::int64_t Integer(sqlite3_stmt* row, int index, std::int64_t fallback = 0) {
    if (index < 0 || sqlite3_column_type(row, index) == SQLITE_NULL) {
        return fallback;
    }
    if (sqlite3_column_type(row, index) != SQLITE_INTEGER) {
        throw Error{L"IAGD 装备表包含无效的整数。"};
    }
    return sqlite3_column_int64(row, index);
}

std::uint32_t Word(sqlite3_stmt* row, int index, bool allow_signed = false, std::uint32_t fallback = 0) {
    const auto value = Integer(row, index, fallback);
    if (value < (allow_signed ? INT32_MIN : 0) || value > UINT32_MAX) {
        throw Error{L"IAGD 装备表的数值超出盒子支持的范围。"};
    }
    return static_cast<std::uint32_t>(value);
}

void ReadDatabase(const fs::path& source, const std::function<void(const IagdItem&)>& consume) {
    sqlite3* raw = nullptr;
    const auto result = sqlite3_open_v2(source.u8string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw, sqlite3_close);
    if (result != SQLITE_OK) {
        throw Error{L"无法以只读方式打开 IAGD 数据库：" + source.wstring()};
    }
    sqlite3_busy_timeout(database.get(), 2000);
    const auto table = Prepare(database.get(),
        "SELECT 1 FROM sqlite_master WHERE name='PlayerItem' COLLATE NOCASE AND type='table'");
    if (sqlite3_step(table.get()) != SQLITE_ROW) {
        throw Error{L"数据库中没有可用的 IAGD PlayerItem 装备表。"};
    }

    const auto statement = Prepare(database.get(), "SELECT * FROM PlayerItem");
    auto* row = statement.get();
    struct TextField { const char* name; std::string IagdItem::*member; };
    constexpr TextField texts[] = {
        {"BaseRecord", &IagdItem::base}, {"PrefixRecord", &IagdItem::prefix}, {"SuffixRecord", &IagdItem::suffix},
        {"ModifierRecord", &IagdItem::modifier}, {"TransmuteRecord", &IagdItem::transmute},
        {"MateriaRecord", &IagdItem::materia}, {"RelicCompletionBonusRecord", &IagdItem::relic_bonus},
        {"EnchantmentRecord", &IagdItem::enchantment}, {"AscendantAffixNameRecord", &IagdItem::ascendant1},
        {"AscendantAffix2hNameRecord", &IagdItem::ascendant2}, {"Mod", &IagdItem::mod}, {"CloudId", &IagdItem::cloud_id}
    };
    struct WordField { const char* name; std::uint32_t IagdItem::*member; bool allow_signed; };
    constexpr WordField words[] = {
        {"Seed", &IagdItem::seed, true}, {"RelicSeed", &IagdItem::relic_seed, true},
        {"EnchantmentSeed", &IagdItem::enchantment_seed, true}, {"UNKNOWN", &IagdItem::unknown, true},
        {"RerollsUsed", &IagdItem::seed_rerolls, false}, {"AffixRerollsUsed", &IagdItem::affix_rerolls, false},
        {"MateriaCombines", &IagdItem::materia_combines, false}, {"PrefixRarity", &IagdItem::prefix_rarity, false}
    };
    int text_columns[std::size(texts)]{};
    int word_columns[std::size(words)]{};
    for (std::size_t index = 0; index < std::size(texts); ++index) {
        text_columns[index] = Column(row, texts[index].name);
    }
    for (std::size_t index = 0; index < std::size(words); ++index) {
        word_columns[index] = Column(row, words[index].name);
    }
    const auto count = Column(row, "StackCount");
    const auto hardcore = Column(row, "IsHardcore");
    const auto time = Column(row, "created_at");
    if (text_columns[0] < 0 || word_columns[0] < 0 || count < 0 || hardcore < 0) {
        throw Error{L"IAGD 装备表缺少基础记录、种子、数量或模式字段。"};
    }

    int step = 0;
    while ((step = sqlite3_step(row)) == SQLITE_ROW) {
        IagdItem item;
        item.count = Word(row, count, false, 1);
        if (item.count != 0) {
            for (std::size_t index = 0; index < std::size(texts); ++index) {
                item.*texts[index].member = Text(row, text_columns[index]);
            }
            for (std::size_t index = 0; index < std::size(words); ++index) {
                item.*words[index].member = Word(row, word_columns[index], words[index].allow_signed);
            }
            const auto mode = Integer(row, hardcore);
            const auto created_at = Integer(row, time);
            if ((mode != 0 && mode != 1) || created_at < 0) {
                throw Error{L"IAGD 装备表包含无效的装备模式或时间。"};
            }
            item.hardcore = mode != 0;
            item.created_at = static_cast<std::uint64_t>(created_at);
        }
        consume(item);
    }
    if (step != SQLITE_DONE) {
        throw Error{L"读取 IAGD 数据库时中断（SQLite 错误 " + std::to_wstring(step) + L"）。请退出 IAGD 后重试。"};
    }
}
}

fs::path FindIagdDatabase(const fs::path& data_directory) {
    std::error_code error;
    for (const auto* name : {L"userdata.db", L"userdata-test.db"}) {
        const auto candidate = data_directory / name;
        if (fs::is_regular_file(candidate, error)) {
            return candidate;
        }
    }
    return {};
}

void ReadIagdItems(const fs::path& source, const std::function<void(const IagdItem&)>& consume) {
    if (_wcsicmp(source.extension().c_str(), L".ias") == 0) {
        ReadIas(source, consume);
    } else if (_wcsicmp(source.extension().c_str(), L".db") == 0) {
        ReadDatabase(source, consume);
    } else {
        throw Error{L"请选择 IAGD 的 .db 数据库或 .ias 导出文件。"};
    }
}
}
