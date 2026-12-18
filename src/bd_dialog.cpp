#include "bd_dialog.h"

#include "file_ops.h"
#include "helper.h"
#include "resource.h"

#include <commctrl.h>

#include <algorithm>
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

class WaitCursor {
public:
    WaitCursor() : previous_(SetCursor(LoadCursorW(nullptr, IDC_WAIT))) {}
    WaitCursor(const WaitCursor&) = delete;
    WaitCursor& operator=(const WaitCursor&) = delete;
    ~WaitCursor() { Restore(); }

    void Restore() {
        if (restored_) return;
        SetCursor(previous_ ? previous_ : LoadCursorW(nullptr, IDC_ARROW));
        restored_ = true;
    }

private:
    HCURSOR previous_;
    bool restored_ = false;
};

struct UiRule {
    std::size_t index = 0;
    std::wstring baseName;
    std::wstring affixes;
    std::wstring remark;
};

struct RemarkChoice {
    std::wstring label;
    std::optional<std::wstring> value;
};

struct DialogState {
    std::vector<UiRule> rules;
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
        list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_CHECKBOXES | LVS_EX_DOUBLEBUFFER);
    const auto font = reinterpret_cast<HFONT>(
        SendMessageW(window, WM_GETFONT, 0, 0));
    SendMessageW(list, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : GetStockObject(DEFAULT_GUI_FONT)), TRUE);
    RECT client{};
    GetClientRect(list, &client);
    const int width = std::max<int>(300, client.right - client.left - GetSystemMetrics(SM_CXVSCROLL) - 12);
    const int first = width * 35 / 100;
    const int second = width * 42 / 100;
    const int third = width - first - second;
    AddColumn(list, 0, L"装备名", first);
    AddColumn(list, 1, L"要求的词缀", second);
    AddColumn(list, 2, L"备注", third);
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
    const auto text = L"共 " + std::to_wstring(state.rules.size()) + L" 条精确过滤规则，当前显示 " +
                      std::to_wstring(visible) + L" 条，已选择 " + std::to_wstring(checked) + L" 条";
    SetDlgItemTextW(window, IDC_BD_COUNT, text.c_str());
    EnableWindow(GetDlgItem(window, IDC_BD_DELETE), checked > 0);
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
    for (const auto& rule : state.rules) {
        if (!item_filter.empty() && Lower(rule.baseName).find(item_filter) == std::wstring::npos) continue;
        if (!affix_filter.empty() && Lower(rule.affixes).find(affix_filter) == std::wstring::npos) continue;
        if (remark_filter && rule.remark != *remark_filter) continue;
        LVITEMW item{};
        item.mask = LVIF_TEXT | LVIF_PARAM;
        item.iItem = ListView_GetItemCount(state.list);
        item.pszText = const_cast<wchar_t*>(rule.baseName.c_str());
        item.lParam = static_cast<LPARAM>(rule.index);
        const auto position = ListView_InsertItem(state.list, &item);
        if (position < 0) continue;
        ListView_SetItemText(state.list, position, 1, const_cast<wchar_t*>(rule.affixes.c_str()));
        ListView_SetItemText(state.list, position, 2, const_cast<wchar_t*>(rule.remark.c_str()));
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
    const auto views = LoadPrecisionRuleViews(LocalAppData());
    std::vector<UiRule> rules;
    rules.reserve(views.size());
    for (const auto& view : views) {
        rules.push_back({view.index, Utf8ToWide(view.baseName), Utf8ToWide(view.affixes), Utf8ToWide(view.remark)});
    }
    state.rules = std::move(rules);
    RebuildRemarkChoices(window, state, reset_remark_to_all);
    RefreshList(window, state);
}

void ImportBuild(HWND window, DialogState& state) {
    const auto link = ControlText(window, IDC_BD_LINK);
    const auto remark = ControlText(window, IDC_BD_REMARK);
    const auto id = GrimToolsIdFromInput(link);
    const auto remark_utf8 = WideToUtf8(remark);
    RequireGameClosed();
    const auto import_button = GetDlgItem(window, IDOK);
    EnableWindow(import_button, FALSE);
    struct Reenable {
        HWND control;
        ~Reenable() {
            if (IsWindow(control)) EnableWindow(control, TRUE);
        }
    } reenable{import_button};
    WaitCursor cursor;
    SetDlgItemTextW(window, IDC_BD_STATUS, L"正在从 GrimTools 获取 BD 数据…");
    const auto data = FetchGrimToolsBuildData(id);
    const auto equipment = ParseGrimToolsBuildData(data);
    const auto summary = ImportGrimToolsRules(LocalAppData(), equipment, remark_utf8);
    state.suppressFilters = true;
    SetDlgItemTextW(window, IDC_BD_FILTER_ITEM, L"");
    SetDlgItemTextW(window, IDC_BD_FILTER_AFFIX, L"");
    state.suppressFilters = false;
    ReloadAll(window, state, true);
    cursor.Restore();
    std::wstring status = L"已读取 " + std::to_wstring(summary.equipment) + L" 件装备，";
    if (summary.added != 0) {
        status += L"导入 " + std::to_wstring(summary.added) + L" 条精确过滤规则";
        if (summary.duplicates != 0) {
            status += L"（跳过 " + std::to_wstring(summary.duplicates) + L" 条重复规则）";
        }
    } else {
        status += L"没有新增精确过滤规则（" + std::to_wstring(summary.duplicates) + L" 条重复规则）";
    }
    status += L"。下次启动游戏时生效。";
    SetDlgItemTextW(window, IDC_BD_STATUS, status.c_str());
    SetFocus(GetDlgItem(window, IDC_BD_LINK));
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
    std::vector<std::size_t> selected;
    const auto count = ListView_GetItemCount(state.list);
    for (int i = 0; i < count; ++i) {
        if ((ListView_GetItemState(state.list, i, LVIS_STATEIMAGEMASK) >> 12) != 2) continue;
        LVITEMW item{};
        item.mask = LVIF_PARAM;
        item.iItem = i;
        if (ListView_GetItem(state.list, &item)) {
            selected.push_back(static_cast<std::size_t>(item.lParam));
        }
    }
    if (selected.empty()) return;
    RequireGameClosed();
    const auto message = L"确定删除选中的 " + std::to_wstring(selected.size()) +
                         L" 条精确过滤规则吗？\n\n删除会立即写入盒子的过滤规则文件，无法撤销。";
    if (MessageBoxW(window, message.c_str(), kTitle, MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) != IDYES) {
        return;
    }
    const auto removed = DeletePrecisionRules(LocalAppData(), selected);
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
        case WM_CLOSE:
            EndDialog(window, 0);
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
            case IDOK:
                ImportBuild(window, *state);
                return TRUE;
            case IDCANCEL:
                EndDialog(window, 0);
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
