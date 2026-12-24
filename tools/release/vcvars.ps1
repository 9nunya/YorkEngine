# Puts the Visual C++ compiler for one architecture (amd64, arm64) in the
# environment of the following GitHub Actions steps, so Ninja can use it.
param([Parameter(Mandatory)][string]$Architecture)
$ErrorActionPreference = "Stop"

$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
$install = & $vswhere -latest -products * -property installationPath
if (-not $install) { throw "Visual Studio was not found" }
$vcvars = Join-Path $install "VC\Auxiliary\Build\vcvarsall.bat"

$before = @{}
Get-ChildItem env: | ForEach-Object { $before[$_.Name] = $_.Value }
$lines = cmd /c "`"$vcvars`" $Architecture > nul && set"
if ($LASTEXITCODE -ne 0) { throw "vcvarsall $Architecture failed" }
foreach ($line in $lines) {
    $name, $value = $line -split "=", 2
    if ($name -and $before[$name] -ne $value) { "$name=$value" >> $env:GITHUB_ENV }
}
# CMake would otherwise pick whichever compiler is first on PATH (MinGW).
"CC=cl" >> $env:GITHUB_ENV
"CXX=cl" >> $env:GITHUB_ENV
