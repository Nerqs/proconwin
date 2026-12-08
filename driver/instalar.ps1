# Instala o driver do controle virtual (ProconWinXusb) sem modo de teste e
# sem mexer no Secure Boot.
#
# Rode na pasta do pacote, num PowerShell como Administrador:
#   powershell -ExecutionPolicy Bypass -File .\instalar.ps1
#
# O que ele faz:
#  1. Cria um certificado de assinatura que só existe neste PC.
#  2. Coloca esse certificado como confiável neste PC.
#  3. Assina o pacote do driver com ele.
#  4. Apaga a chave privada do certificado. Assim ninguém (nem um programa
#     malicioso) consegue usar esse certificado para assinar outra coisa.
#  5. Instala o driver e o filtro que esconde o Pro Controller original dos
#     jogos (ProconWinHide, também em modo usuário).
#
# Isso só funciona porque o driver roda em modo usuário (UMDF). Um driver de
# kernel continuaria exigindo a assinatura da Microsoft.

$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$driverDir = Join-Path $here 'driver'
$inf = Join-Path $driverDir 'ProconWinXusb.inf'
$cat = Join-Path $driverDir 'ProconWinXusb.cat'
$dll = Join-Path $driverDir 'ProconWinXusb.dll'
$hideDir = Join-Path $here 'driver-ocultar'
$hideInf = Join-Path $hideDir 'ProconWinHide.inf'
$hideCat = Join-Path $hideDir 'ProconWinHide.cat'
$hideDll = Join-Path $hideDir 'ProconWinHide.dll'
$hasHide = (Test-Path $hideInf) -and (Test-Path $hideCat) -and (Test-Path $hideDll)
$installer = Join-Path $here 'procon_install.exe'
$subject = 'CN=ProconWin (certificado local deste PC)'

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).
  IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
  Write-Host 'Abra o PowerShell como Administrador e rode de novo.' -ForegroundColor Red
  exit 1
}
foreach ($f in @($inf, $cat, $dll, $installer)) {
  if (-not (Test-Path $f)) {
    Write-Host "Arquivo não encontrado: $f" -ForegroundColor Red
    exit 1
  }
}

# Arquivos baixados da internet vêm marcados como "bloqueados".
Get-ChildItem -Recurse $here | Unblock-File

# Remove certificados de instalações anteriores.
foreach ($store in @('Root', 'TrustedPublisher')) {
  Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $subject | Remove-Item
}

Write-Host '1/5 Criando o certificado local...'
$cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $subject `
  -CertStoreLocation Cert:\LocalMachine\My -KeyExportPolicy NonExportable `
  -HashAlgorithm SHA256 -NotAfter (Get-Date).AddYears(20)

try {
  Write-Host '2/5 Marcando o certificado como confiável neste PC...'
  $cer = Join-Path $env:TEMP 'proconwin-local.cer'
  Export-Certificate -Cert $cert -FilePath $cer | Out-Null
  Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
  Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null
  Remove-Item $cer

  Write-Host '3/5 Assinando o driver...'
  $toSign = @($dll, $cat)
  if ($hasHide) { $toSign += @($hideDll, $hideCat) }
  foreach ($f in $toSign) {
    $sig = Set-AuthenticodeSignature -FilePath $f -Certificate $cert -HashAlgorithm SHA256
    if ($sig.Status -ne 'Valid') {
      throw "A assinatura de $f falhou: $($sig.StatusMessage)"
    }
  }
}
finally {
  Write-Host '4/5 Apagando a chave privada do certificado...'
  Remove-Item -Path "Cert:\LocalMachine\My\$($cert.Thumbprint)" -DeleteKey
}

Write-Host '5/5 Instalando o driver...'
& $installer install $inf
$code = $LASTEXITCODE
if ($code -ne 0 -and $code -ne 3010) {
  Write-Host 'A instalação falhou. Mande a mensagem acima.' -ForegroundColor Red
  exit 1
}

if ($hasHide) {
  Write-Host 'Instalando o filtro que esconde o Pro Controller original dos jogos...'
  & $installer install-hide $hideInf
  $hideCode = $LASTEXITCODE
  if ($hideCode -eq 3010) { $code = 3010 }
  elseif ($hideCode -ne 0) {
    # Não é fatal: sem o filtro, tudo funciona como antes (os jogos só veem os
    # dois controles).
    Write-Host 'O filtro não foi instalado; o controle virtual funciona mesmo assim.' -ForegroundColor Yellow
  }
}

# Serviço que esconde e mostra o Pro Controller (reinicia o controle no
# Windows, o que precisa de administrador).
$service = Join-Path $here 'procon_service.exe'
if (Test-Path $service) {
  Write-Host 'Instalando o serviço do ProconWin...'
  & $service install
  if ($LASTEXITCODE -ne 0) {
    Write-Host 'O serviço não foi instalado; o controle original não vai ser escondido.' -ForegroundColor Yellow
  }
}

Write-Host ''
Write-Host 'Pronto. Agora conecte o Pro Controller e abra o procon_tray.exe' -ForegroundColor Green
if ($code -eq 3010) {
  Write-Host 'O Windows pediu para reiniciar o computador para terminar.' -ForegroundColor Yellow
  exit 3010
}
