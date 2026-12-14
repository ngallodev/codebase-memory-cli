# Warm Windows PowerShell 5.1 before the Windows test leg runs.
#
# search_code's Windows scan and the job-object cancellation test in
# tests/test_subprocess.c run cmdlets (Get-ChildItem, Select-String,
# Start-Process) in System32\WindowsPowerShell\v1.0\powershell.exe. A bare
# start is fast on windows-11-arm (0.2 s once warm), but in dry runs
# 49240295635 and 49256469437 the first script that used those cmdlets in
# each test process produced nothing within 15 s (job-object test) or 30 s
# (search scan). Later starts in the same process were fast. Our suspicion
# is the first command lookup that builds the per-user module analysis
# cache on a fresh runner.
#
# Run each of those cmdlets twice here and log how long each run took.
# When the runner is slow, that then shows up in this step's log rather than
# as a test failure, and the cache is written before the tests start.
$ErrorActionPreference = 'Stop'
$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$probe = Join-Path $env:TEMP ('cbm-ps-warmup-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $probe | Out-Null
Set-Content -LiteralPath (Join-Path $probe 'probe.txt') -Value 'warmup'
try {
    $commands = [ordered]@{
        'bare start'     = 'exit 0'
        'search cmdlets' = "Get-ChildItem -Recurse -LiteralPath '$probe' -File | ForEach-Object { Select-String -LiteralPath `$_.FullName -Pattern warmup -SimpleMatch } | Out-Null"
        'Start-Process'  = "`$p = Start-Process cmd.exe -ArgumentList '/c','exit 0' -WindowStyle Hidden -PassThru; `$p.WaitForExit()"
    }
    foreach ($i in 1..2) {
        foreach ($name in $commands.Keys) {
            $t = Measure-Command { & $ps -NoProfile -Command $commands[$name] }
            "Windows PowerShell run ${i}, ${name}: $([int]$t.TotalMilliseconds) ms (exit $LASTEXITCODE)"
        }
    }
} finally {
    Remove-Item -LiteralPath $probe -Recurse -Force -ErrorAction SilentlyContinue
}
