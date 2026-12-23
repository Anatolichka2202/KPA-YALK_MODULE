[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Archive,
    [Parameter(Mandatory)][string]$Scratch,
    [string]$Setup,
    [string]$ReinstallSetup,
    [switch]$CheckLauncherTransaction,
    [switch]$CheckDiscovery,
    [switch]$CheckFaults
)
$ErrorActionPreference = 'Stop'
$archivePath = (Resolve-Path -LiteralPath $Archive).ProviderPath
$qa = [IO.Path]::GetFullPath($Scratch)
if (Test-Path -LiteralPath $qa) { throw 'Scratch must be a new directory.' }
[void][IO.Directory]::CreateDirectory($qa)
$root = Join-Path $qa 'БРП установлено'
$data = Join-Path $qa 'Данные БРП'
$silent = @('/VERYSILENT','/SUPPRESSMSGBOXES','/NORESTART','/SP-')
$uninstaller = $null
if ($Setup) {
    $setupPath = (Resolve-Path -LiteralPath $Setup).ProviderPath
    $existing = Get-ItemProperty -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\{633CB19C-47A3-4CA3-899F-581AF30516A4}_is1' -ErrorAction SilentlyContinue
    if ($existing -or (Test-Path -LiteralPath (Join-Path ([Environment]::GetFolderPath('Programs')) 'БРП'))) {
        throw 'A BRP installation exists. Use a disposable user.'
    }
    $options = $silent + @(('/DIR="' + $root + '"'),('/BRPDATA="' + $data + '"'))
    $process = Start-Process -FilePath $setupPath -ArgumentList $options -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode) { throw "Setup failed: $($process.ExitCode)" }
    $uninstaller = Get-ChildItem -LiteralPath $root -File -Filter 'unins*.exe' | Select-Object -First 1
} else {
    Expand-Archive -LiteralPath $archivePath -DestinationPath $qa
    Move-Item -LiteralPath (Join-Path $qa 'BRP') -Destination $root
}

$updater = Join-Path $root 'runtime/brp_update.exe'
$marker = Join-Path $root '.brp-active'
$key = [Security.Cryptography.RSACng]::new(2048)
$request = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
    'CN=BRP Native Update QA', $key, [Security.Cryptography.HashAlgorithmName]::SHA256,
    [Security.Cryptography.RSASignaturePadding]::Pkcs1)
$now = [DateTimeOffset]::UtcNow
$cert = $request.CreateSelfSigned($now.AddMinutes(-1), $now.AddHours(2))
$sha = [Security.Cryptography.SHA256]::Create()
$pin = [BitConverter]::ToString($sha.ComputeHash($cert.RawData)).Replace('-', '')
$stableRevision = '1' * 40

function Make-Feed([string]$Name, [string]$Revision, [string]$Channel, [int]$Sequence, [switch]$Broken) {
    $feed = Join-Path $qa $Name
    Expand-Archive -LiteralPath $archivePath -DestinationPath $feed
    $metadata = Join-Path $feed 'BRP/.brp/build.json'
    $build = Get-Content -LiteralPath $metadata -Raw | ConvertFrom-Json
    $build.revision = $Revision
    [IO.File]::WriteAllText($metadata, ($build | ConvertTo-Json))
    if ($CheckLauncherTransaction) {
        foreach ($exe in @('brp_tu.exe','brp_debug.exe')) {
            $entry = [IO.File]::Open((Join-Path $feed "BRP/$exe"), 'Append')
            try {
                $bytes = [Text.Encoding]::ASCII.GetBytes($Revision)
                $entry.Write($bytes, 0, $bytes.Length)
            } finally { $entry.Dispose() }
        }
    }
    if ($Broken) {
        $brokenFile = Join-Path $feed 'BRP/runtime/brp_tu.exe'
        [IO.File]::WriteAllBytes($brokenFile, [byte[]](0,1,2))
    }
    $archive = Join-Path $feed 'BRP-Update-x64.zip'
    Push-Location -LiteralPath $feed
    try {
        cmake -E tar cf $archive --format=zip -- BRP
        if ($LASTEXITCODE) { throw 'Cannot package the test feed.' }
    } finally { Pop-Location }
    $extra = @{}
    if ($Channel -eq 'experimental') { $extra.BaseStableRevision = $stableRevision }
    return (& (Join-Path $PSScriptRoot '../release/Sign-BrpUpdate.ps1') -Archive $archive -BuildMetadata $metadata -Channel $Channel -Sequence $Sequence -Certificate $cert @extra)
}

function Update([string]$Manifest, [string]$Channel, [string]$ErrorText) {
    $output = & $updater apply --package $root --manifest $Manifest --channel $Channel --pin $pin 2>&1
    $code = $LASTEXITCODE
    if (($ErrorText -and ($code -eq 0 -or ($output -join ' ') -notlike "*$ErrorText*")) -or
        (-not $ErrorText -and $code -ne 0)) { throw "Unexpected update outcome $code $output" }
    $output | ForEach-Object { $_.ToString() }
}

function Active() { return [IO.File]::ReadAllLines($marker)[0] }
function VersionData([string]$Id) {
    $parent = if ($Setup) { $data } else { $root }
    return (Join-Path $parent ".brp-versions/$Id/data")
}
function Switch-To([string]$Command, [string]$Expected) {
    & $updater $Command --package $root
    if ($LASTEXITCODE -or (Active) -ne $Expected) { throw "Unexpected rollback target for $Command." }
}

function LauncherHashes() {
    return ((Get-FileHash -LiteralPath (Join-Path $root 'brp_tu.exe'),(Join-Path $root 'brp_debug.exe')).Hash -join ',')
}

function Verify-Maintenance([string]$Label, [string[]]$Files) {
    if (-not $ReinstallSetup) { return }
    $expected = foreach ($file in $Files) { (Get-FileHash -LiteralPath $file).Hash }
    $installer = (Resolve-Path -LiteralPath $ReinstallSetup).ProviderPath
    $log = Join-Path $qa "maintenance-$Label.log"
    $options = $silent + @(('/DIR="' + $root + '"'), ('/LOG="' + $log + '"'))
    $process = Start-Process -FilePath $installer -ArgumentList $options -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode) { throw "Maintenance installer failed: $($process.ExitCode). See $log" }
    $actual = foreach ($file in $Files) { (Get-FileHash -LiteralPath $file).Hash }
    if (($actual -join ',') -ne ($expected -join ',')) { throw "Maintenance changed preserved state: $Label" }
    "Maintenance checked: $Label"
}

try {
    if ($ReinstallSetup -and -not $Setup) { throw 'Maintenance regression requires an initial Setup.' }
    if ($ReinstallSetup) {
        Verify-Maintenance baseline @((Join-Path $data 'data/stand_brp.yaml'), (Join-Path $data 'data/parameters.db'))
    }
    $stable = Make-Feed 'S' $stableRevision stable 1
    $e1 = Make-Feed 'E1' ('2' * 40) experimental 1
    $e2 = Make-Feed 'E2' ('3' * 40) experimental 2
    $s2 = Make-Feed 'S2' ('4' * 40) stable 2
    $broken = Make-Feed 'broken' ('5' * 40) experimental 3 -Broken
    [void][IO.Directory]::CreateDirectory((Join-Path $root '.brp-work-ABC123'))
    Update $e1 experimental 'verified matching Stable'
    if (Test-Path -LiteralPath $marker) { throw 'Experimental was installed without a Stable anchor.' }
    Update $stable stable
    $s = Active
    $stableProfile = Join-Path (VersionData $s) 'stand_brp.yaml'
    Add-Content -LiteralPath $stableProfile -Encoding utf8 -Value '# retained Stable content'
    $sHash = (Get-FileHash -LiteralPath $stableProfile).Hash
    $db = Join-Path (VersionData $s) 'parameters.db'
    python -c "import sqlite3,sys; c=sqlite3.connect(sys.argv[1]); c.execute('create table qa_stable(value text)'); c.execute('insert into qa_stable values(?)',('stable data',)); c.commit()" $db
    if ($LASTEXITCODE) { throw 'Cannot create database fixture.' }
    $dbHash = (Get-FileHash -LiteralPath $db).Hash
    Verify-Maintenance stable-active @($marker, $stableProfile, $db,
        (Join-Path $root ".brp-versions/$s/brp_tu.exe"), (Join-Path $root 'runtime/brp_tu.exe'))
    $sLaunchers = LauncherHashes
    if ($CheckLauncherTransaction) {
        foreach ($path in @((Join-Path $root 'brp_debug.exe'), $marker)) {
            $lockedFile = [IO.File]::Open($path, 'Open', 'Read', 'Read')
            try { Update $e1 experimental 'Cannot write' }
            finally { $lockedFile.Dispose() }
            if ((Active) -ne $s -or (LauncherHashes) -ne $sLaunchers -or
                (Test-Path -LiteralPath (Join-Path $root '.brp-launcher-txn'))) {
                throw 'Failed activation left mixed launchers or changed the selected runtime.'
            }
        }
        $backup = Join-Path $root '.brp-launcher-backup'
        [void][IO.Directory]::CreateDirectory($backup)
        foreach ($exe in @('brp_tu.exe','brp_debug.exe')) {
            Copy-Item -LiteralPath (Join-Path $root $exe) -Destination $backup
        }
        [IO.File]::WriteAllText((Join-Path $root '.brp-launcher-txn'), ('f' * 32))
        $replaced = Join-Path (Split-Path -LiteralPath $e1) 'BRP/brp_tu.exe'
        Copy-Item -LiteralPath $replaced -Destination (Join-Path $root 'brp_tu.exe') -Force
        & $updater repair --package $root
        if ($LASTEXITCODE -or (Active) -ne $s -or (LauncherHashes) -ne $sLaunchers) {
            throw 'Interrupted launcher replacement was not repaired.'
        }
        'Launcher transaction passed: second EXE lock, marker lock and simulated interrupted replacement.'
    }
    Update $e1 experimental
    $first = Active
    $e1Launchers = LauncherHashes
    $listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
    $listener.Start()
    $port = $listener.LocalEndpoint.Port
    $listener.Stop()
    $python = (Get-Command python.exe).Source
    $server = Start-Process -FilePath $python -ArgumentList @('-m','http.server',"$port",'--bind','127.0.0.1') -WorkingDirectory $qa -PassThru -WindowStyle Hidden
    $url = "http://127.0.0.1:$port/E2/manifest.json"
    try {
        $ready = $false
        for ($attempt = 0; $attempt -lt 20 -and -not $ready; $attempt++) {
            try { $ready = (Invoke-WebRequest -Uri $url -TimeoutSec 2).StatusCode -eq 200 }
            catch { Start-Sleep -Milliseconds 100 }
        }
        if (-not $ready) { throw 'Local fixture server did not start.' }
        if ($CheckDiscovery) {
            $release = @{draft=$false;prerelease=$true;assets=@(@{name='manifest.json';browser_download_url=$url})}
            [IO.File]::WriteAllText((Join-Path $qa 'E2/release.json'),($release | ConvertTo-Json -Depth 4))
            $feeds = Join-Path $qa 'feed-policy.json'
            $policy = @{
                experimental=@{releaseApi="http://127.0.0.1:$port/E2/release.json";pin=$pin}
                stable=@{manifest="http://127.0.0.1:$port/S/manifest.json";pin=$pin}
            }
            [IO.File]::WriteAllText($feeds,($policy | ConvertTo-Json -Depth 4))
            $stableCheck = & $updater check --package $root --feeds $feeds
            if ($LASTEXITCODE -or ($stableCheck -join ' ') -notmatch 'No newer release') { throw 'Default Stable check failed.' }
            $experimentalCheck = & $updater check --package $root --feeds $feeds --channel experimental
            if ($LASTEXITCODE -or ($experimentalCheck -join ' ') -notmatch 'experimental Full .* 2') {
                throw 'Explicit feed discovery failed.'
            }
            if ((Active) -ne $first) { throw 'Discovery changed the active version.' }
            'Feed checks verified: default Stable, explicit Experimental and no activation during check.'
        }
        Update $url experimental
    } finally {
        if (-not $server.HasExited) { Stop-Process -Id $server.Id }
        [void]$server.WaitForExit(5000)
        $server.Dispose()
    }
    $second = Active
    $e2Launchers = LauncherHashes
    if ($s -eq $first -or $s -eq $second -or $first -eq $second) { throw 'Version IDs were reused.' }
    Switch-To rollback $first
    if ($CheckLauncherTransaction -and (LauncherHashes) -ne $e1Launchers) { throw 'E1 launchers were not restored.' }
    Switch-To rollback $second
    if ($CheckLauncherTransaction -and (LauncherHashes) -ne $e2Launchers) { throw 'E2 launchers were not restored.' }
    $reports = if ($Setup) { Join-Path $data 'reports' } else { Join-Path $root 'runtime/reports' }
    [void][IO.Directory]::CreateDirectory($reports)
    $report = Join-Path $reports 'fixture-experimental.txt'
    [IO.File]::WriteAllText($report, 'report recorded under Experimental')
    Update $broken experimental 'Process did not finish'
    if ((Active) -ne $second) { throw 'Failed activation changed the working version.' }
    Update $url stable 'download failed'
    $experimentalUpdater = Join-Path $root ".brp-versions/$second/brp_update.exe"
    [IO.File]::WriteAllBytes($experimentalUpdater, [byte[]](0,1,2))
    Switch-To stable $s
    if ($CheckLauncherTransaction -and (LauncherHashes) -ne $sLaunchers) { throw 'Stable launchers were not restored.' }
    'Stable restored with a damaged Experimental updater and no release server.'
    Verify-Maintenance stable-restored @($marker, $stableProfile, $db, $report,
        (Join-Path (VersionData $second) 'stand_brp.yaml'))
    if ((Get-FileHash -LiteralPath $stableProfile).Hash -ne $sHash -or
        (Get-FileHash -LiteralPath $db).Hash -ne $dbHash -or
        -not (Test-Path -LiteralPath $report) -or
        -not (Test-Path -LiteralPath (Join-Path (VersionData $second) 'stand_brp.yaml'))) {
        throw 'Stable rollback lost data, protocol history, or Experimental data.'
    }
    if ($CheckFaults) {
        $serverScript = Join-Path $PSScriptRoot 'TruncatedReleaseServer.py'
        $portFile = Join-Path $qa 'fault-http-port.txt'
        $started = Join-Path $qa 'transfer-started'
        $python = (Get-Command python.exe).Source
        $options = @(('"' + $serverScript + '"'), ('"' + $qa + '"'), ('"' + $portFile + '"'), ('"' + $started + '"'))
        $server = Start-Process -FilePath $python -ArgumentList $options -PassThru -WindowStyle Hidden
        $interrupted = $null
        try {
            for ($i=0; $i -lt 50 -and -not (Test-Path -LiteralPath $portFile); $i++) { Start-Sleep -Milliseconds 100 }
            $port = [IO.File]::ReadAllText($portFile)
            if ($port -notmatch '^\d+$') { throw 'Fault fixture did not report its port.' }
            Update "http://127.0.0.1:$port/S2/manifest.json" stable 'download failed'
            if ((Active) -ne $s -or (Get-ChildItem -LiteralPath $root -Directory -Filter '.brp-work-*')) {
                throw 'Truncated transfer affected active state or left staging files.'
            }
            $stallUrl = "http://127.0.0.1:$port/stall/S2/manifest.json"
            $stallTimer = [Diagnostics.Stopwatch]::StartNew()
            Update $stallUrl stable 'download failed'
            $stallTimer.Stop()
            if (-not (Test-Path -LiteralPath $started) -or $stallTimer.Elapsed.TotalSeconds -lt 10 -or
                $stallTimer.Elapsed.TotalSeconds -ge 35 -or (Active) -ne $s -or
                (Get-ChildItem -LiteralPath $root -Directory -Filter '.brp-work-*')) {
                throw 'The stalled transfer did not time out safely before the server closed it.'
            }
            "Stalled transfer timed out after $($stallTimer.Elapsed.TotalSeconds) seconds."
            Remove-Item -LiteralPath $started
            $activeUpdater = Join-Path $root ".brp-versions/$s/brp_update.exe"
            $options = @('apply','--package',('"' + $root + '"'),'--manifest',$stallUrl,
                '--channel','stable','--pin',$pin)
            $interrupted = Start-Process -FilePath $activeUpdater -ArgumentList $options -PassThru -WindowStyle Hidden
            for ($i=0; $i -lt 70 -and -not (Test-Path -LiteralPath $started); $i++) { Start-Sleep -Milliseconds 100 }
            if ($interrupted.HasExited -or -not (Test-Path -LiteralPath $started)) { throw 'No in-flight release transfer to interrupt.' }
            Stop-Process -Id $interrupted.Id
            if (-not $interrupted.WaitForExit(5000) -or (Active) -ne $s -or
                -not (Get-ChildItem -LiteralPath $root -Directory -Filter '.brp-work-*')) {
                throw 'The forced updater stop did not leave the expected interrupted staging.'
            }
        } finally {
            if ($interrupted -and -not $interrupted.HasExited) { Stop-Process -Id $interrupted.Id -ErrorAction SilentlyContinue }
            if (-not $server.HasExited) { Stop-Process -Id $server.Id -ErrorAction SilentlyContinue }
        }
        $validDb = [IO.File]::ReadAllBytes($db)
        [IO.File]::WriteAllText($db, 'invalid SQLite fixture')
        try {
            Update $s2 stable 'Cannot complete'
            if ((Active) -ne $s -or (Get-ChildItem -LiteralPath $root -Directory -Filter '.brp-work-*')) {
                throw 'Retry or partial migration left an inconsistent installation.'
            }
        } finally { [IO.File]::WriteAllBytes($db, $validDb) }
        'Verified truncated transfer, forced updater termination and failed partial migration.'
    }
    $source = Join-Path $root ".brp-versions/$s/brp_tu.exe"
    $launcher = Start-Process -FilePath (Join-Path $root 'brp_tu.exe') -WindowStyle Hidden -PassThru
    $child = $null
    try {
        $deadline = [datetime]::UtcNow.AddSeconds(8)
        do {
            $child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($launcher.Id)" |
                Where-Object ExecutablePath -eq $source | Select-Object -First 1
            if (-not $child) { Start-Sleep -Milliseconds 150 }
        } while (-not $child -and -not $launcher.HasExited -and [datetime]::UtcNow -lt $deadline)
        if (-not $child) { throw 'Launcher did not start the Stable runtime.' }
        Stop-Process -Id $launcher.Id
        [void]$launcher.WaitForExit(5000)
        Update $s2 stable 'BRP is running'
    } finally {
        if ($child) { Stop-Process -Id $child.ProcessId -ErrorAction SilentlyContinue }
        if (-not $launcher.HasExited) { Stop-Process -Id $launcher.Id -ErrorAction SilentlyContinue }
        $launcher.Dispose()
    }
    $runtime = Start-Process -FilePath $source -WindowStyle Hidden -PassThru
    try {
        Start-Sleep -Milliseconds 900
        if ($runtime.HasExited) { throw 'Direct runtime did not stay running.' }
        Update $s2 stable 'BRP is running'
    } finally {
        if (-not $runtime.HasExited) { Stop-Process -Id $runtime.Id }
        [void]$runtime.WaitForExit(5000)
        $runtime.Dispose()
    }
    Update $s2 stable
    if ((Active) -eq $s) { throw 'The next Stable did not activate.' }
    if (Get-ChildItem -LiteralPath $root -Directory -Filter '.brp-work-*') { throw 'Update work directories remained.' }
    if (-not (Test-Path -LiteralPath (Join-Path $(if ($Setup) { $data } else { $root }) ".brp-recovery/$second/stand_brp.yaml"))) {
        throw 'Retired Experimental user data is inaccessible.'
    }
    "Native update passed: S -> E1 -> E2 -> E1 -> E2 -> S -> S2; data, both locks and failure verified."
} finally {
    $sha.Dispose()
    $key.Dispose()
    $cert.Dispose()
    if ($uninstaller) {
        $process = Start-Process -FilePath $uninstaller.FullName -ArgumentList $silent -Wait -PassThru -WindowStyle Hidden
        if ($process.ExitCode) { throw 'Native update test uninstaller failed.' }
    }
}
