# 方舟 Mod 管理器

这是基于 GPUI Kit 的 Windows 桌面前端，用于选择游戏程序、`il2cpp_mod.dll` 与手动映射器，生成运行配置，并通过映射器启动游戏。

## 构建与启动

先在仓库根目录构建 DLL，再构建管理器：

```powershell
..\build.ps1
..\manager\build.ps1
```

需要运行配置序列化测试时：

```powershell
..\manager\build.ps1 -Test
```

可执行文件默认写入 `%PUBLIC%\Documents\ark-mod-manager-target\x86_64-pc-windows-msvc\release\ark-mod-manager.exe`。GPUI Kit 的 Windows 清单资源使用 MSVC 格式，管理器使用 MSVC x64 目标构建。项目 DLL 仍按根目录构建脚本使用 MinGW。

管理器会优先使用 `E:\manual-mapper-v1.0\map_dll_x64.exe`。其他安装位置可通过“浏览…”选择。

## 使用

1. 选择 `Arknights.exe`、已构建的 `il2cpp_mod.dll` 和 `map_dll_x64.exe`。
2. 调整攻速、伤害、生命倍率和功能开关。
3. 选择“保存配置”写入游戏目录下的 `il2cpp-mod\tools.ini`，或选择“安装并启动游戏”复制 DLL、保存设置并运行映射器的 `--launch` 模式。
4. 注入器输出会显示在单独的控制台窗口中。

映射器命令会传入 `--tls`，以初始化当前 DLL 的 TLS 目录。

安装目录为所选游戏可执行文件所在目录中的 `il2cpp-mod` 子目录。管理器会把该目录作为当前目录，并向映射器进程设置 `IL2CPP_MOD_DIR`，供 DLL 定位 `tools.ini` 与日志。
