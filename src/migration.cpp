#include "file_ops.h"
#include "iagd.h"

#include <bcrypt.h>
#include <miniz.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <set>

namespace helper {
namespace {
// 独立导入包复用 WAL v2 帧。基线留空，不能作为任何正式装备库的日志。
constexpr std::string_view kWalMagic = "GDIAWH02";
constexpr std::string_view kRecordMagic = "GDIAWR02";
constexpr std::string_view kImportTag = "IAGDIMP1";
constexpr std::size_t kHeaderSize = 64, kFrameHeader = 28;
constexpr std::size_t kMaxBytes = 100 * 1024 * 1024, kMaxItems = 500000;
constexpr std::uint32_t kExtensionBit = 1u << 31, kIagdTag = 0x49414744;
constexpr std::size_t kDigestSize = 32, kIagdTagSize = kDigestSize + sizeof(std::uint32_t);
using Digest = std::array<std::uint8_t, kDigestSize>;
using Json = nlohmann::json;
constexpr auto kHistory = L"helper-iagd-last.json";

// 摘要按批次去重，路径仅用于下次选择。提交成功不代表盒子已经完成导入。
struct SubmissionHistory {
    std::string source;
    std::set<std::string> batches;
};

std::string DigestHex(const Digest& digest) {
    constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(2 * digest.size());
    for (const auto byte : digest) {
        hex += digits[byte >> 4];
        hex += digits[byte & 15];
    }
    return hex;
}

std::optional<SubmissionHistory> ReadHistory(const fs::path& root) {
    try {
        SubmissionHistory history;
        if (!ExistingDirectory(root) || !ExistingFile(root / kHistory)) return history;
        const auto data = Json::parse(ReadFile(root / kHistory, kMaxBytes));
        history.source = data.at("source").get<std::string>();
        if (data.contains("batches")) {
            for (const auto& value : data.at("batches").get_ref<const Json::array_t&>()) {
                const auto& hex = value.get_ref<const std::string&>();
                if (hex.size() != kDigestSize * 2 || hex.find_first_not_of("0123456789abcdef") != hex.npos) {
                    return std::nullopt;
                }
                history.batches.insert(hex);
            }
        }
        // 旧版只有最后一批的 32 字节摘要。保留该字段供旧版读取。
        const auto& last = data.at("sha256");
        if (!last.is_array() || last.size() != kDigestSize) return std::nullopt;
        for (const auto& byte : last) {
            if (!byte.is_number_unsigned() || byte > 255) return std::nullopt;
        }
        history.batches.insert(DigestHex(last.get<Digest>()));
        return history;
    } catch (const Error&) {
        return std::nullopt;
    } catch (const Json::exception&) {
        return std::nullopt;
    }
}

std::string_view View(const Bytes& bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

template <typename T>
void Put(Bytes& bytes, T value) {
    const auto* start = reinterpret_cast<const std::uint8_t*>(&value);
    bytes.insert(bytes.end(), start, start + sizeof(value));
}

void PutVar(Bytes& bytes, std::uint64_t value) {
    while (value >= 128) {
        bytes.push_back(static_cast<std::uint8_t>((value & 127) | 128));
        value >>= 7;
    }
    bytes.push_back(static_cast<std::uint8_t>(value));
}

std::uint32_t Crc(std::string_view bytes, std::uint32_t initial = 0) {
    return static_cast<std::uint32_t>(mz_crc32(initial, reinterpret_cast<const unsigned char*>(bytes.data()),
                                             bytes.size()));
}

class IdentityHash {
public:
    IdentityHash() {
        if (BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            throw Error{L"无法初始化 IAGD 装备摘要。"};
        }
        if (BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG) < 0) {
            BCryptCloseAlgorithmProvider(algorithm_, 0);
            throw Error{L"无法初始化 IAGD 装备摘要。"};
        }
    }
    IdentityHash(const IdentityHash&) = delete;
    IdentityHash& operator=(const IdentityHash&) = delete;
    ~IdentityHash() {
        BCryptDestroyHash(hash_);
        BCryptCloseAlgorithmProvider(algorithm_, 0);
    }

    Digest Compute(PUCHAR data, std::size_t size) {
        Digest result{};
        if (BCryptHashData(hash_, data, static_cast<ULONG>(size), 0) < 0 ||
            BCryptFinishHash(hash_, result.data(), static_cast<ULONG>(result.size()), 0) < 0) {
            throw Error{L"无法计算 IAGD 装备摘要。"};
        }
        return result;
    }

private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

void PutString(Bytes& out, const std::string& value) {
    if (value.size() > 255 || value.find('\0') != value.npos ||
        (!value.empty() && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                              static_cast<int>(value.size()), nullptr, 0) == 0)) {
        throw Error{L"IAGD 装备的文本字段编码无效或超过 255 字节。"};
    }
    out.push_back(0);  // 原样 UTF-8，无静态目录前缀
    out.push_back(static_cast<std::uint8_t>(value.size()));
    out.insert(out.end(), value.begin(), value.end());
}

Bytes EncodeItem(const IagdItem& item, IdentityHash& hash, Digest& identity) {
    if (item.base.empty()) {
        throw Error{L"IAGD 装备缺少基础记录，迁移已停止。"};
    }
    Bytes body;
    PutString(body, item.base);
    std::uint32_t mask = kExtensionBit;
    const auto text = [&](unsigned bit, const std::string& value) {
        if (!value.empty()) {
            mask |= 1u << bit;
            PutString(body, value);
        }
    };
    const auto number = [&](unsigned bit, std::uint32_t value, bool fixed = false) {
        if (value != 0) {
            mask |= 1u << bit;
            if (fixed) {
                Put(body, value);
            } else {
                PutVar(body, value);
            }
        }
    };
    text(0, item.prefix);
    text(1, item.suffix);
    text(2, item.cloud_id);
    text(3, item.modifier);
    text(4, item.relic_bonus);
    number(5, item.hardcore ? 1u : 0u);
    text(6, item.ascendant1);
    number(7, item.seed_rerolls);
    number(8, item.relic_seed, true);
    text(9, item.materia);
    number(10, item.materia_combines);  // GDIB 重建 Replica 时从 var1 读取镶嵌进度
    text(11, item.transmute);
    number(13, item.affix_rerolls);
    text(14, item.enchantment);
    number(15, item.enchantment_seed, true);
    text(17, item.ascendant2);
    number(18, item.materia_combines);
    number(19, item.prefix_rarity);
    text(20, item.mod);

    Bytes key{static_cast<std::uint8_t>(item.cloud_id.empty() ? 0 : 1)};
    if (item.cloud_id.empty()) {
        Put(key, mask);
        Put(key, item.seed);
        Put(key, item.unknown);
        key.insert(key.end(), body.begin(), body.end());
    } else {
        key.push_back(item.hardcore ? 1 : 0);
        key.insert(key.end(), item.cloud_id.begin(), item.cloud_id.end());
    }
    identity = hash.Compute(key.data(), key.size());

    Bytes payload;
    PutVar(payload, mask);
    Put(payload, item.seed);
    PutVar(payload, item.created_at);
    payload.insert(payload.end(), body.begin(), body.end());
    PutVar(payload, kIagdTag);
    PutVar(payload, kIagdTagSize);
    payload.insert(payload.end(), identity.begin(), identity.end());
    Put(payload, item.unknown);  // IAGD 格式中未定义语义的字段，作为 TLV 原样保留
    return payload;
}

void AddRecord(Bytes& output, std::uint32_t seq, const Bytes& payload) {
    Bytes record(kRecordMagic.begin(), kRecordMagic.end());
    Put(record, seq);
    record.push_back(1);  // OP_ADD
    record.push_back(0);
    Put(record, static_cast<std::uint16_t>(payload.size()));
    Put(record, seq);  // 包内临时编号。正式 ID 由 GDIB 分配。
    Put(record, Crc(View(record)));
    Put(record, Crc(View(payload)));
    output.insert(output.end(), record.begin(), record.end());
    output.insert(output.end(), payload.begin(), payload.end());
}
}

IagdSources FindIagdSources(const fs::path& local_app_data, const fs::path& iagd_app_data) {
    IagdSources result;
    for (const auto& base : {iagd_app_data, local_app_data}) {
        if (!base.is_absolute()) continue;
        const auto directory = base / L"EvilSoft" / L"IAGD" / L"data";
        if (directory == result.data_directory) continue;
        if (result.data_directory.empty()) result.data_directory = directory;
        result.database = FindIagdDatabase(directory);
        if (!result.database.empty()) {
            result.data_directory = directory;
            break;
        }
    }
    const auto history = ReadHistory(GdibDirectory(local_app_data));
    if (history && !history->source.empty()) {
        const auto& text = history->source;
        if (text.find('\0') != text.npos) return result;
        const auto previous = fs::u8path(text);
        const auto ext = previous.extension();
        // 不因读取历史记录而主动连接网络共享。
        if (!previous.is_absolute() || previous.root_name().native().size() != 2 ||
            GetDriveTypeW(previous.root_path().c_str()) == DRIVE_REMOTE) return result;
        std::error_code ec;
        if ((_wcsicmp(ext.c_str(), L".ias") == 0 || _wcsicmp(ext.c_str(), L".db") == 0) &&
            _wcsicmp(previous.c_str(), result.database.c_str()) != 0 && fs::is_regular_file(previous, ec)) {
            result.previous = previous;
        }
    }
    return result;
}

void RequireNoPendingIagd(const fs::path& local_app_data) {
    const auto root = GdibDirectory(local_app_data);
    const auto directory = root / L"import";
    if (!ExistingDirectory(root) || !ExistingDirectory(directory)) return;
    // 只拦截盒子会接收的任务，避免把用户留在目录中的备份当作未完成任务。
    for (const auto& entry : fs::directory_iterator(directory)) {
        const auto name = entry.path().filename().wstring();
        if (_wcsicmp(name.c_str(), L"iagd.wal") == 0) {
            throw Error{L"已有待导入文件。请用目标账号启动或重启游戏，让新版盒子完成导入。按 F8 查看结果。"};
        }
        if (_wcsicmp(name.c_str(), L"iagd.local.wal") == 0) {
            throw Error{L"已有待导入文件，已绑定本地装备库。请使用原来的本地存档启动游戏，按 F8 查看提示。"};
        }
        if (name.size() > 9 && _wcsnicmp(name.c_str(), L"iagd.", 5) == 0 &&
            _wcsicmp(name.c_str() + name.size() - 4, L".wal") == 0 &&
            name.find_first_not_of(L"0123456789", 5) == name.size() - 4) {
            throw Error{L"已有待导入文件，已绑定 Steam 账号。请使用原账号和原存档启动游戏，按 F8 查看提示。"};
        }
    }

}

MigrationResult MigrateIagd(const fs::path& source, const fs::path& local_app_data,
                            const std::function<bool()>& confirm_repeat) {
    const OperationLock operation;
    RequireNoPendingIagd(local_app_data);
    const auto root = GdibDirectory(local_app_data);
    if (!ExistingDirectory(root)) fs::create_directory(root);
    const auto directory = root / L"import";
    if (!ExistingDirectory(directory)) fs::create_directory(directory);

    Bytes output(kHeaderSize, 0);
    std::uint32_t sequence = 0;
    MigrationResult result;
    IdentityHash hash;
    std::vector<Digest> identities;
    ReadIagdItems(source, [&](const IagdItem& item) {
        if (item.count == 0) {
            ++result.empty_stacks;
            return;
        }
        Digest identity{};
        const auto payload = EncodeItem(item, hash, identity);
        const auto count = item.count;
        if (count > kMaxItems - sequence) {
            throw Error{L"待导入装备超过 50 万件，请缩小 IAGD 导出范围。"};
        }
        if (payload.size() > 4096 || count > (kMaxBytes - output.size()) / (kFrameHeader + payload.size())) {
            throw Error{L"待导入文件超过 WAL 格式或 100 MiB 大小限制，请缩小 IAGD 导出范围。"};
        }
        // GDIB 取回时固定创建 1 件，IAGD 堆叠按实际数量拆成独立记录。
        identities.insert(identities.end(), count, identity);
        for (std::uint32_t copy = 0; copy < count; ++copy) {
            AddRecord(output, ++sequence, payload);
        }
        (item.hardcore ? result.hardcore : result.normal) += count;
    });
    if (result.normal + result.hardcore == 0) {
        return result;
    }

    // 与盒子按件抵扣的口径一致。忽略文件路径、行顺序、建档时间和堆叠分组。
    std::sort(identities.begin(), identities.end());
    const auto batch = hash.Compute(reinterpret_cast<PUCHAR>(identities.data()), identities.size() * sizeof(Digest));
    auto history = ReadHistory(root);
    const bool repeated = history && !history->batches.insert(DigestHex(batch)).second;
    if (repeated && (!confirm_repeat || !confirm_repeat())) {
        result.cancelled = true;
        return result;
    }

    std::memcpy(output.data(), kWalMagic.data(), kWalMagic.size());
    output[8] = 2;
    std::memcpy(output.data() + 48, &sequence, sizeof(sequence));
    std::memcpy(output.data() + 56, kImportTag.data(), kImportTag.size());
    const auto crc = Crc(View(output).substr(0, kHeaderSize));
    std::memcpy(output.data() + 12, &crc, sizeof(crc));

    std::string data;
    if (history) {
        data = Json{{"source", fs::absolute(source).u8string()}, {"sha256", batch}, {"batches", history->batches}}.dump();
    }
    result.pending = directory / L"iagd.wal";
    StagedFile staged(directory);
    staged.Write(output);
    if (!staged.MoveTo(result.pending, false)) {
        throw Error{WithWinError(L"无法提交 IAGD 待导入文件，未覆盖已有文件。", GetLastError())};
    }
    // 无法读全旧记录时保留原件，避免一次提交清空全部历史。
    if (!history || data.size() > kMaxBytes) return result;
    try {
        StagedFile record(root);
        record.Write(Bytes(data.begin(), data.end()));
        result.history_saved = record.MoveTo(root / kHistory);
    } catch (const Error&) {
        // 文件已经提交，记录写入失败只提示用户，不引导重复提交。
    }
    return result;
}
}
