[CmdletBinding(DefaultParameterSetName = 'Update')]
param(
    [Parameter(Mandatory, ParameterSetName = 'Update')][string]$Manifest,
    [Parameter(Mandatory, ParameterSetName = 'Update')][ValidatePattern('^[a-fA-F0-9]{64}$')][string]$SignerSha256,
    [Parameter(Mandatory, ParameterSetName = 'Rollback')][switch]$Rollback
)

$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $PSScriptRoot).ProviderPath
$state = Join-Path $root '.brp-active'
$versions = Join-Path $root '.brp-versions'

function Get-VersionPath([string]$Id) {
    if ($Id -ceq 'runtime') { return (Join-Path $root 'runtime') }
    if ($Id -cnotmatch '^[a-f0-9]{32}$') { throw "Invalid runtime identifier: $Id" }
    return (Join-Path $versions $Id)
}

function Assert-PlainDirectory([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if (-not $item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a local package directory: $Path"
    }
}

function Write-ActiveState([string]$Active, [string]$Previous, [long]$Sequence) {
    $temporary = Join-Path $root ('.brp-state-' + [guid]::NewGuid().ToString('N'))
    try {
        $stream = [IO.File]::Open($temporary, 'CreateNew', 'Write', 'None')
        try {
            $bytes = [Text.Encoding]::ASCII.GetBytes("$Active`n$Previous`n$Sequence`n")
            $stream.Write($bytes, 0, $bytes.Length)
            $stream.Flush($true)
        } finally { $stream.Dispose() }
        if ([IO.File]::Exists($state)) {
            [IO.File]::Replace($temporary, $state, [System.Management.Automation.Language.NullString]::Value)
        } else {
            [IO.File]::Move($temporary, $state)
        }
    } finally { [IO.File]::Delete($temporary) }
}

function Read-SignedManifest([string]$Path, [string]$Pin) {
    if ($PSVersionTable.PSEdition -eq 'Core') { Add-Type -AssemblyName System.Security.Cryptography.Pkcs }
    else { Add-Type -AssemblyName System.Security }
    $bytes = [IO.File]::ReadAllBytes($Path)
    $content = [Security.Cryptography.Pkcs.ContentInfo]::new($bytes)
    $signed = [Security.Cryptography.Pkcs.SignedCms]::new($content, $true)
    $signed.Decode([IO.File]::ReadAllBytes("$Path.p7s"))
    if ($signed.SignerInfos.Count -ne 1) { throw 'Expected one manifest signer.' }
    $signed.CheckSignature($true)
    $signer = $signed.SignerInfos[0]
    if (-not $signer.Certificate -or $signer.DigestAlgorithm.Value -ne '2.16.840.1.101.3.4.2.1') {
        throw 'Expected a SHA-256 signature and an embedded certificate.'
    }
    $hash = [Security.Cryptography.SHA256]::Create()
    try { $actual = [BitConverter]::ToString($hash.ComputeHash($signer.Certificate.RawData)).Replace('-', '') }
    finally { $hash.Dispose() }
    if ($actual -ne $Pin) { throw 'Manifest signer is not the configured publisher.' }
    return ([Text.UTF8Encoding]::new($false, $true).GetString($bytes).TrimStart([char]0xFEFF) | ConvertFrom-Json)
}

function Remove-ManagedDirectory([string]$Path, [string]$Parent) {
    if (-not (Test-Path -LiteralPath $Path)) { return }
    Assert-PlainDirectory $Parent
    Assert-PlainDirectory $Path
    $resolved = (Resolve-Path -LiteralPath $Path).ProviderPath
    if ([IO.Path]::GetDirectoryName($resolved) -ne $Parent -or
            [IO.Path]::GetFileName($resolved) -cnotmatch '^(?:[a-f0-9]{32}|\.brp-stage-[a-f0-9]{32})$') {
        throw "Refusing to remove an unmanaged directory: $resolved"
    }
    if (Get-ChildItem -LiteralPath $resolved -Recurse -Force -Attributes ReparsePoint | Select-Object -First 1) {
        throw "Refusing to remove a directory containing a link: $resolved"
    }
    [IO.Directory]::Delete($resolved, $true)
}

function Invoke-StateMigration([string]$Exe, [string]$Data, [string]$Profile) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.UseShellExecute = $false
    $info.WorkingDirectory = Split-Path -LiteralPath $Exe
    $info.WindowStyle = 'Hidden'
    $info.Arguments = '--migrate-portable-state "' + $Data + '" "' + $Profile + '"'
    $process = [Diagnostics.Process]::Start($info)
    try {
        if (-not $process.WaitForExit(30000)) {
            $process.Kill()
            $process.WaitForExit()
            throw 'BRP state migration timed out.'
        }
        $receipt = Join-Path $info.WorkingDirectory 'data/.brp-data-v1'
        if ($process.ExitCode -ne 0 -or -not [IO.File]::Exists($receipt)) {
            throw "BRP state migration failed (exit $($process.ExitCode))."
        }
    } finally { $process.Dispose() }
}

$lock = [IO.File]::Open((Join-Path $root '.brp-lock'), 'OpenOrCreate', 'ReadWrite', 'None')
try {
    $variant = [IO.File]::ReadAllText((Join-Path $root '.brp-package')).Trim()
    if ($variant -cnotmatch '^brp_(tu|debug)$') { throw 'Unknown BRP package variant.' }
    $active = 'runtime'
    $previous = ''
    [long]$sequence = 0
    if ([IO.File]::Exists($state)) {
        $lines = [IO.File]::ReadAllLines($state)
        if ($lines.Count -ne 3 -or -not [long]::TryParse($lines[2], [ref]$sequence) -or $sequence -lt 1) {
            throw 'Invalid BRP update state.'
        }
        $active, $previous = $lines[0], $lines[1]
    }
    $activePath = Get-VersionPath $active
    if ($active -ne 'runtime' -or ($previous -and $previous -ne 'runtime')) { Assert-PlainDirectory $versions }
    Assert-PlainDirectory $activePath

    if ($Rollback) {
        if (-not $previous) { throw 'No previous BRP version is installed.' }
        $old = Get-VersionPath $previous
        Assert-PlainDirectory $old
        if (-not [IO.File]::Exists((Join-Path $old "$variant.exe"))) { throw 'Previous runtime is incomplete.' }
        Write-ActiveState $previous $active $sequence
        Write-Output "BRP rolled back to $previous."
        return
    }

    $path = (Resolve-Path -LiteralPath $Manifest).ProviderPath
    $release = Read-SignedManifest $path $SignerSha256
    if ($release.schema -ne 1 -or $release.variant -cne $variant -or
            $release.archive -cnotmatch '^BRP-(TU|Debug)-Portable\.zip$' -or
            $release.sha256 -notmatch '^[a-fA-F0-9]{64}$' -or
            ($release.sequence -isnot [long] -and $release.sequence -isnot [int]) -or
            $release.sequence -le $sequence) {
        throw 'Manifest does not describe a newer compatible package.'
    }

    $id = [guid]::NewGuid().ToString('N')
    $stage = Join-Path $root ".brp-stage-$id"
    [void][IO.Directory]::CreateDirectory($stage)
    try {
        $archive = Join-Path $stage 'package.zip'
        [IO.File]::Copy((Join-Path (Split-Path -LiteralPath $path) $release.archive), $archive)
        if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $release.sha256) {
            throw 'Portable ZIP hash differs from the signed manifest.'
        }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        $payload = Join-Path $stage 'payload'
        [IO.Compression.ZipFile]::ExtractToDirectory($archive, $payload)
        if ([IO.File]::ReadAllText((Join-Path $payload '.brp-package')).Trim() -cne $variant) {
            throw 'Portable ZIP declares another variant.'
        }
        $runtime = Join-Path $payload 'runtime'
        Assert-PlainDirectory $runtime
        $data = Join-Path $activePath 'data'
        $profile = Join-Path $data 'stand_brp.yaml'
        $outer = Join-Path $root 'data/stand_brp.yaml'
        if ($active -eq 'runtime' -and [IO.File]::Exists($outer)) { $profile = $outer }
        Invoke-StateMigration (Join-Path $runtime "$variant.exe") $data $profile
        [void][IO.Directory]::CreateDirectory($versions)
        Assert-PlainDirectory $versions
        [IO.Directory]::Move($runtime, (Get-VersionPath $id))
        Write-ActiveState $id $active $release.sequence
        Write-Output "BRP updated to sequence $($release.sequence)."
        if ($previous -and $previous -ne 'runtime' -and $previous -ne $active) {
            try { Remove-ManagedDirectory (Get-VersionPath $previous) $versions }
            catch { Write-Warning "Previous obsolete runtime was retained: $_" }
        }
    } finally {
        try { Remove-ManagedDirectory $stage $root }
        catch { Write-Warning "Update staging directory was retained: $_" }
    }
} finally { $lock.Dispose() }
