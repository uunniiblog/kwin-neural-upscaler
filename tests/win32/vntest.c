// SPDX-FileCopyrightText: 2026 kwin-neural-upscaler contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Test "visual novel" for kwin-neural-upscaler: a 640x480 scene with a
// typewriter text box, drawn the way old games do it.
//
//   vntest.exe gdi          windowed GDI
//   vntest.exe gdi-fs       ChangeDisplaySettings(640x480) + fullscreen popup
//   vntest.exe ddraw        DirectDraw exclusive fullscreen, SetDisplayMode(640x480x32), flipping
//   vntest.exe ddraw-win    DirectDraw windowed (clipper + Blt to the primary surface)
//   --menu                  windowed modes: a Win32 menu bar above the picture
//   --owner                 windowed modes: owned by an invisible 1x1 window, which is
//                           the one listed in the taskbar (Delphi, Visual Basic)
//   options: --image file.bmp (24-bit, used as background), --log file (clicks),
//            --steal (take the foreground on mouse hover)
//            --dialog KIND (opened on right click and when the window is closed):
//              box      a message box owned by the game
//              free     a message box without an owner
//              shaped   a borderless, shaped window with its own buttons
//              small    a window with a title bar and a close button
//              big      a window larger than the game
//            --dialog-after MS (also opened by itself, once)
//
// Left clicks are logged as "x y" (client coordinates) and marked with a cross,
// which is how input mapping is tested.
//
// Build: i686-w64-mingw32-gcc -O2 -o vntest.exe vntest.c -lgdi32 -luser32 -lddraw -ldxguid -mwindows

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ddraw.h>
#include <stdio.h>
#include <string.h>

#define W 640
#define H 480

static HWND g_hwnd;
static HBITMAP g_background;
static HDC g_bgdc;
static int g_chars;
static int g_clicks[64][2];
static int g_nclicks;
static FILE *g_log;
static int g_steal; // --steal: grab the foreground on mouse hover, like some engines
static LPDIRECTDRAW g_dd;
static LPDIRECTDRAWSURFACE g_primary, g_back;
static int g_mode; // 0 gdi, 1 gdi-fs, 2 ddraw, 3 ddraw-win

static const char *g_text =
    "The cherry blossoms were already falling when she finally turned around. "
    "\"You came back,\" she said, as if it were the most natural thing in the world.";

static void make_background(HDC dc)
{
    // sky gradient, hills, a "character" made of circles and thin lines,
    // and fine text: the kind of content upscalers are judged on
    for (int y = 0; y < H; ++y) {
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(120 + y / 6, 170 + y / 10, 235 - y / 8));
        HGDIOBJ old = SelectObject(dc, pen);
        MoveToEx(dc, 0, y, NULL);
        LineTo(dc, W, y);
        SelectObject(dc, old);
        DeleteObject(pen);
    }
    HBRUSH hill = CreateSolidBrush(RGB(90, 160, 90));
    HGDIOBJ ob = SelectObject(dc, hill);
    Ellipse(dc, -200, 300, 400, 700);
    Ellipse(dc, 250, 330, 900, 760);
    SelectObject(dc, ob);
    DeleteObject(hill);

    HBRUSH skin = CreateSolidBrush(RGB(250, 225, 205));
    HBRUSH hair = CreateSolidBrush(RGB(150, 70, 110));
    HPEN line = CreatePen(PS_SOLID, 1, RGB(60, 30, 40));
    SelectObject(dc, line);
    SelectObject(dc, hair);
    Ellipse(dc, 230, 60, 410, 260);
    SelectObject(dc, skin);
    Ellipse(dc, 255, 95, 385, 245);
    SelectObject(dc, hair);
    Pie(dc, 240, 70, 400, 200, 400, 135, 240, 135);
    HBRUSH eye = CreateSolidBrush(RGB(40, 90, 170));
    SelectObject(dc, eye);
    Ellipse(dc, 285, 160, 305, 185);
    Ellipse(dc, 335, 160, 355, 185);
    MoveToEx(dc, 310, 215, NULL);
    LineTo(dc, 330, 215);
    for (int i = 0; i < 12; ++i) { // hair strands
        MoveToEx(dc, 250 + i * 12, 90, NULL);
        LineTo(dc, 240 + i * 13, 255);
    }
    DeleteObject(eye);
    DeleteObject(skin);
    DeleteObject(hair);
    DeleteObject(line);

    SetBkMode(dc, TRANSPARENT);
    HFONT small = CreateFontA(11, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, "Tahoma");
    HGDIOBJ of = SelectObject(dc, small);
    SetTextColor(dc, RGB(20, 20, 60));
    TextOutA(dc, 8, 6, "SAVE  LOAD  CONFIG  SKIP  AUTO  LOG", 35);
    SelectObject(dc, of);
    DeleteObject(small);
}

static int g_uncapped; // --uncapped: redraw as fast as possible, like a game without a frame limit
static unsigned g_frames;

static void draw_scene(HDC dc)
{
    BitBlt(dc, 0, 0, W, H, g_bgdc, 0, 0, SRCCOPY);
    if (g_uncapped) {
        // a bar that moves every frame, so that every frame really changes
        HBRUSH bar = CreateSolidBrush(RGB(255, 80, 80));
        RECT b = {(int)(g_frames % (W - 40)), 300, (int)(g_frames % (W - 40)) + 40, 320};
        FillRect(dc, &b, bar);
        DeleteObject(bar);
    }
    // text box
    HBRUSH box = CreateSolidBrush(RGB(30, 25, 50));
    RECT r = {20, 330, W - 20, H - 20};
    FillRect(dc, &r, box);
    DeleteObject(box);
    HPEN frame = CreatePen(PS_SOLID, 2, RGB(230, 200, 120));
    HGDIOBJ op = SelectObject(dc, frame);
    HGDIOBJ obr = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, r.left, r.top, r.right, r.bottom);
    SelectObject(dc, obr);
    SelectObject(dc, op);
    DeleteObject(frame);

    SetBkMode(dc, TRANSPARENT);
    HFONT name = CreateFontA(18, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, "Tahoma");
    HFONT body = CreateFontA(16, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, NONANTIALIASED_QUALITY, 0, "Tahoma");
    HGDIOBJ of = SelectObject(dc, name);
    SetTextColor(dc, RGB(255, 190, 210));
    TextOutA(dc, 36, 340, "Sakura", 6);
    SelectObject(dc, body);
    SetTextColor(dc, RGB(250, 250, 250));
    RECT tr = {36, 366, W - 36, H - 30};
    int n = g_chars < (int)strlen(g_text) ? g_chars : (int)strlen(g_text);
    DrawTextA(dc, g_text, n, &tr, DT_WORDBREAK);
    SelectObject(dc, of);
    DeleteObject(name);
    DeleteObject(body);

    HPEN red = CreatePen(PS_SOLID, 1, RGB(255, 0, 0));
    op = SelectObject(dc, red);
    for (int i = 0; i < g_nclicks; ++i) {
        int x = g_clicks[i][0], y = g_clicks[i][1];
        MoveToEx(dc, x - 6, y, NULL);
        LineTo(dc, x + 7, y);
        MoveToEx(dc, x, y - 6, NULL);
        LineTo(dc, x, y + 7);
    }
    SelectObject(dc, op);
    DeleteObject(red);
}

static char g_dialog[16]; // --dialog

static LRESULT CALLBACK dialogproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        HBRUSH back = CreateSolidBrush(RGB(240, 220, 120));
        FillRect(dc, &r, back);
        DeleteObject(back);
        SetBkMode(dc, TRANSPARENT);
        DrawTextA(dc, "Quit? (left: yes, right: no)", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (g_log) {
            fprintf(g_log, "dialog %d %d\n", (short)LOWORD(lp), (short)HIWORD(lp));
            fflush(g_log);
        }
        return 0;
    case WM_RBUTTONDOWN:
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void open_dialog(void)
{
    static int open;
    if (!g_dialog[0] || open) {
        return;
    }
    const int own = strcmp(g_dialog, "free") != 0;
    if (!own || !strcmp(g_dialog, "box")) {
        open = 1;
        int res = MessageBoxA(own ? g_hwnd : NULL, "Quit the game?", "vntest dialog", MB_YESNO | MB_ICONWARNING);
        open = 0;
        if (g_log) {
            fprintf(g_log, "answer %d\n", res);
            fflush(g_log);
        }
        return;
    }
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = dialogproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "vntestdialog";
    RegisterClassA(&wc);
    const int big = !strcmp(g_dialog, "big");
    const int framed = big || !strcmp(g_dialog, "small");
    const int w = big ? 900 : 270, h = big ? 700 : 130;
    HWND d = CreateWindowExA(0, "vntestdialog", "vntest dialog", framed ? WS_OVERLAPPEDWINDOW : WS_POPUP, 100, 100, w, h, g_hwnd, NULL,
                             wc.hInstance, NULL);
    if (!framed) {
        SetWindowRgn(d, CreateRoundRectRgn(0, 0, w, h, 60, 60), FALSE);
    }
    ShowWindow(d, SW_SHOW);
}

static void present(void)
{
    if (g_mode == 2 && g_back) {
        HDC dc;
        if (IDirectDrawSurface_GetDC(g_back, &dc) == DD_OK) {
            draw_scene(dc);
            IDirectDrawSurface_ReleaseDC(g_back, dc);
        }
        if (IDirectDrawSurface_Flip(g_primary, NULL, DDFLIP_WAIT) == DDERR_SURFACELOST) {
            IDirectDrawSurface_Restore(g_primary);
        }
    } else if (g_mode == 3 && g_back) {
        HDC dc;
        if (IDirectDrawSurface_GetDC(g_back, &dc) == DD_OK) {
            draw_scene(dc);
            IDirectDrawSurface_ReleaseDC(g_back, dc);
        }
        POINT p = {0, 0};
        ClientToScreen(g_hwnd, &p);
        RECT dst = {p.x, p.y, p.x + W, p.y + H};
        IDirectDrawSurface_Blt(g_primary, &dst, g_back, NULL, DDBLT_WAIT, NULL);
    } else {
        InvalidateRect(g_hwnd, NULL, FALSE);
    }
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (g_mode < 2) {
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, W, H);
            HGDIOBJ old = SelectObject(mem, bmp);
            draw_scene(mem);
            RECT cr;
            GetClientRect(hwnd, &cr);
            // gdi-fs: the window may be larger than 640x480 if the mode change
            // failed (Xwayland); like real games, leave black around the frame
            if (cr.right > W || cr.bottom > H) {
                FillRect(dc, &cr, (HBRUSH)GetStockObject(BLACK_BRUSH));
            }
            BitBlt(dc, (cr.right - W) / 2, (cr.bottom - H) / 2, W, H, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        if (g_mode >= 2) {
            present();
        }
        return 0;
    }
    case WM_CLOSE:
        if (g_dialog[0]) {
            open_dialog();
            return 0;
        }
        break;
    case WM_RBUTTONDOWN:
        open_dialog();
        return 0;
    case WM_TIMER:
        if (wp == 2) {
            KillTimer(hwnd, 2);
            open_dialog();
            return 0;
        }
        if (g_chars <= (int)strlen(g_text) + 20) {
            ++g_chars;
        } else {
            g_chars = 0;
        }
        present();
        return 0;
    case WM_MOUSEMOVE:
        if (g_steal && GetForegroundWindow() != hwnd) {
            BOOL ok = SetForegroundWindow(hwnd);
            if (g_log) {
                fprintf(g_log, "# steal %d\n", ok);
                fflush(g_log);
            }
        }
        break;
    case WM_LBUTTONDOWN: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (g_mode == 1) {
            RECT cr;
            GetClientRect(hwnd, &cr);
            x -= (cr.right - W) / 2;
            y -= (cr.bottom - H) / 2;
        }
        if (g_nclicks < 64) {
            g_clicks[g_nclicks][0] = x;
            g_clicks[g_nclicks][1] = y;
            ++g_nclicks;
        }
        if (g_log) {
            fprintf(g_log, "%d %d\n", x, y);
            fflush(g_log);
        }
        present();
        return 0;
    }
    case WM_KEYDOWN:
        if (g_log) {
            fprintf(g_log, "# key %u\n", (unsigned)wp);
            fflush(g_log);
        }
        if (wp == VK_ESCAPE) {
            DestroyWindow(hwnd);
        } else if (wp == VK_SPACE) {
            g_chars = 0;
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static int init_ddraw(void)
{
    if (DirectDrawCreate(NULL, &g_dd, NULL) != DD_OK) {
        return 0;
    }
    DDSURFACEDESC sd;
    if (g_mode == 2) {
        if (IDirectDraw_SetCooperativeLevel(g_dd, g_hwnd, DDSCL_EXCLUSIVE | DDSCL_FULLSCREEN) != DD_OK) {
            return 0;
        }
        if (IDirectDraw_SetDisplayMode(g_dd, W, H, 32) != DD_OK) {
            return 0;
        }
        memset(&sd, 0, sizeof(sd));
        sd.dwSize = sizeof(sd);
        sd.dwFlags = DDSD_CAPS | DDSD_BACKBUFFERCOUNT;
        sd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
        sd.dwBackBufferCount = 1;
        if (IDirectDraw_CreateSurface(g_dd, &sd, &g_primary, NULL) != DD_OK) {
            return 0;
        }
        DDSCAPS caps = {DDSCAPS_BACKBUFFER};
        if (IDirectDrawSurface_GetAttachedSurface(g_primary, &caps, &g_back) != DD_OK) {
            return 0;
        }
    } else {
        if (IDirectDraw_SetCooperativeLevel(g_dd, g_hwnd, DDSCL_NORMAL) != DD_OK) {
            return 0;
        }
        memset(&sd, 0, sizeof(sd));
        sd.dwSize = sizeof(sd);
        sd.dwFlags = DDSD_CAPS;
        sd.ddsCaps.dwCaps = DDSCAPS_PRIMARYSURFACE;
        if (IDirectDraw_CreateSurface(g_dd, &sd, &g_primary, NULL) != DD_OK) {
            return 0;
        }
        LPDIRECTDRAWCLIPPER clipper;
        IDirectDraw_CreateClipper(g_dd, 0, &clipper, NULL);
        IDirectDrawClipper_SetHWnd(clipper, 0, g_hwnd);
        IDirectDrawSurface_SetClipper(g_primary, clipper);
        memset(&sd, 0, sizeof(sd));
        sd.dwSize = sizeof(sd);
        sd.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT;
        sd.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN;
        sd.dwWidth = W;
        sd.dwHeight = H;
        if (IDirectDraw_CreateSurface(g_dd, &sd, &g_back, NULL) != DD_OK) {
            return 0;
        }
    }
    return 1;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    (void)prev;
    (void)show;
    char image[MAX_PATH] = "", logpath[MAX_PATH] = "";
    if (strstr(cmd, "ddraw-win")) {
        g_mode = 3;
    } else if (strstr(cmd, "ddraw")) {
        g_mode = 2;
    } else if (strstr(cmd, "gdi-fs")) {
        g_mode = 1;
    }
    const char *p = strstr(cmd, "--image ");
    if (p) {
        sscanf(p + 8, "%259s", image);
    }
    g_steal = strstr(cmd, "--steal") != NULL;
    g_uncapped = strstr(cmd, "--uncapped") != NULL;
    const int withMenu = strstr(cmd, "--menu") != NULL;
    p = strstr(cmd, "--dialog ");
    if (p) {
        sscanf(p + 9, "%15s", g_dialog);
    }
    int dialogAfter = 0;
    p = strstr(cmd, "--dialog-after ");
    if (p) {
        sscanf(p + 15, "%d", &dialogAfter);
    }
    p = strstr(cmd, "--log ");
    if (p) {
        sscanf(p + 6, "%259s", logpath);
    }
    if (logpath[0]) {
        g_log = fopen(logpath, "w");
    }

    HDC screen = GetDC(NULL);
    g_bgdc = CreateCompatibleDC(screen);
    if (image[0]) {
        g_background = (HBITMAP)LoadImageA(NULL, image, IMAGE_BITMAP, W, H, LR_LOADFROMFILE);
    }
    if (!g_background) {
        g_background = CreateCompatibleBitmap(screen, W, H);
        SelectObject(g_bgdc, g_background);
        make_background(g_bgdc);
    } else {
        SelectObject(g_bgdc, g_background);
    }
    ReleaseDC(NULL, screen);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = "vntest";
    RegisterClassA(&wc);

    if (g_mode == 1) {
        DEVMODEA dm = {0};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = W;
        dm.dmPelsHeight = H;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        LONG res = ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN);
        if (g_log) {
            fprintf(g_log, "# ChangeDisplaySettings: %ld\n", res);
        }
        g_hwnd = CreateWindowExA(WS_EX_TOPMOST, "vntest", "vntest gdi-fs", WS_POPUP | WS_VISIBLE, 0, 0,
                                 GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN), NULL, NULL, inst, NULL);
    } else if (g_mode == 2) {
        g_hwnd = CreateWindowExA(WS_EX_TOPMOST, "vntest", "vntest ddraw", WS_POPUP | WS_VISIBLE, 0, 0, W, H, NULL, NULL, inst, NULL);
    } else {
        RECT r = {0, 0, W, H};
        HMENU menu = NULL;
        if (withMenu) {
            menu = CreateMenu();
            AppendMenuA(menu, MF_STRING, 101, "&File");
            AppendMenuA(menu, MF_STRING, 102, "&Display");
            AppendMenuA(menu, MF_STRING, 103, "Text &Language");
            AppendMenuA(menu, MF_STRING, 104, "Progress &Controls");
            AppendMenuA(menu, MF_STRING, 105, "&Help");
        }
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX, menu != NULL);
        HWND owner = NULL;
        if (strstr(cmd, "--owner")) {
            owner = CreateWindowExA(WS_EX_APPWINDOW, "static", "vntest owner", WS_POPUP | WS_VISIBLE | WS_SYSMENU | WS_MINIMIZEBOX, 300, 300,
                                    1, 1, NULL, NULL, inst, NULL);
        }
        g_hwnd = CreateWindowA("vntest", g_mode == 3 ? "vntest ddraw-win" : "vntest gdi",
                               (WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX) | WS_VISIBLE, CW_USEDEFAULT,
                               CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, owner, menu, inst, NULL);
    }
    if (g_mode >= 2 && !init_ddraw()) {
        MessageBoxA(g_hwnd, "DirectDraw initialisation failed", "vntest", MB_OK);
        return 1;
    }
    SetTimer(g_hwnd, 1, 120, NULL);
    if (dialogAfter > 0) {
        SetTimer(g_hwnd, 2, dialogAfter, NULL);
    }

    MSG msg;
    if (g_uncapped) {
        DWORD start = GetTickCount();
        unsigned counted = 0;
        for (;;) {
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    goto done;
                }
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
            ++g_frames;
            present();
            UpdateWindow(g_hwnd);
            if (g_log && GetTickCount() - start >= 1000) { // the game's own frame rate
                fprintf(g_log, "# fps %u\n", g_frames - counted);
                fflush(g_log);
                counted = g_frames;
                start = GetTickCount();
            }
        }
    }
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
done:
    if (g_dd) {
        IDirectDraw_RestoreDisplayMode(g_dd);
    }
    if (g_mode == 1) {
        ChangeDisplaySettingsA(NULL, 0);
    }
    return 0;
}
