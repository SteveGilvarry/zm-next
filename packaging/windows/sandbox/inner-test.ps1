# Runs inside Windows Sandbox (Windows PowerShell 5.1, no build tools) as SYSTEM,
# started by test-in-sandbox.ps1 through wsb exec; see test-in-sandbox.ps1 for the folder layout:
#   C:\zm-next   the installed zm-next (read-only)
#   C:\zmtest    this script, the model and the clip (read-only)
#   C:\results   written here: results.json, a log per run, then done.txt
# Each run configures capture_file -> decode_ffmpeg -> detect_onnx with one
# execution provider and counts what reaches the worker socket.
param(
    [int]$Seconds = 60,      # how long wl_dump watches each run
    [string[]]$Only          # run names to keep, e.g. dml; default all
)
$ErrorActionPreference = 'Continue'
$results = 'C:\results'
$log = Join-Path $results 'inner.log'
function Say($m) { Add-Content -Path $log -Value ("{0:HH:mm:ss} {1}" -f (Get-Date), $m) }

try {
    $install = 'C:\zm-next'
    $model = (Get-ChildItem C:\zmtest -Filter *.onnx | Select-Object -First 1).FullName
    $clip = (Get-ChildItem C:\zmtest -Filter *.mp4 | Select-Object -First 1).FullName
    $runDir = 'C:\zr'
    New-Item -ItemType Directory -Force $runDir | Out-Null
    Say "model=$model clip=$clip"

    # What a clean machine lacks: record it, so the result shows the test meant something.
    $envInfo = [ordered]@{
        os = (Get-CimInstance Win32_OperatingSystem).Caption
        build = [Environment]::OSVersion.Version.ToString()
        visual_studio = (Test-Path "${env:ProgramFiles}\Microsoft Visual Studio") -or
                        (Test-Path "${env:ProgramFiles(x86)}\Microsoft Visual Studio")
        vcruntime_in_system32 = Test-Path "$env:SystemRoot\System32\vcruntime140.dll"
        msvcp_in_system32 = Test-Path "$env:SystemRoot\System32\msvcp140.dll"
        gpus = @(Get-CimInstance Win32_VideoController | ForEach-Object { $_.Name })
        # OpenVINO GPU needs this; Sandbox's virtual GPU doesn't bring it.
        intel_opencl_driver = [bool](Get-ChildItem "$env:SystemRoot\System32\DriverStore\FileRepository" -Recurse `
            -Filter igdrcl64.dll -ErrorAction SilentlyContinue | Select-Object -First 1)
    }
    Say ("environment: " + ($envInfo | ConvertTo-Json -Compress))

    $runs = @(
        @{ name = 'cpu'; ep = 'cpu'; device = 'GPU' },
        @{ name = 'dml'; ep = 'dml'; device = 'GPU' },
        @{ name = 'openvino-gpu'; ep = 'openvino'; device = 'GPU' },
        @{ name = 'openvino-cpu'; ep = 'openvino'; device = 'CPU' }
    )
    if ($Only) { $runs = @($runs | Where-Object { $Only -contains $_.name }) }
    $out = @()
    foreach ($r in $runs) {
        Say "run $($r.name)"
        $sock = Join-Path $runDir "$($r.name).sock"
        Remove-Item $sock -ErrorAction SilentlyContinue
        $pipeline = @{ name = 'sandbox'; root = $true; plugins = @(@{
            id = 'capture'; kind = 'capture_file'
            cfg = @{ path = ($clip -replace '\\', '/'); loop = $true; realtime = $true }
            children = @(@{ id = 'decode'; kind = 'decode_ffmpeg'
                cfg = @{ output_format = 'rgb24'; scale = '640x360' }
                children = @(@{ id = 'detect'; kind = 'detect_onnx'
                    cfg = @{ model_path = ($model -replace '\\', '/'); ep = $r.ep; openvino_device = $r.device
                             frame_width = 640; frame_height = 360; conf_threshold = 0.25 } }) })
        }) }
        $configure = @{ cmd = 'configure'; request_id = 1; pipeline = $pipeline } | ConvertTo-Json -Depth 20 -Compress
        $coreLog = Join-Path $results "$($r.name).zm-core.log"
        $coreErr = Join-Path $results "$($r.name).zm-core.err"
        $core = Start-Process "$install\zm-core.exe" -ArgumentList '--socket', "`"$sock`"", '--monitor-id', '1' `
            -PassThru -WindowStyle Hidden -RedirectStandardOutput $coreLog -RedirectStandardError $coreErr
        Start-Sleep -Seconds 2
        # PowerShell 5.1 strips the quotes inside JSON passed to a native program;
        # quote the command line by hand.
        $psi = New-Object Diagnostics.ProcessStartInfo "$install\wl_dump.exe"
        $psi.Arguments = "`"$sock`" $Seconds `"" + ($configure -replace '"', '\"') + "`""
        $psi.UseShellExecute = $false
        $psi.RedirectStandardOutput = $true
        $psi.EnvironmentVariables['WL_DUMP_FULL'] = '1'
        $dump = [Diagnostics.Process]::Start($psi)
        $lines = $dump.StandardOutput.ReadToEnd() -split "`r?`n"
        $dump.WaitForExit()
        $core.Refresh()
        $cpu = $core.TotalProcessorTime.TotalSeconds
        Stop-Process -Id $core.Id -Force -ErrorAction SilentlyContinue
        $lines | Set-Content (Join-Path $results "$($r.name).wl_dump.txt")

        $coreText = @(Get-Content $coreLog, $coreErr -ErrorAction SilentlyContinue | ForEach-Object { "$_" })
        $resp = $lines | Where-Object { $_ -like 'RESPONSE *' } | Select-Object -First 1
        $ok = $false
        if ($resp) { try { $ok = [bool](($resp -replace '^RESPONSE ', '') | ConvertFrom-Json).ok } catch {} }
        $epLine = $coreText | Where-Object { $_ -match 'execution provider enabled|EP unavailable|failed to load model|Failed to load plugin' } |
            Select-Object -First 1
        $out += [ordered]@{
            run = $r.name
            configured = $ok
            ep_log = "$epLine".Trim()
            ep_started = ($r.ep -eq 'cpu') -or [bool]($coreText -match 'execution provider enabled')
            detection_events = @($lines | Where-Object { $_ -match '"type":"detection"' }).Count
            zm_core_cpu_seconds = [math]::Round($cpu, 1)
            errors = @($coreText | Where-Object { $_ -match '\[(ERROR|WARN)\]|\[E:' } | Select-Object -First 5 |
                ForEach-Object { if ($_.Length -gt 400) { $_.Substring(0, 400) } else { $_ } })
        }
        Say ("result: " + ($out[-1] | ConvertTo-Json -Compress))
    }
    [ordered]@{ environment = $envInfo; runs = $out } | ConvertTo-Json -Depth 6 |
        Set-Content (Join-Path $results 'results.json')
} catch {
    Say "FAILED: $($_.Exception.Message)"
} finally {
    Set-Content (Join-Path $results 'done.txt') 'done'
}
