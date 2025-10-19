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

#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "Msimg32.lib")

using namespace Gdiplus;

// -------------------- グローバル変数 --------------------
HWND g_hWnd = nullptr;
std::atomic<bool> g_recording = false;
std::atomic<bool> g_captureMouse = true;
std::atomic<bool> g_captureClicks = true;
ULONG_PTR g_gdiplusToken = 0;
std::thread g_captureThread;

HDC g_hdcMem = nullptr;
HBITMAP g_hDib = nullptr;
void* g_pDibBits = nullptr;
int g_dibWidth = 0, g_dibHeight = 0;
// 元の g_dibMutex は削除し、GetDibMutex 関数を使用します

HWND hButtonStart = nullptr, hButtonStop = nullptr, hCheckboxMouse = nullptr, hCheckboxClicks = nullptr;

// カスタムメッセージIDを定義
#define WM_RECORDING_FINISHED (WM_USER + 1)

// クリック効果 --------------------
struct ClickEffect { POINT pos; DWORD startTick; };
std::vector<ClickEffect> g_clicks;
std::mutex g_clicksMutex;

// マウスフック --------------------
HHOOK g_hMouseHook = nullptr;

// -------------------- 関数宣言 --------------------
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void CaptureThread();
void EnsureDibBuffer(int width, int height);
void CleanupDibBuffer();

// DIB Mutex用のヘルパー関数 (静的ローカル初期化で安全性を確保)
// std::recursive_mutex: CleanupDibBuffer() が EnsureDibBuffer() から呼ばれるため
std::recursive_mutex& GetDibMutex()
{
    static std::recursive_mutex mtx;
    return mtx;
}

// マウスフック関連
LRESULT CALLBACK MouseProc(int nCode, WPARAM wParam, LPARAM lParam);

// -------------------- WinMain --------------------
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    HRESULT hr = MFStartup(MF_VERSION);
    if (FAILED(hr)) {
        MessageBox(nullptr, L"MFStartup failed", L"Error", MB_ICONERROR);
        return -1;
    }

    // GDI+
    GdiplusStartupInput gdiplusStartupInput;
    GdiplusStartup(&g_gdiplusToken, &gdiplusStartupInput, NULL);

    const wchar_t CLASS_NAME[] = L"ScreenRecWindow";
    WNDCLASS wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = CLASS_NAME;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClass(&wc);

    g_hWnd = CreateWindowEx(
        0,
        CLASS_NAME,
        L"Win32 Screen Recorder (No WinRT)",
        WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX),
        CW_USEDEFAULT, CW_USEDEFAULT, 480, 240,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(g_hWnd, nCmdShow);

    // マウスフックを設定
    g_hMouseHook = SetWindowsHookEx(WH_MOUSE_LL, MouseProc, hInst, 0);
    if (!g_hMouseHook) {
        MessageBox(g_hWnd, L"SetWindowsHookEx failed", L"Error", MB_ICONERROR);
    }

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // フック解除
    if (g_hMouseHook) {
        UnhookWindowsHookEx(g_hMouseHook);
    }

    // 録画中の場合は停止を待つ
    if (g_captureThread.joinable()) {
        g_recording = false;
        if (g_captureThread.joinable()) {
            g_captureThread.join();
        }
    }

    CleanupDibBuffer();
    GdiplusShutdown(g_gdiplusToken);
    MFShutdown();
    return 0;
}

// -------------------- GUI --------------------
LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
    case WM_CREATE:
        hButtonStart = CreateWindow(L"BUTTON", L"録画開始", WS_VISIBLE | WS_CHILD | BS_DEFPUSHBUTTON,
            30, 50, 120, 30, hwnd, (HMENU)1, nullptr, nullptr);
        hButtonStop = CreateWindow(L"BUTTON", L"録画停止", WS_VISIBLE | WS_CHILD | WS_DISABLED | BS_PUSHBUTTON,
            170, 50, 120, 30, hwnd, (HMENU)2, nullptr, nullptr);
        hCheckboxMouse = CreateWindow(L"BUTTON", L"マウスをキャプチャー",
            WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX,
            30, 100, 200, 30, hwnd, (HMENU)3, nullptr, nullptr);
        hCheckboxClicks = CreateWindow(L"BUTTON", L"クリック効果",
            WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX,
            30, 130, 200, 30, hwnd, (HMENU)4, nullptr, nullptr);
        SendMessage(hCheckboxMouse, BM_SETCHECK, BST_CHECKED, 0);
        SendMessage(hCheckboxClicks, BM_SETCHECK, BST_CHECKED, 0);
        break;

    case WM_COMMAND:
        if (LOWORD(wParam) == 1) // 開始
        {
            EnableWindow(hButtonStart, FALSE);
            EnableWindow(hButtonStop, TRUE);
            EnableWindow(hCheckboxMouse, FALSE);
            EnableWindow(hCheckboxClicks, FALSE);
            g_captureMouse = (SendMessage(hCheckboxMouse, BM_GETCHECK, 0, 0) == BST_CHECKED);
            g_captureClicks = (SendMessage(hCheckboxClicks, BM_GETCHECK, 0, 0) == BST_CHECKED);

            // 前回の録画スレッドが残っていた場合に備えてjoin
            if (g_captureThread.joinable()) {
                g_recording = false;
                g_captureThread.join();
            }

            // 新しい録画開始
            g_recording = true;
            g_captureThread = std::thread(CaptureThread);
        }
        else if (LOWORD(wParam) == 2) // 停止
        {
            // 録画停止フラグを設定
            g_recording = false;

            // UI操作の無効化（スレッド終了はカスタムメッセージで処理するため、ここではjoinしない）
            EnableWindow(hButtonStop, FALSE);
            // 停止ボタンを無効化し、ユーザーが二重に押せないようにする
        }
        break;

        // 【修正】カスタムメッセージを処理
    case WM_RECORDING_FINISHED:
        // CaptureThreadが終了通知を送ってきた
        if (g_captureThread.joinable()) {
            g_captureThread.join(); // スレッド終了を待つ
        }

        // UIを復元
        EnableWindow(hButtonStart, TRUE);
        EnableWindow(hCheckboxMouse, TRUE);
        EnableWindow(hCheckboxClicks, TRUE);

        // 結果メッセージを表示
        if (wParam == S_OK) {
            MessageBox(hwnd, L"録画完了: capture.mp4", L"Complete", MB_OK);
        }
        else {
            MessageBox(hwnd, L"録画中にエラーが発生しました。", L"Error", MB_ICONERROR);
        }

        // g_clicksのクリア
        {
            std::lock_guard<std::mutex> lock(g_clicksMutex);
            g_clicks.clear();
        }
        break;

    case WM_DESTROY:
        // 録画停止フラグを設定し、スレッド終了を待つ
        g_recording = false;
        if (g_captureThread.joinable()) {
            g_captureThread.join();
        }
        PostQuitMessage(0);
        break;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

// -------------------- DIBバッファ管理 --------------------
void EnsureDibBuffer(int width, int height)
{
    // EnsureDibBufferの中でCleanupDibBufferが呼ばれるため、recursive_mutexを使用
    std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
    if (g_hdcMem && g_hDib && g_dibWidth == width && g_dibHeight == height)
        return;

    CleanupDibBuffer(); // CleanupDibBuffer はここで再帰的にロックを取得する

    HDC hdc = GetDC(nullptr);
    g_hdcMem = CreateCompatibleDC(hdc);
    ReleaseDC(nullptr, hdc);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    // Bottom-Up DIBとして作成する
    bmi.bmiHeader.biHeight = height;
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
    // EnsureDibBuffer から呼ばれるため、recursive_mutexを使用
    std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
    if (g_hdcMem) { DeleteDC(g_hdcMem); g_hdcMem = nullptr; }
    if (g_hDib) { DeleteObject(g_hDib); g_hDib = nullptr; }
    g_pDibBits = nullptr;
    g_dibWidth = g_dibHeight = 0;
}

// -------------------- カーソル描画 --------------------
void DrawMouseCursor(HDC hdc)
{
    CURSORINFO ci = { sizeof(ci) };
    if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
    {
        ICONINFOEX ii = { sizeof(ii) };
        if (GetIconInfoEx(ci.hCursor, &ii))
        {
            int x = ci.ptScreenPos.x - ii.xHotspot;
            // 【修正】y座標のホットスポットを使用
            int y = ci.ptScreenPos.y - ii.yHotspot;
            // DrawIconExの第4, 5引数に0を指定すると、カーソルの実際のサイズが使われます
            DrawIconEx(hdc, x, y, ci.hCursor, 0, 0, 0, NULL, DI_NORMAL);
            // HICON/HCURSORから取得したビットマップは、自分で解放する必要があります
            if (ii.hbmMask) DeleteObject(ii.hbmMask);
            if (ii.hbmColor) DeleteObject(ii.hbmColor);
        }
    }
}

// -------------------- クリック効果 --------------------
void DrawClickEffects(HDC hdc)
{
    std::lock_guard<std::mutex> lock(g_clicksMutex);
    DWORD now = GetTickCount();

    // GDI+ Graphics オブジェクトを作成
    Graphics graphics(hdc);

    auto it = g_clicks.begin();
    while (it != g_clicks.end())
    {
        DWORD elapsed = now - it->startTick;
        if (elapsed > 500) { // 0.5秒で消える
            it = g_clicks.erase(it);
            continue;
        }

        // 0.5秒(500ms)の経過時間に対する割合 (0.0 から 1.0)
        float elapsed_ratio = (float)elapsed / 500.0f;

        // 1. 半径の計算: 10から35に拡大
        int radius = 10 + (int)(elapsed_ratio * 25.0f);

        // 2. 透明度 (アルファ値) の計算: 255 (不透明) から 0 (透明) に減少
        // 255 * (1 - elapsed_ratio)
        BYTE alpha = (BYTE)max(0, 255 - (int)(elapsed_ratio * 255.0f));

        // 3. GDI+ の Pen を作成し、アルファ値を適用
        Color color(alpha, 255, 0, 0); // ARGB (赤)
        Pen pen(color, 2.0f); // 2ピクセルの太さ

        // 4. 円を描画
        graphics.DrawEllipse(&pen,
            it->pos.x - radius,
            it->pos.y - radius,
            radius * 2,
            radius * 2);

        ++it;
    }
    // GDI+ Graphics オブジェクトはスコープを抜けると自動的に破棄され、GDI+の状態がクリアされる
}

// -------------------- マウスフック --------------------
LRESULT CALLBACK MouseProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode == HC_ACTION)
    {
        if (g_recording && g_captureClicks)
        {
            // 左クリックまたは右クリックが押されたとき
            if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN)
            {
                MSLLHOOKSTRUCT* pMhs = (MSLLHOOKSTRUCT*)lParam;

                // クリック位置と開始時刻を記録
                std::lock_guard<std::mutex> lock(g_clicksMutex);
                g_clicks.push_back({ pMhs->pt, GetTickCount() });
            }
        }
    }
    return CallNextHookEx(g_hMouseHook, nCode, wParam, lParam);
}

// -------------------- CaptureThread --------------------
void CaptureThread()
{
    HRESULT hr;
    HRESULT result_hr = S_OK; // 最終的な成否を格納

    // --- C2362エラー回避のため、初期化を伴う変数の宣言を関数の先頭に移動 ---
    // COMスマートポインタ
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGIOutputDuplication> duplication;
    ComPtr<IMFSinkWriter> pWriter;
    ComPtr<IMFAttributes> pAttr;
    ComPtr<IMFMediaType> pMediaTypeOut;
    ComPtr<IMFMediaType> pMediaTypeIn;
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIOutput1> output1;

    // その他の変数
    int width = 0;
    int height = 0;
    DWORD streamIndex = 0;
    LONGLONG rtStart = 0;
    const LONGLONG rtDuration = 10 * 1000 * 1000 / 30; // 30fps

    // 【追加】高精度タイマー用の変数
    LARGE_INTEGER start_time = { 0 };
    LARGE_INTEGER frequency = { 0 };
    // -----------------------------------------------------------------------


    // COM初期化 (スレッドごとに必要)
    hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        MessageBox(g_hWnd, L"CoInitializeEx failed", L"Error", MB_ICONERROR);
        result_hr = hr;
        goto cleanup;
    }

    // DXGIデバイス作成
    hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION,
        &device, nullptr, &context);
    if (FAILED(hr)) {
        MessageBox(g_hWnd, L"D3D11CreateDevice failed", L"Error", MB_ICONERROR);
        result_hr = hr;
        goto cleanup;
    }

    // DXGIアダプタと出力取得
    device.As(&dxgiDevice);
    dxgiDevice->GetAdapter(&adapter);

    if (FAILED(adapter->EnumOutputs(0, &output))) { result_hr = E_FAIL; goto cleanup; }
    if (FAILED(output.As(&output1))) { result_hr = E_FAIL; goto cleanup; }

    // デスクトップキャプチャ初期化
    hr = output1->DuplicateOutput(device.Get(), &duplication);
    if (FAILED(hr)) {
        MessageBox(g_hWnd, L"DuplicateOutput failed", L"Error", MB_ICONERROR);
        result_hr = hr;
        goto cleanup;
    }

    DXGI_OUTDUPL_DESC duplDesc;
    duplication->GetDesc(&duplDesc);

    width = duplDesc.ModeDesc.Width;
    height = duplDesc.ModeDesc.Height;

    EnsureDibBuffer(width, height);

    // Sink Writer 準備
    hr = MFCreateAttributes(&pAttr, 1);
    if (FAILED(hr)) { result_hr = hr; goto cleanup; }
    pAttr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);

    hr = MFCreateSinkWriterFromURL(L"capture.mp4", nullptr, pAttr.Get(), &pWriter);
    if (FAILED(hr)) {
        MessageBox(g_hWnd, L"MFCreateSinkWriterFromURL failed", L"Error", MB_ICONERROR);
        result_hr = hr;
        goto cleanup;
    }

    // 出力メディアタイプ (H.264)
    MFCreateMediaType(&pMediaTypeOut);
    pMediaTypeOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pMediaTypeOut->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    pMediaTypeOut->SetUINT32(MF_MT_AVG_BITRATE, 8000000);
    pMediaTypeOut->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    MFSetAttributeSize(pMediaTypeOut.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pMediaTypeOut.Get(), MF_MT_FRAME_RATE, 30, 1);
    MFSetAttributeRatio(pMediaTypeOut.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);

    pWriter->AddStream(pMediaTypeOut.Get(), &streamIndex);

    // 入力メディアタイプ (RGB32)
    MFCreateMediaType(&pMediaTypeIn);
    pMediaTypeIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    pMediaTypeIn->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    MFSetAttributeSize(pMediaTypeIn.Get(), MF_MT_FRAME_SIZE, width, height);
    MFSetAttributeRatio(pMediaTypeIn.Get(), MF_MT_FRAME_RATE, 30, 1);
    MFSetAttributeRatio(pMediaTypeIn.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
    pWriter->SetInputMediaType(streamIndex, pMediaTypeIn.Get(), nullptr);

    hr = pWriter->BeginWriting();
    if (FAILED(hr)) { result_hr = hr; goto cleanup; }

    // 【追加】高精度タイマーの初期化
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&start_time);

    while (g_recording)
    {
        // フレーム取得 (タイムアウトを短くし、スレッド停止を迅速化)
        DXGI_OUTDUPL_FRAME_INFO frameInfo = {};
        ComPtr<IDXGIResource> desktopResource;

        // タイムアウトを100msに短縮
        hr = duplication->AcquireNextFrame(100, &frameInfo, &desktopResource);

        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // タイムアウトの場合はg_recordingをチェックして続行/終了
            if (!g_recording) break;
            continue;
        }
        if (FAILED(hr))
        {
            // その他のエラー (DXGI_ERROR_ACCESS_LOSTなど)
            if (hr != DXGI_ERROR_INVALID_CALL) {
                MessageBox(g_hWnd, L"AcquireNextFrame failed with fatal error", L"Error", MB_ICONERROR);
                // 致命的なエラーとしてループを抜ける
                result_hr = hr;
                break;
            }
        }

        // g_recordingがfalseになった場合はすぐにループを抜ける
        if (!g_recording) break;

        ComPtr<ID3D11Texture2D> texture;
        desktopResource.As(&texture);

        D3D11_TEXTURE2D_DESC desc;
        texture->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;

        ComPtr<ID3D11Texture2D> staging;
        device->CreateTexture2D(&desc, nullptr, &staging);
        context->CopyResource(staging.Get(), texture.Get());

        D3D11_MAPPED_SUBRESOURCE mapped;
        context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);

        {
            // GetDibMutex() の戻り値が recursive_mutex なので、ここでは std::lock_guard で安全
            std::lock_guard<std::recursive_mutex> lock(GetDibMutex());

            BYTE* src = (BYTE*)mapped.pData;
            BYTE* dst = (BYTE*)g_pDibBits;

            // DIBをBottom-Up形式に変更したため、DXGI (Top-Down) からコピーする際に上下反転が必要
            int rowPitch = width * 4;
            for (int y = 0; y < height; y++) {
                // DST: 最下行から順に書き込む (Bottom-Up)
                // SRC: 最上行から順に読み込む (Top-Down)
                memcpy(dst + (height - 1 - y) * rowPitch,
                    src + y * mapped.RowPitch,
                    rowPitch);
            }
        }

        context->Unmap(staging.Get(), 0);
        duplication->ReleaseFrame(); // フレーム解放

        // GDI描画 (マウスカーソルとクリック効果)
        HDC hdc = g_hdcMem; // DIB SectionのDC
        if (g_captureMouse)
            DrawMouseCursor(hdc);
        if (g_captureClicks)
            DrawClickEffects(hdc);

        // Media Foundationへの書き込み

        // 【修正】現在の時刻を計算し、rtStart（サンプルタイム）を実際の経過時間に基づいて更新する
        LARGE_INTEGER current_time;
        QueryPerformanceCounter(&current_time);

        LONGLONG actual_ticks = current_time.QuadPart - start_time.QuadPart;

        // rtStart (100ns単位) = (経過チック数 * 10,000,000) / 頻度
        // Media Foundationのタイムベースは100ナノ秒単位 (1秒 = 10,000,000)
        rtStart = (actual_ticks * 10000000) / frequency.QuadPart;


        ComPtr<IMFSample> pSample;
        ComPtr<IMFMediaBuffer> pBuffer;
        DWORD cbBuffer = width * height * 4;

        hr = MFCreateMemoryBuffer(cbBuffer, &pBuffer);
        if (FAILED(hr)) { result_hr = hr; break; }

        BYTE* pData = nullptr;
        pBuffer->Lock(&pData, NULL, NULL);
        {
            // DIBは既にBottom-Up形式になっているので、MFにそのまま渡せる
            std::lock_guard<std::recursive_mutex> lock(GetDibMutex());
            memcpy(pData, g_pDibBits, cbBuffer);
        }
        pBuffer->Unlock();
        pBuffer->SetCurrentLength(cbBuffer);

        MFCreateSample(&pSample);
        pSample->AddBuffer(pBuffer.Get());

        // 【修正】実際の経過時間を使用
        pSample->SetSampleTime(rtStart);

        // Sample DurationはターゲットFPS(30fps)に基づいた固定値を使用
        pSample->SetSampleDuration(rtDuration);

        hr = pWriter->WriteSample(streamIndex, pSample.Get());
        if (FAILED(hr)) { result_hr = hr; break; }

        // rtStart += rtDuration; // 固定時間増加のロジックは削除
    }

    // 正常にループを抜けた場合のみFinalize
    if (SUCCEEDED(result_hr) && pWriter) {
        hr = pWriter->Finalize();
        if (FAILED(hr)) { result_hr = hr; }
    }
    else if (pWriter) {
        // エラー発生時は Finalize は呼ばないことが多い
    }

cleanup:
    // UI操作とメッセージボックスはUIスレッドへ委譲
    PostMessage(g_hWnd, WM_RECORDING_FINISHED, (WPARAM)result_hr, 0);

    CoUninitialize(); // スレッドのCOM解放
}
