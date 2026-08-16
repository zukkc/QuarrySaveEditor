// ============================================================================
//  ui.h - theme, painting helpers, and fully owner-drawn modal dialogs.
//
//  Nothing here uses MessageBox: the stock dialog ignores the app's dark theme
//  and would flash white in the middle of a dark UI. Confirm / prompt / editor
//  are all custom windows painted from the same palette as the main window.
// ============================================================================
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <vector>

struct Theme {
    COLORREF bg, card, cardHot, cardSel, edge, edgeStrong, sep;
    COLORREF text, dim, faint;
    COLORREF accent, warn, good, editedBadge;
    COLORREF btn, btnHot, btnDown, btnEdge, btnText, btnDis;
    COLORREF acc, accHot, accDown, accText;
    COLORREF go, goHot, goDown;              // launch button
    COLORREF danger, dangerHot, dangerText;
    COLORREF editBg, editEdge;
    COLORREF scrollTrack, scrollThumb, scrollThumbHot;
};

extern const Theme kLightTheme;
extern const Theme kDarkTheme;

namespace ui {

// --- global state shared by main window and dialogs ---
extern Theme     g_th;
extern bool      g_dark;
extern UINT      g_dpi;
extern HINSTANCE g_inst;
extern int       g_zoomPct;           // user zoom, 70..220, Ctrl+wheel

int  S(int px);                       // DPI * user-zoom scale
bool SetZoom(int pct);                // clamps; true if the value changed
bool QueryDarkMode();
void ApplyTitleBarTheme(HWND h, bool dark);
UINT GetDpiFor(HWND h);

// --- fonts (rebuilt on DPI change) ---
struct Fonts {
    HFONT h1, h2, body, bodyBold, small_, smallBold, mono, badge;
    void build();
    void destroy();
};
extern Fonts g_f;

// --- painting ---
void FillRound(HDC dc, RECT r, int rad, COLORREF fill, COLORREF edge);
void Txt(HDC dc, const wchar_t* s, RECT r, HFONT f, COLORREF c, UINT fmt);
void TxtW(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT fmt);
int  TextW(HDC dc, const std::wstring& s, HFONT f);
int  Badge(HDC dc, int x, int y, int h, const wchar_t* s, COLORREF bg, COLORREF fg);
void DrawX(HDC dc, RECT r, COLORREF c, int thick);

// --- modal dialogs (all themed) ---
bool Confirm(HWND owner, const wchar_t* title, const std::wstring& message,
             const wchar_t* okLabel, bool danger);
void Alert(HWND owner, const wchar_t* title, const std::wstring& message);
bool Prompt(HWND owner, const wchar_t* title, const wchar_t* label,
            std::wstring& io, const wchar_t* okLabel = L"OK");

// --- themed popup menu ------------------------------------------------------
// A custom window rather than an owner-drawn HMENU: TrackPopupMenu always
// paints its own frame, shadow and gutter with the system colours, so a dark
// menu is not achievable by owner-drawing items alone.
struct MenuItem {
    int          id;                 // 0 = separator
    std::wstring label;
    std::wstring accel;              // right-aligned hint, optional
    bool         danger  = false;
    bool         enabled = true;
};
// Blocks until dismissed. Returns the chosen id, or 0.
int PopupMenu(HWND owner, POINT screenPt, const std::vector<MenuItem>& items);

// --- custom scrollbar -------------------------------------------------------
// Native WS_VSCROLL cannot be themed, so children draw their own.
struct ScrollBar {
    RECT track{};        // full gutter, in client coords
    RECT thumb{};        // computed by Layout()
    bool visible = false;
    bool hot = false, dragging = false;
    int  dragOffset = 0;

    // contentH/viewH in pixels; scroll is the current top offset.
    void Layout(RECT client, int contentH, int viewH, int scroll);
    void Paint(HDC dc) const;
    int  Width();                                   // gutter width, scaled
    // Returns the new scroll value for a drag to y, or -1 if not dragging.
    int  DragTo(int y, int contentH, int viewH) const;
};

// Registers every window class this module owns. Call once at startup.
bool RegisterUiClasses();

} // namespace ui
