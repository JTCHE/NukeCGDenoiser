<#
Builds the Windows release asset for one Nuke version: install.ps1 -FromSource into a
throwaway Nuke user folder, then zips the staged plugin folder. The zip is what
install.ps1 downloads from the latest release.

  powershell -File src\release\package_windows.ps1 -NukeRoot "C:\Program Files\Nuke17.0v3"

Upload the zip to a GitHub release: gh release create <tag> <zip>
#>
param(
    [Parameter(Mandatory)] [string]$NukeRoot,
    [string]$OutputDir = (Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'build\release')
)

$ErrorActionPreference = 'Stop'

if ((Split-Path -Leaf $NukeRoot) -notmatch 'Nuke(\d+\.\d+)') { throw "No Nuke version in '$NukeRoot'." }
$nukeVersion = $Matches[1]
$repositoryRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$stagingDir = Join-Path $env:TEMP "nuke-denoiser-package-$(Get-Date -Format yyyyMMdd-HHmmss)"
New-Item -ItemType Directory -Force -Path $stagingDir, $OutputDir | Out-Null

& (Join-Path $repositoryRoot 'install.ps1') -NukePath $NukeRoot -Unattended -FromSource -NukeUserDir $stagingDir
$dll = Join-Path $stagingDir 'nuke-denoiser\denoiser.dll'
if (-not (Test-Path $dll)) { throw "install.ps1 staged no denoiser.dll in $stagingDir." }

$zip = Join-Path $OutputDir "nuke-denoiser-nuke$nukeVersion-windows.zip"
if (Test-Path $zip) { throw "$zip already exists: move it away first." }
& (Join-Path $env:SystemRoot 'System32\tar.exe') -a -cf $zip -C $stagingDir 'nuke-denoiser'
if ($LASTEXITCODE -ne 0) { throw 'tar failed.' }
Write-Host "Release asset: $zip"
