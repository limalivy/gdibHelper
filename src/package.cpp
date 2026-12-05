#include "helper.h"

#include <miniz.h>
#include <nlohmann/json.hpp>

#include <charconv>
#include <map>

namespace helper {
namespace {
using Json = nlohmann::json;
constexpr auto kMaxArchiveSize = 128 * 1024 * 1024;

class Zip {
public:
    explicit Zip(const Bytes& bytes) {
        if (!mz_zip_reader_init_mem(&archive_, bytes.data(), bytes.size(), 0)) {
            throw Error{L"无法读取 ZIP 文件。请重新下载 Actions 产物或发布包。"};
        }
    }

    Zip(const Zip&) = delete;
    Zip& operator=(const Zip&) = delete;
    ~Zip() { mz_zip_reader_end(&archive_); }

    std::map<std::string, mz_uint> Entries() {
        const auto count = mz_zip_reader_get_num_files(&archive_);
        if (count > 4096) {
            throw Error{L"ZIP 中的条目过多。请选择官方安装包。"};
        }
        std::map<std::string, mz_uint> entries;
        for (mz_uint index = 0; index < count; ++index) {
            char name[512]{};
            const auto length = mz_zip_reader_get_filename(&archive_, index, name, sizeof(name));
            if (length <= 1 || length > sizeof(name)) {
                continue;
            }
            const std::string_view entry(name, length - 1);
            const bool inner_zip = entry.size() > 4 && entry.substr(entry.size() - 4) == ".zip" &&
                                   entry.find_first_of("/\\:") == entry.npos && entry.find('\0') == entry.npos;
            if (inner_zip || entry == "GDIA.dll" || entry == "GDIB.dll" ||
                entry == "winmm.dll" || entry == "game-version.json") {
                if (!entries.emplace(entry, index).second) {
                    throw Error{L"ZIP 中的安装条目重复。"};
                }
            }
        }
        return entries;
    }

    Bytes Extract(mz_uint index, std::size_t limit) {
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&archive_, index, &stat) || stat.m_is_directory ||
            stat.m_uncomp_size == 0 || stat.m_uncomp_size > limit) {
            throw Error{L"ZIP 中的安装条目类型或大小无效。"};
        }
        Bytes bytes(static_cast<std::size_t>(stat.m_uncomp_size));
        if (!mz_zip_reader_extract_to_mem(&archive_, index, bytes.data(), bytes.size(), 0)) {
            throw Error{L"无法解压或校验 ZIP 中的安装条目。请重新下载安装包。"};
        }
        return bytes;
    }

private:
    mz_zip_archive archive_{};
};

std::uint64_t PositiveInteger(const Json& value) {
    if (!value.is_number_unsigned() || value == 0) {
        throw Error{L"game-version.json 中的数字字段无效。"};
    }
    return value.get<std::uint64_t>();
}

Fingerprint ParseFingerprint(const Json& value) {
    const auto size = PositiveInteger(value.at("size"));
    const auto text = value.at("peTimestamp").get<std::string>();
    if (text.size() != 10 || text.substr(0, 2) != "0x") {
        throw Error{L"game-version.json 中的 PE 时间戳无效。"};
    }
    std::uint32_t timestamp = 0;
    const auto end = text.data() + text.size();
    const auto result = std::from_chars(text.data() + 2, end, timestamp, 16);
    if (result.ec != std::errc{} || result.ptr != end || timestamp == 0) {
        throw Error{L"game-version.json 中的 PE 时间戳无效。"};
    }
    return {size, timestamp};
}

Package ReadArchive(const Bytes& bytes, bool allow_wrapper) {
    Zip zip(bytes);
    const auto entries = zip.Entries();
    if (allow_wrapper && entries.size() == 1 && entries.begin()->first.size() > 4 &&
        entries.begin()->first.substr(entries.begin()->first.size() - 4) == ".zip") {
        return ReadArchive(zip.Extract(entries.begin()->second, kMaxArchiveSize), false);
    }
    const auto gdia = entries.find("GDIA.dll");
    const auto gdib = entries.find("GDIB.dll");
    const auto proxy = entries.find("winmm.dll");
    const auto manifest = entries.find("game-version.json");
    if ((gdia == entries.end()) == (gdib == entries.end()) || proxy == entries.end() || manifest == entries.end()) {
        throw Error{L"安装包需要包含一份 GDIA.dll 或 GDIB.dll、winmm.dll 和 game-version.json。"};
    }
    const auto manifest_bytes = zip.Extract(manifest->second, 64 * 1024);
    const auto edition = gdib != entries.end() ? Edition::gdib : Edition::gdia;
    Package package{};
    package.edition = edition;
    try {
        const auto json = Json::parse(manifest_bytes, [](int depth, Json::parse_event_t, Json&) {
            if (depth > 8) {
                throw Error{L"game-version.json 的嵌套层级超出范围。"};
            }
            return true;
        });
        const auto version = json.at("gameVersion").get<std::string>();
        if (!IsDottedVersion(version) || json.at("architecture") != "x64") {
            throw Error{L"game-version.json 中的游戏版本或架构无效。"};
        }
        package.version.assign(version.begin(), version.end());
        package.steam_build = PositiveInteger(json.at("steamBuildId"));
        const auto& modules = json.at("modules");
        package.game = ParseFingerprint(modules.at("Game.dll"));
        package.engine = ParseFingerprint(modules.at("Engine.dll"));
    } catch (const Json::exception&) {
        throw Error{L"无法读取 game-version.json，请使用完整的官方安装包。"};
    }
    package.payload = zip.Extract((edition == Edition::gdib ? gdib : gdia)->second, kMaxDllSize);
    package.proxy = zip.Extract(proxy->second, kMaxDllSize);
    if (!IsX64Dll(package.payload) || ProxyEdition(package.proxy) != edition) {
        throw Error{L"安装包中的 DLL 架构或 winmm.dll 归属与 GDIA/GDIB 不符。"};
    }
    return package;
}
}

Package ReadPackage(const fs::path& path) {
    if (_wcsicmp(path.extension().c_str(), L".zip") != 0) {
        throw Error{L"请拖入一个 .zip 文件。"};
    }
    return ReadArchive(ReadFile(path, kMaxArchiveSize), true);
}
}
