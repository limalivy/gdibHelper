#include "helper.h"
#include "file_ops.h"

#include <windows.h>
#include <wininet.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <iterator>

namespace helper {
namespace {
using Json = nlohmann::json;

class InternetHandle {
public:
    explicit InternetHandle(HINTERNET handle = nullptr) : handle_(handle) {}
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    ~InternetHandle() {
        if (handle_) {
            InternetCloseHandle(handle_);
        }
    }
    HINTERNET get() const { return handle_; }
    bool valid() const { return handle_ != nullptr; }

private:
    HINTERNET handle_;
};

bool IsSpace(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\n' || c == L'\r' || c == L'\f' || c == 0x3000;
}

std::wstring Trim(std::wstring_view text) {
    while (!text.empty() && IsSpace(text.front())) text.remove_prefix(1);
    while (!text.empty() && IsSpace(text.back())) text.remove_suffix(1);
    return std::wstring(text);
}

std::wstring AsciiLower(std::wstring text) {
    for (auto& c : text) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return text;
}

bool IsIdChar(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

bool IsGrimToolsHost(const std::wstring& host) {
    return host == L"grimtools.com" || host == L"www.grimtools.com" ||
           host == L"grim.tools" || host == L"www.grim.tools";
}

std::string Field(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) return {};
    if (!it->is_string()) throw Error{L"BD 中的装备或词缀字段类型错误，已取消导入。"};
    const auto& path = it->get_ref<const std::string&>();
    if (path.size() > 512 || path.find("..") != std::string::npos ||
        std::any_of(path.begin(), path.end(), [](unsigned char c) { return c < 32; })) {
        throw Error{L"BD 中的装备或词缀路径无效。"};
    }
    return path;
}

void AddEquipment(const std::string& slot, const Json& value, std::vector<BuildEquipment>& out) {
    if (value.is_null()) return;
    if (!value.is_object()) {
        throw Error{L"GrimTools 返回的装备数据结构无法识别。"};
    }
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (it.key() == "item" || it.key() == "prefix" || it.key() == "suffix" ||
            it.key() == "ascendedAffix" ||
            it.key() == "component" || it.key() == "augment" || it.key() == "completionBonus" ||
            it.key() == "illusion" || it.key() == "seed" || it.key() == "relicBonus" ||
            it.key() == "relic" || it.key() == "transmute" || it.key() == "relicSeed" ||
            it.value().is_null() || it.value() == "") continue;
        throw Error{L"BD 包含当前不支持的装备字段，为避免放宽匹配，已取消导入。"};
    }
    BuildEquipment part{slot, Field(value, "item"), Field(value, "prefix"), Field(value, "suffix"),
                        Field(value, "ascendedAffix")};
    if (!part.item.empty()) out.push_back(std::move(part));
    else if (!part.prefix.empty() || !part.suffix.empty() || !part.ascendedAffix.empty())
        throw Error{L"BD 词缀缺少对应装备。"};
}
}

std::string GrimToolsIdFromInput(std::wstring_view input) {
    const auto text = Trim(input);
    if (text.empty()) {
        throw Error{L"请输入 GrimTools BD 链接或 BD 短码。"};
    }
    const auto lower = AsciiLower(text);
    std::wstring id;
    const auto marker = lower.find(L"/calc/");
    if (marker != std::wstring::npos) {
        auto host = lower.substr(0, marker);
        if (host.rfind(L"https://", 0) == 0) {
            host.erase(0, 8);
        } else if (host.rfind(L"http://", 0) == 0) {
            host.erase(0, 7);
        }
        const auto slash = host.find(L'/');
        if (slash != std::wstring::npos) host.resize(slash);
        if (host.find(L'@') != std::wstring::npos || !IsGrimToolsHost(host)) {
            throw Error{L"仅支持 GrimTools 计算器链接（包含 /calc/）或 BD 短码。"};
        }
        const auto start = marker + 6;
        auto end = start;
        while (end < text.size() && text[end] != L'/' && text[end] != L'?' && text[end] != L'#' &&
               !IsSpace(text[end])) {
            ++end;
        }
        id = text.substr(start, end - start);
    } else if (text.find(L':') == std::wstring::npos && text.find(L'/') == std::wstring::npos &&
               text.find(L'.') == std::wstring::npos) {
        id = text;
    } else {
        throw Error{L"仅支持 GrimTools 计算器链接（包含 /calc/）或 BD 短码。"};
    }
    if (id.empty() || id.size() > 32) {
        throw Error{L"无法识别的 GrimTools BD 短码。"};
    }
    for (const wchar_t c : id) {
        if (!IsIdChar(c)) {
            throw Error{L"BD 短码只能包含英文字母和数字。"};
        }
    }
    std::string code;
    for (const auto c : id) code.push_back(static_cast<char>(c));
    return code;
}

std::vector<BuildEquipment> ParseGrimToolsBuildData(const Bytes& data) {
    if (data.size() > kMaxBuildDataSize) throw Error{L"BD 数据超过 8 MiB。"};
    Json root;
    try {
        root = Json::parse(data, [](int depth, Json::parse_event_t, Json&) {
            if (depth > 64) {
                throw Error{L"GrimTools 返回的数据嵌套过深。"};
            }
            return true;
        });
    } catch (const Json::exception&) {
        throw Error{L"GrimTools 返回的数据不是有效的 BD JSON。请检查链接是否正确，或稍后重试。"};
    }
    if (!root.is_object()) {
        throw Error{L"GrimTools 返回的数据不是有效的 BD JSON。"};
    }
    const auto data_it = root.find("data");
    if (data_it == root.end() || !data_it->is_object()) {
        throw Error{L"GrimTools 返回的 BD 数据缺少 data 字段，链接可能已失效。"};
    }
    const auto equipment_it = data_it->find("equipment");
    if (equipment_it == data_it->end() || !equipment_it->is_object()) {
        throw Error{L"GrimTools 返回的 BD 数据缺少 equipment 字段，可能不是 BD 链接。"};
    }
    const auto& equipment = *equipment_it;
    std::vector<BuildEquipment> result;
    constexpr const char* kSlotOrder[] = {
        "weapon1", "weapon2", "weapon1Alt", "weapon2Alt", "head", "shoulders", "chest", "hands",
        "legs", "feet", "waist", "amulet", "ring1", "ring2", "medal", "relic"};
    std::size_t recognized = 0;
    for (const auto* slot : kSlotOrder) {
        const auto it = equipment.find(slot);
        if (it == equipment.end()) continue;
        AddEquipment(slot, *it, result);
        ++recognized;
    }
    if (recognized != equipment.size()) throw Error{L"BD 含有未知装备槽，已取消导入。"};
    return result;
}

void CheckGrimToolsResponse(unsigned status, const Bytes& data, std::wstring_view mitigation) {
    if (mitigation == L"challenge")
        throw GrimToolsChallenge{{L"GrimTools 要求通过浏览器验证。"}};
    if (status != 200) {
        std::wstring message = L"GrimTools 返回 HTTP " + std::to_wstring(status) + L"。";
        if (status == 403 || status == 429 || status == 503)
            message += L"站点可能限制了请求。可稍后重试或选择本地 BD JSON。";
        throw Error{message};
    }
    if (data.empty()) throw Error{L"GrimTools 没有返回 BD 数据。"};
    auto first = std::find_if_not(data.begin(), data.end(), [](auto c) { return c <= ' '; });
    if (first != data.end() && *first == '<')
        throw Error{L"GrimTools 返回了网页（可能需要验证），请稍后重试或使用本地 BD JSON。"};
}

std::wstring GrimToolsDataUrl(const std::string& id) {
    if (id.empty() || id.size() > 32) {
        throw Error{L"无法识别的 GrimTools BD 短码。"};
    }
    for (const char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            throw Error{L"BD 短码只能包含英文字母和数字。"};
        }
    }
    return L"https://www.grimtools.com/get_build_data.php?id=" + std::wstring(id.begin(), id.end());
}

Bytes FetchGrimToolsBuildData(const std::string& id, const std::function<bool()>& cancelled) {
    const auto check = [&] {
        if (cancelled && cancelled()) throw Error{L"已取消导入。"};
    };
    check();
    const auto url = GrimToolsDataUrl(id);
    const InternetHandle session(InternetOpenW(L"GDIBHelper/1.0.2", INTERNET_OPEN_TYPE_PRECONFIG,
                                               nullptr, nullptr, 0));
    if (!session.valid()) {
        throw Error{WithWinError(L"无法初始化网络访问。", GetLastError())};
    }
    DWORD timeout = 15000;
    const auto set_timeout = [&](DWORD option) {
        if (!InternetSetOptionW(session.get(), option, &timeout, sizeof(timeout)))
            throw Error{WithWinError(L"设置网络超时失败。", GetLastError())};
    };
    set_timeout(INTERNET_OPTION_CONNECT_TIMEOUT);
    timeout = 20000;
    set_timeout(INTERNET_OPTION_RECEIVE_TIMEOUT);
    set_timeout(INTERNET_OPTION_SEND_TIMEOUT);

    constexpr wchar_t headers[] = L"Accept: application/json\r\n";
    check();
    const InternetHandle request(InternetOpenUrlW(
        session.get(), url.c_str(), headers, static_cast<DWORD>(std::size(headers) - 1),
        INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_CACHE_WRITE |
            INTERNET_FLAG_PRAGMA_NOCACHE | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_AUTO_REDIRECT,
        0));
    if (!request.valid()) {
        throw Error{WithWinError(L"无法连接 GrimTools。请检查网络连接或代理设置。", GetLastError())};
    }
    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (!HttpQueryInfoW(request.get(), HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &status,
                        &status_size, nullptr)) {
        throw Error{WithWinError(L"无法读取 GrimTools 的响应状态。", GetLastError())};
    }
    check();
    wchar_t mitigation[64] = L"cf-mitigated";
    DWORD size = sizeof(mitigation);
    if (!HttpQueryInfoW(request.get(), HTTP_QUERY_CUSTOM, mitigation, &size, nullptr)) mitigation[0] = 0;
    if (status != 200) CheckGrimToolsResponse(status, {}, mitigation);
    Bytes bytes;
    std::uint8_t buffer[8192];
    for (;;) {
        check();
        DWORD read = 0;
        if (!InternetReadFile(request.get(), buffer, sizeof(buffer), &read)) {
            throw Error{WithWinError(L"读取 GrimTools 返回的数据失败。", GetLastError())};
        }
        if (read == 0) break;
        if (bytes.size() + read > kMaxBuildDataSize) {
            throw Error{L"GrimTools 返回的数据过大，无法导入。"};
        }
        bytes.insert(bytes.end(), buffer, buffer + read);
    }
    check();
    CheckGrimToolsResponse(status, bytes, mitigation);
    return bytes;
}
}
