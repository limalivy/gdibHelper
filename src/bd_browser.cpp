#include "bd_dialog.h"
#include "file_ops.h"
#include "resource.h"

#include <wrl.h>
#include <WebView2.h>

#include <memory>
#include <utility>

namespace helper {
namespace {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
constexpr UINT kFinished = WM_APP + 1;
constexpr auto kUnavailable = L"无法启动浏览器验证。请检查 Microsoft Edge WebView2 运行时，或使用本地 BD JSON。";

// WebView2 的异步回调可能晚于窗口关闭。回调持有会话，窗口销毁后不再访问任何控件。
struct Session {
    HWND window = nullptr;
    std::wstring url;
    ComPtr<ICoreWebView2Controller> controller;
    Bytes data;
    const wchar_t* error = nullptr;
    bool finished = false;

    HRESULT Finish(const wchar_t* message) {
        if (window && !finished) {
            finished = true;
            error = message;
            PostMessageW(window, kFinished, 0, 0);
        }
        return S_OK;
    }
};
using State = std::shared_ptr<Session>;

HRESULT ReadResponse(const State& state, HRESULT result, IStream* stream) {
    if (!state->window || state->finished) return S_OK;
    constexpr auto failed = L"无法读取验证后的 BD 数据，请重试或使用本地 BD JSON。";
    if (FAILED(result) || !stream) return state->Finish(failed);
    try {
        Bytes bytes;
        std::uint8_t chunk[8192];
        for (;;) {
            ULONG count = 0;
            if (FAILED(stream->Read(chunk, sizeof(chunk), &count))) return state->Finish(failed);
            if (!count) break;
            if (bytes.size() + count > kMaxBuildDataSize) return state->Finish(L"BD 数据超过 8 MiB。");
            bytes.insert(bytes.end(), chunk, chunk + count);
        }
        if (bytes.empty()) return state->Finish(failed);
        state->data = std::move(bytes);
        return state->Finish(nullptr);
    } catch (const std::exception&) {
        return state->Finish(failed);
    }
}

HRESULT OnResponse(const State& state, ICoreWebView2WebResourceResponseReceivedEventArgs* args) {
    if (!state->window || state->finished) return S_OK;
    ComPtr<ICoreWebView2WebResourceRequest> request;
    LPWSTR uri = nullptr;
    if (FAILED(args->get_Request(&request)) || FAILED(request->get_Uri(&uri))) return S_OK;
    const bool target = uri && state->url == uri;
    CoTaskMemFree(uri);
    // 忽略验证页的子资源，只接收固定 HTTPS 数据接口、本次短码的成功响应。
    if (!target) return S_OK;
    ComPtr<ICoreWebView2WebResourceResponseView> response;
    int status = 0;
    if (FAILED(args->get_Response(&response)) || FAILED(response->get_StatusCode(&status)))
        return state->Finish(L"无法读取 GrimTools 响应状态。");
    ComPtr<ICoreWebView2HttpResponseHeaders> headers;
    LPWSTR mitigation = nullptr;
    if (SUCCEEDED(response->get_Headers(&headers)) &&
        SUCCEEDED(headers->GetHeader(L"cf-mitigated", &mitigation))) {
        const bool challenge = mitigation && std::wstring_view(mitigation) == L"challenge";
        CoTaskMemFree(mitigation);
        if (challenge) return S_OK;
    }
    if (status != 200) return state->Finish(L"GrimTools 未返回 BD 数据，请检查链接或稍后重试。");
    auto handler = Callback<ICoreWebView2WebResourceResponseViewGetContentCompletedHandler>(
        [state](HRESULT hr, IStream* stream) { return ReadResponse(state, hr, stream); });
    if (FAILED(response->GetContent(handler.Get()))) return state->Finish(L"无法获取浏览器中的 BD 数据。");
    return S_OK;
}

HRESULT ShowBrowser(const State& state, HRESULT hr, ICoreWebView2Controller* controller) {
    if (!state->window || state->finished) {
        if (controller) controller->Close();
        return S_OK;
    }
    if (FAILED(hr) || !controller) return state->Finish(kUnavailable);
    state->controller = controller;
    ComPtr<ICoreWebView2> view;
    ComPtr<ICoreWebView2_2> view2;
    RECT area{6, 23, 452, 278};
    MapDialogRect(state->window, &area);
    if (FAILED(controller->put_Bounds(area)) || FAILED(controller->get_CoreWebView2(&view)) ||
        FAILED(view.As(&view2))) return state->Finish(kUnavailable);

    EventRegistrationToken token{};
    auto navigate = Callback<ICoreWebView2NavigationStartingEventHandler>(
        [state](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR uri = nullptr;
            args->get_Uri(&uri);
            const std::wstring_view address = uri ? uri : L"";
            const auto size = state->url.size();
            const bool allowed = address.substr(0, size) == state->url &&
                (address.size() == size || address[size] == L'&' || address[size] == L'#');
            CoTaskMemFree(uri);
            if (!allowed) args->put_Cancel(TRUE);
            return S_OK;
        });
    auto popup = Callback<ICoreWebView2NewWindowRequestedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) { return args->put_Handled(TRUE); });
    auto receive = Callback<ICoreWebView2WebResourceResponseReceivedEventHandler>(
        [state](ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) {
            return OnResponse(state, args);
        });
    if (FAILED(view->add_NavigationStarting(navigate.Get(), &token)) ||
        FAILED(view->add_NewWindowRequested(popup.Get(), &token)) ||
        FAILED(view2->add_WebResourceResponseReceived(receive.Get(), &token)) ||
        FAILED(view->Navigate(state->url.c_str()))) return state->Finish(kUnavailable);
    return S_OK;
}

HRESULT StartBrowser(const State& state, HRESULT hr, ICoreWebView2Environment* environment) {
    if (!state->window || state->finished) return S_OK;
    ComPtr<ICoreWebView2Environment10> env;
    ComPtr<ICoreWebView2ControllerOptions> options;
    if (FAILED(hr) || !environment || FAILED(environment->QueryInterface(IID_PPV_ARGS(&env))) ||
        FAILED(env->CreateCoreWebView2ControllerOptions(&options)) ||
        FAILED(options->put_IsInPrivateModeEnabled(TRUE))) return state->Finish(kUnavailable);
    auto handler = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [state](HRESULT result, ICoreWebView2Controller* controller) {
            return ShowBrowser(state, result, controller);
        });
    if (FAILED(env->CreateCoreWebView2ControllerWithOptions(state->window, options.Get(), handler.Get())))
        return state->Finish(kUnavailable);
    return S_OK;
}

struct BrowserDialog {
    State state;
    fs::path folder;
};

INT_PTR CALLBACK BrowserProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lparam);
        auto& dialog = *reinterpret_cast<BrowserDialog*>(lparam);
        const auto& state = dialog.state;
        state->window = window;
        auto handler = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [state](HRESULT result, ICoreWebView2Environment* env) { return StartBrowser(state, result, env); });
        if (!SetTimer(window, 1, 120000, nullptr) ||
            FAILED(CreateCoreWebView2EnvironmentWithOptions(nullptr, dialog.folder.c_str(), nullptr, handler.Get())))
            state->Finish(kUnavailable);
        return TRUE;
    }
    auto* dialog = reinterpret_cast<BrowserDialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (!dialog) return FALSE;
    auto& state = *dialog->state;
    if (message == WM_TIMER && wparam == 1) {
        state.Finish(L"浏览器验证超时。请重试或选择本地 BD JSON。");
        return TRUE;
    }
    if (message == kFinished || message == WM_CLOSE || (message == WM_COMMAND && LOWORD(wparam) == IDCANCEL)) {
        EndDialog(window, message == kFinished ? IDOK : IDCANCEL);
        return TRUE;
    }
    if (message == WM_DESTROY) {
        state.window = nullptr;
        if (state.controller) state.controller->Close();
        state.controller.Reset();
        SetWindowLongPtrW(window, DWLP_USER, 0);
    }
    return FALSE;
}
}

Bytes DownloadVerifiedBuild(HWND parent, const std::string& id) {
    BrowserDialog dialog{std::make_shared<Session>(), LocalAppData() / L"GDIBHelper" / L"WebView2"};
    dialog.state->url = GrimToolsDataUrl(id);
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_BD_BROWSER), parent,
                                        BrowserProc, reinterpret_cast<LPARAM>(&dialog));
    if (result == -1) throw Error{kUnavailable};
    if (result != IDOK) return {};
    if (dialog.state->error) throw Error{dialog.state->error};
    CheckGrimToolsResponse(200, dialog.state->data);
    return std::move(dialog.state->data);
}
}
