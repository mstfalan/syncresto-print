#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>
#include <windows.h>

#include "flutter_window.h"
#include "utils.h"

// =============================================================================
// TEK KOPYA KORUMASI (v1.4.1)
//
// Sorun: ayni PC'de uygulama birden cok kez acilinca her kopya socket'ten ayni
// siparisi alip fis basiyordu (4 kopya = 4 kagit).
//
// Tasarim:
//  - Oturuma ozel adlandirilmis mutex (Local\) ayni anda baslayan kopyalari
//    siraya sokar. Sahibi olen mutex "abandoned" olarak devralinir; bu yuzden
//    guncelleme sonrasi acilan yeni kopya eski surecin kalintisina takilmaz.
//  - Asil karar PENCEREYE gore verilir: bu oturumda "SyncResto Print" baslikli
//    Flutter runner penceresi varsa ve yanit veriyorsa o one getirilir (gizli
//    ya da simge durumundaysa gorunur yapilir) ve yeni surec cikar.
//  - Var olan pencere yanit vermiyorsa kullaniciya sorulur (varsayilan: Hayir).
//    Evet -> asili kopya kapatilir, bu surec normal acilir.
//  - Belirsiz her durumda (mutex alinamadi + pencere yok, mutex olusturulamadi,
//    asili kopya kapatilamadi) uygulama ACILIR. Fis basimi kritik: kullaniciyi
//    yazicisiz birakmaktansa nadir bir cift kopya riskini kabul ediyoruz.
//
// NOT: Bu dosya yalnizca ASCII icermeli (MSVC kaynak kod sayfasi tuzagi);
// Turkce harfler \uXXXX kacisi ile yazildi.
// =============================================================================
namespace {

// Pencere basligi: hem asagidaki window.Create hem de var olan kopyayi bulma
// ayni sabiti kullanir (biri degisirse digeri sessizce bozulmasin).
constexpr wchar_t kAppWindowTitle[] = L"SyncResto Print";
// windows/runner/win32_window.cpp icindeki kWindowClassName ile AYNI olmali.
// Bu sinif adi tum Flutter uygulamalarinda ortak (POS, Caller ID); ayrim
// basliktan yapilir.
constexpr wchar_t kRunnerWindowClass[] = L"FLUTTER_RUNNER_WIN32_WINDOW";
constexpr wchar_t kSingleInstanceMutexName[] =
    L"Local\\SyncRestoPrint_SingleInstance";

// Mutex baska bir surecteyken ve ortada pencere yokken (o surec henuz aciliyor
// ya da kapaniyor) en fazla bu kadar beklenir; sonra uygulama yine de acilir.
constexpr ULONGLONG kOwnerWaitBudgetMs = 10000;
constexpr DWORD kOwnerPollMs = 250;
// Var olan pencerenin yanit vermesi icin taninan toplam sure.
constexpr ULONGLONG kProbeBudgetMs = 6000;
constexpr UINT kProbeSliceMs = 1000;

constexpr int kMaxExistingWindows = 8;

struct ExistingWindows {
  HWND items[kMaxExistingWindows];
  int count;
};

BOOL CALLBACK CollectAppWindowsProc(HWND hwnd, LPARAM lparam) {
  auto* found = reinterpret_cast<ExistingWindows*>(lparam);

  wchar_t class_name[64] = {};
  if (::GetClassNameW(hwnd, class_name,
                       static_cast<int>(ARRAYSIZE(class_name))) == 0 ||
      ::lstrcmpW(class_name, kRunnerWindowClass) != 0) {
    return TRUE;
  }
  // Baska surecin ust duzey penceresinde GetWindowText mesaj gondermez
  // (basligi dogrudan okur), asili pencerede de takilmaz.
  wchar_t title[64] = {};
  ::GetWindowTextW(hwnd, title, static_cast<int>(ARRAYSIZE(title)));
  if (::lstrcmpW(title, kAppWindowTitle) != 0) {
    return TRUE;
  }
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == ::GetCurrentProcessId()) {
    return TRUE;
  }
  if (found->count < kMaxExistingWindows) {
    found->items[found->count] = hwnd;
    found->count++;
  }
  return found->count < kMaxExistingWindows ? TRUE : FALSE;
}

// Bu oturumun masaustundeki, baska surece ait SyncResto Print pencereleri
// (gizli olanlar dahil).
void FindExistingAppWindows(ExistingWindows* found) {
  found->count = 0;
  ::EnumWindows(CollectAppWindowsProc, reinterpret_cast<LPARAM>(found));
}

// Pencerelerden yanit veren ilkini dondurur; sure dolana kadar hicbiri yanit
// vermezse nullptr. Mesaj gonderemedigimiz (yetki farki) pencere "asili"
// SAYILMAZ - emin olmadigimiz surece kopya oldurmeyi teklif etmeyiz.
HWND FindResponsiveWindow(const ExistingWindows& found) {
  const ULONGLONG deadline = ::GetTickCount64() + kProbeBudgetMs;
  for (;;) {
    bool any_alive = false;
    for (int i = 0; i < found.count; i++) {
      HWND hwnd = found.items[i];
      if (!::IsWindow(hwnd)) {
        continue;
      }
      any_alive = true;
      DWORD_PTR result = 0;
      ::SetLastError(ERROR_SUCCESS);
      if (::SendMessageTimeoutW(hwnd, WM_NULL, 0, 0, SMTO_ABORTIFHUNG,
                                kProbeSliceMs, &result) != 0) {
        return hwnd;
      }
      if (::GetLastError() == ERROR_ACCESS_DENIED) {
        return hwnd;
      }
    }
    if (!any_alive || ::GetTickCount64() >= deadline) {
      return nullptr;
    }
    // SMTO_ABORTIFHUNG asili pencerede hemen doner; bos donguye girmeyelim.
    ::Sleep(200);
  }
}

// Var olan pencereyi gorunur yapip one getirir. ShowWindowAsync: hedef pencere
// o anda takilirsa bu sureci kilitlemesin.
void ActivateWindow(HWND hwnd) {
  if (::IsIconic(hwnd)) {
    ::ShowWindowAsync(hwnd, SW_RESTORE);
  } else if (!::IsWindowVisible(hwnd)) {
    // Bilinen sorun: pencere hic gosterilmeden arka planda kalabiliyor.
    ::ShowWindowAsync(hwnd, SW_SHOWNORMAL);
  }
  // Gosterme istegi islenene kadar kisa sure bekle; gizli pencere one alinamaz.
  for (int i = 0; i < 20 && !::IsWindowVisible(hwnd); i++) {
    ::Sleep(50);
  }
  ::SetForegroundWindow(hwnd);
}

// Pencerenin sahibi sureci, YALNIZCA calistirilabilir dosya adi bizimkiyle
// ayniysa sonlandirir (ayni baslikli yabanci bir sureci asla oldurme).
bool TerminateOwnerIfSameExe(HWND hwnd) {
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0 || pid == ::GetCurrentProcessId()) {
    return false;
  }
  HANDLE process = ::OpenProcess(
      PROCESS_TERMINATE | SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
      FALSE, pid);
  if (process == nullptr) {
    return false;
  }

  bool terminated = false;
  wchar_t their_path[MAX_PATH] = {};
  wchar_t our_path[MAX_PATH] = {};
  DWORD their_len = static_cast<DWORD>(ARRAYSIZE(their_path));
  const DWORD our_cap = static_cast<DWORD>(ARRAYSIZE(our_path));
  const DWORD our_len = ::GetModuleFileNameW(nullptr, our_path, our_cap);
  if (::QueryFullProcessImageNameW(process, 0, their_path, &their_len) &&
      our_len > 0 && our_len < our_cap) {
    const wchar_t* their_name = their_path;
    for (const wchar_t* p = their_path; *p != L'\0'; p++) {
      if (*p == L'\\' || *p == L'/') {
        their_name = p + 1;
      }
    }
    const wchar_t* our_name = our_path;
    for (const wchar_t* p = our_path; *p != L'\0'; p++) {
      if (*p == L'\\' || *p == L'/') {
        our_name = p + 1;
      }
    }
    if (::lstrcmpiW(their_name, our_name) == 0 &&
        ::TerminateProcess(process, 1)) {
      // Surec gercekten bitsin (mutex'i birakilsin, portlar kapansin).
      ::WaitForSingleObject(process, 5000);
      terminated = true;
    }
  }
  ::CloseHandle(process);
  return terminated;
}

bool AcquiredMutex(DWORD wait_result) {
  // WAIT_ABANDONED: onceki sahip (ornegin guncelleme sirasinda oldurulen ya da
  // Dart exit(0) ile cikan eski surec) mutex'i birakmadan oldu. Sahiplik yine
  // bize gecer; korunan paylasimli veri olmadigi icin normal alim sayilir.
  return wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED;
}

void ReleaseSingleInstanceMutex(HANDLE mutex, bool owned) {
  if (mutex == nullptr) {
    return;
  }
  if (owned) {
    ::ReleaseMutex(mutex);
  }
  ::CloseHandle(mutex);
}

// true  -> bu surec uygulamayi baslatsin (*out_mutex surec boyunca acik kalir)
// false -> calisan kopya one getirildi (ya da kullanici vazgecti); surec ciksin
bool EnsureSingleInstance(HANDLE* out_mutex, bool* out_owned) {
  // Local\ = yalnizca bu Windows oturumu. Global\ SECILMEDI: baska oturumdaki
  // pencere bulunamaz/one getirilemez; kullanici degistirme ya da kopuk uzak
  // masaustu oturumunda kalmis bir kopya yuzunden ekrandaki kullanici
  // uygulamayi hic acamaz ve sebebini goremezdi.
  HANDLE mutex = ::CreateMutexW(nullptr, FALSE, kSingleInstanceMutexName);
  bool owned = false;
  if (mutex != nullptr) {
    owned = AcquiredMutex(::WaitForSingleObject(mutex, 0));
  }

  bool start_app = true;
  const ULONGLONG deadline = ::GetTickCount64() + kOwnerWaitBudgetMs;
  for (;;) {
    ExistingWindows found = {};
    FindExistingAppWindows(&found);

    if (found.count > 0) {
      HWND responsive = FindResponsiveWindow(found);
      if (responsive != nullptr) {
        ActivateWindow(responsive);
        start_app = false;
        break;
      }
      // Probe sirasinda pencereler kapanmis olabilir; yeniden bak.
      FindExistingAppWindows(&found);
      if (found.count == 0) {
        continue;
      }
      {
        const int answer = ::MessageBoxW(
            nullptr,
            L"SyncResto Print zaten a\u00e7\u0131k ancak yan\u0131t vermiyor.\n\n"
            L"Yan\u0131t vermeyen kopya kapat\u0131l\u0131p uygulama yeniden "
            L"ba\u015flat\u0131ls\u0131n m\u0131?\n\n"
            L"Evet: Tak\u0131lan kopya kapat\u0131l\u0131r, uygulama yeniden "
            L"a\u00e7\u0131l\u0131r.\n"
            L"Hay\u0131r: Hi\u00e7bir \u015fey yap\u0131lmaz.",
            kAppWindowTitle,
            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2 | MB_SETFOREGROUND |
                MB_TOPMOST);
        if (answer != IDYES) {
          start_app = false;
          break;
        }
        // Kullanici beklerken kopya toparlanmis olabilir: o zaman oldurme.
        FindExistingAppWindows(&found);
        for (int i = 0; i < found.count; i++) {
          DWORD_PTR result = 0;
          if (::SendMessageTimeoutW(found.items[i], WM_NULL, 0, 0,
                                    SMTO_ABORTIFHUNG, kProbeSliceMs,
                                    &result) != 0) {
            ActivateWindow(found.items[i]);
            start_app = false;
            break;
          }
        }
        if (!start_app) {
          break;
        }
        for (int i = 0; i < found.count; i++) {
          TerminateOwnerIfSameExe(found.items[i]);
        }
        if (!owned && mutex != nullptr) {
          owned = AcquiredMutex(::WaitForSingleObject(mutex, 5000));
        }
      }
      // Kapatma basarisiz olsa bile ac: kullanici yazicisiz kalmasin.
      break;
    }

    // Pencere yok.
    if (owned || mutex == nullptr) {
      break;
    }
    // Mutex baska surecte ama penceresi yok: ya su an aciliyor (pencere
    // birazdan olusur -> one getirilir) ya da kapaniyor (mutex birazdan bize
    // gecer). Ikisi de olmazsa sure dolunca yine de ac.
    if (::GetTickCount64() >= deadline) {
      break;
    }
    owned = AcquiredMutex(::WaitForSingleObject(mutex, kOwnerPollMs));
  }

  if (!start_app) {
    ReleaseSingleInstanceMutex(mutex, owned);
    mutex = nullptr;
    owned = false;
  }
  *out_mutex = mutex;
  *out_owned = owned;
  return start_app;
}

}  // namespace

int APIENTRY wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE prev,
                      _In_ wchar_t *command_line, _In_ int show_command) {
  // Tek kopya korumasi: Flutter motoru / Dart baslamadan ONCE.
  HANDLE single_instance_mutex = nullptr;
  bool single_instance_owned = false;
  if (!EnsureSingleInstance(&single_instance_mutex, &single_instance_owned)) {
    return EXIT_SUCCESS;
  }

  // Attach to console when present (e.g., 'flutter run') or create a
  // new console when running with a debugger.
  if (!::AttachConsole(ATTACH_PARENT_PROCESS) && ::IsDebuggerPresent()) {
    CreateAndAttachConsole();
  }

  // Initialize COM, so that it is available for use in the library and/or
  // plugins.
  ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  flutter::DartProject project(L"data");

  std::vector<std::string> command_line_arguments =
      GetCommandLineArguments();

  project.set_dart_entrypoint_arguments(std::move(command_line_arguments));

  FlutterWindow window(project);
  Win32Window::Point origin(10, 10);
  Win32Window::Size size(1280, 720);
  if (!window.Create(kAppWindowTitle, origin, size)) {
    ReleaseSingleInstanceMutex(single_instance_mutex, single_instance_owned);
    return EXIT_FAILURE;
  }
  window.SetQuitOnClose(true);

  ::MSG msg;
  while (::GetMessage(&msg, nullptr, 0, 0)) {
    ::TranslateMessage(&msg);
    ::DispatchMessage(&msg);
  }

  ::CoUninitialize();
  // Mutex surec boyunca acik tutuldu; normal cikista birak. Dart exit(0) ya da
  // taskkill ile cikista isletim sistemi kapatir (sonraki kopya "abandoned"
  // olarak devralir).
  ReleaseSingleInstanceMutex(single_instance_mutex, single_instance_owned);
  return EXIT_SUCCESS;
}
