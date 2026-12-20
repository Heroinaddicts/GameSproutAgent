# Both Windows launchers share one GPU. The mutex covers configuration and
# process creation. Check the actual processes too, including after a launcher
# crash and before a detached Basalt worker opens its HTTP listener.
function Enter-ModelAdmission {
    $mutex = [Threading.Mutex]::new($false, 'Global\GameSproutAgent-LocalModelGPU')
    try {
        try { $owned = $mutex.WaitOne(0) }
        catch [Threading.AbandonedMutexException] { $owned = $true }
        if (-not $owned) { throw 'A local model is starting or running. Stop it before switching services.' }
        return $mutex
    } catch {
        $mutex.Dispose()
        throw
    }
}

function Get-BasaltWorker {
    Get-CimInstance Win32_Process -Filter "Name='python.exe' OR Name='basalt.exe'" -ErrorAction Stop |
        Where-Object {
            $_.Name -eq 'basalt.exe' -or
            ($_.CommandLine -match '(?:^|\s)-m\s+serve\.server(?:\s|$)' -and
             $_.CommandLine -match '\s--engine-bin\s' -and $_.CommandLine -match '\s--port\s+8082(?:\s|$)')
        }
}

function Test-BasaltOwner($Worker, [string]$Engine, [string]$Pack) {
    if ($Worker.Name -ne 'python.exe' -or
        $Worker.CommandLine -notmatch '\s-m\s+serve\.server\s' -or
        $Worker.CommandLine -notmatch '\s--port\s+8082(?:\s|$)') { return $false }
    # Verify complete argument values. A different checkout can have a
    # longer path containing the same directory or model filename.
    $engineArg = '\s--engine-bin\s+"?' + [regex]::Escape($Engine) + '"?(?:\s|$)'
    $packArg = '\s--model\s+"?' + [regex]::Escape($Pack) + '"?(?:\s|$)'
    return $Worker.CommandLine -match $engineArg -and $Worker.CommandLine -match $packArg
}

function Assert-ModelIdle {
    if ((Get-BasaltWorker) -or (Get-NetTCPConnection -State Listen -ErrorAction Stop |
            Where-Object { $_.LocalPort -in 8081,8082 })) {
        throw 'The local model GPU or a service port is occupied. Stop the current service first.'
    }
    # A surviving WSL process may own the lock before port forwarding is ready.
    $wslProgram = Join-Path ([Environment]::SystemDirectory) 'wsl.exe'
    if (-not [IO.File]::Exists($wslProgram)) { return }
    $env:WSL_UTF8 = '1'
    $running = @(& $wslProgram --list --running --quiet)
    if ($LASTEXITCODE -ne 0) { throw 'Cannot determine whether Strata is running.' }
    if ('Strata-Ubuntu' -in @($running | ForEach-Object { ($_ -replace "\x00",'').Trim() })) {
        & $wslProgram -d Strata-Ubuntu -u root --exec /usr/bin/flock -n /run/lock/localagent-strata-8081.lock /usr/bin/true
        if ($LASTEXITCODE -ne 0) { throw 'Strata owns the GPU or its process lock cannot be checked.' }
    }
}
