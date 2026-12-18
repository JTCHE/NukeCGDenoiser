# Gives OIDN its own C++ runtime and TBB under other module names. Dot-sourced by install.ps1.
#
# Windows binds an import to a module already loaded under the same name. Nuke loads its own
# msvcp140.dll (14.36 in Nuke 17.0) and tbb12.dll at start, so without this OIDN runs on them:
# OIDN 2.2+ is built with VS 17.10+, whose std::mutex crashes in an older msvcp140
# (mtx_do_lock null read in oidnNewDevice), and its TBB headers are newer than Nuke's TBB.
# Renaming the imports inside the OIDN DLLs and shipping the runtime under those names keeps
# both copies apart.

$PrivateModuleNames = @{
    'msvcp140.dll'       = 'oidn_cpp.dll'
    'vcruntime140.dll'   = 'oidn_vcrt140.dll'
    'vcruntime140_1.dll' = 'oidn_vcrt140_1.dll'
    'tbb12.dll'          = 'oitbb.dll'
}

# Rewrites the names of imported DLLs (normal and delay-load imports) in a 64-bit PE file.
# A new name must not be longer than the old one: it is written over it in place.
# Returns how many imports were renamed.
function Rename-DllImports {
    param([string]$Path, [hashtable]$Names)
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    $header = [BitConverter]::ToInt32($bytes, 0x3C)
    $sectionCount = [BitConverter]::ToUInt16($bytes, $header + 6)
    $optionalHeader = $header + 24
    if ([BitConverter]::ToUInt16($bytes, $optionalHeader) -ne 0x20B) { throw "$Path is not a 64-bit PE file." }
    $sectionTable = $optionalHeader + [BitConverter]::ToUInt16($bytes, $header + 20)
    $dataDirectories = $optionalHeader + 112

    $toOffset = {
        param([uint32]$Rva)
        for ($i = 0; $i -lt $sectionCount; $i++) {
            $section = $sectionTable + 40 * $i
            $virtualSize = [BitConverter]::ToUInt32($bytes, $section + 8)
            $virtualAddress = [BitConverter]::ToUInt32($bytes, $section + 12)
            $rawSize = [BitConverter]::ToUInt32($bytes, $section + 16)
            $rawPointer = [BitConverter]::ToUInt32($bytes, $section + 20)
            if ($Rva -ge $virtualAddress -and $Rva -lt $virtualAddress + [Math]::Max($virtualSize, $rawSize)) {
                return [int]($Rva - $virtualAddress + $rawPointer)
            }
        }
        throw "RVA $Rva is outside every section of $Path."
    }

    $renameAt = {
        param([int]$Offset)
        $end = $Offset
        while ($bytes[$end] -ne 0) { $end++ }
        $oldName = [System.Text.Encoding]::ASCII.GetString($bytes, $Offset, $end - $Offset)
        $newName = $Names[$oldName.ToLowerInvariant()]
        if (-not $newName) { return 0 }
        if ($newName.Length -gt $oldName.Length) { throw "$newName is longer than $oldName." }
        $newBytes = [System.Text.Encoding]::ASCII.GetBytes($newName)
        for ($i = 0; $i -lt $oldName.Length; $i++) {
            $bytes[$Offset + $i] = if ($i -lt $newBytes.Length) { $newBytes[$i] } else { 0 }
        }
        return 1
    }

    $renamed = 0
    # Import descriptors: 20 bytes each, name RVA at +12, a zero descriptor ends the table.
    $importRva = [BitConverter]::ToUInt32($bytes, $dataDirectories + 8)
    if ($importRva) {
        $descriptor = & $toOffset $importRva
        while ([BitConverter]::ToUInt32($bytes, $descriptor + 12) -ne 0) {
            $renamed += & $renameAt (& $toOffset ([BitConverter]::ToUInt32($bytes, $descriptor + 12)))
            $descriptor += 20
        }
    }
    # Delay-load descriptors: 32 bytes each, name RVA at +4.
    $delayRva = [BitConverter]::ToUInt32($bytes, $dataDirectories + 13 * 8)
    if ($delayRva) {
        $descriptor = & $toOffset $delayRva
        while ([BitConverter]::ToUInt32($bytes, $descriptor + 4) -ne 0) {
            $renamed += & $renameAt (& $toOffset ([BitConverter]::ToUInt32($bytes, $descriptor + 4)))
            $descriptor += 32
        }
    }
    if ($renamed) { [System.IO.File]::WriteAllBytes($Path, $bytes) }
    return $renamed
}

# Folder with msvcp140.dll 14.40 or newer: the newest CRT redist of a VS install, else System32.
function Find-CrtRuntimeFolder {
    param([string]$VsPath)
    $redist = Get-ChildItem -Path (Join-Path $VsPath 'VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT\msvcp140.dll') -ErrorAction SilentlyContinue |
        Sort-Object { [version]$_.VersionInfo.FileVersion } | Select-Object -Last 1
    if ($redist) { return $redist.DirectoryName }
    $system = Join-Path $env:SystemRoot 'System32\msvcp140.dll'
    if ((Test-Path $system) -and [version](Get-Item $system).VersionInfo.FileVersion -ge [version]'14.40') {
        return Split-Path -Parent $system
    }
    throw 'No msvcp140.dll 14.40 or newer found (install the VS Build Tools or the VC++ redistributable).'
}

# Builds the OIDN runtime folder: OIDN DLLs with renamed imports, plus the C++ runtime and
# TBB under the private names. Returns the folder.
function New-PrivateOidnRuntime {
    param([string]$OidnBin, [string]$CrtFolder, [string]$Destination)
    New-Item -ItemType Directory -Force -Path $Destination | Out-Null
    foreach ($file in Get-ChildItem -Path $OidnBin -Filter 'OpenImageDenoise*.dll') {
        if ($file.Name -match 'device_(hip|sycl)') { continue }
        Copy-Item -Path $file.FullName -Destination $Destination -Force
    }
    Copy-Item -Path (Join-Path $OidnBin 'tbb12.dll') -Destination (Join-Path $Destination $PrivateModuleNames['tbb12.dll']) -Force
    foreach ($runtime in 'msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll') {
        Copy-Item -Path (Join-Path $CrtFolder $runtime) -Destination (Join-Path $Destination $PrivateModuleNames[$runtime]) -Force
    }
    foreach ($dll in Get-ChildItem -Path $Destination -Filter '*.dll') {
        [void](Rename-DllImports -Path $dll.FullName -Names $PrivateModuleNames)
    }
    return $Destination
}
