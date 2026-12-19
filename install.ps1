# install.ps1 - One-line installer for codebase-memory-cli (Windows).
#
# Usage: see README.md for install instructions.
#
# Environment:
#   CBM_DOWNLOAD_URL  Override base URL for downloads (for testing)
#   CBM_ARCHIVE_DIR   Absolute path of an existing directory holding the
#                     release archive for this architecture and checksums.txt.
#                     When set, both are copied from there instead of being
#                     downloaded; every later step is unchanged. Used by the
#                     Windows setup.exe and for offline installs.
#   CBM_ARCH          Override the detected architecture (only amd64 is published;
#                     arm64 stops with an unsupported error)

$ErrorActionPreference = "Stop"

# Enforce TLS 1.2+ (older PowerShell defaults to TLS 1.0 which GitHub rejects).
#
# TLS 1.3 is added ONLY where schannel can actually negotiate it: Windows 11 and
# Server 2022 (build 20348+). On Windows 10 the enum value still exists from
# .NET Framework 4.8 onward, so the assignment succeeds and nothing warns -- but
# the handshake then fails outright with "The request was aborted: Could not
# create SSL/TLS secure channel". An unsupported protocol flag in this bitmask
# is a hard failure, not a graceful downgrade, so every Windows 10 user was
# blocked at the first download (#1856). The enum-name probe additionally keeps
# the script parsing on .NET Framework 4.7, where Tls13 is not defined at all.
$CbmProtocols = [Net.SecurityProtocolType]::Tls12
if ([Environment]::OSVersion.Version.Build -ge 20348 -and
    ([enum]::GetNames([Net.SecurityProtocolType]) -contains 'Tls13')) {
    $CbmProtocols = $CbmProtocols -bor [Net.SecurityProtocolType]::Tls13
}
[Net.ServicePointManager]::SecurityProtocol = $CbmProtocols
Add-Type -AssemblyName System.Net.Http

$Repo = "ngallodev/codebase-memory-cli"
$InstallDir = "$env:LOCALAPPDATA\Programs\codebase-memory-cli"
$BinName = "codebase-memory-cli.exe"
$WindowsArchiveNames = @(
    $BinName,
    "LICENSE",
    "install.ps1",
    "install-windows.ps1",
    "THIRD_PARTY_NOTICES.md"
)
$BaseUrl = if ($env:CBM_DOWNLOAD_URL) { $env:CBM_DOWNLOAD_URL } else { "https://github.com/$Repo/releases/latest/download" }

try { $BaseUri = [Uri]$BaseUrl } catch { $BaseUri = $null }
$AllowLoopbackHttp = (
    $BaseUri -and $BaseUri.IsAbsoluteUri -and
    $BaseUri.Scheme -eq "http" -and $BaseUri.IsLoopback -and
    [string]::IsNullOrEmpty($BaseUri.UserInfo)
)
if (-not $BaseUri -or -not $BaseUri.IsAbsoluteUri -or
    ($BaseUri.Scheme -ne "https" -and -not $AllowLoopbackHttp) -or
    -not [string]::IsNullOrEmpty($BaseUri.UserInfo)) {
    Write-Host "error: refusing non-HTTPS download URL: $BaseUrl" -ForegroundColor Red
    exit 1
}

function Invoke-CbmDownload {
    param([Parameter(Mandatory=$true)][string]$Url,
          [Parameter(Mandatory=$true)][string]$OutFile)

    $current = [Uri]$Url
    $handler = New-Object System.Net.Http.HttpClientHandler
    $handler.AllowAutoRedirect = $false
    $client = New-Object -TypeName System.Net.Http.HttpClient -ArgumentList $handler
    $client.Timeout = [TimeSpan]::FromMinutes(10)
    try {
        for ($redirects = 0; $redirects -le 5; $redirects++) {
            $allowed = $current.IsAbsoluteUri -and
                [string]::IsNullOrEmpty($current.UserInfo) -and
                ($current.Scheme -eq "https" -or
                 ($AllowLoopbackHttp -and $current.Scheme -eq "http" -and
                  $current.IsLoopback))
            if (-not $allowed) {
                throw "download redirect escaped the allowed transport: $current"
            }
            $response = $client.GetAsync(
                $current, [System.Net.Http.HttpCompletionOption]::ResponseHeadersRead
            ).GetAwaiter().GetResult()
            try {
                $status = [int]$response.StatusCode
                if ($status -in @(301, 302, 303, 307, 308)) {
                    if ($redirects -eq 5 -or -not $response.Headers.Location) {
                        throw "invalid or excessive download redirect from $current"
                    }
                    $current = [Uri]::new($current, $response.Headers.Location)
                    continue
                }
                if (-not $response.IsSuccessStatusCode) {
                    throw "HTTP $status for $current"
                }
                $input = $response.Content.ReadAsStreamAsync().GetAwaiter().GetResult()
                try {
                    $output = [System.IO.File]::Open(
                        $OutFile, [System.IO.FileMode]::Create,
                        [System.IO.FileAccess]::Write,
                        [System.IO.FileShare]::None)
                    try { $input.CopyTo($output) } finally { $output.Dispose() }
                } finally { $input.Dispose() }
                return
            } finally { $response.Dispose() }
        }
        throw "too many download redirects"
    } finally {
        $client.Dispose()
        $handler.Dispose()
    }
}

$SkipConfig = $false
foreach ($arg in $args) {
    if ($arg -eq "--skip-config") { $SkipConfig = $true }
    if ($arg -like "--dir=*") { $InstallDir = $arg.Substring(6) }
}

# Detect the OS architecture. RuntimeInformation.OSArchitecture reports the real
# OS arch (Arm64) even from an x64 process running under emulation on ARM64 --
# unlike $env:PROCESSOR_ARCHITECTURE, which reports the emulated "AMD64", and
# PROCESSOR_ARCHITEW6432, which is unset for 64-bit emulated processes. Fall back
# to the env vars only if the .NET API is somehow unavailable.
if ($env:CBM_ARCH) {
    # Explicit override wins - used by CI/tests, and an escape hatch under x64
    # emulation on ARM64 where no in-process detection is reliable.
    $Arch = $env:CBM_ARCH
} else {
    try {
        $osArch = [System.Runtime.InteropServices.RuntimeInformation]::OSArchitecture
        $Arch = if ($osArch -eq 'Arm64') { "arm64" } else { "amd64" }
    } catch {
        if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64" -or $env:PROCESSOR_ARCHITEW6432 -eq "ARM64") {
            $Arch = "arm64"
        } else {
            $Arch = "amd64"
        }
    }
}

# No prebuilt arm64 binary is published, and the amd64 binary is not offered to
# ARM64 machines under emulation either. Stop before anything is downloaded.
if ($Arch -eq "arm64") {
    Write-Host "error: unsupported platform: no prebuilt arm64 binary is published for Windows. Build from source: https://github.com/$Repo#build-from-source" -ForegroundColor Red
    exit 1
}

Write-Host "codebase-memory-cli installer (Windows)"
Write-Host "  arch:    $Arch"
Write-Host "  target:  $InstallDir\$BinName"
Write-Host ""

# Reserve a temporary path that no other process can already own.
#
# The staging directory used to be "cbm-install-<Get-Random>" created with
# -Force. Get-Random is seeded per process and its space is small, and -Force
# ADOPTS a directory that already exists -- so a directory planted at a guessed
# name became the installer's staging area, ahead of the owner-only DACL that
# is applied below. GUID names plus -ErrorAction Stop mean a collision is a
# retry, never an adoption. The same rule applies to the installer's own
# sibling temp file: "<dest>.new" was a fixed path in the install directory,
# reservable by anyone who could write there first. FileMode.CreateNew with
# FileShare.None reserves an unguessable sibling atomically instead.
function New-CbmExclusiveSiblingTemp {
    param([Parameter(Mandatory=$true)][string]$Destination)

    $directory = [System.IO.Path]::GetDirectoryName($Destination)
    $leaf = [System.IO.Path]::GetFileName($Destination)
    for ($attempt = 0; $attempt -lt 32; $attempt++) {
        $random = [System.IO.Path]::GetRandomFileName()
        $candidate = Join-Path $directory ".$leaf.tmp-$random"
        try {
            $reservation = [System.IO.File]::Open(
                $candidate,
                [System.IO.FileMode]::CreateNew,
                [System.IO.FileAccess]::Write,
                [System.IO.FileShare]::None)
            $reservation.Dispose()
            return $candidate
        } catch [System.IO.IOException] {
            # A collision belongs to another process; reserve a fresh sibling.
        }
    }
    throw "could not reserve an exclusive temporary sibling for $Destination"
}

function New-CbmExclusiveTempDirectory {
    param([Parameter(Mandatory=$true)][string]$ParentDirectory)

    for ($attempt = 0; $attempt -lt 32; $attempt++) {
        $candidate = Join-Path $ParentDirectory (
            "cbm-install-" + [guid]::NewGuid().ToString("N")
        )
        try {
            New-Item -ItemType Directory -Path $candidate -ErrorAction Stop | Out-Null
            return $candidate
        } catch [System.IO.IOException] {
            # Never adopt or remove a colliding path owned by another process.
        }
    }
    throw "could not reserve an exclusive installer temporary directory"
}

# Local-archive mode: validate CBM_ARCHIVE_DIR before anything is created.
$LocalArchiveDir = $null
if ($env:CBM_ARCHIVE_DIR) {
    $LocalArchiveDir = $env:CBM_ARCHIVE_DIR
    if (-not [System.IO.Path]::IsPathRooted($LocalArchiveDir) -or
        -not (Test-Path -LiteralPath $LocalArchiveDir -PathType Container)) {
        Write-Host "error: CBM_ARCHIVE_DIR must be an absolute path to an existing directory: $LocalArchiveDir" -ForegroundColor Red
        exit 1
    }
    if ((Get-Item -LiteralPath $LocalArchiveDir).Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
        Write-Host "error: refusing reparse-point CBM_ARCHIVE_DIR: $LocalArchiveDir" -ForegroundColor Red
        exit 1
    }
}

# Copy one file out of CBM_ARCHIVE_DIR into the staging directory, refusing
# anything that is not a regular, non-reparse-point file.
function Copy-CbmLocalFile {
    param([Parameter(Mandatory=$true)][string]$Name,
          [Parameter(Mandatory=$true)][string]$OutFile)

    $source = Join-Path $LocalArchiveDir $Name
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        throw "$Name not found in $LocalArchiveDir"
    }
    if ((Get-Item -LiteralPath $source).Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
        throw "refusing reparse-point file: $source"
    }
    Copy-Item -LiteralPath $source -Destination $OutFile -Force -ErrorAction Stop
}

# Build download URL
$Archive = "codebase-memory-cli-windows-$Arch.zip"
$Url = "$BaseUrl/$Archive"

# Download
$TmpDir = New-CbmExclusiveTempDirectory -ParentDirectory ([System.IO.Path]::GetTempPath())

# Give the staging directory a protected owner-only DACL.
#
# Without this it inherits whatever %TEMP% carries, and the binary we are about
# to run from here validates its own directory and refuses inherited
# cross-account mutation grants. That is not a hypothetical: sandboxed clients
# leave ACEs on %TEMP% (a CodexSandboxUsers group, AppContainer SIDs, and
# orphaned SIDs from uninstalled software have all been reported), and installs
# failed with
#   activation transaction I/O failed: acl-grants-cross-account-mutation to S-1-5-21-...
# naming an ACE the installer itself inherited. See issues 1529, 1614 and 1571.
#
# cbm's own C staging already creates its directory this way; install.ps1 was
# the one path that did not, which is why redirecting TMP/TEMP worked around it.
#
# Applied after creation rather than atomically on purpose: the overload that
# takes a DirectorySecurity exists on Windows PowerShell 5.1 but not on
# PowerShell 7, and Set-Acl works on both. The directory name is unpredictable
# and nothing is written into it until the download below, so the window is not
# usefully attackable.
#
# Best-effort: a filesystem that cannot carry a DACL must not fail the install.
# If this does not take, the binary's own validation still refuses to proceed,
# which is the honest outcome rather than a silent downgrade.
try {
    $stagingAcl = New-Object System.Security.AccessControl.DirectorySecurity
    $stagingAcl.SetAccessRuleProtection($true, $false)
    $stagingOwner = ([System.Security.Principal.WindowsIdentity]::GetCurrent()).User
    $stagingAcl.SetOwner($stagingOwner)
    $stagingAcl.AddAccessRule((New-Object System.Security.AccessControl.FileSystemAccessRule(
        $stagingOwner, 'FullControl', 'ContainerInherit,ObjectInherit', 'None', 'Allow')))
    Set-Acl -Path $TmpDir -AclObject $stagingAcl -ErrorAction Stop
} catch {
    Write-Host "note: could not harden the staging directory ACL: $($_.Exception.Message)"
}

if ($LocalArchiveDir) {
    Write-Host "Using local archive $Archive from $LocalArchiveDir"
} else {
    Write-Host "Downloading $Archive..."
}
try {
    if ($LocalArchiveDir) {
        Copy-CbmLocalFile -Name $Archive -OutFile "$TmpDir\$Archive"
    } else {
        Invoke-CbmDownload -Url $Url -OutFile "$TmpDir\$Archive"
    }
} catch {
    if ($LocalArchiveDir) {
        Write-Host "error: local archive unavailable: $_" -ForegroundColor Red
    } else {
        Write-Host "error: download failed: $_" -ForegroundColor Red
    }
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
    exit 1
}


# Checksum verification is mandatory. Do not request coordinated shutdown for
# a candidate that was not positively matched to the published release digest.
$ChecksumUrl = "$BaseUrl/checksums.txt"
try {
    if ($LocalArchiveDir) {
        Copy-CbmLocalFile -Name "checksums.txt" -OutFile "$TmpDir\checksums.txt"
    } else {
        Invoke-CbmDownload -Url $ChecksumUrl -OutFile "$TmpDir\checksums.txt"
    }
    $checksumPath = "$TmpDir\checksums.txt"
    if ((Get-Item -LiteralPath $checksumPath).Length -gt 1048576) {
        throw "checksums.txt exceeds the 1 MiB safety limit"
    }
    $checksumLines = @(Get-Content -LiteralPath $checksumPath | Where-Object {
        $parts = $_ -split '\s+'
        $parts.Count -ge 2 -and $parts[1].TrimStart('*') -eq $Archive
    })
    if ($checksumLines.Count -eq 0) {
        throw "no digest for $Archive in checksums.txt"
    }
    $expected = $null
    foreach ($checksumLine in $checksumLines) {
        $digest = (($checksumLine -split '\s+')[0]).ToLower()
        if ($digest -notmatch '^[0-9a-f]{64}$') {
            throw "invalid SHA-256 digest for $Archive"
        }
        if ($null -ne $expected -and $expected -ne $digest) {
            throw "conflicting SHA-256 digests for $Archive"
        }
        $expected = $digest
    }
    $actual = (Get-FileHash -Path "$TmpDir\$Archive" -Algorithm SHA256).Hash.ToLower()
    if ($expected -ne $actual) {
        throw "CHECKSUM MISMATCH (expected $expected, actual $actual)"
    }
    Write-Host "Checksum verified."
} catch {
    Write-Host "error: checksum verification failed: $_" -ForegroundColor Red
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
    exit 1
}

# Validate the zip namespace before extraction. Windows paths are
# case-insensitive, so two entries that differ only in case are ambiguous and
# must never be allowed to overwrite each other. The official four entries are
# required at the archive root with their exact release names.
#
# Two failure classes are reported differently (both still exit 1; nothing is
# relaxed). An unsafe entry path or a duplicate/case-conflicting entry is a
# hostile archive shape. A well-formed archive whose root file SET differs from
# $WindowsArchiveNames already passed checksum verification above, so it is
# the published artifact for $BaseUrl -- the usual cause is this script being
# newer or older than that release (e.g. install.ps1 run from main ahead of
# the latest release, #1218). Calling that "unsafe" sends the user hunting for
# tampering that is not there. Every entry is screened for the hostile class
# BEFORE any layout verdict, so a bad path can never hide behind a layout
# message just because an unexpected entry happened to come first.
$LayoutMismatch = $false
try {
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zip = [System.IO.Compression.ZipFile]::OpenRead("$TmpDir\$Archive")
    try {
        $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
        $archiveCounts = @{}
        foreach ($archiveName in $WindowsArchiveNames) { $archiveCounts[$archiveName] = 0 }
        $layoutProblem = $null
        foreach ($entry in $zip.Entries) {
            $entryName = $entry.FullName.Replace('\', '/')
            $isDirectory = $entryName.EndsWith('/')
            $pathForSegments = if ($isDirectory) { $entryName.TrimEnd('/') } else { $entryName }
            $segments = @($pathForSegments.Split('/'))
            if ([string]::IsNullOrEmpty($pathForSegments) -or
                $entryName.StartsWith('/') -or
                $entryName.Contains(':') -or
                $segments -contains '' -or
                $segments -contains '.' -or
                $segments -contains '..' -or
                @($segments | Where-Object { $_.EndsWith('.') -or $_.EndsWith(' ') }).Count -gt 0) {
                throw "unsafe zip entry path: $($entry.FullName)"
            }
            if (-not $seen.Add($pathForSegments)) {
                throw "duplicate or case-conflicting zip entry: $($entry.FullName)"
            }
            if (-not ($WindowsArchiveNames -ccontains $entryName) -or $isDirectory) {
                if ($null -eq $layoutProblem) {
                    $layoutProblem = "archive contains an unexpected root entry: $($entry.FullName)"
                }
                continue
            }
            $archiveCounts[$entryName] = $archiveCounts[$entryName] + 1
        }
        # Every entry passed the hostile-shape checks; only now judge the layout.
        $LayoutMismatch = $true
        if ($null -ne $layoutProblem) { throw $layoutProblem }
        foreach ($archiveName in $WindowsArchiveNames) {
            if ($archiveCounts[$archiveName] -ne 1) {
                throw "archive must contain exactly one $archiveName"
            }
        }
        if ($seen.Count -ne $WindowsArchiveNames.Count) {
            throw "archive does not match the exact Windows release allowlist"
        }
        $LayoutMismatch = $false
    } finally {
        $zip.Dispose()
    }
} catch {
    if ($LayoutMismatch) {
        Write-Host "error: release archive layout does not match this installer: $_" -ForegroundColor Red
        Write-Host "  The archive matched the checksum published with it at $BaseUrl, so it is"
        Write-Host "  the genuine release artifact, built for a different installer version."
        Write-Host "  This installer expects: $($WindowsArchiveNames -join ', ')"
        Write-Host "  Fix: run the install.ps1 shipped inside that same release archive, or"
        Write-Host "  re-run this script after the next release is published."
    } else {
        Write-Host "error: unsafe release archive: $_" -ForegroundColor Red
    }
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
    exit 1
}

# Extract the validated bundle. Windows ships ONE binary, exactly like Linux
# and macOS; this script is what replaces it, because a running executable
# cannot replace itself on Windows. Re-running this script IS the update.
Write-Host "Extracting..."
Expand-Archive -Path "$TmpDir\$Archive" -DestinationPath $TmpDir -Force

$DownloadedBinary = Join-Path $TmpDir $BinName
if (-not (Test-Path -LiteralPath $DownloadedBinary -PathType Leaf)) {
    Write-Host "error: $BinName not found after extraction" -ForegroundColor Red
    Remove-Item -Recurse -Force $TmpDir
    exit 1
}
$binaryItem = Get-Item -LiteralPath $DownloadedBinary
if ($binaryItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
    Write-Host "error: refusing reparse-point executable in release archive" -ForegroundColor Red
    Remove-Item -Recurse -Force $TmpDir
    exit 1
}

# Prove the downloaded binary runs before touching an existing installation.
# PS 5.1 wraps redirected native stderr into ErrorRecords, so under the global
# ErrorActionPreference=Stop a HEALTHY binary that prints one warning while
# exiting 0 becomes a terminating error here. Relax to Continue for the probe
# only; failure detection stays on $LASTEXITCODE, and the pre-seed guarantees
# a binary that fails to START (stale $LASTEXITCODE from an earlier native
# call) can never read as success.
try {
    $ProbeEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = "Continue"
        $global:LASTEXITCODE = 1
        $candidateVersion = & $DownloadedBinary --version 2>&1
    } finally {
        $ErrorActionPreference = $ProbeEap
    }
    if ($LASTEXITCODE -ne 0) { throw "candidate exited with $LASTEXITCODE" }
    Write-Host "Verified candidate: $candidateVersion"
} catch {
    Write-Host "error: downloaded binary failed to run: $_" -ForegroundColor Red
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
    exit 1
}

$Dest = Join-Path $InstallDir $BinName

$retired = $null
$ActivationSucceeded = $false
try {
    # Retire the running installation before replacing it. Windows keeps an image
    # lock on a running .exe: the file cannot be overwritten, but it CAN be renamed
    # out of the way, which is what makes an in-place update possible from here.
    if (Test-Path -LiteralPath $Dest -PathType Leaf) {
        try { & $Dest daemon stop 2>&1 | Out-Null } catch { }
        $retired = "$Dest.retired-$([Guid]::NewGuid().ToString('N'))"
        $renamed = $false
        foreach ($attempt in 1..10) {
            try { Move-Item -LiteralPath $Dest -Destination $retired -ErrorAction Stop; $renamed = $true; break }
            catch { Start-Sleep -Milliseconds 500 }
        }
        if (-not $renamed) {
            Write-Host "error: could not retire the existing $BinName - close all running" -ForegroundColor Red
            Write-Host "       codebase-memory-cli sessions and coding agents, then re-run." -ForegroundColor Red
            Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
            exit 1
        }
        # Keep the old image until activation and the installed-binary probe succeed.
    }

    $InstallArgs = @("install", "-y", "--force", "--dir=$InstallDir")
    if ($SkipConfig) { $InstallArgs += "--skip-config" }
    & $DownloadedBinary @InstallArgs
    if ($LASTEXITCODE -ne 0) {
        Write-Host "error: installation failed (exit code $LASTEXITCODE)" -ForegroundColor Red
        Write-Host "hint: if the error is a permission refusal, set CBM_CACHE_DIR and CBM_RUNTIME_DIR to owner-private directories and re-run (docs/CONFIGURATION.md, 'Windows: permission refusal')." -ForegroundColor Yellow
        Write-Host "hint: if the refused path is the install directory, re-run with --dir=<owner-private path>; CBM_CACHE_DIR and CBM_RUNTIME_DIR do not change the install directory." -ForegroundColor Yellow
        Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
        exit 1
    }

    # Place the installer beside the binary so `update` points at a local file
    # rather than a URL, and so the next update runs THIS release's installer.
    #
    # Sourced from the archive we just checksum-verified, and published by rename
    # rather than written over the live path. PowerShell parses a script fully
    # before executing it, so self-overwrite is less hazardous here than it is for
    # bash -- but rename costs nothing and keeps both platforms on one rule.
    # Best effort: a failure here still leaves a working install.
    $DownloadedInstaller = Join-Path $TmpDir "install.ps1"
    if (Test-Path -LiteralPath $DownloadedInstaller -PathType Leaf) {
        $InstallerDest = Join-Path $InstallDir "install.ps1"
        # Reserved inside the try: failing to reserve a sibling is a best-effort
        # miss like any other step here, not a reason to abort a finished install.
        $InstallerTmp = $null
        try {
            $InstallerTmp = New-CbmExclusiveSiblingTemp -Destination $InstallerDest
            Copy-Item -LiteralPath $DownloadedInstaller -Destination $InstallerTmp -Force -ErrorAction Stop
            Move-Item -LiteralPath $InstallerTmp -Destination $InstallerDest -Force -ErrorAction Stop
            Write-Host "Installed updater -> $InstallerDest"
        } catch {
            if ($InstallerTmp) {
                Remove-Item -LiteralPath $InstallerTmp -Force -ErrorAction SilentlyContinue
            }
            Write-Host "note: could not place install.ps1 in $InstallDir (update will explain where to find it)"
        }
    }

    # Verify
    # Same PS 5.1 stderr-wrapping guard as the candidate probe above; the pre-seed
    # matters MOST here, because prior successful native calls leave a stale
    # $LASTEXITCODE=0 that a start-failure would otherwise inherit.
    try {
        $ProbeEap = $ErrorActionPreference
        try {
            $ErrorActionPreference = "Continue"
            $global:LASTEXITCODE = 1
            $ver = & $Dest --version 2>&1
        } finally {
            $ErrorActionPreference = $ProbeEap
        }
        if ($LASTEXITCODE -ne 0) { throw "installed binary exited with $LASTEXITCODE" }
        Write-Host "Installed: $ver"
    } catch {
        Write-Host "error: installed binary failed to run" -ForegroundColor Red
        Remove-Item -Recurse -Force $TmpDir
        exit 1
    }

    $ActivationSucceeded = $true
} finally {
    if (-not $ActivationSucceeded -and $retired -and
        (Test-Path -LiteralPath $retired -PathType Leaf)) {
        if (-not (Test-Path -LiteralPath $Dest)) {
            try {
                Move-Item -LiteralPath $retired -Destination $Dest -ErrorAction Stop
            } catch {
                Write-Host "error: could not restore $Dest; previous binary retained at $retired : $_" -ForegroundColor Red
            }
        } else {
            # The inner activation may deliberately retain a published candidate
            # after partial config/PATH changes. Do not override that decision or
            # overwrite an unexpected path entry outside its activation lease.
            Write-Host "note: keeping the published executable; previous binary retained at $retired"
        }
    }
}
# Retired images are disposable only after the replacement has been verified.
Get-ChildItem -LiteralPath $InstallDir -Filter "$BinName.retired-*" -ErrorAction SilentlyContinue |
    ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue }

# Agent configuration was included in the candidate-owned activation window.
if ($SkipConfig) {
    Write-Host ""
    Write-Host "Skipping agent configuration (--skip-config)"
}

# The verified candidate persisted the current-user PATH while holding the
# coordinated activation lease. Do not perform a second registry mutation here
# after running sessions have been allowed to restart.

# Cleanup
Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue

Write-Host ""
Write-Host "Done! Restart your terminal and coding agent to start using codebase-memory-cli."
