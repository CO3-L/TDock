[CmdletBinding()]
param([string]$AppPath)

$ErrorActionPreference = 'Stop'
$manifest = Join-Path $PSScriptRoot 'src\TDock.manifest'
$fileVersion = [version]([xml](Get-Content -LiteralPath $manifest -Raw)).assembly.assemblyIdentity.version
# Keep all Windows version fields. Omit a zero patch number in public names only.
$release = $fileVersion.ToString(3) -replace '\.0$', ''
if ($AppPath) {
    $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($AppPath)
    if ($info.FileVersion -ne $fileVersion.ToString() -or $info.ProductVersion -ne $release) {
        throw "Rebuild $AppPath before packaging. Expected file version $fileVersion and product version $release."
    }
}
[pscustomobject]@{ File = $fileVersion.ToString(); Release = $release }
