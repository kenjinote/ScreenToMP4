#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <thread>
#include <atomic>
#include <chrono>
#include <string>
#include <vector>
#include <mutex>
#include <dwmapi.h>
#include <gdiplus.h>
#include <Shobjidl.h>
#include <codecapi.h>
#include <mftransform.h>
#include <mfobjects.h>
#include <initguid.h>
#include <comdef.h>
#include <Shcore.h>
#include <shellscalingapi.h>
#include <commctrl.h>
#include <shlobj.h>
#include "resource.h"

#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "Shcore.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "Mf.lib")

using namespace Gdiplus;

// -------------------- グローバル変数 --------------------
HWND g_hWnd = nullptr;
HINSTANCE g_hInst = nullptr;
std::atomic<bool> g_recording = false;
std::atomic<bool> g_captureMouse = true;
std::atomic<bool> g_captureClicks = true;
ULONG_PTR g_gdiplusToken = 0;
std::thread g_captureThread;

HDC g_hdcMem = nullptr;
HBITMAP g_hDib = nullptr;
void* g_pDibBits = nullptr;
int g_dibWidth = 0, g_dibHeight = 0;

HWND hButtonStart = nullptr, hButtonStop = nullptr, hCheckboxMouse = nullptr, hCheckboxClicks = nullptr;
HWND hComboBoxTarget = nullptr;
HWND hStaticLabel = nullptr;
HWND hButtonRefresh = nullptr;

HFONT g_hFont = nullptr;

// 【追加】録画ファイルパス格納用グローバル変数
std::wstring g_outputFilePath;


// カスタムメッセージIDを定義
#define WM_RECORDING_FINISHED (WM_USER + 1)
#define ID_BUTTON_REFRESH 6

enum MouseButtonType {
    MouseButtonLeft,
    MouseButtonRight,
    MouseButtonMiddle
};

struct ClickEffect {
    POINT pos;
    DWORD startTick;
    MouseButtonType button;
};
std::vector<ClickEffect> g_clicks;
std::mutex g_clicksMutex;

// マウスフック
HHOOK g_hMouseHook = nullptr;

// キャプチャターゲット情報構造体
enum CaptureType {
    CT_DISPLAY,
    CT_WINDOW
};

struct CaptureTarget {
    CaptureType Type;
    std::wstring Name;
    int AdapterIndex;
    int OutputIndex;
    HWND hWnd;
    RECT DesktopCoordinates;
};

std::vector<CaptureTarget> g_targets;
std::atomic<int> g_selectedTargetIndex = 0;

// -------------------- 関数宣言 --------------------
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void CaptureThread();
void EnsureDibBuffer(int width, int height);
void CleanupDibBuffer();
HRESULT EnumerateTargets(HWND hwnd);
BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam);

void DrawMouseCursor(HDC hdc, const RECT& captureRect, float dpiScaleX, float dpiScaleY);
void DrawClickEffects(HDC hdc, const RECT& captureRect, float dpiScaleX, float dpiScaleY);

// 【追加】ファイルパス生成関数
std::wstring GetDesktopFilePathWithTimestamp();

void ResizeControls(HWND hwnd, UINT dpi);
void CreateScaledFont(UINT dpi);


std::recursive_mutex& GetDibMutex()
{
    static std::recursive_mutex mtx;
    return mtx;
}

LRESULT CALLBACK MouseProc(int nCode, WPARAM wParam, LPARAM lParam);

// -------------------- WinMain --------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow)
{
    // 言語テスト用
	// SetThreadUILanguage(MAKELANGID(LANG_ARABIC, SUBLANG_NEUTRAL));

    g_hInst = hInst;

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    if (FAILED(MFStartup(MF_VERSION))) {
        MessageBox(nullptr, L"MFStartup failed", L"Error", MB_ICONERROR);
        return -1;
    }

    GdiplusStartupInput gdiplusStartupInput;
    GdiplusStartup(&g_gdiplusToken, &gdiplusStartupInput, NULL);

    const wchar_t CLASS_NAME[] = L"ScreenToMP4";
    WNDCLASS wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = CLASS_NAME;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.cbWndExtra = DLGWINDOWEXTRA;
	wc.hIcon = LoadIcon(hInst, MAKEINTRESOURCE(IDI_ICON1));
    RegisterClass(&wc);

    const int INITIAL_WIDTH = 480;
    const int INITIAL_HEIGHT = 280;

    g_hWnd = CreateWindowEx(
        0,
        CLASS_NAME,
        L"ScreenToMP4",
        WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
        CW_USEDEFAULT, CW_USEDEFAULT, INITIAL_WIDTH, INITIAL_HEIGHT,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(g_hWnd, nCmdShow);

    g_hMouseHook = SetWindowsHookEx(WH_MOUSE_LL, MouseProc, hInst, 0);
    if (!g_hMouseHook) {
        MessageBox(g_hWnd, L"SetWindowsHookEx failed", L"Error", MB_ICONERROR);
    }

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        if (!IsDialogMessage(g_hWnd, &msg))
        {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }

    if (g_hMouseHook) {
        UnhookWindowsHookEx(g_hMouseHook);
    }

    if (g_captureThread.joinable()) {
        g_recording = false;
        if (g_captureThread.joinable()) {
            g_captureThread.join();
        }
    }

    if (g_hFont) DeleteObject(g_hFont);

    CleanupDibBuffer();
    GdiplusShutdown(g_gdiplusToken);
    MFShutdown();
    return 0;
}

// -------------------- DPI対応ヘルパー --------------------

int ScaleDPI(int value, UINT dpi)
{
    return MulDiv(value, dpi, 96);
}

void CreateScaledFont(UINT dpi)
{
    if (g_hFont) {
        DeleteObject(g_hFont);
        g_hFont = nullptr;
    }

    const int LOGICAL_FONT_HEIGHT = -16;
    int scaledHeight = ScaleDPI(LOGICAL_FONT_HEIGHT, dpi);

    g_hFont = CreateFont(
        scaledHeight, 0, 0, 0,
        FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        DEFAULT_QUALITY, DEFAULT_PITCH | FF_SWISS,
        L"MS UI Gothic"
    );

    HWND controls[] = { hStaticLabel, hComboBoxTarget, hButtonStart, hButtonStop, hCheckboxMouse, hCheckboxClicks, hButtonRefresh };
    for (HWND ctrl : controls) {
        if (ctrl) {
            SendMessage(ctrl, WM_SETFONT, (WPARAM)g_hFont, TRUE);
        }
    }
}

void ResizeControls(HWND hwnd, UINT dpi)
{
    if (hwnd == g_hWnd) {
        CreateScaledFont(dpi);
    }

    const int MARGIN = 30;
    const int CONTROL_HEIGHT = 30;
    const int BUTTON_WIDTH = 120;
    const int TARGET_LIST_WIDTH_BASE = 200;
    const int REFRESH_BUTTON_WIDTH = 30;
    const int SPACING = 10;

    RECT rcClient;
    GetClientRect(hwnd, &rcClient);
    int clientWidth = rcClient.right - rcClient.left;

    int margin = ScaleDPI(MARGIN, dpi);
    int control_height = ScaleDPI(CONTROL_HEIGHT, dpi);
    int button_width = ScaleDPI(BUTTON_WIDTH, dpi);
    int refresh_button_width = ScaleDPI(REFRESH_BUTTON_WIDTH, dpi);
    int spacing = ScaleDPI(SPACING, dpi);

    int combo_box_width = ScaleDPI(TARGET_LIST_WIDTH_BASE, dpi);

    int currentY = margin;

    // 1. ラベル
    if (hStaticLabel) {
        int total_target_area_width = combo_box_width + spacing + refresh_button_width;
        SetWindowPos(hStaticLabel, NULL,
            margin, currentY,
            clientWidth - total_target_area_width - margin * 2, control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // 2. コンボボックス
    int combo_box_x = clientWidth - margin - refresh_button_width - spacing - combo_box_width;
    if (hComboBoxTarget) {
        SetWindowPos(hComboBoxTarget, NULL,
            combo_box_x, currentY,
            combo_box_width, ScaleDPI(200, dpi),
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // 3. 更新ボタン
    if (hButtonRefresh) {
        SetWindowPos(hButtonRefresh, NULL,
            clientWidth - margin - refresh_button_width, currentY,
            refresh_button_width, control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    currentY += control_height + spacing;

    // 4. 録画開始ボタン
    if (hButtonStart) {
        SetWindowPos(hButtonStart, NULL,
            margin, currentY,
            button_width, control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // 5. 録画停止ボタン
    if (hButtonStop) {
        SetWindowPos(hButtonStop, NULL,
            margin + button_width + spacing, currentY,
            button_width, control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }

    currentY += control_height + spacing;

    // 6. マウスチェックボックス
    if (hCheckboxMouse) {
        SetWindowPos(hCheckboxMouse, NULL,
            margin, currentY,
            ScaleDPI(200, dpi), control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
        // チェックマークの再描画を強制するワークアラウンド
        LONG style = GetWindowLong(hCheckboxMouse, GWL_STYLE);
        SetWindowLong(hCheckboxMouse, GWL_STYLE, style ^ BS_AUTOCHECKBOX);
        SetWindowLong(hCheckboxMouse, GWL_STYLE, style);
        SetWindowPos(hCheckboxMouse, NULL, 0, 0, 0, 0, SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        RedrawWindow(hCheckboxMouse, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    currentY += control_height;

    // 7. クリックチェックボックス
    if (hCheckboxClicks) {
        SetWindowPos(hCheckboxClicks, NULL,
            margin, currentY,
            ScaleDPI(200, dpi), control_height,
            SWP_NOZORDER | SWP_NOACTIVATE);
        // チェックマークの再描画を強制するワークアラウンド
        LONG style = GetWindowLong(hCheckboxClicks, GWL_STYLE);
        SetWindowLong(hCheckboxClicks, GWL_STYLE, style ^ BS_AUTOCHECKBOX);
        SetWindowLong(hCheckboxClicks, GWL_STYLE, style);
        SetWindowPos(hCheckboxClicks, NULL, 0, 0, 0, 0, SWP_NOZORDER | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
        RedrawWindow(hCheckboxClicks, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW);
    }

    RedrawWindow(hwnd, NULL, NULL, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN);
}

// -------------------- GUI --------------------
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    UINT currentDpi = GetDpiForWindow(hwnd);

    switch (msg)
    {
    case WM_CREATE:
    {
		WCHAR szText[256];
		LoadString(g_hInst, IDS_APP_TITLE, szText, _countof(szText));
		SetWindowText(hwnd, szText);

        LoadString(g_hInst, IDS_STRING102, szText, _countof(szText));
        hStaticLabel = CreateWindow(L"STATIC", szText, WS_VISIBLE | WS_CHILD | SS_LEFT,
            0, 0, 0, 0, hwnd, nullptr, g_hInst, nullptr);

        hComboBoxTarget = CreateWindow(L"COMBOBOX", 0,
            WS_VISIBLE | WS_CHILD | WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
            0, 0, 0, 0, hwnd, (HMENU)5, g_hInst, nullptr);

        hButtonRefresh = CreateWindow(L"BUTTON", L"\u27F3",
            WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_PUSHBUTTON,
            0, 0, 0, 0, hwnd, (HMENU)ID_BUTTON_REFRESH, g_hInst, nullptr);

        LoadString(g_hInst, IDS_STRING103, szText, _countof(szText));
        hButtonStart = CreateWindow(L"BUTTON", szText, WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_DEFPUSHBUTTON,
            0, 0, 0, 0, hwnd, (HMENU)1, g_hInst, nullptr);
        LoadString(g_hInst, IDS_STRING104, szText, _countof(szText));
        hButtonStop = CreateWindow(L"BUTTON", szText, WS_VISIBLE | WS_CHILD | WS_TABSTOP | WS_DISABLED | BS_PUSHBUTTON,
            0, 0, 0, 0, hwnd, (HMENU)2, g_hInst, nullptr);

        LoadString(g_hInst, IDS_STRING105, szText, _countof(szText));
        hCheckboxMouse = CreateWindow(L"BUTTON", szText,
            WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
            0, 0, 0, 0, hwnd, (HMENU)3, g_hInst, nullptr);
        LoadString(g_hInst, IDS_STRING106, szText, _countof(szText));
        hCheckboxClicks = CreateWindow(L"BUTTON", szText,
            WS_VISIBLE | WS_CHILD | WS_TABSTOP | BS_AUTOCHECKBOX,
            0, 0, 0, 0, hwnd, (HMENU)4, g_hInst, nullptr);

        SendMessage(hCheckboxMouse, BM_SETCHECK, BST_CHECKED, 0);
        SendMessage(hCheckboxClicks, BM_SETCHECK, BST_CHECKED, 0);

        EnumerateTargets(hwnd);
        ResizeControls(hwnd, currentDpi);
        break;
    }

    case WM_DPICHANGED:
    {
        UINT newDpi = (UINT)LOWORD(wParam);
        if (lParam)
        {
            RECT* const prcNewWindow = (RECT*)lParam;
            SetWindowPos(hwnd,
                NULL,
                prcNewWindow->left,
                prcNewWindow->top,
                prcNewWindow->right - prcNewWindow->left,
                prcNewWindow->bottom - prcNewWindow->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        ResizeControls(hwnd, newDpi);
    }
    break;

    case WM_SIZE:
        ResizeControls(hwnd, currentDpi);
        break;

    case WM_COMMAND:
        if (HIWORD(wParam) == CBN_SELCHANGE && LOWORD(wParam) == 5) {
            int selection = (int)SendMessage(hComboBoxTarget, CB_GETCURSEL, 0, 0);
            if (selection != CB_ERR) {
                g_selectedTargetIndex = selection;
            }
        }
        else if (LOWORD(wParam) == ID_BUTTON_REFRESH)
        {
            int currentSelection = (int)SendMessage(hComboBoxTarget, CB_GETCURSEL, 0, 0);
            SendMessage(hComboBoxTarget, CB_RESETCONTENT, 0, 0);
            g_targets.clear();
            EnumerateTargets(hwnd);

            if (currentSelection >= 0 && currentSelection < g_targets.size()) {
                g_selectedTargetIndex = currentSelection;
                SendMessage(hComboBoxTarget, CB_SETCURSEL, g_selectedTargetIndex, 0);
            }
            else if (!g_targets.empty()) {
                g_selectedTargetIndex = 0;
                SendMessage(hComboBoxTarget, CB_SETCURSEL, 0, 0);
            }
            else {
                g_selectedTargetIndex = 0;
            }
            ResizeControls(hwnd, currentDpi);
        }
        else if (LOWORD(wParam) == 1) // 開始
        {
            int selection = (int)SendMessage(hComboBoxTarget, CB_GETCURSEL, 0, 0);
            if (selection == CB_ERR || g_targets.empty()) {
                WCHAR szText[256];
                LoadString(g_hInst, IDS_STRING107, szText, _countof(szText));
                MessageBox(hwnd, szText, 0, MB_ICONERROR);
                return 0;
            }
            g_selectedTargetIndex = selection;

            if (g_targets[g_selectedTargetIndex].Type == CT_WINDOW) {
                HWND targetHwnd = g_targets[g_selectedTargetIndex].hWnd;
                if (IsIconic(targetHwnd)) {
                    WCHAR szText[256];
                    LoadString(g_hInst, IDS_STRING108, szText, _countof(szText));
                    MessageBox(hwnd, szText, 0, MB_ICONERROR);
                    return 0;
                }
            }

            EnableWindow(hButtonStart, FALSE);
            EnableWindow(hButtonStop, TRUE);
            EnableWindow(hCheckboxMouse, FALSE);
            EnableWindow(hCheckboxClicks, FALSE);
            EnableWindow(hComboBoxTarget, FALSE);
            EnableWindow(hButtonRefresh, FALSE);
			SetFocus(hButtonStop);

            g_captureMouse = (SendMessage(hCheckboxMouse, BM_GETCHECK, 0, 0) == BST_CHECKED);
            g_captureClicks = (SendMessage(hCheckboxClicks, BM_GETCHECK, 0, 0) == BST_CHECKED);

            if (g_captureThread.joinable()) {
                g_recording = false;
                g_captureThread.join();
            }

            // 【修正点 1: ファイルパスの生成と保存】
            g_outputFilePath = GetDesktopFilePathWithTimestamp();

            g_recording = true;
            g_captureThread = std::thread(CaptureThread);
        }
        else if (LOWORD(wParam) == 2) // 停止
        {
            g_recording = false;
            EnableWindow(hButtonStop, FALSE);
        }
        break;

    case WM_RECORDING_FINISHED:
        if (g_captureThread.joinable()) {
            g_captureThread.join();
        }

        EnableWindow(hButtonStart, TRUE);
        EnableWindow(hButtonStop, FALSE);
        EnableWindow(hCheckboxMouse, TRUE);
        EnableWindow(hCheckboxClicks, TRUE);
        EnableWindow(hComboBoxTarget, TRUE);
        EnableWindow(hButtonRefresh, TRUE);
        SetFocus(hButtonStart);

        // 【修正点 4: 完了メッセージにファイル名を表示】
        if (wParam == S_OK) {
            WCHAR szText1[256];
            WCHAR szText2[256];
            LoadString(g_hInst, IDS_STRING109, szText1, _countof(szText1));
            LoadString(g_hInst, IDS_STRING110, szText2, _countof(szText2));
            MessageBox(hwnd, (szText1 + g_outputFilePath).c_str(), szText2, MB_OK);
        }
        else {
            WCHAR szText[256];
            LoadString(g_hInst, IDS_STRING111, szText, _countof(szText));
            MessageBox(hwnd, szText, 0, MB_ICONERROR);
        }

        {
            std::lock_guard<std::mutex> lock(g_clicksMutex);
            g_clicks.clear();
        }
        break;

    case WM_DESTROY:
        g_recording = false;
        if (g_captureThread.joinable()) {
            g_captureThread.join();
        }
        PostQuitMessage(0);
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        break;
    default:
        return DefDlgProc(hwnd, msg, wParam, lParam);
    }
    return 0;
}

// -------------------- DXGIディスプレイ/ウィンドウ列挙 --------------------

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam)
{
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }

    int length = GetWindowTextLength(hwnd);
    if (length == 0) {
        return TRUE;
    }

    std::wstring title(length + 1, L'\0');
    GetWindowText(hwnd, &title[0], length + 1);
    title.resize(length);

    HWND hOwner = GetWindow(hwnd, GW_OWNER);
    if (hOwner != nullptr || hwnd == GetDesktopWindow() || hwnd == GetShellWindow() || hwnd == g_hWnd) {
        return TRUE;
    }

    CaptureTarget target = {};
    target.Type = CT_WINDOW;
    target.hWnd = hwnd;
    target.Name = L"[Window] " + title;

    std::vector<CaptureTarget>* targets = (std::vector<CaptureTarget>*)lParam;
    targets->push_back(target);

    SendMessage(hComboBoxTarget, CB_ADDSTRING, 0, (LPARAM)target.Name.c_str());

    return TRUE;
}


HRESULT EnumerateDisplays(HWND hwnd)
{
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory);
    if (FAILED(hr)) return hr;

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT adapterIndex = 0; factory->EnumAdapters1(adapterIndex, &adapter) != DXGI_ERROR_NOT_FOUND; ++adapterIndex)
    {
        ComPtr<IDXGIOutput> output;
        for (UINT outputIndex = 0; adapter->EnumOutputs(outputIndex, &output) != DXGI_ERROR_NOT_FOUND; ++outputIndex)
        {
            DXGI_OUTPUT_DESC desc;
            output->GetDesc(&desc);

            std::wstring name = desc.DeviceName;

            CaptureTarget target = {};
            target.Type = CT_DISPLAY;
            target.AdapterIndex = (int)adapterIndex;
            target.OutputIndex = (int)outputIndex;
            target.Name = L"[Display] " + std::to_wstring(g_targets.size()) + L": " + name;
            target.DesktopCoordinates = desc.DesktopCoordinates;

            g_targets.push_back(target);
            SendMessage(hComboBoxTarget, CB_ADDSTRING, 0, (LPARAM)target.Name.c_str());

            output.Reset();
        }
        adapter.Reset();
    }

    return S_OK;
}

HRESULT EnumerateTargets(HWND hwnd)
{
    g_targets.clear();
    HRESULT hr = EnumerateDisplays(hwnd);
    if (FAILED(hr)) return hr;

    EnumWindows(EnumWindowsProc, (LPARAM)&g_targets);

    if (!g_targets.empty()) {
        SendMessage(hComboBoxTarget, CB_SETCURSEL, 0, 0);
        g_selectedTargetIndex = 0;
    }
    else {
        WCHAR szText[256];
        LoadString(g_hInst, IDS_STRING112, szText, _countof(szText));
        MessageBox(hwnd, szText, 0, MB_ICONWARNING);
    }

    return S_OK;
}


// -------------------- DIBバッファ管理 --------------------
void EnsureDibBuffer(int width, int height)
{
    std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
    if (g_hdcMem && g_hDib && g_dibWidth == width && g_dibHeight == height)
        return;

    CleanupDibBuffer();

    HDC hdc = GetDC(nullptr);
    g_hdcMem = CreateCompatibleDC(hdc);
    ReleaseDC(nullptr, hdc);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = height; // Bottom-Up DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    g_hDib = CreateDIBSection(g_hdcMem, &bmi, DIB_RGB_COLORS, &g_pDibBits, nullptr, 0);
    SelectObject(g_hdcMem, g_hDib);

    g_dibWidth = width;
    g_dibHeight = height;
}

void CleanupDibBuffer()
{
    std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
    if (g_hdcMem) { DeleteDC(g_hdcMem); g_hdcMem = nullptr; }
    if (g_hDib) { DeleteObject(g_hDib); g_hDib = nullptr; }
    g_pDibBits = nullptr;
    g_dibWidth = g_dibHeight = 0;
}

// -------------------- カーソル描画 --------------------
void DrawMouseCursor(HDC hdc, const RECT& captureRect, float dpiScaleX, float dpiScaleY)
{
    CURSORINFO ci = { sizeof(ci) };
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
    {
        POINT cursor_pos = ci.ptScreenPos;

        if (cursor_pos.x >= captureRect.left && cursor_pos.x < captureRect.right &&
            cursor_pos.y >= captureRect.top && cursor_pos.y < captureRect.bottom)
        {
            ICONINFOEX ii = { sizeof(ii) };
            if (GetIconInfoEx(ci.hCursor, &ii))
            {
                int x = cursor_pos.x - captureRect.left;
                int y = cursor_pos.y - captureRect.top;

                int draw_x = x - ii.xHotspot;
                int draw_y = y - ii.yHotspot;

                int cursor_base_size = 32;
                int scaled_width = (int)(cursor_base_size * dpiScaleX);
                int scaled_height = (int)(cursor_base_size * dpiScaleY);

                DrawIconEx(hdc,
                    draw_x,
                    draw_y,
                    ci.hCursor,
                    scaled_width,
                    scaled_height,
                    0,
                    NULL,
                    DI_NORMAL);

                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
            }
        }
    }
}

// -------------------- クリック効果 --------------------
void DrawClickEffects(HDC hdc, const RECT& captureRect, float dpiScaleX, float dpiScaleY)
{
    std::lock_guard<std::mutex> lock(g_clicksMutex);
    DWORD now = GetTickCount();

    Graphics graphics(hdc);
    graphics.SetSmoothingMode(SmoothingModeAntiAlias);

    auto it = g_clicks.begin();
    while (it != g_clicks.end())
    {
        DWORD elapsed = now - it->startTick;
        if (elapsed > 500) {
            it = g_clicks.erase(it);
            continue;
        }

        POINT click_pos = it->pos;

        if (!(click_pos.x >= captureRect.left && click_pos.x < captureRect.right &&
            click_pos.y >= captureRect.top && click_pos.y < captureRect.bottom))
        {
            ++it;
            continue;
        }

        int draw_x = click_pos.x - captureRect.left;
        int draw_y = click_pos.y - captureRect.top;

        float elapsed_ratio = (float)elapsed / 500.0f;

        int base_radius = 10 + (int)(elapsed_ratio * 25.0f);
        float scaled_radius = base_radius * max(dpiScaleX, dpiScaleY);

        BYTE alpha = (BYTE)max(0, 255 - (int)(elapsed_ratio * 255.0f));

        BYTE r = 0, g = 0, b = 0;
        switch (it->button) {
        case MouseButtonLeft:r = 255; g = 0; b = 0; break;
        case MouseButtonRight:r = 0; g = 0; b = 255; break;
        case MouseButtonMiddle: r = 0; g = 255; b = 0; break;
        }

        Color color(alpha, r, g, b);
        float scaled_pen_width = 2.0f * max(dpiScaleX, dpiScaleY);
        Pen pen(color, scaled_pen_width);

        graphics.DrawEllipse(&pen,
            draw_x - scaled_radius,
            draw_y - scaled_radius,
            scaled_radius * 2.0f,
            scaled_radius * 2.0f);

        ++it;
    }
}

// -------------------- マウスフック --------------------
LRESULT CALLBACK MouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION)
    {
        if (g_recording && g_captureClicks)
        {
            MSLLHOOKSTRUCT* pMhs = (MSLLHOOKSTRUCT*)lParam;
            MouseButtonType buttonType;
            bool isClick = false;

            if (wParam == WM_LBUTTONDOWN) {
                buttonType = MouseButtonLeft;
                isClick = true;
            }
            else if (wParam == WM_RBUTTONDOWN) {
                buttonType = MouseButtonRight;
                isClick = true;
            }
            else if (wParam == WM_MBUTTONDOWN) {
                buttonType = MouseButtonMiddle;
                isClick = true;
            }

            if (isClick) {
                std::lock_guard<std::mutex> lock(g_clicksMutex);
                g_clicks.push_back({ pMhs->pt, GetTickCount(), buttonType });
            }
        }
    }
    return CallNextHookEx(g_hMouseHook, nCode, wParam, lParam);
}

// -------------------- ファイルパス生成関数 --------------------
std::wstring GetDesktopFilePathWithTimestamp()
{
    wchar_t desktopPath[MAX_PATH];
    // デスクトップフォルダのパスを取得
    if (FAILED(SHGetFolderPath(NULL, CSIDL_DESKTOPDIRECTORY, NULL, 0, desktopPath))) {
        // 失敗した場合のフォールバック (実行ディレクトリ)
        return L"ScreenCapture.mp4";
    }

    // 日時秒の文字列を生成
    SYSTEMTIME st;
    GetLocalTime(&st);

    wchar_t timeStamp[64];
    // フォーマット例: YYYYMMDD_HHMMSS
    wsprintfW(timeStamp, L"%04d%02d%02d_%02d%02d%02d",
        st.wYear, st.wMonth, st.wDay,
        st.wHour, st.wMinute, st.wSecond);

    // フルパスを構築
    std::wstring filePath = desktopPath;
    filePath += L"\\";
    filePath += L"ScreenCapture_";
    filePath += timeStamp;
    filePath += L".mp4";

    return filePath;
}


// -------------------- CaptureThread --------------------
void CaptureThread()
{
    HRESULT hr = S_OK;
    HRESULT result_hr = S_OK;

    // --- 変数宣言 (オーディオ関連を削除) ---
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<IMFSinkWriter> pWriter;
    ComPtr<IMFAttributes> pAttr;
    ComPtr<IMFMediaType> pMediaTypeOut;
    ComPtr<IMFMediaType> pMediaTypeIn;

    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput1> output1;
    ComPtr<IDXGIFactory1> factory;

    int width = 0;
    int height = 0;
    DWORD videoStreamIndex = 0;

    LARGE_INTEGER start_time = { 0 };
    LARGE_INTEGER frequency = { 0 };

    CaptureTarget selectedTarget = { CT_DISPLAY, L"", 0, 0, nullptr, {0, 0, 0, 0} };

    float dpiScaleX = 1.0f;
    float dpiScaleY = 1.0f;

    RECT displayRect = { 0 };
    RECT captureRect = { 0 };
    int captureAdapterIndex = 0;
    int captureOutputIndex = 0;
    int outputWidth = 0;
    int outputHeight = 0;
    LONGLONG nextVideoTime = 0;
    const LONGLONG rtDuration = 10 * 1000 * 1000 / 30; // 30fps

    HMONITOR hMonitor = nullptr;
    // ---------------------------------------------------------------------------------------


    // COM初期化
    if (FAILED(hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) {
        result_hr = hr;
        goto cleanup;
    }

    // 1. ターゲット情報の取得
    if (g_selectedTargetIndex >= g_targets.size()) {
        result_hr = E_INVALIDARG;
        goto cleanup;
    }
    selectedTarget = g_targets[g_selectedTargetIndex];

    // 2. DXGIデバイス作成
    hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION,
        &device, nullptr, &context);
    if (FAILED(hr)) {
        result_hr = hr;
        goto cleanup;
    }

    // 3. キャプチャ対象の特定とDXGIターゲットの決定
    captureAdapterIndex = selectedTarget.AdapterIndex;
    captureOutputIndex = selectedTarget.OutputIndex;
    captureRect = selectedTarget.DesktopCoordinates;

    if (selectedTarget.Type == CT_WINDOW) {
        RECT windowRect;
        GetClientRect(selectedTarget.hWnd, &windowRect);
        ClientToScreen(selectedTarget.hWnd, (LPPOINT)&windowRect.left);
        ClientToScreen(selectedTarget.hWnd, (LPPOINT)&windowRect.right);
        captureRect = windowRect;

        hMonitor = MonitorFromRect(&windowRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEX monitorInfo = { sizeof(MONITORINFOEX) };
        GetMonitorInfo(hMonitor, &monitorInfo);
        displayRect = monitorInfo.rcMonitor;

        ComPtr<IDXGIFactory1> tmpFactory;
        CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&tmpFactory);
        ComPtr<IDXGIAdapter1> tmpAdapter;

        bool foundDisplay = false;
        for (UINT adapterIdx = 0; tmpFactory->EnumAdapters1(adapterIdx, (IDXGIAdapter1**)&tmpAdapter) != DXGI_ERROR_NOT_FOUND; ++adapterIdx)
        {
            ComPtr<IDXGIOutput> tmpOutput;
            for (UINT outputIdx = 0; tmpAdapter->EnumOutputs(outputIdx, &tmpOutput) != DXGI_ERROR_NOT_FOUND; ++outputIdx)
            {
                DXGI_OUTPUT_DESC desc;
                tmpOutput->GetDesc(&desc);
                if (EqualRect(&desc.DesktopCoordinates, &monitorInfo.rcMonitor)) {
                    captureAdapterIndex = adapterIdx;
                    captureOutputIndex = outputIdx;
                    foundDisplay = true;
                    break;
                }
                tmpOutput.Reset();
            }
            if (foundDisplay) break;
            tmpAdapter.Reset();
        }

        if (!foundDisplay) { result_hr = E_FAIL; goto cleanup; }

        width = displayRect.right - displayRect.left;
        height = displayRect.bottom - displayRect.top;
    }
    else {
        displayRect = selectedTarget.DesktopCoordinates;
        width = displayRect.right - displayRect.left;
        height = displayRect.bottom - displayRect.top;
    }


    // 4. DPIスケールの計算
    hMonitor = MonitorFromRect(&displayRect, MONITOR_DEFAULTTONEAREST);
    UINT dpiX, dpiY;
    if (SUCCEEDED(GetDpiForMonitor(hMonitor, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)))
    {
        dpiScaleX = (float)dpiX / 96.0f;
        dpiScaleY = (float)dpiY / 96.0f;
    }


    // 5. DXGI複製オブジェクトの取得
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory))) { result_hr = E_FAIL; goto cleanup; }
    if (FAILED(factory->EnumAdapters(captureAdapterIndex, (IDXGIAdapter**)&adapter))) { result_hr = E_FAIL; goto cleanup; }
    if (FAILED(adapter->EnumOutputs(captureOutputIndex, (IDXGIOutput**)&output))) { result_hr = E_FAIL; goto cleanup; }
    if (FAILED(output.As(&output1))) { result_hr = E_FAIL; goto cleanup; }

    hr = output1->DuplicateOutput(device.Get(), &duplication);
    if (FAILED(hr)) { result_hr = hr; goto cleanup; }

    // 6. 出力サイズとDIBバッファの準備
    outputWidth = captureRect.right - captureRect.left;
    outputHeight = captureRect.bottom - captureRect.top;
    EnsureDibBuffer(outputWidth, outputHeight);


    // 7. Sink Writer 準備 (ビデオのみ)
    if (FAILED(hr = MFCreateAttributes(&pAttr, 1))) { result_hr = hr; goto cleanup; }
    pAttr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    // 【修正点 2: 生成されたファイルパスを使用】
    hr = MFCreateSinkWriterFromURL(g_outputFilePath.c_str(), nullptr, pAttr.Get(), &pWriter);
    if (FAILED(hr)) { result_hr = hr; goto cleanup; }

    // 8. メディアタイプ設定 (ビデオ)
    MFCreateMediaType(&pMediaTypeOut);
    pMediaTypeOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pMediaTypeOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pMediaTypeOut->SetUINT32(MF_MT_AVG_BITRATE, 8000000);
    pMediaTypeOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(pMediaTypeOut.Get(), MF_MT_FRAME_SIZE, outputWidth, outputHeight);
    MFSetAttributeRatio(pMediaTypeOut.Get(), MF_MT_FRAME_RATE, 30, 1);
    MFSetAttributeRatio(pMediaTypeOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    pWriter->AddStream(pMediaTypeOut.Get(), &videoStreamIndex);

    MFCreateMediaType(&pMediaTypeIn);
    pMediaTypeIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pMediaTypeIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(pMediaTypeIn.Get(), MF_MT_FRAME_SIZE, outputWidth, outputHeight);
    MFSetAttributeRatio(pMediaTypeIn.Get(), MF_MT_FRAME_RATE, 30, 1);
    MFSetAttributeRatio(pMediaTypeIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    pWriter->SetInputMediaType(videoStreamIndex, pMediaTypeIn.Get(), nullptr);

    // --- オーディオ初期化/設定は完全に削除 ---

    if (FAILED(hr = pWriter->BeginWriting())) { result_hr = hr; goto cleanup; }

    // 9. メインキャプチャループ
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start_time);

    LONGLONG rtStart;
    DWORD cbBuffer;

    while (g_recording)
    {
        // --- オーディオ処理は削除 ---

        // --- ビデオ処理 ---
        {
            if (selectedTarget.Type == CT_WINDOW) {
                RECT windowRect;
                GetClientRect(selectedTarget.hWnd, &windowRect);
                ClientToScreen(selectedTarget.hWnd, (LPPOINT)&windowRect.left);
                ClientToScreen(selectedTarget.hWnd, (LPPOINT)&windowRect.right);
                captureRect = windowRect;

                if (!IsWindow(selectedTarget.hWnd) || IsIconic(selectedTarget.hWnd)) {
                    g_recording = false;
                    break;
                }
            }

            DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
            ComPtr<IDXGIResource> desktopResource;

            hr = duplication->AcquireNextFrame(100, &frameInfo, &desktopResource);

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                if (!g_recording) break;
                continue;
            }
            if (FAILED(hr))
            {
                if (hr != DXGI_ERROR_INVALID_CALL) {
                    result_hr = hr;
                    break;
                }
            }

            if (!g_recording) break;

            // ローカルスコープでリソースを管理し、自動解放を保証する
            {
                ComPtr<ID3D11Texture2D> texture;
                desktopResource.As(&texture);

                D3D11_TEXTURE2D_DESC stagingDesc;
                texture->GetDesc(&stagingDesc);
                stagingDesc.Usage = D3D11_USAGE_STAGING;
                stagingDesc.BindFlags = 0;
                stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                stagingDesc.MiscFlags = 0;

                ComPtr<ID3D11Texture2D> staging;
                if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) { result_hr = E_FAIL; break; }
                context->CopyResource(staging.Get(), texture.Get());

                // GPUコマンドの強制実行（メモリ使用量増加対策）
                context->Flush();

                D3D11_MAPPED_SUBRESOURCE mapped;
                if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) { result_hr = E_FAIL; break; }

                // --- GDI/CPUへの転送 ---
                {
                    std::lock_guard<std::recursive_mutex> lock(GetDibMutex());

                    BYTE* src = (BYTE*)mapped.pData;
                    BYTE* dst = (BYTE*)g_pDibBits;
                    int srcRowPitch = mapped.RowPitch;
                    int dstRowPitch = outputWidth * 4;
                    int windowHeight = outputHeight;

                    if (selectedTarget.Type == CT_WINDOW)
                    {
                        int offsetX = captureRect.left - displayRect.left;
                        int offsetY = captureRect.top - displayRect.top;

                        for (int y = 0; y < windowHeight; y++) {
                            BYTE* src_row = src + (offsetY + y) * srcRowPitch + offsetX * 4;
                            BYTE* dst_row = dst + (windowHeight - 1 - y) * dstRowPitch;
                            memcpy(dst_row, src_row, dstRowPitch);
                        }
                    }
                    else
                    {
                        for (int y = 0; y < height; y++) {
                            memcpy(dst + (height - 1 - y) * dstRowPitch,
                                src + y * srcRowPitch,
                                dstRowPitch);
                        }
                    }
                }

                context->Unmap(staging.Get(), 0);
            }

            duplication->ReleaseFrame();
            desktopResource.Reset();

            // GDI描画 (マウスカーソルとクリック効果)
            HDC hdc = g_hdcMem;
            const RECT& drawingRect = captureRect;

            if (g_captureMouse)
                DrawMouseCursor(hdc, drawingRect, dpiScaleX, dpiScaleY);
            if (g_captureClicks)
                DrawClickEffects(hdc, drawingRect, dpiScaleX, dpiScaleY);

            // Media Foundationへの書き込み
            LARGE_INTEGER current_time;
            QueryPerformanceCounter(&current_time);
            LONGLONG actual_ticks = current_time.QuadPart - start_time.QuadPart;
            rtStart = (actual_ticks * 10000000) / frequency.QuadPart;

            ComPtr<IMFSample> pVideoSample;
            ComPtr<IMFMediaBuffer> pBuffer;
            cbBuffer = outputWidth * outputHeight * 4;

            if (FAILED(MFCreateMemoryBuffer(cbBuffer, &pBuffer))) { result_hr = E_FAIL; break; }

            BYTE* pData = nullptr;
            pBuffer->Lock(&pData, NULL, NULL);
            {
                std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
                memcpy(pData, g_pDibBits, cbBuffer);
            }
            pBuffer->Unlock();
            pBuffer->SetCurrentLength(cbBuffer);

            MFCreateSample(&pVideoSample);
            pVideoSample->AddBuffer(pBuffer.Get());
            pVideoSample->SetSampleTime(rtStart);
            pVideoSample->SetSampleDuration(rtDuration);

            pBuffer.Reset();

            hr = pWriter->WriteSample(videoStreamIndex, pVideoSample.Get());
            if (FAILED(hr)) {
                result_hr = hr;
                break;
            }

            pVideoSample.Reset();

            nextVideoTime = rtStart + rtDuration;
        }
    }

    // 終了処理
    if (SUCCEEDED(result_hr) && pWriter) {
        if (FAILED(hr = pWriter->Finalize())) { result_hr = hr; }
    }

cleanup:
    PostMessage(g_hWnd, WM_RECORDING_FINISHED, (WPARAM)result_hr, 0);
    CoUninitialize();
}