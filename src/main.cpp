// cooler: a small window for a Corsair Commander Core's pump and fan
// curves (saved on the controller itself), without iCUE.
// Drawn with Dear ImGui on Direct3D 11, frameless like kitchensink.
#include <windows.h>
#include <d3d11.h>
#include <dbt.h>
#include <dwmapi.h>
#include <windowsx.h>

#include <cstdio>
#include <memory>
#include <string>
#include <vector>
#include <cstring>
#include <shellapi.h>

#include "app.h"
#include "driver.h"
#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"
#include "resource.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace {

constexpr UINT WM_APP_WAKE = WM_APP + 1;
constexpr UINT WM_APP_TRAY = WM_APP + 2;
constexpr UINT kTrayOpen = 1, kTrayQuit = 2;
UINT msgShow = 0;            // a second start asks the first to show itself
UINT msgTaskbarCreated = 0;  // Explorer restarted: add the tray icon again
bool trayShown = false;
// -test <seconds>: for screenshots while the user plays. Never activates
// (or takes the foreground from) anything, no tray, quits by itself.
bool testMode = false;
std::wstring trayTip;
const wchar_t* kClassName = L"cooler";

ID3D11Device* device = nullptr;
ID3D11DeviceContext* context = nullptr;
IDXGISwapChain* swapChain = nullptr;
ID3D11RenderTargetView* target = nullptr;
UINT resizeW = 0, resizeH = 0;

HWND hwnd = nullptr;
std::unique_ptr<cooler::App> app;
int framesWanted = 2;
bool dark = true;

void createTarget() {
    ID3D11Texture2D* back = nullptr;
    swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    device->CreateRenderTargetView(back, nullptr, &target);
    back->Release();
}

void releaseTarget() {
    if (target) target->Release();
    target = nullptr;
}

bool createDevice() {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                               D3D11_SDK_VERSION, &sd, &swapChain, &device, nullptr, &context);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                           &sd, &swapChain, &device, nullptr, &context);
    if (FAILED(hr)) return false;
    createTarget();
    return true;
}

void destroyDevice() {
    releaseTarget();
    if (swapChain) swapChain->Release();
    if (context) context->Release();
    if (device) device->Release();
}

bool systemDark() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light == 0;
}

void renderFrame() {
    static bool rendering = false;
    if (rendering || !app) return;
    rendering = true;
    if (resizeW != 0) {
        releaseTarget();
        swapChain->ResizeBuffers(0, resizeW, resizeH, DXGI_FORMAT_UNKNOWN, 0);
        resizeW = resizeH = 0;
        createTarget();
    }
    if (app->FontsDirty()) {
        app->ReloadFonts();
        ImGui_ImplDX11_InvalidateDeviceObjects();
    }
    ImGui_ImplDX11_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    app->Frame();
    ImGui::Render();
    const float clear[4] = {dark ? 0x15 / 255.0f : 0xF2 / 255.0f, dark ? 0x17 / 255.0f : 0xF3 / 255.0f,
                            dark ? 0x1C / 255.0f : 0xF5 / 255.0f, 1};
    context->OMSetRenderTargets(1, &target, nullptr);
    context->ClearRenderTargetView(target, clear);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    swapChain->Present(1, 0);
    rendering = false;
}

void applyTheme() {
    dark = systemDark();
    BOOL v = dark;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &v, sizeof(v));
    if (app) app->SetDark(dark);
}

void showWindow() {
    ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(hwnd);
}

// syncTray shows the tray icon while the lights are on (cooler then stays
// running with its window closed) and keeps its tooltip current.
void syncTray(bool force = false) {
    const bool want = app && app->LightsOn() && !testMode;
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = hwnd;
    nid.uID = 1;
    if (!want) {
        if (trayShown) Shell_NotifyIconW(NIM_DELETE, &nid);
        trayShown = false;
        return;
    }
    std::string tip8 = app->TrayTip();
    std::wstring tip(tip8.size() + 1, L'\0');
    tip.resize(MultiByteToWideChar(CP_UTF8, 0, tip8.c_str(), int(tip8.size()), tip.data(), int(tip.size())));
    if (trayShown && !force && tip == trayTip) return;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = (HICON)GetClassLongPtrW(hwnd, GCLP_HICONSM);
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    if (!trayShown || force) trayShown = Shell_NotifyIconW(NIM_ADD, &nid) || Shell_NotifyIconW(NIM_MODIFY, &nid);
    else Shell_NotifyIconW(NIM_MODIFY, &nid);
    trayTip = tip;
}

void trayMenu() {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, kTrayOpen, L"Open cooler");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, kTrayQuit, L"Quit (the controller takes over)");
    SetMenuDefaultItem(m, kTrayOpen, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(hwnd);  // or the menu won't close when clicking away
    UINT pick = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(m);
    if (pick == kTrayOpen) showWindow();
    if (pick == kTrayQuit) DestroyWindow(hwnd);
}

// hitTest: a band inside the edges resizes (there's no frame), and the
// title bar's empty space drags the window.
LRESULT hitTest(HWND h, LPARAM lParam) {
    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    ScreenToClient(h, &pt);
    RECT rc;
    GetClientRect(h, &rc);
    UINT dpi = GetDpiForWindow(h);
    int band = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
    int corner = band * 2;
    bool left = pt.x < band, right = pt.x >= rc.right - band;
    bool top = pt.y < band, bottom = pt.y >= rc.bottom - band;
    bool nearLeft = pt.x < corner, nearRight = pt.x >= rc.right - corner;
    bool nearTop = pt.y < corner, nearBottom = pt.y >= rc.bottom - corner;
    if ((top && nearLeft) || (left && nearTop)) return HTTOPLEFT;
    if ((top && nearRight) || (right && nearTop)) return HTTOPRIGHT;
    if ((bottom && nearLeft) || (left && nearBottom)) return HTBOTTOMLEFT;
    if ((bottom && nearRight) || (right && nearBottom)) return HTBOTTOMRIGHT;
    if (top) return HTTOP;
    if (bottom) return HTBOTTOM;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    if (app && app->InCaption(float(pt.x), float(pt.y))) return HTCAPTION;
    return HTCLIENT;
}

LRESULT CALLBACK wndProc(HWND h, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (ImGui_ImplWin32_WndProcHandler(h, msg, wParam, lParam)) return true;
    switch (msg) {
    case WM_NCCALCSIZE:
        if (wParam) {
            // Maximised, keep within the screen rather than over its edges.
            if (IsZoomed(h)) {
                auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lParam);
                UINT dpi = GetDpiForWindow(h);
                int f = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                p->rgrc[0].left += f;
                p->rgrc[0].right -= f;
                p->rgrc[0].top += f;
                p->rgrc[0].bottom -= f;
            }
            return 0;
        }
        break;
    case WM_NCHITTEST: return hitTest(h, lParam);
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            resizeW = LOWORD(lParam);
            resizeH = HIWORD(lParam);
            if (IsWindowVisible(h)) renderFrame();
        }
        return 0;
    case WM_EXITSIZEMOVE:
        if (app && !IsZoomed(h)) {
            RECT r;
            GetWindowRect(h, &r);
            app->SavePlace(r);
        }
        return 0;
    case WM_GETMINMAXINFO: {
        float scale = ImGui_ImplWin32_GetDpiScaleForHwnd(h);
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize = {LONG(640 * scale), LONG(480 * scale)};
        return 0;
    }
    case WM_DPICHANGED: {
        if (app) {
            app->SetScale(float(HIWORD(wParam)) / 96.0f);
            ImGui_ImplDX11_InvalidateDeviceObjects();
        }
        const RECT* r = reinterpret_cast<RECT*>(lParam);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SETTINGCHANGE:
        if (lParam && wcscmp(reinterpret_cast<const wchar_t*>(lParam), L"ImmersiveColorSet") == 0) applyTheme();
        return 0;
    case WM_CLOSE:
        // With the lights on, closing only hides: cooler keeps feeding the
        // controller from the tray.
        if (app && app->LightsOn() && !testMode) {
            ShowWindow(h, SW_HIDE);
            return 0;
        }
        DestroyWindow(h);
        return 0;
    case WM_TIMER:
        if (testMode && wParam == 1) {
            SetWindowPos(h, nullptr, 0, 0, 0, 0, SWP_HIDEWINDOW | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
            DestroyWindow(h);
        }
        return 0;
    case WM_APP_TRAY:
        switch (LOWORD(lParam)) {
        case WM_LBUTTONUP:
        case NIN_SELECT:
        case NIN_KEYSELECT: showWindow(); break;
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU: trayMenu(); break;
        }
        return 0;
    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC && app) app->Resumed();
        return TRUE;
    case WM_ENDSESSION:
        // Windows is shutting down: hand the controller back now.
        if (wParam && app) app.reset();
        return 0;
    case WM_DESTROY: {
        NOTIFYICONDATAW nid{sizeof(nid)};
        nid.hWnd = h;
        nid.uID = 1;
        if (trayShown) Shell_NotifyIconW(NIM_DELETE, &nid);
        trayShown = false;
        PostQuitMessage(0);
        return 0;
    }
    }
    if (msg == msgShow && msgShow) {
        showWindow();
        return 0;
    }
    if (msg == msgTaskbarCreated && msgTaskbarCreated) {
        trayShown = false;
        syncTray(true);
        return 0;
    }
    return DefWindowProcW(h, msg, wParam, lParam);
}

// dump reads the cooler once (no window) and writes what it found, raw
// endpoints included, to the given file.
int dump(const wchar_t* outPath) {
    FILE* f = _wfopen(outPath, L"w");
    if (!f) return 1;
    auto r = cooler::Read();
    fprintf(f, "ok %d %s\n%s firmware %s\n", r.ok, r.error.c_str(), r.name.c_str(), r.firmware.c_str());
    if (r.liquid) fprintf(f, "liquid %.1f\n", *r.liquid);
    for (size_t i = 0; i < r.modes.size(); i++) {
        fprintf(f, "ch%zu rpm %d connected %d mode %d fixed %d curve:", i, i < r.rpm.size() ? r.rpm[i] : -1,
                i < r.connected.size() ? int(r.connected[i]) : -1, r.modes[i], i < r.fixed.size() ? r.fixed[i] : -1);
        if (i < r.curves.size())
            for (const auto& p : r.curves[i].points) fprintf(f, " (%.1f,%d)", p.temp, p.duty);
        fprintf(f, "\n");
    }
    fprintf(f, "%s", r.raw.c_str());
    fclose(f);
    return r.ok ? 0 : 1;
}

// applyPreset saves a preset by name (no window), then dumps as above.
int applyPreset(const std::wstring& name, const wchar_t* outPath) {
    FILE* f = _wfopen(outPath, L"w");
    if (!f) return 1;
    for (const auto& p : cooler::Presets()) {
        std::wstring n(p.name, p.name + strlen(p.name));
        if (_wcsicmp(n.c_str(), name.c_str()) != 0) continue;
        cooler::Reading after;
        std::string err = cooler::Apply(p.pump, p.fans, after);
        fprintf(f, "apply %s: %s\n", p.name, err.empty() ? "ok" : err.c_str());
        fclose(f);
        return err.empty() ? 0 : 1;
    }
    fprintf(f, "no such preset\n");
    fclose(f);
    return 1;
}

// drive runs the driver headless for a while with the lights on, logging
// every tick: -drive <seconds> <log> <rrggbb> [fan duty|-1] [abandon|leds=N].
// "abandon" stops without handing back, as a crash would, to check the
// controller takes over again by itself.
int drive(int argc, wchar_t** argv) {
    FILE* f = _wfopen(argv[3], L"w");
    if (!f) return 1;
    const int seconds = _wtoi(argv[2]);
    unsigned rgb = wcstoul(argv[4], nullptr, 16);
    int fan = argc >= 6 ? _wtoi(argv[5]) : -1;
    bool abandon = argc >= 7 && _wcsicmp(argv[6], L"abandon") == 0;
    // "leds=N": light only the first N LEDs (29 is the pump head alone).
    int leds = argc >= 7 && wcsncmp(argv[6], L"leds=", 5) == 0 ? _wtoi(argv[6] + 5) : -1;
    const auto t0 = GetTickCount64();
    {
        cooler::Driver d({}, [f, t0](const std::string& line) {
            fprintf(f, "%6.1f %s\n", (GetTickCount64() - t0) / 1000.0, line.c_str());
            fflush(f);
        });
        d.SetTestFanDuty(fan);
        d.SetTestLeds(leds);
        cooler::Lights l;
        l.on = true;
        l.r = (rgb >> 16) & 0xff;
        l.g = (rgb >> 8) & 0xff;
        l.b = rgb & 0xff;
        d.SetLights(l);
        Sleep(DWORD(seconds) * 1000);
        if (abandon) d.Abandon();
    }
    fprintf(f, "%6.1f done\n", (GetTickCount64() - t0) / 1000.0);
    fclose(f);
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR cmdLine, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc >= 3 && wcscmp(argv[1], L"-dump") == 0) return dump(argv[2]);
    if (argc >= 4 && wcscmp(argv[1], L"-apply") == 0) return applyPreset(argv[2], argv[3]);
    if (argc >= 5 && wcscmp(argv[1], L"-drive") == 0) return drive(argc, argv);
    // -tray: started with Windows; stay hidden in the tray.
    const bool tray = argc >= 2 && wcscmp(argv[1], L"-tray") == 0;
    testMode = argc >= 3 && wcscmp(argv[1], L"-test") == 0;
    const UINT testSeconds = testMode ? UINT(_wtoi(argv[2])) : 0;
    if (testMode) SetEnvironmentVariableW(L"COOLER_TEST", L"1");
    msgShow = RegisterWindowMessageW(L"cooler-show");
    msgTaskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // One at a time: a second start brings the first forward (unless it's
    // the start with Windows, which has nothing to show).
    HANDLE mutex = CreateMutexW(nullptr, TRUE, testMode ? L"Local\\cooler-test" : L"Local\\cooler");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(kClassName, nullptr); other && !tray) {
            AllowSetForegroundWindow(ASFW_ANY);
            PostMessageW(other, msgShow, 0, 0);
        }
        return 0;
    }
    ImGui_ImplWin32_EnableDpiAwareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = instance;
    wc.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_APP));
    wc.hIconSm = (HICON)LoadImageW(instance, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), 0);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClassName;
    RegisterClassExW(&wc);

    // At first, in the middle of the main screen; after that, where it was left.
    float scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    int w = int(980 * scale), h = int(700 * scale);
    int x = (mi.rcWork.left + mi.rcWork.right - w) / 2, y = (mi.rcWork.top + mi.rcWork.bottom - h) / 2;
    hwnd = CreateWindowExW(testMode ? WS_EX_NOACTIVATE : 0, kClassName, L"cooler", WS_OVERLAPPEDWINDOW, x, y, w, h, nullptr, nullptr, instance, nullptr);
    MARGINS margins{0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(hwnd, &margins);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (!createDevice()) {
        MessageBoxW(nullptr, L"Couldn't start Direct3D 11.", L"cooler", MB_ICONERROR);
        return 1;
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    ImGui_ImplWin32_Init(hwnd);
    ImGui_ImplDX11_Init(device, context);

    app = std::make_unique<cooler::App>(hwnd, [] { PostMessageW(hwnd, WM_APP_WAKE, 0, 0); });
    app->SetScale(ImGui_ImplWin32_GetDpiScaleForHwnd(hwnd));
    applyTheme();
    RECT placed;
    if (app->Place(placed))
        SetWindowPos(hwnd, nullptr, placed.left, placed.top, placed.right - placed.left, placed.bottom - placed.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    if (tray && !app->LightsOn()) {
        // Started with Windows but the lights are off now: nothing to do.
        app.reset();
        DestroyWindow(hwnd);
    } else if (testMode) {
        SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        SetTimer(hwnd, 1, testSeconds * 1000, nullptr);
    } else if (!tray) {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }
    syncTray();

    // Draw on input and when the worker has news; otherwise sleep (a
    // second at a time, for the re-read after saving).
    bool running = true;
    while (running) {
        bool visible = IsWindowVisible(hwnd) && !IsIconic(hwnd);
        DWORD timeout = framesWanted > 0 ? 0 : 1000;
        MsgWaitForMultipleObjectsEx(0, nullptr, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            framesWanted = 2;
        }
        if (!running || !app) break;
        app->Pump();
        syncTray();
        // Frames asked for while nothing's drawn are dropped, or the zero
        // timeout above would spin the loop until the window came back.
        if (!visible) {
            framesWanted = 0;
            continue;
        }
        renderFrame();
        if (framesWanted > 0) framesWanted--;
    }

    app.reset();  // waits for a save in progress
    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    destroyDevice();
    CoUninitialize();
    ReleaseMutex(mutex);
    return 0;
}
