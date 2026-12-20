#include "helper.h"
#include "file_ops.h"

#include <windows.h>
#include <wininet.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <set>

namespace helper {
namespace {
using Json = nlohmann::json;
constexpr std::size_t kMaxBuildDataSize = 8 * 1024 * 1024;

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
    if (it == object.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

void AddEquipment(const std::string& slot, const Json& value, std::vector<BuildEquipment>& out) {
    if (!value.is_object()) {
        throw Error{L"GrimTools 返回的装备数据结构无法识别。"};
    }
    auto item = Field(value, "item");
    if (item.empty()) return;
    out.push_back({slot, std::move(item), Field(value, "prefix"), Field(value, "suffix")});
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
    return std::string(id.begin(), id.end());
}

std::vector<BuildEquipment> ParseGrimToolsBuildData(const Bytes& data) {
    auto bytes = data;
    if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        bytes.erase(bytes.begin(), bytes.begin() + 3);
    }
    Json root;
    try {
        root = Json::parse(bytes, [](int depth, Json::parse_event_t, Json&) {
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
    std::set<std::string> seen;
    for (const auto* slot : kSlotOrder) {
        const auto it = equipment.find(slot);
        if (it == equipment.end()) continue;
        AddEquipment(slot, *it, result);
        seen.insert(slot);
    }
    for (auto it = equipment.begin(); it != equipment.end(); ++it) {
        if (seen.count(it.key()) != 0) continue;
        AddEquipment(it.key(), it.value(), result);
    }
    return result;
}

Bytes FetchGrimToolsBuildData(const std::string& id) {
    if (id.empty() || id.size() > 32) {
        throw Error{L"无法识别的 GrimTools BD 短码。"};
    }
    for (const char c : id) {
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'))) {
            throw Error{L"BD 短码只能包含英文字母和数字。"};
        }
    }
    const std::wstring url = L"https://www.grimtools.com/get_build_data.php?id=" +
                             std::wstring(id.begin(), id.end());
    const InternetHandle session(InternetOpenW(L"GDIBHelper/1.0.2", INTERNET_OPEN_TYPE_PRECONFIG,
                                               nullptr, nullptr, 0));
    if (!session.valid()) {
        throw Error{WithWinError(L"无法初始化网络访问。", GetLastError())};
    }
    DWORD timeout = 15000;
    InternetSetOptionW(session.get(), INTERNET_OPTION_CONNECT_TIMEOUT, &timeout, sizeof(timeout));
    timeout = 20000;
    InternetSetOptionW(session.get(), INTERNET_OPTION_RECEIVE_TIMEOUT, &timeout, sizeof(timeout));
    InternetSetOptionW(session.get(), INTERNET_OPTION_SEND_TIMEOUT, &timeout, sizeof(timeout));
    BOOL decoding = TRUE;
    InternetSetOptionW(session.get(), INTERNET_OPTION_HTTP_DECODING, &decoding, sizeof(decoding));

    const auto headers = L"User-Agent: GDIBHelper/1.0.2\r\nAccept: application/json\r\n";
    const InternetHandle request(InternetOpenUrlW(
        session.get(), url.c_str(), headers, -1,
        INTERNET_FLAG_SECURE | INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_UI | INTERNET_FLAG_NO_CACHE_WRITE |
            INTERNET_FLAG_PRAGMA_NOCACHE,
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
    if (status != 200) {
        std::wstring message = L"GrimTools 返回了错误（HTTP " + std::to_wstring(status) + L"）。";
        if (status == 403 || status == 429 || status == 503) {
            message += L"请求可能触发了 Cloudflare 人机验证，请稍后重试。";
        }
        throw Error{message};
    }
    Bytes bytes;
    std::uint8_t buffer[8192];
    for (;;) {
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
    if (bytes.empty()) {
        throw Error{L"GrimTools 没有返回 BD 数据。"};
    }
    return bytes;
}
}
