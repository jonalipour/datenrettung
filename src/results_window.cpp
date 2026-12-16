// Fenster "Gefundene Dateien".
//
// Links der Ordnerbaum, oben Filter nach Dateityp und Suche, in der Mitte die Liste
// (mit Häkchen und Zustand jeder Datei), rechts die Vorschau. Unten: Auswahl und
// Wiederherstellen. Gelesen wird ausschließlich aus dem Abbild – die defekte Platte
// wird dafür nicht noch einmal belastet.
#include "results_window.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <wincodec.h>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <functional>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <map>
#include <thread>
#include <unordered_map>

#include "fs/bitlocker.h"
#include "fs/catalog.h"

using namespace winio;
using fsr::Node;
using rescue::i64;

namespace results {

namespace {

// ------------------------------------------------------------------ Konstanten

constexpr UINT WM_SCAN_PROGRESS = WM_APP + 40;
constexpr UINT WM_SCAN_DONE = WM_APP + 41;
constexpr UINT WM_RESTORE_PROGRESS = WM_APP + 42;
constexpr UINT WM_RESTORE_DONE = WM_APP + 43;
constexpr UINT WM_DEEP_PROGRESS = WM_APP + 44;
constexpr UINT WM_DEEP_DONE = WM_APP + 45;
constexpr UINT WM_UNLOCK_PROGRESS = WM_APP + 46;
constexpr UINT WM_UNLOCK_DONE = WM_APP + 47;

enum : int {
    ID_TREE = 2001, ID_LIST, ID_SEARCH, ID_PREVIEW, ID_PREVIEW_TEXT,
    ID_CHIP_ALL = 2100,  // + Kategorie
    ID_TOGGLE_DELETED = 2120, ID_TOGGLE_INTACT, ID_TOGGLE_EXISTING,
    ID_SEL_ALL = 2130, ID_SEL_NONE, ID_PRIORITY, ID_RESTORE, ID_CANCEL_RESTORE, ID_DEEPSCAN, ID_UNLOCK,
    ID_TIMER_REFRESH = 1, ID_TIMER_PREVIEW, ID_TIMER_SEARCH,
};

COLORREF Hex(unsigned v) { return RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF); }
const COLORREF cBg = Hex(0xF2F4F7), cHeader = Hex(0x14304D), cHeaderSub = Hex(0xA8BFD6), cCard = Hex(0xFFFFFF),
               cBorder = Hex(0xDCE2E9), cText = Hex(0x1C2733), cMuted = Hex(0x5E6E7F), cCaption = Hex(0x7B8895),
               cGreen = Hex(0x1E9E5A), cRed = Hex(0xD64545), cAmber = Hex(0xC27C00), cBlue = Hex(0x2F7DE1),
               cTeal = Hex(0x138A72), cChipSel = Hex(0xE8F1FD);

// ------------------------------------------------------------------ Zustand

enum class FState { Folder, Intact, Available, NotRead, Pending, Damaged, DelGood, DelPartial, DelOverwritten, Unreadable, MacCompressed };

struct Session {
    std::shared_ptr<job::LiveState> live;
    std::shared_ptr<const fsr::Catalog> cat;
    rescue::RangeMap missing, bad;
    bool finished = false, complete = false;
    std::uint64_t version = ~0ull;
    std::wstring image;
    i64 diskSize = 0;
    std::vector<std::uint8_t> sel;
    std::vector<std::int8_t> hdr;        // Dateikopf-Prüfung (Cache), 99 = noch nicht geprüft
    std::vector<std::int32_t> subtree;   // Anzahl Dateien je Ordner
    std::unique_ptr<fsr::FileSource> src;
    std::size_t catCount[fsr::CatCount] = {};
    bool explore = false;               // Explorer-Modus: Daten werden nur bei Bedarf gelesen
    std::uint64_t prioDoneSeq = 0;
    std::size_t totalFiles = 0;
};

struct Ui {
    HWND hwnd = nullptr, tree = nullptr, list = nullptr, search = nullptr, preview = nullptr, previewText = nullptr;
    HWND chips[fsr::CatCount + 1] = {};
    HWND toggleDeleted = nullptr, toggleIntact = nullptr, toggleExisting = nullptr, deepScan = nullptr, selAll = nullptr, selNone = nullptr, priority = nullptr,
         restore = nullptr, cancel = nullptr, unlock = nullptr;
    HFONT fNormal = nullptr, fBold = nullptr, fSmall = nullptr, fTitle = nullptr, fCaption = nullptr;
    HBRUSH brCard = nullptr;
    HIMAGELIST sysImages = nullptr;
    int dpi = 96;
    int folderIcon = 0, driveIcon = 0;
    std::map<std::wstring, int> iconCache;
    std::unordered_map<std::int32_t, HTREEITEM> treeItems;
    std::vector<std::uint8_t> treeFilled;

    Session s;
    int category = -1;             // -1 = alle
    bool showDeleted = true, showExisting = true, onlyIntact = false;
    std::uint64_t previewWaitSeq = 0;  // Vorschau wartet auf diese Leseanforderung
    std::wstring searchText;
    std::int32_t scope = -1;       // aktueller Ordner
    std::vector<std::int32_t> view;
    int sortCol = 0;
    bool sortAsc = true;
    std::wstring headerSub;
    std::wstring scanStatus;
    bool scanning = false;
    bool imageOnly = false;   // Abbild geöffnet (keine laufende Sicherung)
    bool closing = false;
    bool diagShown = false;            // Diagnose bei leerem Ergebnis schon gezeigt
    std::thread deepWorker;
    std::atomic<bool> deepCancel{false};
    bool deepRunning = false;
    std::wstring deepStatus;
    // BitLocker entsperren
    std::thread unlockWorker;
    bool unlockRunning = false, unlockOffered = false;
    std::wstring unlockStatus, unlockError, unlockLastInput;
    RECT searchBox{};

    // Vorschau
    HBITMAP thumb = nullptr;
    int thumbW = 0, thumbH = 0;
    std::int32_t previewNode = -1;
    std::wstring previewInfo, previewNote;
    COLORREF previewNoteColor = 0;

    // Wiederherstellung
    std::thread worker;
    std::atomic<bool> cancelRestore{false};
    bool restoring = false;
    std::wstring restoreText;
    int restoreDone = 0, restoreTotal = 0;
};

Ui* g = nullptr;

int S(int v) { return MulDiv(v, g ? g->dpi : 96, 96); }

std::wstring W(const std::string& s) { return Utf8ToWide(s); }

std::wstring FmtNum(std::size_t n) {
    std::wstring s = std::to_wstring(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<size_t>(i), L".");
    return s;
}

std::wstring FmtTime(std::int64_t ft) {
    if (ft <= 0) return L"";
    FILETIME f{static_cast<DWORD>(ft & 0xFFFFFFFF), static_cast<DWORD>(static_cast<std::uint64_t>(ft) >> 32)};
    FILETIME lf;
    SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&f, &lf) || !FileTimeToSystemTime(&lf, &st)) return L"";
    wchar_t b[32];
    swprintf(b, 32, L"%02d.%02d.%04d %02d:%02d", st.wDay, st.wMonth, st.wYear, st.wHour, st.wMinute);
    return b;
}

const Node& N(std::int32_t i) { return g->s.cat->nodes[static_cast<std::size_t>(i)]; }

bool UnderDeleted(std::int32_t i) {
    for (std::int32_t p = i; p >= 0; p = N(p).parent)
        if (N(p).flags & fsr::NodeDeleted) return true;
    return false;
}

int HeaderOf(std::int32_t i) {
    std::int8_t& h = g->s.hdr[static_cast<std::size_t>(i)];
    if (h != 99) return h;
    const Node& n = N(i);
    std::uint8_t buf[64] = {};
    std::size_t len = static_cast<std::size_t>(std::min<i64>(64, n.size));
    if (!n.resident.empty()) {
        len = std::min(len, n.resident.size());
        std::memcpy(buf, n.resident.data(), len);
    } else if ((n.flags & fsr::NodeCompressed) || !g->s.src) {
        return h = -1;
    } else {
        const fsr::Extent* first = nullptr;
        for (const auto& e : n.extents)
            if (e.fileOffset == 0) first = &e;
        if (!first || first->diskOffset < 0) return h = -1;
        len = static_cast<std::size_t>(std::min<i64>(static_cast<i64>(len), first->length));
        fsr::DecryptView dv(*g->s.src);  // in entsperrten BitLocker-Laufwerken entschlüsselt lesen
        dv.source().read(first->diskOffset, buf, len);
    }
    h = static_cast<std::int8_t>(fsr::CheckHeader(n.name, buf, len));
    return h;
}

FState StateOf(std::int32_t i, i64* missingOut = nullptr) {
    const Node& n = N(i);
    if (n.isDir()) return FState::Folder;
    if (n.flags & fsr::NodeEncrypted) return FState::Unreadable;
    if (n.flags & fsr::NodeMacCompressed) return FState::MacCompressed;
    i64 miss = fsr::BytesInRanges(n, g->s.missing);
    i64 bad = fsr::BytesInRanges(n, g->s.bad);
    if (missingOut) *missingOut = std::max(miss, bad);
    bool deleted = (n.flags & fsr::NodeDeleted) || UnderDeleted(n.parent);
    if (g->s.explore) {
        // Explorer: Daten werden erst beim Ansehen/Kopieren gelesen
        if (bad > 0) return deleted ? FState::DelPartial : FState::Damaged;
        if (deleted && (n.flags & fsr::NodeOverwritten)) return FState::DelOverwritten;
        if (miss > 0) {
            if (g->s.finished) return FState::NotRead;
            return deleted ? FState::DelGood : FState::Available;
        }
    }
    if (deleted) {
        if (n.flags & fsr::NodeOverwritten) return FState::DelOverwritten;
        if (bad > 0 || (miss > 0 && g->s.finished)) return FState::DelPartial;
        if (miss > 0) return FState::Pending;
        int h = n.size > 0 ? HeaderOf(i) : 1;
        if (h == 0 || h == -2) return FState::DelOverwritten;
        return FState::DelGood;
    }
    if (bad > 0 || (miss > 0 && g->s.finished) || (n.flags & fsr::NodeTruncated)) return FState::Damaged;
    if (miss > 0) return FState::Pending;
    return FState::Intact;
}

std::wstring StateText(FState st, i64 missing) {
    switch (st) {
    case FState::Intact: return L"Intakt";
    case FState::Available: return L"Vorhanden";
    case FState::NotRead: return L"Nicht gelesen";
    case FState::Pending: return L"Wird gesichert …";
    case FState::Damaged: return missing > 0 ? L"Beschädigt (" + FormatBytes(missing) + L" fehlen)" : L"Beschädigt";
    case FState::DelGood: return L"Gelöscht – gut erhalten";
    case FState::DelPartial: return L"Gelöscht – teilweise lesbar";
    case FState::DelOverwritten: return L"Gelöscht – überschrieben";
    case FState::Unreadable: return L"Verschlüsselt (nicht lesbar)";
    case FState::MacCompressed: return L"macOS-komprimiert (nicht lesbar)";
    default: return L"";
    }
}

COLORREF StateColor(FState st) {
    switch (st) {
    case FState::Intact: return cGreen;
    case FState::DelGood: return cTeal;
    case FState::Available: return cText;
    case FState::NotRead: return cCaption;
    case FState::Pending: return cCaption;
    case FState::DelPartial:
    case FState::MacCompressed: return cAmber;
    case FState::Damaged:
    case FState::DelOverwritten: return cRed;
    default: return cMuted;
    }
}

// ------------------------------------------------------------------ Zeichnen

void Fill(HDC dc, RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

void Box(HDC dc, RECT r, int rad, COLORREF fill, COLORREF border) {
    HBRUSH b = CreateSolidBrush(fill);
    HPEN p = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(b);
    DeleteObject(p);
}

void Txt(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT fmt = DT_LEFT | DT_TOP | DT_SINGLELINE) {
    SelectObject(dc, f);
    SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s.c_str(), -1, &r, fmt | DT_NOPREFIX);
}

// Layout in Pixeln (abhängig von der Fenstergröße)
struct Layout {
    RECT header, toolbar, crumb, tree, list, preview, bottom;
};

Layout Compute(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    Layout l;
    int w = rc.right, h = rc.bottom;
    l.header = {0, 0, w, S(56)};
    l.toolbar = {S(16), S(66), w - S(16), S(98)};
    int top = S(132), bottom = h - S(60);
    int treeW = S(250), prevW = S(300);
    l.tree = {S(16), S(142), S(16) + treeW, bottom};
    l.crumb = {l.tree.right + S(10), S(108), w - S(16) - prevW - S(10), S(128)};
    l.list = {l.tree.right + S(10), top, w - S(16) - prevW - S(10), bottom};
    l.preview = {w - S(16) - prevW, S(108), w - S(16), bottom};
    l.bottom = {0, h - S(52), w, h};
    return l;
}

// ------------------------------------------------------------------ Knöpfe

enum class BKind { Chip, Toggle, Primary, Secondary, Accent, Danger };
std::map<HWND, BKind> g_kind;
std::map<HWND, bool> g_on;  // Chip/Toggle aktiv

LRESULT CALLBACK BtnSub(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (m == WM_MOUSEMOVE && !GetPropW(h, L"hv")) {
        SetPropW(h, L"hv", reinterpret_cast<HANDLE>(1));
        TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_MOUSELEAVE) {
        RemovePropW(h, L"hv");
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_NCDESTROY) {
        RemovePropW(h, L"hv");
        RemoveWindowSubclass(h, BtnSub, 7);
        g_kind.erase(h);
        g_on.erase(h);
    }
    return DefSubclassProc(h, m, wp, lp);
}

HWND MakeBtn(HWND parent, const std::wstring& text, int id, BKind k) {
    HWND b = CreateWindowExW(0, L"BUTTON", text.c_str(), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, parent,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    g_kind[b] = k;
    SetWindowSubclass(b, BtnSub, 7, 0);
    return b;
}

COLORREF Darken(COLORREF c, int pct) {
    return RGB(GetRValue(c) * (100 - pct) / 100, GetGValue(c) * (100 - pct) / 100, GetBValue(c) * (100 - pct) / 100);
}

int TextWidth(HFONT f, const std::wstring& s) {
    HDC dc = GetDC(nullptr);
    HGDIOBJ o = SelectObject(dc, f);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), static_cast<int>(s.size()), &sz);
    SelectObject(dc, o);
    ReleaseDC(nullptr, dc);
    return sz.cx;
}

void DrawBtn(const DRAWITEMSTRUCT* di) {
    HWND h = di->hwndItem;
    BKind k = g_kind.count(h) ? g_kind[h] : BKind::Secondary;
    bool on = g_on.count(h) && g_on[h];
    bool dis = (di->itemState & ODS_DISABLED) != 0, pressed = (di->itemState & ODS_SELECTED) != 0;
    bool hover = GetPropW(h, L"hv") != nullptr;
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    Fill(dc, r, cBg);
    COLORREF fill = cCard, border = cBorder, text = cText;
    switch (k) {
    case BKind::Chip:
    case BKind::Toggle:
        if (on) {
            fill = cChipSel;
            border = cBlue;
            text = Hex(0x1F5FB8);
        }
        break;
    case BKind::Primary: fill = border = cGreen; text = RGB(255, 255, 255); break;
    case BKind::Accent: fill = border = cBlue; text = RGB(255, 255, 255); break;
    case BKind::Danger: fill = border = cRed; text = RGB(255, 255, 255); break;
    default: break;
    }
    if (dis) {
        fill = (k == BKind::Secondary || k == BKind::Chip || k == BKind::Toggle) ? cCard : Hex(0xE6EAEF);
        border = Hex(0xE0E5EB);
        text = Hex(0xA7B1BC);
    } else if (pressed || hover) {
        bool light = (k == BKind::Secondary || ((k == BKind::Chip || k == BKind::Toggle) && !on));
        fill = light ? Hex(0xEEF3F8) : Darken(fill, pressed ? 16 : 8);
        if (light) border = Hex(0xB9C4D0);
    }
    RECT b = r;
    InflateRect(&b, -1, -1);
    Box(dc, b, S(k == BKind::Chip || k == BKind::Toggle ? 16 : 8), fill, border);
    wchar_t label[160] = {};
    GetWindowTextW(h, label, 160);
    std::wstring t = label;
    HFONT f = (k == BKind::Primary || k == BKind::Accent || k == BKind::Danger || on) ? g->fBold : g->fNormal;
    if (k == BKind::Toggle) {
        // Kästchen mit Häkchen links vom Text
        int tw = TextWidth(f, t), box = S(12);
        int x0 = (r.left + r.right - tw - box - S(6)) / 2, y0 = (r.top + r.bottom - box) / 2;
        RECT bx{x0, y0, x0 + box, y0 + box};
        Box(dc, bx, S(4), on ? cBlue : cCard, on ? cBlue : Hex(0x9AA7B4));
        if (on) {
            HPEN pen = CreatePen(PS_SOLID, std::max(2, S(2)), RGB(255, 255, 255));
            HGDIOBJ op = SelectObject(dc, pen);
            POINT pts[3] = {{x0 + S(3), y0 + S(6)}, {x0 + S(5), y0 + S(9)}, {x0 + S(9), y0 + S(3)}};
            Polyline(dc, pts, 3);
            SelectObject(dc, op);
            DeleteObject(pen);
        }
        RECT tr{bx.right + S(6), r.top, r.right, r.bottom};
        Txt(dc, t, tr, f, text, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    Txt(dc, t, r, f, text, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}


// ------------------------------------------------------------------ Daten laden / aktualisieren

void ComputeCounts() {
    Session& s = g->s;
    const auto& nodes = s.cat->nodes;
    s.subtree.assign(nodes.size(), 0);
    std::fill(std::begin(s.catCount), std::end(s.catCount), 0);
    s.totalFiles = 0;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const Node& n = nodes[i];
        if (n.isDir() || (n.flags & fsr::NodeDetached)) continue;
        ++s.totalFiles;
        ++s.catCount[n.category];
        for (std::int32_t p = n.parent, guard = 0; p >= 0 && guard < 4096; p = nodes[static_cast<std::size_t>(p)].parent, ++guard)
            ++s.subtree[static_cast<std::size_t>(p)];
    }
}

void UpdateChipTexts();
void Relayout();
void RebuildView();
void FillTreeRoots();

bool PullLive() {
    Session& s = g->s;
    if (!s.live) return false;
    std::shared_ptr<const fsr::Catalog> cat;
    {
        std::lock_guard<std::mutex> lock(s.live->mu);
        if (s.live->version == s.version) return false;
        s.version = s.live->version;
        s.missing = s.live->missing;
        s.bad = s.live->bad;
        s.finished = s.live->finished;
        s.complete = s.live->complete;
        s.image = s.live->imagePath;
        s.diskSize = s.live->diskSize;
        s.explore = s.live->exploreOnly;
        s.prioDoneSeq = s.live->prioDoneSeq;
        cat = s.live->catalog;
    }
    if (cat && cat != s.cat) {
        s.cat = cat;
        s.sel.assign(cat->nodes.size(), 0);
        s.hdr.assign(cat->nodes.size(), 99);
        s.src.reset(new fsr::FileSource());
        if (!s.src->open(s.image)) s.src.reset();
        if (s.src) {
            s.src->setMissing(&s.missing);
            if (s.diskSize > 0) s.src->setSize(s.diskSize);
        }
        ComputeCounts();
        UpdateChipTexts();
        Relayout();
        FillTreeRoots();
        return true;
    }
    // Dateiköpfe gelöschter Dateien neu prüfen, wenn neue Bereiche gesichert wurden
    if (s.cat)
        for (std::size_t i = 0; i < s.hdr.size(); ++i)
            if (s.hdr[i] == -2 || s.hdr[i] == 0) s.hdr[i] = 99;
    return true;
}

// ------------------------------------------------------------------ Baum

void InsertTreeChildren(HTREEITEM parentItem, std::int32_t node) {
    Session& s = g->s;
    for (std::int32_t c : N(node).children) {
        const Node& n = N(c);
        if (!n.isDir() || (n.flags & fsr::NodeDetached)) continue;
        if ((n.flags & fsr::NodeDeleted) && !g->showDeleted) continue;
        bool hasSub = false;
        for (std::int32_t cc : n.children)
            if (N(cc).isDir()) {
                hasSub = true;
                break;
            }
        std::wstring text = W(n.name);
        if (n.flags & fsr::NodeDeleted) text += L"  (gelöscht)";
        text += L"  " + FmtNum(static_cast<std::size_t>(s.subtree[static_cast<std::size_t>(c)]));
        TVINSERTSTRUCTW ins{};
        ins.hParent = parentItem;
        ins.hInsertAfter = TVI_LAST;
        ins.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_CHILDREN | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
        ins.item.pszText = &text[0];
        ins.item.lParam = c;
        ins.item.cChildren = hasSub ? 1 : 0;
        ins.item.iImage = ins.item.iSelectedImage = g->folderIcon;
        HTREEITEM it = reinterpret_cast<HTREEITEM>(SendMessageW(g->tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins)));
        g->treeItems[c] = it;
    }
    g->treeFilled[static_cast<std::size_t>(node)] = 1;
}

void FillTreeRoots() {
    TreeView_DeleteAllItems(g->tree);
    g->treeItems.clear();
    g->treeFilled.assign(g->s.cat->nodes.size(), 0);
    HTREEITEM first = nullptr;
    for (std::int32_t r : g->s.cat->roots) {
        std::wstring text = W(N(r).name) + L"  " + FmtNum(static_cast<std::size_t>(g->s.subtree[static_cast<std::size_t>(r)]));
        TVINSERTSTRUCTW ins{};
        ins.hParent = TVI_ROOT;
        ins.hInsertAfter = TVI_LAST;
        ins.item.mask = TVIF_TEXT | TVIF_PARAM | TVIF_CHILDREN | TVIF_IMAGE | TVIF_SELECTEDIMAGE;
        ins.item.pszText = &text[0];
        ins.item.lParam = r;
        ins.item.cChildren = 1;
        ins.item.iImage = ins.item.iSelectedImage = g->driveIcon;
        HTREEITEM it = reinterpret_cast<HTREEITEM>(SendMessageW(g->tree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins)));
        g->treeItems[r] = it;
        if (!first) first = it;
    }
    if (first) {
        TreeView_Expand(g->tree, first, TVE_EXPAND);
        TreeView_SelectItem(g->tree, first);
    }
    if (g->s.cat->roots.empty()) {
        g->scope = -1;
        RebuildView();
    }
}

void SelectNodeInTree(std::int32_t node) {
    std::vector<std::int32_t> chain;
    for (std::int32_t p = node; p >= 0; p = N(p).parent) chain.push_back(p);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        auto ti = g->treeItems.find(*it);
        if (ti == g->treeItems.end()) return;
        if (*it != node) TreeView_Expand(g->tree, ti->second, TVE_EXPAND);
        else TreeView_SelectItem(g->tree, ti->second);
    }
}

// ------------------------------------------------------------------ Liste

int IconFor(const Node& n) {
    if (n.isDir()) return g->folderIcon;
    std::wstring name = W(n.name);
    size_t dot = name.find_last_of(L'.');
    std::wstring ext = dot == std::wstring::npos ? L"" : name.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
    auto it = g->iconCache.find(ext);
    if (it != g->iconCache.end()) return it->second;
    SHFILEINFOW fi{};
    SHGetFileInfoW((L"x" + ext).c_str(), FILE_ATTRIBUTE_NORMAL, &fi, sizeof fi,
                   SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    g->iconCache[ext] = fi.iIcon;
    return fi.iIcon;
}

bool Matches(std::int32_t i, bool flat) {
    const Node& n = N(i);
    if (n.flags & fsr::NodeDetached) return false;
    if ((n.flags & fsr::NodeDeleted) && !g->showDeleted) return false;
    if (n.isDir()) return !flat;
    if (!(n.flags & fsr::NodeDeleted) && !g->showExisting && !UnderDeleted(n.parent)) return false;
    if (g->category >= 0 && n.category != g->category) return false;
    if (!g->searchText.empty()) {
        std::wstring name = W(n.name);
        std::transform(name.begin(), name.end(), name.begin(), ::towlower);
        if (name.find(g->searchText) == std::wstring::npos) return false;
    }
    if (g->onlyIntact) {
        FState st = StateOf(i);
        if (st != FState::Intact && st != FState::DelGood && st != FState::Available) return false;
    }
    return true;
}

void SortView() {
    auto& v = g->view;
    int col = g->sortCol;
    bool asc = g->sortAsc;
    std::vector<int> stateKey;
    if (col == 1) {
        stateKey.resize(g->s.cat->nodes.size());
        for (std::int32_t i : v) stateKey[static_cast<std::size_t>(i)] = static_cast<int>(StateOf(i));
    }
    std::vector<std::wstring> names;
    if (col == 0 || col >= 5) {
        names.resize(g->s.cat->nodes.size());
        for (std::int32_t i : v) names[static_cast<std::size_t>(i)] = W(N(i).name);
    }
    std::stable_sort(v.begin(), v.end(), [&](std::int32_t a, std::int32_t b) {
        const Node& x = N(a);
        const Node& y = N(b);
        if (x.isDir() != y.isDir()) return x.isDir();
        int c = 0;
        switch (col) {
        case 1: c = stateKey[static_cast<std::size_t>(a)] - stateKey[static_cast<std::size_t>(b)]; break;
        case 2: c = x.size < y.size ? -1 : (x.size > y.size ? 1 : 0); break;
        case 3: c = x.modified < y.modified ? -1 : (x.modified > y.modified ? 1 : 0); break;
        case 4: c = static_cast<int>(x.category) - static_cast<int>(y.category); break;
        default:
            c = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                                names[static_cast<std::size_t>(a)].c_str(), -1, names[static_cast<std::size_t>(b)].c_str(), -1,
                                nullptr, nullptr, 0) - 2;
        }
        return asc ? c < 0 : c > 0;
    });
}

void RebuildView() {
    g->view.clear();
    if (g->s.cat && g->scope >= 0) {
        bool flat = g->category >= 0 || !g->searchText.empty() || g->onlyIntact;
        if (!flat) {
            for (std::int32_t c : N(g->scope).children)
                if (Matches(c, false)) g->view.push_back(c);
        } else {
            std::vector<std::int32_t> stack{g->scope};
            while (!stack.empty()) {
                std::int32_t d = stack.back();
                stack.pop_back();
                for (std::int32_t c : N(d).children) {
                    const Node& n = N(c);
                    if (n.isDir()) {
                        if (!(n.flags & fsr::NodeDeleted) || g->showDeleted) stack.push_back(c);
                    } else if (Matches(c, true)) {
                        g->view.push_back(c);
                    }
                }
            }
        }
        SortView();
    }
    bool flatView = g->category >= 0 || !g->searchText.empty() || g->onlyIntact;
    ListView_SetColumnWidth(g->list, 5, flatView ? S(240) : 0);  // Ordner-Spalte nur bei Suche/Filter
    ListView_SetItemCountEx(g->list, static_cast<int>(g->view.size()), LVSICF_NOSCROLL);
    InvalidateRect(g->list, nullptr, FALSE);
    Layout l = Compute(g->hwnd);
    InvalidateRect(g->hwnd, &l.crumb, FALSE);
}

void UpdateSelectionUi();

void SetSel(std::int32_t i, bool on) {
    std::vector<std::int32_t> stack{i};
    while (!stack.empty()) {
        std::int32_t c = stack.back();
        stack.pop_back();
        g->s.sel[static_cast<std::size_t>(c)] = on ? 1 : 0;
        for (std::int32_t k : N(c).children)
            if (g->showDeleted || !(N(k).flags & fsr::NodeDeleted)) stack.push_back(k);
    }
    // Eltern: angehakt, wenn alle Kinder angehakt sind
    for (std::int32_t p = N(i).parent; p >= 0; p = N(p).parent) {
        bool all = true;
        for (std::int32_t k : N(p).children)
            if (!g->s.sel[static_cast<std::size_t>(k)] && !(N(k).flags & fsr::NodeDetached)) {
                all = false;
                break;
            }
        g->s.sel[static_cast<std::size_t>(p)] = all ? 1 : 0;
    }
}

void ToggleRows(const std::vector<int>& rows, bool on) {
    for (int r : rows)
        if (r >= 0 && r < static_cast<int>(g->view.size())) SetSel(g->view[static_cast<std::size_t>(r)], on);
    InvalidateRect(g->list, nullptr, FALSE);
    UpdateSelectionUi();
}

// ------------------------------------------------------------------ Auswahl / unten

struct SelInfo {
    std::size_t files = 0, pending = 0;
    i64 bytes = 0;
};

SelInfo Selection() {
    SelInfo si;
    if (!g->s.cat) return si;
    const auto& nodes = g->s.cat->nodes;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!g->s.sel[i] || nodes[i].isDir() || (nodes[i].flags & fsr::NodeDetached)) continue;
        ++si.files;
        si.bytes += nodes[i].size;
        if (!g->s.finished && fsr::BytesInRanges(nodes[i], g->s.missing) > 0) ++si.pending;
    }
    return si;
}

void UpdateSelectionUi() {
    SelInfo si = Selection();
    EnableWindow(g->restore, si.files > 0 && !g->restoring);
    EnableWindow(g->priority, si.pending > 0 && !g->s.finished && !g->restoring);
    ShowWindow(g->priority, g->s.live && !g->s.finished && !g->s.explore ? SW_SHOW : SW_HIDE);
    Layout l = Compute(g->hwnd);
    InvalidateRect(g->hwnd, &l.bottom, FALSE);
}

// ------------------------------------------------------------------ Vorschau

void ClearThumb() {
    if (g->thumb) DeleteObject(g->thumb);
    g->thumb = nullptr;
}

bool ReadNodeToMemory(std::int32_t i, std::vector<std::uint8_t>& out, std::size_t limit) {
    const Node& n = N(i);
    if (n.size <= 0 || static_cast<std::size_t>(n.size) > limit || !g->s.src) return false;
    out.assign(static_cast<std::size_t>(n.size), 0);
    i64 r = fsr::ExtractNode(*g->s.src, n, [&](i64 off, const void* d, std::size_t len) {
        if (off + static_cast<i64>(len) <= static_cast<i64>(out.size())) std::memcpy(out.data() + off, d, len);
        return true;
    });
    return r >= 0;
}

HBITMAP DecodeImage(const std::vector<std::uint8_t>& data, int maxW, int maxH, int& outW, int& outH) {
    IWICImagingFactory* f = nullptr;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return nullptr;
    HBITMAP bmp = nullptr;
    IWICStream* st = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapSource* srcImg = nullptr;
    if (SUCCEEDED(f->CreateStream(&st)) &&
        SUCCEEDED(st->InitializeFromMemory(const_cast<BYTE*>(data.data()), static_cast<DWORD>(data.size()))) &&
        SUCCEEDED(f->CreateDecoderFromStream(st, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr))) {
        srcImg = fr;
        srcImg->AddRef();
        // Ausrichtung laut EXIF (Handyfotos)
        IWICMetadataQueryReader* q = nullptr;
        if (SUCCEEDED(fr->GetMetadataQueryReader(&q))) {
            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (SUCCEEDED(q->GetMetadataByName(L"/app1/ifd/{ushort=274}", &pv)) && pv.vt == VT_UI2) {
                WICBitmapTransformOptions opt = WICBitmapTransformRotate0;
                if (pv.uiVal == 3) opt = WICBitmapTransformRotate180;
                else if (pv.uiVal == 6) opt = WICBitmapTransformRotate90;
                else if (pv.uiVal == 8) opt = WICBitmapTransformRotate270;
                IWICBitmapFlipRotator* rot = nullptr;
                if (opt != WICBitmapTransformRotate0 && SUCCEEDED(f->CreateBitmapFlipRotator(&rot)) &&
                    SUCCEEDED(rot->Initialize(srcImg, opt))) {
                    srcImg->Release();
                    srcImg = rot;
                } else if (rot) {
                    rot->Release();
                }
            }
            PropVariantClear(&pv);
            q->Release();
        }
        UINT w = 0, h = 0;
        srcImg->GetSize(&w, &h);
        if (w > 0 && h > 0) {
            double sc = std::min(1.0, std::min(static_cast<double>(maxW) / w, static_cast<double>(maxH) / h));
            UINT tw = std::max(1u, static_cast<UINT>(w * sc)), th = std::max(1u, static_cast<UINT>(h * sc));
            IWICBitmapScaler* scl = nullptr;
            IWICFormatConverter* conv = nullptr;
            if (SUCCEEDED(f->CreateBitmapScaler(&scl)) && SUCCEEDED(scl->Initialize(srcImg, tw, th, WICBitmapInterpolationModeFant)) &&
                SUCCEEDED(f->CreateFormatConverter(&conv)) &&
                SUCCEEDED(conv->Initialize(scl, GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                                           WICBitmapPaletteTypeCustom))) {
                BITMAPINFO bi{};
                bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bi.bmiHeader.biWidth = static_cast<LONG>(tw);
                bi.bmiHeader.biHeight = -static_cast<LONG>(th);
                bi.bmiHeader.biPlanes = 1;
                bi.bmiHeader.biBitCount = 32;
                void* bits = nullptr;
                HDC dc = GetDC(nullptr);
                bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
                ReleaseDC(nullptr, dc);
                if (bmp && FAILED(conv->CopyPixels(nullptr, tw * 4, tw * th * 4, static_cast<BYTE*>(bits)))) {
                    DeleteObject(bmp);
                    bmp = nullptr;
                }
                outW = static_cast<int>(tw);
                outH = static_cast<int>(th);
            }
            if (conv) conv->Release();
            if (scl) scl->Release();
        }
    }
    if (srcImg) srcImg->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (st) st->Release();
    f->Release();
    return bmp;
}

std::wstring DecodeText(const std::vector<std::uint8_t>& d) {
    std::size_t n = std::min<std::size_t>(d.size(), 16384);
    std::size_t start = (n >= 3 && d[0] == 0xEF && d[1] == 0xBB && d[2] == 0xBF) ? 3 : 0;
    int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, reinterpret_cast<const char*>(d.data() + start),
                                  static_cast<int>(n - start), nullptr, 0);
    UINT cp = len > 0 ? CP_UTF8 : 1252;
    DWORD flags = len > 0 ? MB_ERR_INVALID_CHARS : 0;
    len = MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(d.data() + start), static_cast<int>(n - start), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(std::max(0, len)), L'\0');
    if (len > 0) MultiByteToWideChar(cp, flags, reinterpret_cast<const char*>(d.data() + start), static_cast<int>(n - start), &w[0], len);
    std::wstring out;
    for (wchar_t c : w) {
        if (c == L'\n' && (out.empty() || out.back() != L'\r')) out += L'\r';
        out += (c == 0 ? L' ' : c);
    }
    return out;
}

std::uint64_t RequestPriority(const std::vector<std::int32_t>& files);

void LoadPreview() {
    ClearThumb();
    ShowWindow(g->previewText, SW_HIDE);
    g->previewInfo.clear();
    g->previewNote.clear();
    int row = ListView_GetNextItem(g->list, -1, LVNI_FOCUSED);
    g->previewNode = (row >= 0 && row < static_cast<int>(g->view.size())) ? g->view[static_cast<std::size_t>(row)] : -1;
    if (g->previewNode < 0) {
        InvalidateRect(g->preview, nullptr, FALSE);
        return;
    }
    std::int32_t i = g->previewNode;
    const Node& n = N(i);
    i64 miss = 0;
    FState st = StateOf(i, &miss);
    std::wstring info;
    if (!n.isDir()) {
        info += L"Größe:  " + FormatBytes(n.size) + L"\r\n";
        info += L"Typ:  " + W(fsr::CategoryName(n.category)) + L"\r\n";
    } else {
        info += L"Ordner mit " + FmtNum(static_cast<std::size_t>(g->s.subtree[static_cast<std::size_t>(i)])) + L" Dateien\r\n";
    }
    if (n.modified) info += L"Geändert:  " + FmtTime(n.modified) + L"\r\n";
    if (n.created) info += L"Erstellt:  " + FmtTime(n.created) + L"\r\n";
    std::string p = g->s.cat->path(n.parent);
    info += L"Ordner:  " + W(p) + L"\r\n";
    if (n.flags & fsr::NodeLocked)
        for (const auto& lv : g->s.cat->locked)
            if (lv.root == i) {
                info += L"\r\nBitLocker – gesperrt (" + W(lv.method) + L")\r\n";
                for (const auto& id : lv.recoveryKeyIds) info += L"Wiederherstellungsschlüssel-ID:\r\n" + W(id) + L"\r\n";
                if (!lv.description.empty()) info += L"Beschreibung:  " + W(lv.description) + L"\r\n";
                info += L"Laufwerkskennung:  " + W(lv.guid) + L"\r\n";
            }
    g->previewInfo = info;

    if (!n.isDir()) {
        g->previewNoteColor = StateColor(st);
        switch (st) {
        case FState::Intact: g->previewNote = L"Intakt – alle Daten wurden gelesen."; break;
        case FState::Available: g->previewNote = L"Vorhandene Datei – wird beim Ansehen oder Kopieren direkt vom Datenträger gelesen."; break;
        case FState::NotRead: g->previewNote = L"Nicht gelesen – der Explorer wurde beendet, bevor diese Datei angefordert wurde."; break;
        case FState::Pending:
            g->previewNote = L"Noch nicht gesichert. Die Vorschau erscheint, sobald dieser Bereich kopiert ist "
                             L"(„Zuerst sichern“ zieht die Datei vor).";
            break;
        case FState::Damaged:
            g->previewNote = L"Beschädigt: " + FormatBytes(miss) + L" waren unlesbar und sind mit Nullen gefüllt. Die Datei "
                             L"lässt sich oft trotzdem öffnen.";
            break;
        case FState::DelGood: g->previewNote = L"Gelöscht, aber vollständig erhalten – kann wiederhergestellt werden."; break;
        case FState::DelPartial: g->previewNote = L"Gelöscht – Teile sind unlesbar."; break;
        case FState::DelOverwritten:
            g->previewNote = L"Gelöscht und (teilweise) von anderen Dateien überschrieben – Inhalt vermutlich unbrauchbar.";
            break;
        case FState::Unreadable: g->previewNote = L"Mit Windows-EFS verschlüsselt – ohne den Schlüssel nicht lesbar."; break;
        case FState::MacCompressed:
            g->previewNote = L"Von macOS komprimiert gespeichert (meist Programm- und Systemdateien). Diese Kompression "
                             L"wird noch nicht unterstützt; die Datei wird beim Wiederherstellen übersprungen.";
            break;
        default: break;
        }
        if (n.flags & fsr::NodeGuessed) g->previewNote += L" (Lage der Daten nur geschätzt.)";
    }

    i64 missNow = n.isDir() ? 0 : fsr::BytesInRanges(n, g->s.missing);
    bool loaded = missNow == 0 || missNow == fsr::BytesInRanges(n, g->s.bad);  // Rest ist nachweislich unlesbar
    bool readable = !n.isDir() && st != FState::Unreadable && st != FState::MacCompressed && g->s.src && (g->s.explore ? loaded : st != FState::Pending);
    g->previewWaitSeq = 0;
    if (g->s.explore && !loaded && !g->s.finished && !n.isDir() && st != FState::Unreadable &&
        st != FState::MacCompressed && st != FState::DelOverwritten) {
        // Explorer: Datei für die Vorschau gezielt vom Datenträger holen
        std::string nm = n.name;
        for (auto& c : nm) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool textLike = false;
        for (const char* e : {".txt", ".csv", ".md", ".xml", ".json", ".html", ".htm", ".log", ".ini", ".vcf", ".ics", ".eml"})
            if (nm.size() >= std::strlen(e) && nm.compare(nm.size() - std::strlen(e), std::strlen(e), e) == 0) textLike = true;
        if ((n.category == fsr::CatImage && n.size < (i64(60) << 20)) || (textLike && n.size < (i64(16) << 20))) {
            g->previewWaitSeq = RequestPriority({i});
            g->previewNote += L" Wird für die Vorschau vom Datenträger gelesen …";
        }
    }
    if (readable && n.category == fsr::CatImage && n.size < (i64(60) << 20)) {
        std::vector<std::uint8_t> data;
        if (ReadNodeToMemory(i, data, 60u << 20)) {
            RECT rc;
            GetClientRect(g->preview, &rc);
            g->thumb = DecodeImage(data, rc.right - S(32), S(220), g->thumbW, g->thumbH);
            if (!g->thumb) {
                int h = fsr::CheckHeader(n.name, data.data(), data.size());
                if (h == 0 || h == -2) g->previewNote += L" Der Bildinhalt ist nicht lesbar (Dateikopf fehlt).";
                else g->previewNote += L" (Für dieses Format gibt es keine Vorschau.)";
            }
        }
    } else if (readable && (n.category == fsr::CatDocument || n.category == fsr::CatOther) && n.size > 0) {
        std::string nm = n.name;
        for (auto& c : nm) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool isText = false;
        for (const char* e : {".txt", ".csv", ".md", ".xml", ".json", ".html", ".htm", ".log", ".ini", ".vcf", ".ics", ".eml"})
            if (nm.size() >= std::strlen(e) && nm.compare(nm.size() - std::strlen(e), std::strlen(e), e) == 0) isText = true;
        std::vector<std::uint8_t> data;
        if (isText && ReadNodeToMemory(i, data, 16u << 20)) {
            SetWindowTextW(g->previewText, DecodeText(data).c_str());
            ShowWindow(g->previewText, SW_SHOW);
        }
    }
    if (readable && n.size > 0 && !g->thumb) {
        int h = HeaderOf(i);
        if (h == 1) g->previewNote += L" Dateikopf passt zum Dateityp.";
        else if (h == 0) g->previewNote += L" Achtung: Dateikopf passt nicht zum Dateityp.";
        else if (h == -2) g->previewNote += L" Achtung: Dateianfang enthält nur Nullen.";
    }
    InvalidateRect(g->preview, nullptr, FALSE);
}

void PaintPreview(HWND h) {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bb = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
    HGDIOBJ ob = SelectObject(dc, bb);
    Fill(dc, rc, cBg);
    RECT card = rc;
    card.right -= 1;
    card.bottom -= 1;
    Box(dc, card, S(12), cCard, cBorder);
    int x = S(16), w = rc.right - S(32);
    Txt(dc, L"VORSCHAU", RECT{x, S(12), x + w, S(28)}, g->fCaption, cCaption);
    if (g->s.cat && g->s.totalFiles == 0 && !g->s.cat->notes.empty() && g->previewNode < 0) {
        std::wstring t = L"Keine Dateien gefunden. Diagnose:\r\n\r\n";
        for (const auto& n : g->s.cat->notes) t += L"• " + W(n) + L"\r\n";
        t += L"\r\nTipp: „Tiefensuche …“ (unten) sucht Fotos, Videos und Dokumente anhand ihres Inhalts.";
        Txt(dc, t, RECT{x, S(40), x + w, rc.bottom - S(10)}, g->fSmall, cText, DT_LEFT | DT_TOP | DT_WORDBREAK);
    } else if (g->previewNode < 0 && g->s.cat && g->scope >= 0 && (N(g->scope).flags & fsr::NodeLocked)) {
        // gesperrtes BitLocker-Laufwerk im Baum gewählt: Kennungen zeigen
        std::wstring t = L"BitLocker – gesperrt\r\n\r\n";
        for (const auto& lv : g->s.cat->locked) {
            if (lv.root != g->scope) continue;
            t += L"Verschlüsselung:  " + W(lv.method) + L"\r\n";
            if (!lv.description.empty()) t += L"Beschreibung:  " + W(lv.description) + L"\r\n";
            for (const auto& id : lv.recoveryKeyIds) t += L"\r\nWiederherstellungsschlüssel-ID:\r\n" + W(id) + L"\r\n";
            t += L"\r\nLaufwerkskennung:\r\n" + W(lv.guid) + L"\r\n";
        }
        t += L"\r\nIm Microsoft-Konto (aka.ms/myrecoverykey) den Schlüssel mit derselben ID suchen und über "
             L"„BitLocker entsperren …“ eingeben.";
        Txt(dc, t, RECT{x, S(40), x + w, rc.bottom - S(10)}, g->fSmall, cText, DT_LEFT | DT_TOP | DT_WORDBREAK);
    } else if (g->previewNode < 0 || !g->s.cat) {
        Txt(dc, L"Eine Datei anklicken, um sie hier zu sehen.", RECT{x, S(40), x + w, S(120)}, g->fSmall, cMuted,
            DT_LEFT | DT_TOP | DT_WORDBREAK);
    } else {
        const Node& n = N(g->previewNode);
        int y = S(36);
        RECT imgBox{x, y, x + w, y + S(220)};
        if (g->thumb) {
            Box(dc, imgBox, S(8), Hex(0xF4F6F8), Hex(0xE6EBF0));
            HDC mdc = CreateCompatibleDC(dc);
            HGDIOBJ o = SelectObject(mdc, g->thumb);
            int ix = imgBox.left + (w - g->thumbW) / 2, iy = imgBox.top + (S(220) - g->thumbH) / 2;
            BitBlt(dc, ix, iy, g->thumbW, g->thumbH, mdc, 0, 0, SRCCOPY);
            SelectObject(mdc, o);
            DeleteDC(mdc);
            y = imgBox.bottom + S(10);
        } else if (IsWindowVisible(g->previewText)) {
            y = imgBox.bottom + S(10);
        } else {
            // großes Symbol mit Dateityp
            Box(dc, RECT{x, y, x + w, y + S(90)}, S(8), Hex(0xF4F6F8), Hex(0xE6EBF0));
            std::wstring t = n.isDir() ? L"Ordner" : W(fsr::CategoryName(n.category));
            Txt(dc, t, RECT{x, y, x + w, y + S(90)}, g->fTitle, cCaption, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            y += S(100);
        }
        Txt(dc, W(n.name), RECT{x, y, x + w, y + S(40)}, g->fBold, cText, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_END_ELLIPSIS);
        y += S(40);
        if (!g->previewNote.empty()) {
            RECT nr{x, y, x + w, y + S(80)};
            Txt(dc, g->previewNote, nr, g->fSmall, g->previewNoteColor, DT_LEFT | DT_TOP | DT_WORDBREAK);
            RECT calc = nr;
            SelectObject(dc, g->fSmall);
            DrawTextW(dc, g->previewNote.c_str(), -1, &calc, DT_LEFT | DT_TOP | DT_WORDBREAK | DT_CALCRECT);
            y = calc.bottom + S(8);
        }
        Txt(dc, g->previewInfo, RECT{x, y, x + w, rc.bottom - S(10)}, g->fSmall, cMuted, DT_LEFT | DT_TOP | DT_WORDBREAK);
    }
    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ob);
    DeleteObject(bb);
    DeleteDC(dc);
    EndPaint(h, &ps);
}

LRESULT CALLBACK PreviewProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_PAINT: PaintPreview(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE:
        if (g && g->previewText) MoveWindow(g->previewText, S(16), S(36), LOWORD(lp) - S(32), S(220), TRUE);
        return 0;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT:
        SetBkColor(reinterpret_cast<HDC>(wp), Hex(0xF7F9FB));
        SetTextColor(reinterpret_cast<HDC>(wp), cText);
        {
            static HBRUSH b = CreateSolidBrush(Hex(0xF7F9FB));
            return reinterpret_cast<LRESULT>(b);
        }
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ------------------------------------------------------------------ Wiederherstellen

struct RestoreJob {
    std::shared_ptr<const fsr::Catalog> cat;
    std::shared_ptr<job::LiveState> live;
    std::vector<std::int32_t> nodes;
    std::wstring target, image;
    i64 diskSize = 0;
    rescue::RangeMap missing, bad;
    bool waitForPending = false;
    std::uint64_t waitSeq = 0;  // Leseanforderung, auf die gewartet wird
};

struct RestoreResult {
    int ok = 0, damaged = 0, failed = 0, skipped = 0;
    std::wstring target, error;
};

std::wstring UniquePath(const std::wstring& p) {
    if (GetFileAttributesW(ToLongPath(p).c_str()) == INVALID_FILE_ATTRIBUTES) return p;
    size_t slash = p.find_last_of(L'\\');
    size_t dot = p.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) dot = p.size();
    for (int k = 2; k < 10000; ++k) {
        std::wstring q = p.substr(0, dot) + L" (" + std::to_wstring(k) + L")" + p.substr(dot);
        if (GetFileAttributesW(ToLongPath(q).c_str()) == INVALID_FILE_ATTRIBUTES) return q;
    }
    return p;
}

void EnsureDirs(const std::wstring& dir) {
    std::wstring p = ToLongPath(dir);
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    std::wstring parent = ParentPath(dir);
    if (!parent.empty() && parent != dir) EnsureDirs(parent);
    CreateDirectoryW(p.c_str(), nullptr);
}

// Stellt die Dateien wieder her. progress(nr, text) meldet den Fortschritt.
void DoRestore(RestoreJob& job, std::atomic<bool>& cancel, const std::function<void(int, const std::wstring&)>& progress,
               RestoreResult& res) {
    res.target = job.target;
    fsr::FileSource src;
    if (!src.open(job.image)) {
        res.error = L"Abbild kann nicht geöffnet werden: " + job.image;
        return;
    }
    src.setMissing(&job.missing);
    if (job.diskSize > 0) src.setSize(job.diskSize);
    std::wstring report;
    const auto& cat = *job.cat;
    int idx = 0;
    for (std::int32_t ni : job.nodes) {
        if (cancel) break;
        ++idx;
        const Node& n = cat.nodes[static_cast<std::size_t>(ni)];
        // ggf. warten, bis die Datei gesichert ist (Vorrang wurde angefordert)
        if (job.waitForPending && job.live) {
            while (!cancel) {
                bool done;
                {
                    std::lock_guard<std::mutex> lock(job.live->mu);
                    job.missing = job.live->missing;
                    job.bad = job.live->bad;
                    done = job.live->finished || job.live->prioDoneSeq >= job.waitSeq;
                }
                if (done || fsr::BytesInRanges(n, job.missing) == 0) break;
                progress(idx - 1, L"Lese vom Datenträger: " + W(n.name));
                Sleep(200);
            }
        }
        progress(idx, W(n.name));

        // Zielpfad: Ordnerstruktur und Namen wie auf dem Datenträger
        bool deleted = false;
        std::vector<std::string> parts;
        for (std::int32_t p = ni; p >= 0; p = cat.nodes[static_cast<std::size_t>(p)].parent) {
            const Node& pn = cat.nodes[static_cast<std::size_t>(p)];
            if (pn.flags & fsr::NodeDeleted) deleted = true;
            std::string nm = pn.name;
            if (pn.flags & fsr::NodeVolume) {
                // Partition: kurzer Ordnername – Datenträgername, sonst "Partition N"
                std::size_t a = nm.find("\xE2\x80\x9E"), b = nm.find("\xE2\x80\x9C");
                if (a != std::string::npos && b != std::string::npos && b > a + 3) nm = nm.substr(a + 3, b - a - 3);
                else nm = nm.substr(0, nm.find(" ("));
            }
            parts.push_back(fsr::SafeFileName(nm));
        }
        std::wstring path = job.target;
        if (deleted) path = JoinPath(path, L"Gelöschte Dateien");
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) path = JoinPath(path, W(*it));
        if (n.flags & fsr::NodeMacCompressed) {  // Inhalt nicht lesbar – keine leere Datei anlegen
            ++res.skipped;
            report += L"ÜBERSPRUNGEN " + path + L"  (macOS-komprimiert, nicht unterstützt)\r\n";
            continue;
        }
        EnsureDirs(ParentPath(path));
        path = UniquePath(path);
        HANDLE h = CreateFileW(ToLongPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            ++res.failed;
            report += L"FEHLER     " + path + L"  (" + ErrorText(e) + L")\r\n";
            if (e == ERROR_DISK_FULL || e == ERROR_HANDLE_DISK_FULL) {
                res.error = L"Das Ziel-Laufwerk ist voll.";
                break;
            }
            continue;
        }
        bool writeOk = true;
        i64 bad = fsr::ExtractNode(src, n, [&](i64 off, const void* d, std::size_t len) {
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(off & 0xFFFFFFFF);
            ov.OffsetHigh = static_cast<DWORD>(static_cast<std::uint64_t>(off) >> 32);
            DWORD wr = 0;
            if (!WriteFile(h, d, static_cast<DWORD>(len), &wr, &ov) || wr != len) writeOk = false;
            return writeOk && !cancel;
        });
        FILE_END_OF_FILE_INFO eof{};
        eof.EndOfFile.QuadPart = n.size;
        SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof);
        auto ft = [](std::int64_t v) {
            FILETIME f{static_cast<DWORD>(v & 0xFFFFFFFF), static_cast<DWORD>(static_cast<std::uint64_t>(v) >> 32)};
            return f;
        };
        FILETIME c = ft(n.created), a = ft(n.accessed), m = ft(n.modified);
        SetFileTime(h, n.created ? &c : nullptr, n.accessed ? &a : nullptr, n.modified ? &m : nullptr);
        CloseHandle(h);
        if (!writeOk) {
            if (cancel) {
                DeleteFileW(ToLongPath(path).c_str());
                break;
            }
            ++res.failed;
            report += L"FEHLER     " + path + L"  (Schreiben fehlgeschlagen)\r\n";
            continue;
        }
        bool damaged = bad > 0 || (n.flags & (fsr::NodeTruncated | fsr::NodeOverwritten));
        if (damaged) {
            ++res.damaged;
            report += L"BESCHÄDIGT " + path + (bad > 0 ? L"  (" + FormatBytes(bad) + L" unlesbar, mit Nullen gefüllt)" : L"") +
                      ((n.flags & fsr::NodeOverwritten) ? L"  (gelöscht und teilweise überschrieben)" : L"") + L"\r\n";
        } else {
            ++res.ok;
        }
    }
    std::wstring head = L"Wiederherstellung – " + FmtNum(static_cast<std::size_t>(res.ok)) + L" intakt, " +
                        FmtNum(static_cast<std::size_t>(res.damaged)) + L" beschädigt, " +
                        FmtNum(static_cast<std::size_t>(res.failed)) + L" Fehler\r\nQuelle: " + job.image + L"\r\n\r\n";
    std::string u = "\xEF\xBB\xBF" + WideToUtf8(head + (report.empty() ? L"Alle Dateien sind intakt.\r\n" : report));
    HANDLE rh = CreateFileW(ToLongPath(JoinPath(job.target, L"Wiederherstellungsbericht.txt")).c_str(), GENERIC_WRITE, 0,
                            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (rh != INVALID_HANDLE_VALUE) {
        DWORD wr;
        WriteFile(rh, u.data(), static_cast<DWORD>(u.size()), &wr, nullptr);
        CloseHandle(rh);
    }
}

void RestoreThread(HWND hwnd, std::shared_ptr<RestoreJob> job, std::atomic<bool>* cancel) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    auto* res = new RestoreResult();
    DoRestore(*job, *cancel, [&](int nr, const std::wstring& t) {
        auto* p = new std::wstring(t);
        if (!PostMessageW(hwnd, WM_RESTORE_PROGRESS, static_cast<WPARAM>(nr), reinterpret_cast<LPARAM>(p))) delete p;
    }, *res);
    PostMessageW(hwnd, WM_RESTORE_DONE, 0, reinterpret_cast<LPARAM>(res));
    CoUninitialize();
}

std::wstring PickFolder(HWND owner) {
    std::wstring result;
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_ALL, IID_IFileOpenDialog, reinterpret_cast<void**>(&dlg))))
        return result;
    DWORD o = 0;
    dlg->GetOptions(&o);
    dlg->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    dlg->SetTitle(L"Zielordner für die wiederhergestellten Dateien");
    if (SUCCEEDED(dlg->Show(owner))) {
        IShellItem* it = nullptr;
        if (SUCCEEDED(dlg->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                result = p;
                CoTaskMemFree(p);
            }
            it->Release();
        }
    }
    dlg->Release();
    return result;
}

std::vector<std::pair<i64, i64>> RangesOf(const std::vector<std::int32_t>& nodes) {
    std::vector<std::pair<i64, i64>> r;
    for (std::int32_t i : nodes) {
        fsr::AppendReadRanges(N(i), r);
    }
    std::sort(r.begin(), r.end());
    return r;
}

std::vector<std::int32_t> SelectedFiles(bool onlyPending) {
    std::vector<std::int32_t> out;
    const auto& nodes = g->s.cat->nodes;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (!g->s.sel[i] || nodes[i].isDir() || (nodes[i].flags & fsr::NodeDetached)) continue;
        if (onlyPending && fsr::BytesInRanges(nodes[i], g->s.missing) == 0) continue;
        out.push_back(static_cast<std::int32_t>(i));
    }
    return out;
}

std::uint64_t RequestPriority(const std::vector<std::int32_t>& files) {
    if (!g->s.live || files.empty()) return 0;
    auto r = RangesOf(files);
    std::lock_guard<std::mutex> lock(g->s.live->mu);
    g->s.live->priority.insert(g->s.live->priority.end(), r.begin(), r.end());
    return ++g->s.live->prioSeq;
}

void StartRestore() {
    if (g->restoring || !g->s.cat) return;
    std::vector<std::int32_t> files = SelectedFiles(false);
    if (files.empty()) return;
    bool wait = false;
    std::uint64_t waitSeq = 0;
    if (g->s.explore) {
        std::vector<std::int32_t> pending = SelectedFiles(true);
        if (!pending.empty() && g->s.finished) {
            std::vector<std::int32_t> ready;
            for (std::int32_t i : files)
                if (fsr::BytesInRanges(N(i), g->s.missing) == fsr::BytesInRanges(N(i), g->s.bad)) ready.push_back(i);
            std::wstring msg = FmtNum(files.size() - ready.size()) +
                               L" Dateien wurden noch nicht vom Datenträger gelesen, und der Explorer ist beendet.\n"
                               L"Bitte „Laufwerk durchsuchen“ erneut starten. Die bereits gelesenen werden jetzt kopiert.";
            MessageBoxW(g->hwnd, msg.c_str(), L"Wiederherstellen", MB_ICONINFORMATION);
            files.swap(ready);
            if (files.empty()) return;
        } else if (!pending.empty()) {
            waitSeq = RequestPriority(pending);  // werden beim Kopieren direkt vom Datenträger gelesen
            wait = true;
        }
    } else if (g->s.live && !g->s.finished) {
        std::vector<std::int32_t> pending = SelectedFiles(true);
        if (!pending.empty()) {
            std::wstring msg = FmtNum(pending.size()) +
                               L" der ausgewählten Dateien sind noch nicht vollständig gesichert.\n\n"
                               L"Ja: Diese zuerst sichern lassen und danach automatisch wiederherstellen.\n"
                               L"Nein: Nur die bereits gesicherten jetzt wiederherstellen.";
            int r = MessageBoxW(g->hwnd, msg.c_str(), L"Wiederherstellen", MB_YESNOCANCEL | MB_ICONQUESTION);
            if (r == IDCANCEL) return;
            if (r == IDYES) {
                waitSeq = RequestPriority(pending);
                wait = true;
            } else {
                std::vector<std::int32_t> ready;
                for (std::int32_t i : files)
                    if (fsr::BytesInRanges(N(i), g->s.missing) == 0) ready.push_back(i);
                files.swap(ready);
                if (files.empty()) return;
            }
        }
    }
    std::wstring target = PickFolder(g->hwnd);
    if (target.empty()) return;
    // nicht auf den Quell-Datenträger schreiben
    std::wstring vImg = VolumeOf(g->s.image), vDst = VolumeOf(target);
    (void)vImg;
    (void)vDst;
    auto job = std::make_shared<RestoreJob>();
    job->cat = g->s.cat;
    job->live = g->s.live;
    job->nodes = files;
    job->target = target;
    job->image = g->s.image;
    job->diskSize = g->s.diskSize;
    job->missing = g->s.missing;
    job->bad = g->s.bad;
    job->waitForPending = wait;
    job->waitSeq = waitSeq;
    g->cancelRestore = false;
    g->restoring = true;
    g->restoreDone = 0;
    g->restoreTotal = static_cast<int>(files.size());
    g->restoreText = L"Starte ...";
    ShowWindow(g->cancel, SW_SHOW);
    UpdateSelectionUi();
    if (g->worker.joinable()) g->worker.join();
    HWND hwnd = g->hwnd;
    g->worker = std::thread(RestoreThread, hwnd, job, &g->cancelRestore);
}

// ------------------------------------------------------------------ Tiefensuche

void UpdateHeader();

void StartDeepScan() {
    if (!g->s.cat || g->deepRunning) return;
    if (g->s.explore && !g->s.finished) {
        MessageBoxW(g->hwnd,
                    L"Für die Tiefensuche muss der ganze Datenträger gelesen werden.\n\n"
                    L"Bitte im Hauptfenster „Beenden“ klicken und danach „Komplett sichern“ mit demselben Ziel starten – "
                    L"bereits Gelesenes wird übernommen. Danach hier „Tiefensuche“ wählen.",
                    L"Tiefensuche", MB_ICONINFORMATION);
        return;
    }
    if (g->s.live && !g->s.finished &&
        MessageBoxW(g->hwnd,
                    L"Die Sicherung läuft noch – durchsucht werden nur die bereits gesicherten Bereiche.\n"
                    L"Am meisten findet die Tiefensuche, wenn die Sicherung fertig ist.\n\nTrotzdem jetzt starten?",
                    L"Tiefensuche", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    auto cat = std::make_shared<fsr::Catalog>(*g->s.cat);
    // frühere Tiefensuche-Ergebnisse nicht doppelt anlegen
    auto missing = std::make_shared<rescue::RangeMap>(g->s.missing);
    std::wstring image = g->s.image;
    i64 size = g->s.diskSize;
    HWND hwnd = g->hwnd;
    g->deepCancel = false;
    g->deepRunning = true;
    g->deepStatus = L"Tiefensuche startet …";
    SetWindowTextW(g->deepScan, L"Tiefensuche abbrechen");
    if (g->deepWorker.joinable()) g->deepWorker.join();
    std::atomic<bool>* cancel = &g->deepCancel;
    g->deepWorker = std::thread([hwnd, cat, missing, image, size, cancel] {
        fsr::FileSource src;
        bool ok = src.open(image);
        if (ok) {
            src.setMissing(missing.get());
            if (size > 0) src.setSize(size);
            ULONGLONG last = 0;
            ok = fsr::CarveDisk(src, missing.get(), *cat, [&](i64 done, i64 total, std::size_t found) {
                ULONGLONG now = GetTickCount64();
                if (now - last > 300) {
                    last = now;
                    int pct = total > 0 ? static_cast<int>(done * 100 / total) : 0;
                    auto* t = new std::wstring(L"Tiefensuche: " + std::to_wstring(pct) + L" % durchsucht – " + FmtNum(found) +
                                               L" Dateien gefunden");
                    if (!PostMessageW(hwnd, WM_DEEP_PROGRESS, 0, reinterpret_cast<LPARAM>(t))) delete t;
                }
                return !*cancel;
            });
        }
        auto* res = new std::shared_ptr<fsr::Catalog>(ok ? cat : nullptr);
        if (!PostMessageW(hwnd, WM_DEEP_DONE, 0, reinterpret_cast<LPARAM>(res))) delete res;
    });
    Layout l = Compute(hwnd);
    InvalidateRect(hwnd, &l.header, FALSE);
}

void ApplyDeepResult(std::shared_ptr<fsr::Catalog> cat) {
    Session& s = g->s;
    std::size_t before = s.totalFiles;
    {
        std::lock_guard<std::mutex> lock(s.live->mu);
        s.live->catalog = cat;
        ++s.live->version;
        s.version = s.live->version;
    }
    s.cat = cat;
    s.sel.resize(cat->nodes.size(), 0);
    s.hdr.resize(cat->nodes.size(), 99);
    ComputeCounts();
    UpdateChipTexts();
    Relayout();
    FillTreeRoots();
    if (!cat->roots.empty()) SelectNodeInTree(cat->roots.back());
    UpdateHeader();
    UpdateSelectionUi();
    std::size_t found = s.totalFiles - before;
    std::wstring msg = found > 0 ? FmtNum(found) + L" Dateien anhand ihres Inhalts gefunden.\n\nSie stehen links unter "
                                                   L"„Tiefensuche (Dateien ohne Namen)“, sortiert nach Typ. Fotos und Videos "
                                                   L"sind – wenn möglich – nach Aufnahmedatum benannt."
                                 : std::wstring(L"Die Tiefensuche hat keine weiteren Dateien gefunden.");
    MessageBoxW(g->hwnd, msg.c_str(), L"Tiefensuche", MB_ICONINFORMATION);
}

// ------------------------------------------------------------------ BitLocker

struct KeyDialog {
    std::wstring info, error, result;
};

INT_PTR CALLBACK KeyDlgProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_INITDIALOG: {
        SetWindowLongPtrW(dlg, DWLP_USER, lp);
        auto* kd = reinterpret_cast<KeyDialog*>(lp);
        SetDlgItemTextW(dlg, 100, kd->info.c_str());
        SetDlgItemTextW(dlg, 102, kd->error.c_str());
        SetDlgItemTextW(dlg, 101, kd->result.c_str());  // letzte Eingabe: nur den Tippfehler korrigieren
        SendDlgItemMessageW(dlg, 101, EM_SETSEL, kd->result.size(), kd->result.size());  // Cursor ans Ende
        SendDlgItemMessageW(dlg, 101, EM_LIMITTEXT, 256, 0);
        SetFocus(GetDlgItem(dlg, 101));
        return FALSE;
    }
    case WM_CTLCOLORSTATIC:
        if (reinterpret_cast<HWND>(lp) == GetDlgItem(dlg, 102)) {
            SetTextColor(reinterpret_cast<HDC>(wp), cRed);
            SetBkMode(reinterpret_cast<HDC>(wp), TRANSPARENT);
            return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_BTNFACE));
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK) {
            auto* kd = reinterpret_cast<KeyDialog*>(GetWindowLongPtrW(dlg, DWLP_USER));
            wchar_t t[300] = {};
            GetDlgItemTextW(dlg, 101, t, 300);
            kd->result = t;
            EndDialog(dlg, IDOK);
            return TRUE;
        }
        if (LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, IDCANCEL);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

// Eingabedialog für Wiederherstellungsschlüssel/Kennwort (Vorlage im Speicher, keine Ressourcen nötig)
bool AskBitLockerKey(HWND owner, KeyDialog& kd) {
    std::vector<WORD> v;
    auto w = [&](WORD x) { v.push_back(x); };
    auto dw = [&](DWORD x) {
        w(LOWORD(x));
        w(HIWORD(x));
    };
    auto str = [&](const wchar_t* t) {
        while (*t) w(static_cast<WORD>(*t++));
        w(0);
    };
    auto align = [&] {
        if (v.size() % 2) w(0);
    };
    const short W0 = 330, H0 = 184;
    dw(DS_MODALFRAME | DS_SETFONT | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);
    dw(0);
    w(5);  // Anzahl Elemente
    w(0), w(0), w(static_cast<WORD>(W0)), w(static_cast<WORD>(H0));
    w(0), w(0);  // kein Menü, Standard-Klasse
    str(L"BitLocker-Laufwerk entsperren");
    w(9);
    str(L"Segoe UI");
    auto item = [&](DWORD style, short x, short y, short cx, short cy, WORD id, WORD cls, const wchar_t* text) {
        align();
        dw(style | WS_CHILD | WS_VISIBLE);
        dw(0);
        w(static_cast<WORD>(x)), w(static_cast<WORD>(y)), w(static_cast<WORD>(cx)), w(static_cast<WORD>(cy));
        w(id);
        w(0xFFFF), w(cls);
        str(text);
        w(0);
    };
    item(SS_LEFT, 10, 8, W0 - 20, 104, 100, 0x0082, L"");
    item(ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP, 10, 116, W0 - 20, 14, 101, 0x0081, L"");
    item(SS_LEFT, 10, 134, W0 - 20, 22, 102, 0x0082, L"");
    item(BS_DEFPUSHBUTTON | WS_TABSTOP, W0 - 150, H0 - 24, 70, 16, IDOK, 0x0080, L"Entsperren");
    item(BS_PUSHBUTTON | WS_TABSTOP, W0 - 76, H0 - 24, 66, 16, IDCANCEL, 0x0080, L"Abbrechen");
    return DialogBoxIndirectParamW(GetModuleHandleW(nullptr), reinterpret_cast<LPCDLGTEMPLATEW>(v.data()), owner, KeyDlgProc,
                                   reinterpret_cast<LPARAM>(&kd)) == IDOK;
}

struct UnlockResult {
    bool ok = false;
    std::wstring why;
};

void UpdateUnlockUi() {
    bool show = g->s.cat && !g->s.cat->locked.empty() && !g->unlockRunning;
    if ((IsWindowVisible(g->unlock) != FALSE) != show) {
        ShowWindow(g->unlock, show ? SW_SHOW : SW_HIDE);
        Relayout();
    }
}

void StartUnlock(const std::wstring& secretW);

void AskAndUnlock() {
    if (!g->s.cat || g->s.cat->locked.empty() || g->unlockRunning) return;
    KeyDialog kd;
    kd.info = L"Auf dem Datenträger ist ein mit BitLocker verschlüsseltes Laufwerk:\n";
    for (const auto& lv : g->s.cat->locked) {
        const std::string& rn = g->s.cat->nodes[static_cast<std::size_t>(lv.root)].name;
        kd.info += L"     " + W(rn.substr(0, rn.find(" ("))) + L" – " +
                   FormatBytes(lv.size) + L", " + W(lv.method) + L"\n";
        if (!lv.description.empty()) kd.info += L"     „" + W(lv.description) + L"“\n";
        for (const auto& id : lv.recoveryKeyIds) kd.info += L"     Wiederherstellungsschlüssel-ID: " + W(id) + L"\n";
        if (!lv.recoveryKey && !lv.password)
            kd.info += L"     (nur TPM/Systemschutz – der Wiederherstellungsschlüssel ist trotzdem der Weg)\n";
    }
    kd.info +=
        L"\nBitte den Wiederherstellungsschlüssel (48 Ziffern, z. B. 123456-123456-…) oder das BitLocker-Kennwort "
        L"eingeben. Der Schlüssel steht im Microsoft-Konto unter aka.ms/myrecoverykey (dort den Eintrag mit "
        L"derselben Schlüssel-ID wählen), auf einem Ausdruck oder in einer Datei „BitLocker-Wiederherstellungsschlüssel ….txt“.\n\n"
        L"Das Abbild bleibt verschlüsselt – entschlüsselt wird nur beim Anzeigen und Wiederherstellen.";
    kd.error = g->unlockError;
    kd.result = g->unlockLastInput;
    if (!AskBitLockerKey(g->hwnd, kd)) return;
    std::wstring t = kd.result;
    while (!t.empty() && iswspace(t.back())) t.pop_back();
    while (!t.empty() && iswspace(t.front())) t.erase(t.begin());
    g->unlockLastInput = t;
    if (t.empty()) return;
    StartUnlock(t);
}

void StartUnlock(const std::wstring& secretW) {
    Session& s = g->s;
    std::string secret = WideToUtf8(secretW);
    auto live = s.live;
    auto locked = s.cat->locked;
    auto missing = std::make_shared<rescue::RangeMap>(s.missing);
    std::wstring image = s.image;
    i64 size = s.diskSize;
    bool viaJob = live && !s.finished && !g->imageOnly;
    HWND hwnd = g->hwnd;
    g->unlockRunning = true;
    g->unlockStatus = L"Prüfe den Schlüssel …";
    UpdateUnlockUi();
    Layout l0 = Compute(hwnd);
    InvalidateRect(hwnd, &l0.header, FALSE);
    if (g->unlockWorker.joinable()) g->unlockWorker.join();
    g->unlockWorker = std::thread([hwnd, secret, live, locked, missing, image, size, viaJob] {
        auto post = [&](UINT m, const std::wstring& t) {
            auto* p = new std::wstring(t);
            if (!IsWindow(hwnd) || !PostMessageW(hwnd, m, 0, reinterpret_cast<LPARAM>(p))) delete p;
        };
        auto* res = new UnlockResult();
        fsr::FileSource src;
        if (!src.open(image)) {
            res->why = L"Das Abbild kann nicht geöffnet werden.";
        } else {
            src.setMissing(missing.get());
            if (size > 0) src.setSize(size);
            std::string why;
            for (const auto& lv : locked) {
                fsr::BitLockerInfo info;
                if (!fsr::ReadBitLockerInfo(src, lv.offset, info, &why)) continue;
                auto key = fsr::UnlockAndFit(src, info, secret, &why);
                if (key) {
                    fsr::AddBitLockerKey(key);
                    res->ok = true;
                }
            }
            if (!res->ok) res->why = Utf8ToWide(why);
        }
        if (res->ok) {
            fsr::AddBitLockerSecret(secret);  // auch für spätere Einlese-Vorgänge der Sicherung
            post(WM_UNLOCK_PROGRESS, L"Schlüssel stimmt – lese das entsperrte Laufwerk ein …");
            bool done = false;
            if (viaJob) {
                // die laufende Sicherung liest neu ein und holt fehlende Teile direkt vom Datenträger
                std::uint64_t seq;
                {
                    std::lock_guard<std::mutex> lock(live->mu);
                    seq = ++live->rescanSeq;
                }
                for (;;) {
                    {
                        std::lock_guard<std::mutex> lock(live->mu);
                        if (live->rescanDoneSeq >= seq) {
                            done = true;
                            break;
                        }
                        if (live->finished) break;
                    }
                    if (!IsWindow(hwnd)) {
                        delete res;
                        return;
                    }
                    Sleep(200);
                }
            }
            if (!done && live) {
                fsr::FileSource src2;
                auto cat = std::make_shared<fsr::Catalog>();
                rescue::RangeMap miss;
                {
                    std::lock_guard<std::mutex> lock(live->mu);
                    miss = live->missing;
                }
                if (src2.open(image)) {
                    src2.setMissing(&miss);
                    if (size > 0) src2.setSize(size);
                    ULONGLONG last = 0;
                    fsr::ScanDisk(src2, *cat, [&](const std::string&, std::size_t found) {
                        ULONGLONG now = GetTickCount64();
                        if (now - last > 300) {
                            last = now;
                            post(WM_UNLOCK_PROGRESS, L"Lese das entsperrte Laufwerk ein … " + FmtNum(found) + L" Dateien");
                        }
                        return IsWindow(hwnd) != FALSE;
                    });
                    std::lock_guard<std::mutex> lock(live->mu);
                    live->catalog = cat;
                    ++live->version;
                }
            }
        }
        if (!IsWindow(hwnd) || !PostMessageW(hwnd, WM_UNLOCK_DONE, 0, reinterpret_cast<LPARAM>(res))) delete res;
    });
}

void OfferDiagnosis() {
    UpdateUnlockUi();
    if (g->s.cat && !g->s.cat->locked.empty() && !g->scanning) {
        // verschlüsseltes Laufwerk: zuerst nach dem Schlüssel fragen (einmal von selbst)
        if (!g->unlockOffered && !g->unlockRunning) {
            g->unlockOffered = true;
            PostMessageW(g->hwnd, WM_COMMAND, ID_UNLOCK, 0);
        }
        return;
    }
    if (g->diagShown || !g->s.cat || g->s.totalFiles > 0 || g->scanning) return;
    g->diagShown = true;
    std::wstring t = L"Auf dem Datenträger wurden keine Dateien im Dateisystem gefunden.\n\nDiagnose:\n";
    for (const auto& n : g->s.cat->notes) t += L"• " + W(n) + L"\n";
    if (g->s.explore && !g->s.finished) {
        t += L"\nFür die Tiefensuche (Suche nach Fotos/Videos/Dokumenten anhand ihres Inhalts) bitte „Komplett sichern“ "
             L"verwenden.";
        MessageBoxW(g->hwnd, t.c_str(), L"Keine Dateien gefunden", MB_ICONWARNING);
        return;
    }
    t += L"\nTiefensuche jetzt starten? Sie durchsucht jeden Sektor nach Fotos, Videos und Dokumenten.";
    if (MessageBoxW(g->hwnd, t.c_str(), L"Keine Dateien gefunden", MB_YESNO | MB_ICONQUESTION) == IDYES) StartDeepScan();
}

// ------------------------------------------------------------------ Layout / Kopf

void UpdateChipTexts() {
    for (int c = -1; c < fsr::CatCount; ++c) {
        HWND h = g->chips[c + 1];
        std::wstring t = c < 0 ? L"Alle" : W(fsr::CategoryName(static_cast<fsr::Category>(c)));
        std::size_t n = c < 0 ? g->s.totalFiles : g->s.catCount[c];
        if (g->s.cat) t += L"  " + FmtNum(n);
        SetWindowTextW(h, t.c_str());
        g_on[h] = (c == g->category);
        InvalidateRect(h, nullptr, FALSE);
    }
}

void Relayout() {
    if (!g || !g->hwnd) return;
    Layout l = Compute(g->hwnd);
    int x = l.toolbar.left, y = l.toolbar.top, h = l.toolbar.bottom - l.toolbar.top;
    // Kategorie-Reihenfolge: Alle, Bilder, Videos, Dokumente, Musik, E-Mails, Archive, Sonstige
    const int order[] = {-1, fsr::CatImage, fsr::CatVideo, fsr::CatDocument, fsr::CatAudio, fsr::CatMail, fsr::CatArchive,
                         fsr::CatOther};
    for (int c : order) {
        HWND hc = g->chips[c + 1];
        wchar_t t[128] = {};
        GetWindowTextW(hc, t, 128);
        int w = TextWidth(g->fBold, t) + S(28);
        bool empty = c >= 0 && g->s.cat && g->s.catCount[c] == 0;
        ShowWindow(hc, empty ? SW_HIDE : SW_SHOW);
        if (empty) continue;
        MoveWindow(hc, x, y, w, h, TRUE);
        x += w + S(6);
    }
    int right = l.toolbar.right;
    int sw = S(220);
    g->searchBox = RECT{right - sw, y, right, y + h};
    MoveWindow(g->search, right - sw + S(12), y + (h - S(20)) / 2, sw - S(24), S(20), TRUE);
    right -= sw + S(10);
    int tw = TextWidth(g->fBold, L"Nur intakte") + S(46);
    MoveWindow(g->toggleIntact, right - tw, y, tw, h, TRUE);
    right -= tw + S(6);
    // über dem Ordnerbaum: Vorhandene / Gelöschte
    int half = (l.tree.right - l.tree.left - S(6)) / 2;
    MoveWindow(g->toggleExisting, l.tree.left, S(106), half, S(28), TRUE);
    MoveWindow(g->toggleDeleted, l.tree.left + half + S(6), S(106), half, S(28), TRUE);

    MoveWindow(g->tree, l.tree.left, l.tree.top, l.tree.right - l.tree.left, l.tree.bottom - l.tree.top, TRUE);
    MoveWindow(g->list, l.list.left, l.list.top, l.list.right - l.list.left, l.list.bottom - l.list.top, TRUE);
    MoveWindow(g->preview, l.preview.left, l.preview.top, l.preview.right - l.preview.left, l.preview.bottom - l.preview.top, TRUE);

    int by = l.bottom.top + S(10), bh = S(34), bx = l.bottom.right - S(16);
    auto place = [&](HWND b, int w) {
        if (!IsWindowVisible(b)) return;
        bx -= w;
        MoveWindow(b, bx, by, w, bh, TRUE);
        bx -= S(8);
    };
    place(g->restore, S(230));
    place(g->priority, S(180));
    place(g->cancel, S(110));
    place(g->selNone, S(140));
    place(g->selAll, S(150));
    place(g->deepScan, S(170));
    place(g->unlock, S(210));
    InvalidateRect(g->hwnd, nullptr, FALSE);
}

void PaintMain(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC wdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    HDC dc = CreateCompatibleDC(wdc);
    HBITMAP bb = CreateCompatibleBitmap(wdc, std::max(1L, rc.right), std::max(1L, rc.bottom));
    HGDIOBJ ob = SelectObject(dc, bb);
    Fill(dc, rc, cBg);
    Layout l = Compute(hwnd);
    Fill(dc, l.header, cHeader);
    Txt(dc, L"Gefundene Dateien", RECT{S(20), S(8), S(600), S(34)}, g->fTitle, RGB(255, 255, 255));
    std::wstring sub = g->headerSub;
    if (g->scanning) sub = g->scanStatus;
    if (g->deepRunning) sub = g->deepStatus;
    if (g->unlockRunning) sub = g->unlockStatus;
    Txt(dc, sub, RECT{S(20), S(33), rc.right - S(20), S(52)}, g->fSmall, cHeaderSub, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_END_ELLIPSIS);

    // Suchfeld
    if (g->searchBox.right > 0) Box(dc, g->searchBox, S(16), cCard, GetFocus() == g->search ? cBlue : Hex(0xC9D2DC));

    // Pfadzeile über der Liste
    std::wstring crumb;
    if (g->s.cat && g->scope >= 0) {
        std::string p = g->s.cat->path(g->scope);
        crumb = W(p);
        for (size_t k = 0; (k = crumb.find(L'\\', k)) != std::wstring::npos; k += 3) crumb.replace(k, 1, L"  \u203A  ");
        bool flat = g->category >= 0 || !g->searchText.empty() || g->onlyIntact;
        crumb += (flat ? L"   —   " + FmtNum(g->view.size()) + L" Treffer (inkl. Unterordner)"
                       : L"   —   " + FmtNum(g->view.size()) + L" Einträge");
    } else if (g->scanning || !g->s.cat) {
        crumb = L"Dateiliste wird eingelesen …";
    }
    Txt(dc, crumb, l.crumb, g->fSmall, cMuted, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);

    // Leiste unten
    Fill(dc, l.bottom, cCard);
    RECT line{0, l.bottom.top, rc.right, l.bottom.top + 1};
    Fill(dc, line, cBorder);
    if (g->restoring) {
        RECT tr{S(20), l.bottom.top + S(8), S(520), l.bottom.top + S(26)};
        Txt(dc, L"Stelle wieder her: " + FmtNum(static_cast<std::size_t>(g->restoreDone)) + L" von " +
                    FmtNum(static_cast<std::size_t>(g->restoreTotal)),
            tr, g->fBold, cText);
        RECT tr2{S(20), l.bottom.top + S(27), S(520), l.bottom.top + S(45)};
        Txt(dc, g->restoreText, tr2, g->fSmall, cMuted, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_PATH_ELLIPSIS);
        RECT track{S(530), l.bottom.top + S(20), S(760), l.bottom.top + S(32)};
        Box(dc, track, S(10), Hex(0xE4E9EF), Hex(0xE4E9EF));
        if (g->restoreTotal > 0 && g->restoreDone > 0) {
            RECT f = track;
            f.right = f.left + std::max<LONG>(S(10), (track.right - track.left) * g->restoreDone / g->restoreTotal);
            Box(dc, f, S(10), cGreen, cGreen);
        }
    } else if (g->s.cat) {
        SelInfo si = Selection();
        std::wstring t = si.files == 0 ? L"Häkchen setzen, um Dateien auszuwählen."
                                       : L"Ausgewählt: " + FmtNum(si.files) + L" Dateien  ·  " + FormatBytes(si.bytes);
        if (si.pending > 0 && !g->s.explore) t += L"  ·  " + FmtNum(si.pending) + L" davon noch nicht gesichert";
        RECT btn{};
        GetWindowRect(g->deepScan, &btn);
        MapWindowPoints(nullptr, hwnd, reinterpret_cast<POINT*>(&btn), 2);
        Txt(dc, t, RECT{S(20), l.bottom.top, std::max<LONG>(S(120), btn.left - S(12)), l.bottom.bottom}, si.files ? g->fBold : g->fSmall,
            si.files ? cText : cMuted, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
    SelectObject(dc, ob);
    DeleteObject(bb);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

void UpdateHeader() {
    Session& s = g->s;
    std::wstring t = FileNameOf(s.image);
    if (s.cat) t += L"   ·   " + FmtNum(s.totalFiles) + L" Dateien";
    if (s.explore) {
        i64 readBytes = s.diskSize - s.missing.totalBytes();
        t += s.finished ? L"   ·   Explorer beendet – nur bereits gelesene Dateien verfügbar"
                        : L"   ·   Explorer: Dateien werden erst beim Ansehen oder Kopieren gelesen (bisher " +
                              FormatBytes(readBytes) + L" vom Datenträger)";
    } else if (g->imageOnly) {
        i64 m = s.missing.totalBytes();
        t += m > 0 ? L"   ·   " + FormatBytes(m) + L" des Abbilds waren unlesbar (laut Fortschrittskarte)"
                   : L"   ·   Abbild vollständig lesbar";
    } else if (s.live && !s.finished) {
        i64 done = s.diskSize - s.missing.totalBytes();
        int pct = s.diskSize > 0 ? static_cast<int>(done * 1000 / s.diskSize) : 0;
        t += L"   ·   Sicherung läuft: " + std::to_wstring(pct / 10) + L"," + std::to_wstring(pct % 10) +
             L" % – Liste und Zustände aktualisieren sich laufend";
    } else if (s.live && s.finished) {
        t += s.complete ? L"   ·   Sicherung abgeschlossen" : L"   ·   Sicherung abgebrochen – nicht gesicherte Teile fehlen";
    }
    g->headerSub = t;
    Layout l = Compute(g->hwnd);
    InvalidateRect(g->hwnd, &l.header, FALSE);
}

// ------------------------------------------------------------------ Fensterprozedur

LRESULT OnNotify(NMHDR* nh) {
    if (g->closing || !g->s.cat) return 0;
    if (nh->idFrom == ID_LIST) {
        switch (nh->code) {
        case LVN_GETDISPINFOW: {
            auto* di = reinterpret_cast<NMLVDISPINFOW*>(nh);
            LVITEMW& it = di->item;
            if (it.iItem < 0 || it.iItem >= static_cast<int>(g->view.size())) return 0;
            std::int32_t i = g->view[static_cast<std::size_t>(it.iItem)];
            const Node& n = N(i);
            if (it.mask & LVIF_TEXT) {
                std::wstring t;
                switch (it.iSubItem) {
                case 0: t = W(n.name); break;
                case 1: {
                    i64 miss = 0;
                    FState st = StateOf(i, &miss);
                    t = StateText(st, miss);
                    break;
                }
                case 2: t = n.isDir() ? L"" : FormatBytes(n.size); break;
                case 3: t = FmtTime(n.modified); break;
                case 4: t = n.isDir() ? L"Ordner" : W(fsr::CategoryName(n.category)); break;
                case 5: t = W(g->s.cat->path(n.parent)); break;
                }
                if (it.pszText && it.cchTextMax > 0) lstrcpynW(it.pszText, t.c_str(), it.cchTextMax);
            }
            if (it.mask & LVIF_IMAGE) it.iImage = IconFor(n);
            if (it.mask & LVIF_STATE) {
                it.stateMask = LVIS_STATEIMAGEMASK;
                it.state = INDEXTOSTATEIMAGEMASK(g->s.sel[static_cast<std::size_t>(i)] ? 2 : 1);
            }
            return 0;
        }
        case NM_CUSTOMDRAW: {
            auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(nh);
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) return CDRF_NOTIFYSUBITEMDRAW;
            if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                int row = static_cast<int>(cd->nmcd.dwItemSpec);
                if (row < 0 || row >= static_cast<int>(g->view.size())) return CDRF_DODEFAULT;
                std::int32_t i = g->view[static_cast<std::size_t>(row)];
                const Node& n = N(i);
                cd->clrText = cText;
                if (cd->iSubItem == 1) cd->clrText = StateColor(StateOf(i));
                else if (n.flags & fsr::NodeDeleted) cd->clrText = cMuted;
                else if (cd->iSubItem >= 2) cd->clrText = cMuted;
                return CDRF_NEWFONT;
            }
            return CDRF_DODEFAULT;
        }
        case NM_CLICK: {
            auto* ia = reinterpret_cast<NMITEMACTIVATE*>(nh);
            LVHITTESTINFO ht{};
            ht.pt = ia->ptAction;
            ListView_SubItemHitTest(g->list, &ht);
            if (ht.iItem >= 0 && (ht.flags & LVHT_ONITEMSTATEICON)) {
                std::int32_t i = g->view[static_cast<std::size_t>(ht.iItem)];
                ToggleRows({ht.iItem}, !g->s.sel[static_cast<std::size_t>(i)]);
            }
            return 0;
        }
        case NM_DBLCLK: {
            auto* ia = reinterpret_cast<NMITEMACTIVATE*>(nh);
            if (ia->iItem >= 0 && ia->iItem < static_cast<int>(g->view.size())) {
                std::int32_t i = g->view[static_cast<std::size_t>(ia->iItem)];
                if (N(i).isDir()) SelectNodeInTree(i);
            }
            return 0;
        }
        case LVN_KEYDOWN: {
            auto* kd = reinterpret_cast<NMLVKEYDOWN*>(nh);
            if (kd->wVKey == VK_SPACE) {
                std::vector<int> rows;
                for (int r = ListView_GetNextItem(g->list, -1, LVNI_SELECTED); r >= 0; r = ListView_GetNextItem(g->list, r, LVNI_SELECTED))
                    rows.push_back(r);
                int focus = ListView_GetNextItem(g->list, -1, LVNI_FOCUSED);
                if (rows.empty() && focus >= 0) rows.push_back(focus);
                if (!rows.empty()) {
                    int ref = focus >= 0 ? focus : rows[0];
                    bool on = !g->s.sel[static_cast<std::size_t>(g->view[static_cast<std::size_t>(ref)])];
                    ToggleRows(rows, on);
                }
            } else if (kd->wVKey == VK_RETURN || kd->wVKey == VK_BACK) {
                int focus = ListView_GetNextItem(g->list, -1, LVNI_FOCUSED);
                if (kd->wVKey == VK_BACK && g->scope >= 0 && N(g->scope).parent >= 0) SelectNodeInTree(N(g->scope).parent);
                else if (focus >= 0 && N(g->view[static_cast<std::size_t>(focus)]).isDir())
                    SelectNodeInTree(g->view[static_cast<std::size_t>(focus)]);
            }
            return 0;
        }
        case LVN_ITEMCHANGED:
            SetTimer(g->hwnd, ID_TIMER_PREVIEW, 120, nullptr);
            return 0;
        case LVN_COLUMNCLICK: {
            auto* lv = reinterpret_cast<NMLISTVIEW*>(nh);
            if (g->sortCol == lv->iSubItem) g->sortAsc = !g->sortAsc;
            else {
                g->sortCol = lv->iSubItem;
                g->sortAsc = lv->iSubItem == 0 || lv->iSubItem == 4;
            }
            SortView();
            InvalidateRect(g->list, nullptr, FALSE);
            return 0;
        }
        }
    } else if (nh->idFrom == ID_TREE) {
        switch (nh->code) {
        case TVN_ITEMEXPANDINGW: {
            auto* tv = reinterpret_cast<NMTREEVIEWW*>(nh);
            std::int32_t node = static_cast<std::int32_t>(tv->itemNew.lParam);
            if (tv->action == TVE_EXPAND && node >= 0 && !g->treeFilled[static_cast<std::size_t>(node)])
                InsertTreeChildren(tv->itemNew.hItem, node);
            return 0;
        }
        case TVN_SELCHANGEDW: {
            auto* tv = reinterpret_cast<NMTREEVIEWW*>(nh);
            g->scope = static_cast<std::int32_t>(tv->itemNew.lParam);
            RebuildView();
            ListView_SetItemState(g->list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
            if (!g->view.empty()) ListView_SetItemState(g->list, 0, LVIS_FOCUSED, LVIS_FOCUSED);
            SetTimer(g->hwnd, ID_TIMER_PREVIEW, 120, nullptr);
            return 0;
        }
        case NM_CUSTOMDRAW: {
            auto* cd = reinterpret_cast<NMTVCUSTOMDRAW*>(nh);
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                std::int32_t node = static_cast<std::int32_t>(cd->nmcd.lItemlParam);
                if (node >= 0 && (N(node).flags & fsr::NodeDeleted) && !(cd->nmcd.uItemState & CDIS_SELECTED)) cd->clrText = cMuted;
                return CDRF_DODEFAULT;
            }
            return CDRF_DODEFAULT;
        }
        }
    }
    return 0;
}

void AddColumns() {
    struct Col {
        const wchar_t* t;
        int w;
        int fmt;
    } cols[] = {{L"Name", 212, LVCFMT_LEFT}, {L"Zustand", 162, LVCFMT_LEFT}, {L"Größe", 76, LVCFMT_RIGHT},
                {L"Geändert", 126, LVCFMT_LEFT}, {L"Typ", 72, LVCFMT_LEFT}, {L"Ordner", 0, LVCFMT_LEFT}};
    for (int i = 0; i < 6; ++i) {
        LVCOLUMNW c{};
        c.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT | LVCF_SUBITEM;
        c.pszText = const_cast<LPWSTR>(cols[i].t);
        c.cx = S(cols[i].w);
        c.fmt = cols[i].fmt;
        c.iSubItem = i;
        SendMessageW(g->list, LVM_INSERTCOLUMNW, static_cast<WPARAM>(i), reinterpret_cast<LPARAM>(&c));
    }
}

HFONT Font(int px, int weight) {
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

void Create(HWND hwnd) {
    g->hwnd = hwnd;
    g->fNormal = Font(14, FW_NORMAL);
    g->fBold = Font(14, FW_SEMIBOLD);
    g->fSmall = Font(12, FW_NORMAL);
    g->fTitle = Font(19, FW_SEMIBOLD);
    g->fCaption = Font(11, FW_BOLD);
    g->brCard = CreateSolidBrush(cCard);

    SHFILEINFOW fi{};
    g->sysImages = reinterpret_cast<HIMAGELIST>(
        SHGetFileInfoW(L"x", FILE_ATTRIBUTE_DIRECTORY, &fi, sizeof fi, SHGFI_USEFILEATTRIBUTES | SHGFI_SYSICONINDEX | SHGFI_SMALLICON));
    g->folderIcon = fi.iIcon;
    SHFILEINFOW fd{};
    SHGetFileInfoW(L"C:\\", 0, &fd, sizeof fd, SHGFI_SYSICONINDEX | SHGFI_SMALLICON);
    g->driveIcon = fd.iIcon;

    for (int c = -1; c < fsr::CatCount; ++c) g->chips[c + 1] = MakeBtn(hwnd, L"", ID_CHIP_ALL + c + 1, BKind::Chip);
    g->toggleExisting = MakeBtn(hwnd, L"Vorhandene", ID_TOGGLE_EXISTING, BKind::Toggle);
    g_on[g->toggleExisting] = true;
    g->toggleDeleted = MakeBtn(hwnd, L"Gelöschte", ID_TOGGLE_DELETED, BKind::Toggle);
    g->toggleIntact = MakeBtn(hwnd, L"Nur intakte", ID_TOGGLE_INTACT, BKind::Toggle);
    g_on[g->toggleDeleted] = g->showDeleted;
    g->search = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_SEARCH)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(g->search, WM_SETFONT, reinterpret_cast<WPARAM>(g->fNormal), TRUE);
    SendMessageW(g->search, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Dateiname suchen …"));

    g->tree = CreateWindowExW(0, WC_TREEVIEWW, L"",
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | TVS_HASBUTTONS | TVS_SHOWSELALWAYS | TVS_FULLROWSELECT | TVS_NOHSCROLL | TVS_INFOTIP,
                              0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_TREE)), GetModuleHandleW(nullptr),
                              nullptr);
    SetWindowTheme(g->tree, L"Explorer", nullptr);
    SendMessageW(g->tree, WM_SETFONT, reinterpret_cast<WPARAM>(g->fNormal), TRUE);
    TreeView_SetImageList(g->tree, g->sysImages, TVSIL_NORMAL);
    TreeView_SetItemHeight(g->tree, S(24));

    g->list = CreateWindowExW(0, WC_LISTVIEWW, L"",
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_BORDER | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS |
                                  LVS_SHAREIMAGELISTS,
                              0, 0, 10, 10, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_LIST)), GetModuleHandleW(nullptr),
                              nullptr);
    SetWindowTheme(g->list, L"Explorer", nullptr);
    SendMessageW(g->list, WM_SETFONT, reinterpret_cast<WPARAM>(g->fNormal), TRUE);
    ListView_SetExtendedListViewStyle(g->list, LVS_EX_FULLROWSELECT | LVS_EX_CHECKBOXES | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
    ListView_SetImageList(g->list, g->sysImages, LVSIL_SMALL);
    AddColumns();

    WNDCLASSW pc{};
    pc.lpfnWndProc = PreviewProc;
    pc.hInstance = GetModuleHandleW(nullptr);
    pc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc.lpszClassName = L"DatenrettungVorschau";
    RegisterClassW(&pc);
    g->preview = CreateWindowExW(0, pc.lpszClassName, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 10, 10, hwnd,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_PREVIEW)), pc.hInstance, nullptr);
    g->previewText = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, 0,
                                     10, 10, g->preview, reinterpret_cast<HMENU>(static_cast<INT_PTR>(ID_PREVIEW_TEXT)),
                                     pc.hInstance, nullptr);
    SendMessageW(g->previewText, WM_SETFONT, reinterpret_cast<WPARAM>(g->fSmall), TRUE);

    g->deepScan = MakeBtn(hwnd, L"Tiefensuche …", ID_DEEPSCAN, BKind::Secondary);
    g->unlock = MakeBtn(hwnd, L"BitLocker entsperren …", ID_UNLOCK, BKind::Accent);
    ShowWindow(g->unlock, SW_HIDE);
    g->selAll = MakeBtn(hwnd, L"Alle in Ansicht", ID_SEL_ALL, BKind::Secondary);
    g->selNone = MakeBtn(hwnd, L"Auswahl aufheben", ID_SEL_NONE, BKind::Secondary);
    g->cancel = MakeBtn(hwnd, L"Abbrechen", ID_CANCEL_RESTORE, BKind::Danger);
    g->priority = MakeBtn(hwnd, L"Zuerst sichern", ID_PRIORITY, BKind::Accent);
    g->restore = MakeBtn(hwnd, L"Ausgewählte wiederherstellen …", ID_RESTORE, BKind::Primary);
    ShowWindow(g->cancel, SW_HIDE);
    UpdateChipTexts();
    Relayout();
    SetTimer(hwnd, ID_TIMER_REFRESH, 1000, nullptr);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (!g || (g->hwnd && g->hwnd != hwnd && msg != WM_CREATE)) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_CREATE: Create(hwnd); return 0;
    case WM_PAINT: PaintMain(hwnd); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_SIZE: Relayout(); return 0;
    case WM_GETMINMAXINFO: {
        auto* mm = reinterpret_cast<MINMAXINFO*>(lp);
        mm->ptMinTrackSize.x = S(1060);
        mm->ptMinTrackSize.y = S(560);
        return 0;
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC:
        SetBkColor(reinterpret_cast<HDC>(wp), cCard);
        SetTextColor(reinterpret_cast<HDC>(wp), cText);
        return reinterpret_cast<LRESULT>(g->brCard);
    case WM_DRAWITEM: {
        auto* di = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
        if (di->CtlType == ODT_BUTTON) {
            DrawBtn(di);
            return TRUE;
        }
        break;
    }
    case WM_NOTIFY: return OnNotify(reinterpret_cast<NMHDR*>(lp));
    case WM_TIMER:
        if (wp == ID_TIMER_REFRESH) {
            if (PullLive()) {
                OfferDiagnosis();
                UpdateHeader();
                InvalidateRect(g->list, nullptr, FALSE);
                UpdateSelectionUi();
                if (g->previewNode >= 0) {
                    // Vorschau nachladen, wenn die Datei inzwischen gesichert/gelesen ist
                    if (g->previewWaitSeq) {
                        if (g->s.prioDoneSeq >= g->previewWaitSeq || g->s.finished) LoadPreview();
                    } else if (!g->s.explore && StateOf(g->previewNode) != FState::Pending && !g->thumb) {
                        LoadPreview();
                    }
                }
            }
        } else if (wp == ID_TIMER_PREVIEW) {
            KillTimer(hwnd, wp);
            if (g->s.cat) LoadPreview();
        } else if (wp == ID_TIMER_SEARCH) {
            KillTimer(hwnd, wp);
            std::wstring t(static_cast<size_t>(GetWindowTextLengthW(g->search)) + 1, L'\0');
            GetWindowTextW(g->search, &t[0], static_cast<int>(t.size()));
            t.resize(wcslen(t.c_str()));
            std::transform(t.begin(), t.end(), t.begin(), ::towlower);
            g->searchText = t;
            RebuildView();
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp);
        if (id == ID_SEARCH && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS)) {
            InvalidateRect(hwnd, &g->searchBox, FALSE);
        } else if (id == ID_SEARCH && HIWORD(wp) == EN_CHANGE) {
            SetTimer(hwnd, ID_TIMER_SEARCH, 300, nullptr);
        } else if (id >= ID_CHIP_ALL && id <= ID_CHIP_ALL + fsr::CatCount) {
            g->category = id - ID_CHIP_ALL - 1;
            UpdateChipTexts();
            RebuildView();
        } else if (id == ID_TOGGLE_DELETED) {
            g->showDeleted = !g->showDeleted;
            if (!g->showExisting && !g->showDeleted) g->showExisting = true;
            g_on[g->toggleDeleted] = g->showDeleted;
            g_on[g->toggleExisting] = g->showExisting;
            InvalidateRect(g->toggleExisting, nullptr, FALSE);
            InvalidateRect(g->toggleDeleted, nullptr, FALSE);
            if (g->s.cat) {
                std::int32_t keep = g->scope;
                FillTreeRoots();
                if (keep >= 0) SelectNodeInTree(keep);
            }
        } else if (id == ID_TOGGLE_EXISTING) {
            g->showExisting = !g->showExisting;
            if (!g->showExisting && !g->showDeleted) g->showDeleted = true;  // nie beides aus
            g_on[g->toggleExisting] = g->showExisting;
            g_on[g->toggleDeleted] = g->showDeleted;
            InvalidateRect(g->toggleExisting, nullptr, FALSE);
            InvalidateRect(g->toggleDeleted, nullptr, FALSE);
            RebuildView();
        } else if (id == ID_TOGGLE_INTACT) {
            g->onlyIntact = !g->onlyIntact;
            g_on[g->toggleIntact] = g->onlyIntact;
            InvalidateRect(g->toggleIntact, nullptr, FALSE);
            RebuildView();
        } else if (id == ID_SEL_ALL && g->s.cat) {
            std::vector<int> rows(g->view.size());
            for (size_t r = 0; r < rows.size(); ++r) rows[r] = static_cast<int>(r);
            ToggleRows(rows, true);
        } else if (id == ID_SEL_NONE && g->s.cat) {
            std::fill(g->s.sel.begin(), g->s.sel.end(), std::uint8_t{0});
            InvalidateRect(g->list, nullptr, FALSE);
            UpdateSelectionUi();
        } else if (id == ID_PRIORITY && g->s.cat) {
            auto pending = SelectedFiles(true);
            (void)RequestPriority(pending);
            MessageBoxW(hwnd, (FmtNum(pending.size()) + L" Dateien werden jetzt bevorzugt gesichert.\nDer Zustand wechselt "
                                                         L"auf „Intakt“, sobald sie kopiert sind.").c_str(),
                        L"Zuerst sichern", MB_ICONINFORMATION);
        } else if (id == ID_UNLOCK) {
            AskAndUnlock();
        } else if (id == ID_DEEPSCAN) {
            if (g->deepRunning) g->deepCancel = true;
            else StartDeepScan();
        } else if (id == ID_RESTORE) {
            StartRestore();
        } else if (id == ID_CANCEL_RESTORE) {
            g->cancelRestore = true;
        }
        return 0;
    }
    case WM_SCAN_PROGRESS: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        g->scanStatus = *t;
        delete t;
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.header, FALSE);
        return 0;
    }
    case WM_SCAN_DONE:
        g->scanning = false;
        PullLive();
        UpdateHeader();
        UpdateSelectionUi();
        OfferDiagnosis();
        return 0;
    case WM_DEEP_PROGRESS: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        g->deepStatus = *t;
        delete t;
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.header, FALSE);
        return 0;
    }
    case WM_DEEP_DONE: {
        auto* r = reinterpret_cast<std::shared_ptr<fsr::Catalog>*>(lp);
        if (g->deepWorker.joinable()) g->deepWorker.join();
        g->deepRunning = false;
        SetWindowTextW(g->deepScan, L"Tiefensuche …");
        bool cancelled = g->deepCancel;
        if (*r && !cancelled) ApplyDeepResult(*r);
        else if (cancelled) MessageBoxW(hwnd, L"Tiefensuche abgebrochen.", L"Tiefensuche", MB_ICONINFORMATION);
        else MessageBoxW(hwnd, L"Das Abbild konnte nicht gelesen werden.", L"Tiefensuche", MB_ICONWARNING);
        delete r;
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.header, FALSE);
        return 0;
    }
    case WM_UNLOCK_PROGRESS: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        g->unlockStatus = *t;
        delete t;
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.header, FALSE);
        return 0;
    }
    case WM_UNLOCK_DONE: {
        auto* r = reinterpret_cast<UnlockResult*>(lp);
        if (g->unlockWorker.joinable()) g->unlockWorker.join();
        g->unlockRunning = false;
        g->unlockStatus.clear();
        bool ok = r->ok;
        g->unlockError = ok ? L"" : L"Hinweis: " + r->why;
        if (ok) g->unlockLastInput.clear();
        delete r;
        if (PullLive()) {
            UpdateHeader();
            InvalidateRect(g->list, nullptr, FALSE);
            UpdateSelectionUi();
        }
        UpdateUnlockUi();
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.header, FALSE);
        if (!ok) {
            AskAndUnlock();  // nochmal fragen, mit Hinweis
        } else if (g->s.cat && !g->s.cat->locked.empty()) {
            // hinter dem entsperrten Laufwerk weitere BitLocker-Laufwerke gefunden – jedes hat einen eigenen Schlüssel
            MessageBoxW(hwnd,
                        (L"Entsperrt – " + FmtNum(g->s.totalFiles) + L" Dateien bisher.\n\nEs gibt noch " +
                         FmtNum(g->s.cat->locked.size()) +
                         L" gesperrte(s) BitLocker-Laufwerk(e). Jedes hat einen eigenen Wiederherstellungsschlüssel – "
                         L"bitte den mit der angezeigten Schlüssel-ID eingeben.")
                            .c_str(),
                        L"BitLocker", MB_ICONINFORMATION);
            AskAndUnlock();
        } else if (g->s.cat && g->s.cat->locked.empty()) {
            if (!g->s.cat->roots.empty()) SelectNodeInTree(g->s.cat->roots.front());
            MessageBoxW(hwnd,
                        (L"BitLocker entsperrt – " + FmtNum(g->s.totalFiles) +
                         L" Dateien gefunden.\n\nDie Dateien werden beim Anzeigen und Wiederherstellen entschlüsselt; "
                         L"das Abbild selbst bleibt verschlüsselt.")
                            .c_str(),
                        L"BitLocker", MB_ICONINFORMATION);
        }
        return 0;
    }
    case WM_RESTORE_PROGRESS: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        g->restoreDone = static_cast<int>(wp);
        g->restoreText = *t;
        delete t;
        Layout l = Compute(hwnd);
        InvalidateRect(hwnd, &l.bottom, FALSE);
        return 0;
    }
    case WM_RESTORE_DONE: {
        auto* r = reinterpret_cast<RestoreResult*>(lp);
        if (g->worker.joinable()) g->worker.join();
        g->restoring = false;
        ShowWindow(g->cancel, SW_HIDE);
        Relayout();
        UpdateSelectionUi();
        std::wstring text = r->error.empty() ? L"" : r->error + L"\n\n";
        text += FmtNum(static_cast<std::size_t>(r->ok)) + L" Dateien intakt wiederhergestellt.\n";
        if (r->damaged) text += FmtNum(static_cast<std::size_t>(r->damaged)) + L" Dateien beschädigt (Liste im Wiederherstellungsbericht).\n";
        if (r->failed) text += FmtNum(static_cast<std::size_t>(r->failed)) + L" Dateien konnten nicht geschrieben werden.\n";
        if (r->skipped)
            text += FmtNum(static_cast<std::size_t>(r->skipped)) + L" macOS-komprimierte Dateien übersprungen (meist Programmdateien).\n";
        if (g->cancelRestore) text += L"\nVom Benutzer abgebrochen.\n";
        text += L"\nZielordner jetzt öffnen?";
        if (MessageBoxW(hwnd, text.c_str(), L"Wiederherstellung beendet", MB_YESNO | MB_ICONINFORMATION) == IDYES)
            ShellExecuteW(hwnd, L"open", r->target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        delete r;
        return 0;
    }
    case WM_CLOSE:
        if (g->restoring) {
            if (MessageBoxW(hwnd, L"Die Wiederherstellung läuft noch. Abbrechen?", L"Gefundene Dateien", MB_YESNO | MB_ICONQUESTION) != IDYES)
                return 0;
            g->cancelRestore = true;
            if (g->worker.joinable()) g->worker.join();
        }
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, ID_TIMER_REFRESH);
        if (g->deepWorker.joinable()) {
            g->deepCancel = true;
            g->deepWorker.join();
        }
        if (g->unlockWorker.joinable()) g->unlockWorker.detach();  // beendet sich selbst, sobald das Fenster weg ist
        if (g->worker.joinable()) {
            g->cancelRestore = true;
            g->worker.join();
        }
        g->closing = true;
        return 0;
    case WM_NCDESTROY: {  // erst hier sind alle Unterfenster weg
        ClearThumb();
        for (HFONT f : {g->fNormal, g->fBold, g->fSmall, g->fTitle, g->fCaption}) DeleteObject(f);
        DeleteObject(g->brCard);
        Ui* old = g;
        g = nullptr;
        delete old;
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateResultsWindow(HWND owner) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof wc;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"DatenrettungErgebnis";
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        RegisterClassExW(&wc);
        registered = true;
    }
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int w = std::min<int>(S(1280), work.right - work.left), h = std::min<int>(S(820), work.bottom - work.top);
    int x = work.left + ((work.right - work.left) - w) / 2, y = work.top + ((work.bottom - work.top) - h) / 2;
    return CreateWindowExW(0, L"DatenrettungErgebnis", L"Gefundene Dateien – Datenrettung",
                           WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr),
                           reinterpret_cast<LPVOID>(owner));
}

bool PrepareWindow(HWND owner, std::shared_ptr<job::LiveState> live) {
    if (g && g->hwnd) {
        if (g->s.live == live) {
            ShowWindow(g->hwnd, SW_SHOWNORMAL);
            SetForegroundWindow(g->hwnd);
            return false;
        }
        if (g->restoring) {
            MessageBoxW(g->hwnd, L"Bitte zuerst die laufende Wiederherstellung abwarten.", L"Gefundene Dateien", MB_ICONINFORMATION);
            return false;
        }
        DestroyWindow(g->hwnd);
    }
    g = new Ui();
    HDC dc = GetDC(nullptr);
    g->dpi = GetDeviceCaps(dc, LOGPIXELSX);
    ReleaseDC(nullptr, dc);
    g->s.live = live;
    HWND h = CreateResultsWindow(owner);
    if (!h) {
        delete g;
        g = nullptr;
        return false;
    }
    return true;
}

}  // namespace

void ShowLive(HWND owner, std::shared_ptr<job::LiveState> live) {
    if (!PrepareWindow(owner, live)) return;
    PullLive();
    UpdateHeader();
    UpdateSelectionUi();
    ShowWindow(g->hwnd, SW_SHOW);
    OfferDiagnosis();
}

void OpenImageFile(HWND owner, const std::wstring& path) {
    auto live = std::make_shared<job::LiveState>();
    // Fortschrittskarte daneben? Dann sind die dort fehlenden Bereiche unlesbar.
    std::wstring mapPath = path + L".rettung-map";
    HANDLE mh = CreateFileW(ToLongPath(mapPath).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    i64 size = 0;
    if (mh != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER sz{};
        GetFileSizeEx(mh, &sz);
        std::string txt(static_cast<size_t>(std::min<LONGLONG>(sz.QuadPart, 64 << 20)), '\0');
        DWORD rd = 0;
        if (!txt.empty()) ReadFile(mh, &txt[0], static_cast<DWORD>(txt.size()), &rd, nullptr);
        CloseHandle(mh);
        rescue::RangeMap m;
        if (rescue::RangeMap::parse(txt, size, m)) live->missing = m;
    }
    live->imagePath = path;
    live->finished = true;
    live->complete = true;
    live->bad = live->missing;
    if (size <= 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(ToLongPath(path).c_str(), GetFileExInfoStandard, &fad))
            size = (static_cast<i64>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    }
    live->diskSize = size;
    if (!PrepareWindow(owner, live)) return;
    g->imageOnly = true;
    g->scanning = true;
    g->scanStatus = L"Analysiere Abbild …";
    UpdateHeader();
    ShowWindow(g->hwnd, SW_SHOW);
    HWND hwnd = g->hwnd;
    std::thread([hwnd, live, path, size] {
        fsr::FileSource src;
        auto cat = std::make_shared<fsr::Catalog>();
        rescue::RangeMap missing;
        {
            std::lock_guard<std::mutex> lock(live->mu);
            missing = live->missing;
        }
        if (src.open(path)) {
            src.setMissing(&missing);
            if (size > 0) src.setSize(size);
            ULONGLONG last = 0;
            fsr::ScanDisk(src, *cat, [&](const std::string&, std::size_t found) {
                ULONGLONG now = GetTickCount64();
                if (now - last > 200) {
                    last = now;
                    auto* t = new std::wstring(L"Analysiere Abbild … " + FmtNum(found) + L" Dateien gefunden");
                    if (!IsWindow(hwnd) || !PostMessageW(hwnd, WM_SCAN_PROGRESS, 0, reinterpret_cast<LPARAM>(t))) delete t;
                }
                return IsWindow(hwnd) != FALSE;
            });
        }
        {
            std::lock_guard<std::mutex> lock(live->mu);
            live->catalog = cat;
            ++live->version;
        }
        if (IsWindow(hwnd)) PostMessageW(hwnd, WM_SCAN_DONE, 0, 0);
    }).detach();
}

int RestoreAllCli(const std::wstring& image, const std::wstring& target, bool withDeleted) {
    fsr::FileSource src;
    if (!src.open(image)) return -1;
    auto cat = std::make_shared<fsr::Catalog>();
    fsr::ScanDisk(src, *cat, nullptr);
    RestoreJob job;
    job.cat = cat;
    job.image = image;
    job.target = target;
    for (std::size_t i = 0; i < cat->nodes.size(); ++i) {
        const Node& n = cat->nodes[i];
        if (n.isDir() || (n.flags & fsr::NodeDetached)) continue;
        bool del = false;
        for (std::int32_t p = static_cast<std::int32_t>(i); p >= 0; p = cat->nodes[static_cast<std::size_t>(p)].parent)
            if (cat->nodes[static_cast<std::size_t>(p)].flags & fsr::NodeDeleted) del = true;
        if (del && !withDeleted) continue;
        job.nodes.push_back(static_cast<std::int32_t>(i));
    }
    std::atomic<bool> cancel{false};
    RestoreResult res;
    DoRestore(job, cancel, [](int, const std::wstring&) {}, res);
    return res.ok + res.damaged;
}

int ExplorerRestoreCli(const std::wstring& source, const std::wstring& cache, const std::wstring& target, bool withDeleted) {
    auto live = std::make_shared<job::LiveState>();
    live->exploreOnly = true;
    job::JobConfig cfg;
    cfg.src = source;
    cfg.dst = cache;
    cfg.treatAsDevice = true;
    cfg.exploreOnly = true;
    cfg.live = live;
    job::JobCallbacks cb;
    cb.log = [](const std::wstring& l) { std::printf("%s\n", WideToUtf8(l).c_str()); std::fflush(stdout); };
    cb.autoPaused = [](const std::wstring&) { job::g_cancel = true; };
    job::g_cancel = false;
    job::g_paused = false;
    std::thread worker([&] { job::Run(cfg, cb); });
    std::shared_ptr<const fsr::Catalog> cat;
    for (int i = 0; i < 1200 && !cat; ++i) {
        {
            std::lock_guard<std::mutex> lock(live->mu);
            cat = live->catalog;
            if (live->finished) break;
        }
        if (!cat) Sleep(100);
    }
    int result = -1;
    if (cat) {
        RestoreJob rj;
        rj.cat = cat;
        rj.live = live;
        for (std::size_t i = 0; i < cat->nodes.size(); ++i) {
            const Node& n = cat->nodes[i];
            if (n.isDir() || (n.flags & fsr::NodeDetached)) continue;
            bool del = false;
            for (std::int32_t p = static_cast<std::int32_t>(i); p >= 0; p = cat->nodes[static_cast<std::size_t>(p)].parent)
                if (cat->nodes[static_cast<std::size_t>(p)].flags & fsr::NodeDeleted) del = true;
            if (del && !withDeleted) continue;
            rj.nodes.push_back(static_cast<std::int32_t>(i));
        }
        std::vector<std::pair<i64, i64>> ranges;
        for (std::int32_t i : rj.nodes) {
            fsr::AppendReadRanges(cat->nodes[static_cast<std::size_t>(i)], ranges);
        }
        {
            std::lock_guard<std::mutex> lock(live->mu);
            live->priority.insert(live->priority.end(), ranges.begin(), ranges.end());
            rj.waitSeq = ++live->prioSeq;
            rj.image = live->imagePath;
            rj.diskSize = live->diskSize;
            rj.missing = live->missing;
            rj.bad = live->bad;
        }
        rj.waitForPending = true;
        rj.target = target;
        std::atomic<bool> cancel{false};
        RestoreResult res;
        DoRestore(rj, cancel, [](int, const std::wstring&) {}, res);
        std::printf("# Explorer-Wiederherstellung: %d intakt, %d beschaedigt, %d Fehler\n", res.ok, res.damaged, res.failed);
        result = res.ok + res.damaged;
    } else {
        std::printf("# Keine Dateiliste erhalten\n");
    }
    job::g_cancel = true;
    worker.join();
    return result;
}

bool PreTranslate(MSG* m) {
    if (!g || !g->hwnd || !IsWindow(g->hwnd)) return false;
    if (m->hwnd != g->hwnd && !IsChild(g->hwnd, m->hwnd)) return false;
    // Leertaste/Pfeiltasten in Liste und Baum nicht als Dialognavigation behandeln
    if (m->message == WM_KEYDOWN && (m->hwnd == g->list || m->hwnd == g->tree)) return false;
    return IsDialogMessageW(g->hwnd, m) != FALSE;
}

}  // namespace results
