// Oberfläche der Datenrettung (reines Win32, keine zusätzlichen Bibliotheken).
#include "rescue_job.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace winio;

namespace {

constexpr UINT WM_APP_LOG = WM_APP + 1;
constexpr UINT WM_APP_STATS = WM_APP + 2;
constexpr UINT WM_APP_FINISHED = WM_APP + 3;
constexpr UINT WM_APP_AUTOPAUSE = WM_APP + 4;

enum : int {
    ID_EDIT_SRC = 101, ID_BTN_SRC_DIR, ID_BTN_SRC_FILE, ID_BTN_SRC_DRIVE, ID_EDIT_DST, ID_BTN_DST_DIR,
    ID_EDIT_TIMEOUT, ID_EDIT_SKIP, ID_EDIT_RETRIES, ID_CHK_FINESTEP, ID_CHK_TIMESTAMPS,
    ID_BTN_START, ID_BTN_PAUSE, ID_BTN_STOP, ID_BTN_OPEN_DST, ID_BTN_CLEAR_LOG, ID_PROGRESS, ID_LBL_STATUS, ID_EDIT_LOG,
    ID_TIMER_FORCECLOSE = 900,
    ID_DRIVE_MENU_BASE = 1000,
};

const wchar_t* kTitle = L"Datenrettung – Sektor-Rettung v3";

HWND hMainWnd, hEditSrc, hEditDst, hEditTimeout, hEditSkip, hEditRetries, hChkFineStep, hChkTimestamps;
HWND hBtnStart, hBtnPause, hBtnStop, hProgress, hLblStatus, hEditLog;
HWND hStatSpeed, hStatSaved, hStatTime, hStatOk, hStatDamaged, hStatMissing;
HFONT hFontNormal, hFontBold, hFontMono;
int g_dpi = 96;

std::thread g_worker;
bool g_running = false;
bool g_closeWhenDone = false;
std::vector<DriveInfo> g_drives;

int S(int v) { return MulDiv(v, g_dpi, 96); }

std::wstring GetText(HWND h) {
    int n = GetWindowTextLengthW(h);
    std::wstring s(static_cast<size_t>(n) + 1, L'\0');
    GetWindowTextW(h, &s[0], n + 1);
    s.resize(static_cast<size_t>(n));
    // Leerzeichen und Anführungszeichen (z.B. aus "Als Pfad kopieren") entfernen
    while (!s.empty() && (s.back() == L' ' || s.back() == L'"')) s.pop_back();
    size_t a = s.find_first_not_of(L" \"");
    return a == std::wstring::npos ? L"" : s.substr(a);
}

bool IsElevated() {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    bool ok = GetTokenInformation(token, TokenElevation, &e, sizeof(e), &n) && e.TokenIsElevated;
    CloseHandle(token);
    return ok;
}

void RestartAsAdmin(HWND hwnd) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(hwnd, L"runas", exe, nullptr, nullptr, SW_SHOWNORMAL)) > 32)
        DestroyWindow(hwnd);
}

template <class T>
void PostOwned(UINT msg, T* payload) {
    if (!hMainWnd || !PostMessageW(hMainWnd, msg, 0, reinterpret_cast<LPARAM>(payload))) delete payload;
}

std::wstring PickPath(HWND owner, bool folder) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_IFileOpenDialog,
                                reinterpret_cast<void**>(&dlg))))
        return result;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | FOS_NOVALIDATE | (folder ? static_cast<DWORD>(FOS_PICKFOLDERS) : 0u));
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                result = p;
                CoTaskMemFree(p);
            }
            item->Release();
        }
    }
    dlg->Release();
    return result;
}

void AppendLog(const std::wstring& line) {
    int len = GetWindowTextLengthW(hEditLog);
    if (len > 200000) {  // Anzeige begrenzen, vollständig steht alles in der Protokolldatei
        SendMessageW(hEditLog, EM_SETSEL, 0, 60000);
        SendMessageW(hEditLog, EM_REPLACESEL, FALSE,
                     reinterpret_cast<LPARAM>(L"[... ältere Einträge siehe rettungs_protokoll.txt ...]\r\n"));
        len = GetWindowTextLengthW(hEditLog);
    }
    std::wstring s = line + L"\r\n";
    SendMessageW(hEditLog, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
    SendMessageW(hEditLog, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(s.c_str()));
}

void SetRunningUi(bool running) {
    EnableWindow(hBtnStart, !running);
    EnableWindow(hBtnPause, running);
    EnableWindow(hBtnStop, running);
    SetWindowTextW(hBtnPause, L"Pause");
}

void StartRescue(HWND hwnd) {
    job::JobConfig cfg;
    cfg.src = GetText(hEditSrc);
    cfg.dst = GetText(hEditDst);
    try { cfg.timeoutMs = std::stoul(GetText(hEditTimeout)); } catch (...) { cfg.timeoutMs = 1500; }
    try { cfg.skipKB = std::stoll(GetText(hEditSkip)); } catch (...) { cfg.skipKB = 1024; }
    try { cfg.retries = std::stoi(GetText(hEditRetries)); } catch (...) { cfg.retries = 1; }
    cfg.timeoutMs = std::max<DWORD>(200, std::min<DWORD>(cfg.timeoutMs, 120000));
    cfg.skipKB = std::max<rescue::i64>(4, std::min<rescue::i64>(cfg.skipKB, 1 << 20));
    cfg.retries = std::max(0, std::min(cfg.retries, 20));
    cfg.fineStep = SendMessageW(hChkFineStep, BM_GETCHECK, 0, 0) == BST_CHECKED;
    cfg.keepTimestamps = SendMessageW(hChkTimestamps, BM_GETCHECK, 0, 0) == BST_CHECKED;

    std::wstring warning;
    std::wstring err = job::Validate(cfg, warning);
    if (!err.empty()) {
        MessageBoxW(hwnd, err.c_str(), L"Eingabe prüfen", MB_ICONWARNING);
        return;
    }
    if (!warning.empty() &&
        MessageBoxW(hwnd, (warning + L"\n\nTrotzdem fortfahren?").c_str(), L"Achtung", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;
    if (IsDevicePath(cfg.src) && !IsElevated()) {
        if (MessageBoxW(hwnd, L"Für das Sichern eines ganzen Laufwerks werden Administratorrechte benötigt.\n\n"
                              L"Programm jetzt als Administrator neu starten?",
                        kTitle, MB_YESNO | MB_ICONQUESTION) == IDYES)
            RestartAsAdmin(hwnd);
        return;
    }

    job::g_paused = false;
    job::g_cancel = false;
    g_running = true;
    SetRunningUi(true);
    SendMessageW(hProgress, PBM_SETPOS, 0, 0);

    job::JobCallbacks cb;
    cb.log = [](const std::wstring& l) { PostOwned(WM_APP_LOG, new std::wstring(l)); };
    cb.stats = [](const job::JobStats& s) { PostOwned(WM_APP_STATS, new job::JobStats(s)); };
    cb.autoPaused = [](const std::wstring& m) { PostOwned(WM_APP_AUTOPAUSE, new std::wstring(m)); };
    if (g_worker.joinable()) g_worker.join();
    g_worker = std::thread([cfg, cb] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        job::Run(cfg, cb);
        CoUninitialize();
        if (hMainWnd) PostMessageW(hMainWnd, WM_APP_FINISHED, 0, 0);
    });
}

void ShowDriveMenu(HWND hwnd) {
    g_drives = ListDrives();
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Ganzes Laufwerk Sektor für Sektor als Image (.img) sichern:");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    bool partitions = false;
    for (size_t i = 0; i < g_drives.size(); ++i) {
        if (!partitions && g_drives[i].path.find(L"PhysicalDrive") == std::wstring::npos) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            partitions = true;
        }
        AppendMenuW(menu, MF_STRING, ID_DRIVE_MENU_BASE + static_cast<UINT>(i), g_drives[i].label.c_str());
    }
    if (g_drives.empty()) AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"(keine Laufwerke gefunden – Administratorrechte?)");
    RECT rc;
    GetWindowRect(GetDlgItem(hwnd, ID_BTN_SRC_DRIVE), &rc);
    TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_TOPALIGN, rc.left, rc.bottom, 0, hwnd, nullptr);
    DestroyMenu(menu);
}

void UpdateStats(const job::JobStats& s) {
    wchar_t buf[256];
    swprintf(buf, 256, L"Tempo: %.1f MB/s", s.speedMBs);
    SetWindowTextW(hStatSpeed, buf);
    SetWindowTextW(hStatSaved, (L"Gelesen: " + FormatBytes(s.savedBytes)).c_str());
    swprintf(buf, 256, L"Laufzeit: %02llu:%02llu:%02llu", s.elapsedSec / 3600, (s.elapsedSec % 3600) / 60, s.elapsedSec % 60);
    SetWindowTextW(hStatTime, buf);
    swprintf(buf, 256, L"Vollständig: %d Dateien", s.okFiles);
    SetWindowTextW(hStatOk, buf);
    swprintf(buf, 256, L"Beschädigt: %d  |  Unlesbar: %d", s.damagedFiles, s.failedFiles);
    SetWindowTextW(hStatDamaged, buf);
    SetWindowTextW(hStatMissing, (L"Fehlende Daten: " + FormatBytes(std::max<rescue::i64>(0, s.missingBytes))).c_str());
    SetWindowTextW(hLblStatus, s.status.c_str());
    SendMessageW(hProgress, PBM_SETPOS, static_cast<WPARAM>(s.filePermille), 0);
}

HWND Ctrl(HWND parent, LPCWSTR cls, LPCWSTR text, DWORD style, int x, int y, int w, int h, int id, HFONT font, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font ? font : hFontNormal), TRUE);
    return c;
}

void CreateUi(HWND hwnd) {
    hFontNormal = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    hFontBold = CreateFontW(-S(12), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    hFontMono = CreateFontW(-S(11), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    Ctrl(hwnd, L"BUTTON", L" 1. Quelle und Ziel (Ordner/Datei auch per Drag && Drop) ", BS_GROUPBOX, 15, 10, 760, 132, 0, hFontBold);
    Ctrl(hwnd, L"STATIC", L"Quelle (defekt):", 0, 30, 38, 110, 20, 0, nullptr);
    hEditSrc = Ctrl(hwnd, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 145, 35, 315, 26, ID_EDIT_SRC, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Ordner...", BS_PUSHBUTTON | WS_TABSTOP, 470, 34, 85, 28, ID_BTN_SRC_DIR, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Datei...", BS_PUSHBUTTON | WS_TABSTOP, 560, 34, 80, 28, ID_BTN_SRC_FILE, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Laufwerk...", BS_PUSHBUTTON | WS_TABSTOP, 645, 34, 115, 28, ID_BTN_SRC_DRIVE, nullptr);
    Ctrl(hwnd, L"STATIC", L"Ziel (intakt):", 0, 30, 75, 110, 20, 0, nullptr);
    hEditDst = Ctrl(hwnd, L"EDIT", L"C:\\Rettung", WS_BORDER | ES_AUTOHSCROLL | WS_TABSTOP, 145, 72, 495, 26, ID_EDIT_DST, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Ziel wählen...", BS_PUSHBUTTON | WS_TABSTOP, 645, 71, 115, 28, ID_BTN_DST_DIR, nullptr);
    Ctrl(hwnd, L"STATIC",
         L"Erneut starten setzt eine abgebrochene Rettung fort – fertige Dateien werden übersprungen, "
         L"bei beschädigten nur die fehlenden Stellen neu gelesen.",
         0, 30, 106, 735, 32, 0, nullptr);

    Ctrl(hwnd, L"BUTTON", L" 2. Einstellungen ", BS_GROUPBOX, 15, 150, 760, 95, 0, hFontBold);
    Ctrl(hwnd, L"STATIC", L"Timeout (ms):", 0, 30, 178, 90, 20, 0, nullptr);
    hEditTimeout = Ctrl(hwnd, L"EDIT", L"1500", WS_BORDER | ES_NUMBER | WS_TABSTOP, 120, 175, 60, 25, ID_EDIT_TIMEOUT, nullptr);
    Ctrl(hwnd, L"STATIC", L"Sprungweite (KB):", 0, 200, 178, 115, 20, 0, nullptr);
    hEditSkip = Ctrl(hwnd, L"EDIT", L"1024", WS_BORDER | ES_NUMBER | WS_TABSTOP, 315, 175, 65, 25, ID_EDIT_SKIP, nullptr);
    Ctrl(hwnd, L"STATIC", L"Wiederholungen:", 0, 400, 178, 105, 20, 0, nullptr);
    hEditRetries = Ctrl(hwnd, L"EDIT", L"1", WS_BORDER | ES_NUMBER | WS_TABSTOP, 505, 175, 40, 25, ID_EDIT_RETRIES, nullptr);
    hChkFineStep = Ctrl(hwnd, L"BUTTON", L"Defekte Stellen danach in 4-KB-Schritten nacharbeiten (mehr Daten)",
                        BS_AUTOCHECKBOX | WS_TABSTOP, 30, 212, 450, 22, ID_CHK_FINESTEP, nullptr);
    SendMessageW(hChkFineStep, BM_SETCHECK, BST_CHECKED, 0);
    hChkTimestamps = Ctrl(hwnd, L"BUTTON", L"Original-Zeitstempel behalten", BS_AUTOCHECKBOX | WS_TABSTOP, 500, 212, 260, 22,
                          ID_CHK_TIMESTAMPS, nullptr);
    SendMessageW(hChkTimestamps, BM_SETCHECK, BST_CHECKED, 0);

    Ctrl(hwnd, L"BUTTON", L" 3. Steuerung ", BS_GROUPBOX, 15, 255, 760, 145, 0, hFontBold);
    hBtnStart = Ctrl(hwnd, L"BUTTON", L"Rettung starten", BS_DEFPUSHBUTTON | WS_TABSTOP, 30, 280, 165, 36, ID_BTN_START, hFontBold);
    hBtnPause = Ctrl(hwnd, L"BUTTON", L"Pause", BS_PUSHBUTTON | WS_TABSTOP, 205, 280, 110, 36, ID_BTN_PAUSE, nullptr);
    hBtnStop = Ctrl(hwnd, L"BUTTON", L"Abbrechen", BS_PUSHBUTTON | WS_TABSTOP, 325, 280, 110, 36, ID_BTN_STOP, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Zielordner öffnen", BS_PUSHBUTTON | WS_TABSTOP, 490, 280, 140, 36, ID_BTN_OPEN_DST, nullptr);
    Ctrl(hwnd, L"BUTTON", L"Log leeren", BS_PUSHBUTTON | WS_TABSTOP, 640, 280, 120, 36, ID_BTN_CLEAR_LOG, nullptr);
    SetRunningUi(false);

    hStatSpeed = Ctrl(hwnd, L"STATIC", L"Tempo: 0,0 MB/s", 0, 30, 330, 230, 20, 0, hFontBold);
    hStatSaved = Ctrl(hwnd, L"STATIC", L"Gelesen: 0 Byte", 0, 270, 330, 230, 20, 0, hFontBold);
    hStatTime = Ctrl(hwnd, L"STATIC", L"Laufzeit: 00:00:00", 0, 520, 330, 240, 20, 0, nullptr);
    hStatOk = Ctrl(hwnd, L"STATIC", L"Vollständig: 0 Dateien", 0, 30, 360, 230, 20, 0, nullptr);
    hStatDamaged = Ctrl(hwnd, L"STATIC", L"Beschädigt: 0  |  Unlesbar: 0", 0, 270, 360, 240, 20, 0, nullptr);
    hStatMissing = Ctrl(hwnd, L"STATIC", L"Fehlende Daten: 0 Byte", 0, 520, 360, 240, 20, 0, hFontBold);

    hLblStatus = Ctrl(hwnd, L"STATIC", L"Bereit. Quelle wählen oder einen Ordner in dieses Fenster ziehen.", SS_ENDELLIPSIS, 15,
                      410, 760, 20, ID_LBL_STATUS, nullptr);
    hProgress = Ctrl(hwnd, PROGRESS_CLASSW, nullptr, PBS_SMOOTH, 15, 433, 760, 22, ID_PROGRESS, nullptr);
    SendMessageW(hProgress, PBM_SETRANGE, 0, MAKELPARAM(0, 1000));
    hEditLog = Ctrl(hwnd, L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY, 15, 465, 760, 200,
                    ID_EDIT_LOG, hFontMono, WS_EX_CLIENTEDGE);
    SendMessageW(hEditLog, EM_SETLIMITTEXT, 0, 0);

    if (!IsElevated())
        AppendLog(L"Hinweis: Ohne Administratorrechte sind geschützte Ordner und das Sichern ganzer Laufwerke nicht möglich "
                  L"(Rechtsklick auf das Programm -> 'Als Administrator ausführen').");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        CreateUi(hwnd);
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        UINT n = DragQueryFileW(drop, 0, nullptr, 0);
        if (n && !g_running) {
            std::wstring p(n + 1, L'\0');
            DragQueryFileW(drop, 0, &p[0], n + 1);
            p.resize(n);
            SetWindowTextW(hEditSrc, p.c_str());
            SetWindowTextW(hLblStatus, L"Quelle per Drag & Drop übernommen.");
        }
        DragFinish(drop);
        return 0;
    }

    case WM_APP_LOG: {
        auto* s = reinterpret_cast<std::wstring*>(lParam);
        AppendLog(*s);
        delete s;
        return 0;
    }
    case WM_APP_STATS: {
        auto* s = reinterpret_cast<job::JobStats*>(lParam);
        UpdateStats(*s);
        delete s;
        return 0;
    }
    case WM_APP_AUTOPAUSE: {
        auto* s = reinterpret_cast<std::wstring*>(lParam);
        SetWindowTextW(hBtnPause, L"Weiter");
        SetWindowTextW(hLblStatus, s->c_str());
        delete s;
        FLASHWINFO fi{sizeof(fi), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&fi);
        MessageBeep(MB_ICONWARNING);
        return 0;
    }
    case WM_APP_FINISHED:
        if (g_worker.joinable()) g_worker.join();
        g_running = false;
        SetRunningUi(false);
        if (g_closeWhenDone) {
            DestroyWindow(hwnd);
        } else {
            MessageBeep(MB_ICONINFORMATION);
            FLASHWINFO fi{sizeof(fi), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
            FlashWindowEx(&fi);
        }
        return 0;

    case WM_TIMER:
        if (wParam == ID_TIMER_FORCECLOSE) DestroyWindow(hwnd);  // Laufwerk hängt -> nicht ewig warten
        return 0;

    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id >= ID_DRIVE_MENU_BASE && id < ID_DRIVE_MENU_BASE + static_cast<int>(g_drives.size())) {
            SetWindowTextW(hEditSrc, g_drives[static_cast<size_t>(id - ID_DRIVE_MENU_BASE)].path.c_str());
            SetWindowTextW(hLblStatus, L"Image-Modus: Das ganze Laufwerk wird als .img-Datei in den Zielordner gesichert "
                                       L"(benötigt so viel freien Platz, wie das Laufwerk groß ist).");
        } else if (id == ID_BTN_SRC_DIR && !g_running) {
            std::wstring p = PickPath(hwnd, true);
            if (!p.empty()) SetWindowTextW(hEditSrc, p.c_str());
        } else if (id == ID_BTN_SRC_FILE && !g_running) {
            std::wstring p = PickPath(hwnd, false);
            if (!p.empty()) SetWindowTextW(hEditSrc, p.c_str());
        } else if (id == ID_BTN_SRC_DRIVE && !g_running) {
            ShowDriveMenu(hwnd);
        } else if (id == ID_BTN_DST_DIR && !g_running) {
            std::wstring p = PickPath(hwnd, true);
            if (!p.empty()) SetWindowTextW(hEditDst, p.c_str());
        } else if (id == ID_BTN_OPEN_DST) {
            std::wstring d = GetText(hEditDst);
            if (!d.empty()) {
                CreateDirectoryW(d.c_str(), nullptr);
                ShellExecuteW(hwnd, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        } else if (id == ID_BTN_CLEAR_LOG) {
            SetWindowTextW(hEditLog, L"");
        } else if (id == ID_BTN_START && !g_running) {
            StartRescue(hwnd);
        } else if (id == ID_BTN_PAUSE && g_running) {
            bool nowPaused = !job::g_paused;
            job::g_paused = nowPaused;
            SetWindowTextW(hBtnPause, nowPaused ? L"Weiter" : L"Pause");
            job::Log(nowPaused ? L"[PAUSE] durch Benutzer." : L"[WEITER] Vorgang wird fortgesetzt ...");
        } else if (id == ID_BTN_STOP && g_running) {
            job::g_cancel = true;
            job::g_paused = false;
            EnableWindow(hBtnPause, FALSE);
            EnableWindow(hBtnStop, FALSE);
            SetWindowTextW(hLblStatus, L"Breche ab und speichere den Fortschritt ...");
        }
        return 0;
    }

    case WM_CLOSE:
        if (g_running) {
            if (MessageBoxW(hwnd, L"Die Rettung läuft noch. Abbrechen und beenden?\n(Der Fortschritt wird gespeichert, "
                                  L"ein erneuter Start setzt fort.)",
                            kTitle, MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            job::g_cancel = true;
            job::g_paused = false;
            g_closeWhenDone = true;
            EnableWindow(hwnd, FALSE);
            SetWindowTextW(hLblStatus, L"Beende – speichere Fortschritt ...");
            SetTimer(hwnd, ID_TIMER_FORCECLOSE, 20000, nullptr);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_worker.joinable()) g_worker.detach();  // hängt im Treiber -> Prozess beendet ihn
        hMainWnd = nullptr;
        DeleteObject(hFontNormal);
        DeleteObject(hFontBold);
        DeleteObject(hFontMono);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// Kommandozeile: sector_rescue_gui.exe --cli <Quelle> <Ziel> [Timeout-ms]
int RunCli(int argc, wchar_t** argv) {
    if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
        FILE* f;
        _wfreopen_s(&f, L"CONOUT$", L"w", stdout);
    }
    if (argc < 4) {
        wprintf(L"Aufruf: %ls --cli <Quelle> <Ziel> [Timeout-ms]\n", argv[0]);
        return 2;
    }
    job::JobConfig cfg;
    cfg.src = argv[2];
    cfg.dst = argv[3];
    if (argc > 4) cfg.timeoutMs = static_cast<DWORD>(_wtoi(argv[4]));
    std::wstring warning, err = job::Validate(cfg, warning);
    if (!err.empty()) {
        wprintf(L"%ls\n", err.c_str());
        return 2;
    }
    job::JobCallbacks cb;
    cb.log = [](const std::wstring& l) {
        std::string u(static_cast<size_t>(WideCharToMultiByte(CP_UTF8, 0, l.c_str(), -1, nullptr, 0, nullptr, nullptr)), '\0');
        WideCharToMultiByte(CP_UTF8, 0, l.c_str(), -1, &u[0], static_cast<int>(u.size()), nullptr, nullptr);
        std::printf("%s\n", u.c_str());
        std::fflush(stdout);
    };
    cb.autoPaused = [](const std::wstring&) { job::g_cancel = true; };  // ohne Oberfläche: beenden
    SetConsoleOutputCP(CP_UTF8);
    job::Run(cfg, cb);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc >= 2 && std::wstring(argv[1]) == L"--cli") return RunCli(argc, argv);

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icex{sizeof(icex), ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icex);

    HDC dc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"DatenrettungSektorRescue";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_SHIELD);
    RegisterClassExW(&wc);

    RECT rc{0, 0, S(790), S(680)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);
    hMainWnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                               rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
    ShowWindow(hMainWnd, show);
    UpdateWindow(hMainWnd);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        if (IsDialogMessageW(hMainWnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    // Falls der Arbeits-Thread noch im Treiber hängt: Prozess hart beenden
    ExitProcess(0);
}
