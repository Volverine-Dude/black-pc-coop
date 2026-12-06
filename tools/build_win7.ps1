# Builds the loader for Windows 7 SP1 and newer: dist\black-pc-coop-win7.zip, one folder port\ with black.exe, blackrt.dll
# and the two Microsoft DLLs Windows 7 lacks (XAudio2 2.9; the HLSL compiler, in win7\). Nothing game-derived.
# Needs CMake and Visual Studio with the v143 toolset (VS 2022 C++ tools) and a Windows 10/11 SDK.
$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
$root = Split-Path -Parent $PSScriptRoot
$pf86 = ${env:ProgramFiles(x86)}
$vswhere = "$pf86\Microsoft Visual Studio\Installer\vswhere.exe"
$build = "$root\loader\build\win7"

# v143 whichever Visual Studio is there: the v145 runtime no longer supports Windows 7.
$major = [int]((& $vswhere -latest -products * -property installationVersion) -split '\.')[0]
$gen = if ($major -ge 18) { 'Visual Studio 18 2026' } else { 'Visual Studio 17 2022' }
& cmake -S "$root\loader" -B $build -G $gen -A Win32 -T v143
if ($LASTEXITCODE) { throw 'CMake configure failed (is the v143 toolset installed?)' }
& cmake --build $build --config RelWithDebInfo --parallel
if ($LASTEXITCODE) { throw 'Build failed' }
$bin = "$build\RelWithDebInfo"

# Fail if a program imports something Windows 7 lacks (the usual ones).
$dumpbin = & $vswhere -latest -products * -find 'VC\Tools\MSVC\**\bin\Hostx64\x86\dumpbin.exe' | Select-Object -First 1
if (-not $dumpbin) { throw 'dumpbin.exe not found' }
$bad = 'PreciseAsFileTime|api-ms-win-|xaudio2_|xinput1_4|d3dcompiler_47|vcruntime|msvcp\d|WaitOnAddress|WakeByAddress|' +
       'ThreadDescription|DpiAwarenessContext|GetDpiFor|VirtualAlloc2|MapViewOfFile3|CreateFile2|PrefetchVirtualMemory|' +
       'BCryptHash\s*$|GetCurrentThreadStackLimits|ProcessMitigationPolicy|CreateDXGIFactory2'
foreach ($f in "$bin\black.exe", "$bin\blackrt.dll") {
    $imports = & $dumpbin /nologo /imports $f
    if ($LASTEXITCODE) { throw "dumpbin failed on $f" }
    Write-Host "==== $f"
    $imports | Write-Host
    $hit = $imports | Where-Object { $_ -notmatch '^Dump of file' } | Select-String -Pattern $bad
    if ($hit) { throw "Not loadable on Windows 7: $f imports $($hit -join ', ')" }
}

$tmp = Join-Path ([IO.Path]::GetTempPath()) "black-win7-$PID"
$port = "$tmp\out\port"
New-Item -ItemType Directory -Force $port, "$root\dist" | Out-Null
Copy-Item "$bin\black.exe", "$bin\blackrt.dll", "$bin\blackrt.pdb" $port # the PDB names functions in performance reports
Copy-Item "$root\README.md" $port
Copy-Item "$root\LICENSE" "$port\LICENSE.txt"

# XAudio2 2.9 redistributable (Microsoft, NuGet), 32-bit release
$v = '1.2.13'
Invoke-WebRequest -UseBasicParsing "https://www.nuget.org/api/v2/package/Microsoft.XAudio2.Redist/$v" -OutFile "$tmp\xaudio.zip"
Expand-Archive "$tmp\xaudio.zip" "$tmp\xaudio"
$xa = Get-ChildItem "$tmp\xaudio" -Recurse -Filter xaudio2_9redist.dll |
      Where-Object { $_.FullName -match '\\release\\bin\\x86\\' } | Select-Object -First 1
if (-not $xa) { throw 'xaudio2_9redist.dll (x86) not found in the NuGet package' }

# HLSL compiler redistributable, from the Windows SDK
$d3d = Get-ChildItem "$pf86\Windows Kits\10\Redist" -Recurse -Filter d3dcompiler_47.dll |
       Where-Object { $_.FullName -match '\\x86\\' } | Select-Object -First 1
if (-not $d3d) { throw 'd3dcompiler_47.dll (x86) not found in the Windows SDK' }

foreach ($f in $xa, $d3d) {
    $sig = Get-AuthenticodeSignature $f.FullName
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'O=Microsoft Corporation') { throw "$($f.Name) is not signed by Microsoft" }
    # the compiler in win7\: next to black.exe it would be taken before Wine's own, which the Linux lighting shaders need
    $to = if ($f.Name -eq 'd3dcompiler_47.dll') { "$port\win7" } else { $port }
    New-Item -ItemType Directory -Force $to | Out-Null
    Copy-Item $f.FullName $to
    Write-Host "packed $($f.FullName)"
}

Compress-Archive -Path "$tmp\out\*" -DestinationPath "$root\dist\black-pc-coop-win7.zip" -Force
Remove-Item -Recurse -Force $tmp
Write-Host "Done: $root\dist\black-pc-coop-win7.zip"
