#Requires -Version 7.0
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Directory,
    [switch] $Signed,
    [switch] $IncludeHelper
)

$ErrorActionPreference = 'Stop'
$programs = 'Nerkuri.exe', 'nerkuri-cli.exe', 'nerkuri-recorder.exe'
$files = @(Get-ChildItem -LiteralPath $Directory -Force)
if (!$IncludeHelper -and ($files.Count -ne $programs.Count -or
    (Compare-Object -CaseSensitive $programs $files.Name))) {
    throw 'The signing archive must contain exactly the three Nerkuri executables at its root.'
}

function Assert-Publisher([string]$Path, [string]$Publisher) {
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($signature.Status -ne 'Valid' -or $signature.SignatureType -ne 'Authenticode' -or
        !$signature.TimeStamperCertificate -or
        $signature.SignerCertificate.GetNameInfo('SimpleName', $false) -cne $Publisher) {
        throw "Expected a valid timestamped signature from $Publisher on $Path."
    }
}

$project = Get-Content -Raw -LiteralPath "$PSScriptRoot/../../CMakeLists.txt"
if ($project -notmatch 'project\(Nerkuri VERSION (\d+\.\d+\.\d+) ') { throw 'Missing project version.' }
$version = $Matches[1]
foreach ($name in $programs) {
    $file = Get-Item -LiteralPath (Join-Path $Directory $name)
    $info = $file.VersionInfo
    if ($file.LinkType -or $file.Name -cne $name -or $info.OriginalFilename -cne $name -or
        $info.CompanyName -cne 'Teloxico' -or $info.ProductName -cne 'Nerkuri' -or
        $info.FileVersion -cne $version -or $info.ProductVersion -cne $version) {
        throw "Unexpected file or version metadata for $name."
    }
    if ($Signed) {
        Assert-Publisher $file.FullName 'SignPath Foundation'
    } elseif ((Get-AuthenticodeSignature -LiteralPath $file.FullName).Status -ne 'NotSigned') {
        throw "Expected an unsigned build of $name."
    }
}
if ($IncludeHelper) {
    $helper = Join-Path $Directory 'PresentMon/PresentMon-2.6.1-x64.exe'
    if ((Get-FileHash -LiteralPath $helper -Algorithm SHA256).Hash -ne '809c339627136cb618b1c702a330045614d90bed42a9a4c74f0d817d8142845a') {
        throw 'Unexpected PresentMon checksum.'
    }
    Assert-Publisher $helper 'Intel Corporation'
}
$version
