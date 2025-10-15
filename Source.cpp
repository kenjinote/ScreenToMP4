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
#include <mutex>
#include <dwmapi.h>
#include <gdiplus.h>

// Windows.Graphics.Captureに必要なヘッダー
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <winrt/Windows.UI.Composition.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <roapi.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>
#include <winrt/Windows.Graphics.h>
#include <windows.graphics.capture.h>

#include <d3d11_1.h>
#include <d3d11_4.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "Msimg32.lib")
#pragma comment(lib, "WindowsApp.lib")

using namespace Gdiplus;
using namespace winrt;
using namespace winrt::Windows::Foundation;
using namespace winrt::Windows::Graphics::Capture;
using namespace winrt::Windows::Graphics::DirectX;
using namespace winrt::Windows::Graphics::DirectX::Direct3D11;
using namespace winrt::Windows::System;

// グローバル変数
HWND g_hWnd;
std::atomic<bool> g_recording = false;
std::atomic<bool> g_captureMouse = true;
std::atomic<bool> g_captureClicks = true;
ULONG_PTR g_gdiplusToken;

std::atomic<bool> lastLeftDown = false;
std::atomic<bool> lastRightDown = false;
std::atomic<bool> lastMiddleDown = false;

std::thread g_captureThread;

// Windows.Graphics.Capture関連
std::atomic<bool> g_frameAvailable = false;
winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface g_frameSurface = nullptr;
std::mutex g_frameMutex;
GraphicsCaptureItem g_captureItem = nullptr;
GraphicsCaptureSession g_session = nullptr;
winrt::event_token g_frameArrivedToken;
Direct3D11CaptureFramePool g_framePool = nullptr;

// 関数宣言
LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
void CaptureThread();
IDirect3DDevice CreateDirect3DDevice();
winrt::com_ptr<ID3D11Texture2D> GetCopyOfSurface(IDirect3DDevice const& device, winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface const& surface, int width, int height);
void OnFrameArrived(Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const& args);

// WinMain
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    MFStartup(MF_VERSION);
    winrt::init_apartment(winrt::apartment_type::single_threaded);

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
        SendMessage(hCheckboxClicks, BM_SETCHECK, BST_CHECKED, 0);
        break;

    case WM_COMMAND:
        if (LOWORD(wParam) == 1) // 開始
        {
            EnableWindow(hButtonStart, FALSE);
            EnableWindow(hButtonStop, TRUE);
            g_captureMouse = (SendMessage(hCheckboxMouse, BM_GETCHECK, 0, 0) == BST_CHECKED);
            g_captureClicks = (SendMessage(hCheckboxClicks, BM_GETCHECK, 0, 0) == BST_CHECKED);

            // Pickerの呼び出しをUIスレッドで実行
            GraphicsCapturePicker picker;
            g_captureItem = picker.PickSingleItemAsync().get();

            if (!g_captureItem) {
                // ユーザーがキャンセルした場合
                EnableWindow(hButtonStart, TRUE);
                EnableWindow(hButtonStop, FALSE);
                g_recording = false;
                break;
            }

            g_recording = true;
            lastLeftDown = false;
            lastRightDown = false;
            lastMiddleDown = false;

            g_captureThread = std::thread(CaptureThread);
        }
        else if (LOWORD(wParam) == 2) // 停止
        {
            g_recording = false;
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
    return static_cast<int>(size);
}

struct Ripple
{
    POINT center;
    std::chrono::steady_clock::time_point startTime;
    enum MouseButton { LEFT, RIGHT, MIDDLE } button;
};

// Create a D3D device for interop
IDirect3DDevice CreateDirect3DDevice()
{
    winrt::com_ptr<ID3D11Device> d3d11Device;
    winrt::check_hresult(D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr,
        0,
        D3D11_SDK_VERSION,
        d3d11Device.put(),
        nullptr,
        nullptr));

    winrt::com_ptr<IDXGIDevice> dxgiDevice;
    d3d11Device.as(dxgiDevice);

    IDirect3DDevice ret = nullptr;
    winrt::check_hresult(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(), reinterpret_cast<::IInspectable**>(winrt::put_abi(ret))));
    return ret;
}

winrt::com_ptr<ID3D11Texture2D> GetCopyOfSurface(IDirect3DDevice const& device, winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DSurface const& surface, int width, int height)
{
    winrt::com_ptr<ID3D11Device> d3d11Device;
    device.as(d3d11Device);

    winrt::com_ptr<ID3D11DeviceContext> d3d11Context;
    d3d11Device->GetImmediateContext(d3d11Context.put());

    winrt::com_ptr<ID3D11Texture2D> originalTexture;
    surface.as(originalTexture);

    D3D11_TEXTURE2D_DESC descCopy;
    originalTexture->GetDesc(&descCopy);
    descCopy.Usage = D3D11_USAGE_STAGING;
    descCopy.BindFlags = 0;
    descCopy.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    descCopy.MiscFlags = 0;

    winrt::com_ptr<ID3D11Texture2D> texCopy;
    winrt::check_hresult(d3d11Device->CreateTexture2D(&descCopy, nullptr, texCopy.put()));
    d3d11Context->CopyResource(texCopy.get(), originalTexture.get());

    return texCopy;
}

// Callback for frame arrival
void OnFrameArrived(Direct3D11CaptureFramePool const& sender, winrt::Windows::Foundation::IInspectable const& args)
{
    if (!g_recording) {
        return;
    }

    std::lock_guard<std::mutex> lock(g_frameMutex);
    g_frameAvailable = true;
}

// キャプチャースレッド
void CaptureThread()
{
    winrt::init_apartment(winrt::apartment_type::single_threaded);

    auto d3dDevice = CreateDirect3DDevice();

    if (!g_captureItem) {
        g_recording = false;
        PostMessage(g_hWnd, WM_COMMAND, 2, 0);
        return;
    }

    g_framePool = Direct3D11CaptureFramePool::Create(
        d3dDevice,
        DirectXPixelFormat::B8G8R8A8UIntNormalized,
        1,
        g_captureItem.Size()
    );

    g_session = g_framePool.CreateCaptureSession(g_captureItem);
    if (g_captureMouse) {
        g_session.IsCursorCaptureEnabled(true);
    }
    g_frameArrivedToken = g_framePool.FrameArrived(OnFrameArrived);
    g_session.StartCapture();

    int width = g_captureItem.Size().Width;
    int height = g_captureItem.Size().Height;

    winrt::com_ptr<IMFSinkWriter> writer;
    DWORD streamIndex = 0;
    {
        winrt::com_ptr<IMFMediaType> outType;
        winrt::com_ptr<IMFMediaType> inType;

        winrt::check_hresult(MFCreateSinkWriterFromURL(L"output.mp4", nullptr, nullptr, writer.put()));

        winrt::check_hresult(MFCreateMediaType(outType.put()));
        winrt::check_hresult(outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        winrt::check_hresult(outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264));
        winrt::check_hresult(outType->SetUINT32(MF_MT_AVG_BITRATE, 8000000));
        winrt::check_hresult(outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        winrt::check_hresult(MFSetAttributeSize(outType.get(), MF_MT_FRAME_SIZE, width, height));
        winrt::check_hresult(MFSetAttributeRatio(outType.get(), MF_MT_FRAME_RATE, 30, 1));
        winrt::check_hresult(MFSetAttributeRatio(outType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        winrt::check_hresult(writer->AddStream(outType.get(), &streamIndex));

        winrt::check_hresult(MFCreateMediaType(inType.put()));
        winrt::check_hresult(inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        winrt::check_hresult(inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32));
        winrt::check_hresult(MFSetAttributeSize(inType.get(), MF_MT_FRAME_SIZE, width, height));
        winrt::check_hresult(inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
        winrt::check_hresult(MFSetAttributeRatio(inType.get(), MF_MT_FRAME_RATE, 30, 1));
        winrt::check_hresult(MFSetAttributeRatio(inType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
        winrt::check_hresult(writer->SetInputMediaType(streamIndex, inType.get(), nullptr));

        winrt::check_hresult(writer->BeginWriting());
    }

    const UINT64 fallbackFrameDuration = 10'000'000 / 30;
    auto t0 = std::chrono::steady_clock::now();
    UINT64 lastSampleTime = 0;

    std::vector<Ripple> ripples;
    const float RIPPLE_DURATION = 0.5f;
    const int RIPPLE_MAX_RADIUS = 50;

    typedef HRESULT(WINAPI* GetDpiForMonitor_t)(HMONITOR, int, UINT*, UINT*);
    static GetDpiForMonitor_t pGetDpiForMonitor =
        (GetDpiForMonitor_t)GetProcAddress(
            LoadLibraryW(L"Shcore.dll"), "GetDpiForMonitor");

    while (g_recording)
    {
        if (g_frameAvailable) {
            std::lock_guard<std::mutex> lock(g_frameMutex);
            auto frame = g_framePool.TryGetNextFrame();
            if (frame) {
                g_frameSurface = frame.Surface();
                g_frameAvailable = false;
            }
        }

        if (g_frameSurface) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - t0).count();
            UINT64 sampleTime = static_cast<UINT64>(elapsed_ns / 100);

            winrt::com_ptr<ID3D11Texture2D> texCopy = GetCopyOfSurface(d3dDevice, g_frameSurface, width, height);

            winrt::com_ptr<ID3D11Device> d3d11Device;
            d3dDevice.as(d3d11Device);

            winrt::com_ptr<ID3D11DeviceContext> d3d11Context;
            d3d11Device->GetImmediateContext(d3d11Context.put());

            D3D11_MAPPED_SUBRESOURCE mapped;
            winrt::check_hresult(d3d11Context->Map(texCopy.get(), 0, D3D11_MAP_READ, 0, &mapped));

            BYTE* pData = (BYTE*)mapped.pData;
            int stride = mapped.RowPitch;
            LONG pitch = width * 4;
            std::unique_ptr<BYTE[]> flipped(new BYTE[width * height * 4]);
            for (int y = 0; y < height; ++y)
                memcpy(flipped.get() + y * pitch,
                    pData + (height - 1 - y) * stride,
                    pitch);

            d3d11Context->Unmap(texCopy.get(), 0);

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

            if (g_captureClicks) {
                POINT cursorPos;
                GetCursorPos(&cursorPos);
                int rippleX = cursorPos.x;
                int rippleY = cursorPos.y;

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
                            color = Color(alpha, 255, 0, 0);
                            break;
                        case Ripple::RIGHT:
                            color = Color(alpha, 0, 0, 255);
                            break;
                        case Ripple::MIDDLE:
                            color = Color(alpha, 0, 255, 0);
                            break;
                        }

                        Pen pen(color, 3.5f);
                        graphics.DrawEllipse(&pen, it->center.x - radius, it->center.y - radius, radius * 2, radius * 2);

                        ++it;
                    }
                }
            }

            memcpy(flipped.get(), bits, width * height * 4);

            SelectObject(hdcMem, oldBmp);
            DeleteObject(hDib);
            DeleteDC(hdcMem);

            winrt::com_ptr<IMFSinkWriter> writer;
            DWORD streamIndex = 0;
            {
                winrt::com_ptr<IMFMediaType> outType;
                winrt::com_ptr<IMFMediaType> inType;

                winrt::check_hresult(MFCreateSinkWriterFromURL(L"output.mp4", nullptr, nullptr, writer.put()));

                winrt::check_hresult(MFCreateMediaType(outType.put()));
                winrt::check_hresult(outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
                winrt::check_hresult(outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264));
                winrt::check_hresult(outType->SetUINT32(MF_MT_AVG_BITRATE, 8000000));
                winrt::check_hresult(outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
                winrt::check_hresult(MFSetAttributeSize(outType.get(), MF_MT_FRAME_SIZE, width, height));
                winrt::check_hresult(MFSetAttributeRatio(outType.get(), MF_MT_FRAME_RATE, 30, 1));
                winrt::check_hresult(MFSetAttributeRatio(outType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
                winrt::check_hresult(writer->AddStream(outType.get(), &streamIndex));

                winrt::check_hresult(MFCreateMediaType(inType.put()));
                winrt::check_hresult(inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
                winrt::check_hresult(inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32));
                winrt::check_hresult(MFSetAttributeSize(inType.get(), MF_MT_FRAME_SIZE, width, height));
                winrt::check_hresult(inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
                winrt::check_hresult(MFSetAttributeRatio(inType.get(), MF_MT_FRAME_RATE, 30, 1));
                winrt::check_hresult(MFSetAttributeRatio(inType.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
                winrt::check_hresult(writer->SetInputMediaType(streamIndex, inType.get(), nullptr));

                winrt::check_hresult(writer->BeginWriting());
            }

            winrt::com_ptr<IMFSample> videoSample;
            winrt::com_ptr<IMFMediaBuffer> buffer;
            winrt::check_hresult(MFCreateMemoryBuffer(width * height * 4, buffer.put()));

            BYTE* dst = nullptr;
            DWORD maxLen = 0, curLen = 0;
            winrt::check_hresult(buffer->Lock(&dst, &maxLen, &curLen));
            memcpy(dst, flipped.get(), width * height * 4);
            winrt::check_hresult(buffer->Unlock());
            winrt::check_hresult(buffer->SetCurrentLength(width * height * 4));

            winrt::check_hresult(MFCreateSample(videoSample.put()));
            winrt::check_hresult(videoSample->AddBuffer(buffer.get()));
            winrt::check_hresult(videoSample->SetSampleTime(sampleTime));

            UINT64 sampleDuration = fallbackFrameDuration;
            if (lastSampleTime != 0 && sampleTime > lastSampleTime)
                sampleDuration = sampleTime - lastSampleTime;
            winrt::check_hresult(videoSample->SetSampleDuration(sampleDuration));

            winrt::check_hresult(writer->WriteSample(streamIndex, videoSample.get()));

            g_frameSurface = nullptr;
            lastSampleTime = sampleTime;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    winrt::check_hresult(writer->Finalize());
    g_framePool.FrameArrived(g_frameArrivedToken);
    g_session.Close();
}