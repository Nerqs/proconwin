# Remove só o filtro que esconde o Pro Controller original (ProconWinHide).
# O controle volta para o driver do Windows e os jogos voltam a ver os dois
# controles. O controle de Xbox virtual continua instalado.
#
# Use se o Pro Controller parar de funcionar depois de instalar o filtro.
# Rode na pasta do ProconWin, num PowerShell como Administrador:
#   powershell -ExecutionPolicy Bypass -File .\remover-filtro.ps1

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).
  IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
  Write-Host 'Abra o PowerShell como Administrador e rode de novo.' -ForegroundColor Red
  exit 1
}

$current = $null
$removed = 0
foreach ($line in (pnputil /enum-drivers)) {
  if ($line -match '^\s*[^:]+:\s+(oem\d+\.inf)\s*$') { $current = $Matches[1] }
  elseif ($current -and $line -match 'proconwinhide\.inf') {
    pnputil /delete-driver $current /uninstall /force | Out-Host
    $current = $null
    $removed++
  }
}
if ($removed -eq 0) { Write-Host 'O filtro não estava instalado.' }
else { Write-Host 'Pronto. Desconecte e conecte o Pro Controller de novo.' -ForegroundColor Green }
