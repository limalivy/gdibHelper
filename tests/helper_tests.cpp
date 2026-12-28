#include "file_ops.h"

#include <windows.h>
#include <objbase.h>
#include <miniz.h>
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

void RunTests() {
    const Sandbox sandbox;
    const auto app_data = sandbox.path / L"用户数据";
    const auto steamapps = sandbox.path / L"steamapps";
    const auto directory = steamapps / L"common" / L"Grim Dawn";
    const auto x64 = directory / L"x64";
    fs::create_directories(x64);
    Write(x64 / kGameExe, AsBytes("fictional game"));
    Write(x64 / L"Game.dll", Module(0x12345678));
    Write(x64 / L"Engine.dll", Module(0x12345679, "v9.8.7.6 (x64)"));
    Write(steamapps / L"appmanifest_219990.acf", AsBytes(R"("AppState" {
        "installdir" "Grim Dawn" "buildid" "12345"
        "nested" { "other" { "buildid" "54321" } }
    })"));
    auto game = ReadGame(directory);
    Check(game.version == L"9.8.7.6" && game.steam_build == 12345, "read actual engine version and Steam build");

    const auto manifest = AsBytes(R"({"gameVersion":"9.8.7.6","architecture":"x64","steamBuildId":12345,
      "modules":{"Game.dll":{"size":512,"peTimestamp":"0x12345678"},
                 "Engine.dll":{"size":512,"peTimestamp":"0x12345679"}}})");
    auto gdia_proxy = Module(1, "GDIA_DLL [proxy] LoadLibrary");
    constexpr wchar_t gdia_log[] = L"gdia_proxy.log";
    std::memcpy(gdia_proxy.data() + 448, gdia_log, sizeof(gdia_log));
    const auto gdia_log_only = Module(1, "gdia_proxy.log");
    const auto gdia_dll_only = Module(1, "GDIA.dll");
    const auto old_proxy = Module(2, "GDIB_WINMM_PROXY_V1");
    const auto gdib_proxy = Module(3, "GDIB_D3DCOMPILER43_PROXY_V1");
    const auto mixed_proxy = Module(3, "GDIB_D3DCOMPILER43_PROXY_V1 GDIB_WINMM_PROXY_V1");
    const auto zip_path = sandbox.path / L"动作产物.zip";
    Write(zip_path, Archive({{"GDIA.dll", Module(1)}, {"winmm.dll", gdia_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"旧版");
    const auto inner = Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", gdib_proxy}, {"game-version.json", manifest},
                                {"../ignored.dll", Module(2)}});
    Write(zip_path, inner);
    Check(ReadPackage(zip_path).proxy == gdib_proxy, "read current GDIB release");
    Write(zip_path, Archive({{"GDIB-v9.8.7.6.zip", inner}}));
    const auto gdib = ReadPackage(zip_path);
    Check(gdib.proxy == gdib_proxy && gdib.payload == Module(2), "read nested Actions artifact");

    Check(MatchesBaseline(game, gdib), "compatible installation");
    const auto fingerprints = GameFingerprintText(game);
    Check(fingerprints.find(L"Game.dll：512 字节") != std::wstring::npos &&
          fingerprints.find(L"Engine.dll：512 字节") != std::wstring::npos &&
          fingerprints.find(L"0x12345678") != std::wstring::npos &&
          fingerprints.find(L"0x12345679") != std::wstring::npos, "display actual module fingerprints");

    const auto winmm = x64 / L"winmm.dll";
    const auto proxy = x64 / L"d3dcompiler_43.dll";
    const auto current = app_data / L"GDIB" / L"GDIB.dll";
    auto other_baseline = gdib;
    ++other_baseline.game.size;
    ++other_baseline.engine.timestamp;
    other_baseline.steam_build = 12346;
    other_baseline.version = L"9.8.7.7";
    Check(!MatchesBaseline(game, other_baseline), "recognize a different baseline");
    Check(!CheckInstallTarget(directory), "available target on first installation");
    InstallPackage(directory, app_data, other_baseline);
    Check(ReadFile(current, 512) == gdib.payload && ReadFile(proxy, 512) == gdib_proxy &&
          !fs::exists(winmm) && !fs::exists(app_data / L"GDIA") && CheckInstallTarget(directory),
          "allow first installation despite different version, Steam build and module fingerprints");
    Check(UninstallGdib(directory, app_data, true), "uninstall first installation");
    game = ReadGame(directory);
    game.steam_build.reset();
    game.version.clear();
    Check(MatchesBaseline(game, gdib) && GameVersionText(game, &gdib).find(L"9.8.7.6") != std::wstring::npos,
          "identify version by matching modules without a Steam manifest or version string");

    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", gdib_proxy}}));
    Rejected([&] { ReadPackage(zip_path); }, L"game-version.json");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"winmm.dll", old_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"d3dcompiler_43.dll");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", old_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"归属");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", mixed_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"归属");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", gdib_proxy},
                             {"winmm.dll", old_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"d3dcompiler_43.dll");
    Write(zip_path, Archive({{"GDIB.dll", Module(2)}, {"d3dcompiler_43.dll", gdib_proxy},
                             {"d3dcompiler_43.dll", old_proxy}, {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"重复");
    Write(zip_path, Archive({{"GDIB.dll", AsBytes("invalid")}, {"d3dcompiler_43.dll", gdib_proxy},
                             {"game-version.json", manifest}}));
    Rejected([&] { ReadPackage(zip_path); }, L"架构");

    const auto foreign_proxy = Module(3, "third-party proxy");
    const auto legacy = app_data / L"GDIA" / L"GDIA.dll";
    const auto save = legacy.parent_path() / L"items.gsv";
    fs::create_directories(legacy.parent_path());
    Write(legacy, Module(1));
    Write(save, AsBytes("fictional inventory"));
    const auto psapi = x64 / L"psapi.dll";
    const auto psapi_bytes = Module(1, "GDIB_PSAPI_PROXY_V1");
    Write(psapi, psapi_bytes);

    const auto lock_file = [](const fs::path& path) {
        const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(file != INVALID_HANDLE_VALUE, "lock against replacement and deletion");
        return Handle(file);
    };
    Write(winmm, old_proxy);
    Write(proxy, foreign_proxy);
    Rejected([&] { CheckInstallTarget(directory); }, L"d3dcompiler_43.dll");
    Rejected([&] { InstallPackage(directory, app_data, gdib); }, L"第三方");
    Check(ReadFile(proxy, 512) == foreign_proxy && ReadFile(winmm, 512) == old_proxy && !fs::exists(current),
          "preflight refuses an occupied target before removing winmm");
    fs::remove(proxy);
    for (const auto& locked_winmm : {old_proxy, gdia_log_only}) {
        Write(winmm, locked_winmm);
        const auto blocked = lock_file(winmm);
        Rejected([&] { InstallPackage(directory, app_data, gdib); }, L"无法删除旧版 winmm.dll，安装已停止。");
        Check(!fs::exists(current) && !fs::exists(proxy) && ReadFile(winmm, 512) == locked_winmm,
              "cannot deploy while legacy winmm cannot be removed");
    }
    Write(winmm, old_proxy);
    Write(proxy, gdib_proxy);
    {
        const auto blocked = lock_file(proxy);
        Rejected([&] { InstallPackage(directory, app_data, gdib); }, L"已恢复");
        Check(!fs::exists(current) && ReadFile(winmm, 512) == old_proxy && ReadFile(proxy, 512) == gdib_proxy,
              "roll back a new payload and restore winmm on failure");
    }
    Write(current, Module(1));
    for (const auto& target : {current, proxy}) {
        const auto blocked = lock_file(target);
        Rejected([&] { InstallPackage(directory, app_data, gdib); }, L"已恢复");
        Check(ReadFile(current, 512) == Module(1) && ReadFile(winmm, 512) == old_proxy &&
              ReadFile(proxy, 512) == gdib_proxy, "restore all DLLs if either destination is locked");
    }

    fs::remove(proxy);
    InstallPackage(directory, app_data, gdib);
    Check(!fs::exists(winmm) && ReadFile(current, 512) == gdib.payload && ReadFile(proxy, 512) == gdib_proxy &&
          ReadFile(save, 512) == AsBytes("fictional inventory") && ReadFile(legacy, 512) == Module(1),
          "upgrade old GDIB and preserve GDIA data");
    auto update = gdib;
    update.payload = Module(4);
    InstallPackage(directory, app_data, update);
    Check(ReadFile(current, 512) == update.payload, "replace existing GDIB payload");

    for (const auto& legacy_winmm : {gdia_proxy, gdia_log_only, gdia_dll_only, mixed_proxy}) {
        Write(winmm, legacy_winmm);
        InstallPackage(directory, app_data, gdib);
        Check(!fs::exists(winmm) && ReadFile(proxy, 512) == gdib.proxy && ReadFile(current, 512) == gdib.payload,
              "remove winmm recognized by previous helpers before deploying the new DLLs");
    }
    Check(ReadFile(legacy, 512) == Module(1) && ReadFile(save, 512) == AsBytes("fictional inventory") &&
          ReadFile(psapi, 512) == psapi_bytes, "preserve GDIA data and psapi while removing the legacy proxy");

    TestMigration(sandbox.path);

    Write(winmm, foreign_proxy);
    InstallPackage(directory, app_data, gdib);
    Check(ReadFile(winmm, 512) == foreign_proxy, "leave third-party winmm intact during installation");
    const auto gdib_data = current.parent_path();
    const auto gdib_save = gdib_data / L"items.gsv";
    const auto history = gdib_data / L"helper-iagd-last.json";
    Write(gdib_save, AsBytes("fictional GDIB inventory"));
    Write(history, AsBytes("fictional import history"));
    fs::create_directories(gdib_data / L"steam" / L"00000");
    Write(gdib_data / L"steam" / L"00000" / L"items.wal", AsBytes("fictional cloud backup"));
    fs::create_directory(gdib_data / L"import");
    const auto pending = gdib_data / L"import" / L"iagd.wal";
    Write(pending, AsBytes("fictional import"));
    Write(winmm, old_proxy);
    InstallPackage(directory, app_data, update);
    Check(!fs::exists(winmm) && ReadFile(gdib_save, 512) == AsBytes("fictional GDIB inventory") &&
          ReadFile(history, 512) == AsBytes("fictional import history") &&
          ReadFile(pending, 512) == AsBytes("fictional import") &&
          ReadFile(gdib_data / L"steam" / L"00000" / L"items.wal", 512) == AsBytes("fictional cloud backup"),
          "upgrade preserves inventory, submission history, pending imports and local cloud files");
    Write(winmm, foreign_proxy);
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
    Check(!fs::exists(proxy) && !fs::exists(current) && ReadFile(winmm, 512) == foreign_proxy &&
          fs::exists(gdib_save) && fs::exists(history) &&
          fs::exists(gdib_data / L"steam" / L"00000" / L"items.wal"), "uninstall and retain local data");

    InstallPackage(directory, app_data, gdib);
    Write(winmm, old_proxy);
    Write(proxy, foreign_proxy);
    Check(UninstallGdib(directory, app_data, false), "uninstall removes local data on request");
    check_game();
    Check(!UninstallGdib(directory, app_data, false), "no files remain to remove");
    Check(!fs::exists(gdib_data) && !fs::exists(winmm) && ReadFile(proxy, 512) == foreign_proxy &&
          fs::exists(legacy) && fs::exists(save) && ReadFile(psapi, 512) == psapi_bytes,
          "uninstall and delete only GDIB data, preserving foreign proxy and legacy GDIA");
    Write(winmm, gdia_proxy);
    Check(!UninstallGdib(directory, app_data, true) && ReadFile(winmm, 512) == gdia_proxy,
          "uninstall does not remove a GDIA installation");
    Write(winmm, gdib_proxy);
    Write(proxy, old_proxy);
    Check(!UninstallGdib(directory, app_data, true) && ReadFile(proxy, 512) == old_proxy &&
          ReadFile(winmm, 512) == gdib_proxy, "never uninstall proxies with mismatched names and markers");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--check-package") {
            const auto package = ReadPackage(argv[2]);
            const auto game = ReadGame(argv[3]);
            std::cout << fs::path(GameVersionText(game, &package) + L"\n" + GameFingerprintText(game)).u8string()
                      << (MatchesBaseline(game, package) ? "\nBaseline match\n" : "\nBaseline differs\n");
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
