[CmdletBinding()]
param([switch]$OnlineSymbols)

$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot 'build'
$cmake = (Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') -Pattern '^CMAKE_COMMAND:INTERNAL=(.*)$').Matches[0].Groups[1].Value
& $cmake --build $build --config Release --target TDockResamplingTest TDockResolverTest
if ($LASTEXITCODE) { throw 'Native test build failed.' }
& (Join-Path $build 'Release\TDockResamplingTest.exe')
if ($LASTEXITCODE) { throw 'Native resampling test failed.' }
& (Join-Path $build 'Release\TDockResolverTest.exe')
if ($LASTEXITCODE) { throw 'Native resolver test failed.' }

$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$source = Join-Path $PSScriptRoot 'src'
$inputs = @('TDock.cs','TaskbarBackend.cs','TrayPanel.cs','TrayPanelEdge.cs','TrayMenuTheme.cs','NativeEffects.cs','ExplorerSymbols.cs','RuntimeLibrary.cs','Preferences.cs','StartupShortcut.cs','ControllerWindow.cs') | ForEach-Object { Join-Path $source $_ }
$manifest = Join-Path $source 'TDock.manifest'
$version = & (Join-Path $PSScriptRoot 'Get-TDockVersion.ps1')
$zip = Join-Path $PSScriptRoot "dist\TDock-$($version.Release)-win10-x64.zip"
$digest = ((Get-Content -LiteralPath "$zip.sha256" -Raw).Trim() -split '\s+')[0]
if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $digest) { throw 'Incorrect ZIP digest.' }

$run = Join-Path $build ('tests-' + [Guid]::NewGuid().ToString('N'))
$pkg = Join-Path $run 'package'
New-Item -Path $run -ItemType Directory | Out-Null
try {
    Expand-Archive -LiteralPath $zip -DestinationPath $pkg
    foreach ($exe in @('TDock.exe','TDock-Uninstall.exe')) {
        $null = & (Join-Path $PSScriptRoot 'Get-TDockVersion.ps1') -AppPath (Join-Path $pkg $exe)
    }
    $expected = @('README.md','TDock.exe','TDockNative.dll','TDock-Uninstall.exe','MinHook-LICENSE.txt')
    if (Compare-Object $expected @((Get-ChildItem -LiteralPath $pkg -Force).Name)) { throw 'Unexpected package contents.' }
    $runner = Join-Path $run 'Regression.exe'
    & $compiler /nologo /debug:pdbonly /codepage:65001 /platform:x64 /main:TDock.Regression "/win32manifest:$manifest" "/out:$runner" /r:System.Drawing.dll /r:System.Windows.Forms.dll /r:Microsoft.CSharp.dll @inputs (Join-Path $PSScriptRoot 'tests\Regression.cs')
    if ($LASTEXITCODE) { throw 'Regression tests failed to compile.' }
    & $runner $pkg $run $OnlineSymbols.IsPresent
    if ($LASTEXITCODE) { throw 'Regression tests failed.' }
} finally {
    if ((Split-Path -Parent $run) -eq $build -and (Split-Path -Leaf $run) -match '^tests-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $run -Recurse -Force
    }
}
