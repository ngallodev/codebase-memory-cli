# Start Windows PowerShell 5.1 once before the Windows test leg runs.
#
# search_code's Windows scan and the job-object cancellation test in
# tests/test_subprocess.c both start System32\WindowsPowerShell\v1.0\
# powershell.exe. On a fresh windows-11-arm runner its first start took longer
# than those tests' deadlines (dry run 49227346518: no PID file after 15 s, and
# the scan was cancelled). Start it here and log how long each start took, so
# a slow runner is visible in the log instead of as a test failure.
$ErrorActionPreference = 'Stop'
$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
foreach ($i in 1..2) {
    $t = Measure-Command { & $ps -NoProfile -Command 'exit 0' }
    "Windows PowerShell start $i took $([int]$t.TotalMilliseconds) ms"
}
