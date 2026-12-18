<#
.SYNOPSIS
Provision a Windows x64 machine as the Jenkins agent for the release rehearsal
(Jenkinsfile.release).

.DESCRIPTION
Run ONCE from an elevated PowerShell. Safe to re-run: every step checks first.

  1. winget: Temurin JDK 21 (runs agent.jar), MSYS2, PowerShell 7 (the
     workflows call `pwsh`), Node.js LTS (the UI build; GitHub uses Node 22).
     Git for Windows is NOT installed: the source reaches the agent by Jenkins
     stash/unstash, never by git.
  2. MSYS2 first-time init, system update, and the CLANG64 package set that
     _build.yml (build-windows), _soak.yml (soak-quick-windows), _smoke.yml
     (smoke-windows) and _test.yml (test-windows) install, as one union.
     No clang64 curl is installed: scripts/ci/msys2-clang64-lock.txt does not
     list it and msys2-pin-clang64-toolchain.sh fails closed on unlocked
     packages; the MSYS curl serves the smoke fixture checks.
  3. agent.jar from the controller and a Scheduled Task that starts it at boot
     with -webSocket, running as a normal (non-elevated) user whether or not
     anyone is logged on. The smoke/soak/test harnesses use the user profile,
     HKCU and a per-user protected temp root; none of them needs admin, so the
     task does not run elevated and does not run as SYSTEM (SYSTEM has no
     ordinary user profile and would not exercise the same trust policy).
  4. No Microsoft Defender exclusions: the smoke leg scans the release binary.
     Nothing here turns long-path support on: the GitHub runner config does not.

The agent secret is stored in a file readable only by the task user, and
passed as `-secret @file`, so it never appears on a command line.

.PARAMETER JenkinsUrl
Controller URL, reachable from this machine.

.PARAMETER AgentName
Node name configured in Jenkins (Manage Jenkins > Nodes).

.PARAMETER Secret
The secret shown on the node's page (inbound agent).

.PARAMETER WorkDir
Agent remote root. Must match the node's "Remote root directory".

.PARAMETER TaskUser
Account the agent runs as. Default: the user running this script.

.PARAMETER TaskPassword
That account's password (SecureString). Prompted for when omitted. Needed for
"run whether user is logged on or not".

.PARAMETER SkipMsys2Update
Skip `pacman -Syuu` (package installation still runs).
#>
[CmdletBinding()]
param(
    [string]$JenkinsUrl = 'http://192.168.88.146:8080',
    [string]$AgentName = 'win-x64-01',
    [Parameter(Mandatory = $true)][string]$Secret,
    [string]$WorkDir = 'C:\jenkins',
    [string]$TaskUser = "$env:USERDOMAIN\$env:USERNAME",
    [SecureString]$TaskPassword,
    [switch]$SkipMsys2Update
)

$ErrorActionPreference = 'Stop'
$TaskName = "Jenkins agent $AgentName"
$Msys2Root = 'C:\msys64'

function Step([string]$text) { Write-Host "`n== $text" -ForegroundColor Cyan }

$principal = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Run this script from an elevated (Administrator) PowerShell.'
}
if ([Environment]::Is64BitOperatingSystem -eq $false -or $env:PROCESSOR_ARCHITECTURE -eq 'ARM64') {
    throw 'This setup targets an x64 Windows 10/11 machine (CLANG64).'
}
if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
    throw 'winget is required (App Installer from the Microsoft Store).'
}

# winget exit codes that mean the package is already installed:
# 0x8A15002B APPINSTALLER_CLI_ERROR_UPDATE_NOT_APPLICABLE (installed, no newer
# version) and 0x8A150061 APPINSTALLER_CLI_ERROR_PACKAGE_ALREADY_INSTALLED.
$WingetAlreadyInstalled = @(-1978335189, -1978335135)

function Install-WingetPackage([string]$Id, [scriptblock]$ProbeScript) {
    if (& $ProbeScript) { Write-Host "$Id already present"; return }
    winget install --id $Id --exact --silent --accept-package-agreements --accept-source-agreements
    if ($WingetAlreadyInstalled -contains $LASTEXITCODE) {
        Write-Host "$Id already installed (winget exit $LASTEXITCODE)"
        return
    }
    if ($LASTEXITCODE -ne 0) { throw "winget install $Id failed (exit $LASTEXITCODE)" }
}

# Locate a tool by its default install path first, then wherever PATH finds it
# (a Microsoft Store or per-user install lives elsewhere). Returns the full
# path of the executable, or $null.
function Find-Tool([string]$DefaultPath, [string]$Command) {
    if (Test-Path $DefaultPath) { return $DefaultPath }
    $cmd = Get-Command $Command -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($cmd) { return $cmd.Source }
    return $null
}
function Find-Pwsh { Find-Tool 'C:\Program Files\PowerShell\7\pwsh.exe' 'pwsh.exe' }
function Find-Node { Find-Tool 'C:\Program Files\nodejs\node.exe' 'node.exe' }

function Find-Java {
    $found = Get-ChildItem 'C:\Program Files\Eclipse Adoptium' -Directory -Filter 'jdk-21*' -ErrorAction SilentlyContinue |
        Sort-Object Name -Descending | ForEach-Object { Join-Path $_.FullName 'bin\java.exe' } |
        Where-Object { Test-Path $_ } | Select-Object -First 1
    return $found
}

Step 'Tool installation (winget)'
Install-WingetPackage 'EclipseAdoptium.Temurin.21.JDK' { [bool](Find-Java) }
Install-WingetPackage 'MSYS2.MSYS2' { Test-Path "$Msys2Root\usr\bin\bash.exe" }
Install-WingetPackage 'Microsoft.PowerShell' { [bool](Find-Pwsh) }
Install-WingetPackage 'OpenJS.NodeJS.LTS' { [bool](Find-Node) }

$java = Find-Java
if (-not $java) { throw 'Temurin JDK 21 not found after installation.' }
if (-not (Test-Path "$Msys2Root\usr\bin\bash.exe")) { throw "MSYS2 not found at $Msys2Root." }
# A fresh install updates the machine PATH only for new processes.
$env:Path = [Environment]::GetEnvironmentVariable('Path', 'Machine') + ';' + $env:Path
$pwshExe = Find-Pwsh
if (-not $pwshExe) { throw 'PowerShell 7 (pwsh.exe) not found after installation.' }
$nodeExe = Find-Node
if (-not $nodeExe) { throw 'Node.js (node.exe) not found after installation.' }
Write-Host "pwsh: $pwshExe"
Write-Host "node: $nodeExe"

# Machine PATH: the scheduled task starts from the machine environment, and the
# CLANG64 shell inherits it (MSYS2_PATH_TYPE=inherit) to find Node.js and pwsh.
Step 'Machine PATH'
$machinePath = [Environment]::GetEnvironmentVariable('Path', 'Machine')
foreach ($dir in @((Split-Path $nodeExe -Parent), (Split-Path $pwshExe -Parent))) {
    if ((Test-Path $dir) -and ($machinePath -split ';' -notcontains $dir)) {
        $machinePath = "$machinePath;$dir"
        Write-Host "added $dir"
    }
}
[Environment]::SetEnvironmentVariable('Path', $machinePath, 'Machine')

function Invoke-Msys2([string]$Command) {
    $env:MSYSTEM = 'CLANG64'
    $env:CHERE_INVOKING = '1'
    & "$Msys2Root\usr\bin\bash.exe" -lc $Command
    if ($LASTEXITCODE -ne 0) { throw "MSYS2 command failed (exit $LASTEXITCODE): $Command" }
}

Step 'MSYS2 first-time initialisation'
Invoke-Msys2 'exit 0'
if (-not $SkipMsys2Update) {
    # The first pass may update the runtime and end the shell; the second pass
    # finishes the rest. msys2-pin-clang64-toolchain.sh later pins CLANG64 to
    # the locked LLVM/mingw-w64 set, so newer packages here are corrected there.
    try { Invoke-Msys2 'pacman -Syuu --noconfirm' } catch { Write-Host "first pass ended: $_" }
    Invoke-Msys2 'pacman -Syuu --noconfirm'
}

Step 'MSYS2 CLANG64 package set'
# build-windows: clang llvm-tools zlib make python unzip zip
# soak-quick-windows: clang zlib python make git coreutils unzip
# smoke-windows: python curl unzip zip coreutils (curl: MSYS build, see .DESCRIPTION)
# test-windows: clang compiler-rt zlib python ccache make git zip
$packages = @(
    'mingw-w64-clang-x86_64-clang',
    'mingw-w64-clang-x86_64-llvm-tools',
    'mingw-w64-clang-x86_64-compiler-rt',
    'mingw-w64-clang-x86_64-zlib',
    'mingw-w64-clang-x86_64-python',
    'mingw-w64-clang-x86_64-ccache',
    'make', 'git', 'zip', 'unzip', 'coreutils', 'curl'
)
Invoke-Msys2 ("pacman -S --needed --noconfirm " + ($packages -join ' '))

Step 'Work directory and agent.jar'
New-Item -ItemType Directory -Path $WorkDir -Force | Out-Null
$agentJar = Join-Path $WorkDir 'agent.jar'
$secretFile = Join-Path $WorkDir 'agent-secret.txt'
Invoke-WebRequest -UseBasicParsing -Uri "$JenkinsUrl/jnlpJars/agent.jar" -OutFile "$agentJar.new"
Move-Item -Force "$agentJar.new" $agentJar
# Secret file: only the task user (and Administrators/SYSTEM) may read it.
if (-not (Test-Path $secretFile)) { New-Item -ItemType File -Path $secretFile -Force | Out-Null }
& icacls $secretFile /inheritance:r /grant:r "${TaskUser}:(R)" 'BUILTIN\Administrators:(F)' 'NT AUTHORITY\SYSTEM:(F)' | Out-Null
if ($LASTEXITCODE -ne 0) { throw "icacls failed to restrict $secretFile (exit $LASTEXITCODE)" }
Set-Content -Path $secretFile -Value $Secret -NoNewline -Encoding ASCII
& icacls $WorkDir /grant "${TaskUser}:(OI)(CI)M" | Out-Null

Step 'Scheduled task'
if (-not $TaskPassword) {
    $TaskPassword = Read-Host -AsSecureString -Prompt "Password for $TaskUser (needed to run while logged off)"
}
$plain = [Runtime.InteropServices.Marshal]::PtrToStringBSTR([Runtime.InteropServices.Marshal]::SecureStringToBSTR($TaskPassword))
if (Get-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue) {
    Stop-ScheduledTask -TaskName $TaskName -ErrorAction SilentlyContinue
    Unregister-ScheduledTask -TaskName $TaskName -Confirm:$false
}
# Stop an agent started by hand or by an earlier version of this task.
Get-CimInstance Win32_Process -Filter "Name = 'java.exe'" |
    Where-Object { $_.CommandLine -like '*agent.jar*' } |
    ForEach-Object { Stop-Process -Id $_.ProcessId -Force }

$arguments = "-jar `"$agentJar`" -url $JenkinsUrl -secret @`"$secretFile`" -name $AgentName -webSocket -workDir `"$WorkDir`""
$action = New-ScheduledTaskAction -Execute $java -Argument $arguments -WorkingDirectory $WorkDir
$trigger = New-ScheduledTaskTrigger -AtStartup
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries `
    -StartWhenAvailable -ExecutionTimeLimit ([TimeSpan]::Zero) `
    -RestartCount 999 -RestartInterval (New-TimeSpan -Minutes 1)
# -User/-Password registers the task as "run whether user is logged on or not";
# RunLevel Limited: the harnesses do not need an elevated token.
Register-ScheduledTask -TaskName $TaskName -Action $action -Trigger $trigger -Settings $settings `
    -User $TaskUser -Password $plain -RunLevel Limited | Out-Null
$plain = $null
Start-ScheduledTask -TaskName $TaskName

Step 'Verification'
Start-Sleep -Seconds 10
$state = (Get-ScheduledTask -TaskName $TaskName).State
$defender = Get-MpComputerStatus -ErrorAction SilentlyContinue
Write-Host @"

Java            : $java
MSYS2           : $Msys2Root
Scheduled task  : $TaskName ($state)
Agent work dir  : $WorkDir
Defender RTP    : $(if ($defender) { $defender.RealTimeProtectionEnabled } else { 'unknown' })
PowerShell 7    : $pwshExe
Node.js         : $nodeExe $(& $nodeExe --version)

Checklist
  [ ] Jenkins > Manage Jenkins > Nodes > $AgentName shows the node ONLINE
      (it can take up to a minute after the task starts).
  [ ] Node labels include: windows-msys2-clang64   (executors: 2)
  [ ] Remote root directory is $WorkDir
  [ ] In a CLANG64 shell: clang --version, python3 --version, node --version,
      llvm-strip --version, unzip -v, curl --version all run.
  [ ] Windows Defender real-time protection is ON and has NO exclusions for
      $WorkDir (the smoke leg scans the release binary).
  [ ] Node.js major version is 22 (GitHub builds the UI with Node 22); if
      winget's LTS is newer, install Node 22 instead and keep it first on PATH.
  [ ] Reboot once and confirm the node comes back ONLINE without logging in.
"@
