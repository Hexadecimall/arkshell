#Requires -Version 5.1
<#
.SYNOPSIS
    Install Ark Shell natively on Windows 10/11 (x86_64).
.EXAMPLE
    irm https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.ps1 | iex
.EXAMPLE
    $env:ARK_VERSION = "v0.8.0"; irm https://raw.githubusercontent.com/Hexadecimall/arkshell/main/install.ps1 | iex
#>

$ErrorActionPreference = 'Stop'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo = 'Hexadecimall/arkshell'
$InstallDir = if ($env:ARK_INSTALL_DIR) { $env:ARK_INSTALL_DIR } else { Join-Path $env:USERPROFILE '.local\bin' }
$ConfigDir  = Join-Path $env:USERPROFILE '.config\ark'
$SdkDir     = Join-Path $ConfigDir 'sdk'

$Tag = $env:ARK_VERSION
if (-not $Tag) {
    Write-Host "==> Checking latest Ark Shell release ..." -ForegroundColor Cyan
    $rel = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -Headers @{ 'User-Agent' = 'ark-installer' }
    $Tag = $rel.tag_name
}
if (-not $Tag) {
    throw "Could not determine latest Ark release tag. Set `$env:ARK_VERSION = 'v0.8.0' and retry."
}

$Ver = $Tag.TrimStart('v')
$Archive = "ark-$Ver-windows-x86_64.zip"
$BaseUrl = "https://github.com/$Repo/releases/download/$Tag"

$TmpDir = Join-Path ([System.IO.Path]::GetTempPath()) ("ark-install-" + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force -Path $TmpDir | Out-Null

try {
    $ZipPath = Join-Path $TmpDir $Archive
    $ShaPath = Join-Path $TmpDir "$Archive.sha256"

    Write-Host "==> Downloading $Archive ($Tag) ..." -ForegroundColor Cyan
    Invoke-WebRequest -Uri "$BaseUrl/$Archive" -OutFile $ZipPath -UseBasicParsing

    try {
        Invoke-WebRequest -Uri "$BaseUrl/$Archive.sha256" -OutFile $ShaPath -UseBasicParsing
        $Expected = ((Get-Content $ShaPath -Raw).Trim() -split '\s+')[0].ToLower()
        $Actual   = (Get-FileHash -Algorithm SHA256 -Path $ZipPath).Hash.ToLower()
        if ($Expected -and ($Actual -ne $Expected)) {
            throw "SHA-256 mismatch for $Archive!`n  expected: $Expected`n  actual:   $Actual"
        }
        Write-Host "==> SHA-256 verified ($Actual)" -ForegroundColor Green
    } catch {
        if ($_.Exception.Message -like 'SHA-256 mismatch*') { throw }
        Write-Warning "Could not download checksum file; continuing without SHA-256 verification."
    }

    $ExtractDir = Join-Path $TmpDir 'extracted'
    Expand-Archive -Path $ZipPath -DestinationPath $ExtractDir -Force

    $SrcRoot = Join-Path $ExtractDir "ark-$Ver-windows-x86_64"
    if (-not (Test-Path (Join-Path $SrcRoot 'ark.exe'))) {
        $Found = Get-ChildItem -Path $ExtractDir -Filter 'ark.exe' -Recurse | Select-Object -First 1
        if (-not $Found) { throw "ark.exe not found inside $Archive" }
        $SrcRoot = $Found.DirectoryName
    }

    New-Item -ItemType Directory -Force -Path $InstallDir | Out-Null
    $DestExe = Join-Path $InstallDir 'ark.exe'
    $NewExe  = Join-Path $InstallDir 'ark.exe.new'
    Copy-Item -Force (Join-Path $SrcRoot 'ark.exe') $NewExe
    if (Test-Path $DestExe) {
        try {
            Remove-Item -Force $DestExe -ErrorAction Stop
        } catch {
            $Backup = "$DestExe.old.$([DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds())"
            Move-Item -Force $DestExe $Backup
        }
    }
    Move-Item -Force $NewExe $DestExe

    $SrcSdk = Join-Path $SrcRoot 'sdk'
    if (Test-Path $SrcSdk) {
        New-Item -ItemType Directory -Force -Path $SdkDir | Out-Null
        Copy-Item -Recurse -Force (Join-Path $SrcSdk '*') $SdkDir
    }

    # Add install dir to User PATH if not already present
    $UserPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    if (-not $UserPath) { $UserPath = '' }
    $Parts = $UserPath -split ';' | Where-Object { $_ -ne '' }
    $HasDir = $false
    foreach ($p in $Parts) {
        if ($p.TrimEnd('\').ToLower() -eq $InstallDir.TrimEnd('\').ToLower()) {
            $HasDir = $true; break
        }
    }
    if (-not $HasDir) {
        $NewPath = if ($UserPath) { "$UserPath;$InstallDir" } else { $InstallDir }
        [Environment]::SetEnvironmentVariable('Path', $NewPath, 'User')
        $env:Path = "$env:Path;$InstallDir"
        Write-Host "==> Added $InstallDir to User PATH" -ForegroundColor Green
    }

    Write-Host "==> Provisioning ~/.config/ark/ark.config ..." -ForegroundColor Cyan
    & $DestExe --setup

    $VerOut = & $DestExe --version
    Write-Host ""
    Write-Host "installed:  $VerOut  ->  $DestExe" -ForegroundColor Green
    Write-Host "config:     $ConfigDir\ark.config  (run ``ark-config`` to edit, ``ark-reload`` to reload)"
    Write-Host "tip:        restart your terminal (or run ``ark``) to start using Ark Shell!"
} finally {
    Remove-Item -Recurse -Force $TmpDir -ErrorAction SilentlyContinue
}
