#include "helper.h"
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

const wchar_t* EditionLabel(Edition edition) {
    return edition == Edition::gdib ? L"盒子" : EditionName(edition);
}

fs::path ChoosePath(HWND parent, bool folder) {
    ComPtr<IFileOpenDialog> picker;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
        throw Error{L"无法打开 Windows 文件选择窗口。"};
    }
    const auto options = FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR |
                         (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
    if (FAILED(picker->SetOptions(options))) {
        throw Error{L"无法配置 Windows 文件选择窗口。"};
    }
    if (folder) {
        picker->SetTitle(L"选择 Grim Dawn 安装目录");
    } else {
        constexpr COMDLG_FILTERSPEC filters[] = {{L"ZIP 安装包", L"*.zip"}};
        picker->SetFileTypes(1, filters);
        picker->SetTitle(L"选择盒子安装包");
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
                if (const auto path = ChoosePath(window, true); !path.empty()) {
                    state->game_directory = path;
                    Refresh(window, *state);
                }
                return TRUE;
            case IDC_PICK_ZIP:
                if (const auto path = ChoosePath(window, false); !path.empty()) {
                    SelectZip(window, *state, path);
                }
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
        if (message == WM_COMMAND && LOWORD(wparam) == IDC_INSTALL) {
            SetDlgItemTextW(window, IDC_STATUS, error.message.c_str());
        }
        return TRUE;
    } catch (const std::exception&) {
        MessageBoxW(window, L"无法完成操作。请检查文件路径并重新选择安装包。", kTitle, MB_OK | MB_ICONERROR);
        return TRUE;
    }
    return FALSE;
}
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
    const INITCOMMONCONTROLSEX controls{sizeof(INITCOMMONCONTROLSEX), ICC_STANDARD_CLASSES};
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
