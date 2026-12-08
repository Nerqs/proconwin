#include "device_hider.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "proconwin_hide.h"

namespace procon {

namespace {

// Manda uma linha e espera a resposta. false se o serviço não respondeu.
bool Call(const std::string& request, std::string& reply) {
  char buf[512];
  DWORD got = 0;
  // O serviço reinicia o controle antes de responder: pode levar uns segundos.
  if (!CallNamedPipeW(PROCONWIN_PIPE_NAME, const_cast<char*>(request.data()),
                      static_cast<DWORD>(request.size()), buf, sizeof(buf), &got, 15000)) {
    return false;
  }
  reply.assign(buf, got);
  return true;
}

}  // namespace

const char* HideStateText(HideState s) {
  switch (s) {
    case HideState::Off: return "não escondido";
    case HideState::Hidden: return "escondido (jogos e Steam só veem o controle de Xbox)";
    case HideState::NotInstalled: return "filtro não instalado neste controle (os jogos veem os dois)";
    case HideState::NoService: return "serviço do ProconWin parado (reinstale o ProconWin)";
    case HideState::Failed: return "não deu para esconder (veja servico.log na pasta do ProconWin)";
  }
  return "?";
}

HideState HideDevice(const std::string& hid_path, std::string* detail) {
  std::string reply;
  if (!Call("HIDE " + hid_path, reply)) return HideState::NoService;
  if (reply == "OK") return HideState::Hidden;
  if (reply == "NOFILTER") return HideState::NotInstalled;
  if (detail) *detail = reply;
  return HideState::Failed;
}

void ShowAllDevices() {
  std::string reply;
  Call("SHOWALL", reply);
}

}  // namespace procon
