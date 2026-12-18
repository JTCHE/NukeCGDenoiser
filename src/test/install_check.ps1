<#
Installs the plugin the way a new user does and proves it loads and denoises.
Needs Nuke, so it is a local check; the GitHub Action covers what needs no Nuke.

Clones the repository into a fresh folder, runs install.ps1 there with the chosen
PowerShell into a throwaway Nuke user folder (the real ~/.nuke is not touched), then
starts Nuke headless with only that folder and denoises a frame with every
denoiser. Prints PASS or FAIL per step; exits 1 on any failure.

  powershell -File src\test\install_check.ps1 -NukeRoot "C:\Program Files\Nuke17.0v3" -Shell powershell
#>
param(
    [Parameter(Mandatory)] [string]$NukeRoot,
    # powershell = Windows PowerShell 5.1, pwsh = PowerShell 7.
    [ValidateSet('powershell', 'pwsh')] [string]$Shell = 'powershell',
    [string]$Branch = 'main',
    [string]$Repository = 'https://github.com/JTCHE/NukeCGDenoiser',
    [string]$WorkDir = (Join-Path $env:TEMP "nuke-denoiser-install-check-$(Get-Date -Format yyyyMMdd-HHmmss)")
)

$ErrorActionPreference = 'Stop'
$failures = 0
function Report {
    param([string]$Name, [bool]$Passed, [string]$Detail = '')
    Write-Host ("{0}  {1} {2}" -f ($(if ($Passed) { 'PASS' } else { 'FAIL' }), $Name, $Detail))
    if (-not $Passed) { $script:failures++ }
}

$repositoryDir = Join-Path $WorkDir 'repo'
$nukeUserDir   = Join-Path $WorkDir 'nuke_user'
$homeDir       = Join-Path $WorkDir 'home'
New-Item -ItemType Directory -Force -Path $WorkDir, $nukeUserDir, (Join-Path $homeDir '.nuke') | Out-Null
Write-Host "Work folder: $WorkDir"

git clone --quiet --depth 1 --branch $Branch $Repository $repositoryDir
Report 'clone' ($LASTEXITCODE -eq 0) $Branch

$installLog = Join-Path $WorkDir 'install.log'
& $Shell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repositoryDir 'install.ps1') `
    -NukePath $NukeRoot -Unattended -NukeUserDir $nukeUserDir *> $installLog
$installed = Test-Path (Join-Path $nukeUserDir 'nuke-denoiser\denoiser.dll')
Report "install with $Shell" ($LASTEXITCODE -eq 0 -and $installed) "log: $installLog"
Report 'OptiX headers fetched' ((Get-Content $installLog -Raw) -match 'OptiX headers  :')

# Headless: a checkerboard through each denoiser, written as EXR.
$checkScript = Join-Path $WorkDir 'denoise_check.py'
@'
import os
import sys

import nuke

folder = sys.argv[1]
checker = nuke.nodes.CheckerBoard2()
for device in ["CPU", "CUDA", "OptiX"]:
    node = nuke.nodes.Denoiser(inputs=[checker])
    node.knob("device").fromScript(device)
    path = os.path.join(folder, "denoised_%s.exr" % device).replace("\\", "/")
    write = nuke.nodes.Write(inputs=[node], file=path, file_type="exr", channels="rgba")
    nuke.execute(write, 1, 1)
    print("[install_check] %s %s/%s wrote %s" % (device, node["denoiser"].value(), node["compute_device"].value(), os.path.exists(path)))
'@ | Set-Content -Path $checkScript -Encoding ASCII

$nukeExe = Get-ChildItem -Path $NukeRoot -Filter 'Nuke*.exe' | Where-Object { $_.Name -match '^Nuke\d+\.\d+\.exe$' } | Select-Object -First 1
$previousHome = $env:HOME
$previousNukePath = $env:NUKE_PATH
$env:HOME = $homeDir
$env:NUKE_PATH = $nukeUserDir
try {
    $output = & $nukeExe.FullName -i -t $checkScript $WorkDir 2>&1 | Out-String
} finally {
    $env:HOME = $previousHome
    $env:NUKE_PATH = $previousNukePath
}
Set-Content -Path (Join-Path $WorkDir 'nuke.log') -Value $output
foreach ($device in 'CPU', 'CUDA', 'OptiX') {
    Report "Nuke loads the node and denoises ($device)" ($output -match "\[install_check\] $device \S+ wrote True")
}

Write-Host ''
if ($failures) { Write-Host "FAILED ($failures)"; exit 1 }
Write-Host 'OK'
