# Runs the BackTrack training pipeline once, for Windows Task Scheduler (docs/training-at-home.md).
#
#   powershell.exe -NoProfile -ExecutionPolicy Bypass -File training\schedule\run-pipeline.ps1 `
#       -Config C:\Users\me\backtrack-training\pipeline.json [-Python C:\path\to\python.exe] [-Steps render,perform,...]
#
# Appends what it prints to <runs_dir>\scheduled.log (each run's own logs are in its run folder)
# and exits with the pipeline's exit code, so Task Scheduler's "Last Run Result" shows failures.

param(
    [Parameter(Mandatory = $true)][string]$Config,
    [string]$Python = "python",
    [string]$Steps = ""
)

$ErrorActionPreference = "Stop"

# A path as the pipeline's resolve() reads one: environment variables (%NAME%, $NAME, ${NAME}) and ~
# expanded, a relative path taken against $Base.
function Expand-PipelinePath([string]$Path, [string]$Base) {
    $p = [Environment]::ExpandEnvironmentVariables($Path)
    $p = [regex]::Replace($p, '\$\{(\w+)\}|\$(\w+)', {
        param($m)
        $name = if ($m.Groups[1].Success) { $m.Groups[1].Value } else { $m.Groups[2].Value }
        $v = [Environment]::GetEnvironmentVariable($name)
        if ($null -ne $v) { $v } else { $m.Value }
    })
    $p = $p -replace '^~(?=$|[\\/])', $env:USERPROFILE
    if (-not [System.IO.Path]::IsPathRooted($p)) { $p = Join-Path $Base $p }
    return [System.IO.Path]::GetFullPath($p)
}

# -Config is relative to the folder this was started in, so resolve it before moving to the checkout.
$Config = Expand-PipelinePath $Config (Get-Location).ProviderPath
if (-not (Test-Path -LiteralPath $Config -PathType Leaf)) { throw "no config file at $Config" }

$repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).ProviderPath
Set-Location $repo

# runs_dir from the config, for the log (the pipeline resolves it the same way: variables, ~, and
# relative to the checkout)
$cfg = Get-Content -Raw -LiteralPath $Config | ConvertFrom-Json
$runs = if ($cfg.runs_dir) { $cfg.runs_dir } else { "~/backtrack-training/runs" }
$runs = Expand-PipelinePath $runs $repo
New-Item -ItemType Directory -Force -Path $runs | Out-Null
$log = Join-Path $runs "scheduled.log"

$env:PYTHONUNBUFFERED = "1"
$env:PYTHONIOENCODING = "utf-8"
$pyArgs = @("-m", "training.pipeline", "--config", $Config)
if ($Steps) { $pyArgs += @("--steps", $Steps) }

"==== $(Get-Date -Format o) $Python $($pyArgs -join ' ')" | Out-File -FilePath $log -Append -Encoding utf8
# Windows PowerShell 5.1 turns a native program's stderr into errors; let them through as text.
$ErrorActionPreference = "Continue"
& $Python @pyArgs 2>&1 | ForEach-Object { "$_" } | Tee-Object -FilePath $log -Append
$code = $LASTEXITCODE
"==== exit $code" | Out-File -FilePath $log -Append -Encoding utf8
exit $code
