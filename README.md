# GDIB Helper

在 Windows 10/11 x64 上安装和更新《恐怖黎明》的 GDIA / GDIB 装备盒子。安装工具使用 Visual C++ 和 Windows 原生界面，静态链接运行库，可以直接运行。

安装助手使用 Win32 构建。它在启动时检查系统位数，并在 32 位 Windows 上提示需要使用 64 位系统。

## 安装和更新

1. 从 [GDIB Helper Releases](https://github.com/limalivy/gdibHelper/releases) 下载并解压 `GDIBHelper-v*-windows-x64.zip`，运行 `GDIBHelper.exe`。
2. 确认窗口显示的 Grim Dawn 安装目录及当前游戏版本。工具会查找 Steam 库，也可用「选择目录」手动指定包含 `x64` 子目录的游戏安装目录。
3. 将 [GDIA / GDIB Actions](https://github.com/limalivy/gdia/actions) 中下载的产物 ZIP 拖入窗口，或拖到 `GDIBHelper.exe` 图标上。也支持 [GDIA / GDIB Releases](https://github.com/limalivy/gdia/releases) 的 `GDIA-v*.zip` 和 `GDIB-v*.zip`。Actions 产物里的内层 ZIP 会自动读取。
4. 检查窗口显示的适配版本，退出游戏，再点「安装 / 更新」。
5. 安装或更新成功后，窗口会弹出 Steam 设置图解。按图将启动选项设为「玩 Grim Dawn」（Windows x64），再点「我已完成设置」。盒子会随游戏启动，可以关闭安装助手，直接从 Steam 启动游戏。

工具会读取游戏引擎版本，并在有 Steam 清单时核对构建号。它还会与包内 `game-version.json` 比较 `Game.dll` 和 `Engine.dll` 的大小和 PE 时间戳。发现不匹配时会显示差异并停用安装。引擎显示版本无法识别时，可以在两个模块指纹匹配后确定包所适配的版本。

安装将更新游戏目录中的 `x64\winmm.dll`，以及 `%LOCALAPPDATA%\GDIA\GDIA.dll` 或 `%LOCALAPPDATA%\GDIB\GDIB.dll`。工具保留装备数据和旧版安装目录，支持从 GDIA 升级到 GDIB。检测到 GDIB 的代理或主 DLL 时会禁止降级到 GDIA。检测到第三方 `winmm.dll` 时会停止安装。

## 构建

在仓库根目录使用 Visual Studio 2022 的 C++ 桌面工具集和 CMake 3.24 或更新版本。

```powershell
cmake -S . -B build/win32 -G 'Visual Studio 17 2022' -A Win32 -T host=x64
cmake --build build/win32 --config Release --parallel
ctest --test-dir build/win32 -C Release --output-on-failure
cpack --config build/win32/CPackConfig.cmake -C Release -B out
```

GitHub Actions 使用 Visual Studio 2026。在本地使用同一版本时，请用 CMake 4.2 或更新版本，并将 `-G` 后的生成器改为 `'Visual Studio 18 2026'`。

推送到 `main`、提交指向 `main` 的 PR 和手动运行时，Actions 会构建、测试并上传 ZIP。推送与 `CMakeLists.txt` 工程版本一致的 `v*` 标签时，Actions 还会将 ZIP 发布到 Releases。
