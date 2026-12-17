# Builds and tests, before a commit, the Windows presets that catch most problems: clang-cl with clang-tidy, and MSVC
# release. Pass preset names to run others.
param([string[]]$Presets = @("clangcl-debug", "msvc-release"))
$ErrorActionPreference = "Stop"
if (-not $env:VCPKG_ROOT) {
	throw "Set VCPKG_ROOT to a vcpkg checkout at vcpkg.json's builtin-baseline"
}
if (-not (Get-Command cl -ErrorAction SilentlyContinue)) {
	$vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
	$vs = & $vswhere -latest -property installationPath
	$root = $env:VCPKG_ROOT
	& (Join-Path $vs "Common7\Tools\Launch-VsDevShell.ps1") -Arch amd64 -HostArch amd64 -SkipAutomaticLocation | Out-Null
	# The developer shell points VCPKG_ROOT at Visual Studio's own vcpkg.
	$env:VCPKG_ROOT = $root
}
Set-Location (Split-Path $PSScriptRoot)
foreach ($preset in $Presets) {
	cmake --workflow --preset $preset
	if ($LASTEXITCODE -ne 0) {
		throw "$preset failed; reproduce with: cmake --workflow --preset $preset"
	}
}
