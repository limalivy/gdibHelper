#include "helper.h"

#include <windows.h>

#include <charconv>

namespace helper {
namespace {
constexpr auto kSteamManifest = L"appmanifest_219990.acf";

// Steam 的 VDF 使用带引号的键值和花括号，路径中的反斜杠会被转义。
std::vector<std::string> ReadVdfValues(const fs::path& path, std::string_view wanted) {
    Bytes bytes;
    try {
        bytes = ReadFile(path, 2 * 1024 * 1024);
    } catch (const Error&) {
        return {};
    }
    const std::string text(bytes.begin(), bytes.end());
    std::vector<std::string> values;
    std::optional<std::string> key;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto c = text[i++];
        if (c == '{' || c == '}') {
            key.reset();
        } else if (c == '/' && i < text.size() && text[i] == '/') {
            const auto newline = text.find('\n', i);
            i = newline == std::string::npos ? text.size() : newline + 1;
        } else if (c == '"') {
            std::string token;
            while (i < text.size() && text[i] != '"') {
                if (text[i] == '\\' && i + 1 < text.size() &&
                    (text[i + 1] == '\\' || text[i + 1] == '"')) {
                    ++i;
                }
                token += text[i++];
            }
            if (i == text.size()) {
                break;
            }
            ++i;
            if (!key) {
                key = std::move(token);
            } else {
                if (*key == wanted) {
                    values.push_back(std::move(token));
                }
                key.reset();
            }
        }
    }
    return values;
}

fs::path ReadSteamRoot(HKEY hive, const wchar_t* subkey, const wchar_t* name, DWORD flags) {
    wchar_t path[32768]{};
    DWORD size = sizeof(path);
    if (RegGetValueW(hive, subkey, name, RRF_RT_REG_SZ | flags, nullptr, path, &size) == ERROR_SUCCESS) {
        return path;
    }
    return {};
}

fs::path GameFromManifest(const fs::path& manifest) {
    const auto names = ReadVdfValues(manifest, "installdir");
    if (names.size() != 1 || names.front().empty() || names.front() == "." || names.front() == ".." ||
        names.front().find_first_of("/\\:") != std::string::npos) {
        return {};
    }
    return manifest.parent_path() / L"common" / fs::u8path(names.front());
}

bool IsGameDirectory(const fs::path& directory) {
    std::error_code error;
    const auto x64 = directory / L"x64";
    return !directory.empty() && fs::is_regular_file(x64 / kGameExe, error) &&
           fs::is_regular_file(x64 / L"Game.dll", error) && fs::is_regular_file(x64 / L"Engine.dll", error);
}

std::optional<std::uint64_t> SteamBuild(const fs::path& directory) {
    const auto manifest = directory.parent_path().parent_path() / kSteamManifest;
    const auto installed = GameFromManifest(manifest);
    std::error_code error;
    if (installed.empty() || !fs::equivalent(directory, installed, error)) {
        return std::nullopt;
    }
    const auto builds = ReadVdfValues(manifest, "buildid");
    if (builds.size() == 1) {
        std::uint64_t build = 0;
        const auto& text = builds.front();
        const auto end = text.data() + text.size();
        const auto result = std::from_chars(text.data(), end, build);
        if (result.ec == std::errc{} && result.ptr == end && build != 0) {
            return build;
        }
    }
    return std::nullopt;
}

std::wstring EngineVersion(const Bytes& engine) {
    const std::string_view text(reinterpret_cast<const char*>(engine.data()), engine.size());
    constexpr std::string_view suffix{" (x64)\0", 7};
    std::wstring version;
    for (auto end = text.find(suffix); end != text.npos; end = text.find(suffix, end + suffix.size())) {
        auto start = end;
        while (start > 0 && end - start <= 31 &&
               ((text[start - 1] >= '0' && text[start - 1] <= '9') || text[start - 1] == '.')) {
            --start;
        }
        const auto candidate = text.substr(start, end - start);
        if (start < 2 || text[start - 1] != 'v' || text[start - 2] != '\0' || !IsDottedVersion(candidate)) {
            continue;
        }
        const std::wstring match(candidate.begin(), candidate.end());
        if (!version.empty() && version != match) {
            return {};
        }
        version = match;
    }
    return version;
}

bool SameFingerprint(const Fingerprint& a, const Fingerprint& b) {
    return a.size == b.size && a.timestamp == b.timestamp;
}

std::wstring FingerprintText(const Fingerprint& fingerprint) {
    wchar_t timestamp[11]{};
    swprintf_s(timestamp, L"0x%08X", fingerprint.timestamp);
    return std::to_wstring(fingerprint.size) + L" 字节 / " + timestamp;
}
}

fs::path FindSteamGame() {
    auto root = ReadSteamRoot(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", 0);
    if (root.empty()) {
        root = ReadSteamRoot(HKEY_LOCAL_MACHINE, L"Software\\Valve\\Steam", L"InstallPath", RRF_SUBKEY_WOW6432KEY);
    }
    if (root.empty()) {
        return {};
    }
    std::vector<fs::path> libraries{root};
    for (const auto& path : ReadVdfValues(root / L"steamapps" / L"libraryfolders.vdf", "path")) {
        libraries.push_back(fs::u8path(path));
    }
    for (const auto& library : libraries) {
        const auto directory = GameFromManifest(library / L"steamapps" / kSteamManifest);
        if (IsGameDirectory(directory)) {
            return directory;
        }
    }
    return {};
}

Game ReadGame(const fs::path& directory) {
    if (!IsGameDirectory(directory)) {
        throw Error{L"请选择 Grim Dawn 的安装目录（应包含 x64 子目录及游戏文件）。"};
    }
    const auto x64 = directory / L"x64";
    const auto game = ReadFingerprint(ReadFile(x64 / L"Game.dll", kMaxDllSize));
    const auto engine = ReadFile(x64 / L"Engine.dll", kMaxDllSize);
    return {directory, EngineVersion(engine), SteamBuild(directory), game, ReadFingerprint(engine)};
}

std::wstring GameVersionText(const Game& game, const Package* package) {
    std::wstring text = L"显示版本未知（x64）";
    if (!game.version.empty()) {
        text = L"v" + game.version + L"（x64）";
    } else if (package && CompatibilityIssues(game, *package).empty()) {
        text = L"v" + package->version + L"（x64，按模块指纹识别）";
    }
    if (game.steam_build) {
        text += L"  ·  Steam 构建 " + std::to_wstring(*game.steam_build);
    }
    return text;
}

std::vector<std::wstring> CompatibilityIssues(const Game& game, const Package& package) {
    std::vector<std::wstring> issues;
    if (!game.version.empty() && game.version != package.version) {
        issues.push_back(L"游戏为 v" + game.version + L"，安装包适配 v" + package.version + L"。");
    }
    if (game.steam_build && game.steam_build != package.steam_build) {
        issues.push_back(L"Steam 构建号：游戏 " + std::to_wstring(*game.steam_build) +
                         L"，安装包 " + std::to_wstring(package.steam_build) + L"。");
    }
    if (!SameFingerprint(game.game, package.game)) {
        issues.push_back(L"Game.dll：游戏 " + FingerprintText(game.game) + L"，安装包 " + FingerprintText(package.game));
    }
    if (!SameFingerprint(game.engine, package.engine)) {
        issues.push_back(L"Engine.dll：游戏 " + FingerprintText(game.engine) + L"，安装包 " + FingerprintText(package.engine));
    }
    return issues;
}
}
