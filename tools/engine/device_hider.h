// Pede ao serviço ProconWinSvc para esconder o Pro Controller original dos
// jogos e da Steam (só o controle de Xbox aparece), e para mostrar de novo.
// Veja driver/include/proconwin_hide.h.
#pragma once

#include <string>

namespace procon {

enum class HideState {
  Off,           // opção desligada (ou controle que não dá para esconder)
  Hidden,        // escondido: os outros programas só enxergam o controle de Xbox
  NotInstalled,  // o filtro não está neste controle (os jogos veem os dois)
  NoService,     // o serviço do ProconWin não está rodando
  Failed,        // o serviço respondeu com erro
};

const char* HideStateText(HideState s);

// Esconde o controle deste caminho HID. O serviço reinicia o controle no
// Windows: quem estava com ele aberto (inclusive este programa) perde o
// acesso, então abra o controle só depois. detail recebe a mensagem de erro.
HideState HideDevice(const std::string& hid_path, std::string* detail = nullptr);

// Mostra de novo todos os controles que este programa escondeu (o serviço
// também faz isso sozinho se o programa fechar sem chamar).
void ShowAllDevices();

}  // namespace procon
