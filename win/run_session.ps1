<#
  Test session on Windows (stand-in for the cRIO):
  1. start dummy_daq (measurement stand-in) and uvc_capture_win at the same time
  2. copy the session to the UNO Q
  3. start make_video.py on the UNO Q over SSH (same way the cRIO would)
  4. copy the finished video back
#>
param(
    [int]$Seconds = 30,
    [string]$Camera = 'HD camera',
    [int]$Fps = 15,
    [string]$UnoQ = 'uno-q'
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$bin = Join-Path $root 'capture'
$name = 'session_' + (Get-Date -Format 'yyyyMMdd_HHmmss')
$local = Join-Path (Join-Path $root 'sessions') $name
New-Item -ItemType Directory -Path $local | Out-Null

function Invoke-Native([string]$what, [scriptblock]$cmd) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    & $cmd
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit $LASTEXITCODE)" }
    Write-Host ("[{0}] {1:N1} s" -f $what, $sw.Elapsed.TotalSeconds)
}

Write-Host "== capture $Seconds s -> $local"
$daq = Start-Process -FilePath (Join-Path $bin 'dummy_daq.exe') -NoNewWindow -PassThru `
    -ArgumentList '-o', "`"$local\data`"", '-t', ($Seconds + 4)
$null = $daq.Handle  # keeps ExitCode available after WaitForExit()
Start-Sleep -Seconds 1
Invoke-Native 'capture' { & (Join-Path $bin 'uvc_capture_win.exe') -D $Camera -o $local -s $Fps -c 2 -t $Seconds }
$daq.WaitForExit()
if ($daq.ExitCode -ne 0) { throw "dummy_daq failed (exit $($daq.ExitCode))" }

Write-Host "== transfer to $UnoQ"
Invoke-Native 'deploy' {
    ssh -o BatchMode=yes $UnoQ 'mkdir -p unoq_video sessions'
    if ($LASTEXITCODE -eq 0) { scp -q -o BatchMode=yes (Join-Path $root 'unoq\make_video.py') "${UnoQ}:unoq_video/" }
}
Invoke-Native 'transfer' { scp -q -r -o BatchMode=yes $local "${UnoQ}:sessions/" }

Write-Host "== make video on $UnoQ"
Invoke-Native 'make_video' { ssh -o BatchMode=yes $UnoQ "python3 unoq_video/make_video.py sessions/$name" }
Invoke-Native 'fetch' { scp -q -o BatchMode=yes "${UnoQ}:sessions/$name/out/video.mp4" (Join-Path $local 'video.mp4') }
Write-Host "done: $(Join-Path $local 'video.mp4')"
