#include "steam_guide.h"

#include "helper.h"
#include "resource.h"

#include <objidl.h>
#include <gdiplus.h>
#include <shlwapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <memory>

namespace {
struct GdiPlusSession {
    ULONG_PTR token = 0;
    ~GdiPlusSession() {
        if (token) {
            Gdiplus::GdiplusShutdown(token);
        }
    }
};

struct GuideImage {
    // GDI+ 解码期间需要保持 PNG 数据流存活。
    Microsoft::WRL::ComPtr<IStream> stream;
    std::unique_ptr<Gdiplus::Bitmap> bitmap;
};

using GuideImages = std::array<GuideImage, 2>;

GuideImage ReadGuideImage(HINSTANCE instance, int id) {
    const auto resource = FindResourceW(instance, MAKEINTRESOURCEW(id), RT_RCDATA);
    const auto loaded = resource ? LoadResource(instance, resource) : nullptr;
    const auto* bytes = loaded ? static_cast<const BYTE*>(LockResource(loaded)) : nullptr;
    GuideImage image;
    if (bytes) {
        image.stream.Attach(SHCreateMemStream(bytes, SizeofResource(instance, resource)));
    }
    if (image.stream) {
        image.bitmap.reset(Gdiplus::Bitmap::FromStream(image.stream.Get()));
    }
    if (!image.bitmap || image.bitmap->GetLastStatus() != Gdiplus::Ok ||
        image.bitmap->GetWidth() == 0 || image.bitmap->GetHeight() == 0) {
        throw helper::Error{L"无法读取 Steam 设置图解。"};
    }
    return image;
}

void FitGuideToMonitor(HWND window) {
    RECT bounds{};
    MONITORINFO monitor{};
    monitor.cbSize = sizeof(monitor);
    if (!GetWindowRect(window, &bounds) ||
        !GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor)) {
        return;
    }
    const auto& work = monitor.rcWork;
    const auto work_width = work.right - work.left;
    const auto work_height = work.bottom - work.top;
    const auto width = std::min(bounds.right - bounds.left, work_width);
    const auto height = std::min(bounds.bottom - bounds.top, work_height);
    SetWindowPos(window, nullptr, work.left + (work_width - width) / 2, work.top + (work_height - height) / 2,
                 width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

void LayoutGuide(HWND window, const GuideImages& images) {
    RECT client{};
    GetClientRect(window, &client);
    RECT units{14, 12, 72, 18};
    MapDialogRect(window, &units);
    const int width = std::max(0, static_cast<int>(client.right - 2 * units.left));
    const int label_height = units.top;
    const int gap = label_height / 2;
    const int image_space = std::max(0, static_cast<int>(client.bottom - 2 * label_height - units.bottom - 6 * gap));
    auto& first = *images.front().bitmap;
    const int first_height = std::min(image_space / 3,
                                      MulDiv(width, static_cast<int>(first.GetHeight()), static_cast<int>(first.GetWidth())));

    int y = gap;
    const auto place = [&](int id, int height) {
        MoveWindow(GetDlgItem(window, id), units.left, y, width, height, TRUE);
        y += height + gap;
    };
    place(IDC_GUIDE_PROPERTIES_TEXT, label_height);
    place(IDC_GUIDE_PROPERTIES_IMAGE, first_height);
    place(IDC_GUIDE_LAUNCH_TEXT, label_height);
    place(IDC_GUIDE_LAUNCH_IMAGE, image_space - first_height);
    MoveWindow(GetDlgItem(window, IDOK), client.right - units.left - units.right, y, units.right, units.bottom, TRUE);
}

void DrawGuideImage(const DRAWITEMSTRUCT& item, Gdiplus::Bitmap& bitmap) {
    const auto& area = item.rcItem;
    FillRect(item.hDC, &area, GetSysColorBrush(COLOR_3DFACE));
    const int source_width = static_cast<int>(bitmap.GetWidth());
    const int source_height = static_cast<int>(bitmap.GetHeight());
    const int area_width = area.right - area.left;
    const int area_height = area.bottom - area.top;
    const auto scale = std::min(static_cast<double>(area_width) / source_width,
                                static_cast<double>(area_height) / source_height);
    const int width = static_cast<int>(source_width * scale);
    const int height = static_cast<int>(source_height * scale);
    const Gdiplus::Rect target(area.left + (area_width - width) / 2, area.top + (area_height - height) / 2,
                               width, height);
    Gdiplus::Graphics graphics(item.hDC);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    graphics.DrawImage(&bitmap, target, 0, 0, source_width, source_height, Gdiplus::UnitPixel);
}

INT_PTR CALLBACK GuideProc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(window, DWLP_USER, lparam);
    }
    const auto* images = reinterpret_cast<const GuideImages*>(GetWindowLongPtrW(window, DWLP_USER));
    switch (message) {
    case WM_INITDIALOG:
        FitGuideToMonitor(window);
        LayoutGuide(window, *images);
        return TRUE;
    case WM_SIZE:
        if (images) {
            LayoutGuide(window, *images);
        }
        return TRUE;
    case WM_DRAWITEM:
        if (images && (wparam == IDC_GUIDE_PROPERTIES_IMAGE || wparam == IDC_GUIDE_LAUNCH_IMAGE)) {
            const auto& item = *reinterpret_cast<const DRAWITEMSTRUCT*>(lparam);
            DrawGuideImage(item, *(*images)[wparam == IDC_GUIDE_PROPERTIES_IMAGE ? 0 : 1].bitmap);
            return TRUE;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wparam) == IDOK || LOWORD(wparam) == IDCANCEL) {
            EndDialog(window, 0);
            return TRUE;
        }
        break;
    case WM_CLOSE:
        EndDialog(window, 0);
        return TRUE;
    }
    return FALSE;
}
}

void ShowSteamGuide(HWND owner) {
    GdiPlusSession session;
    const Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&session.token, &input, nullptr) != Gdiplus::Ok) {
        throw helper::Error{L"无法打开 Steam 设置图解。"};
    }
    const auto instance = GetModuleHandleW(nullptr);
    const GuideImages images{ReadGuideImage(instance, IDR_STEAM_PROPERTIES),
                             ReadGuideImage(instance, IDR_STEAM_LAUNCH_OPTIONS)};
    if (DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_STEAM_GUIDE), owner, GuideProc,
                        reinterpret_cast<LPARAM>(&images)) == -1) {
        throw helper::Error{L"无法打开 Steam 设置图解。"};
    }
}
