// ProconWinHide: esconde o Pro Controller dos jogos enquanto o ProconWin
// estiver usando ele (filtro em modo usuário, UMDF2).
//
// Por que existe: o Windows mostra o Pro Controller original E o controle de
// Xbox virtual. Jogos que leem os dois (DirectInput, SDL, GameInput...) recebem
// cada botão duas vezes. O HidHide resolve isso com um driver de kernel; aqui
// fazemos o mesmo em modo usuário, para funcionar com o Secure Boot ligado e
// sem modo de teste (mesma assinatura local do ProconWinXusb).
//
// Como funciona: o filtro fica em cima da coleção HID do Pro Controller (o
// dispositivo que os programas abrem). Tudo passa por ele e é repassado para
// o driver do Windows embaixo. Quando o ProconWin manda
// IOCTL_PROCONWIN_HIDE_CLAIM, o controle fica "escondido" até o ProconWin
// fechar aquele handle:
//  - abrir o controle: só o processo do ProconWin e a Steam conseguem; os
//    outros recebem acesso negado, e para eles o Pro Controller não existe;
//  - quem já estava com ele aberto (de antes do pedido): as leituras ficam
//    paradas numa fila e as escritas são descartadas. Ao mostrar de novo, as
//    leituras paradas seguem para o controle.
// A Steam fica de fora de propósito: ela precisa do controle quando o
// ProconWin pausa para um jogo da Steam, e ela não tenta abrir de novo um
// controle que uma vez recusou.
//
// Veja driver/include/proconwin_hide.h.
#include <windows.h>
#include <wdf.h>

#include <hidclass.h>
#include <tlhelp32.h>

#include "proconwin_hide.h"

namespace {

struct DeviceContext {
  SRWLOCK lock;
  WDFQUEUE parked;            // leituras de outros programas enquanto escondido
  WDFFILEOBJECT owner_file;   // handle do ProconWin que pediu (nullptr = mostrando)
  ULONG owner_pid;
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DeviceContext, GetContext)

struct FileContext {
  ULONG pid;       // processo que abriu
  bool trusted;    // a Steam: nunca é bloqueada
};
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(FileContext, GetFileContext)

class Lock {
 public:
  explicit Lock(DeviceContext* c) : c_(c) { AcquireSRWLockExclusive(&c_->lock); }
  ~Lock() { ReleaseSRWLockExclusive(&c_->lock); }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;

 private:
  DeviceContext* c_;
};

// Programas que sempre enxergam o controle (comparação sem maiúsculas).
const wchar_t* const kTrustedExes[] = {L"steam.exe"};

bool IsTrustedProcess(ULONG pid) {
  if (pid == 0) return false;
  // Nome do executável pela lista de processos: não precisa abrir o processo
  // (o filtro roda como LOCAL SERVICE, sem acesso aos processos do usuário).
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return false;
  bool trusted = false;
  PROCESSENTRY32W e{};
  e.dwSize = sizeof(e);
  for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
    if (e.th32ProcessID != pid) continue;
    for (const wchar_t* name : kTrustedExes) {
      if (_wcsicmp(e.szExeFile, name) == 0) trusted = true;
    }
    break;
  }
  CloseHandle(snap);
  return trusted;
}

// Escondido para este handle? (chamar com o lock)
bool BlockedLocked(const DeviceContext* ctx, WDFFILEOBJECT file) {
  if (!ctx->owner_file || !file) return false;
  if (file == ctx->owner_file) return false;
  const FileContext* f = GetFileContext(file);
  return !f->trusted && f->pid != ctx->owner_pid;
}

VOID EvtForwardDone(WDFREQUEST req, WDFIOTARGET, PWDF_REQUEST_COMPLETION_PARAMS params,
                    WDFCONTEXT) {
  WdfRequestCompleteWithInformation(req, params->IoStatus.Status, params->IoStatus.Information);
}

// Repassa o pedido para o driver do Windows embaixo (hidclass).
void Forward(WDFDEVICE device, WDFREQUEST req) {
  WdfRequestFormatRequestUsingCurrentType(req);
  WdfRequestSetCompletionRoutine(req, EvtForwardDone, WDF_NO_CONTEXT);
  if (!WdfRequestSend(req, WdfDeviceGetIoTarget(device), WDF_NO_SEND_OPTIONS)) {
    WdfRequestComplete(req, WdfRequestGetStatus(req));
  }
}

// Mostra o controle de novo: as leituras paradas seguem para o controle.
void Unhide(WDFDEVICE device) {
  DeviceContext* ctx = GetContext(device);
  {
    Lock l(ctx);
    ctx->owner_file = nullptr;
    ctx->owner_pid = 0;
  }
  WDFREQUEST req;
  while (NT_SUCCESS(WdfIoQueueRetrieveNextRequest(ctx->parked, &req))) Forward(device, req);
}

VOID EvtDeviceFileCreate(WDFDEVICE device, WDFREQUEST req, WDFFILEOBJECT file) {
  DeviceContext* ctx = GetContext(device);
  const ULONG pid = WdfRequestGetRequestorProcessId(req);
  bool hidden;
  ULONG owner_pid;
  {
    Lock l(ctx);
    hidden = ctx->owner_file != nullptr;
    owner_pid = ctx->owner_pid;
  }
  // Só procura o nome do processo quando importa (escondido) ou para marcar
  // a Steam desde já, caso o controle seja escondido depois.
  const bool trusted = IsTrustedProcess(pid);
  if (file) {
    FileContext* f = GetFileContext(file);
    f->pid = pid;
    f->trusted = trusted;
  }
  if (hidden && pid != owner_pid && !trusted) {
    WdfRequestComplete(req, STATUS_ACCESS_DENIED);
    return;
  }
  Forward(device, req);
}

VOID EvtFileCleanup(WDFFILEOBJECT file) {
  WDFDEVICE device = WdfFileObjectGetDevice(file);
  DeviceContext* ctx = GetContext(device);
  bool was_owner;
  {
    Lock l(ctx);
    was_owner = ctx->owner_file == file;
  }
  // Leituras paradas deste handle: o programa fechou, cancela.
  WDFREQUEST req;
  while (NT_SUCCESS(WdfIoQueueRetrieveRequestByFileObject(ctx->parked, file, &req))) {
    WdfRequestComplete(req, STATUS_CANCELLED);
  }
  if (was_owner) Unhide(device);
}

VOID EvtIoRead(WDFQUEUE queue, WDFREQUEST req, size_t) {
  WDFDEVICE device = WdfIoQueueGetDevice(queue);
  DeviceContext* ctx = GetContext(device);
  WDFFILEOBJECT file = WdfRequestGetFileObject(req);
  {
    Lock l(ctx);
    if (BlockedLocked(ctx, file)) {
      // Fica esperando até o controle ser mostrado (ou o programa cancelar).
      NTSTATUS st = WdfRequestForwardToIoQueue(req, ctx->parked);
      if (!NT_SUCCESS(st)) WdfRequestComplete(req, st);
      return;
    }
  }
  Forward(device, req);
}

VOID EvtIoWrite(WDFQUEUE queue, WDFREQUEST req, size_t length) {
  WDFDEVICE device = WdfIoQueueGetDevice(queue);
  DeviceContext* ctx = GetContext(device);
  WDFFILEOBJECT file = WdfRequestGetFileObject(req);
  bool blocked;
  {
    Lock l(ctx);
    blocked = BlockedLocked(ctx, file);
  }
  // Escondido: finge que escreveu, para o programa não mexer no controle
  // (mudar o modo dele, a vibração ou os LEDs) enquanto o ProconWin usa.
  if (blocked) WdfRequestCompleteWithInformation(req, STATUS_SUCCESS, length);
  else Forward(device, req);
}

void Claim(WDFDEVICE device, WDFREQUEST req) {
  DeviceContext* ctx = GetContext(device);
  ULONG* magic = nullptr;
  NTSTATUS st = WdfRequestRetrieveInputBuffer(req, sizeof(ULONG), reinterpret_cast<PVOID*>(&magic),
                                              nullptr);
  if (NT_SUCCESS(st) && *magic != PROCONWIN_HIDE_MAGIC) st = STATUS_INVALID_PARAMETER;
  ULONG* version = nullptr;
  if (NT_SUCCESS(st)) {
    st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), reinterpret_cast<PVOID*>(&version),
                                        nullptr);
  }
  WDFFILEOBJECT file = WdfRequestGetFileObject(req);
  if (NT_SUCCESS(st) && !file) st = STATUS_INVALID_DEVICE_REQUEST;
  if (NT_SUCCESS(st)) {
    const ULONG pid = WdfRequestGetRequestorProcessId(req);
    Lock l(ctx);
    if (ctx->owner_file && ctx->owner_file != file) {
      st = STATUS_DEVICE_BUSY;  // outro programa do ProconWin já escondeu
    } else {
      ctx->owner_file = file;
      ctx->owner_pid = pid;
    }
  }
  if (NT_SUCCESS(st)) {
    *version = PROCONWIN_HIDE_VERSION;
    WdfRequestCompleteWithInformation(req, st, sizeof(ULONG));
  } else {
    WdfRequestComplete(req, st);
  }
}

VOID EvtIoDeviceControl(WDFQUEUE queue, WDFREQUEST req, size_t, size_t, ULONG code) {
  WDFDEVICE device = WdfIoQueueGetDevice(queue);
  if (code == IOCTL_PROCONWIN_HIDE_CLAIM) {
    Claim(device, req);
    return;
  }
  DeviceContext* ctx = GetContext(device);
  WDFFILEOBJECT file = WdfRequestGetFileObject(req);
  bool blocked;
  {
    Lock l(ctx);
    blocked = BlockedLocked(ctx, file);
  }
  if (blocked) {
    switch (code) {
      case IOCTL_HID_SET_OUTPUT_REPORT:
      case IOCTL_HID_SET_FEATURE:
        // Escritas no controle: descarta, como no EvtIoWrite.
        WdfRequestComplete(req, STATUS_SUCCESS);
        return;
      case IOCTL_HID_GET_INPUT_REPORT:
        // Leitura do estado na hora: não entrega os botões.
        WdfRequestComplete(req, STATUS_DEVICE_NOT_READY);
        return;
      default:
        break;  // informações (nome, descritor...) passam
    }
  }
  Forward(device, req);
}

NTSTATUS EvtDeviceAdd(WDFDRIVER, PWDFDEVICE_INIT init) {
  // Filtro: o que não tratamos segue sozinho para baixo, e quem cuida da
  // energia do controle continua sendo o driver do Windows.
  WdfFdoInitSetFilter(init);

  WDF_FILEOBJECT_CONFIG file_cfg;
  WDF_FILEOBJECT_CONFIG_INIT(&file_cfg, EvtDeviceFileCreate, WDF_NO_EVENT_CALLBACK,
                             EvtFileCleanup);
  file_cfg.AutoForwardCleanupClose = WdfTrue;
  WDF_OBJECT_ATTRIBUTES file_attrs;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&file_attrs, FileContext);
  WdfDeviceInitSetFileObjectConfig(init, &file_cfg, &file_attrs);

  WDF_OBJECT_ATTRIBUTES attrs;
  WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DeviceContext);
  WDFDEVICE device;
  NTSTATUS st = WdfDeviceCreate(&init, &attrs, &device);
  if (!NT_SUCCESS(st)) return st;

  DeviceContext* ctx = GetContext(device);
  InitializeSRWLock(&ctx->lock);
  ctx->owner_file = nullptr;
  ctx->owner_pid = 0;

  // Filas sem controle de energia: num filtro, quem decide a energia é o
  // driver de baixo.
  WDF_IO_QUEUE_CONFIG qcfg;
  WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&qcfg, WdfIoQueueDispatchParallel);
  qcfg.PowerManaged = WdfFalse;
  qcfg.EvtIoRead = EvtIoRead;
  qcfg.EvtIoWrite = EvtIoWrite;
  qcfg.EvtIoDeviceControl = EvtIoDeviceControl;
  st = WdfIoQueueCreate(device, &qcfg, WDF_NO_OBJECT_ATTRIBUTES, nullptr);
  if (!NT_SUCCESS(st)) return st;

  WDF_IO_QUEUE_CONFIG pcfg;
  WDF_IO_QUEUE_CONFIG_INIT(&pcfg, WdfIoQueueDispatchManual);
  pcfg.PowerManaged = WdfFalse;
  return WdfIoQueueCreate(device, &pcfg, WDF_NO_OBJECT_ATTRIBUTES, &ctx->parked);
}

}  // namespace

extern "C" NTSTATUS DriverEntry(PDRIVER_OBJECT driver_object, PUNICODE_STRING registry_path) {
  WDF_DRIVER_CONFIG cfg;
  WDF_DRIVER_CONFIG_INIT(&cfg, EvtDeviceAdd);
  return WdfDriverCreate(driver_object, registry_path, WDF_NO_OBJECT_ATTRIBUTES, &cfg,
                         WDF_NO_HANDLE);
}
