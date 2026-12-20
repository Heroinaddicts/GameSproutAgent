[CmdletBinding()]
param(
    [switch]$Stop,
    [ValidateSet(262144, 524288)][int]$ContextTokens = 262144
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'model-admission.ps1')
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
    if (-not (Test-BasaltOwner $owner $engine $pack)) {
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
if ($Stop) {
    $workers = @(Get-BasaltWorker)
    if (-not $workers) { Write-Output 'Basalt is already stopped.'; exit 0 }
    $owned = @($workers | Where-Object { Test-BasaltOwner $_ $engine $pack })
    # The Windows venv launcher may keep the interpreter as a child.
    $launchers = @($owned | Where-Object { $_.ParentProcessId -notin $owned.ProcessId })
    if ($launchers.Count -ne 1) { throw 'Cannot confirm a unique Basalt startup for this project.' }
    $worker = $launchers[0]
    $handle = Get-Process -Id $worker.ProcessId
    $handle.Handle | Out-Null
    $current = Get-CimInstance Win32_Process -Filter "ProcessId=$($worker.ProcessId)"
    if ($current.CreationDate -ne $worker.CreationDate -or $current.CommandLine -cne $worker.CommandLine) {
        throw 'Basalt process changed during cancellation.'
    }
    & (Join-Path ([Environment]::SystemDirectory) 'taskkill.exe') /PID $worker.ProcessId /T /F
    if ($LASTEXITCODE -ne 0 -or -not $handle.WaitForExit(5000)) { throw 'Basalt startup cancellation failed.' }
    Write-Output 'Basalt startup cancelled.'
    exit 0
}

$admission = Enter-ModelAdmission
try {
    Assert-ModelIdle
    foreach ($path in $engine,$pack,$python) {
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { throw "Missing $path" }
    }
    $gitProgram = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'Git\cmd\git.exe'
    if (-not [IO.File]::Exists($gitProgram)) { throw "Missing Git: $gitProgram" }
    foreach ($file in 'basalt-responses-count.patch','basalt-responses-tools.patch') {
        $patch = Join-Path $PSScriptRoot $file
        & $gitProgram -C $sourceDir apply --reverse --check --quiet $patch
        if ($LASTEXITCODE -ne 0) {
            & $gitProgram -C $sourceDir apply $patch
            if ($LASTEXITCODE -ne 0) { throw "Cannot apply $file to the installed Basalt checkout." }
        }
    }
    $env:PATH = "$(Join-Path $runtime 'cuda-13.5\bin\arm64');$(Join-Path $runtime 'cuda-13.5\bin');$([Environment]::SystemDirectory)"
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
    $started = Get-CimInstance Win32_Process -Filter "ProcessId=$($process.Id)"
    if ($process.HasExited -or -not (Test-BasaltOwner $started $engine $pack)) {
        throw 'Cannot verify the Basalt worker after launch. Check the process before retrying.'
    }
    Write-Output "Basalt starting (PID $($process.Id)). Status: $url/health"
    Write-Output "Logs: $out and $err"
} finally {
    $admission.ReleaseMutex()
    $admission.Dispose()
}
