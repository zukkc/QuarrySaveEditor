// ============================================================================
//  QuarrySaveManager 2 - catalog-based slot manager + editor for The Quarry.
//
//  The game keeps one live slot, SaveGame0.sav. This keeps a library of states
//  addressed by content hash, each with a note, and swaps them in on demand.
//
//  Safety model:
//    - originals are immutable content-addressed blobs; nothing is edited in place
//    - activating always captures the current live slot first
//    - the editor writes a NEW catalog entry, flagged, never touching its parent
//    - the trailing digest cannot be recomputed (see quarrysave.h), so edited
//      saves are marked unverified and the untouched original is always present
// ============================================================================
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <shlobj.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdarg>
#include <cmath>

#include "quarrysave.h"
#include "catalog.h"
#include "ui.h"
#include "images.h"
#include "sfx.h"
#include "resource.h"

using namespace quarry;
using ui::S;
using ui::g_th;
using ui::g_f;

// ---------------------------------------------------------------------------
static const wchar_t* kWndClass   = L"QuarrySaveManager2.Main";
static const wchar_t* kTileClass  = L"QuarrySaveManager2.Tiles";
static const wchar_t* kPanelClass = L"QuarrySaveManager2.Panel";
static const wchar_t* kMutexName  = L"Local\\QuarrySaveManager2.Instance";
static const wchar_t* kAppUserId  = L"CoreyVN.QuarrySaveManager2";
static const wchar_t* kRegPath    = L"Software\\QuarrySaveManager2";
static const wchar_t* kLiveSlot   = L"SaveGame0.sav";
static const wchar_t* kGameExe    = L"TheQuarry-Win64-Shipping.exe";

enum { IDC_CAPTURE = 1101, IDC_IMPORT, IDC_SETTINGS, IDC_PLAY, IDC_FILTER,
       IDC_REFRESH, IDC_ZOOMRESET };
static const int kToolBtnCount = 4;

// Steam app id for The Quarry.
static const wchar_t* kSteamRunUrl = L"steam://rungameid/1577120";

// ---------------------------------------------------------------------------
static HWND g_main, g_tiles, g_filter, g_panel;
static HWND g_btn[kToolBtnCount];
static bool g_btnHot[kToolBtnCount] = {false};
static WNDPROC g_oldBtnProc = nullptr;

static cat::Catalog g_cat;
static std::wstring g_gameDir, g_catRoot;
static std::vector<int> g_view;          // indices into g_cat.entries()
static std::wstring g_filterText;

// How the list is ordered. Persisted, because it is a working preference.
enum class Sort { Progress, Recent, Character, Act, Note, PlayTime };
static Sort g_sort = Sort::Progress;

static const wchar_t* SortName(Sort s)
{
    switch (s) {
    case Sort::Progress:  return L"Story order";
    case Sort::Recent:    return L"Newest first";
    case Sort::Character: return L"Character";
    case Sort::Act:       return L"Act";
    case Sort::Note:      return L"Note A\x2013Z";
    case Sort::PlayTime:  return L"Play time";
    }
    return L"?";
}
static int  g_sel = -1, g_hot = -1, g_hotDel = -1, g_scroll = 0;
static std::string g_liveId;             // hash of the current SaveGame0.sav
static ui::ScrollBar g_tileBar, g_panelBar;

// Music ducks while the app is in the background. Once the user turns music on
// themselves, that is treated as an override and the automatic behaviour stops
// for the rest of the session - having a deliberate choice undone by clicking
// away is worse than the feature is worth.
static bool g_musicAutoPause = true;
static HWND g_noteEdit = nullptr;        // inline note editor, when open
static WNDPROC g_oldEditProc = nullptr;
static std::wstring g_status;
static bool g_statusBad = false;

struct Layout {
    RECT header, live, list, listBar, panel, bar;
    int tileH;
} g_lay;

// ---------------------------------------------------------------------------
//  Optional diagnostic log. Off unless QSM_LOG=1 is set in the environment;
//  writes to %TEMP%\\qsm2.log. Cheap to leave in and invaluable when the UI
//  misbehaves on a machine you cannot attach a debugger to.
// ---------------------------------------------------------------------------
static bool LogOn()
{
    static int on = -1;
    if (on < 0) {
        wchar_t v[8] = {0};
        on = (GetEnvironmentVariableW(L"QSM_LOG", v, 8) && v[0] == L'1') ? 1 : 0;
    }
    return on == 1;
}

static void Logf(const char* fmt, ...)
{
    if (!LogOn()) return;
    wchar_t dir[MAX_PATH] = {0};
    if (!GetTempPathW(MAX_PATH, dir)) return;
    std::wstring path = std::wstring(dir) + L"qsm2.log";
    FILE* f = _wfopen(path.c_str(), L"a");
    if (!f) return;
    va_list ap; va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

// ---------------------------------------------------------------------------
//  Small helpers
// ---------------------------------------------------------------------------
static void SetStatus(const std::wstring& s, bool bad)
{
    if (bad) sfx::Play(sfx::Cue::Error);
    g_status = s; g_statusBad = bad;
    InvalidateRect(g_main, nullptr, FALSE);
}

static std::wstring LiveSlotPath() { return cat::JoinPath(g_gameDir, kLiveSlot); }

static bool IsGameRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe = { sizeof(pe) };
    bool found = false;
    if (Process32FirstW(snap, &pe)) {
        do { if (_wcsicmp(pe.szExeFile, kGameExe) == 0) { found = true; break; } }
        while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// Whether the live slot is genuinely held open by another process. The game
// being *running* is not the same thing: The Quarry keeps SaveGame0.sav closed
// between writes, so the file can be replaced (or renamed) while it runs. What
// it does do is hold the save state in memory and write it back on the next
// autosave, which would silently undo the swap - a reason to warn, not to
// refuse.
static bool IsLiveSlotLocked()
{
    std::wstring p = LiveSlotPath();
    if (!cat::FileExists(p)) return false;
    // Probe with the sharing a replace actually needs. Asking for exclusive
    // access instead reports "locked" whenever any process merely has the file
    // open, which is what wrongly blocked loading while the game ran.
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION;
    }
    CloseHandle(h);
    return false;
}

static std::wstring TimeStampNow()
{
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t b[64];
    swprintf(b, 64, L"%04d-%02d-%02d %02d:%02d",
             (int)st.wYear, (int)st.wMonth, (int)st.wDay, (int)st.wHour, (int)st.wMinute);
    return b;
}

static COLORREF CharColor(const std::string& id)
{
    struct CC { const char* n; COLORREF c; };
    static const CC tbl[] = {
        {"Laura",RGB(0xE0,0x4F,0x5F)},   {"Abigail",RGB(0x4F,0xA8,0xE0)},
        {"Emma",RGB(0xE0,0x8A,0x3C)},    {"Jacob",RGB(0x54,0xB9,0x6A)},
        {"Dylan",RGB(0x9B,0x6B,0xE0)},   {"Kaitlyn",RGB(0xE0,0xC3,0x4F)},
        {"Nicholas",RGB(0x3C,0xC8,0xC0)},{"Ryan",RGB(0xC0,0x6C,0x9B)},
        {"Max",RGB(0x7A,0x93,0xE0)},
    };
    for (const CC& e : tbl) if (id == e.n) return e.c;
    if (id.empty()) return g_th.faint;
    unsigned h = 2166136261u;
    for (char c : id) { h ^= (unsigned char)c; h *= 16777619u; }
    return RGB(90 + (h & 0x7F), 90 + ((h >> 8) & 0x7F), 90 + ((h >> 16) & 0x7F));
}

static std::wstring LowerW(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c){ return (wchar_t)towlower(c); });
    return s;
}

static std::wstring SanitizeNote(const std::wstring& in)
{
    std::wstring o;
    for (wchar_t c : in) if (c >= 32) o += c;
    while (!o.empty() && o.back() == L' ') o.pop_back();
    size_t st = o.find_first_not_of(L' ');
    return st == std::wstring::npos ? L"" : o.substr(st);
}

// ---------------------------------------------------------------------------
//  Registry-persisted paths
// ---------------------------------------------------------------------------
static std::wstring RegRead(const wchar_t* name)
{
    wchar_t buf[MAX_PATH * 2] = {0};
    DWORD sz = sizeof(buf);
    if (RegGetValueW(HKEY_CURRENT_USER, kRegPath, name, RRF_RT_REG_SZ, nullptr, buf, &sz)
        == ERROR_SUCCESS) return buf;
    return L"";
}

static void RegWrite(const wchar_t* name, const std::wstring& v)
{
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRegPath, 0, nullptr, 0, KEY_WRITE,
                        nullptr, &k, nullptr) == ERROR_SUCCESS) {
        RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)v.c_str(),
                       (DWORD)((v.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    }
}

static void Relayout();
static void SetStatus(const std::wstring& s, bool bad);
static void RegWrite(const wchar_t* name, const std::wstring& v);

// Ctrl+wheel resizes the whole interface. Everything measures through ui::S(),
// so changing the zoom factor and relaying out is all that is needed.
static void ApplyZoomDelta(int wheelDelta)
{
    int step = wheelDelta > 0 ? 10 : -10;
    if (!ui::SetZoom(ui::g_zoomPct + step)) return;
    RegWrite(L"ZoomPct", std::to_wstring(ui::g_zoomPct));
    Relayout();
    wchar_t b[64];
    swprintf(b, 64, L"Interface scale %d%%  (Ctrl+scroll, Ctrl+0 resets)", ui::g_zoomPct);
    SetStatus(b, false);
}

// ---------------------------------------------------------------------------
//  View maintenance
// ---------------------------------------------------------------------------
static void RebuildView()
{
    std::wstring needle = LowerW(g_filterText);
    g_view.clear();
    const auto& es = g_cat.entries();
    for (size_t i = 0; i < es.size(); ++i) {
        if (!needle.empty()) {
            std::wstring hay = LowerW(es[i].note) + L" " +
                LowerW(Widen(PrettyChapter(es[i].chapter))) + L" " +
                LowerW(Widen(PrettyCharacter(es[i].character))) + L" " +
                LowerW(Widen(PrettyAct(es[i].act)));
            if (hay.find(needle) == std::wstring::npos) continue;
        }
        g_view.push_back((int)i);
    }
    std::sort(g_view.begin(), g_view.end(), [](int a, int b) {
        const cat::Entry& x = g_cat.entries()[a];
        const cat::Entry& y = g_cat.entries()[b];
        switch (g_sort) {
        case Sort::Recent:
            if (x.added != y.added) return x.added > y.added;
            break;
        case Sort::Character: {
            std::string cx = PrettyCharacter(x.character), cy = PrettyCharacter(y.character);
            if (cx != cy) return cx < cy;
            if (x.playTime != y.playTime) return x.playTime < y.playTime;
            break;
        }
        case Sort::Act: {
            // Act1 < Act2 < Act10, so compare the number rather than the text
            auto actNum = [](const std::string& a) {
                if (a == "Prologue") return -1;
                if (a == "Epilogue") return 99;
                int n = 0; size_t i = (a.compare(0, 3, "Act") == 0) ? 3 : 0;
                while (i < a.size() && isdigit((unsigned char)a[i])) n = n * 10 + (a[i++] - '0');
                return n;
            };
            int ax = actNum(x.act), ay = actNum(y.act);
            if (ax != ay) return ax < ay;
            if (x.act != y.act) return x.act < y.act;
            break;
        }
        case Sort::Note: {
            std::wstring nx = LowerW(x.note), ny = LowerW(y.note);
            if (nx != ny) return nx < ny;
            break;
        }
        case Sort::PlayTime:
            if (x.playTime != y.playTime) return x.playTime > y.playTime;
            break;
        case Sort::Progress:
        default:
            // where you are in the story: play time is the best proxy
            if (x.playTime != y.playTime) return x.playTime < y.playTime;
            break;
        }
        return x.added < y.added;
    });
    if (g_sel >= (int)g_view.size()) g_sel = (int)g_view.size() - 1;
}

static void RefreshLiveId()
{
    g_liveId.clear();
    std::vector<uint8_t> buf;
    if (cat::FileExists(LiveSlotPath()) && ReadWholeFile(LiveSlotPath(), buf))
        g_liveId = Sha256Hex(buf.data(), buf.size());
}

static void UpdateScroll();
static void PanelSync();
static void DoActivate(int viewIdx);
static void PanelResetState();      // defined with the panel, below

static void ReloadAll()
{
    g_cat.Open(g_catRoot);
    RefreshLiveId();
    Logf("startup: gameDir=%ls (exists=%d)", g_gameDir.c_str(), (int)cat::DirExists(g_gameDir));
    Logf("startup: liveSlot=%ls (exists=%d)", LiveSlotPath().c_str(),
         (int)cat::FileExists(LiveSlotPath()));
    Logf("startup: liveId=%.16s catalog=%d entries", g_liveId.c_str(),
         (int)g_cat.entries().size());
    RebuildView();
    UpdateScroll();
    PanelSync();
    InvalidateRect(g_tiles, nullptr, TRUE);
    InvalidateRect(g_main, nullptr, TRUE);
}

// ---------------------------------------------------------------------------
//  Operations
// ---------------------------------------------------------------------------
// Capture the live slot into the catalog. Returns the entry id, "" on failure.
static std::string CaptureLive(const std::wstring& note, bool quiet)
{
    std::wstring p = LiveSlotPath();
    if (!cat::FileExists(p)) {
        if (!quiet) SetStatus(L"No SaveGame0.sav in the game folder.", true);
        return "";
    }
    std::vector<uint8_t> buf;
    if (!ReadWholeFile(p, buf)) {
        if (!quiet) SetStatus(L"Could not read the live slot.", true);
        return "";
    }
    SaveFile sf;
    if (ParseBuffer(buf.data(), buf.size(), sf) != ParseResult::Ok) {
        if (!quiet) SetStatus(L"The live slot is not a readable save.", true);
        return "";
    }
    return g_cat.Add(buf, note, sf, false, "", kLiveSlot);
}

static void DoCapture()
{
    if (!cat::FileExists(LiveSlotPath())) {
        ui::Alert(g_main, L"Nothing to capture",
                  L"There is no SaveGame0.sav in the game folder yet.");
        return;
    }
    // Seed the note from the live slot's chapter - usually what you'd type.
    std::wstring seed;
    {
        SaveFile sf;
        if (ParseFile(LiveSlotPath(), sf) == ParseResult::Ok)
            seed = Widen(PrettyChapter(sf.currentChapter));
    }
    std::wstring note = seed;
    if (!ui::Prompt(g_main, L"Capture current save",
                    L"Give this save a note so you can find it later:", note, L"Capture"))
        return;
    note = SanitizeNote(note);
    if (note.empty()) note = L"Capture " + TimeStampNow();

    std::string id = CaptureLive(note, false);
    if (id.empty()) { SetStatus(L"Capture failed.", true); return; }
    ReloadAll();
    for (size_t i = 0; i < g_view.size(); ++i)
        if (g_cat.entries()[g_view[i]].id == id) { g_sel = (int)i; break; }
    InvalidateRect(g_tiles, nullptr, TRUE);
    sfx::Play(sfx::Cue::Confirm);
    SetStatus(L"Captured \x201C" + note + L"\x201D", false);
}

enum class DigestStatus {
    Valid,
    Invalid,
    Missing,
    Unavailable
};

static DigestStatus CheckSaveDigest(const std::wstring& path)
{
    std::vector<uint8_t> data;
    SaveFile sf;

    if (!ReadWholeFile(path, data))
        return DigestStatus::Unavailable;

    if (ParseBuffer(data.data(), data.size(), sf) != ParseResult::Ok)
        return DigestStatus::Unavailable;

    if (!sf.digestPresent)
        return DigestStatus::Missing;

    const std::string original = sf.digest;

    if (!RepairDigest(data, sf))
        return DigestStatus::Unavailable;

    return original == sf.digest
        ? DigestStatus::Valid
        : DigestStatus::Invalid;
}

static void DoActivate(int viewIdx)
{
    if (viewIdx < 0 || viewIdx >= (int)g_view.size()) return;
    const cat::Entry e = g_cat.entries()[g_view[viewIdx]];   // copy: catalog mutates below

    if (e.id == g_liveId) { SetStatus(L"That save is already loaded.", false); return; }

    // A genuine lock is the only hard stop: the write would simply fail.
    if (IsLiveSlotLocked()) {
        ui::Alert(g_main, L"Save file in use",
                  L"SaveGame0.sav is currently locked by another program, so it "
                  L"cannot be replaced.\n\nClose the game (or whatever has the "
                  L"file open) and try again.");
        return;
    }

    std::wstring msg = L"Load this save into the game?\n\n\x201C" + e.note + L"\x201D\n\n"
                       L"The current save is captured to your catalog first, so "
                       L"nothing is lost.";

    const auto status = CheckSaveDigest(g_cat.blobPath(e.id));

    if (status == DigestStatus::Valid)
        msg += L"\n\nMD5 checksum verified.";
    else if (status == DigestStatus::Invalid)
        msg += L"\n\nWARNING: Invalid MD5 checksum. "
              L"The game may reject this save.";
    else
        msg += L"\n\nWARNING: The MD5 checksum could not be verified.";

    const wchar_t* okLabel = L"Load";
    if (IsGameRunning()) {
        // Not a lock, so the swap will succeed - but the running game holds the
        // old state in memory and will write it back over the top.
        msg += L"\n\nThe Quarry is running. The file will be replaced, but the "
               L"game still has the previous save in memory and will overwrite it "
               L"on its next checkpoint. Quit to the main menu (or close the game) "
               L"before loading, or this swap will be undone.";
        okLabel = L"Load anyway";
    }
    if (!ui::Confirm(g_main, L"Load save", msg, okLabel, false)) return;

    // Snapshot whatever is live right now, unless it's already catalogued.
    if (!g_liveId.empty() && !g_cat.Find(g_liveId))
        CaptureLive(L"Auto-capture " + TimeStampNow(), true);
    else if (g_liveId.empty())
        CaptureLive(L"Auto-capture " + TimeStampNow(), true);

    std::wstring src = g_cat.blobPath(e.id);
    std::wstring dst = LiveSlotPath();
    Logf("activate: src=%ls", src.c_str());
    Logf("activate: dst=%ls", dst.c_str());

    if (!cat::DirExists(g_gameDir)) {
        ui::Alert(g_main, L"Game folder not found",
                  L"This folder does not exist, so there is nowhere to write "
                  L"the save:\n\n" + g_gameDir +
                  L"\n\nUse Game folder\x2026 to point at your SaveGames folder.");
        return;
    }

    if (!CopyFileW(src.c_str(), dst.c_str(), FALSE)) {
        DWORD err = GetLastError();
        Logf("activate: CopyFile failed err=%lu", (unsigned long)err);
        wchar_t b[512];
        swprintf(b, 512,
                 L"Could not write the save.\n\nDestination:\n%ls\n\nWindows error %lu.",
                 dst.c_str(), (unsigned long)err);
        ui::Alert(g_main, L"Load failed", b);
        return;
    }

    // Read it back: a copy that "succeeded" but produced different bytes means
    // something else is writing the slot, and silently claiming success would
    // be worse than saying so.
    {
        std::vector<uint8_t> back;
        std::string got;
        if (ReadWholeFile(dst, back)) got = Sha256Hex(back.data(), back.size());
        Logf("activate: wrote %zu bytes, hash %.16s (want %.16s)",
             back.size(), got.c_str(), e.id.c_str());
        if (got != e.id) {
            wchar_t b[600];
            swprintf(b, 600,
                     L"The file was written but does not match afterwards.\n\n%ls\n\n"
                     L"Something else is writing this file \x2014 usually the game, "
                     L"or a cloud sync client restoring it. Quit The Quarry to the "
                     L"desktop, pause Steam Cloud for it, and try again.",
                     dst.c_str());
            ui::Alert(g_main, L"Save did not stick", b);
        }
    }
    ReloadAll();
    for (size_t i = 0; i < g_view.size(); ++i)
        if (g_cat.entries()[g_view[i]].id == e.id) { g_sel = (int)i; break; }
    InvalidateRect(g_tiles, nullptr, TRUE);
    sfx::Play(sfx::Cue::Load);
    SetStatus(L"Loaded \x201C" + e.note + L"\x201D", false);
}

static void DoDelete(int viewIdx)
{
    if (viewIdx < 0 || viewIdx >= (int)g_view.size()) return;
    const cat::Entry e = g_cat.entries()[g_view[viewIdx]];

    std::wstring msg = L"Delete this save from your catalog?\n\n\x201C" + e.note + L"\x201D\n"
                     + Widen(PrettyChapter(e.chapter)) + L" \x00B7 "
                     + Widen(FormatPlayTime(e.playTime))
                     + L"\n\nThis cannot be undone.";
    if (e.id == g_liveId)
        msg += L"\n\nThis is the save currently loaded in the game. Deleting the "
               L"catalog copy will not touch SaveGame0.sav.";
    if (!ui::Confirm(g_main, L"Delete save", msg, L"Delete", true)) return;

    std::wstring note = e.note;
    g_cat.Remove(e.id);
    sfx::Play(sfx::Cue::Delete);
    ReloadAll();
    SetStatus(L"Deleted \x201C" + note + L"\x201D", false);
}

static void DoRename(int viewIdx)
{
    if (viewIdx < 0 || viewIdx >= (int)g_view.size()) return;
    const cat::Entry e = g_cat.entries()[g_view[viewIdx]];
    std::wstring note = e.note;
    if (!ui::Prompt(g_main, L"Edit note", L"Note for this save:", note, L"Save")) return;
    note = SanitizeNote(note);
    if (note.empty()) return;
    g_cat.SetNote(e.id, note);
    ReloadAll();
    SetStatus(L"Note updated.", false);
}

// Produce a copy that is byte-identical except for one character of the
// trailing digest. Loading it answers the only question that matters about
// editing: if the game accepts it, the digest is never validated.
// Hand the launch to Steam rather than exec'ing the binary: Steam has to be
// involved for cloud saves, overlay and playtime anyway, and the protocol
// handler works regardless of where the game is installed.
static void DoPlay()
{
    HINSTANCE r = ShellExecuteW(nullptr, L"open", kSteamRunUrl, nullptr, nullptr,
                                SW_SHOWNORMAL);
    if ((INT_PTR)r <= 32) {
        ui::Alert(g_main, L"Could not start the game",
                  L"Windows could not open the Steam link:\n\n"
                  + std::wstring(kSteamRunUrl) +
                  L"\n\nThat usually means Steam is not installed, or the "
                  L"steam:// protocol is not registered.");
        return;
    }
    sfx::Play(sfx::Cue::Load);
    SetStatus(L"Launching The Quarry via Steam\x2026", false);
}

static void OpenFolder(const std::wstring& dir, const wchar_t* what)
{
    if (!cat::DirExists(dir)) {
        ui::Alert(g_main, L"Folder missing",
                  std::wstring(what) + L" does not exist yet:\n\n" + dir);
        return;
    }
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void DoDigestTest(int viewIdx)
{
    if (viewIdx < 0 || viewIdx >= (int)g_view.size()) return;
    const cat::Entry e = g_cat.entries()[g_view[viewIdx]];

    std::wstring msg =
        L"Create a copy of \x201C" + e.note + L"\x201D with one character of its "
        L"checksum changed, and nothing else?\n\n"
        L"Load it in the game. If it loads normally, the checksum is never "
        L"verified and edited saves are safe. If the game refuses it, the "
        L"checksum matters.\n\n"
        L"The original is untouched either way.";
    if (!ui::Confirm(g_main, L"Digest test", msg, L"Create", false)) return;

    SaveFile sf;
    if (ParseFile(g_cat.blobPath(e.id), sf) != ParseResult::Ok) {
        SetStatus(L"Could not parse that save.", true); return;
    }
    if (!CorruptDigest(sf)) { SetStatus(L"That save has no digest to alter.", true); return; }

    std::vector<uint8_t> out;
    if (!Rebuild(sf, out)) { SetStatus(L"Rebuild failed.", true); return; }

    std::string id = g_cat.Add(out, e.note + L" [digest test]", sf, true, e.id, L"");
    if (id.empty()) { SetStatus(L"Could not store the test copy.", true); return; }
    PanelResetState();
    ReloadAll();
    SetStatus(L"Digest-test copy created \x2014 load it in the game and see.", false);
}

// Pull loose SaveGame*.sav files out of the game folder into the catalog,
// using the filename as the note. This is the one-time migration off the
// rename-by-hand workflow.
static void DoImport()
{
    if (!cat::DirExists(g_gameDir)) {
        ui::Alert(g_main, L"No game folder", L"Set the game save folder first.");
        return;
    }
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(cat::JoinPath(g_gameDir, L"*.sav").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (_wcsicmp(fd.cFileName, kLiveSlot) == 0) continue;
            files.push_back(fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (files.empty()) {
        ui::Alert(g_main, L"Nothing to import",
                  L"No other .sav files were found next to SaveGame0.sav.");
        return;
    }

    wchar_t cnt[64]; swprintf(cnt, 64, L"%d", (int)files.size());
    std::wstring msg = L"Import " + std::wstring(cnt) +
        L" save file(s) into the catalog?\n\n"
        L"Each filename becomes the note. The original files are left where "
        L"they are \x2014 nothing is moved or deleted.";
    if (!ui::Confirm(g_main, L"Import saves", msg, L"Import", false)) return;

    int added = 0, skipped = 0;
    for (const std::wstring& fn : files) {
        std::wstring full = cat::JoinPath(g_gameDir, fn);
        std::vector<uint8_t> buf;
        if (!ReadWholeFile(full, buf)) { ++skipped; continue; }
        SaveFile sf;
        if (ParseBuffer(buf.data(), buf.size(), sf) != ParseResult::Ok) { ++skipped; continue; }

        // "SaveGame 07 camp fire split.sav" -> "camp fire split"
        std::wstring note = fn;
        size_t dot = note.rfind(L'.');
        if (dot != std::wstring::npos) note = note.substr(0, dot);
        if (note.compare(0, 9, L"SaveGame ") == 0) note = note.substr(9);
        size_t p = 0;
        while (p < note.size() && iswdigit(note[p])) ++p;
        while (p < note.size() && note[p] == L' ') ++p;
        if (p > 0 && p < note.size()) note = note.substr(p);
        note = SanitizeNote(note);
        if (note.empty()) note = fn;

        if (!g_cat.Add(buf, note, sf, false, "", fn).empty()) ++added;
        else ++skipped;
    }
    ReloadAll();
    wchar_t s[128];
    swprintf(s, 128, L"Imported %d save(s)%ls", added,
             skipped ? L" (some skipped as unreadable or duplicate)" : L"");
    SetStatus(std::wstring(s) + L" \x2014 originals left untouched in the game folder.", false);
}

// ===========================================================================
//  Info / edit panel
//
//  Replaces the old modal editor. Details and editing live in the same place,
//  loaded lazily when the selection changes.
//
//  Loading only scans the LAST checkpoint to read current values, which is
//  ~26x cheaper than inflating every section. Applying an edit re-scans in
//  full so every section carrying the variable is patched.
// ===========================================================================
enum class RowKind { Head, Detail, Toggle, Stepper, Note, Costume,
                     CostumeState, CostumeAttr, Group, Axis, Relation, Collect };

struct PanelRow {
    RowKind      kind = RowKind::Detail;
    std::wstring label, value;
    int          varIndex = -1;
    COLORREF     valueColor = 0;
    RECT         r{};
    bool         hot = false;
};

struct PanelState {
    std::string   entryId;
    bool          loaded = false;
    bool          parseOk = false;
    DigestStatus digestStatus = DigestStatus::Unavailable;
    SaveFile      sf;
    std::vector<EditableVar> vars;      // last-section scan (display only)
    std::vector<CostumeVar>  costumes;
    std::vector<std::string> costumeSel, costumeOrig;   // "", "50s", "80s"
    std::vector<std::string> stateSel, stateOrig;       // costumeString
    std::vector<std::vector<std::pair<std::string,std::string>>> attrSel, attrOrig;
    std::vector<bool>        expanded;                  // per costume
    std::vector<BlobVar>     blobs;
    std::vector<std::array<float,10>> blobSel, blobOrig;
    std::vector<RelationVar> rels;
    std::vector<int>         relSel, relOrig;
    // Every known collectible, with whether the save currently has it. The
    // save stores only what was found, so "present" is the collected state and
    // adding one means inserting a pair.
    std::vector<std::string> collIds;
    std::vector<bool> collSel, collOrig;
    bool showCollectibles = false, showPositions = false, showRelations = false;
    bool sortHot = false;
    bool muteHot = false;
    std::vector<bool> boolVals, origBools;
    long long     rewind = 0, origRewind = 0;
    std::vector<PanelRow> rows;
    int           scroll = 0;
    int           contentH = 0;
    RECT          btnRevert{}, btnSaveAs{}, btnOverwrite{};
    bool          hotRevert = false, hotSaveAs = false, hotOverwrite = false;

    bool dirty() const {
        if (!parseOk) return false;
        if (rewind != origRewind) return true;
        for (size_t i = 0; i < boolVals.size() && i < origBools.size(); ++i)
            if (boolVals[i] != origBools[i]) return true;
        for (size_t i = 0; i < costumeSel.size() && i < costumeOrig.size(); ++i)
            if (costumeSel[i] != costumeOrig[i]) return true;
        for (size_t i = 0; i < stateSel.size() && i < stateOrig.size(); ++i)
            if (stateSel[i] != stateOrig[i]) return true;
        for (size_t i = 0; i < attrSel.size() && i < attrOrig.size(); ++i)
            if (attrSel[i] != attrOrig[i]) return true;
        for (size_t i = 0; i < blobSel.size() && i < blobOrig.size(); ++i)
            if (blobSel[i] != blobOrig[i]) return true;
        for (size_t i = 0; i < relSel.size() && i < relOrig.size(); ++i)
            if (relSel[i] != relOrig[i]) return true;
        for (size_t i = 0; i < collSel.size() && i < collOrig.size(); ++i)
            if (collSel[i] != collOrig[i]) return true;
        return false;
    }
    void reset() {
        entryId.clear(); loaded = false; parseOk = false;
        sf = SaveFile(); vars.clear(); boolVals.clear(); origBools.clear();
        costumes.clear(); costumeSel.clear(); costumeOrig.clear();
        stateSel.clear(); stateOrig.clear(); attrSel.clear(); attrOrig.clear();
        expanded.clear(); blobs.clear(); blobSel.clear(); blobOrig.clear();
        rels.clear(); relSel.clear(); relOrig.clear();
        collIds.clear(); collSel.clear(); collOrig.clear();
        showCollectibles = showPositions = showRelations = false;
        rewind = origRewind = 0; rows.clear(); scroll = 0;
        digestStatus = DigestStatus::Unavailable;
    }
};

static PanelState g_ps;
// Height reserved at the top of the panel for the portrait + chapter art.
static int g_psHeroH = 0;

static void PanelResetState() { g_ps.reset(); }

// Only the named story-variant booleans are worth exposing. The other ~150
// collected vars are engine bookkeeping (USE_LOCATION_VAR__/Game/Maps/...)
// that no player can reason about.
static bool IsPresentableVar(const EditableVar& v)
{
    if (v.kind != PropKind::Bool) return false;
    if (v.blackboard != "GameState") return false;
    return v.name.compare(0, 4, "bAct") == 0;
}

// Collectibles worth surfacing: tarot cards, clues and discovered map
// locations. The PathChosenData entries are branch bookkeeping with opaque
// ids, so they stay hidden.
// Only actors a player would recognise. NamedActorData also holds doors,
// cardboard boxes and ambience emitters, which would bury the useful rows.
static bool IsCharacterActor(const std::string& owner)
{
    static const char* kNames[] = { "Abigail","Emma","Dylan","Kaitlyn","Laura",
                                    "Jacob","Max","Nick","Nicholas","Ryan",
                                    "Chris","Bobby","Caleb","Kaylee","Travis",
                                    "Constance","Jedediah","Silas" };
    if (owner.find("_Pause") != std::string::npos) return false;
    for (const char* n : kNames) if (owner == n) return true;
    return false;
}

static bool IsCollectibleId(const std::string& n)
{
    if (n.find("CollectableViewed") != std::string::npos) return false;
    if (n.find("Update") != std::string::npos) return false;
    return n.compare(0, 20, "TarotCardCollectable") == 0
        || n.compare(0, 15, "ClueCollectable") == 0
        || n.compare(0, 15, "MapLocationData") == 0
        || n.compare(0, 19, "EvidenceCollectable") == 0;
}

// Group order in the list: tarot, clues, map, evidence.
static int CollectibleRank(const std::string& n)
{
    if (n.compare(0, 20, "TarotCardCollectable") == 0) return 0;
    if (n.compare(0, 15, "ClueCollectable")      == 0) return 1;
    if (n.compare(0, 15, "MapLocationData")      == 0) return 2;
    return 3;
}

static std::string PrettyCollectible(const std::string& id)
{
    std::string s = id;
    const char* pre[] = { "TarotCardCollectableSMG026_", "ClueCollectableSMG026_Clue_",
                          "MapLocationDataSMG026_MapLocation_", "TarotCardCollectable",
                          "ClueCollectable", "MapLocationData" };
    const char* tag[] = { "Tarot", "Clue", "Map", "Tarot", "Clue", "Map" };
    std::string kind;
    for (size_t i = 0; i < 6; ++i) {
        size_t n = strlen(pre[i]);
        if (s.size() > n && s.compare(0, n, pre[i]) == 0) {
            kind = tag[i]; s = s.substr(n); break;
        }
    }
    for (char& c : s) if (c == '_') c = ' ';
    return kind.empty() ? PrettyVarName(s) : kind + ": " + PrettyVarName(s);
}

static void PanelLoad(const cat::Entry* e)
{
    if (!e) { g_ps.reset(); return; }
    if (g_ps.loaded && g_ps.entryId == e->id) return;

    g_ps.reset();
    g_ps.entryId = e->id;

    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    g_ps.parseOk = (ParseFile(g_cat.blobPath(e->id), g_ps.sf) == ParseResult::Ok);
    g_ps.digestStatus = CheckSaveDigest(g_cat.blobPath(e->id));
    if (g_ps.parseOk) {
        CollectEditableVars(g_ps.sf, g_ps.vars, /*lastSectionOnly*/ true);
        g_ps.boolVals.resize(g_ps.vars.size(), false);
        for (size_t i = 0; i < g_ps.vars.size(); ++i) g_ps.boolVals[i] = g_ps.vars[i].bVal;
        g_ps.origBools = g_ps.boolVals;
        g_ps.rewind = g_ps.origRewind = g_ps.sf.rewindLives;

        CollectCostumes(g_ps.sf, g_ps.costumes, /*lastSectionOnly*/ true);
        for (const CostumeVar& c : g_ps.costumes) {
            g_ps.costumeSel.push_back(c.variant);
            g_ps.stateSel.push_back(c.costumeString);
            g_ps.attrSel.push_back(c.attrs);
            g_ps.expanded.push_back(false);
        }
        g_ps.costumeOrig = g_ps.costumeSel;
        g_ps.stateOrig   = g_ps.stateSel;
        g_ps.attrOrig    = g_ps.attrSel;

        CollectBlobVars(g_ps.sf, g_ps.blobs, /*lastSectionOnly*/ true);
        for (const BlobVar& b : g_ps.blobs) {
            std::array<float,10> a{};
            for (int k = 0; k < b.count; ++k) a[k] = b.f[k];
            g_ps.blobSel.push_back(a);
        }
        g_ps.blobOrig = g_ps.blobSel;

        CollectRelations(g_ps.sf, g_ps.rels, /*lastSectionOnly*/ true);
        // Group by who feels it, then by whom it is about; the raw order is
        // whatever the blackboard happened to serialise.
        std::sort(g_ps.rels.begin(), g_ps.rels.end(),
                  [](const RelationVar& a, const RelationVar& b) {
                      std::string fa = PrettyCharacter(a.from), fb = PrettyCharacter(b.from);
                      if (fa != fb) return fa < fb;
                      return PrettyCharacter(a.to) < PrettyCharacter(b.to);
                  });
        for (const RelationVar& r : g_ps.rels) g_ps.relSel.push_back(r.value);
        g_ps.relOrig = g_ps.relSel;

        // Union the known catalogue with whatever this save actually holds, so
        // ids the catalogue has never seen still appear.
        {
            std::vector<std::string> have;
            for (const EditableVar& v : g_ps.vars)
                if (v.blackboard == "RunthroughCollectables" && v.kind == PropKind::Bool)
                    have.push_back(v.name);

            const char* const* k = KnownCollectibles();
            for (int i = 0; k[i]; ++i) g_ps.collIds.push_back(k[i]);
            for (const std::string& h : have) {
                if (!IsCollectibleId(h)) continue;
                bool known = false;
                for (const std::string& x : g_ps.collIds) if (x == h) { known = true; break; }
                if (!known) g_ps.collIds.push_back(h);
            }
            std::sort(g_ps.collIds.begin(), g_ps.collIds.end(),
                      [](const std::string& a, const std::string& b) {
                          int ra = CollectibleRank(a), rb = CollectibleRank(b);
                          if (ra != rb) return ra < rb;
                          return a < b;
                      });
            for (const std::string& id : g_ps.collIds) {
                bool on = false;
                for (const EditableVar& v : g_ps.vars)
                    if (v.name == id) { on = v.bVal; break; }
                g_ps.collSel.push_back(on);
            }
            g_ps.collOrig = g_ps.collSel;
        }
    }
    SetCursor(old);
    g_ps.loaded = true;
    Logf("PanelLoad id=%.12s parseOk=%d vars=%d rewind=%lld sections=%d",
         e->id.c_str(), (int)g_ps.parseOk, (int)g_ps.vars.size(),
         (long long)g_ps.rewind, (int)g_ps.sf.sections.size());
}

static void PanelBuildRows(const cat::Entry* e)
{
    g_ps.rows.clear();
    if (!e) return;

    auto add = [&](RowKind k, const std::wstring& l, const std::wstring& v,
                   COLORREF c, int vi) {
        PanelRow r; r.kind = k; r.label = l; r.value = v; r.valueColor = c; r.varIndex = vi;
        g_ps.rows.push_back(r);
    };

    add(RowKind::Note, e->note.empty() ? L"(no note)" : e->note, L"", g_th.text, -1);
    add(RowKind::Head, L"PROGRESS", L"", 0, -1);
    add(RowKind::Detail, L"Chapter",   Widen(PrettyChapter(e->chapter)),   g_th.text, -1);
    add(RowKind::Detail, L"Act",       Widen(PrettyAct(e->act)),           g_th.text, -1);
    add(RowKind::Detail, L"Character", Widen(PrettyCharacter(e->character)),
        CharColor(e->character), -1);
    add(RowKind::Detail, L"Play time", Widen(FormatPlayTime(e->playTime)), g_th.accent, -1);
    add(RowKind::Detail, L"Saved",     Widen(FormatSaveTime(e->saveTime)), g_th.text, -1);

    if (!g_ps.parseOk) {
        add(RowKind::Head, L"UNREADABLE", L"", 0, -1);
        add(RowKind::Detail, L"Status", L"This save could not be parsed.", g_th.warn, -1);
    } else {
        add(RowKind::Head, L"EDIT", L"", 0, -1);
        add(RowKind::Stepper, L"Rewind lives", L"", g_th.accent, -1);
        int shown = 0;
        for (size_t i = 0; i < g_ps.vars.size(); ++i) {
            if (!IsPresentableVar(g_ps.vars[i])) continue;
            add(RowKind::Toggle, Widen(PrettyVarName(g_ps.vars[i].name)), L"",
                g_th.text, (int)i);
            ++shown;
        }
        if (!shown)
            add(RowKind::Detail, L"Story flags", L"none yet at this point", g_th.dim, -1);

        int costumes = 0;
        for (size_t i = 0; i < g_ps.costumes.size(); ++i)
            if (g_ps.costumes[i].dlcCapable) ++costumes;
        if (costumes) {
            add(RowKind::Head, L"COSTUMES", L"", 0, -1);
            for (size_t i = 0; i < g_ps.costumes.size(); ++i) {
                const CostumeVar& c = g_ps.costumes[i];
                if (!c.dlcCapable) continue;
                add(RowKind::Costume, Widen(PrettyCharacter(c.character)),
                    L"", g_th.text, (int)i);
                if (!g_ps.expanded[i]) continue;

                // outfit state, only where the game is known to use more than one
                const char* const* st = CostumeStatesFor(c.baseName);
                int nst = 0; if (st) while (st[nst]) ++nst;
                if (nst > 1)
                    add(RowKind::CostumeState, L"Outfit state", L"", g_th.text, (int)i);

                for (size_t a = 0; a < g_ps.attrSel[i].size(); ++a) {
                    if (!AttributeStatesFor(g_ps.attrSel[i][a].first)) continue;
                    PanelRow r;
                    r.kind = RowKind::CostumeAttr;
                    r.label = Widen(g_ps.attrSel[i][a].first);
                    r.varIndex = (int)i;
                    r.value = std::to_wstring(a);      // attribute slot
                    r.valueColor = g_th.text;
                    g_ps.rows.push_back(r);
                }
            }
        }

        // Collectibles are plain booleans in the RunthroughCollectables
        // blackboard, so they patch in place exactly like the story flags.
        // --- positions -------------------------------------------------
        int pos = 0;
        for (const BlobVar& b : g_ps.blobs) if (IsCharacterActor(b.blackboard)) ++pos;
        if (pos) {
            add(RowKind::Group, L"POSITIONS", L"", 0, -3);
            if (g_ps.showPositions) {
                for (size_t i = 0; i < g_ps.blobs.size(); ++i) {
                    const BlobVar& b = g_ps.blobs[i];
                    if (!IsCharacterActor(b.blackboard)) continue;
                    std::wstring who = Widen(PrettyCharacter(b.blackboard));
                    if (b.name == "KW_LastKnownPosition") who += L" (last known)";
                    add(RowKind::Detail, who, L"", g_th.dim, -1);
                    int base = (b.kind == BlobKind::Transform) ? 4 : 0;
                    const wchar_t* ax[3] = { L"X", L"Y", L"Z" };
                    for (int k = 0; k < 3; ++k) {
                        PanelRow r;
                        r.kind = RowKind::Axis;
                        r.label = ax[k];
                        r.varIndex = (int)i;
                        r.value = std::to_wstring(base + k);
                        r.valueColor = g_th.text;
                        g_ps.rows.push_back(r);
                    }
                }
            }
        }

        // --- relationships ---------------------------------------------
        if (!g_ps.rels.empty()) {
            add(RowKind::Group, L"RELATIONSHIPS", L"", 0, -4);
            if (g_ps.showRelations) {
                for (size_t i = 0; i < g_ps.rels.size(); ++i) {
                    std::wstring l = Widen(PrettyCharacter(g_ps.rels[i].from)) +
                                     L"  \x2192  " + Widen(PrettyCharacter(g_ps.rels[i].to));
                    add(RowKind::Relation, l, L"", g_th.text, (int)i);
                }
            }
        }

        if (!g_ps.collIds.empty()) {
            int have = 0;
            for (bool b2 : g_ps.collSel) if (b2) ++have;
            wchar_t hdr[64];
            swprintf(hdr, 64, L"COLLECTIBLES   %d / %d", have, (int)g_ps.collIds.size());
            add(RowKind::Group, hdr, L"", 0, -2);
            if (g_ps.showCollectibles) {
                int lastRank = -1;
                for (size_t i = 0; i < g_ps.collIds.size(); ++i) {
                    int rk = CollectibleRank(g_ps.collIds[i]);
                    if (rk != lastRank) {
                        static const wchar_t* kNames[4] =
                            { L"Tarot cards", L"Clues", L"Map locations", L"Evidence" };
                        add(RowKind::Head, kNames[rk], L"", 0, -1);
                        lastRank = rk;
                    }
                    add(RowKind::Collect, Widen(PrettyCollectible(g_ps.collIds[i])),
                        L"", g_th.text, (int)i);
                }
            }
        }
    }

    add(RowKind::Head, L"FILE", L"", 0, -1);
    {
        wchar_t b[128];
        swprintf(b, 128, L"%d", e->sections);
        add(RowKind::Detail, L"Checkpoints", b, g_th.text, -1);
        swprintf(b, 128, L"%.2f MB", (double)e->size / (1024.0 * 1024.0));
        add(RowKind::Detail, L"Size", b, g_th.dim, -1);
        add(RowKind::Detail, L"Digest", Widen(e->digest), g_th.faint, -1);
        add(RowKind::Detail, L"Blob", Widen(e->id.substr(0, 16)) + L"\x2026", g_th.faint, -1);

        if (e->edited)
          add(RowKind::Detail, L"Edited", L"Yes", g_th.dim, -1);

        switch (g_ps.digestStatus)
        {
          case DigestStatus::Valid:
            add(RowKind::Detail, L"Checksum", L"Verified",
              RGB(25, 150, 70), -1);
            break;

          case DigestStatus::Invalid:
            add(RowKind::Detail, L"Checksum", L"Invalid",
              RGB(210, 50, 50), -1);
            break;

          case DigestStatus::Missing:
            add(RowKind::Detail, L"Checksum", L"Missing or malformed",
              g_th.editedBadge, -1);
            break;

          default:
            add(RowKind::Detail, L"Checksum", L"Verification unavailable",
              g_th.dim, -1);
            break;
        }
    }
}

static void PanelLayout()
{
    RECT rc; GetClientRect(g_panel, &rc);
    g_psHeroH = g_ps.rows.empty() ? 0 : S(132);
    int pad = S(16);
    int bh = S(30);
    int btnTop = rc.bottom - pad - bh;

    // Leave room for the custom scrollbar; without this the pills and toggles
    // on the right of each row sit underneath it.
    int gutter = g_panelBar.visible ? (g_panelBar.Width() + S(8)) : 0;
    int y = pad - g_ps.scroll + g_psHeroH;
    for (PanelRow& r : g_ps.rows) {
        int h = (r.kind == RowKind::Note) ? S(30)
              : (r.kind == RowKind::Head) ? S(28)
              : (r.kind == RowKind::Group) ? S(30)
              : (r.kind == RowKind::Toggle || r.kind == RowKind::Stepper ||
                 r.kind == RowKind::Costume || r.kind == RowKind::CostumeState ||
                 r.kind == RowKind::CostumeAttr || r.kind == RowKind::Axis ||
                 r.kind == RowKind::Relation || r.kind == RowKind::Collect) ? S(28)
              : S(24);
        r.r = { pad, y, rc.right - pad - gutter, y + h };
        y += h;
    }
    g_ps.contentH = y + g_ps.scroll + pad;

    int gap = S(6);
    int bw = (rc.right - 2 * pad - 2 * gap - gutter) / 3;
    g_ps.btnRevert    = { pad, btnTop, pad + bw, btnTop + bh };
    g_ps.btnSaveAs    = { pad + bw + gap, btnTop, pad + 2 * bw + gap, btnTop + bh };
    g_ps.btnOverwrite = { pad + 2 * bw + 2 * gap, btnTop, rc.right - pad, btnTop + bh };
}

static int PanelViewH()
{
    RECT rc; GetClientRect(g_panel, &rc);
    return (std::max)(1, (int)rc.bottom - S(56));
}

static void PanelUpdateScroll()
{
    RECT rc; GetClientRect(g_panel, &rc);
    int viewH = PanelViewH();
    int maxs = (std::max)(0, g_ps.contentH - viewH);
    if (g_ps.scroll > maxs) g_ps.scroll = maxs;
    if (g_ps.scroll < 0) g_ps.scroll = 0;
    RECT bar = rc; bar.bottom -= S(54);
    g_panelBar.Layout(bar, g_ps.contentH, viewH, g_ps.scroll);
}

// Small pencil glyph, drawn rather than shipped as an asset so it tracks the
// theme colour and the current zoom exactly.
static void DrawPencil(HDC dc, RECT r, COLORREF c)
{
    // A filled body running bottom-left to top-right, a nib triangle at the
    // tip and a squared eraser end - line art alone read as a plain tick.
    int w = r.right - r.left, h = r.bottom - r.top;
    int m = (std::max)(1, (std::min)(w, h) / 8);
    int L = r.left + m,  R = r.right - m;
    int T = r.top + m,   B = r.bottom - m;
    int t = (std::max)(2, (std::min)(w, h) / 4);   // barrel thickness

    HBRUSH br = CreateSolidBrush(c);
    HPEN   pn = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);

    // barrel: a quad along the diagonal
    POINT barrel[4] = {
        { L + t,     B         },
        { L,         B - t     },
        { R - t,     T         },
        { R,         T + t     },
    };
    Polygon(dc, barrel, 4);

    // nib: small triangle past the barrel end, pointing at the tip
    POINT nib[3] = { { L, B }, { L + t + t/2, B }, { L, B - t - t/2 } };
    Polygon(dc, nib, 3);

    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(br); DeleteObject(pn);

    // a short stroke under the nib reads as the drawn line
    HPEN pn2 = CreatePen(PS_SOLID, (std::max)(1, m), c);
    HGDIOBJ op2 = SelectObject(dc, pn2);
    MoveToEx(dc, r.left + m, r.bottom - 1, nullptr);
    LineTo(dc, r.left + w / 2, r.bottom - 1);
    SelectObject(dc, op2); DeleteObject(pn2);
}

static void DrawChevron(HDC dc, RECT row, bool open, COLORREF c)
{
    int cx = row.left + S(8), cy = (row.top + row.bottom) / 2;
    int r = S(4);
    POINT p[3];
    if (open) { p[0] = { cx - r, cy - r/2 }; p[1] = { cx + r, cy - r/2 }; p[2] = { cx, cy + r }; }
    else      { p[0] = { cx - r/2, cy - r }; p[1] = { cx + r, cy }; p[2] = { cx - r/2, cy + r }; }
    HBRUSH b = CreateSolidBrush(c); HPEN pn = CreatePen(PS_SOLID, 1, c);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pn);
    Polygon(dc, p, 3);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(b); DeleteObject(pn);
}

// Right-aligned value pill; clicking it cycles the underlying option.
static void DrawPill(HDC dc, RECT row, const std::wstring& text, bool changed)
{
    RECT b = { row.right - S(112), row.top + S(3), row.right, row.bottom - S(3) };
    ui::FillRound(dc, b, S(6), changed ? g_th.acc : g_th.btn,
                  changed ? g_th.acc : g_th.btnEdge);
    ui::TxtW(dc, text, b, g_f.smallBold,
             changed ? g_th.accText : g_th.btnText, DT_CENTER);
}

// Right-aligned  -  value  +  control.
static void DrawStepper(HDC dc, RECT row, const wchar_t* value, bool changed)
{
    RECT b = { row.right - S(140), row.top + S(3), row.right, row.bottom - S(3) };
    ui::FillRound(dc, b, S(6), g_th.btn, g_th.btnEdge);
    RECT minus = { b.left, b.top, b.left + S(34), b.bottom };
    RECT plus  = { b.right - S(34), b.top, b.right, b.bottom };
    ui::Txt(dc, L"\x2212", minus, g_f.bodyBold, g_th.dim, DT_CENTER);
    ui::Txt(dc, L"+", plus, g_f.bodyBold, g_th.dim, DT_CENTER);
    RECT vr = { minus.right, b.top, plus.left, b.bottom };
    ui::Txt(dc, value, vr, g_f.smallBold, changed ? g_th.editedBadge : g_th.accent, DT_CENTER);
}

static void DrawToggle(HDC dc, RECT row, bool on)
{
    int tw = S(42), th = S(20);
    RECT sw = { row.right - tw, row.top + (row.bottom - row.top - th) / 2, row.right, 0 };
    sw.bottom = sw.top + th;
    ui::FillRound(dc, sw, th / 2, on ? g_th.acc : g_th.btnDown,
                  on ? g_th.acc : g_th.btnEdge);
    int kn = th - S(6);
    RECT knob = { on ? sw.right - S(3) - kn : sw.left + S(3), sw.top + S(3), 0, 0 };
    knob.right = knob.left + kn; knob.bottom = knob.top + kn;
    ui::FillRound(dc, knob, kn / 2, on ? g_th.accText : g_th.faint,
                  on ? g_th.accText : g_th.faint);
}

static void PanelPaint(HDC dc, const RECT& rc)
{
    HBRUSH bg = CreateSolidBrush(g_th.card);
    FillRect(dc, &rc, bg); DeleteObject(bg);

    // Cast poster behind the panel: cover-fit, anchored top-left, so the image
    // always fills the panel and no edge is ever visible. Static - a moving
    // background behind dense text is a distraction, and the banner already
    // provides the motion.
    {
        const img::Image* mark = img::Get(ui::g_dark ? "poster_dark" : "poster_light");
        if (!mark) mark = img::Get("logo");
        int availW = rc.right - rc.left;
        int availH = rc.bottom;
        if (mark && availW > 8 && availH > 8) {
            // scale so BOTH axes are covered; overflow is cropped by the clip
            double sx = (double)availW / mark->w;
            double sy = (double)availH / mark->h;
            double sc = (sx > sy) ? sx : sy;
            int mw = (int)(mark->w * sc + 0.5);
            int mh = (int)(mark->h * sc + 0.5);
            if (mw < availW) mw = availW;
            if (mh < availH) mh = availH;

            img::Image band;
            band.w = availW; band.h = availH;
            band.px.assign((size_t)availW * availH, 0);
            img::DrawScaled(band, *mark, 0, 0, mw, mh);   // top-left anchored

            int br = GetRValue(g_th.card), bgc = GetGValue(g_th.card), bb = GetBValue(g_th.card);
            int strength = ui::g_dark ? 15 : 11;
            for (uint32_t& px : band.px) {
                int a = ((px >> 24) & 0xFF) * strength / 255;
                int r = (px >> 16) & 0xFF, g2 = (px >> 8) & 0xFF, b2 = px & 0xFF;
                int lum = (r * 30 + g2 * 59 + b2 * 11) / 100;
                r = (r + lum) / 2; g2 = (g2 + lum) / 2; b2 = (b2 + lum) / 2;
                px = 0xFF000000u
                   | ((uint32_t)((r  * a + br  * (255 - a)) / 255) << 16)
                   | ((uint32_t)((g2 * a + bgc * (255 - a)) / 255) << 8)
                   |  (uint32_t)((b2 * a + bb  * (255 - a)) / 255);
            }
            img::Blit(dc, 0, 0, band);
        }
    }

    if (g_ps.rows.empty()) {
        RECT r = rc; r.left += S(24); r.right -= S(24);
        ui::Txt(dc, L"Select a save to see its details.", r, g_f.body, g_th.dim,
                DT_CENTER | DT_WORDBREAK);
        return;
    }

    // Hero band: chapter art with the character portrait, scrolling with the
    // content so the panel reads as one surface.
    const cat::Entry* selEntry = g_cat.Find(g_ps.entryId);
    if (selEntry && g_psHeroH > 0) {
        int hy = S(16) - g_ps.scroll;
        int hx = S(16), hw = rc.right - S(32), hh = g_psHeroH - S(12);
        if (hy + hh > 0 && hy < rc.bottom - S(54) && hw > 0) {
            const img::Image* ban = img::BannerForAct(selEntry->act);
            const img::Image* face = img::FaceForCharacter(selEntry->character);
            img::Image hero;
            hero.w = hw; hero.h = hh;
            hero.px.assign((size_t)hw * hh, 0xFF000000u);
            if (ban) { img::DrawCover(hero, *ban); img::Darken(hero, 92); }
            else     img::Fill(hero, g_th.cardHot);
            if (face) {
                int fw = hh * face->w / face->h;
                img::DrawScaled(hero, *face, S(10), 0, fw, hh);
            }
            HRGN hr = CreateRoundRectRgn(hx, hy, hx + hw + 1, hy + hh + 1, S(10), S(10));
            HRGN clipr = CreateRectRgn(0, 0, rc.right, rc.bottom - S(54));
            CombineRgn(hr, hr, clipr, RGN_AND);
            SelectClipRgn(dc, hr);
            img::Blit(dc, hx, hy, hero);
            SelectClipRgn(dc, nullptr);
            DeleteObject(hr); DeleteObject(clipr);
        }
    }

    RECT clip = { 0, 0, rc.right, rc.bottom - S(54) };
    HRGN rgn = CreateRectRgn(clip.left, clip.top, clip.right, clip.bottom);
    SelectClipRgn(dc, rgn);

    for (const PanelRow& r : g_ps.rows) {
        if (r.r.bottom < clip.top || r.r.top > clip.bottom) continue;
        switch (r.kind) {
        case RowKind::Note: {
            RECT nr = r.r; nr.right -= S(30);
            ui::TxtW(dc, r.label, nr, g_f.h2, g_th.text, DT_LEFT);
            // pencil affordance: click to rename in place
            int pw = ui::TextW(dc, r.label, g_f.h2);
            int px2 = (std::min)(r.r.left + pw + S(10), r.r.right - S(24));
            RECT pr = { px2, r.r.top + S(4), px2 + S(20), r.r.top + S(24) };
            if (r.hot) ui::FillRound(dc, pr, S(5), g_th.cardHot, g_th.cardHot);
            DrawPencil(dc, pr, r.hot ? g_th.accent : g_th.faint);
            break;
        }
        case RowKind::Costume: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            bool changed = g_ps.costumeSel[i] != g_ps.costumeOrig[i] ||
                           g_ps.stateSel[i]   != g_ps.stateOrig[i]   ||
                           g_ps.attrSel[i]    != g_ps.attrOrig[i];
            DrawChevron(dc, r.r, g_ps.expanded[i], g_th.faint);
            RECT l = r.r; l.left += S(20); l.right -= S(120);
            ui::TxtW(dc, r.label, l, g_f.bodyBold,
                     changed ? g_th.editedBadge : g_th.text, DT_LEFT);
            const std::string& cur = g_ps.costumeSel[i];
            const wchar_t* lbl = cur.empty() ? L"Original"
                               : (cur == "50s" ? L"1950s" : L"1980s");
            DrawPill(dc, r.r, lbl, cur != g_ps.costumeOrig[i]);
            break;
        }
        case RowKind::CostumeState: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            RECT l = r.r; l.left += S(34); l.right -= S(120);
            bool ch = g_ps.stateSel[i] != g_ps.stateOrig[i];
            ui::TxtW(dc, r.label, l, g_f.small_, ch ? g_th.editedBadge : g_th.dim, DT_LEFT);
            DrawPill(dc, r.r, Widen(g_ps.stateSel[i]), ch);
            break;
        }
        case RowKind::CostumeAttr: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            size_t a = (size_t)_wtoi(r.value.c_str());
            if (a >= g_ps.attrSel[i].size()) break;
            RECT l = r.r; l.left += S(34); l.right -= S(120);
            bool ch = a < g_ps.attrOrig[i].size() &&
                      g_ps.attrSel[i][a].second != g_ps.attrOrig[i][a].second;
            ui::TxtW(dc, r.label, l, g_f.small_, ch ? g_th.editedBadge : g_th.dim, DT_LEFT);
            DrawPill(dc, r.r, Widen(g_ps.attrSel[i][a].second), ch);
            break;
        }
        case RowKind::Axis: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            size_t k = (size_t)_wtoi(r.value.c_str());
            RECT l = r.r; l.left += S(34); l.right -= S(150);
            bool ch = g_ps.blobSel[i][k] != g_ps.blobOrig[i][k];
            ui::TxtW(dc, r.label, l, g_f.small_, ch ? g_th.editedBadge : g_th.dim, DT_LEFT);
            wchar_t v[32];
            swprintf(v, 32, L"%.0f", (double)g_ps.blobSel[i][k]);
            DrawStepper(dc, r.r, v, ch);
            break;
        }
        case RowKind::Relation: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            RECT l = r.r; l.left += S(10); l.right -= S(150);
            bool ch = g_ps.relSel[i] != g_ps.relOrig[i];
            ui::TxtW(dc, r.label, l, g_f.small_, ch ? g_th.editedBadge : g_th.text, DT_LEFT);
            wchar_t v[32];
            swprintf(v, 32, L"%+d", g_ps.relSel[i]);
            DrawStepper(dc, r.r, v, ch);
            break;
        }
        case RowKind::Collect: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            int i = r.varIndex;
            bool on = g_ps.collSel[i];
            bool ch = on != g_ps.collOrig[i];
            RECT l = r.r; l.left += S(34); l.right -= S(56);
            ui::TxtW(dc, r.label, l, g_f.small_,
                     ch ? g_th.editedBadge : (on ? g_th.text : g_th.dim), DT_LEFT);
            DrawToggle(dc, r.r, on);
            break;
        }
        case RowKind::Group: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            bool open = r.varIndex == -3 ? g_ps.showPositions
                      : r.varIndex == -4 ? g_ps.showRelations
                                         : g_ps.showCollectibles;
            DrawChevron(dc, r.r, open, g_th.faint);
            RECT l = r.r; l.left += S(20);
            ui::TxtW(dc, r.label, l, g_f.smallBold, g_th.faint, DT_LEFT);
            break;
        }
        case RowKind::Head: {
            RECT h = r.r; h.top += S(8);
            ui::TxtW(dc, r.label, h, g_f.smallBold, g_th.faint, DT_LEFT);
            HPEN p = CreatePen(PS_SOLID, 1, g_th.sep);
            HGDIOBJ op = SelectObject(dc, p);
            MoveToEx(dc, r.r.left, r.r.bottom - S(2), nullptr);
            LineTo(dc, r.r.right, r.r.bottom - S(2));
            SelectObject(dc, op); DeleteObject(p);
            break;
        }
        case RowKind::Detail: {
            RECT l = r.r; l.right = l.left + S(108);
            ui::TxtW(dc, r.label, l, g_f.small_, g_th.dim, DT_LEFT);
            RECT v = r.r; v.left += S(112);
            ui::TxtW(dc, r.value, v, g_f.bodyBold, r.valueColor, DT_LEFT);
            break;
        }
        case RowKind::Stepper: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            RECT l = r.r; l.right -= S(120);
            ui::TxtW(dc, r.label, l, g_f.body, g_th.text, DT_LEFT);
            RECT b = { r.r.right - S(108), r.r.top + S(3), r.r.right, r.r.bottom - S(3) };
            ui::FillRound(dc, b, S(6), g_th.btn, g_th.btnEdge);
            RECT minus = { b.left, b.top, b.left + S(30), b.bottom };
            RECT plus  = { b.right - S(30), b.top, b.right, b.bottom };
            ui::Txt(dc, L"\x2212", minus, g_f.bodyBold, g_th.dim, DT_CENTER);
            ui::Txt(dc, L"+", plus, g_f.bodyBold, g_th.dim, DT_CENTER);
            wchar_t v[32]; swprintf(v, 32, L"%lld", (long long)g_ps.rewind);
            RECT vr = { minus.right, b.top, plus.left, b.bottom };
            ui::Txt(dc, v, vr, g_f.bodyBold,
                    g_ps.rewind != g_ps.origRewind ? g_th.editedBadge : g_th.accent, DT_CENTER);
            break;
        }
        case RowKind::Toggle: {
            if (r.hot) ui::FillRound(dc, r.r, S(6), g_th.cardHot, g_th.cardHot);
            RECT l = r.r; l.right -= S(56);
            bool changed = (r.varIndex >= 0 &&
                            (size_t)r.varIndex < g_ps.origBools.size() &&
                            g_ps.boolVals[r.varIndex] != g_ps.origBools[r.varIndex]);
            ui::TxtW(dc, r.label, l, g_f.body,
                     changed ? g_th.editedBadge : g_th.text, DT_LEFT);
            DrawToggle(dc, r.r, g_ps.boolVals[r.varIndex]);
            break;
        }
        }
    }
    SelectClipRgn(dc, nullptr);
    DeleteObject(rgn);

    g_panelBar.Paint(dc);

    // action bar
    bool d = g_ps.dirty();
    struct B { const RECT* r; const wchar_t* cap; bool on; bool accent; bool hot; };
    B bs[3] = {
        { &g_ps.btnRevert,    L"Revert",       d, false, g_ps.hotRevert },
        { &g_ps.btnSaveAs,    L"Save as copy", d, false, g_ps.hotSaveAs },
        { &g_ps.btnOverwrite, L"Overwrite",    d, true,  g_ps.hotOverwrite },
    };
    for (const B& b : bs) {
        COLORREF fill = !b.on ? g_th.btn
                      : b.accent ? (b.hot ? g_th.accHot : g_th.acc)
                                 : (b.hot ? g_th.btnHot : g_th.btn);
        COLORREF edge = (!b.on || !b.accent) ? g_th.btnEdge : fill;
        COLORREF txt  = !b.on ? g_th.btnDis : (b.accent ? g_th.accText : g_th.btnText);
        ui::FillRound(dc, *b.r, S(7), fill, edge);
        ui::Txt(dc, b.cap, *b.r, g_f.smallBold, txt, DT_CENTER);
    }
}

// Rebuild the current save with the panel's pending edits applied.
static bool PanelBuildEdited(std::vector<uint8_t>& out, SaveFile& sfOut)
{
    if (ParseFile(g_cat.blobPath(g_ps.entryId), sfOut) != ParseResult::Ok) return false;

    if (g_ps.rewind != g_ps.origRewind)
        if (!SetJsonInt(sfOut, "rewindLives", g_ps.rewind)) return false;

    // Full scan: a flag lives in every section that was written after it was
    // set, and all of them must agree.
    std::vector<EditableVar> full;
    CollectEditableVars(sfOut, full, /*lastSectionOnly*/ false);

    for (size_t i = 0; i < g_ps.vars.size(); ++i) {
        if (!IsPresentableVar(g_ps.vars[i])) continue;
        if (i >= g_ps.boolVals.size() || i >= g_ps.origBools.size()) continue;
        if (g_ps.boolVals[i] == g_ps.origBools[i]) continue;
        for (EditableVar& fv : full) {
            if (fv.blackboard != g_ps.vars[i].blackboard) continue;
            if (fv.name != g_ps.vars[i].name) continue;
            if (!SetVarBool(sfOut, fv, g_ps.boolVals[i])) return false;
            break;
        }
    }

    // Costumes need their own full scan, for the same reason: the string is
    // repeated in every section written after the character last changed.
    bool anyCostume = false;
    for (size_t i = 0; i < g_ps.costumeSel.size() && i < g_ps.costumeOrig.size(); ++i)
        if (g_ps.costumeSel[i] != g_ps.costumeOrig[i] ||
            g_ps.stateSel[i]   != g_ps.stateOrig[i]   ||
            g_ps.attrSel[i]    != g_ps.attrOrig[i]) { anyCostume = true; break; }
    if (anyCostume) {
        std::vector<CostumeVar> fullC;
        CollectCostumes(sfOut, fullC, false);
        for (size_t i = 0; i < g_ps.costumes.size(); ++i) {
            if (i >= g_ps.costumeSel.size()) break;
            if (g_ps.costumeSel[i] == g_ps.costumeOrig[i] &&
                g_ps.stateSel[i]   == g_ps.stateOrig[i]   &&
                g_ps.attrSel[i]    == g_ps.attrOrig[i]) continue;
            for (CostumeVar& fc : fullC) {
                if (fc.baseName != g_ps.costumes[i].baseName) continue;
                if (!SetCostumeFull(sfOut, fc, g_ps.costumeSel[i],
                                    g_ps.stateSel[i], g_ps.attrSel[i])) {
                    // padding would not fit; leave the save untouched
                    return false;
                }
                break;
            }
        }
    }
    if (!Rebuild(sfOut, out))
      return false;

    return RepairDigest(out, sfOut);
}

// Inline rename. A modal prompt for a one-word note felt detached from the
// row it edits, so the note becomes an EDIT control in place.
static LRESULT CALLBACK NoteEditProc(HWND h, UINT m, WPARAM w, LPARAM l);

static void CommitNoteEdit(bool keep)
{
    if (!g_noteEdit) return;
    HWND e = g_noteEdit;
    g_noteEdit = nullptr;                 // guard against re-entry from focus loss
    if (keep) {
        wchar_t buf[512] = {0};
        GetWindowTextW(e, buf, 512);
        std::wstring note = SanitizeNote(buf);
        if (!note.empty()) {
            g_cat.SetNote(g_ps.entryId, note);
            std::string keepId = g_ps.entryId;
            ReloadAll();
            for (size_t i = 0; i < g_view.size(); ++i)
                if (g_cat.entries()[g_view[i]].id == keepId) { g_sel = (int)i; break; }
            PanelBuildRows(g_cat.Find(keepId));
            PanelLayout();
            SetStatus(L"Note updated.", false);
        }
    }
    DestroyWindow(e);
    SetFocus(g_panel);
    InvalidateRect(g_panel, nullptr, TRUE);
    InvalidateRect(g_tiles, nullptr, TRUE);
}

static LRESULT CALLBACK NoteEditProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_KEYDOWN) {
        if (w == VK_RETURN) { CommitNoteEdit(true);  return 0; }
        if (w == VK_ESCAPE) { CommitNoteEdit(false); return 0; }
    }
    if (m == WM_CHAR && (w == VK_RETURN || w == VK_ESCAPE)) return 0;  // no beep
    if (m == WM_KILLFOCUS) { CommitNoteEdit(true); return 0; }
    return CallWindowProcW(g_oldEditProc, h, m, w, l);
}

static void BeginNoteEdit(const RECT& row)
{
    if (g_noteEdit) return;
    const cat::Entry* e = g_cat.Find(g_ps.entryId);
    if (!e) return;
    g_noteEdit = CreateWindowExW(0, L"EDIT", e->note.c_str(),
                                 WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                 row.left, row.top, row.right - row.left - S(28),
                                 S(26), g_panel, (HMENU)3001, ui::g_inst, nullptr);
    if (!g_noteEdit) return;
    SendMessageW(g_noteEdit, WM_SETFONT, (WPARAM)g_f.h2, TRUE);
    SendMessageW(g_noteEdit, EM_SETSEL, 0, -1);
    g_oldEditProc = (WNDPROC)SetWindowLongPtrW(g_noteEdit, GWLP_WNDPROC, (LONG_PTR)NoteEditProc);
    SetFocus(g_noteEdit);
}

static void PanelRevert()
{
    g_ps.boolVals   = g_ps.origBools;
    g_ps.rewind     = g_ps.origRewind;
    g_ps.costumeSel = g_ps.costumeOrig;
    g_ps.stateSel   = g_ps.stateOrig;
    g_ps.attrSel    = g_ps.attrOrig;
    g_ps.blobSel    = g_ps.blobOrig;
    g_ps.relSel     = g_ps.relOrig;
    g_ps.collSel    = g_ps.collOrig;
    PanelBuildRows(g_cat.Find(g_ps.entryId));
    PanelLayout();
    InvalidateRect(g_panel, nullptr, TRUE);
    InvalidateRect(g_tiles, nullptr, TRUE);
    SetStatus(L"Reverted pending changes. "
              L"(The EDITED badge marks how the entry was created, so it stays.)",
              false);
}

static void PanelSaveAs()
{
    if (!g_ps.dirty()) return;
    const cat::Entry* e = g_cat.Find(g_ps.entryId);
    if (!e) return;

    std::wstring note = e->note + L" (edited)";
    if (!ui::Prompt(g_main, L"Save edited copy", L"Note for the new save:", note, L"Save"))
        return;
    note = SanitizeNote(note);
    if (note.empty()) note = e->note + L" (edited)";

    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    std::vector<uint8_t> out; SaveFile sf;
    bool ok = PanelBuildEdited(out, sf);
    SetCursor(old);
    if (!ok) { SetStatus(L"Rebuild failed \x2014 nothing was written.", true); return; }

    std::string id = g_cat.Add(out, note, sf, true, g_ps.entryId, L"");
    if (id.empty()) { SetStatus(L"Could not store the edited save.", true); return; }
    PanelResetState();
    ReloadAll();
    int at = -1;
    for (size_t i = 0; i < g_view.size(); ++i)
        if (g_cat.entries()[g_view[i]].id == id) { at = (int)i; g_sel = at; break; }
    InvalidateRect(g_tiles, nullptr, TRUE);
    PanelSync();
    sfx::Play(sfx::Cue::Confirm);
    SetStatus(L"Saved as a new entry.", false);

    // Editing writes to the catalog, not to the game. Offer the second step
    // rather than leaving it to be discovered.
    if (at >= 0 && ui::Confirm(g_main, L"Load it now?",
            L"The edited save is in your catalog. Load it into the game so you "
            L"can try it?", L"Load now", false))
        DoActivate(at);
}

static void PanelOverwrite()
{
    if (!g_ps.dirty()) return;
    const cat::Entry* e = g_cat.Find(g_ps.entryId);
    if (!e) return;

    std::wstring msg = L"Overwrite this catalog entry with your changes?\n\n\x201C"
                     + e->note + L"\x201D\n\n"
                       L"The original contents are replaced and cannot be recovered. "
                       L"Use Save as copy if you want to keep both.";
    if (!ui::Confirm(g_main, L"Overwrite save", msg, L"Overwrite", true)) return;

    HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    std::vector<uint8_t> out; SaveFile sf;
    bool ok = PanelBuildEdited(out, sf);
    SetCursor(old);
    if (!ok) { SetStatus(L"Rebuild failed \x2014 nothing was written.", true); return; }

    std::string nid = g_cat.ReplaceContent(g_ps.entryId, out, sf, true);
    if (nid.empty()) { SetStatus(L"Could not write the edited save.", true); return; }
    PanelResetState();
    ReloadAll();
    int at = -1;
    for (size_t i = 0; i < g_view.size(); ++i)
        if (g_cat.entries()[g_view[i]].id == nid) { at = (int)i; g_sel = at; break; }
    InvalidateRect(g_tiles, nullptr, TRUE);
    PanelSync();
    sfx::Play(sfx::Cue::Confirm);
    SetStatus(L"Entry overwritten.", false);

    if (at >= 0 && ui::Confirm(g_main, L"Load it now?",
            L"The entry has been updated in your catalog. Load it into the game "
            L"so you can try it?", L"Load now", false))
        DoActivate(at);
}

static LRESULT CALLBACK PanelProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_CTLCOLOREDIT: {
        // the inline note editor is a child of the panel, so the panel owns its
        // colours; without this it paints white on a dark surface
        HDC dc = (HDC)w;
        SetTextColor(dc, g_th.text);
        SetBkColor(dc, g_th.editBg);
        static HBRUSH br = nullptr;
        if (br) DeleteObject(br);
        br = CreateSolidBrush(g_th.editBg);
        return (LRESULT)br;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);
        PanelPaint(mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (g_panelBar.dragging) {
            int np = g_panelBar.DragTo(p.y, g_ps.contentH, PanelViewH());
            if (np >= 0 && np != g_ps.scroll) {
                g_ps.scroll = np;
                PanelLayout(); PanelUpdateScroll();
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        bool ch = false;
        {
            bool hb = g_panelBar.visible && PtInRect(&g_panelBar.track, p);
            if (hb != g_panelBar.hot) { g_panelBar.hot = hb; ch = true; }
        }
        for (PanelRow& r : g_ps.rows) {
            bool hot = (r.kind != RowKind::Head && r.kind != RowKind::Detail) &&
                       PtInRect(&r.r, p) != FALSE;
            if (hot != r.hot) { r.hot = hot; ch = true; }
        }
        bool a = PtInRect(&g_ps.btnRevert, p) != FALSE;
        bool b = PtInRect(&g_ps.btnSaveAs, p) != FALSE;
        bool c = PtInRect(&g_ps.btnOverwrite, p) != FALSE;
        if (a != g_ps.hotRevert || b != g_ps.hotSaveAs || c != g_ps.hotOverwrite) {
            g_ps.hotRevert = a; g_ps.hotSaveAs = b; g_ps.hotOverwrite = c; ch = true;
        }
        if (ch) InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        for (PanelRow& r : g_ps.rows) r.hot = false;
        g_ps.hotRevert = g_ps.hotSaveAs = g_ps.hotOverwrite = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (g_panelBar.visible && PtInRect(&g_panelBar.track, p)) {
            if (PtInRect(&g_panelBar.thumb, p)) {
                g_panelBar.dragging = true;
                g_panelBar.dragOffset = p.y - g_panelBar.thumb.top;
                SetCapture(h);
            }
            return 0;
        }
        if (g_ps.dirty()) {
            if (PtInRect(&g_ps.btnRevert, p))    { sfx::Play(sfx::Cue::Close);
                                                   PanelRevert();    return 0; }
            if (PtInRect(&g_ps.btnSaveAs, p))    { sfx::Play(sfx::Cue::Click);
                                                   PanelSaveAs();    return 0; }
            if (PtInRect(&g_ps.btnOverwrite, p)) { sfx::Play(sfx::Cue::Click);
                                                   PanelOverwrite(); return 0; }
        }
        for (PanelRow& r : g_ps.rows) {
            if (!PtInRect(&r.r, p)) continue;
            if (r.kind == RowKind::Note) {
                sfx::Play(sfx::Cue::Open);
                BeginNoteEdit(r.r);
            } else if (r.kind == RowKind::Group) {
                sfx::Play(sfx::Cue::Open);
                if (r.varIndex == -3)      g_ps.showPositions   = !g_ps.showPositions;
                else if (r.varIndex == -4) g_ps.showRelations   = !g_ps.showRelations;
                else                       g_ps.showCollectibles = !g_ps.showCollectibles;
                PanelBuildRows(g_cat.Find(g_ps.entryId));
                PanelLayout(); PanelUpdateScroll();
                InvalidateRect(h, nullptr, TRUE);
            } else if (r.kind == RowKind::Costume && r.varIndex >= 0) {
                int i = r.varIndex;
                if (p.x >= r.r.right - S(112)) {
                    sfx::Play(sfx::Cue::Step);
                    std::string& v = g_ps.costumeSel[i];    // pill: cycle variant
                    v = v.empty() ? "50s" : (v == "50s" ? "80s" : "");
                    InvalidateRect(h, nullptr, FALSE);
                } else {
                    sfx::Play(sfx::Cue::Open);
                    g_ps.expanded[i] = !g_ps.expanded[i];   // row: expand
                    PanelBuildRows(g_cat.Find(g_ps.entryId));
                    PanelLayout(); PanelUpdateScroll();
                    InvalidateRect(h, nullptr, TRUE);
                }
            } else if (r.kind == RowKind::CostumeState && r.varIndex >= 0) {
                sfx::Play(sfx::Cue::Step);
                int i = r.varIndex;
                const char* const* st = CostumeStatesFor(g_ps.costumes[i].baseName);
                if (st) {
                    int n = 0; while (st[n]) ++n;
                    int cur = 0;
                    for (int k = 0; k < n; ++k)
                        if (g_ps.stateSel[i] == st[k]) { cur = k; break; }
                    g_ps.stateSel[i] = st[(cur + 1) % n];
                    InvalidateRect(h, nullptr, FALSE);
                }
            } else if (r.kind == RowKind::CostumeAttr && r.varIndex >= 0) {
                sfx::Play(sfx::Cue::Step);
                int i = r.varIndex;
                size_t a = (size_t)_wtoi(r.value.c_str());
                if (a < g_ps.attrSel[i].size()) {
                    const char* const* st = AttributeStatesFor(g_ps.attrSel[i][a].first);
                    if (st) {
                        int n = 0; while (st[n]) ++n;
                        int cur = 0;
                        for (int k = 0; k < n; ++k)
                            if (g_ps.attrSel[i][a].second == st[k]) { cur = k; break; }
                        g_ps.attrSel[i][a].second = st[(cur + 1) % n];
                        InvalidateRect(h, nullptr, FALSE);
                    }
                }
            } else if (r.kind == RowKind::Axis && r.varIndex >= 0) {
                sfx::Play(sfx::Cue::Step);
                int i = r.varIndex;
                size_t k = (size_t)_wtoi(r.value.c_str());
                // 100 uu = 1 m; Shift moves ten times as far
                float step = (GetKeyState(VK_SHIFT) & 0x8000) ? 1000.0f : 100.0f;
                RECT b = { r.r.right - S(140), r.r.top, r.r.right, r.r.bottom };
                if (p.x >= b.left && p.x < b.left + S(34))      g_ps.blobSel[i][k] -= step;
                else if (p.x > b.right - S(34) && p.x <= b.right) g_ps.blobSel[i][k] += step;
                InvalidateRect(h, nullptr, FALSE);
            } else if (r.kind == RowKind::Relation && r.varIndex >= 0) {
                sfx::Play(sfx::Cue::Step);
                int i = r.varIndex;
                int step = (GetKeyState(VK_SHIFT) & 0x8000) ? 25 : 5;
                RECT b = { r.r.right - S(140), r.r.top, r.r.right, r.r.bottom };
                if (p.x >= b.left && p.x < b.left + S(34))
                    g_ps.relSel[i] = (std::max)(-100, g_ps.relSel[i] - step);
                else if (p.x > b.right - S(34) && p.x <= b.right)
                    g_ps.relSel[i] = (std::min)(100, g_ps.relSel[i] + step);
                InvalidateRect(h, nullptr, FALSE);
            } else if (r.kind == RowKind::Collect && r.varIndex >= 0) {
                g_ps.collSel[r.varIndex] = !g_ps.collSel[r.varIndex];
                sfx::Play(g_ps.collSel[r.varIndex] ? sfx::Cue::Toggle : sfx::Cue::ToggleOff);
                PanelBuildRows(g_cat.Find(g_ps.entryId));   // header count moves
                PanelLayout();
                InvalidateRect(h, nullptr, TRUE);
            } else if (r.kind == RowKind::Toggle && r.varIndex >= 0) {
                g_ps.boolVals[r.varIndex] = !g_ps.boolVals[r.varIndex];
                sfx::Play(g_ps.boolVals[r.varIndex] ? sfx::Cue::Toggle : sfx::Cue::ToggleOff);
                InvalidateRect(h, nullptr, FALSE);
            } else if (r.kind == RowKind::Stepper) {
                sfx::Play(sfx::Cue::Step);
                RECT b = { r.r.right - S(108), r.r.top, r.r.right, r.r.bottom };
                if (p.x >= b.left && p.x < b.left + S(30)) {
                    if (g_ps.rewind > 0) --g_ps.rewind;
                } else if (p.x > b.right - S(30) && p.x <= b.right) {
                    if (g_ps.rewind < 99) ++g_ps.rewind;
                }
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) { ApplyZoomDelta(GET_WHEEL_DELTA_WPARAM(w)); return 0; }
        RECT rc; GetClientRect(h, &rc);
        int viewH = rc.bottom - S(54);
        int maxs = (std::max)(0, g_ps.contentH - viewH);
        int d = GET_WHEEL_DELTA_WPARAM(w);
        int np = (std::max)(0, (std::min)(g_ps.scroll - (d / WHEEL_DELTA) * S(48), maxs));
        if (np != g_ps.scroll) {
            g_ps.scroll = np;
            PanelLayout(); PanelUpdateScroll();
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (g_panelBar.dragging) { g_panelBar.dragging = false; ReleaseCapture();
                                   InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Called whenever the selection changes.
// The main loop must not run IsDialogMessage while the inline editor has
// focus: it converts Enter and Escape into WM_COMMAND IDOK / IDCANCEL on the
// main window, which committed nothing and closed the app respectively.
bool NoteEditHasFocus()
{
    return g_noteEdit && IsWindow(g_noteEdit) &&
           (GetFocus() == g_noteEdit);
}

static void PanelSync()
{
    const cat::Entry* e = nullptr;
    if (g_sel >= 0 && g_sel < (int)g_view.size()) e = &g_cat.entries()[g_view[g_sel]];
    if (e && g_ps.loaded && g_ps.entryId == e->id) return;
    PanelLoad(e);
    PanelBuildRows(e);
    PanelLayout();
    PanelUpdateScroll();
    PanelLayout();          // re-run now that scrollbar visibility is known
    PanelUpdateScroll();
    InvalidateRect(g_panel, nullptr, TRUE);
}

// ===========================================================================
//  Tile list
// ===========================================================================
static int TileContentH() { return (int)g_view.size() * g_lay.tileH + S(8); }

static void UpdateScroll()
{
    RECT rc; GetClientRect(g_tiles, &rc);
    int total = TileContentH();
    int maxs = (std::max)(0, total - (int)rc.bottom);
    if (g_scroll > maxs) g_scroll = maxs;
    if (g_scroll < 0) g_scroll = 0;
    g_tileBar.Layout(rc, total, rc.bottom, g_scroll);
}

// Right edge available to a tile: the custom scrollbar lives in a gutter, and
// drawing tiles under it put the bar on top of the delete button.
static int TileRight(const RECT& client)
{
    int gutter = g_tileBar.visible ? (g_tileBar.Width() + S(8)) : 0;
    return client.right - S(6) - gutter;
}

static RECT DelRectFor(const RECT& tile)
{
    int sz = S(22);
    RECT r = { tile.right - S(12) - sz, tile.top + S(12), tile.right - S(12), tile.top + S(12) + sz };
    return r;
}

static void PaintTiles(HDC dc, const RECT& rc)
{
    HBRUSH bg = CreateSolidBrush(g_th.bg);
    FillRect(dc, &rc, bg); DeleteObject(bg);

    if (g_view.empty()) {
        const wchar_t* msg = g_cat.entries().empty()
            ? L"Your catalog is empty.\nPlay to a point you want to keep, then Capture."
            : L"Nothing matches that filter.";
        RECT r = rc; r.left += S(30); r.right -= S(30);
        ui::Txt(dc, msg, r, g_f.body, g_th.dim, DT_CENTER | DT_WORDBREAK);
        return;
    }

    int y = -g_scroll + S(4);
    for (int i = 0; i < (int)g_view.size(); ++i, y += g_lay.tileH) {
        if (y + g_lay.tileH < 0) continue;
        if (y > rc.bottom) break;

        const cat::Entry& e = g_cat.entries()[g_view[i]];
        bool live = (e.id == g_liveId);

        RECT t = { S(6), y, TileRight(rc), y + g_lay.tileH - S(6) };
        COLORREF fill = (i == g_sel) ? g_th.cardSel : (i == g_hot ? g_th.cardHot : g_th.card);
        COLORREF edge = live ? g_th.acc : g_th.edge;
        ui::FillRound(dc, t, S(10), fill, edge);

        int tw = t.right - t.left, th = t.bottom - t.top;
        int faceW = 0;

        // Chapter art behind the row, with the character portrait at the left.
        // Composited in software, then blitted through a rounded clip region so
        // the corners match the card beneath it.
        const img::Image* ban = img::BannerForAct(e.act);
        const img::Image* face = img::FaceForCharacter(e.character);
        if ((ban || face) && tw > 0 && th > 0) {
            img::Image tile;
            tile.w = tw; tile.h = th;
            tile.px.assign((size_t)tw * th, 0xFF000000u);
            if (ban) {
                img::DrawCover(tile, *ban);
                // Dark enough for light text, and darker still on the left where
                // the note sits. Selected rows keep a little more brightness.
                img::Darken(tile, (i == g_sel) ? 118 : 140);
                img::ScrimLeft(tile, tw * 3 / 4, 150);
            } else {
                img::Fill(tile, fill);
            }
            if (face) {
                faceW = th * face->w / face->h;
                img::DrawScaled(tile, *face, 0, 0, faceW, th);
                // feather the portrait's right edge into the art
                for (int fx = faceW - S(14); fx < faceW; ++fx) {
                    if (fx < 0 || fx >= tw) continue;
                    int a = (faceW - fx) * 255 / (S(14) ? S(14) : 1);
                    for (int fy = 0; fy < th; ++fy) {
                        uint32_t& px = tile.px[(size_t)fy * tw + fx];
                        uint32_t bg = 0xFF000000u;
                        int r1 = ((px >> 16) & 0xFF) * a / 255 + ((bg >> 16) & 0xFF) * (255 - a) / 255;
                        int g1 = ((px >> 8)  & 0xFF) * a / 255;
                        int b1 = ( px        & 0xFF) * a / 255;
                        px = 0xFF000000u | ((uint32_t)r1 << 16) | ((uint32_t)g1 << 8) | (uint32_t)b1;
                    }
                }
            }
            // Glass pane on the selected row: it marks the current choice and
            // the drifting sheen keeps it alive without animating the whole
            // list.
            if (i == g_sel) {
                double gt = GetTickCount64() / 1000.0;
                float sweep = 0.5f + 0.62f * (float)sin(gt * 0.13);
                img::GlassOverlay(tile, sweep);
            }

            HRGN rgn = CreateRoundRectRgn(t.left, t.top, t.right + 1, t.bottom + 1,
                                          S(10), S(10));
            SelectClipRgn(dc, rgn);
            img::Blit(dc, t.left, t.top, tile);
            SelectClipRgn(dc, nullptr);
            DeleteObject(rgn);

            // Loaded and selected must not both be blue. Loaded keeps the
            // accent; selection uses the character's own colour, which doubles
            // as the colour coding that used to live in the chip.
            COLORREF oc = live ? g_th.acc
                        : (i == g_sel ? CharColor(e.character) : g_th.edge);
            HPEN pen = CreatePen(PS_SOLID, (live || i == g_sel) ? 2 : 1, oc);
            HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
            HGDIOBJ op = SelectObject(dc, pen);
            RoundRect(dc, t.left, t.top, t.right, t.bottom, S(10), S(10));
            SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);
        }

        // Character colour bar, hard against the left edge and over the
        // portrait, so the row is identifiable at a glance without reading.
        COLORREF cc = CharColor(e.character);
        {
            RECT bar = { t.left + S(2), t.top + S(8), t.left + S(6), t.bottom - S(8) };
            ui::FillRound(dc, bar, S(2), cc, cc);
        }

        int tx = t.left + (faceW ? faceW + S(12) : S(18));
        int delW = S(34);

        // line 1: note + badges
        std::wstring note = e.note.empty() ? L"(no note)" : e.note;
        int noteW = ui::TextW(dc, note, g_f.h2);
        RECT l1 = { tx, t.top + S(10), t.right - delW - S(90), t.top + S(34) };
        ui::TxtW(dc, note, l1, g_f.h2, ban ? RGB(0xF2,0xF4,0xF8) : g_th.text, DT_LEFT);

        int bx = tx + (std::min)(noteW, (int)(l1.right - l1.left)) + S(10);
        if (live)     bx += ui::Badge(dc, bx, t.top + S(13), S(18), L"LOADED",
                                      g_th.acc, g_th.accText) + S(6);
        if (e.edited) bx += ui::Badge(dc, bx, t.top + S(13), S(18), L"EDITED",
                                      g_th.editedBadge, g_th.accText) + S(6);

        // line 2: chapter / act / character
        std::wstring sub = Widen(PrettyChapter(e.chapter));
        std::string act = PrettyAct(e.act);
        if (act != "-") sub += L"  \x00B7  " + Widen(act);
        std::string ch = PrettyCharacter(e.character);
        if (ch != "-") sub += L"  \x00B7  " + Widen(ch);
        RECT l2 = { tx, t.top + S(34), t.right - delW - S(12), t.top + S(54) };
        ui::TxtW(dc, sub, l2, g_f.small_, ban ? RGB(0xC8,0xCE,0xD8) : g_th.dim, DT_LEFT);

        // line 3: playtime / rewinds / saved
        std::wstring l3s = Widen(FormatPlayTime(e.playTime));
        wchar_t rb[64];
        swprintf(rb, 64, L"  \x00B7  %lld rewind%ls", (long long)e.rewindLives,
                 e.rewindLives == 1 ? L"" : L"s");
        l3s += rb;
        l3s += L"  \x00B7  " + Widen(FormatSaveTime(e.saveTime));
        RECT l3 = { tx, t.top + S(54), t.right - delW - S(12), t.top + S(74) };
        ui::TxtW(dc, l3s, l3, g_f.small_, ban ? RGB(0x9A,0xA2,0xB0) : g_th.faint, DT_LEFT);

        // per-tile delete
        RECT dr = DelRectFor(t);
        bool dh = (i == g_hotDel);
        if (dh) ui::FillRound(dc, dr, S(6), g_th.danger, g_th.danger);
        RECT x = { dr.left + S(7), dr.top + S(7), dr.right - S(7), dr.bottom - S(7) };
        ui::DrawX(dc, x, dh ? g_th.dangerText : (ban ? RGB(0xB6,0xBD,0xC8) : g_th.faint),
                  (std::max)(1, S(2)));
    }
    g_tileBar.Paint(dc);
}

static void ScrollTo(int pos)
{
    RECT rc; GetClientRect(g_tiles, &rc);
    int maxs = (std::max)(0, TileContentH() - (int)rc.bottom);
    pos = (std::max)(0, (std::min)(pos, maxs));
    if (pos == g_scroll) return;
    g_scroll = pos;
    UpdateScroll();
    InvalidateRect(g_tiles, nullptr, FALSE);
}

static int HitTile(int my, RECT* tileOut)
{
    int yy = my + g_scroll - S(4);
    if (yy < 0) return -1;
    int idx = yy / g_lay.tileH;
    if (idx >= (int)g_view.size()) return -1;
    if (tileOut) {
        RECT rc; GetClientRect(g_tiles, &rc);
        int top = idx * g_lay.tileH - g_scroll + S(4);
        *tileOut = { S(6), top, TileRight(rc), top + g_lay.tileH - S(6) };
    }
    return idx;
}

static LRESULT CALLBACK TileProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);
        PaintTiles(mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (g_tileBar.dragging) {
            RECT rc; GetClientRect(h, &rc);
            int np = g_tileBar.DragTo(p.y, TileContentH(), rc.bottom);
            if (np >= 0) ScrollTo(np);
            return 0;
        }
        {
            bool hb = g_tileBar.visible && PtInRect(&g_tileBar.track, p);
            if (hb != g_tileBar.hot) { g_tileBar.hot = hb; InvalidateRect(h, nullptr, FALSE); }
        }
        RECT t;
        int idx = HitTile(p.y, &t);
        int hotDel = -1;
        if (idx >= 0) { RECT dr = DelRectFor(t); if (PtInRect(&dr, p)) hotDel = idx; }
        if (idx != g_hot || hotDel != g_hotDel) {
            g_hot = idx; g_hotDel = hotDel;
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
            TrackMouseEvent(&tme);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (g_tileBar.dragging) { g_tileBar.dragging = false; ReleaseCapture();
                                  InvalidateRect(h, nullptr, FALSE); }
        return 0;
    case WM_MOUSELEAVE:
        if (g_hot != -1 || g_hotDel != -1 || g_tileBar.hot) {
            g_hot = g_hotDel = -1; g_tileBar.hot = false;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        SetFocus(h);
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (g_tileBar.visible && PtInRect(&g_tileBar.track, p)) {
            if (PtInRect(&g_tileBar.thumb, p)) {
                g_tileBar.dragging = true;
                g_tileBar.dragOffset = p.y - g_tileBar.thumb.top;
                SetCapture(h);
            } else {                      // page toward the click
                RECT rc; GetClientRect(h, &rc);
                ScrollTo(g_scroll + (p.y < g_tileBar.thumb.top ? -rc.bottom : rc.bottom));
            }
            return 0;
        }
        RECT t;
        int idx = HitTile(p.y, &t);
        if (idx < 0) return 0;
        RECT dr = DelRectFor(t);
        if (PtInRect(&dr, p)) { sfx::Play(sfx::Cue::Click); DoDelete(idx); return 0; }
        sfx::Play(sfx::Cue::Click);
        g_sel = idx;
        PanelSync();
        InvalidateRect(h, nullptr, FALSE);
        InvalidateRect(g_main, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT t;
        int idx = HitTile(p.y, &t);
        if (idx < 0) return 0;
        RECT dr = DelRectFor(t);
        if (PtInRect(&dr, p)) return 0;         // don't activate via the X
        g_sel = idx;
        DoActivate(idx);
        return 0;
    }
    case WM_RBUTTONUP: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT t;
        int idx = HitTile(p.y, &t);
        if (idx < 0) {
            std::vector<ui::MenuItem> mi = {
                { 1, L"Capture current save",  L"Ctrl+S" },
                { 2, L"Import folder\x2026",   L""       },
                { 0, L"", L"" },
                { 3, L"Open game save folder", L""       },
                { 4, L"Open catalog folder",   L""       },
                { 0, L"", L"" },
                { 5, sfx::Muted() ? L"Unmute sounds" : L"Mute sounds", L"" },
                { 6, sfx::MusicMuted() ? L"Play music" : L"Stop music", L"" },
            };
            POINT sp = p; ClientToScreen(h, &sp);
            int cmd = ui::PopupMenu(h, sp, mi);
            if (cmd == 1) DoCapture();
            else if (cmd == 2) DoImport();
            else if (cmd == 3) OpenFolder(g_gameDir, L"The game save folder");
            else if (cmd == 4) OpenFolder(g_catRoot, L"The catalog folder");
            else if (cmd == 5) {
                sfx::SetMuted(!sfx::Muted());
                RegWrite(L"Muted", sfx::Muted() ? L"1" : L"0");
                if (!sfx::Muted()) sfx::Play(sfx::Cue::Confirm);
                SetStatus(sfx::Muted() ? L"Sounds muted." : L"Sounds on.", false);
            }
            else if (cmd == 6) {
                bool nowMuted = !sfx::MusicMuted();
                sfx::MusicSetMuted(nowMuted);
                RegWrite(L"MusicMuted", nowMuted ? L"1" : L"0");
                if (!nowMuted) {
                    // turning it on by hand overrides the background ducking
                    g_musicAutoPause = false;
                    sfx::MusicSetPaused(false);
                    RegWrite(L"MusicAutoPause", L"0");
                }
                SetStatus(nowMuted ? L"Music stopped."
                                   : L"Music playing (stays on in the background).",
                          false);
            }
            return 0;
        }
        g_sel = idx;
        PanelSync();
        InvalidateRect(h, nullptr, FALSE);
        std::vector<ui::MenuItem> mi = {
            { 1, L"Load this save",          L"Enter" },
            { 2, L"Rename note",             L"F2"    },
            { 3, L"Create digest-test copy", L""      },
            { 0, L"", L"" },
            { 4, L"Delete",                  L"Del", true },
            { 0, L"", L"" },
            { 6, L"Open game save folder",   L""      },
            { 5, L"Open catalog folder",     L""      },
        };
        POINT sp = p; ClientToScreen(h, &sp);
        int cmd = ui::PopupMenu(h, sp, mi);
        if (cmd == 1) DoActivate(idx);
        else if (cmd == 2) DoRename(idx);
        else if (cmd == 3) DoDigestTest(idx);
        else if (cmd == 4) DoDelete(idx);
        else if (cmd == 5) OpenFolder(g_catRoot, L"The catalog folder");
        else if (cmd == 6) OpenFolder(g_gameDir, L"The game save folder");
        return 0;
    }
    case WM_MOUSEWHEEL: {
        if (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) { ApplyZoomDelta(GET_WHEEL_DELTA_WPARAM(w)); return 0; }
        ScrollTo(g_scroll - (GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA) * g_lay.tileH);
        return 0;
    }
    case WM_KEYDOWN:
        switch (w) {
        case VK_UP:   if (g_sel > 0) --g_sel; break;
        case VK_DOWN: if (g_sel + 1 < (int)g_view.size()) ++g_sel; break;
        case VK_HOME: g_sel = g_view.empty() ? -1 : 0; break;
        case VK_END:  g_sel = (int)g_view.size() - 1; break;
        case VK_RETURN: DoActivate(g_sel); return 0;
        case VK_DELETE: DoDelete(g_sel); return 0;
        case VK_F2:     DoRename(g_sel); return 0;
        default: return 0;
        }
        PanelSync();
        if (g_sel >= 0) {
            RECT rc; GetClientRect(h, &rc);
            int top = g_sel * g_lay.tileH;
            if (top < g_scroll) ScrollTo(top);
            else if (top + g_lay.tileH > g_scroll + rc.bottom)
                ScrollTo(top + g_lay.tileH - rc.bottom);
        }
        InvalidateRect(h, nullptr, FALSE);
        InvalidateRect(g_main, nullptr, FALSE);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    }
    return DefWindowProcW(h, m, w, l);
}

// ===========================================================================
//  Main window
// ===========================================================================
static void BuildLayout(int cw, int chh)
{
    const int M = S(16);
    g_lay.tileH = S(86);
    int y = M;
    // Header carries the logo on the left and the action buttons on the right;
    // the old bottom button strip is gone.
    g_lay.header = { M, y, cw - M, y + S(56) };  y += S(56) + S(12);
    g_lay.live   = { M, y, cw - M, y + S(92) };  y += S(92) + S(12);

    int gap = S(12);
    int listW = (int)((cw - 2 * M - gap) * 0.54);
    // A toolbar strip above the list holds sort + filter, next to the list it
    // actually controls rather than up in the title area.
    g_lay.listBar = { M, y, M + listW, y + S(30) };
    int contentTop = y + S(30) + S(8);
    int contentBottom = chh - M - S(22);
    g_lay.list  = { M, contentTop, M + listW, contentBottom };
    g_lay.panel = { M + listW + gap, y, cw - M, contentBottom };
    g_lay.bar   = { M, contentBottom + S(4), cw - M, chh - M };
}

static void PositionChildren()
{
    SetWindowPos(g_tiles, nullptr, g_lay.list.left, g_lay.list.top,
                 g_lay.list.right - g_lay.list.left,
                 g_lay.list.bottom - g_lay.list.top, SWP_NOZORDER);
    SetWindowPos(g_panel, nullptr, g_lay.panel.left, g_lay.panel.top,
                 g_lay.panel.right - g_lay.panel.left,
                 g_lay.panel.bottom - g_lay.panel.top, SWP_NOZORDER);
    // filter sits in the list toolbar, right of the sort control
    int sortW = S(132), gap = S(8);
    int fx = g_lay.listBar.left + sortW + gap;
    SetWindowPos(g_filter, nullptr, fx, g_lay.listBar.top + S(2),
                 g_lay.listBar.right - fx, S(26), SWP_NOZORDER);
    SendMessageW(g_filter, WM_SETFONT, (WPARAM)g_f.body, TRUE);

    int bw = S(132), bh = S(32);
    int x = g_lay.header.right - S(34);      // room for the mute toggle
    for (int i = kToolBtnCount; i-- > 0; ) {
        x -= bw;
        SetWindowPos(g_btn[i], nullptr, x, g_lay.header.top + S(12), bw, bh, SWP_NOZORDER);
        SendMessageW(g_btn[i], WM_SETFONT, (WPARAM)g_f.bodyBold, TRUE);
        x -= gap;
    }
}

static void Relayout()
{
    RECT rc; GetClientRect(g_main, &rc);
    g_f.build();
    BuildLayout(rc.right, rc.bottom);
    PositionChildren();
    UpdateScroll();
    PanelLayout();
    PanelUpdateScroll();
    InvalidateRect(g_main, nullptr, TRUE);
    InvalidateRect(g_tiles, nullptr, TRUE);
    InvalidateRect(g_panel, nullptr, TRUE);
}

// Compact audio toggle, drawn rather than a control: it is a square icon and
// owner-drawn BUTTONs would need their own hover plumbing for one glyph.
static RECT MuteRect()
{
    int sz = S(28);
    return RECT{ g_lay.header.right - sz, g_lay.header.top + S(14),
                 g_lay.header.right, g_lay.header.top + S(14) + sz };
}

static void DrawSpeaker(HDC dc, RECT r, bool muted, COLORREF c)
{
    int w = r.right - r.left, h = r.bottom - r.top;
    int cx = r.left + w / 2, cy = r.top + h / 2;
    int u = (std::max)(2, h / 8);

    // cone
    POINT p[5] = {
        { cx - 3 * u, cy - u }, { cx - u, cy - u }, { cx + u, cy - 3 * u },
        { cx + u, cy + 3 * u }, { cx - u, cy + u }
    };
    POINT box[4] = { { cx - 3 * u, cy - u }, { cx - u, cy - u },
                     { cx - u, cy + u }, { cx - 3 * u, cy + u } };
    HBRUSH b = CreateSolidBrush(c);
    HPEN   pn = CreatePen(PS_SOLID, (std::max)(1, u / 2), c);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, pn);
    Polygon(dc, box, 4);
    Polygon(dc, p, 5);
    SelectObject(dc, ob);
    if (muted) {
        // slash
        MoveToEx(dc, cx + 2 * u, cy - 2 * u, nullptr);
        LineTo(dc, cx + 4 * u, cy + 2 * u);
    } else {
        // two arcs
        SelectObject(dc, GetStockObject(NULL_BRUSH));
        Arc(dc, cx + u, cy - 2 * u, cx + 3 * u, cy + 2 * u,
            cx + 3 * u, cy - 2 * u, cx + 3 * u, cy + 2 * u);
        Arc(dc, cx + u, cy - 3 * u, cx + 5 * u, cy + 3 * u,
            cx + 5 * u, cy - 3 * u, cx + 5 * u, cy + 3 * u);
    }
    SelectObject(dc, op);
    DeleteObject(b); DeleteObject(pn);
}

static void PaintMain(HDC dc, const RECT& rc)
{
    HBRUSH bg = CreateSolidBrush(g_th.bg);
    FillRect(dc, &rc, bg); DeleteObject(bg);

    // --- header: logo + wordmark ------------------------------------------
    {
        const img::Image* logo = img::Get("logo");
        int hx = g_lay.header.left;
        int logoH = S(38);
        if (logo) {
            int lw = logoH * logo->w / logo->h;
            img::Image band;
            band.w = lw; band.h = logoH;
            band.px.assign((size_t)lw * logoH, 0);
            img::DrawScaled(band, *logo, 0, 0, lw, logoH);
            // the artwork is black-outlined red on transparency; composite it
            // onto the window background so the outline reads on both themes
            for (uint32_t& px : band.px) {
                int a = (px >> 24) & 0xFF;
                int r = (px >> 16) & 0xFF, g2 = (px >> 8) & 0xFF, b2 = px & 0xFF;
                int br = GetRValue(g_th.bg), bg2 = GetGValue(g_th.bg), bb2 = GetBValue(g_th.bg);
                px = 0xFF000000u
                   | ((uint32_t)((r * a + br * (255 - a)) / 255) << 16)
                   | ((uint32_t)((g2 * a + bg2 * (255 - a)) / 255) << 8)
                   |  (uint32_t)((b2 * a + bb2 * (255 - a)) / 255);
            }
            img::Blit(dc, hx, g_lay.header.top + S(6), band);
            hx += lw + S(14);
        }
        RECT wm = { hx, g_lay.header.top + S(8), hx + S(300), g_lay.header.top + S(30) };
        ui::Txt(dc, L"SAVE MANAGER", wm, g_f.h2, g_th.text, DT_LEFT);
        RECT sub = { hx, g_lay.header.top + S(28), hx + S(420), g_lay.header.top + S(48) };
        wchar_t cnt[160];
        swprintf(cnt, 160, L"%d save%ls  \x00B7  ", (int)g_cat.entries().size(),
                 g_cat.entries().size() == 1 ? L"" : L"s");
        bool bad = !cat::DirExists(g_gameDir);
        sub.right = g_lay.header.right - S(4 * 140) - S(34);
        ui::TxtW(dc, std::wstring(cnt) + (bad ? L"game folder NOT FOUND: " : L"")
                     + g_gameDir,
                 sub, g_f.small_, bad ? g_th.warn : g_th.dim,
                 DT_LEFT | DT_PATH_ELLIPSIS);
    }

    {   // audio toggle
        RECT mr = MuteRect();
        bool off = sfx::Muted() && sfx::MusicMuted();
        ui::FillRound(dc, mr, S(6), g_ps.muteHot ? g_th.btnHot : g_th.btn, g_th.btnEdge);
        RECT ir = { mr.left + S(5), mr.top + S(5), mr.right - S(5), mr.bottom - S(5) };
        DrawSpeaker(dc, ir, off, off ? g_th.warn : g_th.dim);
    }

    // --- currently loaded: a full-width card with the chapter art ----------
    {
        RECT L = g_lay.live;
        int lw = L.right - L.left, lh = L.bottom - L.top;
        const cat::Entry* liveEntry = g_liveId.empty() ? nullptr : g_cat.Find(g_liveId);

        if (!cat::FileExists(LiveSlotPath())) {
            ui::FillRound(dc, L, S(10), g_th.card, g_th.edge);
            RECT r = { L.left + S(16), L.top, L.right - S(16), L.bottom };
            ui::Txt(dc, L"No SaveGame0.sav in the game folder \x2014 nothing is loaded.",
                    r, g_f.body, g_th.dim, DT_LEFT);
        } else if (liveEntry && lw > 0 && lh > 0) {
            const img::Image* ban = img::BannerForAct(liveEntry->act);
            const img::Image* face = img::FaceForCharacter(liveEntry->character);
            img::Image hero;
            hero.w = lw; hero.h = lh;
            hero.px.assign((size_t)lw * lh, 0xFF000000u);
            if (ban) {
                // Slow drift so the still frame reads as a live scene. Two
                // incommensurate periods keep it from looking like a loop.
                double t = GetTickCount64() / 1000.0;
                float zoom = 1.10f + 0.045f * (float)sin(t * 0.19);
                float px   = 0.65f * (float)sin(t * 0.11);
                float py   = 0.35f * (float)sin(t * 0.073 + 1.3);
                img::DrawCoverPanZoom(hero, *ban, zoom, px, py);
                img::Darken(hero, 120);
                img::ScrimLeft(hero, lw * 2 / 3, 140);
            }
            else       img::Fill(hero, g_th.card);
            int fw = 0;
            if (face) { fw = lh * face->w / face->h; img::DrawScaled(hero, *face, 0, 0, fw, lh); }

            HRGN rgn = CreateRoundRectRgn(L.left, L.top, L.right + 1, L.bottom + 1, S(10), S(10));
            SelectClipRgn(dc, rgn);
            img::Blit(dc, L.left, L.top, hero);
            SelectClipRgn(dc, nullptr);
            DeleteObject(rgn);

            COLORREF cc = CharColor(liveEntry->character);
            HPEN pen = CreatePen(PS_SOLID, 2, g_th.acc);
            HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
            HGDIOBJ op = SelectObject(dc, pen);
            RoundRect(dc, L.left, L.top, L.right, L.bottom, S(10), S(10));
            SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);
            RECT bar = { L.left + S(2), L.top + S(10), L.left + S(6), L.bottom - S(10) };
            ui::FillRound(dc, bar, S(2), cc, cc);

            int tx = L.left + (fw ? fw + S(14) : S(18));
            RECT r0 = { tx, L.top + S(10), L.right - S(16), L.top + S(28) };
            ui::Txt(dc, L"CURRENTLY LOADED", r0, g_f.smallBold, RGB(0x9A,0xA6,0xC0), DT_LEFT);
            RECT r1 = { tx, L.top + S(28), L.right - S(16), L.top + S(54) };
            ui::TxtW(dc, liveEntry->note.empty() ? L"(no note)" : liveEntry->note,
                     r1, g_f.h1, RGB(0xF4,0xF6,0xFA), DT_LEFT);
            RECT r2 = { tx, L.top + S(56), L.right - S(16), L.top + S(76) };
            std::wstring sub = Widen(PrettyChapter(liveEntry->chapter));
            std::string act = PrettyAct(liveEntry->act);
            if (act != "-") sub += L"  \x00B7  " + Widen(act);
            std::string ch = PrettyCharacter(liveEntry->character);
            if (ch != "-") sub += L"  \x00B7  " + Widen(ch);
            sub += L"  \x00B7  " + Widen(FormatPlayTime(liveEntry->playTime));
            ui::TxtW(dc, sub, r2, g_f.small_, RGB(0xC4,0xCB,0xD8), DT_LEFT);
        } else {
            ui::FillRound(dc, L, S(10), g_th.card, g_th.edge);
            RECT r1 = { L.left + S(16), L.top + S(20), L.right - S(16), L.top + S(46) };
            ui::Txt(dc, L"The loaded save is not in your catalog yet.", r1,
                    g_f.bodyBold, g_th.text, DT_LEFT);
            RECT r2 = { L.left + S(16), L.top + S(46), L.right - S(16), L.top + S(70) };
            ui::Txt(dc, L"Use Save Current to keep this point.", r2,
                    g_f.small_, g_th.dim, DT_LEFT);
        }
    }

    // --- list toolbar: sort control (filter control sits beside it) --------
    {
        RECT sb = { g_lay.listBar.left, g_lay.listBar.top + S(2),
                    g_lay.listBar.left + S(132), g_lay.listBar.top + S(28) };
        ui::FillRound(dc, sb, S(6), g_ps.sortHot ? g_th.btnHot : g_th.btn, g_th.btnEdge);
        RECT tl = sb; tl.left += S(10); tl.right -= S(22);
        ui::TxtW(dc, std::wstring(L"Sort: ") + SortName(g_sort), tl,
                 g_f.small_, g_th.btnText, DT_LEFT);
        RECT cv = sb; cv.left = sb.right - S(22);      // right-aligned
        DrawChevron(dc, cv, true, g_th.dim);
    }

    // frames around the two content children
    HPEN pen = CreatePen(PS_SOLID, 1, g_th.edge);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    HGDIOBJ op = SelectObject(dc, pen);
    for (const RECT* fr : { &g_lay.list, &g_lay.panel }) {
        RECT f = *fr; f.left -= 1; f.top -= 1; f.right += 1; f.bottom += 1;
        RoundRect(dc, f.left, f.top, f.right, f.bottom, S(10), S(10));
    }
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);

    // Measure the hint rather than reserving a guessed width, so the status
    // line can never print underneath it at any zoom level.
    const wchar_t* kHint =
        L"Double-click a save to load it \x00B7 right-click for more \x00B7 Ctrl+scroll to resize";
    RECT hint = g_lay.bar;
    int hintW = ui::TextW(dc, kHint, g_f.small_);
    if (!g_status.empty()) {
        RECT sr = g_lay.bar;
        sr.right = g_lay.bar.right - hintW - S(24);
        if (sr.right > sr.left)
            ui::TxtW(dc, g_status, sr, g_f.small_, g_statusBad ? g_th.warn : g_th.dim,
                     DT_LEFT | DT_END_ELLIPSIS);
    }
    ui::Txt(dc, kHint, hint, g_f.small_, g_th.faint, DT_RIGHT);
}

static void DrawToolBtn(LPDRAWITEMSTRUCT di)
{
    int idx = -1;
    for (int i = 0; i < kToolBtnCount; ++i) if (g_btn[i] == di->hwndItem) { idx = i; break; }
    bool accent = (di->CtlID == IDC_CAPTURE);
    bool go     = (di->CtlID == IDC_PLAY);
    bool hot  = idx >= 0 && g_btnHot[idx];
    bool down = (di->itemState & ODS_SELECTED) != 0;
    bool dis  = !IsWindowEnabled(di->hwndItem);

    COLORREF fill = go     ? (down ? g_th.goDown : hot ? g_th.goHot : g_th.go)
                  : accent ? (down ? g_th.accDown : hot ? g_th.accHot : g_th.acc)
                           : (down ? g_th.btnDown : hot ? g_th.btnHot : g_th.btn);
    COLORREF edge = (accent || go) ? fill : g_th.btnEdge;
    COLORREF txt  = (accent || go) ? g_th.accText : g_th.btnText;
    if (dis) { fill = g_th.btn; edge = g_th.btnEdge; txt = g_th.btnDis; }

    // An owner-drawn BUTTON never gets its background erased, so the four
    // pixels RoundRect leaves outside the corner arcs keep whatever was in the
    // DC - which reads as white notches on a dark theme. Fill the whole item
    // with the window background first.
    HBRUSH back = CreateSolidBrush(g_th.bg);
    FillRect(di->hDC, &di->rcItem, back);
    DeleteObject(back);

    ui::FillRound(di->hDC, di->rcItem, S(8), fill, edge);
    if ((di->itemState & ODS_FOCUS) && !dis) {
        RECT f = { di->rcItem.left+S(3), di->rcItem.top+S(3),
                   di->rcItem.right-S(3), di->rcItem.bottom-S(3) };
        HPEN p = CreatePen(PS_DOT, 1, (accent || go) ? g_th.accText : g_th.dim);
        HGDIOBJ ob = SelectObject(di->hDC, GetStockObject(NULL_BRUSH));
        HGDIOBJ op = SelectObject(di->hDC, p);
        RoundRect(di->hDC, f.left, f.top, f.right, f.bottom, S(6), S(6));
        SelectObject(di->hDC, ob); SelectObject(di->hDC, op); DeleteObject(p);
    }
    wchar_t cap[64] = {0};
    GetWindowTextW(di->hwndItem, cap, 64);

    if (go) {
        // U+25B6 is missing from plenty of UI fonts and renders as a box, so
        // the triangle is drawn rather than typed.
        RECT r = di->rcItem;
        int cy = (r.top + r.bottom) / 2;
        int tw = ui::TextW(di->hDC, cap, g_f.bodyBold);
        int gsz = S(9);
        int gx = (r.left + r.right - (tw + gsz + S(8))) / 2;
        POINT tri[3] = { { gx, cy - gsz / 2 }, { gx, cy + gsz / 2 },
                         { gx + gsz - S(1), cy } };
        HBRUSH b = CreateSolidBrush(txt);
        HPEN   p2 = CreatePen(PS_SOLID, 1, txt);
        HGDIOBJ ob = SelectObject(di->hDC, b), op = SelectObject(di->hDC, p2);
        Polygon(di->hDC, tri, 3);
        SelectObject(di->hDC, ob); SelectObject(di->hDC, op);
        DeleteObject(b); DeleteObject(p2);
        RECT tr = r; tr.left = gx + gsz + S(8);
        ui::Txt(di->hDC, cap, tr, g_f.bodyBold, txt, DT_LEFT);
    } else {
        ui::Txt(di->hDC, cap, di->rcItem, g_f.bodyBold, txt, DT_CENTER);
    }
}

static LRESULT CALLBACK ToolBtnProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    int idx = -1;
    for (int i = 0; i < kToolBtnCount; ++i) if (g_btn[i] == h) { idx = i; break; }
    if (idx >= 0) {
        if (m == WM_MOUSEMOVE && !g_btnHot[idx]) {
            g_btnHot[idx] = true;
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
            TrackMouseEvent(&tme);
            InvalidateRect(h, nullptr, TRUE);
        } else if (m == WM_MOUSELEAVE) {
            g_btnHot[idx] = false;
            InvalidateRect(h, nullptr, TRUE);
        }
    }
    return CallWindowProcW(g_oldBtnProc, h, m, w, l);
}

static void DoSettings()
{
    BROWSEINFOW bi; ZeroMemory(&bi, sizeof(bi));
    bi.hwndOwner = g_main;
    bi.lpszTitle = L"Select The Quarry SaveGames folder";
    bi.ulFlags   = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t path[MAX_PATH] = {0};
    if (SHGetPathFromIDListW(pidl, path)) {
        g_gameDir = path;
        RegWrite(L"GameDir", g_gameDir);
        ReloadAll();
        SetStatus(L"Game folder set.", false);
    }
    CoTaskMemFree(pidl);
}

static void ReloadTheme()
{
    ui::g_dark = ui::QueryDarkMode();
    g_th = ui::g_dark ? kDarkTheme : kLightTheme;
    ui::ApplyTitleBarTheme(g_main, ui::g_dark);
    InvalidateRect(g_main, nullptr, TRUE);
    InvalidateRect(g_tiles, nullptr, TRUE);
    InvalidateRect(g_panel, nullptr, TRUE);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CREATE: {
        g_main = h;
        ui::g_dpi  = ui::GetDpiFor(h);
        ui::g_dark = ui::QueryDarkMode();
        g_th = ui::g_dark ? kDarkTheme : kLightTheme;
        g_f.build();

        g_tiles = CreateWindowExW(0, kTileClass, nullptr,
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                  0, 0, 10, 10, h, nullptr, ui::g_inst, nullptr);
        g_panel = CreateWindowExW(0, kPanelClass, nullptr,
                                  WS_CHILD | WS_VISIBLE,
                                  0, 0, 10, 10, h, nullptr, ui::g_inst, nullptr);
        g_filter = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   0, 0, 10, 10, h, (HMENU)IDC_FILTER, ui::g_inst, nullptr);

        struct { int id; const wchar_t* cap; } defs[kToolBtnCount] = {
            { IDC_PLAY,     L"Play" },
            { IDC_CAPTURE,  L"Save Current" },
            { IDC_IMPORT,   L"Import folder\x2026" },
            { IDC_SETTINGS, L"Game folder\x2026" },
        };
        DWORD bs = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW;
        for (int i = 0; i < kToolBtnCount; ++i) {
            g_btn[i] = CreateWindowExW(0, L"BUTTON", defs[i].cap, bs, 0, 0, 10, 10,
                                       h, (HMENU)(INT_PTR)defs[i].id, ui::g_inst, nullptr);
            WNDPROC prev = (WNDPROC)SetWindowLongPtrW(g_btn[i], GWLP_WNDPROC, (LONG_PTR)ToolBtnProc);
            if (!g_oldBtnProc) g_oldBtnProc = prev;
        }

        HICON big = (HICON)LoadImageW(ui::g_inst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        HICON sml = (HICON)LoadImageW(ui::g_inst, MAKEINTRESOURCEW(IDI_APPICON), IMAGE_ICON,
                                      GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        if (big) SendMessageW(h, WM_SETICON, ICON_BIG,   (LPARAM)big);
        if (sml) SendMessageW(h, WM_SETICON, ICON_SMALL, (LPARAM)sml);
        ui::ApplyTitleBarTheme(h, ui::g_dark);
        SetTimer(h, 1, 40, nullptr);          // ~25 fps drift
        return 0;
    }
    case WM_SIZE: Relayout(); return 0;
    case WM_TIMER:
        if (w == 1) {
            // only the animated regions are invalidated: the loaded banner
            // (parallax) and the selected row (glass sheen)
            InvalidateRect(h, &g_lay.live, FALSE);
            if (g_tiles && g_sel >= 0) {
                RECT rc2; GetClientRect(g_tiles, &rc2);
                int top = g_sel * g_lay.tileH - g_scroll + S(4);
                RECT tr = { 0, top, rc2.right, top + g_lay.tileH };
                InvalidateRect(g_tiles, &tr, FALSE);
            }
        }
        return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);
        PaintMain(mem, rc);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DRAWITEM: DrawToolBtn((LPDRAWITEMSTRUCT)l); return TRUE;
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT sb = { g_lay.listBar.left, g_lay.listBar.top + S(2),
                    g_lay.listBar.left + S(132), g_lay.listBar.top + S(28) };
        bool hot = PtInRect(&sb, p) != FALSE;
        RECT mr = MuteRect();
        bool mhot = PtInRect(&mr, p) != FALSE;
        if (hot != g_ps.sortHot || mhot != g_ps.muteHot) {
            g_ps.sortHot = hot; g_ps.muteHot = mhot;
            InvalidateRect(h, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (g_ps.sortHot || g_ps.muteHot) {
            g_ps.sortHot = g_ps.muteHot = false;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT mr = MuteRect();
        if (PtInRect(&mr, p)) {
            // one control for all audio: two separate mutes in the header would
            // be more surface than the feature deserves
            bool off = !(sfx::Muted() && sfx::MusicMuted());
            sfx::SetMuted(off);
            sfx::MusicSetMuted(off);
            RegWrite(L"Muted",      off ? L"1" : L"0");
            RegWrite(L"MusicMuted", off ? L"1" : L"0");
            if (!off) {
                sfx::Play(sfx::Cue::Confirm);
                g_musicAutoPause = false;          // deliberate: stop ducking
                sfx::MusicSetPaused(false);
                RegWrite(L"MusicAutoPause", L"0");
            }
            SetStatus(off ? L"Audio muted."
                          : L"Audio on (music stays on in the background).", false);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        RECT sb = { g_lay.listBar.left, g_lay.listBar.top + S(2),
                    g_lay.listBar.left + S(132), g_lay.listBar.top + S(28) };
        if (!PtInRect(&sb, p)) return 0;
        sfx::Play(sfx::Cue::Click);
        std::vector<ui::MenuItem> mi;
        const Sort opts[] = { Sort::Progress, Sort::Recent, Sort::Character,
                              Sort::Act, Sort::Note, Sort::PlayTime };
        for (int i = 0; i < 6; ++i)
            mi.push_back({ i + 1, SortName(opts[i]),
                           g_sort == opts[i] ? L"\x25CF" : L"" });
        POINT sp = { sb.left, sb.bottom + S(2) };
        ClientToScreen(h, &sp);
        int cmd = ui::PopupMenu(h, sp, mi);
        if (cmd >= 1 && cmd <= 6) {
            g_sort = opts[cmd - 1];
            RegWrite(L"SortMode", std::to_wstring(cmd - 1));
            g_scroll = 0;
            RebuildView(); UpdateScroll(); PanelSync();
            InvalidateRect(g_tiles, nullptr, TRUE);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)w;
        SetTextColor(dc, g_th.text);
        SetBkColor(dc, g_th.editBg);
        static HBRUSH br = nullptr;
        if (br) DeleteObject(br);
        br = CreateSolidBrush(g_th.editBg);
        return (LRESULT)br;
    }
    case WM_COMMAND:
        if (HIWORD(w) == EN_CHANGE && LOWORD(w) == IDC_FILTER) {
            wchar_t buf[256] = {0};
            GetWindowTextW(g_filter, buf, 256);
            g_filterText = buf;
            g_sel = g_view.empty() ? -1 : 0; g_scroll = 0;
            RebuildView(); UpdateScroll(); PanelSync();
            InvalidateRect(g_tiles, nullptr, TRUE);
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        switch (LOWORD(w)) {
        case IDC_PLAY:     DoPlay();     return 0;
        case IDC_CAPTURE:  sfx::Play(sfx::Cue::Click); DoCapture();  return 0;
        case IDC_IMPORT:   sfx::Play(sfx::Cue::Click); DoImport();   return 0;
        case IDC_SETTINGS: sfx::Play(sfx::Cue::Click); DoSettings(); return 0;
        case IDC_REFRESH:  ReloadAll(); SetStatus(L"Rescanned.", false); return 0;
        case IDC_ZOOMRESET:
            if (ui::SetZoom(100)) { RegWrite(L"ZoomPct", L"100"); Relayout();
                                    SetStatus(L"Interface scale reset to 100%.", false); }
            return 0;
        case IDCANCEL:     DestroyWindow(h); return 0;
        }
        break;
    case WM_MOUSEWHEEL:
        if (GET_KEYSTATE_WPARAM(w) & MK_CONTROL) { ApplyZoomDelta(GET_WHEEL_DELTA_WPARAM(w)); return 0; }
        break;
    case WM_ACTIVATEAPP:
        if (g_musicAutoPause) sfx::MusicSetPaused(w == FALSE);
        // The game rewrites SaveGame0.sav while we are in the background, so
        // whatever we hashed earlier may no longer be what is on disk.
        if (w) {
            std::string was = g_liveId;
            RefreshLiveId();
            if (was != g_liveId) {
                RebuildView(); UpdateScroll(); PanelSync();
                InvalidateRect(h, nullptr, FALSE);
                InvalidateRect(g_tiles, nullptr, TRUE);
            }
        }
        return 0;
    case WM_SETTINGCHANGE:
        if (l && lstrcmpiW((LPCWSTR)l, L"ImmersiveColorSet") == 0) ReloadTheme();
        break;
    case WM_DPICHANGED: {
        ui::g_dpi = HIWORD(w);
        RECT* sug = (RECT*)l;
        SetWindowPos(h, nullptr, sug->left, sug->top,
                     sug->right - sug->left, sug->bottom - sug->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        Relayout();
        return 0;
    }
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)l;
        mm->ptMinTrackSize.x = S(760);
        mm->ptMinTrackSize.y = S(520);
        return 0;
    }
    case WM_DESTROY: KillTimer(h, 1); g_f.destroy();
                     sfx::MusicShutdown(); sfx::Shutdown();
                     PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------------------
static void SetAppUserModelId()
{
    typedef HRESULT (WINAPI *PFN)(PCWSTR);
    HMODULE m = LoadLibraryW(L"shell32.dll");
    if (!m) return;
    PFN p = (PFN)GetProcAddress(m, "SetCurrentProcessExplicitAppUserModelID");
    if (p) p(kAppUserId);
    FreeLibrary(m);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show)
{
    ui::g_inst = inst;
    SetAppUserModelId();
    sfx::Init();
    sfx::MusicInit();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Single instance: hand off to the existing window if there is one. A
    // previous instance that is wedged or mid-crash still owns the mutex, so
    // require the window to actually answer a message before deferring to it -
    // otherwise a dead process would lock us out with no visible reason.
    HANDLE mtx = CreateMutexW(nullptr, TRUE, kMutexName);
    if (mtx && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND prev = FindWindowW(kWndClass, nullptr);
        DWORD_PTR rsp = 0;
        if (prev && SendMessageTimeoutW(prev, WM_NULL, 0, 0,
                                        SMTO_ABORTIFHUNG | SMTO_BLOCK, 1000, &rsp)) {
            if (IsIconic(prev)) ShowWindow(prev, SW_RESTORE);
            SetForegroundWindow(prev);
            return 0;
        }
        // Stale owner: carry on and open our own window.
    }

    WNDCLASSEXW wc; ZeroMemory(&wc, sizeof(wc)); wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc; wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APPICON));
    wc.hIconSm = wc.hIcon;
    if (!RegisterClassExW(&wc)) return 1;

    WNDCLASSEXW tc; ZeroMemory(&tc, sizeof(tc)); tc.cbSize = sizeof(tc);
    tc.lpfnWndProc = TileProc; tc.hInstance = inst;
    tc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    tc.lpszClassName = kTileClass; tc.style = CS_DBLCLKS;
    if (!RegisterClassExW(&tc)) return 1;

    WNDCLASSEXW pc2; ZeroMemory(&pc2, sizeof(pc2)); pc2.cbSize = sizeof(pc2);
    pc2.lpfnWndProc = PanelProc; pc2.hInstance = inst;
    pc2.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    pc2.lpszClassName = kPanelClass;
    if (!RegisterClassExW(&pc2)) return 1;

    if (!ui::RegisterUiClasses()) return 1;

    g_gameDir = RegRead(L"GameDir");
    if (g_gameDir.empty() || !cat::DirExists(g_gameDir)) g_gameDir = cat::DefaultGameSaveDir();
    g_catRoot = RegRead(L"CatalogDir");
    if (g_catRoot.empty()) g_catRoot = cat::DefaultCatalogRoot();
    {   // user zoom persists across runs
        std::wstring z = RegRead(L"ZoomPct");
        if (!z.empty()) ui::SetZoom(_wtoi(z.c_str()));
        std::wstring mu = RegRead(L"Muted");
        if (mu == L"1") sfx::SetMuted(true);
        std::wstring mm = RegRead(L"MusicMuted");
        if (mm == L"1") sfx::MusicSetMuted(true);
        if (RegRead(L"MusicAutoPause") == L"0") g_musicAutoPause = false;
        std::wstring so = RegRead(L"SortMode");
        if (!so.empty()) {
            int v = _wtoi(so.c_str());
            if (v >= 0 && v <= 5) g_sort = (Sort)v;
        }
    }

    HWND h = CreateWindowExW(0, kWndClass, L"The Quarry \x2014 Save Catalog",
                             WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                             900, 720, nullptr, nullptr, inst, nullptr);
    if (!h) return 1;

    Relayout();
    g_cat.Open(g_catRoot);
    RefreshLiveId();
    Logf("startup: gameDir=%ls (exists=%d)", g_gameDir.c_str(), (int)cat::DirExists(g_gameDir));
    Logf("startup: liveSlot=%ls (exists=%d)", LiveSlotPath().c_str(),
         (int)cat::FileExists(LiveSlotPath()));
    Logf("startup: liveId=%.16s catalog=%d entries", g_liveId.c_str(),
         (int)g_cat.entries().size());
    RebuildView();
    UpdateScroll();
    PanelSync();

    if (!cat::DirExists(g_gameDir))
        SetStatus(L"Game save folder not found \x2014 set it with Game folder.", true);
    else if (g_cat.entries().empty())
        SetStatus(L"Catalog is empty. Import folder brings in your existing .sav files.", false);

    ShowWindow(h, show);
    UpdateWindow(h);

    ACCEL acc[] = {
        { FVIRTKEY | FCONTROL, 'S',    IDC_CAPTURE },
        { FVIRTKEY,            VK_F5,  IDC_REFRESH },
        { FVIRTKEY | FCONTROL, '0',    IDC_ZOOMRESET },
        { FVIRTKEY,            VK_ESCAPE, IDCANCEL },
    };
    HACCEL ha = CreateAcceleratorTableW(acc, 4);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!NoteEditHasFocus()) {
            if (ha && TranslateAcceleratorW(h, ha, &msg)) continue;
            if (IsDialogMessageW(h, &msg)) continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (ha) DestroyAcceleratorTable(ha);
    if (mtx) { ReleaseMutex(mtx); CloseHandle(mtx); }
    CoUninitialize();
    return (int)msg.wParam;
}
