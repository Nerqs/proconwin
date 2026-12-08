// Pede ao filtro ProconWinHide para esconder o controle físico dos jogos
// enquanto o ProconWin usa ele (só o controle de Xbox virtual aparece).
// Veja driver/include/proconwin_hide.h.
#pragma once

#include <string>

namespace procon {

enum class HideState {
  Off,           // opção desligada (ou nenhum controle aberto)
  Hidden,        // escondido: os jogos só enxergam o controle de Xbox
  NotInstalled,  // o filtro não está neste controle (os jogos veem os dois)
  Busy,          // outro programa do ProconWin já escondeu este controle
  Failed,        // não deu para abrir o controle para pedir
};

const char* HideStateText(HideState s);

class DeviceHider {
 public:
  DeviceHider() = default;
  ~DeviceHider() { Release(); }
  DeviceHider(const DeviceHider&) = delete;
  DeviceHider& operator=(const DeviceHider&) = delete;

  // Esconde o controle deste caminho HID. Fica escondido até Release() (ou o
  // programa fechar).
  HideState Claim(const std::string& hid_path);
  // Mostra o controle de novo.
  void Release();

 private:
  void* handle_ = nullptr;
};

}  // namespace procon
