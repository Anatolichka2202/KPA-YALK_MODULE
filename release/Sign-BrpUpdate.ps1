[CmdletBinding(DefaultParameterSetName = 'Store')]
param(
    [Parameter(Mandatory)][string]$Archive,
    [Parameter(Mandatory)][string]$BuildMetadata,
    [Parameter(Mandatory)][ValidateSet('stable','experimental')][string]$Channel,
    [Parameter(Mandatory)][ValidateRange(1,9007199254740991)][long]$Sequence,
    [string]$BaseStableRevision,
    [Parameter(Mandatory,ParameterSetName = 'Store')][ValidatePattern('^[a-fA-F0-9]{40}$')][string]$Thumbprint,
    [Parameter(Mandatory,ParameterSetName = 'Certificate')][Security.Cryptography.X509Certificates.X509Certificate2]$Certificate
)
$ErrorActionPreference = 'Stop'
if ($Thumbprint) {
    $store = [Security.Cryptography.X509Certificates.X509Store]::new('My','CurrentUser')
    try {
        $store.Open('ReadOnly')
        $matches = $store.Certificates.Find('FindByThumbprint',$Thumbprint,$false)
        if ($matches.Count -ne 1) { throw 'Publisher certificate was not found in CurrentUser/My.' }
        $Certificate = $matches[0]
    } finally { $store.Dispose() }
}
if (-not $Certificate.HasPrivateKey) { throw 'Expected a publisher signing certificate.' }
if ($PSVersionTable.PSEdition -eq 'Core') { Add-Type -AssemblyName System.Security.Cryptography.Pkcs }
else { Add-Type -AssemblyName System.Security }
if (($Channel -eq 'experimental' -and $BaseStableRevision -cnotmatch '^[0-9a-f]{40}$') -or
    ($Channel -eq 'stable' -and $BaseStableRevision)) { throw 'Invalid Stable base revision.' }
$payload = Get-Item -LiteralPath $Archive
$build = Get-Content -LiteralPath $BuildMetadata -Raw | ConvertFrom-Json
$expected = switch ($build.flavor) {
    'Full' { 'BRP-Update-x64.zip' }
    'TU-only' { 'BRP-Update-TU-only-x64.zip' }
    default { throw 'Unknown build flavor.' }
}
if ($payload.Name -cne $expected -or $build.architecture -cne 'x64' -or $build.revision -cnotmatch '^[0-9a-f]{40}$') {
    throw 'The build metadata does not match the release archive.'
}
$algorithm = [Security.Cryptography.SHA256]::Create()
$stream = [IO.File]::OpenRead($payload.FullName)
try {
    $size = $stream.Length
    $digest = [BitConverter]::ToString($algorithm.ComputeHash($stream)).Replace('-', '')
} finally {
    $stream.Dispose()
    $algorithm.Dispose()
}
$manifest = [ordered]@{
    format = 1
    product = 'BRP'
    architecture = 'x64'
    channel = $Channel.ToLowerInvariant()
    flavor = $build.flavor
    version = $build.version
    sequence = $Sequence
    revision = $build.revision
    dataSchema = @{ min = 0; max = 1; target = 1 }
    minimumUpdater = 1
    baseStableRevision = [string]$BaseStableRevision
    archive = $payload.Name
    size = $size
    sha256 = $digest
}
$bytes = [Text.UTF8Encoding]::new($false).GetBytes(($manifest | ConvertTo-Json -Compress))
$cms = [Security.Cryptography.Pkcs.SignedCms]::new([Security.Cryptography.Pkcs.ContentInfo]::new($bytes),$true)
$signer = [Security.Cryptography.Pkcs.CmsSigner]::new($Certificate)
$signer.IncludeOption = 'EndCertOnly'
$signer.DigestAlgorithm = [Security.Cryptography.Oid]::new('2.16.840.1.101.3.4.2.1')
$cms.ComputeSignature($signer,$true)
$jsonPath = Join-Path $payload.DirectoryName 'manifest.json'
[IO.File]::WriteAllBytes("$jsonPath.p7s",$cms.Encode())
[IO.File]::WriteAllBytes($jsonPath,$bytes)
$jsonPath
