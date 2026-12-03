#requires -Version 5.1
<#
.SYNOPSIS
下载并校验现有 Strata 部署使用的四个 Q4_K_M 分片。完整性校验会顺序读取约 120 GB。
.EXAMPLE
pwsh -File deps/download-model.ps1 -Proxy http://127.0.0.1:7897
.EXAMPLE
pwsh -File deps/download-model.ps1 -VerifyOnly
#>
[CmdletBinding()]
param(
    [string] $ModelsDir = (Join-Path (Split-Path -Parent $PSScriptRoot) 'Models'),
    [string] $Proxy,
    [switch] $VerifyOnly
)

$ErrorActionPreference = 'Stop'
$manifest = Get-Content -Raw -Encoding UTF8 -LiteralPath (Join-Path $PSScriptRoot 'qwen-q4-manifest.json') | ConvertFrom-Json
$directory = [IO.Path]::GetFullPath((Join-Path $ModelsDir $manifest.directory))

function Confirm-Shard($Path, $Shard) {
    $file = Get-Item -LiteralPath $Path
    if ($file.Length -ne $Shard.bytes) {
        throw "$Path 长度异常，实际 $($file.Length) 字节，预期 $($Shard.bytes) 字节。请核对文件。"
    }
    Write-Host "计算 SHA-256：$($Shard.name)"
    $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash
    if ($actual -ne $Shard.sha256) {
        throw "$Path 校验失败。实际 $actual，预期 $($Shard.sha256)。请移走损坏文件后重试。"
    }
    Write-Host "校验通过：$($Shard.name)（$($file.Length) 字节）"
}

if (-not $VerifyOnly) {
    [IO.Directory]::CreateDirectory($directory) | Out-Null
}
foreach ($shard in $manifest.files) {
    $target = Join-Path $directory $shard.name
    if (Test-Path -LiteralPath $target -PathType Leaf) {
        Confirm-Shard $target $shard
        continue
    }
    if ($VerifyOnly) { throw "缺少分片：$target" }

    $partial = "$target.part"
    # 独占句柄随进程退出释放，防止两个脚本同时向同一分片追加内容。
    $lock = [IO.FileStream]::new("$partial.lock", 'OpenOrCreate', 'ReadWrite', 'None', 4096, [IO.FileOptions]::DeleteOnClose)
    try {
        if (Test-Path -LiteralPath $target -PathType Leaf) {
            Confirm-Shard $target $shard
            continue
        }
        $offset = if (Test-Path -LiteralPath $partial) { (Get-Item -LiteralPath $partial).Length } else { 0 }
        if ($offset -lt $shard.bytes) {
            $url = "https://huggingface.co/$($manifest.repository)/resolve/$($manifest.revision)/$($manifest.directory)/$($shard.name)"
            $opts = @('--location', '--fail', '--show-error', '--ssl-revoke-best-effort', '--connect-timeout', '20',
                '--retry', '3', '--speed-time', '90', '--speed-limit', '1024', '--continue-at', '-', '--output', $partial)
            if ($Proxy) { $opts += @('--proxy', $Proxy) }
            Write-Host "下载 $($shard.name)，从第 $offset 字节继续。"
            & curl.exe @opts $url
            if ($LASTEXITCODE -ne 0) { throw "下载失败（curl $LASTEXITCODE）。重试本脚本即可续传 $partial。" }
        }
        Confirm-Shard $partial $shard
        [IO.File]::Move($partial, $target)
    } finally {
        $lock.Dispose()
    }
}
Write-Host "四个分片均已通过校验：$directory"
