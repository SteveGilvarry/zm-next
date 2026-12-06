<#
.SYNOPSIS
Runs an installed zm-next in Windows Sandbox, a clean Windows with no build tools,
and reports whether detect_onnx works with each execution provider.

.DESCRIPTION
Proves the install folder is self-contained: no Visual Studio, no VC++ runtime in
System32, no vcpkg, nothing on PATH. The sandbox gets three mapped folders:

  C:\zm-next   -Install (read-only)
  C:\zmtest    inner-test.ps1, -Model and -Clip (read-only)
  C:\results   a new timestamped folder under -Results (writable)

Networking is off and the host GPU is shared (vGPU). inner-test.ps1 runs as
SYSTEM through wsb exec, tries ep cpu, dml, openvino GPU and openvino CPU on the
clip, and writes results.json. This script then closes the sandbox and prints the
results. A run passes when configure succeeds, the log shows its execution
provider started (not a CPU fallback) and detection events reach the socket.

Needs the Windows Sandbox feature (Containers-DisposableClientVM, which brings
wsb.exe) and no other sandbox running; Windows runs one at a time.

.EXAMPLE
.\packaging\windows\sandbox\test-in-sandbox.ps1 -Install C:\zm-next-test `
    -Model bench\models\yolo26n_static.onnx -Clip bench\clips\people.mp4
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Install,
    [Parameter(Mandatory)] [string]$Model,
    [Parameter(Mandatory)] [string]$Clip,
    [string]$Results = (Join-Path ([IO.Path]::GetTempPath()) 'zm-next-sandbox-results'),
    # Seconds each run watches the worker socket. DML takes ~20 s to build its
    # session on the sandbox's virtual GPU.
    [int]$Seconds = 60
)
$ErrorActionPreference = 'Stop'
function Step($msg) { Write-Host "[sandbox] $msg" -ForegroundColor Cyan }

if (-not (Get-Command wsb -ErrorAction SilentlyContinue)) {
    throw "Windows Sandbox is not enabled. From an elevated prompt: Enable-WindowsOptionalFeature -Online -FeatureName Containers-DisposableClientVM -All"
}
if ((wsb list --raw | ConvertFrom-Json).WindowsSandboxEnvironments) {
    throw "A Windows Sandbox is already running; close it first (wsb list, wsb stop --id <id>)."
}
$Install = (Resolve-Path $Install).Path
if (-not (Test-Path (Join-Path $Install 'zm-core.exe'))) { throw "$Install has no zm-core.exe" }

# Stage the guest-side inputs in one folder to map read-only.
# A fresh folder each run: a sandbox VM can hold the last one open for a while.
$stage = Join-Path ([IO.Path]::GetTempPath()) "zm-next-sandbox-input-$PID"
New-Item -ItemType Directory -Force $stage | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'inner-test.ps1'), $Model, $Clip $stage
# One subfolder per run, so earlier results stay and a VM still shutting down
# can't hold the folder this run needs.
$Results = Join-Path $Results (Get-Date -Format 'yyyyMMdd-HHmmss')
New-Item -ItemType Directory -Force $Results | Out-Null
$Results = (Resolve-Path $Results).Path

$esc = { param($s) [Security.SecurityElement]::Escape($s) }
# No LogonCommand: a sandbox started by wsb has no signed-in user until someone
# connects, so the test runs through wsb exec as SYSTEM instead.
$config = @"
<Configuration>
  <Networking>Disable</Networking>
  <vGPU>Enable</vGPU>
  <ClipboardRedirection>Disable</ClipboardRedirection>
  <MappedFolders>
    <MappedFolder><HostFolder>$(& $esc $Install)</HostFolder><SandboxFolder>C:\zm-next</SandboxFolder><ReadOnly>true</ReadOnly></MappedFolder>
    <MappedFolder><HostFolder>$(& $esc $stage)</HostFolder><SandboxFolder>C:\zmtest</SandboxFolder><ReadOnly>true</ReadOnly></MappedFolder>
    <MappedFolder><HostFolder>$(& $esc $Results)</HostFolder><SandboxFolder>C:\results</SandboxFolder><ReadOnly>false</ReadOnly></MappedFolder>
  </MappedFolders>
</Configuration>
"@

Step "starting Windows Sandbox (results in $Results)"
$id = (wsb start --config $config --raw | ConvertFrom-Json).Id
if (-not $id) { throw "wsb start failed" }
try {
    $inner = "powershell.exe -NoProfile -ExecutionPolicy Bypass -File C:\zmtest\inner-test.ps1 -Seconds $Seconds"
    # wsb exec waits for the command. Early on the guest may not accept it yet.
    $deadline = (Get-Date).AddMinutes(3)
    do {
        $exec = wsb exec --id $id -r System -c $inner --raw 2>&1 | Out-String
        $ran = $exec -match '"ExitCode"'
        if (-not $ran) { Start-Sleep -Seconds 5 }
    } until ($ran -or (Get-Date) -gt $deadline)
    if (-not $ran) { throw "wsb exec failed: $exec" }
} finally {
    Step "closing the sandbox"
    wsb stop --id $id | Out-Null
    Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
}

$json = Join-Path $Results 'results.json'
if (-not (Test-Path $json)) { throw "the guest script failed; see $Results\inner.log" }
$r = Get-Content $json -Raw | ConvertFrom-Json
$e = $r.environment
Step ("guest: {0} build {1}; Visual Studio: {2}; VC++ runtime in System32: {3}; GPUs: {4}" -f
    $e.os, $e.build, $e.visual_studio, $e.vcruntime_in_system32, ($e.gpus -join ', '))
$r.runs | Format-Table run, configured, ep_started, detection_events, zm_core_cpu_seconds, ep_log -AutoSize -Wrap
# OpenVINO GPU can't run in Sandbox. The host's Intel driver is there (the virtual
# GPU uses it from C:\Windows\System32\HostDriverStore) and D3D12 works through
# it, but its OpenCL driver fails to open the virtual adapter: called directly,
# clIcdGetPlatformIDsKHR returns -6 (CL_OUT_OF_HOST_MEMORY), as SYSTEM or as the
# signed-in user, with or without the Khronos vendors key. The run is reported,
# not judged; check OpenVINO GPU on real hardware.
$bad = @(); $skipped = @()
foreach ($run in $r.runs) {
    if ($run.run -eq 'openvino-gpu') { $skipped += $run.run; continue }
    if (-not ($run.configured -and $run.ep_started -and $run.detection_events -gt 0)) { $bad += $run.run }
}
if ($skipped) { Step ("reported only, can't run in Sandbox: " + ($skipped -join ', ')) }
if ($bad) { Step ("FAILED: " + ($bad -join ', ') + "; logs in $Results"); exit 1 }
Step "every testable run started its execution provider and produced detections"
