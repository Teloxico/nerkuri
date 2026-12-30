#Requires -Version 7.3
[CmdletBinding(DefaultParameterSetName='Unsigned')]
param(
    [Parameter(Mandatory)] [string] $Directory,
    [Parameter(Mandatory,ParameterSetName='Signed')] [string] $OriginalDirectory,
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
    $pe = [System.Reflection.PortableExecutable.PEReader]::new($file.OpenRead())
    try {
        if ($pe.PEHeaders.CoffHeader.Machine -ne 'Amd64' -or $pe.PEHeaders.PEHeader.Magic -ne 'PE32Plus') {
            throw "Expected an x64 executable for $name."
        }
    } finally { $pe.Dispose() }
    if ($PSCmdlet.ParameterSetName -eq 'Signed') {
        Assert-Publisher $file.FullName 'SignPath Foundation'
        if (!('Nerkuri.WindowsImage' -as [type])) {
            Add-Type -Path "$PSScriptRoot/WindowsImage.cs"
        }
        $original = (Get-Item -LiteralPath (Join-Path $OriginalDirectory $name)).FullName
        if ([Nerkuri.WindowsImage]::Digest($file.FullName) -ne [Nerkuri.WindowsImage]::Digest($original)) {
            throw "Signed image differs from the submitted build for $name."
        }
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
