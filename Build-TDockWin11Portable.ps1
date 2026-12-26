[CmdletBinding()]
param(
    [string]$OutputDirectory = (Join-Path $PSScriptRoot 'dist-win11'),
    [ValidatePattern('^r[0-9]+$')][string]$Revision
)

$ErrorActionPreference = 'Stop'
$dist = Join-Path $PSScriptRoot 'dist-win11'
$app = Join-Path $dist 'TDock.exe'
$version = & (Join-Path $PSScriptRoot 'Get-TDockVersion.ps1') -AppPath $app
$bundle = "TDock-$($version.Release)-win11-x64"
if ($Revision) { $bundle += "-$Revision" }
$compiler = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319\csc.exe'
$source = Join-Path $PSScriptRoot 'src'
$icon = Join-Path $PSScriptRoot 'assets\TDock.ico'
$appManifest = Join-Path $source 'TDock.manifest'

New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$stage = Join-Path ([IO.Path]::GetTempPath()) ('TDock-win11-package-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $stage | Out-Null
try {
    $packageNames = @('README.md', 'TDockWin11Tap.dll', 'TDock.exe')
    foreach ($name in $packageNames) {
        $inputFile = if ($name -eq 'README.md') {
            Join-Path $PSScriptRoot 'README-portable-win11.md'
        } else {
            Join-Path $dist $name
        }
        $outputFile = Join-Path $stage $name
        Copy-Item -LiteralPath $inputFile -Destination $outputFile
        if ($name -eq 'README.md') {
            $license = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'LICENSE')).TrimEnd()
            [IO.File]::AppendAllText($outputFile, "`r`n`r`n## TDock license`r`n`r`n" + $license + "`r`n")
        }
    }
    $packageFiles = $packageNames | ForEach-Object { Join-Path $stage $_ }
    # Verify TDock.exe and TDockWin11Tap.dll come from the exact same build.
    $assembly = [Reflection.Assembly]::Load([IO.File]::ReadAllBytes((Join-Path $stage 'TDock.exe')))
    $stream = $assembly.GetManifestResourceStream('TDock.NativeSHA256')
    if (!$stream) { throw 'Missing native build fingerprint. Run Build-TDockWin11.ps1 before packaging.' }
    $reader = [IO.StreamReader]::new($stream)
    try { $expectedNative = $reader.ReadToEnd().Trim() } finally { $reader.Dispose() }
    if ((Get-FileHash -LiteralPath (Join-Path $stage 'TDockWin11Tap.dll') -Algorithm SHA256).Hash -ne $expectedNative) {
        throw 'TDockWin11Tap.dll does not match TDock.exe. Run Build-TDockWin11.ps1 before packaging.'
    }

    $fileList = Join-Path $stage 'PackageFiles.txt'
    $manifestEntries = foreach ($name in $packageNames) {
        $hash = (Get-FileHash -LiteralPath (Join-Path $stage $name) -Algorithm SHA256).Hash
        "$name`t$hash"
    }
    @($bundle) + $manifestEntries | Set-Content -LiteralPath $fileList -Encoding Ascii

    $versionSource = Join-Path $stage 'PortableVersion.cs'
    @(
        "[assembly: System.Reflection.AssemblyVersion(""$($version.File)"")]"
        "[assembly: System.Reflection.AssemblyFileVersion(""$($version.File)"")]"
        "[assembly: System.Reflection.AssemblyInformationalVersion(""$($version.Release)"")]"
    ) | Set-Content -LiteralPath $versionSource -Encoding Ascii
    $uninstaller = Join-Path $stage 'TDock-Uninstall.exe'
    $sources = @('PortableUninstall.cs', 'PortableCleanup.cs', 'PendingCacheCleanup.cs', 'ExplorerRestart.cs',
        'ControllerWindow.cs', 'StartupShortcut.cs') |
        ForEach-Object { Join-Path $source $_ }
    $options = @(
        '/nologo', '/codepage:65001', '/target:winexe', '/platform:x64', '/optimize+', "/out:$uninstaller",
        "/win32manifest:$appManifest", "/win32icon:$icon", "/resource:$fileList,TDock.PortableFiles,private",
        '/r:System.Windows.Forms.dll', '/r:System.Drawing.dll', '/r:Microsoft.CSharp.dll'
    )
    & $compiler @options @sources $versionSource
    if ($LASTEXITCODE -ne 0) { throw 'Win11 portable uninstaller compilation failed.' }

    $zip = Join-Path $stage "$bundle.zip"
    Compress-Archive -LiteralPath ($packageFiles + $uninstaller) -DestinationPath $zip -CompressionLevel Optimal
    $checksum = (Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash.ToLowerInvariant()
    "$checksum  $bundle.zip" | Set-Content -LiteralPath "$zip.sha256" -Encoding Ascii

    Copy-Item -LiteralPath $zip, "$zip.sha256" -Destination $OutputDirectory -Force
    Get-Item -LiteralPath (Join-Path $OutputDirectory "$bundle.zip"), (Join-Path $OutputDirectory "$bundle.zip.sha256")
} finally {
    Get-ChildItem -LiteralPath $stage -File | ForEach-Object { Remove-Item -LiteralPath $_.FullName }
    [IO.Directory]::Delete($stage)
}
