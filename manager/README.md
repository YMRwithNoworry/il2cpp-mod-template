# 方舟 Mod 管理器

这是基于 GPUI Kit 的 Windows 桌面前端。启动时会自动查找运行中的 `Arknights.exe`，部署内置的 `il2cpp_mod.dll` 和手动映射器后按 PID 注入。管理器会保存最近识别到的游戏路径，供“安装并启动游戏”按钮在游戏未运行时使用。

## 构建与启动

先在仓库根目录构建 DLL，再构建管理器。DLL 在编译时嵌入管理器，映射器后端来自 `manager/backend/map_dll_x64.exe`：

```powershell
..\build.ps1
..\manager\build.ps1
```

需要运行配置序列化测试时：

```powershell
..\manager\build.ps1 -Test
```

可执行文件默认写入 `%PUBLIC%\Documents\ark-mod-manager-target\x86_64-pc-windows-msvc\release\ark-mod-manager.exe`。GPUI Kit 的 Windows 清单资源使用 MSVC 格式，管理器使用 MSVC x64 目标构建。项目 DLL 仍按根目录构建脚本使用 MinGW。

映射器和 Mod DLL 会在运行时部署到 `%LOCALAPPDATA%\ArkModManager\backend` 与游戏目录下的 `il2cpp-mod`。前端不提供游戏、DLL 或映射器路径选择项。

## 使用

1. 启动管理器时会查找当前运行的 `Arknights.exe`，并自动尝试注入。注入结果显示在窗口状态区域。
2. 调整攻速、伤害、生命倍率和功能开关。
3. “保存配置”写入游戏目录下的 `il2cpp-mod\tools.ini`。“安装并启动游戏”会在游戏已运行时更新当前 PID 的注入，在游戏未运行时使用上次识别到的路径启动并注入。

映射器命令会传入 `--apc`，通过目标进程的可警告等待线程执行注入。注入在后台线程运行，界面不会因等待而卡住；超过 60 秒仍未完成时会终止映射器并显示失败原因。

安装目录为自动识别到的游戏可执行文件所在目录中的 `il2cpp-mod` 子目录。管理器会把该目录作为当前目录，并向映射器进程设置 `IL2CPP_MOD_DIR`，供 DLL 定位 `tools.ini` 与日志。
