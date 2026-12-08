// Contrato entre o filtro ProconWinHide (modo usuário, UMDF2) e o ProconWin.
//
// O filtro fica em cima do próprio Pro Controller (a "coleção HID" que o
// Windows cria para ele). Enquanto ninguém pediu para esconder, ele só repassa
// tudo e o controle funciona como sem o filtro.
//
// Uso pelo ProconWin:
//  1. Abre o caminho HID do controle (o mesmo que o hidapi usa) com CreateFile.
//  2. Manda IOCTL_PROCONWIN_HIDE_CLAIM nesse handle. A partir daí, até esse
//     handle ser fechado:
//     - só o processo que pediu consegue abrir o controle; os outros
//       programas (jogos, Steam, DirectInput, GameInput...) recebem "acesso
//       negado" e não enxergam o Pro Controller, só o controle de Xbox;
//     - quem já estava com o controle aberto antes para de receber os botões
//       (as leituras ficam esperando) e o que ele escreve no controle é
//       descartado. Quando o ProconWin solta, as leituras voltam a andar.
//  3. Fecha o handle para mostrar o controle de novo (sair do programa, ou o
//     programa fechar sozinho: o Windows fecha o handle). O filtro reinicia o
//     dispositivo, e todo mundo enxerga o Pro Controller como se ele tivesse
//     acabado de conectar.
//
// Se o filtro não estiver instalado nesse controle, o IOCTL falha (o driver
// do Windows não conhece esse código) e nada muda.
#pragma once

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdint.h>
#endif

// FILE_DEVICE_UNKNOWN, METHOD_BUFFERED, FILE_ANY_ACCESS (o handle pode ser
// aberto sem pedir leitura nem escrita).
#define PROCONWIN_HIDE_CTL(fn) (((0x22u) << 16) | ((0u) << 14) | ((fn) << 2) | 0u)
#define IOCTL_PROCONWIN_HIDE_CLAIM PROCONWIN_HIDE_CTL(0xA51u)  // in: uint32 magic; out: uint32 versão

#define PROCONWIN_HIDE_MAGIC 0x48575043u  // "CPWH"
#define PROCONWIN_HIDE_VERSION 1u
