#include "file_ops.h"
#ifdef GDIB_INTEROP_TEST
#include "core/filter_model.h"
#endif

#include <windows.h>
#include <objbase.h>
#include <miniz.h>
#include <nlohmann/json.hpp>
#include <winsqlite/winsqlite3.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <vector>

namespace {
using namespace helper;

void Check(bool condition, const char* description) {
    if (!condition) {
        throw std::runtime_error(description);
    }
}

template <typename Operation>
void Rejected(Operation operation, std::wstring_view reason) {
    try {
        operation();
    } catch (const Error& error) {
        Check(error.message.find(reason) != error.message.npos, "unexpected validation error");
        return;
    }
    throw std::runtime_error("operation should have been rejected");
}

Bytes AsBytes(std::string_view text) { return {text.begin(), text.end()}; }

Bytes Module(std::uint32_t timestamp, std::string_view text = {}) {
    Bytes bytes(512);
    IMAGE_DOS_HEADER dos{};
    dos.e_magic = IMAGE_DOS_SIGNATURE;
    dos.e_lfanew = sizeof(dos);
    IMAGE_NT_HEADERS64 pe{};
    pe.Signature = IMAGE_NT_SIGNATURE;
    pe.FileHeader.Machine = IMAGE_FILE_MACHINE_AMD64;
    pe.FileHeader.Characteristics = IMAGE_FILE_DLL;
    pe.FileHeader.SizeOfOptionalHeader = sizeof(pe.OptionalHeader);
    pe.FileHeader.TimeDateStamp = timestamp;
    pe.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR64_MAGIC;
    std::memcpy(bytes.data(), &dos, sizeof(dos));
    std::memcpy(bytes.data() + dos.e_lfanew, &pe, sizeof(pe));
    std::copy(text.begin(), text.end(), bytes.begin() + 384);
    return bytes;
}

Bytes Archive(std::initializer_list<std::pair<const char*, Bytes>> entries) {
    mz_zip_archive zip{};
    Check(mz_zip_writer_init_heap(&zip, 0, 0) != 0, "initialize test ZIP");
    for (const auto& [name, data] : entries) {
        Check(mz_zip_writer_add_mem(&zip, name, data.data(), data.size(), MZ_DEFAULT_LEVEL) != 0, "write ZIP entry");
    }
    void* buffer = nullptr;
    std::size_t size = 0;
    Check(mz_zip_writer_finalize_heap_archive(&zip, &buffer, &size) != 0, "finalize ZIP");
    const auto* start = static_cast<const std::uint8_t*>(buffer);
    Bytes result(start, start + size);
    mz_free(buffer);
    mz_zip_writer_end(&zip);
    return result;
}

void Write(const fs::path& path, const Bytes& bytes) {
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    stream.close();
    Check(static_cast<bool>(stream), "write test fixture");
}

struct Sandbox {
    fs::path path = fs::temp_directory_path();

    Sandbox() {
        GUID id{};
        wchar_t name[39]{};
        Check(SUCCEEDED(CoCreateGuid(&id)) && StringFromGUID2(id, name, 39) != 0, "name sandbox");
        path /= std::wstring(L"gdibhelper-test-") + name;
        Check(fs::create_directory(path), "create sandbox");
    }
    ~Sandbox() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

Bytes Hex(std::string_view text) {
    Bytes bytes;
    for (std::size_t index = 0; index < text.size(); index += 2) {
        bytes.push_back(static_cast<std::uint8_t>(std::stoi(std::string(text.substr(index, 2)), nullptr, 16)));
    }
    return bytes;
}

template <typename T>
void AddNumber(Bytes& bytes, T value) {
    const auto* start = reinterpret_cast<const std::uint8_t*>(&value);
    bytes.insert(bytes.end(), start, start + sizeof(value));
}

Bytes Ias(std::uint16_t version, std::uint32_t stack = 1) {
    Bytes bytes;
    AddNumber(bytes, version);
    AddNumber<std::uint32_t>(bytes, 1);
    const auto text = [&](std::string_view value) {
        bytes.push_back(static_cast<std::uint8_t>(value.size()));
        bytes.insert(bytes.end(), value.begin(), value.end());
    };
    text("records/items/test/ias.dbr");
    for (int index = 0; index < 4; ++index) {
        text("");
    }
    AddNumber<std::uint32_t>(bytes, 31337);
    text("");
    text("");
    AddNumber<std::uint32_t>(bytes, 0);
    text("");
    AddNumber<std::uint32_t>(bytes, 0);
    AddNumber<std::uint32_t>(bytes, 0);
    AddNumber<std::uint16_t>(bytes, 0);
    AddNumber(bytes, stack);
    bytes.insert(bytes.end(), {0, 0});  // 普通、资料片标记
    text("");
    if (version == 1) {
        AddNumber<std::uint64_t>(bytes, 5);
    } else {
        text("");
        text("fictional-ias-id");
    }
    if (version >= 3) {
        bytes.push_back(0);
    }
    if (version >= 6) {
        text("records/items/test/ascendant.dbr");
        text("");
        AddNumber<std::uint32_t>(bytes, 3);
    }
    if (version == 7) {
        AddNumber<std::uint32_t>(bytes, 4);
    }
    return bytes;
}

void TestMigration(const fs::path& root) {
    const auto app_data = root / L"存档测试";
    const auto gdib = app_data / L"GDIB";
    fs::create_directories(gdib);
    const auto main = gdib / L"items.gsv";
    const auto wal = gdib / L"items.wal";
    // GSV2 中有 id 2 和 4。WAL 删除 4，保留新增的 70，并分配后删除了 78。
    const auto original_main = Hex(
        "8947445356000d0a020000003200000057040000000000000700000000000000ae080000000000009578"
        "7a785834267f7200000000000000020000004bae1cd68947490a01001f0002000000dd416a1a80808080"
        "080b00000005820d746573742f6f726967696e616cf40303123400a90e48778947490a01002b00040000"
        "00ba5beaa0000c0000000000237265636f7264732f6974656d732f746573742f72656d6f7665645f6261"
        "73652e6462722ce82dde894744454e440d0a020000003200000057040000000000000700000000000000"
        "ae0800000000000095787a785834267f72000000000000000200000096e3695f");
    const auto original_wal = Hex(
        "4744494157483032020000009096ed6d57040000000000000700000000000000ae080000000000009578"
        "7a785834267f020000003200000000000000000000004744494157523032010000000200000004000000"
        "df1fc96e0000000047444941575230320200000001002b00460000008fafaecb413015e4000d00000000"
        "00237265636f7264732f6974656d732f746573742f6f726967696e616c5f77616c2e6462724744494157"
        "5230320300000001002a004e000000aa18e35e905a6f17000e0000000000227265636f7264732f697465"
        "6d732f746573742f72656d6f7665645f77616c2e646272474449415752303204000000020000004e0000"
        "0096d0c30200000000");
    Write(main, original_main);
    Write(wal, original_wal);

    const auto iagd_data = app_data / L"EvilSoft" / L"IAGD" / L"data";
    RequireNoPendingIagd(app_data);
    Check(!fs::exists(gdib / L"import"), "preflight does not create the inbox");
    Check(FindIagdDatabase(iagd_data).empty(), "missing IAGD location allows manual selection");
    fs::create_directories(iagd_data);
    const auto debug_database = iagd_data / L"userdata-test.db";
    Write(debug_database, AsBytes("fictional debug database path"));
    Check(FindIagdDatabase(iagd_data) == debug_database, "find the IAGD debug database when used alone");
    const auto database = iagd_data / L"userdata.db";
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open(database.u8string().c_str(), &raw);
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    Check(opened == SQLITE_OK, "open IAGD fixture");
    Check(sqlite3_exec(db.get(), R"(
        PRAGMA journal_mode=WAL;
        CREATE TABLE PlayerItem (BaseRecord TEXT, Seed INTEGER, StackCount INTEGER, IsHardcore INTEGER,
            CloudId TEXT, TransmuteRecord TEXT, PrefixRecord TEXT, SuffixRecord TEXT, ModifierRecord TEXT,
            MateriaRecord TEXT, RelicCompletionBonusRecord TEXT, RelicSeed INTEGER, EnchantmentRecord TEXT,
            EnchantmentSeed INTEGER, AscendantAffixNameRecord TEXT, AscendantAffix2hNameRecord TEXT,
            RerollsUsed INTEGER, AffixRerollsUsed INTEGER, MateriaCombines INTEGER, PrefixRarity INTEGER,
            Mod TEXT, created_at INTEGER, UNKNOWN INTEGER);
        INSERT INTO PlayerItem VALUES ('records/items/test/iagd.dbr', -1, 1, 0, 'fictional-db-id',
            'records/items/test/transmute.dbr', 'prefix.dbr', 'suffix.dbr', 'modifier.dbr',
            'materia.dbr', 'relic.dbr', 123, 'enchantment.dbr', 456, 'asc1.dbr', 'asc2.dbr',
            7, 8, 3, 2, 'fictional mod', 1680000000001, 12345);
        INSERT INTO PlayerItem VALUES ('records/items/test/iagd_hc.dbr', 374, 2, 1, NULL,
            NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL);
        INSERT INTO PlayerItem (StackCount, IsHardcore) VALUES (0, 0);
    )", nullptr, nullptr, nullptr) == SQLITE_OK, "populate IAGD fixture");
    const auto source = FindIagdSources(app_data, app_data).database;
    Check(source == database, "prefer the installed IAGD database for migration");
    Check(FindIagdSources(app_data, root).database == database, "fall back to Windows local app data");
    Check(FindIagdSources(root, app_data).database == database, "respect IAGD's local app data override");
    Check(fs::is_regular_file(source.wstring() + L"-wal"), "IAGD fixture uses SQLite WAL");
    const auto source_bytes = ReadFile(source, 65536);
    // Windows 临时目录可能使用短路径或不同大小写。按实际目录核对迁移返回的规范路径。
    const auto pending = fs::canonical(gdib) / L"import" / L"iagd.wal";
    {
        const Handle blocked(CreateFileW(wal.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Check(blocked.valid(), "lock active WAL against any access");
        const auto result = MigrateIagd(source, app_data);
        Check(result.normal == 1 && result.hardcore == 2 && result.empty_stacks == 1,
              "preserve modes and split a stack of two");
        Check(result.pending == pending, "stage the migration at the expected inbox path");
        Check(result.history_saved, "save migration history");
        Check(FindIagdSources(app_data, app_data).previous.empty(), "do not offer a database twice");
    }
    Check(ReadFile(main, 65536) == original_main && ReadFile(source, 65536) == source_bytes &&
          ReadFile(wal, 65536) == original_wal && !fs::exists(gdib / L"library.lock"),
          "do not access the active library or change the source");

    const auto packet = ReadFile(pending, 65536);
    Check(packet.size() > 64 && std::memcmp(packet.data(), "GDIAWH02", 8) == 0 &&
          std::memcmp(packet.data() + 56, "IAGDIMP1", 8) == 0 && packet[48] == 3, "standalone import header");
    std::size_t position = 64;
    for (std::uint32_t id = 1; id <= 3; ++id) {
        Check(position + 28 <= packet.size(), "new WAL frame header");
        std::uint32_t actual = 0;
        std::uint16_t length = 0;
        std::memcpy(&actual, packet.data() + position + 16, sizeof(actual));
        std::memcpy(&length, packet.data() + position + 14, sizeof(length));
        Check(actual == id && packet[position + 12] == 1, "only ADD frames with temporary ids");
        position += 28 + length;
    }
    Check(position == packet.size(), "exactly three added WAL frames");
    Rejected([&] { RequireNoPendingIagd(app_data); }, L"已有待导入");
    Rejected([&] { MigrateIagd(source, app_data); }, L"已有待导入");
    Check(ReadFile(pending, 65536) == packet, "never overwrite a waiting import");
    const auto local = pending.parent_path() / L"iagd.local.wal";
    const auto cloud = pending.parent_path() / L"iagd.12345.wal";
    fs::rename(pending, local);
    Rejected([&] { MigrateIagd(source, app_data); }, L"已绑定本地装备库");
    fs::rename(local, cloud);
    Rejected([&] { MigrateIagd(source, app_data); }, L"已绑定 Steam 账号");
    const auto copy = pending.parent_path() / L"iagd.backup.wal";
    fs::rename(cloud, copy);
    Check(MigrateIagd(source, app_data).cancelled && !fs::exists(pending), "default to cancel on repeat");
    Check(sqlite3_exec(db.get(), "UPDATE PlayerItem SET created_at=42", nullptr, nullptr, nullptr) == SQLITE_OK,
          "change only metadata in the SQLite WAL");
    bool prompted = false;
    const auto cancelled = MigrateIagd(source, app_data, [&] { prompted = true; return false; });
    Check(prompted && cancelled.cancelled && !fs::exists(pending), "ignore timestamps when detecting repeats");
    Check(sqlite3_exec(db.get(), R"(
        UPDATE PlayerItem SET StackCount=1 WHERE IsHardcore=1;
        INSERT INTO PlayerItem SELECT * FROM PlayerItem WHERE IsHardcore=1;
        UPDATE PlayerItem SET rowid=50 WHERE CloudId IS NOT NULL;
    )", nullptr, nullptr, nullptr) == SQLITE_OK, "split and reorder the same items");
    Check(MigrateIagd(source, app_data).cancelled, "ignore row order and stack grouping");
    Check(MigrateIagd(source, app_data, [] { return true; }).pending == pending && ReadFile(copy, 65536) == packet,
          "unrelated backup does not block staging or get overwritten");
    fs::remove(pending);
    Check(sqlite3_exec(db.get(), "UPDATE PlayerItem SET StackCount=3 WHERE IsHardcore=1", nullptr, nullptr, nullptr)
          == SQLITE_OK, "change the stack in the SQLite WAL");
    Check(MigrateIagd(source, app_data).pending == pending, "changed quantity is a new batch");
    fs::remove(pending);
    Check(sqlite3_exec(db.get(), "UPDATE PlayerItem SET StackCount=1 WHERE IsHardcore=1", nullptr, nullptr, nullptr)
          == SQLITE_OK, "restore the original batch");
    Check(MigrateIagd(source, app_data).cancelled && !fs::exists(pending), "detect A after A then B in one database");

    const auto empty_app_data = root / L"新库";
    fs::create_directory(empty_app_data);
    const auto ias = root / L"装备备份.ias";
    for (std::uint16_t format = 1; format <= 7; ++format) {
        const auto recipient = empty_app_data / std::to_wstring(format);
        fs::create_directory(recipient);
        Write(ias, Ias(format));
        const auto imported = MigrateIagd(ias, recipient);
        Check(imported.normal == 1 && fs::is_regular_file(imported.pending) &&
              !fs::exists(recipient / L"GDIB" / L"items.gsv") && !fs::exists(recipient / L"GDIB" / L"items.wal"),
              "read supported .ias version without creating a vault");
    }
    const auto broken_recipient = empty_app_data / L"bad";
    fs::create_directory(broken_recipient);
    const auto previous = empty_app_data / L"7";
    Check(FindIagdSources(previous, previous).previous == ias, "remember a manually chosen Unicode path");
    fs::remove(previous / L"GDIB" / L"import" / L"iagd.wal");
    const auto renamed = root / L"改名.ias";
    fs::rename(ias, renamed);
    Check(FindIagdSources(previous, previous).previous.empty(), "do not suggest a missing file");
    Check(MigrateIagd(renamed, previous).cancelled, "renaming a file does not bypass repeat detection");
    Check(FindIagdSources(previous, previous).previous.empty(), "cancelling does not update the remembered path");
    const auto history = previous / L"GDIB" / L"helper-iagd-last.json";
    // 旧版仅记录 Ias(7) 这一批的摘要。升级后先提交 B，仍要识别旧版的 A。
    Write(history, AsBytes(R"({"source":"A.ias","sha256":[190,5,158,68,224,36,62,141,113,35,35,101,74,84,140,205,68,250,117,40,114,17,231,28,207,17,88,63,190,112,57,108]})"));
    Check(MigrateIagd(renamed, previous).cancelled, "detect a legacy submission before upgrading");
    Write(ias, Ias(7, 2));
    const auto second = MigrateIagd(ias, previous);
    Check(second.history_saved && fs::remove(second.pending), "submit batch B after legacy A");
    const auto saved = ReadFile(history, 65536);
    Check(MigrateIagd(renamed, previous).cancelled && !fs::exists(second.pending) &&
          ReadFile(history, 65536) == saved && FindIagdSources(previous, previous).previous == ias,
          "cancelling legacy A after B preserves all history and the last source");
    const auto confirmed = MigrateIagd(renamed, previous, [] { return true; });
    Check(confirmed.history_saved && fs::remove(confirmed.pending) &&
          FindIagdSources(previous, previous).previous == renamed, "allow explicit resubmission of A");
    Check(MigrateIagd(ias, previous).cancelled, "confirming A does not forget B");
    Check(MigrateIagd(ias, previous, [] { return true; }).history_saved && fs::remove(second.pending) &&
          ReadFile(history, 65536) == saved, "resubmissions do not grow the history");
    Write(history, AsBytes("broken"));
    Check(FindIagdSources(previous, previous).previous.empty(), "ignore malformed history");
    const auto damaged = MigrateIagd(renamed, previous);
    Check(!damaged.history_saved && fs::remove(damaged.pending) && ReadFile(history, 65536) == AsBytes("broken"),
          "do not overwrite unreadable history with a single submission");
    {
        const Handle blocked(CreateFileW(history.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        Check(blocked.valid(), "lock history");
        const auto staged = MigrateIagd(renamed, previous);
        Check(!staged.history_saved && fs::is_regular_file(staged.pending), "history failure does not undo staging");
    }
    auto incomplete = Ias(7);
    incomplete[2] = 2;  // The first record is valid, and the second is absent.
    Write(ias, incomplete);
    Rejected([&] { MigrateIagd(ias, broken_recipient); }, L"截断");
    Check(FindIagdSources(broken_recipient, broken_recipient).previous.empty(), "never remember a failed submission");
    Check(!fs::exists(broken_recipient / L"GDIB" / L"items.gsv"), "reject partially readable source atomically");
    Write(ias, Ias(7, 500001));
    Rejected([&] { MigrateIagd(ias, broken_recipient); }, L"50 万件");
    Check(fs::is_empty(broken_recipient / L"GDIB" / L"import"), "reject invalid sources atomically");
}

void TestRules(const fs::path& root) {
    const auto app_data = root / L"rules";
    fs::create_directory(app_data);
    const auto source = root / L"规则.json";
    const auto live = app_data / L"GDIB" / L"filter_rules.json";
    const auto first_json = u8R"({"schemaVersion":1,"enabled":true,"nextRuleId":2,"activeProfileId":"default",
        "profiles":[{"id":"default","name":"测试规则","fallback":"vanilla","precisionRules":[],"generalRules":[
            {"id":1,"enabled":true,"action":{"visibility":"hide","future_setting":"原样保留"}}]}]})";
    Write(source, AsBytes(first_json));
    const auto unexpected = [](bool) -> bool { throw std::runtime_error("unexpected import prompt"); };
    Check(ImportFilterRules(source, app_data, [](bool) { return false; }) == RuleImportResult::cancelled &&
          !fs::exists(live.parent_path()), "cancelling first import creates nothing");
    Check(ImportFilterRules(source, app_data, [](bool replace) { return !replace; }) == RuleImportResult::imported,
          "first import asks for confirmation without an overwrite warning");
    Check(ImportFilterRules(live, app_data, unexpected) == RuleImportResult::unchanged,
          "importing the active file reports no change without prompting");
    Rejected([&] { ExportFilterRules(live, app_data); }, L"不能覆盖");
    Check(ReadFile(live, 65536) == AsBytes(first_json), "import complete rule configuration without rewriting it");
    const auto exported = root / L"导出规则.json";
    ExportFilterRules(exported, app_data);
    Check(ReadFile(exported, 65536) == AsBytes(first_json), "export all rules and profiles");

    auto next_json = std::string(first_json);
    next_json.replace(next_json.find("\"enabled\":true"), 14, "\"enabled\":false");
    Write(source, AsBytes(next_json));
    bool warned = false;
    const auto cancelled = ImportFilterRules(source, app_data, [&](bool replace) {
        warned = replace;
        return false;
    });
    Check(warned && cancelled == RuleImportResult::cancelled && ReadFile(live, 65536) == AsBytes(first_json),
          "cancelling the overwrite warning keeps every original rule");
    Check(ImportFilterRules(source, app_data, [](bool replace) { return replace; }) == RuleImportResult::imported,
          "replace rules only after explicit overwrite confirmation");
    Check(ReadFile(live, 65536) == AsBytes(next_json), "overwrite the previous rule configuration");
    Check(std::distance(fs::directory_iterator(live.parent_path()), fs::directory_iterator{}) == 1,
          "rule replacement leaves no backup file behind");
    Write(source, AsBytes(R"({"schemaVersion":1,"profiles":[{}]})"));
    Rejected([&] { ImportFilterRules(source, app_data, unexpected); }, L"格式无效");
    Check(ReadFile(live, 65536) == AsBytes(next_json), "reject malformed rule configuration before replacement");
}

void SqliteExec(sqlite3* db, const char* sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error ? error : "sqlite error";
        sqlite3_free(error);
        throw std::runtime_error(message);
    }
}

void InsertCodexEntry(sqlite3* db, const char* path, int kind, const char* family, const char* name) {
    sqlite3_stmt* statement = nullptr;
    Check(sqlite3_prepare_v2(db, "INSERT INTO entry(path,kind,family,name) VALUES(?,?,?,?)", -1, &statement,
                             nullptr) == SQLITE_OK,
          "prepare codex fixture");
    sqlite3_bind_text(statement, 1, path, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(statement, 2, kind);
    sqlite3_bind_text(statement, 3, family, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(statement, 4, name, -1, SQLITE_TRANSIENT);
    const bool inserted = sqlite3_step(statement) == SQLITE_DONE;
    sqlite3_finalize(statement);
    Check(inserted, "insert codex fixture entry");
}

void CreateCodex(const fs::path& path) {
    sqlite3* db = nullptr;
    const auto utf8 = path.u8string();
    Check(sqlite3_open_v2(utf8.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK,
          "create codex fixture database");
    try {
        SqliteExec(db, "CREATE TABLE meta(version INTEGER,stamp TEXT); INSERT INTO meta VALUES(11,'|ZH|synthetic|');"
                       "CREATE TABLE entry(path TEXT PRIMARY KEY, kind INTEGER NOT NULL, family TEXT NOT NULL, "
                       "name TEXT NOT NULL,style TEXT DEFAULT '',slot TEXT DEFAULT '',grade INTEGER DEFAULT 2,"
                       "lv INTEGER DEFAULT 0,itemLv INTEGER DEFAULT 0)");
        InsertCodexEntry(db, "records/items/test/helmet.dbr", 0, "family-helmet", "测试头盔");
        InsertCodexEntry(db, "records/items/test/ring.dbr", 0, "family-ring", "测试戒指");
        InsertCodexEntry(db, "records/items/test/charm.dbr", 0, "family-charm", "测试护符");
        InsertCodexEntry(db, "records/items/lootaffixes/prefix/test_p_a.dbr", 1, "prefix-family", "测试前缀");
        InsertCodexEntry(db, "records/items/lootaffixes/prefix/test_p_b.dbr", 1, "prefix-family", "测试前缀");
        InsertCodexEntry(db, "records/items/lootaffixes/prefix/test_p_c.dbr", 1, "prefix-family", "测试前缀");
        InsertCodexEntry(db, "records/items/lootaffixes/suffix/test_s_a.dbr", 2, "suffix-family", "测试后缀");
        InsertCodexEntry(db, "records/items/lootaffixes/suffix/test_s_b.dbr", 2, "suffix-family", "测试后缀");
        InsertCodexEntry(db, "records/items/lootaffixes/ascended/test_a.dbr", 5, "ascended-family", "测试飞升");
        InsertCodexEntry(db, "records/items/lootaffixes/ascended/test_b.dbr", 5, "ascended-family", "测试飞升");
        InsertCodexEntry(db, "records/items/awakened/gearaccessories/necklaces/a001_necklace.dbr", 0,
                         "family-awakened-a001", "觉醒项链");
        InsertCodexEntry(db, "records/items/upgraded/gearaccessories/necklaces/a001_necklace.dbr", 0,
                         "family-awakened-a001", "觉醒项链");
        InsertCodexEntry(db, "records/items/awakened/gearaccessories/rings/a002_ring.dbr", 0,
                         "family-awakened-a002", "觉醒戒指");
        InsertCodexEntry(db, "records/items/gearaccessories/rings/a002_ring.dbr", 0, "family-awakened-a002",
                         "觉醒戒指");
        SqliteExec(db, "UPDATE entry SET grade=3 WHERE path LIKE '%a00%';"
                       "UPDATE entry SET grade=4 WHERE path LIKE '%/awakened/%';"
                       "UPDATE entry SET lv=84 WHERE path LIKE '%test_p_a.dbr';"
                       "UPDATE entry SET lv=94 WHERE path LIKE '%test_p_b.dbr';");
    } catch (...) {
        sqlite3_close(db);
        throw;
    }
    sqlite3_close(db);
}

BdImportSummary ImportGrimToolsRules(const fs::path& root, const std::vector<BuildEquipment>& items,
                                     const std::string& remark) {
    nlohmann::json equipment = nlohmann::json::object();
    for (const auto& item : items) {
        equipment[item.slot] = {{"item", item.item}, {"prefix", item.prefix}, {"suffix", item.suffix},
                                {"ascendedAffix", item.ascendedAffix}};
    }
    nlohmann::json data = {{"data", {{"equipment", equipment}}}};
    const auto plan = PrepareGrimToolsImport(root, LoadPrecisionRules(root), remark,
                                             [&] { return AsBytes(data.dump()); });
    ApplyGrimToolsImport(root, plan);
    return plan.summary;
}

void TestGrimTools(const fs::path& root) {
    const auto app_data = root / L"bd-import";
    const auto gdib = app_data / L"GDIB";
    fs::create_directory(app_data);
    fs::create_directory(gdib);
    CreateCodex(gdib / L"codex.db");
    const auto rules_path = gdib / L"filter_rules.json";
    const auto initial_rules = u8R"({
  "schemaVersion": 1,
  "enabled": true,
  "activeProfileId": "main",
  "nextRuleId": 10,
  "profiles": [
    {
      "id": "main",
      "name": "主方案",
      "fallback": "hide",
      "precisionRules": [
        {"id":5,"name":"已有备注","enabled":true,"baseName":"旧装备",
         "primaryBaseRecord":"records/items/test/old.dbr","allTiers":false,
         "targetBaseRecords":["records/items/test/old.dbr"],"conditions":[],
         "action":{"visibility":"hide","beam":"keep","minimap":"keep","sound":"keep"},"future":"keep"}
      ],
      "generalRules": [
        {"id":9,"name":"","enabled":true,"qualityMask":1,
         "action":{"visibility":"show","beam":"keep","minimap":"keep","sound":"keep"},"future_general":42}
      ]
    },
    {"id":"other","name":"其它","fallback":"vanilla","precisionRules":[],"generalRules":[]}
  ]
})";
    Write(rules_path, AsBytes(initial_rules));

    Check(GrimToolsIdFromInput(L"https://www.grimtools.com/calc/V9nQK7LZ") == "V9nQK7LZ", "parse full GT link");
    Check(GrimToolsIdFromInput(L"V9nQK7LZ") == "V9nQK7LZ", "parse short GT code");
    Check(GrimToolsIdFromInput(L"  http://grimtools.com/calc/2ga4B7KZ/?x=1  ") == "2ga4B7KZ",
          "parse GT link with query");
    Check(GrimToolsIdFromInput(L"www.grimtools.com/calc/V9nQK7LZ/") == "V9nQK7LZ",
          "parse GT link without scheme");
    Rejected([&] { (void)GrimToolsIdFromInput(L"https://example.com/calc/V9nQK7LZ"); }, L"GrimTools");
    Rejected([&] { (void)GrimToolsIdFromInput(L"https://www.grimtools.com/calc/"); }, L"短码");
    Rejected([&] { (void)GrimToolsIdFromInput(L"V9nQK-7LZ"); }, L"字母和数字");
    Rejected([&] { (void)GrimToolsIdFromInput(L"  "); }, L"请输入");

    const auto build_json = u8R"({
  "data": {
    "equipment": {
      "head": {"item": "records/items/test/helmet.dbr",
               "prefix": "records/items/lootaffixes/prefix/test_p_b.dbr",
               "suffix": "records/items/lootaffixes/suffix/test_s_a.dbr"},
      "ring1": {"item": "records/items/test/ring.dbr",
                "prefix": "records/items/lootaffixes/prefix/test_p_a.dbr"},
      "ring2": {"item": "records/items/test/ring.dbr",
                "prefix": "records/items/lootaffixes/prefix/test_p_a.dbr"},
      "amulet": {"item": "records/items/test/charm.dbr"},
      "weapon1Alt": {"item": "records/items/test/charm.dbr",
                     "prefix": "records/items/lootaffixes/prefix/test_p_a.dbr"},
      "weapon2": {"component": "records/items/materia/test.dbr"}
    }
  }
})";
    const auto equipment = ParseGrimToolsBuildData(AsBytes(build_json));
    Check(equipment.size() == 5, "parse equipment slots and skip empty items");
    Check(equipment.front().slot == "weapon1Alt" && equipment[1].slot == "head",
          "parse equipment in stable slot order");
    Rejected([&] { (void)ParseGrimToolsBuildData(AsBytes("not json")); }, L"JSON");
    Rejected([&] { (void)ParseGrimToolsBuildData(AsBytes(R"({"data":{}})")); }, L"equipment");

    const auto first = ImportGrimToolsRules(app_data, equipment, "测试备注");
    Check(first.equipment == 5 && first.added == 5 && first.duplicates == 1,
          "import one base-only rule and split prefix/suffix rules");
    const auto imported_bytes = ReadFile(rules_path, 1024 * 1024);
    const auto parsed = nlohmann::json::parse(imported_bytes);
    Check(parsed.at("enabled").get<bool>() && parsed.at("nextRuleId").get<std::uint64_t>() == 15,
          "preserve global flags and advance rule ids");
    const auto& main_profile = parsed.at("profiles").at(0);
    Check(main_profile.at("precisionRules").size() == 6 &&
          main_profile.at("generalRules").at(0).at("future_general") == 42 &&
          main_profile.at("precisionRules").at(0).at("future") == "keep" &&
          parsed.at("profiles").at(1).at("precisionRules").empty(),
          "preserve other rules, profiles and unknown fields");
    const auto& rules = main_profile.at("precisionRules");
    const nlohmann::json* helmet_prefix = nullptr;
    const nlohmann::json* helmet_suffix = nullptr;
    const nlohmann::json* charm_only = nullptr;
    const nlohmann::json* charm_prefix = nullptr;
    for (const auto& rule : rules) {
        if (rule.at("name") != "测试备注") continue;
        const auto base = rule.at("baseName").get<std::string>();
        const auto& conditions = rule.at("conditions");
        if (base == "测试头盔" && conditions.size() == 1 &&
            conditions.at(0).at("affixSlot") == "prefix") {
            helmet_prefix = &rule;
        }
        if (base == "测试头盔" && conditions.size() == 1 &&
            conditions.at(0).at("affixSlot") == "suffix") {
            helmet_suffix = &rule;
        }
        if (base == "测试护符" && conditions.empty()) charm_only = &rule;
        if (base == "测试护符" && conditions.size() == 1) charm_prefix = &rule;
    }
    Check(helmet_prefix && helmet_suffix && charm_only && charm_prefix,
          "generate prefix-only, suffix-only and base-only precise rules");
    Check(helmet_prefix->at("primaryBaseRecord") == "records/items/test/helmet.dbr" &&
          helmet_prefix->at("allTiers") == false &&
          helmet_prefix->at("action").at("visibility") == "show",
          "generate complete precise rule fields");
    Check(helmet_prefix->at("conditions").at(0).at("affixName") == "测试前缀" &&
          helmet_prefix->at("conditions").at(0).at("allTiers") == true &&
          helmet_prefix->at("conditions").at(0).at("affixPaths").size() == 3 &&
          helmet_suffix->at("conditions").at(0).at("affixName") == "测试后缀" &&
          helmet_suffix->at("conditions").at(0).at("affixPaths").size() == 2,
          "expand every affix tier from the codex");
    Check(charm_only->at("conditions").empty() &&
          charm_prefix->at("conditions").at(0).at("affixSlot") == "prefix",
          "base-only items do not get affix conditions");

    const auto list = LoadPrecisionRules(app_data);
    const auto& views = list.rules;
    Check(views.size() == 6, "list every precision rule in the active profile");
    bool saw_helmet_prefix = false, saw_charm_only = false, saw_existing = false;
    for (const auto& view : views) {
        if (view.baseName == "测试头盔" && view.affixes == u8"前缀：测试前缀" &&
            view.remark == u8"测试备注") {
            saw_helmet_prefix = true;
        }
        if (view.baseName == "测试护符" && view.affixes == u8"无词缀要求" &&
            view.remark == u8"测试备注") {
            saw_charm_only = true;
        }
        if (view.baseName == "旧装备" && view.affixes == u8"无词缀要求" &&
            view.remark == u8"已有备注") {
            saw_existing = true;
        }
    }
    Check(saw_helmet_prefix && saw_charm_only && saw_existing,
          "show equipment name, required affixes and remark for all rules");

    const auto repeated = ImportGrimToolsRules(app_data, equipment, "测试备注");
    Check(repeated.added == 0 && repeated.duplicates == 6 &&
          ReadFile(rules_path, 1024 * 1024) == imported_bytes,
          "skip exact duplicate rules and leave the file unchanged");

    std::vector<std::uint64_t> to_delete;
    for (std::size_t index = 0; index < rules.size(); ++index) {
        const auto& rule = rules.at(index);
        if (rule.at("name") == "测试备注" && rule.at("baseName") == "测试头盔") {
            to_delete.push_back(rule.at("id").get<std::uint64_t>());
        }
    }
    Check(to_delete.size() == 2, "locate helmet rules for deletion");
    Check(DeletePrecisionRules(app_data, list, to_delete) == 2, "delete selected precision rules in bulk");
    const auto after_delete = nlohmann::json::parse(ReadFile(rules_path, 1024 * 1024));
    Check(after_delete.at("profiles").at(0).at("precisionRules").size() == 4 &&
          after_delete.at("nextRuleId") == 15,
          "delete only selected rules without renumbering ids");
    Rejected([&] { (void)DeletePrecisionRules(app_data, LoadPrecisionRules(app_data), {999}); }, L"不存在");

    const auto fresh = root / L"bd-fresh";
    fs::create_directories(fresh / L"GDIB");
    fs::copy_file(gdib / L"codex.db", fresh / L"GDIB" / L"codex.db");
    Check(LoadPrecisionRules(fresh).rules.empty(), "missing rule file is empty before first import");
    const std::vector<BuildEquipment> simple{{"head", "records/items/test/helmet.dbr", "", ""}};
    const auto created = ImportGrimToolsRules(fresh, simple, "新备注");
    Check(created.added == 1, "first import creates a default rule configuration");
    const auto fresh_json = nlohmann::json::parse(ReadFile(fresh / L"GDIB" / L"filter_rules.json", 1024 * 1024));
    Check(fresh_json.at("schemaVersion") == 1 && fresh_json.at("activeProfileId") == "default" &&
          fresh_json.at("profiles").at(0).at("precisionRules").size() == 1 &&
          fresh_json.at("profiles").at(0).at("precisionRules").at(0).at("id") == 1,
          "create the default profile for the first import");
    fs::remove(fresh / L"GDIB" / L"codex.db");
    Rejected([&] { (void)ImportGrimToolsRules(fresh, simple, "新备注"); }, L"codex.db");
    Rejected([&] { (void)ImportGrimToolsRules(app_data, {{"head", "", "", ""}}, "新备注"); }, L"没有可导入");
    Rejected([&] { (void)ImportGrimToolsRules(fresh, {{"head", "records/items/test/helmet.dbr", "", ""}}, "新备注"); },
             L"codex.db");

    const auto awakened_app = root / L"bd-awakened";
    fs::create_directories(awakened_app / L"GDIB");
    fs::copy_file(gdib / L"codex.db", awakened_app / L"GDIB" / L"codex.db");
    const auto awakened_json = u8R"({
  "data": {"equipment": {
    "amulet": {"item": "records/items/awakened/gearaccessories/necklaces/a001_necklace.dbr"},
    "ring1": {"item": "records/items/awakened/gearaccessories/rings/a002_ring.dbr"}
  }}
})";
    const auto awakened_items = ParseGrimToolsBuildData(AsBytes(awakened_json));
    const auto awakened_summary = ImportGrimToolsRules(awakened_app, awakened_items, "觉醒导入");
    Check(awakened_summary.equipment == 2 && awakened_summary.added == 4 && awakened_summary.duplicates == 0,
          "add original blue rules for awakened equipment");
    const auto awakened_path = awakened_app / L"GDIB" / L"filter_rules.json";
    const auto awakened_parsed = nlohmann::json::parse(ReadFile(awakened_path, 1024 * 1024));
    const auto& awakened_rules = awakened_parsed.at("profiles").at(0).at("precisionRules");
    Check(awakened_rules.size() == 4, "awakened import creates two rules per item");
    bool awake_a001 = false, upgraded_a001 = false, awake_a002 = false, base_a002 = false;
    for (const auto& rule : awakened_rules) {
        Check(rule.at("name") == u8"觉醒导入" && rule.at("conditions").empty(),
              "awakened rules are base-only");
        const auto base = rule.at("primaryBaseRecord").get<std::string>();
        awake_a001 = awake_a001 || base == "records/items/awakened/gearaccessories/necklaces/a001_necklace.dbr";
        upgraded_a001 =
            upgraded_a001 || base == "records/items/upgraded/gearaccessories/necklaces/a001_necklace.dbr";
        awake_a002 = awake_a002 || base == "records/items/awakened/gearaccessories/rings/a002_ring.dbr";
        base_a002 = base_a002 || base == "records/items/gearaccessories/rings/a002_ring.dbr";
    }
    Check(awake_a001 && upgraded_a001 && awake_a002 && base_a002,
          "resolve upgraded or base original for awakened items");
    const auto awakened_views = LoadPrecisionRules(awakened_app).rules;
    Check(awakened_views.size() == 4, "list awakened and original rules");
    const auto awakened_repeat = ImportGrimToolsRules(awakened_app, awakened_items, "觉醒导入");
    Check(awakened_repeat.added == 0 && awakened_repeat.duplicates == 4,
          "skip awakened and original duplicates");
    const std::vector<BuildEquipment> mixed{
        {"amulet", "records/items/awakened/gearaccessories/necklaces/a001_necklace.dbr", "", ""},
        {"ring2", "records/items/upgraded/gearaccessories/necklaces/a001_necklace.dbr", "", ""}};
    const auto mixed_summary = ImportGrimToolsRules(awakened_app, mixed, "混合");
    Check(mixed_summary.added == 2 && mixed_summary.duplicates == 1,
          "deduplicate original blue rule when it is also equipped");
}

using Json = nlohmann::json;
const auto kBd = AsBytes(R"({"data":{"equipment":{"head":{"item":"records/items/test/helmet.dbr",
    "prefix":"records/items/lootaffixes/prefix/test_p_b.dbr",
    "suffix":"records/items/lootaffixes/suffix/test_s_a.dbr"},"ring1":{"item":"records/items/test/ring.dbr"}}}})");

void UpdateCodex(const fs::path& path, const char* sql) {
    sqlite3* db = nullptr;
    Check(sqlite3_open_v2(path.u8string().c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK,
          "open codex fixture");
    const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> guard(db, sqlite3_close);
    SqliteExec(db, sql);
}

void TestBdInput() {
    const auto reject = [](std::string_view equipment, std::wstring_view reason) {
        Rejected([&] {
            ParseGrimToolsBuildData(AsBytes(std::string(R"({"data":{"equipment":)") +
                                            std::string(equipment) + "}}"));
        }, reason);
    };
    reject(R"({"head":{"item":"a","prefix":42}})", L"类型");
    reject(R"({"head":{"item":"a"},"legs":{"item":false}})", L"类型");
    reject(R"({"head":{"item":"a","suffix":[]}})", L"类型");
    reject(R"({"head":{"item":"a","ascendant":"b"}})", L"不支持");
    reject(R"({"head":{"item":"a","ascendedAffix":false}})", L"类型");
    reject(R"({"head":{"ascendedAffix":"b"}})", L"缺少");
    const auto optional = ParseGrimToolsBuildData(AsBytes(
        R"({"data":{"equipment":{"weapon2":null,"head":{"item":"a","suffix":null,"component":"c","augment":"z"}}}})"));
    Check(optional.size() == 1 && optional.front().suffix.empty(), "empty slots and optional metadata");
    reject(R"({"head":{"prefix":"b"}})", L"缺少");
    reject(R"({"extra":{"item":"a"}})", L"未知装备槽");
    reject(R"({"head":{"item":"../bad"}})", L"路径");
    reject(R"({"head":{"item":")" + std::string(513, 'a') + R"("}})", L"路径");
    Rejected([] { ParseGrimToolsBuildData(Bytes(kMaxBuildDataSize + 1)); }, L"8 MiB");
    Check(GrimToolsDataUrl(GrimToolsIdFromInput(L"https://www.grimtools.com/calc/AbC12345?foo=42")) ==
          L"https://www.grimtools.com/get_build_data.php?id=AbC12345", "use fixed origin and preserve code case");
    Rejected([] { GrimToolsDataUrl("AbC12345&x=1"); }, L"字母和数字");
    for (const auto code : {200u, 403u, 503u}) {
        try {
            CheckGrimToolsResponse(code, AsBytes("<html>"), L"challenge");
            Check(false, "expected browser verification");
        } catch (const GrimToolsChallenge&) {
            // 只有明确的验证响应才允许进入浏览器流程。
        }
    }
    for (const auto code : {302u, 403u, 429u, 503u})
        Rejected([=] { CheckGrimToolsResponse(code, {}); }, L"HTTP " + std::to_wstring(code));
    Rejected([] { CheckGrimToolsResponse(200, {}); }, L"没有返回");
    Rejected([] { CheckGrimToolsResponse(200, AsBytes(" \n<html>")); }, L"网页");
    CheckGrimToolsResponse(200, kBd);
    Rejected([] { FetchGrimToolsBuildData("TEST1234", [] { return true; }); }, L"取消");
}

void TestBdSnapshot(const fs::path& root) {
    const auto app = root / L"snapshot";
    const auto file = app / L"GDIB/filter_rules.json";
    const auto cache = file.parent_path() / L"codex.db";
    fs::create_directories(file.parent_path());
    int requests = 0;
    const auto fetch = [&] { ++requests; return kBd; };
    const auto start = LoadPrecisionRules(app);
    const auto prepare = [&] { return PrepareGrimToolsImport(app, start, "测试", fetch); };
    Rejected(prepare, L"codex.db");
    CreateCodex(cache);
    UpdateCodex(cache, "UPDATE meta SET version=10");
    Rejected(prepare, L"版本");
    UpdateCodex(cache, "UPDATE meta SET version=11, stamp='sample|ZH|synthetic|'");
    Rejected(prepare, L"Mod");
    UpdateCodex(cache, "UPDATE meta SET stamp='|ZH|synthetic|'");
    Rejected([&] { PrepareGrimToolsImport(app, start, std::string(128, 'x'), fetch); }, L"127");
    Check(requests == 0, "validate before downloading");
    Rejected([&] {
        PrepareGrimToolsImport(app, start, "", []() -> Bytes { throw Error{L"测试超时"}; });
    }, L"测试超时");
    auto plan = prepare();
    Check(plan.summary.added == 3 && !start.enabled && !fs::exists(file), "preview makes no changes");
    UpdateCodex(cache, "UPDATE meta SET stamp='|EN|changed|'");
    Rejected([&] { ApplyGrimToolsImport(app, plan); }, L"来源已经改变");
    Check(!fs::exists(file), "changed catalog leaves file absent");
    plan = prepare();
    ApplyGrimToolsImport(app, plan);
    Rejected([&] { ApplyGrimToolsImport(app, plan); }, L"已经改变");
    const auto list = LoadPrecisionRules(app);
    Check(list.rules.size() == 3 && list.rules[1].id == 2 && !list.enabled, "stable rule ids, no implicit enable");
    for (const auto code : {200u, 403u, 429u, 503u}) {
        Rejected([&] {
            PrepareGrimToolsImport(app, list, "", [&] {
                CheckGrimToolsResponse(code, AsBytes("<html>"));
                return kBd;
            });
        }, code == 200 ? L"网页" : L"HTTP");
        Check(ReadFile(file, kMaxRulesSize) == list.original, "download errors never replace existing rules");
    }
    Rejected([&] {
        PrepareGrimToolsImport(app, list, "", [] { return FetchGrimToolsBuildData("TEST1234", [] { return true; }); });
    }, L"取消");
    Check(ReadFile(file, kMaxRulesSize) == list.original, "cancellation preserves configuration");
    const auto preview = PrepareGrimToolsImport(app, list, "新备注", fetch);
    Check(preview.summary.covered.size() == 3 && preview.summary.added == 3, "report other BD coverage");
    Check(DeletePrecisionRules(app, list, {1}) == 1, "first window deletes by id");
    Rejected([&] { DeletePrecisionRules(app, list, {2}); }, L"已经改变");
    Rejected([&] { ApplyGrimToolsImport(app, preview); }, L"已经改变");
    const auto remaining = LoadPrecisionRules(app);
    Check(remaining.rules.size() == 2 && remaining.rules[0].id == 2 && remaining.rules[1].id == 3,
          "stale preview cannot change survivors");
    auto changed = Json::parse(list.original);
    auto& rules = changed["profiles"][0]["precisionRules"];
    std::swap(rules[0], rules[1]);
    Write(file, AsBytes(changed.dump()));
    Rejected([&] { DeletePrecisionRules(app, list, {1, 3}); }, L"已经改变");
    const auto reordered = LoadPrecisionRules(app);
    changed["profiles"].push_back({{"id","second"}, {"name","另一方案"}, {"fallback","hide"},
                                    {"generalRules",Json::array()}, {"precisionRules",Json::array()}});
    changed["activeProfileId"] = "second";
    const auto switched = AsBytes(changed.dump());
    Rejected([&] {
        PrepareGrimToolsImport(app, reordered, "", [&] { Write(file, switched); return kBd; });
    }, L"已经改变");
    Rejected([&] { DeletePrecisionRules(app, reordered, {2}); }, L"已经改变");
    Check(ReadFile(file, kMaxRulesSize) == switched, "profile change during download preserved byte for byte");
    Write(file, list.original);
    UpdateCodex(cache, "UPDATE entry SET name='新译头盔',lv=84 WHERE path LIKE '%helmet.dbr'");
    Check(LoadPrecisionRules(app).rules.front().baseName == "新译头盔 Lv84", "current catalog label");
    UpdateCodex(cache, "DROP TABLE meta");
    Rejected([&] { PrepareGrimToolsImport(app, list, "", fetch); }, L"版本");
    const auto fallback = LoadPrecisionRules(app);
    Check(fallback.rules[0].targets == "records/items/test/helmet.dbr" &&
          DeletePrecisionRules(app, fallback, {1, 3}) == 2 && LoadPrecisionRules(app).rules[0].id == 2,
          "batch delete by stable id without catalog");
}

void TestBdCatalog(const fs::path& root) {
    const auto app = root / L"catalog";
    const auto dir = app / L"GDIB";
    fs::create_directories(dir);
    CreateCodex(dir / L"codex.db");
    UpdateCodex(dir / L"codex.db", "UPDATE entry SET slot='圣物' WHERE path LIKE '%charm.dbr';"
                                   "UPDATE entry SET grade=4 WHERE path LIKE '%ring.dbr' AND path LIKE '%/test/%'");
    const auto helmet = "records/items/test/helmet.dbr";
    const auto prefix = "records/items/lootaffixes/prefix/test_p_b.dbr";
    const auto suffix = "records/items/lootaffixes/suffix/test_s_a.dbr";
    const auto summary = ImportGrimToolsRules(app, {
        {"head", helmet, suffix, ""}, {"chest", helmet, prefix, "unknown"},
        {"legs", prefix, "", ""}, {"feet", "missing", "", ""},
        {"relic", helmet, "", ""}, {"amulet", "records/items/test/charm.dbr", "", ""},
        {"ring1", "records/items/test/ring.dbr", prefix, suffix},
        {"ring2", "records/items/awakened/gearaccessories/rings/a002_ring.dbr", "", ""}
    }, "同名");
    Check(summary.unresolved == 4 && summary.skipped.size() == 4 && summary.relics == 2 &&
          summary.added == 3, "skip unresolvable items and relics, keep both versions");
    const auto rows = LoadPrecisionRules(app).rules;
    Check(rows.size() == 3 && rows[0].affixes == "无词缀要求" &&
          rows[1].baseName.find("[觉醒版]") == 0 && rows[2].baseName.find("[原版]") == 0 &&
          rows[1].targets != rows[2].targets, "legendary base only and distinct awakened labels");
}

#ifdef GDIB_INTEROP_TEST
// 用本地配套 GDIB 的解析、编译与求值实现验证助手输出，不访问游戏进程。
struct TestDrop final : gdia::filter::IItemView {
    int effectiveClass() override { return 2; }
    int baseClass() override { return 2; }
    int prefixClass() override { return 1; }
    int suffixClass() override { return 1; }
    int reqLevel() override { return 84; }
    bool isAscended() override { return false; }
    std::string_view baseRecord() override { return "records/items/test/helmet.dbr"; }
    std::string_view prefixRecord() override { return "records/items/lootaffixes/prefix/test_p_a.dbr"; }
    std::string_view suffixRecord() override { return "records/items/lootaffixes/suffix/test_s_b.dbr"; }
    std::string_view ascendant1() override { return {}; }
    std::string_view ascendant2() override { return "records/items/lootaffixes/ascended/test_b.dbr"; }
    std::string_view setRecord() override { return {}; }
    int stashCountSameBase() override { return 0; }
    float readStat(const gdia::filter::StatSpec&) override { return 0; }
};

void CheckGdibMatch(const Bytes& bytes, std::uint64_t id, bool hidden) {
    using namespace gdia::filter;
    FilterConfig config;
    Check(parseConfigJson(std::string(bytes.begin(), bytes.end()), config), "GDIB accepts helper rules");
    ValidateFilterRules(AsBytes(serializeConfigJson(config)));
    TestDrop drop;
    const auto decision = evaluate(compileActiveProfile(config), drop);
    Check(decision.fromPrecision && decision.matched && decision.matchedRuleId == id &&
          decision.action.visibility == (hidden ? VisibilityAction::Hide : VisibilityAction::Show),
          "GDIB first matching rule and visibility");
}
#endif

void TestBdAscended(const fs::path& root) {
    const auto app = root / L"ascended";
    fs::create_directories(app / L"GDIB");
    CreateCodex(app / L"GDIB/codex.db");
    const auto data = AsBytes(R"({"data":{"equipment":{
        "weapon1Alt":{}, "weapon2Alt":{},
        "head":{"item":"records/items/test/helmet.dbr","ascendedAffix":"records/items/lootaffixes/ascended/test_a.dbr"},
        "ring1":{"item":"records/items/test/ring.dbr","ascendedAffix":"records/items/lootaffixes/prefix/test_p_a.dbr"},
        "ring2":{"item":"records/items/test/ring.dbr","ascendedAffix":"missing.dbr"},
        "chest":{"item":"records/items/awakened/gearaccessories/rings/a002_ring.dbr",
                 "ascendedAffix":"records/items/lootaffixes/ascended/test_a.dbr"}
    }}})");
    const auto plan = PrepareGrimToolsImport(app, LoadPrecisionRules(app), "飞升", [&] { return data; });
    Check(plan.summary.equipment == 4 && plan.summary.unresolved == 2 && plan.summary.added == 3,
          "ignore empty swap slots, skip unknown and wrong ascended affixes");
    auto config = Json::parse(plan.output);
    const auto& rules = config["profiles"][0]["precisionRules"];
    const auto& cond = rules[0]["conditions"].at(0);
    Check(cond["affixSlot"] == "ascendant" && cond["affixPaths"].size() == 2 &&
          rules[1]["conditions"].empty() && rules[2]["conditions"].empty(),
          "match ascended family on rare items, keep legendary and original base-only");
#ifdef GDIB_INTEROP_TEST
    config["enabled"] = true;
    CheckGdibMatch(AsBytes(config.dump()), 1, false);
#endif
}

void TestBdPriority(const fs::path& root) {
    const auto app = root / L"priority";
    const auto dir = app / L"GDIB";
    const auto file = dir / L"filter_rules.json";
    fs::create_directories(dir);
    CreateCodex(dir / L"codex.db");
    const auto prepare = [&] {
        return PrepareGrimToolsImport(app, LoadPrecisionRules(app), "测试", [] { return kBd; });
    };
    auto config = Json::parse(prepare().output);
    config["enabled"] = true;
    auto& rules = config["profiles"][0]["precisionRules"];
    const auto first = rules[0];
    const auto second = rules[1];
    auto& cond = rules[0]["conditions"][0];
    auto& paths = cond["affixPaths"];
    Check(paths.size() == 3 && paths[0] == "records/items/lootaffixes/prefix/test_p_c.dbr" &&
          paths[1] == "records/items/lootaffixes/prefix/test_p_a.dbr", "GDIB level order");
    std::reverse(paths.begin(), paths.end());
    cond["value"] = 0.0;
    const auto before = AsBytes(config.dump());
    Write(file, before);
    const auto same = prepare();
    ApplyGrimToolsImport(app, same);
    Check(same.summary.duplicates == 3 && same.output.empty() && ReadFile(file, kMaxRulesSize) == before,
          "ignore order and numeric formatting, no write for all duplicates");

    const auto verify = [&](const Json& existing, bool hidden, bool disabled = false, bool changed = false) {
        rules = Json::array({existing});
        const auto original = AsBytes(config.dump());
        Write(file, original);
        const auto plan = prepare();
        const auto& s = plan.summary;
        Check(s.added == 3 && s.duplicates == 0 && s.conflicts.size() == (hidden ? 1u : 0u) &&
              (!hidden || s.conflicts.front() == 1) && s.disabled.size() == (disabled ? 1u : 0u) &&
              s.changedTiers.size() == (changed ? 1u : 0u), "distinguish conflicts, disabled, target and tiers");
        Check(Json::parse(plan.output)["profiles"][0]["precisionRules"][0] == existing &&
              ReadFile(file, kMaxRulesSize) == original, "preserve old rule and priority");
#ifdef GDIB_INTEROP_TEST
        CheckGdibMatch(plan.output, hidden || changed ? 1 : 4, hidden);
#endif
    };
    auto old = first;
    old["enabled"] = false;
    verify(old, false, true);
    old = first;
    old["targetBaseRecords"] = {"records/items/test/charm.dbr"};
    verify(old, false);
    old = first;
    old["action"]["visibility"] = "hide";
    verify(old, true);
    old["name"] = "另一备注";
    verify(old, true);
    old["conditions"].push_back(second["conditions"][0]);
    verify(old, true);
    old["conditions"] = Json::array();
    verify(old, true);
    old = first;
    old["conditions"][0]["affixPaths"].push_back("records/items/obsolete.dbr");
    verify(old, false, false, true);
    old = first;
    old["action"]["beam"] = "legendary";
    rules = Json::array({old});
    Write(file, AsBytes(config.dump()));
    const auto different = prepare();
    Check(different.summary.added == 3 && different.summary.otherActions == std::vector<std::uint64_t>{1},
          "do not deduplicate other actions");
    old["action"]["visibility"] = "hide";
    old["primaryBaseRecord"] = "obsolete.dbr";
    old["targetBaseRecords"] = Json::array();
    old["baseFamily"] = "family-helmet";
    old["allTiers"] = true;
    old["conditions"][0]["affixPaths"] = {"obsolete-affix.dbr"};
    old["conditions"][0]["affixFamily"] = "prefix-family";
    rules = Json::array({old});
    Write(file, AsBytes(config.dump()));
    Check(prepare().summary.conflicts == std::vector<std::uint64_t>{1}, "legacy family fallback");
}

void TestBdLimits(const fs::path& root) {
    const auto app = root / L"limits";
    const auto file = app / L"GDIB/filter_rules.json";
    fs::create_directories(file.parent_path());
    CreateCodex(file.parent_path() / L"codex.db");
    const auto prepare = [&] {
        return PrepareGrimToolsImport(app, LoadPrecisionRules(app), "测试", [] { return kBd; });
    };
    const auto base = Json::parse(prepare().output);
    auto config = base;
    auto& profile = config["profiles"][0];
    auto& rules = profile["precisionRules"];
    profile["generalRules"] = Json::array({rules[0]});
    auto& general = profile["generalRules"][0];
    Rejected([&] { ValidateFilterRules(AsBytes(config.dump())); }, L"编号");
    general["id"] = 5;
    general["conditions"][0]["kind"] = "item_stat";
    const auto broken = AsBytes(config.dump());
    Write(file, broken);
    Rejected(prepare, L"#5");
    Check(ReadFile(file, kMaxRulesSize) == broken, "bad existing general rule untouched");
    general["conditions"][0]["kind"] = "affix_stat";
    ValidateFilterRules(AsBytes(config.dump()));
    rules[0]["targetBaseRecords"] = "bad";
    Rejected([&] { ValidateFilterRules(AsBytes(config.dump())); }, L"格式");
    rules[0]["targetBaseRecords"] = Json::array();
    rules[0]["conditions"][0]["affixPaths"] = {false};
    Rejected([&] { ValidateFilterRules(AsBytes(config.dump())); }, L"格式");
    config = base;
    config["profiles"][0]["precisionRules"].erase(2);
    for (const auto id : {0ULL, 18446744073709551615ULL}) {
        config["nextRuleId"] = id;
        Rejected([&] { ValidateFilterRules(AsBytes(config.dump())); }, L"格式");
    }
    config["nextRuleId"] = kMaxRuleId;
    Write(file, AsBytes(config.dump()));
    Rejected(prepare, L"编号不足");

    // 先求出紧凑格式下新增一条的长度，再分别构造正好达到上限和超过一字节的输入。
    config["nextRuleId"] = 3;
    config["padding"] = "";
    Write(file, AsBytes(config.dump()));
    const auto length = Json::parse(prepare().output).dump().size();
    config["padding"] = std::string(kMaxRulesSize - length + 1, 'x');
    Write(file, AsBytes(config.dump()));
    Rejected(prepare, L"16 MiB");
    Check(ReadFile(file, kMaxRulesSize) == AsBytes(config.dump()), "oversize write preserves original");
    config["padding"].get_ref<std::string&>().pop_back();
    Write(file, AsBytes(config.dump()));
    const auto plan = prepare();
    Check(plan.output.size() == kMaxRulesSize, "compact output exactly at size limit");
    ApplyGrimToolsImport(app, plan);
    Check(DeletePrecisionRules(app, LoadPrecisionRules(app), {1}) == 1 && LoadPrecisionRules(app).rules.size() == 2,
          "delete from compact document stays readable");
}

void RunTests() {
    Check(std::wstring_view(EditionLabel(Edition::gdib)) == L"盒子" &&
          std::wstring_view(EditionName(Edition::gdib)) == L"GDIB", "keep the display name separate from the DLL name");
    const Sandbox sandbox;
    const auto app_data = sandbox.path / L"用户数据";
    const auto steamapps = sandbox.path / L"steamapps";
    const auto directory = steamapps / L"common" / L"Grim Dawn";
    const auto x64 = directory / L"x64";
    fs::create_directories(x64);
    Write(x64 / kGameExe, AsBytes("fictional game"));
    Write(x64 / L"Game.dll", Module(0x12345678));
    Write(x64 / L"Engine.dll", Module(0x12345679, "v9.8.7.6 (x64)"));
    Write(steamapps / L"appmanifest_219990.acf", AsBytes(R"("AppState" { "installdir" "Grim Dawn" "buildid" "12345" })"));
    auto game = ReadGame(directory);
    Check(game.version == L"9.8.7.6" && game.steam_build == 12345, "read actual engine version and Steam build");

    const auto manifest = AsBytes(R"({"gameVersion":"9.8.7.6","architecture":"x64","steamBuildId":12345,
      "modules":{"Game.dll":{"size":512,"peTimestamp":"0x12345678"},
                 "Engine.dll":{"size":512,"peTimestamp":"0x12345679"}}})");
    const auto gdia_proxy = Module(1, "gdia_proxy.log");
    const auto gdib_proxy = Module(2, "GDIB_WINMM_PROXY_V1");
    const auto zip_path = sandbox.path / L"动作产物.zip";
    Write(zip_path, Archive({{"GDIA.dll", Module(1)}, {"winmm.dll", gdia_proxy}, {"game-version.json", manifest}}));
    auto gdia = ReadPackage(zip_path);
    Check(gdia.edition == Edition::gdia, "read legacy GDIA package");
    const auto inner = Archive({{"GDIB.dll", Module(2)}, {"winmm.dll", gdib_proxy}, {"game-version.json", manifest},
                                {"../ignored.dll", Module(2)}});
    Write(zip_path, Archive({{"GDIB-v9.8.7.6.zip", inner}}));
    const auto gdib = ReadPackage(zip_path);
    Check(gdib.edition == Edition::gdib, "read nested Actions artifact");

    const Package* first_install_packages[] = {&gdia, &gdib};
    for (const auto* package : first_install_packages) {
        const std::wstring edition = EditionName(package->edition);
        const auto clean_root = sandbox.path / (L"first-install-" + edition);
        const auto clean_app_data = clean_root / L"LocalAppData";
        const auto clean_game = clean_root / L"Grim Dawn";
        fs::create_directories(clean_app_data);
        fs::create_directories(clean_game / L"x64");
        Check(!fs::exists(clean_app_data / L"GDIA") && !fs::exists(clean_app_data / L"GDIB"),
              "both product folders are absent before first installation");
        DeployFiles(clean_game, clean_app_data, *package);
        Check(ReadFile(clean_app_data / edition / (edition + L".dll"), 512) == package->payload &&
              ReadFile(clean_game / L"x64" / L"winmm.dll", 512) == package->proxy,
              "first installation creates its product folder and writes both DLLs");
        Check(!fs::exists(clean_app_data / (edition == L"GDIA" ? L"GDIB" : L"GDIA")),
              "first installation creates only the selected product folder");
    }
    Check(CompatibilityIssues(game, gdib).empty(), "compatible installation");
    ++game.game.size;
    ++game.engine.timestamp;
    game.steam_build = 12346;
    game.version = L"9.8.7.7";
    Check(CompatibilityIssues(game, gdib).size() == 4, "report version, build and both fingerprint mismatches");
    game = ReadGame(directory);
    game.steam_build.reset();
    game.version.clear();
    Check(CompatibilityIssues(game, gdib).empty() && GameVersionText(game, &gdib).find(L"9.8.7.6") != std::wstring::npos,
          "identify version by matching modules without a Steam manifest or version string");

    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"winmm.dll", gdib_proxy}}));
    Rejected([&] { ReadPackage(zip_path); }, L"game-version.json");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"winmm.dll", gdia_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"归属");

    auto proxy = x64 / L"winmm.dll";
    Write(proxy, Module(3, "third-party"));
    Rejected([&] { DeployFiles(directory, app_data, gdia); }, L"第三方");
    Check(ReadFile(proxy, 512) == Module(3, "third-party") && !fs::exists(app_data / L"GDIA"), "preserve foreign proxy");
    fs::remove(proxy);
    DeployFiles(directory, app_data, gdia);
    const auto legacy = app_data / L"GDIA" / L"GDIA.dll";
    const auto current = app_data / L"GDIB" / L"GDIB.dll";
    const auto save = legacy.parent_path() / L"items.gsv";
    Write(save, AsBytes("fictional inventory"));
    Check(ReadFile(legacy, 512) == gdia.payload && ReadFile(proxy, 512) == gdia_proxy, "fresh GDIA install");

    const auto blocked = CreateFileW(proxy.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(blocked != INVALID_HANDLE_VALUE, "lock existing proxy against replacement");
    try {
        Rejected([&] { DeployFiles(directory, app_data, gdib); }, L"已恢复");
        gdia.payload = Module(3);
        Rejected([&] { DeployFiles(directory, app_data, gdia); }, L"已恢复");
    } catch (...) {
        CloseHandle(blocked);
        throw;
    }
    CloseHandle(blocked);
    Check(!fs::exists(current) && ReadFile(legacy, 512) == Module(1) && ReadFile(proxy, 512) == gdia_proxy,
          "restore previous DLL on proxy replacement failure");
    DeployFiles(directory, app_data, gdib);
    Check(ReadFile(current, 512) == gdib.payload && ReadFile(proxy, 512) == gdib_proxy &&
          ReadFile(save, 512) == AsBytes("fictional inventory") && ReadFile(legacy, 512) == Module(1), "upgrade GDIA to GDIB");
    auto update = gdib;
    update.payload = Module(4);
    DeployFiles(directory, app_data, update);
    Check(ReadFile(current, 512) == update.payload, "replace existing GDIB payload");

    Rejected([&] { DeployFiles(directory, app_data, gdia); }, L"禁止降级");
    Check(ReadFile(current, 512) == update.payload && ReadFile(legacy, 512) == Module(1) &&
          ReadFile(proxy, 512) == gdib_proxy, "keep both editions intact on downgrade attempt");
    Rejected([&] { DeployFiles(directory, sandbox.path / L"other-user", gdia); }, L"禁止降级");
    fs::remove(proxy);
    Rejected([&] { DeployFiles(directory, app_data, gdia); }, L"禁止降级");

    TestMigration(sandbox.path);
    TestRules(sandbox.path);
    TestGrimTools(sandbox.path);
    TestBdInput();
    TestBdSnapshot(sandbox.path);
    TestBdCatalog(sandbox.path);
    TestBdAscended(sandbox.path);
    TestBdPriority(sandbox.path);
    TestBdLimits(sandbox.path);

    DeployFiles(directory, app_data, gdib);
    const auto gdib_data = current.parent_path();
    const auto gdib_save = gdib_data / L"items.gsv";
    const auto gdib_rules = gdib_data / L"filter_rules.json";
    Write(gdib_save, AsBytes("fictional GDIB inventory"));
    Write(gdib_rules, AsBytes("fictional GDIB rules"));
    fs::create_directories(gdib_data / L"steam" / L"00000");
    Write(gdib_data / L"steam" / L"00000" / L"items.wal", AsBytes("fictional cloud backup"));
    fs::create_directory(gdib_data / L"import");
    const auto pending = gdib_data / L"import" / L"iagd.wal";
    Write(pending, AsBytes("fictional import"));
    const auto character = sandbox.path / L"My Games" / L"Grim Dawn" / L"save" / L"main" / L"_Test" / L"player.gdc";
    fs::create_directories(character.parent_path());
    Write(character, AsBytes("fictional character"));
    const auto check_game = [&] {
        Check(ReadFile(x64 / kGameExe, 512) == AsBytes("fictional game") &&
              ReadFile(x64 / L"Game.dll", 512) == Module(0x12345678) &&
              ReadFile(character, 512) == AsBytes("fictional character"), "preserve game and character save");
    };
    Check(UninstallGdib(directory, app_data, true) && fs::exists(pending), "uninstall retains pending imports");
    check_game();
    Check(!UninstallGdib(directory, app_data, true), "repeated uninstall reports no change");
    Check(!fs::exists(proxy) && !fs::exists(current) && fs::exists(gdib_save) && fs::exists(gdib_rules) &&
          fs::exists(gdib_data / L"steam" / L"00000" / L"items.wal"), "uninstall and retain local data");

    DeployFiles(directory, app_data, gdib);
    const auto foreign_proxy = Module(3, "third-party proxy");
    Write(proxy, foreign_proxy);
    Check(UninstallGdib(directory, app_data, false), "uninstall removes local data on request");
    check_game();
    Check(!UninstallGdib(directory, app_data, false), "no files remain to remove");
    Check(!fs::exists(gdib_data) && ReadFile(proxy, 512) == foreign_proxy && fs::exists(legacy) && fs::exists(save),
          "uninstall and delete only GDIB data, preserving foreign proxy and legacy GDIA");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--check-package") {
            const auto package = ReadPackage(argv[2]);
            const auto game = ReadGame(argv[3]);
            Check(CompatibilityIssues(game, package).empty(), "package is incompatible with local game");
            std::wcout << EditionLabel(package.edition) << L" v" << game.version << L" / Steam build "
                       << game.steam_build.value_or(0) << L'\n';
        } else {
            RunTests();
            std::cout << u8"盒子助手测试通过。\n";
        }
        return 0;
    } catch (const Error& error) {
        const auto utf8 = fs::path(error.message).u8string();
        std::cerr << utf8 << '\n';
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
