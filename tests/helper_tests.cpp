#include "helper.h"

#include <windows.h>
#include <objbase.h>
#include <miniz.h>

#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>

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
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--check-package") {
            const auto package = ReadPackage(argv[2]);
            const auto game = ReadGame(argv[3]);
            Check(CompatibilityIssues(game, package).empty(), "package is incompatible with local game");
            std::wcout << EditionName(package.edition) << L" v" << game.version << L" / Steam build "
                       << game.steam_build.value_or(0) << L'\n';
        } else {
            RunTests();
            std::cout << "GDIB Helper tests passed.\n";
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
