// Behaviour tests: documented WebView2 behaviour that applications rely on (settings that
// must take effect, navigation event pairing, deferrals, filters, JSON results, dialogs,
// Close, printing, local file sources). Written linearly: each step pumps messages until
// what it waits for has happened.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include <vector>
#include <functional>
#include <type_traits>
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

template <typename F>
static bool wait_until(F pred, int timeout_ms = 15000)
{
    ULONGLONG start = GetTickCount64();
    while (GetTickCount64() - start < (ULONGLONG)timeout_ms) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (pred()) return true;
        Sleep(5);
    }
    return pred();
}
static void pump_ms(int ms) { wait_until([]{ return false; }, ms); }

static std::wstring take_str(LPWSTR s) { std::wstring r = s ? s : L""; if (s) CoTaskMemFree(s); return r; }

// A COM handler around a lambda: Handler<ICoreWebView2XxxHandler>([](...) { ... return S_OK; }).
// It answers QueryInterface for any interface: the loader only calls Invoke.
template <class I, class... A>
struct LambdaHandler : I {
    LONG ref = 1;
    std::function<HRESULT(A...)> fn;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
        if (!out) return E_POINTER;
        *out = static_cast<I*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref); if (!r) delete this; return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE Invoke(A... a) override { return fn ? fn(a...) : S_OK; }
};
template <class I, class C, class... A>
LambdaHandler<I, A...>* deduce_handler(HRESULT (STDMETHODCALLTYPE C::*)(A...));
template <class I, class F>
static I* Handler(F f)
{
    using H = std::remove_pointer_t<decltype(deduce_handler<I>(&I::Invoke))>;
    H* h = new H();
    h->fn = f;
    return h;
}

// Minimal IDispatch host object: Answer() -> 42
class HostObject : public IDispatch {
public:
    LONG ref_ = 1;
    int calls = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_IDispatch)) {
            *out = static_cast<IDispatch*>(this); AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r;
    }
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* count) override { *count = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR* names, UINT count, LCID, DISPID* ids) override {
        if (count != 1 || !names || !names[0]) return E_INVALIDARG;
        if (!wcscmp(names[0], L"Answer")) { ids[0] = 1; return S_OK; }
        return DISP_E_UNKNOWNNAME;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD, DISPPARAMS*,
                                    VARIANT* result, EXCEPINFO*, UINT*) override {
        if (id != 1) return DISP_E_MEMBERNOTFOUND;
        calls++;
        if (result) { VariantInit(result); V_VT(result) = VT_I4; V_I4(result) = 42; }
        return S_OK;
    }
};

// ---------------------------------------------------------------------------
// One WebView and its events

struct NavRecord {
    UINT64 id;
    std::wstring uri;
    bool completed = false, success = false;
    COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
};

struct View {
    HWND hwnd = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    ICoreWebView2Settings* settings = nullptr;
    std::vector<NavRecord> navs;          // in NavigationStarting order
    std::vector<UINT64> completed_ids;     // in NavigationCompleted order
    std::vector<std::wstring> messages;    // WebMessageReceived: WebMessageAsJson
    std::vector<std::wstring> message_sources;
    std::function<void(ICoreWebView2NavigationStartingEventArgs*)> on_starting;

    NavRecord* nav(UINT64 id) {
        for (auto& n : navs) if (n.id == id) return &n;
        return nullptr;
    }
    size_t completed_count() const { return completed_ids.size(); }
};

static ICoreWebView2Environment* g_env;

static HWND make_window(const wchar_t* title)
{
    static bool registered;
    if (!registered) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = DefWindowProcW;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"Wv2BehaviorTestWnd";
        RegisterClassW(&wc);
        registered = true;
    }
    HWND hwnd = CreateWindowExW(0, L"Wv2BehaviorTestWnd", title, WS_OVERLAPPEDWINDOW, 80, 80, 800, 600,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    ShowWindow(hwnd, SW_SHOWNA);
    return hwnd;
}

static bool create_view(View& v, const wchar_t* title)
{
    v.hwnd = make_window(title);
    HRESULT result = E_PENDING;
    g_env->CreateCoreWebView2Controller(v.hwnd,
        Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2Controller* c) {
                result = hr;
                if (SUCCEEDED(hr) && c) { v.controller = c; c->AddRef(); }
                return S_OK;
            }));
    if (!wait_until([&]{ return result != E_PENDING; }, 30000) || FAILED(result) || !v.controller) return false;
    RECT rc; GetClientRect(v.hwnd, &rc);
    v.controller->put_Bounds(rc);
    v.controller->get_CoreWebView2(&v.webview);
    v.webview->get_Settings(&v.settings);
    EventRegistrationToken token;
    View* pv = &v;
    v.webview->add_NavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [pv](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            NavRecord r;
            args->get_NavigationId(&r.id);
            LPWSTR uri = nullptr; args->get_Uri(&uri); r.uri = take_str(uri);
            BOOL redirect = FALSE; args->get_IsRedirected(&redirect);
            wprintf(L"  NavigationStarting id=%llu redirect=%d %ls\n", r.id, redirect, r.uri.c_str());
            if (!pv->nav(r.id)) pv->navs.push_back(r);
            if (pv->on_starting) pv->on_starting(args);
            return S_OK;
        }), &token);
    v.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [pv](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; BOOL ok = FALSE;
            COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_NavigationId(&id); args->get_IsSuccess(&ok); args->get_WebErrorStatus(&status);
            wprintf(L"  NavigationCompleted id=%llu success=%d status=%d\n", id, ok, (int)status);
            pv->completed_ids.push_back(id);
            if (NavRecord* r = pv->nav(id)) { r->completed = true; r->success = ok; r->status = status; }
            return S_OK;
        }), &token);
    v.webview->add_WebMessageReceived(Handler<ICoreWebView2WebMessageReceivedEventHandler>(
        [pv](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) {
            LPWSTR json = nullptr, source = nullptr;
            args->get_WebMessageAsJson(&json);
            args->get_Source(&source);
            pv->messages.push_back(take_str(json));
            pv->message_sources.push_back(take_str(source));
            return S_OK;
        }), &token);
    return true;
}

static void close_view(View& v)
{
    if (v.settings) v.settings->Release();
    if (v.webview) v.webview->Release();
    if (v.controller) { v.controller->Close(); v.controller->Release(); }
    v.settings = nullptr; v.webview = nullptr; v.controller = nullptr;
    if (v.hwnd) DestroyWindow(v.hwnd);
    v.hwnd = nullptr;
}

// Navigate and wait for that navigation's NavigationCompleted
static bool navigate(View& v, const std::wstring& url, int timeout_ms = 15000)
{
    size_t before = v.completed_count();
    if (FAILED(v.webview->Navigate(url.c_str()))) return false;
    return wait_until([&]{ return v.completed_count() > before; }, timeout_ms);
}

static bool navigate_to_string(View& v, const std::wstring& html, int timeout_ms = 15000)
{
    size_t before = v.completed_count();
    if (FAILED(v.webview->NavigateToString(html.c_str()))) return false;
    return wait_until([&]{ return v.completed_count() > before; }, timeout_ms);
}

// ExecuteScript, waited for: the JSON result, or "<error 0x...>"
static std::wstring exec(View& v, const std::wstring& js, int timeout_ms = 10000)
{
    bool done = false;
    std::wstring out;
    HRESULT hr = v.webview->ExecuteScript(js.c_str(), Handler<ICoreWebView2ExecuteScriptCompletedHandler>(
        [&](HRESULT hr, LPCWSTR json) {
            wchar_t buf[32];
            if (FAILED(hr)) { swprintf(buf, 32, L"<error 0x%08lx>", (unsigned long)hr); out = buf; }
            else out = json ? json : L"";
            done = true;
            return S_OK;
        }));
    if (FAILED(hr)) {
        wchar_t buf[32]; swprintf(buf, 32, L"<call 0x%08lx>", (unsigned long)hr);
        return buf;
    }
    if (!wait_until([&]{ return done; }, timeout_ms)) return L"<timeout>";
    return out;
}

// Run JS that sets window.__r (possibly later, from a promise), and wait for it
static std::wstring exec_async(View& v, const std::wstring& js, int timeout_ms = 10000)
{
    exec(v, L"window.__r = undefined; " + js);
    std::wstring r;
    wait_until([&]{
        r = exec(v, L"window.__r === undefined ? '__pending' : window.__r");
        return r != L"\"__pending\"";
    }, timeout_ms);
    return r;
}

// ---------------------------------------------------------------------------
// B1: IsScriptEnabled, IsWebMessageEnabled and AreHostObjectsAllowed take effect

static void test_settings(View& v)
{
    wprintf(L"== settings ==\n");
    const wchar_t* page =
        L"<html><head><title>start</title><script>document.title = 'script ran';</script></head>"
        L"<body>settings</body></html>";

    // IsScriptEnabled FALSE: the page's scripts do not run; ExecuteScript still does
    v.settings->put_IsScriptEnabled(FALSE);
    check(navigate_to_string(v, page), L"IsScriptEnabled FALSE: page loads");
    std::wstring title = exec(v, L"document.title");
    check(title == L"\"start\"", L"IsScriptEnabled FALSE: page script does not run", title);
    check(exec(v, L"1 + 2") == L"3", L"IsScriptEnabled FALSE: ExecuteScript still runs");
    v.settings->put_IsScriptEnabled(TRUE);
    check(navigate_to_string(v, page), L"IsScriptEnabled TRUE again: page loads");
    title = exec(v, L"document.title");
    check(title == L"\"script ran\"", L"IsScriptEnabled TRUE: page script runs", title);

    // IsWebMessageEnabled FALSE
    v.settings->put_IsWebMessageEnabled(FALSE);
    HRESULT hr = v.webview->PostWebMessageAsString(L"hello");
    check(hr == E_ACCESSDENIED, L"IsWebMessageEnabled FALSE: PostWebMessageAsString fails with E_ACCESSDENIED");
    hr = v.webview->PostWebMessageAsJson(L"{\"a\":1}");
    check(hr == E_ACCESSDENIED, L"IsWebMessageEnabled FALSE: PostWebMessageAsJson fails with E_ACCESSDENIED");
    check(navigate_to_string(v, L"<html><body>messages off</body></html>"), L"IsWebMessageEnabled FALSE: page loads");
    size_t before = v.messages.size();
    std::wstring r = exec(v, L"(() => { try { chrome.webview.postMessage('x'); return 'sent'; }"
                             L" catch (e) { return e instanceof Error ? 'threw Error' : 'threw'; } })()");
    check(r == L"\"threw Error\"", L"IsWebMessageEnabled FALSE: chrome.webview.postMessage throws an Error", r);
    pump_ms(300);
    check(v.messages.size() == before, L"IsWebMessageEnabled FALSE: no WebMessageReceived");
    v.settings->put_IsWebMessageEnabled(TRUE);
    check(navigate_to_string(v, L"<html><body>messages on</body></html>"), L"IsWebMessageEnabled TRUE again: page loads");
    exec(v, L"chrome.webview.postMessage({n: 1})");
    check(wait_until([&]{ return v.messages.size() > before; }, 5000), L"IsWebMessageEnabled TRUE: WebMessageReceived");
    check(SUCCEEDED(v.webview->PostWebMessageAsString(L"hello")), L"IsWebMessageEnabled TRUE: PostWebMessageAsString");

    // AreHostObjectsAllowed FALSE: calls from the page fail and never reach the object
    HostObject* obj = new HostObject();
    VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = obj;
    v.webview->AddHostObjectToScript(L"obj", &var);
    v.settings->put_AreHostObjectsAllowed(FALSE);
    check(navigate_to_string(v, L"<html><body>host objects off</body></html>"), L"AreHostObjectsAllowed FALSE: page loads");
    r = exec_async(v, L"chrome.webview.hostObjects.obj.Answer().then((x) => window.__r = 'answered ' + x,"
                      L" (e) => window.__r = 'rejected');");
    check(r == L"\"rejected\"", L"AreHostObjectsAllowed FALSE: a host object call is rejected", r);
    check(obj->calls == 0, L"AreHostObjectsAllowed FALSE: the host object is not called");
    v.settings->put_AreHostObjectsAllowed(TRUE);
    check(navigate_to_string(v, L"<html><body>host objects on</body></html>"), L"AreHostObjectsAllowed TRUE again: page loads");
    r = exec_async(v, L"chrome.webview.hostObjects.obj.Answer().then((x) => window.__r = 'answered ' + x,"
                      L" (e) => window.__r = 'rejected');");
    check(r == L"\"answered 42\"", L"AreHostObjectsAllowed TRUE: the host object answers", r);
    v.webview->RemoveHostObjectFromScript(L"obj");
    obj->Release();
}

// ---------------------------------------------------------------------------

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WCHAR temp_path[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp_path);
    std::wstring user_data = std::wstring(temp_path) + L"wv2_behavior_test_" + std::to_wstring(GetCurrentProcessId());
    std::wstring only = argc > 1 ? argv[1] : L"";

    HRESULT env_hr = E_PENDING;
    CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data.c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2Environment* env) {
                env_hr = hr;
                if (SUCCEEDED(hr) && env) { g_env = env; env->AddRef(); }
                return S_OK;
            }));
    check(wait_until([&]{ return env_hr != E_PENDING; }, 30000) && g_env, L"environment created");
    if (!g_env) { wprintf(L"BEHAVIOR TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures + 1); return 1; }

    struct { const wchar_t* name; void (*fn)(View&); } tests[] = {
        {L"settings", test_settings},
    };
    for (auto& t : tests) {
        if (!only.empty() && only != t.name) continue;
        View v;
        bool ok = create_view(v, t.name);
        check(ok, (std::wstring(L"controller for ") + t.name).c_str());
        if (ok) t.fn(v);
        close_view(v);
        pump_ms(200);
    }

    g_env->Release();
    wprintf(L"BEHAVIOR TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    return g_failures ? 1 : 0;
}
