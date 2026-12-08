// Motor do ProconWin: lê os controles físicos, alimenta um controle de Xbox
// 360 virtual para cada um, cuida do giroscópio, da Steam e da reconexão.
// Uma thread procura controles novos e cada controle conectado ganha a sua
// própria thread; o programa de console e o app da bandeja só mostram e
// mudam as configurações.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "device_hider.h"
#include "procon/settings.h"

namespace procon {

// Estado de um controle físico (e do controle de Xbox virtual dele).
struct PadStatus {
  bool connected = false;  // controle físico conectado e ativo
  bool usb = false;
  std::string pad_name;  // "Pro Controller", "8BitDo Ultimate 2"
  int battery = 0;  // 0 a 8 (8 = cheia)
  bool battery_known = true;  // false se o controle não informa a bateria
  bool charging = false;
  uint32_t buttons = 0;  // botões do Pro Controller apertados agora (bits Btn*)
  float lx = 0, ly = 0, rx = 0, ry = 0;  // analógicos agora (-1 a 1, Y para cima)
  HideState hide = HideState::Off;  // controle original escondido dos jogos?

  // Diagnóstico (para descobrir onde a entrada para).
  uint64_t reports = 0;         // relatórios do controle lidos
  uint64_t submits_ok = 0;      // estados entregues ao driver
  uint64_t submits_failed = 0;  // entregas recusadas pelo driver
  unsigned long last_error = 0; // erro do Windows na última entrega recusada
  uint16_t xbox_buttons = 0;    // botões do Xbox no último estado entregue
  int16_t xbox_lx = 0, xbox_ly = 0;
  int player = -1;              // jogador que o XInput deu ao controle virtual
};

// Os campos de PadStatus são do controle "principal": o último que teve um
// botão apertado (ou o de menor jogador). pads tem todos os conectados,
// ordenados pelo jogador.
struct EngineStatus : PadStatus {
  bool paused = false;  // pausado por causa da Steam
  bool pc_mode = false;  // modo computador ligado (mouse e teclado)
  std::string steam_game;  // jogo que causou a pausa (se houver)
  std::string driver_error;  // vazio se o driver está ok
  std::vector<PadStatus> pads;
};

enum class EngineEvent {
  Connected,
  Disconnected,
  PoweredOff,
  Paused,
  Resumed,
  DriverError,
  PcModeChanged,  // ligado ou desligado pelo controle (segurando Captura)
  Info,
};

// Texto do diagnóstico (bandeja e console mostram o mesmo).
std::string DiagnosticsText(const EngineStatus& st, const Settings& cfg);

class Engine {
 public:
  // Chamado da thread do motor. Deve retornar rápido.
  using Listener = std::function<void(EngineEvent, const std::string& text)>;

  Engine() = default;
  ~Engine();
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  void Start(const Settings& s, Listener listener);
  void Stop();

  void SetSettings(const Settings& s);
  Settings GetSettings() const;
  EngineStatus GetStatus() const;
  void RecalibrateGyro() { ++recalibrate_gen_; }

 private:
  friend class PadWorker;

  void Run();
  void Emit(EngineEvent e, const std::string& text);

  Listener listener_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<unsigned> recalibrate_gen_{0};
  std::atomic<unsigned> settings_version_{0};
  std::atomic<bool> hide_warned_{false};  // avisou que o filtro não está instalado
  mutable std::mutex mu_;
  Settings settings_;
  EngineStatus status_;               // campos globais (Steam, driver, modo computador)
  std::map<int, PadStatus> pad_status_;  // por controle (id do PadWorker)
  int last_active_pad_ = -1;           // último controle com botão apertado
};

}  // namespace procon
