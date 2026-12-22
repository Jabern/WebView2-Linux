// WebView2 loader and rendering smoke test, built against the public WebView2 SDK headers.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <string.h>
#include <atomic>
#include "WebView2.h"
#include "client_area.h"

extern "C" __declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static std::atomic<int> g_nav_done{0};
static std::atomic<int> g_title_seen{0};
static int g_ticks = 0;
static ICoreWebView2Controller* g_controller;
static ICoreWebView2* g_webview;

static void logf(const char* fmt, ...)
{
    va_list ap; va_start(ap, fmt);
    vfprintf(stdout, fmt, ap); va_end(ap);
    fputc('\n', stdout); fflush(stdout);
}

class NavCompleted : public ICoreWebView2NavigationCompletedEventHandler
{
public:
    LONG ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2NavigationCompletedEventHandler)) {
            *out = this; AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, ICoreWebView2NavigationCompletedEventArgs* args) override {
        BOOL ok = FALSE; if (args) args->get_IsSuccess(&ok);
        logf("EVENT NavigationCompleted success=%d", ok);
        g_nav_done = 1;
        return S_OK;
    }
};

class TitleChanged : public ICoreWebView2DocumentTitleChangedEventHandler
{
public:
    LONG ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2DocumentTitleChangedEventHandler)) {
            *out = this; AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, IUnknown* args) override {
        LPWSTR title = nullptr;
        if (sender && SUCCEEDED(sender->get_DocumentTitle(&title)) && title) {
            logf("EVENT TitleChanged title=%ls", title);
            if (wcsstr(title, L"WV2_NATIVE_READY")) g_title_seen = 1;
            CoTaskMemFree(title);
        }
        return S_OK;
    }
};

class ControllerReady : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler
{
public:
    HWND hwnd;
    LONG ref = 1;
    explicit ControllerReady(HWND h) : hwnd(h) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)) {
            *out = this; AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* controller) override {
        logf("CALLBACK ControllerCompleted hr=0x%08lx controller=%p", (unsigned long)hr, (void*)controller);
        if (FAILED(hr) || !controller) return S_OK;
        g_controller = controller;
        RECT rc = client_area(hwnd);
        controller->put_Bounds(rc);
        controller->put_IsVisible(TRUE);
        controller->get_CoreWebView2(&g_webview);
        if (g_webview) {
            NavCompleted* nav = new NavCompleted();
            EventRegistrationToken tok;
            g_webview->add_NavigationCompleted(nav, &tok);
            nav->Release();
            TitleChanged* title = new TitleChanged();
            g_webview->add_DocumentTitleChanged(title, &tok);
            title->Release();
            const wchar_t* html =
                L"<!doctype html><html><head><title>WV2_NATIVE_READY</title>"
                L"<style>html,body{margin:0;height:100%;background:#ff00aa;color:#101010;font-family:Arial,sans-serif;}"
                L".box{margin:110px auto;width:520px;height:220px;background:#ffee00;border:8px solid #0033cc;text-align:center;}"
                L"h1{font-size:34px;margin:20px 0 8px 0;}p{font-size:20px;margin:0;}</style></head>"
                L"<body><div class='box'><h1>NATIVE WEBVIEW2 WORKS</h1><p>CEF rendered this page in Wine</p></div></body></html>";
            HRESULT nhr = g_webview->NavigateToString(html);
            logf("CALL NavigateToString hr=0x%08lx", (unsigned long)nhr);
        }
        return S_OK;
    }
};

class EnvReady : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler
{
public:
    HWND hwnd;
    LONG ref = 1;
    explicit EnvReady(HWND h) : hwnd(h) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)) {
            *out = this; AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* env) override {
        logf("CALLBACK EnvironmentCompleted hr=0x%08lx env=%p", (unsigned long)hr, (void*)env);
        if (FAILED(hr) || !env) return S_OK;
        LPWSTR ver = nullptr;
        if (SUCCEEDED(env->get_BrowserVersionString(&ver)) && ver) {
            logf("ENV BrowserVersionString=%ls", ver);
            CoTaskMemFree(ver);
        }
        ControllerReady* ready = new ControllerReady(hwnd);
        HRESULT chr = env->CreateCoreWebView2Controller(hwnd, ready);
        ready->Release();
        logf("CALL CreateCoreWebView2Controller hr=0x%08lx", (unsigned long)chr);
        return S_OK;
    }
};

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER) {
        if (wp == 1) {
            logf("STATE nav_done=%d title_seen=%d", (int)g_nav_done, (int)g_title_seen);
            if (++g_ticks >= 8) {
                if (g_controller) g_controller->Close();
                DestroyWindow(hwnd);
            }
        }
        return 0;
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2NativeTestWnd";
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    ATOM atom = RegisterClassW(&wc);
    logf("RegisterClass atom=%u err=%lu", (unsigned)atom, (unsigned long)GetLastError());
    RECT r = {100, 100, 900, 650};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Native WV2 Test", WS_OVERLAPPEDWINDOW,
                                100, 100, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    logf("CreateWindow err=%lu", (unsigned long)GetLastError());
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    logf("WINDOW hwnd=%p", (void*)hwnd);

    const wchar_t* user_data = argc > 1 ? argv[1] : L"C:\\wv2_native_test";
    EnvReady* env_ready = new EnvReady(hwnd);
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data, nullptr, env_ready);
    env_ready->Release();
    logf("CALL CreateEnvironment hr=0x%08lx", (unsigned long)hr);

    SetTimer(hwnd, 1, 1000, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    logf("EXIT");
    return 0;
}
