<#
.SYNOPSIS
    One-liner uninstaller for victus-lite. Restores hardware defaults, removes
    the scheduled task and ProgramData config, cleans PATH entries, and removes
    the install directory. Keeps w64devkit unless -RemoveCompiler is specified.

.EXAMPLE
    # Run in Terminal (Admin) to restore BIOS defaults and remove startup task & config
    irm https://raw.githubusercontent.com/dassel-avg-dev/victus-lite/main/uninstall.ps1 | iex

.EXAMPLE
    & ([scriptblock]::Create((irm https://raw.githubusercontent.com/dassel-avg-dev/victus-lite/main/uninstall.ps1))) -RemoveCompiler
#>
[CmdletBinding()]
param(
    [string]$InstallDir = '',
    [switch]$RemoveCompiler
)

& {
    $ErrorActionPreference = 'Stop'

    function Write-Step($msg) { Write-Host "[*] $msg" -ForegroundColor Cyan }
    function Write-Ok($msg)   { Write-Host "[OK] $msg" -ForegroundColor Green }
    function Write-Warn($msg) { Write-Host "[WARN] $msg" -ForegroundColor Yellow }
    function Write-Info($msg) { Write-Host "[INFO] $msg" -ForegroundColor Gray }

    function Normalize-Path([string]$PathValue) {
        if ([string]::IsNullOrWhiteSpace($PathValue)) { return '' }
        try {
            return [System.IO.Path]::GetFullPath($PathValue.Trim()).TrimEnd('\', '/')
        } catch {
            return $PathValue.Trim().TrimEnd('\', '/')
        }
    }

    function Test-IsSafeTargetDir([string]$Dir) {
        $norm = Normalize-Path $Dir
        if (-not $norm -or $norm.Length -le 3) { return $false }

        try {
            $root = Normalize-Path ([System.IO.Path]::GetPathRoot($norm))
            if ($root -ieq $norm) { return $false }
        } catch {
            return $false
        }

        $protected = @(
            $env:USERPROFILE,
            $env:LOCALAPPDATA,
            (Join-Path $env:LOCALAPPDATA 'Programs'),
            $env:ProgramFiles,
            ${env:ProgramFiles(x86)},
            $env:SystemRoot,
            $env:ProgramData
        )
        foreach ($p in $protected) {
            if ($p -and (Normalize-Path $p) -ieq $norm) {
                return $false
            }
        }
        return $true
    }

    function Invoke-NativeCapture([string]$Exe, [string[]]$Arguments) {
        $prev = $ErrorActionPreference
        $ErrorActionPreference = 'Continue'
        try {
            $out = & $Exe @Arguments 2>&1
            $rc = $LASTEXITCODE
        } finally {
            $ErrorActionPreference = $prev
        }
        $text = (($out | ForEach-Object { "$_" }) -join "`n").Trim()
        return [PSCustomObject]@{
            ExitCode = $rc
            Output   = $text
        }
    }

    function Remove-PathEntry([string]$Dir, [string]$Scope) {
        $normTarget = Normalize-Path $Dir
        if (-not $normTarget) { return $false }

        $removedFromEnv = $false
        $current = [Environment]::GetEnvironmentVariable('Path', $Scope)
        if ($current) {
            $parts = $current -split ';' | Where-Object { $_ -ne '' }
            $kept = @($parts | Where-Object { (Normalize-Path $_) -ine $normTarget })
            if ($kept.Count -ne $parts.Count) {
                [Environment]::SetEnvironmentVariable('Path', ($kept -join ';'), $Scope)
                $removedFromEnv = $true
            }
        }

        if ($env:Path) {
            $sessionParts = $env:Path -split ';' | Where-Object { $_ -ne '' }
            $sessionKept = @($sessionParts | Where-Object { (Normalize-Path $_) -ine $normTarget })
            if ($sessionKept.Count -ne $sessionParts.Count) {
                $env:Path = ($sessionKept -join ';')
            }
        }

        return $removedFromEnv
    }

    function Remove-DirectoryForce([string]$Dir) {
        $normDir = Normalize-Path $Dir
        $normPwd = Normalize-Path $PWD.Path
        if ($normDir -and $normPwd -and ($normPwd -ieq $normDir -or $normPwd.StartsWith("$normDir\", [System.StringComparison]::OrdinalIgnoreCase))) {
            Set-Location -LiteralPath $env:USERPROFILE
        }

        Get-ChildItem -LiteralPath $Dir -Recurse -Force -ErrorAction SilentlyContinue | ForEach-Object {
            if (-not $_.PSIsContainer -and ($_.Attributes -band [System.IO.FileAttributes]::ReadOnly)) {
                $_.Attributes = $_.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)
            }
        }

        Remove-Item -LiteralPath $Dir -Recurse -Force
    }

    Write-Step "Uninstalling victus-lite..."

    $isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
        [Security.Principal.WindowsBuiltInRole]::Administrator
    )
    $needsAdminCleanup = $false

    $explicitInstallDir = -not [string]::IsNullOrWhiteSpace($InstallDir)
    $defaultInstallDir = Join-Path $env:LOCALAPPDATA 'Programs\victus-lite'
    $targetDir = [System.IO.Path]::GetFullPath($(if ($explicitInstallDir) { $InstallDir } else { $defaultInstallDir }))

    if (-not (Test-IsSafeTargetDir $targetDir)) {
        throw "Refusing to remove unsafe directory path: $targetDir"
    }

    # Locate victus.exe before removing files
    $victusExe = $null
    $candidateExe = Join-Path $targetDir 'victus.exe'
    if (Test-Path -LiteralPath $candidateExe) {
        $victusExe = $candidateExe
    } elseif (-not $explicitInstallDir) {
        $cmd = Get-Command victus.exe -ErrorAction SilentlyContinue
        if ($cmd -and $cmd.Source -and (Test-Path -LiteralPath $cmd.Source)) {
            $victusExe = $cmd.Source
        }
    }

    # Step A: Restore hardware defaults
    if ($victusExe) {
        if ($isAdmin) {
            Write-Step "Restoring BIOS defaults via $victusExe restore..."
            $res = Invoke-NativeCapture $victusExe @('restore')
            if ($res.ExitCode -eq 0) {
                Write-Ok "Restored Balanced mode and Auto fans."
            } else {
                Write-Warn "victus restore exited with code $($res.ExitCode) ($($res.Output)). Continuing cleanup..."
            }
        } else {
            Write-Warn "Not running as Administrator; skipped restoring BIOS defaults (victus restore)."
            $needsAdminCleanup = $true
        }
    }

    # Step B: Remove Scheduled Task 'victus-lite'
    $queryRes = Invoke-NativeCapture 'schtasks.exe' @('/Query', '/TN', 'victus-lite')
    if ($queryRes.ExitCode -eq 0 -or $queryRes.Output -match 'Access is denied') {
        $delRes = Invoke-NativeCapture 'schtasks.exe' @('/Delete', '/TN', 'victus-lite', '/F')
        if ($delRes.ExitCode -eq 0) {
            Write-Ok "Removed Scheduled Task 'victus-lite'."
        } else {
            Write-Warn "Could not remove Scheduled Task 'victus-lite' ($($delRes.Output)). Run in Terminal (Admin) to remove it."
            $needsAdminCleanup = $true
        }
    } else {
        Write-Ok "Scheduled Task 'victus-lite' not present."
    }

    # Step C: Remove %ProgramData%\victus-lite
    $programDataDir = Join-Path $env:ProgramData 'victus-lite'
    if (Test-Path -LiteralPath $programDataDir) {
        try {
            Remove-DirectoryForce $programDataDir
            Write-Ok "Removed config directory: $programDataDir"
        } catch {
            Write-Warn "Could not remove '$programDataDir' ($($_.Exception.Message)). Run in Terminal (Admin) to remove it."
            $needsAdminCleanup = $true
        }
    } else {
        Write-Ok "Config directory not present ($programDataDir)."
    }

    # Step D: Clean PATH entries
    if (Remove-PathEntry $targetDir 'User') {
        Write-Ok "Removed from User PATH: $targetDir"
    }

    if (-not $explicitInstallDir) {
        $normTarget = Normalize-Path $targetDir
        $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
        if ($userPath) {
            $entries = $userPath -split ';' | Where-Object { $_ -ne '' }
            foreach ($entry in $entries) {
                $normEntry = Normalize-Path $entry
                if (-not $normEntry -or $normEntry -ieq $normTarget) { continue }
                $entryExe = Join-Path $entry 'victus.exe'
                if (Test-Path -LiteralPath $entryExe) {
                    if (Remove-PathEntry $entry 'User') {
                        Write-Warn "Removed custom victus-lite path from User PATH: $entry (folder left intact; delete manually if no longer needed)."
                    }
                }
            }
        }
    }

    $machinePath = [Environment]::GetEnvironmentVariable('Path', 'Machine')
    if ($machinePath) {
        $normTarget = Normalize-Path $targetDir
        $hasMachineEntry = $false
        foreach ($entry in ($machinePath -split ';' | Where-Object { $_ -ne '' })) {
            if ((Normalize-Path $entry) -ieq $normTarget) {
                $hasMachineEntry = $true
                break
            }
        }
        if ($hasMachineEntry) {
            if ($isAdmin) {
                if (Remove-PathEntry $targetDir 'Machine') {
                    Write-Ok "Removed from Machine PATH: $targetDir"
                }
            } else {
                Write-Warn "Found '$targetDir' in Machine PATH; run in Terminal (Admin) to remove it."
                $needsAdminCleanup = $true
            }
        }
    }

    # Step E: Remove install directory
    if (Test-Path -LiteralPath $targetDir) {
        Remove-DirectoryForce $targetDir
        Write-Ok "Removed install directory: $targetDir"
    } else {
        Write-Ok "Install directory not present ($targetDir)."
    }

    # Step F: Optional compiler removal
    $w64Dir = Join-Path $env:LOCALAPPDATA 'Programs\w64devkit'
    $w64Bin = Join-Path $w64Dir 'bin'
    if ($RemoveCompiler) {
        if (Remove-PathEntry $w64Bin 'User') {
            Write-Ok "Removed from User PATH: $w64Bin"
        }
        if (Test-Path -LiteralPath $w64Dir) {
            Remove-DirectoryForce $w64Dir
            Write-Ok "Removed w64devkit compiler: $w64Dir"
        } else {
            Write-Ok "w64devkit compiler not present ($w64Dir)."
        }
    } else {
        if (Test-Path -LiteralPath $w64Dir) {
            Write-Info "Kept w64devkit compiler at $w64Dir (pass -RemoveCompiler to remove it too)."
        }
    }

    # Step G: Summary
    if ($needsAdminCleanup) {
        Write-Warn "Uninstall partially completed. Re-run in Terminal (Admin) to finish restoring BIOS defaults and removing any remaining system task/config."
    } else {
        Write-Ok "victus-lite has been uninstalled."
    }
}
