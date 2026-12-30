#Requires -Version 7.3
[CmdletBinding(DefaultParameterSetName='Preview')]
param(
    [Parameter(Mandatory)] [string] $Directory,
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [Parameter(Mandatory,ParameterSetName='Submission')] [ValidatePattern('^[A-Za-z0-9.-]{3,50}$')] [string] $IdentityName,
    [Parameter(Mandatory,ParameterSetName='Submission')] [ValidatePattern('^CN=.+')] [string] $Publisher,
    [Parameter(Mandatory,ParameterSetName='Submission')] [string] $PublisherDisplayName,
    [string] $MakeAppx
)

$ErrorActionPreference = 'Stop'
if (!$MakeAppx) {
    $kits = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots').KitsRoot10
    $MakeAppx = Get-ChildItem "$kits/bin/*/x64/makeappx.exe" |
        Sort-Object { [version]$_.Directory.Parent.Name } -Descending |
        Select-Object -First 1 -ExpandProperty FullName
}
if (!$MakeAppx) { throw 'Install the Windows SDK or supply -MakeAppx.' }

$Directory = (Resolve-Path -LiteralPath $Directory).Path
$version = & "$PSScriptRoot/Check-Programs.ps1" -Directory $Directory -IncludeHelper
[xml]$xml = Get-Content -LiteralPath "$PSScriptRoot/AppxManifest.xml" -Raw
$identity = $xml.Package.Identity
$identity.SetAttribute('Version', "$version.0")
$filename = "Nerkuri-$version-x64-preview.msix"
if ($PSCmdlet.ParameterSetName -eq 'Submission') {
    if ($IdentityName -eq $identity.GetAttribute('Name') -or $Publisher -eq $identity.Publisher -or
        [string]::IsNullOrWhiteSpace($PublisherDisplayName)) {
        throw 'Use the identity assigned by Partner Center for a submission.'
    }
    $identity.SetAttribute('Name', $IdentityName)
    $identity.SetAttribute('Publisher', $Publisher)
    $xml.Package.Properties.PublisherDisplayName = $PublisherDisplayName
    $filename = "Nerkuri-$version-x64.msix"
}

# Reject stray recordings, local configuration or unexpected libraries.
$expected = @('Nerkuri.exe','nerkuri-cli.exe','nerkuri-recorder.exe','PresentMon\PresentMon-2.6.1-x64.exe',
    'PRIVACY.md','SECURITY.md','CODE_SIGNING.md','RECORDER.md','LICENSE','IBM-Plex-LICENSE.txt','START-HERE.txt')
$expected += Get-ChildItem "$PSScriptRoot/../licenses" -File -Recurse | ForEach-Object {
    [IO.Path]::GetRelativePath((Resolve-Path "$PSScriptRoot/..").Path, $_.FullName)
}
$payload = @(Get-ChildItem -LiteralPath $Directory -File -Recurse -Force | ForEach-Object {
    [IO.Path]::GetRelativePath($Directory, $_.FullName)
})
if (Compare-Object -CaseSensitive $expected $payload) { throw 'Unexpected or missing package files. Start from a clean install directory.' }

$work = [IO.Directory]::CreateTempSubdirectory('Nerkuri-MSIX-').FullName
try {
    $stage = Join-Path $work 'stage'
    foreach ($name in $expected) {
        $dest = Join-Path $stage $name
        [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dest))
        [IO.File]::Copy((Join-Path $Directory $name), $dest)
    }
    $xml.Save((Join-Path $stage 'AppxManifest.xml'))

    Add-Type -AssemblyName System.Drawing
    $assets = [IO.Directory]::CreateDirectory((Join-Path $stage 'Assets'))
    $logo = [Drawing.Image]::FromFile((Resolve-Path "$PSScriptRoot/../../assets/nerkuri.png").Path)
    try {
        foreach ($size in 44,50,150) {
            $asset = if ($size -eq 50) { 'StoreLogo' } else { 'Square{0}x{0}Logo' -f $size }
            $bitmap = [Drawing.Bitmap]::new($logo, $size, $size)
            try { $bitmap.Save((Join-Path $assets.FullName "$asset.png"), [Drawing.Imaging.ImageFormat]::Png) }
            finally { $bitmap.Dispose() }
        }
    } finally { $logo.Dispose() }

    $package = Join-Path $work $filename
    & $MakeAppx pack /d $stage /p $package /no
    if ($LASTEXITCODE) { throw 'MSIX creation failed.' }
    $unpacked = Join-Path $work 'unpacked'
    & $MakeAppx unpack /p $package /d $unpacked /no
    if ($LASTEXITCODE) { throw 'MSIX unpack failed.' }
    foreach ($item in Get-ChildItem $stage -File -Recurse) {
        $copy = Join-Path $unpacked ([IO.Path]::GetRelativePath($stage, $item.FullName))
        if ((Get-FileHash -LiteralPath $item.FullName).Hash -ne (Get-FileHash -LiteralPath $copy).Hash) {
            throw "MSIX round-trip mismatch for $copy."
        }
    }
    $out = [IO.Directory]::CreateDirectory($ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory))
    $destination = Join-Path $out.FullName $filename
    [IO.File]::Copy($package, $destination)
    Write-Host "Created unsigned $destination"
} finally {
    if ([IO.Path]::GetDirectoryName($work) -eq [IO.Path]::TrimEndingDirectorySeparator([IO.Path]::GetTempPath()) -and
        [IO.Path]::GetFileName($work).StartsWith('Nerkuri-MSIX-')) {
        Remove-Item -LiteralPath $work -Recurse -Force
    }
}
