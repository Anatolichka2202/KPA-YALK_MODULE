[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Package,
    [ValidateSet('Full','TU-only')][string]$Flavor = 'Full',
    [string]$OffscreenPlugins,
    [string]$ShortcutDirectory
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path -LiteralPath $Package).ProviderPath
$names = @('brp_tu.exe')
if ($Flavor -eq 'Full') { $names += 'brp_debug.exe' }
elseif (Get-ChildItem -LiteralPath $root -Recurse -File -Filter 'brp_debug.exe') { throw 'Unexpected Debug executable in TU-only.' }

foreach ($name in $names) {
    $exe = Join-Path $root "runtime/$name"
    $start = Join-Path $root $name
    if ($ShortcutDirectory) {
        $label = if ($name -eq 'brp_tu.exe') { 'БРП · ТУ.lnk' } else { 'БРП · Debug.lnk' }
        $start = Join-Path $ShortcutDirectory $label
        if (-not (Test-Path -LiteralPath $start)) { throw "Missing shortcut $start" }
        $shell = New-Object -ComObject WScript.Shell
        if ($shell.CreateShortcut($start).TargetPath -ne (Join-Path $root $name)) { throw "Unexpected target for $start" }
    }
    if (-not (Test-Path -LiteralPath $start)) { throw "Missing launcher $start" }
    $beforePath = $env:PATH
    $beforePlugin = $env:QT_PLUGIN_PATH
    $beforeQpa = $env:QT_QPA_PLATFORM_PLUGIN_PATH
    try {
        $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot"
        $env:QT_PLUGIN_PATH = $OffscreenPlugins
        $env:QT_QPA_PLATFORM_PLUGIN_PATH = ''
        $options = @{ FilePath = $start; WindowStyle = 'Hidden'; PassThru = $true }
        if ($OffscreenPlugins) { $options.ArgumentList = @('-platform','offscreen') }
        $launcher = Start-Process @options
    } finally {
        $env:PATH = $beforePath
        $env:QT_PLUGIN_PATH = $beforePlugin
        $env:QT_QPA_PLATFORM_PLUGIN_PATH = $beforeQpa
    }
    $child = $null
    try {
        $deadline = [datetime]::UtcNow.AddSeconds(15)
        do {
            $child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($launcher.Id)" |
                Where-Object ExecutablePath -eq $exe | Select-Object -First 1
            if (-not $child) { Start-Sleep -Milliseconds 250 }
        } while (-not $child -and -not $launcher.HasExited -and [datetime]::UtcNow -lt $deadline)
        if (-not $child) { throw "Launcher did not start $exe." }
        Start-Sleep -Milliseconds 600
        if (-not (Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue)) { throw "$exe exited during start." }
        "Started with system PATH: $exe"
    } finally {
        if ($child) { Stop-Process -Id $child.ProcessId -ErrorAction SilentlyContinue }
        if (-not $launcher.WaitForExit(5000)) { Stop-Process -Id $launcher.Id -ErrorAction SilentlyContinue }
        $launcher.Dispose()
    }
}
