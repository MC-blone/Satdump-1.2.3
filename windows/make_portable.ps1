param(
    [string]$source_path,
    [string]$triplet = "x64-windows"
)

# Builds a self-contained (portable) SatDump folder:
#   - satdump.exe / satdump-ui.exe
#   - every runtime DLL they (and the plugins) actually need, resolved
#     recursively from the PE import tables
#   - plugins/
#   - resources/
#   - pipelines/
#   - satdump_cfg.json  (its presence switches SatDump to portable mode)
#
# The DLL import tables are read directly, so dumpbin / a Visual Studio
# developer prompt is NOT required.
#
# Usage (from the build directory):
#   ..\windows\make_portable.ps1 -source_path .. -triplet x64-windows

$ErrorActionPreference = "Stop"

# ============================================================
# PE IMPORT TABLE PARSING
# ============================================================

function Convert-PERvaToFileOffset {
    param(
        [uint32]$Rva,
        $Sections,
        [uint32]$SizeOfHeaders
    )

    if ($Rva -lt $SizeOfHeaders) {
        return [int64]$Rva
    }

    foreach ($section in $Sections) {
        $span = [uint32]$section.VirtualSize
        if ($section.RawSize -gt $span) {
            $span = [uint32]$section.RawSize
        }

        $start = [uint64]$section.VirtualAddress
        $end = $start + [uint64]$span
        if ([uint64]$Rva -ge $start -and [uint64]$Rva -lt $end) {
            return [int64]([uint64]$section.RawPointer + ([uint64]$Rva - $start))
        }
    }

    return [int64]-1
}

function Read-PEAsciiString {
    param(
        [System.IO.BinaryReader]$Reader,
        [int64]$Offset,
        [int64]$FileLength
    )

    if ($Offset -lt 0 -or $Offset -ge $FileLength) {
        return ""
    }

    $Reader.BaseStream.Position = $Offset
    $builder = New-Object System.Text.StringBuilder
    while ($Reader.BaseStream.Position -lt $FileLength -and $builder.Length -lt 512) {
        $value = $Reader.ReadByte()
        if ($value -eq 0) {
            break
        }
        [void]$builder.Append([char]$value)
    }

    return $builder.ToString()
}

function Read-PEImportTableNames {
    param(
        [System.IO.BinaryReader]$Reader,
        [int64]$FileLength,
        [uint32]$TableRva,
        [int]$EntrySize,
        [bool]$IsDelayImport,
        $Sections,
        [uint32]$SizeOfHeaders,
        [uint64]$ImageBase
    )

    $names = New-Object System.Collections.Generic.List[string]
    if ($TableRva -eq 0) {
        return $names
    }

    $cursor = Convert-PERvaToFileOffset -Rva $TableRva -Sections $Sections -SizeOfHeaders $SizeOfHeaders
    if ($cursor -lt 0) {
        return $names
    }

    $field_count = [int]($EntrySize / 4)

    for ($i = 0; $i -lt 4096; $i++) {
        $entry_offset = $cursor + ([int64]$i * $EntrySize)
        if (($entry_offset + $EntrySize) -gt $FileLength) {
            break
        }

        $Reader.BaseStream.Position = $entry_offset
        $fields = New-Object -TypeName 'uint32[]' -ArgumentList $field_count
        for ($f = 0; $f -lt $field_count; $f++) {
            $fields[$f] = $Reader.ReadUInt32()
        }

        $all_zero = $true
        foreach ($field in $fields) {
            if ($field -ne 0) {
                $all_zero = $false
                break
            }
        }
        if ($all_zero) {
            break
        }

        if ($IsDelayImport) {
            # Old-style delay import descriptors store VAs instead of RVAs.
            $name_value = [uint64]$fields[1]
            if (($fields[0] -band 1) -eq 0 -and $name_value -ge $ImageBase) {
                $name_value = $name_value - $ImageBase
            }
        }
        else {
            $name_value = [uint64]$fields[3]
        }

        if ($name_value -eq 0 -or $name_value -gt [uint32]::MaxValue) {
            continue
        }

        $name_offset = Convert-PERvaToFileOffset -Rva ([uint32]$name_value) -Sections $Sections -SizeOfHeaders $SizeOfHeaders
        if ($name_offset -lt 0) {
            continue
        }

        $name = Read-PEAsciiString -Reader $Reader -Offset $name_offset -FileLength $FileLength
        if (![string]::IsNullOrWhiteSpace($name)) {
            [void]$names.Add($name)
        }
    }

    return $names
}

function Get-PEImportedDlls {
    param([string]$Path)

    $dll_names = New-Object System.Collections.Generic.List[string]
    $stream = $null
    $reader = $null

    try {
        $stream = [System.IO.File]::Open(
            $Path,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::Read,
            [System.IO.FileShare]::ReadWrite)
        $reader = New-Object System.IO.BinaryReader($stream)
        $file_length = $stream.Length

        if ($file_length -lt 0x40) {
            return $dll_names
        }

        $stream.Position = 0
        if ($reader.ReadUInt16() -ne 0x5A4D) {
            return $dll_names
        }

        $stream.Position = 0x3C
        $pe_offset = [int64]$reader.ReadUInt32()
        if ($pe_offset -lt 0 -or ($pe_offset + 24) -gt $file_length) {
            return $dll_names
        }

        $stream.Position = $pe_offset
        if ($reader.ReadUInt32() -ne 0x00004550) {
            return $dll_names
        }

        [void]$reader.ReadUInt16()      # Machine
        $section_count = $reader.ReadUInt16()
        [void]$reader.ReadUInt32()      # TimeDateStamp
        [void]$reader.ReadUInt32()      # PointerToSymbolTable
        [void]$reader.ReadUInt32()      # NumberOfSymbols
        $optional_size = $reader.ReadUInt16()
        [void]$reader.ReadUInt16()      # Characteristics

        $optional_offset = $pe_offset + 24
        if (($optional_offset + $optional_size) -gt $file_length) {
            return $dll_names
        }

        $stream.Position = $optional_offset
        $magic = $reader.ReadUInt16()

        if ($magic -eq 0x20B) {
            if ($optional_size -lt 112) { return $dll_names }
            $stream.Position = $optional_offset + 24
            $image_base = [uint64]$reader.ReadUInt64()
            $stream.Position = $optional_offset + 60
            $size_of_headers = $reader.ReadUInt32()
            $stream.Position = $optional_offset + 108
            $number_of_directories = $reader.ReadUInt32()
            $directory_offset = $optional_offset + 112
        }
        elseif ($magic -eq 0x10B) {
            if ($optional_size -lt 96) { return $dll_names }
            $stream.Position = $optional_offset + 28
            $image_base = [uint64]$reader.ReadUInt32()
            $stream.Position = $optional_offset + 60
            $size_of_headers = $reader.ReadUInt32()
            $stream.Position = $optional_offset + 92
            $number_of_directories = $reader.ReadUInt32()
            $directory_offset = $optional_offset + 96
        }
        else {
            return $dll_names
        }

        $section_table = $optional_offset + $optional_size
        $sections = New-Object System.Collections.Generic.List[object]
        for ($i = 0; $i -lt $section_count; $i++) {
            $section_offset = $section_table + ($i * 40)
            if (($section_offset + 40) -gt $file_length) {
                break
            }

            $stream.Position = $section_offset
            [void]$reader.ReadBytes(8)  # Name
            $virtual_size = $reader.ReadUInt32()
            $virtual_address = $reader.ReadUInt32()
            $raw_size = $reader.ReadUInt32()
            $raw_pointer = $reader.ReadUInt32()

            $sections.Add([pscustomobject]@{
                VirtualAddress = $virtual_address
                VirtualSize    = $virtual_size
                RawSize        = $raw_size
                RawPointer     = $raw_pointer
            })
        }

        $import_rva = [uint32]0
        $delay_rva = [uint32]0

        if ($number_of_directories -gt 1 -and (($directory_offset + 16) -le $file_length)) {
            $stream.Position = $directory_offset + 8
            $import_rva = $reader.ReadUInt32()
        }
        if ($number_of_directories -gt 13 -and (($directory_offset + 112) -le $file_length)) {
            $stream.Position = $directory_offset + (13 * 8)
            $delay_rva = $reader.ReadUInt32()
        }

        $found = Read-PEImportTableNames -Reader $reader -FileLength $file_length `
            -TableRva $import_rva -EntrySize 20 -IsDelayImport $false `
            -Sections $sections -SizeOfHeaders $size_of_headers -ImageBase $image_base
        foreach ($name in $found) {
            [void]$dll_names.Add($name)
        }

        $found = Read-PEImportTableNames -Reader $reader -FileLength $file_length `
            -TableRva $delay_rva -EntrySize 32 -IsDelayImport $true `
            -Sections $sections -SizeOfHeaders $size_of_headers -ImageBase $image_base
        foreach ($name in $found) {
            [void]$dll_names.Add($name)
        }
    }
    catch {
        # Not a readable PE file (or an unsupported one); treat as no imports.
    }
    finally {
        if ($reader -ne $null) {
            $reader.Dispose()
        }
        elseif ($stream -ne $null) {
            $stream.Dispose()
        }
    }

    $unique = New-Object System.Collections.Generic.List[string]
    $seen = @{}
    foreach ($name in $dll_names) {
        $key = $name.ToLowerInvariant()
        if (!$seen.ContainsKey($key)) {
            $seen[$key] = $true
            $unique.Add($name)
        }
    }

    return $unique
}

# Windows system DLLs that never need to be shipped. Any other DLL found in
# System32/SysWOW64 on the build machine is also treated as OS-provided.
$system_dlls = @{}
@(
    "advapi32.dll", "authz.dll", "bcrypt.dll", "bcryptprimitives.dll",
    "cfgmgr32.dll", "comctl32.dll", "comdlg32.dll", "concrt140.dll",
    "crypt32.dll", "d2d1.dll", "d3d11.dll", "d3d12.dll", "d3dcompiler_47.dll",
    "dbghelp.dll", "dnsapi.dll", "dwmapi.dll", "dwrite.dll", "dxgi.dll",
    "gdi32.dll", "glu32.dll", "hid.dll", "imm32.dll", "iphlpapi.dll",
    "kernel32.dll", "mf.dll", "mfplat.dll", "mpr.dll", "msimg32.dll",
    "mswsock.dll", "msvcrt.dll", "netapi32.dll", "normaliz.dll", "ntdll.dll",
    "ole32.dll", "oleacc.dll", "oleaut32.dll", "opengl32.dll", "pdh.dll",
    "powrprof.dll", "propsys.dll", "psapi.dll", "rpcrt4.dll", "secur32.dll",
    "setupapi.dll", "shell32.dll", "shlwapi.dll", "sspicli.dll", "ucrtbase.dll",
    "urlmon.dll", "user32.dll", "userenv.dll", "uxtheme.dll", "version.dll",
    "vulkan-1.dll", "wevtapi.dll", "winhttp.dll", "wininet.dll", "winmm.dll",
    "wintrust.dll", "wldap32.dll", "ws2_32.dll", "wtsapi32.dll"
) | ForEach-Object { $system_dlls[$_] = $true }

function Test-SystemDll {
    param(
        [string]$Name,
        $SystemDlls
    )

    if ($Name -like "api-ms-win-*" -or $Name -like "ext-ms-*") {
        return $true
    }
    if ($SystemDlls.ContainsKey($Name)) {
        return $true
    }
    if (![string]::IsNullOrWhiteSpace($env:WINDIR)) {
        foreach ($sub in @("System32", "SysWOW64")) {
            if (Test-Path -LiteralPath (Join-Path (Join-Path $env:WINDIR $sub) $Name)) {
                return $true
            }
        }
    }

    return $false
}

# ============================================================
# PATHS
# ============================================================

if ([string]::IsNullOrWhiteSpace($source_path)) {
    $source_path = Join-Path $PSScriptRoot ".."
}
$source_path = (Resolve-Path $source_path).Path
$build_path = (Get-Location).Path

$binary_path = Join-Path $build_path "Release"
if (!(Test-Path -LiteralPath (Join-Path $binary_path "satdump.exe"))) {
    $binary_path = $build_path
}

$pipelines_src = Join-Path $source_path "pipelines"
$resources_src = Join-Path $source_path "resources"
$cfg_src = Join-Path $source_path "satdump_cfg.json"
$vcpkg_bin = Join-Path $source_path "vcpkg\installed\$triplet\bin"

# ---- Detect plugins dir (must actually contain DLLs) ----
$config = "Release"
$plugin_candidates = @(
    (Join-Path $binary_path "plugins"),
    (Join-Path $binary_path "plugins\$config"),
    (Join-Path $build_path "plugins\$config"),
    (Join-Path $build_path "$config\plugins"),
    (Join-Path $build_path "plugins")
) | Select-Object -Unique

$plugin_path = $null
foreach ($candidate in $plugin_candidates) {
    if (!(Test-Path -LiteralPath $candidate)) {
        continue
    }
    if (@(Get-ChildItem -LiteralPath $candidate -File -Filter "*.dll").Count -gt 0) {
        $plugin_path = $candidate
        break
    }
}
if (-not $plugin_path) {
    throw "Cannot find a plugins directory containing DLLs. Tried: $($plugin_candidates -join '; ')"
}
Write-Output "Using plugins directory: $plugin_path"

# ---- Validate inputs ----
if (!(Test-Path -LiteralPath (Join-Path $binary_path "satdump.exe"))) {
    throw "Cannot find satdump.exe (looked in $binary_path)"
}
if (!(Test-Path -LiteralPath (Join-Path $binary_path "satdump-ui.exe"))) {
    throw "Cannot find satdump-ui.exe (looked in $binary_path)"
}
if (!(Test-Path -LiteralPath $vcpkg_bin)) {
    throw "Cannot find vcpkg DLL directory: $vcpkg_bin"
}
if (!(Test-Path -LiteralPath $pipelines_src)) {
    throw "Cannot find pipelines directory: $pipelines_src"
}
if (!(Test-Path -LiteralPath $resources_src)) {
    throw "Cannot find resources directory: $resources_src"
}
if (!(Test-Path -LiteralPath $cfg_src)) {
    throw "Cannot find satdump_cfg.json: $cfg_src"
}

# ============================================================
# CREATE PACKAGE
# ============================================================

$portable_path = Join-Path $build_path "portable"
if (Test-Path -LiteralPath $portable_path) {
    Remove-Item -LiteralPath $portable_path -Recurse -Force
}
New-Item -ItemType Directory $portable_path | Out-Null

Write-Output "Copying executables..."
Copy-Item -LiteralPath (Join-Path $binary_path "satdump.exe") -Destination $portable_path
Copy-Item -LiteralPath (Join-Path $binary_path "satdump-ui.exe") -Destination $portable_path

$plugins_out = Join-Path $portable_path "plugins"
New-Item -ItemType Directory $plugins_out | Out-Null
$plugin_dlls = @(Get-ChildItem -LiteralPath $plugin_path -File -Filter "*.dll")
foreach ($plugin_dll in $plugin_dlls) {
    Copy-Item -LiteralPath $plugin_dll.FullName -Destination $plugins_out
}
Write-Output ("Copied {0} plugin DLL(s)" -f $plugin_dlls.Count)

Write-Output "Copying resources, pipelines and config..."
Copy-Item -LiteralPath $resources_src -Destination $portable_path -Recurse
Copy-Item -LiteralPath $pipelines_src -Destination $portable_path -Recurse
Copy-Item -LiteralPath $cfg_src -Destination $portable_path

# ============================================================
# DLL DEPENDENCY RESOLUTION
# ============================================================

# Search order matters: SatDump's own build output first, then plugins,
# then the vcpkg runtime directory.
$dll_sources = @{}
foreach ($dir in @($binary_path, $plugin_path)) {
    if (!(Test-Path -LiteralPath $dir)) {
        continue
    }
    foreach ($file in Get-ChildItem -LiteralPath $dir -File -Filter "*.dll") {
        $key = $file.Name.ToLowerInvariant()
        if (!$dll_sources.ContainsKey($key)) {
            $dll_sources[$key] = $file.FullName
        }
    }
}
foreach ($file in Get-ChildItem -LiteralPath $vcpkg_bin -File -Filter "*.dll" -Recurse) {
    $key = $file.Name.ToLowerInvariant()
    if (!$dll_sources.ContainsKey($key)) {
        $dll_sources[$key] = $file.FullName
    }
}

$probe = @(Get-PEImportedDlls -Path (Join-Path $portable_path "satdump.exe"))
$use_full_copy = ($probe.Count -eq 0)

if ($use_full_copy) {
    Write-Warning "Could not read the PE import table of satdump.exe. Falling back to copying every DLL (larger package)."
    foreach ($dir in @($binary_path, $vcpkg_bin)) {
        if (!(Test-Path -LiteralPath $dir)) {
            continue
        }
        foreach ($file in Get-ChildItem -LiteralPath $dir -File -Filter "*.dll") {
            Copy-Item -LiteralPath $file.FullName -Destination $portable_path
        }
    }
}
else {
    Write-Output "Resolving DLL dependencies (recursive, from PE import tables)..."

    $script:resolution_queue = New-Object System.Collections.Generic.Queue[string]
    $script:resolution_queued = @{}
    $script:resolved_dlls = @{}
    $script:processed_files = @{}
    $script:missing_deps = @{}
    $script:missing_order = New-Object System.Collections.Generic.List[string]

    function Add-ToResolutionQueue {
        param([string]$Path)

        $key = $Path.ToLowerInvariant()
        if ($script:resolution_queued.ContainsKey($key)) {
            return
        }
        $script:resolution_queued[$key] = $true
        $script:resolution_queue.Enqueue($Path)
    }

    Add-ToResolutionQueue (Join-Path $portable_path "satdump.exe")
    Add-ToResolutionQueue (Join-Path $portable_path "satdump-ui.exe")
    foreach ($plugin_dll in $plugin_dlls) {
        Add-ToResolutionQueue (Join-Path $plugins_out $plugin_dll.Name)
    }

    while ($script:resolution_queue.Count -gt 0) {
        $current = $script:resolution_queue.Dequeue()
        $current_key = $current.ToLowerInvariant()
        if ($script:processed_files.ContainsKey($current_key)) {
            continue
        }
        $script:processed_files[$current_key] = $true

        $current_name = Split-Path -Path $current -Leaf
        $dependencies = @(Get-PEImportedDlls -Path $current)

        foreach ($dependency in $dependencies) {
            if ([string]::IsNullOrWhiteSpace($dependency)) {
                continue
            }

            $dependency_key = $dependency.ToLowerInvariant()
            if (Test-SystemDll -Name $dependency_key -SystemDlls $system_dlls) {
                continue
            }

            if ($script:resolved_dlls.ContainsKey($dependency_key)) {
                Add-ToResolutionQueue $script:resolved_dlls[$dependency_key]
                continue
            }

            if ($dll_sources.ContainsKey($dependency_key)) {
                $source_dll = $dll_sources[$dependency_key]
                $destination = Join-Path $portable_path (Split-Path -Path $source_dll -Leaf)
                Copy-Item -LiteralPath $source_dll -Destination $destination
                $script:resolved_dlls[$dependency_key] = $destination
                Add-ToResolutionQueue $destination
            }
            else {
                if (!$script:missing_deps.ContainsKey($dependency_key)) {
                    $script:missing_deps[$dependency_key] = New-Object System.Collections.Generic.List[string]
                    $script:missing_order.Add($dependency_key)
                }
                if (!$script:missing_deps[$dependency_key].Contains($current_name)) {
                    $script:missing_deps[$dependency_key].Add($current_name)
                }
            }
        }
    }

    Write-Output ("Resolved {0} runtime DLL(s)" -f $script:resolved_dlls.Count)
}

# ============================================================
# POST-BUILD INSPECTION
# ============================================================

Write-Output ""
Write-Output "============================================================"
Write-Output "PORTABLE PACKAGE INSPECTION"
Write-Output "============================================================"

$portable_root = (Resolve-Path $portable_path).Path

$root_binaries = @(
    Get-ChildItem -LiteralPath $portable_root -File | Where-Object {
        $_.Extension -eq ".dll" -or $_.Extension -eq ".exe"
    } | Sort-Object Name
)
$packaged_plugins = @(Get-ChildItem -LiteralPath (Join-Path $portable_root "plugins") -File -Filter "*.dll")
$packaged_pipelines = @(Get-ChildItem -LiteralPath (Join-Path $portable_root "pipelines") -File -Filter "*.json" -Recurse)
$packaged_resources = @(Get-ChildItem -LiteralPath (Join-Path $portable_root "resources") -File -Recurse)
$resource_bytes = ($packaged_resources | Measure-Object -Property Length -Sum).Sum
if ($null -eq $resource_bytes) { $resource_bytes = 0 }

Write-Output ""
$root_dll_count = @($root_binaries | Where-Object { $_.Extension -eq ".dll" }).Count
$root_exe_count = $root_binaries.Count - $root_dll_count

Write-Output ("Package      : {0}" -f $portable_root)
Write-Output ("Executables  : {0}" -f $root_exe_count)
Write-Output ("Runtime DLLs : {0} (in the package root)" -f $root_dll_count)
Write-Output ("Plugins      : {0}" -f $packaged_plugins.Count)
Write-Output ("Pipelines    : {0} JSON file(s)" -f $packaged_pipelines.Count)
Write-Output ("Resources    : {0:N0} file(s), {1:N1} MB" -f $packaged_resources.Count, ($resource_bytes / 1MB))
if ($use_full_copy) {
    Write-Output "DLL mode     : FULL COPY (PE import table could not be read)"
} else {
    Write-Output "DLL mode     : minimal set (import-table closure)"
}

Write-Output ""
Write-Output "Root binaries:"
$root_binaries | ForEach-Object { Write-Output ("  {0}" -f $_.Name) }

# Sanity checks: these MUST exist for a working SatDump
$required = @(
    "satdump_core.dll",
    "satdump_interface.dll",
    "volk.dll",
    "fftw3f.dll",
    "hdf5.dll",
    "glfw3.dll",
    "libcurl.dll",
    "zstd.dll"
)

Write-Output ""
Write-Output "--- Required runtime sanity check ---"
$missing_required = @()
foreach ($required_dll in $required) {
    if (Test-Path -LiteralPath (Join-Path $portable_root $required_dll)) {
        Write-Output ("  OK       {0}" -f $required_dll)
    }
    else {
        Write-Output ("  MISSING  {0}" -f $required_dll)
        $missing_required += $required_dll
    }
}

if ($packaged_pipelines.Count -eq 0) {
    Write-Output ""
    Write-Output "  ERROR: pipelines/ is empty or missing from the package!"
    $missing_required += "pipelines/*.json"
}
else {
    Write-Output ("  OK       pipelines/ ({0} JSON file(s))" -f $packaged_pipelines.Count)
}

if (!$use_full_copy -and $script:missing_order.Count -gt 0) {
    Write-Output ""
    Write-Output "--- Dependencies not bundled (informational) ---"
    foreach ($dependency_key in $script:missing_order) {
        Write-Output ("  {0}  <- {1}" -f $dependency_key, ($script:missing_deps[$dependency_key] -join ", "))
    }
    Write-Output ""
    Write-Output "  vcruntime140.dll / msvcp140.dll come from the Microsoft VC++"
    Write-Output "  Redistributable and are normally already present on the target"
    Write-Output "  PC. Vendor DLLs (for example sdrplay_api.dll) must be supplied"
    Write-Output "  separately by the user."
}

if ($missing_required.Count -gt 0) {
    Write-Output ""
    Write-Output "============================================================"
    Write-Output ("ERROR: {0} required item(s) missing from portable/" -f $missing_required.Count)
    Write-Output ($missing_required -join ", ")
    Write-Output "============================================================"
    exit 1
}

Write-Output ""
Write-Output "============================================================"
Write-Output "PORTABLE PACKAGE CREATED SUCCESSFULLY"
Write-Output "============================================================"
