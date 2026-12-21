#include "bd_dialog.h"

#include "file_ops.h"
#include "helper.h"
#include "resource.h"

#include <commctrl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <exception>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helper {
namespace {
constexpr auto kTitle = L"从 GrimTools 导入 BD 过滤规则";

std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const auto size = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size);
    return result;
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) return {};
    const auto size =
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        throw Error{L"无法编码备注文本。"};
    }
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(), size, nullptr, nullptr);
    return result;
}

std::wstring ControlText(HWND window, int id) {
    const auto control = GetDlgItem(window, id);
    if (!control) return {};
    const auto length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    const auto copied = GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
    text.resize(static_cast<std::size_t>(copied));
    return text;
}

std::wstring Lower(std::wstring text) {
    if (!text.empty()) {
        CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    }
    return text;
}

struct UiRule {
    std::uint64_t id = 0;
    std::wstring baseName;
    std::wstring affixes;
    std::wstring remark;
    std::wstring status;
    std::wstring targets;
};

struct RemarkChoice {
    std::wstring label;
    std::optional<std::wstring> value;
};

struct DialogState {
    PrecisionRuleList snapshot;
    std::vector<UiRule> rules;
    std::atomic<bool> cancelled{false};
    bool closing = false;
    ULONGLONG deadline = 0;
    std::future<BdImportPlan> pending;
    std::vector<RemarkChoice> remarks;
    HWND list = nullptr;
    bool refreshing = false;
    bool suppressFilters = false;
};

void AddColumn(HWND list, int index, const wchar_t* text, int width) {
    LVCOLUMNW column{};
    column.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
    column.pszText = const_cast<wchar_t*>(text);
    column.cx = width;
    column.iSubItem = index;
    if (ListView_InsertColumn(list, index, &column) == -1) {
        throw Error{L"无法创建规则列表的列。"};
    }
}

HWND CreateRuleList(HWND window) {
    const auto host = GetDlgItem(window, IDC_BD_LIST_HOST);
    if (!host) {
        throw Error{L"规则列表区域未创建。"};
    }
    RECT rect{};
    GetWindowRect(host, &rect);
    MapWindowPoints(HWND_DESKTOP, window, reinterpret_cast<POINT*>(&rect), 2);
    const auto list = CreateWindowExW(
        WS_EX_CLIENTEDGE, L"SysListView32", L"",
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LVS_REPORT | LVS_SHOWSELALWAYS, rect.left, rect.top,
        rect.right - rect.left, rect.bottom - rect.top, window,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_BD_LIST)), GetModuleHandleW(nullptr), nullptr);
    if (!list) {
        throw Error{WithWinError(L"无法创建规则列表窗口。", GetLastError())};
    }
    ShowWindow(host, SW_HIDE);
    ListView_SetExtendedListViewStyle(
        list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_CHECKBOXES | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    const auto font = reinterpret_cast<HFONT>(
        SendMessageW(window, WM_GETFONT, 0, 0));
    SendMessageW(list, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    RECT client{};
    GetClientRect(list, &client);
    // 为长列表的竖向滚动条预留空间，默认显示全部五列，长内容可悬停查看。
    const int width = client.right - client.left - GetSystemMetricsForDpi(SM_CXVSCROLL, GetDpiForWindow(list));
    AddColumn(list, 0, L"装备名", width * 25 / 100);
    AddColumn(list, 1, L"编号 / 动作 / 档位", width * 20 / 100);
    AddColumn(list, 2, L"词缀与条件", width * 22 / 100);
    AddColumn(list, 3, L"备注", width * 13 / 100);
    AddColumn(list, 4, L"目标路径（DBR）", width * 20 / 100);
    return list;
}

void UpdateSelectionInfo(HWND window, const DialogState& state) {
    const auto visible = state.list ? std::max(0, ListView_GetItemCount(state.list)) : 0;
    std::size_t checked = 0;
    if (state.list) {
        for (int i = 0; i < visible; ++i) {
            if ((ListView_GetItemState(state.list, i, LVIS_STATEIMAGEMASK) >> 12) == 2) {
                ++checked;
            }
        }
    }
    const auto text = L"共 " + std::to_wstring(state.rules.size()) + L" 条，显示 " +
                      std::to_wstring(visible) + L" 条，已选 " + std::to_wstring(checked) + L" 条";
    SetDlgItemTextW(window, IDC_BD_COUNT, text.c_str());
    EnableWindow(GetDlgItem(window, IDC_BD_DELETE), checked > 0 && !state.pending.valid());
}

void RefreshList(HWND window, DialogState& state) {
    if (!state.list) return;
    const auto item_filter = Lower(ControlText(window, IDC_BD_FILTER_ITEM));
    const auto affix_filter = Lower(ControlText(window, IDC_BD_FILTER_AFFIX));
    std::optional<std::wstring> remark_filter;
    const auto combo = GetDlgItem(window, IDC_BD_FILTER_REMARK);
    const auto selection = combo ? static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0)) : CB_ERR;
    if (selection > 0 && static_cast<std::size_t>(selection) < state.remarks.size()) {
        remark_filter = state.remarks[static_cast<std::size_t>(selection)].value;
    }
    state.refreshing = true;
    SendMessageW(state.list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(state.list);
    for (std::size_t i = 0; i < state.rules.size(); ++i) {
        const auto& rule = state.rules[i];
        if (!item_filter.empty() && Lower(rule.baseName).find(item_filter) == std::wstring::npos) continue;
        if (!affix_filter.empty() && Lower(rule.affixes).find(affix_filter) == std::wstring::npos) continue;
        if (remark_filter && rule.remark != *remark_filter) continue;
        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = ListView_GetItemCount(state.list);
        item.pszText = const_cast<wchar_t*>(rule.baseName.c_str());
        // Win32 的 LPARAM 放不下完整的规则 ID，只用作本次快照的行号。
        item.lParam = static_cast<LPARAM>(i);
        const auto position = ListView_InsertItem(state.list, &item);
        if (position < 0) continue;
        ListView_SetItemText(state.list, position, 1, const_cast<wchar_t*>(rule.status.c_str()));
        ListView_SetItemText(state.list, position, 2, const_cast<wchar_t*>(rule.affixes.c_str()));
        ListView_SetItemText(state.list, position, 3, const_cast<wchar_t*>(rule.remark.c_str()));
        ListView_SetItemText(state.list, position, 4, const_cast<wchar_t*>(rule.targets.c_str()));
        ListView_SetItemState(state.list, position, INDEXTOSTATEIMAGEMASK(1), LVIS_STATEIMAGEMASK);
    }
    SendMessageW(state.list, WM_SETREDRAW, TRUE, 0);
    state.refreshing = false;
    InvalidateRect(state.list, nullptr, TRUE);
    UpdateSelectionInfo(window, state);
}

void RebuildRemarkChoices(HWND window, DialogState& state, bool reset_to_all) {
    const auto combo = GetDlgItem(window, IDC_BD_FILTER_REMARK);
    if (!combo) return;
    std::optional<std::wstring> previous;
    const auto old_selection = static_cast<int>(SendMessageW(combo, CB_GETCURSEL, 0, 0));
    if (!reset_to_all && old_selection > 0 && static_cast<std::size_t>(old_selection) < state.remarks.size()) {
        previous = state.remarks[static_cast<std::size_t>(old_selection)].value;
    }
    std::set<std::wstring> values;
    for (const auto& rule : state.rules) values.insert(rule.remark);
    std::vector<RemarkChoice> choices;
    choices.push_back({L"全部备注", std::nullopt});
    for (const auto& value : values) {
        choices.push_back({value.empty() ? L"(无备注)" : value, value});
    }
    state.remarks = std::move(choices);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    int selection = 0;
    for (std::size_t i = 0; i < state.remarks.size(); ++i) {
        SendMessageW(combo, CB_ADDSTRING, 0,
                     reinterpret_cast<LPARAM>(state.remarks[i].label.c_str()));
        if (previous && state.remarks[i].value == previous) {
            selection = static_cast<int>(i);
        }
    }
    SendMessageW(combo, CB_SETCURSEL, static_cast<WPARAM>(selection), 0);
}

void ReloadAll(HWND window, DialogState& state, bool reset_remark_to_all) {
    auto snapshot = LoadPrecisionRules(LocalAppData());
    std::vector<UiRule> rules;
    rules.reserve(snapshot.rules.size());
    for (const auto& view : snapshot.rules) {
        rules.push_back({view.id, Utf8ToWide(view.baseName), Utf8ToWide(view.affixes), Utf8ToWide(view.remark),
                         Utf8ToWide(view.status), Utf8ToWide(view.targets)});
    }
    state.snapshot = std::move(snapshot);
    const auto status = L"当前方案「" + Utf8ToWide(state.snapshot.profileName) +
        (state.snapshot.enabled ? L"」，过滤已开启。" : L"」，过滤已关闭。需在盒子过滤页开启。");
    SetDlgItemTextW(window, IDC_BD_STATUS, status.c_str());
    state.rules = std::move(rules);
    RebuildRemarkChoices(window, state, reset_remark_to_all);
    RefreshList(window, state);
}

constexpr UINT_PTR kPollImport = 1;

void Busy(HWND window, DialogState& state, bool busy) {
    for (int control : {IDOK, IDC_BD_LOCAL, IDC_BD_REFRESH, IDC_BD_LINK, IDC_BD_REMARK})
        EnableWindow(GetDlgItem(window, control), !busy);
    SetDlgItemTextW(window, IDCANCEL, busy ? L"取消导入" : L"关闭");
    UpdateSelectionInfo(window, state);
}

void ImportBuild(HWND window, DialogState& state, bool local, Bytes verified = {}) {
    if (state.pending.valid()) return;
    const auto root = LocalAppData();
    const auto remark = WideToUtf8(ControlText(window, IDC_BD_REMARK));
    const auto file = local ? ChooseGrimToolsJson(window) : fs::path{};
    if (local && file.empty()) return;
    const bool online = !local && verified.empty();
    const auto id = online ? GrimToolsIdFromInput(ControlText(window, IDC_BD_LINK)) : std::string{};
    state.cancelled = false;
    state.deadline = GetTickCount64() + 45000;
    if (!SetTimer(window, kPollImport, 100, nullptr)) throw Error{L"无法启动导入进度检查。"};
    try {
        // 任务期间禁止替换快照。工作线程只准备数据，不访问窗口，也不写入配置。
        state.pending = std::async(std::launch::async, [&state, root, remark, id, file, data = std::move(verified)]() mutable {
            const auto cancelled = [&] { return state.cancelled.load() || GetTickCount64() >= state.deadline; };
            return PrepareGrimToolsImport(root, state.snapshot, remark, [&] {
                if (cancelled()) throw Error{L"已取消导入。"};
                if (!data.empty()) return std::move(data);
                return file.empty() ? FetchGrimToolsBuildData(id, cancelled) : ReadFile(file, kMaxBuildDataSize);
            });
        });
    } catch (...) {
        KillTimer(window, kPollImport);
        throw;
    }
    Busy(window, state, true);
    SetDlgItemTextW(window, IDC_BD_STATUS, online ? L"正在检查配置并获取 GrimTools 数据…" : L"正在检查 BD 数据…");
}

std::wstring Preview(const DialogState& state, const BdImportPlan& plan) {
    const auto& summary = plan.summary;
    const auto langEnd = plan.catalogStamp.find('|', 1);
    std::wstring text = L"方案「" + Utf8ToWide(state.snapshot.profileName) + L"」 · 原版及资料片图鉴 " +
                        Utf8ToWide(plan.catalogStamp.substr(1, langEnd - 1)) +
                        L"\n读取 " + std::to_wstring(summary.equipment) + L" 件，拟新增 " +
                        std::to_wstring(summary.added) + L" 条，重复 " + std::to_wstring(summary.duplicates) +
                        L" 条。\n同一底材的前缀、后缀、飞升词缀任一命中即显示，紫装仅按底材。";
    if (!state.snapshot.enabled) text += L"\n过滤总开关已关闭，请在盒子过滤页开启。";
    if (summary.relics) text += L"\n跳过 " + std::to_wstring(summary.relics) + L" 件圣物（不参与地面过滤）。";
    if (summary.unresolved) {
        text += L"\n无法核对，跳过 " + std::to_wstring(summary.unresolved) + L" 项。";
        for (std::size_t i = 0; i < std::min<std::size_t>(3, summary.skipped.size()); ++i)
            text += L"\n" + Utf8ToWide(summary.skipped[i]).substr(0, 100);
    }
    const auto ids = [&](const wchar_t* title, const std::vector<std::uint64_t>& rules) {
        if (rules.empty()) return;
        text += L"\n" + std::wstring(title);
        for (std::size_t i = 0; i < std::min<std::size_t>(6, rules.size()); ++i)
            text += L" #" + std::to_wstring(rules[i]);
        if (rules.size() > 6) text += L" 等 " + std::to_wstring(rules.size()) + L" 条";
    };
    ids(L"以下隐藏规则可能优先命中，目标仍会被隐藏", summary.conflicts);
    ids(L"以下规则可能优先执行其他动作", summary.otherActions);
    ids(L"已有相似规则已停用", summary.disabled);
    ids(L"已有其他显示规则覆盖", summary.covered);
    ids(L"以下规则的词缀档位集合有差异", summary.changedTiers);
    if (!summary.changedTiers.empty()) text += L"\n旧档位仍会生效，请按编号核对后再删除旧规则。";
    if (summary.added) text += L"\n\n将追加到精确规则末尾。首条命中后不再执行通用规则。确认写入吗？";
    return text;
}

void PollImport(HWND window, DialogState& state) {
    if (!state.pending.valid()) return;
    const bool timeout = GetTickCount64() >= state.deadline;
    if (state.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (timeout) SetDlgItemTextW(window, IDC_BD_STATUS, L"导入超时，等待网络操作结束。不会写入配置。");
        return;
    }
    KillTimer(window, kPollImport);
    auto finished = std::move(state.pending);
    Busy(window, state, false);
    if (state.closing) {
        EndDialog(window, 0);
        return;
    }
    if (state.cancelled || timeout) {
        SetDlgItemTextW(window, IDC_BD_STATUS, timeout ? L"导入超时，未写入。" : L"已取消，未写入。");
        return;
    }
    BdImportPlan plan;
    try {
        plan = finished.get();
    } catch (const GrimToolsChallenge&) {
        const auto id = GrimToolsIdFromInput(ControlText(window, IDC_BD_LINK));
        auto data = DownloadVerifiedBuild(window, id);
        if (data.empty()) SetDlgItemTextW(window, IDC_BD_STATUS, L"已取消验证，未写入。");
        else ImportBuild(window, state, false, std::move(data));
        return;
    }
    const auto preview = Preview(state, plan);
    if (!plan.summary.added) {
        MessageBoxW(window, preview.c_str(), kTitle, MB_OK | MB_ICONINFORMATION);
        SetDlgItemTextW(window, IDC_BD_STATUS, L"没有可新增的规则，未写入。");
        return;
    }
    if (MessageBoxW(window, preview.c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) {
        SetDlgItemTextW(window, IDC_BD_STATUS, L"已取消，未写入。");
        return;
    }
    ApplyGrimToolsImport(LocalAppData(), plan);
    state.suppressFilters = true;
    SetDlgItemTextW(window, IDC_BD_FILTER_ITEM, L"");
    SetDlgItemTextW(window, IDC_BD_FILTER_AFFIX, L"");
    state.suppressFilters = false;
    ReloadAll(window, state, true);
    auto status = L"已保存 " + std::to_wstring(plan.summary.added) + L" 条规则。";
    if (!plan.summary.conflicts.empty()) status += L"请检查优先命中的隐藏规则。";
    status += state.snapshot.enabled ? L"下次启动游戏时加载。" : L"请在盒子过滤页开启过滤。";
    SetDlgItemTextW(window, IDC_BD_STATUS, status.c_str());
    SetFocus(GetDlgItem(window, IDC_BD_LINK));
}

void CloseOrCancel(HWND window, DialogState& state, bool close) {
    if (!state.pending.valid()) {
        EndDialog(window, 0);
        return;
    }
    state.closing |= close;
    state.cancelled = true;
    SetDlgItemTextW(window, IDC_BD_STATUS, L"已取消，不会写入配置。等待当前操作结束…");
}

void SelectAllRules(HWND window, DialogState& state) {
    if (!state.list) return;
    state.refreshing = true;
    const auto count = ListView_GetItemCount(state.list);
    for (int i = 0; i < count; ++i) {
        ListView_SetItemState(state.list, i, INDEXTOSTATEIMAGEMASK(2), LVIS_STATEIMAGEMASK);
    }
    state.refreshing = false;
    UpdateSelectionInfo(window, state);
}

void DeleteSelected(HWND window, DialogState& state) {
    if (!state.list) return;
    if (state.pending.valid()) return;
    std::vector<std::uint64_t> selected;
    std::wstring details;
    const auto count = ListView_GetItemCount(state.list);
    for (int i = 0; i < count; ++i) {
        if ((ListView_GetItemState(state.list, i, LVIS_STATEIMAGEMASK) >> 12) != 2) continue;
        LVITEMW item{};
        item.mask = LVIF_PARAM;
        item.iItem = i;
        if (ListView_GetItem(state.list, &item)) {
            const auto& row = state.rules.at(static_cast<std::size_t>(item.lParam));
            if (selected.size() < 4)
                details += L"\n" + row.status + L"  " + row.baseName + L"\n" + row.targets.substr(0, 160);
            selected.push_back(row.id);
        }
    }
    if (selected.empty()) return;
    RequireGameClosed();
    const auto message = L"确定删除方案「" + Utf8ToWide(state.snapshot.profileName) + L"」中的 " +
                         std::to_wstring(selected.size()) + L" 条精确规则吗？\n" + details +
                         (selected.size() > 4 ? L"\n…" : L"") + L"\n\n确认后立即写入，无法撤销。";
    if (MessageBoxW(window, message.c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) {
        return;
    }
    const auto removed = DeletePrecisionRules(LocalAppData(), state.snapshot, selected);
    ReloadAll(window, state, false);
    SetDlgItemTextW(window, IDC_BD_STATUS,
                    (L"已删除 " + std::to_wstring(removed) + L" 条精确过滤规则。下次启动游戏时生效。").c_str());
}

INT_PTR CALLBACK DialogProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lparam);
    }
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(window, DWLP_USER));
    if (!state) return FALSE;
    try {
        switch (message) {
        case WM_INITDIALOG:
            state->list = CreateRuleList(window);
            ReloadAll(window, *state, true);
            SetFocus(GetDlgItem(window, IDC_BD_LINK));
            return TRUE;
        case WM_NOTIFY: {
            const auto* header = reinterpret_cast<const NMHDR*>(lparam);
            if (state->list && header->hwndFrom == state->list && header->code == LVN_ITEMCHANGED &&
                !state->refreshing) {
                UpdateSelectionInfo(window, *state);
                return TRUE;
            }
            break;
        }
        case WM_TIMER:
            if (wparam != kPollImport) return FALSE;
            PollImport(window, *state);
            return TRUE;
        case WM_CLOSE:
            CloseOrCancel(window, *state, true);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
            case IDC_BD_FILTER_ITEM:
            case IDC_BD_FILTER_AFFIX:
                if (HIWORD(wparam) == EN_CHANGE && !state->suppressFilters) {
                    RefreshList(window, *state);
                    return TRUE;
                }
                break;
            case IDC_BD_FILTER_REMARK:
                if (HIWORD(wparam) == CBN_SELCHANGE && !state->suppressFilters) {
                    RefreshList(window, *state);
                    return TRUE;
                }
                break;
            case IDC_BD_SELECT_ALL:
                SelectAllRules(window, *state);
                return TRUE;
            case IDC_BD_DELETE:
                DeleteSelected(window, *state);
                return TRUE;
            case IDC_BD_REFRESH:
                if (!state->pending.valid()) ReloadAll(window, *state, false);
                return TRUE;
            case IDC_BD_LOCAL:
            case IDOK:
                ImportBuild(window, *state, LOWORD(wparam) == IDC_BD_LOCAL);
                return TRUE;
            case IDCANCEL:
                CloseOrCancel(window, *state, false);
                return TRUE;
            }
            break;
        }
    } catch (const Error& error) {
        MessageBoxW(window, error.message.c_str(), kTitle, MB_OK | MB_ICONWARNING);
        SetDlgItemTextW(window, IDC_BD_STATUS, error.message.c_str());
        return TRUE;
    } catch (const std::exception&) {
        constexpr auto error = L"无法完成操作。请检查过滤规则文件和图鉴缓存的读取权限。";
        MessageBoxW(window, error, kTitle, MB_OK | MB_ICONERROR);
        SetDlgItemTextW(window, IDC_BD_STATUS, error);
        return TRUE;
    }
    return FALSE;
}
}

void ShowGrimToolsImport(HWND parent) {
    DialogState state;
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_BD_IMPORT), parent, DialogProc,
                        reinterpret_cast<LPARAM>(&state)) == -1) {
        throw Error{L"无法打开 BD 过滤规则导入窗口。"};
    }
}
}
