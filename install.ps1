<#
.SYNOPSIS
  Builds YorkEngine from this checkout and installs york.exe and york-editor.exe
  (Windows). Each binary carries the york-player runtime,
  shaders and fonts inside itself.

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\install.ps1
  powershell -ExecutionPolicy Bypass -File .\install.ps1 -Prefix "C:\Tools\York" -NoPath
#>
param(
    # Where bin\ and share\york\ go.
    [string]$Prefix = (Join-Path $env:LOCALAPPDATA "York"),
    # Do not add <Prefix>\bin to the user PATH.
    [switch]$NoPath
)

$ErrorActionPreference = "Stop"
Set-Location -Path $PSScriptRoot

function Say($message) { Write-Host "==> $message" -ForegroundColor Cyan }
function Need($tool, $hint) {
    if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) {
        throw "'$tool' was not found. $hint"
    }
}

Need "cmake" "Install CMake 3.25+ (winget install Kitware.CMake) or use a Visual Studio Developer PowerShell."
Need "python" "Install Python 3 (winget install Python.Python.3.12)."
$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
if (-not (Test-Path $vswhere) -or -not (& $vswhere -version "[17.0,18.0)" -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath)) {
    throw "Visual Studio 2022 with 'Desktop development with C++' is required (winget install Microsoft.VisualStudio.2022.Community)."
}

Say "Configuring (Visual Studio 2022, x64)"
cmake --preset windows-msvc
if ($LASTEXITCODE -ne 0) { throw "configure failed" }

Say "Building york and york-editor (Release)"
cmake --build --preset windows-msvc --target york york-editor
if ($LASTEXITCODE -ne 0) { throw "build failed" }

Say "Installing into $Prefix"
New-Item -ItemType Directory -Force -Path $Prefix | Out-Null
cmake --install out/build/windows-msvc --config Release --prefix $Prefix --component York
if ($LASTEXITCODE -ne 0) { throw "install failed" }

$bin = Join-Path $Prefix "bin"
Say "Installed: $bin\york.exe, $bin\york-editor.exe"

if (-not $NoPath) {
    $userPath = [Environment]::GetEnvironmentVariable("Path", "User")
    $entries = @($userPath -split ";" | Where-Object { $_ -ne "" })
    if ($entries -notcontains $bin) {
        [Environment]::SetEnvironmentVariable("Path", (($entries + $bin) -join ";"), "User")
        Say "Added $bin to your user PATH (open a new terminal to use 'york')."
    }
}
