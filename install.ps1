<#
Nuke Denoiser - Build & Install
Detects installed Nuke SDKs and installs the prebuilt plugin from the latest GitHub
release when it has one for that Nuke version. Otherwise (or with -FromSource) it
bootstraps CMake / VS Build Tools (2022 or newer) / OIDN (2.5.1) if missing and builds
Denoiser.dll from source. Stages the plugin into ~/.nuke/nuke-denoiser/ (or $NUKE_PATH).
Idempotent: safe to run multiple times.
#>
param(
    [string]$NukePath,
    [switch]$Unattended,
    # Branch fetched when run from the web (irm | iex), e.g. to test one before it is merged.
    [string]$Branch = 'main',
    # Download and unpack the build dependencies, then stop. Used by the CI check.
    [switch]$DependenciesOnly,
    # Nuke user folder to install into. Default: the first existing NUKE_PATH folder, else ~/.nuke.
    [string]$NukeUserDir,
    # Build from source even when the latest release has a prebuilt plugin for this Nuke.
    [switch]$FromSource,
    # OIDN release to build against. 2.1.0 is the previous, still supported version.
    [string]$OidnVersion = '2.5.1'
)

$ErrorActionPreference = 'Stop'
$ProgressPreference    = 'SilentlyContinue'

# Windows PowerShell 5.1 started from a shell that PowerShell 7 set up inherits 7's module
# folders first and loads 7's modules, which break on .NET Framework (Expand-Archive: "Cannot
# find an overload for ExtractToDirectory"; Get-FileHash: not recognized). Keep 5.1's own
# folders and reload its Utility module.
if ($PSVersionTable.PSEdition -ne 'Core') {
    $env:PSModulePath = ($env:PSModulePath -split ';' |
        Where-Object { $_ -and $_ -notmatch '\\PowerShell\\' -and $_ -notmatch 'microsoft\.powershell_' }) -join ';'
    Get-Module | Where-Object { $_.Path -match '\\PowerShell\\|microsoft\.powershell_' } | Remove-Module -Force
    Import-Module Microsoft.PowerShell.Utility -Force
}

# Unpacks a zip with tar.exe (part of Windows 10 1803+), else .NET. Not Expand-Archive:
# Windows PowerShell 5.1 started from PowerShell 7 inherits its module path, loads the
# PowerShell 7 Archive module and fails with "Cannot find an overload for ExtractToDirectory".
function Expand-Zip {
    param([string]$ZipPath, [string]$Destination)
    New-Item -ItemType Directory -Force -Path $Destination | Out-Null
    $tar = Join-Path $env:SystemRoot 'System32\tar.exe'
    if (Test-Path $tar) {
        & $tar -xf $ZipPath -C $Destination
        if ($LASTEXITCODE -eq 0) { return }
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $archive = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        foreach ($entry in $archive.Entries) {
            $target = Join-Path $Destination $entry.FullName
            if ($entry.FullName.EndsWith('/')) { New-Item -ItemType Directory -Force -Path $target | Out-Null; continue }
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
            [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $target, $true)
        }
    } finally {
        $archive.Dispose()
    }
}

# Piped from the web (`irm ... | iex`): there is no repo next to it. Check for a repo file,
# not only for a script path: iex inside a script reports the caller's path.
# Fetch the repo into %TEMP% and run its copy. Windows cleans %TEMP%; a re-run soon after reuses the build cache.
if (-not $MyInvocation.MyCommand.Path -or -not (Test-Path (Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) 'CMakeLists.txt'))) {
    $safeBranch = $Branch -replace '[^A-Za-z0-9._-]', '-'
    $sourceRoot = Join-Path $env:TEMP "nuke-denoiser-source-$safeBranch"
    $zipPath    = Join-Path $env:TEMP "NukeCGDenoiser-$safeBranch.zip"
    Invoke-WebRequest "https://github.com/JTCHE/NukeCGDenoiser/archive/refs/heads/$Branch.zip" -OutFile $zipPath
    Expand-Zip -ZipPath $zipPath -Destination $sourceRoot
    # GitHub names the top folder after the repo and the branch; find it instead of guessing.
    $installer = Get-ChildItem -Path $sourceRoot -Directory | ForEach-Object { Join-Path $_.FullName 'install.ps1' } |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $installer) { throw "install.ps1 not found in the $Branch download." }
    & $installer -NukePath $NukePath -Unattended:$Unattended -DependenciesOnly:$DependenciesOnly -NukeUserDir $NukeUserDir -FromSource:$FromSource -OidnVersion $OidnVersion
    return
}

$ScriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$BuildDir  = Join-Path $ScriptDir 'build'
$DepsDir   = Join-Path $BuildDir 'deps'

. (Join-Path $ScriptDir 'src\install\private_runtime.ps1')

$OidnExtracted = Join-Path $DepsDir "oidn-$OidnVersion.x64.windows"
$OidnRoot      = Join-Path $DepsDir "oidn-$OidnVersion"
$OidnUrl       = "https://github.com/RenderKit/oidn/releases/download/v$OidnVersion/oidn-$OidnVersion.x64.windows.zip"

# OptiX device headers: downloaded, never committed (NVIDIA SDK licence). OptiX itself
# ships in the NVIDIA driver. cuda.h comes from NVIDIA's CUDA runtime wheel on PyPI.
$OptixVersion     = '9.1.0'
$OptixRoot        = Join-Path $DepsDir "optix-dev-$OptixVersion"
$OptixUrl         = "https://github.com/NVIDIA/optix-dev/archive/refs/tags/v$OptixVersion.zip"
$CudaHeadersRoot  = Join-Path $DepsDir 'cuda-headers'
$CudaWheelUrl     = 'https://files.pythonhosted.org/packages/59/df/e7c3a360be4f7b93cee39271b792669baeb3846c58a4df6dfcf187a7ffab/nvidia_cuda_runtime_cu12-12.9.79-py3-none-win_amd64.whl'
$CudaWheelSha256  = '8E018AF8FA02363876860388BD10CCB89EB9AB8FB0AA749AAF58430A9F7C4891'

$CMakeVersion = '3.29.3'
$CMakeDir     = Join-Path $DepsDir 'cmake'

$PluginFolder = 'nuke-denoiser'
# Release assets are named nuke-denoiser-nuke<major.minor>-windows.zip and hold the
# staged plugin folder (src/release/package_windows.ps1 makes them).
$ReleaseDownloadUrl = 'https://github.com/JTCHE/NukeCGDenoiser/releases/latest/download'
$BlockStart   = '# --- nuke-denoiser START ---'
$BlockEnd     = '# --- nuke-denoiser END ---'

# --- Arrow-key menu (no TUI framework needed) ---
function Show-Menu {
    param([string]$Title, [string[]]$Options)
    $selected = 0
    while ($true) {
        Clear-Host
        Write-Host "$Title`n"
        for ($i = 0; $i -lt $Options.Count; $i++) {
            if ($i -eq $selected) { Write-Host "> $($Options[$i])" -ForegroundColor Cyan }
            else { Write-Host "  $($Options[$i])" }
        }
        $key = [Console]::ReadKey($true).Key
        switch ($key) {
            'UpArrow'   { $selected = ($selected - 1 + $Options.Count) % $Options.Count }
            'DownArrow' { $selected = ($selected + 1) % $Options.Count }
            'Enter'     { return $selected }
        }
    }
}

# --- Nuke SDK detection ---
function Find-NukeSdks {
    $found = @()
    foreach ($drive in [System.IO.DriveInfo]::GetDrives()) {
        if ($drive.DriveType -ne 'Fixed') { continue }
        $pf = Join-Path $drive.Name 'Program Files'
        if (-not (Test-Path $pf)) { continue }
        foreach ($dir in Get-ChildItem -Path $pf -Directory -Filter 'Nuke*' -ErrorAction SilentlyContinue) {
            if (Test-Path (Join-Path $dir.FullName 'cmake\NukeConfig.cmake')) {
                $found += $dir.FullName
            }
        }
    }
    return $found
}

function Select-NukeSdk {
    param([string]$NukePathParam)

    if ($NukePathParam) {
        if (-not (Test-Path (Join-Path $NukePathParam 'cmake\NukeConfig.cmake'))) {
            throw "No cmake\NukeConfig.cmake found under '$NukePathParam' - not a valid Nuke SDK root."
        }
        return $NukePathParam
    }

    $sdks = @(Find-NukeSdks)
    $options = $sdks + @('Enter path manually...')
    $choice = Show-Menu -Title 'Select a Nuke installation to build against:' -Options $options
    if ($choice -eq $options.Count - 1) {
        $manual = Read-Host 'Enter the full path to the Nuke installation'
        if (-not (Test-Path (Join-Path $manual 'cmake\NukeConfig.cmake'))) {
            throw "No cmake\NukeConfig.cmake found under '$manual' - not a valid Nuke SDK root."
        }
        return $manual
    }
    return $sdks[$choice]
}

# --- CMake detection / bootstrap (portable zip, no admin needed) ---
function Get-CMakeExe {
    $cmd = Get-Command cmake -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }

    $existing = Get-ChildItem -Path $CMakeDir -Recurse -Filter 'cmake.exe' -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($existing) { return $existing.FullName }

    Write-Host "CMake not found on PATH - downloading portable CMake $CMakeVersion..."
    New-Item -ItemType Directory -Force -Path $CMakeDir | Out-Null
    $zipPath = Join-Path $DepsDir "cmake-$CMakeVersion-windows-x86_64.zip"
    $url = "https://github.com/Kitware/CMake/releases/download/v$CMakeVersion/cmake-$CMakeVersion-windows-x86_64.zip"
    Invoke-WebRequest -Uri $url -OutFile $zipPath
    Expand-Zip -ZipPath $zipPath -Destination $CMakeDir

    $exe = Get-ChildItem -Path $CMakeDir -Recurse -Filter 'cmake.exe' | Select-Object -First 1
    if (-not $exe) { throw 'Failed to extract portable CMake.' }
    return $exe.FullName
}

# --- VS C++ build tools detection / bootstrap (VS 2022 or newer) ---
function Get-VsWhereExe {
    foreach ($base in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
        if (-not $base) { continue }
        $p = Join-Path $base 'Microsoft Visual Studio\Installer\vswhere.exe'
        if (Test-Path $p) { return $p }
    }
    return $null
}

# Returns @{ Path; Major } for the newest VS (major 17 = 2022, 18 = 2026, ...) that has
# the x64 C++ compiler, or $null. A VS install without the C++ workload is skipped.
function Get-VsToolchain {
    $vswhere = Get-VsWhereExe
    if ($vswhere) {
        # -products * is needed to see Build Tools installs, not only full VS editions.
        $json = & $vswhere -version '[17.0,)' -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -format json
        # Join first: Windows PowerShell 5.1 parses line-by-line input badly, and emits a
        # JSON array as one object - assigning to a variable lets the pipe enumerate it.
        $items = ($json -join "`n") | ConvertFrom-Json
        $found = $items | Sort-Object { [version]$_.installationVersion } -Descending | Select-Object -First 1
        if ($found) {
            return @{ Path = $found.installationPath; Major = ([version]$found.installationVersion).Major }
        }
    }

    # vswhere's component query depends on COM/WMI plumbing that can be unavailable
    # (e.g. minimal Windows Server Core hosts) even when the compiler installed fine.
    # Fall back to a direct filesystem check for cl.exe.
    $best = $null
    foreach ($base in @(${env:ProgramFiles(x86)}, $env:ProgramFiles)) {
        if (-not $base) { continue }
        foreach ($cl in Get-ChildItem -Path (Join-Path $base 'Microsoft Visual Studio') -Recurse -Filter 'cl.exe' -ErrorAction SilentlyContinue) {
            if ($cl.FullName -notmatch '\\Microsoft Visual Studio\\(\d+)\\[^\\]+\\VC\\Tools\\MSVC\\.*\\bin\\Hostx64\\x64\\cl\.exe$') { continue }
            $major = if ($Matches[1] -eq '2022') { 17 } else { [int]$Matches[1] }   # folder is "2022" or "18", "19", ...
            if ($major -lt 17 -or ($best -and $best.Major -ge $major)) { continue }
            $best = @{ Path = ($cl.FullName -replace '\\VC\\Tools\\MSVC\\.*$', ''); Major = $major }
        }
    }
    return $best
}

# CMake's Visual Studio generator name for a VS major version, if this CMake has it.
# Older CMake (e.g. 3.31) has no generator for VS 2026 - the caller falls back to NMake.
function Get-VsGenerator {
    param([string]$CMakeExe, [int]$Major)
    $names = @{ 17 = 'Visual Studio 17 2022'; 18 = 'Visual Studio 18 2026' }
    $name = $names[$Major]
    if ($name -and ((& $CMakeExe --help) -join "`n").Contains($name)) { return $name }
    return $null
}

# Loads the VS x64 compiler environment (vcvars64.bat) into this PowerShell session.
function Import-VcVars {
    param([string]$VsPath)
    $vcvars = Join-Path $VsPath 'VC\Auxiliary\Build\vcvars64.bat'
    if (-not (Test-Path $vcvars)) { throw "vcvars64.bat not found at $vcvars" }
    # A temp .bat avoids cmd.exe quote rules for paths like "Program Files (x86)".
    $bat = Join-Path $env:TEMP 'nuke-denoiser-vcvars.bat'
    Set-Content -Path $bat -Value "@call `"$vcvars`" >nul`r`n@set" -Encoding ASCII
    $envDump = & cmd.exe /c $bat
    Remove-Item $bat -ErrorAction SilentlyContinue
    foreach ($line in $envDump) {
        if ($line -match '^([^=]+)=(.*)$') { Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2] }
    }
    if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) { throw "cl.exe not on PATH after running $vcvars" }
}

function Install-Vs2022BuildTools {
    param([switch]$Unattended)

    if (-not $Unattended) {
        $choice = Show-Menu -Title 'Visual Studio C++ build tools (2022 or newer) were not found.' `
            -Options @('Download and install Visual Studio Build Tools 2022 (required to build the plugin)', 'Cancel')
        if ($choice -eq 1) { throw 'Build cancelled - VS2022 C++ build tools are required.' }
    }

    $installerPath = Join-Path $env:TEMP 'vs_buildtools.exe'
    Write-Host 'Downloading Visual Studio Build Tools 2022 installer...'
    Invoke-WebRequest -Uri 'https://aka.ms/vs/17/release/vs_buildtools.exe' -OutFile $installerPath

    $installArgs = @('--add', 'Microsoft.VisualStudio.Workload.VCTools', '--includeRecommended')
    if ($Unattended) { $installArgs += @('--quiet', '--wait', '--norestart') }

    Write-Host 'Launching Visual Studio Build Tools installer...'
    Start-Process -FilePath $installerPath -ArgumentList $installArgs -Wait

    $vs = Get-VsToolchain
    if (-not $vs) { throw 'Visual Studio C++ build tools still not detected after install.' }
    return $vs
}

# --- OIDN fetch (pinned to 2.1.0 per CLAUDE.md - do not bump without checking TBB ABI) ---
function Get-OidnRoot {
    if (Test-Path (Join-Path $OidnRoot 'include\OpenImageDenoise\oidn.hpp')) {
        return $OidnRoot
    }

    Write-Host "Downloading OIDN $OidnVersion..."
    New-Item -ItemType Directory -Force -Path $DepsDir | Out-Null
    $zipPath = Join-Path $DepsDir "oidn-$OidnVersion.x64.windows.zip"
    Invoke-WebRequest -Uri $OidnUrl -OutFile $zipPath
    Expand-Zip -ZipPath $zipPath -Destination $DepsDir

    if (Test-Path $OidnRoot) { Remove-Item -Recurse -Force $OidnRoot }
    Rename-Item -Path $OidnExtracted -NewName (Split-Path -Leaf $OidnRoot)

    if (-not (Test-Path (Join-Path $OidnRoot 'include\OpenImageDenoise\oidn.hpp'))) {
        throw "OIDN extraction failed - expected headers not found in $OidnRoot"
    }
    return $OidnRoot
}

# --- OptiX device headers (optional: without them the build has no OptiX device) ---
# Returns @{ Optix; Cuda } include roots, or $null when a download fails.
function Get-OptixHeaders {
    try {
        if (-not (Test-Path (Join-Path $OptixRoot 'include\optix.h'))) {
            Write-Host "Downloading OptiX $OptixVersion headers..."
            New-Item -ItemType Directory -Force -Path $DepsDir | Out-Null
            $zipPath = Join-Path $DepsDir "optix-dev-$OptixVersion.zip"
            Invoke-WebRequest -Uri $OptixUrl -OutFile $zipPath
            Expand-Zip -ZipPath $zipPath -Destination $DepsDir
            if (-not (Test-Path (Join-Path $OptixRoot 'include\optix.h'))) { throw "optix.h not found in $OptixRoot" }
        }
        if (-not (Test-Path (Join-Path $CudaHeadersRoot 'include\cuda.h'))) {
            Write-Host 'Downloading CUDA driver headers...'
            New-Item -ItemType Directory -Force -Path $DepsDir | Out-Null
            $wheelPath = Join-Path $DepsDir 'nvidia_cuda_runtime_cu12.whl'
            Invoke-WebRequest -Uri $CudaWheelUrl -OutFile $wheelPath
            $hash = (Get-FileHash -Path $wheelPath -Algorithm SHA256).Hash
            if ($hash -ne $CudaWheelSha256) { throw "CUDA header wheel hash mismatch: $hash" }
            # A wheel is a zip: its headers sit in nvidia\cuda_runtime\include.
            $wheelDir = Join-Path $DepsDir 'cuda-runtime-wheel'
            Expand-Zip -ZipPath $wheelPath -Destination $wheelDir
            New-Item -ItemType Directory -Force -Path $CudaHeadersRoot | Out-Null
            Copy-Item -Path (Join-Path $wheelDir 'nvidia\cuda_runtime\include') -Destination $CudaHeadersRoot -Recurse -Force
            if (-not (Test-Path (Join-Path $CudaHeadersRoot 'include\cuda.h'))) { throw "cuda.h not found in $CudaHeadersRoot" }
        }
        return @{ Optix = $OptixRoot; Cuda = $CudaHeadersRoot }
    } catch {
        Write-Warning "OptiX headers unavailable ($($_.Exception.Message)). Building without the OptiX denoiser."
        return $null
    }
}

# Copies a file over one Nuke may hold open. Windows cannot overwrite a loaded DLL but
# can rename it: the open Nuke keeps the renamed copy, the next start loads the new one.
function Copy-Replacing {
    param([string]$Source, [string]$Destination)
    # Same bytes already there: nothing to replace, nothing to rename.
    if ((Test-Path $Destination) -and
        (Get-FileHash -Path $Source).Hash -eq (Get-FileHash -Path $Destination).Hash) { return }
    try {
        Copy-Item -Path $Source -Destination $Destination -Force
    } catch [System.IO.IOException], [System.UnauthorizedAccessException] {
        $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        Rename-Item -Path $Destination -NewName "$(Split-Path -Leaf $Destination).in-use-$stamp"
        Copy-Item -Path $Source -Destination $Destination -Force
        Write-Host "  $(Split-Path -Leaf $Destination) was in use (Nuke open): the old copy stays until Nuke restarts."
    }
}

# Downloads and unpacks the prebuilt plugin for a Nuke version from the latest release.
# Returns the unpacked plugin folder, or $null when there is none (other Nuke version, offline).
function Get-PrebuiltPlugin {
    param([string]$NukeVersion)
    $asset    = "nuke-denoiser-nuke$NukeVersion-windows.zip"
    $unpacked = Join-Path $env:TEMP "nuke-denoiser-prebuilt-$(Get-Date -Format yyyyMMdd-HHmmss)"
    $zipPath  = "$unpacked.zip"
    try {
        Invoke-WebRequest "$ReleaseDownloadUrl/$asset" -OutFile $zipPath
    } catch {
        Write-Host "No prebuilt plugin for Nuke $NukeVersion ($($_.Exception.Message)): building from source."
        return $null
    }
    Expand-Zip -ZipPath $zipPath -Destination $unpacked
    $folder = Join-Path $unpacked $PluginFolder
    if (-not (Test-Path (Join-Path $folder 'denoiser.dll'))) {
        Write-Host "The release asset $asset has no $PluginFolder\denoiser.dll: building from source."
        return $null
    }
    return $folder
}

# Copies every file of a folder tree, keeping its layout, through Copy-Replacing.
function Copy-FolderReplacing {
    param([string]$Source, [string]$Destination)
    $Source = (Get-Item -Path $Source).FullName
    foreach ($file in Get-ChildItem -Path $Source -Recurse -File) {
        $target = Join-Path $Destination $file.FullName.Substring($Source.Length).TrimStart('\')
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
        Copy-Replacing -Source $file.FullName -Destination $target
    }
}

# --- Nuke user dir + init.py patching (ported from the old install.py) ---
function Find-NukeUserDir {
    if ($NukeUserDir) { return $NukeUserDir }
    $nukePathEnv = $env:NUKE_PATH
    if ($nukePathEnv) {
        foreach ($p in $nukePathEnv -split ';') {
            if ($p -and (Test-Path $p -PathType Container)) { return $p }
        }
    }
    return (Join-Path $env:USERPROFILE '.nuke')
}

function Update-InitPy {
    param([string]$InitPyPath)

    if (Test-Path $InitPyPath) {
        $lines = @(Get-Content -Path $InitPyPath -Encoding UTF8)
    } else {
        $lines = @('import nuke')
    }

    # Already patched and no legacy lines: leave the user's file as it is.
    $expectedBlock = @($BlockStart, "nuke.pluginAddPath('./nuke-denoiser')", $BlockEnd) -join "`n"
    $text = $lines -join "`n"
    if ($text.Contains($expectedBlock) -and $text -notmatch 'oidn-2\.1\.0') {
        Write-Host "  Already patched: $InitPyPath"
        return
    }

    # Remove legacy OIDN pre-loading block and old pluginAddPath/nuke.load lines
    $afterLegacy = New-Object System.Collections.Generic.List[string]
    $skipOidnBlock = $false
    foreach ($line in $lines) {
        $stripped = $line.Trim()
        if ($line -match 'oidn-2\.1\.0' -or ($skipOidnBlock -and (
                $stripped.StartsWith('import ctypes') -or $stripped.StartsWith('_oidn_bin') -or
                $stripped.StartsWith('_k32') -or $stripped.StartsWith('for _dll') -or
                $stripped.StartsWith('del _ctypes')))) {
            $skipOidnBlock = $true
            continue
        }
        if ($skipOidnBlock -and -not $stripped) { $skipOidnBlock = $false; continue }
        if ($line -match "pluginAddPath\('\./nuke-denoiser'\)") { continue }
        if ($line -match "nuke\.load\('denoiser'\)" -and $line -notmatch 'menu\.py') { continue }
        $afterLegacy.Add($line)
    }

    # Remove the existing guarded block, if present, so re-running is idempotent
    $final = New-Object System.Collections.Generic.List[string]
    $inside = $false
    foreach ($line in $afterLegacy) {
        if ($line.Trim() -eq $BlockStart) { $inside = $true; continue }
        if ($line.Trim() -eq $BlockEnd) { $inside = $false; continue }
        if (-not $inside) { $final.Add($line) }
    }

    # Drop trailing blank lines, so each re-run does not add one more.
    while ($final.Count -gt 0 -and -not $final[$final.Count - 1].Trim()) { $final.RemoveAt($final.Count - 1) }

    $final.Add('')
    $final.Add($BlockStart)
    $final.Add("nuke.pluginAddPath('./nuke-denoiser')")
    $final.Add($BlockEnd)

    # UTF-8 without a byte order mark in both PowerShells (5.1's -Encoding UTF8 adds one).
    [System.IO.File]::WriteAllLines($InitPyPath, $final, (New-Object System.Text.UTF8Encoding $false))
    Write-Host "  Patched: $InitPyPath"
}

# --- Main ---
Write-Host '=== Nuke Denoiser: Build & Install ==='

if ($DependenciesOnly) {
    Write-Host "CMake          : $(Get-CMakeExe)"
    Write-Host "OIDN           : $(Get-OidnRoot)"
    $headers = Get-OptixHeaders
    if (-not $headers) { throw 'OptiX headers could not be fetched.' }
    Write-Host "OptiX headers  : $($headers.Optix)"
    Write-Host "CUDA headers   : $($headers.Cuda)"
    return
}

$nukeSdk = Select-NukeSdk -NukePathParam $NukePath
Write-Host "Nuke SDK       : $nukeSdk"

$nukeVersion = if ((Split-Path -Leaf $nukeSdk) -match 'Nuke(\d+\.\d+)') { $Matches[1] } else { '' }
if (-not $FromSource -and $nukeVersion) {
    $prebuilt = Get-PrebuiltPlugin -NukeVersion $nukeVersion
    if ($prebuilt) {
        $nukeUserDir = Find-NukeUserDir
        $dst = Join-Path $nukeUserDir $PluginFolder
        Write-Host "Prebuilt       : latest release, Nuke $nukeVersion"
        Write-Host "Installing prebuilt plugin into $dst..."
        Copy-FolderReplacing -Source $prebuilt -Destination $dst
        Write-Host 'Patching init.py...'
        Update-InitPy -InitPyPath (Join-Path $nukeUserDir 'init.py')
        Write-Host ''
        Write-Host 'Installation complete. Restart Nuke to apply changes.'
        return
    }
}

$cmakeExe = Get-CMakeExe
Write-Host "CMake          : $cmakeExe"

$vs = Get-VsToolchain
if (-not $vs) {
    $vs = Install-Vs2022BuildTools -Unattended:$Unattended
}
Write-Host "VS Build Tools : $($vs.Path) (v$($vs.Major))"

$oidnRoot = Get-OidnRoot
Write-Host "OIDN           : $oidnRoot"

$optixArguments = @()
$headers = Get-OptixHeaders
if ($headers) {
    $optixArguments = @("-DOPTIX_ROOT=$($headers.Optix)", "-DCUDA_HEADERS_ROOT=$($headers.Cuda)")
    Write-Host "OptiX headers  : $($headers.Optix)"
}

$generator = Get-VsGenerator -CMakeExe $cmakeExe -Major $vs.Major
if ($generator) {
    Write-Host "Generator      : $generator"
    Write-Host 'Configuring...'
    & $cmakeExe -B $BuildDir -G $generator -DCMAKE_GENERATOR_INSTANCE="$($vs.Path)" -DOIDN_ROOT="$oidnRoot" @optixArguments -UNuke_DIR -DCMAKE_PREFIX_PATH="$nukeSdk" $ScriptDir
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }

    Write-Host 'Building...'
    & $cmakeExe --build $BuildDir --config Release
    if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }
    $builtDll = Join-Path $BuildDir 'lib\Release\Denoiser.dll'
} else {
    # This CMake has no generator for this VS version: build with NMake in the VS env.
    # Separate build dir, because CMake refuses to switch generators in one dir.
    $nmakeDir = Join-Path $BuildDir 'nmake'
    Write-Host 'Generator      : NMake Makefiles (no Visual Studio generator for this VS in this CMake)'
    Import-VcVars -VsPath $vs.Path
    Write-Host 'Configuring...'
    & $cmakeExe -B $nmakeDir -G 'NMake Makefiles' -DCMAKE_BUILD_TYPE=Release -DOIDN_ROOT="$oidnRoot" @optixArguments -UNuke_DIR -DCMAKE_PREFIX_PATH="$nukeSdk" $ScriptDir
    if ($LASTEXITCODE -ne 0) { throw 'CMake configure failed.' }

    Write-Host 'Building...'
    & $cmakeExe --build $nmakeDir
    if ($LASTEXITCODE -ne 0) { throw 'Build failed.' }
    $builtDll = Join-Path $nmakeDir 'lib\Denoiser.dll'
}

if (-not (Test-Path $builtDll)) { throw "Build succeeded but Denoiser.dll not found at $builtDll" }

$nukeUserDir = Find-NukeUserDir
$dst = Join-Path $nukeUserDir $PluginFolder
$dstOidnBin = Join-Path $dst 'oidn\bin'
New-Item -ItemType Directory -Force -Path $dstOidnBin | Out-Null

Write-Host "Staging plugin into $dst..."
Copy-Replacing -Source $builtDll -Destination (Join-Path $dst 'denoiser.dll')
Copy-Item -Path (Join-Path $ScriptDir 'init.py') -Destination $dst -Force

$nukeSdkMajor = if ((Split-Path -Leaf $nukeSdk) -match 'Nuke(\d+)\.') { $Matches[1] } else { '' }
Set-Content -Path (Join-Path $dst 'built_for_nuke_version.txt') -Value $nukeSdkMajor -NoNewline
Copy-Item -Path (Join-Path $ScriptDir 'menu.py') -Destination $dst -Force

# OIDN with its own C++ runtime and TBB under private module names (see private_runtime.ps1).
$privateRuntime = New-PrivateOidnRuntime -OidnBin (Join-Path $oidnRoot 'bin') `
    -CrtFolder (Find-CrtRuntimeFolder -VsPath $vs.Path) -Destination (Join-Path $BuildDir "oidn-runtime-$OidnVersion")
foreach ($dll in Get-ChildItem -Path $privateRuntime -Filter '*.dll') {
    Copy-Replacing -Source $dll.FullName -Destination (Join-Path $dstOidnBin $dll.Name)
}
# Left by installs before the private runtime: unused now, and preloading them would bring
# a second TBB into Nuke. Renamed aside, not deleted, like files in use.
foreach ($stale in 'tbb12.dll', 'tbbbind.dll', 'tbbbind_2_0.dll', 'tbbbind_2_5.dll') {
    $stalePath = Join-Path $dstOidnBin $stale
    if (Test-Path $stalePath) { Rename-Item -Path $stalePath -NewName "$stale.unused-$(Get-Date -Format yyyyMMdd-HHmmss)" }
}
# OIDN and oneTBB are Apache 2.0: their licence texts travel with the DLLs.
foreach ($licence in Get-ChildItem -Path (Join-Path $oidnRoot 'doc') -Include 'LICENSE.txt', 'third-party-programs*.txt' -Recurse -ErrorAction SilentlyContinue) {
    Copy-Replacing -Source $licence.FullName -Destination (Join-Path $dst "oidn\$($licence.Name)")
}

Write-Host 'Patching init.py...'
Update-InitPy -InitPyPath (Join-Path $nukeUserDir 'init.py')

Write-Host ''
Write-Host 'Installation complete. Restart Nuke to apply changes.'
