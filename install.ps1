<#
.SYNOPSIS
    One-liner installer for victus-lite. Clones (or updates) the repository,
    runs setup.ps1 to check requirements / install w64devkit if needed / build
    victus.exe, and adds the install folder to User PATH.

.EXAMPLE
    irm https://raw.githubusercontent.com/dassel-avg-dev/victus-lite/main/install.ps1 | iex

.EXAMPLE
    & ([scriptblock]::Create((irm https://raw.githubusercontent.com/dassel-avg-dev/victus-lite/main/install.ps1))) -InstallDir "C:\Tools\victus-lite"
#>
[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:LOCALAPPDATA 'Programs\victus-lite'),
    [string]$RepoUrl = 'https://github.com/dassel-avg-dev/victus-lite.git',
    [string]$Branch = 'main',
    [switch]$NoPath
)

& {
    $ErrorActionPreference = 'Stop'

    function Write-Step($msg) { Write-Host "[*] $msg" -ForegroundColor Cyan }
    function Write-Ok($msg)   { Write-Host "[OK] $msg" -ForegroundColor Green }
    function Write-Warn($msg) { Write-Host "[WARN] $msg" -ForegroundColor Yellow }

    function Normalize-Path([string]$PathValue) {
        if ([string]::IsNullOrWhiteSpace($PathValue)) { return '' }
        try {
            return [System.IO.Path]::GetFullPath($PathValue.Trim()).TrimEnd('\', '/')
        } catch {
            return $PathValue.Trim().TrimEnd('\', '/')
        }
    }

    function Add-SessionPathEntry([string]$Dir) {
        $normDir = Normalize-Path $Dir
        if (-not $normDir) { return }
        $existing = @()
        if ($env:Path) {
            $existing = $env:Path -split ';' | Where-Object { $_ -ne '' }
        }
        $found = $false
        foreach ($entry in $existing) {
            if ((Normalize-Path $entry) -ieq $normDir) {
                $found = $true
                break
            }
        }
        if (-not $found) {
            $env:Path = "$Dir;$env:Path"
        }
    }

    function Find-GitExe {
        $cmd = Get-Command git -ErrorAction SilentlyContinue
        if ($cmd -and $cmd.Source) {
            return $cmd.Source
        }
        $candidates = @(
            (Join-Path $env:ProgramFiles 'Git\cmd\git.exe'),
            (Join-Path $env:LOCALAPPDATA 'Programs\Git\cmd\git.exe')
        )
        if (${env:ProgramFiles(x86)}) {
            $candidates += (Join-Path ${env:ProgramFiles(x86)} 'Git\cmd\git.exe')
        }
        foreach ($candidate in $candidates) {
            if ($candidate -and (Test-Path -LiteralPath $candidate)) {
                return $candidate
            }
        }
        return $null
    }

    Write-Step "Installing victus-lite..."

    if (-not [Environment]::Is64BitOperatingSystem) {
        throw "64-bit Windows is required."
    }

    $targetDir = [System.IO.Path]::GetFullPath($InstallDir)

    $gitExe = Find-GitExe
    if (-not $gitExe) {
        $winget = Get-Command winget -ErrorAction SilentlyContinue
        if ($winget) {
            Write-Step "Git not found. Attempting to install Git via winget..."
            & $winget.Source install --id Git.Git -e --source winget --accept-package-agreements --accept-source-agreements
            if ($LASTEXITCODE -ne 0) {
                Write-Warn "winget exited with code $LASTEXITCODE."
            }
            $gitExe = Find-GitExe
        }
    }

    if (-not $gitExe) {
        throw "Git is required to install victus-lite. Install Git (e.g. 'winget install Git.Git' or https://git-scm.com/download/win), open a new terminal, and re-run."
    }

    $parentDir = Split-Path -Parent $targetDir
    if ($parentDir -and -not (Test-Path -LiteralPath $parentDir)) {
        New-Item -ItemType Directory -Force -Path $parentDir | Out-Null
    }

    $shouldClone = $true
    if (Test-Path -LiteralPath $targetDir) {
        if (Test-Path -LiteralPath (Join-Path $targetDir '.git')) {
            $shouldClone = $false
            Write-Step "Checking existing repository in $targetDir..."
            $dirty = & $gitExe -C $targetDir status --porcelain
            if ($LASTEXITCODE -ne 0) {
                throw "git status failed with exit code $LASTEXITCODE in '$targetDir'."
            }
            if (@($dirty | Where-Object { -not [string]::IsNullOrWhiteSpace($_) }).Count -gt 0) {
                throw "Directory '$targetDir' has uncommitted local changes. Commit, stash, or remove it before updating."
            }

            Write-Step "Updating victus-lite (branch: $Branch)..."
            & $gitExe -C $targetDir fetch --depth 1 origin $Branch
            if ($LASTEXITCODE -ne 0) {
                throw "git fetch failed with exit code $LASTEXITCODE."
            }
            & $gitExe -C $targetDir checkout -B $Branch FETCH_HEAD
            if ($LASTEXITCODE -ne 0) {
                throw "git checkout failed with exit code $LASTEXITCODE."
            }
            Write-Ok "Updated victus-lite in $targetDir (branch: $Branch)"
        } elseif (@(Get-ChildItem -LiteralPath $targetDir -Force -ErrorAction SilentlyContinue).Count -eq 0) {
            $shouldClone = $true
        } else {
            throw "Directory '$targetDir' already exists and is not a git repository. Pass -InstallDir <path> or remove it first."
        }
    }

    if ($shouldClone) {
        Write-Step "Cloning $RepoUrl (branch: $Branch) into $targetDir..."
        & $gitExe clone --branch $Branch --depth 1 $RepoUrl $targetDir
        if ($LASTEXITCODE -ne 0) {
            throw "git clone failed with exit code $LASTEXITCODE."
        }
        Write-Ok "Cloned victus-lite into $targetDir (branch: $Branch)"
    }

    $setupScript = Join-Path $targetDir 'setup.ps1'
    if (-not (Test-Path -LiteralPath $setupScript)) {
        throw "setup.ps1 was not found at '$setupScript'."
    }

    Write-Step "Running setup.ps1..."
    $psExe = (Get-Process -Id $PID).Path
    $psArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', $setupScript)
    if (-not $NoPath) {
        $psArgs += '-AddToPath'
    }
    & $psExe @psArgs
    if ($LASTEXITCODE -ne 0) {
        throw "setup.ps1 failed with exit code $LASTEXITCODE."
    }

    if (-not $NoPath) {
        Add-SessionPathEntry $targetDir
    }
    $w64Bin = Join-Path $env:LOCALAPPDATA 'Programs\w64devkit\bin'
    if (Test-Path -LiteralPath $w64Bin) {
        Add-SessionPathEntry $w64Bin
    }

    Write-Ok "victus-lite installed to: $targetDir"
    Write-Host "Open Terminal (Admin) and run: victus status"
}
