[CmdletBinding()]
param(
    [string]$BuildDir = '',
    [string]$Output = ''
)

$ErrorActionPreference = 'Stop'
$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if ([string]::IsNullOrWhiteSpace($BuildDir)) { $BuildDir = Join-Path $repoRoot 'build' }
if ([string]::IsNullOrWhiteSpace($Output)) { $Output = Join-Path $repoRoot 'dist\MiniCraft.exe' }
$buildPath = [System.IO.Path]::GetFullPath($BuildDir)
$outputPath = [System.IO.Path]::GetFullPath($Output)
$projectDir = (Resolve-Path $PSScriptRoot).Path
$cmake = (Get-Command cmake -ErrorAction Stop).Source

# 每次配置都显式锁定 Release 与静态 CRT，保证从全新目录也能构建出无 VC++ 运行库依赖的单文件 exe
$configureArgs = @(
    '-S', $repoRoot,
    '-B', $buildPath,
    '-DCMAKE_BUILD_TYPE=Release',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
    '-DCMAKE_POLICY_VERSION_MINIMUM=3.5'
)
& $cmake @configureArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

& $cmake --build $buildPath --config Release --target MiniCraftHost vipterra_pack --parallel
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$hostExe = Join-Path $buildPath 'bin\Release\MiniCraftHost.exe'
$packerExe = Join-Path $buildPath 'bin\Release\vipterra_pack.exe'
$packArgs = @(
    '--runtime', $hostExe,
    '--project', $projectDir,
    '--engine', (Join-Path $repoRoot 'engine'),
    '--output', $outputPath,
    '--game-name', 'MiniCraft',
    '--game-version', '0.1.0'
)
& $packerExe @packArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$file = Get-Item -LiteralPath $outputPath
$hash = Get-FileHash -Algorithm SHA256 -LiteralPath $outputPath
Write-Host ''
Write-Host "Release exe : $($file.FullName)"
Write-Host "Size        : $($file.Length) bytes"
Write-Host "SHA-256     : $($hash.Hash)"
