param(
    [string]$BuildDirectory = '',
    [string]$Generator = 'Visual Studio 18 2026',
    [string]$Config = 'Release'
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
if (-not $BuildDirectory)
{
    $BuildDirectory = Join-Path $projectRoot '.local\build-native'
}
cmake -S $projectRoot -B $BuildDirectory -G $Generator -A x64 -DSGT_PUBLISH=ON
if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed' }
cmake --build $BuildDirectory --config $Config
if ($LASTEXITCODE -ne 0) { throw 'Recompilation build failed' }
