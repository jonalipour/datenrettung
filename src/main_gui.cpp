// Oberfläche der Datenrettung (reines Win32, keine zusätzlichen Bibliotheken).
// Alles wird selbst gezeichnet (Karten, Knöpfe, Kennzahlen, Blockkarte), damit das
// Programm modern aussieht und trotzdem als einzelne .exe ohne Abhängigkeiten läuft.
#include "rescue_job.h"
#include "results_window.h"
#include "fs/bitlocker.h"
#include "fs/catalog.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace winio;

namespace {

constexpr UINT WM_APP_LOG = WM_APP + 1;
constexpr UINT WM_APP_STATS = WM_APP + 2;
constexpr UINT WM_APP_FINISHED = WM_APP + 3;
constexpr UINT WM_APP_AUTOPAUSE = WM_APP + 4;
constexpr UINT WM_APP_CATALOG = WM_APP + 5;

enum : int {
    ID_EDIT_SRC = 101, ID_BTN_SRC_DIR, ID_BTN_SRC_FILE, ID_BTN_SRC_DRIVE, ID_EDIT_DST, ID_BTN_DST_DIR,
    ID_EDIT_TIMEOUT, ID_EDIT_SKIP, ID_EDIT_RETRIES, ID_CHK_FINESTEP, ID_CHK_TIMESTAMPS,
    ID_BTN_START, ID_BTN_PAUSE, ID_BTN_STOP, ID_BTN_OPEN_DST, ID_BTN_CLEAR_LOG, ID_EDIT_LOG, ID_BTN_ADMIN, ID_DASH, ID_BTN_FILES, ID_BTN_OPEN_IMAGE, ID_BTN_EXPLORE,
    ID_TIMER_FORCECLOSE = 900,
    ID_DRIVE_MENU_BASE = 1000,
};

const wchar_t* kTitle = L"Datenrettung – Sektor-Rettung v3.4";

// ------------------------------------------------------------------ Farben

COLORREF Hex(unsigned v) { return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF); }

const COLORREF cBg = Hex(0xF2F4F7);
const COLORREF cHeader = Hex(0x14304D);
const COLORREF cHeaderSub = Hex(0xA8BFD6);
const COLORREF cCard = Hex(0xFFFFFF);
const COLORREF cBorder = Hex(0xDCE2E9);
const COLORREF cText = Hex(0x1C2733);
const COLORREF cMuted = Hex(0x5E6E7F);
const COLORREF cCaption = Hex(0x7B8895);
const COLORREF cFocus = Hex(0x2F7DE1);
const COLORREF cGreen = Hex(0x1E9E5A);
const COLORREF cRed = Hex(0xD64545);
const COLORREF cAmber = Hex(0xD98E04);
const COLORREF cBlue = Hex(0x2F7DE1);
const COLORREF cViolet = Hex(0x7C5CD6);
const COLORREF cTrack = Hex(0xE4E9EF);
const COLORREF cBlockPending = Hex(0xD9DFE6);
const COLORREF cBlockOk = Hex(0x2DB36F);
const COLORREF cBlockPartial = Hex(0xA6E0C0);
const COLORREF cBlockBad = Hex(0xE04B4B);

// ------------------------------------------------------------------ Zustand

HWND hMainWnd, hEditSrc, hEditDst, hEditTimeout, hEditSkip, hEditRetries, hChkFineStep, hChkTimestamps;
HWND hBtnStart, hBtnPause, hBtnStop, hEditLog, hDash, hBtnFiles, hBtnOpenImage, hBtnExplore;
std::shared_ptr<job::LiveState> g_live;
bool g_treatAsDevice = false;  // Startoption --als-laufwerk (Datei wie Laufwerk sichern)
std::vector<HWND> g_lockWhileRunning;
HFONT hFontNormal, hFontBold, hFontCaption, hFontTitle, hFontBig, hFontMono, hFontSmall;
HBRUSH hBrushCard;
int g_dpi = 96;
HWND g_focusEdit = nullptr;

std::thread g_worker;
bool g_running = false;
bool g_closeWhenDone = false;
bool g_elevated = false;
std::vector<DriveInfo> g_drives;
job::JobStats g_stats;
bool g_haveStats = false;

enum class BtnKind { Primary, Warning, Danger, Secondary, Link, HeaderGhost, Accent };
std::map<HWND, BtnKind> g_btnKind;

int S(int v) { return MulDiv(v, g_dpi, 96); }
int Unscale(int v) { return MulDiv(v, 96, g_dpi); }

// ------------------------------------------------------------------ Layout (logische Pixel bei 96 DPI)

constexpr int kWidth = 920;
struct LRect { int x, y, w, h; };
const LRect rCardPaths{16, 80, 888, 132};
const LRect rCardSettings{16, 224, 888, 88};
const LRect rDash{16, 376, 888, 276};
const int kLogTop = 664;

const LRect fSrc{32, 110, 520, 30};
const LRect fDst{32, 170, 520, 30};
const LRect fTimeout{32, 256, 100, 30};
const LRect fSkip{148, 256, 100, 30};
const LRect fRetries{264, 256, 100, 30};

RECT ToRect(const LRect& r) { return RECT{S(r.x), S(r.y), S(r.x + r.w), S(r.y + r.h)}; }

LRect LogCard(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    int h = std::max(90, Unscale(rc.bottom) - kLogTop - 16);
    return LRect{16, kLogTop, 888, h};
}

// ------------------------------------------------------------------ Zeichen-Helfer

void FillRect2(HDC dc, const RECT& r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

void RoundBox(HDC dc, const RECT& r, int radius, COLORREF fill, COLORREF border) {
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

void Text(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT fmt = DT_LEFT | DT_TOP | DT_SINGLELINE) {
    SelectObject(dc, f);
    SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s.c_str(), -1, &r, fmt | DT_NOPREFIX);
}

void TextAt(HDC dc, const std::wstring& s, int x, int y, int w, int h, HFONT f, COLORREF c, UINT fmt = DT_LEFT | DT_TOP | DT_SINGLELINE) {
    Text(dc, s, RECT{S(x), S(y), S(x + w), S(y + h)}, f, c, fmt);
}

// Doppelt gepuffertes Zeichnen gegen Flackern
struct BufferedPaint {
    HWND hwnd;
    PAINTSTRUCT ps;
    HDC wnd, dc;
    HBITMAP bmp;
    HGDIOBJ old;
    RECT rc;
    explicit BufferedPaint(HWND h) : hwnd(h) {
        wnd = BeginPaint(h, &ps);
        GetClientRect(h, &rc);
        dc = CreateCompatibleDC(wnd);
        bmp = CreateCompatibleBitmap(wnd, std::max(1L, rc.right), std::max(1L, rc.bottom));
        old = SelectObject(dc, bmp);
    }
    ~BufferedPaint() {
        BitBlt(wnd, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(hwnd, &ps);
    }
};

std::wstring Num(double v, int decimals) {
    wchar_t buf[64];
    swprintf(buf, 64, L"%.*f", decimals, v);
    std::wstring s = buf;
    for (auto& ch : s)
        if (ch == L'.') ch = L',';
    return s;
}

std::wstring Duration(double sec) {
    if (sec < 0) return L"–";
    long long s = static_cast<long long>(sec + 0.5);
    if (s < 60) return L"< 1 min";
    long long h = s / 3600, m = (s % 3600) / 60;
    if (h >= 48) return std::to_wstring(h / 24) + L" Tage";
    if (h > 0) return std::to_wstring(h) + L" h " + std::to_wstring(m) + L" min";
    return std::to_wstring(m) + L" min";
}

std::wstring Clock(ULONGLONG s) {
    wchar_t buf[32];
    swprintf(buf, 32, L"%02llu:%02llu:%02llu", s / 3600, (s % 3600) / 60, s % 60);
    return buf;
}

// ------------------------------------------------------------------ Allgemeine Helfer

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

// ------------------------------------------------------------------ Knöpfe (selbst gezeichnet, mit Hover)

LRESULT CALLBACK ButtonSubclass(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_MOUSEMOVE && !GetPropW(h, L"hover")) {
        SetPropW(h, L"hover", reinterpret_cast<HANDLE>(1));
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        InvalidateRect(h, nullptr, FALSE);
    } else if (msg == WM_MOUSELEAVE) {
        RemovePropW(h, L"hover");
        InvalidateRect(h, nullptr, FALSE);
    } else if (msg == WM_NCDESTROY) {
        RemovePropW(h, L"hover");
        RemoveWindowSubclass(h, ButtonSubclass, 1);
    }
    return DefSubclassProc(h, msg, wp, lp);
}

COLORREF Darker(COLORREF c, int pct) {
    return RGB(GetRValue(c) * (100 - pct) / 100, GetGValue(c) * (100 - pct) / 100, GetBValue(c) * (100 - pct) / 100);
}

void DrawButton(const DRAWITEMSTRUCT* di) {
    HWND h = di->hwndItem;
    BtnKind kind = g_btnKind.count(h) ? g_btnKind[h] : BtnKind::Secondary;
    bool disabled = (di->itemState & ODS_DISABLED) != 0;
    bool pressed = (di->itemState & ODS_SELECTED) != 0;
    bool hover = GetPropW(h, L"hover") != nullptr;
    RECT r = di->rcItem;
    HDC dc = di->hDC;

    COLORREF parentBg = (kind == BtnKind::HeaderGhost) ? cHeader : (kind == BtnKind::Link ? cCard : cBg);
    FillRect2(dc, r, parentBg);

    COLORREF fill = cCard, border = cBorder, text = cText;
    switch (kind) {
    case BtnKind::Primary: fill = cGreen; border = cGreen; text = RGB(255, 255, 255); break;
    case BtnKind::Warning: fill = cAmber; border = cAmber; text = RGB(255, 255, 255); break;
    case BtnKind::Danger: fill = cRed; border = cRed; text = RGB(255, 255, 255); break;
    case BtnKind::Accent: fill = cBlue; border = cBlue; text = RGB(255, 255, 255); break;
    case BtnKind::Secondary: fill = cCard; border = cBorder; text = cText; break;
    case BtnKind::Link: fill = cCard; border = cCard; text = cBlue; break;
    case BtnKind::HeaderGhost: fill = Hex(0x1F4266); border = Hex(0x3A5F86); text = RGB(255, 255, 255); break;
    }
    if (disabled) {
        fill = (kind == BtnKind::Link || kind == BtnKind::Secondary) ? cCard : Hex(0xE6EAEF);
        border = (kind == BtnKind::Link) ? cCard : Hex(0xE0E5EB);
        text = Hex(0xA7B1BC);
    } else if (pressed) {
        fill = (kind == BtnKind::Secondary || kind == BtnKind::Link) ? Hex(0xE9EEF4) : Darker(fill, 18);
        if (kind != BtnKind::Secondary) border = fill;
    } else if (hover) {
        fill = (kind == BtnKind::Secondary || kind == BtnKind::Link) ? Hex(0xF2F6FA) : Darker(fill, 9);
        if (kind == BtnKind::Secondary) border = Hex(0xB9C4D0);
        else if (kind != BtnKind::Link) border = fill;
    }
    RECT box = r;
    InflateRect(&box, -1, -1);
    RoundBox(dc, box, S(8), fill, border);

    wchar_t label[128] = {};
    GetWindowTextW(h, label, 128);
    HFONT f = (kind == BtnKind::Primary || kind == BtnKind::Warning || kind == BtnKind::Danger || kind == BtnKind::Accent)
                  ? hFontBold
                  : hFontNormal;
    if (kind == BtnKind::Link || kind == BtnKind::HeaderGhost) f = hFontSmall;
    Text(dc, label, r, f, text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// ------------------------------------------------------------------ Dashboard (Kennzahlen, Fortschritt, Blockkarte)

void DrawTile(HDC dc, int x, int y, int w, int h, const std::wstring& caption, const std::wstring& big, COLORREF bigColor,
              const std::wstring& sub, COLORREF accent) {
    RoundBox(dc, RECT{S(x), S(y), S(x + w), S(y + h)}, S(10), Hex(0xF7F9FB), Hex(0xE6EBF0));
    FillRect2(dc, RECT{S(x), S(y + 12), S(x) + S(3), S(y + h - 12)}, accent);  // farbiger Akzentstrich
    TextAt(dc, caption, x + 14, y + 10, w - 20, 16, hFontCaption, cCaption);
    TextAt(dc, big, x + 14, y + 26, w - 20, 30, hFontBig, bigColor, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);
    TextAt(dc, sub, x + 14, y + 56, w - 20, 18, hFontSmall, cMuted, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void PaintDashboard(HWND hwnd) {
    BufferedPaint bp(hwnd);
    HDC dc = bp.dc;
    FillRect2(dc, bp.rc, cBg);
    RECT card = bp.rc;
    card.right -= 1;
    card.bottom -= 1;
    RoundBox(dc, card, S(12), cCard, cBorder);

    const job::JobStats& s = g_stats;
    const bool active = g_haveStats;
    const bool targetKnown = active && (s.phase > 0 || s.finished) && s.targetSize > 0 && !s.folderMode;

    // ---- Kennzahlen
    const int tileW = (888 - 32 - 3 * 12) / 4, tileY = 16, tileH = 80;
    std::wstring big1 = L"–", sub1 = L"noch nicht gestartet";
    if (active) {
        if (targetKnown) {
            big1 = FormatBytes(s.targetDone);
            sub1 = L"von " + FormatBytes(s.targetSize) + L"  ·  " + Num(100.0 * s.targetDone / s.targetSize, 1) + L" %";
        } else {
            big1 = FormatBytes(s.savedBytes);
            sub1 = std::to_wstring(s.okFiles) + L" Dateien vollständig";
        }
    }
    DrawTile(dc, 16, tileY, tileW, tileH, L"GESICHERT", big1, cText, sub1, cGreen);

    double speed = s.speedMBs;
    if (active && s.finished && s.elapsedSec > 0) speed = s.savedBytes / (1024.0 * 1024.0) / s.elapsedSec;  // Durchschnitt
    std::wstring big2 = active ? Num(speed, 1) + L" MB/s" : L"–";
    std::wstring sub2 = active ? (s.finished ? L"Durchschnitt  ·  " : L"Laufzeit ") + Clock(s.elapsedSec) : L"Laufzeit –";
    DrawTile(dc, 16 + (tileW + 12), tileY, tileW, tileH, L"TEMPO", big2, cText, sub2, cBlue);

    std::wstring big3 = L"–", sub3 = L"wird beim Start geschätzt";
    if (active) {
        if (s.finished) {
            big3 = L"Fertig";
            sub3 = L"nach " + Clock(s.elapsedSec);
        } else if (s.phase == 2) {
            big3 = L"Nacharbeit";
            sub3 = L"Phase 2: defekte Stellen";
        } else if (s.etaSec >= 0) {
            big3 = Duration(s.etaSec);
            sub3 = L"Phase 1 von 2: Kopieren";
        } else {
            big3 = s.folderMode ? L"Läuft" : L"…";
            sub3 = s.folderMode ? L"Ordner werden durchsucht" : L"Phase 1 von 2: Kopieren";
        }
    }
    DrawTile(dc, 16 + 2 * (tileW + 12), tileY, tileW, tileH, L"RESTZEIT", big3, cText, sub3, cViolet);

    rescue::i64 badBytes = targetKnown ? s.targetBad : s.missingBytes;
    if (targetKnown && s.phase == 0) badBytes = std::max(badBytes, s.missingBytes);
    std::wstring big4 = active ? FormatBytes(badBytes) : L"–";
    COLORREF col4 = !active ? cText : (badBytes > 0 ? cRed : cGreen);
    std::wstring sub4 = L"Lesefehler";
    if (active) {
        if (s.folderMode)
            sub4 = std::to_wstring(s.damagedFiles) + L" beschädigt  ·  " + std::to_wstring(s.failedFiles) + L" unlesbar";
        else
            sub4 = badBytes > 0 ? (s.finished ? L"endgültig unlesbar" : L"wird nachgearbeitet") : L"keine Lesefehler";
    }
    DrawTile(dc, 16 + 3 * (tileW + 12), tileY, tileW, tileH, L"DEFEKT", big4, col4, sub4, cRed);

    // ---- Status + Fortschrittsbalken
    std::wstring status = active ? s.status : L"Bereit. Quelle und Ziel wählen, dann „Rettung starten“.";
    TextAt(dc, status, 16, 108, 856, 18, hFontNormal, cText, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_PATH_ELLIPSIS);

    double frac = 0;
    if (targetKnown) frac = static_cast<double>(s.targetDone) / s.targetSize;
    else if (active) frac = s.filePermille / 1000.0;
    if (active && s.finished && !g_running && s.missingBytes == 0 && !targetKnown) frac = 1.0;
    frac = std::min(1.0, std::max(0.0, frac));
    RECT track{S(16), S(130), S(16 + 856), S(130 + 22)};
    RoundBox(dc, track, S(10), cTrack, cTrack);
    COLORREF barCol = (s.phase == 2) ? cViolet : (s.finished ? cGreen : cBlue);
    if (frac > 0) {
        RECT fill = track;
        fill.right = fill.left + std::max<LONG>(S(10), static_cast<LONG>((track.right - track.left) * frac));
        RoundBox(dc, fill, S(10), barCol, barCol);
    }
    std::wstring pct = Num(frac * 100.0, 1) + L" %" + (active && !targetKnown && s.folderMode ? L"  (aktuelle Datei)" : L"");
    Text(dc, pct, track, hFontBold, frac > 0.52 ? RGB(255, 255, 255) : cText, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // ---- Blockkarte
    TextAt(dc, L"BLOCKKARTE", 16, 166, 200, 16, hFontCaption, cCaption);
    struct Legend {
        COLORREF c;
        const wchar_t* t;
    } legend[] = {{cBlockOk, L"gesichert"}, {cBlockPartial, L"teilweise"}, {cBlockBad, L"defekt"},
                  {cBlockPending, L"offen"}, {cBlue, L"aktuell"}};
    int lx = 872;
    for (int i = 4; i >= 0; --i) {
        SIZE sz;
        SelectObject(dc, hFontSmall);
        GetTextExtentPoint32W(dc, legend[i].t, static_cast<int>(wcslen(legend[i].t)), &sz);
        int tw = Unscale(sz.cx);
        lx -= tw;
        TextAt(dc, legend[i].t, lx, 165, tw + 4, 16, hFontSmall, cMuted);
        lx -= 14;
        FillRect2(dc, RECT{S(lx), S(169), S(lx + 9), S(178)}, legend[i].c);
        lx -= 14;
    }

    RECT mapR{S(16), S(186), S(16 + 856), S(186 + 74)};
    const auto& b = s.blocks;
    if (b.empty()) {
        RoundBox(dc, mapR, S(8), Hex(0xF7F9FB), Hex(0xE6EBF0));
        Text(dc, active ? L"Die Blockkarte erscheint beim Sichern ganzer Laufwerke und bei großen Dateien."
                        : L"Hier sieht man live, welche Bereiche gesichert sind und wo die Platte Fehler hat.",
             mapR, hFontSmall, cCaption, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        const int cols = 120, rows = static_cast<int>((b.size() + cols - 1) / cols);
        const double cw = static_cast<double>(mapR.right - mapR.left) / cols;
        const double ch = static_cast<double>(mapR.bottom - mapR.top) / rows;
        const int gap = std::max(1, S(1));
        for (size_t i = 0; i < b.size(); ++i) {
            int c = static_cast<int>(i % cols), r = static_cast<int>(i / cols);
            RECT cell{mapR.left + static_cast<LONG>(c * cw), mapR.top + static_cast<LONG>(r * ch),
                      mapR.left + static_cast<LONG>((c + 1) * cw) - gap, mapR.top + static_cast<LONG>((r + 1) * ch) - gap};
            COLORREF col = cBlockPending;
            switch (b[i]) {
            case job::BlockOk: col = cBlockOk; break;
            case job::BlockPartial: col = cBlockPartial; break;
            case job::BlockBad: col = cBlockBad; break;
            case job::BlockCurrent: col = cBlue; break;
            default: break;
            }
            FillRect2(dc, cell, col);
        }
    }
}

LRESULT CALLBACK DashProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: PaintDashboard(h); return 0;
    case WM_ERASEBKGND: return 1;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

// ------------------------------------------------------------------ Hauptfenster zeichnen

void PaintField(HDC dc, const LRect& f, HWND edit) {
    bool focus = (g_focusEdit == edit);
    bool enabled = IsWindowEnabled(edit) != FALSE;
    RECT r = ToRect(f);
    RoundBox(dc, r, S(8), cCard, focus ? cFocus : (enabled ? Hex(0xC9D2DC) : Hex(0xE3E8ED)));
    if (focus) {  // zweite Linie = kräftigerer Fokusrahmen
        RECT in = r;
        InflateRect(&in, -1, -1);
        HPEN p = CreatePen(PS_SOLID, 1, cFocus);
        HGDIOBJ op = SelectObject(dc, p), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        RoundRect(dc, in.left, in.top, in.right, in.bottom, S(7), S(7));
        SelectObject(dc, op);
        SelectObject(dc, ob);
        DeleteObject(p);
    }
}

void PaintMain(HWND hwnd) {
    BufferedPaint bp(hwnd);
    HDC dc = bp.dc;
    FillRect2(dc, bp.rc, cBg);

    // Kopfzeile
    FillRect2(dc, RECT{0, 0, bp.rc.right, S(64)}, cHeader);
    // Logo: stilisierte Festplatte (Scheibe + Lesekopf)
    RoundBox(dc, RECT{S(18), S(16), S(50), S(48)}, S(10), cGreen, cGreen);
    {
        HBRUSH wb = CreateSolidBrush(RGB(255, 255, 255)), gb = CreateSolidBrush(cGreen);
        HPEN np = static_cast<HPEN>(GetStockObject(NULL_PEN));
        HGDIOBJ op = SelectObject(dc, np), ob = SelectObject(dc, wb);
        Ellipse(dc, S(24), S(22), S(45), S(43));
        SelectObject(dc, gb);
        Ellipse(dc, S(31), S(29), S(38), S(36));
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(wb);
        DeleteObject(gb);
    }
    TextAt(dc, L"Datenrettung", 62, 11, 400, 26, hFontTitle, RGB(255, 255, 255));
    TextAt(dc, L"Sektor-Rettung v3.4 (mit BitLocker + Mac)  ·  liest weiter, wo Windows hängen bleibt", 62, 37, 760, 18, hFontSmall, cHeaderSub);
    if (g_elevated) {
        FillRect2(dc, RECT{S(778), S(29), S(786), S(37)}, Hex(0x3DDC84));
        TextAt(dc, L"Administrator", 792, 24, 110, 18, hFontSmall, cHeaderSub);
    }

    // Karte: Quelle & Ziel
    RoundBox(dc, ToRect(rCardPaths), S(12), cCard, cBorder);
    TextAt(dc, L"QUELLE  ·  defekter Datenträger, Ordner oder Datei (auch per Drag & Drop)", 32, 92, 760, 16, hFontCaption,
           cCaption);
    PaintField(dc, fSrc, hEditSrc);
    TextAt(dc, L"ZIEL  ·  Ordner auf einem intakten Laufwerk", 32, 152, 520, 16, hFontCaption, cCaption);
    PaintField(dc, fDst, hEditDst);

    // Karte: Einstellungen
    RoundBox(dc, ToRect(rCardSettings), S(12), cCard, cBorder);
    TextAt(dc, L"TIMEOUT (MS)", 32, 238, 110, 16, hFontCaption, cCaption);
    TextAt(dc, L"SPRUNGWEITE (KB)", 148, 238, 120, 16, hFontCaption, cCaption);
    TextAt(dc, L"WIEDERHOLUNGEN", 264, 238, 120, 16, hFontCaption, cCaption);
    PaintField(dc, fTimeout, hEditTimeout);
    PaintField(dc, fSkip, hEditSkip);
    PaintField(dc, fRetries, hEditRetries);


    // Karte: Protokoll
    LRect lc = LogCard(hwnd);
    RoundBox(dc, ToRect(lc), S(12), cCard, cBorder);
    TextAt(dc, L"PROTOKOLL", lc.x + 16, lc.y + 13, 200, 16, hFontCaption, cCaption);
}

// ------------------------------------------------------------------ Steuerung

void SetRunningUi(bool running) {
    EnableWindow(hBtnStart, !running);
    EnableWindow(hBtnExplore, !running);
    EnableWindow(hBtnPause, running);
    EnableWindow(hBtnStop, running);
    SetWindowTextW(hBtnPause, L"Pause");
    g_btnKind[hBtnPause] = BtnKind::Warning;
    for (HWND h : g_lockWhileRunning) EnableWindow(h, !running);
    InvalidateRect(hMainWnd, nullptr, FALSE);
}

void SetStatusText(const std::wstring& s) {
    g_stats.status = s;
    InvalidateRect(hDash, nullptr, FALSE);
}

void StartRescue(HWND hwnd, bool explore) {
    job::JobConfig cfg;
    cfg.src = GetText(hEditSrc);
    if (explore) {
        // Laufwerksbuchstabe ("E:" oder "E:\") -> Partition direkt lesen
        std::wstring s = cfg.src;
        while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
        if (s.size() == 2 && s[1] == L':') cfg.src = std::wstring(L"\\\\.\\") + s;
        if (!IsDevicePath(cfg.src) && !g_treatAsDevice) {
            MessageBoxW(hwnd, L"„Laufwerk durchsuchen“ liest einen Datenträger direkt – unabhängig von Windows.\n\n"
                              L"Bitte zuerst über „Laufwerk …“ die Festplatte, SD-Karte oder den USB-Stick wählen "
                              L"(oder einen Laufwerksbuchstaben wie E: eingeben).",
                        L"Laufwerk durchsuchen", MB_ICONINFORMATION);
            return;
        }
        cfg.exploreOnly = true;
    }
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
    if (IsDevicePath(cfg.src) && !g_elevated && !g_treatAsDevice) {
        if (MessageBoxW(hwnd, L"Für den direkten Zugriff auf ein Laufwerk werden Administratorrechte benötigt.\n\n"
                              L"Programm jetzt als Administrator neu starten?",
                        kTitle, MB_YESNO | MB_ICONQUESTION) == IDYES)
            RestartAsAdmin(hwnd);
        return;
    }

    job::g_paused = false;
    job::g_cancel = false;
    g_running = true;
    g_stats = job::JobStats();
    g_stats.status = L"Starte ...";
    g_haveStats = true;
    SetRunningUi(true);
    InvalidateRect(hDash, nullptr, FALSE);

    job::JobCallbacks cb;
    cb.log = [](const std::wstring& l) { PostOwned(WM_APP_LOG, new std::wstring(l)); };
    cb.stats = [](const job::JobStats& s) { PostOwned(WM_APP_STATS, new job::JobStats(s)); };
    cb.autoPaused = [](const std::wstring& m) { PostOwned(WM_APP_AUTOPAUSE, new std::wstring(m)); };
    cb.catalogReady = [] {
        if (hMainWnd) PostMessageW(hMainWnd, WM_APP_CATALOG, 0, 0);
    };
    cfg.treatAsDevice = g_treatAsDevice;
    if (IsDevicePath(cfg.src) || cfg.treatAsDevice) {
        // Laufwerk-Modus: Dateiliste wird live bereitgestellt
        g_live = std::make_shared<job::LiveState>();
        g_live->exploreOnly = cfg.exploreOnly;
        cfg.live = g_live;
        EnableWindow(hBtnFiles, FALSE);
        SetWindowTextW(hBtnFiles, L"Dateiliste wird gelesen …");
    }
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
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Datenträger wählen – danach „Laufwerk durchsuchen“ oder „Komplett sichern“:");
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

// ------------------------------------------------------------------ Aufbau

HWND MakeButton(HWND parent, const wchar_t* text, int x, int y, int w, int h, int id, BtnKind kind) {
    HWND b = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, S(x), S(y), S(w), S(h),
                             parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    g_btnKind[b] = kind;
    SetWindowSubclass(b, ButtonSubclass, 1, 0);
    return b;
}

// Eingabefeld ohne eigenen Rahmen, mittig im gezeichneten Feld
HWND MakeEdit(HWND parent, const LRect& f, const wchar_t* text, int id, DWORD extra = 0) {
    int eh = 20;
    HWND e = CreateWindowExW(0, L"EDIT", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL | extra, S(f.x + 10),
                             S(f.y + (f.h - eh) / 2), S(f.w - 20), S(eh), parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(e, WM_SETFONT, reinterpret_cast<WPARAM>(hFontNormal), TRUE);
    return e;
}

HWND MakeCheck(HWND parent, const wchar_t* text, int x, int y, int w, int id) {
    HWND c = CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, S(x), S(y), S(w), S(22),
                             parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(hFontNormal), TRUE);
    SendMessageW(c, BM_SETCHECK, BST_CHECKED, 0);
    return c;
}

HFONT MakeFont(int px, int weight, const wchar_t* face = L"Segoe UI") {
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, face);
}

void LayoutLog(HWND hwnd) {
    LRect lc = LogCard(hwnd);
    MoveWindow(hEditLog, S(lc.x + 16), S(lc.y + 38), S(lc.w - 24), S(lc.h - 46), TRUE);
    MoveWindow(GetDlgItem(hwnd, ID_BTN_CLEAR_LOG), S(lc.x + lc.w - 16 - 96), S(lc.y + 8), S(96), S(26), TRUE);
}

void CreateUi(HWND hwnd) {
    hFontNormal = MakeFont(14, FW_NORMAL);
    hFontBold = MakeFont(14, FW_SEMIBOLD);
    hFontSmall = MakeFont(12, FW_NORMAL);
    hFontCaption = MakeFont(11, FW_BOLD);
    hFontTitle = MakeFont(21, FW_SEMIBOLD);
    hFontBig = MakeFont(24, FW_SEMIBOLD);
    hFontMono = CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    hBrushCard = CreateSolidBrush(cCard);
    g_elevated = IsElevated();

    if (!g_elevated) MakeButton(hwnd, L"Als Administrator starten", 712, 18, 176, 28, ID_BTN_ADMIN, BtnKind::HeaderGhost);

    // Quelle & Ziel
    hEditSrc = MakeEdit(hwnd, fSrc, L"", ID_EDIT_SRC);
    HWND b1 = MakeButton(hwnd, L"Ordner…", 560, 110, 104, 30, ID_BTN_SRC_DIR, BtnKind::Secondary);
    HWND b2 = MakeButton(hwnd, L"Datei…", 672, 110, 104, 30, ID_BTN_SRC_FILE, BtnKind::Secondary);
    HWND b3 = MakeButton(hwnd, L"Laufwerk…", 784, 110, 104, 30, ID_BTN_SRC_DRIVE, BtnKind::Secondary);
    hEditDst = MakeEdit(hwnd, fDst, L"C:\\Rettung", ID_EDIT_DST);
    HWND b4 = MakeButton(hwnd, L"Ziel wählen…", 560, 170, 104, 30, ID_BTN_DST_DIR, BtnKind::Secondary);
    MakeButton(hwnd, L"Zielordner öffnen", 672, 170, 216, 30, ID_BTN_OPEN_DST, BtnKind::Secondary);

    // Einstellungen
    hEditTimeout = MakeEdit(hwnd, fTimeout, L"1500", ID_EDIT_TIMEOUT, ES_NUMBER);
    hEditSkip = MakeEdit(hwnd, fSkip, L"1024", ID_EDIT_SKIP, ES_NUMBER);
    hEditRetries = MakeEdit(hwnd, fRetries, L"1", ID_EDIT_RETRIES, ES_NUMBER);
    hChkFineStep = MakeCheck(hwnd, L"Defekte Stellen danach in 4-KB-Schritten nacharbeiten (mehr Daten)", 400, 242, 480,
                             ID_CHK_FINESTEP);
    hChkTimestamps = MakeCheck(hwnd, L"Original-Zeitstempel behalten", 400, 268, 480, ID_CHK_TIMESTAMPS);
    g_lockWhileRunning = {hEditSrc, hEditDst, hEditTimeout, hEditSkip, hEditRetries, hChkFineStep, hChkTimestamps,
                          b1, b2, b3, b4};

    // Steuerung
    hBtnExplore = MakeButton(hwnd, L"Laufwerk durchsuchen", 16, 324, 188, 40, ID_BTN_EXPLORE, BtnKind::Accent);
    hBtnStart = MakeButton(hwnd, L"Komplett sichern", 212, 324, 160, 40, ID_BTN_START, BtnKind::Primary);
    hBtnPause = MakeButton(hwnd, L"Pause", 380, 324, 96, 40, ID_BTN_PAUSE, BtnKind::Warning);
    hBtnStop = MakeButton(hwnd, L"Beenden", 484, 324, 104, 40, ID_BTN_STOP, BtnKind::Danger);
    hBtnFiles = MakeButton(hwnd, L"Dateiliste", 600, 324, 150, 40, ID_BTN_FILES, BtnKind::Secondary);
    hBtnOpenImage = MakeButton(hwnd, L"Abbild öffnen …", 758, 324, 130, 40, ID_BTN_OPEN_IMAGE, BtnKind::Secondary);
    EnableWindow(hBtnFiles, FALSE);

    // Dashboard
    WNDCLASSW dc = {};
    dc.lpfnWndProc = DashProc;
    dc.hInstance = GetModuleHandleW(nullptr);
    dc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    dc.lpszClassName = L"DatenrettungDashboard";
    RegisterClassW(&dc);
    hDash = CreateWindowExW(0, dc.lpszClassName, L"", WS_CHILD | WS_VISIBLE, S(rDash.x), S(rDash.y), S(rDash.w), S(rDash.h),
                            hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_DASH)), dc.hInstance, nullptr);

    // Protokoll
    hEditLog = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY,
                               0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_EDIT_LOG)),
                               GetModuleHandleW(nullptr), nullptr);
    SendMessageW(hEditLog, WM_SETFONT, reinterpret_cast<WPARAM>(hFontMono), TRUE);
    SendMessageW(hEditLog, EM_SETLIMITTEXT, 0, 0);
    MakeButton(hwnd, L"Log leeren", 0, 0, 96, 26, ID_BTN_CLEAR_LOG, BtnKind::Link);
    LayoutLog(hwnd);

    SetRunningUi(false);
    if (!g_elevated)
        AppendLog(L"Hinweis: Ohne Administratorrechte sind geschützte Ordner und das Sichern ganzer Laufwerke nicht möglich.");
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        hMainWnd = hwnd;
        CreateUi(hwnd);
        DragAcceptFiles(hwnd, TRUE);
        return 0;

    case WM_PAINT: PaintMain(hwnd); return 0;
    case WM_ERASEBKGND: return 1;

    case WM_SIZE:
        if (hEditLog) {
            LayoutLog(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lParam);
        RECT rc{0, 0, S(kWidth), S(kLogTop + 120)};
        AdjustWindowRect(&rc, GetWindowLongW(hwnd, GWL_STYLE), FALSE);
        mm->ptMinTrackSize.x = mm->ptMaxTrackSize.x = rc.right - rc.left;  // Breite fest, Höhe frei
        mm->ptMinTrackSize.y = rc.bottom - rc.top;
        return 0;
    }

    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        HDC dc = reinterpret_cast<HDC>(wParam);
        SetBkColor(dc, cCard);
        SetTextColor(dc, IsWindowEnabled(reinterpret_cast<HWND>(lParam)) ? cText : cCaption);
        return reinterpret_cast<LRESULT>(hBrushCard);
    }

    case WM_DRAWITEM: {
        auto* di = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (di->CtlType == ODT_BUTTON) {
            DrawButton(di);
            return TRUE;
        }
        break;
    }

    case WM_DROPFILES: {
        HDROP drop = reinterpret_cast<HDROP>(wParam);
        UINT n = DragQueryFileW(drop, 0, nullptr, 0);
        if (n && !g_running) {
            std::wstring p(n + 1, L'\0');
            DragQueryFileW(drop, 0, &p[0], n + 1);
            p.resize(n);
            SetWindowTextW(hEditSrc, p.c_str());
            SetStatusText(L"Quelle per Drag & Drop übernommen.");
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
        // Zwischen den Phasen und am Ende die letzte Blockkarte stehen lassen
        if (s->phase == 0 && s->blocks.empty() && !g_stats.blocks.empty() && !s->folderMode) {
            s->blocks = g_stats.blocks;
            s->targetSize = g_stats.targetSize;
            s->targetDone = g_stats.targetDone;
            s->targetBad = g_stats.targetBad;
            s->targetName = g_stats.targetName;
            s->deviceMode = g_stats.deviceMode;
            for (auto& blk : s->blocks)
                if (blk == job::BlockCurrent) blk = job::BlockOk;
        }
        g_stats = *s;
        g_haveStats = true;
        delete s;
        InvalidateRect(hDash, nullptr, FALSE);
        return 0;
    }
    case WM_APP_AUTOPAUSE: {
        auto* s = reinterpret_cast<std::wstring*>(lParam);
        SetWindowTextW(hBtnPause, L"Weiter");
        g_btnKind[hBtnPause] = BtnKind::Primary;
        InvalidateRect(hBtnPause, nullptr, FALSE);
        SetStatusText(*s);
        delete s;
        FLASHWINFO fi{sizeof(fi), hwnd, FLASHW_ALL | FLASHW_TIMERNOFG, 0, 0};
        FlashWindowEx(&fi);
        MessageBeep(MB_ICONWARNING);
        return 0;
    }
    case WM_APP_CATALOG:
        if (g_live) {
            std::size_t files = 0;
            {
                std::lock_guard<std::mutex> lock(g_live->mu);
                if (g_live->catalog) files = g_live->catalog->fileCount();
            }
            std::wstring t = L"Dateiliste (" + std::to_wstring(files) + L")";
            SetWindowTextW(hBtnFiles, t.c_str());
            EnableWindow(hBtnFiles, TRUE);
            results::ShowLive(hwnd, g_live);  // sofort anzeigen – die Sicherung läuft weiter
        }
        return 0;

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
        int code = HIWORD(wParam);
        if (code == EN_SETFOCUS || code == EN_KILLFOCUS) {
            g_focusEdit = (code == EN_SETFOCUS) ? reinterpret_cast<HWND>(lParam) : nullptr;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (id >= ID_DRIVE_MENU_BASE && id < ID_DRIVE_MENU_BASE + static_cast<int>(g_drives.size())) {
            SetWindowTextW(hEditSrc, g_drives[static_cast<size_t>(id - ID_DRIVE_MENU_BASE)].path.c_str());
            SetStatusText(L"Datenträger gewählt. „Laufwerk durchsuchen“ zeigt sofort alle vorhandenen und gelöschten Dateien; "
                          L"„Komplett sichern“ kopiert zusätzlich den ganzen Datenträger.");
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
        } else if (id == ID_BTN_FILES) {
            if (g_live) results::ShowLive(hwnd, g_live);
        } else if (id == ID_BTN_OPEN_IMAGE) {
            std::wstring p = PickPath(hwnd, false);
            if (!p.empty()) results::OpenImageFile(hwnd, p);
        } else if (id == ID_BTN_CLEAR_LOG) {
            SetWindowTextW(hEditLog, L"");
        } else if (id == ID_BTN_ADMIN) {
            if (!g_running) RestartAsAdmin(hwnd);
        } else if (id == ID_BTN_START && !g_running) {
            StartRescue(hwnd, false);
        } else if (id == ID_BTN_EXPLORE && !g_running) {
            StartRescue(hwnd, true);
        } else if (id == ID_BTN_PAUSE && g_running) {
            bool nowPaused = !job::g_paused;
            job::g_paused = nowPaused;
            SetWindowTextW(hBtnPause, nowPaused ? L"Weiter" : L"Pause");
            g_btnKind[hBtnPause] = nowPaused ? BtnKind::Primary : BtnKind::Warning;
            InvalidateRect(hBtnPause, nullptr, FALSE);
            job::Log(nowPaused ? L"[PAUSE] durch Benutzer." : L"[WEITER] Vorgang wird fortgesetzt ...");
        } else if (id == ID_BTN_STOP && g_running) {
            job::g_cancel = true;
            job::g_paused = false;
            EnableWindow(hBtnPause, FALSE);
            EnableWindow(hBtnStop, FALSE);
            SetStatusText(L"Breche ab und speichere den Fortschritt ...");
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
            SetStatusText(L"Beende – speichere Fortschritt ...");
            SetTimer(hwnd, ID_TIMER_FORCECLOSE, 20000, nullptr);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_worker.joinable()) g_worker.detach();  // hängt im Treiber -> Prozess beendet ihn
        hMainWnd = nullptr;
        for (HFONT f : {hFontNormal, hFontBold, hFontSmall, hFontCaption, hFontTitle, hFontBig, hFontMono}) DeleteObject(f);
        DeleteObject(hBrushCard);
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
    for (int i = 4; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--als-laufwerk") cfg.treatAsDevice = true;  // Datei wie ein Laufwerk sichern (zum Testen)
        else cfg.timeoutMs = static_cast<DWORD>(_wtoi(argv[i]));
    }
    if (cfg.timeoutMs < 200) cfg.timeoutMs = 1500;
    cfg.live = std::make_shared<job::LiveState>();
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
    // --schluessel <Wiederherstellungsschlüssel oder Kennwort>: BitLocker-Laufwerke beim Einlesen entsperren
    std::vector<wchar_t*> args;
    for (int i = 0; argv && i < argc; ++i) {
        if (std::wstring(argv[i]) == L"--schluessel" && i + 1 < argc) {
            fsr::AddBitLockerSecret(WideToUtf8(argv[++i]));
            continue;
        }
        args.push_back(argv[i]);
    }
    if (argv) {
        argc = static_cast<int>(args.size());
        args.push_back(nullptr);
        argv = args.data();
    }
    if (argv && argc >= 2 && std::wstring(argv[1]) == L"--cli") return RunCli(argc, argv);
    if (argv && argc >= 5 && std::wstring(argv[1]) == L"--test-explorer") {
        if (AttachConsole(ATTACH_PARENT_PROCESS) || AllocConsole()) {
            FILE* f;
            _wfreopen_s(&f, L"CONOUT$", L"w", stdout);
        }
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int n = results::ExplorerRestoreCli(argv[2], argv[3], argv[4], argc >= 6 && std::wstring(argv[5]) == L"--geloeschte");
        return n < 0 ? 1 : 0;
    }
    if (argv && argc >= 4 && std::wstring(argv[1]) == L"--alle-wiederherstellen") {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        int n = results::RestoreAllCli(argv[2], argv[3], argc >= 5 && std::wstring(argv[4]) == L"--geloeschte");
        return n < 0 ? 1 : 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icex{sizeof(icex), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icex);

    HDC dc = GetDC(nullptr);
    g_dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"DatenrettungSektorRescue";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_SHIELD);
    RegisterClassExW(&wc);

    // Höhe an den Bildschirm anpassen (das Protokoll wird dann kleiner)
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX) | WS_CLIPCHILDREN;
    RECT rc{0, 0, S(kWidth), S(kLogTop + 190)};
    AdjustWindowRect(&rc, style, FALSE);
    int w = rc.right - rc.left, h = std::min<int>(rc.bottom - rc.top, work.bottom - work.top);
    int x = work.left + std::max<int>(0, ((work.right - work.left) - w) / 2);
    int y = work.top + std::max<int>(0, ((work.bottom - work.top) - h) / 2);
    hMainWnd = CreateWindowExW(WS_EX_ACCEPTFILES, wc.lpszClassName, kTitle, style, x, y, w, h, nullptr, nullptr, inst, nullptr);
    ShowWindow(hMainWnd, show);
    UpdateWindow(hMainWnd);
    // Startoptionen: --abbild <datei> öffnet ein Abbild direkt, --als-laufwerk <datei> sichert eine Datei wie ein Laufwerk
    if (argv && argc >= 3 && std::wstring(argv[1]) == L"--abbild") results::OpenImageFile(hMainWnd, argv[2]);
    if (argv && argc >= 3 && std::wstring(argv[1]) == L"--als-laufwerk") {
        g_treatAsDevice = true;
        SetWindowTextW(hEditSrc, argv[2]);
        if (argc >= 4) SetWindowTextW(hEditDst, argv[3]);
    }

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        if (results::PreTranslate(&m)) continue;
        if (IsDialogMessageW(hMainWnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    // Falls der Arbeits-Thread noch im Treiber hängt: Prozess hart beenden
    ExitProcess(0);
}
