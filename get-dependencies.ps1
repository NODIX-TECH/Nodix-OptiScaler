# Puts back what NODIX OptiScaler builds with but this repository does not carry:
# NVIDIA's SDK headers and code of other modders. Each file comes from its public
# repository at the commit pinned in dependencies.json - the very files the NODIX
# releases are built from - then NODIX's own changes to them (patches\) are applied.
#
# Needs git and an internet connection. Run it once after cloning:
#
#   powershell -ExecutionPolicy Bypass -File get-dependencies.ps1
#
# -Force downloads everything again over what is there.
# -SkipSubmodules leaves the submodules (whole repositories) alone.

param([switch]$Force, [switch]$SkipSubmodules)

$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$ProgressPreference = 'SilentlyContinue'

$root = $PSScriptRoot
$manifest = Get-Content (Join-Path $root 'dependencies.json') -Raw | ConvertFrom-Json

if (-not (Get-Command git -ErrorAction SilentlyContinue)) { throw 'git was not found. Install Git for Windows first.' }

# git, with what it writes to stderr kept as text: Windows PowerShell 5.1 would
# otherwise stop on it. Returns git's exit code; the output is shown on failure.
function Invoke-Git([string[]]$GitArgs, [switch]$Quiet) {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $out = & git @GitArgs 2>&1 | ForEach-Object { "$_" }
        $code = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $saved
    }
    if ($code -ne 0 -and -not $Quiet) { $out | ForEach-Object { Write-Host "  $_" } }
    return $code
}

# ------------------------------------------------------------------ submodules
foreach ($s in $(if ($SkipSubmodules) { @() } else { $manifest.submodules })) {
    $dir = Join-Path $root $s.path

    if ((Test-Path (Join-Path $dir '.git')) -and -not $Force) {
        Write-Host "have      $($s.path)"
        continue
    }

    if (Test-Path $dir) { Remove-Item $dir -Recurse -Force }
    Write-Host "clone     $($s.path)  ($($s.url) @ $($s.commit.Substring(0, 10)))"
    if ((Invoke-Git @('clone', '--quiet', $s.url, $dir)) -ne 0) { throw "git clone failed: $($s.url)" }
    if ((Invoke-Git @('-C', $dir, 'checkout', '--quiet', $s.commit)) -ne 0) { throw "commit $($s.commit) not found in $($s.url)" }
    if ((Invoke-Git @('-C', $dir, 'submodule', 'update', '--quiet', '--init', '--recursive')) -ne 0) { throw "submodules of $($s.path) failed" }
}

# ------------------------------------------------------------------ single files
Add-Type -AssemblyName System.Net.Http   # Windows PowerShell 5.1 does not load it by itself
$http = New-Object Net.Http.HttpClient
$http.DefaultRequestHeaders.UserAgent.ParseAdd('NODIX-OptiScaler-get-dependencies')
$fetched = 0

foreach ($f in $manifest.files) {
    $to = Join-Path $root $f.path

    if ((Test-Path $to) -and -not $Force) { continue }

    $url = 'https://raw.githubusercontent.com/{0}/{1}/{2}' -f $f.repo, $f.commit, (($f.from -split '/' | ForEach-Object { [Uri]::EscapeDataString($_) }) -join '/')
    $response = $http.GetAsync($url).Result

    if (-not $response.IsSuccessStatusCode) { throw "Download failed ($([int]$response.StatusCode)): $url" }

    New-Item -ItemType Directory -Force (Split-Path $to) | Out-Null
    [IO.File]::WriteAllBytes($to, $response.Content.ReadAsByteArrayAsync().Result)
    $fetched++
}

Write-Host "files     $fetched downloaded ($($manifest.files.Count) listed)"

# ------------------------------------------------------------------ NODIX's patches
foreach ($p in $manifest.patches) {
    $patch = Join-Path $root $p
    Push-Location $root

    try {
        if ((Invoke-Git @('apply', '--reverse', '--check', '--whitespace=nowarn', $patch) -Quiet) -eq 0) {
            Write-Host "patched   $p (already)"
        } else {
            if ((Invoke-Git @('apply', '--whitespace=nowarn', $patch)) -ne 0) { throw "The patch did not apply: $p (run with -Force to start from clean files)" }
            Write-Host "patched   $p"
        }
    } finally {
        Pop-Location
    }
}

Write-Host 'Done. Open OptiScaler.sln in Visual Studio 2022.'
