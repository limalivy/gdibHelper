#include "helper.h"
#include "bd_dialog.h"
#include "resource.h"
#include "steam_guide.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <memory>

namespace {
using namespace helper;
using Microsoft::WRL::ComPtr;
constexpr auto kTitle = L"恐怖黎明装备盒子";

bool Is64BitWindows() {
    // 只有 64 位 Windows 提供用于运行 32 位程序的 WOW64 系统目录。
    wchar_t directory[MAX_PATH]{};
    return GetSystemWow64DirectoryW(directory, MAX_PATH) != 0;
}

INT_PTR CALLBACK UnsupportedSystemProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        return TRUE;
    }
    if (message == WM_CTLCOLORSTATIC && GetDlgCtrlID(reinterpret_cast<HWND>(lparam)) == IDC_SYSTEM_WARNING) {
        const auto dc = reinterpret_cast<HDC>(wparam);
        SetTextColor(dc, RGB(174, 25, 36));
        SetBkMode(dc, TRANSPARENT);
        return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_3DFACE));
    }
    if (message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
        EndDialog(window, 0);
        return TRUE;
    }
    return FALSE;
}

struct State {
    fs::path game_directory;
    fs::path zip_path;
    std::optional<Package> package;
    std::wstring zip_error;
};

void AddMaintenanceTips(HWND window) {
    static constexpr struct {
        int id;
        const wchar_t* text;
    } tips[] = {
        {IDC_MIGRATE, L"从 IAGD 存档生成待导入文件。下次启动游戏时，盒子会自动去重并导入装备。"},
        {IDC_EXPORT_RULES, L"将全部过滤方案、规则和启用状态保存为 JSON 文件，方便备份或分享。"},
        {IDC_IMPORT_RULES, L"从 JSON 文件恢复过滤配置。确认后会替换全部现有方案和规则。"},
        {IDC_BD_IMPORT, L"从 GrimTools 在线或本地 BD 生成精确过滤规则，也可查看和删除当前方案的规则。"},
        {IDC_UNINSTALL, L"卸载装备盒子，可选择保留或删除本机盒子数据。游戏和角色存档不受影响。"},
    };
    const auto tooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT,
        window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!tooltip) return;
    RECT bounds{0, 0, 210, 0};
    MapDialogRect(window, &bounds);
    SendMessageW(tooltip, TTM_SETMAXTIPWIDTH, 0, bounds.right);
    for (const auto& tip : tips) {
        const auto button = GetDlgItem(window, tip.id);
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.hwnd = window;
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.uId = reinterpret_cast<UINT_PTR>(button);
        tool.lpszText = const_cast<LPWSTR>(tip.text);
        SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        // 未选择游戏目录时卸载按钮被禁用，鼠标消息会发给主窗口。
        if (tip.id == IDC_UNINSTALL) {
            tool.uFlags = TTF_SUBCLASS;
            tool.uId = tip.id;
            GetWindowRect(button, &tool.rect);
            MapWindowPoints(HWND_DESKTOP, window, reinterpret_cast<POINT*>(&tool.rect), 2);
            SendMessageW(tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
        }
    }
}

struct PickerType {
    const wchar_t* title;
    const wchar_t* label = nullptr;
    const wchar_t* pattern = nullptr;
};

fs::path ChoosePath(HWND parent, const PickerType& type, const fs::path& initial_folder = {},
                    const wchar_t* save_name = nullptr) {
    ComPtr<IFileDialog> picker;
    const auto& clsid = save_name ? CLSID_FileSaveDialog : CLSID_FileOpenDialog;
    if (FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
        throw Error{L"无法打开 Windows 文件选择窗口。"};
    }
    const DWORD mode = save_name ? FOS_OVERWRITEPROMPT : (type.pattern ? FOS_FILEMUSTEXIST : FOS_PICKFOLDERS);
    const auto options = FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR | mode;
    if (FAILED(picker->SetOptions(options))) {
        throw Error{L"无法配置 Windows 文件选择窗口。"};
    }
    picker->SetTitle(type.title);
    if (type.pattern) {
        const COMDLG_FILTERSPEC filter{type.label, type.pattern};
        picker->SetFileTypes(1, &filter);
    }
    if (save_name) {
        picker->SetDefaultExtension(L"json");
        picker->SetFileName(save_name);
    }
    ComPtr<IShellItem> initial;
    if (!initial_folder.empty() &&
        SUCCEEDED(SHCreateItemFromParsingName(initial_folder.c_str(), nullptr, IID_PPV_ARGS(&initial)))) {
        picker->SetDefaultFolder(initial.Get());
    }
    const auto shown = picker->Show(parent);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        return {};
    }
    ComPtr<IShellItem> selected;
    PWSTR name = nullptr;
    if (FAILED(shown) || FAILED(picker->GetResult(&selected)) ||
        FAILED(selected->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
        throw Error{L"无法读取所选路径。"};
    }
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(name, CoTaskMemFree);
    return path.get();
}

void Refresh(HWND window, const State& state) {
    EnableWindow(GetDlgItem(window, IDC_INSTALL), FALSE);
    EnableWindow(GetDlgItem(window, IDC_UNINSTALL), !state.game_directory.empty());
    SetDlgItemTextW(window, IDC_GAME_PATH, state.game_directory.c_str());
    SetDlgItemTextW(window, IDC_ZIP_PATH, state.zip_path.c_str());
    std::wstring target_version;
    if (state.package) {
        target_version = std::wstring(EditionLabel(state.package->edition)) + L" 适配 v" + state.package->version +
                         L"（x64）  ·  Steam 构建 " + std::to_wstring(state.package->steam_build);
    }
    SetDlgItemTextW(window, IDC_ZIP_VERSION, target_version.c_str());

    std::optional<Game> game;
    std::wstring game_error = L"未检测到 Steam 游戏目录，请手动选择。";
    if (!state.game_directory.empty()) {
        try {
            game = ReadGame(state.game_directory);
        } catch (const Error& error) {
            game_error = error.message;
        }
    }
    const auto local_version = game ? L"当前游戏：" + GameVersionText(*game, state.package ? &*state.package : nullptr)
                                    : L"当前游戏：未识别";
    SetDlgItemTextW(window, IDC_GAME_VERSION, local_version.c_str());

    std::wstring status;
    if (!state.zip_error.empty()) {
        status = state.zip_error;
    } else if (!game) {
        status = game_error;
    } else if (state.package) {
        const auto issues = CompatibilityIssues(*game, *state.package);
        if (issues.empty()) {
            try {
                CheckInstallTarget(state.game_directory, state.package->edition);
                status = L"版本匹配。请先退出 Grim Dawn，再点击「安装 / 更新」。";
                EnableWindow(GetDlgItem(window, IDC_INSTALL), TRUE);
            } catch (const Error& error) {
                status = error.message;
            }
        } else {
            status = L"版本不匹配，无法安装。请选择适配当前游戏的 ZIP。";
            for (const auto& issue : issues) {
                status += L"\r\n" + issue;
            }
        }
    }
    SetDlgItemTextW(window, IDC_STATUS, status.c_str());
}

void SelectZip(HWND window, State& state, const fs::path& path) {
    state.zip_path = path;
    state.package.reset();
    state.zip_error.clear();
    try {
        state.package = ReadPackage(path);
    } catch (const Error& error) {
        state.zip_error = error.message;
    }
    Refresh(window, state);
}

void DropZip(HWND window, State& state, HDROP drop) {
    const auto count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
    std::wstring path;
    if (count == 1) {
        const auto length = DragQueryFileW(drop, 0, nullptr, 0);
        path.resize(static_cast<std::size_t>(length) + 1);
        DragQueryFileW(drop, 0, path.data(), static_cast<UINT>(path.size()));
        path.resize(length);
    }
    DragFinish(drop);
    if (path.empty()) {
        MessageBoxW(window, L"请一次拖入一个 ZIP 文件。", kTitle, MB_OK | MB_ICONWARNING);
        return;
    }
    SelectZip(window, state, path);
}

fs::path IagdAppData() {
    // 与 IAGD 的 GlobalPaths.LocalAppdata 保持一致。盒子目录仍使用 Windows 已知文件夹。
    wchar_t value[32768]{};
    const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", value, static_cast<DWORD>(std::size(value)));
    if (size && size < std::size(value)) return value;
    const auto roaming = GetEnvironmentVariableW(L"APPDATA", value, static_cast<DWORD>(std::size(value)));
    if (roaming && roaming < std::size(value)) return fs::path(value).parent_path() / L"Local";
    return {};
}

fs::path ChooseIagdSource(HWND window, const IagdSources& sources) {
    constexpr auto title = L"迁移 IAGD 存档";
    constexpr auto instructions = L"助手将生成待导入文件，并保留 IAGD 原存档。\n"
                                  L"下次启动游戏时，新版盒子会自动去重，向当前装备库补入缺少的装备。";
    {
        constexpr int use_detected = 201, browse = 202, use_previous = 203;
        const auto detected = L"迁移自动找到的数据库\n" + sources.database.wstring();
        const auto previous = L"迁移上次使用的存档\n" + sources.previous.wstring();
        std::vector<TASKDIALOG_BUTTON> choices;
        std::wstring message;
        if (!sources.database.empty()) {
            choices.push_back({use_detected, detected.c_str()});
        } else {
            message = L"未在以下目录找到 userdata.db 或 userdata-test.db\n" +
                      sources.data_directory.wstring() + L"\n\n";
        }
        if (!sources.previous.empty()) choices.push_back({use_previous, previous.c_str()});
        choices.push_back({browse, L"手动选择存档…\n选择 .db 数据库或 .ias 导出文件"});
        message += instructions;
        TASKDIALOGCONFIG dialog{};
        dialog.cbSize = sizeof(dialog);
        dialog.hwndParent = window;
        dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_USE_COMMAND_LINKS;
        dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        dialog.pszWindowTitle = title;
        dialog.pszMainInstruction = sources.database.empty() ? L"未找到默认 IAGD 数据库" : L"已找到 IAGD 存档";
        dialog.pszContent = message.c_str();
        dialog.cButtons = static_cast<UINT>(std::size(choices));
        dialog.pButtons = choices.data();
        dialog.nDefaultButton = IDCANCEL;
        int selected = IDCANCEL;
        if (FAILED(TaskDialogIndirect(&dialog, &selected, nullptr, nullptr))) {
            throw Error{L"无法打开 IAGD 迁移确认窗口。"};
        }
        if (selected == use_detected) {
            return sources.database;
        }
        if (selected == use_previous) return sources.previous;
        if (selected != browse) {
            return {};
        }
    }

    const auto source = ChoosePath(window, {L"选择 IAGD 装备数据库或导出文件", L"IAGD 存档", L"*.db;*.ias"},
                                   sources.data_directory);
    if (source.empty()) {
        return {};
    }
    const auto message = source.wstring() + L"\n\n" + instructions;
    if (MessageBoxW(window, message.c_str(), title, MB_OKCANCEL | MB_DEFBUTTON2 | MB_ICONINFORMATION) != IDOK) {
        return {};
    }
    return source;
}

void MigrateInventory(HWND window) {
    const auto app_data = LocalAppData();
    RequireNoPendingIagd(app_data);
    const auto source = ChooseIagdSource(window, FindIagdSources(app_data, IagdAppData()));
    if (source.empty()) {
        return;
    }

    SetDlgItemTextW(window, IDC_STATUS, L"正在生成 IAGD 待导入文件…");
    UpdateWindow(window);
    const auto result = MigrateIagd(source, app_data, [window] {
        return MessageBoxW(window,
            L"你之前已提交过相同的装备和数量。助手无法确认游戏是否已完成导入。\n\n"
            L"再次提交可能补回已取回或删除的装备。若只是查看结果，请选「否」并在游戏中按 F8。\n\n"
            L"仍要再次提交吗？", L"重复提交 IAGD 装备", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
    });
    if (result.cancelled) {
        SetDlgItemTextW(window, IDC_STATUS, L"已取消重复提交，未生成新的待导入文件。");
        return;
    }
    const auto count = result.normal + result.hardcore;
    const auto status = count ? L"已生成待导入文件，请启动或重启游戏。" : L"IAGD 存档中没有可导入的装备，未生成文件。";
    std::wstring details = status;
    if (count) {
        details += L"\n待导入 " + std::to_wstring(count) + L" 件（普通 " + std::to_wstring(result.normal) +
                   L"，专家 " + std::to_wstring(result.hardcore) + L"），尚未去重。";
    }
    if (result.empty_stacks) {
        details += L"\n已跳过 " + std::to_wstring(result.empty_stacks) + L" 条数量为零的记录。";
    }
    if (count) {
        if (!result.history_saved) {
            details += L"\n助手未能读取或更新提交历史，可能无法提醒重复提交。";
        }
        details += L"\n\n请在这台电脑上用目标账号进入游戏。新版盒子会自动去重并导入当前装备库。"
                   L"按 F8 查看实际新增件数。如缺少名称或属性，请点击「刷新缓存」。";
    }
    SetDlgItemTextW(window, IDC_STATUS, status);
    MessageBoxW(window, details.c_str(), L"IAGD 迁移准备", MB_OK | MB_ICONINFORMATION);
}

void ExportRules(HWND window) {
    const auto destination = ChoosePath(window, {L"导出过滤规则", L"过滤规则 JSON", L"*.json"},
                                        {}, L"filter_rules.json");
    if (!destination.empty()) {
        ExportFilterRules(destination, LocalAppData());
        SetDlgItemTextW(window, IDC_STATUS, (L"过滤规则已导出至\r\n" + destination.wstring()).c_str());
    }
}

bool ConfirmAction(HWND window, const wchar_t* title, const wchar_t* question,
                   const std::wstring& details, const wchar_t* action) {
    const TASKDIALOG_BUTTON button{IDOK, action};
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = window;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.pszWindowTitle = title;
    dialog.pszMainIcon = TD_WARNING_ICON;
    dialog.pszMainInstruction = question;
    dialog.pszContent = details.c_str();
    dialog.cButtons = 1;
    dialog.pButtons = &button;
    dialog.nDefaultButton = IDCANCEL;
    int selected = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &selected, nullptr, nullptr))) {
        throw Error{L"无法打开确认窗口，未执行操作。"};
    }
    return selected == IDOK;
}

void ImportRules(HWND window) {
    const auto source = ChoosePath(window, {L"选择要导入的过滤规则", L"过滤规则 JSON", L"*.json"});
    if (source.empty()) return;
    const auto result = ImportFilterRules(source, LocalAppData(), [&](bool replace) {
        const auto details = replace
            ? L"导入将覆盖盒子中所有现有的过滤方案、规则和启用状态。助手不会自动备份。\n"
              L"如需保留原规则，请取消并先点击「导出过滤规则」。"
            : L"盒子将使用所选文件中的过滤方案、规则和启用状态。";
        return ConfirmAction(window, L"导入过滤规则", replace ? L"要覆盖现有过滤规则吗？" : L"要导入过滤规则吗？",
                             std::wstring(details) + L"\n\n所选文件\n" + source.wstring(),
                             replace ? L"覆盖并导入" : L"确认导入");
    });
    const auto status = result == RuleImportResult::imported ? L"过滤规则已导入，下次启动游戏时生效。"
                      : result == RuleImportResult::cancelled ? L"已取消导入，过滤规则未更改。"
                                                              : L"选择的是当前过滤配置，未作更改。";
    SetDlgItemTextW(window, IDC_STATUS, status);
}

void Uninstall(HWND window, const State& state) {
    constexpr int keep = 201, erase = 202;
    constexpr TASKDIALOG_BUTTON choices[] = {
        {keep, L"仅卸载盒子，保留盒子数据（推荐）\n保留盒子装备库、过滤规则、备份和待导入任务，方便以后重装。"},
        {erase, L"卸载盒子并删除盒子在本机的数据…\n将永久删除盒子本地装备库和设置，下一步需要确认。"}
    };
    constexpr auto game_notice = L"不会卸载《恐怖黎明》，也不会删除游戏角色、游戏存档或 Steam 云端数据。";
    TASKDIALOGCONFIG dialog{};
    dialog.cbSize = sizeof(dialog);
    dialog.hwndParent = window;
    dialog.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_USE_COMMAND_LINKS;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.pszWindowTitle = L"卸载盒子";
    dialog.pszMainInstruction = L"卸载装备盒子时，要保留盒子数据吗？";
    dialog.pszContent = game_notice;
    dialog.pButtons = choices;
    dialog.cButtons = static_cast<UINT>(std::size(choices));
    dialog.nDefaultButton = IDCANCEL;
    int selected = IDCANCEL;
    if (FAILED(TaskDialogIndirect(&dialog, &selected, nullptr, nullptr))) {
        throw Error{L"无法打开卸载确认窗口。"};
    }
    if (selected == keep || selected == erase) {
        if (selected == erase && !ConfirmAction(window, L"卸载盒子", L"确定永久删除这台电脑上的盒子数据吗？",
                std::wstring(L"将删除盒子数据目录内的全部文件，包括本地装备库、过滤规则、备份、"
                             L"待导入任务、导入历史和云端装备库的本机副本。此操作无法撤销。\n\n") + game_notice,
                L"卸载盒子并删除盒子数据")) return;
        const bool removed = UninstallGdib(state.game_directory, LocalAppData(), selected == keep);
        Refresh(window, state);
        const auto status = !removed ? L"没有需要卸载的盒子文件，未作更改。"
                          : selected == keep ? L"盒子已卸载，盒子装备库和设置已保留。游戏和游戏存档未更改。"
                                             : L"盒子已卸载，盒子在本机的数据已删除。游戏和游戏存档未更改。";
        SetDlgItemTextW(window, IDC_STATUS, status);
    }
}

INT_PTR CALLBACK DialogProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lparam);
    }
    auto* state = reinterpret_cast<State*>(GetWindowLongPtrW(window, DWLP_USER));
    if (!state) {
        return FALSE;
    }
    try {
        switch (message) {
        case WM_INITDIALOG:
            DragAcceptFiles(window, TRUE);
            AddMaintenanceTips(window);
            state->game_directory = FindSteamGame();
            if (state->zip_path.empty()) {
                Refresh(window, *state);
            } else {
                SelectZip(window, *state, state->zip_path);
            }
            return TRUE;
        case WM_DROPFILES:
            DropZip(window, *state, reinterpret_cast<HDROP>(wparam));
            return TRUE;
        case WM_CLOSE:
            EndDialog(window, 0);
            return TRUE;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
            case IDC_PICK_GAME:
                if (const auto path = ChoosePath(window, {L"选择 Grim Dawn 安装目录"}); !path.empty()) {
                    state->game_directory = path;
                    Refresh(window, *state);
                }
                return TRUE;
            case IDC_PICK_ZIP:
                if (const auto path = ChoosePath(window, {L"选择盒子安装包", L"ZIP 安装包", L"*.zip"}); !path.empty()) {
                    SelectZip(window, *state, path);
                }
                return TRUE;
            case IDC_MIGRATE:
                MigrateInventory(window);
                return TRUE;
            case IDC_EXPORT_RULES:
                ExportRules(window);
                return TRUE;
            case IDC_IMPORT_RULES:
                ImportRules(window);
                return TRUE;
            case IDC_BD_IMPORT:
                ShowGrimToolsImport(window);
                return TRUE;
            case IDC_UNINSTALL:
                Uninstall(window, *state);
                return TRUE;
            case IDC_INSTALL:
                if (state->package && IsWindowEnabled(GetDlgItem(window, IDC_INSTALL))) {
                    InstallPackage(state->game_directory, *state->package);
                    const auto result = std::wstring(EditionLabel(state->package->edition)) + L" 安装 / 更新完成。";
                    const auto status = result + L"\r\n盒子会随游戏启动。可以关闭安装助手，直接从 Steam 启动游戏。";
                    SetDlgItemTextW(window, IDC_STATUS, status.c_str());
                    try {
                        ShowSteamGuide(window);
                    } catch (const Error& error) {
                        const auto guide_warning = result + L"\n\n" + error.message +
                            L"\n在 Steam 打开 Grim Dawn 的「属性」和「通用」，将启动选项设为「玩 Grim Dawn」。";
                        MessageBoxW(window, guide_warning.c_str(), kTitle, MB_OK | MB_ICONWARNING);
                    }
                }
                return TRUE;
            case IDCANCEL:
                EndDialog(window, 0);
                return TRUE;
            }
            break;
        }
    } catch (const Error& error) {
        MessageBoxW(window, error.message.c_str(), kTitle, MB_OK | MB_ICONWARNING);
        if (message == WM_COMMAND) {
            SetDlgItemTextW(window, IDC_STATUS, error.message.c_str());
        }
        return TRUE;
    } catch (const std::exception&) {
        constexpr auto error = L"无法完成操作。请检查所选路径及文件的读取或写入权限。";
        MessageBoxW(window, error, kTitle, MB_OK | MB_ICONERROR);
        SetDlgItemTextW(window, IDC_STATUS, error);
        return TRUE;
    }
    return FALSE;
}
}

std::filesystem::path helper::ChooseGrimToolsJson(HWND parent) {
    return ChoosePath(parent, {L"选择 GrimTools BD 原始数据", L"GrimTools BD JSON", L"*.json"});
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    if (!Is64BitWindows()) {
        return DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_UNSUPPORTED_SYSTEM), nullptr,
                               UnsupportedSystemProc, 0) == -1 ? 1 : 0;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) {
        MessageBoxW(nullptr, L"无法初始化 Windows 界面。", kTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    const INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX),
                                        ICC_STANDARD_CLASSES | ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    State state;
    int count = 0;
    if (auto** arguments = CommandLineToArgvW(GetCommandLineW(), &count)) {
        if (count == 2) {
            state.zip_path = arguments[1];
        }
        LocalFree(arguments);
    }
    const auto result = DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_MAIN), nullptr, DialogProc,
                                        reinterpret_cast<LPARAM>(&state));
    CoUninitialize();
    if (result == -1) {
        MessageBoxW(nullptr, L"无法打开恐怖黎明装备盒子窗口。", kTitle, MB_OK | MB_ICONERROR);
        return 1;
    }
    return static_cast<int>(result);
}
