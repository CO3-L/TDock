[CmdletBinding()]
param([string]$CMakePath)

$ErrorActionPreference = 'Stop'
if (-not $CMakePath) {
    $cmake = Get-Command cmake.exe -ErrorAction SilentlyContinue
    if ($cmake) {
        $CMakePath = $cmake.Source
    } else {
        $vswhere = Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
            $visualStudio = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
            if ($visualStudio) {
                $CMakePath = Join-Path $visualStudio 'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
            }
        }
    }
}
if (-not $CMakePath -or -not (Test-Path -LiteralPath $CMakePath -PathType Leaf)) {
    throw 'CMake was not found. Provide -CMakePath or install Visual Studio C++ tools with CMake and the Windows 11 SDK.'
}

$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
if (-not (Test-Path -LiteralPath $compiler -PathType Leaf)) {
    throw 'The .NET Framework C# compiler was not found.'
}

$win11Source = Join-Path $PSScriptRoot 'src\win11'
$build = Join-Path $PSScriptRoot 'build-win11'
$dist = Join-Path $PSScriptRoot 'dist-win11'
New-Item -ItemType Directory -Path $dist -Force | Out-Null

& $CMakePath -S $win11Source -B $build -G 'Visual Studio 17 2022' -A x64 '-DCMAKE_SYSTEM_VERSION=10.0.26100.0'
if ($LASTEXITCODE -ne 0) { throw 'Win11 native project configuration failed.' }
& $CMakePath --build $build --config Release --target TDockWin11Tap
if ($LASTEXITCODE -ne 0) { throw 'Win11 native compilation failed.' }
& $CMakePath --install $build --config Release --prefix $dist
if ($LASTEXITCODE -ne 0) { throw 'Could not stage the Win11 native library.' }

$source = Join-Path $PSScriptRoot 'src'
$sources = @(
    'TDock.cs',
    'TaskbarBackend.cs',
    'TrayPanel.cs',
    'TrayPanelEdge.cs',
    'TrayMenuTheme.cs',
    'win11\Win11Effects.cs',
    'RuntimeLibrary.cs',
    'Preferences.cs',
    'StartupShortcut.cs',
    'ControllerWindow.cs'
) | ForEach-Object { Join-Path $source $_ }
$manifest = Join-Path $source 'TDock.manifest'
$icon = Join-Path $PSScriptRoot 'assets\TDock.ico'
$nativeHash = Join-Path $build 'TDockWin11Tap.sha256'
(Get-FileHash -LiteralPath (Join-Path $dist 'TDockWin11Tap.dll') -Algorithm SHA256).Hash | Set-Content -LiteralPath $nativeHash -Encoding Ascii
& $compiler /nologo /codepage:65001 /target:winexe /platform:x64 /optimize+ "/win32manifest:$manifest" "/win32icon:$icon" "/resource:$nativeHash,TDock.NativeSHA256,private" "/out:$dist\TDock.exe" /r:System.Windows.Forms.dll /r:System.Drawing.dll /r:Microsoft.CSharp.dll @sources
if ($LASTEXITCODE -ne 0) { throw 'Win11 tray application compilation failed.' }

Get-ChildItem -LiteralPath $dist -File
