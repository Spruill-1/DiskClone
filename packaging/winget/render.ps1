# Renders the winget manifest templates in this directory for a concrete
# release: fills in the version, the release date, and the SHA-256 of each
# published zip.
#
# The hashes MUST come from the same zips that are uploaded to the release, and
# those zips must contain the SIGNED binaries — see the step ordering note in
# .github/workflows/release.yml.

[CmdletBinding()]
param(
    # Version without the leading 'v', e.g. "0.1.0".
    [Parameter(Mandatory = $true)][string]$Version,

    # Directory holding diskclone-<version>-x64.zip and -arm64.zip.
    [string]$DistDir = 'dist',

    # Where the rendered manifests are written.
    [string]$OutDir = 'dist/winget',

    # Release date (UTC today by default), as YYYY-MM-DD.
    [string]$ReleaseDate = ((Get-Date).ToUniversalTime().ToString('yyyy-MM-dd'))
)

$ErrorActionPreference = 'Stop'
$templateDir = $PSScriptRoot
$identifier = 'Spruill-1.DiskClone'

function Get-ZipHash([string]$architecture) {
    $zip = Join-Path $DistDir "diskclone-$Version-$architecture.zip"
    if (-not (Test-Path $zip)) { throw "missing release artifact: $zip" }
    # winget manifests conventionally carry uppercase hex.
    return (Get-FileHash $zip -Algorithm SHA256).Hash.ToUpperInvariant()
}

$replacements = @{
    '__VERSION__'      = $Version
    '__RELEASE_DATE__' = $ReleaseDate
    '__SHA_X64__'      = Get-ZipHash 'x64'
    '__SHA_ARM64__'    = Get-ZipHash 'arm64'
}

New-Item -ItemType Directory -Force $OutDir | Out-Null
$rendered = @()
foreach ($suffix in @('.yaml', '.installer.yaml', '.locale.en-US.yaml')) {
    $name = "$identifier$suffix"
    $text = Get-Content (Join-Path $templateDir $name) -Raw
    # Drop the template-only banner; keep the schema directive on line 1.
    $text = $text -replace '(?m)^# Template - .*\r?\n', ''
    foreach ($key in $replacements.Keys) { $text = $text.Replace($key, $replacements[$key]) }

    if ($text -match '__[A-Z0-9_]+__') {
        throw "unreplaced placeholder in ${name}: $($Matches[0])"
    }

    $outPath = Join-Path $OutDir $name
    # winget-pkgs manifests are UTF-8; avoid a BOM and CRLF surprises.
    [System.IO.File]::WriteAllText($outPath, ($text -replace "`r`n", "`n"), (New-Object System.Text.UTF8Encoding $false))
    $rendered += $outPath
    Write-Output "rendered $outPath"
}

# Best-effort local validation. Absent on runners without the App Installer
# package, which is why this never fails the build on its own.
$winget = Get-Command winget -ErrorAction SilentlyContinue
if ($winget) {
    Write-Output "`nwinget validate $OutDir"
    $validateOutput = & winget validate --manifest $OutDir 2>&1
    $validateOutput | ForEach-Object { "  $_" }
    # winget exits non-zero for a warnings-only result (0x8A15C0E8) just as it
    # does for a real failure, so the exit code alone cannot distinguish them —
    # judge by the message instead.
    if (($validateOutput -join ' ') -notmatch 'validation succeeded') {
        throw "winget validate failed (exit code $LASTEXITCODE)"
    }
} else {
    Write-Output "`nwinget not available here; run 'winget validate --manifest $OutDir' before submitting."
}

Write-Output "`n$($rendered.Count) manifest(s) ready in $OutDir"
