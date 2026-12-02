// ============================================================================
//  xfiler.cpp  -  Dual-pane file manager for Windows
//  Pure Win32 + C++17.  No MFC / Qt / .NET / iostream.
//
//  Layout:  [ Folder tree ] | [ Pane A (drive 1) ] | [ Pane B (drive 2) ]
//
//  Memory / speed design:
//   * File lists are VIRTUAL (LVS_OWNERDATA): the control stores nothing,
//     we keep one compact 32-byte Entry per file + one shared name pool.
//   * Icons are fetched lazily, only for rows that are actually painted.
//   * Folder tree is lazy: children are read on expand and freed on collapse.
//   * Directory enumeration uses FindExInfoBasic + LARGE_FETCH (fast path).
//   * Zero polling: change notifications + MsgWaitForMultipleObjectsEx,
//     CPU stays at 0% when idle.
//   * Working set is trimmed on minimize / after idle.
// ============================================================================
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#ifndef WINVER
#define WINVER 0x0A00
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <uxtheme.h>
#include <cwchar>
#include <cwctype>
#include <vector>
#include <string>
#include <algorithm>

#ifdef _MSC_VER
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

typedef std::wstring ws;

#define F_DIR FILE_ATTRIBUTE_DIRECTORY
#define F_UP  0x80000000u            // private flag: the ".." row
#ifndef SORT_DIGITSASNUMBERS
#define SORT_DIGITSASNUMBERS 0x00000008
#endif
#define WM_REFRESHPANE (WM_APP + 1)
#define XF_EFFECT_COPY 1
#define XF_EFFECT_MOVE 2

enum {
    ID_TREE = 100, ID_LIST0, ID_LIST1, ID_DRV0, ID_DRV1, ID_PATH0, ID_PATH1, ID_STATUS
};
enum {
    IDM_OPEN = 200, IDM_EXPLORER, IDM_COPYTO, IDM_MOVETO, IDM_CUT, IDM_COPY, IDM_PASTE,
    IDM_DELETE, IDM_RENAME, IDM_NEWFOLDER, IDM_NEWFILE, IDM_PROPS, IDM_COPYPATH,
    IDM_COPYNAME, IDM_SHELLMENU, IDM_REFRESH, IDM_SELALL, IDM_INVERT, IDM_SWAP,
    IDM_MIRROR, IDM_HIDDEN, IDM_CMD, IDM_EXIT, IDM_ABOUT
};
enum { TM_REFRESH0 = 1, TM_REFRESH1 = 2, TM_STATUS = 10, TM_TRIM = 11 };

// ---------------------------------------------------------------- data model
struct Entry {                       // 32 bytes per file
    UINT64   size;
    FILETIME ft;
    DWORD    attr;
    UINT32   off;                    // offset of name inside Pane::pool
    int      icon;                   // -1 = not fetched yet
};

struct Pane {
    HWND list = nullptr, drv = nullptr, path = nullptr;
    ws   dir;
    std::vector<Entry>   ents;
    std::vector<wchar_t> pool;
    HANDLE chg = INVALID_HANDLE_VALUE;
    int  sortCol = 0;
    bool sortAsc = true;
    bool editing = false, dirty = false, pending = false;
    ws   pendingSel;
    ws   lastDir[26];
    ws   freeText;
    UINT nDirs = 0, nFiles = 0;
};

static Pane g_p[2];
static int  g_act = 0;
static HWND g_main, g_tree, g_status;
static HFONT g_font;
static HBRUSH g_brActive;
static HACCEL g_accel;
static HIMAGELIST g_himl;
static int  g_icoFolder, g_icoFolderOpen, g_icoFixed, g_icoRemove, g_icoNet, g_icoCd, g_icoRoot;
static int  g_dpi = 96;
static int  g_treeW = 220;
static double g_ratio = 0.5;
static int  g_sx[2];
static int  g_split = 0;
static bool g_syncing = false, g_showHidden = false;
static bool g_dragging = false; static int g_dragFrom = 0;
static bool g_coInit = false;
static POINT g_ctxPt;
static DWORD g_lastErr = 0;
static ws   g_startDir[2];
static WINDOWPLACEMENT g_wp; static bool g_haveWp = false;
static IContextMenu2* g_cm2 = nullptr;

static int  Sc(int v) { return MulDiv(v, g_dpi, 96); }
static Pane& P() { return g_p[g_act]; }
static Pane& O() { return g_p[1 - g_act]; }
static inline const wchar_t* Nm(const Pane& p, const Entry& e) { return p.pool.data() + e.off; }

static bool NavigateTo(int pi, const ws& dir, const wchar_t* sel = nullptr, bool syncTree = true);
static void RefreshPane(int pi);
static void SetActive(int pi);
static void SelectTreePath(const ws& path);
static void UpdateStatus();
static void Layout();

// ------------------------------------------------------------- path helpers
static ws Join(const ws& d, const wchar_t* n) {
    ws r = d;
    if (!r.empty() && r.back() != L'\\') r += L'\\';
    r += n;
    return r;
}
static ws NormDir(ws d) {
    while (d.size() > 3 && d.back() == L'\\') d.pop_back();
    if (d.size() == 2 && d[1] == L':') d += L'\\';
    return d;
}
static bool ParentDir(const ws& d, ws& parent, ws* leaf) {
    if (d.empty() || PathIsRootW(d.c_str())) return false;
    size_t pos = d.rfind(L'\\');
    if (pos == ws::npos) return false;
    parent = d.substr(0, pos);
    if (leaf) *leaf = d.substr(pos + 1);
    if (parent.size() == 2 && parent[1] == L':') parent += L'\\';
    return !parent.empty();
}
static int CmpName(const wchar_t* a, const wchar_t* b) {
    return CompareStringEx(LOCALE_NAME_INVARIANT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS,
                           a, -1, b, -1, nullptr, nullptr, 0) - 2;
}
static int FindByName(const Pane& p, const wchar_t* name) {
    for (size_t i = 0; i < p.ents.size(); ++i)
        if (wcscmp(Nm(p, p.ents[i]), name) == 0) return (int)i;
    return -1;
}

// --------------------------------------------------------------- directory
static void SortPane(Pane& p) {
    const wchar_t* base = p.pool.data();
    int col = p.sortCol; bool asc = p.sortAsc;
    std::sort(p.ents.begin(), p.ents.end(), [=](const Entry& a, const Entry& b) {
        bool ua = (a.attr & F_UP) != 0, ub = (b.attr & F_UP) != 0;
        if (ua || ub) return ua && !ub;
        bool da = (a.attr & F_DIR) != 0, db = (b.attr & F_DIR) != 0;
        if (da != db) return da;                       // folders first, always
        const wchar_t* na = base + a.off; const wchar_t* nb = base + b.off;
        int r = 0;
        if (col == 0)      r = CmpName(na, nb);
        else if (col == 1) { if (!da) r = (a.size < b.size) ? -1 : (a.size > b.size) ? 1 : 0; }
        else if (col == 2) r = CompareFileTime(&a.ft, &b.ft);
        if (r != 0) return asc ? r < 0 : r > 0;
        if (col != 0) return CmpName(na, nb) < 0;
        return false;
    });
}

static bool LoadDir(Pane& p, const ws& dirIn) {
    ws dir = NormDir(dirIn);
    ws pat = Join(dir, L"*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        if (e != ERROR_FILE_NOT_FOUND) { g_lastErr = e; return false; }   // else: empty folder
    }
    std::vector<Entry>().swap(p.ents);
    std::vector<wchar_t>().swap(p.pool);
    p.ents.reserve(512); p.pool.reserve(8192);
    p.nDirs = p.nFiles = 0;

    if (!PathIsRootW(dir.c_str())) {
        Entry e = {}; e.attr = F_DIR | F_UP; e.icon = -1; e.off = (UINT32)p.pool.size();
        p.pool.push_back(L'.'); p.pool.push_back(L'.'); p.pool.push_back(0);
        p.ents.push_back(e);
    }
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t* n = fd.cFileName;
            if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
            if (!g_showHidden && (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) continue;
            Entry e;
            e.size = ((UINT64)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            e.ft = fd.ftLastWriteTime; e.attr = fd.dwFileAttributes; e.icon = -1;
            e.off = (UINT32)p.pool.size();
            size_t l = wcslen(n) + 1;
            p.pool.insert(p.pool.end(), n, n + l);
            p.ents.push_back(e);
            if (e.attr & F_DIR) ++p.nDirs; else ++p.nFiles;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (p.ents.capacity() > p.ents.size() + p.ents.size() / 4 + 64) p.ents.shrink_to_fit();
    if (p.pool.capacity() > p.pool.size() + p.pool.size() / 4 + 256) p.pool.shrink_to_fit();

    p.dir = dir;
    SortPane(p);

    ULARGE_INTEGER fb, tb, tf; wchar_t buf[40];
    if (GetDiskFreeSpaceExW(dir.c_str(), &fb, &tb, &tf)) {
        StrFormatByteSizeW((LONGLONG)fb.QuadPart, buf, 40); p.freeText = buf;
    } else p.freeText.clear();
    return true;
}

static void ResetWatch(Pane& p) {
    if (p.chg != INVALID_HANDLE_VALUE) { FindCloseChangeNotification(p.chg); p.chg = INVALID_HANDLE_VALUE; }
    p.chg = FindFirstChangeNotificationW(p.dir.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_ATTRIBUTES);
}

// ---------------------------------------------------------------- list view
static void SelectOnly(Pane& p, int idx) {
    if (p.ents.empty() || idx < 0 || idx >= (int)p.ents.size()) return;
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_SetItemState(p.list, idx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    ListView_EnsureVisible(p.list, idx, FALSE);
}

static void UpdateSortArrows(Pane& p) {
    HWND hd = ListView_GetHeader(p.list);
    for (int i = 0; i < 3; ++i) {
        HDITEMW h = {}; h.mask = HDI_FORMAT;
        Header_GetItem(hd, i, &h);
        h.fmt &= ~(HDF_SORTUP | HDF_SORTDOWN);
        if (i == p.sortCol) h.fmt |= p.sortAsc ? HDF_SORTUP : HDF_SORTDOWN;
        Header_SetItem(hd, i, &h);
    }
}

static void ApplyList(Pane& p, const wchar_t* sel) {
    SendMessage(p.list, WM_SETREDRAW, FALSE, 0);
    ListView_SetItemCountEx(p.list, 0, 0);
    ListView_SetItemCountEx(p.list, (int)p.ents.size(), LVSICF_NOINVALIDATEALL);
    int idx = 0;
    if (sel) { int f = FindByName(p, sel); if (f >= 0) idx = f; }
    SelectOnly(p, idx);
    SendMessage(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, FALSE);
    UpdateSortArrows(p);
}

static void SortKeepSel(Pane& p) {
    std::vector<UINT32> sel; UINT32 foc = (UINT32)-1;
    int n = (int)p.ents.size(), k = -1;
    while ((k = ListView_GetNextItem(p.list, k, LVNI_SELECTED)) >= 0 && k < n) sel.push_back(p.ents[k].off);
    int f = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED);
    if (f >= 0 && f < n) foc = p.ents[f].off;
    std::sort(sel.begin(), sel.end());
    SortPane(p);
    SendMessage(p.list, WM_SETREDRAW, FALSE, 0);
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    int fi = -1;
    for (int i = 0; i < n; ++i) {
        if (!sel.empty() && std::binary_search(sel.begin(), sel.end(), p.ents[i].off))
            ListView_SetItemState(p.list, i, LVIS_SELECTED, LVIS_SELECTED);
        if (p.ents[i].off == foc) fi = i;
    }
    if (fi >= 0) { ListView_SetItemState(p.list, fi, LVIS_FOCUSED, LVIS_FOCUSED); ListView_EnsureVisible(p.list, fi, FALSE); }
    SendMessage(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, FALSE);
    UpdateSortArrows(p);
}

static void FmtDate(const FILETIME& ft, wchar_t* out) {
    FILETIME l; SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&ft, &l) || !FileTimeToSystemTime(&l, &st)) { out[0] = 0; return; }
    wsprintfW(out, L"%04d-%02d-%02d %02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
}

static int IconFor(const Pane& p, const Entry& e) {
    if (e.attr & F_DIR) return g_icoFolder;
    SHFILEINFOW fi;
    if (SHGetFileInfoW(Nm(p, e), FILE_ATTRIBUTE_NORMAL, &fi, sizeof fi,
                       SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES)) return fi.iIcon;
    return 0;
}

static void OnGetDispInfo(int pi, NMLVDISPINFOW* di) {
    Pane& p = g_p[pi];
    int i = di->item.iItem;
    if (i < 0 || i >= (int)p.ents.size()) return;
    Entry& e = p.ents[i];
    if (di->item.mask & LVIF_TEXT) {
        wchar_t* t = di->item.pszText; int n = di->item.cchTextMax;
        switch (di->item.iSubItem) {
        case 0: lstrcpynW(t, Nm(p, e), n); break;
        case 1:
            if (e.attr & F_UP) t[0] = 0;
            else if (e.attr & F_DIR) lstrcpynW(t, L"<DIR>", n);
            else { wchar_t b[32]; StrFormatByteSizeW((LONGLONG)e.size, b, 32); lstrcpynW(t, b, n); }
            break;
        case 2:
            if (e.attr & F_UP) t[0] = 0;
            else { wchar_t b[40]; FmtDate(e.ft, b); lstrcpynW(t, b, n); }
            break;
        case 3: {
            wchar_t b[8]; int k = 0;
            if (!(e.attr & F_UP)) {
                if (e.attr & FILE_ATTRIBUTE_READONLY) b[k++] = L'R';
                if (e.attr & FILE_ATTRIBUTE_HIDDEN)   b[k++] = L'H';
                if (e.attr & FILE_ATTRIBUTE_SYSTEM)   b[k++] = L'S';
                if (e.attr & FILE_ATTRIBUTE_ARCHIVE)  b[k++] = L'A';
            }
            b[k] = 0; lstrcpynW(t, b, n);
        } break;
        }
    }
    if (di->item.mask & LVIF_IMAGE) {
        if (e.icon < 0) e.icon = IconFor(p, e);
        di->item.iImage = e.icon;
    }
}

// ------------------------------------------------------------------ drives
static void SyncDriveCombo(Pane& p) {
    int want = -1;
    if (p.dir.size() >= 2 && p.dir[1] == L':') want = (int)(towupper(p.dir[0]) - L'A');
    int cnt = ComboBox_GetCount(p.drv), sel = -1;
    for (int i = 0; i < cnt; ++i) if ((int)ComboBox_GetItemData(p.drv, i) == want) { sel = i; break; }
    ComboBox_SetCurSel(p.drv, sel);
}
static void FillDrives() {
    DWORD m = GetLogicalDrives();
    for (int pi = 0; pi < 2; ++pi) {
        Pane& p = g_p[pi];
        ComboBox_ResetContent(p.drv);
        for (int i = 0; i < 26; ++i) if (m & (1u << i)) {
            wchar_t t[3] = { (wchar_t)(L'A' + i), L':', 0 };
            int ix = ComboBox_AddString(p.drv, t);
            ComboBox_SetItemData(p.drv, ix, i);
        }
        SyncDriveCombo(p);
    }
}

// -------------------------------------------------------------------- tree
static HTREEITEM TreeAdd(HTREEITEM parent, const wchar_t* text, int img, int simg, bool kids) {
    TVINSERTSTRUCTW is = {};
    is.hParent = parent; is.hInsertAfter = TVI_LAST;
    is.item.mask = TVIF_TEXT | TVIF_IMAGE | TVIF_SELECTEDIMAGE | TVIF_CHILDREN | TVIF_PARAM;
    is.item.pszText = (LPWSTR)text; is.item.iImage = img; is.item.iSelectedImage = simg;
    is.item.cChildren = kids ? 1 : 0; is.item.lParam = 0;
    return TreeView_InsertItem(g_tree, &is);
}
static ws TreePath(HTREEITEM h) {
    std::vector<ws> parts;
    while (h) {
        HTREEITEM par = TreeView_GetParent(g_tree, h);
        if (!par) break;                                  // root = "This PC"
        wchar_t buf[MAX_PATH]; TVITEMW tv = {};
        tv.mask = TVIF_TEXT | TVIF_HANDLE; tv.hItem = h; tv.pszText = buf; tv.cchTextMax = MAX_PATH;
        TreeView_GetItem(g_tree, &tv);
        parts.push_back(buf); h = par;
    }
    if (parts.empty()) return ws();
    ws r = parts.back();
    for (int i = (int)parts.size() - 2; i >= 0; --i) r = Join(r, parts[i].c_str());
    return r;
}
static void TreeSetFlags(HTREEITEM h, LPARAM populated, int kids) {
    TVITEMW tv = {}; tv.mask = TVIF_HANDLE | TVIF_PARAM | TVIF_CHILDREN; tv.hItem = h;
    tv.lParam = populated; tv.cChildren = kids;
    TreeView_SetItem(g_tree, &tv);
}
static void TreeFreeChildren(HTREEITEM h) {
    for (HTREEITEM c; (c = TreeView_GetChild(g_tree, h)) != nullptr;) TreeView_DeleteItem(g_tree, c);
}
static void TreeFill(HTREEITEM h) {
    TreeFreeChildren(h);
    ws dir = TreePath(h);
    std::vector<ws> names;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileExW(Join(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & F_DIR)) continue;
            const wchar_t* n = fd.cFileName;
            if (n[0] == L'.' && (n[1] == 0 || (n[1] == L'.' && n[2] == 0))) continue;
            if (!g_showHidden && (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) continue;
            names.push_back(n);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    std::sort(names.begin(), names.end(), [](const ws& a, const ws& b) { return CmpName(a.c_str(), b.c_str()) < 0; });
    SendMessage(g_tree, WM_SETREDRAW, FALSE, 0);
    for (auto& n : names) TreeAdd(h, n.c_str(), g_icoFolder, g_icoFolderOpen, true);
    SendMessage(g_tree, WM_SETREDRAW, TRUE, 0);
    TreeSetFlags(h, 1, names.empty() ? 0 : 1);
}
static HTREEITEM FindChild(HTREEITEM parent, const wchar_t* text) {
    for (HTREEITEM c = TreeView_GetChild(g_tree, parent); c; c = TreeView_GetNextSibling(g_tree, c)) {
        wchar_t buf[MAX_PATH]; TVITEMW tv = {};
        tv.mask = TVIF_TEXT | TVIF_HANDLE; tv.hItem = c; tv.pszText = buf; tv.cchTextMax = MAX_PATH;
        TreeView_GetItem(g_tree, &tv);
        if (lstrcmpiW(buf, text) == 0) return c;
    }
    return nullptr;
}
static void SelectTreePath(const ws& path) {
    if (path.size() < 3 || path[1] != L':') return;      // UNC paths are not mirrored in the tree
    g_syncing = true;
    HTREEITEM root = TreeView_GetRoot(g_tree);
    HTREEITEM cur = root ? FindChild(root, path.substr(0, 3).c_str()) : nullptr;
    if (cur) {
        size_t pos = 3;
        while (cur && pos < path.size()) {
            size_t e = path.find(L'\\', pos);
            ws comp = path.substr(pos, e == ws::npos ? ws::npos : e - pos);
            pos = (e == ws::npos) ? path.size() : e + 1;
            if (comp.empty()) continue;
            TreeView_Expand(g_tree, cur, TVE_EXPAND);
            HTREEITEM nx = FindChild(cur, comp.c_str());
            if (!nx) break;
            cur = nx;
        }
        TreeView_SelectItem(g_tree, cur);
        TreeView_EnsureVisible(g_tree, cur);
    }
    g_syncing = false;
}
static void RebuildTree() {
    g_syncing = true;
    SendMessage(g_tree, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(g_tree);
    HTREEITEM root = TreeAdd(nullptr, L"This PC", g_icoRoot, g_icoRoot, true);
    DWORD m = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) if (m & (1u << i)) {
        wchar_t t[4] = { (wchar_t)(L'A' + i), L':', L'\\', 0 };
        int ic = g_icoFixed;
        switch (GetDriveTypeW(t)) {
        case DRIVE_REMOVABLE: ic = g_icoRemove; break;
        case DRIVE_REMOTE:    ic = g_icoNet;    break;
        case DRIVE_CDROM:     ic = g_icoCd;     break;
        }
        TreeAdd(root, t, ic, ic, true);
    }
    TreeSetFlags(root, 1, 1);
    TreeView_Expand(g_tree, root, TVE_EXPAND);
    SendMessage(g_tree, WM_SETREDRAW, TRUE, 0);
    g_syncing = false;
    SelectTreePath(P().dir);
}

// ------------------------------------------------------------- navigation
static bool NavigateTo(int pi, const ws& dir, const wchar_t* sel, bool syncTree) {
    Pane& p = g_p[pi];
    ws old = p.dir, t = NormDir(dir);
    if (!LoadDir(p, t)) {
        MessageBeep(MB_ICONEXCLAMATION);
        wchar_t b[MAX_PATH + 64];
        wsprintfW(b, L"Cannot open: %s  (error %lu)", t.c_str(), g_lastErr);
        SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)b);
        SetWindowTextW(p.path, p.dir.c_str()); SyncDriveCombo(p);
        return false;
    }
    if (old != p.dir) ResetWatch(p);
    p.pendingSel.clear();
    ApplyList(p, sel);
    SetWindowTextW(p.path, p.dir.c_str());
    SyncDriveCombo(p);
    if (syncTree && pi == g_act) SelectTreePath(p.dir);
    UpdateStatus();
    SetTimer(g_main, TM_TRIM, 5000, nullptr);
    return true;
}
static void GoUp(int pi) {
    ws par, leaf;
    if (ParentDir(g_p[pi].dir, par, &leaf)) NavigateTo(pi, par, leaf.c_str());
}
static void RefreshPane(int pi) {
    Pane& p = g_p[pi];
    if (!p.list) return;
    if (p.editing) { p.dirty = true; return; }
    p.dirty = false;
    int n0 = (int)p.ents.size();
    std::vector<ws> sel; ws foc;
    int f = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED);
    if (f >= 0 && f < n0) foc = Nm(p, p.ents[f]);
    { int k = -1, c = 0;
      while (c < 20000 && (k = ListView_GetNextItem(p.list, k, LVNI_SELECTED)) >= 0) {
          if (k < n0) sel.push_back(Nm(p, p.ents[k]));
          ++c;
      } }
    std::sort(sel.begin(), sel.end());
    int top = ListView_GetTopIndex(p.list);

    ws d = p.dir; bool moved = false;
    while (!LoadDir(p, d)) { ws par; if (!ParentDir(d, par, nullptr)) return; d = par; moved = true; }
    if (moved) { ResetWatch(p); SetWindowTextW(p.path, p.dir.c_str()); SyncDriveCombo(p); }

    SendMessage(p.list, WM_SETREDRAW, FALSE, 0);
    ListView_SetItemCountEx(p.list, 0, 0);
    int n = (int)p.ents.size();
    ListView_SetItemCountEx(p.list, n, LVSICF_NOINVALIDATEALL);
    if (n > 0) {
        RECT r;
        if (top > 0 && ListView_GetItemRect(p.list, 0, &r, LVIR_BOUNDS))
            ListView_Scroll(p.list, 0, top * (r.bottom - r.top));
        int focIdx = -1, selIdx = -1;
        for (int i = 0; i < n; ++i) {
            const wchar_t* nm = Nm(p, p.ents[i]);
            if (!p.pendingSel.empty()) { if (wcscmp(nm, p.pendingSel.c_str()) == 0) selIdx = i; }
            else if (!sel.empty() && std::binary_search(sel.begin(), sel.end(), nm))
                ListView_SetItemState(p.list, i, LVIS_SELECTED, LVIS_SELECTED);
            if (!foc.empty() && wcscmp(nm, foc.c_str()) == 0) focIdx = i;
        }
        if (selIdx >= 0) SelectOnly(p, selIdx);
        else if (focIdx >= 0) ListView_SetItemState(p.list, focIdx, LVIS_FOCUSED, LVIS_FOCUSED);
    }
    p.pendingSel.clear();
    SendMessage(p.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(p.list, nullptr, FALSE);
    UpdateStatus();
}

// ------------------------------------------------------------ status line
static void UpdateStatus() {
    Pane& p = P();
    UINT64 tot = 0; int sel = 0, n = (int)p.ents.size(), k = -1;
    while ((k = ListView_GetNextItem(p.list, k, LVNI_SELECTED)) >= 0 && k < n) {
        const Entry& e = p.ents[k];
        if (e.attr & F_UP) continue;
        ++sel; if (!(e.attr & F_DIR)) tot += e.size;
    }
    wchar_t a[40], buf[256];
    StrFormatByteSizeW((LONGLONG)tot, a, 40);
    wsprintfW(buf, L" [%s]   %u folders, %u files   |   selected: %d (%s)   |   free: %s",
              g_act == 0 ? L"A" : L"B", p.nDirs, p.nFiles, sel, a,
              p.freeText.empty() ? L"-" : p.freeText.c_str());
    SendMessageW(g_status, SB_SETTEXTW, 0, (LPARAM)buf);
}
static void SetActive(int pi) {
    if (g_act == pi) return;
    int old = g_act; g_act = pi;
    InvalidateRect(g_p[old].path, nullptr, TRUE);
    InvalidateRect(g_p[pi].path, nullptr, TRUE);
    SelectTreePath(g_p[pi].dir);
    UpdateStatus();
}

// ------------------------------------------------------- selection & clipboard
static void GetSelected(Pane& p, std::vector<ws>& out) {
    int n = (int)p.ents.size(), k = -1;
    while ((k = ListView_GetNextItem(p.list, k, LVNI_SELECTED)) >= 0 && k < n) {
        const Entry& e = p.ents[k];
        if (e.attr & F_UP) continue;
        out.push_back(Join(p.dir, Nm(p, e)));
    }
}
static bool FocusIsList() { HWND f = GetFocus(); return f == g_p[0].list || f == g_p[1].list; }

static void SetClipFiles(const std::vector<ws>& v, bool cut) {
    size_t chars = 1; for (auto& s : v) chars += s.size() + 1;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + chars * sizeof(wchar_t));
    if (!g) return;
    DROPFILES* df = (DROPFILES*)GlobalLock(g);
    df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
    wchar_t* d = (wchar_t*)((BYTE*)df + sizeof(DROPFILES));
    for (auto& s : v) { memcpy(d, s.c_str(), (s.size() + 1) * sizeof(wchar_t)); d += s.size() + 1; }
    GlobalUnlock(g);
    HGLOBAL g2 = GlobalAlloc(GMEM_MOVEABLE, sizeof(DWORD));
    if (g2) { *(DWORD*)GlobalLock(g2) = cut ? XF_EFFECT_MOVE : XF_EFFECT_COPY; GlobalUnlock(g2); }
    if (OpenClipboard(g_main)) {
        EmptyClipboard();
        SetClipboardData(CF_HDROP, g);
        if (g2) SetClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"), g2);
        CloseClipboard();
    } else { GlobalFree(g); if (g2) GlobalFree(g2); }
}
static void SetClipText(const ws& s) {
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (!g) return;
    memcpy(GlobalLock(g), s.c_str(), (s.size() + 1) * sizeof(wchar_t)); GlobalUnlock(g);
    if (OpenClipboard(g_main)) { EmptyClipboard(); SetClipboardData(CF_UNICODETEXT, g); CloseClipboard(); }
    else GlobalFree(g);
}

static void DoFileOp(UINT fn, const std::vector<ws>& src, const ws& dest, FILEOP_FLAGS fl) {
    if (src.empty()) return;
    ws from; for (auto& s : src) { from += s; from.push_back(L'\0'); }
    ws to = dest; to.push_back(L'\0');
    SHFILEOPSTRUCTW op = {};
    op.hwnd = g_main; op.wFunc = fn; op.pFrom = from.c_str();
    op.pTo = (fn == FO_DELETE) ? nullptr : to.c_str(); op.fFlags = fl;
    SHFileOperationW(&op);
    RefreshPane(0); RefreshPane(1);
}
static void DoClip(bool cut) {
    std::vector<ws> v; GetSelected(P(), v);
    if (!v.empty()) SetClipFiles(v, cut);
}
static void DoPaste() {
    std::vector<ws> v; bool move = false;
    if (!OpenClipboard(g_main)) return;
    HANDLE h = GetClipboardData(CF_HDROP);
    if (h) {
        HDROP hd = (HDROP)h;
        UINT n = DragQueryFileW(hd, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < n; ++i) {
            UINT len = DragQueryFileW(hd, i, nullptr, 0);
            ws s(len, L'\0'); DragQueryFileW(hd, i, &s[0], len + 1);
            v.push_back(s);
        }
        HANDLE e = GetClipboardData(RegisterClipboardFormatW(L"Preferred DropEffect"));
        if (e) { DWORD* pe = (DWORD*)GlobalLock(e); if (pe) { move = (*pe & XF_EFFECT_MOVE) != 0; GlobalUnlock(e); } }
    }
    CloseClipboard();
    if (v.empty()) return;
    ws par; ParentDir(v[0], par, nullptr);
    bool same = (lstrcmpiW(par.c_str(), P().dir.c_str()) == 0);
    if (move && same) return;
    DoFileOp(move ? FO_MOVE : FO_COPY, v, P().dir, same ? FOF_RENAMEONCOLLISION : 0);
    if (move && OpenClipboard(g_main)) { EmptyClipboard(); CloseClipboard(); }
}
static void DoDelete(bool recycle) {
    std::vector<ws> v; GetSelected(P(), v);
    DoFileOp(FO_DELETE, v, ws(), recycle ? FOF_ALLOWUNDO : 0);
}
static void DoCopyMove(bool move) {
    std::vector<ws> v; GetSelected(P(), v);
    if (v.empty()) return;
    bool same = lstrcmpiW(P().dir.c_str(), O().dir.c_str()) == 0;
    if (same && move) return;
    DoFileOp(move ? FO_MOVE : FO_COPY, v, O().dir, same ? FOF_RENAMEONCOLLISION : 0);
}
static void CreateNew(bool folder) {
    Pane& p = P();
    ws base = Join(p.dir, folder ? L"New folder" : L"New text file");
    ws ext = folder ? L"" : L".txt";
    ws cand = base + ext;
    for (int n = 2; PathFileExistsW(cand.c_str()) && n < 1000; ++n)
        cand = base + L" (" + std::to_wstring(n) + L")" + ext;
    bool ok = false;
    if (folder) ok = CreateDirectoryW(cand.c_str(), nullptr) != 0;
    else {
        HANDLE h = CreateFileW(cand.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); ok = true; }
    }
    if (!ok) { MessageBeep(MB_ICONERROR); return; }
    ws name = cand.substr(cand.rfind(L'\\') + 1);
    p.pendingSel = name; RefreshPane(g_act);
    int idx = FindByName(p, name.c_str());
    if (idx >= 0) { SetFocus(p.list); ListView_EditLabel(p.list, idx); }
}
static void ShowProps(const ws& path) {
    SHELLEXECUTEINFOW s = {}; s.cbSize = sizeof s; s.fMask = SEE_MASK_INVOKEIDLIST;
    s.hwnd = g_main; s.lpVerb = L"properties"; s.lpFile = path.c_str(); s.nShow = SW_SHOW;
    ShellExecuteExW(&s);
}
static void OpenIndex(int pi, int idx) {
    Pane& p = g_p[pi];
    if (idx < 0 || idx >= (int)p.ents.size()) return;
    const Entry& e = p.ents[idx];
    if (e.attr & F_UP) { GoUp(pi); return; }
    ws full = Join(p.dir, Nm(p, e)), dir = p.dir; bool isDir = (e.attr & F_DIR) != 0;
    if (isDir) NavigateTo(pi, full);
    else ShellExecuteW(g_main, nullptr, full.c_str(), nullptr, dir.c_str(), SW_SHOWNORMAL);
}

// ------------------------------------------------------- shell context menu
static void ShellMenu(const std::vector<ws>& paths, POINT pt) {
    if (paths.empty()) return;
    if (!g_coInit) { CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); g_coInit = true; }
    std::vector<PIDLIST_ABSOLUTE> abs; std::vector<PCUITEMID_CHILD> kids; IShellFolder* sf = nullptr;
    for (auto& s : paths) {
        PIDLIST_ABSOLUTE pid = nullptr;
        if (FAILED(SHParseDisplayName(s.c_str(), nullptr, &pid, 0, nullptr))) continue;
        abs.push_back(pid);
        if (!sf) {
            PCUITEMID_CHILD ch = nullptr;
            if (FAILED(SHBindToParent(pid, IID_IShellFolder, (void**)&sf, &ch))) { sf = nullptr; break; }
            kids.push_back(ch);
        } else kids.push_back(ILFindLastID(pid));
    }
    IContextMenu* cm = nullptr;
    if (sf && !kids.empty() &&
        SUCCEEDED(sf->GetUIObjectOf(g_main, (UINT)kids.size(), kids.data(), IID_IContextMenu, nullptr, (void**)&cm)) && cm) {
        HMENU m = CreatePopupMenu();
        UINT fl = CMF_NORMAL; if (GetKeyState(VK_SHIFT) < 0) fl |= CMF_EXTENDEDVERBS;
        if (SUCCEEDED(cm->QueryContextMenu(m, 0, 1, 0x7FFF, fl))) {
            cm->QueryInterface(IID_IContextMenu2, (void**)&g_cm2);
            UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, g_main, nullptr);
            if (g_cm2) { g_cm2->Release(); g_cm2 = nullptr; }
            if (cmd) {
                CMINVOKECOMMANDINFOEX ci = {};
                ci.cbSize = sizeof ci; ci.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
                ci.hwnd = g_main; ci.lpVerb = MAKEINTRESOURCEA(cmd - 1); ci.lpVerbW = MAKEINTRESOURCEW(cmd - 1);
                ci.nShow = SW_SHOWNORMAL; ci.ptInvoke = pt;
                cm->InvokeCommand((CMINVOKECOMMANDINFO*)&ci);
            }
        }
        DestroyMenu(m); cm->Release();
    }
    if (sf) sf->Release();
    for (auto id : abs) CoTaskMemFree(id);
}

// --------------------------------------------------- custom (lightweight) menu
static void CtxMenu(POINT sp, bool onItem) {
    HMENU m = CreatePopupMenu();
    UINT paste = IsClipboardFormatAvailable(CF_HDROP) ? MF_STRING : (MF_STRING | MF_GRAYED);
    if (onItem) {
        AppendMenuW(m, MF_STRING, IDM_OPEN, L"Open\tEnter");
        AppendMenuW(m, MF_STRING, IDM_EXPLORER, L"Show in Windows Explorer");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_COPYTO, L"Copy to other pane\tF5");
        AppendMenuW(m, MF_STRING, IDM_MOVETO, L"Move to other pane\tF6");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_CUT, L"Cut\tCtrl+X");
        AppendMenuW(m, MF_STRING, IDM_COPY, L"Copy\tCtrl+C");
        AppendMenuW(m, paste, IDM_PASTE, L"Paste\tCtrl+V");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_RENAME, L"Rename\tF2");
        AppendMenuW(m, MF_STRING, IDM_DELETE, L"Delete\tDel");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_COPYPATH, L"Copy full path");
        AppendMenuW(m, MF_STRING, IDM_COPYNAME, L"Copy name");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_SHELLMENU, L"Windows menu...");
        AppendMenuW(m, MF_STRING, IDM_PROPS, L"Properties\tAlt+Enter");
    } else {
        AppendMenuW(m, MF_STRING, IDM_NEWFOLDER, L"New folder\tF7");
        AppendMenuW(m, MF_STRING, IDM_NEWFILE, L"New text file");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, paste, IDM_PASTE, L"Paste\tCtrl+V");
        AppendMenuW(m, MF_STRING, IDM_SELALL, L"Select all\tCtrl+A");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, IDM_REFRESH, L"Refresh\tCtrl+R");
        AppendMenuW(m, MF_STRING, IDM_CMD, L"Open command prompt here");
        AppendMenuW(m, MF_STRING, IDM_PROPS, L"Properties\tAlt+Enter");
    }
    UINT cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sp.x, sp.y, 0, g_main, nullptr);
    DestroyMenu(m);
    if (cmd) SendMessage(g_main, WM_COMMAND, cmd, 0);
}

// ----------------------------------------------------------------- commands
static void OnCommand(int id) {
    Pane& p = P();
    switch (id) {
    case IDM_OPEN: OpenIndex(g_act, ListView_GetNextItem(p.list, -1, LVNI_FOCUSED)); break;
    case IDM_EXPLORER: {
        std::vector<ws> v; GetSelected(p, v);
        ws arg = v.empty() ? L"\"" + p.dir + L"\"" : L"/select,\"" + v[0] + L"\"";
        ShellExecuteW(g_main, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
    } break;
    case IDM_COPYTO: DoCopyMove(false); break;
    case IDM_MOVETO: DoCopyMove(true); break;
    case IDM_CUT:   if (!FocusIsList()) { if (GetFocus()) SendMessage(GetFocus(), WM_CUT, 0, 0); } else DoClip(true); break;
    case IDM_COPY:  if (!FocusIsList()) { if (GetFocus()) SendMessage(GetFocus(), WM_COPY, 0, 0); } else DoClip(false); break;
    case IDM_PASTE: if (!FocusIsList()) { if (GetFocus()) SendMessage(GetFocus(), WM_PASTE, 0, 0); } else DoPaste(); break;
    case IDM_DELETE: DoDelete(GetKeyState(VK_SHIFT) >= 0); break;
    case IDM_RENAME: {
        if (!FocusIsList()) break;
        int i = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED);
        if (i >= 0 && !(p.ents[i].attr & F_UP)) ListView_EditLabel(p.list, i);
    } break;
    case IDM_NEWFOLDER: CreateNew(true); break;
    case IDM_NEWFILE:   CreateNew(false); break;
    case IDM_PROPS: {
        std::vector<ws> v; GetSelected(p, v);
        ShowProps(v.empty() ? p.dir : v[0]);
    } break;
    case IDM_COPYPATH: case IDM_COPYNAME: {
        std::vector<ws> v; GetSelected(p, v);
        ws out;
        for (size_t i = 0; i < v.size(); ++i) {
            if (i) out += L"\r\n";
            out += (id == IDM_COPYPATH) ? v[i] : v[i].substr(v[i].rfind(L'\\') + 1);
        }
        if (!out.empty()) SetClipText(out);
    } break;
    case IDM_SHELLMENU: {
        std::vector<ws> v; GetSelected(p, v);
        if (v.empty()) v.push_back(p.dir);
        ShellMenu(v, g_ctxPt);
    } break;
    case IDM_REFRESH: RefreshPane(0); RefreshPane(1); RebuildTree(); break;
    case IDM_SELALL:
        if (!FocusIsList()) { if (GetFocus()) SendMessage(GetFocus(), EM_SETSEL, 0, -1); }
        else ListView_SetItemState(p.list, -1, LVIS_SELECTED, LVIS_SELECTED);
        break;
    case IDM_INVERT: {
        SendMessage(p.list, WM_SETREDRAW, FALSE, 0);
        int n = (int)p.ents.size();
        for (int i = 0; i < n; ++i) {
            UINT s = ListView_GetItemState(p.list, i, LVIS_SELECTED);
            ListView_SetItemState(p.list, i, s ? 0 : LVIS_SELECTED, LVIS_SELECTED);
        }
        SendMessage(p.list, WM_SETREDRAW, TRUE, 0); InvalidateRect(p.list, nullptr, FALSE);
    } break;
    case IDM_SWAP: { ws a = g_p[0].dir, b = g_p[1].dir; NavigateTo(0, b); NavigateTo(1, a); } break;
    case IDM_MIRROR: NavigateTo(1 - g_act, p.dir, nullptr, false); break;
    case IDM_HIDDEN:
        g_showHidden = !g_showHidden;
        CheckMenuItem(GetMenu(g_main), IDM_HIDDEN, MF_BYCOMMAND | (g_showHidden ? MF_CHECKED : MF_UNCHECKED));
        RefreshPane(0); RefreshPane(1); RebuildTree();
        break;
    case IDM_CMD: ShellExecuteW(g_main, L"open", L"cmd.exe", nullptr, p.dir.c_str(), SW_SHOWNORMAL); break;
    case IDM_EXIT: PostMessage(g_main, WM_CLOSE, 0, 0); break;
    case IDM_ABOUT:
        MessageBoxW(g_main,
            L"xfiler - ultra light dual-pane file manager\n\n"
            L"Tab            switch pane\n"
            L"Enter / Bksp   open / go up\n"
            L"F2             rename\n"
            L"F5 / F6        copy / move to other pane\n"
            L"F7             new folder\n"
            L"F8 / Del       delete (Shift+Del = permanent)\n"
            L"Ctrl+C/X/V     clipboard copy / cut / paste\n"
            L"Ctrl+A / I     select all / invert\n"
            L"Ctrl+R         refresh\n"
            L"Ctrl+H         show hidden files\n"
            L"Ctrl+U         swap panes\n"
            L"Ctrl+M         mirror folder into other pane\n"
            L"Alt+Enter      properties\n"
            L"Right-click    context menu (Shift = extended Windows menu)\n"
            L"Drag & drop    between panes (Ctrl = copy, Shift = move)\n"
            L"Type letters   jump to file",
            L"xfiler", MB_OK | MB_ICONINFORMATION);
        break;
    }
}

// -------------------------------------------------------------- drag & drop
static bool DropTarget(POINT sp, ws& out) {
    HWND w = WindowFromPoint(sp);
    for (int i = 0; i < 2; ++i) if (w == g_p[i].list) {
        Pane& p = g_p[i];
        POINT c = sp; ScreenToClient(w, &c);
        LVHITTESTINFO hi = {}; hi.pt = c;
        int idx = ListView_HitTest(w, &hi);
        out = p.dir;
        if (idx >= 0 && idx < (int)p.ents.size() && (p.ents[idx].attr & F_DIR)) {
            if (p.ents[idx].attr & F_UP) { ws par; if (ParentDir(p.dir, par, nullptr)) out = par; }
            else out = Join(p.dir, Nm(p, p.ents[idx]));
        }
        return true;
    }
    if (w == g_tree) {
        POINT c = sp; ScreenToClient(w, &c);
        TVHITTESTINFO th = {}; th.pt = c;
        HTREEITEM it = TreeView_HitTest(g_tree, &th);
        if (it) { ws pth = TreePath(it); if (!pth.empty()) { out = pth; return true; } }
    }
    return false;
}
static void EndDrag() {
    g_dragging = false; ReleaseCapture();
    POINT pt; GetCursorPos(&pt);
    ws dest;
    if (!DropTarget(pt, dest)) return;
    std::vector<ws> files; GetSelected(g_p[g_dragFrom], files);
    if (files.empty() || dest == g_p[g_dragFrom].dir) return;
    bool ctl = GetKeyState(VK_CONTROL) < 0, sh = GetKeyState(VK_SHIFT) < 0;
    bool move = sh || (!ctl && towupper(files[0][0]) == towupper(dest[0]));
    DoFileOp(move ? FO_MOVE : FO_COPY, files, dest, 0);
}

// ----------------------------------------------------------------- settings
static ws IniPath() {
    wchar_t b[MAX_PATH]; GetModuleFileNameW(nullptr, b, MAX_PATH);
    PathRenameExtensionW(b, L".ini"); return b;
}
static void LoadSettings() {
    ws ini = IniPath(); const wchar_t* S = L"xfiler"; const wchar_t* f = ini.c_str();
    g_treeW = Sc(GetPrivateProfileIntW(S, L"treeW", 220, f));
    g_ratio = GetPrivateProfileIntW(S, L"ratio", 500, f) / 1000.0;
    if (g_ratio < 0.1 || g_ratio > 0.9) g_ratio = 0.5;
    g_showHidden = GetPrivateProfileIntW(S, L"hidden", 0, f) != 0;
    for (int i = 0; i < 2; ++i) {
        wchar_t k[8], b[MAX_PATH * 2];
        wsprintfW(k, L"dir%d", i);
        GetPrivateProfileStringW(S, k, L"", b, MAX_PATH * 2, f);
        g_startDir[i] = b;
        wsprintfW(k, L"sort%d", i); g_p[i].sortCol = GetPrivateProfileIntW(S, k, 0, f);
        wsprintfW(k, L"asc%d", i);  g_p[i].sortAsc = GetPrivateProfileIntW(S, k, 1, f) != 0;
        if (g_p[i].sortCol < 0 || g_p[i].sortCol > 2) g_p[i].sortCol = 0;
        if (g_startDir[i].empty() || GetFileAttributesW(g_startDir[i].c_str()) == INVALID_FILE_ATTRIBUTES) {
            wchar_t w[MAX_PATH]; GetWindowsDirectoryW(w, MAX_PATH); w[3] = 0; g_startDir[i] = w;
        }
    }
    int x = GetPrivateProfileIntW(S, L"x", CW_USEDEFAULT, f), y = GetPrivateProfileIntW(S, L"y", CW_USEDEFAULT, f);
    int w = GetPrivateProfileIntW(S, L"w", 0, f), h = GetPrivateProfileIntW(S, L"h", 0, f);
    if (w > 300 && h > 200 && x != CW_USEDEFAULT) {
        RECT r = { x, y, x + w, y + h };
        if (MonitorFromRect(&r, MONITOR_DEFAULTTONULL)) {
            g_wp.length = sizeof g_wp; g_wp.rcNormalPosition = r;
            g_wp.showCmd = GetPrivateProfileIntW(S, L"max", 0, f) ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
            g_haveWp = true;
        }
    }
}
static void SaveSettings() {
    ws ini = IniPath(); const wchar_t* S = L"xfiler"; const wchar_t* f = ini.c_str();
    wchar_t b[64];
    auto wi = [&](const wchar_t* k, int v) { wsprintfW(b, L"%d", v); WritePrivateProfileStringW(S, k, b, f); };
    wi(L"treeW", MulDiv(g_treeW, 96, g_dpi));
    wi(L"ratio", (int)(g_ratio * 1000));
    wi(L"hidden", g_showHidden ? 1 : 0);
    for (int i = 0; i < 2; ++i) {
        wchar_t k[8];
        wsprintfW(k, L"dir%d", i);  WritePrivateProfileStringW(S, k, g_p[i].dir.c_str(), f);
        wsprintfW(k, L"sort%d", i); wi(k, g_p[i].sortCol);
        wsprintfW(k, L"asc%d", i);  wi(k, g_p[i].sortAsc ? 1 : 0);
    }
    WINDOWPLACEMENT wp = { sizeof wp };
    if (GetWindowPlacement(g_main, &wp)) {
        wi(L"x", wp.rcNormalPosition.left); wi(L"y", wp.rcNormalPosition.top);
        wi(L"w", wp.rcNormalPosition.right - wp.rcNormalPosition.left);
        wi(L"h", wp.rcNormalPosition.bottom - wp.rcNormalPosition.top);
        wi(L"max", wp.showCmd == SW_SHOWMAXIMIZED ? 1 : 0);
    }
}

// ------------------------------------------------------------- UI creation
static LRESULT CALLBACK PathProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    int pi = (int)id;
    switch (m) {
    case WM_SETFOCUS: SetActive(pi); break;
    case WM_KEYDOWN:
        if (w == VK_RETURN) {
            wchar_t b[MAX_PATH * 2], e[MAX_PATH * 2];
            GetWindowTextW(h, b, MAX_PATH * 2);
            ExpandEnvironmentStringsW(b, e, MAX_PATH * 2);
            if (NavigateTo(pi, e)) SetFocus(g_p[pi].list);
            return 0;
        }
        if (w == VK_ESCAPE || w == VK_TAB) {
            SetWindowTextW(h, g_p[pi].dir.c_str()); SetFocus(g_p[pi].list); return 0;
        }
        break;
    case WM_CHAR:
        if (w == VK_RETURN || w == VK_ESCAPE || w == VK_TAB) return 0;
        break;
    }
    return DefSubclassProc(h, m, w, l);
}

static HMENU BuildMenu() {
    HMENU bar = CreateMenu();
    HMENU f = CreatePopupMenu(), e = CreatePopupMenu(), c = CreatePopupMenu(), v = CreatePopupMenu(), hp = CreatePopupMenu();
    AppendMenuW(f, MF_STRING, IDM_NEWFOLDER, L"New &folder\tF7");
    AppendMenuW(f, MF_STRING, IDM_NEWFILE, L"New &text file");
    AppendMenuW(f, MF_STRING, IDM_RENAME, L"&Rename\tF2");
    AppendMenuW(f, MF_STRING, IDM_PROPS, L"&Properties\tAlt+Enter");
    AppendMenuW(f, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(f, MF_STRING, IDM_EXIT, L"E&xit\tAlt+F4");
    AppendMenuW(e, MF_STRING, IDM_CUT, L"Cu&t\tCtrl+X");
    AppendMenuW(e, MF_STRING, IDM_COPY, L"&Copy\tCtrl+C");
    AppendMenuW(e, MF_STRING, IDM_PASTE, L"&Paste\tCtrl+V");
    AppendMenuW(e, MF_STRING, IDM_DELETE, L"&Delete\tF8");
    AppendMenuW(e, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(e, MF_STRING, IDM_SELALL, L"Select &all\tCtrl+A");
    AppendMenuW(e, MF_STRING, IDM_INVERT, L"&Invert selection\tCtrl+I");
    AppendMenuW(e, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(e, MF_STRING, IDM_COPYPATH, L"Copy full pa&th");
    AppendMenuW(c, MF_STRING, IDM_COPYTO, L"&Copy to other pane\tF5");
    AppendMenuW(c, MF_STRING, IDM_MOVETO, L"&Move to other pane\tF6");
    AppendMenuW(c, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(c, MF_STRING, IDM_SWAP, L"&Swap panes\tCtrl+U");
    AppendMenuW(c, MF_STRING, IDM_MIRROR, L"M&irror folder to other pane\tCtrl+M");
    AppendMenuW(c, MF_STRING, IDM_CMD, L"Command &prompt here");
    AppendMenuW(c, MF_STRING, IDM_EXPLORER, L"Show in Windows &Explorer");
    AppendMenuW(v, MF_STRING | (g_showHidden ? MF_CHECKED : 0), IDM_HIDDEN, L"Show &hidden files\tCtrl+H");
    AppendMenuW(v, MF_STRING, IDM_REFRESH, L"&Refresh\tCtrl+R");
    AppendMenuW(hp, MF_STRING, IDM_ABOUT, L"&Shortcuts / About");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)f, L"&File");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)e, L"&Edit");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)c, L"&Commands");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)v, L"&View");
    AppendMenuW(bar, MF_POPUP, (UINT_PTR)hp, L"&Help");
    return bar;
}

static void MakeFont() {
    LOGFONTW lf = {};
    lf.lfHeight = -MulDiv(9, g_dpi, 72); lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET; lf.lfQuality = CLEARTYPE_QUALITY;
    lstrcpyW(lf.lfFaceName, L"Segoe UI");
    HFONT nf = CreateFontIndirectW(&lf);
    if (g_font) DeleteObject(g_font);
    g_font = nf;
}
static void ApplyFont() {
    HWND all[] = { g_tree, g_status, g_p[0].list, g_p[0].drv, g_p[0].path, g_p[1].list, g_p[1].drv, g_p[1].path };
    for (HWND h : all) SendMessage(h, WM_SETFONT, (WPARAM)g_font, TRUE);
}

static void OnCreate() {
    MakeFont();
    g_brActive = CreateSolidBrush(RGB(204, 228, 255));

    SHFILEINFOW fi = {};
    g_himl = (HIMAGELIST)SHGetFileInfoW(L"C:\\", FILE_ATTRIBUTE_DIRECTORY, &fi, sizeof fi,
                                        SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES);
    g_icoFolder = fi.iIcon;
    SHGetFileInfoW(L"C:\\", FILE_ATTRIBUTE_DIRECTORY, &fi, sizeof fi,
                   SHGFI_SYSICONINDEX | SHGFI_SMALLICON | SHGFI_USEFILEATTRIBUTES | SHGFI_OPENICON);
    g_icoFolderOpen = fi.iIcon;
    auto stock = [&](SHSTOCKICONID id) {
        SHSTOCKICONINFO si = {}; si.cbSize = sizeof si;
        if (SUCCEEDED(SHGetStockIconInfo(id, SHGSI_SYSICONINDEX, &si))) return si.iSysImageIndex;
        return g_icoFolder;
    };
    g_icoFixed = stock(SIID_DRIVEFIXED); g_icoRemove = stock(SIID_DRIVEREMOVE);
    g_icoNet = stock(SIID_DRIVENET);     g_icoCd = stock(SIID_DRIVECD);
    g_icoRoot = g_icoFixed;
    { PIDLIST_ABSOLUTE pid = nullptr;
      if (SUCCEEDED(SHGetSpecialFolderLocation(nullptr, CSIDL_DRIVES, &pid)) && pid) {
          if (SHGetFileInfoW((LPCWSTR)pid, 0, &fi, sizeof fi, SHGFI_PIDL | SHGFI_SYSICONINDEX | SHGFI_SMALLICON))
              g_icoRoot = fi.iIcon;
          CoTaskMemFree(pid);
      } }

    g_tree = CreateWindowExW(WS_EX_CLIENTEDGE, WC_TREEVIEWW, L"",
        WS_CHILD | WS_VISIBLE | TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS,
        0, 0, 10, 10, g_main, (HMENU)(UINT_PTR)ID_TREE, nullptr, nullptr);
    TreeView_SetImageList(g_tree, g_himl, TVSIL_NORMAL);
    SetWindowTheme(g_tree, L"Explorer", nullptr);

    g_status = CreateWindowExW(0, STATUSCLASSNAMEW, L"", WS_CHILD | WS_VISIBLE | SBARS_SIZEGRIP,
        0, 0, 0, 0, g_main, (HMENU)(UINT_PTR)ID_STATUS, nullptr, nullptr);

    const wchar_t* cn[4] = { L"Name", L"Size", L"Modified", L"Attr" };
    int cw[4] = { 260, 85, 125, 50 };
    for (int i = 0; i < 2; ++i) {
        Pane& p = g_p[i];
        p.drv = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST,
            0, 0, 10, 10, g_main, (HMENU)(UINT_PTR)(ID_DRV0 + i), nullptr, nullptr);
        p.path = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
            0, 0, 10, 10, g_main, (HMENU)(UINT_PTR)(ID_PATH0 + i), nullptr, nullptr);
        p.list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
            WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS | LVS_EDITLABELS | LVS_SHAREIMAGELISTS,
            0, 0, 10, 10, g_main, (HMENU)(UINT_PTR)(ID_LIST0 + i), nullptr, nullptr);
        ListView_SetExtendedListViewStyle(p.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        ListView_SetImageList(p.list, g_himl, LVSIL_SMALL);
        SetWindowTheme(p.list, L"Explorer", nullptr);
        for (int c = 0; c < 4; ++c) {
            LVCOLUMNW col = {};
            col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT | LVCF_SUBITEM;
            col.fmt = (c == 1) ? LVCFMT_RIGHT : LVCFMT_LEFT;
            col.cx = Sc(cw[c]); col.pszText = (LPWSTR)cn[c]; col.iSubItem = c;
            ListView_InsertColumn(p.list, c, &col);
        }
        SetWindowSubclass(p.path, PathProc, (UINT_PTR)i, 0);
    }
    ApplyFont();

    ACCEL ac[] = {
        { FVIRTKEY, VK_F5, IDM_COPYTO }, { FVIRTKEY, VK_F6, IDM_MOVETO },
        { FVIRTKEY, VK_F7, IDM_NEWFOLDER }, { FVIRTKEY, VK_F8, IDM_DELETE },
        { FVIRTKEY, VK_F2, IDM_RENAME },
        { FVIRTKEY | FCONTROL, 'R', IDM_REFRESH }, { FVIRTKEY | FCONTROL, 'H', IDM_HIDDEN },
        { FVIRTKEY | FCONTROL, 'U', IDM_SWAP }, { FVIRTKEY | FCONTROL, 'M', IDM_MIRROR },
        { FVIRTKEY | FCONTROL, 'I', IDM_INVERT }, { FVIRTKEY | FALT, VK_RETURN, IDM_PROPS },
    };
    g_accel = CreateAcceleratorTableW(ac, (int)(sizeof ac / sizeof ac[0]));
    SetMenu(g_main, BuildMenu());

    FillDrives();
    RebuildTree();
    NavigateTo(1, g_startDir[1], nullptr, false);
    NavigateTo(0, g_startDir[0]);
    UpdateSortArrows(g_p[0]); UpdateSortArrows(g_p[1]);
    SetFocus(g_p[0].list);
    SetTimer(g_main, TM_TRIM, 3000, nullptr);
}

static void Layout() {
    if (!g_status) return;
    RECT rc; GetClientRect(g_main, &rc);
    int W = rc.right, H = rc.bottom;
    SendMessage(g_status, WM_SIZE, 0, 0);
    RECT sr; GetWindowRect(g_status, &sr);
    int sh = sr.bottom - sr.top, bodyH = std::max(0, H - sh);
    int sp = Sc(5), rowH = Sc(24), minPane = Sc(120), drvW = Sc(58);

    g_treeW = std::max(Sc(80), std::min(g_treeW, std::max(Sc(80), W - 2 * sp - 2 * minPane)));
    int rest = std::max(2 * minPane, W - g_treeW - 2 * sp);
    int w0 = (int)(rest * g_ratio);
    w0 = std::max(minPane, std::min(w0, rest - minPane));
    int w1 = rest - w0;
    g_ratio = (double)w0 / rest;
    int x0 = g_treeW + sp, x1 = x0 + w0 + sp;
    g_sx[0] = g_treeW; g_sx[1] = x0 + w0;

    HDWP d = BeginDeferWindowPos(8);
    d = DeferWindowPos(d, g_tree, nullptr, 0, 0, g_treeW, bodyH, SWP_NOZORDER);
    int xs[2] = { x0, x1 }, ws_[2] = { w0, w1 };
    for (int i = 0; i < 2; ++i) {
        Pane& p = g_p[i];
        d = DeferWindowPos(d, p.drv, nullptr, xs[i], 0, drvW, rowH + Sc(240), SWP_NOZORDER);
        d = DeferWindowPos(d, p.path, nullptr, xs[i] + drvW, 0, std::max(10, ws_[i] - drvW), rowH, SWP_NOZORDER);
        d = DeferWindowPos(d, p.list, nullptr, xs[i], rowH, ws_[i], std::max(0, bodyH - rowH), SWP_NOZORDER);
    }
    EndDeferWindowPos(d);
}

// --------------------------------------------------------------- WndProc
static LRESULT OnNotify(NMHDR* hdr) {
    UINT id = (UINT)hdr->idFrom;
    if (id == ID_TREE) {
        switch (hdr->code) {
        case TVN_ITEMEXPANDINGW: {
            NMTREEVIEWW* nm = (NMTREEVIEWW*)hdr;
            if (nm->action == TVE_EXPAND) {
                TVITEMW tv = {}; tv.mask = TVIF_PARAM | TVIF_HANDLE; tv.hItem = nm->itemNew.hItem;
                TreeView_GetItem(g_tree, &tv);
                if (tv.lParam == 0) TreeFill(nm->itemNew.hItem);
            }
        } break;
        case TVN_ITEMEXPANDEDW: {
            NMTREEVIEWW* nm = (NMTREEVIEWW*)hdr;
            if (nm->action == TVE_COLLAPSE && TreeView_GetParent(g_tree, nm->itemNew.hItem)) {
                BOOL was = g_syncing; g_syncing = true;       // free RAM of collapsed subtree
                TreeFreeChildren(nm->itemNew.hItem);
                TreeSetFlags(nm->itemNew.hItem, 0, 1);
                g_syncing = was;
            }
        } break;
        case TVN_SELCHANGEDW: {
            NMTREEVIEWW* nm = (NMTREEVIEWW*)hdr;
            if (g_syncing || nm->action == TVC_UNKNOWN) break;
            ws pth = TreePath(nm->itemNew.hItem);
            if (!pth.empty()) NavigateTo(g_act, pth, nullptr, false);
        } break;
        case TVN_KEYDOWN: {
            NMTVKEYDOWN* k = (NMTVKEYDOWN*)hdr;
            if (k->wVKey == VK_TAB) SetFocus(g_p[g_act].list);
        } break;
        }
        return 0;
    }
    if (id != ID_LIST0 && id != ID_LIST1) return 0;
    int pi = (int)(id - ID_LIST0);
    Pane& p = g_p[pi];
    switch (hdr->code) {
    case LVN_GETDISPINFOW: OnGetDispInfo(pi, (NMLVDISPINFOW*)hdr); break;
    case NM_SETFOCUS: SetActive(pi); break;
    case LVN_ITEMACTIVATE: OpenIndex(pi, ((NMITEMACTIVATE*)hdr)->iItem); break;
    case LVN_ITEMCHANGED: {
        NMLISTVIEW* nm = (NMLISTVIEW*)hdr;
        if ((nm->uChanged & LVIF_STATE) && ((nm->uNewState ^ nm->uOldState) & LVIS_SELECTED))
            SetTimer(g_main, TM_STATUS, 40, nullptr);
    } break;
    case LVN_ODSTATECHANGED: SetTimer(g_main, TM_STATUS, 40, nullptr); break;
    case LVN_COLUMNCLICK: {
        int c = ((NMLISTVIEW*)hdr)->iSubItem;
        if (c > 2) break;
        if (p.sortCol == c) p.sortAsc = !p.sortAsc; else { p.sortCol = c; p.sortAsc = true; }
        SortKeepSel(p);
    } break;
    case LVN_ODFINDITEMW: {
        NMLVFINDITEMW* fi = (NMLVFINDITEMW*)hdr;
        int n = (int)p.ents.size();
        if (n == 0 || !(fi->lvfi.flags & (LVFI_STRING | LVFI_PARTIAL))) return -1;
        const wchar_t* s = fi->lvfi.psz; int len = lstrlenW(s);
        for (int k = 0; k < n; ++k) {
            int i = (fi->iStart + k) % n;
            if (p.ents[i].attr & F_UP) continue;
            if (StrCmpNIW(Nm(p, p.ents[i]), s, len) == 0) return i;
        }
        return -1;
    }
    case LVN_BEGINLABELEDITW: {
        NMLVDISPINFOW* di = (NMLVDISPINFOW*)hdr;
        if (di->item.iItem < 0 || di->item.iItem >= (int)p.ents.size() || (p.ents[di->item.iItem].attr & F_UP)) return TRUE;
        p.editing = true; return FALSE;
    }
    case LVN_ENDLABELEDITW: {
        NMLVDISPINFOW* di = (NMLVDISPINFOW*)hdr;
        p.editing = false;
        if (di->item.pszText && di->item.pszText[0] && di->item.iItem >= 0 && di->item.iItem < (int)p.ents.size()) {
            const wchar_t* oldn = Nm(p, p.ents[di->item.iItem]);
            if (wcscmp(oldn, di->item.pszText) != 0) {
                ws from = Join(p.dir, oldn), to = Join(p.dir, di->item.pszText);
                if (MoveFileW(from.c_str(), to.c_str())) p.pendingSel = di->item.pszText;
                else MessageBoxW(g_main, L"Rename failed (invalid name or access denied).", L"xfiler", MB_OK | MB_ICONWARNING);
            }
        }
        PostMessage(g_main, WM_REFRESHPANE, pi, 0);
        return FALSE;
    }
    case LVN_BEGINDRAG: g_dragging = true; g_dragFrom = pi; SetCapture(g_main); break;
    case LVN_KEYDOWN: {
        NMLVKEYDOWN* k = (NMLVKEYDOWN*)hdr;
        bool ctl = GetKeyState(VK_CONTROL) < 0, sh = GetKeyState(VK_SHIFT) < 0;
        switch (k->wVKey) {
        case VK_TAB:    SetFocus(g_p[1 - pi].list); break;
        case VK_BACK:   GoUp(pi); break;
        case VK_DELETE: DoDelete(!sh); break;
        case 'C': if (ctl) DoClip(false); break;
        case 'X': if (ctl) DoClip(true); break;
        case 'V': if (ctl) DoPaste(); break;
        case 'A': if (ctl) ListView_SetItemState(p.list, -1, LVIS_SELECTED, LVIS_SELECTED); break;
        }
    } break;
    }
    return 0;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: g_main = h; OnCreate(); return 0;
    case WM_SIZE:
        if (w == SIZE_MINIMIZED) { SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); return 0; }
        Layout(); return 0;
    case WM_GETMINMAXINFO: { MINMAXINFO* mi = (MINMAXINFO*)l; mi->ptMinTrackSize.x = Sc(640); mi->ptMinTrackSize.y = Sc(320); return 0; }
    case WM_DPICHANGED: {
        g_dpi = HIWORD(w); MakeFont(); ApplyFont();
        RECT* r = (RECT*)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout(); return 0;
    }
    case WM_SETFOCUS: SetFocus(g_p[g_act].list); return 0;
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (id == ID_DRV0 || id == ID_DRV1) {
            int pi = id - ID_DRV0; Pane& p = g_p[pi];
            if (code == CBN_SETFOCUS) { SetActive(pi); return 0; }
            if (code == CBN_SELCHANGE) {
                int s = ComboBox_GetCurSel(p.drv); if (s < 0) return 0;
                int dl = (int)ComboBox_GetItemData(p.drv, s);
                int cur = (p.dir.size() > 1 && p.dir[1] == L':') ? (int)(towupper(p.dir[0]) - L'A') : -1;
                if (cur >= 0 && cur < 26) p.lastDir[cur] = p.dir;
                ws t = p.lastDir[dl];
                if (t.empty() || GetFileAttributesW(t.c_str()) == INVALID_FILE_ATTRIBUTES) t = ws(1, (wchar_t)(L'A' + dl)) + L":\\";
                NavigateTo(pi, t);
                SetFocus(p.list);
            }
            return 0;
        }
        if (id >= IDM_OPEN) OnCommand(id);
        return 0;
    }
    case WM_NOTIFY: return OnNotify((NMHDR*)l);
    case WM_REFRESHPANE: RefreshPane((int)w); return 0;
    case WM_CONTEXTMENU: {
        HWND src = (HWND)w;
        for (int pi = 0; pi < 2; ++pi) if (src == g_p[pi].list) {
            Pane& p = g_p[pi]; SetActive(pi);
            POINT pt = { GET_X_LPARAM(l), GET_Y_LPARAM(l) }; bool onItem = false;
            if (l == -1) {
                int f = ListView_GetNextItem(p.list, -1, LVNI_FOCUSED); RECT r;
                if (f >= 0 && ListView_GetItemRect(p.list, f, &r, LVIR_LABEL)) { pt.x = r.left; pt.y = r.bottom; onItem = true; }
                else { pt.x = 10; pt.y = 10; }
                ClientToScreen(p.list, &pt);
            } else {
                POINT c = pt; ScreenToClient(p.list, &c);
                LVHITTESTINFO hi = {}; hi.pt = c;
                int idx = ListView_HitTest(p.list, &hi);
                if (idx >= 0 && (hi.flags & LVHT_ONITEM) && idx < (int)p.ents.size()) {
                    onItem = true;
                    if (!(ListView_GetItemState(p.list, idx, LVIS_SELECTED) & LVIS_SELECTED)) SelectOnly(p, idx);
                }
            }
            if (onItem) { std::vector<ws> v; GetSelected(p, v); if (v.empty()) onItem = false; }
            g_ctxPt = pt;
            if (onItem && GetKeyState(VK_SHIFT) < 0) { SendMessage(g_main, WM_COMMAND, IDM_SHELLMENU, 0); return 0; }
            CtxMenu(pt, onItem);
            return 0;
        }
        break;
    }
    case WM_INITMENUPOPUP: case WM_DRAWITEM: case WM_MEASUREITEM:
        if (g_cm2 && SUCCEEDED(g_cm2->HandleMenuMsg(m, w, l)))
            return (m == WM_INITMENUPOPUP) ? 0 : TRUE;
        break;
    case WM_TIMER:
        if (w == TM_REFRESH0 || w == TM_REFRESH1) {
            KillTimer(h, w); int pi = (int)(w - TM_REFRESH0);
            g_p[pi].pending = false; RefreshPane(pi);
        } else if (w == TM_STATUS) { KillTimer(h, w); UpdateStatus(); }
        else if (w == TM_TRIM) { KillTimer(h, w); SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1); }
        return 0;
    case WM_DEVICECHANGE:
        if (w == 0x8000 || w == 0x8004) { FillDrives(); RebuildTree(); }
        return TRUE;
    case WM_CTLCOLOREDIT:
        if ((HWND)l == g_p[g_act].path) {
            HDC dc = (HDC)w; SetBkColor(dc, RGB(204, 228, 255)); SetTextColor(dc, 0);
            return (LRESULT)g_brActive;
        }
        break;
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(l), sp = Sc(5);
        if (x >= g_sx[0] && x < g_sx[0] + sp) g_split = 1;
        else if (x >= g_sx[1] && x < g_sx[1] + sp) g_split = 2;
        if (g_split) SetCapture(h);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (g_split) {
            int x = GET_X_LPARAM(l), sp = Sc(5);
            if (g_split == 1) g_treeW = x - sp / 2;
            else {
                RECT rc; GetClientRect(h, &rc);
                int rest = std::max(1, (int)rc.right - g_treeW - 2 * sp);
                g_ratio = (double)(x - g_treeW - sp - sp / 2) / rest;
            }
            Layout();
        } else if (g_dragging) {
            POINT pt; GetCursorPos(&pt); ws d;
            SetCursor(LoadCursor(nullptr, DropTarget(pt, d) ? IDC_ARROW : IDC_NO));
        }
        return 0;
    case WM_LBUTTONUP:
        if (g_split) { g_split = 0; ReleaseCapture(); }
        else if (g_dragging) EndDrag();
        return 0;
    case WM_CAPTURECHANGED: g_split = 0; g_dragging = false; return 0;
    case WM_SETCURSOR:
        if (g_dragging) return TRUE;
        if (LOWORD(l) == HTCLIENT && (HWND)w == h) {
            POINT pt; GetCursorPos(&pt); ScreenToClient(h, &pt); int sp = Sc(5);
            if ((pt.x >= g_sx[0] && pt.x < g_sx[0] + sp) || (pt.x >= g_sx[1] && pt.x < g_sx[1] + sp)) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEWE)); return TRUE;
            }
        }
        break;
    case WM_CLOSE: SaveSettings(); DestroyWindow(h); return 0;
    case WM_DESTROY:
        for (int i = 0; i < 2; ++i) if (g_p[i].chg != INVALID_HANDLE_VALUE) FindCloseChangeNotification(g_p[i].chg);
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// -------------------------------------------------------------------- main
int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, LPWSTR, int nShow) {
    SetErrorMode(SEM_FAILCRITICALERRORS);                 // no "insert disk" popups
    typedef BOOL (WINAPI* PFN_SetDpiCtx)(HANDLE);
    if (auto f = (PFN_SetDpiCtx)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))
        f((HANDLE)-4);                                    // PER_MONITOR_AWARE_V2 (no-op if manifest set it)
    { HDC dc = GetDC(nullptr); g_dpi = GetDeviceCaps(dc, LOGPIXELSX); ReleaseDC(nullptr, dc); }

    INITCOMMONCONTROLSEX ic = { sizeof ic, ICC_LISTVIEW_CLASSES | ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES };
    InitCommonControlsEx(&ic);
    LoadSettings();

    WNDCLASSEXW wc = { sizeof wc };
    wc.lpfnWndProc = WndProc; wc.hInstance = hi;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION); wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"XFilerMain";
    RegisterClassExW(&wc);

    RECT r = { CW_USEDEFAULT, CW_USEDEFAULT, 0, 0 };
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w = Sc(1100), h = Sc(640);
    if (g_haveWp) { r = g_wp.rcNormalPosition; x = r.left; y = r.top; w = r.right - r.left; h = r.bottom - r.top; }
    HWND hw = CreateWindowExW(0, L"XFilerMain", L"xfiler", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                              x, y, w, h, nullptr, nullptr, hi, nullptr);
    if (!hw) return 1;
    ShowWindow(hw, g_haveWp && g_wp.showCmd == SW_SHOWMAXIMIZED ? SW_SHOWMAXIMIZED : nShow);
    UpdateWindow(hw);

    // Event loop: sleeps until a message OR a folder-change event arrives (0% CPU idle).
    MSG msg;
    for (;;) {
        HANDLE hs[2]; int map[2]; DWORD n = 0;
        for (int i = 0; i < 2; ++i)
            if (g_p[i].chg != INVALID_HANDLE_VALUE && g_p[i].chg != nullptr) { hs[n] = g_p[i].chg; map[n] = i; ++n; }
        DWORD r2 = MsgWaitForMultipleObjectsEx(n, n ? hs : nullptr, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r2 < WAIT_OBJECT_0 + n) {
            int pi = map[r2 - WAIT_OBJECT_0];
            FindNextChangeNotification(g_p[pi].chg);
            if (!g_p[pi].pending) { g_p[pi].pending = true; SetTimer(g_main, TM_REFRESH0 + pi, 250, nullptr); }
        }
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) return (int)msg.wParam;
            if (!TranslateAcceleratorW(g_main, g_accel, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        }
    }
}
