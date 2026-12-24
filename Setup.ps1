#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('Check','Prepare','Build')] [string]$Mode = 'Check',
    [ValidateSet('arm64','x64')] [string]$Arch,
    [switch]$Fetch,
    [string]$Packages, [string]$BuildDir, [string]$ReleasePackage, [string]$TestCodexAlternate,
    [string]$Python, [string]$Git, [string]$CMake, [string]$Qt,
    [string]$PlatformRoot, [string]$AndroidJar, [string]$AndroidJarSha256, [string]$Ninja,
    [string]$VisualStudio, [string]$FoundationDeps, [string]$ReaSource, [string]$BackendSource,
    [string]$FoundationSha256, [switch]$FoundationHashOnly,
    [string]$RustToolchain, [string]$CargoHome, [string]$CargoConfig,
    [switch]$WithLLVM,
    [switch]$WithDebugSDK
)
$ErrorActionPreference = 'Stop'
if ([Environment]::OSVersion.Platform -ne 'Win32NT') { throw 'Setup.ps1 requires Windows.' }
if ($Fetch -and $Mode -eq 'Check') { throw 'Check is read-only. Use -Mode Prepare or Build with -Fetch.' }

# Bootstrap only a registered machine interpreter or the explicitly selected
# binary. No Python launcher, shell aliases, PATH or active virtual environment.
function Get-AgentMachinePython {
    $machine = [Microsoft.Win32.RegistryKey]::OpenBaseKey('LocalMachine', 'Registry64')
    $root = $machine.OpenSubKey('SOFTWARE\Python\PythonCore')
    try {
        if (!$root) { return }
        $tags = $root.GetSubKeyNames() | Where-Object { $_ -match '^3\.(1[1-9]|[2-9][0-9])(-arm64)?$' } |
            Sort-Object { [version]($_.Split('-')[0]) } -Descending
        foreach ($tag in $tags) {
            $entry = $root.OpenSubKey("$tag\InstallPath")
            if (!$entry) { continue }
            try {
                $file = $entry.GetValue('ExecutablePath', $null, 'DoNotExpandEnvironmentNames')
                if (!$file) {
                    $dir = $entry.GetValue('', $null, 'DoNotExpandEnvironmentNames')
                    if ($dir) { $file = [IO.Path]::Combine($dir, 'python.exe') }
                }
                if ($file -match '^[a-zA-Z]:[\\/]' -and [IO.File]::Exists($file)) { return $file }
            } finally { $entry.Dispose() }
        }
    } finally {
        if ($root) { $root.Dispose() }
        $machine.Dispose()
    }
}
if (!$PSBoundParameters.ContainsKey('Python')) { $Python = Get-AgentMachinePython }
if ($Python -notmatch '^[A-Za-z]:[\\/]' -or $Python -notmatch '\.exe$' -or ![IO.File]::Exists($Python)) {
    Write-Output '[FAIL] Missing Python 3.11+ (3.14+ for ARM64). Install machine CPython or supply -Python with the absolute path to python.exe.'
    # Presence only. The Python preflight is responsible for verifying these.
    if (!$Packages) { $Packages = Join-Path $PSScriptRoot 'build-tools' }
    if (!$FoundationDeps) { $FoundationDeps = Join-Path $Packages 'agent-foundation\deps' }
    if (!$RustToolchain) { $RustToolchain = Join-Path $Packages 'rust\toolchain' }
    foreach ($name in 'Foundation','codex_source') {
        if (!(Test-Path -LiteralPath "$PSScriptRoot\$name\.git")) { Write-Output "[FAIL] Missing submodule: $name" }
    }
    $required = [ordered]@{
        'Git' = $Git
        'Visual Studio 2026 C++ and CRT' = $VisualStudio
        'Windows SDK' = $null
        'CMake/CTest' = $CMake
        'Qt 6 Widgets, Concurrent and Network' = $Qt
        'Foundation' = $FoundationDeps
        'Engineering' = "$Packages\agent-engineering"
    }
    if ($ReleasePackage) { $required['Codex Release'] = $ReleasePackage }
    else { $required['Rust'] = $RustToolchain }
    $required['REA'] = if ($ReaSource) { $ReaSource } else { "$Packages\rea" }
    $required['Windows backend'] = if ($BackendSource) { $BackendSource } else { "$Packages\rea-windows" }
    foreach ($item in $required.GetEnumerator()) {
        if ($item.Value -and ($item.Value -notmatch '^[A-Za-z]:[\\/]' -or !(Test-Path -LiteralPath $item.Value))) {
            Write-Output "[FAIL] Missing $($item.Key) path: $($item.Value)"
        } else {
            Write-Output "[UNVERIFIED] $($item.Key) requires Python preflight"
        }
    }
    exit 1
}
$options = @('--mode', $Mode.ToLowerInvariant())
foreach ($key in 'Arch','Packages','BuildDir','ReleasePackage','TestCodexAlternate','Git','CMake','Qt','VisualStudio','PlatformRoot','AndroidJar','AndroidJarSha256','Ninja','FoundationDeps','ReaSource','BackendSource','RustToolchain','CargoHome','CargoConfig') {
    if ($PSBoundParameters.ContainsKey($key)) {
        if ([string]::IsNullOrWhiteSpace($PSBoundParameters[$key])) { throw "Empty option -$key" }
        $options += @(('--' + $key.ToLowerInvariant()), $PSBoundParameters[$key])
    }
}
if ($Fetch) { $options += '--fetch' }
if ($WithLLVM) { $options += '--with-llvm' }
if ($FoundationHashOnly) { $options += '--foundation-hash-only' }
if ($FoundationSha256) { $options += @('--foundation-sha256', $FoundationSha256) }
if ($WithDebugSDK) { $options += '--with-debug-sdk' }
& $Python -I -S -B "$PSScriptRoot\AgentApp\Tools\Toolchains\prepare_windows.py" @options
exit $LASTEXITCODE
