#include "procon/gamepad.h"

#include <hidapi.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>

#include "procon/controller.h"
#include "procon/eightbitdo.h"

namespace procon {

namespace {

constexpr float kDeadzone = 0.08f;
using Clock = std::chrono::steady_clock;

// Pro Controller: só repassa para a classe Controller.
class ProControllerPad : public Gamepad {
 public:
  explicit ProControllerPad(std::unique_ptr<Controller> c) : c_(std::move(c)) {}

  std::string Name() const override { return "Pro Controller"; }
  bool IsUsb() const override { return c_->IsUsb(); }
  std::string Path() const override { return c_->Path(); }
  std::string Id() const override {
    return c_->Info().mac.empty() ? c_->Path() : "pro:" + c_->Info().mac;
  }
  bool Initialize(std::string& error) override { return c_->Initialize(error); }

  int Poll(InputState& out, int timeout_ms) override {
    uint8_t buf[64];
    int n = c_->ReadReport(buf, sizeof(buf), timeout_ms);
    if (n < 0) return -1;
    if (n == 0 || buf[0] != kInputFull) return 0;
    return ParseFullReport(buf, static_cast<size_t>(n), c_->Cal(), kDeadzone, out) ? 1 : 0;
  }

  bool Rumble(uint8_t big, uint8_t little) override {
    if (!big && !little) return c_->SendRumble(kRumbleNeutral, kRumbleNeutral);
    // Motor forte = frequência baixa, fraco = alta.
    auto side = EncodeRumble(320.0f, little / 255.0f, 160.0f, big / 255.0f);
    return c_->SendRumble(side, side);
  }

  // Como no Switch: jogador 1 = 1 luz, jogador 2 = 2 luzes, e assim por diante.
  void SetPlayer(int player) override {
    c_->SetPlayerLights(static_cast<uint8_t>((1u << (player % 4 + 1)) - 1));
  }
  void SetHomeLight(bool on) override { c_->SetHomeLight(on); }
  bool CanPowerOff() const override { return !c_->IsUsb(); }
  bool PowerOff() override { return c_->PowerOff(); }
  bool NeedsWatchdog() const override { return true; }

 private:
  std::unique_ptr<Controller> c_;
};

// 8BitDo Ultimate 2 Wireless pelo Bluetooth.
class EightBitDoPad : public Gamepad {
 public:
  EightBitDoPad(hid_device* dev, std::string path) : dev_(dev), path_(std::move(path)) {}
  ~EightBitDoPad() override {
    if (rumble_) Rumble(0, 0);
    hid_close(dev_);
  }

  std::string Name() const override { return "8BitDo Ultimate 2"; }
  bool IsUsb() const override { return false; }
  std::string Path() const override { return path_; }

  bool Initialize(std::string& error) override {
    // Espera o primeiro relatório: pelo tamanho dá para saber se o firmware
    // manda giroscópio, bateria e aceita vibração (1.03 em diante). Logo
    // depois de conectar ele pode levar uns 250 ms.
    auto deadline = Clock::now() + std::chrono::milliseconds(1000);
    uint8_t buf[64];
    while (Clock::now() < deadline) {
      int n = hid_read_timeout(dev_, buf, sizeof(buf), 100);
      if (n < 0) break;
      if (n == 0) continue;
      full_ = static_cast<size_t>(n) >= k8BitDoFullReportSize;
      last_rx_ = Clock::now();
      return true;
    }
    error = "o 8BitDo não mandou nada; aperte um botão nele";
    return false;
  }

  int Poll(InputState& out, int timeout_ms) override {
    uint8_t buf[64];
    int n = hid_read_timeout(dev_, buf, sizeof(buf), timeout_ms);
    if (n < 0) return -1;
    auto now = Clock::now();
    if (n == 0) {
      // Mudo há um tempo: confere se o Windows ainda lista o controle (se ele
      // desligou, a leitura pode só ficar sem resposta em vez de dar erro).
      if (now - last_rx_ > std::chrono::seconds(3) &&
          now - last_check_ > std::chrono::seconds(3)) {
        last_check_ = now;
        if (!StillPresent()) return -1;
      }
      return 0;
    }
    last_rx_ = now;
    if (static_cast<size_t>(n) >= k8BitDoFullReportSize) full_ = true;
    return Parse8BitDoReport(buf, static_cast<size_t>(n), kDeadzone, out) ? 1 : 0;
  }

  bool Rumble(uint8_t big, uint8_t little) override {
    if (!full_) return false;  // firmware antigo não vibra
    // O motor fica no último valor, e no Bluetooth LE cada escrita é lenta:
    // só manda quando muda (ou de vez em quando, por garantia).
    auto now = Clock::now();
    if (big == last_big_ && little == last_little_ &&
        now - last_rumble_ < std::chrono::milliseconds(500)) {
      return true;
    }
    uint8_t msg[5] = {k8BitDoOutputRumble, big, little, 0, 0};
    rumble_ = big || little;
    last_big_ = big;
    last_little_ = little;
    last_rumble_ = now;
    return hid_write(dev_, msg, sizeof(msg)) >= 0;
  }

 private:
  bool StillPresent() const {
    hid_device_info* list = hid_enumerate(kVendor8BitDo, kProduct8BitDoUltimate2);
    bool found = false;
    for (const hid_device_info* d = list; d; d = d->next) {
      if (path_ == d->path) found = true;
    }
    hid_free_enumeration(list);
    return found;
  }

  hid_device* dev_;
  std::string path_;
  Clock::time_point last_rx_ = Clock::now();
  Clock::time_point last_check_ = Clock::now();
  bool full_ = false;
  bool rumble_ = false;
  uint8_t last_big_ = 0, last_little_ = 0;
  Clock::time_point last_rumble_{};
};

bool IsBluetooth(const hid_device_info* d) {
#if defined(HID_API_VERSION) && HID_API_VERSION >= HID_API_MAKE_VERSION(0, 13, 0)
  return d->bus_type == HID_API_BUS_BLUETOOTH;
#else
  return d->interface_number < 0;
#endif
}

bool IsUsbBus(const hid_device_info* d) {
#if defined(HID_API_VERSION) && HID_API_VERSION >= HID_API_MAKE_VERSION(0, 13, 0)
  return d->bus_type == HID_API_BUS_USB;
#else
  return d->interface_number >= 0;
#endif
}

// Prefere a coleção de controle (página 1, uso 5 = gamepad, 4 = joystick).
bool IsGamepadCollection(const hid_device_info* d) {
  return d->usage_page == 0x01 && (d->usage == 0x05 || d->usage == 0x04);
}

// Chave do controle físico no hidapi: o Windows dá um caminho para cada
// coleção HID do mesmo controle, então o caminho sozinho não serve para
// juntar as coleções. Usa o número de série (endereço Bluetooth) quando o
// Windows informa; senão tira do caminho a parte que muda entre coleções
// ("&col01" e o último trecho do ID da instância).
std::string PhysicalKey(const hid_device_info* d) {
  std::string s;
  if (d->serial_number && *d->serial_number) {
    for (const wchar_t* w = d->serial_number; *w; ++w) s += static_cast<char>(*w & 0x7F);
    return "sn:" + s;
  }
  s = d->path;
  for (auto& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  size_t col = s.find("&col");
  if (col != std::string::npos) s.erase(col, 6);
  // \\?\hid#<hardware id>#<instância>#{guid}: corta o último "&..." da instância.
  size_t a = s.find('#');
  size_t b = a == std::string::npos ? a : s.find('#', a + 1);
  size_t c = b == std::string::npos ? b : s.find('#', b + 1);
  if (c != std::string::npos) {
    size_t amp = s.rfind('&', c);
    if (amp != std::string::npos && amp > b) s.erase(amp, c - amp);
  }
  return s;
}

}  // namespace

std::vector<std::unique_ptr<Gamepad>> OpenNewGamepads(const std::set<std::string>& in_use,
                                                      std::string& error) {
  std::vector<std::unique_ptr<Gamepad>> out;
  bool found_any = false;

  // Pro Controllers: cada caminho é um controle.
  hid_device_info* list = hid_enumerate(kVendorNintendo, kProductProController);
  for (const hid_device_info* d = list; d; d = d->next) {
    found_any = true;
    if (in_use.count(d->path)) continue;
    auto c = std::make_unique<Controller>();
    std::string err;
    if (c->OpenPath(d->path, IsUsbBus(d), err)) {
      out.push_back(std::make_unique<ProControllerPad>(std::move(c)));
    } else {
      error = err;
    }
  }
  hid_free_enumeration(list);

  // 8BitDo pelo Bluetooth (pelo receptor 2.4G ele já é um controle de Xbox).
  // Um controle pode aparecer em mais de uma coleção: escolhe uma por controle.
  list = hid_enumerate(kVendor8BitDo, kProduct8BitDoUltimate2);
  std::vector<std::pair<std::string, const hid_device_info*>> picks;
  for (const hid_device_info* d = list; d; d = d->next) {
    if (!IsBluetooth(d)) continue;
    std::string key = PhysicalKey(d);
    auto it = std::find_if(picks.begin(), picks.end(),
                           [&](const auto& p) { return p.first == key; });
    if (it == picks.end()) picks.emplace_back(key, d);
    else if (IsGamepadCollection(d) && !IsGamepadCollection(it->second)) it->second = d;
  }
  for (const auto& p : picks) {
    found_any = true;
    // Já aberto por qualquer uma das coleções dele?
    bool busy = in_use.count(p.second->path) > 0;
    for (const hid_device_info* d = list; d && !busy; d = d->next) {
      if (IsBluetooth(d) && PhysicalKey(d) == p.first && in_use.count(d->path)) busy = true;
    }
    if (busy) continue;
    hid_device* dev = hid_open_path(p.second->path);
    if (!dev) {
      error = "achei o 8BitDo, mas não consegui abrir. Feche programas que estejam usando o controle";
      continue;
    }
    out.push_back(std::make_unique<EightBitDoPad>(dev, p.second->path));
  }
  hid_free_enumeration(list);

  if (!found_any) {
    error = "nenhum controle encontrado. Conecte o Pro Controller (cabo ou Bluetooth) "
            "ou o 8BitDo Ultimate 2 pelo Bluetooth";
  }
  return out;
}

std::vector<std::string> ListProControllerPaths() {
  std::vector<std::string> out;
  hid_device_info* list = hid_enumerate(kVendorNintendo, kProductProController);
  for (const hid_device_info* d = list; d; d = d->next) out.push_back(d->path);
  hid_free_enumeration(list);
  return out;
}

std::unique_ptr<Gamepad> OpenGamepad(std::string& error) {
  auto pads = OpenNewGamepads({}, error);
  if (pads.empty()) return nullptr;
  return std::move(pads.front());  // o Pro Controller vem primeiro
}

}  // namespace procon
