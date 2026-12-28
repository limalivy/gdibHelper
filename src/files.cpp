#include "helper.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <fstream>

namespace helper {
namespace {
constexpr std::size_t kPeHeadersSize = sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER) + sizeof(WORD);
constexpr std::string_view kGdibWinmmMarker = "GDIB_WINMM_PROXY_V1";

template <typename T>
T At(const Bytes& bytes, std::size_t offset) {
    T value{};
    std::memcpy(&value, bytes.data() + offset, sizeof(value));
    return value;
}

bool Contains(const Bytes& bytes, std::string_view marker) {
    return std::search(bytes.begin(), bytes.end(), marker.begin(), marker.end()) != bytes.end();
}

bool Contains(const Bytes& bytes, std::wstring_view marker) {
    return Contains(bytes, std::string_view(reinterpret_cast<const char*>(marker.data()),
                                            marker.size() * sizeof(wchar_t)));
}

bool HasGdiaProxyMarkers(const Bytes& bytes) {
    return (Contains(bytes, "gdia_proxy.log") || Contains(bytes, L"gdia_proxy.log")) &&
           (Contains(bytes, "GDIA_DLL") || Contains(bytes, L"GDIA_DLL")) &&
           (Contains(bytes, "[proxy] GDIA.dll not found") || Contains(bytes, "[proxy] LoadLibrary"));
}
}

Bytes ReadFile(const fs::path& path, std::size_t limit) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        throw Error{L"无法读取文件：" + path.wstring()};
    }
    const auto size = static_cast<std::streamoff>(stream.tellg());
    if (size < 0 || static_cast<std::uint64_t>(size) > limit) {
        throw Error{L"文件大小超出读取范围：" + path.wstring()};
    }
    Bytes bytes(static_cast<std::size_t>(size));
    if (!stream.seekg(0) || (size != 0 && !stream.read(reinterpret_cast<char*>(bytes.data()), size))) {
        throw Error{L"读取失败：" + path.wstring()};
    }
    return bytes;
}

bool IsX64Dll(const Bytes& bytes) {
    if (bytes.size() < sizeof(IMAGE_DOS_HEADER)) {
        return false;
    }
    const auto dos = At<IMAGE_DOS_HEADER>(bytes, 0);
    if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < sizeof(IMAGE_DOS_HEADER)) {
        return false;
    }
    const auto offset = static_cast<std::size_t>(dos.e_lfanew);
    if (offset > bytes.size() || bytes.size() - offset < kPeHeadersSize ||
        At<DWORD>(bytes, offset) != IMAGE_NT_SIGNATURE) {
        return false;
    }
    const auto header = At<IMAGE_FILE_HEADER>(bytes, offset + sizeof(DWORD));
    return header.Machine == IMAGE_FILE_MACHINE_AMD64 && (header.Characteristics & IMAGE_FILE_DLL) != 0 &&
           header.SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER64) &&
           header.SizeOfOptionalHeader <= bytes.size() - offset - sizeof(DWORD) - sizeof(IMAGE_FILE_HEADER) &&
           At<WORD>(bytes, offset + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER)) == IMAGE_NT_OPTIONAL_HDR64_MAGIC;
}

Fingerprint ReadFingerprint(const Bytes& bytes) {
    if (!IsX64Dll(bytes)) {
        throw Error{L"文件不是有效的 Windows x64 DLL。"};
    }
    const auto offset = static_cast<std::size_t>(At<IMAGE_DOS_HEADER>(bytes, 0).e_lfanew);
    const auto header = At<IMAGE_FILE_HEADER>(bytes, offset + sizeof(DWORD));
    return {bytes.size(), header.TimeDateStamp};
}

ProxyKind IdentifyProxy(const Bytes& bytes) {
    if (!IsX64Dll(bytes)) {
        return ProxyKind::unknown;
    }
    const bool current = Contains(bytes, "GDIB_D3DCOMPILER43_PROXY_V1");
    const bool winmm = Contains(bytes, kGdibWinmmMarker);
    if (current && winmm) return ProxyKind::unknown;
    if (current) return ProxyKind::gdibD3dCompiler;
    if (winmm) return ProxyKind::gdibWinmm;
    if (HasGdiaProxyMarkers(bytes)) return ProxyKind::gdiaWinmm;
    return ProxyKind::unknown;
}

bool IsLegacyWinmmProxy(const Bytes& bytes) {
    // 安装时按旧版助手的规则识别 winmm.dll，并兼容已有的宽字符日志标记。
    return IsX64Dll(bytes) &&
           (Contains(bytes, kGdibWinmmMarker) || Contains(bytes, "gdia_proxy.log") ||
            Contains(bytes, "GDIA.dll") || HasGdiaProxyMarkers(bytes));
}

bool IsDottedVersion(std::string_view version) {
    if (version.empty() || version.size() > 31) {
        return false;
    }
    int dots = 0;
    bool digit = false;
    for (const char c : version) {
        if (c >= '0' && c <= '9') {
            digit = true;
        } else if (c == '.' && digit) {
            ++dots;
            digit = false;
        } else {
            return false;
        }
    }
    return digit && dots >= 1 && dots <= 3;
}
}
