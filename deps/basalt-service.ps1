[CmdletBinding()]
param(
    [switch]$Stop,
    [ValidateSet(262144, 524288)][int]$ContextTokens = 262144
)

$ErrorActionPreference = 'Stop'
$project = Split-Path -Parent $PSScriptRoot
$runtime = Join-Path $project 'runtime\basalt'
$sourceDir = Join-Path $runtime 'src'
$engine = Join-Path $sourceDir 'bin\basalt.exe'
$pack = Join-Path $project 'Models\Basalt\Qwen3.8-FN-NVFP4-DQ6_K.basalt'
$python = Join-Path $runtime 'py\Scripts\python.exe'
$port = 8082
$url = "http://127.0.0.1:$port"
$listener = @(Get-NetTCPConnection -State Listen -LocalPort $port -ErrorAction SilentlyContinue)

if ($listener) {
    $owners = @($listener.OwningProcess | Sort-Object -Unique)
    if ($owners.Count -ne 1) { throw "Ambiguous listeners on port $port." }
    $owner = Get-CimInstance Win32_Process -Filter "ProcessId=$($owners[0])"
    if ($owner.CommandLine -notlike '*-m serve.server*' -or
        $owner.CommandLine.IndexOf($engine, [StringComparison]::OrdinalIgnoreCase) -lt 0 -or
        $owner.CommandLine.IndexOf($pack, [StringComparison]::OrdinalIgnoreCase) -lt 0) {
        throw "Port $port belongs to a different service."
    }
    if ($Stop) {
        $handle = Get-Process -Id $owner.ProcessId
        $handle.Handle | Out-Null
        $result = Invoke-RestMethod -Method Post -Uri "$url/unload" -ContentType 'application/json' -Body '{}' -TimeoutSec 180
        if ($result.status -notin 'unloaded','not loaded') { throw "Unload returned $($result.status)." }
        if (-not $handle.HasExited) { $handle.Kill(); $handle.WaitForExit() }
        Write-Output "Basalt stopped."
    } else {
        $existing = Invoke-RestMethod -Uri "$url/health" -TimeoutSec 5
        if ($PSBoundParameters.ContainsKey('ContextTokens') -and $existing.max_context -ne $ContextTokens) {
            throw "The running instance uses $($existing.max_context) tokens. Stop it before changing context."
        }
        Write-Output "Existing Basalt service: $url/health"
    }
    exit 0
}
if ($Stop) { Write-Output 'Basalt is already stopped.'; exit 0 }

foreach ($path in $engine,$pack,$python) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing $path" }
}
foreach ($file in 'basalt-responses-count.patch','basalt-responses-tools.patch') {
    $patch = Join-Path $PSScriptRoot $file
    & git -C $sourceDir apply --reverse --check --quiet $patch
    if ($LASTEXITCODE -ne 0) {
        & git -C $sourceDir apply $patch
        if ($LASTEXITCODE -ne 0) { throw "Cannot apply $file to the installed Basalt checkout." }
    }
}
$strata = & curl.exe --noproxy '*' -fs --connect-timeout 1 --max-time 2 'http://127.0.0.1:8081/health'
if ($LASTEXITCODE -eq 0 -and ($strata | ConvertFrom-Json).service -eq 'strata') {
    throw 'Strata is running. Use deps\stop-qwen.cmd before starting Basalt on this GPU.'
}
$env:PATH = "$(Join-Path $runtime 'cuda-13.5\bin\arm64');$(Join-Path $runtime 'cuda-13.5\bin');$env:PATH"
$env:PYTHONUTF8 = '1'
$env:PYTHONUNBUFFERED = '1'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$out = Join-Path $runtime "server-$stamp.stdout.log"
$err = Join-Path $runtime "server-$stamp.stderr.log"
$arguments = @('-m', 'serve.server', '--engine-bin', ('"{0}"' -f $engine), '--model', ('"{0}"' -f $pack),
    '--alias', 'qwen3.8-flash-next-basalt', '--host', '127.0.0.1', '--port', $port,
    '--parallel', '1', '--max-context', $ContextTokens, '--kv', 'int8',
    '--resident-budget-gib', '2')
if ($ContextTokens -eq 524288) {
    $arguments += @('--rope-scaling', 'yarn', '--rope-scale', '2')
}
$process = Start-Process -FilePath $python -ArgumentList $arguments -WorkingDirectory $sourceDir -PassThru -WindowStyle Hidden -RedirectStandardOutput $out -RedirectStandardError $err
Write-Output "Basalt starting (PID $($process.Id)). Status: $url/health"
Write-Output "Logs: $out and $err"
