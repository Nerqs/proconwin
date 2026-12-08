#include "engine.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iterator>
#include <memory>
#include <set>

#include "desktop_input.h"
#include "device_hider.h"
#include "processes.h"
#include "procon/desktop.h"
#include "procon/gamepad.h"
#include "procon/gyro.h"
#include "procon/mapping.h"
#include "procon/protocol.h"
#include "procon/steam.h"
#include "xusb_feeder.h"

namespace procon {

namespace {

using Clock = std::chrono::steady_clock;

void MoveMouse(int dx, int dy) {
  if (dx == 0 && dy == 0) return;
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = dx;
  in.mi.dy = dy;
  in.mi.dwFlags = MOUSEEVENTF_MOVE;
  SendInput(1, &in, sizeof(in));
}

ProconwinReport ToReport(const XboxState& s) {
  ProconwinReport r{};
  r.buttons = s.buttons;
  r.left_trigger = s.left_trigger;
  r.right_trigger = s.right_trigger;
  r.lx = s.lx;
  r.ly = s.ly;
  r.rx = s.rx;
  r.ry = s.ry;
  return r;
}

}  // namespace

constexpr int kMaxPads = 4;  // o XInput vai até 4 jogadores

std::string DiagnosticsText(const EngineStatus& st, const Settings& cfg) {
  char buf[1024];
  std::string out;
  std::snprintf(buf, sizeof(buf),
                "Controles conectados: %d\n"
                "Driver: %s\n"
                "Pausado pela Steam: %s | modo computador: %s\n"
                "Giroscópio: %d | Steam: %d",
                static_cast<int>(st.pads.size()),
                st.driver_error.empty() ? "ok" : st.driver_error.c_str(), st.paused ? "sim" : "não",
                st.pc_mode ? "ligado" : "desligado", static_cast<int>(cfg.gyro),
                static_cast<int>(cfg.steam));
  out = buf;
  for (const PadStatus& p : st.pads) {
    std::snprintf(
        buf, sizeof(buf),
        "\n\n%s (%s) - jogador %d no XInput\n"
        "Controle original: %s\n"
        "Relatórios lidos: %llu\n"
        "Entregues ao driver: %llu | recusados: %llu (último erro %lu)\n"
        "Botões do Xbox agora: %s | analógico esq.: %d, %d\n"
        "Botões do controle agora: 0x%06X",
        p.pad_name.empty() ? "controle" : p.pad_name.c_str(), p.usb ? "USB" : "Bluetooth",
        p.player + 1, HideStateText(p.hide), static_cast<unsigned long long>(p.reports),
        static_cast<unsigned long long>(p.submits_ok),
        static_cast<unsigned long long>(p.submits_failed), p.last_error,
        XboxButtonsToString(p.xbox_buttons).c_str(), p.xbox_lx, p.xbox_ly,
        static_cast<unsigned>(p.buttons));
    out += buf;
  }
  return out;
}

// Um controle físico ligado a um controle de Xbox 360 virtual. Cada um roda
// na sua thread; quando o controle desconecta (ou desliga), a thread termina
// e o motor abre o controle de novo quando ele voltar.
class PadWorker {
 public:
  PadWorker(Engine& engine, int id, std::unique_ptr<Gamepad> pad)
      : engine_(engine), id_(id), pad_(std::move(pad)), path_(pad_->Path()), key_(pad_->Id()) {}
  ~PadWorker() { Stop(); }
  PadWorker(const PadWorker&) = delete;
  PadWorker& operator=(const PadWorker&) = delete;

  void Start() { thread_ = std::thread([this] { Run(); }); }
  void Stop() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
  }
  bool Done() const { return done_; }
  const std::string& Path() const { return path_; }
  const std::string& Key() const { return key_; }

 private:
  void Run();

  template <typename Fn>
  void SetStatus(Fn&& fn) {
    std::lock_guard<std::mutex> l(engine_.mu_);
    fn(engine_.pad_status_[id_]);
  }

  Engine& engine_;
  const int id_;
  std::unique_ptr<Gamepad> pad_;
  const std::string path_;
  const std::string key_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::atomic<bool> done_{false};
};

void PadWorker::Run() {
  Gamepad& pad = *pad_;
  Settings cfg;
  unsigned seen_version = ~0u;
  unsigned seen_recal = engine_.recalibrate_gen_;
  ButtonMap map{};
  GyroCalibrator gyro_cal;
  GyroOutput gyro_out(GyroSettings{});
  XusbFeeder virt;
  DeviceHider hider;
  bool hide_applied = false;  // já pediu (ou soltou) conforme a opção
  bool driver_error_shown = false;
  auto next_driver_try = Clock::now();

  InputState st;
  uint32_t prev_buttons = 0;
  auto last_report = Clock::now();  // último relatório completo
  int silent_resets = 0;  // vezes seguidas que o controle ficou mudo
  auto last_rumble = Clock::now();
  bool rumbling = false;
  int current_player = -1;
  bool home_held = false;
  auto home_since = Clock::now();
  bool capture_held = false;
  bool capture_toggled = false;  // já trocou o modo neste aperto
  auto capture_since = Clock::now();
  DesktopMapper desk;
  const auto t0 = Clock::now();
  const std::string name = pad.Name();

  {
    bool usb = pad.IsUsb();
    SetStatus([&](PadStatus& s) {
      s.connected = true;
      s.usb = usb;
      s.pad_name = name;
      s.battery_known = true;
    });
  }

  // Entrega um estado ao driver e conta o resultado (diagnóstico).
  auto submit = [&](const ProconwinReport& r) {
    bool ok = virt.Submit(r);
    unsigned long err = ok ? 0 : GetLastError();
    int player = virt.Player();
    SetStatus([&](PadStatus& s) {
      ++s.reports;
      if (ok) ++s.submits_ok;
      else {
        ++s.submits_failed;
        s.last_error = err;
      }
      s.xbox_buttons = r.buttons;
      s.xbox_lx = r.lx;
      s.xbox_ly = r.ly;
      s.player = player;
    });
  };

  while (!stop_) {
    auto now = Clock::now();

    // Configurações novas?
    if (engine_.settings_version_ != seen_version) {
      bool first = seen_version == ~0u;
      seen_version = engine_.settings_version_;
      Settings old = cfg;
      cfg = engine_.GetSettings();
      map = cfg.buttons;
      gyro_out.SetSettings(ToGyroSettings(cfg));
      gyro_out.Reset();
      if (first || old.home_light != cfg.home_light) pad.SetHomeLight(cfg.home_light);
      if (old.pc_mode && !cfg.pc_mode) SendDesktopFrame(desk.Release());
      if (old.hide_device != cfg.hide_device) hide_applied = false;
    }

    unsigned recal = engine_.recalibrate_gen_;
    if (recal != seen_recal) {
      seen_recal = recal;
      gyro_cal.StartManual();
    }

    // Controle de Xbox 360 virtual (aparece no Windows a partir daqui).
    if (!virt.IsOpen()) {
      if (now < next_driver_try) {
        Sleep(100);
        continue;
      }
      std::string err;
      bool all_busy = false;
      if (!virt.Open(err, &all_busy)) {
        if (!all_busy) {
          std::lock_guard<std::mutex> l(engine_.mu_);
          engine_.status_.driver_error = err;
        }
        if (!driver_error_shown) {
          engine_.Emit(EngineEvent::DriverError,
                       all_busy ? "O " + name + " ficou sem controle virtual. " + err : err);
        }
        driver_error_shown = true;
        next_driver_try = now + std::chrono::seconds(5);
        continue;
      }
      driver_error_shown = false;
      {
        std::lock_guard<std::mutex> l(engine_.mu_);
        engine_.status_.driver_error.clear();
      }
      engine_.Emit(EngineEvent::Info, "O " + name + " agora é um controle de Xbox 360.");
      current_player = -1;
    }

    // Esconde (ou mostra) o controle original conforme a opção. Só depois do
    // controle virtual abrir: sem ele, esconder deixaria o jogo sem controle.
    if (!hide_applied) {
      hide_applied = true;
      HideState hs = HideState::Off;
      if (cfg.hide_device) hs = hider.Claim(path_);
      else hider.Release();
      SetStatus([&](PadStatus& s) { s.hide = hs; });
      if (hs == HideState::NotInstalled && !engine_.hide_warned_.exchange(true)) {
        engine_.Emit(EngineEvent::Info,
                     "O filtro que esconde o controle original não está instalado no " + name +
                         "; alguns jogos podem ver dois controles. Reinstale o ProconWin.");
      }
    }

    int got = pad.Poll(st, 100);
    if (got < 0) {
      engine_.Emit(EngineEvent::Disconnected,
                   "O " + name + " desconectou. Esperando ele voltar...");
      break;
    }
    now = Clock::now();

    // Rumble vindo do jogo. Com a vibração desligada, o pedido é ignorado.
    uint8_t big_m = cfg.rumble ? virt.LargeMotor() : 0;
    uint8_t little_m = cfg.rumble ? virt.SmallMotor() : 0;
    if ((big_m || little_m) && now - last_rumble > std::chrono::milliseconds(15)) {
      pad.Rumble(big_m, little_m);
      last_rumble = now;
      rumbling = true;
    } else if (!big_m && !little_m && rumbling) {
      pad.Rumble(0, 0);
      rumbling = false;
    }

    // LED do jogador que o XInput atribuiu ao controle virtual.
    int player = virt.Player();
    if (player >= 0 && player != current_player) {
      pad.SetPlayer(player);
      current_player = player;
      SetStatus([&](PadStatus& s) { s.player = player; });
    }

    // O controle responde, mas não manda mais o relatório completo (0x30):
    // outro programa (um jogo que lê o controle sozinho, por exemplo) mudou o
    // modo dele. Configura de novo; se não voltar, reconecta do zero.
    if (got == 0 && pad.NeedsWatchdog() && now - last_report > std::chrono::seconds(2)) {
      std::string err;
      ++silent_resets;
      if (silent_resets <= 2 && pad.Initialize(err)) {
        pad.SetHomeLight(cfg.home_light);
        current_player = -1;  // acende o LED do jogador de novo
        engine_.Emit(EngineEvent::Info, "O " + name + " parou de mandar os botões; configurado de novo.");
      } else {
        engine_.Emit(EngineEvent::Info, "O " + name + " parou de mandar os botões; reconectando...");
        break;
      }
      last_report = Clock::now();
      continue;
    }
    if (got == 0) continue;

    SetStatus([&](PadStatus& s) {
      s.battery = st.battery_level;
      s.battery_known = st.battery_known;
      s.charging = st.charging;
      s.buttons = st.buttons;
      s.lx = st.lx;
      s.ly = st.ly;
      s.rx = st.rx;
      s.ry = st.ry;
    });

    silent_resets = 0;
    float dt = std::chrono::duration<float>(now - last_report).count();
    last_report = now;
    if (dt <= 0 || dt > 0.1f) dt = 1.0f / 66.0f;
    const int imu_n = std::min<int>(st.imu_count, static_cast<int>(st.imu.size()));
    for (int i = 0; i < imu_n; ++i) {
      gyro_cal.AddSample(st.imu[i], dt / imu_n);
      gyro_out.AddSample(gyro_cal.Correct(st.imu[i]), dt / imu_n);
    }

    uint32_t pressed = st.buttons & ~prev_buttons;
    prev_buttons = st.buttons;
    if (pressed) {
      // A janela mostra o controle que está sendo usado.
      std::lock_guard<std::mutex> l(engine_.mu_);
      engine_.last_active_pad_ = id_;
    }
    if (pressed & BtnCapture) {
      gyro_cal.StartManual();
      engine_.Emit(EngineEvent::Info, "Recalibrando o giroscópio, deixe o controle parado...");
    }

    // Segurar Captura por 1 s liga/desliga o modo computador.
    if (!(st.buttons & BtnCapture)) {
      capture_held = false;
    } else if (!capture_held) {
      capture_held = true;
      capture_toggled = false;
      capture_since = now;
    } else if (!capture_toggled && now - capture_since >= std::chrono::seconds(1)) {
      capture_toggled = true;
      if (cfg.pc_mode) SendDesktopFrame(desk.Release());
      cfg.pc_mode = !cfg.pc_mode;
      bool pc = cfg.pc_mode;
      {
        std::lock_guard<std::mutex> l(engine_.mu_);
        engine_.settings_.pc_mode = pc;
        engine_.status_.pc_mode = pc;
      }
      ++engine_.settings_version_;  // os outros controles também mudam
      if (cfg.rumble) {
        // Vibra uma vez para confirmar sem precisar olhar a tela.
        pad.Rumble(128, 128);
        Sleep(80);
        pad.Rumble(0, 0);
      }
      engine_.Emit(EngineEvent::PcModeChanged,
                   pc ? "Modo computador ligado: o controle é mouse e teclado."
                      : "Modo computador desligado: o controle de Xbox voltou.");
    }

    // Segurar HOME desliga o controle.
    if (!(st.buttons & BtnHome)) {
      home_held = false;
    } else if (!home_held) {
      home_held = true;
      home_since = now;
    } else if (now - home_since >= std::chrono::seconds(3)) {
      if (!pad.CanPowerOff()) {
        // O 8BitDo desliga sozinho (segurando o HOME dele) e não aceita o
        // comando; não avisa nada, porque o próprio controle já faz isso.
        if (pad.IsUsb()) {
          engine_.Emit(EngineEvent::Info,
                       "No cabo o controle não desliga (o USB mantém ele ligado). "
                       "Desconecte o cabo para desligar.");
        }
        home_held = false;
        home_since = now;
      } else {
        if (rumbling) pad.Rumble(0, 0);
        rumbling = false;
        pad.PowerOff();
        engine_.Emit(EngineEvent::PoweredOff,
                     "O " + name + " foi desligado. Aperte um botão nele para ligar de novo.");
        break;
      }
    }

    if (cfg.pc_mode) {
      // Modo computador: o controle de Xbox fica parado (nada apertado) e o
      // controle vira mouse e teclado.
      InputState pc = st;
      if (cfg.gyro == GyroMode::RightStick) {
        pc.rx += gyro_out.StickX();
        pc.ry += gyro_out.StickY();
      } else if (cfg.gyro == GyroMode::Mouse) {
        int dx, dy;
        gyro_out.TakeMouseDelta(dx, dy);
        MoveMouse(dx, dy);
      }
      double secs = std::chrono::duration<double>(now - t0).count();
      SendDesktopFrame(desk.Update(pc, cfg.pc_buttons, ToDesktopSettings(cfg), dt, secs));
      submit(ProconwinReport{});
      continue;
    }

    XboxState xs = MapToXbox(st, map);
    if (cfg.gyro == GyroMode::RightStick) {
      xs.rx = AxisToXbox(st.rx + gyro_out.StickX());
      xs.ry = AxisToXbox(st.ry + gyro_out.StickY());
    } else if (cfg.gyro == GyroMode::Mouse) {
      int dx, dy;
      gyro_out.TakeMouseDelta(dx, dy);
      MoveMouse(dx, dy);
    }
    submit(ToReport(xs));
  }

  // Solta tudo: o controle original volta a aparecer (para a Steam, por
  // exemplo), o controle virtual some do XInput, a vibração para.
  hider.Release();
  virt.Close();
  if (rumbling) pad.Rumble(0, 0);
  pad_.reset();
  SendDesktopFrame(desk.Release());
  {
    std::lock_guard<std::mutex> l(engine_.mu_);
    engine_.pad_status_.erase(id_);
    if (engine_.last_active_pad_ == id_) engine_.last_active_pad_ = -1;
  }
  done_ = true;
}

Engine::~Engine() { Stop(); }

void Engine::Start(const Settings& s, Listener listener) {
  Stop();
  {
    std::lock_guard<std::mutex> l(mu_);
    settings_ = s;
    status_ = EngineStatus{};
    status_.pc_mode = s.pc_mode;
    pad_status_.clear();
    last_active_pad_ = -1;
  }
  listener_ = std::move(listener);
  stop_ = false;
  ++settings_version_;
  thread_ = std::thread([this] { Run(); });
}

void Engine::Stop() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

void Engine::SetSettings(const Settings& s) {
  {
    std::lock_guard<std::mutex> l(mu_);
    settings_ = s;
    status_.pc_mode = s.pc_mode;
  }
  ++settings_version_;
}

Settings Engine::GetSettings() const {
  std::lock_guard<std::mutex> l(mu_);
  return settings_;
}

EngineStatus Engine::GetStatus() const {
  std::lock_guard<std::mutex> l(mu_);
  EngineStatus out = status_;
  std::vector<std::pair<int, const PadStatus*>> pads;
  for (const auto& kv : pad_status_) pads.emplace_back(kv.first, &kv.second);
  // Ordem dos jogadores; quem ainda não tem jogador vai para o fim.
  std::stable_sort(pads.begin(), pads.end(), [](const auto& a, const auto& b) {
    int pa = a.second->player < 0 ? 99 : a.second->player;
    int pb = b.second->player < 0 ? 99 : b.second->player;
    return pa < pb;
  });
  const PadStatus* primary = nullptr;
  for (const auto& p : pads) {
    out.pads.push_back(*p.second);
    if (p.first == last_active_pad_) primary = p.second;
  }
  if (!primary && !pads.empty()) primary = pads.front().second;
  if (primary) static_cast<PadStatus&>(out) = *primary;
  return out;
}

void Engine::Emit(EngineEvent e, const std::string& text) {
  if (listener_) listener_(e, text);
}

void Engine::Run() {
  Settings cfg;
  unsigned seen_version = ~0u;
  bool steam_game = false;
  std::string steam_game_name;
  bool paused = false;
  bool waiting_msg_shown = false;
  auto next_steam_check = Clock::now();
  auto next_scan = Clock::now();
  int next_worker_id = 0;

  std::vector<std::unique_ptr<PadWorker>> workers;
  // Caminhos do mesmo controle físico que já está aberto por outro caminho
  // (o Pro Controller no cabo e no Bluetooth ao mesmo tempo): caminho -> chave.
  std::map<std::string, std::string> duplicates;

  auto stop_all = [&]() {
    for (auto& w : workers) w->Stop();
    workers.clear();
    duplicates.clear();
  };

  while (!stop_) {
    auto now = Clock::now();

    if (settings_version_ != seen_version) {
      seen_version = settings_version_;
      Settings old = cfg;
      cfg = GetSettings();
      if (old.steam != cfg.steam) next_steam_check = now;
    }

    // A cada 2 s, procura jogo aberto pela Steam.
    if (cfg.steam == SteamMode::Auto && now >= next_steam_check) {
      std::string name;
      steam_game = FindSteamGame(ListProcesses(), &name);
      steam_game_name = name;
      next_steam_check = now + std::chrono::seconds(2);
    }

    bool want_pause = ShouldPause(cfg.steam, steam_game);
    if (want_pause != paused) {
      paused = want_pause;
      std::string game = cfg.steam == SteamMode::Always ? std::string() : steam_game_name;
      {
        std::lock_guard<std::mutex> l(mu_);
        status_.paused = paused;
        status_.steam_game = paused ? game : std::string();
      }
      if (paused) {
        stop_all();
        Emit(EngineEvent::Paused,
             game.empty() ? "Pausado: a Steam fica com o controle."
                          : "Pausado: jogo da Steam aberto (" + game +
                                "). O Steam Input fica com o controle.");
      } else {
        Emit(EngineEvent::Resumed, "Voltando: o controle de Xbox 360 virtual está ativo de novo.");
        next_scan = now;
        waiting_msg_shown = false;
      }
    }
    if (paused) {
      Sleep(200);
      continue;
    }

    // Tira da lista os controles que desconectaram (a thread já terminou).
    for (auto it = workers.begin(); it != workers.end();) {
      if ((*it)->Done()) {
        (*it)->Stop();
        std::string key = (*it)->Key();
        for (auto d = duplicates.begin(); d != duplicates.end();) {
          d = d->second == key ? duplicates.erase(d) : std::next(d);
        }
        it = workers.erase(it);
        next_scan = now + std::chrono::seconds(1);
      } else {
        ++it;
      }
    }

    // A cada 1 s, procura controles novos (ou que voltaram).
    if (now >= next_scan && static_cast<int>(workers.size()) < kMaxPads) {
      next_scan = now + std::chrono::seconds(1);
      std::set<std::string> in_use;
      for (const auto& w : workers) in_use.insert(w->Path());
      for (const auto& d : duplicates) in_use.insert(d.first);

      std::string err;
      auto found = OpenNewGamepads(in_use, err);
      for (auto& p : found) {
        if (stop_ || static_cast<int>(workers.size()) >= kMaxPads) break;
        std::string ierr;
        if (!p->Initialize(ierr)) {
          err = ierr;
          continue;
        }
        std::string key = p->Id();
        bool dup = std::any_of(workers.begin(), workers.end(),
                               [&](const auto& w) { return w->Key() == key; });
        if (dup) {
          duplicates[p->Path()] = key;
          continue;  // fecha este caminho; o controle já está aberto pelo outro
        }
        bool usb = p->IsUsb();
        std::string name = p->Name();
        auto w = std::make_unique<PadWorker>(*this, next_worker_id++, std::move(p));
        w->Start();
        workers.push_back(std::move(w));
        waiting_msg_shown = false;
        Emit(EngineEvent::Connected, name + " conectado (" + (usb ? "USB" : "Bluetooth") + ").");
      }
      if (workers.empty() && !waiting_msg_shown) {
        Emit(EngineEvent::Info, "Esperando o controle (" + err + ")...");
        waiting_msg_shown = true;
      }
    }

    Sleep(50);
  }

  stop_all();
}

}  // namespace procon
