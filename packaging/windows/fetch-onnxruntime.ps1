<#
.SYNOPSIS
Assembles an ONNXRUNTIME_ROOT for the Windows build from NuGet packages.

.DESCRIPTION
Writes <Dest>\include and <Dest>\lib, the layout -DONNXRUNTIME_ROOT expects:

  (default)    Microsoft.ML.OnnxRuntime: CPU only.
  -DirectML    Microsoft.ML.OnnxRuntime.DirectML instead, plus DirectML.dll from
               Microsoft.AI.DirectML at the version that ORT release pins. The DML
               EP fails to initialise with any other DirectML.dll.
  -OpenVINO    Adds Intel's OpenVINO execution provider and runtime from
               Intel.ML.OnnxRuntime.OpenVino (same ORT version). Its
               onnxruntime_providers_openvino.dll loads into Microsoft's
               onnxruntime.dll, so one build serves ep "cpu", "dml" and
               "openvino". Only the ONNX frontend is kept; the Paddle, PyTorch
               and TensorFlow frontends and the debug DLLs are left out.

zm_deploy_onnxruntime (plugins/CMakeLists.txt) copies the DLLs from <Dest>\lib
beside each plugin that uses ORT.

.EXAMPLE
.\packaging\windows\fetch-onnxruntime.ps1 -Dest C:\ort -DirectML -OpenVINO
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string]$Dest,
    [string]$Version = '1.24.1',
    # The DirectML.dll Microsoft.ML.OnnxRuntime.DirectML $Version depends on.
    [string]$DirectMLVersion = '1.15.4',
    [switch]$DirectML,
    [switch]$OpenVINO
)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is slow with the progress bar

function Get-NuGet([string]$id, [string]$ver, [string]$into) {
    $id = $id.ToLowerInvariant()
    $zip = Join-Path $into "$id.zip"
    Invoke-WebRequest "https://api.nuget.org/v3-flatcontainer/$id/$ver/$id.$ver.nupkg" -OutFile $zip
    $dir = Join-Path $into $id
    Expand-Archive $zip -DestinationPath $dir -Force
    return $dir
}

$work = Join-Path ([IO.Path]::GetTempPath()) ("ort-fetch-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $work | Out-Null
try {
    New-Item -ItemType Directory -Force "$Dest\include", "$Dest\lib" | Out-Null

    $core = if ($DirectML) { 'Microsoft.ML.OnnxRuntime.DirectML' } else { 'Microsoft.ML.OnnxRuntime' }
    Write-Host "[ort] $core $Version"
    $pkg = Get-NuGet $core $Version $work
    Copy-Item "$pkg\build\native\include\*" "$Dest\include\" -Force
    Copy-Item "$pkg\runtimes\win-x64\native\*" "$Dest\lib\" -Force

    if ($DirectML) {
        Write-Host "[ort] Microsoft.AI.DirectML $DirectMLVersion"
        $dml = Get-NuGet 'Microsoft.AI.DirectML' $DirectMLVersion $work
        Copy-Item "$dml\bin\x64-win\DirectML.dll" "$Dest\lib\" -Force
    }

    if ($OpenVINO) {
        Write-Host "[ort] Intel.ML.OnnxRuntime.OpenVino $Version"
        $ov = Get-NuGet 'Intel.ML.OnnxRuntime.OpenVino' $Version $work
        # Keep Microsoft's onnxruntime.dll and provider bridge; take Intel's EP
        # and the OpenVINO runtime it needs.
        $skip = '^(onnxruntime|onnxruntime_providers_shared)\.dll$|_debug\.dll$|' +
                '^openvino_(paddle|pytorch|tensorflow|tensorflow_lite)_frontend\.dll$|' +
                '^openvino_c\.dll$|^tbbmalloc_proxy\.dll$'
        Get-ChildItem "$ov\runtimes\win-x64\native\*.dll" | Where-Object { $_.Name -notmatch $skip } |
            Copy-Item -Destination "$Dest\lib\" -Force
        Copy-Item "$ov\build\native\include\openvino_provider_factory.h" "$Dest\include\" -Force
    }

    $mb = [math]::Round(((Get-ChildItem "$Dest\lib" -File | Measure-Object Length -Sum).Sum / 1MB), 1)
    Write-Host "[ort] $Dest ready ($mb MB in lib)"
} finally {
    Remove-Item $work -Recurse -Force -ErrorAction SilentlyContinue
}
