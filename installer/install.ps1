#Requires -Version 5.1
<#
.SYNOPSIS
    Instalador de Blippy para Windows.
.DESCRIPTION
    Instala Blippy en %ProgramFiles%\Blippy, crea accesos directos en el Menú Inicio
    y en el Escritorio, y registra la app en Agregar/Quitar programas.
#>
[CmdletBinding()]
param(
    [switch]$Silent,
    [switch]$NoDesktopShortcut
)

$ErrorActionPreference = "Stop"

$AppName = "Blippy"
$AppDir = Join-Path $env:ProgramFiles $AppName
$ExeName = "Blippy.exe"
$StartMenuDir = Join-Path $env:ProgramData "Microsoft\Windows\Start Menu\Programs\$AppName"

# --- Verificar administrador ---
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) {
    Write-Host "Se necesitan permisos de administrador. Reiniciando..." -ForegroundColor Yellow
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "powershell.exe"
    $psi.Arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`" $(if ($Silent) { '-Silent' }) $(if ($NoDesktopShortcut) { '-NoDesktopShortcut' })"
    $psi.Verb = "runas"
    [System.Diagnostics.Process]::Start($psi) | Out-Null
    exit
}

# --- Cerrar Blippy si está corriendo ---
$running = Get-Process -Name "Blippy" -ErrorAction SilentlyContinue
if ($running) {
    Write-Host "Cerrando Blippy..." -ForegroundColor Yellow
    $running | Stop-Process -Force
    Start-Sleep -Seconds 2
}

# --- Crear directorio de instalación ---
if (Test-Path $AppDir) {
    Remove-Item $AppDir -Recurse -Force -ErrorAction SilentlyContinue
}
New-Item -ItemType Directory -Path $AppDir -Force | Out-Null

# --- Copiar archivos ---
$sourceDir = Split-Path -Parent $PSCommandPath
$exeSource = Join-Path $sourceDir $ExeName
if (-not (Test-Path $exeSource)) {
    Write-Host "No se encontró $ExeName en $sourceDir" -ForegroundColor Red
    exit 1
}
Copy-Item $exeSource (Join-Path $AppDir $ExeName) -Force

# --- Crear accesos directos ---
$WshShell = New-Object -ComObject WScript.Shell

# Menú Inicio
New-Item -ItemType Directory -Path $StartMenuDir -Force | Out-Null
$shortcut = $WshShell.CreateShortcut((Join-Path $StartMenuDir "$AppName.lnk"))
$shortcut.TargetPath = Join-Path $AppDir $ExeName
$shortcut.WorkingDirectory = $AppDir
$shortcut.Description = "Grabador de repeticiones instantáneas"
$shortcut.Save()

# Escritorio
if (-not $NoDesktopShortcut) {
    $desktop = [Environment]::GetFolderPath("Desktop")
    $shortcut = $WshShell.CreateShortcut((Join-Path $desktop "$AppName.lnk"))
    $shortcut.TargetPath = Join-Path $AppDir $ExeName
    $shortcut.WorkingDirectory = $AppDir
    $shortcut.Description = "Grabador de repeticiones instantáneas"
    $shortcut.Save()
}

# --- Registrar en Agregar/Quitar programas ---
$regPath = "HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\$AppName"
New-Item -Path $regPath -Force | Out-Null
Set-ItemProperty -Path $regPath -Name "DisplayName" -Value $AppName
Set-ItemProperty -Path $regPath -Name "UninstallString" -Value "powershell.exe -NoProfile -ExecutionPolicy Bypass -File `"$AppDir\uninstall.ps1`""
Set-ItemProperty -Path $regPath -Name "InstallLocation" -Value $AppDir
Set-ItemProperty -Path $regPath -Name "DisplayIcon" -Value (Join-Path $AppDir $ExeName)
Set-ItemProperty -Path $regPath -Name "Publisher" -Value "Blippy Contributors"
Set-ItemProperty -Path $regPath -Name "DisplayVersion" -Value "0.5.2"

# --- Crear script de desinstalación ---
$uninstallScript = @"
`$ErrorActionPreference = 'SilentlyContinue'
Stop-Process -Name 'Blippy' -Force
Remove-Item '$AppDir' -Recurse -Force
Remove-Item '$StartMenuDir' -Recurse -Force
`$desktop = [Environment]::GetFolderPath('Desktop')
Remove-Item (Join-Path `$desktop 'Blippy.lnk') -Force
Remove-Item 'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\Blippy' -Recurse -Force
Write-Host 'Blippy desinstalado.'
"@
Set-Content -Path (Join-Path $AppDir "uninstall.ps1") -Value $uninstallScript

# --- Inicio con Windows (opcional) ---
# Se configura desde la app

if (-not $Silent) {
    Write-Host ""
    Write-Host "Blippy instalado en $AppDir" -ForegroundColor Green
    Write-Host "Acceso directo creado en el Menú Inicio." -ForegroundColor Green
    if (-not $NoDesktopShortcut) {
        Write-Host "Acceso directo creado en el Escritorio." -ForegroundColor Green
    }
    Write-Host ""
    Write-Host "Presioná Enter para salir..."
    Read-Host
}
