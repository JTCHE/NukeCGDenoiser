<#
Installs the plugin the way a new user does and proves it loads and denoises.
Needs Nuke, so it is a local check; the GitHub Action covers what needs no Nuke.

Clones the repository into a fresh folder, runs install.ps1 there with the chosen
PowerShell into a throwaway Nuke user folder (the real ~/.nuke is not touched), then
starts Nuke headless with only that folder and denoises a frame with every
denoiser. Prints PASS or FAIL per step; exits 1 on any failure.

-Web runs the README one-liner (script block from raw.githubusercontent.com) instead
of the clone. Without -FromSource the install must take the prebuilt release; with it,
the source build.

  powershell -File src\test\install_check.ps1 -NukeRoot "C:\Program Files\Nuke17.0v3" -Shell powershell
  powershell -File src\test\install_check.ps1 -NukeRoot "C:\Program Files\Nuke17.0v3" -Web -FromSource
#>
param(
    [Parameter(Mandatory)] [string]$NukeRoot,
    # powershell = Windows PowerShell 5.1, pwsh = PowerShell 7.
    [ValidateSet('powershell', 'pwsh')] [string]$Shell = 'powershell',
    [string]$Branch = 'main',
    [string]$Repository = 'https://github.com/JTCHE/NukeCGDenoiser',
    [switch]$Web,
    [switch]$FromSource,
    # Passed to install.ps1 -OidnVersion (source builds), e.g. 2.1.0 for the previous OIDN.
    [string]$OidnVersion,
    [string]$WorkDir = (Join-Path $env:TEMP "nuke-denoiser-install-check-$(Get-Date -Format yyyyMMdd-HHmmss)")
)

# Not Stop: Windows PowerShell turns a child's stderr line (install, Nuke) into a
# terminating error. Every step reports PASS or FAIL instead.
$ErrorActionPreference = 'Continue'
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

$installLog = Join-Path $WorkDir 'install.log'
$fromSourceFlag = if ($FromSource) { ' -FromSource' } else { '' }
if ($OidnVersion) { $fromSourceFlag += " -OidnVersion $OidnVersion" }
if ($Web) {
    $rawUrl = ($Repository -replace 'github\.com', 'raw.githubusercontent.com') + "/$Branch/install.ps1"
    $command = "& ([scriptblock]::Create((irm $rawUrl))) -Branch '$Branch' -NukePath '$NukeRoot' -Unattended -NukeUserDir '$nukeUserDir'$fromSourceFlag"
    Push-Location $WorkDir
    & $Shell -NoProfile -ExecutionPolicy Bypass -Command $command *> $installLog
    Pop-Location
} else {
    git clone --quiet --depth 1 --branch $Branch $Repository $repositoryDir
    Report 'clone' ($LASTEXITCODE -eq 0) $Branch
    $command = "& '$(Join-Path $repositoryDir 'install.ps1')' -NukePath '$NukeRoot' -Unattended -NukeUserDir '$nukeUserDir'$fromSourceFlag"
    & $Shell -NoProfile -ExecutionPolicy Bypass -Command $command *> $installLog
}
$installExitCode = $LASTEXITCODE
$installed = Test-Path (Join-Path $nukeUserDir 'nuke-denoiser\denoiser.dll')
Report "install with $Shell$(if ($Web) { ' (web one-liner)' })" ($installExitCode -eq 0 -and $installed) "log: $installLog"
$installText = Get-Content $installLog -Raw
if ($FromSource) {
    Report 'built from source with OptiX headers' ($installText -match 'OptiX headers  :' -and $installText -match 'Building\.\.\.')
    if ($OidnVersion) { Report "built against OIDN $OidnVersion" ($installText -match "OIDN\s+:.*oidn-$([regex]::Escape($OidnVersion))") }
} else {
    Report 'took the prebuilt release' ($installText -match 'Prebuilt       :' -and $installText -notmatch 'Building\.\.\.')
}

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
# Prints "[profile] optix node" when OptiX really ran (no silent fallback to OIDN).
$env:DENOISER_PROFILE = '1'
try {
    $output = & $nukeExe.FullName -i -t $checkScript $WorkDir 2>&1 | Out-String
} finally {
    $env:HOME = $previousHome
    $env:NUKE_PATH = $previousNukePath
    $env:DENOISER_PROFILE = $null
}
Set-Content -Path (Join-Path $WorkDir 'nuke.log') -Value $output
foreach ($device in 'CPU', 'CUDA', 'OptiX') {
    Report "Nuke loads the node and denoises ($device)" ($output -match "\[install_check\] $device \S+ wrote True")
}
Report 'OptiX ran, no fallback' ($output -match '\[profile\] optix node')

Write-Host ''
if ($failures) { Write-Host "FAILED ($failures)"; exit 1 }
Write-Host 'OK'
