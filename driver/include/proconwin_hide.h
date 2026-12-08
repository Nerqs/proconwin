// Contrato entre o filtro ProconWinHide (UMDF2, em cima do Pro Controller),
// o serviço ProconWinSvc (roda como SYSTEM) e o ProconWin.
//
// Como o Pro Controller é escondido:
//  1. O ProconWin pede ao serviço, pelo pipe PROCONWIN_PIPE_NAME:
//       "HIDE <caminho HID do controle>\n"
//     O serviço anota no registro do dispositivo (Device Parameters) o PID do
//     ProconWin (valor PROCONWIN_HIDE_OWNER_VALUE) e reinicia o dispositivo.
//     Ao reiniciar, todo programa que estava com o controle aberto (Steam,
//     jogos) perde o acesso, como se ele tivesse sido desconectado.
//  2. O filtro lê esse PID quando o dispositivo inicia. Enquanto esse
//     processo existir e for do ProconWin, só ele consegue abrir o controle;
//     os outros recebem "acesso negado" e só enxergam o controle de Xbox.
//  3. Ao sair, o ProconWin manda "SHOWALL\n". O serviço apaga o valor e
//     reinicia o dispositivo de novo: o Pro Controller "chega" e todo mundo
//     volta a enxergar. Se o ProconWin fechar sem avisar (travou, foi morto),
//     o serviço percebe sozinho e faz o mesmo.
//
// Respostas do serviço (uma linha): "OK", "NOFILTER" (o filtro não está
// neste controle) ou "ERR <motivo>".
#pragma once

#define PROCONWIN_PIPE_NAME L"\\\\.\\pipe\\ProconWinSvc"
#define PROCONWIN_SERVICE_NAME L"ProconWinSvc"
// REG_DWORD em "Device Parameters" do dispositivo: PID do ProconWin.
#define PROCONWIN_HIDE_OWNER_VALUE L"ProconWinOwnerPid"
// Provedor do driver (INF do filtro), para o serviço saber se o filtro está lá.
#define PROCONWIN_HIDE_PROVIDER L"ProconWin"
