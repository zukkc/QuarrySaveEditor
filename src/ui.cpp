#include "ui.h"
#include <windowsx.h>
#include "sfx.h"

// ---------------------------------------------------------------------------
const Theme kLightTheme = {
    /*bg*/          RGB(0xF4,0xF5,0xF7),
    /*card*/        RGB(0xFF,0xFF,0xFF),
    /*cardHot*/     RGB(0xF7,0xF9,0xFC),
    /*cardSel*/     RGB(0xE8,0xF0,0xFE),
    /*edge*/        RGB(0xDD,0xE1,0xE8),
    /*edgeStrong*/  RGB(0xC3,0xCB,0xD6),
    /*sep*/         RGB(0xEC,0xEF,0xF3),
    /*text*/        RGB(0x15,0x19,0x21),
    /*dim*/         RGB(0x62,0x69,0x77),
    /*faint*/       RGB(0x93,0x9A,0xA6),
    /*accent*/      RGB(0x1D,0x4E,0xD8),
    /*warn*/        RGB(0xB4,0x23,0x18),
    /*good*/        RGB(0x11,0x7A,0x3E),
    /*editedBadge*/ RGB(0xB4,0x6A,0x0A),
    /*btn*/         RGB(0xFF,0xFF,0xFF),
    /*btnHot*/      RGB(0xF0,0xF2,0xF6),
    /*btnDown*/     RGB(0xE1,0xE5,0xEC),
    /*btnEdge*/     RGB(0xCC,0xD2,0xDC),
    /*btnText*/     RGB(0x15,0x19,0x21),
    /*btnDis*/      RGB(0xA8,0xAF,0xBB),
    /*acc*/         RGB(0x25,0x63,0xEB),
    /*accHot*/      RGB(0x3B,0x7A,0xF0),
    /*accDown*/     RGB(0x1D,0x4E,0xD8),
    /*accText*/     RGB(0xFF,0xFF,0xFF),
    /*go*/          RGB(0x15,0x8A,0x45),
    /*goHot*/       RGB(0x1B,0xA3,0x52),
    /*goDown*/      RGB(0x0F,0x6E,0x36),
    /*danger*/      RGB(0xC0,0x2A,0x1C),
    /*dangerHot*/   RGB(0xD8,0x3A,0x2A),
    /*dangerText*/  RGB(0xFF,0xFF,0xFF),
    /*editBg*/      RGB(0xFF,0xFF,0xFF),
    /*editEdge*/    RGB(0xCC,0xD2,0xDC),
    /*scrollTrack*/ RGB(0xF0,0xF2,0xF6),
    /*scrollThumb*/ RGB(0xC6,0xCD,0xD8),
    /*scrollThumbHot*/ RGB(0xAB,0xB4,0xC2),
};

const Theme kDarkTheme = {
    RGB(0x18,0x18,0x1C), RGB(0x23,0x23,0x2A), RGB(0x2A,0x2A,0x33), RGB(0x2C,0x3A,0x57),
    RGB(0x33,0x33,0x3C), RGB(0x45,0x45,0x52), RGB(0x2E,0x2E,0x37),
    RGB(0xEC,0xEE,0xF2), RGB(0x99,0xA0,0xAD), RGB(0x6B,0x72,0x7F),
    RGB(0x7D,0xB3,0xFF), RGB(0xFF,0x8A,0x7A), RGB(0x5C,0xCD,0x8A), RGB(0xF0,0xB4,0x5C),
    RGB(0x2C,0x2C,0x35), RGB(0x37,0x37,0x42), RGB(0x22,0x22,0x29),
    RGB(0x43,0x43,0x4F), RGB(0xEC,0xEE,0xF2), RGB(0x5A,0x5F,0x6A),
    RGB(0x2F,0x6F,0xED), RGB(0x4A,0x87,0xFA), RGB(0x25,0x5A,0xC8), RGB(0xFF,0xFF,0xFF),
    RGB(0x1E,0x9E,0x50), RGB(0x2A,0xB8,0x60), RGB(0x16,0x7C,0x3E),
    RGB(0xB3,0x36,0x28), RGB(0xCC,0x45,0x35), RGB(0xFF,0xFF,0xFF),
    RGB(0x1D,0x1D,0x23), RGB(0x43,0x43,0x4F),
    RGB(0x22,0x22,0x29), RGB(0x3E,0x3E,0x4A), RGB(0x50,0x50,0x5E),
};

namespace ui {

Theme     g_th   = kLightTheme;
bool      g_dark = false;
UINT      g_dpi  = 96;
HINSTANCE g_inst = nullptr;
Fonts     g_f;
int       g_zoomPct = 100;

// DPI and user zoom fold into one factor so every call site scales together.
int S(int px) { return MulDiv(px, (int)g_dpi * g_zoomPct, 9600); }

bool SetZoom(int pct)
{
    if (pct < 70)  pct = 70;
    if (pct > 220) pct = 220;
    if (pct == g_zoomPct) return false;
    g_zoomPct = pct;
    return true;
}

// ---------------------------------------------------------------------------
UINT GetDpiFor(HWND h)
{
    typedef UINT (WINAPI *PFN)(HWND);
    static PFN p = (PFN)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (p) { UINT d = p(h); if (d) return d; }
    HDC dc = GetDC(nullptr);
    UINT d = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96;
    if (dc) ReleaseDC(nullptr, dc);
    return d ? d : 96;
}

bool QueryDarkMode()
{
    DWORD v = 1, sz = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz) != ERROR_SUCCESS)
        return false;
    return v == 0;
}

void ApplyTitleBarTheme(HWND h, bool dark)
{
    typedef HRESULT (WINAPI *PFN)(HWND, DWORD, LPCVOID, DWORD);
    static HMODULE m = LoadLibraryW(L"dwmapi.dll");
    if (!m) return;
    static PFN p = (PFN)GetProcAddress(m, "DwmSetWindowAttribute");
    if (!p) return;
    BOOL v = dark ? TRUE : FALSE;
    if (FAILED(p(h, 20, &v, sizeof(v)))) p(h, 19, &v, sizeof(v));   // 19 = pre-20H1
}

// ---------------------------------------------------------------------------
static HFONT MakeFont(int pt, int weight, const wchar_t* face)
{
    LOGFONTW lf; ZeroMemory(&lf, sizeof(lf));
    lf.lfHeight  = -MulDiv(pt, (int)g_dpi, 72);
    lf.lfWeight  = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    lstrcpynW(lf.lfFaceName, face, LF_FACESIZE);
    return CreateFontIndirectW(&lf);
}

void Fonts::build()
{
    destroy();
    h1        = MakeFont(15, FW_SEMIBOLD, L"Segoe UI");
    h2        = MakeFont(12, FW_SEMIBOLD, L"Segoe UI");
    body      = MakeFont(10, FW_NORMAL,   L"Segoe UI");
    bodyBold  = MakeFont(10, FW_SEMIBOLD, L"Segoe UI");
    small_    = MakeFont(9,  FW_NORMAL,   L"Segoe UI");
    smallBold = MakeFont(9,  FW_SEMIBOLD, L"Segoe UI");
    mono      = MakeFont(9,  FW_NORMAL,   L"Consolas");
    badge     = MakeFont(8,  FW_BOLD,     L"Segoe UI");
}

void Fonts::destroy()
{
    HFONT* all[] = { &h1,&h2,&body,&bodyBold,&small_,&smallBold,&mono,&badge };
    for (HFONT* f : all) if (*f) { DeleteObject(*f); *f = nullptr; }
}

// ---------------------------------------------------------------------------
void FillRound(HDC dc, RECT r, int rad, COLORREF fill, COLORREF edge)
{
    HBRUSH b = CreateSolidBrush(fill);
    HPEN   p = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(b); DeleteObject(p);
}

void Txt(HDC dc, const wchar_t* s, RECT r, HFONT f, COLORREF c, UINT fmt)
{
    HGDIOBJ of = SelectObject(dc, f);
    SetTextColor(dc, c); SetBkMode(dc, TRANSPARENT);
    UINT extra = (fmt & DT_WORDBREAK) ? 0 : (DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    DrawTextW(dc, s, -1, &r, fmt | extra | DT_NOPREFIX);
    SelectObject(dc, of);
}

void TxtW(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT fmt)
{
    Txt(dc, s.c_str(), r, f, c, fmt);
}

int TextW(HDC dc, const std::wstring& s, HFONT f)
{
    HGDIOBJ of = SelectObject(dc, f);
    SIZE sz; GetTextExtentPoint32W(dc, s.c_str(), (int)s.size(), &sz);
    SelectObject(dc, of);
    return sz.cx;
}

int Badge(HDC dc, int x, int y, int h, const wchar_t* s, COLORREF bg, COLORREF fg)
{
    HGDIOBJ of = SelectObject(dc, g_f.badge);
    SIZE sz; GetTextExtentPoint32W(dc, s, (int)wcslen(s), &sz);
    SelectObject(dc, of);
    int w = sz.cx + S(14);
    RECT r = { x, y, x + w, y + h };
    FillRound(dc, r, h / 2, bg, bg);
    Txt(dc, s, r, g_f.badge, fg, DT_CENTER);
    return w;
}

void DrawX(HDC dc, RECT r, COLORREF c, int thick)
{
    HPEN p = CreatePen(PS_SOLID, thick, c);
    HGDIOBJ op = SelectObject(dc, p);
    MoveToEx(dc, r.left, r.top, nullptr);    LineTo(dc, r.right, r.bottom);
    MoveToEx(dc, r.right, r.top, nullptr);   LineTo(dc, r.left, r.bottom);
    SelectObject(dc, op); DeleteObject(p);
}

// ===========================================================================
//  Modal dialog scaffolding
// ===========================================================================
namespace {

const wchar_t* kConfirmClass = L"QSM.Dlg.Confirm";
const wchar_t* kPromptClass  = L"QSM.Dlg.Prompt";

struct BtnSpec { RECT r; std::wstring label; bool accent, danger, hot, down; int id; };

struct ConfirmState {
    std::wstring message, okLabel;
    bool danger = false;
    bool alertOnly = false;
    bool result = false;
    std::vector<BtnSpec> btns;
    RECT textRect{};
};

struct PromptState {
    std::wstring label, okLabel;
    std::wstring text;
    bool result = false;
    HWND edit = nullptr;
    std::vector<BtnSpec> btns;
};

void LayoutButtons(std::vector<BtnSpec>& btns, RECT client, int bottomPad)
{
    int bh = S(32), gap = S(8), pad = S(18);
    int x = client.right - pad;
    int y = client.bottom - bottomPad - bh;
    for (size_t i = btns.size(); i-- > 0; ) {
        int bw = S(96);
        btns[i].r = { x - bw, y, x, y + bh };
        x -= bw + gap;
    }
}

void PaintButtons(HDC dc, const std::vector<BtnSpec>& btns)
{
    for (const BtnSpec& b : btns) {
        COLORREF fill, edge, txt;
        if (b.danger) {
            fill = b.down ? g_th.accDown : b.hot ? g_th.dangerHot : g_th.danger;
            edge = fill; txt = g_th.dangerText;
        } else if (b.accent) {
            fill = b.down ? g_th.accDown : b.hot ? g_th.accHot : g_th.acc;
            edge = fill; txt = g_th.accText;
        } else {
            fill = b.down ? g_th.btnDown : b.hot ? g_th.btnHot : g_th.btn;
            edge = g_th.btnEdge; txt = g_th.btnText;
        }
        FillRound(dc, b.r, S(7), fill, edge);
        Txt(dc, b.label.c_str(), b.r, g_f.bodyBold, txt, DT_CENTER);
    }
}

int HitButton(const std::vector<BtnSpec>& btns, POINT p)
{
    for (size_t i = 0; i < btns.size(); ++i)
        if (PtInRect(&btns[i].r, p)) return (int)i;
    return -1;
}

bool UpdateHot(std::vector<BtnSpec>& btns, POINT p)
{
    bool changed = false;
    for (size_t i = 0; i < btns.size(); ++i) {
        bool h = PtInRect(&btns[i].r, p) != FALSE;
        if (h != btns[i].hot) { btns[i].hot = h; changed = true; }
    }
    return changed;
}

// Runs a modal loop until dlg is destroyed, disabling the owner meanwhile.
//
// The dialog procs must NOT call PostQuitMessage: a nested loop that posts
// WM_QUIT leaves it in the queue after the loop ends, and the outer loop then
// sees GetMessage return 0 and quits the whole application. (That bug made any
// confirm or prompt silently close the app.) DestroyWindow runs synchronously
// inside DispatchMessage, so re-testing IsWindow after each dispatch is enough
// to leave the loop - no sentinel message is needed.
//
// A genuine WM_QUIT arriving from elsewhere is re-posted so the outer loop
// still sees it.
void RunModal(HWND owner, HWND dlg)
{
    EnableWindow(owner, FALSE);
    sfx::Play(sfx::Cue::Open);
    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);

    MSG msg;
    while (IsWindow(dlg)) {
        BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r == 0)  { PostQuitMessage((int)msg.wParam); break; }   // real quit
        if (r == -1) break;                                          // queue error

        // Escape is handled here rather than in the dialog procs: when an edit
        // control has focus the keystroke is delivered to the control, so a
        // WM_KEYDOWN case in the dialog proc never sees it. Cancelling must
        // work regardless of which child holds focus.
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE &&
            (msg.hwnd == dlg || IsChild(dlg, msg.hwnd))) {
            PostMessageW(dlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);
}

// Centre a dialog of the given CLIENT size on its owner.
//
// The frame is larger than the client by the caption and borders, so centring
// the client size and then creating a framed window of that position lands the
// dialog off-centre by a variable amount - variable because the caption height
// and the dialog's own height both change. Convert to the frame size first,
// centre that, then clamp to the work area of the monitor the owner is on.
void CenterOn(HWND owner, int clientW, int clientH, DWORD style, DWORD exStyle,
              int& x, int& y, int& frameW, int& frameH)
{
    RECT fr = { 0, 0, clientW, clientH };
    AdjustWindowRectEx(&fr, style, FALSE, exStyle);
    frameW = fr.right - fr.left;
    frameH = fr.bottom - fr.top;

    RECT o;
    if (!owner || !GetWindowRect(owner, &o)) {
        o.left = o.top = 0;
        o.right = GetSystemMetrics(SM_CXSCREEN);
        o.bottom = GetSystemMetrics(SM_CYSCREEN);
    }
    x = o.left + ((o.right - o.left) - frameW) / 2;
    y = o.top  + ((o.bottom - o.top) - frameH) / 2;

    RECT wa = o;
    HMONITOR mon = MonitorFromWindow(owner ? owner : GetDesktopWindow(),
                                     MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi; ZeroMemory(&mi, sizeof(mi)); mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) wa = mi.rcWork;
    if (x + frameW > wa.right)  x = wa.right - frameW;
    if (y + frameH > wa.bottom) y = wa.bottom - frameH;
    if (x < wa.left) x = wa.left;
    if (y < wa.top)  y = wa.top;
}

// --- confirm / alert -------------------------------------------------------
LRESULT CALLBACK ConfirmProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    ConfirmState* st = (ConfirmState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)l;
        st = (ConfirmState*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)st);
        ApplyTitleBarTheme(h, g_dark);
        RECT rc; GetClientRect(h, &rc);
        LayoutButtons(st->btns, rc, S(16));
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);

        HBRUSH b = CreateSolidBrush(g_th.bg);
        FillRect(mem, &rc, b); DeleteObject(b);

        RECT tr = { S(18), S(18), rc.right - S(18), rc.bottom - S(60) };
        Txt(mem, st->message.c_str(), tr, g_f.body, g_th.text, DT_LEFT | DT_WORDBREAK);
        PaintButtons(mem, st->btns);

        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (UpdateHot(st->btns, p)) InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        for (auto& b : st->btns) b.hot = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        int i = HitButton(st->btns, p);
        if (i >= 0) { st->btns[i].down = true; SetCapture(h); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ReleaseCapture();
        for (size_t i = 0; i < st->btns.size(); ++i) {
            if (!st->btns[i].down) continue;
            st->btns[i].down = false;
            if (PtInRect(&st->btns[i].r, p)) {
                st->result = (st->btns[i].id == IDOK);
                DestroyWindow(h);
                return 0;
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    // IsDialogMessage (in RunModal) intercepts Enter and Escape and turns them
    // into WM_COMMAND IDOK / IDCANCEL, so a WM_KEYDOWN handler alone never
    // fires and the dialog cannot be dismissed from the keyboard at all.
    // Handle both routes.
    case WM_COMMAND:
        if (LOWORD(w) == IDOK)     { st->result = !st->alertOnly ? true : true; DestroyWindow(h); return 0; }
        if (LOWORD(w) == IDCANCEL) { st->result = false; DestroyWindow(h); return 0; }
        break;
    case WM_KEYDOWN:
        if (w == VK_RETURN) { st->result = true;  DestroyWindow(h); return 0; }
        if (w == VK_ESCAPE) { st->result = false; DestroyWindow(h); return 0; }
        break;
    case WM_CLOSE:
        st->result = false; DestroyWindow(h); return 0;
    case WM_DESTROY:
        return 0;                 // see RunModal: never PostQuitMessage here
    }
    return DefWindowProcW(h, m, w, l);
}

// --- prompt ---------------------------------------------------------------
LRESULT CALLBACK PromptProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    PromptState* st = (PromptState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)l;
        st = (PromptState*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)st);
        ApplyTitleBarTheme(h, g_dark);
        RECT rc; GetClientRect(h, &rc);
        st->edit = CreateWindowExW(0, L"EDIT", st->text.c_str(),
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   S(18), S(46), rc.right - S(36), S(28),
                                   h, (HMENU)1001, g_inst, nullptr);
        SendMessageW(st->edit, WM_SETFONT, (WPARAM)g_f.body, TRUE);
        SendMessageW(st->edit, EM_SETSEL, 0, -1);
        SetFocus(st->edit);
        LayoutButtons(st->btns, rc, S(16));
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
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);

        HBRUSH b = CreateSolidBrush(g_th.bg);
        FillRect(mem, &rc, b); DeleteObject(b);

        RECT lr = { S(18), S(16), rc.right - S(18), S(42) };
        Txt(mem, st->label.c_str(), lr, g_f.body, g_th.text, DT_LEFT);

        // frame the edit control (it has no themed border of its own)
        RECT er = { S(18) - 1, S(46) - 1, rc.right - S(18) + 1, S(46) + S(28) + 1 };
        HPEN p = CreatePen(PS_SOLID, 1, g_th.editEdge);
        HGDIOBJ ob2 = SelectObject(mem, GetStockObject(NULL_BRUSH));
        HGDIOBJ op = SelectObject(mem, p);
        Rectangle(mem, er.left, er.top, er.right, er.bottom);
        SelectObject(mem, ob2); SelectObject(mem, op); DeleteObject(p);

        PaintButtons(mem, st->btns);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (UpdateHot(st->btns, p)) InvalidateRect(h, nullptr, FALSE);
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, h, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        for (auto& b : st->btns) b.hot = false;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        int i = HitButton(st->btns, p);
        if (i >= 0) { st->btns[i].down = true; SetCapture(h); InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ReleaseCapture();
        for (size_t i = 0; i < st->btns.size(); ++i) {
            if (!st->btns[i].down) continue;
            st->btns[i].down = false;
            if (PtInRect(&st->btns[i].r, p)) {
                if (st->btns[i].id == IDOK) {
                    wchar_t buf[1024] = {0};
                    GetWindowTextW(st->edit, buf, 1024);
                    st->text = buf; st->result = true;
                }
                DestroyWindow(h);
                return 0;
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(w) == IDOK) {
            wchar_t buf[1024] = {0};
            GetWindowTextW(st->edit, buf, 1024);
            st->text = buf; st->result = true;
            DestroyWindow(h);
            return 0;
        }
        if (LOWORD(w) == IDCANCEL) { st->result = false; DestroyWindow(h); return 0; }
        break;
    case WM_CLOSE:
        st->result = false; DestroyWindow(h); return 0;
    case WM_DESTROY:
        return 0;                 // see RunModal: never PostQuitMessage here
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

// ===========================================================================
//  Custom scrollbar
// ===========================================================================
int ScrollBar::Width() { return S(10); }

void ScrollBar::Layout(RECT client, int contentH, int viewH, int scroll)
{
    int w = Width();
    track = { client.right - w - S(3), client.top + S(3),
              client.right - S(3), client.bottom - S(3) };
    visible = contentH > viewH && viewH > 0;
    if (!visible) { thumb = RECT{}; return; }

    int trackH = track.bottom - track.top;
    int th = (int)((double)trackH * viewH / contentH);
    int minH = S(28);
    if (th < minH) th = minH;
    if (th > trackH) th = trackH;
    int maxScroll = contentH - viewH;
    double frac = maxScroll > 0 ? (double)scroll / maxScroll : 0.0;
    int ty = track.top + (int)((trackH - th) * frac);
    thumb = { track.left, ty, track.right, ty + th };
}

void ScrollBar::Paint(HDC dc) const
{
    if (!visible) return;
    int r = (track.right - track.left) / 2;
    FillRound(dc, track, r, g_th.scrollTrack, g_th.scrollTrack);
    COLORREF c = (hot || dragging) ? g_th.scrollThumbHot : g_th.scrollThumb;
    FillRound(dc, thumb, r, c, c);
}

int ScrollBar::DragTo(int y, int contentH, int viewH) const
{
    if (!visible) return -1;
    int trackH = track.bottom - track.top;
    int th = thumb.bottom - thumb.top;
    int span = trackH - th;
    if (span <= 0) return 0;
    int ty = y - dragOffset - track.top;
    if (ty < 0) ty = 0;
    if (ty > span) ty = span;
    return (int)((double)ty / span * (contentH - viewH));
}

// ===========================================================================
//  Themed popup menu
// ===========================================================================
namespace {

const wchar_t* kMenuClass = L"QSM.Dlg.Menu";

struct MenuState {
    const std::vector<MenuItem>* items = nullptr;
    std::vector<RECT> rects;
    int  hot = -1;
    int  chosen = 0;
    int  itemH = 0, sepH = 0;
    DWORD openedAt = 0;      // the opening click's release must not dismiss us
};

LRESULT CALLBACK MenuProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    MenuState* st = (MenuState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_CREATE: {
        CREATESTRUCTW* cs = (CREATESTRUCTW*)l;
        st = (MenuState*)cs->lpCreateParams;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)st);
        // Clip the window itself to the rounded shape. Painting a rounded rect
        // leaves the four corner pixels showing whatever was behind the popup,
        // which reads as white notches on a dark theme.
        {
            RECT rc; GetClientRect(h, &rc);
            HRGN rgn = CreateRoundRectRgn(0, 0, rc.right + 1, rc.bottom + 1, S(8), S(8));
            SetWindowRgn(h, rgn, FALSE);      // window owns the region now
        }
        st->openedAt = GetTickCount();
        SetCapture(h);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);

        HBRUSH back = CreateSolidBrush(g_th.card);
        FillRect(mem, &rc, back);
        DeleteObject(back);
        FillRound(mem, rc, S(8), g_th.card, g_th.edgeStrong);
        for (size_t i = 0; i < st->items->size(); ++i) {
            const MenuItem& it = (*st->items)[i];
            RECT r = st->rects[i];
            if (it.id == 0) {
                HPEN p = CreatePen(PS_SOLID, 1, g_th.sep);
                HGDIOBJ op = SelectObject(mem, p);
                MoveToEx(mem, r.left + S(10), (r.top + r.bottom) / 2, nullptr);
                LineTo(mem, r.right - S(10), (r.top + r.bottom) / 2);
                SelectObject(mem, op); DeleteObject(p);
                continue;
            }
            bool hot = ((int)i == st->hot) && it.enabled;
            if (hot) {
                RECT hr = { r.left + S(4), r.top, r.right - S(4), r.bottom };
                FillRound(mem, hr, S(6), it.danger ? g_th.danger : g_th.cardSel,
                          it.danger ? g_th.danger : g_th.cardSel);
            }
            COLORREF tc = !it.enabled ? g_th.btnDis
                        : it.danger ? (hot ? g_th.dangerText : g_th.warn)
                        : g_th.text;
            RECT tr = r; tr.left += S(16); tr.right -= S(16);
            Txt(mem, it.label.c_str(), tr, g_f.body, tc, DT_LEFT);
            if (!it.accel.empty())
                Txt(mem, it.accel.c_str(), tr, g_f.small_,
                    hot && it.danger ? g_th.dangerText : g_th.faint, DT_RIGHT);
        }
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        int hot = -1;
        for (size_t i = 0; i < st->rects.size(); ++i) {
            const MenuItem& it = (*st->items)[i];
            if (it.id && it.enabled && PtInRect(&st->rects[i], p)) { hot = (int)i; break; }
        }
        if (hot != st->hot) { st->hot = hot; InvalidateRect(h, nullptr, FALSE); }
        return 0;
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT rc; GetClientRect(h, &rc);
        // The menu takes capture during the press that opened it, so the
        // matching release lands here immediately and outside the client area.
        // Swallowing it is what makes a plain click open the menu and leave it
        // open, instead of flashing shut.
        if (!PtInRect(&rc, p)) {
            if (GetTickCount() - st->openedAt < 350) return 0;
            st->chosen = 0; DestroyWindow(h);
            return 0;
        }
        for (size_t i = 0; i < st->rects.size(); ++i) {
            const MenuItem& it = (*st->items)[i];
            if (it.id && it.enabled && PtInRect(&st->rects[i], p)) {
                sfx::Play(it.danger ? sfx::Cue::Delete : sfx::Cue::Click);
                st->chosen = it.id; DestroyWindow(h); return 0;
            }
        }
        return 0;
    }
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        POINT p = { GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        RECT rc; GetClientRect(h, &rc);
        if (!PtInRect(&rc, p)) { st->chosen = 0; DestroyWindow(h); }
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { st->chosen = 0; DestroyWindow(h); }
        return 0;
    case WM_KILLFOCUS:
        st->chosen = 0; DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        ReleaseCapture();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

} // namespace

int PopupMenu(HWND owner, POINT pt, const std::vector<MenuItem>& items)
{
    MenuState st;
    st.items = &items;
    st.itemH = S(30);
    st.sepH  = S(9);

    // measure
    HDC dc = GetDC(owner);
    int wide = S(120);
    for (const MenuItem& it : items) {
        if (!it.id) continue;
        int w = TextW(dc, it.label, g_f.body) + S(48);
        if (!it.accel.empty()) w += TextW(dc, it.accel, g_f.small_) + S(24);
        if (w > wide) wide = w;
    }
    ReleaseDC(owner, dc);

    int y = S(6);
    st.rects.resize(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        int h = items[i].id ? st.itemH : st.sepH;
        st.rects[i] = { 0, y, wide, y + h };
        y += h;
    }
    int total = y + S(6);

    // keep on screen
    // SPI_GETWORKAREA only describes the primary display, which throws the
    // menu onto the wrong monitor in a multi-monitor setup. Clamp to the work
    // area of whichever monitor the click landed on.
    RECT wa = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    {
        HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi2; ZeroMemory(&mi2, sizeof(mi2)); mi2.cbSize = sizeof(mi2);
        if (mon && GetMonitorInfoW(mon, &mi2)) wa = mi2.rcWork;
        else SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    }
    int x = pt.x, yy = pt.y;
    if (x + wide > wa.right)  x = wa.right - wide;
    if (yy + total > wa.bottom) yy = wa.bottom - total;
    if (x < wa.left) x = wa.left;
    if (yy < wa.top) yy = wa.top;

    HWND h = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kMenuClass, L"",
                             WS_POPUP, x, yy, wide, total, owner, nullptr,
                             g_inst, &st);
    if (!h) return 0;
    sfx::Play(sfx::Cue::Open);
    ShowWindow(h, SW_SHOWNA);
    UpdateWindow(h);

    MSG msg;
    while (IsWindow(h)) {
        BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r == 0)  { PostQuitMessage((int)msg.wParam); break; }
        if (r == -1) break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return st.chosen;
}

// ---------------------------------------------------------------------------
bool RegisterUiClasses()
{
    WNDCLASSEXW wc;
    ZeroMemory(&wc, sizeof(wc)); wc.cbSize = sizeof(wc);
    wc.hInstance = g_inst;
    wc.hCursor   = LoadCursorW(nullptr, IDC_ARROW);

    wc.lpfnWndProc = ConfirmProc; wc.lpszClassName = kConfirmClass;
    if (!RegisterClassExW(&wc)) return false;
    wc.lpfnWndProc = PromptProc;  wc.lpszClassName = kPromptClass;
    if (!RegisterClassExW(&wc)) return false;
    wc.lpfnWndProc = MenuProc;    wc.lpszClassName = kMenuClass;
    wc.style = CS_DROPSHADOW;
    if (!RegisterClassExW(&wc)) return false;
    return true;
}

static bool ShowConfirm(HWND owner, const wchar_t* title, const std::wstring& msg,
                        const wchar_t* okLabel, bool danger, bool alertOnly)
{
    ConfirmState st;
    st.message = msg;
    st.danger = danger;
    st.alertOnly = alertOnly;

    if (!alertOnly) {
        BtnSpec cancel; cancel.label = L"Cancel"; cancel.accent = false;
        cancel.danger = false; cancel.hot = false; cancel.down = false; cancel.id = IDCANCEL;
        st.btns.push_back(cancel);
    }
    BtnSpec ok; ok.label = okLabel ? okLabel : L"OK";
    ok.accent = !danger; ok.danger = danger; ok.hot = false; ok.down = false; ok.id = IDOK;
    st.btns.push_back(ok);

    // height grows with the message so long text isn't clipped
    int w = S(420);
    int lines = 1 + (int)(msg.size() / 46);
    for (wchar_t c : msg) if (c == L'\n') ++lines;
    int h = S(96) + lines * S(19);
    if (h < S(150)) h = S(150);
    if (h > S(420)) h = S(420);

    const DWORD kStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int x, y, fw, fh;
    CenterOn(owner, w, h, kStyle, WS_EX_DLGMODALFRAME, x, y, fw, fh);

    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kConfirmClass, title,
                               kStyle, x, y, fw, fh, owner, nullptr, g_inst, &st);
    if (!dlg) return false;
    RunModal(owner, dlg);
    return st.result;
}

bool Confirm(HWND owner, const wchar_t* title, const std::wstring& message,
             const wchar_t* okLabel, bool danger)
{
    return ShowConfirm(owner, title, message, okLabel, danger, false);
}

void Alert(HWND owner, const wchar_t* title, const std::wstring& message)
{
    ShowConfirm(owner, title, message, L"OK", false, true);
}

bool Prompt(HWND owner, const wchar_t* title, const wchar_t* label,
            std::wstring& io, const wchar_t* okLabel)
{
    PromptState st;
    st.label = label; st.text = io; st.okLabel = okLabel;
    BtnSpec cancel; cancel.label = L"Cancel"; cancel.accent = false; cancel.danger = false;
    cancel.hot = false; cancel.down = false; cancel.id = IDCANCEL;
    BtnSpec ok; ok.label = okLabel; ok.accent = true; ok.danger = false;
    ok.hot = false; ok.down = false; ok.id = IDOK;
    st.btns.push_back(cancel); st.btns.push_back(ok);

    int w = S(440), h = S(160);
    const DWORD kStyle = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    int x, y, fw, fh;
    CenterOn(owner, w, h, kStyle, WS_EX_DLGMODALFRAME, x, y, fw, fh);

    HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kPromptClass, title,
                               kStyle, x, y, fw, fh, owner, nullptr, g_inst, &st);
    if (!dlg) return false;
    RunModal(owner, dlg);
    if (st.result) io = st.text;
    return st.result;
}

} // namespace ui
