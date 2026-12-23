#requires -Version 7.4
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Candidate,
    [Parameter(Mandatory)][string]$Verifier,
    [Parameter(Mandatory)][ValidatePattern('^[a-fA-F0-9]{64}$')][string]$PublisherSha256,
    [ValidatePattern('^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$')][string]$Repository,
    [uri]$Gitea,
    [string]$StableApproval,
    [switch]$Publish
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$file = Get-Item -LiteralPath $Candidate
$data = Get-Content -LiteralPath $file.FullName -Raw | ConvertFrom-Json
if ($data.format -ne 1 -or $data.channel -cnotmatch '^(stable|experimental)$' -or
    $data.flavor -cnotmatch '^(Full|TU-only)$' -or $data.revision -cnotmatch '^[a-f0-9]{40}$' -or
    $data.version -cnotmatch '^\d+\.\d+\.\d+$' -or $data.sequence -lt 1) { throw 'Invalid release candidate.' }
$suffix = if ($data.flavor -eq 'TU-only') { '-TU-only' } else { '' }
$required = @('manifest.json','manifest.json.p7s',"BRP-Update$suffix-x64.zip")
if ($data.channel -eq 'stable') { $required += @("BRP-Setup$suffix-x64.exe","BRP-Portable$suffix-x64.zip") }
if (@($data.assets).Count -ne $required.Count) { throw 'Unexpected artifact count.' }
$upload = foreach ($name in $required) {
    $entry = @($data.assets | Where-Object name -CEQ $name)
    if ($entry.Count -ne 1) { throw "Missing artifact metadata: $name" }
    $asset = Get-Item -LiteralPath (Join-Path $file.DirectoryName $name)
    if ($asset.Length -ne $entry[0].size -or (Get-FileHash -LiteralPath $asset.FullName).Hash -ne $entry[0].sha256) {
        throw "Artifact does not match the candidate: $name"
    }
    $asset
}
$manifestPath = Join-Path $file.DirectoryName 'manifest.json'
$meta = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
if ($meta.revision -ne $data.revision -or $meta.sequence -ne $data.sequence -or $meta.version -ne $data.version -or
    ([string]$meta.baseStableRevision -ne [string]$data.baseStableRevision)) {
    throw 'The signed manifest describes another release.'
}
& $Verifier verify --manifest $manifestPath --pin $PublisherSha256 --channel $data.channel --flavor $data.flavor
if ($LASTEXITCODE) { throw 'The native update verifier rejected the candidate.' }
$digest = (Get-FileHash -LiteralPath $file.FullName).Hash
$tag = "brp-$($data.channel)-$($data.version)-$($data.sequence)$suffix"
if (-not $Publish) {
    "Verified $tag, candidate SHA-256 $digest. Network publication has not been requested."
    return
}
if (-not $Repository) { throw 'An explicitly authorized target repository is required.' }

function Assert-RemoteAssets($Remote) {
    foreach ($asset in $upload) {
        $match = @($Remote | Where-Object name -CEQ $asset.Name)
        if ($match.Count -ne 1 -or $match[0].size -ne $asset.Length) { throw "Incomplete draft: $($asset.Name)" }
        $entry = $data.assets | Where-Object name -CEQ $asset.Name
        if ($match[0].digest -and $match[0].digest -ne ('sha256:' + $entry.sha256)) {
            throw "Remote digest differs: $($asset.Name)"
        }
    }
}

function Assert-DownloadedAssets([string]$Directory) {
    foreach ($entry in $data.assets) {
        $download = Join-Path $Directory $entry.name
        if ((Get-FileHash -LiteralPath $download).Hash -ne $entry.sha256) {
            throw "Draft download does not match: $($entry.name)"
        }
    }
}

if ($data.channel -eq 'experimental') {
    if ($Gitea -or $StableApproval) { throw 'Experimental releases use GitHub only.' }
    $github = "github.com/$Repository"
    $view = gh release view $tag --json assets,isDraft,isPrerelease,targetCommitish -R $github 2>&1
    if ($LASTEXITCODE) {
        if (($view -join ' ') -notmatch 'release not found|HTTP 404') { throw 'Could not inspect the Experimental tag.' }
        gh release create $tag --draft --prerelease --latest=false --target $data.revision --notes "BRP $tag" -R $github
        if ($LASTEXITCODE) { throw 'GitHub draft creation failed.' }
        $view = gh release view $tag --json assets,isDraft,isPrerelease,targetCommitish -R $github
        if ($LASTEXITCODE) { throw 'Could not inspect the new Experimental draft.' }
    }
    $draft = $view | ConvertFrom-Json
    if (-not $draft.isPrerelease -or $draft.targetCommitish -ne $data.revision) { throw 'Unexpected Experimental release revision.' }
    $missing = @($upload | Where-Object Name -CNotIn @($draft.assets.name) | ForEach-Object FullName)
    if ($missing.Count) {
        if (-not $draft.isDraft) { throw 'The published Experimental release is incomplete.' }
        gh release upload $tag @missing -R $github
        if ($LASTEXITCODE) { throw 'GitHub draft upload failed. Retry after resolving the connection.' }
        $draft = gh release view $tag --json assets,isDraft,isPrerelease,targetCommitish -R $github | ConvertFrom-Json
        if ($LASTEXITCODE) { throw 'Could not check the uploaded Experimental draft.' }
    }
    Assert-RemoteAssets $draft.assets
    $scratch = [IO.Directory]::CreateTempSubdirectory('brp-github-draft-')
    try {
        gh release download $tag --pattern '*' --dir $scratch.FullName -R $github
        if ($LASTEXITCODE) { throw 'Could not read the uploaded GitHub draft assets.' }
        Assert-DownloadedAssets $scratch.FullName
    } finally { $scratch.Delete($true) }
    if ($draft.isDraft) {
        gh release edit $tag --draft=false --prerelease --latest=false -R $github
        if ($LASTEXITCODE) { throw 'GitHub activation failed. Check the draft and its assets.' }
    }
    gh release view $tag --json url,isDraft,isPrerelease -R $github
    if ($LASTEXITCODE) { throw 'Cannot verify the GitHub release.' }
    return
}

if (-not $StableApproval) { throw 'Stable requires separate approval of this candidate and revision.' }
$approval = Get-Content -LiteralPath $StableApproval -Raw | ConvertFrom-Json
if ($approval.accepted -isnot [bool] -or -not $approval.accepted -or
    $approval.revision -ne $data.revision -or $approval.candidateSha256 -ne $digest) {
    throw 'Stable approval does not identify this exact revision and candidate.'
}
if ($approval.innoLicenseConfirmed -isnot [bool] -or -not $approval.innoLicenseConfirmed) {
    throw 'Confirm the Inno Setup license for commercial distribution of this candidate.'
}
if (-not $Gitea -or $Gitea.Scheme -ne 'https' -or $Gitea.UserInfo -or $Gitea.Query -or $Gitea.Fragment -or
    $Gitea.Host -match '(^|\.)github\.com$' -or -not $env:GITEA_TOKEN) {
    throw 'Stable requires an authorized HTTPS Gitea base URL and GITEA_TOKEN.'
}
$headers = @{Authorization = "token $env:GITEA_TOKEN"}
$api = $Gitea.AbsoluteUri.TrimEnd('/') + "/api/v1/repos/$Repository/releases"
$request = @{tag_name = $tag; target_commitish = $data.revision; name = "BRP $tag"; draft = $true; prerelease = $false}
$byTag = Invoke-WebRequest -Uri "$api/tags/$tag" -Headers $headers -SkipHttpErrorCheck
if ($byTag.StatusCode -eq 404) {
    $draft = Invoke-RestMethod -Uri $api -Headers $headers -Method Post -ContentType 'application/json' -Body ($request | ConvertTo-Json)
} elseif ($byTag.StatusCode -eq 200) {
    $draft = $byTag.Content | ConvertFrom-Json
} else { throw "Could not inspect the Stable tag (HTTP $($byTag.StatusCode))." }
if ($draft.prerelease -or $draft.target_commitish -ne $data.revision) { throw 'Unexpected Stable release revision.' }
$release = "$api/$($draft.id)"
$remote = Invoke-RestMethod -Uri "$release/assets" -Headers $headers
foreach ($asset in $upload) {
    if ($asset.Name -CIn @($remote.name)) { continue }
    if (-not $draft.draft) { throw 'The published Stable release is incomplete.' }
    $name = [uri]::EscapeDataString($asset.Name)
    $null = Invoke-RestMethod -Uri "$release/assets?name=$name" -Headers $headers -Method Post -Form @{attachment=$asset}
}
$remote = Invoke-RestMethod -Uri "$release/assets" -Headers $headers
Assert-RemoteAssets $remote
$scratch = [IO.Directory]::CreateTempSubdirectory('brp-gitea-draft-')
try {
    foreach ($entry in $data.assets) {
        $asset = $remote | Where-Object name -CEQ $entry.name | Select-Object -First 1
        $location = [uri]$asset.browser_download_url
        if ($location.Scheme -ne $Gitea.Scheme -or $location.Authority -ne $Gitea.Authority) {
            throw 'Gitea returned a download outside the configured Stable host.'
        }
        Invoke-WebRequest -Uri $location -Headers $headers -MaximumRedirection 0 -OutFile (Join-Path $scratch.FullName $entry.name)
    }
    Assert-DownloadedAssets $scratch.FullName
} finally { $scratch.Delete($true) }
$activated = if ($draft.draft) {
    Invoke-RestMethod -Uri $release -Headers $headers -Method Patch -ContentType 'application/json' -Body '{"draft":false}'
} else { $draft }
if ($activated.draft -or $activated.prerelease -or $activated.tag_name -ne $tag) { throw 'Stable activation is unconfirmed.' }
$activated.html_url
