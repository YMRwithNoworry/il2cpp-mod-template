param(
    [switch]$Test
)

$ErrorActionPreference = 'Stop'

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) {
    throw '找不到 Visual Studio Installer。请安装 Visual C++ Build Tools 与 Windows SDK。'
}

$installationPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $installationPath) {
    throw '找不到 Visual C++ x64 工具集。请在 Visual Studio Installer 中添加 VC.Tools.x86.x64。'
}

$developerCommand = Join-Path $installationPath 'Common7\Tools\VsDevCmd.bat'
$env:CARGO_TARGET_DIR = Join-Path $env:PUBLIC 'Documents\ark-mod-manager-target'

$manifest = Join-Path $PSScriptRoot 'Cargo.toml'
if ($Test) {
    $cargoCommand = "cargo test --manifest-path `"$manifest`" --target x86_64-pc-windows-msvc"
} else {
    $cargoCommand = "cargo build --release --manifest-path `"$manifest`" --target x86_64-pc-windows-msvc"
}

$command = "call `"$developerCommand`" -arch=amd64 -host_arch=amd64 && $cargoCommand"
& cmd.exe /d /s /c $command
if ($LASTEXITCODE -ne 0) {
    exit $LASTEXITCODE
}

Write-Host "管理器可执行文件：$env:CARGO_TARGET_DIR\x86_64-pc-windows-msvc\release\ark-mod-manager.exe"
