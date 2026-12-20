[CmdletBinding()]
param(
    [Parameter(ParameterSetName='Start')][switch]$PrepareOnly,
    [Parameter(ParameterSetName='Start')][ValidateRange(1,24576)][int]$ExpertCacheSlots,
    [Parameter(Mandatory, ParameterSetName='Stop')][switch]$Stop,
    [Parameter(ParameterSetName='Stop')][switch]$CheckOnly
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'model-admission.ps1')
$wslProgram = Join-Path ([Environment]::SystemDirectory) 'wsl.exe'
$curlProgram = Join-Path ([Environment]::SystemDirectory) 'curl.exe'
$env:WSL_UTF8 = '1'
$project = Split-Path -Parent $PSScriptRoot
$distro = 'Strata-Ubuntu'
$healthUrl = 'http://127.0.0.1:8081/health'

if ($Stop) {
    $running = @(& $wslProgram --list --running --quiet)
    if ($LASTEXITCODE -ne 0) { throw '无法查询 WSL 运行状态。' }
    if ($distro -notin @($running | ForEach-Object { ($_ -replace "\x00",'').Trim() })) {
        Write-Host 'Qwen 服务已停止。'
        exit 0
    }
    $options = @()
    if ($CheckOnly) { $options += '--check' }
    & $wslProgram -d $distro -u root --cd $project --exec /usr/bin/python3 -I -B deps/stop-strata.py @options
    exit $LASTEXITCODE
}

if (-not $PrepareOnly) {
    $reply = & $curlProgram --noproxy '*' --fail --silent --max-time 3 $healthUrl
    if ($LASTEXITCODE -eq 0) {
        $health = $reply | ConvertFrom-Json
        if ($health.service -ne 'strata' -or $health.model -ne 'qwen3.8-flash-next') {
            throw '8081 已由其他服务使用，请核对进程后再启动。'
        }
        if (-not $health.loaded -or $health.max_context -ne 131072) {
            throw "8081 上已有 Strata 实例，加载状态为 $($health.loaded)，上下文为 $($health.max_context)，请核对该实例。"
        }
        & $wslProgram -d $distro -u root --cd $project --exec /usr/bin/python3 -I -B deps/stop-strata.py --require-running
        if ($LASTEXITCODE -ne 0) { throw '无法确认运行中的 Strata 属于当前项目。' }
        Write-Host "Strata 已就绪，健康接口 $healthUrl，上下文 $($health.max_context)。"
        if ($PSBoundParameters.ContainsKey('ExpertCacheSlots')) { Write-Host '指定的专家缓存槽位仅在冷启动时应用。' }
        exit 0
    }
}

$linuxRoot = & $wslProgram -d $distro -u root --cd $project --exec /usr/bin/pwd -P
if ($LASTEXITCODE -ne 0 -or -not $linuxRoot) { throw "WSL 发行版 $distro 无法访问仓库，请先运行安装脚本。" }
$linuxRoot = ($linuxRoot -join '').Trim()
$model = 'Qwen3.8-Flash-Next-Q4_K_M'
$pack = 'Models/Strata/packs/unsloth-custom-qwen-q4-local'
$required = @(
    "$pack/dense.bin", "$pack/index.txt", "$pack/native_experts.txt",
    "$pack/tokenizer/vocab.json", "$pack/tokenizer/chat_template.jinja",
    'Models/Strata/dflash2/qwen3.8-flash-next-dflash2.q4_0-selq4.pack'
)
foreach ($i in 1..4) { $required += ('Models/{0}/{0}-{1:00000}-of-00004.gguf' -f $model,$i) }
foreach ($file in $required) {
    if (-not (Test-Path -LiteralPath (Join-Path $project $file) -PathType Leaf)) {
        throw "缺少文件 $file，请先运行 deps/download-model.ps1 和 deps/install-strata.ps1。"
    }
}

$template = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'strata-profile.json'))
$jsonRoot = ConvertTo-Json -InputObject $linuxRoot -Compress
$profile = $template.Replace('@PROJECT_ROOT@', $jsonRoot.Substring(1, $jsonRoot.Length - 2)) | ConvertFrom-Json
if ($PSBoundParameters.ContainsKey('ExpertCacheSlots')) {
    $slotOption = [Array]::IndexOf($profile.args, '--expert-cache')
    if ($slotOption -lt 0 -or $slotOption + 1 -ge $profile.args.Count) { throw '部署模板缺少 --expert-cache 参数。' }
    $profile.args[$slotOption + 1] = $ExpertCacheSlots.ToString([Globalization.CultureInfo]::InvariantCulture)
}
foreach ($key in 'args_written','args_derived') {
    $profile | Add-Member -NotePropertyName $key -NotePropertyValue $profile.args
}
$runtime = Join-Path $project 'runtime/strata'
[void][IO.Directory]::CreateDirectory($runtime)
$config = Join-Path $runtime 'qwen-local.json'
$newJson = $profile | ConvertTo-Json -Depth 8
if ($PrepareOnly -and [IO.File]::Exists($config) -and [IO.File]::ReadAllText($config) -ceq $newJson) {
    Write-Host "运行配置已就绪：$config"
    exit 0
}
$admission = Enter-ModelAdmission
try {
    Assert-ModelIdle
    if (-not [IO.File]::Exists($config) -or [IO.File]::ReadAllText($config) -cne $newJson) {
        $temp = Join-Path $runtime ([guid]::NewGuid().ToString() + '.tmp')
        try {
            [IO.File]::WriteAllText($temp, $newJson, [Text.UTF8Encoding]::new($false))
            if ([IO.File]::Exists($config)) {
                $backup = Join-Path $runtime ("qwen-local.{0}.bak" -f [guid]::NewGuid())
                [IO.File]::Replace($temp, $config, $backup)
            } else {
                try {
                    [IO.File]::Move($temp, $config)
                } catch [IO.IOException] {
                    # 同时首次启动时，另一进程可能已经发布了同一份完整配置。
                    if (-not [IO.File]::Exists($config) -or [IO.File]::ReadAllText($config) -cne $newJson) { throw }
                }
            }
        } finally {
            if ([IO.File]::Exists($temp)) { [IO.File]::Delete($temp) }
        }
    }
    if ($PrepareOnly) { Write-Host "运行配置已就绪：$config"; exit 0 }

    & $wslProgram -d $distro -u root --cd $project --exec /usr/bin/flock -n -E 73 /run/lock/localagent-strata-8081.lock /usr/bin/systemd-run --scope --quiet --property=MemoryHigh=10G /root/.local/bin/strata serve --offline --profile "$linuxRoot/runtime/strata/qwen-local.json" --host 127.0.0.1 --port 8081 --parallel 1
    $status = $LASTEXITCODE
    if ($status -eq 73) { throw 'Strata 启动锁已被占用，未启动新实例。' }
    exit $status
} finally {
    $admission.ReleaseMutex()
    $admission.Dispose()
}
