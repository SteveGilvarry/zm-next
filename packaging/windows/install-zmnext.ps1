<#
.SYNOPSIS
Builds zm-next (Release, MSVC + vcpkg) and installs it as a self-contained folder.

.DESCRIPTION
The Windows counterpart of bench/compare/install_zmnext_opt.sh. The install holds
everything zm-core needs, so nothing depends on the build tree, PATH or System32:

  <Dest>\zm-core.exe, wl_dump.exe   + the DLLs they import and the VC++ runtime
  <Dest>\plugins\manifest.json     (for zm-api up to 3.0.0-alpha.3; zm-core doesn't read it)
  <Dest>\plugins\<kind>\<kind>.dll  + plugin.json + <kind>.schema.json + that plugin's own DLLs
                                      (FFmpeg, onnxruntime, DirectML, OpenVINO, ...)
  <Dest>\models\                    the -Model file, if given
  <Dest>\plugins-third-party\       never written here; an upgrade leaves it alone

zm-core finds plugins next to its exe, and each plugin loads its DLLs from its own
folder, so the folder can be copied to another machine as-is.

<RunDir> (default C:\ProgramData\zm-next) is created for worker sockets. Its ACL is
reset to SYSTEM, Administrators and -ServiceAccount (the account zm-api runs as,
which is also the account zm-core runs under when zm-api starts it), because on
Windows the socket file's ACL is what decides who may connect at all.

Finishes with a smoke test: the installed zm-core starts on a socket in RunDir and
wl_dump checks the worker hello lists every plugin and grants control, then runs a
short clip (smoke.mp4, beside this script) through decode and detection.

Run from an elevated prompt when Dest or RunDir need admin rights (the defaults do).

.EXAMPLE
.\packaging\windows\install-zmnext.ps1 -Model C:\models\yolo26n_static.onnx -ServiceAccount "NT SERVICE\zm-api"

.EXAMPLE
.\packaging\windows\install-zmnext.ps1 -SkipBuild -Dest D:\zm-next -RunDir D:\zm-next-run
#>
[CmdletBinding()]
param(
    [string]$Dest = (Join-Path $env:ProgramFiles 'zm-next'),
    [string]$RunDir = (Join-Path $env:ProgramData 'zm-next'),
    [string]$Model,
    [string]$ServiceAccount,
    [string]$BuildDir,
    [string]$VcpkgRoot = $env:ZM_VCPKG_ROOT,
    [string]$OnnxRuntimeRoot = $env:ONNXRUNTIME_ROOT,
    [switch]$NoDirectML,
    [switch]$SkipBuild,
    # Execution provider for the smoke test's detect_onnx (needs -Model to mean
    # anything). Default: dml with -Model unless -NoDirectML, else cpu.
    [ValidateSet('cpu', 'dml', 'openvino')] [string]$Ep,
    # Device for -Ep openvino.
    [ValidateSet('GPU', 'NPU', 'CPU')] [string]$OpenVINODevice = 'GPU'
)

$ErrorActionPreference = 'Stop'
$Repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
if (-not $BuildDir) { $BuildDir = Join-Path $Repo 'build-release' }
if (-not $VcpkgRoot) { $VcpkgRoot = $env:VCPKG_ROOT }

function Step($msg) { Write-Host "[install] $msg" -ForegroundColor Cyan }
function Fail($msg) { Write-Host "[install] ERROR: $msg" -ForegroundColor Red; exit 1 }

# ── MSVC environment: run vcvars64 once and import the variables it sets ─────────
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path $vswhere)) { Fail "vswhere.exe not found; install Visual Studio 2022 with the C++ workload" }
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { Fail "no Visual Studio with the MSVC x64 toolset" }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
Step "MSVC environment from $vs"
cmd /c "`"$vcvars`" >nul 2>&1 && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}
# vcvars points VCPKG_ROOT at the VS-bundled vcpkg; the build needs ours.
if ($VcpkgRoot) { $env:VCPKG_ROOT = $VcpkgRoot }

# ── Build ────────────────────────────────────────────────────────────────────────
if (-not $SkipBuild) {
    if (-not $VcpkgRoot -or -not (Test-Path "$VcpkgRoot\scripts\buildsystems\vcpkg.cmake")) {
        Fail "set -VcpkgRoot (or ZM_VCPKG_ROOT) to the vcpkg checkout the project builds with"
    }
    $cfg = @('-S', $Repo, '-B', $BuildDir, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release',
             "-DCMAKE_TOOLCHAIN_FILE=$VcpkgRoot\scripts\buildsystems\vcpkg.cmake",
             '-DVCPKG_TARGET_TRIPLET=x64-windows',
             # Explicit: an older build dir has OFF cached from when it was the Windows default.
             '-DZM_ALL_PLUGINS=ON')
    if ($OnnxRuntimeRoot) { $cfg += "-DONNXRUNTIME_ROOT=$OnnxRuntimeRoot" }
    if (-not $NoDirectML) { $cfg += '-DZM_WITH_DIRECTML=ON' }
    Step "configure $BuildDir (Release)"
    & cmake @cfg
    if ($LASTEXITCODE) { Fail "cmake configure failed" }
    Step "build"
    & cmake --build $BuildDir --parallel
    if ($LASTEXITCODE) { Fail "build failed" }
}
foreach ($f in 'zm-core.exe', 'wl_dump.exe', 'plugins\manifest.json') {
    if (-not (Test-Path (Join-Path $BuildDir $f))) { Fail "$f missing from $BuildDir; build first" }
}

# ── Stage ────────────────────────────────────────────────────────────────────────
$stage = Join-Path ([IO.Path]::GetTempPath()) ("zm-next-stage-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force "$stage\plugins", "$stage\models" | Out-Null
Step "stage in $stage"

# Executables and the DLLs vcpkg deployed beside them. Test-only DLLs stay behind.
$isTestDll = { param($n) $n -like 'gtest*' -or $n -like 'gmock*' }
Copy-Item "$BuildDir\zm-core.exe", "$BuildDir\wl_dump.exe" $stage
Get-ChildItem $BuildDir -Filter *.dll -File | Where-Object { -not (& $isTestDll $_.Name) } |
    Copy-Item -Destination $stage

# VC++ runtime, app-local (Microsoft's redistributable CRT folder), so the target
# machine needs no VC++ redistributable install. The UCRT ships with Windows 10+.
$crt = Get-ChildItem (Join-Path $vs 'VC\Redist\MSVC') -Directory |
    ForEach-Object { Join-Path $_.FullName 'x64\Microsoft.VC143.CRT' } |
    Where-Object { Test-Path $_ } | Select-Object -Last 1
if (-not $crt) { Fail "VC143 CRT redist folder not found under $vs\VC\Redist\MSVC" }
Copy-Item "$crt\*.dll" $stage

# Plugins: every plugins\<kind>\ that holds <kind>.dll.
Copy-Item "$BuildDir\plugins\manifest.json" "$stage\plugins\"
$kinds = @()
foreach ($dir in Get-ChildItem "$BuildDir\plugins" -Directory) {
    $kind = $dir.Name
    if (-not (Test-Path "$($dir.FullName)\$kind.dll")) { continue }
    # A DLL without a plugin.json is left over from a configuration that built
    # that plugin; this one doesn't, and zm-core wouldn't list it.
    if (-not (Test-Path "$($dir.FullName)\plugin.json")) {
        Write-Warning "${kind}: no plugin.json in $($dir.FullName); not built by this configuration, left out"
        continue
    }
    $to = New-Item -ItemType Directory -Force "$stage\plugins\$kind"
    Get-ChildItem $dir.FullName -File | Where-Object {
        ($_.Extension -eq '.dll' -and -not (& $isTestDll $_.Name)) -or
            $_.Name -eq "$kind.schema.json" -or $_.Name -eq 'plugin.json'
    } | Copy-Item -Destination $to
    $kinds += $kind
}
Step ("plugins: " + ($kinds -join ', '))
if (-not $NoDirectML -and (Test-Path "$stage\plugins\detect_onnx") -and
    -not (Test-Path "$stage\plugins\detect_onnx\DirectML.dll")) {
    Write-Warning "detect_onnx has no DirectML.dll beside it; ep=dml will use whatever Windows finds"
}

if ($Model) {
    if (-not (Test-Path $Model)) { Fail "model not found: $Model" }
    Copy-Item $Model "$stage\models\"
}

# ── Install ──────────────────────────────────────────────────────────────────────
$running = Get-Process zm-core -ErrorAction SilentlyContinue |
    Where-Object { $_.Path -and $_.Path.StartsWith($Dest, [StringComparison]::OrdinalIgnoreCase) }
if ($running) { Fail "zm-core is running from $Dest (pid $($running.Id -join ', ')); stop it first" }

Step "install to $Dest"
try {
    New-Item -ItemType Directory -Force $Dest | Out-Null
    # Replace the program files but keep models\ (models can be large and
    # installed separately; the staged copy overwrites a model of the same name)
    # and plugins-third-party\ (plugins that didn't come from this build).
    Get-ChildItem $Dest -Force | Where-Object { $_.Name -notin 'models', 'plugins-third-party' } |
        Remove-Item -Recurse -Force
    Copy-Item "$stage\*" $Dest -Recurse -Force
} catch {
    Fail "can't write $Dest ($($_.Exception.Message)); run from an elevated prompt or pass -Dest"
} finally {
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

# ── Socket directory ────────────────────────────────────────────────────────────
Step "socket directory $RunDir"
New-Item -ItemType Directory -Force $RunDir | Out-Null
# Drop inherited ACEs (Users could otherwise create and connect to sockets here),
# then grant SYSTEM, Administrators, the installing user and zm-api's account.
$grants = @('*S-1-5-18:(OI)(CI)F', '*S-1-5-32-544:(OI)(CI)F', "*$([Security.Principal.WindowsIdentity]::GetCurrent().User.Value):(OI)(CI)M")
if ($ServiceAccount) {
    try {
        $sid = ([Security.Principal.NTAccount]$ServiceAccount).Translate([Security.Principal.SecurityIdentifier]).Value
    } catch { Fail "can't resolve -ServiceAccount '$ServiceAccount'" }
    $grants += "*${sid}:(OI)(CI)M"
}
& icacls $RunDir /inheritance:r /grant:r @grants | Out-Null
if ($LASTEXITCODE) { Fail "icacls failed on $RunDir; run from an elevated prompt or pass -RunDir" }

# ── Load check ──────────────────────────────────────────────────────────────────
# Load each installed plugin the way zm-core does (LOAD_WITH_ALTERED_SEARCH_PATH),
# one per fresh process, and require its FFmpeg / ORT / DirectML DLLs to come from
# Dest. A plugin missing its own onnxruntime.dll still *loads*, from System32's
# older ORT, and only crashes later; this catches that. One process per plugin,
# because a DLL already loaded by name is reused, which would hide a gap.
Step "load check: each plugin's DLLs resolve inside $Dest"
$probe = Join-Path ([IO.Path]::GetTempPath()) "zm-next-loadcheck-$PID.ps1"
@'
param([string]$Dest, [string]$Kind)
Add-Type -Namespace ZmProbe -Name K -MemberDefinition @"
[DllImport("kernel32", SetLastError=true, CharSet=CharSet.Unicode)]
public static extern IntPtr LoadLibraryExW(string path, IntPtr file, uint flags);
[DllImport("kernel32", CharSet=CharSet.Ansi)]
public static extern IntPtr GetProcAddress(IntPtr module, string name);
"@
$alteredSearchPath = 0x8
# zm-core.exe loads the app-local VC++ runtime first; do the same.
Get-ChildItem $Dest -Filter *.dll -File | ForEach-Object {
    [void][ZmProbe.K]::LoadLibraryExW($_.FullName, [IntPtr]::Zero, $alteredSearchPath)
}
$problems = @()
$dll = Join-Path $Dest "plugins\$Kind\$Kind.dll"
$h = [ZmProbe.K]::LoadLibraryExW($dll, [IntPtr]::Zero, $alteredSearchPath)
if ($h -eq [IntPtr]::Zero) {
    $problems += "load failed, Win32 error $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
} elseif ([ZmProbe.K]::GetProcAddress($h, 'zm_plugin_init') -eq [IntPtr]::Zero) {
    $problems += "does not export zm_plugin_init (export it with ZM_PLUGIN_EXPORT from zm_plugin.h)"
}
# These must come from the install even when Windows has its own copy (System32
# ships an older onnxruntime.dll and DirectML.dll).
(Get-Process -Id $PID).Modules | ForEach-Object {
    if ($_.ModuleName -match '^(onnxruntime|directml|avcodec|avformat|avutil|avfilter|swscale|swresample|libvpl)' -and
        -not $_.FileName.StartsWith($Dest, 'OrdinalIgnoreCase')) {
        $problems += "$($_.ModuleName) loaded from outside the install: $($_.FileName)"
    }
}
$problems
'@ | Set-Content -Path $probe -Encoding UTF8
$problems = @()
foreach ($k in $kinds) {
    $out = & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $probe -Dest $Dest -Kind $k
    if ($LASTEXITCODE) { $problems += "${k}: load check could not run (exit $LASTEXITCODE)" }
    $problems += @($out | Where-Object { $_ } | ForEach-Object { "${k}: $_" })
}
Remove-Item $probe -ErrorAction SilentlyContinue
if ($problems) { Fail ("plugin load check failed:`n  " + ($problems -join "`n  ")) }

# ── Smoke test ──────────────────────────────────────────────────────────────────
Step "smoke test"
$sock = Join-Path $RunDir 'install-smoke.sock'
if ($sock.Length -ge 108) { Fail "socket path '$sock' is over the 108-byte AF_UNIX limit; pick a shorter -RunDir" }
Remove-Item $sock -ErrorAction SilentlyContinue
# The worker hello alone only proves the catalog; configuring a pipeline makes
# zm-core load each plugin DLL and its dependencies. The clip has to be real, as
# a pipeline whose input does not start is refused (apply_failed). detect_onnx
# without a model passes frames through.
$clip = (Join-Path $PSScriptRoot 'smoke.mp4') -replace '\\', '/'   # 128x96, 2 s
$modelPath = 'C:/nonexistent/none.onnx'
if ($Model) { $modelPath = (Join-Path "$Dest\models" (Split-Path $Model -Leaf)) -replace '\\', '/' }
$smokeEp = 'cpu'
if ($Model -and -not $NoDirectML) { $smokeEp = 'dml' }
if ($Ep) { $smokeEp = $Ep }
$byKind = @{
    capture_file      = @{ path = $clip }
    decode_ffmpeg     = @{ output_format = 'rgb24' }
    detect_onnx       = @{ ep = $smokeEp; model_path = $modelPath; openvino_device = $OpenVINODevice; frame_width = 128; frame_height = 96 }
    motion_pixel_diff = @{ frame_width = 128; frame_height = 96 }
}
$leaves = @()
foreach ($k in 'detect_onnx', 'motion_pixel_diff') {
    if ($kinds -contains $k) { $leaves += @{ id = $k; kind = $k; cfg = $byKind[$k] } }
}
$pipeline = @{ name = 'install-smoke'; root = $true; plugins = @(@{
    id = 'capture'; kind = 'capture_file'; cfg = $byKind.capture_file
    children = @(@{ id = 'decode'; kind = 'decode_ffmpeg'; cfg = $byKind.decode_ffmpeg; children = $leaves })
}) }
$tested = @('capture_file', 'decode_ffmpeg') + @($leaves | ForEach-Object { $_.kind })
$configure = @{ cmd = 'configure'; request_id = 1; pipeline = $pipeline } | ConvertTo-Json -Depth 20 -Compress

$coreLog = Join-Path ([IO.Path]::GetTempPath()) "zm-next-smoke-$PID.log"
$core = Start-Process "$Dest\zm-core.exe" -ArgumentList '--socket', "`"$sock`"", '--monitor-id', '0' `
    -PassThru -WindowStyle Hidden -RedirectStandardOutput $coreLog
try {
    Start-Sleep -Seconds 1
    # Quote for the Windows command line by hand: PowerShell 5.1 strips the
    # quotes inside JSON passed to a native program.
    $psi = New-Object Diagnostics.ProcessStartInfo "$Dest\wl_dump.exe"
    $psi.Arguments = "`"$sock`" 6 `"" + ($configure -replace '"', '\"') + "`""
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $dump = [Diagnostics.Process]::Start($psi)
    $out = $dump.StandardOutput.ReadToEnd() -split "`r?`n"
    $dump.WaitForExit()
} finally {
    Stop-Process -Id $core.Id -Force -ErrorAction SilentlyContinue
    Remove-Item $sock -ErrorAction SilentlyContinue
}
$coreOut = @(Get-Content $coreLog -ErrorAction SilentlyContinue)
Remove-Item $coreLog -ErrorAction SilentlyContinue

$hello = $out | Where-Object { $_ -like 'WORKER_HELLO *' } | Select-Object -First 1
if (-not $hello) { Fail "no worker hello from the installed zm-core: $($out -join ' | ')" }
$h = ($hello -replace '^WORKER_HELLO ', '') | ConvertFrom-Json
if (-not $h.control_peer) { Fail "the installed zm-core did not grant control to this user" }
$resp = $out | Where-Object { $_ -like 'RESPONSE *' } | Select-Object -First 1
if (-not $resp -or -not (($resp -replace '^RESPONSE ', '') | ConvertFrom-Json).ok) {
    Fail ("configure failed: $resp`n" + ($coreOut -join "`n"))
}
if ($smokeEp -eq 'openvino' -and -not ($coreOut -match 'OpenVINO execution provider enabled')) {
    Fail ("OpenVINO did not start:`n" + ($coreOut -join "`n"))
}
if ($smokeEp -eq 'dml' -and -not ($coreOut -match 'DirectML execution provider enabled')) {
    Fail ("DirectML did not start:`n" + ($coreOut -join "`n"))
}
if ($Model -and ($coreOut -match 'failed to load model')) {
    Fail ("the model did not load:`n" + ($coreOut -join "`n"))
}

$extra = ''
if ($smokeEp -eq 'dml') { $extra = ', DirectML up' }
if ($smokeEp -eq 'openvino') { $extra = ", OpenVINO up ($OpenVINODevice)" }
Step "done: zm-core $($h.zm_next.version) ($($h.zm_next.commit)), control granted, loaded $($tested -join ', ')$extra"
Write-Host ""
Write-Host "Start a worker:  & '$Dest\zm-core.exe' --socket '$RunDir\zm<monitor>.sock' --monitor-id <monitor>"
if ($ServiceAccount) {
    Write-Host "zm-api running as $ServiceAccount controls workers it starts (same account)."
    Write-Host "For a worker running as another account add:  --control-sid `"$ServiceAccount`""
}
