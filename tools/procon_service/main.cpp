// procon_service (ProconWinSvc): serviço do Windows que esconde e mostra o
// Pro Controller a pedido do ProconWin.
//
// Por que um serviço: para esconder o controle de quem já está com ele aberto
// (Steam, jogos) e para mostrar de novo quando o ProconWin fecha, o
// dispositivo precisa ser reiniciado no Windows, e isso só um administrador
// faz. O ProconWin roda como usuário comum; o serviço roda como SYSTEM e só
// aceita pedidos dos programas que estão na mesma pasta que ele.
//
// Protocolo: veja driver/include/proconwin_hide.h.
//
// Uso (terminal como Administrador; o instalar.ps1 já faz isso):
//   procon_service install     registra e inicia o serviço
//   procon_service uninstall   para e remove
//   procon_service console     roda no terminal (para testar)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>
#include <initguid.h>  // antes do devpkey.h: define as chaves DEVPKEY_*
#include <devpkey.h>
#include <sddl.h>

#include <cstdarg>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "proconwin_hide.h"

namespace {

SERVICE_STATUS_HANDLE g_status_handle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stop_event = nullptr;
FILE* g_log = nullptr;

std::wstring ExeDir() {
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::wstring s(buf, n);
  size_t slash = s.find_last_of(L"\\/");
  return slash == std::wstring::npos ? s : s.substr(0, slash);
}

void Log(const char* fmt, ...) {
  if (!g_log) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::fprintf(g_log, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(g_log, fmt, ap);
  va_end(ap);
  std::fputc('\n', g_log);
  std::fflush(g_log);
}

std::string Narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) s += (c < 128) ? static_cast<char>(c) : '?';
  return s;
}

std::wstring Widen(const std::string& s) {
  if (s.empty()) return {};
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
  return w;
}

// ---------------------------------------------------------------------------
// Dispositivos

bool InstanceIdFromInterface(const std::wstring& path, std::wstring& id) {
  DEVPROPTYPE type;
  wchar_t buf[512] = {};
  ULONG size = sizeof(buf);
  if (CM_Get_Device_Interface_PropertyW(path.c_str(), &DEVPKEY_Device_InstanceId, &type,
                                        reinterpret_cast<PBYTE>(buf), &size, 0) != CR_SUCCESS) {
    return false;
  }
  id = buf;
  return true;
}

bool Locate(const std::wstring& id, DEVINST& dn, bool include_absent) {
  return CM_Locate_DevNodeW(&dn, const_cast<DEVINSTID_W>(id.c_str()),
                            include_absent ? CM_LOCATE_DEVNODE_PHANTOM
                                           : CM_LOCATE_DEVNODE_NORMAL) == CR_SUCCESS;
}

bool HasOurFilter(DEVINST dn) {
  DEVPROPTYPE type;
  wchar_t buf[128] = {};
  ULONG size = sizeof(buf);
  if (CM_Get_DevNode_PropertyW(dn, &DEVPKEY_Device_DriverProvider, &type,
                               reinterpret_cast<PBYTE>(buf), &size, 0) != CR_SUCCESS) {
    return false;
  }
  return _wcsicmp(buf, PROCONWIN_HIDE_PROVIDER) == 0;
}

bool SetOwner(DEVINST dn, DWORD pid) {
  HKEY key;
  if (CM_Open_DevNode_Key(dn, KEY_SET_VALUE, 0, RegDisposition_OpenAlways, &key,
                          CM_REGISTRY_HARDWARE) != CR_SUCCESS) {
    return false;
  }
  LSTATUS st;
  if (pid) {
    st = RegSetValueExW(key, PROCONWIN_HIDE_OWNER_VALUE, 0, REG_DWORD,
                        reinterpret_cast<const BYTE*>(&pid), sizeof(pid));
  } else {
    st = RegDeleteValueW(key, PROCONWIN_HIDE_OWNER_VALUE);
    if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
  }
  RegCloseKey(key);
  return st == ERROR_SUCCESS;
}

DWORD GetOwner(DEVINST dn) {
  HKEY key;
  if (CM_Open_DevNode_Key(dn, KEY_QUERY_VALUE, 0, RegDisposition_OpenExisting, &key,
                          CM_REGISTRY_HARDWARE) != CR_SUCCESS) {
    return 0;
  }
  DWORD pid = 0, size = sizeof(pid), type = 0;
  if (RegQueryValueExW(key, PROCONWIN_HIDE_OWNER_VALUE, nullptr, &type,
                       reinterpret_cast<BYTE*>(&pid), &size) != ERROR_SUCCESS ||
      type != REG_DWORD) {
    pid = 0;
  }
  RegCloseKey(key);
  return pid;
}

bool IsPresent(DEVINST dn) {
  ULONG status = 0, problem = 0;
  return CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS;
}

// Reinicia o dispositivo: quem estava com ele aberto perde o acesso (como se
// ele tivesse sido desconectado) e, ao voltar, todo mundo vê ele "chegar".
// CM_DISABLE_ABSOLUTE: não deixa um programa com o controle aberto impedir.
bool Restart(DEVINST dn) {
  CONFIGRET cr = CM_Disable_DevNode(dn, CM_DISABLE_ABSOLUTE | CM_DISABLE_UI_NOT_OK);
  if (cr != CR_SUCCESS) {
    Log("  desativar falhou (CR %lu)", static_cast<unsigned long>(cr));
    return false;
  }
  cr = CM_Enable_DevNode(dn, 0);
  if (cr != CR_SUCCESS) {
    Log("  reativar falhou (CR %lu)", static_cast<unsigned long>(cr));
    return false;
  }
  // Espera ele iniciar de novo (o ProconWin vai abrir logo em seguida).
  for (int i = 0; i < 30; ++i) {
    ULONG status = 0, problem = 0;
    if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS &&
        (status & DN_STARTED)) {
      return true;
    }
    Sleep(100);
  }
  return true;
}

// Coloca o filtro num Pro Controller que ainda está com o driver genérico do
// Windows. Acontece com todo controle conectado (ou emparelhado) pela
// primeira vez depois da instalação: o Windows prefere o driver dele, que é
// assinado pela Microsoft, ao nosso (assinado pelo certificado local). Só o
// instalador aplicava o filtro, e só nos controles conectados na hora.
bool ApplyFilter(const std::wstring& id) {
  std::wstring inf = ExeDir() + L"\\driver-ocultar\\ProconWinHide.inf";
  if (GetFileAttributesW(inf.c_str()) == INVALID_FILE_ATTRIBUTES) {
    Log("  filtro: %s não existe", Narrow(inf).c_str());
    return false;
  }
  HDEVINFO set = SetupDiCreateDeviceInfoList(nullptr, nullptr);
  if (set == INVALID_HANDLE_VALUE) return false;
  bool ok = false;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  if (SetupDiOpenDeviceInfoW(set, id.c_str(), nullptr, 0, &dev)) {
    // Só o nosso INF na lista de drivers.
    SP_DEVINSTALL_PARAMS_W params{};
    params.cbSize = sizeof(params);
    SetupDiGetDeviceInstallParamsW(set, &dev, &params);
    params.Flags |= DI_ENUMSINGLEINF;
    params.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
    wcsncpy_s(params.DriverPath, inf.c_str(), _TRUNCATE);
    SetupDiSetDeviceInstallParamsW(set, &dev, &params);
    if (SetupDiBuildDriverInfoList(set, &dev, SPDIT_COMPATDRIVER)) {
      SP_DRVINFO_DATA drv{};  // DiInstallDevice só aceita o tipo genérico
      drv.cbSize = sizeof(drv);
      if (SetupDiEnumDriverInfo(set, &dev, SPDIT_COMPATDRIVER, 0, &drv)) {
        BOOL reboot = FALSE;
        ok = DiInstallDevice(nullptr, set, &dev, &drv, 0, &reboot) != FALSE;
        if (!ok) Log("  filtro: DiInstallDevice falhou (%lu)", GetLastError());
      } else {
        Log("  filtro: o INF não serve para este controle (%lu)", GetLastError());
      }
    } else {
      Log("  filtro: lista de drivers falhou (%lu)", GetLastError());
    }
  } else {
    Log("  filtro: controle não encontrado (%lu)", GetLastError());
  }
  SetupDiDestroyDeviceInfoList(set);
  return ok;
}

// Mostra de novo um controle escondido (se ele estiver conectado, reinicia).
void Show(const std::wstring& id) {
  DEVINST dn;
  if (!Locate(id, dn, true)) return;
  if (!GetOwner(dn)) return;
  SetOwner(dn, 0);
  bool present = Locate(id, dn, false) && IsPresent(dn);
  Log("Mostrando %s%s", Narrow(id).c_str(), present ? "" : " (desconectado)");
  if (present) Restart(dn);
}

// Ao iniciar: mostra todo controle que ficou escondido de antes (o PC
// desligou com o ProconWin aberto, por exemplo).
void ShowLeftovers() {
  ULONG len = 0;
  if (CM_Get_Device_ID_List_SizeW(&len, nullptr, CM_GETIDLIST_FILTER_NONE) != CR_SUCCESS) return;
  std::vector<wchar_t> buf(len + 1);
  if (CM_Get_Device_ID_ListW(nullptr, buf.data(), len, CM_GETIDLIST_FILTER_NONE) != CR_SUCCESS) {
    return;
  }
  for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1) {
    if (_wcsnicmp(p, L"HID\\", 4) != 0) continue;
    DEVINST dn;
    if (Locate(p, dn, true) && GetOwner(dn)) Show(p);
  }
}

// ---------------------------------------------------------------------------
// Quem pediu

struct Owner {
  HANDLE process = nullptr;
  std::set<std::wstring> ids;
};
std::map<DWORD, Owner> g_owners;

const wchar_t* const kOwnerExes[] = {L"procon_tray.exe", L"procon_virtual.exe",
                                     L"procon_proto.exe"};

// Só programas do ProconWin, da mesma pasta do serviço, podem pedir.
HANDLE OpenTrustedClient(DWORD pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid);
  if (!h) return nullptr;
  wchar_t path[MAX_PATH];
  DWORD n = MAX_PATH;
  bool ok = false;
  if (QueryFullProcessImageNameW(h, 0, path, &n)) {
    std::wstring full(path, n);
    size_t slash = full.find_last_of(L'\\');
    std::wstring dir = slash == std::wstring::npos ? L"" : full.substr(0, slash);
    std::wstring name = slash == std::wstring::npos ? full : full.substr(slash + 1);
    if (_wcsicmp(dir.c_str(), ExeDir().c_str()) == 0) {
      for (const wchar_t* e : kOwnerExes) {
        if (_wcsicmp(name.c_str(), e) == 0) ok = true;
      }
    }
  }
  if (!ok) {
    CloseHandle(h);
    return nullptr;
  }
  return h;
}

void ShowAllFor(DWORD pid) {
  auto it = g_owners.find(pid);
  if (it == g_owners.end()) return;
  for (const auto& id : it->second.ids) Show(id);
  if (it->second.process) CloseHandle(it->second.process);
  g_owners.erase(it);
}

std::string HandleRequest(DWORD pid, const std::string& line) {
  if (line.rfind("HIDE ", 0) == 0) {
    std::wstring path = Widen(line.substr(5));
    std::wstring id;
    DEVINST dn;
    if (!InstanceIdFromInterface(path, id) || !Locate(id, dn, false)) {
      return "ERR controle não encontrado";
    }
    if (!HasOurFilter(dn)) {
      Log("Colocando o filtro em %s", Narrow(id).c_str());
      // Reinstalar o driver reinicia o controle; espera ele voltar.
      if (!ApplyFilter(id) || !Locate(id, dn, false) || !HasOurFilter(dn)) return "NOFILTER";
      for (int i = 0; i < 30; ++i) {
        ULONG status = 0, problem = 0;
        if (CM_Get_DevNode_Status(&status, &problem, dn, 0) == CR_SUCCESS &&
            (status & DN_STARTED)) {
          break;
        }
        Sleep(100);
      }
    }
    Owner& o = g_owners[pid];
    if (!o.process) {
      o.process = OpenTrustedClient(pid);
      if (!o.process) {
        g_owners.erase(pid);
        return "ERR programa não autorizado";
      }
    }
    o.ids.insert(id);
    if (GetOwner(dn) == pid) return "OK";  // já escondido para este programa
    if (!SetOwner(dn, pid)) return "ERR não consegui gravar no registro";
    Log("Escondendo %s (ProconWin PID %lu)", Narrow(id).c_str(), static_cast<unsigned long>(pid));
    if (!Restart(dn)) return "ERR não consegui reiniciar o controle";
    return "OK";
  }
  if (line == "SHOWALL") {
    ShowAllFor(pid);
    return "OK";
  }
  return "ERR pedido desconhecido";
}

// ---------------------------------------------------------------------------
// Pipe

HANDLE CreatePipe() {
  // Usuários do PC podem pedir; o serviço confere quem é (OpenTrustedClient).
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:(A;;GRGW;;;AU)(A;;GA;;;SY)(A;;GA;;;BA)", SDDL_REVISION_1, &sa.lpSecurityDescriptor,
      nullptr);
  HANDLE pipe = CreateNamedPipeW(PROCONWIN_PIPE_NAME,
                                 PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                                 PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT |
                                     PIPE_REJECT_REMOTE_CLIENTS,
                                 1, 1024, 1024, 0, &sa);
  LocalFree(sa.lpSecurityDescriptor);
  return pipe;
}

void Run() {
  std::wstring log_path = ExeDir() + L"\\servico.log";
  g_log = _wfopen(log_path.c_str(), L"w");
  Log("ProconWinSvc iniciado");
  ShowLeftovers();

  HANDLE connected = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  HANDLE pipe = INVALID_HANDLE_VALUE;
  OVERLAPPED ov{};
  bool waiting = false;

  while (true) {
    if (!waiting) {
      pipe = CreatePipe();
      if (pipe == INVALID_HANDLE_VALUE) {
        Log("CreateNamedPipe falhou (%lu)", GetLastError());
        if (WaitForSingleObject(g_stop_event, 1000) == WAIT_OBJECT_0) break;
        continue;
      }
      ResetEvent(connected);
      ov = OVERLAPPED{};
      ov.hEvent = connected;
      if (ConnectNamedPipe(pipe, &ov)) {
        SetEvent(connected);
      } else {
        DWORD e = GetLastError();
        if (e == ERROR_PIPE_CONNECTED) SetEvent(connected);
        else if (e != ERROR_IO_PENDING) {
          CloseHandle(pipe);
          continue;
        }
      }
      waiting = true;
    }

    // Espera: parar, um pedido ou um ProconWin fechando.
    std::vector<HANDLE> handles = {g_stop_event, connected};
    std::vector<DWORD> pids;
    for (const auto& o : g_owners) {
      if (handles.size() >= MAXIMUM_WAIT_OBJECTS) break;
      handles.push_back(o.second.process);
      pids.push_back(o.first);
    }
    DWORD r = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE,
                                     INFINITE);
    if (r == WAIT_OBJECT_0) break;
    if (r == WAIT_OBJECT_0 + 1) {
      DWORD dummy;
      if (GetOverlappedResult(pipe, &ov, &dummy, FALSE) || GetLastError() == ERROR_PIPE_CONNECTED) {
        // Leitura e escrita síncronas: o pipe tem um pedido de cada vez.
        OVERLAPPED rov{};
        rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        char buf[1024];
        DWORD got = 0;
        bool ok = ReadFile(pipe, buf, sizeof(buf) - 1, &got, &rov) ||
                  (GetLastError() == ERROR_IO_PENDING &&
                   WaitForSingleObject(rov.hEvent, 5000) == WAIT_OBJECT_0 &&
                   GetOverlappedResult(pipe, &rov, &got, FALSE));
        if (ok) {
          DWORD pid = 0;
          GetNamedPipeClientProcessId(pipe, &pid);
          std::string line(buf, got);
          while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
          std::string reply = HandleRequest(pid, line);
          Log("PID %lu: %s -> %s", static_cast<unsigned long>(pid),
              line.substr(0, line.find(' ')).c_str(), reply.c_str());
          ResetEvent(rov.hEvent);
          DWORD wrote = 0;
          if (!WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()), &wrote, &rov) &&
              GetLastError() == ERROR_IO_PENDING) {
            WaitForSingleObject(rov.hEvent, 5000);
          }
          FlushFileBuffers(pipe);
        }
        CloseHandle(rov.hEvent);
      }
      DisconnectNamedPipe(pipe);
      CloseHandle(pipe);
      waiting = false;
      continue;
    }
    if (r >= WAIT_OBJECT_0 + 2 && r < WAIT_OBJECT_0 + handles.size()) {
      DWORD pid = pids[r - WAIT_OBJECT_0 - 2];
      Log("ProconWin PID %lu fechou", static_cast<unsigned long>(pid));
      ShowAllFor(pid);
      continue;
    }
    Sleep(100);  // erro inesperado na espera
  }

  // Parando (desinstalação, desligamento): mostra tudo.
  std::vector<DWORD> all;
  for (const auto& o : g_owners) all.push_back(o.first);
  for (DWORD pid : all) ShowAllFor(pid);
  if (waiting) {
    CancelIo(pipe);
    CloseHandle(pipe);
  }
  CloseHandle(connected);
  Log("ProconWinSvc parado");
  if (g_log) std::fclose(g_log);
  g_log = nullptr;
}

// ---------------------------------------------------------------------------
// Serviço

void SetState(DWORD state) {
  g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
  g_status.dwCurrentState = state;
  g_status.dwControlsAccepted =
      state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
  g_status.dwWin32ExitCode = NO_ERROR;
  g_status.dwWaitHint = state == SERVICE_RUNNING ? 0 : 10000;
  SetServiceStatus(g_status_handle, &g_status);
}

DWORD WINAPI CtrlHandler(DWORD ctrl, DWORD, LPVOID, LPVOID) {
  if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
    SetState(SERVICE_STOP_PENDING);
    SetEvent(g_stop_event);
  }
  return NO_ERROR;
}

void WINAPI ServiceMain(DWORD, LPWSTR*) {
  g_status_handle = RegisterServiceCtrlHandlerExW(PROCONWIN_SERVICE_NAME, CtrlHandler, nullptr);
  if (!g_status_handle) return;
  g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  SetState(SERVICE_RUNNING);
  Run();
  SetState(SERVICE_STOPPED);
}

int Install() {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) {
    std::fprintf(stderr, "Abra como Administrador (erro %lu).\n", GetLastError());
    return 1;
  }
  SC_HANDLE svc = OpenServiceW(scm, PROCONWIN_SERVICE_NAME, SERVICE_ALL_ACCESS);
  if (svc) {
    ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                         cmd.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr,
                         L"ProconWin - esconder o Pro Controller");
  } else {
    svc = CreateServiceW(scm, PROCONWIN_SERVICE_NAME, L"ProconWin - esconder o Pro Controller",
                         SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START,
                         SERVICE_ERROR_NORMAL, cmd.c_str(), nullptr, nullptr, nullptr, nullptr,
                         nullptr);
  }
  if (!svc) {
    std::fprintf(stderr, "Não consegui criar o serviço (erro %lu).\n", GetLastError());
    CloseServiceHandle(scm);
    return 1;
  }
  SERVICE_DESCRIPTIONW desc{const_cast<wchar_t*>(
      L"Esconde o Pro Controller original dos jogos enquanto o ProconWin está aberto, e "
      L"mostra de novo quando ele fecha.")};
  ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);
  // Se o serviço cair, o Windows abre de novo.
  SC_ACTION actions[2] = {{SC_ACTION_RESTART, 2000}, {SC_ACTION_RESTART, 5000}};
  SERVICE_FAILURE_ACTIONSW fa{};
  fa.dwResetPeriod = 3600;
  fa.cActions = 2;
  fa.lpsaActions = actions;
  ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);
  bool ok = StartServiceW(svc, 0, nullptr) || GetLastError() == ERROR_SERVICE_ALREADY_RUNNING;
  if (!ok) std::fprintf(stderr, "O serviço não iniciou (erro %lu).\n", GetLastError());
  else std::printf("Serviço ProconWinSvc instalado e rodando.\n");
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  return ok ? 0 : 1;
}

int Uninstall() {
  SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
  if (!scm) return 1;
  SC_HANDLE svc = OpenServiceW(scm, PROCONWIN_SERVICE_NAME, SERVICE_ALL_ACCESS);
  if (!svc) {
    CloseServiceHandle(scm);
    std::printf("O serviço não estava instalado.\n");
    return 0;
  }
  SERVICE_STATUS st;
  if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
    for (int i = 0; i < 100 && QueryServiceStatus(svc, &st) &&
                    st.dwCurrentState != SERVICE_STOPPED;
         ++i) {
      Sleep(100);
    }
  }
  bool ok = DeleteService(svc) != 0;
  CloseServiceHandle(svc);
  CloseServiceHandle(scm);
  std::printf(ok ? "Serviço removido.\n" : "Não consegui remover o serviço.\n");
  return ok ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc >= 2) {
    SetConsoleOutputCP(CP_UTF8);
    if (_wcsicmp(argv[1], L"install") == 0) return Install();
    if (_wcsicmp(argv[1], L"uninstall") == 0) return Uninstall();
    if (_wcsicmp(argv[1], L"console") == 0) {
      g_stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
      std::printf("Rodando no terminal. Feche a janela para parar.\n");
      Run();
      return 0;
    }
    std::fprintf(stderr, "Uso: procon_service install | uninstall | console\n");
    return 1;
  }
  SERVICE_TABLE_ENTRYW table[] = {{const_cast<wchar_t*>(PROCONWIN_SERVICE_NAME), ServiceMain},
                                  {nullptr, nullptr}};
  if (!StartServiceCtrlDispatcherW(table)) {
    std::fprintf(stderr, "Este programa é o serviço do ProconWin. Use: procon_service install\n");
    return 1;
  }
  return 0;
}
