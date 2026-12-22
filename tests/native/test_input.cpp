// Input + resize smoke test for the native WebView2 loader.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <string>
#include "WebView2.h"
#include "client_area.h"

extern "C" __declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static ICoreWebView2Controller* g_controller;
static ICoreWebView2* g_webview;
static HWND g_hwnd;
static void logw(const wchar_t* s) { wprintf(L"%ls\n", s); fflush(stdout); }

#define QI_IMPL(IFACE) \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override { \
        if (!out) return E_POINTER; \
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_##IFACE)) { *out = static_cast<IFACE*>(this); AddRef(); return S_OK; } \
        *out = nullptr; return E_NOINTERFACE; \
    } \
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r; }

class MessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    LONG ref_ = 1;
    QI_IMPL(ICoreWebView2WebMessageReceivedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        LPWSTR js = nullptr, str = nullptr;
        args->get_WebMessageAsJson(&js);
        HRESULT shr = args->TryGetWebMessageAsString(&str);
        if (SUCCEEDED(shr) && str) { wprintf(L"INPUT_MSG %ls\n", str); CoTaskMemFree(str); }
        else if (js) { wprintf(L"INPUT_MSG %ls\n", js); }
        if (js) CoTaskMemFree(js);
        fflush(stdout);
        return S_OK;
    }
};

class NavCompleted : public ICoreWebView2NavigationCompletedEventHandler {
public:
    LONG ref_ = 1;
    QI_IMPL(ICoreWebView2NavigationCompletedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) override {
        BOOL ok = FALSE; args->get_IsSuccess(&ok);
        wprintf(L"INPUT_NAV success=%d\n", ok); fflush(stdout);
        return S_OK;
    }
};

class CtrlReady : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    LONG ref_ = 1;
    QI_IMPL(ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* controller) override {
        if (FAILED(hr) || !controller) { wprintf(L"INPUT_FAIL controller hr=0x%08lx\n", (unsigned long)hr); PostQuitMessage(1); return S_OK; }
        g_controller = controller; controller->AddRef();
        RECT rc = client_area(g_hwnd); controller->put_Bounds(rc); controller->put_IsVisible(TRUE);
        controller->get_CoreWebView2(&g_webview);
        EventRegistrationToken tok;
        MessageHandler* mh = new MessageHandler(); g_webview->add_WebMessageReceived(mh, &tok); mh->Release();
        NavCompleted* nh = new NavCompleted(); g_webview->add_NavigationCompleted(nh, &tok); nh->Release();
        const wchar_t* html =
            L"<!doctype html><html><head><meta charset='utf-8'><style>"
            L"html,body{margin:0;height:100%;background:#0099ff;overflow:hidden;}"
            L"#inp{position:absolute;left:30px;top:30px;width:420px;height:70px;font-size:40px;background:#ffffff;border:6px solid #ff0000;box-sizing:border-box;}"
            L"</style></head><body><input id='inp' autofocus><script>"
            L"const send = m => chrome.webview.postMessage('EVT|' + m);"
            L"document.addEventListener('mousedown', e => send('down:' + e.clientX + ',' + e.clientY));"
            L"window.addEventListener('keydown', e => send('key:' + e.key));"
            L"const inp = document.getElementById('inp');"
            L"inp.addEventListener('input', e => send('input:' + e.target.value));"
            L"window.addEventListener('resize', () => send('resize:' + innerWidth + 'x' + innerHeight));"
            L"document.addEventListener('DOMContentLoaded', () => { inp.focus(); send('ready:' + innerWidth + 'x' + innerHeight); });"
            L"</script></body></html>";
        g_webview->NavigateToString(html);
        SetTimer(g_hwnd, 9, 3000, nullptr);
        return S_OK;
    }
};

class EnvReady : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    LONG ref_ = 1;
    QI_IMPL(ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* env) override {
        if (FAILED(hr) || !env) { wprintf(L"INPUT_FAIL env hr=0x%08lx\n", (unsigned long)hr); PostQuitMessage(1); return S_OK; }
        CtrlReady* cr = new CtrlReady(); env->CreateCoreWebView2Controller(g_hwnd, cr); cr->Release();
        return S_OK;
    }
};

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == 9) {
        KillTimer(hwnd, 9);
        wprintf(L"INPUT_RESIZE_REQUEST\n"); fflush(stdout);
        SetWindowPos(hwnd, nullptr, 0, 0, 960, 720, SWP_NOMOVE | SWP_NOZORDER | SWP_SHOWWINDOW);
        return 0;
    }
    if (msg == WM_SIZE && g_controller) {
        RECT rc; GetClientRect(hwnd, &rc);
        g_controller->put_Bounds(rc);
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"Wv2InputTestWnd";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"WV2 Input Test", WS_POPUP | WS_VISIBLE,
                             160, 160, 800, 600, nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(g_hwnd, SW_SHOW); UpdateWindow(g_hwnd);
    EnvReady* er = new EnvReady();
    const wchar_t* ud = argc > 1 ? argv[1] : L"C:\\wv2_input_test";
    CreateCoreWebView2EnvironmentWithOptions(nullptr, ud, nullptr, er); er->Release();
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
