#pragma once

#include <windows.h>
#include "helper.h"

namespace helper {
std::filesystem::path ChooseGrimToolsJson(HWND parent);
Bytes DownloadVerifiedBuild(HWND parent, const std::string& id);
void ShowGrimToolsImport(HWND parent);
}
