// Server certificate metadata test against the native WebView2 loader.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include "WebView2.h"

extern "C" {
__declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
}

static int g_passes = 0, g_failures = 0;
static void check(bool ok, const wchar_t* name, const std::wstring& detail = L"")
{
    if (ok) { g_passes++; wprintf(L"PASS %ls\n", name); }
    else { g_failures++; wprintf(L"FAIL %ls %ls\n", name, detail.c_str()); }
    fflush(stdout);
}
static std::wstring take_str(LPWSTR s) { std::wstring r = s ? s : L""; if (s) CoTaskMemFree(s); return r; }
// a string as its code points, for details that may not print
static std::wstring code_points(const std::wstring& s)
{
    std::wstring out;
    for (wchar_t c : s) out += std::to_wstring((unsigned)c) + L" ";
    return out;
}
static bool contains(const std::wstring& s, const wchar_t* sub) { return s.find(sub) != std::wstring::npos; }

#define COM_HEAD(CLASS, IFACE) \
    LONG ref_ = 1; \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override { \
        if (!out) return E_POINTER; \
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_##IFACE)) { \
            *out = static_cast<IFACE*>(this); AddRef(); return S_OK; \
        } \
        *out = nullptr; return E_NOINTERFACE; \
    } \
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { \
        LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r; \
    }

struct EnvHandler : ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    COM_HEAD(EnvHandler, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
    ICoreWebView2Environment* env = nullptr;
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2Environment* v) override {
        hr = e; env = v; if (env) env->AddRef(); done = true; return S_OK;
    }
};

struct CtrlDone : ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    COM_HEAD(CtrlDone, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
    ICoreWebView2Controller* ctrl = nullptr;
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2Controller* c) override {
        hr = e; ctrl = c; if (ctrl) ctrl->AddRef(); done = true; return S_OK;
    }
};

struct NavDone : ICoreWebView2NavigationCompletedEventHandler {
    COM_HEAD(NavDone, ICoreWebView2NavigationCompletedEventHandler)
    bool done = false; BOOL success = FALSE;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) override {
        done = true;
        if (args) args->get_IsSuccess(&success);
        return S_OK;
    }
};

struct CertHandler : ICoreWebView2ServerCertificateErrorDetectedEventHandler {
    COM_HEAD(CertHandler, ICoreWebView2ServerCertificateErrorDetectedEventHandler)
    int count = 0;
    bool status_ok = false, uri_ok = false, subject_ok = false, issuer_ok = false, serial_ok = false;
    bool display_ok = false, times_ok = false, pem_ok = false, chain_ok = false, action_ok = false;
    bool deferralOk = false, doubleCompleteOk = false;
    std::wstring subject, issuer, serial, display, pem;
    double valid_from = 0, valid_to = 0; UINT chain_count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ServerCertificateErrorDetectedEventArgs* args) override {
        count++;
        if (!args) return E_POINTER;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
        args->get_ErrorStatus(&status);
        status_ok = status != COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN &&
                    status != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED;
        LPWSTR uri = nullptr; args->get_RequestUri(&uri);
        std::wstring uris = take_str(uri);
        uri_ok = contains(uris, L"https://127.0.0.1:");
        ICoreWebView2Certificate* cert = nullptr;
        args->get_ServerCertificate(&cert);
        if (cert) {
            LPWSTR s = nullptr;
            cert->get_Subject(&s); subject = take_str(s);
            cert->get_Issuer(&s); issuer = take_str(s);
            cert->get_DerEncodedSerialNumber(&s); serial = take_str(s);
            cert->get_DisplayName(&s); display = take_str(s);
            cert->ToPemEncoding(&s); pem = take_str(s);
            cert->get_ValidFrom(&valid_from); cert->get_ValidTo(&valid_to);
            subject_ok = contains(subject, L"CN=localhost");
            issuer_ok = contains(issuer, L"CN=localhost");
            serial_ok = !serial.empty() && serial.size() <= 128;
            for (wchar_t c : serial)
                if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F')))
                    serial_ok = false;
            display_ok = !display.empty();
            times_ok = valid_from > 0 && valid_to > valid_from;
            pem_ok = contains(pem, L"-----BEGIN CERTIFICATE-----") && contains(pem, L"-----END CERTIFICATE-----");
            ICoreWebView2StringCollection* chain = nullptr;
            if (SUCCEEDED(cert->get_PemEncodedIssuerCertificateChain(&chain)) && chain) {
                chain->get_Count(&chain_count);
                chain_ok = true;
                chain->Release();
            }
            cert->Release();
        }
        args->put_Action(COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_ALWAYS_ALLOW);
        COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION action = COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_CANCEL;
        args->get_Action(&action);
        action_ok = action == COREWEBVIEW2_SERVER_CERTIFICATE_ERROR_ACTION_ALWAYS_ALLOW;
        return S_OK;
    }
};

// The client certificate request of the second server: the WebView continues without one
struct ClientCertHandler : ICoreWebView2ClientCertificateRequestedEventHandler {
    COM_HEAD(ClientCertHandler, ICoreWebView2ClientCertificateRequestedEventHandler)
    int count = 0;
    std::wstring host, host_again;
    int port = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ClientCertificateRequestedEventArgs* args) override {
        count++;
        if (!args) return E_POINTER;
        LPWSTR s = nullptr;
        args->get_Host(&s); host = take_str(s);
        args->get_Host(&s); host_again = take_str(s);
        args->get_Port(&port);
        args->put_Handled(TRUE);   // no certificate selected: continue without one
        return S_OK;
    }
};

struct State {
    HWND hwnd = nullptr;
    EnvHandler* envh = nullptr;
    CtrlDone* ctrlh = nullptr;
    NavDone* nav = nullptr;
    CertHandler* cert = nullptr;
    ClientCertHandler* client = nullptr;
    NavDone* nav2 = nullptr;
    std::wstring client_url;
    ICoreWebView2Controller* ctrl = nullptr;
    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2_14* wv14 = nullptr;
    EventRegistrationToken certTok = {};
    bool started = false;
    bool finished = false;
    ULONGLONG start = 0;
};

static State* g_state;

static void finish(State* s)
{
    if (s->finished) return;
    s->finished = true;
    check(s->envh && s->envh->done && SUCCEEDED(s->envh->hr) && s->env, L"TLS environment ready");
    check(s->ctrlh && s->ctrlh->done && SUCCEEDED(s->ctrlh->hr) && s->ctrl, L"TLS controller ready");
    check(s->cert && s->cert->count > 0, L"ServerCertificateErrorDetected raised");
    if (s->cert && s->cert->count > 0) {
        check(s->cert->status_ok, L"Certificate error status");
        check(s->cert->uri_ok, L"Certificate request URI");
        check(s->cert->subject_ok, L"Certificate Subject", s->cert->subject);
        check(s->cert->issuer_ok, L"Certificate Issuer", s->cert->issuer);
        check(s->cert->serial_ok, L"Certificate DER serial", s->cert->serial);
        check(s->cert->display_ok, L"Certificate DisplayName", s->cert->display);
        check(s->cert->times_ok, L"Certificate validity times");
        check(s->cert->pem_ok, L"Certificate PEM encoding");
        check(s->cert->chain_ok, L"Certificate issuer chain collection");
        check(s->cert->action_ok, L"Certificate action ALWAYS_ALLOW");
        check(s->cert->deferralOk && s->cert->doubleCompleteOk, L"ServerCertificateErrorDetected GetDeferral/Complete");
    }
    if (s->wv14) {
        check(SUCCEEDED(s->wv14->remove_ServerCertificateErrorDetected(s->certTok)),
              L"remove_ServerCertificateErrorDetected");
        s->wv14->Release();
        s->wv14 = nullptr;
    }
    check(s->nav && s->nav->done && s->nav->success, L"TLS navigation completed after allow");
    if (!s->client_url.empty()) {
        check(s->client && s->client->count > 0, L"ClientCertificateRequested raised");
        if (s->client && s->client->count > 0) {
            check(s->client->host == L"127.0.0.1" && s->client->host_again == L"127.0.0.1",
                  L"ClientCertificateRequested Host", code_points(s->client->host) + L" / " + code_points(s->client->host_again));
            check(s->client->port > 0 && s->client_url.find(L":" + std::to_wstring(s->client->port) + L"/") != std::wstring::npos,
                  L"ClientCertificateRequested Port", std::to_wstring(s->client->port));
        }
        check(s->nav2 && s->nav2->done && s->nav2->success, L"TLS navigation completed without a client certificate");
    }
    if (s->ctrl) {
        s->ctrl->Close();
        s->ctrl->Release();
    }
    if (s->ctrlh && s->ctrlh->ctrl) s->ctrlh->ctrl->Release();
    if (s->env) s->env->Release();
    if (s->envh) s->envh->Release();
    if (s->ctrlh) s->ctrlh->Release();
    if (s->nav) s->nav->Release();
    if (s->cert) s->cert->Release();
    if (s->client) s->client->Release();
    if (s->nav2) s->nav2->Release();
    wprintf(L"TLS SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    PostQuitMessage(0);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == 1) {
        State* s = g_state;
        if (!s) return 0;
        if (!s->start) s->start = GetTickCount64();
        if (!s->ctrlh) {
            if (s->envh && s->envh->done && s->envh->env) {
                s->env = s->envh->env;
                s->env->AddRef();
                s->ctrlh = new CtrlDone();
                s->env->CreateCoreWebView2Controller(hwnd, s->ctrlh);
            }
        } else if (s->ctrlh->done && s->ctrlh->ctrl && !s->ctrl) {
            s->ctrl = s->ctrlh->ctrl;
            s->ctrl->AddRef();
            ICoreWebView2* wv = nullptr;
            if (SUCCEEDED(s->ctrl->get_CoreWebView2(&wv)) && wv) {
                s->nav = new NavDone();
                EventRegistrationToken tok;
                wv->add_NavigationCompleted(s->nav, &tok);
                ICoreWebView2_14* wv14 = nullptr;
                if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_14, (void**)&wv14)) && wv14) {
                    s->cert = new CertHandler();
                    if (SUCCEEDED(wv14->add_ServerCertificateErrorDetected(s->cert, &tok)))
                        s->certTok = tok;
                    s->wv14 = wv14;
                }
                wchar_t url[1024] = {};
                if (GetEnvironmentVariableW(L"WV2_TLS_URL", url, 1024) > 0) {
                    RECT rc = {0, 0, 760, 520};
                    s->ctrl->put_Bounds(rc);
                    s->ctrl->put_IsVisible(TRUE);
                    wv->Navigate(url);
                }
                wv->Release();
            }
        }
        bool first_done = s->cert && s->cert->count > 0 && s->nav && s->nav->done;
        if (first_done && !s->nav2 && s->ctrl) {
            wchar_t url[1024] = {};
            if (GetEnvironmentVariableW(L"WV2_TLS_CLIENT_URL", url, 1024) > 0) {
                s->client_url = url;
                ICoreWebView2* wv = nullptr;
                ICoreWebView2_5* wv5 = nullptr;
                if (SUCCEEDED(s->ctrl->get_CoreWebView2(&wv)) && wv &&
                    SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_5, (void**)&wv5)) && wv5) {
                    EventRegistrationToken tok;
                    s->client = new ClientCertHandler();
                    wv5->add_ClientCertificateRequested(s->client, &tok);
                    s->nav2 = new NavDone();
                    wv->add_NavigationCompleted(s->nav2, &tok);
                    wv->Navigate(url);
                    wv5->Release();
                }
                if (wv) wv->Release();
            }
        }
        bool done = first_done && (s->client_url.empty() || (s->nav2 && s->nav2->done));
        if (done || (s->start && GetTickCount64() - s->start > 30000)) finish(s);
        return 0;
    }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2TlsTestWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"WV2 TLS Test", WS_OVERLAPPEDWINDOW, 80, 80, 400, 300,
                                nullptr, nullptr, wc.hInstance, nullptr);
    State state;
    g_state = &state;
    state.hwnd = hwnd;
    state.envh = new EnvHandler();
    wchar_t tmp[MAX_PATH] = {}, user_data[MAX_PATH] = {};
    if (argc > 1) wcsncpy(user_data, argv[1], MAX_PATH - 1);
    else {
        GetTempPathW(MAX_PATH, tmp);
        swprintf(user_data, MAX_PATH, L"%lswv2tls-%lu", tmp, (unsigned long)GetCurrentProcessId());
    }
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data, nullptr, state.envh);
    if (FAILED(hr)) {
        check(false, L"CreateCoreWebView2EnvironmentWithOptions", std::to_wstring((long)hr));
        finish(&state);
        return 1;
    }
    SetTimer(hwnd, 1, 100, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return g_failures ? 1 : 0;
}
