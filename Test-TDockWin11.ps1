[CmdletBinding()]
param([ValidatePattern('^r[0-9]+$')][string]$Revision)

$ErrorActionPreference = 'Stop'
$build = Join-Path $PSScriptRoot 'build-win11'
$cmake = (Select-String -LiteralPath (Join-Path $build 'CMakeCache.txt') -Pattern '^CMAKE_COMMAND:INTERNAL=(.*)$').Matches[0].Groups[1].Value
& $cmake --build $build --config Release --target TDockWin11Test
if ($LASTEXITCODE) { throw 'Win11 native test build failed.' }
& (Join-Path $build 'Release\TDockWin11Test.exe')
if ($LASTEXITCODE) { throw 'Win11 native tests failed.' }

$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$source = Join-Path $PSScriptRoot 'src'
$inputs = @(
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
$version = & (Join-Path $PSScriptRoot 'Get-TDockVersion.ps1')
$bundle = "TDock-$($version.Release)-win11-x64"
if ($Revision) { $bundle += "-$Revision" }
$zip = Join-Path $PSScriptRoot "dist-win11\$bundle.zip"
$digest = ((Get-Content -LiteralPath "$zip.sha256" -Raw).Trim() -split '\s+')[0]
if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $digest) { throw 'Incorrect Win11 ZIP digest.' }

$run = Join-Path $build ('tests-' + [Guid]::NewGuid().ToString('N'))
$pkg = Join-Path $run 'package'
New-Item -Path $run -ItemType Directory | Out-Null
try {
    Expand-Archive -LiteralPath $zip -DestinationPath $pkg
    foreach ($exe in @('TDock.exe','TDock-Uninstall.exe')) {
        $null = & (Join-Path $PSScriptRoot 'Get-TDockVersion.ps1') -AppPath (Join-Path $pkg $exe)
    }
    $expected = @('README.md', 'TDock.exe', 'TDockWin11Tap.dll', 'TDock-Uninstall.exe')
    if (Compare-Object $expected @((Get-ChildItem -LiteralPath $pkg -Force).Name)) {
        throw 'Unexpected Win11 package contents.'
    }
    $runner = Join-Path $run 'RegressionWin11.exe'
    & $compiler /nologo /debug:pdbonly /codepage:65001 /platform:x64 /main:TDock.RegressionWin11 "/win32manifest:$manifest" "/out:$runner" /r:System.Drawing.dll /r:System.Windows.Forms.dll /r:Microsoft.CSharp.dll @inputs (Join-Path $PSScriptRoot 'tests\RegressionWin11.cs')
    if ($LASTEXITCODE) { throw 'Win11 regression tests failed to compile.' }
    & $runner $pkg $run
    if ($LASTEXITCODE) { throw 'Win11 regression tests failed.' }
} finally {
    if ((Split-Path -Parent $run) -eq $build -and (Split-Path -Leaf $run) -match '^tests-[0-9a-f]{32}$') {
        Remove-Item -LiteralPath $run -Recurse -Force
    }
}
