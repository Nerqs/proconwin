#include "device_hider.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>

#include "proconwin_hide.h"

namespace procon {

const char* HideStateText(HideState s) {
  switch (s) {
    case HideState::Off: return "desligado";
    case HideState::Hidden: return "escondido dos jogos (só o controle de Xbox aparece)";
    case HideState::NotInstalled: return "filtro não instalado neste controle (os jogos veem os dois)";
    case HideState::Busy: return "outro ProconWin já escondeu este controle";
    case HideState::Failed: return "não consegui pedir para esconder";
  }
  return "?";
}

HideState DeviceHider::Claim(const std::string& hid_path) {
  Release();
  if (hid_path.empty()) return HideState::Failed;
  // Sem pedir leitura nem escrita: este handle só serve para o pedido, e o
  // filtro mantém o controle escondido enquanto ele estiver aberto.
  HANDLE h = CreateFileA(hid_path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
  if (h == INVALID_HANDLE_VALUE) return HideState::Failed;
  uint32_t magic = PROCONWIN_HIDE_MAGIC;
  uint32_t version = 0;
  DWORD got = 0;
  if (!DeviceIoControl(h, IOCTL_PROCONWIN_HIDE_CLAIM, &magic, sizeof(magic), &version,
                       sizeof(version), &got, nullptr)) {
    DWORD err = GetLastError();
    CloseHandle(h);
    return err == ERROR_BUSY ? HideState::Busy : HideState::NotInstalled;
  }
  handle_ = h;
  return HideState::Hidden;
}

void DeviceHider::Release() {
  if (!handle_) return;
  CloseHandle(static_cast<HANDLE>(handle_));
  handle_ = nullptr;
}

}  // namespace procon
