#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('stable','experimental')][string]$Channel,
    [Parameter(Mandatory)][ValidateRange(1,9007199254740991)][long]$Sequence,
    [ValidateSet('Full','TU-only')][string]$Flavor = 'Full',
    [string]$Branch = 'tu_brp_minimal',
    [string]$BaseStableRevision,
    [string]$Output,
    [switch]$IfChanged,
    [ValidateRange(0,3600)][int]$WatchInterval = 0
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..')).ProviderPath
$ci = Join-Path $root 'build/ci'
[void][IO.Directory]::CreateDirectory($ci)
if (-not $Output) { $Output = Join-Path $ci 'artifacts' }
$dist = [IO.Path]::GetFullPath($Output)
$Channel = $Channel.ToLowerInvariant()
$candidate = Join-Path $dist "updates/$Channel/$Flavor"
$record = Join-Path $candidate 'candidate.json'

function Test-CachedCandidate([string]$Revision, [long]$Number) {
    if (-not (Test-Path -LiteralPath $record -PathType Leaf)) { return $false }
    try {
        $last = Get-Content -LiteralPath $record -Raw | ConvertFrom-Json
        if ($last.revision -ne $Revision -or $last.sequence -ne $Number -or
            $last.channel -ne $Channel -or $last.flavor -ne $Flavor -or
            [string]$last.baseStableRevision -ne [string]$BaseStableRevision) { return $false }
        $suffix = if ($Flavor -eq 'TU-only') {'-TU-only'} else {''}
        $expected = @('manifest.json','manifest.json.p7s',"BRP-Update$suffix-x64.zip")
        if ($Channel -eq 'stable') { $expected += @("BRP-Setup$suffix-x64.exe","BRP-Portable$suffix-x64.zip") }
        if (@($last.assets).Count -ne $expected.Count) { return $false }
        foreach ($name in $expected) {
            $entry = @($last.assets | Where-Object name -CEQ $name)
            $file = Get-Item -LiteralPath (Join-Path $candidate $name)
            if ($entry.Count -ne 1 -or $file.PSIsContainer -or $file.Length -ne $entry[0].size -or
                (Get-FileHash -LiteralPath $file.FullName).Hash -ne $entry[0].sha256) { return $false }
        }
        return $true
    } catch { return $false }
}

if ($WatchInterval -gt 0) {
    while ($true) {
        $head = git -C $root rev-parse HEAD
        $current = git -C $root branch --show-current
        $dirty = @(git -C $root status --porcelain)
        if ($current -ceq $Branch -and -not $dirty.Count -and $head -cmatch '^[a-f0-9]{40}$') {
            try {
                $nextSequence = $Sequence
                if (Test-Path -LiteralPath $record) {
                    $last = Get-Content -LiteralPath $record -Raw | ConvertFrom-Json
                    $nextSequence = [Math]::Max($Sequence,[long]$last.sequence)
                    if ($last.revision -ne $head -or [string]$last.baseStableRevision -ne [string]$BaseStableRevision) {
                        $nextSequence = [Math]::Max($Sequence,[long]$last.sequence + 1)
                    }
                }
                if (-not (Test-CachedCandidate $head $nextSequence)) {
                    $jobOptions = @{ Channel=$Channel; Flavor=$Flavor; Branch=$Branch; Sequence=$nextSequence
                        BaseStableRevision=$BaseStableRevision; Output=$dist; IfChanged=$true }
                    & $PSCommandPath @jobOptions
                }
            } catch { Write-Warning $_.Exception.Message }
        }
        Start-Sleep -Seconds $WatchInterval
    }
}

$lock = [IO.File]::Open((Join-Path $ci 'release.lock'),'OpenOrCreate','ReadWrite','None')

function Invoke-Tool([string]$Exe, [string[]]$Arguments) {
    & $Exe @Arguments
    if ($LASTEXITCODE) { throw "$Exe failed (exit $LASTEXITCODE)." }
}

function Read-Revision {
    $actualBranch = git branch --show-current
    if ($LASTEXITCODE -or $actualBranch -cne $Branch) { throw "Expected branch $Branch (found $actualBranch)." }
    $changes = @(git status --porcelain)
    if ($LASTEXITCODE -or $changes.Count) { throw 'Release builds require a clean working tree.' }
    $revision = git rev-parse HEAD
    if ($LASTEXITCODE -or $revision -cnotmatch '^[a-f0-9]{40}$') { throw 'Cannot determine release revision.' }
    return $revision
}

$prior = @{
    BRP_UPDATE_CHANNEL = $env:BRP_UPDATE_CHANNEL
    BRP_UPDATE_SEQUENCE = $env:BRP_UPDATE_SEQUENCE
    BRP_BASE_STABLE_REVISION = $env:BRP_BASE_STABLE_REVISION
    TU_REPORT_DIR = $env:TU_REPORT_DIR
    TEMP = $env:TEMP
    TMP = $env:TMP
}
Push-Location -LiteralPath $root
try {
    $revision = Read-Revision
    if ($IfChanged -and (Test-CachedCandidate $revision $Sequence)) {
        "Verified unchanged candidate: $record"
        return
    }
    if ($env:BRP_SIGNER_THUMBPRINT -notmatch '^[a-fA-F0-9]{40}$' -or
        $env:BRP_PUBLISHER_SHA256 -notmatch '^[a-fA-F0-9]{64}$') {
        throw 'Set BRP_SIGNER_THUMBPRINT and BRP_PUBLISHER_SHA256 independently of the package.'
    }
    if (($Channel -eq 'experimental' -and $BaseStableRevision -cnotmatch '^[0-9a-f]{40}$') -or
        ($Channel -eq 'stable' -and $BaseStableRevision)) { throw 'Invalid Stable base revision.' }
    $env:BRP_UPDATE_CHANNEL = $Channel
    $env:BRP_UPDATE_SEQUENCE = [string]$Sequence
    $env:BRP_BASE_STABLE_REVISION = $BaseStableRevision
    $env:TU_REPORT_DIR = Join-Path $ci "test-reports-$Flavor"
    $env:TEMP = Join-Path $ci "test-tmp-$Flavor"
    $env:TMP = $env:TEMP
    [void][IO.Directory]::CreateDirectory($env:TEMP)
    $tu = if ($Flavor -eq 'TU-only') {'ON'} else {'OFF'}
    Invoke-Tool cmake @('--preset','brp-release',"-DBRP_TU_ONLY=$tu",'-DBRP_ENABLE_MB2620=ON',
        '-DBUILD_TESTING=ON',"-DBRP_DIST_DIR=$dist")
    Invoke-Tool cmake @('--build','--preset','brp-release')
    Invoke-Tool ctest @('--test-dir','build/release','--output-on-failure','--no-tests=error','--parallel','1')
    $targets = @('package_update')
    if ($Channel -eq 'stable') { $targets += @('package_installer','package_portable') }
    Invoke-Tool cmake (@('--build','--preset','brp-release','--target') + $targets)

    if ((Read-Revision) -ne $revision) { throw 'Source revision changed during the build.' }
    $manifest = Join-Path $candidate 'manifest.json'
    $meta = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    if ($meta.revision -ne $revision) { throw 'The signed manifest has another revision.' }
    $verifier = Join-Path $root "build/release/delivery/Release/$Flavor/BRP/runtime/brp_update.exe"
    Invoke-Tool $verifier @('verify','--manifest',$manifest,'--pin',$env:BRP_PUBLISHER_SHA256,
        '--channel',$Channel,'--flavor',$Flavor)
    if ($Channel -eq 'stable') {
        $suffix = if ($Flavor -eq 'TU-only') {'-TU-only'} else {''}
        foreach ($path in @("installer/BRP-Setup$suffix-x64.exe","portable/BRP-Portable$suffix-x64.zip")) {
            $artifact = Get-Item -LiteralPath (Join-Path $dist $path)
            Copy-Item -LiteralPath $artifact.FullName -Destination $candidate -Force
        }
    }
    $names = @('manifest.json','manifest.json.p7s',[string]$meta.archive)
    if ($Channel -eq 'stable') { $names += @("BRP-Setup$suffix-x64.exe","BRP-Portable$suffix-x64.zip") }
    $assets = foreach ($name in $names) {
        $file = Get-Item -LiteralPath (Join-Path $candidate $name)
        @{ name = $name; size = $file.Length; sha256 = (Get-FileHash -LiteralPath $file.FullName).Hash }
    }
    $document = @{ format = 1; revision = $revision; version = $meta.version; channel = $Channel
        flavor = $Flavor; sequence = $Sequence; baseStableRevision = [string]$BaseStableRevision
        assets = $assets } | ConvertTo-Json -Depth 8
    [IO.File]::WriteAllText("$record.next",$document)
    [IO.File]::Move("$record.next",$record,$true)
    "Candidate: $record"
} finally {
    foreach ($key in $prior.Keys) { [Environment]::SetEnvironmentVariable($key,$prior[$key],'Process') }
    Pop-Location
    $lock.Dispose()
}
