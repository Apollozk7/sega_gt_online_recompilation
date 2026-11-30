<#
.SYNOPSIS
Packs the private build inputs needed by GitHub Actions into one small zip
(default.xbe + shared launcher/ + shared tools/x86/) so you can drop it into
Dropbox and paste its share link into the GitHub Secret BUILD_INPUTS_URL.

.EXAMPLE
.\source\tools\pack_ci_inputs.ps1
.\source\tools\pack_ci_inputs.ps1 -OutFile "C:\Users\panos\Dropbox\sgt_build_inputs.zip"
#>
param(
    [string]$OutFile = ''
)
$ErrorActionPreference = 'Stop'
$sourceRoot = Split-Path -Parent $PSScriptRoot
$recompRoot = (Resolve-Path (Join-Path $sourceRoot '..\..\..')).Path

$xbe = Join-Path $sourceRoot 'original\default.xbe'
$launcher = Join-Path $recompRoot 'launcher'
$x86 = Join-Path $recompRoot 'tools\x86'

foreach ($required in @($xbe, $launcher, $x86))
{
    if (-not (Test-Path -LiteralPath $required))
    {
        throw "Required build input missing: $required"
    }
}

if (-not $OutFile)
{
    $dropbox = Join-Path $env:USERPROFILE 'Dropbox'
    if (Test-Path -LiteralPath $dropbox)
    {
        $OutFile = Join-Path $dropbox 'sgt_build_inputs.zip'
    }
    else
    {
        $OutFile = Join-Path $sourceRoot '.local\sgt_build_inputs.zip'
    }
}

$stage = Join-Path $sourceRoot '.local\ci_inputs_stage'
if (Test-Path -LiteralPath $stage) { Remove-Item -LiteralPath $stage -Recurse -Force }
New-Item -ItemType Directory -Path (Join-Path $stage 'original'), (Join-Path $stage 'launcher'), (Join-Path $stage 'tools\x86') -Force | Out-Null

Copy-Item -LiteralPath $xbe -Destination (Join-Path $stage 'original\default.xbe')

# Copy only clean source files from launcher/ and tools/x86/ (skip .local, __pycache__, build artifacts).
Get-ChildItem -LiteralPath $launcher -Recurse -File | Where-Object {
    $_.FullName -notmatch '\\\.local\\|\\__pycache__\\|\.pyc$|\.obj$|\.lib$|\.pdb$'
} | ForEach-Object {
    $rel = $_.FullName.Substring($launcher.Length + 1)
    $dst = Join-Path (Join-Path $stage 'launcher') $rel
    New-Item -ItemType Directory -Path (Split-Path -Parent $dst) -Force | Out-Null
    Copy-Item -LiteralPath $_.FullName -Destination $dst
}

Get-ChildItem -LiteralPath $x86 -Recurse -File | Where-Object {
    $_.FullName -notmatch '\\\.local\\|\\__pycache__\\|\.pyc$'
} | ForEach-Object {
    $rel = $_.FullName.Substring($x86.Length + 1)
    $dst = Join-Path (Join-Path $stage 'tools\x86') $rel
    New-Item -ItemType Directory -Path (Split-Path -Parent $dst) -Force | Out-Null
    Copy-Item -LiteralPath $_.FullName -Destination $dst
}

if (Test-Path -LiteralPath $OutFile) { Remove-Item -LiteralPath $OutFile -Force }
New-Item -ItemType Directory -Path (Split-Path -Parent $OutFile) -Force | Out-Null
Compress-Archive -Path (Join-Path $stage '*') -DestinationPath $OutFile -CompressionLevel Optimal
Remove-Item -LiteralPath $stage -Recurse -Force

$sizeMB = [math]::Round((Get-Item -LiteralPath $OutFile).Length / 1MB, 2)
Write-Output "Packed CI build inputs ($sizeMB MB): $OutFile"
Write-Output "Next: Right-click -> Copy Dropbox link -> Add as GitHub Secret 'BUILD_INPUTS_URL'."
