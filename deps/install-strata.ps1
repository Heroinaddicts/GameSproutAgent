#requires -Version 5.1
[CmdletBinding()]
param([string]$Proxy, [switch]$VerifyOnly)

$ErrorActionPreference = 'Stop'
$env:WSL_UTF8 = '1'
$project = Split-Path -Parent $PSScriptRoot
$distro = 'Strata-Ubuntu'
$feed = Join-Path $project 'runtime/strata/feed'
$modelData = Join-Path $project 'Models/Strata'
$draftName = 'qwen3.8-flash-next-dflash2.q4_0-selq4.pack'
$draftHash = '4a42b98220ea7880664002c8edda1563aecbae754b762a2e2f31b2b91ee93ecd'

function Confirm-File([string]$Path, [string]$Hash) {
    if ((Get-FileHash -Algorithm SHA256 -LiteralPath $Path).Hash -ne $Hash) {
        throw "SHA-256 校验失败，保留文件供检查：$Path"
    }
}

function Get-Asset([string]$Url, [string]$Path, [string]$Hash) {
    if ([IO.File]::Exists($Path)) {
        Confirm-File $Path $Hash
        Write-Host "复用已校验文件：$Path"
        return
    }
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $Path))
    $partial = "$Path.part"
    if ([IO.File]::Exists($partial) -and (Get-FileHash -LiteralPath $partial).Hash -eq $Hash) {
        [IO.File]::Move($partial, $Path)
        return
    }
    Write-Host "下载并校验：$Path"
    $opts = @('--fail','--location','--show-error','--ssl-revoke-best-effort',
        '--retry','3','--connect-timeout','20','--speed-time','90','--speed-limit','1024',
        '--continue-at','-','--output',$partial)
    if ($Proxy) { $opts += @('--proxy',$Proxy) }
    & curl.exe @opts $Url
    if ($LASTEXITCODE -ne 0) { throw "下载中断，保留断点文件 $partial（curl $LASTEXITCODE）。" }
    Confirm-File $partial $Hash
    [IO.File]::Move($partial, $Path)
}

# 此步骤只检查文件布局。主模型的完整校验由 download-model.ps1 负责。
$manifest = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'qwen-q4-manifest.json') -Raw | ConvertFrom-Json
foreach ($part in $manifest.files) {
    $file = Join-Path $project ("Models/{0}/{1}" -f $manifest.directory,$part.name)
    if (-not [IO.File]::Exists($file) -or (Get-Item -LiteralPath $file).Length -ne $part.bytes) {
        throw "模型分片缺失或大小不符，请先运行 deps/download-model.ps1：$file"
    }
}

$installed = @(& wsl.exe --list --quiet)
if ($LASTEXITCODE -ne 0) { throw '需要安装并启用 WSL 2 后重试。' }
$installed = @($installed | ForEach-Object { ($_ -replace "\x00",'').Trim() })
if ($distro -notin $installed) {
    if ($VerifyOnly) { throw "缺少 WSL 发行版 $distro。" }
    $vmPath = Join-Path $project 'runtime/Strata-WSL'
    if (Test-Path -LiteralPath $vmPath) { throw "发行版尚未注册，但安装位置已经存在。请先核对其内容：$vmPath" }
    [void][IO.Directory]::CreateDirectory((Split-Path -Parent $vmPath))
    Write-Host "安装 Ubuntu 24.04 为独立 WSL 2 发行版 $distro，虚拟磁盘放在 $vmPath。"
    & wsl.exe --install -d Ubuntu-24.04 --name $distro --location $vmPath --version 2 --no-launch
    if ($LASTEXITCODE -ne 0) { throw 'WSL 安装未完成，请检查 WSL 版本、系统重启提示和发行版下载状态。' }
}
$wslArgs = @('-d',$distro,'-u','root','--cd',$project,'--exec')
$worker = 'deps/install-strata.sh'
& wsl.exe @wslArgs bash $worker preflight
if ($LASTEXITCODE -ne 0) { throw 'Strata 安装前置检查失败，见上方具体提示。' }
if ($VerifyOnly) {
    & wsl.exe @wslArgs bash $worker verify
    if ($LASTEXITCODE -ne 0) { throw '安装验证失败。' }
    return
}

[void][IO.Directory]::CreateDirectory($feed)
$lock = [IO.FileStream]::new((Join-Path $feed '.install.lock'),'OpenOrCreate','ReadWrite','None',4096,'DeleteOnClose')
try {
    & wsl.exe @wslArgs bash $worker runtime-ready
    if ($LASTEXITCODE -ne 0) {
        $release = 'https://github.com/Niko1221/Strata/releases/download/v0.2.24'
        $assets = [ordered]@{
            'install.sh'='d67f9fb21904dad2f19909452e67b79ba7f0fc93454b9447c3a02b91fc0002e4'
            'install-manifest.txt'='5b009f43d80e1c1e81cf850e9d8ca818a6f1cc4176de1b7540f9b36ce3abb52b'
            'strata-feed-linux-aarch64.json'='e464d8d789de3f6585e01a9e5a3cf91cad0b248c8ae8996d490522e42a9f3dea'
            'strata-feed-linux-aarch64.json.sig'='71b2c01c10b3a16b994ecad3126e70f348d28668f2f4162daf8c11266bb1798c'
            'strata-feed.json'='d82ab432f4f26a4322ab614260196cca6e2ffce5dd42b827f064f5bf7caffe8b'
            'strata-feed.json.sig'='047d3aed99e66ef671eeb4453dbb1cc065e5d6372e0b6cb9d3a597e00ccc416d'
            'strata-control-0.1.72-linux-aarch64.tar.gz'='b82762921c0bf5e72fcbf5569b1eea836322bf5d435107e73f97ae3e08382e9f'
            'strata-engine-0.1.72-linux-aarch64-cuda-cuda13.tar.gz'='1d0e10807fead040318160ba94dc37070bbd87a9369386933bad53cdbb69a4c8'
        }
        foreach ($asset in $assets.GetEnumerator()) {
            Get-Asset "$release/$($asset.Key)" (Join-Path $feed $asset.Key) $asset.Value
        }
    }
    $draft = Join-Path $modelData "dflash2/$draftName"
    if (Test-Path -LiteralPath $draft -PathType Leaf) {
        Confirm-File $draft $draftHash
        Write-Host '复用现有 DFlash2 草稿包。'
    } else {
        $source = Join-Path $modelData 'draft-source'
        $url = 'https://huggingface.co/incoai/Qwen3.8-Flash-Next-DFlash2/resolve/a22a1744e85c17364dcc54a6a420af7135d4c7f6'
        Get-Asset "$url/config.json" (Join-Path $source 'config.json') '2409575986f9ea24d455343eb469c0e6940def5edab1d1be503bb8eb4cc3b1b9'
        Get-Asset "$url/model.safetensors" (Join-Path $source 'model.safetensors') 'd6723f2a359eaf33ec0c95f22ae8edda896774020c552296a85e1913b4d3186f'
    }
    & wsl.exe @wslArgs bash $worker install
    if ($LASTEXITCODE -ne 0) { throw 'Strata 安装或模型准备失败，见上方具体提示。' }
    & (Join-Path $PSScriptRoot 'start-strata.ps1') -PrepareOnly
} finally {
    $lock.Dispose()
}
