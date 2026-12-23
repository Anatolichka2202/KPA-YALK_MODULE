[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Setup,
    [Parameter(Mandatory)][string]$Archive,
    [Parameter(Mandatory)][string]$Scratch,
    [ValidateSet('Full','TU-only')][string]$Flavor = 'Full',
    [string]$TuOnlySetup
)
$ErrorActionPreference = 'Stop'
$installer = (Resolve-Path -LiteralPath $Setup).ProviderPath
$portable = (Resolve-Path -LiteralPath $Archive).ProviderPath
$qa = [IO.Path]::GetFullPath($Scratch)
if (Test-Path -LiteralPath $qa) { throw 'Scratch must be a new directory.' }
$existing = Get-ItemProperty -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Uninstall\{633CB19C-47A3-4CA3-899F-581AF30516A4}_is1' -ErrorAction SilentlyContinue
if ($existing) { throw 'The current user already has a BRP installation. Use a disposable Windows user.' }
[void][IO.Directory]::CreateDirectory($qa)
$app = Join-Path $qa 'Программа БРП'
$data = Join-Path $qa 'Данные БРП'
$group = 'БРП'
$links = Join-Path ([Environment]::GetFolderPath('Programs')) $group
if (Test-Path -LiteralPath $links) { throw 'BRP shortcuts already exist. Use a disposable Windows user.' }
$silent = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/SP-')

function Run-Setup([string]$Stage, [switch]$WithData, [string]$Executable = $installer) {
    $log = Join-Path $qa "$Stage.log"
    $parameters = $silent + @(('/DIR="' + $app + '"'), ('/LOG="' + $log + '"'))
    if ($WithData) { $parameters += '/BRPDATA="' + $data + '"' }
    $process = Start-Process -FilePath $Executable -ArgumentList $parameters -WindowStyle Hidden -Wait -PassThru
    return $process.ExitCode
}

if ((Run-Setup 'first-install' -WithData) -ne 0) { throw 'First installer invocation failed.' }
$uninstaller = Get-ChildItem -LiteralPath $app -File -Filter 'unins*.exe' | Select-Object -First 1
if (-not $uninstaller) { throw 'Uninstaller not installed.' }
try {
    $profile = Join-Path $data 'data/stand_brp.yaml'
    $reportRoot = Join-Path $data 'reports'
    [void][IO.Directory]::CreateDirectory($reportRoot)
    $report = Join-Path $reportRoot 'qa-protocol.txt'
    Add-Content -LiteralPath $profile -Encoding utf8 -Value '# QA keep profile on update'
    Set-Content -LiteralPath $report -Encoding utf8 -Value 'QA keep report after uninstall'
    $profileHash = (Get-FileHash -LiteralPath $profile).Hash
    $reportHash = (Get-FileHash -LiteralPath $report).Hash

    $lock = [IO.File]::Open((Join-Path $data '.brp-lock'), 'Open', 'ReadWrite', 'None')
    try {
        if ((Run-Setup 'blocked-by-lock') -eq 0) { throw 'Setup updated a locked installation.' }
    } finally { $lock.Dispose() }
    if ((Run-Setup 'reinstall-without-data-switch') -ne 0) { throw 'Reinstall did not succeed.' }
    if ((Get-FileHash -LiteralPath $profile).Hash -ne $profileHash -or
        (Get-FileHash -LiteralPath $report).Hash -ne $reportHash) { throw 'User files changed during installation.' }
    & (Join-Path $PSScriptRoot 'ReleaseLaunch.ps1') -Package $app -Flavor $Flavor -ShortcutDirectory $links
    $portableRoot = Join-Path $qa 'portable'
    Expand-Archive -LiteralPath $portable -DestinationPath $portableRoot
    $payload = Join-Path $portableRoot 'BRP'
    foreach ($file in Get-ChildItem -LiteralPath $payload -File -Recurse | Where-Object Extension -In '.exe','.dll') {
        $relative = $file.FullName.Substring($payload.Length + 1)
        $installed = Join-Path $app $relative
        if ((Get-FileHash -LiteralPath $file.FullName).Hash -ne (Get-FileHash -LiteralPath $installed).Hash) {
            throw "Installed binary differs from Portable: $relative"
        }
    }
    if ($TuOnlySetup) {
        if ($Flavor -ne 'Full') { throw 'Edition switching starts with a Full installation.' }
        $database = Join-Path $data 'data/parameters.db'
        $expected = (Get-FileHash -LiteralPath $database).Hash
        $switchSetup = (Resolve-Path -LiteralPath $TuOnlySetup).ProviderPath
        if ((Run-Setup 'switch-to-tu-only' -Executable $switchSetup) -ne 0) { throw 'Switch to TU-only failed.' }
        if (Get-ChildItem -LiteralPath $app -Recurse -File -Filter brp_debug.exe) { throw 'TU-only retained an engineering executable.' }
        if ((Get-FileHash -LiteralPath $database).Hash -ne $expected) { throw 'TU-only changed the engineering database.' }
        if ((Run-Setup 'switch-back-to-full') -ne 0 -or (Get-FileHash -LiteralPath $database).Hash -ne $expected) {
            throw 'Full restoration changed the engineering database.'
        }
        'Full -> TU-only -> Full preserved the external engineering database.'
    }
} finally {
    $log = Join-Path $qa 'uninstall.log'
    $process = Start-Process -FilePath $uninstaller.FullName -ArgumentList ($silent + ('/LOG="' + $log + '"')) -WindowStyle Hidden -Wait -PassThru
    if ($process.ExitCode -ne 0) { throw "Uninstaller failed (exit $($process.ExitCode))." }
}
if ((Get-FileHash -LiteralPath $profile).Hash -ne $profileHash -or (Get-FileHash -LiteralPath $report).Hash -ne $reportHash) {
    throw 'Uninstall changed user files.'
}
if ((Test-Path -LiteralPath (Join-Path $app 'brp_tu.exe')) -or (Test-Path -LiteralPath $links)) {
    throw 'Uninstall left program files or shortcuts.'
}
"{0}: quiet install, lock, reinstall, shortcuts, binary hashes and preserved data verified." -f $Flavor
