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
#include <cmath>
#include <vector>
#include <dwmapi.h>
#include <wrl.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "Msimg32.lib")

using namespace Microsoft::WRL;
using namespace Gdiplus;

// グローバル変数
HWND g_hWnd;
std::atomic<bool> g_recording = false;
std::atomic<bool> g_captureMouse = true;
std::atomic<bool> g_captureClicks = true; // 新しいグローバル変数
ULONG_PTR g_gdiplusToken;
// マウスの状態をグローバルで安全に共有するアトミック変数
std::atomic<bool> lastLeftDown = false;
std::atomic<bool> lastRightDown = false;
std::atomic<bool> lastMiddleDown = false;
// スレッドのインスタンスを保持
std::thread g_captureThread;

// 関数宣言
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void CaptureThread();

// WinMain
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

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
        L"Win32 Screen Recorder (H.264 MP4)",
        WS_OVERLAPPEDWINDOW ^ WS_THICKFRAME ^ WS_MAXIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, 400, 200,
        nullptr, nullptr, hInst, nullptr);

    ShowWindow(g_hWnd, nCmdShow);

    MSG msg;
    while (GetMessage(&msg, nullptr, 0, 0))
    {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    // ウィンドウが閉じられたときにスレッドを確実に終了させる
    if (g_captureThread.joinable()) {
        g_captureThread.join();
    }

    GdiplusShutdown(g_gdiplusToken);
    MFShutdown();
    CoUninitialize();
    return 0;
}

// GUI部品
HWND hButtonStart, hButtonStop, hCheckboxMouse, hCheckboxClicks;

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
        SendMessage(hCheckboxClicks, BM_SETCHECK, BST_CHECKED, 0); // 初期状態でチェックを入れる
        break;

    case WM_COMMAND:
        if (LOWORD(wParam) == 1) // 開始
        {
            EnableWindow(hButtonStart, FALSE);
            EnableWindow(hButtonStop, TRUE);
            g_captureMouse = (SendMessage(hCheckboxMouse, BM_GETCHECK, 0, 0) == BST_CHECKED);
            g_captureClicks = (SendMessage(hCheckboxClicks, BM_GETCHECK, 0, 0) == BST_CHECKED); // クリック効果の設定を更新
            g_recording = true;
            lastLeftDown = false;
            lastRightDown = false;
            lastMiddleDown = false;
            // 新しいスレッドを開始
            g_captureThread = std::thread(CaptureThread);
        }
        else if (LOWORD(wParam) == 2) // 停止
        {
            g_recording = false;
            // スレッドが実行中であれば、終了を待機
            if (g_captureThread.joinable())
            {
                g_captureThread.join();
            }
            EnableWindow(hButtonStart, TRUE);
            EnableWindow(hButtonStop, FALSE);
        }
        break;

    case WM_DESTROY:
        g_recording = false;
        // プログラム終了時にもスレッドの終了を待機
        if (g_captureThread.joinable())
        {
            g_captureThread.join();
        }
        PostQuitMessage(0);
        break;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

int GetCursorSizeMultiplier()
{
    HKEY hKey;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
        L"Software\\Microsoft\\Accessibility",
        0, KEY_READ, &hKey) != ERROR_SUCCESS)
        return 1;

    DWORD size = 1;
    DWORD dataSize = sizeof(DWORD);
    if (RegQueryValueExW(hKey, L"CursorSize", nullptr, nullptr, (LPBYTE)&size, &dataSize) != ERROR_SUCCESS)
        size = 1;

    RegCloseKey(hKey);
    return static_cast<int>(size); // 1=等倍
}

struct Ripple
{
    POINT center;
    std::chrono::steady_clock::time_point startTime;
    enum MouseButton { LEFT, RIGHT, MIDDLE } button;
};

// キャプチャースレッド
void CaptureThread()
{
    HRESULT hr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;

    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) return;

    ComPtr<IDXGIDevice> dxgiDevice;
    device.As(&dxgiDevice);

    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgiDevice->GetAdapter(&adapter))) return;

    ComPtr<IDXGIOutput> output;
    if (FAILED(adapter->EnumOutputs(0, &output))) return;

    ComPtr<IDXGIOutput1> output1;
    output.As(&output1);

    ComPtr<IDXGIOutputDuplication> duplication;
    hr = output1->DuplicateOutput(device.Get(), &duplication);
    if (FAILED(hr)) return;

    DXGI_OUTPUT_DESC desc;
    output->GetDesc(&desc);
    RECT rc = desc.DesktopCoordinates;
    int width = rc.right - rc.left;
    int height = rc.bottom - rc.top;

    // Media Foundation 初期化 (変更なし)
    ComPtr<IMFSinkWriter> writer;
    DWORD streamIndex = 0;
    {
        ComPtr<IMFMediaType> outType, inType;
        hr = MFCreateSinkWriterFromURL(L"output.mp4", nullptr, nullptr, &writer);
        if (FAILED(hr)) return;

        MFCreateMediaType(&outType);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, 8000000);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, 30, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        writer->AddStream(outType.Get(), &streamIndex);

        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, 30, 1);
        MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->SetInputMediaType(streamIndex, inType.Get(), nullptr);
        if (FAILED(hr)) return;

        hr = writer->BeginWriting();
        if (FAILED(hr)) return;
    }

    const UINT64 fallbackFrameDuration = 10'000'000 / 30; // 30fps
    auto t0 = std::chrono::steady_clock::now();
    UINT64 lastSampleTime = 0;

    // 波紋リストをローカル変数として宣言
    std::vector<Ripple> ripples;
    const float RIPPLE_DURATION = 0.5f; // 秒
    const int RIPPLE_MAX_RADIUS = 50;

    // DPI関連のエラー回避のための修正
    typedef HRESULT(WINAPI* GetDpiForMonitor_t)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitor_t pGetDpiForMonitor =
        (GetDpiForMonitor_t)GetProcAddress(
            LoadLibraryW(L"Shcore.dll"), "GetDpiForMonitor");

    while (g_recording)
    {
        DXGI_OUTDUPL_FRAME_INFO frameInfo;
        ComPtr<IDXGIResource> desktopResource;
        hr = duplication->AcquireNextFrame(500, &frameInfo, &desktopResource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) break;

        auto now = std::chrono::steady_clock::now();
        auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();
        UINT64 sampleTime = static_cast<UINT64>(elapsed_ns / 100);

        ComPtr<ID3D11Texture2D> frame;
        desktopResource.As(&frame);

        D3D11_TEXTURE2D_DESC descCopy;
        frame->GetDesc(&descCopy);
        descCopy.Usage = D3D11_USAGE_STAGING;
        descCopy.BindFlags = 0;
        descCopy.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        descCopy.MiscFlags = 0;

        ComPtr<ID3D11Texture2D> texCopy;
        hr = device->CreateTexture2D(&descCopy, nullptr, &texCopy);
        if (FAILED(hr)) { duplication->ReleaseFrame(); break; }

        context->CopyResource(texCopy.Get(), frame.Get());

        D3D11_MAPPED_SUBRESOURCE mapped;
        hr = context->Map(texCopy.Get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) { duplication->ReleaseFrame(); break; }

        BYTE* pData = (BYTE*)mapped.pData;
        int stride = mapped.RowPitch;
        LONG pitch = width * 4;
        std::unique_ptr<BYTE[]> flipped(new BYTE[width * height * 4]);
        for (int y = 0; y < height; ++y)
            memcpy(flipped.get() + y * pitch,
                pData + (height - 1 - y) * stride,
                pitch);

        // GDI+での描画
        HDC hdcMem = CreateCompatibleDC(NULL);
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = height;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        HBITMAP hDib = CreateDIBSection(hdcMem, &bmi, DIB_RGB_COLORS, &bits, NULL, 0);
        HGDIOBJ oldBmp = SelectObject(hdcMem, hDib);
        memcpy(bits, flipped.get(), width * height * 4);

        if (g_captureClicks) { // g_captureClicksがtrueの場合のみ波紋を描画
            // マウスクリック状態のチェックと波紋の追加
            POINT cursorPos;
            GetCursorPos(&cursorPos);
            int rippleX = cursorPos.x - desc.DesktopCoordinates.left;
            int rippleY = cursorPos.y - desc.DesktopCoordinates.top;

            bool leftDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
            bool rightDown = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
            bool middleDown = (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;

            if (leftDown && !lastLeftDown.load()) {
                ripples.push_back({ {rippleX, rippleY}, now, Ripple::LEFT });
            }
            if (rightDown && !lastRightDown.load()) {
                ripples.push_back({ {rippleX, rippleY}, now, Ripple::RIGHT });
            }
            if (middleDown && !lastMiddleDown.load()) {
                ripples.push_back({ {rippleX, rippleY}, now, Ripple::MIDDLE });
            }

            lastLeftDown.store(leftDown);
            lastRightDown.store(rightDown);
            lastMiddleDown.store(middleDown);

            // 波紋の描画
            {
                Graphics graphics(hdcMem);
                graphics.SetSmoothingMode(SmoothingModeAntiAlias);
                for (auto it = ripples.begin(); it != ripples.end();)
                {
                    float t = std::chrono::duration<float>(now - it->startTime).count();
                    if (t > RIPPLE_DURATION) {
                        it = ripples.erase(it);
                        continue;
                    }

                    int radius = static_cast<int>(t / RIPPLE_DURATION * RIPPLE_MAX_RADIUS);
                    BYTE alpha = static_cast<BYTE>((1.0f - t / RIPPLE_DURATION) * 255);

                    Color color;
                    switch (it->button) {
                    case Ripple::LEFT:
                        color = Color(alpha, 255, 0, 0); // 赤
                        break;
                    case Ripple::RIGHT:
                        color = Color(alpha, 0, 0, 255); // 青
                        break;
                    case Ripple::MIDDLE:
                        color = Color(alpha, 0, 255, 0); // 緑
                        break;
                    }

                    Pen pen(color, 3.5f);
                    graphics.DrawEllipse(&pen, it->center.x - radius, it->center.y - radius, radius * 2, radius * 2);

                    ++it;
                }
            }
        }

        // マウスカーソルの描画
        CURSORINFO ci = {};
        ci.cbSize = sizeof(ci);
        if (g_captureMouse && GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING))
        {
            HICON hCur = ci.hCursor;
            POINT cursorPos = ci.ptScreenPos;

            ICONINFO iconInfo = {};
            if (GetIconInfo(hCur, &iconInfo))
            {
                UINT dpiX = 96, dpiY = 96;
                HMONITOR hMon = MonitorFromPoint(cursorPos, MONITOR_DEFAULTTONEAREST);
                if (pGetDpiForMonitor) {
                    pGetDpiForMonitor(hMon, 0, &dpiX, &dpiY);
                }

                float scaleX = static_cast<float>(dpiX) / 96.0f;
                float scaleY = static_cast<float>(dpiY) / 96.0f;

                int scaledWidth = static_cast<int>(GetSystemMetrics(SM_CXCURSOR) * scaleX);
                int scaledHeight = static_cast<int>(GetSystemMetrics(SM_CYCURSOR) * scaleY);
                int cx = static_cast<int>((cursorPos.x - desc.DesktopCoordinates.left - iconInfo.xHotspot) * scaleX);
                int cy = static_cast<int>((cursorPos.y - desc.DesktopCoordinates.top - iconInfo.yHotspot) * scaleY);

                DrawIconEx(hdcMem, cx, cy, hCur, scaledWidth, scaledHeight, 0, NULL, DI_NORMAL);

                DeleteObject(iconInfo.hbmMask);
                DeleteObject(iconInfo.hbmColor);
            }
        }

        // データをバッファにコピー
        memcpy(flipped.get(), bits, width * height * 4);

        SelectObject(hdcMem, oldBmp);
        DeleteObject(hDib);
        DeleteDC(hdcMem);

        ComPtr<IMFSample> sample;
        ComPtr<IMFMediaBuffer> buffer;
        MFCreateMemoryBuffer(width * height * 4, &buffer);

        BYTE* dst = nullptr;
        DWORD maxLen = 0, curLen = 0;
        buffer->Lock(&dst, &maxLen, &curLen);
        memcpy(dst, flipped.get(), width * height * 4);
        buffer->Unlock();
        buffer->SetCurrentLength(width * height * 4);

        MFCreateSample(&sample);
        sample->AddBuffer(buffer.Get());
        sample->SetSampleTime(sampleTime);

        UINT64 sampleDuration = fallbackFrameDuration;
        if (lastSampleTime != 0 && sampleTime > lastSampleTime)
            sampleDuration = sampleTime - lastSampleTime;
        sample->SetSampleDuration(sampleDuration);

        writer->WriteSample(streamIndex, sample.Get());

        context->Unmap(texCopy.Get(), 0);
        duplication->ReleaseFrame();
        lastSampleTime = sampleTime;
    }

    writer->Finalize();
    duplication.Reset();
    writer.Reset();
    context.Reset();
    device.Reset();
}