// ProconWinHide: esconde o Pro Controller dos jogos e da Steam enquanto o
// ProconWin estiver usando ele (filtro em modo usuário, UMDF2).
//
// Por que existe: o Windows mostra o Pro Controller original E o controle de
// Xbox virtual. Programas que leem os dois (Steam, DirectInput, SDL,
// GameInput...) recebem cada botão duas vezes. O HidHide resolve isso com um
// driver de kernel; aqui fazemos o mesmo em modo usuário, para funcionar com
// o Secure Boot ligado e sem modo de teste.
//
// Como funciona: o filtro fica em cima da coleção HID do Pro Controller (o
// dispositivo que os programas abrem). Quando o dispositivo inicia, ele lê no
// registro o PID do ProconWin que pediu para esconder (o serviço ProconWinSvc
// grava e reinicia o dispositivo; veja driver/include/proconwin_hide.h).
// Enquanto esse processo estiver aberto, só ele abre o controle; os outros
// recebem "acesso negado". Tudo o mais passa direto para o driver do Windows.
//
// Se o ProconWin fechar, o PID deixa de existir e o controle volta a abrir
// para todos (o serviço ainda reinicia o dispositivo, para os programas
// perceberem que ele "chegou").
#include <windows.h>
#include <wdf.h>

#include <tlhelp32.h>

#include "proconwin_hide.h"

namespace {

struct DeviceContext {
  ULONG owner_pid;  // 0 = não esconder
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, GetContext)

// Programas do ProconWin que podem pedir para esconder.
const wchar_t* const kOwnerExes[] = {L"procon_tray.exe", L"procon_virtual.exe",
                                     L"procon_proto.exe"};

// O processo ainda existe e é do ProconWin? (o PID pode ter sido reusado por
// outro programa depois que o ProconWin fechou). Usa a lista de processos:
// o filtro roda como LOCAL SERVICE e não consegue abrir os processos do
// usuário.
bool OwnerAlive(ULONG pid) {
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return true;  // na dúvida, continua escondido
  bool alive = false;
  PROCESSENTRY32W e{};
  e.dwSize = sizeof(e);
  for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
    if (e.th32ProcessID != pid) continue;
    for (const wchar_t* name : kOwnerExes) {
      if (_wcsicmp(e.szExeFile, name) == 0) alive = true;
    }
    break;
  }
  CloseHandle(snap);
  return alive;
}

ULONG ReadOwnerPid(WDFDEVICE device) {
  WDFKEY key;
  if (!NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_READ,
                                           WDF_NO_OBJECT_ATTRIBUTES, &key))) {
    return 0;
  }
  static const wchar_t kName[] = PROCONWIN_HIDE_OWNER_VALUE;
  UNICODE_STRING name;
  name.Buffer = const_cast<PWSTR>(kName);
  name.Length = static_cast<USHORT>(sizeof(kName) - sizeof(wchar_t));
  name.MaximumLength = static_cast<USHORT>(sizeof(kName));
  ULONG pid = 0;
  if (!NT_SUCCESS(WdfRegistryQueryULong(key, &name, &pid))) pid = 0;
  WdfRegistryClose(key);
  return pid;
}

VOID EvtForwardDone(WDFREQUEST req, WDFIOTARGET, PWDF_REQUEST_COMPLETION_PARAMS params,
                    WDFCONTEXT) {
  WdfRequestCompleteWithInformation(req, params->IoStatus.Status, params->IoStatus.Information);
}

VOID EvtDeviceFileCreate(WDFDEVICE device, WDFREQUEST req, WDFFILEOBJECT) {
  DeviceContext* ctx = GetContext(device);
  const ULONG owner = ctx->owner_pid;
  if (owner != 0) {
    const ULONG pid = WdfRequestGetRequestorProcessId(req);
    if (pid != owner && OwnerAlive(owner)) {
      WdfRequestComplete(req, STATUS_ACCESS_DENIED);
      return;
    }
  }
  WdfRequestFormatRequestUsingCurrentType(req);
  WdfRequestSetCompletionRoutine(req, EvtForwardDone, WDF_NO_CONTEXT);
  if (!WdfRequestSend(req, WdfDeviceGetIoTarget(device), WDF_NO_SEND_OPTIONS)) {
    WdfRequestComplete(req, WdfRequestGetStatus(req));
  }
}

NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
  // Filtro: tudo que não tratamos (leituras, escritas, pedidos HID) segue
  // sozinho para o driver do Windows, e a energia continua com ele.
  WdfFdoInitSetFilter(init);

  WDF_FILEOBJECT_CONFIG file_cfg;
  WDF_FILEOBJECT_CONFIG_INIT(&file_cfg, EvtDeviceFileCreate, WDF_NO_EVENT_CALLBACK,
                             WDF_NO_EVENT_CALLBACK);
  file_cfg.AutoForwardCleanupClose = WdfTrue;
  WdfDeviceInitSetFileObjectConfig(init, &file_cfg, WDF_NO_OBJECT_ATTRIBUTES);

  WDF_OBJECT_ATTRIBUTES attrs;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DeviceContext);
  WDFDEVICE device;
  NTSTATUS st = WdfDeviceCreate(&init, &attrs, &device);
  if (!NT_SUCCESS(st)) return st;
  GetContext(device)->owner_pid = ReadOwnerPid(device);
  return STATUS_SUCCESS;
}

}  // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver_object, PUNICODE_STRING registry_path) {
  WDF_DRIVER_CONFIG cfg;
  WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
  return WdfDriverCreate(driver_object, registry_path, WDF_NO_OBJECT_ATTRIBUTES, &cfg,
                         WDF_NO_HANDLE);
}
