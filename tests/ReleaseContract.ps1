[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Verifier,
    [Parameter(Mandatory)][string]$Portable,
    [Parameter(Mandatory)][string]$BuildMetadata,
    [Parameter(Mandatory)][string]$Scratch
)
$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $Verifier).ProviderPath
$qa = [IO.Path]::GetFullPath($Scratch)
if (Test-Path -LiteralPath $qa) { throw 'Scratch must be a new directory.' }
[void][IO.Directory]::CreateDirectory($qa)
$archive = Join-Path $qa 'BRP-Update-x64.zip'
Copy-Item -LiteralPath $Portable -Destination $archive
$key = [Security.Cryptography.RSACng]::new(2048)
$request = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
    'CN=BRP Release Contract QA', $key, [Security.Cryptography.HashAlgorithmName]::SHA256,
    [Security.Cryptography.RSASignaturePadding]::Pkcs1)
$now = [DateTimeOffset]::UtcNow
$cert = $request.CreateSelfSigned($now.AddMinutes(-1), $now.AddHours(1))
$sha = [Security.Cryptography.SHA256]::Create()
try {
    $pin = [BitConverter]::ToString($sha.ComputeHash($cert.RawData)).Replace('-', '')
    $sign = Join-Path $PSScriptRoot '../release/Sign-BrpUpdate.ps1'
    $manifest = & $sign -Archive $archive -BuildMetadata $BuildMetadata -Channel stable -Sequence 17 -Certificate $cert
    function Check-Release([string]$Channel,[string]$Flavor,[int]$Since,[string]$Pin,[string]$Expected) {
        $output = & $exe verify --manifest $manifest --pin $Pin --channel $Channel --flavor $Flavor --since $Since 2>&1
        $code = $LASTEXITCODE
        if (($Expected -and $code -eq 0) -or (-not $Expected -and $code -ne 0) -or
                ($Expected -and ($output -join ' ') -notmatch [regex]::Escape($Expected))) {
            throw "Unexpected verifier outcome $code $output"
        }
        $output | ForEach-Object { $_.ToString() }
    }
    Check-Release stable Full 16 $pin ''
    Check-Release experimental Full 16 $pin 'channel does not match'
    Check-Release stable TU-only 16 $pin 'flavor does not match'
    Check-Release stable Full 17 $pin 'sequence is stale'
    Check-Release stable Full 16 ('0' * 64) 'another publisher'
    $original = [IO.File]::ReadAllBytes($manifest)
    [IO.File]::AppendAllText($manifest, ' ')
    Check-Release stable Full 16 $pin 'Invalid detached release signature'
    [IO.File]::WriteAllBytes($manifest, $original)
    $stream = [IO.File]::Open($archive, 'Append')
    try { $stream.WriteByte(1) } finally { $stream.Dispose() }
    Check-Release stable Full 16 $pin 'ZIP differs'
} finally {
    $sha.Dispose()
    $cert.Dispose()
    $key.Dispose()
}
