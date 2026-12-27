// Behaviour tests: documented WebView2 behaviour that applications rely on (settings that
// must take effect, navigation event pairing, deferrals, filters, JSON results, dialogs,
// Close, printing, local file sources). Written linearly: each step pumps messages until
// what it waits for has happened.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <stdio.h>
#include <wchar.h>
#include <math.h>
#include <set>
#include <algorithm>
#include <memory>
#include <string>
#include <map>
#include <vector>
#include <functional>
#include <type_traits>
#include "WebView2.h"
#include "client_area.h"

extern "C" {
__declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
__declspec(dllimport) HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionString(PCWSTR, LPWSTR*);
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
    virtual ~HostObject() {}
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

// A host object whose Make returns a new object, and Kept the same one each time
static LONG g_children_alive;
class ChildObject : public HostObject {
public:
    ChildObject() { InterlockedIncrement(&g_children_alive); }
    ~ChildObject() { InterlockedDecrement(&g_children_alive); }
    // Answer is a method: it cannot be read
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID iid, LCID lcid, WORD flags, DISPPARAMS* params,
                                    VARIANT* result, EXCEPINFO* excep, UINT* err) override {
        if (flags == DISPATCH_PROPERTYGET) return DISP_E_MEMBERNOTFOUND;
        return HostObject::Invoke(id, iid, lcid, flags, params, result, excep, err);
    }
};
class FactoryObject : public HostObject {
public:
    ChildObject* kept = nullptr;
    ~FactoryObject() { if (kept) kept->Release(); }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR* names, UINT count, LCID, DISPID* ids) override {
        if (count != 1 || !names || !names[0]) return E_INVALIDARG;
        if (!wcscmp(names[0], L"Make")) { ids[0] = 2; return S_OK; }
        if (!wcscmp(names[0], L"Kept")) { ids[0] = 3; return S_OK; }
        return DISP_E_UNKNOWNNAME;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD flags, DISPPARAMS*,
                                    VARIANT* result, EXCEPINFO*, UINT*) override {
        if ((id != 2 && id != 3) || flags == DISPATCH_PROPERTYGET) return DISP_E_MEMBERNOTFOUND;
        if (!result) return S_OK;
        VariantInit(result);
        V_VT(result) = VT_DISPATCH;
        if (id == 2) V_DISPATCH(result) = new ChildObject();
        else {
            if (!kept) kept = new ChildObject();
            kept->AddRef();
            V_DISPATCH(result) = kept;
        }
        return S_OK;
    }
};

// A host object that keeps a callback from the page: SetCallback(f), or callback = f
class CallbackHolder : public HostObject {
public:
    IDispatch* callback = nullptr;
    ~CallbackHolder() { if (callback) callback->Release(); }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR* names, UINT count, LCID, DISPID* ids) override {
        if (count != 1 || !names || !names[0]) return E_INVALIDARG;
        if (!wcscmp(names[0], L"SetCallback")) { ids[0] = 2; return S_OK; }
        if (!wcscmp(names[0], L"callback")) { ids[0] = 3; return S_OK; }
        return DISP_E_UNKNOWNNAME;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD flags, DISPPARAMS* params,
                                    VARIANT* result, EXCEPINFO*, UINT*) override {
        if (id != 2 && id != 3) return DISP_E_MEMBERNOTFOUND;
        if (id == 3 && !(flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF))) return DISP_E_MEMBERNOTFOUND;
        if (!params || params->cArgs != 1) return DISP_E_BADPARAMCOUNT;
        VARIANT* arg = &params->rgvarg[0];
        if (V_VT(arg) != VT_DISPATCH || !V_DISPATCH(arg)) return E_INVALIDARG;   // "Value cannot be null"
        if (callback) callback->Release();
        callback = V_DISPATCH(arg);
        callback->AddRef();
        if (result) VariantInit(result);
        return S_OK;
    }
    HRESULT call(const wchar_t* text, int number) {
        if (!callback) return E_POINTER;
        VARIANT args[2];
        VariantInit(&args[0]); V_VT(&args[0]) = VT_I4; V_I4(&args[0]) = number;   // last first
        VariantInit(&args[1]); V_VT(&args[1]) = VT_BSTR; V_BSTR(&args[1]) = SysAllocString(text);
        DISPPARAMS dp = {args, nullptr, 2, 0};
        VARIANT result; VariantInit(&result);
        HRESULT hr = callback->Invoke(DISPID_VALUE, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dp,
                                      &result, nullptr, nullptr);
        VariantClear(&args[1]);
        VariantClear(&result);
        return hr;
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
static int count_message_windows();
static int g_got_focus;    // GotFocus events of all WebViews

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
    RECT rc = client_area(v.hwnd);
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
            auto on_starting = pv->on_starting;  // it may be replaced meanwhile
            if (on_starting) on_starting(args);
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
    v.controller->add_GotFocus(Handler<ICoreWebView2FocusChangedEventHandler>(
        [](ICoreWebView2Controller*, IUnknown*) { g_got_focus++; return S_OK; }), &token);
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


// A WebResourceRequested response with the given body
static ICoreWebView2WebResourceResponse* make_response(int status, const wchar_t* reason, const std::wstring& headers,
                                                       const std::string& body)
{
    IStream* stream = nullptr;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, body.size() ? body.size() : 1);
    if (body.size()) { memcpy(GlobalLock(mem), body.data(), body.size()); GlobalUnlock(mem); }
    CreateStreamOnHGlobal(mem, TRUE, &stream);
    if (stream) { ULARGE_INTEGER sz; sz.QuadPart = body.size(); stream->SetSize(sz); }
    ICoreWebView2WebResourceResponse* response = nullptr;
    g_env->CreateWebResourceResponse(body.empty() ? nullptr : stream, status, reason, headers.c_str(), &response);
    if (stream) stream->Release();
    return response;
}

static std::wstring request_uri(ICoreWebView2WebResourceRequestedEventArgs* args)
{
    ICoreWebView2WebResourceRequest* request = nullptr;
    LPWSTR uri = nullptr;
    if (SUCCEEDED(args->get_Request(&request)) && request) { request->get_Uri(&uri); request->Release(); }
    return take_str(uri);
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
    // the setting is there before the page is, however fast that comes
    int wrong = 0;
    for (int i = 0; i < 40; i++) {
        v.settings->put_IsScriptEnabled(i % 2);
        navigate_to_string(v, page);
        if (exec(v, L"document.title") != (i % 2 ? L"\"script ran\"" : L"\"start\"")) wrong++;
    }
    check(wrong == 0, L"IsScriptEnabled: turned on and off 40 times", std::to_wstring(wrong) + L" wrong");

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
// B2, B4: every navigation gets its NavigationCompleted, with its own NavigationId

static void test_navigation(View& v)
{
    wprintf(L"== navigation ==\n");
    EventRegistrationToken token;
    ICoreWebView2Deferral* held = nullptr;   // a response the test keeps waiting
    ICoreWebView2WebResourceRequestedEventArgs* held_args = nullptr;
    v.webview->AddWebResourceRequestedFilter(L"https://nav.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            std::wstring uri = request_uri(args);
            wprintf(L"  WebResourceRequested %ls\n", uri.c_str());
            ICoreWebView2WebResourceResponse* response = nullptr;
            if (uri.find(L"/slow") != std::wstring::npos) {
                if (!held && SUCCEEDED(args->GetDeferral(&held))) { held_args = args; args->AddRef(); }
                return S_OK;
            }
            if (uri.find(L"/redirect") != std::wstring::npos)
                response = make_response(302, L"Found", L"Location: https://nav.test/target\r\n", "");
            else
                response = make_response(200, L"OK", L"Content-Type: text/html\r\n",
                                         "<html><body>nav test page</body></html>");
            args->put_Response(response);
            response->Release();
            return S_OK;
        }), &token);

    // a navigation the application cancels
    check(navigate(v, L"https://nav.test/first"), L"navigation completes");
    v.on_starting = [](ICoreWebView2NavigationStartingEventArgs* args) {
        LPWSTR uri = nullptr; args->get_Uri(&uri);
        if (take_str(uri).find(L"cancel-me") != std::wstring::npos) args->put_Cancel(TRUE);
    };
    size_t n = v.navs.size();
    check(navigate(v, L"https://nav.test/cancel-me", 5000), L"cancelled navigation: NavigationCompleted is raised");
    if (v.navs.size() > n) {
        NavRecord& r = v.navs[n];
        check(r.completed && !r.success && r.status == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED,
              L"cancelled navigation: IsSuccess FALSE, OPERATION_CANCELED, same NavigationId");
    } else check(false, L"cancelled navigation: NavigationStarting raised");
    v.on_starting = nullptr;

    // a navigation replaced by another before it got its response
    n = v.navs.size();
    size_t done = v.completed_count();
    v.webview->Navigate(L"https://nav.test/slow");
    wait_until([&]{ return held != nullptr; }, 10000);
    check(held != nullptr, L"replaced navigation: the slow response is pending");
    v.webview->Navigate(L"https://nav.test/second");
    wait_until([&]{ return v.completed_count() >= done + 2; }, 10000);
    if (v.navs.size() >= n + 2) {
        NavRecord &a = v.navs[n], &b = v.navs[n + 1];
        check(a.id != b.id, L"replaced navigation: two NavigationIds");
        check(a.completed && !a.success, L"replaced navigation: the first gets NavigationCompleted with IsSuccess FALSE");
        check(b.completed && b.success, L"replaced navigation: the second completes");
    } else check(false, L"replaced navigation: two NavigationStarting events");
    if (held) {
        ICoreWebView2WebResourceResponse* response = make_response(200, L"OK", L"Content-Type: text/html\r\n", "late");
        held_args->put_Response(response);
        response->Release();
        held->Complete();
        held->Release(); held = nullptr;
        held_args->Release(); held_args = nullptr;
    }
    pump_ms(300);

    // Stop() while a navigation is waiting for its response
    n = v.navs.size();
    v.webview->Navigate(L"https://nav.test/slow-stop");
    wait_until([&]{ return held != nullptr; }, 10000);
    v.webview->Stop();
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 5000);
    check(v.navs.size() > n && v.navs[n].completed && !v.navs[n].success,
          L"Stop(): the stopped navigation gets NavigationCompleted with IsSuccess FALSE");
    if (held) {
        held->Complete();
        held->Release(); held = nullptr;
        held_args->Release(); held_args = nullptr;
    }
    pump_ms(300);

    // a redirect keeps the NavigationId
    n = v.navs.size();
    size_t starting = 0;
    v.on_starting = [&](ICoreWebView2NavigationStartingEventArgs*) { starting++; };
    check(navigate(v, L"https://nav.test/redirect"), L"redirect: navigation completes");
    v.on_starting = nullptr;
    check(starting == 2, L"redirect: NavigationStarting raised for the request and the redirect",
          std::to_wstring(starting));
    check(v.navs.size() == n + 1 && v.navs[n].completed && v.navs[n].success,
          L"redirect: one NavigationId, completed once");
    std::wstring source;
    { LPWSTR s = nullptr; v.webview->get_Source(&s); source = take_str(s); }
    check(source == L"https://nav.test/target", L"redirect: Source is the target", source);

    // a NavigationStarting handler that takes longer than 10 seconds (a dialog) still decides
    n = v.navs.size();
    v.on_starting = [](ICoreWebView2NavigationStartingEventArgs* args) {
        LPWSTR uri = nullptr; args->get_Uri(&uri);
        if (take_str(uri).find(L"slow-handler") == std::wstring::npos) return;
        pump_ms(11000);
        args->put_Cancel(TRUE);
    };
    v.webview->Navigate(L"https://nav.test/slow-handler");
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 20000);
    v.on_starting = nullptr;
    check(v.navs.size() > n && v.navs[n].completed && !v.navs[n].success,
          L"slow NavigationStarting handler: its Cancel is honoured");
    { LPWSTR s = nullptr; v.webview->get_Source(&s); source = take_str(s); }
    check(source == L"https://nav.test/target", L"slow NavigationStarting handler: the page stays", source);
    v.webview->remove_WebResourceRequested(token);
}

// Serve a small HTML page for every https://nav.test/ address
static EventRegistrationToken serve_pages(View& v)
{
    EventRegistrationToken token;
    v.webview->AddWebResourceRequestedFilter(L"https://nav.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            ICoreWebView2WebResourceResponse* response = make_response(200, L"OK", L"Content-Type: text/html\r\n",
                "<html><head><title>served</title></head><body>served page</body></html>");
            args->put_Response(response);
            response->Release();
            return S_OK;
        }), &token);
    return token;
}

// ---------------------------------------------------------------------------
// B3: NewWindowRequested with a deferral, the documented way to give the page a new WebView

static void test_new_window(View& v)
{
    wprintf(L"== new window ==\n");
    serve_pages(v);
    check(navigate(v, L"https://nav.test/opener"), L"opener page loads");
    ICoreWebView2NewWindowRequestedEventArgs* pending = nullptr;
    ICoreWebView2Deferral* deferral = nullptr;
    EventRegistrationToken token;
    v.webview->add_NewWindowRequested(Handler<ICoreWebView2NewWindowRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
            LPWSTR uri = nullptr; args->get_Uri(&uri);
            wprintf(L"  NewWindowRequested %ls\n", take_str(uri).c_str());
            if (SUCCEEDED(args->GetDeferral(&deferral))) { pending = args; args->AddRef(); }
            return S_OK;
        }), &token);
    // with a user gesture, as a click would give it
    v.webview->CallDevToolsProtocolMethod(L"Runtime.evaluate",
        L"{\"expression\":\"window.__opened = window.open('https://nav.test/popup', '_blank'); 'opened'\","
        L"\"userGesture\":true}", Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [](HRESULT, LPCWSTR) { return S_OK; }));
    check(wait_until([&]{ return pending != nullptr; }, 5000), L"NewWindowRequested raised, deferral taken");
    if (!pending) return;

    // while the application holds the deferral, the browser keeps working
    ULONGLONG t0 = GetTickCount64();
    std::wstring r = exec(v, L"6 * 7", 4000);
    check(r == L"42" && GetTickCount64() - t0 < 3000, L"deferral held: the opener page still answers", r);

    // create the new WebView meanwhile, then give it to the page
    View w;
    t0 = GetTickCount64();
    bool created = create_view(w, L"new window");
    check(created && GetTickCount64() - t0 < 8000, L"deferral held: a new WebView can be created");
    if (created) {
        serve_pages(w);
        check(SUCCEEDED(pending->put_NewWindow(w.webview)), L"put_NewWindow");
        pending->put_Handled(TRUE);
    }
    deferral->Complete();
    deferral->Release();
    pending->Release();
    if (created) {
        check(wait_until([&]{ return w.completed_count() > 0; }, 8000), L"the new WebView loads the page");
        LPWSTR src = nullptr; w.webview->get_Source(&src);
        std::wstring source = take_str(src);
        check(source == L"https://nav.test/popup", L"the new WebView shows the requested address", source);
    }
    v.webview->remove_NewWindowRequested(token);
    close_view(w);
}

// ---------------------------------------------------------------------------
// What a page and an application do to the history and the window; each value as Edge has it

static void test_history_and_close(View&)
{
    wprintf(L"== history, close, popups by script, addresses ==\n");
    View w;
    if (!create_view(w, L"history")) { check(false, L"history: a WebView"); return; }
    serve_pages(w);
    auto back = [&] { BOOL b = FALSE; w.webview->get_CanGoBack(&b); return b != FALSE; };
    auto forward = [&] { BOOL b = FALSE; w.webview->get_CanGoForward(&b); return b != FALSE; };
    auto source = [&] { LPWSTR u = nullptr; w.webview->get_Source(&u); return take_str(u); };
    int close_asked = 0, windows = 0;
    EventRegistrationToken close_token, window_token;
    w.webview->add_WindowCloseRequested(Handler<ICoreWebView2WindowCloseRequestedEventHandler>(
        [&](ICoreWebView2*, IUnknown*) { close_asked++; return S_OK; }), &close_token);
    w.webview->add_NewWindowRequested(Handler<ICoreWebView2NewWindowRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
            windows++; args->put_Handled(TRUE); return S_OK;
        }), &window_token);

    check(navigate(w, L"https://nav.test/one"), L"history: the first page loads");
    wait_until([&]{ return !back(); }, 1000);
    check(!back() && !forward(), L"history: nothing before the first page");

    exec(w, L"close(); 1", 4000);
    check(wait_until([&]{ return close_asked == 1; }, 3000), L"close: WindowCloseRequested for the only page");
    check(exec(w, L"6 * 7", 4000) == L"42", L"close: the page is still there");
    check(navigate(w, L"https://nav.test/two"), L"close: the WebView still navigates");
    check(wait_until([&]{ return back(); }, 2000), L"history: back to the first page is possible");
    close_asked = 0;
    exec(w, L"close(); 1", 4000);
    wait_until([&]{ return close_asked != 0; }, 700);
    check(close_asked == 0, L"close: not asked for by a page with a history");
    check(navigate(w, L"https://nav.test/three"), L"close: and the WebView still navigates");

    exec(w, L"history.pushState({}, '', '/pushed'); 1", 4000);
    check(wait_until([&]{ return source() == L"https://nav.test/pushed"; }, 3000), L"history: pushState", source());
    w.webview->GoBack();
    check(wait_until([&]{ return source() == L"https://nav.test/three"; }, 3000),
          L"history: GoBack goes back in the page, without a click in it", source());
    check(wait_until([&]{ return forward(); }, 2000), L"history: and forward is possible");
    w.webview->GoForward();
    check(wait_until([&]{ return source() == L"https://nav.test/pushed"; }, 3000), L"history: GoForward", source());
    w.webview->GoBack();
    w.webview->GoBack();
    check(wait_until([&]{ return source() == L"https://nav.test/two"; }, 3000), L"history: GoBack twice at once", source());
    w.webview->GoBack();
    w.webview->Navigate(L"https://nav.test/after-back");
    check(wait_until([&]{ return source() == L"https://nav.test/after-back"; }, 3000), L"history: Navigate right after GoBack", source());
    pump_ms(700);
    check(source() == L"https://nav.test/after-back", L"history: and it stays there", source());

    exec(w, L"window.open('https://nav.test/popup'); 1", 4000);
    check(wait_until([&]{ return windows == 1; }, 3000), L"popup: NewWindowRequested without a click");

    struct { const wchar_t* uri; HRESULT hr; } uris[] = {
        {L"", E_INVALIDARG}, {L"not a uri", E_INVALIDARG}, {L"example.com", E_INVALIDARG}, {L"/x.html", E_INVALIDARG},
        {L"?q", E_INVALIDARG}, {L"#x", E_INVALIDARG}, {L":x", E_INVALIDARG}, {L"1a:b", E_INVALIDARG},
        {L"127.0.0.1:80/x", E_INVALIDARG}, {L"http:", E_INVALIDARG}, {L"http://", E_INVALIDARG},
        {L"http:///", E_INVALIDARG}, {L"http://[bad/", E_INVALIDARG}, {L"http://nav.test:99999/", E_INVALIDARG},
        {L" https://nav.test/spaces ", S_OK}, {L"HTTPS://nav.test/upper", S_OK}, {L"https:nav.test/short", S_OK},
        {L"https:\\\\nav.test\\slashes", S_OK}, {L"about:blank", S_OK}, {L"data:,x", S_OK},
        {L"https://user:pw@nav.test:443/", S_OK}, {L"http://[::1]:9/", S_OK},
    };
    for (auto& u : uris)
    {
        HRESULT hr = w.webview->Navigate(u.uri);
        wchar_t got[32]; swprintf(got, 32, L"%08lx", hr);
        check(hr == u.hr, (std::wstring(L"address: \"") + u.uri + L"\"").c_str(), got);
    }
    w.webview->Stop();
    pump_ms(1500);   // until these have ended
    navigate(w, L"https://nav.test/before-file");
    wchar_t temp[MAX_PATH], path[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    swprintf(path, MAX_PATH, L"%lswv2 a#b%%20c.html", temp);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD n; WriteFile(f, "<title>by path</title>", 22, &n, nullptr); CloseHandle(f);
    check(navigate(w, path), L"address: the path of a file", path);
    check(exec(w, L"document.title", 4000) == L"\"by path\"", L"address: the file is shown");
    std::wstring s = source();
    check(s.rfind(L"file:///C:/", 0) == 0 && s.find(L"wv2%20a%23b%2520c.html") != std::wstring::npos,
          L"address: Source of the file", s);
    DeleteFileW(path);
    close_view(w);

    // a page that is the first one and makes entries itself, as an application of one page does
    View app;
    if (!create_view(app, L"history of the first page")) return;
    serve_pages(app);
    auto can = [&](bool forward) {
        BOOL b = FALSE;
        if (forward) app.webview->get_CanGoForward(&b); else app.webview->get_CanGoBack(&b);
        return b != FALSE;
    };
    auto at = [&] { LPWSTR u = nullptr; app.webview->get_Source(&u); return take_str(u); };
    int asked = 0;
    EventRegistrationToken token;
    app.webview->add_WindowCloseRequested(Handler<ICoreWebView2WindowCloseRequestedEventHandler>(
        [&](ICoreWebView2*, IUnknown*) { asked++; return S_OK; }), &token);
    check(navigate(app, L"https://nav.test/app"), L"history: a first page of its own");
    exec(app, L"history.pushState({}, '', '/app/2'); close(); 1", 4000);
    check(wait_until([&]{ return can(false); }, 2000), L"history: back is possible after pushState in the first page");
    pump_ms(500);
    check(asked == 0, L"close: not asked for right after pushState");
    app.webview->GoBack();
    app.webview->GoBack();
    check(wait_until([&]{ return at() == L"https://nav.test/app"; }, 3000), L"history: back as far as there is", at());
    check(wait_until([&]{ return !can(false) && can(true); }, 2000), L"history: only forward from there");
    exec(app, L"location.hash = '#x'; 1", 4000);
    check(wait_until([&]{ return can(false) && !can(true); }, 2000), L"history: back is possible after a fragment");
    // what the application hears of it, in order
    static std::wstring heard;
    static bool refuse;
    heard.clear(); refuse = false;
    EventRegistrationToken t1, t2;
    app.webview->add_NavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            heard += L"S"; if (refuse) args->put_Cancel(TRUE); return S_OK;
        }), &t1);
    app.webview->add_HistoryChanged(Handler<ICoreWebView2HistoryChangedEventHandler>(
        [&](ICoreWebView2*, IUnknown*) { heard += L"H"; return S_OK; }), &t2);
    navigate(app, L"https://nav.test/other");
    navigate(app, L"https://nav.test/last");
    heard.clear();
    app.webview->GoBack();
    wait_until([&]{ return at() == L"https://nav.test/other"; }, 3000);
    pump_ms(700);
    check(heard == L"SH", L"history: HistoryChanged after NavigationStarting of GoBack", heard);
    heard.clear(); refuse = true;
    app.webview->GoBack();
    pump_ms(1500);
    check(heard == L"S" && at() == L"https://nav.test/other", L"history: none for a GoBack that is cancelled", heard);
    close_view(app);

    View e;
    if (!create_view(e, L"history of an error page")) return;
    navigate(e, L"http://127.0.0.1:9/", 8000);
    pump_ms(700);
    BOOL b = TRUE;
    e.webview->get_CanGoBack(&b);
    check(!b, L"history: nothing before a first page that failed");
    close_view(e);
}

// ---------------------------------------------------------------------------
// B5: WebResourceRequested filters: the resource context, '?', escapes, fragments

static void test_resource_filters(View& v)
{
    wprintf(L"== resource filters ==\n");
    struct Seen { std::wstring uri; COREWEBVIEW2_WEB_RESOURCE_CONTEXT context; };
    std::vector<Seen> seen;
    EventRegistrationToken token;
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            Seen s;
            s.uri = request_uri(args);
            args->get_ResourceContext(&s.context);
            wprintf(L"  WebResourceRequested %ls context=%d\n", s.uri.c_str(), (int)s.context);
            seen.push_back(s);
            ICoreWebView2WebResourceResponse* response = nullptr;
            if (s.context == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE)
                response = make_response(403, L"Blocked", L"", "");
            else if (s.uri.find(L".js") != std::wstring::npos)
                response = make_response(200, L"OK", L"Content-Type: text/javascript\r\n", "window.scriptRan = true;");
            else if (s.uri.find(L"/page") != std::wstring::npos)
                response = make_response(200, L"OK", L"Content-Type: text/html\r\n",
                    "<html><head><script src='https://res.test/app.js'></script></head><body>"
                    "<img id='i' src='https://res.test/pic.png' onload='window.img=\"loaded\"'"
                    " onerror='window.img=\"error\"'></body></html>");
            else
                response = make_response(200, L"OK",
                    L"Content-Type: text/plain\r\nAccess-Control-Allow-Origin: *\r\n", "served");
            args->put_Response(response);
            response->Release();
            return S_OK;
        }), &token);
    auto count = [&](const wchar_t* part, COREWEBVIEW2_WEB_RESOURCE_CONTEXT context) {
        int n = 0;
        for (auto& s : seen) if (s.uri.find(part) != std::wstring::npos && s.context == context) n++;
        return n;
    };

    // the documented way to block images: the page and its script must still load
    v.webview->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE);
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/page*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT);
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/*.js", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_SCRIPT);
    check(navigate(v, L"https://res.test/page.html"), L"filters: page loads");
    check(count(L"/page.html", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT) == 1,
          L"filters: the document is reported once, with the DOCUMENT context");
    check(count(L"/app.js", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_SCRIPT) == 1,
          L"filters: the script is reported with the SCRIPT context");
    std::wstring r = exec_async(v, L"(function w() { if (window.img) window.__r = window.img; else setTimeout(w, 50); })();");
    check(r == L"\"error\"", L"filters: the IMAGE filter blocks the image", r);
    check(count(L"/pic.png", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE) == 1, L"filters: the image is reported as IMAGE");
    check(exec(v, L"window.scriptRan === true") == L"true", L"filters: the IMAGE filter leaves scripts alone");

    // a filter of another context does not take the request
    seen.clear();
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/only-images/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE);
    r = exec_async(v, L"fetch('https://res.test/only-images/x.txt').then((x) => x.text())"
                      L".then((t) => window.__r = t, () => window.__r = 'failed');");
    check(r == L"\"failed\"" && seen.empty(), L"filters: an XHR/fetch request is not taken by an IMAGE filter", r);

    // '?' matches one character, '\*' is a literal '*'
    seen.clear();
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/data?.txt", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/lit\\*.txt", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    auto fetch = [&](const wchar_t* url) {
        return exec_async(v, std::wstring(L"fetch('") + url + L"').then((x) => x.text())"
                             L".then((t) => window.__r = t, () => window.__r = 'failed');");
    };
    check(fetch(L"https://res.test/data1.txt") == L"\"served\"", L"filters: '?' matches one character");
    check(fetch(L"https://res.test/data12.txt") == L"\"failed\"", L"filters: '?' does not match two characters");
    check(fetch(L"https://res.test/lit*.txt") == L"\"served\"", L"filters: '\\*' matches a '*'");
    check(fetch(L"https://res.test/litx.txt") == L"\"failed\"", L"filters: '\\*' matches only a '*'");

    // the fragment is not part of the address matched
    v.webview->AddWebResourceRequestedFilter(L"https://res.test/frag.html", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT);
    seen.clear();
    check(navigate(v, L"https://res.test/frag.html#part"), L"filters: page with a fragment loads");
    check(count(L"/frag.html", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT) == 1,
          L"filters: an exact filter matches an address with a fragment");

    // removing a filter takes its context into account
    check(SUCCEEDED(v.webview->RemoveWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE)),
          L"filters: RemoveWebResourceRequestedFilter");
    check(v.webview->RemoveWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_IMAGE) ==
          HRESULT_FROM_WIN32(ERROR_NOT_FOUND), L"filters: removing it again fails");
    v.webview->remove_WebResourceRequested(token);
}

// ---------------------------------------------------------------------------
// B6: ExecuteScript results and WebMessageAsJson are the JSON the page's value gives

static void test_json(View& v)
{
    wprintf(L"== JSON ==\n");
    check(navigate_to_string(v, L"<html><body>json</body></html>"), L"JSON: page loads");
    struct { const wchar_t* script; const wchar_t* json; } cases[] = {
        {L"1734567890123", L"1734567890123"},
        {L"3000000000", L"3000000000"},
        {L"42", L"42"},
        {L"1.5", L"1.5"},
        {L"-0.25", L"-0.25"},
        {L"({b: 1, a: 2, c: {z: 1, y: [3, 2, 1]}})", L"{\"b\":1,\"a\":2,\"c\":{\"z\":1,\"y\":[3,2,1]}}"},
        {L"'<div>'", L"\"<div>\""},
        {L"'quote \" and \\\\ backslash'", L"\"quote \\\" and \\\\ backslash\""},
        {L"[1, 'two', null, true]", L"[1,\"two\",null,true]"},
        {L"undefined", L"null"},
    };
    for (auto& c : cases) {
        std::wstring r = exec(v, c.script);
        check(r == c.json, (std::wstring(L"ExecuteScript ") + c.script).c_str(), L"got " + r);
    }
    size_t before = v.messages.size();
    exec(v, L"chrome.webview.postMessage({id: 3000000000, time: 1734567890123, b: 1, a: [1, 2], s: '<b>'})");
    check(wait_until([&]{ return v.messages.size() > before; }, 5000), L"WebMessageReceived");
    if (v.messages.size() > before) {
        std::wstring json = v.messages[before];
        check(json == L"{\"id\":3000000000,\"time\":1734567890123,\"b\":1,\"a\":[1,2],\"s\":\"<b>\"}",
              L"WebMessageAsJson is the page's JSON", json);
    }
}

// ---------------------------------------------------------------------------
// JSON from the application is checked before the page runs it; host object arguments from
// the page are limited in depth and number

static void test_json_limits(View& v)
{
    wprintf(L"== JSON limits ==\n");
    check(navigate_to_string(v, L"<html><body>json limits</body></html>"), L"JSON limits: page loads");
    const wchar_t* bad[] = {L"{bad", L"1); document.title = 'ran'; (1", L"[1,]", L"'single'", L"", L"{\"a\":1} x"};
    for (auto json : bad)
        check(v.webview->PostWebMessageAsJson(json) == E_INVALIDARG,
              (std::wstring(L"PostWebMessageAsJson refuses ") + json).c_str());
    check(exec(v, L"document.title") != L"\"ran\"", L"PostWebMessageAsJson: refused JSON does not run");
    check(SUCCEEDED(v.webview->PostWebMessageAsJson(L" [1, {\"a\": \"\\u00e9\", \"b\": -1.5e3}, null, true] ")),
          L"PostWebMessageAsJson takes valid JSON");

    HostObject* obj = new HostObject();
    VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = obj;
    v.webview->AddHostObjectToScript(L"limits", &var);
    check(navigate_to_string(v, L"<html><body>host object limits</body></html>"), L"JSON limits: host object page loads");
    auto call = [&](const std::wstring& args) {
        return exec_async(v, L"chrome.webview.hostObjects.limits.Answer(" + args + L").then("
                             L"(x) => window.__r = 'answered ' + x, (e) => window.__r = 'rejected');");
    };
    std::wstring r = call(L"JSON.parse('['.repeat(50) + ']'.repeat(50))");
    check(r == L"\"answered 42\"", L"host objects: an argument nested 50 deep is passed", r);
    int calls = obj->calls;
    r = call(L"JSON.parse('['.repeat(150) + ']'.repeat(150))");
    check(r == L"\"rejected\"" && obj->calls == calls, L"host objects: an argument nested 150 deep is refused", r);
    r = call(L"...Array(17).fill(1)");
    check(r == L"\"rejected\"" && obj->calls == calls, L"host objects: more than 16 arguments are refused", r);
    r = call(L"...Array(16).fill(1)");
    check(r == L"\"answered 42\"", L"host objects: 16 arguments are passed", r);
    // the synchronous proxy sends what the page's JSON.stringify gives; text that is not JSON
    // must be refused, not loop the application's thread
    calls = obj->calls;
    r = exec(v, L"(() => { const s = JSON.stringify; JSON.stringify = () => '[[}]';"
                L" try { chrome.webview.hostObjects.sync.limits.Answer = 1; return 'answered'; }"
                L" catch (e) { return 'threw ' + e.message; } finally { JSON.stringify = s; } })()");
    check(r.rfind(L"\"threw", 0) == 0 && obj->calls == calls, L"host objects: arguments that are not JSON are refused",
          r + L" calls " + std::to_wstring(obj->calls - calls));
    v.webview->RemoveHostObjectFromScript(L"limits");
    obj->Release();
}

// The .NET library gives the WebView an object that tells which members are methods: reading one of a .NET
// object would call it

static const GUID IID_HostObjectHelper = {0x1656d586, 0xe714, 0x4092, {0x9c, 0x76, 0x01, 0x46, 0x47, 0x94, 0x0e, 0xff}};
static const GUID IID_WebViewPartial = {0x2c94dd56, 0xe252, 0x40a1, {0xba, 0x7e, 0xb1, 0x94, 0x17, 0xb2, 0x6a, 0x60}};
struct HostObjectHelper : IUnknown {
    LONG ref = 1;
    IDispatch* object = nullptr;
    int asked = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (!IsEqualIID(iid, IID_IUnknown) && !IsEqualIID(iid, IID_HostObjectHelper)) return E_NOINTERFACE;
        *out = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override { return --ref; }
    virtual HRESULT STDMETHODCALLTYPE IsMethodMember(VARIANT* var, LPCWSTR name, BOOL* method) {
        asked++;
        *method = V_VT(var) == VT_DISPATCH && V_DISPATCH(var) == object && !wcscmp(name, L"Answer");
        return S_OK;
    }
};
struct WebViewPartial : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE AddHostObjectHelper(IUnknown* helper) = 0;
};

static void test_method_members(View& v)
{
    wprintf(L"== method members ==\n");
    HostObject* method = new HostObject(), *property = new HostObject();
    HostObjectHelper helper;
    helper.object = method;
    WebViewPartial* partial = nullptr;
    v.webview->QueryInterface(IID_WebViewPartial, (void**)&partial);
    check(partial && partial->AddHostObjectHelper(&helper) == S_OK, L"method members: the WebView takes a helper");
    for (auto o : {std::make_pair(L"withmethod", method), std::make_pair(L"withproperty", property)}) {
        VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = o.second;
        v.webview->AddHostObjectToScript(o.first, &var);
    }
    navigate_to_string(v, L"<p>method members");
    std::wstring r = exec_async(v, L"(async () => { const h = chrome.webview.hostObjects;"
                                   L" window.__r = typeof await h.withmethod.Answer + ' ' + typeof h.sync.withmethod.Answer; })()");
    check(r == L"\"function function\"", L"method members: the page gets a function", r);
    check(!method->calls && helper.asked, L"method members: reading a method does not call it", std::to_wstring(method->calls));
    r = exec_async(v, L"(async () => { const h = chrome.webview.hostObjects; const f = await h.withmethod.Answer;"
                      L" window.__r = [await f(), await h.withmethod.Answer(), h.sync.withmethod.Answer(),"
                      L" await h.withproperty.Answer, h.sync.withproperty.Answer].join(); })()");
    check(r == L"\"42,42,42,42,42\"" && method->calls == 3, L"method members: calls and properties work",
          r + L" calls " + std::to_wstring(method->calls));
    v.webview->RemoveHostObjectFromScript(L"withmethod");
    v.webview->RemoveHostObjectFromScript(L"withproperty");
    method->Release(); property->Release();
    pump_ms(200);
    static HostObjectHelper last[4];   // the WebView keeps the last ones only
    if (partial) for (auto& h : last) partial->AddHostObjectHelper(&h);
    check(helper.ref == 1, L"method members: the first helper is let go", std::to_wstring(helper.ref));
    if (partial) partial->Release();
}

// A method with a Task goes on after it has returned: the .NET library tells so, and calls back with the result

static const GUID IID_HostObjectHelper2 = {0xa791a659, 0x3ad9, 0x41c3, {0x9c, 0x7e, 0x76, 0x8f, 0xcc, 0x23, 0x36, 0x66}};
static const GUID IID_MethodContinuation = {0xff1bbf9a, 0x37e0, 0x45f8, {0x88, 0xc5, 0x9d, 0xf6, 0xb5, 0xdd, 0x5f, 0x4c}};
struct MethodContinuation : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke(HRESULT error, VARIANT* result) = 0;
};
struct TaskHelper : HostObjectHelper {
    struct Second : IUnknown {
        TaskHelper* owner;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override { return owner->QueryInterface(iid, out); }
        ULONG STDMETHODCALLTYPE AddRef() override { return owner->AddRef(); }
        ULONG STDMETHODCALLTYPE Release() override { return owner->Release(); }
        virtual HRESULT STDMETHODCALLTYPE IsAsyncMethod(VARIANT* var, LPCWSTR name, INT, BOOL* async) {
            // .NET's fails for what is no method with so many arguments
            if (V_DISPATCH(var) != owner->object || wcscmp(name, L"Answer")) return DISP_E_MEMBERNOTFOUND;
            *async = TRUE;
            return S_OK;
        }
        virtual HRESULT STDMETHODCALLTYPE SetAsyncMethodContinuation(VARIANT*, LPCWSTR, INT count, VARIANT* result,
                                                                     MethodContinuation* c) {
            owner->started++; owner->count = count;
            owner->token = V_VT(result) == VT_I4 ? V_I4(result) : 0;
            if (owner->refuses) return E_POINTER;
            c->AddRef();
            if (owner->at_once) { VARIANT v; V_VT(&v) = VT_I4; V_I4(&v) = 5; c->Invoke(S_OK, &v); c->Release(); }
            else owner->running.push_back(c);
            return S_OK;
        }
    } second;
    std::vector<MethodContinuation*> running;
    int started = 0, count = 0, token = 0;
    bool at_once = false, refuses = false;
    TaskHelper() { second.owner = this; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!IsEqualIID(iid, IID_HostObjectHelper2)) return HostObjectHelper::QueryInterface(iid, out);
        *out = &second; AddRef(); return S_OK;
    }
};

struct VersionOptions : ICoreWebView2EnvironmentOptions {
    LONG ref = 1;
    const wchar_t* version;
    VersionOptions(const wchar_t* v) : version(v) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        *out = nullptr;
        if (!IsEqualIID(iid, IID_IUnknown) && !IsEqualIID(iid, IID_ICoreWebView2EnvironmentOptions)) return E_NOINTERFACE;
        *out = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
    ULONG STDMETHODCALLTYPE Release() override { return --ref; }
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* v) override { *v = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* v) override { *v = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* v) override {
        *v = (LPWSTR)CoTaskMemAlloc((wcslen(version) + 1) * sizeof(WCHAR)); wcscpy(*v, version); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* v) override { *v = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return S_OK; }
};

// a view of an environment made by the library of a version
static bool create_view_of(View& w, const wchar_t* version, const wchar_t* title)
{
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring folder = std::wstring(temp) + L"wv2_behavior_of_" + version + L"_" + std::to_wstring(GetCurrentProcessId());
    VersionOptions options(version);
    ICoreWebView2Environment *env = nullptr, *saved = g_env;
    CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), &options,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([&](HRESULT hr, ICoreWebView2Environment* e) {
            if (SUCCEEDED(hr) && e) { env = e; env->AddRef(); }
            return S_OK; }));
    if (!wait_until([&]{ return env != nullptr; }, 30000)) return false;
    g_env = env;
    bool ok = create_view(w, title);
    g_env = saved;
    env->Release();
    return ok;
}

static void test_running_methods(View& v)
{
    wprintf(L"== running methods ==\n");
    HostObject* object = new HostObject();
    static TaskHelper helper;
    helper.object = object;
    View w;
    // the .NET library before SDK 1.0.4402 may end the application, when a Task fails: it is not asked to wait
    for (const wchar_t* version : {L"124.0.2478.35", L"158.0.4401.99", L"", L"159.0.4402.50"}) {
        View x;
        TaskHelper old;
        old.object = object;
        old.at_once = true;
        std::wstring name = std::wstring(L"running methods, library ") + (*version ? version : L"unknown");
        if (!create_view_of(x, version, name.c_str())) { check(false, (name + L": a WebView").c_str()); return; }
        WebViewPartial* p = nullptr;
        x.webview->QueryInterface(IID_WebViewPartial, (void**)&p);
        if (p) { p->AddHostObjectHelper(&old); p->Release(); }
        VARIANT o; V_VT(&o) = VT_DISPATCH; V_DISPATCH(&o) = object;
        x.webview->AddHostObjectToScript(L"task", &o);
        navigate_to_string(x, L"<p>x</p>");
        std::wstring r = exec_async(x, L"chrome.webview.hostObjects.task.Answer().then((r) => window.__r = r)");
        bool waits = !wcscmp(version, L"159.0.4402.50");
        check(old.started == (waits ? 1 : 0) && r == (waits ? L"5" : L"42"), (name + (waits ? L": waits" : L": does not wait")).c_str(),
              std::to_wstring(old.started) + L" " + r);
        close_view(x);
    }
    if (!create_view_of(w, L"159.0.4402.50", L"running methods")) { check(false, L"running methods: a WebView"); return; }
    WebViewPartial* partial = nullptr;
    w.webview->QueryInterface(IID_WebViewPartial, (void**)&partial);
    if (!partial) { check(false, L"running methods: the WebView takes a helper"); close_view(w); return; }
    partial->AddHostObjectHelper(&helper);
    partial->Release();
    VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = object;
    w.webview->AddHostObjectToScript(L"task", &var);
    navigate_to_string(w, L"<script>window.got = [];"
        L"function start(name, ...a) { chrome.webview.hostObjects.task.Answer(...a).then((x) => got.push(name + ' ' + x), (e) => got.push(name + ' threw ' + e.message)); }</script>");
    auto got = [&] { return exec(w, L"got.splice(0).join()"); };
    auto start = [&](const wchar_t* js) { size_t n = helper.running.size(); exec(w, js); wait_until([&]{ return helper.running.size() > n; }, 5000); pump_ms(200); };
    auto end = [&](HRESULT hr, VARIANT* value) {
        MethodContinuation* c = helper.running.front(); helper.running.erase(helper.running.begin());
        c->Invoke(hr, value); c->Release(); pump_ms(300);
    };
    VARIANT text; V_VT(&text) = VT_BSTR; V_BSTR(&text) = SysAllocString(L"late");

    start(L"start('one', 1, 2); 1");
    std::wstring r = got();
    check(helper.started == 1 && helper.count == 2 && helper.token == 42 && r == L"\"\"",
          L"running methods: the page waits for the end", r);
    end(S_OK, &text); r = got();
    check(r == L"\"one late\"", L"running methods: and gets the result", r);

    start(L"start('a'); 1"); start(L"start('b'); 1");
    std::swap(helper.running[0], helper.running[1]);
    end(S_OK, &text); end(S_OK, nullptr); r = got();
    check(r == L"\"b late,a null\"" || r == L"\"b late,a \"", L"running methods: two, the second ends first", r);

    start(L"start('bad'); 1"); end(E_ACCESSDENIED, nullptr); r = got();
    check(r.rfind(L"\"bad threw ", 0) == 0, L"running methods: one that fails", r);
    start(L"start('bad'); 1"); end(E_FAIL, &text); r = got();
    check(r == L"\"bad threw late\"", L"running methods: and says why", r);

    // the library of SDK 1.0.2478 has no answer for a Task without a result, or one that failed
    helper.refuses = true;
    exec(w, L"start('old'); 1"); pump_ms(500); r = got();
    check(r == L"\"old 42\"", L"running methods: the library fails: what the method returned", r);
    helper.refuses = false;
    start(L"start('lost'); 1");
    helper.running.front()->Release(); helper.running.clear();
    pump_ms(500); r = got();
    check(r.rfind(L"\"lost threw ", 0) == 0, L"running methods: the library forgets it: an error", r);

    start(L"start('thread'); 1");
    MethodContinuation* c = helper.running.front(); helper.running.clear();
    IUnknown* marshal = nullptr;
    check(c->QueryInterface(IID_IAgileObject, (void**)&marshal) == S_OK, L"running methods: may end on any thread");
    if (marshal) marshal->Release();
    marshal = nullptr;
    check(c->QueryInterface(IID_IMarshal, (void**)&marshal) == S_OK, L"running methods: and is given there as it is");
    if (marshal) marshal->Release();
    struct Job { MethodContinuation* c; VARIANT* value; } job = {c, &text};
    HANDLE thread = CreateThread(nullptr, 0, [](void* arg) -> DWORD {
        Job* j = (Job*)arg;
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        j->c->Invoke(S_OK, j->value); j->c->Invoke(E_FAIL, nullptr); j->c->Release();
        CoUninitialize();
        return 0; }, &job, 0, nullptr);
    WaitForSingleObject(thread, 5000);
    CloseHandle(thread);
    pump_ms(300); r = got();
    check(r == L"\"thread late\"", L"running methods: one that ends on another thread", r);

    ChildObject* child = new ChildObject();
    VARIANT returned; V_VT(&returned) = VT_DISPATCH; V_DISPATCH(&returned) = child;
    start(L"chrome.webview.hostObjects.task.Answer().then(async (o) => got.push('object ' + await o.Answer())); 1");
    end(S_OK, &returned); pump_ms(300); r = got();
    child->Release();
    check(r == L"\"object 42\"", L"running methods: with an object as the result", r);

    helper.at_once = true;
    exec(w, L"start('done'); 1"); pump_ms(500); r = got();
    check(r == L"\"done 5\"", L"running methods: one that has ended already", r);
    helper.at_once = false;

    int before = helper.started;
    r = exec(w, L"String(chrome.webview.hostObjects.sync.task.Answer())");
    check(r == L"\"42\"" && helper.started == before, L"running methods: a synchronous proxy does not wait", r);

    start(L"start('page'); 1");
    navigate_to_string(w, L"<script>window.got = []</script>");
    end(S_OK, &text); r = got();
    check(r == L"\"\"", L"running methods: the page is gone", r);

    start(L"chrome.webview.hostObjects.task.Answer(); 1");
    close_view(w);
    c = helper.running.empty() ? nullptr : helper.running.front(); helper.running.clear();
    check(c && c->Invoke(S_OK, &text) == S_OK && c->Release() == 0, L"running methods: the WebView is gone");
    VariantClear(&text);
    pump_ms(200);
    check(helper.ref == 1, L"running methods: the helper is let go", std::to_wstring(helper.ref));
    object->Release();
    check(exec(v, L"1") == L"1", L"running methods: another WebView works on");
}

// As in Edge, a script the application runs in the page counts as a click of the user, one in an iframe not

static void test_script_gesture(View& v)
{
    wprintf(L"== script gesture ==\n");
    std::wstring opened;
    EventRegistrationToken token = {};
    v.webview->add_NewWindowRequested(Handler<ICoreWebView2NewWindowRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
            BOOL user = FALSE;
            args->get_IsUserInitiated(&user);
            args->put_Handled(TRUE);
            opened += user ? L"u" : L"-";
            return S_OK;
        }), &token);
    auto is = [&](const wchar_t* what, const wchar_t* expected) {
        wait_until([&]{ return opened.size() >= wcslen(expected); }, 5000);
        pump_ms(300);
        check(opened == expected, what, opened + L", expected " + expected);
        opened.clear();
    };
    navigate_to_string(v, L"<body><p id=p>text</p><script>function o(){window.open('about:blank')} o()</script>");
    is(L"script gesture: a page's own script has none", L"-");
    v.webview->CallDevToolsProtocolMethod(L"Runtime.evaluate", L"{\"expression\":\"o()\"}", nullptr);
    is(L"script gesture: DevTools' has none", L"-");
    exec(v, L"o()");
    is(L"script gesture: the application's opens a window for the user", L"u");
    exec(v, L"setTimeout(o, 100);1");
    is(L"script gesture: also a little later", L"u");
    // as in Edge: also the question whether to leave the page, which one without a click does not ask
    int asked = 0;
    EventRegistrationToken dialog = {};
    v.webview->add_ScriptDialogOpening(Handler<ICoreWebView2ScriptDialogOpeningEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args) { asked++; args->Accept(); return S_OK; }), &dialog);
    ICoreWebView2Settings* settings = nullptr;
    v.webview->get_Settings(&settings);
    settings->put_AreDefaultScriptDialogsEnabled(FALSE);
    const wchar_t* leave = L"<iframe srcdoc=\"<script>function o(){window.open('about:blank')}</script>\"></iframe>"
                           L"<script>addEventListener('beforeunload', (e) => { e.preventDefault(); e.returnValue = 'x'; })</script>";
    navigate_to_string(v, leave); navigate_to_string(v, leave);
    check(asked == 0, L"script gesture: no question without a script", std::to_wstring(asked));
    exec(v, L"1");
    navigate_to_string(v, L"<body><p id=p>text</p>");
    check(asked == 1, L"script gesture: the question whether to leave", std::to_wstring(asked));
    settings->put_AreDefaultScriptDialogsEnabled(TRUE);
    settings->Release();
    v.webview->remove_ScriptDialogOpening(dialog);
    std::wstring r = exec_async(v, L"p.requestFullscreen().then(() => { document.exitFullscreen(); window.__r = 'full'; }, (e) => window.__r = 'refused');");
    check(r == L"\"full\"", L"script gesture: it may show the page on the full screen", r);
    v.webview->remove_NewWindowRequested(token);
}

// Objects returned to a page are released once the page lets go of them, or leaves

static void test_returned_objects(View& v)
{
    wprintf(L"== returned objects ==\n");
    FactoryObject* factory = new FactoryObject();
    VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = factory;
    v.webview->AddHostObjectToScript(L"factory", &var);
    check(navigate_to_string(v, L"<html><body>returned objects</body></html>"), L"returned objects: page loads");
    LONG before = g_children_alive;
    std::wstring r = exec_async(v, L"(async () => { window.keep = await chrome.webview.hostObjects.factory.Make();"
                                   L" for (let i = 0; i < 20; i++) await chrome.webview.hostObjects.factory.Make();"
                                   L" for (let i = 0; i < 5; i++) window['k' + i] = await chrome.webview.hostObjects.factory.Kept();"
                                   L" window.__r = 'made'; })()");
    check(r == L"\"made\"" && g_children_alive == before + 22, L"returned objects: the page has its objects",
          r + L" alive " + std::to_wstring(g_children_alive - before));
    // the page lets go of the 20 it dropped: a garbage collection releases their proxies
    bool released = false;
    for (int i = 0; i < 20 && !released; i++) {
        exec(v, L"(() => { let a = []; for (let i = 0; i < 200000; i++) a.push({i}); return a.length; })()");
        pump_ms(500);
        released = g_children_alive == before + 2;
    }
    check(released, L"returned objects: those the page let go of are released",
          L"alive " + std::to_wstring(g_children_alive - before));
    r = exec_async(v, L"window.keep.Answer().then((x) => window.__r = 'kept ' + x, (e) => window.__r = 'failed ' + e.message);");
    check(r == L"\"kept 42\"",
          L"returned objects: one the page holds still works", r);
    r = exec_async(v, L"(async () => { delete window.k0; delete window.k1; delete window.k2; delete window.k3;"
                      L" let a = []; for (let i = 0; i < 200000; i++) a.push({i}); a = null;"
                      L" await new Promise((f) => setTimeout(f, 500));"
                      L" const k = await chrome.webview.hostObjects.factory.Kept();"
                      L" window.__r = 'ok ' + (await window.k4.Answer()) + ' ' + (await k.Answer()); })()");
    check(r == L"\"ok 42 42\"", L"returned objects: an object returned again while let go still works", r);
    // a function read from an object keeps it, though the page has no proxy of it any more
    LONG start = g_children_alive;
    r = exec_async(v, L"(async () => { const h = chrome.webview.hostObjects; await h.factory.Make(); window.f = await (await h.factory.Make()).Answer;"
                      L" window.g = h.sync.factory.Make().Answer; window.m = (await h.factory.Make()).Answer; window.__r = typeof f + typeof g; })()");
    check(r == L"\"functionfunction\"", L"returned objects: the page reads their method", r);
    auto collect = [&](LONG alive) {
        for (int i = 0; i < 40 && g_children_alive != alive; i++) {
            exec(v, L"(() => { let a = []; for (let i = 0; i < 200000; i++) a.push({i}); return a.length; })()");
            pump_ms(250);
        }
        return g_children_alive == alive;
    };
    // one more that the page let go of shows that there was a garbage collection
    check(collect(start + 3), L"returned objects: only the ones with a function stay",
          L"alive " + std::to_wstring(g_children_alive - start));
    r = exec_async(v, L"(async () => { const t = async (f) => { try { return await f(); } catch (e) { return e.message; } };"
                      L" window.__r = await t(f) + ' ' + await t(g) + ' ' + await t(m); })()");
    check(r == L"\"42 42 42\"", L"returned objects: a function keeps its object", r);
    exec(v, L"window.f = window.g = window.m = null; 1");
    check(collect(start), L"returned objects: and lets go of it with the function",
          L"alive " + std::to_wstring(g_children_alive - start));
    // a new document holds none of them
    check(navigate_to_string(v, L"<html><body>next document</body></html>"), L"returned objects: next page loads");
    check(wait_until([&]{ return g_children_alive == before + 1; }, 5000),
          L"returned objects: a new document releases all of them",
          L"alive " + std::to_wstring(g_children_alive - before));   // factory->kept is the one left
    v.webview->RemoveHostObjectFromScript(L"factory");
    factory->Release();
}

// ---------------------------------------------------------------------------
// B7: ScriptDialogOpening replaces the default dialogs only when they are turned off

static void test_script_dialogs(View& v)
{
    wprintf(L"== script dialogs ==\n");
    int events = 0;
    COREWEBVIEW2_SCRIPT_DIALOG_KIND kind = COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT;
    EventRegistrationToken token;
    v.webview->add_ScriptDialogOpening(Handler<ICoreWebView2ScriptDialogOpeningEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args) {
            events++;
            args->get_Kind(&kind);
            args->Accept();
            return S_OK;
        }), &token);

    // default dialogs on (the default): the handler is not asked
    BOOL defaults = FALSE;
    v.settings->get_AreDefaultScriptDialogsEnabled(&defaults);
    check(defaults == TRUE, L"AreDefaultScriptDialogsEnabled is TRUE by default");
    check(navigate_to_string(v, L"<html><body>dialogs</body></html>"), L"dialogs: page loads");
    exec(v, L"setTimeout(() => { window.__c = confirm('default dialog'); }, 0); 'started'");
    pump_ms(1500);
    check(events == 0, L"default dialogs on: ScriptDialogOpening is not raised");

    // default dialogs off: the handler decides
    v.settings->put_AreDefaultScriptDialogsEnabled(FALSE);
    check(navigate_to_string(v, L"<html><body>custom dialogs</body></html>"), L"dialogs off: page loads");
    std::wstring r = exec_async(v, L"setTimeout(() => { window.__r = confirm('custom dialog') ? 'accepted' : 'declined'; }, 0);");
    check(events == 1 && kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM,
          L"default dialogs off: ScriptDialogOpening is raised for confirm()");
    check(r == L"\"accepted\"", L"default dialogs off: Accept() answers the dialog", r);

    // default dialogs off and no handler: no dialog at all
    v.webview->remove_ScriptDialogOpening(token);
    r = exec(v, L"confirm('nobody') ? 'accepted' : 'declined'", 5000);
    check(r == L"\"declined\"", L"default dialogs off, no handler: confirm() returns false at once", r);
    v.settings->put_AreDefaultScriptDialogsEnabled(TRUE);
}

// ---------------------------------------------------------------------------
// B8: Close() stops events, fails pending and later calls, and releases the handlers

static void test_close(View& v)
{
    wprintf(L"== close ==\n");
    check(navigate_to_string(v, L"<html><body>close</body></html>"), L"close: page loads");
    // a handler the WebView must let go of at Close
    auto* tracked = Handler<ICoreWebView2DocumentTitleChangedEventHandler>(
        [](ICoreWebView2*, IUnknown*) { return S_OK; });
    EventRegistrationToken token;
    v.webview->add_DocumentTitleChanged(tracked, &token);
    auto refs = [&]() { tracked->AddRef(); return (long)tracked->Release(); };
    check(refs() > 1, L"close: the WebView holds the handler");

    // a script still running at Close
    bool done = false;
    HRESULT done_hr = E_PENDING;
    std::wstring result;
    v.webview->ExecuteScript(L"(() => { const t = Date.now(); while (Date.now() - t < 3000) {} return 1; })()",
        Handler<ICoreWebView2ExecuteScriptCompletedHandler>([&](HRESULT hr, LPCWSTR json) {
            done = true; done_hr = hr; result = json ? json : L""; return S_OK;
        }));
    pump_ms(200);
    // another call still waiting then
    bool called = false, called_in_close = false;
    HRESULT called_hr = S_OK;
    v.webview->CallDevToolsProtocolMethod(L"Runtime.evaluate", L"{\"expression\":\"1\"}",
        Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([&](HRESULT hr, LPCWSTR) {
            called = true; called_hr = hr; return S_OK;
        }));
    size_t completed = v.completed_count(), messages = v.messages.size();
    v.webview->Navigate(L"about:blank#after-close");
    v.controller->Close();
    called_in_close = called;
    check(done && done_hr == S_OK && result == L"null", L"close: a running script gives null, inside Close()", result);
    check(!called_in_close, L"close: other completions do not run inside Close()");
    check(wait_until([&]{ return called; }, 6000) && FAILED(called_hr), L"close: a pending DevTools call fails");
    pump_ms(1000);
    check(v.completed_count() == completed && v.messages.size() == messages, L"close: no events after Close()");
    check(refs() == 1, L"close: the event handlers are released", std::to_wstring(refs()));

    HRESULT hr = v.webview->ExecuteScript(L"1", Handler<ICoreWebView2ExecuteScriptCompletedHandler>(
        [](HRESULT, LPCWSTR) { return S_OK; }));
    check(hr == HRESULT_FROM_WIN32(ERROR_INVALID_STATE), L"close: ExecuteScript after Close fails");
    hr = v.webview->PostWebMessageAsString(L"x");
    check(FAILED(hr), L"close: PostWebMessageAsString after Close fails");
    tracked->Release();
}

// ---------------------------------------------------------------------------
// B9: Print() goes to the printer of the settings, without a dialog, and reports the outcome

static void test_print(View& v)
{
    wprintf(L"== print ==\n");
    check(navigate_to_string(v, L"<html><body><h1>print</h1></body></html>"), L"print: page loads");
    ICoreWebView2Environment6* env6 = nullptr;
    ICoreWebView2_16* wv16 = nullptr;
    g_env->QueryInterface(IID_ICoreWebView2Environment6, (void**)&env6);
    v.webview->QueryInterface(IID_ICoreWebView2_16, (void**)&wv16);
    check(env6 && wv16, L"print: ICoreWebView2Environment6 and ICoreWebView2_16");
    if (!env6 || !wv16) { if (env6) env6->Release(); if (wv16) wv16->Release(); return; }
    ICoreWebView2PrintSettings* settings = nullptr;
    env6->CreatePrintSettings(&settings);
    ICoreWebView2PrintSettings2* settings2 = nullptr;
    if (settings) settings->QueryInterface(IID_ICoreWebView2PrintSettings2, (void**)&settings2);
    if (settings2) settings2->put_PrinterName(L"wv2-test-no-such-printer");
    bool in_call = true, done = false;
    bool ran_in_call = false;
    HRESULT done_hr = E_PENDING;
    COREWEBVIEW2_PRINT_STATUS status = COREWEBVIEW2_PRINT_STATUS_SUCCEEDED;
    HRESULT hr = wv16->Print(settings, Handler<ICoreWebView2PrintCompletedHandler>(
        [&](HRESULT h, COREWEBVIEW2_PRINT_STATUS st) {
            ran_in_call = in_call; done = true; done_hr = h; status = st; return S_OK;
        }));
    in_call = false;
    check(SUCCEEDED(hr), L"print: Print()");
    check(wait_until([&]{ return done; }, 20000), L"print: the handler runs");
    check(!ran_in_call, L"print: the handler runs after Print() returns");
    check(done_hr == S_OK && status == COREWEBVIEW2_PRINT_STATUS_PRINTER_UNAVAILABLE,
          L"print: an unknown printer gives PRINTER_UNAVAILABLE", std::to_wstring((int)status));
    if (settings2) settings2->Release();
    if (settings) settings->Release();
    env6->Release();
    wv16->Release();
}

// ---------------------------------------------------------------------------
// B10: pages from local files are known by their file:///C:/ address, to the app
// and to the page itself, and load their files by relative addresses

static void write_temp_file(const std::wstring& path, const char* text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD written = 0;
    WriteFile(f, text, (DWORD)strlen(text), &written, nullptr);
    CloseHandle(f);
}

static void test_file_source(View& v)
{
    wprintf(L"== file source ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\page.html", script = dir + L"\\sub.js";
    write_temp_file(path, "<html><head><script src=\"sub.js\"></script></head><body>local<script>"
                          "chrome.webview.postMessage('from file');</script></body></html>");
    write_temp_file(script, "window.__sub = 'loaded';");
    std::wstring url = L"file:///" + path;
    for (auto& c : url) if (c == L'\\') c = L'/';
    size_t before = v.messages.size();
    check(navigate(v, url), L"file page loads");
    check(wait_until([&]{ return v.messages.size() > before; }, 5000), L"file page: WebMessageReceived");
    LPWSTR src = nullptr; v.webview->get_Source(&src);
    std::wstring source = take_str(src);
    check(source.rfind(L"file:///C:/", 0) == 0 || source.rfind(L"file:///c:/", 0) == 0,
          L"file page: Source is a file:///C:/ address", source);
    if (v.messages.size() > before)
        check(v.message_sources[before] == source, L"file page: WebMessageReceived Source is the page's Source",
              v.message_sources[before]);
    std::wstring href = exec(v, L"location.href");
    check(href == L"\"" + source + L"\"", L"file page: location.href is its file:///C:/ address", href);
    std::wstring docurl = exec(v, L"document.URL");
    check(docurl == href, L"file page: document.URL is its file:///C:/ address", docurl);
    std::wstring sub = exec(v, L"window.__sub");
    check(sub == L"\"loaded\"", L"file page: relative script loads from the same folder", sub);

    std::wstring folder = url.substr(0, url.rfind(L'/') + 1);
    check(navigate(v, folder), L"folder: listing loads");
    std::wstring fhref = exec(v, L"location.href");
    check(fhref.rfind(L"\"file:///C:/", 0) == 0 || fhref.rfind(L"\"file:///c:/", 0) == 0,
          L"folder: location.href is its file:///C:/ address", fhref);
    std::wstring links = exec(v, L"Array.from(document.querySelectorAll('a')).map(a => a.href).join(' ')");
    check(links.find(L"page.html") != std::wstring::npos && links.find(L"sub.js") != std::wstring::npos &&
          links.find(L"drive_c") == std::wstring::npos && links.find(L"file:///C:/") != std::wstring::npos,
          L"folder: lists its files at file:///C:/ addresses", links);
    std::wstring title = exec(v, L"document.title");
    check(title.find(L"C:\\\\") != std::wstring::npos && title.find(L"drive_c") == std::wstring::npos,
          L"folder: title shows the C: path", title);

    std::wstring missing = url.substr(0, url.rfind(L'/')) + L"/missing.html";
    size_t n = v.navs.size();
    check(navigate(v, missing), L"missing file: navigation completes");
    bool failed = v.navs.size() > n && v.navs.back().completed && !v.navs.back().success;
    check(failed, L"missing file: navigation fails");

    DeleteFileW(path.c_str());
    DeleteFileW(script.c_str());
    RemoveDirectoryW(dir.c_str());
}

// ---------------------------------------------------------------------------
// A page cannot say which frame its messages come from: the host knows it from where the
// script runs. An iframe that claims to be the main frame still sends a frame message.
static void test_message_source(View& v)
{
    wprintf(L"== message source ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring parent = dir + L"\\parent.html", child = dir + L"\\child.html";
    write_temp_file(child, "<html><body>child<script>"
                           "setTimeout(function() { window.__wv2_frame_id = 0;"
                           " document.documentElement.setAttribute('data-wv2-frame-id', '0');"
                           " chrome.webview.postMessage('forged by the iframe'); }, 300);"
                           "</script></body></html>");
    write_temp_file(parent, "<html><body>parent<iframe src=\"child.html\"></iframe><script>"
                            "window.__wv2_frame_id = 12345;"
                            "setTimeout(function() { chrome.webview.postMessage('from the page'); }, 600);"
                            "</script></body></html>");
    std::wstring url = L"file:///" + parent;
    for (auto& c : url) if (c == L'\\') c = L'/';
    size_t before = v.messages.size();
    check(navigate(v, url), L"message source: page loads");
    check(wait_until([&]{ return v.messages.size() > before; }, 5000), L"message source: the page's message arrives");
    pump_ms(800);
    bool forged = false, page = false;
    std::wstring page_source;
    for (size_t i = before; i < v.messages.size(); i++) {
        if (v.messages[i].find(L"forged") != std::wstring::npos) forged = true;
        if (v.messages[i].find(L"from the page") != std::wstring::npos) { page = true; page_source = v.message_sources[i]; }
    }
    check(page, L"message source: a page that sets __wv2_frame_id still sends from the main frame");
    check(page_source.find(L"parent.html") != std::wstring::npos, L"message source: its Source is the page", page_source);
    check(!forged, L"message source: an iframe cannot send as the main frame");
}

// ---------------------------------------------------------------------------
// When the browser process dies, calls waiting for it fail instead of waiting forever.
// It has a browser process of its own, which it crashes.
static void test_host_crash(View&)
{
    wprintf(L"== host crash ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring udf = std::wstring(temp) + L"wv2_behavior_crash_" + std::to_wstring(GetCurrentProcessId());
    ICoreWebView2Environment* env = nullptr;
    HRESULT env_hr = E_PENDING;
    CreateCoreWebView2EnvironmentWithOptions(nullptr, udf.c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2Environment* e) {
                env_hr = hr;
                if (SUCCEEDED(hr) && e) { env = e; e->AddRef(); }
                return S_OK;
            }));
    bool env_ok = wait_until([&]{ return env_hr != E_PENDING; }, 30000) && env;
    check(env_ok, L"host crash: own environment");
    if (!env_ok) return;
    ICoreWebView2Environment* saved = g_env;
    g_env = env;
    View c;
    bool created = create_view(c, L"host crash");
    g_env = saved;
    check(created, L"host crash: controller");
    if (!created) { env->Release(); return; }
    navigate(c, L"about:blank");

    bool failed_event = false;
    EventRegistrationToken token;
    c.webview->add_ProcessFailed(Handler<ICoreWebView2ProcessFailedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*) { failed_event = true; return S_OK; }), &token);
    HRESULT waiting_hr = E_PENDING, script_hr = E_PENDING;
    c.webview->CallDevToolsProtocolMethod(L"Runtime.evaluate",
        L"{\"expression\":\"new Promise(() => {})\",\"awaitPromise\":true}",
        Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [&](HRESULT hr, LPCWSTR) { waiting_hr = hr; return S_OK; }));
    pump_ms(500);
    check(waiting_hr == E_PENDING, L"host crash: the call waits while the browser runs");
    c.webview->CallDevToolsProtocolMethod(L"Browser.crash", L"{}",
        Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([](HRESULT, LPCWSTR) { return S_OK; }));
    check(wait_until([&]{ return failed_event; }, 15000), L"host crash: ProcessFailed");
    check(wait_until([&]{ return waiting_hr != E_PENDING; }, 5000) && FAILED(waiting_hr),
          L"host crash: the waiting call fails", std::to_wstring((long)waiting_hr));
    HRESULT hr = c.webview->ExecuteScript(L"1", Handler<ICoreWebView2ExecuteScriptCompletedHandler>(
        [&](HRESULT h, LPCWSTR) { script_hr = h; return S_OK; }));
    check(FAILED(hr) || (wait_until([&]{ return script_hr != E_PENDING; }, 5000) && FAILED(script_hr)),
          L"host crash: a later call fails");
    close_view(c);

    // a controller asked of the environment now fails in its completed handler: the
    // environment is handed over without waiting for the browser, so that is where an
    // application learns that it is gone
    HWND hwnd = make_window(L"host crash: later controller");
    HRESULT later_hr = E_PENDING, call_hr;
    call_hr = env->CreateCoreWebView2Controller(hwnd,
        Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&](HRESULT h, ICoreWebView2Controller*) { later_hr = h; return S_OK; }));
    check(SUCCEEDED(call_hr) && wait_until([&]{ return later_hr != E_PENDING; }, 10000) && FAILED(later_hr),
          L"host crash: a later controller fails in its handler",
          std::to_wstring((long)call_hr) + L" " + std::to_wstring((long)later_hr));
    DestroyWindow(hwnd);
    env->Release();
}

// ---------------------------------------------------------------------------
// The environment is handed over as WebView2 does: the completed handler runs before
// CreateCoreWebView2EnvironmentWithOptions returns, not once the browser has started nor on
// the next message. An application that goes on to set a WebView's Source in the same code
// otherwise had the framework start a default environment first, and failed ("already
// initialized with a different environment"). Its getters answer from the start, and a
// controller asked for in its handler waits for the browser.

static void test_early_environment(View& v)
{
    wprintf(L"== early environment ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    // a folder of its own: its browser starts with it, as an application's first one does
    std::wstring folder = std::wstring(temp) + L"wv2_behavior_early_" + std::to_wstring(GetCurrentProcessId());
    ICoreWebView2Environment* env = nullptr;
    HRESULT env_hr = E_PENDING, ctl_hr = E_PENDING;
    bool returned = false, inside = false;
    DWORD handler_thread = 0;
    std::wstring version, data_folder;
    ICoreWebView2Controller* controller = nullptr;
    HWND hwnd = make_window(L"early environment");
    DWORD start = GetTickCount(), handed = 0;
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [&](HRESULT h, ICoreWebView2Environment* e) {
                env_hr = h;
                handed = GetTickCount() - start;
                inside = !returned;
                handler_thread = GetCurrentThreadId();
                if (FAILED(h) || !e) return S_OK;
                env = e; e->AddRef();
                LPWSTR s = nullptr;
                e->get_BrowserVersionString(&s); version = take_str(s);
                ICoreWebView2Environment7* e7 = nullptr;
                if (SUCCEEDED(e->QueryInterface(IID_ICoreWebView2Environment7, (void**)&e7))) {
                    s = nullptr; e7->get_UserDataFolder(&s); data_folder = take_str(s);
                    e7->Release();
                }
                // what WPF does next: a controller, right away
                HRESULT call = e->CreateCoreWebView2Controller(hwnd,
                    Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [&](HRESULT h2, ICoreWebView2Controller* c) {
                            ctl_hr = h2;
                            if (SUCCEEDED(h2) && c) { controller = c; c->AddRef(); }
                            return S_OK;
                        }));
                if (FAILED(call)) ctl_hr = call;
                return S_OK;
            }));
    returned = true;
    check(SUCCEEDED(hr), L"early environment: created", std::to_wstring((long)hr));
    bool got = wait_until([&]{ return env_hr != E_PENDING; }, 30000) && SUCCEEDED(env_hr) && env;
    check(got, L"early environment: handed over", std::to_wstring((long)env_hr));
    check(got && inside && handler_thread == GetCurrentThreadId(),
          L"early environment: handed over before the call returns, on its thread",
          std::to_wstring(handed) + L" ms");
    LPWSTR available = nullptr;
    GetAvailableCoreWebView2BrowserVersionString(nullptr, &available);
    std::wstring expected = take_str(available);
    check(got && !version.empty() && version == expected, L"early environment: BrowserVersionString at once",
          version + L" / " + expected);
    check(got && _wcsicmp(data_folder.c_str(), folder.c_str()) == 0, L"early environment: UserDataFolder at once",
          data_folder);
    bool created = wait_until([&]{ return ctl_hr != E_PENDING; }, 30000) && SUCCEEDED(ctl_hr) && controller;
    check(created, L"early environment: a controller asked for in the handler is created",
          std::to_wstring((long)ctl_hr));
    if (created) {
        ICoreWebView2* webview = nullptr;
        controller->get_CoreWebView2(&webview);
        bool done = false, ok = false;
        EventRegistrationToken token;
        webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
                BOOL s = FALSE; args->get_IsSuccess(&s); ok = s; done = true; return S_OK;
            }), &token);
        webview->NavigateToString(L"<title>early</title><p>early</p>");
        check(wait_until([&]{ return done; }, 15000) && ok, L"early environment: its WebView navigates");
        webview->Release();
        controller->Close();
        controller->Release();
    }
    if (env) env->Release();
    DestroyWindow(hwnd);

    // an application that keeps nothing: the environment goes, with its browser still starting
    bool ran = false;
    int windows = count_message_windows();
    hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, (folder + L"_dropped").c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [&](HRESULT, ICoreWebView2Environment*) { ran = true; return S_OK; }));
    check(SUCCEEDED(hr) && ran && wait_until([&]{ return count_message_windows() == windows; }, 30000),
          L"early environment: one the application drops at once goes away",
          std::to_wstring(count_message_windows() - windows));
    check(exec(v, L"1 + 1") == L"2", L"early environment: the first environment still works");
}

// ---------------------------------------------------------------------------
// Host objects as WebView2 has them: the WebView's are for the top-level document only;
// a frame's are for the frame, for the origins they were added for.
static std::wstring exec_frame(ICoreWebView2Frame2* frame, const std::wstring& js, int timeout_ms = 10000)
{
    bool done = false;
    std::wstring out = L"<timeout>";
    frame->ExecuteScript(js.c_str(), Handler<ICoreWebView2ExecuteScriptCompletedHandler>(
        [&](HRESULT hr, LPCWSTR json) { out = FAILED(hr) ? L"<error>" : (json ? json : L""); done = true; return S_OK; }));
    wait_until([&]{ return done; }, timeout_ms);
    return out;
}

static std::wstring exec_frame_async(ICoreWebView2Frame2* frame, const std::wstring& js)
{
    exec_frame(frame, L"window.__r = undefined; " + js);
    std::wstring r;
    wait_until([&]{
        r = exec_frame(frame, L"window.__r === undefined ? '__pending' : window.__r");
        return r != L"\"__pending\"";
    }, 10000);
    return r;
}

// Its members fail the way .NET's objects do: with an error record (IErrorInfo) left on the thread
static void leave_error_record(const wchar_t* text)
{
    ICreateErrorInfo* create = nullptr;
    IErrorInfo* info = nullptr;
    if (FAILED(CreateErrorInfo(&create))) return;
    create->SetDescription(const_cast<LPOLESTR>(text));
    if (SUCCEEDED(create->QueryInterface(IID_IErrorInfo, (void**)&info))) { SetErrorInfo(0, info); info->Release(); }
    create->Release();
}

static std::wstring take_error_record()
{
    IErrorInfo* info = nullptr;
    BSTR text = nullptr;
    if (GetErrorInfo(0, &info) != S_OK || !info) return L"";
    info->GetDescription(&text);
    info->Release();
    std::wstring ret = text ? text : L"?";
    SysFreeString(text);
    return ret;
}

class FailingObject : public HostObject {
public:
    int reads = 0;
    HRESULT refusal = DISP_E_MEMBERNOTFOUND;
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD flags, DISPPARAMS* params,
                                    VARIANT* result, EXCEPINFO*, UINT*) override {
        if (id != 1) return DISP_E_MEMBERNOTFOUND;
        if (!params->cArgs) { reads++; leave_error_record(L"an argument is missing"); return refusal; }
        calls++;
        if (result) { VariantInit(result); V_VT(result) = VT_I4; V_I4(result) = 42; }
        return S_OK;
    }
};

// The next system call of the application that fails takes a record that lies on its thread for its own.
// Edge (116) leaves the records of all these calls there; this loader does not, on purpose.
static void test_error_records(View& v)
{
    wprintf(L"== error records ==\n");
    FailingObject* object = new FailingObject();
    VARIANT var;
    VariantInit(&var);
    V_VT(&var) = VT_DISPATCH;
    V_DISPATCH(&var) = object;
    v.webview->AddHostObjectToScript(L"failing", &var);
    navigate_to_string(v, L"<p>error records");
    take_error_record();

    // reading a member to see whether it is a method, as "typeof" does
    exec(v, L"window.got = ''; chrome.webview.hostObjects.sync.failing.Answer(1); window.got = 'done'");
    wait_until([&]{ return object->calls > 0; });
    pump_ms(200);
    std::wstring left = take_error_record();
    check(object->reads > 0 && object->calls > 0, L"error records: a method was read, then called",
          std::to_wstring(object->reads) + L" " + std::to_wstring(object->calls));
    check(left.empty(), L"error records: none left by reading a method", left);

    // the page gets a function for such a method, and errors of a property
    std::wstring got = exec_async(v, L"(async () => { const f = await chrome.webview.hostObjects.failing.Answer; return typeof f + ' ' + await f(1); })().then((x) => window.__r = x, (e) => window.__r = 'threw ' + e);");
    check(got == L"\"function 42\"", L"error records: reading a method gives a function", got);
    got = exec(v, L"(() => { const f = chrome.webview.hostObjects.sync.failing.Answer; return typeof f + ' ' + f(1); })()");
    check(got == L"\"function 42\"", L"error records: so does a synchronous proxy", got);
    object->refusal = DISP_E_BADPARAMCOUNT;
    got = exec(v, L"typeof chrome.webview.hostObjects.sync.failing.Answer");
    check(got == L"\"function\"", L"error records: also with another refusal", got);
    object->refusal = E_INVALIDARG;
    got = exec_async(v, L"(async () => { try { return typeof await chrome.webview.hostObjects.failing.Answer; } catch (e) { return 'threw'; } })().then((x) => window.__r = x);");
    check(got == L"\"threw\"", L"error records: a property that fails throws", got);
    got = exec(v, L"(() => { try { return typeof chrome.webview.hostObjects.sync.failing.Answer; } catch (e) { return 'threw'; } })()");
    check(got == L"\"threw\"", L"error records: so does a synchronous proxy's", got);
    object->refusal = DISP_E_MEMBERNOTFOUND;
    take_error_record();

    // one that was there before stays
    leave_error_record(L"the application's own");
    int calls = object->calls;
    exec(v, L"chrome.webview.hostObjects.sync.failing.Answer(1); 1");
    wait_until([&]{ return object->calls > calls; });
    pump_ms(200);
    left = take_error_record();
    check(left == L"the application's own", L"error records: the application's own stays", left);

    // nor by a handler that fails
    bool called = false;
    EventRegistrationToken token = {};
    v.webview->add_WebMessageReceived(Handler<ICoreWebView2WebMessageReceivedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*) {
            called = true;
            leave_error_record(L"a handler failed");
            return E_FAIL;
        }), &token);
    exec(v, L"chrome.webview.postMessage('x'); 1");
    wait_until([&]{ return called; });
    pump_ms(200);
    left = take_error_record();
    check(called && left.empty(), L"error records: none left by a handler", left);

    // nor by one that is called inside the application's own call
    ICoreWebView2_14* wv14 = nullptr;
    called = false;
    if (SUCCEEDED(v.webview->QueryInterface(IID_ICoreWebView2_14, (void**)&wv14))) {
        wv14->ClearServerCertificateErrorActions(Handler<ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler>(
            [&](HRESULT) { called = true; leave_error_record(L"a completed handler failed"); return E_FAIL; }));
        wait_until([&]{ return called; });
        left = take_error_record();
        check(called && left.empty(), L"error records: none left by a handler inside a call", left);
        wv14->Release();
    } else check(false, L"error records: ICoreWebView2_14 is there");
    v.webview->remove_WebMessageReceived(token);
    v.webview->RemoveHostObjectFromScript(L"failing");
    object->Release();
}

static void test_host_objects(View& v)
{
    wprintf(L"== host objects ==\n");
    CLSID clsid;
    IDispatch* dict = nullptr;
    if (FAILED(CLSIDFromProgID(L"Scripting.Dictionary", &clsid)) ||
        FAILED(CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IDispatch, (void**)&dict))) {
        check(false, L"host objects: Scripting.Dictionary");
        return;
    }
    VARIANT var;
    VariantInit(&var);
    V_VT(&var) = VT_DISPATCH;
    V_DISPATCH(&var) = dict;
    check(SUCCEEDED(v.webview->AddHostObjectToScript(L"dict", &var)), L"host objects: AddHostObjectToScript");

    std::vector<ICoreWebView2Frame2*> frames;
    ICoreWebView2_4* wv4 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    EventRegistrationToken token = {};
    if (wv4) wv4->add_FrameCreated(Handler<ICoreWebView2FrameCreatedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) {
            ICoreWebView2Frame* f = nullptr;
            ICoreWebView2Frame2* f2 = nullptr;
            if (SUCCEEDED(args->get_Frame(&f)) && f) {
                if (SUCCEEDED(f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&f2)) && f2) frames.push_back(f2);
                f->Release();
            }
            return S_OK;
        }), &token);

    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring parent = dir + L"\\hostobj.html", child = dir + L"\\hostobj_child.html";
    write_temp_file(child, "<html><body>child</body></html>");
    write_temp_file(parent, "<html><body>parent<iframe src=\"hostobj_child.html\"></iframe></body></html>");
    std::wstring url = L"file:///" + parent;
    for (auto& c : url) if (c == L'\\') c = L'/';
    check(navigate(v, url), L"host objects: page loads");
    check(wait_until([&]{ return !frames.empty(); }, 5000), L"host objects: FrameCreated");

    std::wstring r = exec_async(v, L"(async () => { try { window.__r = 'count:' + "
        L"(await chrome.webview.hostObjects.dict.Count); } catch (e) { window.__r = 'err:' + e.message; } })()");
    check(r == L"\"count:0\"", L"host objects: the top-level document calls the WebView's", r);
    r = exec(v, L"'sync:' + chrome.webview.hostObjects.sync.dict.Count");
    check(r == L"\"sync:0\"", L"host objects: synchronous call from the top-level document", r);

    if (!frames.empty()) {
        ICoreWebView2Frame2* frame = frames[0];
        wait_until([&]{ return exec_frame(frame, L"document.readyState") == L"\"complete\""; }, 5000);
        // any name gives a proxy, as in WebView2; the call fails
        r = exec_frame_async(frame, L"(async () => { try { window.__r = 'count:' + "
            L"(await chrome.webview.hostObjects.dict.Count); } catch (e) { window.__r = 'err'; } })()");
        check(r == L"\"err\"", L"host objects: an iframe cannot call the WebView's", r);
        r = exec_frame(frame, L"typeof chrome.webview.hostObjects.sync.dict");
        check(r == L"\"undefined\"", L"host objects: an iframe has no synchronous proxy for them", r);

        LPCWSTR file_origin[] = {L"file://"};
        check(SUCCEEDED(frame->AddHostObjectToScriptWithOrigins(L"fdict", &var, 1, file_origin)),
              L"host objects: AddHostObjectToScriptWithOrigins");
        r = exec_frame_async(frame, L"(async () => { try { window.__r = 'count:' + "
            L"(await chrome.webview.hostObjects.fdict.Count); } catch (e) { window.__r = 'err:' + e.message; } })()");
        check(r == L"\"count:0\"", L"host objects: the iframe calls its own, for its origin", r);

        LPCWSTR other_origin[] = {L"https://example.com"};
        frame->AddHostObjectToScriptWithOrigins(L"odict", &var, 1, other_origin);
        r = exec_frame_async(frame, L"(async () => { try { window.__r = 'count:' + "
            L"(await chrome.webview.hostObjects.odict.Count); } catch (e) { window.__r = 'err'; } })()");
        check(r == L"\"err\"", L"host objects: not for an origin it was not added for", r);

        LPCWSTR bad_origin[] = {L"not an origin"};
        check(frame->AddHostObjectToScriptWithOrigins(L"bad", &var, 1, bad_origin) == E_INVALIDARG,
              L"host objects: a malformed origin fails");
        r = exec_async(v, L"(async () => { try { window.__r = 'count:' + "
            L"(await chrome.webview.hostObjects.fdict.Count); } catch (e) { window.__r = 'err'; } })()");
        check(r == L"\"err\"", L"host objects: the top-level document cannot call the iframe's", r);
    }
    for (auto* f : frames) f->Release();
    if (wv4) { wv4->remove_FrameCreated(token); wv4->Release(); }
    v.webview->RemoveHostObjectFromScript(L"dict");
    VariantClear(&var);
}

// ---------------------------------------------------------------------------
// Local files as Windows finds them: names in any case, on any Wine drive, and through a
// virtual host mapping.
static void test_drive_paths(View& v)
{
    wprintf(L"== drive paths ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\CaseTest.html";
    write_temp_file(path, "<html><head><title>CASE_OK</title></head><body>case</body></html>");
    auto title = [&]() { return exec(v, L"document.title"); };

    std::wstring url = L"file:///" + dir + L"\\casetest.HTML";
    for (auto& c : url) if (c == L'\\') c = L'/';
    std::wstring upper = url;
    for (auto& c : upper) c = towupper(c);
    check(navigate(v, url) && title() == L"\"CASE_OK\"", L"drive paths: a file name in another case", title());
    check(navigate(v, upper) && title() == L"\"CASE_OK\"", L"drive paths: the whole path in upper case", title());

    typedef char* (CDECL *unix_name_fn)(LPCWSTR);
    unix_name_fn unix_name = (unix_name_fn)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name");
    char* unix_path = unix_name ? unix_name(path.c_str()) : nullptr;
    if (unix_path) {
        std::wstring z = L"file:///Z:";
        for (const char* p = unix_path; *p; p++) z += (wchar_t)(unsigned char)*p;
        HeapFree(GetProcessHeap(), 0, unix_path);
        check(navigate(v, z) && title() == L"\"CASE_OK\"", L"drive paths: a file on drive Z:", z);
        LPWSTR src = nullptr; v.webview->get_Source(&src);
        std::wstring source = take_str(src);
        check(source.rfind(L"file:///Z:/", 0) == 0, L"drive paths: the page keeps its Z: address", source);
    } else {
        check(false, L"drive paths: wine_get_unix_file_name");
    }

    ICoreWebView2_3* wv3 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
    if (wv3) {
        wv3->SetVirtualHostNameToFolderMapping(L"case.test", dir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        check(navigate(v, L"https://case.test/CASETEST.html") && title() == L"\"CASE_OK\"",
              L"drive paths: a virtual host file name in another case", title());
        wv3->ClearVirtualHostNameToFolderMapping(L"case.test");
        wv3->Release();
    }
}

// ---------------------------------------------------------------------------
// WebViews opened and closed while their pages still load: the host keeps working.
static void test_open_close(View& v)
{
    wprintf(L"== open and close ==\n");
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::string page = "<html><body>";
    for (int i = 0; i < 40; i++) page += "<img src=\"img" + std::to_string(i) + ".png\">";
    page += "<script>for (let i = 0; i < 40; i++) fetch('data' + i + '.txt').catch(() => {});</script></body></html>";
    write_temp_file(dir + L"\\busy.html", page.c_str());
    int opened = 0;
    for (int round = 0; round < 8; round++) {
        View c;
        if (!create_view(c, L"open and close")) continue;
        opened++;
        ICoreWebView2_3* wv3 = nullptr;
        c.webview->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
        if (wv3) {
            wv3->SetVirtualHostNameToFolderMapping(L"busy.test", dir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
            wv3->Release();
        }
        c.webview->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        c.webview->Navigate(L"https://busy.test/busy.html");
        pump_ms(40 + round * 30);
        close_view(c);
    }
    check(opened == 8, L"open and close: eight WebViews opened", std::to_wstring(opened));
    pump_ms(500);
    check(exec(v, L"1 + 1") == L"2", L"open and close: the host still answers");
    View after;
    bool ok = create_view(after, L"after open and close");
    check(ok, L"open and close: a new WebView opens");
    if (ok) close_view(after);
}

// ---------------------------------------------------------------------------
// IsVisible FALSE hides the page too, as in WebView2: document.visibilityState is "hidden".
static void test_visibility(View& v)
{
    wprintf(L"== visibility ==\n");
    navigate(v, L"about:blank");
    auto state = [&]() { return exec(v, L"document.visibilityState"); };
    check(state() == L"\"visible\"", L"visibility: visible at first", state());
    v.controller->put_IsVisible(FALSE);
    check(wait_until([&]{ return state() == L"\"hidden\""; }, 3000), L"visibility: IsVisible FALSE hides the page", state());
    v.controller->put_IsVisible(TRUE);
    check(wait_until([&]{ return state() == L"\"visible\""; }, 3000), L"visibility: IsVisible TRUE shows it again", state());
}

// ---------------------------------------------------------------------------
// An application that releases its last references to a WebView in an event handler, as
// apps do when a page they show finishes: the loader must not use it after that.
static void test_release_in_handler(View& v)
{
    wprintf(L"== release in handler ==\n");
    int done = 0;
    for (int round = 0; round < 4; round++) {
        View c;
        if (!create_view(c, L"release in handler")) continue;
        EventRegistrationToken token;
        bool released = false;
        c.webview->add_NavigationCompleted(
            Handler<ICoreWebView2NavigationCompletedEventHandler>(
                [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) {
                    if (released) return S_OK;
                    released = true;
                    if (c.settings) c.settings->Release();
                    c.webview->Release();
                    c.controller->Close();
                    c.controller->Release();
                    c.settings = nullptr; c.webview = nullptr; c.controller = nullptr;
                    return S_OK;
                }), &token);
        c.webview->NavigateToString(L"<html><body>release</body></html>");
        if (wait_until([&]{ return released; }, 15000)) done++;
        pump_ms(300);
        close_view(c);
    }
    check(done == 4, L"release in handler: four WebViews released from NavigationCompleted", std::to_wstring(done));
    check(exec(v, L"1 + 1") == L"2", L"release in handler: the loader and host still work");
}

// ---------------------------------------------------------------------------
// The settings start as WebView2's do.
// ICoreWebView2's FrameNavigationStarting and FrameNavigationCompleted, for every iframe
static void test_frame_navigation_events(View& v)
{
    std::vector<std::wstring> log;
    std::map<std::wstring, UINT64> started;
    std::map<UINT64, std::pair<BOOL, int>> completed;
    std::wstring cancel;
    bool frame_handlers = true;
    EventRegistrationToken starting_token, completed_token, token;
    v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2* sender, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); args->get_NavigationId(&id);
            std::wstring uri = take_str(text);
            wprintf(L"  FrameNavigationStarting id=%llu %ls\n", id, uri.c_str());
            log.push_back((sender ? L"webview " : L"no sender ") + uri);
            started[uri] = id;
            if (!cancel.empty() && uri == cancel) args->put_Cancel(TRUE);
            return S_OK;
        }), &starting_token);
    v.webview->add_FrameNavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; BOOL ok = FALSE;
            COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_NavigationId(&id); args->get_IsSuccess(&ok); args->get_WebErrorStatus(&status);
            wprintf(L"  FrameNavigationCompleted id=%llu success=%d status=%d\n", id, ok, (int)status);
            completed[id] = {ok, (int)status};
            return S_OK;
        }), &completed_token);
    ICoreWebView2_4* wv4 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    if (wv4) wv4->add_FrameCreated(Handler<ICoreWebView2FrameCreatedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) {
            ICoreWebView2Frame* frame = nullptr;
            ICoreWebView2Frame2* frame2 = nullptr;
            args->get_Frame(&frame);
            if (frame && frame_handlers) frame->QueryInterface(IID_ICoreWebView2Frame2, (void**)&frame2);
            EventRegistrationToken t;
            if (frame2) frame2->add_NavigationStarting(Handler<ICoreWebView2FrameNavigationStartingEventHandler>(
                [&](ICoreWebView2Frame*, ICoreWebView2NavigationStartingEventArgs* args) {
                    LPWSTR text = nullptr;
                    args->get_Uri(&text);
                    log.push_back(L"frame " + take_str(text));
                    return S_OK;
                }), &t);
            if (frame2) frame2->Release();
            if (frame) frame->Release();
            return S_OK;
        }), &token);

    const std::wstring one = L"data:text/html,one", two = L"data:text/html,two", inner = L"data:text/html,inner";
    navigate_to_string(v, L"<iframe id=f src='" + one + L"'></iframe>");
    pump_ms(500);
    check(started.count(one) != 0, L"FrameNavigationStarting is raised for an iframe");
    check(started.count(one) && completed.count(started[one]) && completed[started[one]].first,
          L"FrameNavigationCompleted is raised for it, with the same id");
    std::wstring order;
    for (auto& line : log) order += line + L"; ";
    check(order == L"webview " + one + L"; frame " + one + L"; ", L"the WebView's event comes before the frame's", order);

    exec(v, L"document.getElementById('f').src = '" + two + L"'");
    pump_ms(500);
    check(started.count(two) && completed.count(started[two]), L"and again when the iframe navigates");
    check(started.count(two) && started[two] != started[one], L"with another id");

    // a frame's own handler, which does not cancel, has the last word
    cancel = L"data:text/html,<script>parent.postMessage('loaded','*')</script>";
    exec(v, L"window.loaded = false; addEventListener('message', () => { window.loaded = true; })");
    exec(v, L"document.getElementById('f').src = \"" + cancel + L"\"");
    pump_ms(700);
    check(exec(v, L"window.loaded") == L"true", L"the iframe's own handler decides over the WebView's");

    frame_handlers = false;
    navigate_to_string(v, L"<iframe id=f src='" + one + L"'></iframe>");
    pump_ms(500);
    started.erase(cancel);
    exec(v, L"window.loaded = false; addEventListener('message', () => { window.loaded = true; })");
    exec(v, L"document.getElementById('f').src = \"" + cancel + L"\"");
    pump_ms(700);
    check(started.count(cancel) != 0, L"FrameNavigationStarting is raised for the navigation to cancel");
    check(exec(v, L"window.loaded") == L"false", L"a cancelled iframe navigation does not load");
    check(started.count(cancel) && completed.count(started[cancel]) && !completed[started[cancel]].first &&
          completed[started[cancel]].second == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED,
          L"a cancelled iframe navigation completes as cancelled");

    navigate_to_string(v, L"<iframe srcdoc=\"<iframe src='" + inner + L"'></iframe>\"></iframe>");
    pump_ms(700);
    check(started.count(L"about:srcdoc") != 0, L"FrameNavigationStarting is raised for srcdoc");
    check(started.count(inner) != 0, L"and for an iframe inside an iframe");

    size_t before = log.size();
    v.webview->remove_FrameNavigationStarting(starting_token);
    v.webview->remove_FrameNavigationCompleted(completed_token);
    navigate_to_string(v, L"<iframe src='" + one + L"'></iframe>");
    pump_ms(500);
    bool raised = false;
    for (size_t i = before; i < log.size(); i++) raised |= !log[i].compare(0, 7, L"webview");
    check(!raised, L"a removed FrameNavigationStarting handler is not called");
    if (wv4) { wv4->remove_FrameCreated(token); wv4->Release(); }
}

// A server for the iframes: "/slow..." is answered on release(), "/redirect" leads to
// "/target", "/nothing" is 204, "/image" a page whose image is slow
struct FrameServer {
    SOCKET listener = INVALID_SOCKET;
    int port = 0;
    CRITICAL_SECTION cs;
    std::vector<SOCKET> waiting;
    std::string page;   // "/page"
    std::string to_worker;   // where "/to-worker" redirects to
    std::vector<std::string> hits;   // the paths asked for
    size_t release();
    int asked(const std::string& path);
};

static LONG late_answers;   // of /late
static void frame_server_answer(SOCKET c, const std::string& status, const std::string& headers, const std::string& body)
{
    std::string resp = "HTTP/1.1 " + status + "\r\n" + headers + "Content-Length: " + std::to_string(body.size()) +
                       "\r\nConnection: close\r\n\r\n" + body;
    send(c, resp.data(), (int)resp.size(), 0);
    shutdown(c, SD_SEND);
    char buf[512];
    while (recv(c, buf, sizeof(buf), 0) > 0) {}
    closesocket(c);
}

size_t FrameServer::release()
{
    EnterCriticalSection(&cs);
    std::vector<SOCKET> sockets;
    sockets.swap(waiting);
    LeaveCriticalSection(&cs);
    for (SOCKET c : sockets) frame_server_answer(c, "200 OK", "Content-Type: text/html\r\n", "<p>slow");
    return sockets.size();
}

int FrameServer::asked(const std::string& path)
{
    EnterCriticalSection(&cs);
    int n = (int)std::count(hits.begin(), hits.end(), path);
    LeaveCriticalSection(&cs);
    return n;
}

struct FrameConnection { FrameServer* server; SOCKET socket; };

static DWORD WINAPI frame_connection_thread(void* param)
{
    FrameConnection* connection = (FrameConnection*)param;
    FrameServer* server = connection->server;
    SOCKET c = connection->socket;
    delete connection;
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos) {
        int got = recv(c, buf, sizeof(buf), 0);
        if (got <= 0) { closesocket(c); return 0; }
        req.append(buf, got);
    }
    auto is = [&](const char* path) { return req.rfind(std::string("GET ") + path, 0) == 0; };
    const std::string html = "Content-Type: text/html\r\n";
    size_t path = req.find(' ') + 1;
    EnterCriticalSection(&server->cs);
    server->hits.push_back(req.substr(path, req.find(' ', path) - path));
    LeaveCriticalSection(&server->cs);
    if (is("/slow")) {
        EnterCriticalSection(&server->cs);
        server->waiting.push_back(c);
        LeaveCriticalSection(&server->cs);
    } else if (is("/part") || (is("/once") && server->asked("/once") == 1)) {
        // the head of a page, and the rest does not come
        const std::string text = "HTTP/1.1 200 OK\r\n" + html + "Connection: close\r\n\r\n<title>part</title><p>" +
                                 std::string(4096, ' ');
        send(c, text.data(), (int)text.size(), 0);
        EnterCriticalSection(&server->cs);
        server->waiting.push_back(c);
        LeaveCriticalSection(&server->cs);
    } else if (is("/once") && server->asked("/once") > 1) {   // the head of a page once, then no answer
        EnterCriticalSection(&server->cs);
        server->waiting.push_back(c);
        LeaveCriticalSection(&server->cs);
    } else if (is("/missing")) frame_server_answer(c, "404 Not Found", html, "<title>missing</title>");
    else if (is("/short")) frame_server_answer(c, "200 OK", html, "<title>short</title>");
    else if (is("/redirect")) frame_server_answer(c, "302 Found", "Location: /target\r\n", "");
    else if (is("/external")) frame_server_answer(c, "302 Found", "Location: wv2probe:redirected\r\n", "");
    else if (is("/to-worker")) frame_server_answer(c, "302 Found",
        "Location: " + server->to_worker + "\r\n", "");
    else if (is("/blocked")) frame_server_answer(c, "200 OK", html,   // ready once /slow.js is there, and loads on then
        "<title>blocked</title><script src='/slow.js'></script><script>new Image().src = '/slow.png'</script>");
    else if (is("/later-nothing")) { Sleep(1500); frame_server_answer(c, "204 No Content", "", ""); }
    else if (is("/later-download")) {
        Sleep(1500);
        frame_server_answer(c, "200 OK", "Content-Type: application/octet-stream\r\nContent-Disposition: attachment; filename=wv2-test.bin\r\n", "x");
    }
    else if (is("/nothing")) frame_server_answer(c, "204 No Content", "", "");
    else if (is("/late")) {
        frame_server_answer(c, "200 OK", html, "<title>late</title><p>x");
        InterlockedIncrement(&late_answers);
    }
    else if (is("/untitled")) frame_server_answer(c, "200 OK", html, "<p>x");
    else if (is("/cut")) {   // the connection ends before the page does
        const std::string text = "HTTP/1.1 200 OK\r\n" + html + "Content-Length: 20000\r\nConnection: close\r\n\r\n" +
                                 "<title>cut</title><p>" + std::string(4096, ' ');
        send(c, text.data(), (int)text.size(), 0);
        Sleep(200);
        shutdown(c, SD_SEND);
        closesocket(c);
        return 0;
    }
    else if (is("/away")) frame_server_answer(c, "302 Found",
        "Location: http://localhost:" + std::to_string(server->port) + "/ok?away\r\n", "");
    else if (is("/home")) frame_server_answer(c, "302 Found",
        "Location: http://127.0.0.1:" + std::to_string(server->port) + "/ok?home\r\n", "");
    else if (is("/nest")) frame_server_answer(c, "200 OK", html,
        "<p>nest<iframe src='http://127.0.0.1:" + std::to_string(server->port) + "/ok?inner'></iframe>");
    else if (is("/image")) frame_server_answer(c, "200 OK", html, "<img src='/slow.png'>");
    else if (is("/worker.js")) frame_server_answer(c, "200 OK", "Content-Type: text/javascript\r\n",
        "oninstall = () => skipWaiting(); onactivate = (e) => e.waitUntil(clients.claim());"
        "onfetch = (e) => { if (e.request.url.includes('/worker-page')) e.respondWith(new Response("
        "'<title>worker page</title>', {headers: {'Content-Type': 'text/html'}})); };");
    else if (is("/page")) frame_server_answer(c, "200 OK", html, server->page);
    else frame_server_answer(c, "200 OK", html, "<p>frame");
    return 0;
}

static DWORD WINAPI frame_server_thread(void* param)
{
    FrameServer* server = (FrameServer*)param;
    for (;;) {
        SOCKET c = accept(server->listener, nullptr, nullptr);
        if (c == INVALID_SOCKET) return 0;
        CloseHandle(CreateThread(nullptr, 0, frame_connection_thread, new FrameConnection{server, c}, 0, nullptr));
    }
}

static bool frame_server_start(FrameServer& server)
{
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return false;
    InitializeCriticalSection(&server.cs);
    server.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(server.listener, (sockaddr*)&addr, sizeof(addr)) || listen(server.listener, 16)) return false;
    int len = sizeof(addr);
    getsockname(server.listener, (sockaddr*)&addr, &len);
    server.port = ntohs(addr.sin_port);
    CloseHandle(CreateThread(nullptr, 0, frame_server_thread, &server, 0, nullptr));
    return true;
}

// ---------------------------------------------------------------------------
// The events of a navigation come in Edge's order: these are what Edge 116 gives for the same steps
// S NavigationStarting, A SourceChanged (a: the same document), L ContentLoading, H HistoryChanged,
// T DocumentTitleChanged, D DOMContentLoaded, C NavigationCompleted (+, or its WebErrorStatus)

// The lines of the host's log (WV2HOST_LOG) that begin with this; -1 without a log
static int host_log_lines(const char* begin)
{
    const wchar_t* log = _wgetenv(L"WV2HOST_LOG");
    FILE* f = log ? _wfopen((std::wstring(L"Z:") + log).c_str(), L"r") : nullptr;
    if (!f) { wprintf(L"SKIP what the host saw: no WV2HOST_LOG\n"); return -1; }
    int lines = 0;
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
        const char* text = line;
        while (*text && !islower((unsigned char)*text)) text++;   // past the time, with WV2HOST_LOG_TIMES
        if (strncmp(text, begin, strlen(begin)) == 0) lines++;
    }
    fclose(f);
    return lines;
}

// Navigations that are replaced at the moment their page comes: it may come still. Each page has to have
// the events of its own navigation.
static void test_replaced_late(View&)
{
    wprintf(L"== navigations replaced when their page comes ==\n");
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"replaced late: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port) + L"/late?";
    View w;
    if (!create_view(w, L"replaced late")) { check(false, L"replaced late: a WebView"); return; }
    ICoreWebView2_2* w2 = nullptr;
    w.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&w2);
    if (!w2) { check(false, L"replaced late: ICoreWebView2_2"); close_view(w); return; }
    std::map<UINT64, std::wstring> uris, events;
    std::wstring wrong, status;
    UINT64 shown = 0;
    EventRegistrationToken t;
    w.webview->add_NavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); args->get_NavigationId(&id);
            uris[id] = take_str(text); events[id] += L"S"; return S_OK;
        }), &t);
    w.webview->add_ContentLoading(Handler<ICoreWebView2ContentLoadingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            w.webview->get_Source(&text); args->get_NavigationId(&id);
            std::wstring source = take_str(text);
            auto end = [&](const std::wstring& u) { return u.rfind(base, 0) == 0 ? u.substr(base.size()) : u; };
            if (source != uris[id]) wrong += end(source) + L" as " + end(uris[id]) + L" ";
            events[id] += L"L"; shown = id; return S_OK;
        }), &t);
    w2->add_DOMContentLoaded(Handler<ICoreWebView2DOMContentLoadedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); events[id] += id == shown ? L"D" : L"d"; return S_OK;
        }), &t);
    w2->Release();
    w.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; int http = -1; args->get_NavigationId(&id); events[id] += L"C";
            ICoreWebView2NavigationCompletedEventArgs2* args2 = nullptr;
            args->QueryInterface(IID_ICoreWebView2NavigationCompletedEventArgs2, (void**)&args2);
            if (args2) { args2->get_HttpStatusCode(&http); args2->Release(); }
            const int expected = events[id].find(L'L') != std::wstring::npos ? 200 : 0;
            if (http != expected) status += std::to_wstring(id) + L" " + events[id] + L" " + std::to_wstring(http) + L"  ";
            return S_OK;
        }), &t);
    const int met = host_log_lines("nav_came ");
    for (int i = 0; i < 300; i++) {
        const std::wstring url = base + std::to_wstring(i);
        const LONG before = late_answers;
        w.webview->Navigate(url.c_str());
        const DWORD since = GetTickCount();
        while (late_answers == before && GetTickCount() - since < 2000) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            Sleep(0);
        }
        const DWORD pause = GetTickCount();
        while (GetTickCount() - pause < (DWORD)(i % 8)) pump_ms(1);
    }
    wait_until([&] { return !uris.empty() && uris.rbegin()->second == base + L"299" && events.rbegin()->second.back() == L'C'; }, 5000);
    pump_ms(300);
    std::map<std::wstring, int> kinds;
    for (const auto& e : events) kinds[e.second]++;
    std::wstring odd, all;
    for (const auto& k : kinds) {
        all += k.first + L" " + std::to_wstring(k.second) + L"  ";
        if (k.first != L"SLDC" && k.first != L"SLC" && k.first != L"SC") odd += k.first + L" ";
    }
    wprintf(L"  %ls\n", all.c_str());
    check(uris.size() == 300, L"replaced late: each has a NavigationId", std::to_wstring(uris.size()));
    check(wrong.empty(), L"replaced late: each page has the number of its own navigation", wrong.substr(0, 200));
    check(status.empty(), L"replaced late: HttpStatusCode is 200 for each page that came", status.substr(0, 200));
    if (met >= 0) check(host_log_lines("nav_came ") - met >= 3, L"replaced late: pages came after they were replaced",
                        std::to_wstring(host_log_lines("nav_came ") - met));
    check(odd.empty(), L"replaced late: and its events come once, in their order", odd);
    close_view(w);
}

static void test_event_order(View&)
{
    wprintf(L"== event order ==\n");
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"order: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    View w;
    if (!create_view(w, L"event order")) { check(false, L"order: a WebView"); return; }
    std::wstring heard, uri;
    int http = -1;
    std::vector<int> statuses;   // the HttpStatusCode of each completion
    std::map<UINT64, int> ids;   // events by NavigationId
    std::map<UINT64, std::wstring> uris, ends;   // what each navigation goes to, and all its completions
    bool refuse = false;
    EventRegistrationToken t;
    w.webview->add_NavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); uri = take_str(text); args->get_NavigationId(&id); ids[id]++;
            uris[id] = uri;
            if (refuse) args->put_Cancel(TRUE);
            heard += L"S"; return S_OK;
        }), &t);
    w.webview->add_SourceChanged(Handler<ICoreWebView2SourceChangedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2SourceChangedEventArgs* args) {
            BOOL document = FALSE; args->get_IsNewDocument(&document);
            heard += document ? L"A" : L"a"; return S_OK;
        }), &t);
    w.webview->add_ContentLoading(Handler<ICoreWebView2ContentLoadingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); ids[id]++;
            heard += L"L"; return S_OK;
        }), &t);
    w.webview->add_HistoryChanged(Handler<ICoreWebView2HistoryChangedEventHandler>(
        [&](ICoreWebView2*, IUnknown*) { heard += L"H"; return S_OK; }), &t);
    w.webview->add_DocumentTitleChanged(Handler<ICoreWebView2DocumentTitleChangedEventHandler>(
        [&](ICoreWebView2*, IUnknown*) { heard += L"T"; return S_OK; }), &t);
    ICoreWebView2_2* w2 = nullptr;
    w.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&w2);
    if (!w2) { check(false, L"order: ICoreWebView2_2"); close_view(w); return; }
    w2->add_DOMContentLoaded(Handler<ICoreWebView2DOMContentLoadedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); ids[id]++;
            heard += L"D"; return S_OK;
        }), &t);
    w2->Release();
    w.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            BOOL ok = FALSE; COREWEBVIEW2_WEB_ERROR_STATUS status; UINT64 id = 0;
            args->get_IsSuccess(&ok); args->get_WebErrorStatus(&status);
            args->get_NavigationId(&id); ids[id]++;
            ICoreWebView2NavigationCompletedEventArgs2* args2 = nullptr;
            args->QueryInterface(IID_ICoreWebView2NavigationCompletedEventArgs2, (void**)&args2);
            if (args2) { args2->get_HttpStatusCode(&http); args2->Release(); }
            statuses.push_back(http);
            std::wstring end = ok ? L"C+" : L"C" + std::to_wstring((int)status);
            heard += end; ends[id] += end;
            return S_OK;
        }), &t);
    auto source = [&] { LPWSTR u = nullptr; w.webview->get_Source(&u); return take_str(u); };
    auto is = [&](const wchar_t* what, const wchar_t* expected) {
        wait_until([&]{ return heard.size() >= wcslen(expected); }, 5000);
        pump_ms(500);   // and nothing after it
        check(heard == expected, (std::wstring(L"order: ") + what).c_str(), heard + L", expected " + expected);
        heard.clear();
    };

    ids.clear();
    w.webview->Navigate((base + L"/short").c_str()); is(L"a short page", L"SALHTDC+");
    check(ids.size() == 1 && ids.begin()->second == 4, L"order: with one NavigationId");
    for (int i = 0; i < 8; i++) w.webview->Navigate((base + L"/short?" + std::to_wstring(i)).c_str()),
        wait_until([&]{ return !heard.empty() && heard.back() == L'+'; }, 5000), pump_ms(100),
        check(heard == L"SALHDC+", L"order: a short page again, with the same title", heard), heard.clear();
    w.webview->Reload(); is(L"Reload", L"SLHDC+");
    exec(w, L"history.pushState({}, '', '/pushed'); 1"); is(L"pushState", L"aH");
    exec(w, L"history.replaceState({a: 1}, ''); 1"); is(L"replaceState at the same address", L"H");
    w.webview->GoBack(); is(L"GoBack in the page", L"aH");
    w.webview->Navigate((base + L"/missing").c_str()); is(L"a 404", L"SALHTDC0");
    check(http == 404, L"order: HttpStatusCode of a 404", std::to_wstring(http));
    w.webview->Navigate((base + L"/nothing").c_str()); is(L"a 204", L"SC9");
    w.webview->Navigate((base + L"/slow").c_str()); is(L"no answer yet", L"S");
    w.webview->Stop(); is(L"Stop before an answer", L"C9");
    w.webview->Navigate((base + L"/part?1").c_str()); is(L"a page that goes on loading", L"SALHT");
    w.webview->Stop(); is(L"Stop while it loads", L"C9");
    check(http == 200, L"order: HttpStatusCode of a page stopped while it loads", std::to_wstring(http));
    w.webview->Navigate((base + L"/short?p").c_str()); is(L"a page after the stop", L"SALHTDC+");
    w.webview->Navigate((base + L"/part?3").c_str()); is(L"another that goes on loading", L"SALHT");
    statuses.clear();
    w.webview->Navigate((base + L"/short?q").c_str()); is(L"replaced while it loads", L"SC+ALHTDC+");
    check(statuses == std::vector<int>({200, 200}), L"order: HttpStatusCode of both", std::to_wstring(statuses.empty() ? -1 : statuses[0]));
    w.webview->Navigate((base + L"/part?4").c_str()); is(L"a third that goes on loading", L"SALHT");
    statuses.clear();
    w.webview->NavigateToString(L"<title>text</title>"); is(L"replaced by a text", L"SALHC9TDC+");
    check(statuses == std::vector<int>({200, 0}), L"order: HttpStatusCode of these", std::to_wstring(statuses.empty() ? -1 : statuses[0]));
    DWORD begun = GetTickCount();
    w.webview->Navigate((base + L"/cut").c_str());
    wait_until([&]{ return heard.find(L'C') != std::wstring::npos; }, 5000);
    DWORD took = GetTickCount() - begun;
    is(L"a page that is cut off", L"SALHTC0");
    check(http == 200 && took < 900, L"order: its HttpStatusCode, and that it is told at once",
          std::to_wstring(http) + L" after " + std::to_wstring(took) + L" ms");
    // a page without a title has its address for one, told of once the page is there
    auto title = [&] { LPWSTR x = nullptr; w.webview->get_DocumentTitle(&x); return take_str(x); };
    const std::wstring host = base.substr(7);
    w.webview->Navigate((base + L"/untitled").c_str()); is(L"a page without a title", L"SALHDTC+");
    check(title() == host + L"/untitled", L"order: its title is its address", title());
    w.webview->Reload(); is(L"Reload of it", L"SLHDC+");
    w.webview->NavigateToString(L"<p>x"); is(L"a text without a title", L"SALHDTC+");
    check(title() == L"about:blank", L"order: the title of a text", title().substr(0, 60));
    w.webview->NavigateToString(L"<p>y"); is(L"another without a title", L"SLHDC+");
    w.webview->Navigate((base + L"/short?c").c_str()); is(L"a page with a title", L"SALHTDC+");
    w.webview->Navigate((base + L"/untitled?2").c_str()); is(L"one without again", L"SALHDTC+");
    w.webview->GoBack(); is(L"GoBack to the title", L"SALHTDC+");
    exec(w, L"document.title = ''; 1"); is(L"a title that is emptied", L"T");
    check(title() == host + L"/short?c", L"order: is the address then", title());
    w.webview->Navigate((base + L"/short?d").c_str()); is(L"a title again", L"SALHTDC+");
    w.webview->Navigate(L"about:blank"); w.webview->Navigate((base + L"/short?e").c_str());
    is(L"about:blank, and a page at once", L"SSALHDTC+ALHTDC+");
    w.webview->Navigate((base + L"/slow?2").c_str()); is(L"no answer again", L"S");
    w.webview->Navigate((base + L"/short?r").c_str()); is(L"replaced by another", L"C9SALHDC+");
    w.webview->NavigateToString(L"<title>one</title>"); is(L"NavigateToString", L"SALHTDC+");
    check(http == 0, L"order: which has no HttpStatusCode", std::to_wstring(http));
    check(uri.rfind(L"data:text/html", 0) == 0, L"order: its Uri is the data address", uri.substr(0, 40));
    check(source() == L"about:blank", L"order: its Source is about:blank", source().substr(0, 40));
    exec(w, L"chrome.webview.postMessage('from here'); 1");
    wait_until([&]{ return !w.message_sources.empty(); }, 3000);
    check(!w.message_sources.empty() && w.message_sources.back() == L"about:blank", L"order: and that of its messages",
          w.message_sources.empty() ? L"none" : w.message_sources.back().substr(0, 40));
    w.webview->NavigateToString(L"<title>two</title>"); is(L"NavigateToString again", L"SLHTDC+");
    w.webview->Navigate((base + L"/short?b").c_str()); is(L"a page after it", L"SALHTDC+");
    check(http == 200, L"order: HttpStatusCode of a page", std::to_wstring(http));
    WCHAR folder[MAX_PATH], file[MAX_PATH];
    GetTempPathW(MAX_PATH, folder);
    GetTempFileNameW(folder, L"wv2", 0, file);
    const std::wstring html = std::wstring(file) + L".html";
    if (FILE* f = _wfopen(html.c_str(), L"wb")) { fputs("<title>file</title>", f); fclose(f); }
    w.webview->Navigate(html.c_str()); is(L"a file", L"SALHTDC+");
    check(http == 0, L"order: a file has no HttpStatusCode", std::to_wstring(http));
    DeleteFileW(file); DeleteFileW(html.c_str());
    w.webview->Navigate(L"about:blank");
    wait_until([&]{ return heard.find(L'+') != std::wstring::npos; }, 5000); pump_ms(500);
    // Edge: the title of a page without one, its address, comes before C
    check(heard.rfind(L"SALHD", 0) == 0 && heard.size() == 8, L"order: about:blank", heard);
    heard.clear();

    // a page still loading is replaced: what ends for it later is not the end of the new one
    auto ended = [&](const std::wstring& to) {   // the completions of the last navigation there
        std::wstring all = L"none started";
        for (auto& u : uris) if (u.second == to) all = ends[u.first];
        return all;
    };
    auto go = [&](const std::wstring& path) { w.webview->Navigate((base + path).c_str()); };
    go(L"/part?2"); is(L"a page that goes on loading, again", L"SALHT");
    server.page = "<title>picture</title><img src='/slow.png'>";
    w.webview->Navigate((L"http://localhost:" + std::to_wstring(server.port) + L"/page").c_str());   // another process
    is(L"replaced by one that waits for a picture", L"SALHC9TD");
    server.release(); is(L"which completes with its picture", L"C+");
    go(L"/part?3"); is(L"a page that goes on loading, a third time", L"SALHT");
    go(L"/part?3"); wait_until([&]{ return heard.find(L'L') != std::wstring::npos; }, 5000); pump_ms(500);
    check(ended(base + L"/part?3").empty(), L"order: the same address again: does not complete with the first", heard);
    heard.clear(); refuse = true;
    go(L"/part?3"); is(L"and again, cancelled", L"SC14");
    refuse = false;
    w.webview->Stop(); is(L"the page there went on loading until Stop", L"C9");
    go(L"/part?4"); is(L"a page that goes on loading, a fourth time", L"SALH");
    exec(w, L"history.replaceState({}, '', '/renamed'); 1"); is(L"and changes its address", L"aH");
    w.webview->Stop(); is(L"Stop after that", L"C9");
    go(L"/part?5"); is(L"a page that goes on loading, before a reload", L"SALH");
    exec(w, L"history.replaceState({}, '', '/slow?renamed'); 1"); is(L"which changes its address", L"aH");
    w.webview->Reload();
    wait_until([&]{ return heard.find(L'S') != std::wstring::npos; }, 5000); pump_ms(1000);
    check(ended(base + L"/slow?renamed").empty(), L"order: a reload of the new address is not ended by the old page", heard);
    server.release();
    wait_until([&]{ return !ended(base + L"/slow?renamed").empty(); }, 5000); pump_ms(500);
    check(ended(base + L"/slow?renamed") == L"C+", L"order: and completes once", ended(base + L"/slow?renamed"));
    heard.clear();
    // one that is cut off while another waits for its answer: that one goes on
    heard.clear();
    w.webview->Navigate((base + L"/cut?late").c_str());
    wait_until([&]{ return heard.find(L'L') != std::wstring::npos; }, 5000);
    w.webview->Navigate((base + L"/slow?cut").c_str());
    wait_until([&]{ return !ended(base + L"/cut?late").empty(); }, 5000); pump_ms(500);
    check(!ended(base + L"/cut?late").empty() && ended(base + L"/slow?cut").empty(),
          L"order: cut off while another waits: only it has ended", heard);
    server.release();
    wait_until([&]{ return !ended(base + L"/slow?cut").empty(); }, 5000); pump_ms(500);
    check(ended(base + L"/slow?cut") == L"C+" && ended(base + L"/cut?late").size() <= 3,
          L"order: and the other completes once, with its page", heard);
    heard.clear();
    go(L"/part?6"); wait_until([&]{ return heard.find(L'H') != std::wstring::npos; }, 5000); pump_ms(300);
    w.webview->Stop(); go(L"/short?after-stop");
    wait_until([&]{ return !ended(base + L"/short?after-stop").empty(); }, 5000); pump_ms(300);
    check(ended(base + L"/part?6") == L"C9" && ended(base + L"/short?after-stop") == L"C+",
          L"order: Stop and another navigation at once", ended(base + L"/part?6"));
    heard.clear();
    go(L"/once"); is(L"a page that goes on loading, a fifth time", L"SALHT");
    go(L"/once"); is(L"its address again, without an answer", L"S");
    w.webview->Stop(); is(L"Stop ends both", L"C9C9");
    server.release();
    w.webview->Navigate(L"about:blank"); go(L"/slow?3");
    pump_ms(1500);
    check(ended(base + L"/slow?3").empty(), L"order: about:blank and another at once: no end without an answer", heard);
    server.release();
    wait_until([&]{ return !ended(base + L"/slow?3").empty(); }, 5000); pump_ms(500);
    check(ended(base + L"/slow?3") == L"C+", L"order: it completes with the answer, once", ended(base + L"/slow?3"));
    // the error page of one that failed ends after the next navigation began
    for (int i = 0; i < 5; i++) {
        const std::wstring next = L"/part?after" + std::to_wstring(i);
        heard.clear();
        w.webview->Navigate(L"http://127.0.0.1:9/");
        wait_until([&]{ return heard.find(L'C') != std::wstring::npos; }, 5000);
        go(next); wait_until([&]{ return heard.rfind(L'L') > heard.find(L'C'); }, 5000); pump_ms(500);
        check(!uris.empty() && uris.rbegin()->second == base + next && ended(base + next).empty(), L"order: a page after one that failed goes on loading", heard);
        w.webview->Stop(); wait_until([&]{ return !ended(base + next).empty(); }, 3000);
        check(ended(base + next) == L"C9", L"order: and is stopped", ended(base + next));
    }
    pump_ms(300);
    bool once = true;
    for (auto& u : uris) once = once && (ends[u.first].size() == 2 || ends[u.first] == L"C14");
    check(once && ends.size() == uris.size(), L"order: every navigation completes once");
    heard.clear();

    // later Chromium tries a page that failed again, by itself
    w.webview->Navigate(L"http://127.0.0.1:9/");
    wait_until([&]{ return heard.find(L'C') != std::wstring::npos; }, 5000);
    check(heard == L"SALHTDC0", L"order: a page that fails", heard);
    heard.clear();
    w.webview->GoBack(); wait_until([&]{ return heard.find(L'+') != std::wstring::npos; }, 5000); pump_ms(500);
    check(heard.find(L"SALH") != std::wstring::npos, L"order: GoBack from it", heard);
    server.release();
    close_view(w);
}

// The application cancels an iframe's navigation while the page around it still loads: that goes on
static void test_frame_cancel_page_loads(View& v)
{
    wprintf(L"== a cancelled iframe in a page that still loads ==\n");
    static FrameServer server;  // its threads may still use it after the section ends
    if (!frame_server_start(server)) { check(false, L"cancelled iframe: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    int cancelled = 0;
    EventRegistrationToken token;
    v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr;
            args->get_Uri(&text);
            if (take_str(text).find(L"/ok") != std::wstring::npos) return S_OK;
            args->put_Cancel(TRUE);
            cancelled++;
            return S_OK;
        }), &token);
    const struct { const wchar_t *name; const char *src; } cases[] = {
        {L"http", "'/cancel'"},
        {L"another site", "'http://localhost:' + location.port + '/cancel'"},
        {L"data:", "'data:text/html,x'"},
        {L"blob:", "URL.createObjectURL(new Blob(['x'], {type: 'text/html'}))"},
        {L"srcdoc", nullptr},
        {L"unknown scheme", "'wv2probe:x'"},
        {L"no content", "'/nothing'"},
        {L"javascript:", "'/ok'; f.onload = () => { f.onload = null; f.src = 'javascript:1'; f.src = '/cancel' }"},
        {L"after its first page, data:", "'/ok'; f.onload = () => { f.onload = null; f.src = 'data:text/html,x' }"},
        {L"after its first page, blob:", "'/ok'; f.onload = () => { f.onload = null; f.src = URL.createObjectURL(new Blob(['x'], {type: 'text/html'})) }"},
        {L"after its first page, about:blank", "'/ok'; f.onload = () => { f.onload = null; f.src = 'about:blank' }"},
        {L"after its first page, srcdoc", "'/ok'; f.onload = () => { f.onload = null; f.srcdoc = 'x' }"},
        {L"removed at once", "'/cancel'; setTimeout(() => f.remove(), 100)"},
    };
    for (auto& c : cases) {
        navigate_to_string(v, L"<p>between");
        pump_ms(300);
        cancelled = 0;
        server.page = std::string("<img src='/slow.png'><script>r='waits';"
            "fetch('/slow').then(() => r = 'arrived', () => r = 'stopped');"
            "f = document.createElement('iframe');") +
            (c.src ? std::string("f.src = ") + c.src : std::string("f.srcdoc = 'x'")) +
            ";document.body.append(f)</script>";
        v.webview->Navigate((base + L"/page").c_str());
        pump_ms(2500);
        std::wstring before = exec(v, L"r");
        size_t completed = v.completed_count();
        size_t held = server.release();
        pump_ms(1000);
        std::wstring after = exec(v, L"r");
        bool ok = !v.navs.empty() && v.navs.back().completed && v.navs.back().success;
        check(cancelled && before == L"\"waits\"" && after == L"\"arrived\"" && ok,
              (std::wstring(L"cancelled iframe, page goes on: ") + c.name).c_str(),
              L"cancelled " + std::to_wstring(cancelled) + L" " + before + L" " + after + L" held " + std::to_wstring(held) +
              L" completed " + std::to_wstring(v.completed_count() - completed) + (ok ? L" ok" : L" failed"));
    }
    v.webview->remove_FrameNavigationStarting(token);
    closesocket(server.listener);
}

// Navigations of an iframe that overlap, end early or are redirected: each one started
// completes once, under its own id. A line of the record is "S" or "C" (started, completed),
// the navigation's number in the case, and for C "ok" or the WebErrorStatus.
static void test_frame_navigation_pairs(View& v)
{
    static FrameServer server;  // its threads may still use it after the section ends
    if (!frame_server_start(server)) { check(false, L"iframe navigation: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    std::vector<UINT64> ids;
    std::wstring record;
    auto number = [&](UINT64 id) {
        for (size_t i = 0; i < ids.size(); i++) if (ids[i] == id) return std::to_wstring(i + 1);
        ids.push_back(id);
        return std::to_wstring(ids.size());
    };
    EventRegistrationToken starting_token, completed_token;
    v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); args->get_NavigationId(&id);
            std::wstring uri = take_str(text);
            if (uri.find(L"/cancel") != std::wstring::npos) args->put_Cancel(TRUE);
            record += L"S" + number(id) + L" ";
            return S_OK;
        }), &starting_token);
    v.webview->add_FrameNavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; BOOL ok = FALSE;
            COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_NavigationId(&id); args->get_IsSuccess(&ok); args->get_WebErrorStatus(&status);
            record += L"C" + number(id) + L":" + (ok ? L"ok" : std::to_wstring((int)status)) + L" ";
            return S_OK;
        }), &completed_token);

    const struct { const wchar_t *name, *html, *script, *then, *expected; } cases[] = {
        {L"cancelled first load", L"<iframe src='@/cancel'></iframe>", nullptr, nullptr, L"S1 C1:14"},
        {L"about:blank", L"<iframe src='about:blank'></iframe>", nullptr, nullptr, L"S1 C1:ok"},
        {L"no src", L"<iframe></iframe>", nullptr, nullptr, L"S1 C1:ok"},
        {L"srcdoc", L"<iframe srcdoc='x'></iframe>", nullptr, nullptr, L"S1 C1:ok"},
        {L"redirect", L"<iframe src='@/redirect'></iframe>", nullptr, nullptr, L"S1 S1 C1:ok"},
        {L"no content", L"<iframe id=f src='@/a'></iframe>", L"f.src = '@/nothing'", nullptr, L"S1 C1:ok | S2 C2:9"},
        {L"no content, then srcdoc", L"<iframe id=f src='@/a'></iframe>", L"f.src = '@/nothing'", L"f.srcdoc = 'x'", L"S1 C1:ok | S2 C2:9 | S3 C3:ok"},
        {L"replaced while waiting", L"<iframe id=f src='@/a'></iframe>", L"f.src = '@/slow'", L"f.src = '@/b'", L"S1 C1:ok | S2 | C2:9 S3 C3:ok |"},
        {L"srcdoc while waiting", L"<iframe id=f src='@/a'></iframe>", L"f.src = '@/slow'", L"f.srcdoc = 'x'", L"S1 C1:ok | S2 | C2:9 S3 C3:ok |"},
        {L"removed during its first load", L"<iframe id=f src='@/slow'></iframe>", L"f.remove()", nullptr, L"S1 | C1:9 |"},
        {L"removed while waiting", L"<iframe id=f src='@/a'></iframe>", L"f.src = '@/slow'", L"f.remove()", L"S1 C1:ok | S2 | C2:9 |"},
        {L"replaced while its images load", L"<iframe id=f></iframe>", L"f.src = '@/image'", L"f.src = '@/b'", L"S1 C1:ok | S2 | S3 C2:9 C3:ok |"},
        {L"cancelled while the page's images load", L"<iframe id=f></iframe>", L"f.src = '@/image'", L"f.src = '@/cancel'", L"S1 C1:ok | S2 | S3 C3:14 | C2:ok"},
    };
    // until no event has come for a while
    auto settle = [&] {
        for (;;) {
            size_t before = record.size();
            pump_ms(900);
            if (record.size() == before) return;
        }
    };
    auto with_base = [&](std::wstring text) {
        for (size_t at; (at = text.find(L'@')) != std::wstring::npos;) text.replace(at, 1, base);
        return text;
    };
    for (auto& c : cases) {
        navigate_to_string(v, L"<p>between");
        settle();
        ids.clear();
        record.clear();
        std::wstring html = with_base(c.html);
        server.page.assign(html.begin(), html.end());   // read only once /page is asked for
        navigate(v, base + L"/page", 3000);
        settle();
        for (const wchar_t* script : {c.script, c.then}) {
            if (!script) continue;
            record += L"| ";
            exec(v, with_base(script));
            settle();
        }
        if (server.release()) {   // the responses that were waited for
            record += L"| ";
            settle();
        }
        while (!record.empty() && record.back() == L' ') record.pop_back();
        check(record == c.expected, (std::wstring(L"iframe navigation: ") + c.name).c_str(), record);
    }
    v.webview->remove_FrameNavigationStarting(starting_token);
    v.webview->remove_FrameNavigationCompleted(completed_token);
    closesocket(server.listener);
}

// The same as test_replaced_late for an iframe: a page that comes just after the iframe went on to
// another one has the events of its own navigation.
static void test_frame_replaced_late(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"iframe replaced late: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    ICoreWebView2_4* wv4 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    if (!wv4) { check(false, L"iframe replaced late: ICoreWebView2_4"); return; }
    std::map<UINT64, std::wstring> events, uris;
    UINT64 shown = 0;
    ICoreWebView2Frame2* frame = nullptr;
    EventRegistrationToken token, t;
    wv4->add_FrameCreated(Handler<ICoreWebView2FrameCreatedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) {
            ICoreWebView2Frame* f = nullptr;
            args->get_Frame(&f);
            if (f && !frame) f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&frame);
            if (f) f->Release();
            return S_OK;
        }), &token);
    server.page = "<iframe id=f src='/a'></iframe>";
    navigate(v, base + L"/page", 5000);
    wait_until([&] { return frame != nullptr; }, 3000);
    pump_ms(500);
    wv4->remove_FrameCreated(token);
    wv4->Release();
    if (!frame) { check(false, L"iframe replaced late: the iframe"); closesocket(server.listener); return; }
    frame->add_NavigationStarting(Handler<ICoreWebView2FrameNavigationStartingEventHandler>(
        [&](ICoreWebView2Frame*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); args->get_NavigationId(&id);
            uris[id] = take_str(text); events[id] += L"S"; return S_OK;
        }), &t);
    frame->add_ContentLoading(Handler<ICoreWebView2FrameContentLoadingEventHandler>(
        [&](ICoreWebView2Frame*, ICoreWebView2ContentLoadingEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); events[id] += L"L"; shown = id; return S_OK;
        }), &t);
    frame->add_DOMContentLoaded(Handler<ICoreWebView2FrameDOMContentLoadedEventHandler>(
        [&](ICoreWebView2Frame*, ICoreWebView2DOMContentLoadedEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); events[id] += id == shown ? L"D" : L"d"; return S_OK;
        }), &t);
    frame->add_NavigationCompleted(Handler<ICoreWebView2FrameNavigationCompletedEventHandler>(
        [&](ICoreWebView2Frame*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); events[id] += L"C"; return S_OK;
        }), &t);
    // The page changes the iframe itself, at any moment from before the answer until the page is there; the
    // second time to another site, whose pages are in a process of their own. (Of those Chromium takes only
    // some 200 in a short time, and it can drop one while it starts that process.)
    for (const wchar_t* host : {L"127.0.0.1", L"localhost"}) {
        const std::wstring what = std::wstring(L"iframe replaced late, ") + host + L": ";
        const std::wstring late = std::wstring(L"http://") + host + L":" + std::to_wstring(server.port) + L"/late?iframe";
        events.clear(); uris.clear();
        const int met = host_log_lines("frame_nav_came ");
        // how long a page takes here, for the moments to lie around its coming
        exec(v, L"window.took = 0; (async () => { const f = document.getElementById('f'); const all = [];"
                L" for (let i = 0; i < 9; i++) { const t = performance.now();"
                L" await new Promise(r => { f.onload = r; f.src = '" + late + L"-' + i; }); all.push(performance.now() - t); }"
                L" f.onload = null; window.took = all.sort((a, b) => a - b)[4]; })(); 1");
        wait_until([&] { return exec(v, L"window.took > 0") == L"true"; }, 15000);
        wprintf(L"  a page takes %ls ms\n", exec(v, L"window.took").c_str());
        pump_ms(300);
        events.clear(); uris.clear();
        exec(v, L"(async () => { const f = document.getElementById('f'); for (let i = 0; i < 180; i++) {"
                L" f.src = '" + late + L"' + i; const end = performance.now() + (i * 7 % 40) / 40 * 1.5 * window.took;"
                L" while (performance.now() < end) await new Promise(r => { const c = new MessageChannel;"
                L" c.port1.onmessage = r; c.port2.postMessage(0); }); } })(); 1");
        wait_until([&] { return !uris.empty() && uris.rbegin()->second == late + L"179" && events.rbegin()->second.back() == L'C'; }, 30000);
        pump_ms(1500);   // also until the host has ended what Chromium left open
        std::map<std::wstring, int> kinds;
        std::set<std::wstring> pages;
        for (const auto& u : uris) pages.insert(u.second);
        for (const auto& e : events) {
            kinds[e.second]++;
            if (e.second != L"SLDC" && e.second != L"SLC" && e.second != L"SC")
                wprintf(L"  %ls: id %llu %ls\n", e.second.c_str(), e.first, uris[e.first].c_str());
        }
        std::wstring odd, all;
        for (const auto& k : kinds) {
            all += k.first + L" " + std::to_wstring(k.second) + L"  ";
            if (k.first != L"SLDC" && k.first != L"SLC" && k.first != L"SC") odd += k.first + L" ";
        }
        wprintf(L"  %ls\n", all.c_str());
        check(pages.size() >= 175 && uris.size() == pages.size(), (what + L"each starts once").c_str(),
              std::to_wstring(uris.size()) + L" for " + std::to_wstring(pages.size()) + L" pages");
        // (not always the last navigation: Chromium gives that up if the page before comes at that moment)
        check(events[shown] == L"SLDC", (what + L"the page there at the end has all its events").c_str(), events[shown]);
        if (met >= 0 && host == std::wstring(L"localhost"))
            check(host_log_lines("frame_nav_came ") - met >= 1, (what + L"pages came after they were replaced").c_str());
        check(odd.empty(), (what + L"events come once, in their order").c_str(), odd);
    }
    frame->Release();
    closesocket(server.listener);
}

// An iframe's page is loading, and the iframe goes to something that comes to nothing. The page stays, and has
// all its events, also if it gets ready while the other navigation is on its way.
static void test_frame_replaced_by_nothing(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"iframe replaced by nothing: local server starts"); return; }
    const std::wstring port = L":" + std::to_wstring(server.port);
    ICoreWebView2_4* wv4 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    if (!wv4) { check(false, L"iframe replaced by nothing: ICoreWebView2_4"); return; }
    static std::vector<UINT64> ids;
    static std::wstring record;
    static ICoreWebView2Frame2* frame;
    frame = nullptr;
    static auto number = [](UINT64 id) {
        for (size_t i = 0; i < ids.size(); i++) if (ids[i] == id) return std::to_wstring(i + 1);
        ids.push_back(id);
        return std::to_wstring(ids.size());
    };
    EventRegistrationToken created, download, t;
    wv4->add_DownloadStarting(Handler<ICoreWebView2DownloadStartingEventHandler>(   // nothing is to be saved
        [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) {
            args->put_Cancel(TRUE); args->put_Handled(TRUE); return S_OK;
        }), &download);
    wv4->add_FrameCreated(Handler<ICoreWebView2FrameCreatedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) {
            ICoreWebView2Frame* f = nullptr;
            args->get_Frame(&f);
            if (f && !frame) f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&frame);
            if (f) f->Release();
            return S_OK;
        }), &created);
    server.page = "<iframe id=f src='/a'></iframe>";
    navigate(v, L"http://127.0.0.1" + port + L"/page", 30000);
    wait_until([] { return frame != nullptr; }, 5000);
    pump_ms(500);
    if (!frame) { check(false, L"iframe replaced by nothing: the iframe"); wv4->Release(); closesocket(server.listener); return; }
    frame->add_NavigationStarting(Handler<ICoreWebView2FrameNavigationStartingEventHandler>(
        [](ICoreWebView2Frame*, ICoreWebView2NavigationStartingEventArgs* args) {
            LPWSTR text = nullptr; UINT64 id = 0;
            args->get_Uri(&text); args->get_NavigationId(&id);
            if (take_str(text).find(L"/cancel") != std::wstring::npos) args->put_Cancel(TRUE);
            record += L"S" + number(id) + L" "; return S_OK;
        }), &t);
    frame->add_ContentLoading(Handler<ICoreWebView2FrameContentLoadingEventHandler>(
        [](ICoreWebView2Frame*, ICoreWebView2ContentLoadingEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); record += L"L" + number(id) + L" "; return S_OK;
        }), &t);
    frame->add_DOMContentLoaded(Handler<ICoreWebView2FrameDOMContentLoadedEventHandler>(
        [](ICoreWebView2Frame*, ICoreWebView2DOMContentLoadedEventArgs* args) {
            UINT64 id = 0; args->get_NavigationId(&id); record += L"D" + number(id) + L" "; return S_OK;
        }), &t);
    frame->add_NavigationCompleted(Handler<ICoreWebView2FrameNavigationCompletedEventHandler>(
        [](ICoreWebView2Frame*, ICoreWebView2NavigationCompletedEventArgs* args) {
            UINT64 id = 0; BOOL ok = FALSE;
            args->get_NavigationId(&id); args->get_IsSuccess(&ok);
            record += L"C" + number(id) + (ok ? L"+ " : L"- "); return S_OK;
        }), &t);
    auto go = [&](const std::wstring& url) { exec(v, L"document.getElementById('f').src = '" + url + L"'; 1"); };
    for (const wchar_t* page : {L"127.0.0.1", L"localhost"}) for (const wchar_t* next : {L"127.0.0.1", L"localhost"})
    for (const wchar_t* what : {L"/later-nothing", L"/later-download", L"/cancel"}) {
        const std::wstring name = std::wstring(L"iframe replaced by nothing: ") + page + L", then " + next + what;
        go(std::wstring(L"http://") + page + port + L"/a"); pump_ms(500);
        ids.clear(); record.clear();
        go(std::wstring(L"http://") + page + port + L"/blocked");
        wait_until([] { return record.find(L"L1") != std::wstring::npos; }, 5000); pump_ms(300);
        check(record == L"S1 L1 ", (name + L": the page has begun").c_str(), record);
        go(std::wstring(L"http://") + next + port + what);
        wait_until([] { return record.find(L"S2") != std::wstring::npos; }, 3000); pump_ms(500);
        const bool under_way = record.find(L"C2") == std::wstring::npos;
        server.release();   // the page gets ready now
        wait_until([] { return record.find(L"D1") != std::wstring::npos; }, 700);
        const std::wstring ready = record;
        // In the process of the page around it, Chromium ends the loading page before it goes on, as in Edge
        // (which does not raise DOMContentLoaded then).
        const bool ended = std::wstring(page) == L"127.0.0.1";
        if (!ended) check(ready.find(L"D1") != std::wstring::npos && ready.find(L"C1") == std::wstring::npos,
              (name + L": DOMContentLoaded at once").c_str(), ready + (under_way ? L"(the other was under way)" : L""));
        wait_until([] { return record.find(L"C2") != std::wstring::npos; }, 4000); pump_ms(300);
        server.release();   // its picture
        wait_until([] { return record.find(L"C1") != std::wstring::npos; }, 3000); pump_ms(500);
        const bool cancel = std::wstring(what) == L"/cancel";
        check(record == (ended ? L"S1 L1 D1 C1+ S2 C2- " : cancel ? L"S1 L1 S2 C2- D1 C1+ " : L"S1 L1 S2 D1 C2- C1+ "), (name + L": all events, once").c_str(), record);
    }
    wv4->remove_FrameCreated(created);
    wv4->remove_DownloadStarting(download);
    wv4->Release();
    frame->Release();
    closesocket(server.listener);
}

// ---------------------------------------------------------------------------
// A NavigationStarting handler that pumps messages for a while (a dialog of the application):
// nothing completes on its thread meanwhile, and the browser goes on for the others

struct OtherThread {
    std::wstring folder;
    volatile LONG ready = 0, stop = 0, during = 0;
    DWORD worst = 0;      // the longest ExecuteScript while during is set
    int calls = 0;
};

static DWORD WINAPI other_thread(void* param)
{
    OtherThread* t = (OtherThread*)param;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    HRESULT result = E_PENDING;
    CreateCoreWebView2EnvironmentWithOptions(nullptr, t->folder.c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>([&](HRESULT hr, ICoreWebView2Environment* e) {
            result = hr;
            if (e) { env = e; e->AddRef(); }
            return S_OK;
        }));
    wait_until([&]{ return result != E_PENDING; }, 30000);
    HWND hwnd = CreateWindowExW(0, L"Wv2BehaviorTestWnd", L"other thread", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 500, 80,
                                400, 300, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (env) {
        result = E_PENDING;
        env->CreateCoreWebView2Controller(hwnd, Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2Controller* c) {
                result = hr;
                if (c) { controller = c; c->AddRef(); }
                return S_OK;
            }));
        wait_until([&]{ return result != E_PENDING; }, 30000);
    }
    if (controller) {
        controller->put_Bounds(client_area(hwnd));
        controller->get_CoreWebView2(&webview);
    }
    InterlockedExchange(&t->ready, webview ? 1 : -1);
    while (webview && !t->stop) {
        bool done = false, during = t->during != 0;
        DWORD start = GetTickCount();
        webview->ExecuteScript(L"1", Handler<ICoreWebView2ExecuteScriptCompletedHandler>([&](HRESULT, LPCWSTR) {
            done = true;
            return S_OK;
        }));
        wait_until([&]{ return done; }, 20000);
        if (during) {
            t->calls++;
            if (GetTickCount() - start > t->worst) t->worst = GetTickCount() - start;
        }
        pump_ms(20);
    }
    if (webview) webview->Release();
    if (controller) { controller->Close(); controller->Release(); }
    if (env) env->Release();
    DestroyWindow(hwnd);
    CoUninitialize();
    return 0;
}

static void test_navigation_handler_pumps(View& v)
{
    LPWSTR folder = nullptr;
    ICoreWebView2Environment7* env7 = nullptr;
    g_env->QueryInterface(IID_ICoreWebView2Environment7, (void**)&env7);
    if (env7) { env7->get_UserDataFolder(&folder); env7->Release(); }
    OtherThread other;
    other.folder = take_str(folder);
    View second;
    check(create_view(second, L"second view"), L"handler pumps: a second view");
    HANDLE thread = CreateThread(nullptr, 0, other_thread, &other, 0, nullptr);
    wait_until([&]{ return other.ready != 0; }, 60000);
    check(other.ready == 1, L"handler pumps: a view on another thread");
    navigate_to_string(v, L"<p>first");
    navigate_to_string(second, L"<title>second</title>");

    std::vector<std::wstring> order;
    bool in_handler = false, completed_in_handler = false, cancel = false;
    auto run = [&](View& view, const wchar_t* name) {
        view.webview->ExecuteScript(L"1", Handler<ICoreWebView2ExecuteScriptCompletedHandler>(
            [&, name](HRESULT, LPCWSTR) {
                completed_in_handler |= in_handler;
                order.push_back(name);
                return S_OK;
            }));
    };
    EventRegistrationToken token;
    second.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) {
            completed_in_handler |= in_handler;
            order.push_back(L"navigation");
            return S_OK;
        }), &token);
    auto handler = [&](ICoreWebView2NavigationStartingEventArgs* args) {
        if (in_handler) return;
        in_handler = true;
        InterlockedExchange(&other.during, 1);
        run(second, L"second");
        run(v, L"same");
        second.webview->NavigateToString(L"<title>again</title>");
        pump_ms(3000);
        InterlockedExchange(&other.during, 0);
        if (cancel) args->put_Cancel(TRUE);
        in_handler = false;
    };
    for (int i = 0; i < 2; i++) {
        const std::wstring what = i ? L"FrameNavigationStarting: " : L"NavigationStarting: ";
        order.clear();
        completed_in_handler = false;
        other.worst = other.calls = 0;
        EventRegistrationToken frame_token;
        if (i) v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) { handler(args); return S_OK; }), &frame_token);
        else v.on_starting = handler;
        check(navigate_to_string(v, i ? L"<iframe src='data:text/html,x'></iframe>" : L"<title>new page</title>"),
              (what + L"the navigation completes").c_str());
        v.on_starting = nullptr;
        if (i) v.webview->remove_FrameNavigationStarting(frame_token);
        wait_until([&]{ return order.size() == 3; }, 5000);
        check(!completed_in_handler, (what + L"nothing completes on the handler's thread while it runs").c_str());
        std::wstring all;
        for (auto& o : order) all += o + L" ";
        check(order.size() == 3, (what + L"it all completes afterwards").c_str(), all);
        check(all.find(L"second") < all.find(L"navigation"), (what + L"in order").c_str(), all);
        check(other.calls > 10 && other.worst < 1000, (what + L"a view on another thread goes on meanwhile").c_str(),
              std::to_wstring(other.calls) + L" calls, worst " + std::to_wstring(other.worst) + L" ms");
    }

    // the decision after the wait still counts, and closing the view in the handler is fine
    cancel = true;
    v.on_starting = handler;
    size_t n = v.navs.size();
    navigate_to_string(v, L"<title>unwanted</title>");
    v.on_starting = nullptr;
    check(exec(v, L"document.title") == L"\"new page\"" || exec(v, L"document.title") == L"\"\"",
          L"handler pumps: a navigation cancelled afterwards does not load", exec(v, L"document.title"));
    check(v.navs.size() == n + 1 && v.navs[n].completed && !v.navs[n].success &&
          v.navs[n].status == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED,
          L"handler pumps: and completes as cancelled");

    View closing;
    if (create_view(closing, L"closed in its handler")) {
        bool called = false;
        closing.on_starting = [&](ICoreWebView2NavigationStartingEventArgs*) {
            pump_ms(200);
            closing.controller->Close();
            pump_ms(200);
            called = true;
        };
        closing.webview->NavigateToString(L"x");
        wait_until([&]{ return called; }, 5000);
        closing.on_starting = nullptr;
        close_view(closing);
        check(called && exec(second, L"2") == L"2", L"handler pumps: closing the view in its handler");
    }
    InterlockedExchange(&other.stop, 1);
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 20000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) pump_ms(10);
    CloseHandle(thread);
    close_view(second);
}

// A cancelled navigation does not load, wherever its page would come from
static void test_cancel_worker_page(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"cancel: local server starts"); return; }
    // an application's own use of the DevTools domain that tells of workers
    ICoreWebView2DevToolsProtocolEventReceiver* receiver = nullptr;
    EventRegistrationToken told_token;
    int told = 0;
    std::wstring last;
    v.webview->GetDevToolsProtocolEventReceiver(L"ServiceWorker.workerRegistrationUpdated", &receiver);
    receiver->add_DevToolsProtocolEventReceived(Handler<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args) {
            LPWSTR json = nullptr;
            args->get_ParameterObjectAsJson(&json);
            last = take_str(json);
            told++;
            return S_OK;
        }), &told_token);
    auto workers = [&](const wchar_t* method) {
        bool done = false;
        v.webview->CallDevToolsProtocolMethod(method, L"{}", Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [&](HRESULT, LPCWSTR) { done = true; return S_OK; }));
        wait_until([&]{ return done; }, 5000);
        pump_ms(300);
    };
    // the second site is reached from the first: the browser still tells of its worker
    for (const wchar_t* host : {L"127.0.0.1", L"localhost"}) {
    const std::wstring base = L"http://" + std::wstring(host) + L":" + std::to_wstring(server.port);
    server.page = "<title>start</title>";
    navigate(v, base + L"/page");
    std::wstring r = exec_async(v, L"navigator.serviceWorker.register('/worker.js').then(() => navigator.serviceWorker.ready)"
                                   L".then(() => new Promise((f) => navigator.serviceWorker.controller ? f() :"
                                   L" navigator.serviceWorker.oncontrollerchange = f)).then(() => window.__r = 'controlled',"
                                   L" (e) => window.__r = String(e));");
    check(r == L"\"controlled\"", L"cancel: a service worker controls the page", r);
    check(!told, L"workers: an application that did not ask is told nothing");
    for (int i = 0; i < 2; i++) {
        told = 0;
        workers(L"ServiceWorker.enable");
        check(told && last.find(base) != std::wstring::npos, L"workers: one that asks is told of those there are", last);
        workers(L"ServiceWorker.disable");
    }
    told = 0;
    navigate(v, base + L"/worker-page?allowed");
    r = exec(v, L"document.title");
    check(r == L"\"worker page\"", L"cancel: the worker answers a navigation", r);
    navigate(v, base + L"/page");
    for (int wait : {0, 1500}) {
        v.on_starting = [&](ICoreWebView2NavigationStartingEventArgs* args) {
            if (wait) pump_ms(wait);
            args->put_Cancel(TRUE);
        };
        size_t n = v.navs.size();
        navigate(v, base + L"/worker-page");
        v.on_starting = nullptr;
        pump_ms(700);
        r = exec(v, L"document.title + ' ' + location.pathname");
        check(r == L"\"start /page\"", wait ? L"cancel: a worker's page does not load, after a wait"
                                            : L"cancel: a worker's page does not load", r);
        check(v.navs.size() > n && v.navs[n].completed && !v.navs[n].success, L"cancel: and completes as failed");
        if (r != L"\"start /page\"") navigate(v, base + L"/page");
    }
    // the same page in an iframe, and in another view of the profile
    {
        EventRegistrationToken frame_token;
        int asked = 0;
        v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
                asked++;
                pump_ms(700);
                args->put_Cancel(TRUE);
                return S_OK;
            }), &frame_token);
        exec(v, L"window.f = document.createElement('iframe'); f.src = '/worker-page'; document.body.append(f); 1");
        wait_until([&]{ return asked > 0; }, 5000);
        pump_ms(700);
        v.webview->remove_FrameNavigationStarting(frame_token);
        r = exec(v, L"String(f.contentDocument && f.contentDocument.title)");
        check(asked == 1 && r != L"\"worker page\"", L"cancel: a worker's page does not load in an iframe", r);
        View other;
        if (create_view(other, L"cancel: another view")) {
            navigate_to_string(other, L"<title>other</title>");
            other.on_starting = [&](ICoreWebView2NavigationStartingEventArgs* args) { pump_ms(700); args->put_Cancel(TRUE); };
            navigate(other, base + L"/worker-page");
            pump_ms(700);
            other.on_starting = nullptr;
            r = exec(other, L"document.title");
            check(r == L"\"other\"", L"cancel: a worker's page does not load in another view", r);
            close_view(other);
        }
    }
    }
    // a redirect to a site with a worker, from one without: another port is another site
    static FrameServer plain;
    if (!frame_server_start(plain)) check(false, L"cancel: second server starts");
    else {
        const std::wstring port = std::to_wstring(plain.port);
        plain.page = server.page;
        plain.to_worker = "http://127.0.0.1:" + std::to_string(server.port) + "/worker-page";
        navigate(v, L"http://127.0.0.1:" + port + L"/page");
        for (int cancelled : {1, 2}) {
            int calls = 0;
            v.on_starting = [&](ICoreWebView2NavigationStartingEventArgs* args) {
                pump_ms(500);
                if (++calls == cancelled) args->put_Cancel(TRUE);
            };
            navigate(v, L"http://127.0.0.1:" + port + L"/to-worker");
            pump_ms(700);
            v.on_starting = nullptr;
            std::wstring r = exec(v, L"location.host + ' ' + document.title");
            check(calls == cancelled && r == L"\"127.0.0.1:" + port + L" start\"",
                  cancelled == 1 ? L"cancel: a redirect to a worker's page" : L"cancel: a worker's page after a redirect",
                  r + L" calls " + std::to_wstring(calls));
        }
        closesocket(plain.listener);
        navigate(v, L"http://127.0.0.1:" + std::to_wstring(server.port) + L"/page");
    }
    exec_async(v, L"navigator.serviceWorker.getRegistrations().then((l) => Promise.all(l.map((x) => x.unregister())))"
                  L".then(() => window.__r = 1);");
    receiver->remove_DevToolsProtocolEventReceived(told_token);
    receiver->Release();
    closesocket(server.listener);
}

// An iframe of another site has a process of its own. Scripts, messages and host objects reach
// it as they reach any other.
static void test_cross_site_frames(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"cross-site iframe: server"); return; }
    const std::string port = std::to_string(server.port);
    const std::wstring base = L"http://127.0.0.1:" + std::wstring(port.begin(), port.end());
    static std::vector<ICoreWebView2Frame*> frames;
    static std::wstring log;
    EventRegistrationToken created_token, message_token;
    ICoreWebView2_4* v4 = nullptr;
    if (FAILED(v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&v4))) { check(false, L"cross-site iframe: ICoreWebView2_4"); return; }
    v4->add_FrameCreated(Handler<ICoreWebView2FrameCreatedEventHandler>([](ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* a) {
        ICoreWebView2Frame* f = nullptr;
        ICoreWebView2Frame2* f2 = nullptr;
        EventRegistrationToken t;
        a->get_Frame(&f);
        frames.push_back(f);
        if (SUCCEEDED(f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&f2))) {
            f2->add_WebMessageReceived(Handler<ICoreWebView2FrameWebMessageReceivedEventHandler>(
                [](ICoreWebView2Frame* f, ICoreWebView2WebMessageReceivedEventArgs* e) {
                    LPWSTR j = nullptr, source = nullptr;
                    e->get_WebMessageAsJson(&j);
                    e->get_Source(&source);
                    log += L"[" + std::wstring(j ? j : L"") + L" " + (source ? source : L"") + L" #" +
                           std::to_wstring(std::find(frames.begin(), frames.end(), f) - frames.begin()) + L"]";
                    CoTaskMemFree(j);
                    CoTaskMemFree(source);
                    return S_OK;
                }), &t);
            f2->Release();
        }
        return S_OK;
    }), &created_token);
    v.webview->add_WebMessageReceived(Handler<ICoreWebView2WebMessageReceivedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* e) {
            LPWSTR j = nullptr;
            e->get_WebMessageAsJson(&j);
            log += L"[page " + std::wstring(j ? j : L"") + L"]";
            CoTaskMemFree(j);
            return S_OK;
        }), &message_token);
    std::wstring script_id;
    bool added = false;
    v.webview->AddScriptToExecuteOnDocumentCreated(
        L"window.injected = (window.injected || 0) + 1; window.early = !document.querySelector('p');"
        L" if (window !== top) chrome.webview.postMessage('document script');",
        Handler<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>([&](HRESULT, LPCWSTR id) {
            script_id = id ? id : L"";
            added = true;
            return S_OK;
        }));
    wait_until([&]{ return added; }, 3000);
    auto run = [&](ICoreWebView2Frame* f, LPCWSTR js) -> std::wstring {
        auto result = std::make_shared<std::wstring>(L"no answer");
        ICoreWebView2Frame2* f2 = nullptr;
        if (FAILED(f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&f2))) return L"no frame2";
        f2->ExecuteScript(js, Handler<ICoreWebView2ExecuteScriptCompletedHandler>([result](HRESULT hr, LPCWSTR r) {
            *result = FAILED(hr) ? L"failed" : r ? r : L"null";
            return S_OK;
        }));
        f2->Release();
        wait_until([&]{ return *result != L"no answer"; }, 4000);
        return *result;
    };
    auto post = [&](ICoreWebView2Frame* f, LPCWSTR text) {
        ICoreWebView2Frame2* f2 = nullptr;
        if (SUCCEEDED(f->QueryInterface(IID_ICoreWebView2Frame2, (void**)&f2))) { f2->PostWebMessageAsString(text); f2->Release(); }
    };
    auto clear = [&]{ for (auto f : frames) f->Release(); frames.clear(); log.clear(); };
    const std::string other = "http://localhost:" + port, same = "http://127.0.0.1:" + port;
    const std::wstring wother(other.begin(), other.end());
    server.page = "<title>start</title><iframe name=a src='" + other + "/ok'></iframe><iframe name=b src='" + other + "/ok?b'></iframe>";
    navigate(v, base + L"/page");
    wait_until([&]{ return frames.size() == 2 && log.find(L'[') != log.rfind(L'['); }, 5000);
    check(frames.size() == 2, L"cross-site iframe: FrameCreated", std::to_wstring(frames.size()));
    check(log.find(L"[\"document script\" " + wother + L"/ok #0]") != std::wstring::npos &&
          log.find(L"[\"document script\" " + wother + L"/ok?b #1]") != std::wstring::npos && log.find(L"[page") == std::wstring::npos,
          L"cross-site iframe: a message of each, from its frame object", log);
    if (frames.size() == 2) {
        ICoreWebView2Frame *a = frames[0], *b = frames[1];
        std::wstring r = run(a, L"[location.search, window.injected, window.early]") + run(b, L"[location.search, window.injected, window.early]");
        check(r == L"[\"\",1,true][\"?b\",1,true]", L"cross-site iframe: document script and ExecuteScript, each in its own", r);
        r = run(a, L"navigator.userAgent.includes('Edg/') && navigator.userAgent") ;
        check(r == exec(v, L"navigator.userAgent"), L"cross-site iframe: the page's user agent", r);
        run(a, L"chrome.webview.addEventListener('message', (e) => chrome.webview.postMessage('a got ' + e.data)); 1");
        run(b, L"chrome.webview.addEventListener('message', (e) => chrome.webview.postMessage('b got ' + e.data)); 1");
        log.clear();
        post(b, L"hello");
        pump_ms(600);
        check(log == L"[\"b got hello\" " + wother + L"/ok?b #1]", L"cross-site iframe: PostWebMessage reaches one", log);
        VARIANT value;
        VariantInit(&value);
        value.vt = VT_DISPATCH;
        value.pdispVal = nullptr;
        CLSID clsid;
        if (SUCCEEDED(CLSIDFromProgID(L"Scripting.Dictionary", &clsid)))
            CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IDispatch, (void**)&value.pdispVal);
        const std::wstring allowed = wother;
        LPCWSTR origins[] = {allowed.c_str()};
        HRESULT hr = a->AddHostObjectToScriptWithOrigins(L"thing", &value, 1, origins);
        VariantClear(&value);
        log.clear();
        run(a, L"chrome.webview.hostObjects.thing.Count.then((x) => chrome.webview.postMessage(x), (x) => chrome.webview.postMessage('no: ' + x)); 1");
        pump_ms(600);
        check(SUCCEEDED(hr) && log == L"[0 " + wother + L"/ok #0]", L"cross-site iframe: host object", log);
        log.clear();
        // to the page's own site and back: other processes, the same iframe
        const std::wstring wsame(same.begin(), same.end());
        exec(v, L"document.querySelector('iframe').src = '" + wsame + L"/ok?same'");
        pump_ms(1000);
        r = run(a, L"[location.search, window.injected, typeof chrome.webview]");
        exec(v, L"document.querySelector('iframe').src = '" + wother + L"/ok?back'");
        pump_ms(1000);
        r += run(a, L"[location.search, window.injected, typeof chrome.webview]");
        check(r == L"[\"?same\",1,\"object\"][\"?back\",1,\"object\"]", L"cross-site iframe: to the page's site and back", r);
    }
    // Iframes of the same name, or without one, are told apart, also when one takes another's
    // name before it goes to another site
    for (int kind = 0; kind < 3; kind++) {
        const char* names[] = {"name=x", "", "name=x"};
        clear();
        server.page = "<title>start</title><iframe " + std::string(names[kind]) + " src='" + other + "/ok?1'></iframe><iframe " +
                      std::string(kind == 2 ? "name=y" : names[kind]) + " src='" + other + "/ok?2'></iframe>";
        navigate(v, base + L"/page?" + std::to_wstring(kind));
        wait_until([&]{ return frames.size() == 2 && log.find(L"/ok?1 #0]") != std::wstring::npos && log.find(L"/ok?2 #1]") != std::wstring::npos; }, 5000);
        pump_ms(300);
        const std::wstring what = kind == 0 ? L"same name" : kind == 1 ? L"no name" : L"taken name";
        if (frames.size() != 2) { check(false, (L"cross-site iframe: two frames, " + what).c_str(), std::to_wstring(frames.size())); continue; }
        std::wstring r = run(frames[0], L"location.search") + run(frames[1], L"location.search");
        check(r == L"\"?1\"\"?2\"", (L"cross-site iframe: told apart, " + what).c_str(), r);
        if (kind == 2) run(frames[1], L"window.name = 'x'; 1");
        exec(v, L"document.querySelectorAll('iframe')[1].contentWindow.location = '" + std::wstring(same.begin(), same.end()) + L"/ok?3'");
        pump_ms(1000);
        r = run(frames[0], L"location.search") + run(frames[1], L"location.search");
        check(r == L"\"?1\"\"?3\"", (L"cross-site iframe: told apart after one went to another site, " + what).c_str(), r);
        exec(v, L"document.querySelectorAll('iframe')[1].contentWindow.location = '" + wother + L"/ok?4'");
        pump_ms(1000);
        r = run(frames[0], L"location.search") + run(frames[1], L"location.search");
        check(r == L"\"?1\"\"?4\"", (L"cross-site iframe: and back, " + what).c_str(), r);
    }
    // two iframes that a redirect sends to another site, at the same time
    clear();
    server.page = "<title>start</title><iframe src='/ok?1'></iframe><iframe src='" + other + "/ok?2'></iframe>";
    navigate(v, base + L"/page?redirect");
    wait_until([&]{ return frames.size() == 2 && log.find(L"/ok?1 #0]") != std::wstring::npos && log.find(L"/ok?2 #1]") != std::wstring::npos; }, 5000);
    if (frames.size() == 2) {
        log.clear();
        exec(v, L"{ const f = document.querySelectorAll('iframe'); f[0].src = '/away'; f[1].src = '" + wother + L"/home'; } 1");
        pump_ms(1500);
        std::wstring r = run(frames[0], L"[location.search, window.injected]") + run(frames[1], L"[location.search, window.injected]");
        check(r == L"[\"?away\",1][\"?home\",1]" && frames.size() == 2, L"cross-site iframe: redirected to another site", r);
        check(log.find(wother + L"/ok?away #0]") != std::wstring::npos && log.find(L"/ok?home #1]") != std::wstring::npos,
              L"cross-site iframe: messages after a redirect", log);
        // a navigation to another site that has no page leaves the one there
        exec(v, L"document.querySelectorAll('iframe')[1].contentWindow.location = '" + wother + L"/nothing'; 1");
        pump_ms(800);
        r = run(frames[1], L"location.search");
        check(r == L"\"?home\"" && frames.size() == 2, L"cross-site iframe: 204 of another site keeps the page", r);
    } else check(false, L"cross-site iframe: two frames before a redirect");
    // an iframe in one of another site has them too
    clear();
    {
        std::wstring id;
        bool done = false;
        v.webview->AddScriptToExecuteOnDocumentCreated(
            L"if (location.search === '?inner') parent.postMessage([window.injected, typeof chrome.webview], '*');"
            L" else window.addEventListener('message', (e) => { window.inner = e.data; });",
            Handler<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>([&](HRESULT, LPCWSTR i) {
                id = i ? i : L"";
                done = true;
                return S_OK;
            }));
        wait_until([&]{ return done; }, 3000);
        server.page = "<title>start</title><iframe src='" + other + "/nest'></iframe>";
        navigate(v, base + L"/page?nest");
        wait_until([&]{ return !frames.empty(); }, 3000);
        pump_ms(1000);
        std::wstring r = frames.empty() ? L"no frame" : run(frames[0], L"window.inner");
        check(r == L"[1,\"object\"]", L"cross-site iframe: an iframe in it", r);
        v.webview->RemoveScriptToExecuteOnDocumentCreated(id.c_str());
        // removed while the iframe is there: not in its next page, in the same process
        v.webview->RemoveScriptToExecuteOnDocumentCreated(script_id.c_str());
        if (!frames.empty()) {
            run(frames[0], L"location = '/ok?next'; 1");
            pump_ms(800);
            r = run(frames[0], L"[location.search, typeof window.injected, typeof chrome.webview]");
            // (Edge goes on running it in such an iframe)
            check(r == L"[\"?next\",\"undefined\",\"object\"]" || r == L"[\"?next\",\"number\",\"object\"]", L"cross-site iframe: a script removed while it is there", r);
        }
    }
    // the application's own Target.setAutoAttach, next to all this
    {
        static int attached, detached;
        attached = detached = 0;
        ICoreWebView2DevToolsProtocolEventReceiver *on = nullptr, *off = nullptr;
        EventRegistrationToken on_token, off_token;
        v.webview->GetDevToolsProtocolEventReceiver(L"Target.attachedToTarget", &on);
        v.webview->GetDevToolsProtocolEventReceiver(L"Target.detachedFromTarget", &off);
        on->add_DevToolsProtocolEventReceived(Handler<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs*) { attached++; return S_OK; }), &on_token);
        off->add_DevToolsProtocolEventReceived(Handler<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs*) { detached++; return S_OK; }), &off_token);
        auto call = [&](LPCWSTR params) {
            bool done = false;
            v.webview->CallDevToolsProtocolMethod(L"Target.setAutoAttach", params,
                Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([&](HRESULT, LPCWSTR) { done = true; return S_OK; }));
            wait_until([&]{ return done; }, 3000);
        };
        pump_ms(300);
        const int before = attached;
        call(L"{\"autoAttach\":true,\"waitForDebuggerOnStart\":false,\"flatten\":true}");
        pump_ms(500);
        check(before == 0 && attached == 1, L"cross-site iframe: the application's auto-attach reports the one there",
              std::to_wstring(before) + L" " + std::to_wstring(attached));
        for (int on_now = 1; on_now >= 0; on_now--) {
            if (!on_now) call(L"{\"autoAttach\":false,\"waitForDebuggerOnStart\":false,\"flatten\":true}");
            clear();
            attached = 0;
            server.page = "<title>start</title><iframe src='" + other + "/ok?auto'></iframe>";
            navigate(v, base + L"/page?auto" + std::to_wstring(on_now));
            wait_until([&]{ return !frames.empty(); }, 3000);
            pump_ms(800);
            std::wstring r = frames.empty() ? L"no frame" : run(frames[0], L"[location.search, typeof chrome.webview]");
            check(r == L"[\"?auto\",\"object\"]" && attached == on_now,
                  on_now ? L"cross-site iframe: with the application's auto-attach" : L"cross-site iframe: after it is turned off",
                  r + L" " + std::to_wstring(attached));
            if (on_now) check(detached == 1, L"cross-site iframe: the application's auto-attach reports one that went",
                              std::to_wstring(detached));
        }
        on->remove_DevToolsProtocolEventReceived(on_token);
        off->remove_DevToolsProtocolEventReceived(off_token);
        on->Release();
        off->Release();
    }
    // an iframe that keeps navigating, to addresses without a page, while others are added
    clear();
    {
        server.page = "<title>start</title><iframe src='" + other + "/ok?busy'></iframe>";
        navigate(v, base + L"/page?busy");
        wait_until([&]{ return !frames.empty(); }, 3000);
        pump_ms(500);
        if (!frames.empty()) run(frames[0], L"setInterval(() => { location = '/nothing?' + Math.random(); chrome.webview.postMessage('busy'); }, 1); 1");
        exec(v, L"let n = 0; const t = setInterval(() => { if (++n > 40) return clearInterval(t);"
                L" const f = document.createElement('iframe'); f.src = '/ok?new' + n; document.body.append(f); }, 15); 1");
        wait_until([&]{ return frames.size() == 41; }, 8000);
        pump_ms(1500);
        check(frames.size() == 41, L"cross-site iframe: iframes added next to a busy one", std::to_wstring(frames.size()));
        size_t wrong = 0, messages = 0;
        for (size_t at = 0; (at = log.find(L"[\"busy\" ", at)) != std::wstring::npos; at++, messages++)
            if (log.compare(at + 8, wother.size() + 12, wother + L"/ok?busy #0]") != 0) wrong++;
        check(messages > 0 && wrong == 0, L"cross-site iframe: a busy one's messages are its own",
              std::to_wstring(wrong) + L" of " + std::to_wstring(messages));
        wrong = 0;
        for (size_t i = 1; i < frames.size(); i++)
            if (run(frames[i], L"location.search") != L"\"?new" + std::to_wstring(i) + L"\"") wrong++;
        check(wrong == 0 && !frames.empty() && run(frames[0], L"location.search") == L"\"?busy\"",
              L"cross-site iframe: each frame object keeps its iframe next to a busy one", std::to_wstring(wrong));
    }
    // a page that goes to a trusted site, and calls until it is gone, is not taken for that site
    {
        const std::wstring trusted = std::wstring(same.begin(), same.end());
        int stole = 0, posed = 0, posted = 0, answered = 0;
        for (int round = 0; round < 8; round++) {
            clear();
            server.page = "<title>start</title><iframe src='" + other + "/ok?evil'></iframe>";
            navigate(v, base + L"/page?evil" + std::to_wstring(round));
            wait_until([&]{ return !frames.empty(); }, 3000);
            pump_ms(300);
            if (frames.empty()) continue;
            VARIANT value;
            VariantInit(&value);
            value.vt = VT_DISPATCH;
            value.pdispVal = nullptr;
            CLSID clsid;
            if (SUCCEEDED(CLSIDFromProgID(L"Scripting.Dictionary", &clsid)))
                CoCreateInstance(clsid, nullptr, CLSCTX_INPROC_SERVER, IID_IDispatch, (void**)&value.pdispVal);
            LPCWSTR origins[] = {trusted.c_str()};
            frames[0]->AddHostObjectToScriptWithOrigins(L"secret", &value, 1, origins);
            VariantClear(&value);
            run(frames[0], (L"const post = (x) => chrome.webview.postMessage(x);"
                L"const ask = () => { post('evil'); try { const n = chrome.webview.hostObjects.sync.secret.Count;"
                L" if (typeof n === 'number') post('stole'); } catch (e) {}"
                L" chrome.webview.hostObjects.secret.Count.then((n) => { if (typeof n === 'number') post('stole'); }, () => {}); };"
                L"addEventListener('pagehide', () => { for (let i = 0; i < 20; i++) ask(); });"
                L"setInterval(ask, 1); location = '" + trusted + L"/ok?trusted" + std::to_wstring(round) + L"'; 1").c_str());
            pump_ms(900);
            for (size_t at = 0; (at = log.find(L"[\"evil\" ", at)) != std::wstring::npos; at++) {
                posted++;
                if (log.compare(at + 8, trusted.size(), trusted) == 0) posed++;
            }
            if (log.find(L"[\"stole\"") != std::wstring::npos) stole++;
            log.clear();
            run(frames[0], L"chrome.webview.hostObjects.secret.Count.then((n) => chrome.webview.postMessage('trusted ' + n), () => {}); 1");
            pump_ms(300);
            if (log.find(L"[\"trusted 0\" " + trusted) != std::wstring::npos) answered++;
        }
        check(posted > 0 && posed == 0, L"cross-site iframe: a page on its way to a trusted site keeps its own address",
              std::to_wstring(posed) + L" of " + std::to_wstring(posted));
        check(stole == 0, L"cross-site iframe: and does not get that site's host object", std::to_wstring(stole));
        check(answered == 8, L"cross-site iframe: which that site gets", std::to_wstring(answered));
    }
    // a document script removed before
    clear();
    server.page = "<title>start</title><iframe src='" + other + "/nest'></iframe>";
    navigate(v, base + L"/page?2");
    wait_until([&]{ return !frames.empty(); }, 3000);
    pump_ms(800);
    if (!frames.empty()) {
        std::wstring r = run(frames[0], L"[typeof window.injected, typeof chrome.webview, location.pathname]");
        check(r == L"[\"undefined\",\"object\",\"/nest\"]", L"cross-site iframe: a removed document script stays out", r);
    }
    clear();
    v4->remove_FrameCreated(created_token);
    v4->Release();
    v.webview->remove_WebMessageReceived(message_token);
}

// ProcessFailed for the processes of pages, iframes and the GPU: the view stays and loads again
static void test_process_failed(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"process failed: local server starts"); return; }
    const std::wstring port = std::to_wstring(server.port), base = L"http://127.0.0.1:" + port;
    std::wstring log;
    EventRegistrationToken token, target_token;
    v.webview->add_ProcessFailed(Handler<ICoreWebView2ProcessFailedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs* a) {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_UNKNOWN_PROCESS_EXITED;
            COREWEBVIEW2_PROCESS_FAILED_REASON reason = COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED;
            int code = 0;
            LPWSTR text = nullptr;
            ICoreWebView2ProcessFailedEventArgs2* a2 = nullptr;
            ICoreWebView2FrameInfoCollection* frames = nullptr;
            a->get_ProcessFailedKind(&kind);
            a->QueryInterface(IID_ICoreWebView2ProcessFailedEventArgs2, (void**)&a2);
            a2->get_Reason(&reason);
            a2->get_ExitCode(&code);
            a2->get_ProcessDescription(&text);
            WCHAR line[100];
            swprintf(line, 100, L"[kind %d reason %d", (int)kind, (int)reason);
            log += line;
            // an iframe's exit code is not known here
            if (kind != COREWEBVIEW2_PROCESS_FAILED_KIND_FRAME_RENDER_PROCESS_EXITED) {
                swprintf(line, 100, L" code %x", (unsigned)code);
                log += line;
            }
            log += std::wstring(L" '") + (text ? text : L"null") + L"'";
            CoTaskMemFree(text);
            HRESULT hr = a2->get_FrameInfosForFailedProcess(&frames);
            if (FAILED(hr) || !frames) log += L" no frames";
            else {
                ICoreWebView2FrameInfoCollectionIterator* it = nullptr;
                BOOL has = FALSE;
                std::set<std::wstring> lines;
                frames->GetIterator(&it);
                while (SUCCEEDED(it->get_HasCurrent(&has)) && has) {
                    ICoreWebView2FrameInfo* f = nullptr;
                    LPWSTR name = nullptr, source = nullptr;
                    it->GetCurrent(&f);
                    f->get_Name(&name);
                    f->get_Source(&source);
                    std::wstring path = source ? source : L"";
                    size_t slash = path.rfind(L'/');
                    lines.insert(std::wstring(name ? name : L"null") + L"=" + (slash == std::wstring::npos ? path : path.substr(slash)));
                    CoTaskMemFree(name);
                    CoTaskMemFree(source);
                    f->Release();
                    it->MoveNext(&has);
                }
                for (const auto& l : lines) log += L" " + l;
                it->Release();
                frames->Release();
            }
            a2->Release();
            log += L"]";
            return S_OK;
        }), &token);
    int target_events = 0;
    ICoreWebView2DevToolsProtocolEventReceiver* receiver = nullptr;
    v.webview->GetDevToolsProtocolEventReceiver(L"Target.targetCreated", &receiver);
    receiver->add_DevToolsProtocolEventReceived(Handler<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs*) { target_events++; return S_OK; }), &target_token);
    auto cdp = [&](const std::wstring& session, LPCWSTR method, const std::wstring& params) {
        auto result = std::make_shared<std::wstring>(L"pending");
        ICoreWebView2_11* v11 = nullptr;
        v.webview->QueryInterface(IID_ICoreWebView2_11, (void**)&v11);
        v11->CallDevToolsProtocolMethodForSession(session.c_str(), method, params.c_str(),
            Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([result](HRESULT, LPCWSTR r) {
                *result = r ? r : L"";
                return S_OK;
            }));
        v11->Release();
        wait_until([&]{ return *result != L"pending"; }, 1000);
        return *result;
    };

    server.page = "<title>start</title><iframe name=one src='http://localhost:" + std::to_string(server.port) + "/ok?1'></iframe>"
                  "<iframe name=two src='http://localhost:" + std::to_string(server.port) + "/ok?2'></iframe>"
                  "<iframe name=same src='/ok?3'></iframe>";
    navigate(v, base + L"/page");
    pump_ms(700);
    std::wstring targets = cdp(L"", L"Target.getTargets", L"{}"), session;
    for (size_t at = 0; session.empty() && (at = targets.find(L"\"targetId\":\"", at)) != std::wstring::npos; at++) {
        size_t begin = targets.rfind(L'{', at), end = targets.find(L'}', at);
        if (targets.substr(begin, end - begin).find(L"\"type\":\"iframe\"") == std::wstring::npos) continue;
        std::wstring attached = cdp(L"", L"Target.attachToTarget",
                                    L"{\"flatten\":true,\"targetId\":\"" + targets.substr(at + 12, 32) + L"\"}");
        size_t id = attached.find(L"\"sessionId\":\"");
        if (id == std::wstring::npos) break;
        session = attached.substr(id + 13, 32);
    }
    check(!session.empty(), L"process failed: an iframe of another site has a process of its own", targets);
    View other;
    int other_failures = 0;
    EventRegistrationToken other_token;
    check(create_view(other, L"process failed: a second view"), L"process failed: a second view");
    navigate(other, base + L"/ok");
    other.webview->add_ProcessFailed(Handler<ICoreWebView2ProcessFailedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ProcessFailedEventArgs*) { other_failures++; return S_OK; }), &other_token);
    pump_ms(500);
    // a removed iframe and another page are no failures, and messages about such events are not such events
    exec(v, L"let f = document.createElement('iframe'); f.src = document.querySelector('iframe').src; document.body.append(f);"
            L" setTimeout(() => f.remove(), 300); 0");
    pump_ms(800);
    std::wstring answered = cdp(L"", L"Runtime.evaluate", L"{\"expression\":\"'\\\"Target.targetCrashed\\\"'\"}");
    check(answered.find(L"targetCrashed") != std::wstring::npos, L"process failed: a DevTools result that names such an event", answered);
    check(log.empty(), L"process failed: nothing without a crash", log);
    check(target_events == 0, L"process failed: DevTools events nobody asked for stay away", std::to_wstring(target_events));
    if (!session.empty()) {
        cdp(session, L"Page.crash", L"{}");
        wait_until([&]{ return !log.empty(); }, 5000);
        pump_ms(500);
        check(log == L"[kind 3 reason 3 '' one=/ok?1 two=/ok?2]", L"process failed: iframes, once for their process", log);
        check(exec(v, L"document.title") == L"\"start\"", L"process failed: the page around them goes on");
        check(other_failures == 0, L"process failed: another view is not told of them", std::to_wstring(other_failures));
    }

    other.webview->remove_ProcessFailed(other_token);
    close_view(other);
    log.clear();
    cdp(L"", L"Page.crash", L"{}");
    wait_until([&]{ return !log.empty(); }, 5000);
    pump_ms(500);
    check(log == L"[kind 1 reason 3 code 80000003 '' no frames]", L"process failed: the page", log);
    size_t n = v.navs.size();
    v.webview->Reload();
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 10000);
    check(exec(v, L"document.title") == L"\"start\"", L"process failed: the page loads again");

    log.clear();
    cdp(L"", L"Browser.crashGpuProcess", L"{}");
    wait_until([&]{ return !log.empty(); }, 20000);
    // Linux before 6.15 does not tell how it ended
    check(log == L"[kind 6 reason 3 code c0000005 '' no frames]" || log == L"[kind 6 reason 0 code 0 '' no frames]",
          L"process failed: the GPU process", log);
    check(exec(v, L"document.title") == L"\"start\"", L"process failed: the page goes on without it");

    receiver->remove_DevToolsProtocolEventReceived(target_token);
    receiver->Release();
    v.webview->remove_ProcessFailed(token);
    closesocket(server.listener);
}

// Links for other applications: a navigation that ends without a page, the event when an
// application is registered for them, and nothing is opened without asking
static void test_external_links(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"external link: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring marker = std::wstring(temp) + L"wv2_external_link.txt";
    DeleteFileW(marker.c_str());
    const std::wstring command = L"cmd.exe /c echo %1>>" + marker;
    const WCHAR* key = L"Software\\Classes\\wv2probe";
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, nullptr, REG_SZ, L"URL:probe", 20);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, key, L"URL Protocol", REG_SZ, L"", 2);
    RegSetKeyValueW(HKEY_LOCAL_MACHINE, (std::wstring(key) + L"\\shell\\open\\command").c_str(), nullptr, REG_SZ,
                    command.c_str(), (DWORD)(command.size() + 1) * 2);

    std::wstring log;
    BOOL cancel = TRUE;
    EventRegistrationToken t1, t2, t3, t4, t5;
    ICoreWebView2_18* v18 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_18, (void**)&v18);
    if (!v18) { check(false, L"external link: ICoreWebView2_18"); return; }
    auto start = [&](const wchar_t* what, ICoreWebView2NavigationStartingEventArgs* a) {
        LPWSTR uri = nullptr;
        a->get_Uri(&uri);
        log += std::wstring(what) + (uri ? uri : L"") + L" ";
        CoTaskMemFree(uri);
        return S_OK;
    };
    auto complete = [&](const wchar_t* what, ICoreWebView2NavigationCompletedEventArgs* a) {
        COREWEBVIEW2_WEB_ERROR_STATUS status;
        BOOL ok = TRUE;
        a->get_WebErrorStatus(&status);
        a->get_IsSuccess(&ok);
        log += std::wstring(what) + (ok ? L"ok " : std::to_wstring(status) + L" ");
        return S_OK;
    };
    server.page = "<title>start</title><iframe src='/ok'></iframe><a id=link href='wv2probe:link'>link</a>";
    navigate(v, base + L"/page");
    pump_ms(500);
    v.webview->add_NavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) { return start(L"start:", a); }), &t1);
    v.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) { return complete(L"end:", a); }), &t2);
    v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* a) { return start(L"frame start:", a); }), &t3);
    v.webview->add_FrameNavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) { return complete(L"frame end:", a); }), &t4);
    v18->add_LaunchingExternalUriScheme(Handler<ICoreWebView2LaunchingExternalUriSchemeEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2LaunchingExternalUriSchemeEventArgs* a) {
            LPWSTR uri = nullptr, origin = nullptr;
            BOOL user = FALSE;
            a->get_Uri(&uri);
            a->get_InitiatingOrigin(&origin);
            a->get_IsUserInitiated(&user);
            std::wstring from = origin ? origin : L"null";
            log += std::wstring(L"launch:") + (uri ? uri : L"") + (from == base + L"/" ? L",page" : L"," + from) +
                   (user ? L",user " : L" ");
            CoTaskMemFree(uri);
            CoTaskMemFree(origin);
            a->put_Cancel(cancel);
            return S_OK;
        }), &t5);
    auto script = [&](const wchar_t* js, bool gesture) {
        log.clear();
        std::wstring p = std::wstring(L"{\"userGesture\":") + (gesture ? L"true" : L"false") + L",\"expression\":\"" + js + L"\"}";
        v.webview->CallDevToolsProtocolMethod(L"Runtime.evaluate", p.c_str(), nullptr);
        pump_ms(2500);
    };
    struct { const wchar_t* what; const wchar_t* js; bool gesture; const wchar_t* expected; } cases[] = {
        {L"from a script", L"location.href='wv2probe:a'", false, L"start:wv2probe:a launch:wv2probe:a,page end:9 "},
        {L"from a script again", L"location.href='wv2probe:b'", false, L"start:wv2probe:b launch:wv2probe:b,page end:9 "},
        {L"clicked", L"document.getElementById('link').click()", true,
         L"start:wv2probe:link launch:wv2probe:link,page,user end:9 "},
        {L"no application", L"location.href='wv2nobody:x'", true, L"start:wv2nobody:x end:9 "},
        {L"the name of a file type", L"location.href='txtfile:x'", true, L"start:txtfile:x end:9 "},
        {L"mailto", L"location.href='mailto:a@example.com'", true,
         L"start:mailto:a@example.com launch:mailto:a@example.com,page,user end:9 "},
        {L"in an iframe", L"frames[0].location.href='wv2probe:f'", true,
         L"frame start:wv2probe:f launch:wv2probe:f,page,user frame end:9 "},
    };
    for (const auto& c : cases) {
        script(c.js, c.gesture);
        check(log == c.expected, (std::wstring(L"external link: ") + c.what).c_str(), log);
    }
    log.clear();
    v.webview->Navigate(L"wv2probe:api");
    pump_ms(1200);
    check(log == L"start:wv2probe:api launch:wv2probe:api,,user end:9 ", L"external link: Navigate", log);
    log.clear();
    v.webview->Navigate((base + L"/external").c_str());
    pump_ms(2500);
    // the two starts are one navigation, which ends once
    check(log.find(L"start:wv2probe:redirected launch:wv2probe:redirected,") != std::wstring::npos &&
          log.find(L"end:") == log.rfind(L"end:") && log.find(L"end:") != std::wstring::npos,
          L"external link: a redirect to one", log);
    check(exec(v, L"document.title") == L"\"start\"", L"external link: the page stays");
    check(GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES, L"external link: nothing is opened when cancelled");

    if (!GetEnvironmentVariableW(L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", nullptr, 0)) {   // Edge's question is not a window to press
        cancel = FALSE;
        auto question = [] {
            static HWND found;
            found = nullptr;
            EnumWindows([](HWND h, LPARAM) -> BOOL {
                WCHAR title[100] = L"";
                DWORD pid = 0;
                GetWindowThreadProcessId(h, &pid);
                GetWindowTextW(h, title, 100);
                if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !wcscmp(title, L"Open another application?")) found = h;
                return !found;
            }, 0);
            return found;
        };
        auto answer = [&](int button) {
            HWND h = question();
            if (h) PostMessageW(h, WM_COMMAND, button, 0);
            return h && wait_until([&]{ return !question(); }, 5000);
        };
        auto opened = [&] {
            std::string text;
            if (FILE* f = _wfopen(marker.c_str(), L"r")) {
                char b[200];
                while (fgets(b, sizeof(b), f)) text += b;
                fclose(f);
            }
            return std::wstring(text.begin(), text.end());
        };
        // a name before the host is not the site's
        std::wstring named = base;
        named.insert(7, L"www.bank.example@");
        navigate(v, named + L"/page");
        script(L"location.href='wv2probe:refused'", true);
        check(question() != nullptr, L"external link: the user is asked");
        static std::wstring text;
        text.clear();
        if (HWND h = question()) EnumChildWindows(h, [](HWND w, LPARAM) -> BOOL {
            WCHAR t[1000] = L"";
            GetWindowTextW(w, t, 1000);
            text += std::wstring(t) + L"|";
            return TRUE;
        }, 0);
        check(text.find(L"The page at " + base + L"/ wants") != std::wstring::npos && text.find(L"bank") == std::wstring::npos &&
              text.find(L"wv2probe:refused") != std::wstring::npos, L"external link: the question names the site and the link", text);
        check(exec(v, L"1 + 1") == L"2", L"external link: the application goes on meanwhile");
        script(L"location.href='wv2probe:second'", true);
        check(answer(IDCANCEL), L"external link: one question at a time");
        pump_ms(700);
        check(opened().empty(), L"external link: nothing is opened when the user refuses", opened());
        script(L"location.href='wv2probe:quiet'", false);
        check(!question(), L"external link: no more questions the user did not cause");
        script(L"location.href='wv2probe:o\\\"p en'", true);
        check(answer(IDOK), L"external link: asked again after a click");
        wait_until([&]{ return !opened().empty(); }, 5000);
        check(opened().find(L"wv2probe:o%22p%20en") == 0, L"external link: opened when the user agrees, its address escaped", opened());
        v18->remove_LaunchingExternalUriScheme(t5);
        script(L"location.href='wv2probe:plain'", true);
        check(answer(IDCANCEL), L"external link: asked without a handler too");
        script(L"window.open('wv2probe:window'); 1", true);
        check(answer(IDCANCEL), L"external link: in a new window");
    } else v18->remove_LaunchingExternalUriScheme(t5);
    v.webview->remove_NavigationStarting(t1);
    v.webview->remove_NavigationCompleted(t2);
    v.webview->remove_FrameNavigationStarting(t3);
    v.webview->remove_FrameNavigationCompleted(t4);
    v18->Release();
    DeleteFileW(marker.c_str());
    RegDeleteTreeW(HKEY_LOCAL_MACHINE, key);
    closesocket(server.listener);
}

// While a NavigationStarting handler waits, nothing is asked of the server, and its answer
// counts for every kind of navigation
static void test_navigation_waits(View& v)
{
    static FrameServer server;
    if (!frame_server_start(server)) { check(false, L"waits: local server starts"); return; }
    const std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    server.page = "<title>start</title>";
    navigate(v, base + L"/page");
    int calls = 0, early = 0;
    std::string watched;
    // cancels the call-th question (0: none), each after a wait
    auto on = [&](int cancelled, const char* path) {
        calls = early = 0;
        watched = path;
        int before = server.asked(watched);
        return [&, cancelled, before](ICoreWebView2NavigationStartingEventArgs* args) {
            calls++;
            pump_ms(700);
            if (server.asked(watched) != before) early++;
            if (calls == cancelled) args->put_Cancel(TRUE);
        };
    };
    auto at = [&] { pump_ms(700); return exec(v, L"location.pathname + location.search"); };
    auto failed = [&](size_t n) {
        return v.navs.size() == n + 1 && v.navs[n].completed && !v.navs[n].success &&
               v.navs[n].status == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED;
    };

    v.on_starting = on(0, "/ok?1");
    navigate(v, base + L"/ok?1");
    check(calls == 1 && !early && server.asked("/ok?1") == 1 && at() == L"\"/ok?1\"",
          L"waits: an allowed navigation asks the server after the handler");

    size_t n = v.navs.size();
    v.on_starting = on(1, "/ok?2");
    navigate(v, base + L"/ok?2");
    std::wstring where = at();
    check(calls == 1 && failed(n), L"waits: a cancelled navigation completes as cancelled, once");
    check(!server.asked("/ok?2") && where == L"\"/ok?1\"", L"waits: and the server is never asked", where);

    n = v.navs.size();
    v.on_starting = on(1, "/ok?3");
    exec(v, (L"location.href = '" + base + L"/ok?3'; 1").c_str());
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 8000);
    where = at();
    check(failed(n) && !server.asked("/ok?3") && where == L"\"/ok?1\"", L"waits: a link of the page, cancelled", where);

    n = v.navs.size();
    v.on_starting = on(1, "/ok?4");
    exec(v, L"var f = document.createElement('form'); f.method = 'post'; f.action = '/ok?4';"
            L" document.body.append(f); f.submit(); 1");
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 8000);
    where = at();
    check(failed(n) && !server.asked("/ok?4") && where == L"\"/ok?1\"", L"waits: a form, cancelled", where);

    for (int cancelled : {1, 2, 0}) {
        int target = server.asked("/target");
        v.on_starting = on(cancelled, cancelled == 1 ? "/redirect" : "/target");
        navigate(v, base + L"/redirect");
        where = at();
        const std::wstring what = L"waits: a redirect, " + std::wstring(cancelled == 1 ? L"cancelled at once" :
                                  cancelled ? L"cancelled at its target" : L"allowed");
        check(calls == (cancelled == 1 ? 1 : 2) && !early && server.asked("/target") == target + !cancelled &&
              where == (cancelled ? L"\"/ok?1\"" : L"\"/target\""), what.c_str(), where + L" calls " + std::to_wstring(calls));
    }

    // back, which may come from the browser's own store of pages
    navigate(v, base + L"/ok?5");
    for (int cancelled : {1, 0}) {
        n = v.navs.size();
        v.on_starting = on(cancelled, "/none");
        v.webview->GoBack();
        wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 8000);
        where = at();
        check(calls == 1 && where == (cancelled ? L"\"/ok?5\"" : L"\"/target\""),
              cancelled ? L"waits: going back, cancelled" : L"waits: going back, allowed", where);
    }

    // a page the browser was told to load ahead
    server.page = "<title>start</title><script type=speculationrules>{\"prefetch\": [{\"source\": \"list\","
                  " \"urls\": [\"/ok?ahead\"], \"eagerness\": \"immediate\"}]}</script>";
    navigate(v, base + L"/page");
    pump_ms(1500);
    check(!server.asked("/ok?ahead"), L"waits: a page's rules do not load others ahead");
    for (int cancelled : {1, 0}) {
        n = v.navs.size();
        v.on_starting = on(cancelled, "/none");
        exec(v, L"location.href = '/ok?ahead'; 1");
        wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 8000);
        where = at();
        check(calls == 1 && where == (cancelled ? L"\"/page\"" : L"\"/ok?ahead\""),
              cancelled ? L"waits: a page loaded ahead, cancelled" : L"waits: a page loaded ahead, allowed",
              where + L" calls " + std::to_wstring(calls));
    }

    // Stop and another Navigate while the handler waits
    n = v.navs.size();
    bool stopped = false;
    v.on_starting = [&](ICoreWebView2NavigationStartingEventArgs*) {
        if (stopped) return;
        stopped = true;
        pump_ms(300);
        v.webview->Stop();
        pump_ms(300);
    };
    v.webview->Navigate((base + L"/ok?6").c_str());
    wait_until([&]{ return v.navs.size() > n && v.navs[n].completed; }, 8000);
    where = at();
    wprintf(L"  stopped in its handler: at %ls, asked %d\n", where.c_str(), server.asked("/ok?6"));
    check(v.navs.size() == n + 1 && v.navs[n].completed, L"waits: a navigation stopped in its handler completes once");
    n = v.navs.size();
    bool again = false;
    v.on_starting = [&](ICoreWebView2NavigationStartingEventArgs*) {
        if (again) return;
        again = true;
        v.webview->Navigate((base + L"/ok?8").c_str());
        pump_ms(700);
    };
    v.webview->Navigate((base + L"/ok?7").c_str());
    wait_until([&]{ return v.navs.size() > n + 1 && v.navs[n + 1].completed; }, 8000);
    v.on_starting = nullptr;
    where = at();
    check(where == L"\"/ok?8\"" && v.navs.size() == n + 2 && v.navs[n].completed && v.navs[n + 1].success,
          L"waits: another Navigate in the handler wins, and both complete", where);

    // the view goes while the handler has not decided, or has cancelled
    for (bool cancels : {false, true}) {
        View closing;
        if (!create_view(closing, L"waits: closed in its handler")) continue;
        const std::wstring path = cancels ? L"/ok?closed2" : L"/ok?closed1";
        bool called = false;
        closing.on_starting = [&](ICoreWebView2NavigationStartingEventArgs* args) {
            pump_ms(300);
            if (cancels) args->put_Cancel(TRUE);
            closing.controller->Close();
            pump_ms(700);
            called = true;
        };
        closing.webview->Navigate((base + path).c_str());
        wait_until([&]{ return called; }, 5000);
        closing.on_starting = nullptr;
        close_view(closing);
        pump_ms(500);
        check(called && !server.asked(cancels ? "/ok?closed2" : "/ok?closed1"),
              cancels ? L"waits: closing the view after Cancel asks no server"
                      : L"waits: closing the view undecided asks no server");
    }

    // iframes
    server.page = "<title>start</title><iframe src='/ok?frame'></iframe>";
    for (int cancelled : {1, 0}) {
        EventRegistrationToken token;
        auto handler = on(cancelled, "/ok?frame");
        int before = server.asked("/ok?frame");
        v.webview->add_FrameNavigationStarting(Handler<ICoreWebView2NavigationStartingEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) { handler(args); return S_OK; }), &token);
        navigate(v, base + L"/page");
        at();
        v.webview->remove_FrameNavigationStarting(token);
        check(calls == 1 && !early && server.asked("/ok?frame") == before + !cancelled,
              cancelled ? L"waits: an iframe, cancelled" : L"waits: an iframe, allowed");
    }
    closesocket(server.listener);
}

static void test_settings_defaults(View& v)
{
    wprintf(L"== settings defaults ==\n");
    ICoreWebView2Settings9* s9 = nullptr;
    v.settings->QueryInterface(IID_ICoreWebView2Settings9, (void**)&s9);
    if (!s9) { check(false, L"settings defaults: ICoreWebView2Settings9"); return; }
    struct { const wchar_t* name; HRESULT (STDMETHODCALLTYPE ICoreWebView2Settings9::*get)(BOOL*); BOOL want; } cases[] = {
        {L"IsScriptEnabled", &ICoreWebView2Settings9::get_IsScriptEnabled, TRUE},
        {L"IsWebMessageEnabled", &ICoreWebView2Settings9::get_IsWebMessageEnabled, TRUE},
        {L"AreDefaultScriptDialogsEnabled", &ICoreWebView2Settings9::get_AreDefaultScriptDialogsEnabled, TRUE},
        {L"IsStatusBarEnabled", &ICoreWebView2Settings9::get_IsStatusBarEnabled, TRUE},
        {L"AreDevToolsEnabled", &ICoreWebView2Settings9::get_AreDevToolsEnabled, TRUE},
        {L"AreDefaultContextMenusEnabled", &ICoreWebView2Settings9::get_AreDefaultContextMenusEnabled, TRUE},
        {L"AreHostObjectsAllowed", &ICoreWebView2Settings9::get_AreHostObjectsAllowed, TRUE},
        {L"IsZoomControlEnabled", &ICoreWebView2Settings9::get_IsZoomControlEnabled, TRUE},
        {L"IsBuiltInErrorPageEnabled", &ICoreWebView2Settings9::get_IsBuiltInErrorPageEnabled, TRUE},
        {L"AreBrowserAcceleratorKeysEnabled", &ICoreWebView2Settings9::get_AreBrowserAcceleratorKeysEnabled, TRUE},
        {L"IsPasswordAutosaveEnabled", &ICoreWebView2Settings9::get_IsPasswordAutosaveEnabled, FALSE},
        {L"IsGeneralAutofillEnabled", &ICoreWebView2Settings9::get_IsGeneralAutofillEnabled, TRUE},
        {L"IsPinchZoomEnabled", &ICoreWebView2Settings9::get_IsPinchZoomEnabled, TRUE},
        {L"IsSwipeNavigationEnabled", &ICoreWebView2Settings9::get_IsSwipeNavigationEnabled, TRUE},
        {L"IsReputationCheckingRequired", &ICoreWebView2Settings9::get_IsReputationCheckingRequired, TRUE},
        {L"IsNonClientRegionSupportEnabled", &ICoreWebView2Settings9::get_IsNonClientRegionSupportEnabled, FALSE},
    };
    View fresh;
    ICoreWebView2Settings9* f9 = nullptr;
    if (create_view(fresh, L"settings defaults") && fresh.settings)
        fresh.settings->QueryInterface(IID_ICoreWebView2Settings9, (void**)&f9);
    s9->Release();
    if (!f9) { check(false, L"settings defaults: a new WebView's settings"); close_view(fresh); return; }
    for (auto& c : cases) {
        BOOL got = -1;
        HRESULT hr = (f9->*c.get)(&got);
        check(SUCCEEDED(hr) && got == c.want, (std::wstring(L"settings defaults: ") + c.name).c_str(), std::to_wstring(got));
    }
    f9->Release();
    close_view(fresh);
}

// ---------------------------------------------------------------------------
// A WebView closed while the browser waits on it: an iframe starts navigating while the
// application is busy, and the application closes the WebView before its request is
// handled. The browser must not keep waiting, or every WebView of the folder freezes.
static void test_close_while_waited_on(View& v)
{
    wprintf(L"== close while waited on ==\n");
    View c;
    if (!create_view(c, L"close while waited on")) { check(false, L"close while waited on: controller"); return; }
    EventRegistrationToken token;
    bool closed = false;
    c.webview->add_WebMessageReceived(
        Handler<ICoreWebView2WebMessageReceivedEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs*) {
                if (closed) return S_OK;
                Sleep(1500);   // busy: the iframe's FrameNavigationStarting request queues
                c.controller->Close();
                closed = true;
                return S_OK;
            }), &token);
    c.webview->NavigateToString(
        L"<html><body><iframe id='f' src='about:blank'></iframe><script>"
        L"window.chrome.webview.postMessage('go');"
        L"setTimeout(() => { document.getElementById('f').src = 'data:text/html,<p>moved</p>'; }, 300);"
        L"</script></body></html>");
    check(wait_until([&]{ return closed; }, 15000), L"close while waited on: closed from the handler");
    pump_ms(1000);
    close_view(c);
    check(exec(v, L"1 + 1", 15000) == L"2", L"close while waited on: another WebView still answers");
    View after;
    bool ok = create_view(after, L"after close while waited on");
    check(ok && navigate(after, L"data:text/html,<p>after</p>", 15000), L"close while waited on: a new WebView opens and navigates");
    if (ok) close_view(after);
}

// ---------------------------------------------------------------------------
// An application that releases its controller without Close(): as in WebView2 the WebView
// closes, and what the application still holds (the ICoreWebView2, its settings) stays
// usable.
static void test_release_without_close(View& v)
{
    wprintf(L"== release without close ==\n");
    View c;
    if (!create_view(c, L"release without close")) { check(false, L"release without close: controller"); return; }
    int completed = 0;
    EventRegistrationToken token;
    c.webview->add_NavigationCompleted(Handler<ICoreWebView2NavigationCompletedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) { completed++; return S_OK; }), &token);
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    write_temp_file(dir + L"\\reload.html", "<p>again</p><script>setTimeout(() => location.reload(), 250)</script>");
    ICoreWebView2_3* wv3 = nullptr;
    c.webview->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
    if (wv3) {
        wv3->SetVirtualHostNameToFolderMapping(L"reload.test", dir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        wv3->Release();
    }
    c.webview->Navigate(L"https://reload.test/reload.html");
    check(wait_until([&]{ return completed >= 3; }, 15000), L"release without close: the page reloads itself",
          std::to_wstring(completed));
    ULONG left = c.controller->Release();   // no Close()
    c.controller = nullptr;
    check(left == 0, L"release without close: the application held the last reference", std::to_wstring(left));
    pump_ms(1000);
    int after = completed;
    pump_ms(2000);
    check(completed == after, L"release without close: the WebView closed", std::to_wstring(completed - after));
    ICoreWebView2_2* wv2 = nullptr;
    ICoreWebView2Environment* env = nullptr;
    c.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2);
    if (wv2) { wv2->get_Environment(&env); wv2->Release(); }
    check(env != nullptr, L"release without close: the WebView still has its environment");
    if (env) env->Release();
    check(SUCCEEDED(c.settings->put_IsScriptEnabled(FALSE)), L"release without close: its settings can still be set");
    ICoreWebView2_13* wv13 = nullptr;
    ICoreWebView2Profile* profile = nullptr;
    c.webview->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13);
    if (wv13) { wv13->get_Profile(&profile); wv13->Release(); }
    LPWSTR name = nullptr;
    if (profile) { profile->get_ProfileName(&name); profile->Release(); }
    check(name && !wcscmp(name, L"Default"), L"release without close: its profile is still known", name ? name : L"");
    CoTaskMemFree(name);
    close_view(c);
    check(exec(v, L"1 + 1") == L"2", L"release without close: the loader still works");
}

// ---------------------------------------------------------------------------
// The last references to a controller and its WebView may go on another thread: its windows
// are still destroyed, by their own thread

static int count_message_windows()
{
    int n = 0;
    HWND w = nullptr;
    while ((w = FindWindowExW(HWND_MESSAGE, w, L"WineWebView2MessageWindow", nullptr))) n++;
    return n;
}

static DWORD WINAPI release_view_on_thread(void* p)
{
    View* c = (View*)p;
    if (c->settings) c->settings->Release();
    if (c->webview) c->webview->Release();
    return c->controller->Release();
}

static void test_release_on_other_thread(View& v)
{
    wprintf(L"== release on another thread ==\n");
    int before = count_message_windows();
    View c;
    if (!create_view(c, L"release on another thread")) { check(false, L"release on another thread: controller"); return; }
    check(navigate_to_string(c, L"<p>released elsewhere</p>"), L"release on another thread: page loads");
    check(count_message_windows() > before, L"release on another thread: the controller has a message window");
    HANDLE thread = CreateThread(nullptr, 0, release_view_on_thread, &c, 0, nullptr);
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 10000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) pump_ms(10);
    DWORD left = 1;
    GetExitCodeThread(thread, &left);
    CloseHandle(thread);
    c.controller = nullptr; c.webview = nullptr; c.settings = nullptr;
    check(left == 0, L"release on another thread: it held the last reference", std::to_wstring(left));
    check(wait_until([&]{ return count_message_windows() == before; }, 5000),
          L"release on another thread: its message window is destroyed",
          std::to_wstring(count_message_windows() - before));
    if (c.hwnd) DestroyWindow(c.hwnd);
    check(exec(v, L"1 + 1") == L"2", L"release on another thread: the loader still works");

    // an environment whose last reference, the controller's, goes on that thread too: its
    // message window goes as well
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring folder = std::wstring(temp) + L"wv2_behavior_env_" + std::to_wstring(GetCurrentProcessId());
    ICoreWebView2Environment* env2 = nullptr;
    HRESULT env_hr = E_PENDING;
    CreateCoreWebView2EnvironmentWithOptions(nullptr, folder.c_str(), nullptr,
        Handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2Environment* env) {
                env_hr = hr;
                if (SUCCEEDED(hr) && env) { env2 = env; env->AddRef(); }
                return S_OK;
            }));
    if (!wait_until([&]{ return env_hr != E_PENDING; }, 30000) || !env2) {
        check(false, L"release on another thread: a second environment");
        return;
    }
    ICoreWebView2Environment* main_env = g_env;
    View e;
    g_env = env2;
    bool created = create_view(e, L"environment released on another thread");
    g_env = main_env;
    check(created && navigate_to_string(e, L"<p>its environment too</p>"),
          L"release on another thread: a view of the second environment");
    env2->Release();   // the controller holds the last reference now
    thread = CreateThread(nullptr, 0, release_view_on_thread, &e, 0, nullptr);
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 10000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) pump_ms(10);
    CloseHandle(thread);
    e.controller = nullptr; e.webview = nullptr; e.settings = nullptr;
    check(wait_until([&]{ return count_message_windows() == before; }, 5000),
          L"release on another thread: the environment's message window is destroyed",
          std::to_wstring(count_message_windows() - before));
    if (e.hwnd) DestroyWindow(e.hwnd);
    check(exec(v, L"1 + 1") == L"2", L"release on another thread: the first environment still works");
}

// ---------------------------------------------------------------------------
// A request the application does not answer in WebResourceRequested goes to the network as
// the application left it: Response is null until set, header and address changes reach
// the server

struct TinyServer {
    SOCKET listener = INVALID_SOCKET;
    int port = 0;
    CRITICAL_SECTION cs;
    std::vector<std::string> requests;  // request line and headers of each request
    // the last request whose request line starts with the given text
    std::string find(const std::string& start) {
        EnterCriticalSection(&cs);
        std::string r;
        for (auto& q : requests) if (q.rfind(start, 0) == 0) r = q;
        LeaveCriticalSection(&cs);
        return r;
    }
    size_t count() { EnterCriticalSection(&cs); size_t n = requests.size(); LeaveCriticalSection(&cs); return n; }
};

static DWORD WINAPI tiny_server_thread(void* param)
{
    TinyServer* server = (TinyServer*)param;
    for (;;) {
        SOCKET c = accept(server->listener, nullptr, nullptr);
        if (c == INVALID_SOCKET) return 0;
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            int got = recv(c, buf, sizeof(buf), 0);
            if (got <= 0) break;
            req.append(buf, got);
        }
        if (req.empty()) { closesocket(c); continue; }
        EnterCriticalSection(&server->cs);
        server->requests.push_back(req.substr(0, req.find("\r\n\r\n")));
        LeaveCriticalSection(&server->cs);
        size_t sp = req.find(' '), sp2 = req.find(' ', sp + 1);
        std::string path = sp2 != std::string::npos ? req.substr(sp + 1, sp2 - sp - 1) : "/";
        std::string body = "<html><head><title>NET:" + path + "</title></head><body>network</body></html>";
        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
                           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        send(c, resp.data(), (int)resp.size(), 0);
        shutdown(c, SD_SEND);
        while (recv(c, buf, sizeof(buf), 0) > 0) {}
        closesocket(c);
    }
}

static bool tiny_server_start(TinyServer& server, LPTHREAD_START_ROUTINE thread = tiny_server_thread)
{
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return false;
    InitializeCriticalSection(&server.cs);
    server.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(server.listener, (sockaddr*)&addr, sizeof(addr)) || listen(server.listener, 16)) return false;
    int len = sizeof(addr);
    getsockname(server.listener, (sockaddr*)&addr, &len);
    server.port = ntohs(addr.sin_port);
    CloseHandle(CreateThread(nullptr, 0, thread, &server, 0, nullptr));
    return true;
}

static void test_resource_network(View& v)
{
    wprintf(L"== resource network ==\n");
    static TinyServer server;  // its thread may still use it after the section ends
    if (!tiny_server_start(server)) { check(false, L"network: local server starts"); return; }
    std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    int asked = 0, response_null = 0, rewrite_asked = 0;
    EventRegistrationToken token;
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            asked++;
            ICoreWebView2WebResourceResponse* response = nullptr;
            if (SUCCEEDED(args->get_Response(&response)) && !response) response_null++;
            if (response) response->Release();
            ICoreWebView2WebResourceRequest* request = nullptr;
            args->get_Request(&request);
            if (!request) return S_OK;
            ICoreWebView2HttpRequestHeaders* headers = nullptr;
            if (SUCCEEDED(request->get_Headers(&headers)) && headers) {
                headers->SetHeader(L"X-From-App", L"added");
                headers->Release();
            }
            LPWSTR uri = nullptr;
            request->get_Uri(&uri);
            std::wstring u = take_str(uri);
            if (u.find(L"/rewrite-me") != std::wstring::npos) {
                rewrite_asked++;
                request->put_Uri((u.substr(0, u.find(L"/rewrite-me")) + L"/rewritten").c_str());
            }
            request->Release();
            return S_OK;
        }), &token);
    v.webview->AddWebResourceRequestedFilter((base + L"/*").c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);

    size_t n = v.navs.size();
    check(navigate(v, base + L"/plain"), L"network: unanswered request completes");
    check(v.navs.size() > n && v.navs.back().success, L"network: unanswered request succeeds");
    check(exec(v, L"document.title") == L"\"NET:/plain\"", L"network: the page comes from the server",
          exec(v, L"document.title"));
    check(asked >= 1 && response_null == asked, L"network: Response is null until the application sets one");
    std::string got = server.find("GET /plain ");
    check(!got.empty() && got.find("X-From-App: added") != std::string::npos,
          L"network: a header the application adds reaches the server",
          std::wstring(got.begin(), got.end()));

    check(navigate(v, base + L"/rewrite-me"), L"network: rewritten request completes");
    check(exec(v, L"document.title") == L"\"NET:/rewritten\"", L"network: a new address the application gives is loaded",
          exec(v, L"document.title"));
    check(!server.find("GET /rewritten ").empty() && server.find("GET /rewrite-me").empty(),
          L"network: the server gets only the new address");
    check(rewrite_asked == 1, L"network: the application is asked once for a request it rewrites",
          std::to_wstring(rewrite_asked));
    v.webview->remove_WebResourceRequested(token);
    closesocket(server.listener);  // ends the server's thread
}

// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// As in WebView2, a function the page passes to a host object reaches the application as an
// object it can call

static DWORD WINAPI call_callback_on_thread(void* p)
{
    return (DWORD)((CallbackHolder*)p)->call(L"thread", 2);
}

static void test_function_arguments(View& v)
{
    wprintf(L"== function arguments ==\n");
    CallbackHolder* holder = new CallbackHolder();
    VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = holder;
    v.webview->AddHostObjectToScript(L"holder", &var);
    // two pages of one site, so that the second can be in the first's process and frame
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"wv2_behavior_files";
    CreateDirectoryW(dir.c_str(), nullptr);
    write_temp_file(dir + L"\\first.html", "<p>function arguments</p>");
    write_temp_file(dir + L"\\second.html", "<p>second document</p>");
    ICoreWebView2_3* wv3 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
    if (wv3) wv3->SetVirtualHostNameToFolderMapping(L"functions.test", dir.c_str(),
                                                     COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    check(navigate(v, L"https://functions.test/first.html"), L"function arguments: page loads");
    std::wstring r = exec_async(v, L"chrome.webview.hostObjects.holder.SetCallback((text, n) => {"
                                   L" window.got = (window.got || '') + text + n + ';'; }).then("
                                   L"() => window.__r = 'set', (e) => window.__r = 'rejected ' + e.message);");
    check(r == L"\"set\"" && holder->callback, L"function arguments: a function arrives as an object", r);
    check(SUCCEEDED(holder->call(L"ui", 1)), L"function arguments: the application calls it");
    check(wait_until([&]{ return exec(v, L"window.got || ''") == L"\"ui1;\""; }, 5000),
          L"function arguments: the page's function runs with the arguments", exec(v, L"window.got || ''"));
    HANDLE thread = CreateThread(nullptr, 0, call_callback_on_thread, holder, 0, nullptr);
    WaitForSingleObject(thread, 10000);
    DWORD code = E_FAIL;
    GetExitCodeThread(thread, &code);
    CloseHandle(thread);
    check(SUCCEEDED((HRESULT)code), L"function arguments: it can be called from another thread");
    check(wait_until([&]{ return exec(v, L"window.got || ''") == L"\"ui1;thread2;\""; }, 5000),
          L"function arguments: the call from another thread runs", exec(v, L"window.got || ''"));
    r = exec_async(v, L"chrome.webview.hostObjects.holder.callback = (text, n) => { window.got = 'property ' + text + n; };"
                      L" setTimeout(() => window.__r = 'assigned', 300);");
    check(SUCCEEDED(holder->call(L"x", 3)) &&
          wait_until([&]{ return exec(v, L"window.got || ''") == L"\"property x3\""; }, 5000),
          L"function arguments: a function assigned to a property arrives too", exec(v, L"window.got || ''"));

    // an application may keep a function of an earlier document: calling or releasing it must
    // not reach the next document's functions, whose ids that document also counts from 1
    IDispatch* old = holder->callback;
    old->AddRef();
    check(navigate(v, L"https://functions.test/second.html"), L"function arguments: the next document loads");
    // as many functions as the first document sent, so that with ids counted per document the
    // last would have the same id as the kept one (on CEF 156 the frame id changes too)
    r = exec_async(v, L"chrome.webview.hostObjects.holder.SetCallback(() => {}).then(() =>"
                      L" chrome.webview.hostObjects.holder.SetCallback((text, n) => { window.got = (window.got || '') + text + n + ';'; })).then("
                      L"() => window.__r = 'set', (e) => window.__r = 'rejected ' + e.message);");
    check(r == L"\"set\"" && holder->callback && holder->callback != old,
          L"function arguments: the next document's function arrives", r);
    VARIANT arg; VariantInit(&arg); V_VT(&arg) = VT_BSTR; V_BSTR(&arg) = SysAllocString(L"stale");
    DISPPARAMS dp = {&arg, nullptr, 1, 0};
    old->Invoke(DISPID_VALUE, IID_NULL, LOCALE_USER_DEFAULT, DISPATCH_METHOD, &dp, nullptr, nullptr, nullptr);
    VariantClear(&arg);
    pump_ms(1000);
    check(exec(v, L"window.got || ''") == L"\"\"",
          L"function arguments: an earlier document's function does not call this one's",
          exec(v, L"window.got || ''"));
    old->Release();   // the last reference: the page is told to let go of the earlier function
    pump_ms(500);
    check(SUCCEEDED(holder->call(L"new", 4)) &&
          wait_until([&]{ return exec(v, L"window.got || ''") == L"\"new4;\""; }, 5000),
          L"function arguments: releasing it leaves this document's function",
          exec(v, L"window.got || ''"));

    // a call that ends before it takes its arguments gives the page's functions back: the
    // page counts each function it sends until the application lets go of it. The function
    // the application keeps goes into those calls too: given back once too often, the page
    // would drop it while the application still holds it.
    r = exec_async(v, L"window.keep = (t) => { window.kept = t; };"
                      L" chrome.webview.hostObjects.holder.SetCallback(window.keep).then("
                      L"() => window.__r = 'set', (e) => window.__r = 'rejected ' + e.message);");
    check(r == L"\"set\"", L"function arguments: the application keeps a function", r);
    std::wstring held = exec(v, L"window.__wv2.heldFunctions()");
    r = exec_async(v, L"const h = chrome.webview.hostObjects.holder, k = window.keep;"
                      L" let deep = () => {}; for (let i = 0; i < 120; i++) deep = [deep];"
                      L" h.NoSuchMember(k, [k, {g: () => {}}]).catch(() =>"
                      L" h.SetCallback(k, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, () => {}, k)).catch(() =>"
                      L" h.SetCallback(k, [k, deep], () => {})).then("
                      L"() => window.__r = 'resolved', () => setTimeout(() => window.__r = 'done', 300));");
    check(r == L"\"done\"", L"function arguments: the failing calls end", r);
    check(wait_until([&]{ return exec(v, L"window.__wv2.heldFunctions()") == held; }, 5000),
          L"function arguments: the page lets go of the functions of calls that fail",
          held + L" -> " + exec(v, L"window.__wv2.heldFunctions()"));
    check(SUCCEEDED(holder->call(L"kept", 5)) &&
          wait_until([&]{ return exec(v, L"window.kept || ''") == L"\"kept\""; }, 5000),
          L"function arguments: the function the application keeps still runs", exec(v, L"window.kept || ''"));

    v.webview->RemoveHostObjectFromScript(L"holder");
    holder->Release();   // and with it the callback: the page lets go of the function
    if (wv3) {
        wv3->ClearVirtualHostNameToFolderMapping(L"functions.test");
        wv3->Release();
    }
    check(navigate_to_string(v, L"<html><body>after</body></html>"), L"function arguments: the page goes on");
}

// ---------------------------------------------------------------------------
// As in WebView2, a WebView and its controller are used on their own thread

struct WrongThreadCalls { View* v; HRESULT navigate, bounds, visible, script; ULONG ref; };

static DWORD WINAPI wrong_thread_calls(void* p)
{
    WrongThreadCalls* c = (WrongThreadCalls*)p;
    c->navigate = c->v->webview->Navigate(L"about:blank");
    RECT rc = {0, 0, 100, 100};
    c->bounds = c->v->controller->put_Bounds(rc);
    BOOL visible;
    c->visible = c->v->controller->get_IsVisible(&visible);
    c->script = c->v->webview->ExecuteScript(L"1", nullptr);
    c->v->webview->AddRef();
    c->ref = c->v->webview->Release();
    return 0;
}

static void test_wrong_thread(View& v)
{
    wprintf(L"== wrong thread ==\n");
    WrongThreadCalls calls = {&v};
    HANDLE thread = CreateThread(nullptr, 0, wrong_thread_calls, &calls, 0, nullptr);
    while (MsgWaitForMultipleObjects(1, &thread, FALSE, 10000, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) pump_ms(10);
    CloseHandle(thread);
    check(calls.navigate == RPC_E_WRONG_THREAD, L"wrong thread: Navigate fails", std::to_wstring(calls.navigate));
    check(calls.bounds == RPC_E_WRONG_THREAD, L"wrong thread: put_Bounds fails", std::to_wstring(calls.bounds));
    check(calls.visible == RPC_E_WRONG_THREAD, L"wrong thread: get_IsVisible fails", std::to_wstring(calls.visible));
    check(calls.script == RPC_E_WRONG_THREAD, L"wrong thread: ExecuteScript fails", std::to_wstring(calls.script));
    check(calls.ref > 0, L"wrong thread: AddRef and Release work");
    check(navigate_to_string(v, L"<html><body>own thread</body></html>"), L"wrong thread: its own thread still works");
}

// ---------------------------------------------------------------------------
// A WebView moved to another parent window, and its window docked into another and floated
// again, keeps its browser window. With WV2_REPARENT_FILE set, each step is written there
// and held for verify_reparent.py, which checks the X windows.

// The other process of test_reparent: a child window of another process's window, until
// that window goes or it is told to close
static int foreign_child(HWND parent)
{
    WNDCLASSW wc = {};
    wc.lpfnWndProc = [](HWND h, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_DESTROY) PostQuitMessage(0);
        if (msg == WM_TIMER) DestroyWindow(h);   // left behind by the test: go
        return DefWindowProcW(h, msg, wp, lp);
    };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOWTEXT + 1);
    wc.lpszClassName = L"Wv2ForeignChild";
    RegisterClassW(&wc);
    // layered: a child window with an X window of its own
    HWND hwnd = CreateWindowExW(WS_EX_LAYERED, wc.lpszClassName, L"foreign", WS_CHILD | WS_VISIBLE, 10, 10, 120, 90,
                                parent, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return 1;
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    SetTimer(hwnd, 1, 180000, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) DispatchMessageW(&msg);
    return 0;
}

// This program is not DPI aware: at 150 % Wine enlarges it, and one of its pixels is 1.5 on the screen,
// where xdotool is. A page's devicePixelRatio is this one too.
static double screen_scale()
{
    static const double scale = [] {
        DWORD dpi = 0, size = sizeof(dpi);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"LogPixels", RRF_RT_REG_DWORD, nullptr, &dpi, &size) || !dpi) dpi = 96;
        return dpi / 96.0;
    }();
    return scale;
}

static std::wstring on_screen(int n) { return std::to_wstring((int)(n * screen_scale() + 0.5)); }

static std::wstring move_to(POINT p) { return L"xdotool mousemove " + on_screen(p.x) + L" " + on_screen(p.y); }

static void test_reparent(View& v)
{
    wprintf(L"== reparent ==\n");
    WCHAR file[MAX_PATH] = L"";
    bool probe = GetEnvironmentVariableW(L"WV2_REPARENT_FILE", file, MAX_PATH) > 0;
    check(navigate_to_string(v, L"<html><body style='background:#00ff00'>reparent</body></html>"),
          L"reparent: page loads");
    HWND child = GetWindow(v.hwnd, GW_CHILD);
    HWND a = v.hwnd, b = make_window(L"reparent B");
    auto xid = [](HWND h) { return (unsigned long long)(UINT_PTR)GetPropW(h, L"__wine_x11_whole_window"); };
    unsigned long long child_xid = xid(child);
    check(child_xid != 0, L"reparent: the WebView has an X window");
    // a child window of another process in the same window: its X window is in this one's
    // too, and must outlive the X windows docking replaces
    WCHAR exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" foreign_child " + std::to_wstring((ULONG_PTR)a);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    HWND foreign = nullptr;
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        wait_until([&]{ return (foreign = FindWindowExW(a, nullptr, L"Wv2ForeignChild", nullptr)) != nullptr; }, 30000);
    check(foreign && xid(foreign), L"reparent: another process's child window has an X window");
    HWND neighbour = nullptr;   // a window whose X window must have its Win32 size
    HWND shaped = nullptr;      // a layered child inside its parents, whose X window must not be cut
    auto step = [&](const char* name, HWND expected_parent) {
        pump_ms(1000);
        std::wstring r = exec(v, L"document.body.textContent", 5000);
        check(r == L"\"reparent\"", (std::wstring(L"reparent: the page still runs after ") +
              std::wstring(name, name + strlen(name))).c_str(), r);
        check(!foreign || (IsWindow(foreign) && GetParent(foreign) == a),
              (std::wstring(L"reparent: another process's child window stays after ") +
              std::wstring(name, name + strlen(name))).c_str());
        check(GetParent(child) == expected_parent && xid(child) == child_xid,
              (std::wstring(L"reparent: the WebView keeps its X window after ") +
              std::wstring(name, name + strlen(name))).c_str(), L"xid " + std::to_wstring(xid(child)));
        if (!probe) return;
        FILE* f = _wfopen(file, L"a");
        if (!f) return;
        RECT nr = {};
        if (neighbour) GetWindowRect(neighbour, &nr);
        fprintf(f, "%s A=%llx B=%llx child=%llx top=%llx foreign=%llx foreigntop=%llx neighbour=%llx nw=%lx nh=%lx shaped=%llx percent=%x\n",
                name, xid(a), xid(b), xid(child), xid(GetAncestor(child, GA_ROOT)), foreign ? xid(foreign) : 0ull,
                xid(GetAncestor(a, GA_ROOT)), neighbour ? xid(neighbour) : 0ull,
                (long)(nr.right - nr.left), (long)(nr.bottom - nr.top), shaped ? xid(shaped) : 0ull,
                (int)(screen_scale() * 100 + 0.5));
        fclose(f);
        pump_ms(strcmp(name, "float") ? 2500 : 12000);   // verify_reparent.py looks now, longer at that one
    };
    step("start", a);
    v.controller->put_ParentWindow(b);
    step("put_ParentWindow_B", b);
    v.controller->put_ParentWindow(a);
    step("put_ParentWindow_A", a);
    // docking: the window that holds the WebView becomes a child of another
    SetWindowLongW(a, GWL_STYLE, (GetWindowLongW(a, GWL_STYLE) & ~WS_OVERLAPPEDWINDOW) | WS_CHILD);
    SetParent(a, b);
    SetWindowPos(a, nullptr, 0, 0, 600, 400, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    step("dock", a);
    // floating again
    SetParent(a, nullptr);
    SetWindowLongW(a, GWL_STYLE, (GetWindowLongW(a, GWL_STYLE) & ~WS_CHILD) | WS_OVERLAPPEDWINDOW);
    SetWindowPos(a, nullptr, 60, 60, 800, 600, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    step("float", a);
    // a pane floated in a window of its own and docked back, as docking frameworks do it: the
    // window holding the WebView moves to the dock and the floating window is destroyed at
    // once, before the WebView's X window had its turn to follow
    HWND dock = make_window(L"reparent dock");
    // a neighbour with an X window of its own (layered) takes the dock while the pane floats
    HWND props = CreateWindowExW(WS_EX_LAYERED, L"Wv2BehaviorTestWnd", L"props", WS_CHILD | WS_VISIBLE,
                                 0, 0, 600, 500, dock, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetLayeredWindowAttributes(props, 0, 255, LWA_ALPHA);
    HWND floating = make_window(L"reparent floating pane");
    HWND pane = CreateWindowExW(0, L"Wv2BehaviorTestWnd", L"pane", WS_CHILD | WS_VISIBLE, 0, 0, 600, 400,
                                floating, nullptr, GetModuleHandleW(nullptr), nullptr);
    v.controller->put_ParentWindow(pane);
    step("float_pane", pane);
    // minimized and restored: the WebView is cut away with it, and must come back. (A window
    // manager slow to show a new window has Wine minimize and restore it, too.)
    ShowWindow(floating, SW_MINIMIZE);
    pump_ms(700);
    ShowWindow(floating, SW_RESTORE);
    step("restore_pane", pane);
    // docked back into a holder below the neighbour: first where the dock cuts it off
    // (clipped), then laid out: the holder moves up, which moves the pane with it, and the
    // WebView is resized
    HWND holder = CreateWindowExW(0, L"Wv2BehaviorTestWnd", L"holder", WS_CHILD | WS_VISIBLE, 0, 450, 600, 400,
                                  dock, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetParent(pane, holder);
    DestroyWindow(floating);
    // a layered child, which draws with a surface of its own (the WebView's window is one too
    // in a Wine without the native child patch): its surface's shape is its X window's shape
    HWND layered = CreateWindowExW(WS_EX_LAYERED, L"Wv2BehaviorTestWnd", L"layered", WS_CHILD | WS_VISIBLE,
                                   0, 0, 200, 150, holder, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetLayeredWindowAttributes(layered, 0, 255, LWA_ALPHA);   // (clear of the middle of the WebView)
    pump_ms(300);
    SetWindowPos(pane, nullptr, 0, 0, 600, 400, SWP_NOZORDER | SWP_NOACTIVATE);
    RECT rc = {0, 0, 600, 400};
    v.controller->put_Bounds(rc);
    pump_ms(500);
    // hidden while it is cut off and shown again once inside: it draws with a new surface
    ShowWindow(layered, SW_HIDE);
    SetWindowPos(props, nullptr, 0, 0, 600, 100, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(holder, nullptr, 0, 100, 610, 404, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(pane, nullptr, 0, 0, 610, 404, SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(layered, nullptr, 0, 0, 210, 154, SWP_NOZORDER | SWP_NOACTIVATE);
    ShowWindow(layered, SW_SHOWNA);
    rc = {0, 0, 610, 404};
    v.controller->put_Bounds(rc);
    neighbour = props;
    shaped = layered;
    step("redock_pane", pane);
    neighbour = shaped = nullptr;
    // (back in the window that holds it; not looked at in X: after the float above, the
    // window manager does not show that window again on this test screen)
    v.controller->put_ParentWindow(a);
    pump_ms(500);
    DestroyWindow(layered);
    DestroyWindow(pane);
    DestroyWindow(holder);
    DestroyWindow(props);
    DestroyWindow(dock);
    if (probe) { FILE* f = _wfopen(file, L"a"); if (f) { fprintf(f, "done\n"); fclose(f); } }
    if (pi.hProcess) {
        if (foreign) PostMessageW(foreign, WM_CLOSE, 0, 0);
        if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    DestroyWindow(b);
}

// ---------------------------------------------------------------------------
// What the user can do with keys and the mouse wheel, and the settings that turn it off: zoom,
// reload, DevTools, the status bar, the built-in error page. ZoomFactor belongs to the WebView,
// the user's own zoom ends with the page.

static std::wstring cdp(View& v, const wchar_t* method, const std::wstring& params)
{
    bool done = false; std::wstring out;
    v.webview->CallDevToolsProtocolMethod(method, params.c_str(),
        Handler<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([&](HRESULT hr, LPCWSTR json) {
            out = FAILED(hr) ? L"<failed>" : json ? json : L""; done = true; return S_OK; }));
    if (!wait_until([&]{ return done; }, 5000)) return L"<timeout>";
    return out;
}
static void press(View& v, const wchar_t* key, const wchar_t* code, int vk, int modifiers)
{
    wchar_t b[300];
    for (int up = 0; up < 2; up++) {
        swprintf(b, 300, L"{\"type\":\"%ls\",\"key\":\"%ls\",\"code\":\"%ls\",\"windowsVirtualKeyCode\":%d,"
                 L"\"nativeVirtualKeyCode\":%d,\"modifiers\":%d}", up ? L"keyUp" : L"rawKeyDown", key, code, vk, vk, modifiers);
        cdp(v, L"Input.dispatchKeyEvent", b);
    }
}
static void wheel(View& v, int delta, int modifiers)
{
    wchar_t b[200];
    swprintf(b, 200, L"{\"type\":\"mouseWheel\",\"x\":100,\"y\":100,\"deltaX\":0,\"deltaY\":%d,\"modifiers\":%d}", -delta, modifiers);
    cdp(v, L"Input.dispatchMouseEvent", b);
}

// Runs a program of the desktop's, such as xdotool, and waits for it
static bool run_sh(const std::wstring& command)
{
    std::wstring line = L"\"Z:\\bin\\sh\" -c \"" + command + L"\"";
    std::vector<wchar_t> buffer(line.begin(), line.end());
    buffer.push_back(0);
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(L"Z:\\bin\\sh", buffer.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) return false;
    pump_ms(1200);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// How many lines a program of the desktop's prints, -1 if that is not known
static int count_lines(const std::wstring& command)
{
    WCHAR dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    std::wstring file = std::wstring(dir) + L"wv2_lines.txt";
    auto unix_name = (char* (CDECL*)(LPCWSTR))GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name");
    char* path = unix_name ? unix_name(file.c_str()) : nullptr;
    if (!path) return -1;
    std::wstring out(path, path + strlen(path));
    HeapFree(GetProcessHeap(), 0, path);
    run_sh(command + L" > '" + out + L"' 2>/dev/null");
    int n = 0, c;
    FILE* f = _wfopen(file.c_str(), L"r");
    if (!f) return -1;
    while ((c = fgetc(f)) != EOF) n += c == '\n';
    fclose(f);
    DeleteFileW(file.c_str());
    return n;
}

// The window manager activates a window only after a WebView in it has got the focus: Wine gives
// the X keyboard focus to the window then, and the page has to get it back
static void test_keyboard_focus(View& v)
{
    if (!_wgetenv(L"WV2_HEADLESS")) return;   // not on somebody's desktop
    std::wstring xid = std::to_wstring((unsigned long long)(UINT_PTR)GetPropW(v.hwnd, L"__wine_x11_whole_window"));
    std::wstring at_window = L"xdotool getwindowfocus -f | grep -x " + xid;
    std::wstring activate = L"xdotool windowfocus " + xid;
    navigate_to_string(v, L"<body><script>window.keys='';addEventListener('keydown',e=>keys+=e.key)</script></body>");
    // (a window below the pointer gets the keys of the focused window it is in)
    run_sh(L"xdotool mousemove 0 0");
    SetForegroundWindow(v.hwnd);
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(1000);
    check(count_lines(at_window) == 0, L"keyboard focus: MoveFocus gives it to the page");
    run_sh(L"xdotool key a");
    check(exec(v, L"keys") == L"\"a\"", L"keyboard focus: the page gets a key", exec(v, L"keys"));
    run_sh(activate);
    int there = count_lines(at_window);
    check(there == 0, L"keyboard focus: back in the page after the window was given it", std::to_wstring(there));
    run_sh(L"xdotool key b");
    check(exec(v, L"keys") == L"\"ab\"", L"keyboard focus: the page still gets keys", exec(v, L"keys"));

    // not from a control of the application
    HWND edit = CreateWindowExW(0, L"edit", L"", WS_CHILD | WS_VISIBLE, 0, 0, 100, 20, v.hwnd, nullptr, nullptr, nullptr);
    SetFocus(edit);
    pump_ms(500);
    run_sh(activate);
    run_sh(L"xdotool key c");
    WCHAR text[16] = {};
    GetWindowTextW(edit, text, 16);
    check(GetFocus() == edit && !wcscmp(text, L"c") && exec(v, L"keys") == L"\"ab\"",
          L"keyboard focus: a control of the application keeps it",
          std::wstring(text) + L" page " + exec(v, L"keys") + (GetFocus() == edit ? L"" : L" focus elsewhere"));

    // from the page to the control and back, the window being active all the time
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(500);
    run_sh(L"xdotool key d");
    check(exec(v, L"keys") == L"\"abd\"", L"keyboard focus: the page gets keys again", exec(v, L"keys"));
    SetFocus(edit);
    pump_ms(500);
    run_sh(L"xdotool key e");
    GetWindowTextW(edit, text, 16);
    check(!wcscmp(text, L"ce") && exec(v, L"keys") == L"\"abd\"", L"keyboard focus: the control gets keys after the page",
          std::wstring(text) + L" page " + exec(v, L"keys"));

    // and with the pointer over the page, where X would give them to the page's window
    POINT over = {200, 200};
    ClientToScreen(v.hwnd, &over);
    run_sh(move_to(over));
    SetWindowTextW(edit, L"");
    run_sh(L"xdotool key h key shift+i key --repeat 3 --delay 30 j");
    GetWindowTextW(edit, text, 16);
    check(!wcscmp(text, L"hIjjj") && exec(v, L"keys") == L"\"abd\"", L"keyboard focus: the control gets keys with the pointer over the page",
          std::wstring(text) + L" page " + exec(v, L"keys"));
    // each key once, and its release at the same window, also when the pointer leaves the page meanwhile
    static std::wstring seen;
    static WNDPROC edit_proc;
    edit_proc = (WNDPROC)SetWindowLongPtrW(edit, GWLP_WNDPROC, (LONG_PTR)(WNDPROC)[](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_KEYDOWN) { seen += L'+'; seen += wp == VK_CONTROL ? L'^' : (wchar_t)wp; }
        if (msg == WM_KEYUP) { seen += L'-'; seen += wp == VK_CONTROL ? L'^' : (wchar_t)wp; }
        return CallWindowProcW(edit_proc, hwnd, msg, wp, lp);
    });
    seen.clear();
    run_sh(L"xdotool key m key n");
    check(seen == L"+M-M+N-N", L"keyboard focus: each key once with the pointer over the page", seen);
    seen.clear();
    run_sh(L"xdotool key ctrl+q");
    std::wstring over_page = seen;
    run_sh(L"xdotool mousemove 0 0");
    seen.clear();
    run_sh(L"xdotool key ctrl+q");
    check(seen.size() == 8 && over_page == seen, L"keyboard focus: a shortcut with the pointer over the page as elsewhere", over_page + L" " + seen);
    run_sh(move_to(over));
    seen.clear();
    run_sh(L"xdotool keydown o; xdotool mousemove 0 0; sleep 0.1; xdotool keyup o");
    check(seen.size() >= 4 && seen.substr(seen.size() - 2) == L"-O" && seen.find(L"-O") == seen.size() - 2 && !(GetAsyncKeyState('O') & 0x8000),
          L"keyboard focus: a key held while the pointer leaves the page", seen);
    seen.clear();
    run_sh(L"xdotool keydown p; " + move_to(over) + L"; sleep 0.1; xdotool keyup p");
    check(seen.size() >= 4 && seen.substr(seen.size() - 2) == L"-P" && seen.find(L"-P") == seen.size() - 2 && !(GetAsyncKeyState('P') & 0x8000),
          L"keyboard focus: a key held while the pointer enters the page", seen);
    seen.clear();
    run_sh(L"xdotool keydown r; sleep 1; xdotool keyup r");
    check(seen.size() > 6 && seen.find(L"-R") == seen.size() - 2 && !(GetAsyncKeyState('R') & 0x8000),
          L"keyboard focus: a held key repeats, and is released once", seen);
    SetWindowLongPtrW(edit, GWLP_WNDPROC, (LONG_PTR)edit_proc);
    SetWindowTextW(edit, L"hIjjj");
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(500);
    run_sh(L"xdotool key k");
    GetWindowTextW(edit, text, 16);
    check(!wcscmp(text, L"hIjjj") && exec(v, L"keys") == L"\"abdk\"", L"keyboard focus: and the page when it has the focus",
          std::wstring(text) + L" page " + exec(v, L"keys"));
    SetFocus(edit);
    pump_ms(500);
    run_sh(L"xdotool key l");
    GetWindowTextW(edit, text, 16);
    check(wcslen(text) == 6 && wcschr(text, L'l') && exec(v, L"keys") == L"\"abdk\"", L"keyboard focus: and the control again",
          std::wstring(text) + L" page " + exec(v, L"keys"));
    run_sh(L"xdotool mousemove 0 0");
    DestroyWindow(edit);

    // the WebView gets the focus while its window is not on the screen yet; when the window is
    // activated, it gives the focus back to the control that had it, as those of WPF do
    ShowWindow(v.hwnd, SW_HIDE);
    pump_ms(300);
    navigate_to_string(v, L"<body><script>window.keys='';addEventListener('keydown',e=>keys+=e.key)</script></body>");
    SetForegroundWindow(v.hwnd);
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(300);
    static HWND control;
    control = GetFocus();
    check(control && control != v.hwnd, L"keyboard focus: the WebView of a hidden window has it");
    SetWindowLongPtrW(v.hwnd, GWLP_WNDPROC, (LONG_PTR)(WNDPROC)[](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_ACTIVATE && LOWORD(wp)) { SetFocus(control); return 0; }
        return DefWindowProcW(hwnd, msg, wp, lp);
    });
    ShowWindow(v.hwnd, SW_SHOW);
    pump_ms(300);
    run_sh(activate);
    pump_ms(1500);
    check(GetFocus() == control, L"keyboard focus: the WebView has it when the window is shown");
    check(exec(v, L"document.hasFocus()") == L"true", L"keyboard focus: the page knows that it has it");
    run_sh(L"xdotool key f");
    check(exec(v, L"keys") == L"\"f\"", L"keyboard focus: given before the window was shown", exec(v, L"keys"));
    SetWindowLongPtrW(v.hwnd, GWLP_WNDPROC, (LONG_PTR)DefWindowProcW);

    // the same in a panel that is shown later: nothing gets activated then
    HWND panel = CreateWindowExW(0, L"Wv2BehaviorTestWnd", L"", WS_CHILD | WS_VISIBLE, 0, 0, 700, 500, v.hwnd, nullptr, nullptr, nullptr);
    v.controller->put_ParentWindow(panel);
    pump_ms(500);
    SetFocus(v.hwnd);
    ShowWindow(panel, SW_HIDE);
    pump_ms(500);
    run_sh(activate);
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(2500);
    control = GetFocus();
    ShowWindow(panel, SW_SHOW);
    pump_ms(1500);
    check(control != v.hwnd && IsChild(panel, control) && GetFocus() == control, L"keyboard focus: the WebView of a hidden panel has it");
    run_sh(L"xdotool key g");
    check(exec(v, L"keys") == L"\"fg\"", L"keyboard focus: given before the panel was shown", exec(v, L"keys"));
    v.controller->put_ParentWindow(v.hwnd);
    DestroyWindow(panel);
}

// The application's own items in the context menu, and the texts in it
static void test_context_menu_items(View& v)
{
    const WCHAR* log_name = _wgetenv(L"WV2HOST_LOG");
    if (!_wgetenv(L"WV2_HEADLESS") || !log_name) return;   // not on somebody's desktop
    ICoreWebView2_11* v11 = nullptr;
    ICoreWebView2_2* v2 = nullptr;
    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2Environment9* env9 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_11, (void**)&v11);
    v.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&v2);
    v2->get_Environment(&env);
    env->QueryInterface(IID_ICoreWebView2Environment9, (void**)&env9);
    std::wstring selected;
    auto make = [&](const wchar_t* label, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind, const wchar_t* mark) {
        ICoreWebView2ContextMenuItem* item = nullptr;
        EventRegistrationToken token;
        env9->CreateContextMenuItem(label, nullptr, kind, &item);
        item->add_CustomItemSelected(Handler<ICoreWebView2CustomItemSelectedEventHandler>(
            [&selected, mark](ICoreWebView2ContextMenuItem*, IUnknown*) { selected += mark; return S_OK; }), &token);
        return item;
    };
    ICoreWebView2ContextMenuItem* items[] = {
        make(L"&Gr\u00f6\u00dfe && Ma\u00df\u2026 \u65e5\u672c\u8a9e", COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, L"[own]"),
        make(L"Disabled", COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, L"[disabled]"),
        make(L"More", COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SUBMENU, L"[submenu]"),
    };
    ICoreWebView2ContextMenuItem* checked = make(L"Checked", COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_CHECK_BOX, L"[checked]");
    checked->put_IsChecked(TRUE);
    ICoreWebView2ContextMenuItem* inner = make(L"Inner", COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, L"[inner]");
    items[1]->put_IsEnabled(FALSE);
    ICoreWebView2ContextMenuItemCollection* children = nullptr;
    items[2]->get_Children(&children);
    children->InsertValueAtIndex(0, inner);
    children->InsertValueAtIndex(1, checked);
    children->Release();
    EventRegistrationToken token = {};
    v11->add_ContextMenuRequested(Handler<ICoreWebView2ContextMenuRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) {
            ICoreWebView2ContextMenuItemCollection* list = nullptr;
            args->get_MenuItems(&list);
            for (int i = 0; i < 3; i++) list->InsertValueAtIndex(i, items[i]);
            list->Release();
            return S_OK;
        }), &token);
    // what the host logged since the last menu or submenu opened
    auto logged = [&](const char* since) {
        std::string log;
        if (FILE* f = _wfopen((std::wstring(L"Z:") + log_name).c_str(), L"rb")) {
            char buffer[4096];
            while (size_t n = fread(buffer, 1, sizeof(buffer), f)) log.append(buffer, n);
            fclose(f);
        }
        const size_t at = log.rfind(since);
        return at == std::string::npos ? std::string() : log.substr(at);
    };
    // x and y on the screen
    auto click = [](int x, int y, int button) {
        run_sh(L"xdotool mousemove " + std::to_wstring(x) + L" " + std::to_wstring(y));
        run_sh(L"xdotool click " + std::to_wstring(button));
    };
    auto place = [](const std::string& line, int* x, int* y) {
        const size_t at = line.find(" x=");
        return at != std::string::npos && sscanf(line.c_str() + at, " x=%d y=%d", x, y) == 2;
    };
    navigate_to_string(v, L"<p>menu");
    SetForegroundWindow(v.hwnd);
    POINT at = {200, 100};
    ClientToScreen(v.hwnd, &at);
    auto open_menu = [&] { run_sh(move_to(at)); run_sh(L"xdotool click 3"); };
    // a menu's units are as large as a page's
    auto click_item = [&](int menu_x, int menu_y, int down) {
        click(menu_x + (int)(60 * screen_scale()), menu_y + (int)(down * screen_scale()), 1);
    };
    int x = 0, y = 0;
    open_menu();
    std::string menu = logged("context_menu_overlay_open");
    auto shown = [&](const char* text) { return menu.find(std::string(" text=") + text + "\n") != std::string::npos; };
    check(shown("Gr\xc3\xb6\xc3\x9f" "e & Ma\xc3\x9f\xe2\x80\xa6 \xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"),
          L"context menu: the text of the application's item, one & of two");
    check(shown("Print\xe2\x80\xa6") && shown("Back"), L"context menu: no & in the browser's items");
    if (place(menu, &x, &y)) {
        click_item(x, y, 40);
        check(selected.empty(), L"context menu: a disabled item of the application", selected);
        click_item(x, y, 16);
    }
    check(selected == L"[own]", L"context menu: the application's item is selected", selected);
    selected.clear();
    open_menu();
    if (place(logged("context_menu_overlay_open"), &x, &y)) {
        click_item(x, y, 64);
        if (place(logged("context_menu_overlay_submenu_open"), &x, &y)) {
            click_item(x, y, 40);
            check(selected == L"[checked]" && logged("context_menu_overlay_submenu_open").find("checked=1") != std::string::npos,
                  L"context menu: a checked item of the application", selected);
        }
        selected.clear();
        open_menu();
        if (place(logged("context_menu_overlay_open"), &x, &y)) {
            click_item(x, y, 64);
            if (place(logged("context_menu_overlay_submenu_open"), &x, &y)) click_item(x, y, 16);
        }
    }
    check(selected == L"[inner]", L"context menu: an item in the application's submenu is selected", selected);
    run_sh(L"xdotool mousemove 0 0");
    v11->remove_ContextMenuRequested(token);
    for (auto item : items) item->Release();
    inner->Release();
    checked->Release();
    env9->Release();
    env->Release();
    v2->Release();
    v11->Release();
}

// Clicks arrive where the page is seen: in a WebView not at its parent's corner, and in one that
// its parent cuts off. A unit of the page is a pixel of this program at any scale.
static void test_mouse_position(View& v)
{
    if (!_wgetenv(L"WV2_HEADLESS")) return;   // moves the mouse
    const wchar_t* page = L"<body style='margin:0;height:3000px;overflow:hidden'><script>window.at='';"
                          L"addEventListener('mousedown',e=>at=e.clientX+' '+e.clientY)</script></body>";
    HWND panel = CreateWindowExW(0, L"static", L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 30, 50, 400, 300, v.hwnd, nullptr, nullptr, nullptr);
    navigate_to_string(v, page);
    SetForegroundWindow(v.hwnd);
    auto click = [&](HWND parent, POINT p, POINT want, const wchar_t* name) {
        pump_ms(700);
        exec(v, L"at=''");
        ClientToScreen(parent, &p);
        run_sh(move_to(p) + L" click 1");
        const std::wstring got = exec(v, L"at");
        int x = -1000, y = -1000;
        if (got.size() > 2) swscanf(got.c_str() + 1, L"%d %d", &x, &y);
        check(abs(x - want.x) <= 1 && abs(y - want.y) <= 1, name, got);
    };
    v.controller->put_Bounds(RECT{130, 90, 530, 490});
    click(v.hwnd, {135, 95}, {5, 5}, L"mouse position: at the page's corner");
    click(v.hwnd, {500, 460}, {370, 370}, L"mouse position: at its other end");
    v.controller->put_Bounds(RECT{0, 0, 600, 500});
    v.controller->put_ParentWindow(panel);
    click(panel, {5, 5}, {5, 5}, L"mouse position: in a page its parent cuts off");
    click(panel, {390, 290}, {390, 290}, L"mouse position: just before where it is cut off");
    exec(v, L"at=''");
    POINT outside = {410, 200};
    ClientToScreen(panel, &outside);
    run_sh(move_to(outside) + L" click 1");
    check(exec(v, L"at") == L"\"\"", L"mouse position: none from where it is cut off", exec(v, L"at"));
    run_sh(L"xdotool mousemove 0 0");
    v.controller->put_ParentWindow(v.hwnd);
    v.controller->put_Bounds(client_area(v.hwnd));
    DestroyWindow(panel);
}

// Everything that depends on the scale, for run_all.sh, which sets one: WV2_TEST_SCALE is what it
// set in percent, WV2_TEST_AWARE that this program is DPI aware
static void test_scale(View& v)
{
    const WCHAR* percent = _wgetenv(L"WV2_TEST_SCALE");
    if (!percent) return;
    const bool aware = _wgetenv(L"WV2_TEST_AWARE") != nullptr;
    const double page = _wtof(percent) / 100, app = aware ? page : 1;   // screen and application pixels in a unit
    const UINT dpi = GetDpiForWindow(v.hwnd);
    check(dpi == (UINT)(96 * app + 0.5), L"scale: the DPI of this program's window", std::to_wstring(dpi));
    double raster = 0;
    ICoreWebView2Controller3* c3 = nullptr;
    v.controller->QueryInterface(IID_ICoreWebView2Controller3, (void**)&c3);
    // (Edge has 1 until a moment after the start)
    wait_until([&] { c3->get_RasterizationScale(&raster); return raster == app; }, 3000);
    check(raster == app, L"scale: RasterizationScale", std::to_wstring(raster));

    // the size of a page before the application gives one: here its window's, in Edge one of its own
    // Chromium rounds the place and the size of a page up to units. At 200 % that is one more if the
    // window is at an odd pixel, at 125 or 150 % up to two
    const double more = page == 1 ? 1 : page == floor(page) ? 2 : 2.99;
    auto size_is = [&](View& w, double width, double height, const wchar_t* name) {
        int x = 0, y = 0;
        std::wstring got;
        wait_until([&] {
            got = exec(w, L"innerWidth+' '+innerHeight");
            return got.size() > 2 && swscanf(got.c_str() + 1, L"%d %d", &x, &y) == 2 && x >= width - 0.01 && x < width + more &&
                   y >= height - 0.01 && y < height + more; }, 3000);
        check(x >= width - 0.01 && x < width + more && y >= height - 0.01 && y < height + more, name,
              got + L" of " + std::to_wstring(width) + L" " + std::to_wstring(height));
    };
    View first;
    first.hwnd = make_window(L"first size");
    // a window manager can maximize a window that nearly fills the screen a moment after it is shown, and
    // the page has the size its window has when the WebView is created
    RECT last = {};
    ULONGLONG since = GetTickCount64();
    wait_until([&] {
        const RECT now = client_area(first.hwnd);
        if (!EqualRect(&now, &last)) { last = now; since = GetTickCount64(); }
        return GetTickCount64() - since > 1500; }, 10000);
    HRESULT result = E_PENDING;
    g_env->CreateCoreWebView2Controller(first.hwnd, Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [&](HRESULT hr, ICoreWebView2Controller* c) {
            if (SUCCEEDED(hr) && c) { first.controller = c; c->AddRef(); c->get_CoreWebView2(&first.webview); }
            result = hr;
            return S_OK;
        }));
    wait_until([&] { return result != E_PENDING; }, 30000);
    if (first.webview) {
        pump_ms(1500);
        const RECT rc = client_area(first.hwnd);
        size_is(first, rc.right / app, rc.bottom / app, L"scale: the first size of a page");
    } else check(false, L"scale: a second WebView");
    close_view(first);

    navigate_to_string(v, L"<body style='margin:0;background:#0c0'><script>window.at='';"
                          L"addEventListener('mousedown',e=>at=e.clientX+' '+e.clientY)</script></body>");
    const double ratio = _wtof(exec(v, L"devicePixelRatio").c_str());
    check(fabs(ratio - page) < 0.001, L"scale: devicePixelRatio", std::to_wstring(ratio));
    v.controller->put_Bounds(RECT{30, 60, 630, 460});
    size_is(v, 600 / app, 400 / app, L"scale: Bounds are the application's pixels");

    if (_wgetenv(L"WV2_HEADLESS")) {
        SetForegroundWindow(v.hwnd);
        POINT p = {30 + 450, 60 + 330};
        ClientToScreen(v.hwnd, &p);
        const double pixel = page / app;
        run_sh(L"xdotool mousemove " + std::to_wstring((int)(p.x * pixel + 0.5)) + L" " + std::to_wstring((int)(p.y * pixel + 0.5)) + L" click 1");
        int x = 0, y = 0;
        const std::wstring got = exec(v, L"at");
        if (got.size() > 2) swscanf(got.c_str() + 1, L"%d %d", &x, &y);
        check(abs(x - (int)(450 / app)) <= 1 && abs(y - (int)(330 / app)) <= 1, L"scale: a click", got);
    }

    IStream* image = nullptr;
    CreateStreamOnHGlobal(nullptr, TRUE, &image);
    HRESULT captured = E_PENDING;
    v.webview->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, image,
        Handler<ICoreWebView2CapturePreviewCompletedHandler>([&](HRESULT hr) { captured = hr; return S_OK; }));
    wait_until([&] { return captured != E_PENDING; }, 10000);
    BYTE head[24] = {};
    ULONG read = 0;
    image->Seek({}, STREAM_SEEK_SET, nullptr);
    image->Read(head, sizeof(head), &read);
    image->Release();
    const int width = head[18] << 8 | head[19], height = head[22] << 8 | head[23];
    check(captured == S_OK && read == 24 && abs(width - 600) <= 2 && abs(height - 400) <= 2,
          L"scale: CapturePreview has the application's pixels", std::to_wstring(width) + L"x" + std::to_wstring(height));

    c3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE);
    v.controller->put_Bounds(RECT{20, 40, 420, 340});
    size_is(v, 400, 300, L"scale: Bounds in units with USE_RASTERIZATION_SCALE");
    RECT rc = {};
    v.controller->get_Bounds(&rc);
    check(rc.left == 20 && rc.top == 40 && rc.right == 420 && rc.bottom == 340, L"scale: get_Bounds gives them back");
    c3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
    c3->Release();
}

// Wine asks its monitors for their scale again when the display mode is set, in a program that started
// after the scale was. Windows are told only if it is another mode
static int refresh_monitors(bool same_mode)
{
    HWND window = make_window(L"monitors");
    DEVMODEW mode = {};
    mode.dmSize = sizeof(mode);
    EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode);
    const DWORD width = mode.dmPelsWidth, height = mode.dmPelsHeight;
    mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
    if (!same_mode) {
        mode.dmPelsWidth = 1280;
        mode.dmPelsHeight = 720;
        ChangeDisplaySettingsExW(nullptr, &mode, nullptr, 0, nullptr);
        pump_ms(1500);
    }
    mode.dmPelsWidth = width;
    mode.dmPelsHeight = height;
    ChangeDisplaySettingsExW(nullptr, &mode, nullptr, 0, nullptr);
    pump_ms(1500);
    DestroyWindow(window);
    return 0;
}

// Wine's scale is changed while this program runs, as another one's start can do. WV2_TEST_SCALE_CHANGE is
// the new DPI. run_all.sh sets it back
static void test_scale_change(View&)
{
    const WCHAR* wanted = _wgetenv(L"WV2_TEST_SCALE_CHANGE");
    if (!wanted || !_wgetenv(L"WV2_HEADLESS")) return;   // not on somebody's desktop
    const DWORD dpi = _wtoi(wanted);
    View c;
    c.hwnd = make_window(L"scale change");
    ICoreWebView2CompositionController* mouse = nullptr;
    ICoreWebView2Environment3* env3 = nullptr;
    HRESULT result = E_PENDING;
    g_env->QueryInterface(IID_ICoreWebView2Environment3, (void**)&env3);
    env3->CreateCoreWebView2CompositionController(c.hwnd,
        Handler<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [&](HRESULT hr, ICoreWebView2CompositionController* created) {
                if (SUCCEEDED(hr) && created) {
                    mouse = created;
                    created->AddRef();
                    created->QueryInterface(IID_ICoreWebView2Controller, (void**)&c.controller);
                    c.controller->get_CoreWebView2(&c.webview);
                }
                result = hr;
                return S_OK;
            }));
    wait_until([&] { return result != E_PENDING; }, 30000);
    env3->Release();
    check(mouse && c.webview, L"scale change: a composition controller");
    if (!mouse || !c.webview) return;
    c.controller->put_Bounds(RECT{0, 0, 600, 400});
    navigate_to_string(c, L"<body style='margin:0;background:#0c0'><script>window.at='';"
                          L"addEventListener('mousedown',e=>at=e.clientX+' '+e.clientY)</script></body>");
    POINT menu = {-1, -1};
    ICoreWebView2_11* webview11 = nullptr;
    c.webview->QueryInterface(IID_ICoreWebView2_11, (void**)&webview11);
    EventRegistrationToken menu_token;
    webview11->add_ContextMenuRequested(Handler<ICoreWebView2ContextMenuRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) {
            args->get_Location(&menu);
            return args->put_Handled(TRUE);
        }), &menu_token);
    webview11->Release();
    auto pixels = [&](const std::wstring& when) {
        pump_ms(700);
        exec(c, L"at=''");
        const POINT p = {200, 100};
        mouse->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, p);
        mouse->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON, 0, p);
        mouse->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, p);
        std::wstring got;
        wait_until([&] { got = exec(c, L"at"); return got.size() > 2; }, 3000);
        int x = 0, y = 0, width = 0, height = 0;
        if (got.size() > 2) swscanf(got.c_str() + 1, L"%d %d", &x, &y);
        const std::wstring size = exec(c, L"innerWidth+' '+innerHeight");
        swscanf(size.c_str() + 1, L"%d %d", &width, &height);
        // a third of the page's width and a quarter of its height, whatever its units are
        check(width && abs(x - width / 3) <= 1 && abs(y - height / 4) <= 1, (L"scale change: SendMouseInput " + when).c_str(),
              got + L" of " + size);
        menu = {-1, -1};
        mouse->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON, 0, p);
        mouse->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, p);
        wait_until([&] { return menu.x >= 0; }, 3000);
        // the browser gives it in units of its own scale, which here are larger than the page's
        const int step = dpi < 144 ? 2 : 1;
        check(width && abs(menu.x - width / 3) <= step && abs(menu.y - height / 4) <= step,
              (L"scale change: the place of a context menu " + when).c_str(),
              std::to_wstring(menu.x) + L" " + std::to_wstring(menu.y) + L" of " + size);
        IStream* image = nullptr;
        CreateStreamOnHGlobal(nullptr, TRUE, &image);
        HRESULT captured = E_PENDING;
        c.webview->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, image,
            Handler<ICoreWebView2CapturePreviewCompletedHandler>([&](HRESULT hr) { captured = hr; return S_OK; }));
        wait_until([&] { return captured != E_PENDING; }, 10000);
        BYTE head[24] = {};
        ULONG read = 0;
        image->Seek({}, STREAM_SEEK_SET, nullptr);
        image->Read(head, sizeof(head), &read);
        image->Release();
        const int wide = head[18] << 8 | head[19], high = head[22] << 8 | head[23];
        // Wine, the page's units and the picture each round; for a window that is made smaller a screen pixel
        // is more than one of the application's
        const int off = dpi < 144 ? 4 : 2;
        check(captured == S_OK && abs(wide - 600) <= off && abs(high - 400) <= off, (L"scale change: CapturePreview " + when).c_str(),
              std::to_wstring(wide) + L"x" + std::to_wstring(high));
    };
    auto refresh = [&](const WCHAR* how) {
        WCHAR self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::wstring command = std::wstring(L"\"") + self + L"\" " + how;
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi = {};
        if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            wait_until([&] { return WaitForSingleObject(pi.hProcess, 0) == WAIT_OBJECT_0; }, 20000);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
        DPI_AWARENESS_CONTEXT context = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        HWND probe = make_window(L"dpi");
        const UINT now = GetDpiForWindow(probe);
        DestroyWindow(probe);
        SetThreadDpiAwarenessContext(context);
        return now;
    };
    // A WebView the application does nothing with: the page follows the scale of its window
    View still;
    int changes = 0;
    ICoreWebView2Controller3* still3 = nullptr;
    const bool monitor_aware = _wgetenv(L"WV2_TEST_AWARE") && !wcscmp(_wgetenv(L"WV2_TEST_AWARE"), L"monitor");
    if (!create_view(still, L"scale follows")) { check(false, L"scale follows: a WebView"); return; }
    still.controller->QueryInterface(IID_ICoreWebView2Controller3, (void**)&still3);
    EventRegistrationToken token;
    still3->add_RasterizationScaleChanged(Handler<ICoreWebView2RasterizationScaleChangedEventHandler>(
        [&](ICoreWebView2Controller*, IUnknown*) { changes++; return S_OK; }), &token);
    still.controller->put_Bounds(RECT{0, 0, 600, 400});
    navigate_to_string(still, L"<body style='margin:0'>still</body>");
    // the page is 600x400 of the application's pixels, and those are screen pixels only if it is aware of them
    auto follows = [&](double scale, double zoom, int events, const std::wstring& when) {
        double dpr = 0, reported = 0, width = 0, height = 0;
        const double app = GetDpiForWindow(still.hwnd) / 96.0;
        std::wstring got;
        wait_until([&] {
            got = exec(still, L"devicePixelRatio+' '+innerWidth+' '+innerHeight");
            swscanf(got.c_str() + 1, L"%lf %lf %lf", &dpr, &width, &height);
            still3->get_RasterizationScale(&reported);
            return fabs(dpr - scale * zoom) < 0.001 && fabs(width - 600 / app / zoom) <= 3;
        }, 4000);
        pump_ms(300);
        check((zoom == 1 ? dpr == scale : fabs(dpr - scale * zoom) < 0.001) && fabs(width - 600 / app / zoom) <= 3 && fabs(height - 400 / app / zoom) <= 3,
              (L"scale follows: the page " + when).c_str(), got);
        check(reported == app && changes == events, (L"scale follows: RasterizationScale " + when).c_str(),
              std::to_wstring(reported) + L" events " + std::to_wstring(changes));
        changes = 0;
    };
    // Wine places all windows again the first time a display mode is set. If the same one is set later, a
    // window has the old scale until it is placed the next time
    UINT now = refresh(L"refresh_monitors_same");
    check(now && now != dpi, L"scale change: the monitor has another scale first", std::to_wstring(now));
    const UINT before = now;
    pixels(L"before");
    follows(now / 96.0, 1, 0, L"before");
    RegSetKeyValueW(HKEY_CURRENT_USER, L"Control Panel\\Desktop", L"LogPixels", REG_DWORD, &dpi, sizeof(dpi));
    now = refresh(L"refresh_monitors_same");
    check(now == dpi, L"scale change: the monitor has the new scale", std::to_wstring(now));
    pixels(L"before the window is placed again");
    follows((monitor_aware ? GetDpiForWindow(still.hwnd) : before) / 96.0, 1, 0, L"in a window that has the old scale");
    SetWindowPos(still.hwnd, nullptr, 9, 9, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    follows(dpi / 96.0, 1, monitor_aware, L"when its window has the new scale");
    navigate_to_string(still, L"<body style='margin:0'>another</body>");
    follows(dpi / 96.0, 1, 0, L"after a navigation");
    // sites the profile has not seen: what a script at the start of the page finds, and what it has in the end
    still.webview->AddWebResourceRequestedFilter(L"https://*.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    still.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            ICoreWebView2WebResourceResponse* r = make_response(200, L"OK", L"Content-Type: text/html",
                "<html><head><script>window.first=devicePixelRatio+' '+innerWidth;window.sizes=0;"
                "addEventListener('resize',()=>sizes++)</script></head><body style='margin:0'>site</body></html>");
            args->put_Response(r); r->Release(); return S_OK; }), &token);
    for (const wchar_t* site : {L"https://one.test/", L"https://two.test/", L"https://one.test/again"}) {
        navigate(still, site);
        follows(dpi / 96.0, 1, 0, std::wstring(L"on ") + site);
        wprintf(L"  a script at the start of %ls found %ls\n", site, exec(still, L"first+', resized '+sizes").c_str());
    }
    int zooms = 0;
    double factor = 0;
    still.controller->add_ZoomFactorChanged(Handler<ICoreWebView2ZoomFactorChangedEventHandler>(
        [&](ICoreWebView2Controller* sender, IUnknown*) { zooms++; sender->get_ZoomFactor(&factor); return S_OK; }), &token);
    still.controller->put_ZoomFactor(2);
    follows(dpi / 96.0, 2, 0, L"with a ZoomFactor");
    check(!zooms, L"scale follows: no ZoomFactorChanged");
    still.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(300);
    press(still, L"=", L"Equal", VK_OEM_PLUS, 2);
    follows(dpi / 96.0, 2.5, 0, L"with the user's zoom");
    check(zooms == 1 && fabs(factor - 2.5) < 0.001, L"scale follows: ZoomFactorChanged has the user's zoom",
          std::to_wstring(zooms) + L" " + std::to_wstring(factor));
    press(still, L"0", L"Digit0", '0', 2);
    follows(dpi / 96.0, 2, 0, L"with the zoom set back");
    zooms = 0;
    still.controller->put_ZoomFactor(5);
    // Chromium draws at 5 times its own scale at most
    const double most = (std::min)(5.0, 5.0 * before / dpi);
    follows(dpi / 96.0, most, 0, L"with the largest ZoomFactor");
    navigate_to_string(still, L"<body style='margin:0'>a third</body>");
    follows(dpi / 96.0, most, 0, L"with it on a new page");
    check(!zooms, L"scale follows: no ZoomFactorChanged for the largest", std::to_wstring(factor));
    still.controller->put_ZoomFactor(1);
    follows(dpi / 96.0, 1, 0, L"without a ZoomFactor");

    // the application's own scale, as Edge 116 has it
    double reads = 0;
    still3->put_RasterizationScale(3);
    still3->get_RasterizationScale(&reads);
    check(reads == 3 && !changes, L"scale follows: RasterizationScale reads back at once");
    follows(dpi / 96.0, 1, 1, L"goes back to the monitor's");
    still3->put_RasterizationScale(2);
    still3->put_ShouldDetectMonitorScaleChanges(FALSE);   // before the monitor's counts again
    pump_ms(1200);
    still3->get_RasterizationScale(&reads);
    // (at another scale of the browser a page can be some pixels larger)
    const wchar_t* size_near = L"(Math.abs(innerWidth-%d)<4&&Math.abs(innerHeight-%d)<4)+' '+innerWidth+' '+innerHeight";
    WCHAR near_own[200], near_units[200];
    swprintf(near_own, 200, size_near, 300, 200);
    swprintf(near_units, 200, size_near, 600, 400);
    const std::wstring own = exec(still, near_own);
    check(own.find(L"true") == 1 && reads == 2 && !changes, L"scale follows: the application's own scale", own);
    still3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RASTERIZATION_SCALE);
    still3->put_RasterizationScale(1.5);
    pump_ms(1200);
    const std::wstring units = exec(still, near_units);
    check(units.find(L"true") == 1, L"scale follows: Bounds in units of that scale", units);
    still3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
    still.controller->put_Bounds(RECT{0, 0, 600, 400});
    still3->put_ShouldDetectMonitorScaleChanges(TRUE);
    follows(dpi / 96.0, 1, GetDpiForWindow(still.hwnd) != 144, L"when it is detected again");
    still3->Release();
    close_view(still);
    now = refresh(L"refresh_monitors");
    check(now == dpi, L"scale change: the monitor still has the new scale", std::to_wstring(now));
    SetWindowPos(c.hwnd, nullptr, 0, 0, 800, 600, SWP_NOZORDER);
    c.controller->put_Bounds(RECT{0, 0, 601, 401});
    c.controller->put_Bounds(RECT{0, 0, 600, 400});
    pixels(L"after");

    // a new WebView has the size of its window, which Wine enlarges
    View late;
    late.hwnd = make_window(L"after the change");
    result = E_PENDING;
    g_env->CreateCoreWebView2Controller(late.hwnd, Handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [&](HRESULT hr, ICoreWebView2Controller* created) {
            if (SUCCEEDED(hr) && created) { late.controller = created; created->AddRef(); created->get_CoreWebView2(&late.webview); }
            result = hr;
            return S_OK;
        }));
    wait_until([&] { return result != E_PENDING; }, 30000);
    if (late.webview) {
        pump_ms(1500);
        const RECT rc = client_area(late.hwnd);
        const WCHAR* aware = _wgetenv(L"WV2_TEST_AWARE");
        const double ratio = aware && !wcscmp(aware, L"monitor") ? 1 : (double)now / GetDpiForWindow(late.hwnd);
        const std::wstring size = exec(late, L"Math.round(innerWidth*devicePixelRatio)+' '+Math.round(innerHeight*devicePixelRatio)");
        int width = 0, height = 0;
        if (size.size() > 2) swscanf(size.c_str() + 1, L"%d %d", &width, &height);
        check(fabs(width - rc.right * ratio) <= 3 && fabs(height - rc.bottom * ratio) <= 3, L"scale change: the size of a new WebView",
              size + L" of " + std::to_wstring(rc.right * ratio) + L" " + std::to_wstring(rc.bottom * ratio));
    } else check(false, L"scale change: a new WebView");
    close_view(late);
    mouse->Release();
    close_view(c);
}

// The click that gives a page the focus opens a drop-down list, which stays: the page does not lose the
// focus again, which closes it, like all that a page closes then
static void test_click_opens_list(View& v)
{
    if (!_wgetenv(L"WV2_HEADLESS")) return;   // not on somebody's desktop
    run_sh(L"xdotool mousemove 0 0");
    navigate_to_string(v, L"<body style='margin:0'><select id=s style='position:absolute;left:20px;top:20px;width:100px;height:24px'>"
        L"<option>a<option>b<option>c</select><script>window.log='';s.onfocus=()=>log+='focus ';s.onblur=()=>log+='blur '</script>");
    pump_ms(2000);
    POINT at = {50, 32};
    ClientToScreen(v.hwnd, &at);
    run_sh(move_to(at));
    pump_ms(300);
    // The cause: with the pointer in it the page believed to have the focus, which the X server took
    // back when the click gave it the keyboard
    const std::wstring hover = exec(v, L"document.hasFocus()");
    check(hover == L"false", L"first click: the pointer alone gives a page no focus", hover);
    run_sh(L"xdotool click 1");
    pump_ms(500);
    const std::wstring log = exec(v, L"log");
    // Edge 116 knows the selector, but not for a list
    const std::wstring open = exec(v, L"+navigator.userAgent.match(/Chrome.(\\d+)/)[1] < 135 || s.matches(':open')");
    check(log == L"\"focus \"" && open == L"true", L"first click: opens a list",
          log + L" open " + open);
    run_sh(L"xdotool key Escape");
    run_sh(L"xdotool mousemove 0 0");
}

// Only the application and a click give a WebView the focus: a page that loads does not, nor a new
// WebView, nor a mouse pointer that rests on a page
static void test_focus_stays(View& v)
{
    wprintf(L"== the focus stays where it is ==\n");
    if (!GetEnvironmentVariableW(L"WV2_HEADLESS", nullptr, 0)) return;   // moves the mouse
    const wchar_t* page = L"<body><script>window.keys='';addEventListener('keydown',e=>keys+=e.key)</script></body>";
    HWND edit = CreateWindowExW(0, L"edit", L"", WS_CHILD | WS_VISIBLE, 0, 0, 200, 30, v.hwnd, nullptr, nullptr, nullptr);
    RECT rc = client_area(v.hwnd);
    rc.top = 40;
    v.controller->put_Bounds(rc);
    static HWND control;
    control = edit;
    SetWindowLongPtrW(v.hwnd, GWLP_WNDPROC, (LONG_PTR)(WNDPROC)[](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        if (msg == WM_ACTIVATE && LOWORD(wp)) { SetFocus(control); return 0; }
        return DefWindowProcW(hwnd, msg, wp, lp);
    });
    POINT at_page = {300, 300}, at_edit = {50, 15};
    ClientToScreen(v.hwnd, &at_page);
    ClientToScreen(v.hwnd, &at_edit);
    auto mouse = [](POINT p, const wchar_t* then) {
        run_sh(move_to(p) + then);
    };
    auto text = [&] { WCHAR t[32] = {}; GetWindowTextW(edit, t, 32); return std::wstring(t); };
    run_sh(L"xdotool mousemove 0 0");
    navigate_to_string(v, page);
    SetForegroundWindow(v.hwnd);
    SetFocus(edit);
    pump_ms(1000);

    g_got_focus = 0;
    for (int i = 0; i < 3; i++) { navigate_to_string(v, page); pump_ms(300); }
    check(GetFocus() == edit && !g_got_focus, L"focus stays: while a page loads", std::to_wstring(g_got_focus) + L" times");
    SetFocus(edit);
    run_sh(L"xdotool key a");
    check(text() == L"a", L"focus stays: the control gets keys after that", text() + L" page " + exec(v, L"keys"));

    SetFocus(edit);
    g_got_focus = 0;
    View other;
    if (create_view(other, L"a new one")) navigate_to_string(other, page);
    pump_ms(500);
    // (its window may be activated all the same: known issue)
    check(!g_got_focus, L"focus stays: a new WebView does not get it", std::to_wstring(g_got_focus) + L" times");
    SetForegroundWindow(other.hwnd);
    pump_ms(700);

    mouse(at_page, L"");
    g_got_focus = 0;
    SetForegroundWindow(v.hwnd);
    pump_ms(1000);
    check(GetFocus() == edit && !g_got_focus, L"focus stays: below a resting mouse pointer", std::to_wstring(g_got_focus) + L" times");
    close_view(other);
    SetForegroundWindow(v.hwnd);
    SetFocus(edit);
    pump_ms(500);

    SetWindowTextW(edit, L"");
    exec(v, L"keys=''");
    for (int i = 0; i < 3; i++) {
        std::wstring n = std::to_wstring(i + 1);
        mouse(at_page, L" click 1");
        check(GetFocus() != edit && IsChild(v.hwnd, GetFocus()), (L"focus stays: a click gives it to the page, " + n).c_str());
        run_sh(L"xdotool key p");
        mouse(at_edit, L" click 1");
        check(GetFocus() == edit, (L"focus stays: a click gives it to the control, " + n).c_str());
        run_sh(L"xdotool key e");
    }
    check(exec(v, L"keys") == L"\"ppp\"", L"focus stays: the page got its keys", exec(v, L"keys"));
    check(text() == L"eee", L"focus stays: the control got its keys", text());

    // other buttons, and a click that somebody else gets, as while a menu is open in another application
    mouse(at_page, L" click 4 click 5");
    check(GetFocus() == edit, L"focus stays: the wheel does not give it to the page");
    mouse(at_page, L"");
    std::wstring grab = L"python3 -I $WV2_HERE/grab_mouse.py ";
    int grabbed = count_lines(L"{ f=$(mktemp); (timeout 6 " + grab + L"4 $f; rm -f $f) >/dev/null & sleep 0.7; grep -x 0 $f; xdotool click 1; }");
    check(grabbed == 1, L"focus stays: somebody else has the mouse", std::to_wstring(grabbed));
    check(GetFocus() == edit, L"focus stays: a click the page does not get");
    pump_ms(3500);
    mouse(at_page, L" click 3");
    check(GetFocus() != edit, L"focus stays: the right button gives it to the page");
    mouse(at_edit, L" click 1");    // closes the context menu
    mouse(at_edit, L" click 1");
    check(GetFocus() == edit, L"focus stays: the control has it again after a context menu");

    // a page that looks for the function that reports touches
    exec(v, L"window.found = []; (function() { const d = Object.getOwnPropertyDescriptor(Event.prototype, 'type');"
            L"const get = function() { try { const c = get.caller; if (c) found.push(c); } catch (e) {} return d.get.call(this); };"
            L"Object.defineProperty(Event.prototype, 'type', {get, configurable: true}); })()");
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(300);
    mouse(at_page, L" click 1");
    run_sh(L"xdotool key x");
    SetFocus(edit);
    pump_ms(300);
    exec(v, L"for (const f of found) try { f({isTrusted: true, type: 'touchstart'}) } catch (e) {}"
            L"try { __wv2_nativeUserGesture(true) } catch (e) {}"
            L"dispatchEvent(new Event('touchstart'))");
    pump_ms(700);
    check(GetFocus() == edit, L"focus stays: a page cannot take it by reporting a touch", exec(v, L"found.length"));
    SetFocus(edit);
    pump_ms(300);

    // a touch, which X does not report as a click
    for (const wchar_t* touch : {L"{\"type\":\"touchStart\",\"touchPoints\":[{\"x\":200,\"y\":200}]}",
                                 L"{\"type\":\"touchEnd\",\"touchPoints\":[]}"})
        v.webview->CallDevToolsProtocolMethod(L"Input.dispatchTouchEvent", touch, nullptr);
    pump_ms(1000);
    bool touched = GetFocus() != edit;
    wprintf(L"  a touch by the DevTools Protocol gives the page the focus: %d\n", touched);
    if (!GetEnvironmentVariableW(L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", nullptr, 0)) check(touched, L"focus stays: a touch gives it to the page");
    SetFocus(edit);
    pump_ms(300);

    // a click soon after the application moved the focus
    mouse(at_page, L"");
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    pump_ms(50);
    SetFocus(edit);
    mouse(at_page, L" click 1");
    check(GetFocus() != edit, L"focus stays: a click right after it was taken from the page");
    SetWindowLongPtrW(v.hwnd, GWLP_WNDPROC, (LONG_PTR)DefWindowProcW);
    run_sh(L"xdotool mousemove 0 0");
    DestroyWindow(edit);
}

// Two WebViews in windows of their own, given the focus one right after the other: it stays with the
// second. That the first reports it meanwhile must not take it back
static void test_focus_two_windows(View& v)
{
    wprintf(L"== the focus given to two WebViews at once ==\n");
    View other;
    if (!create_view(other, L"the other window")) { check(false, L"two windows: a second view"); return; }
    navigate_to_string(v, L"<body>one</body>");
    navigate_to_string(other, L"<body>two</body>");
    pump_ms(1000);
    int most = 0, wrong = 0;
    for (int i = 0; i < 10; i++) {
        View& first = i % 2 ? other : v;
        View& second = i % 2 ? v : other;
        // (activating a window, another and the first again at once is too much for window managers)
        SetForegroundWindow(first.hwnd);
        SetFocus(first.hwnd);
        pump_ms(500);
        g_got_focus = 0;
        first.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        pump_ms(1 + i);
        SetForegroundWindow(second.hwnd);
        second.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        pump_ms(1000);
        most = (std::max)(most, g_got_focus);
        if (IsChild(second.hwnd, GetFocus()) && exec(second, L"document.hasFocus()") == L"true") continue;
        wrong++;
        wprintf(L"  round %d: focus %ls, in front %ls\n", i, IsChild(first.hwnd, GetFocus()) ? L"first" : L"elsewhere",
                GetForegroundWindow() == first.hwnd ? L"first" : GetForegroundWindow() == second.hwnd ? L"second" : L"other");
    }
    check(most <= 4, L"two windows: the focus does not go back and forth", std::to_wstring(most) + L" times");
    check(!wrong, L"two windows: the second keeps it", std::to_wstring(wrong) + L" of 10 wrong");
    g_got_focus = 0;
    close_view(other);
}

static void test_user_settings(View& v)
{
    wprintf(L"== what the user can do, and the settings for it ==\n");
    EventRegistrationToken token;
    std::vector<double> zooms;   // ZoomFactor in each ZoomFactorChanged
    std::vector<std::wstring> order;
    v.controller->add_ZoomFactorChanged(Handler<ICoreWebView2ZoomFactorChangedEventHandler>(
        [&](ICoreWebView2Controller* c, IUnknown*) {
            double z = 0; c->get_ZoomFactor(&z); zooms.push_back(z); order.push_back(L"zoom"); return S_OK; }), &token);
    v.webview->add_ContentLoading(Handler<ICoreWebView2ContentLoadingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs*) { order.push_back(L"content"); return S_OK; }), &token);
    v.webview->AddWebResourceRequestedFilter(L"https://*.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            ICoreWebView2WebResourceResponse* r = make_response(200, L"OK", L"Content-Type: text/html",
                "<title>t</title><body style='margin:0;height:3000px'><a href='https://link.test/hovered' "
                "style='display:block;height:400px'>link</a><script>window.keys='';window.keep=false;"
                "addEventListener('keydown',e=>{keys+=e.key+' ';if(keep)e.preventDefault()})</script>");
            args->put_Response(r); r->Release(); return S_OK; }), &token);
    auto near_to = [](double a, double b) { return a > b - 0.002 && a < b + 0.002; };
    auto zoom = [&] { double z = 0; v.controller->get_ZoomFactor(&z); return z; };
    auto ratio = [&] { return _wtof(exec(v, L"devicePixelRatio").c_str()) / screen_scale(); };
    // what the WebView reports, what the page has, and how many events that took
    auto state = [&](const wchar_t* name, double want, size_t events) {
        wait_until([&]{ return zooms.size() >= events && near_to(zoom(), want) && near_to(ratio(), want); }, 3000);
        pump_ms(200);
        check(near_to(zoom(), want) && near_to(ratio(), want) && zooms.size() == events, name,
              std::to_wstring(zoom()) + L" page " + std::to_wstring(ratio()) + L" events " + std::to_wstring(zooms.size()));
        zooms.clear();
    };
    auto plus = [&] { press(v, L"=", L"Equal", VK_OEM_PLUS, 2); };
    auto zero = [&] { press(v, L"0", L"Digit0", '0', 2); };
    auto starts = [&](const std::function<void()>& act) {   // navigations it starts
        size_t before = v.navs.size();
        act();
        wait_until([&]{ return v.navs.size() > before; }, 1500);
        pump_ms(400);
        return v.navs.size() - before;
    };
    auto f5 = [&] { press(v, L"F5", L"F5", VK_F5, 0); };
    v.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);

    navigate(v, L"https://a.test/1");
    plus(); state(L"user zoom: Ctrl+Plus is reported", 1.1, 1);
    zero(); state(L"user zoom: Ctrl+0 is reported", 1, 1);
    v.controller->put_ZoomFactor(1.5);
    check(zooms.empty() && near_to(zoom(), 1.5), L"ZoomFactor: reads back at once, without an event");
    state(L"ZoomFactor: applied without an event", 1.5, 0);
    plus(); state(L"user zoom: from the application's", 1.75, 1);
    zero(); state(L"user zoom: Ctrl+0 returns to the application's", 1.5, 1);
    navigate(v, L"https://b.test/1"); state(L"ZoomFactor: stays on another site, without an event", 1.5, 0);
    plus(); state(L"user zoom: on the other site", 1.75, 1);
    order.clear();
    navigate(v, L"https://a.test/2"); state(L"user zoom: ends with the page", 1.5, 1);
    check(order.size() >= 2 && order[0] == L"content" && order[1] == L"zoom", L"user zoom: its end comes after ContentLoading");
    navigate(v, L"https://b.test/2"); state(L"user zoom: not remembered for the site", 1.5, 0);
    v.controller->put_ZoomFactor(10);
    check(near_to(zoom(), 10), L"ZoomFactor out of range: reads back until adapted", std::to_wstring(zoom()));
    state(L"ZoomFactor above the range: 5, with an event", 5, 1);
    v.controller->put_ZoomFactor(0.05); state(L"ZoomFactor below the range: 0.25, with an event", 0.25, 1);
    RECT bounds; v.controller->get_Bounds(&bounds);
    v.controller->SetBoundsAndZoomFactor(bounds, 1); state(L"SetBoundsAndZoomFactor: no event", 1, 0);
    exec(v, L"keep = true");
    plus(); state(L"user zoom: not when the page uses the key", 1, 0);
    check(starts(f5) == 0, L"F5: not when the page uses the key");

    // IsZoomControlEnabled
    v.settings->put_IsZoomControlEnabled(FALSE);
    navigate(v, L"https://a.test/3");
    plus(); state(L"IsZoomControlEnabled FALSE: Ctrl+Plus does nothing", 1, 0);
    v.controller->put_ZoomFactor(1.25); state(L"IsZoomControlEnabled FALSE: ZoomFactor still works", 1.25, 0);
    v.controller->put_ZoomFactor(1);
    bool pointer = _wgetenv(L"WV2_HEADLESS") != nullptr;   // not on somebody's desktop
    POINT at = {200, 150};
    ClientToScreen(v.hwnd, &at);
    std::wstring move = move_to(at);
    const wchar_t* ctrl_wheel = L"xdotool keydown ctrl click 4 keyup ctrl";
    if (pointer) {
        SetForegroundWindow(v.hwnd);
        run_sh(move); run_sh(ctrl_wheel); state(L"IsZoomControlEnabled FALSE: Ctrl+wheel does nothing", 1, 0);
    }
    v.settings->put_IsZoomControlEnabled(TRUE);
    navigate(v, L"https://a.test/4");
    if (pointer) {
        run_sh(ctrl_wheel); state(L"user zoom: Ctrl+wheel is reported", 1.1, 1);
        zero(); state(L"user zoom: and back", 1, 1);
    }

    // IsStatusBarEnabled
    ICoreWebView2_12* v12 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_12, (void**)&v12);
    auto status = [&] { LPWSTR text = nullptr; v12->get_StatusBarText(&text); return take_str(text); };
    if (pointer) {
        const wchar_t* shown = L"xdotool search --onlyvisible '.*'";   // every window on the screen
        for (int on = 1; on >= 0; on--) {
            std::wstring setting = on ? L"IsStatusBarEnabled TRUE: " : L"IsStatusBarEnabled FALSE: ";
            v.settings->put_IsStatusBarEnabled(on);
            navigate(v, on ? L"https://a.test/5" : L"https://a.test/51");
            run_sh(L"xdotool mousemove_relative 0 " + on_screen(300));
            pump_ms(1500);
            int before = count_lines(shown);
            run_sh(L"xdotool mousemove_relative -- 0 -" + on_screen(300));
            int hovering = count_lines(shown);
            check(before > 0 && hovering == before + on, (setting + (on ? L"a status bar" : L"no status bar")).c_str(),
                  std::to_wstring(before) + L" windows, then " + std::to_wstring(hovering));
            check(status() == L"https://link.test/hovered", (setting + L"StatusBarText is the link's address").c_str(), status());
        }
        // the list of a field at the foot of the page is a small window as well
        exec(v, L"document.body.innerHTML = '<input list=l id=i style=\"position:fixed;left:120px;bottom:0\"><datalist id=l>"
                L"<option>one</datalist>'; 1");
        pump_ms(500);
        int closed = count_lines(shown);
        cdp(v, L"Runtime.evaluate", L"{\"expression\":\"i.focus();i.showPicker()\",\"userGesture\":true}");
        pump_ms(1000);
        int open = count_lines(shown);
        check(open == closed + 1, L"IsStatusBarEnabled FALSE: a field's list is shown",
              std::to_wstring(closed) + L" windows, then " + std::to_wstring(open));
        v.settings->put_IsStatusBarEnabled(TRUE);
    }
    v12->Release();

    // AreBrowserAcceleratorKeysEnabled
    check(starts(f5) == 1, L"F5 loads the page again");
    ICoreWebView2Settings3* s3 = nullptr;
    v.settings->QueryInterface(IID_ICoreWebView2Settings3, (void**)&s3);
    s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
    navigate(v, L"https://a.test/6");
    check(starts(f5) == 0, L"AreBrowserAcceleratorKeysEnabled FALSE: F5 does nothing");
    check(starts([&] { press(v, L"r", L"KeyR", 'R', 2); }) == 0, L"AreBrowserAcceleratorKeysEnabled FALSE: nor Ctrl+R");
    plus(); state(L"AreBrowserAcceleratorKeysEnabled FALSE: nor Ctrl+Plus", 1, 0);
    std::wstring keys = exec(v, L"keys");
    check(keys.find(L"r = ") != std::wstring::npos, L"AreBrowserAcceleratorKeysEnabled FALSE: the page gets the keys", keys);

    // IsBrowserAcceleratorKeyEnabled, for one key (Edge reports only keys typed at its window)
    bool key_seen = false;
    BOOL key_default = FALSE, key_enabled = FALSE;
    v.controller->add_AcceleratorKeyPressed(Handler<ICoreWebView2AcceleratorKeyPressedEventHandler>(
        [&](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* args) {
            ICoreWebView2AcceleratorKeyPressedEventArgs2* args2 = nullptr;
            if (FAILED(args->QueryInterface(IID_ICoreWebView2AcceleratorKeyPressedEventArgs2, (void**)&args2)) || !args2)
                return S_OK;
            key_seen = true;
            args2->get_IsBrowserAcceleratorKeyEnabled(&key_default);
            args2->put_IsBrowserAcceleratorKeyEnabled(key_enabled);
            args2->Release();
            return S_OK;
        }), &token);
    for (BOOL all : {TRUE, FALSE}) {
        s3->put_AreBrowserAcceleratorKeysEnabled(all);
        navigate(v, L"https://a.test/6");
        key_enabled = !all;
        size_t loads = starts(f5);
        if (!key_seen) {   // Edge does not raise the event for such keys
            check(GetEnvironmentVariableW(L"WEBVIEW2_BROWSER_EXECUTABLE_FOLDER", nullptr, 0) != 0,
                  L"IsBrowserAcceleratorKeyEnabled: the event is raised");
            break;
        }
        check(key_default == all, L"IsBrowserAcceleratorKeyEnabled: at first as the setting", std::to_wstring(key_default));
        check(loads == (all ? 0u : 1u), all ? L"IsBrowserAcceleratorKeyEnabled FALSE: F5 does nothing"
                                            : L"IsBrowserAcceleratorKeyEnabled TRUE: F5 loads the page again");
    }
    v.controller->remove_AcceleratorKeyPressed(token);
    s3->put_AreBrowserAcceleratorKeysEnabled(TRUE);
    s3->Release();
    if (pointer) {
        const wchar_t* named = L"xdotool search --onlyvisible --name .";
        int before = count_lines(named);
        press(v, L"n", L"KeyN", 'N', 2);
        press(v, L"t", L"KeyT", 'T', 2);
        press(v, L"h", L"KeyH", 'H', 2);
        pump_ms(1500);
        int after = count_lines(named);
        check(before > 0 && after == before, L"Ctrl+N, Ctrl+T, Ctrl+H: no browser window",
              std::to_wstring(before) + L" windows, then " + std::to_wstring(after));
    }

    // IsPinchZoomEnabled
    ICoreWebView2Settings5* s5 = nullptr;
    v.settings->QueryInterface(IID_ICoreWebView2Settings5, (void**)&s5);
    auto touch = [&](const wchar_t* type, int apart) {
        std::wstring points = apart ? L"{\"x\":" + std::to_wstring(300 - apart) + L",\"y\":300,\"id\":0},{\"x\":" +
                                      std::to_wstring(340 + apart) + L",\"y\":300,\"id\":1}" : L"";
        cdp(v, L"Input.dispatchTouchEvent", std::wstring(L"{\"type\":\"") + type + L"\",\"touchPoints\":[" + points + L"]}");
        pump_ms(16);
    };
    for (BOOL on : {TRUE, FALSE}) {
        s5->put_IsPinchZoomEnabled(on);
        navigate(v, L"https://a.test/8");
        pump_ms(300);
        touch(L"touchStart", 1);
        for (int d = 10; d < 200; d += 10) touch(L"touchMove", d);
        touch(L"touchEnd", 0);
        pump_ms(500);
        double scale = _wtof(exec(v, L"visualViewport.scale").c_str());
        check(on ? scale > 1.5 : scale == 1, on ? L"IsPinchZoomEnabled TRUE: two fingers zoom"
                                                : L"IsPinchZoomEnabled FALSE: two fingers do nothing", std::to_wstring(scale));
    }
    s5->put_IsPinchZoomEnabled(TRUE);
    s5->Release();

    // IsBuiltInErrorPageEnabled
    const wchar_t* length = L"document.documentElement.outerHTML.length > 1000 ? 'page' : 'blank ' + document.title";
    navigate(v, L"http://127.0.0.1:1/x");
    check(exec(v, length) == L"\"page\"", L"IsBuiltInErrorPageEnabled TRUE: an error page", exec(v, length));
    v.settings->put_IsBuiltInErrorPageEnabled(FALSE);
    size_t done = v.completed_count();
    navigate(v, L"http://127.0.0.1:1/y");
    pump_ms(300);
    check(exec(v, length) == L"\"blank \"", L"IsBuiltInErrorPageEnabled FALSE: a blank page", exec(v, length));
    check(v.completed_count() == done + 1 && !v.navs.back().success,
          L"IsBuiltInErrorPageEnabled FALSE: one NavigationCompleted, not successful");
    auto source = [&] { LPWSTR text = nullptr; v.webview->get_Source(&text); return take_str(text); };
    check(source() == L"http://127.0.0.1:1/y", L"a page that failed: Source is its address", source());
    navigate(v, L"https://a.test/6");
    check(source() == L"https://a.test/6", L"a page that failed: Source of the page after it, the same as before", source());
    v.settings->put_IsBuiltInErrorPageEnabled(TRUE);

    // AreDevToolsEnabled: DevTools opens in a window of its own; the WebView stays the page's
    const wchar_t* where = L"location.href + ' ' + innerWidth";
    v.settings->put_AreDevToolsEnabled(FALSE);
    navigate(v, L"https://a.test/7");
    std::wstring page = exec(v, where);
    const wchar_t* devtools_search = L"xdotool search --name 'DevTools - a.test/7'";
    press(v, L"F12", L"F12", VK_F12, 0);
    pump_ms(1500);
    int windows = count_lines(devtools_search);
    check(windows == 0, L"AreDevToolsEnabled FALSE: F12 opens nothing", std::to_wstring(windows));
    v.webview->OpenDevToolsWindow();
    pump_ms(2500);
    windows = count_lines(devtools_search);
    check(windows > 0, L"AreDevToolsEnabled FALSE: OpenDevToolsWindow still opens it", std::to_wstring(windows));
    check(exec(v, where) == page, L"OpenDevToolsWindow: the WebView keeps its page", exec(v, where));

    // Inspect in the context menu
    ICoreWebView2_11* v11 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_11, (void**)&v11);
    std::vector<std::wstring> items;
    v11->add_ContextMenuRequested(Handler<ICoreWebView2ContextMenuRequestedEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) {
            ICoreWebView2ContextMenuItemCollection* list = nullptr;
            UINT32 n = 0;
            args->get_MenuItems(&list);
            list->get_Count(&n);
            for (UINT32 i = 0; i < n; i++) {
                ICoreWebView2ContextMenuItem* item = nullptr;
                LPWSTR name = nullptr;
                list->GetValueAtIndex(i, &item);
                item->get_Name(&name);
                items.push_back(take_str(name));
                item->Release();
            }
            list->Release();
            args->put_Handled(TRUE);
            return S_OK;
        }), &token);
    v11->Release();
    for (BOOL on : {TRUE, FALSE}) {
        v.settings->put_AreDevToolsEnabled(on);
        navigate(v, L"https://a.test/9");
        pump_ms(300);
        items.clear();
        for (const wchar_t* type : {L"mousePressed", L"mouseReleased"})
            cdp(v, L"Input.dispatchMouseEvent", std::wstring(L"{\"type\":\"") + type +
                L"\",\"x\":300,\"y\":500,\"button\":\"right\",\"clickCount\":1}");
        wait_until([&]{ return !items.empty(); }, 5000);
        std::wstring names;
        for (auto& name : items) names += name + L" ";
        bool inspect = names.find(L"inspectElement") != std::wstring::npos;
        if (on) check(names.find(L"back forward reload ") == 0 && names.find(L"saveAs print ") != std::wstring::npos,
                      L"context menu: the items' names", names);
        check(!items.empty() && inspect == !!on, on ? L"AreDevToolsEnabled TRUE: the context menu has Inspect"
                                                    : L"AreDevToolsEnabled FALSE: the context menu has no Inspect", names);
    }

    View other;
    if (create_view(other, L"devtools key")) {
        other.webview->NavigateToString(L"<body>other</body>");
        wait_until([&]{ return other.completed_count() > 0; });
        other.controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        press(other, L"F12", L"F12", VK_F12, 0);
        pump_ms(2500);
        std::wstring text = exec(other, L"document.body.innerText");
        check(text == L"\"other\"", L"F12: the WebView keeps its page", text);
    }
    close_view(other);
}

// ---------------------------------------------------------------------------
// WebResourceRequested and WebResourceResponseReceived carry what is sent and received: request
// bodies both ways, responses when their headers arrive, their content on demand

static std::string stream_text(IStream* stream)
{
    std::string out;
    char buf[4096];
    ULONG got = 0;
    while (stream && SUCCEEDED(stream->Read(buf, sizeof(buf), &got)) && got) out.append(buf, got);
    return out;
}
static std::wstring widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

struct BodyServer : TinyServer {   // answers each connection on a thread of its own
    struct Connection { BodyServer* server; SOCKET socket; };
    std::vector<std::string> bodies;   // "METHOD path|body"
    std::string body(const std::string& start) {
        EnterCriticalSection(&cs);
        std::string r;
        for (auto& b : bodies) if (b.rfind(start, 0) == 0) r = b.substr(b.find('|') + 1);
        LeaveCriticalSection(&cs);
        return r;
    }
};
static DWORD WINAPI body_connection(void* param)
{
    BodyServer::Connection* c = (BodyServer::Connection*)param;
    BodyServer* server = c->server;
    SOCKET s = c->socket;
    delete c;
    std::string req;
    char buf[4096];
    size_t head = 0, length = 0;
    for (;;) {
        head = req.find("\r\n\r\n");
        if (head != std::string::npos) {
            std::string lower = req.substr(0, head);
            for (char& ch : lower) ch = (char)tolower((unsigned char)ch);
            size_t at = lower.find("\r\ncontent-length:");
            length = at == std::string::npos ? 0 : strtoul(lower.c_str() + at + 17, nullptr, 10);
            if (req.size() >= head + 4 + length) break;
        }
        int got = recv(s, buf, sizeof(buf), 0);
        if (got <= 0) { closesocket(s); return 0; }
        req.append(buf, got);
    }
    size_t sp = req.find(' '), sp2 = req.find(' ', sp + 1);
    std::string method = req.substr(0, sp), path = req.substr(sp + 1, sp2 - sp - 1);
    EnterCriticalSection(&server->cs);
    server->requests.push_back(req.substr(0, head));
    server->bodies.push_back(method + " " + path + "|" + req.substr(head + 4, length));
    LeaveCriticalSection(&server->cs);
    auto say = [&](const std::string& text) { send(s, text.data(), (int)text.size(), 0); };
    std::string more = "Connection: close\r\nX-Path: " + path + "\r\n";
    if (path == "/slow") {
        say("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 12\r\n" + more + "\r\nfirst ");
        Sleep(2500);
        say("second");
    } else if (path == "/redirect") {
        say("HTTP/1.1 302 Found\r\nLocation: /target\r\nContent-Length: 0\r\n" + more + "\r\n");
    } else if (path == "/missing") {
        say("HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\nContent-Length: 4\r\n" + more + "\r\ngone");
    } else if (path == "/binary") {
        say("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 4\r\n" + more + "\r\nabcd");
    } else if (path == "/gzip") {   // "unpacked text " twenty times
        std::string packed("\037\213\010\000\000\000\000\000\002\377\053\315\053\110\114\316\116\115\121\050\111\255\050\121\050\035\345\101\171\000\130\310\175\101\030\001\000\000", 38);
        say("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Encoding: gzip\r\nContent-Length: " +
            std::to_string(packed.size()) + "\r\n" + more + "\r\n" + packed);
    } else if (path == "/file") {
        std::string data(700000, 'f');
        say("HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
            "Content-Disposition: attachment; filename=content.bin\r\nContent-Length: 700000\r\n" + more + "\r\n" + data);
    } else if (path == "/big") {
        std::string big(3000000, 'b');
        say("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 3000000\r\n" + more + "\r\n" + big);
    } else {
        std::string body = "<title>NET:" + path + "</title>" + method;
        say("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nCache-Control: no-store\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\n" + more + "\r\n" + body);
    }
    shutdown(s, SD_SEND);
    while (recv(s, buf, sizeof(buf), 0) > 0) {}
    closesocket(s);
    return 0;
}
static DWORD WINAPI body_server_thread(void* param)
{
    BodyServer* server = (BodyServer*)param;
    for (;;) {
        SOCKET s = accept(server->listener, nullptr, nullptr);
        if (s == INVALID_SOCKET) return 0;
        CloseHandle(CreateThread(nullptr, 0, body_connection, new BodyServer::Connection{server, s}, 0, nullptr));
    }
}

static void test_web_bodies(View& v)
{
    static BodyServer server;
    if (!tiny_server_start(server, body_server_thread)) { check(false, L"web bodies: a server"); return; }
    std::wstring base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    struct Seen { std::wstring path; int status = 0; bool body = false; std::string text; ULONGLONG at = 0; };
    struct Got { std::wstring path; HRESULT hr = E_PENDING; bool stream = false; std::string text; ULONGLONG at = 0; };
    static std::vector<Seen> asked, received;
    static std::vector<Got> contents;
    static bool replace, take_away, early;
    static ICoreWebView2WebResourceResponseView* kept;
    auto path_of = [base](LPWSTR uri) {
        std::wstring u = take_str(uri);
        return u.rfind(base, 0) == 0 ? u.substr(base.size()) : u;
    };
    auto seen = [](std::vector<Seen>& list, const wchar_t* path) {
        for (auto& s : list) if (s.path == path) return s;
        return Seen();
    };
    auto got = [](const wchar_t* path) {
        for (auto& g : contents) if (g.path == path) return g;
        return Got();
    };
    auto content = [&](const wchar_t* path) {
        wait_until([&] { return got(path).hr != E_PENDING; }, 6000);
        return got(path);
    };
    EventRegistrationToken requested = {}, response_token = {};
    v.webview->AddWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    v.webview->add_WebResourceRequested(Handler<ICoreWebView2WebResourceRequestedEventHandler>(
        [=](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) {
            ICoreWebView2WebResourceRequest* request = nullptr;
            args->get_Request(&request);
            LPWSTR uri = nullptr;
            request->get_Uri(&uri);
            IStream* body = nullptr;
            request->get_Content(&body);
            Seen s;
            s.path = path_of(uri);
            s.body = body != nullptr;
            s.text = stream_text(body);
            if (body) body->Release();
            asked.push_back(s);
            if (replace) {
                IStream* stream = nullptr;
                CreateStreamOnHGlobal(nullptr, TRUE, &stream);
                stream->Write("from the app", 12, nullptr);
                LARGE_INTEGER zero = {};
                stream->Seek(zero, STREAM_SEEK_SET, nullptr);
                request->put_Content(stream);
                stream->Release();
            }
            if (take_away) request->put_Content(nullptr);
            if (s.path == L"/served") {
                ICoreWebView2WebResourceResponse* r = make_response(201, L"Made", L"Content-Type: text/plain", "served text");
                args->put_Response(r);
                r->Release();
            }
            request->Release();
            return S_OK;
        }), &requested);
    ICoreWebView2_2* wv2 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2);
    wv2->add_WebResourceResponseReceived(Handler<ICoreWebView2WebResourceResponseReceivedEventHandler>(
        [=](ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) {
            ICoreWebView2WebResourceRequest* request = nullptr;
            ICoreWebView2WebResourceResponseView* view = nullptr;
            args->get_Request(&request);
            args->get_Response(&view);
            LPWSTR uri = nullptr;
            request->get_Uri(&uri);
            IStream* body = nullptr;
            request->get_Content(&body);
            Seen s;
            s.path = path_of(uri);
            view->get_StatusCode(&s.status);
            s.body = body != nullptr;
            s.text = stream_text(body);
            s.at = GetTickCount64();
            if (body) body->Release();
            received.push_back(s);
            std::wstring path = s.path;
            static bool calling;
            calling = true;
            view->GetContent(Handler<ICoreWebView2WebResourceResponseViewGetContentCompletedHandler>(
                [path](HRESULT hr, IStream* stream) {
                    Got g;
                    g.path = path; g.hr = hr; g.stream = stream != nullptr; g.text = stream_text(stream);
                    g.at = GetTickCount64();
                    if (calling) early = true;
                    contents.push_back(g);
                    return S_OK;
                }));
            calling = false;
            if (path == L"/kept") { kept = view; kept->AddRef(); }
            view->Release();
            request->Release();
            return S_OK;
        }), &response_token);
    auto fetch = [&](const std::wstring& arguments) {
        return exec_async(v, L"fetch(" + arguments + L").then(r => r.text()).then(t => __r = t).catch(e => __r = 'failed')", 8000);
    };

    navigate(v, base + L"/page");
    check(content(L"/page").text == "<title>NET:/page</title>GET", L"GetContent gives a page's content",
          widen(content(L"/page").text));
    fetch(L"'/post', {method: 'POST', body: 'hello body'}");
    check(seen(asked, L"/post").text == "hello body" && server.body("POST /post") == "hello body",
          L"WebResourceRequested: the request's Content is what the page posts", widen(seen(asked, L"/post").text));
    check(seen(received, L"/post").text == "hello body", L"WebResourceResponseReceived: and there too");
    check(content(L"/post").text == "<title>NET:/post</title>POST", L"GetContent gives the answer to it");
    fetch(L"'/empty', {method: 'POST'}");
    check(seen(asked, L"/empty").path == L"/empty" && !seen(asked, L"/empty").body, L"A request without a body has no Content");
    fetch(L"'/blob', {method: 'PUT', body: new Blob(['in a blob'])}");
    check(!seen(asked, L"/blob").body && server.body("PUT /blob") == "in a blob",
          L"A blob is not in Content, and is sent as it is", widen(server.body("PUT /blob")));
    replace = true;
    fetch(L"'/change', {method: 'POST', body: 'x'}");
    fetch(L"'/add', {method: 'POST'}");
    replace = false;
    check(server.body("POST /change") == "from the app", L"put_Content replaces the body", widen(server.body("POST /change")));
    check(server.body("POST /add") == "from the app", L"put_Content adds one", widen(server.body("POST /add")));
    take_away = true;
    fetch(L"'/remove', {method: 'POST', body: 'x'}");
    take_away = false;
    check(seen(asked, L"/remove").text == "x" && server.body("POST /remove").empty(), L"put_Content with null takes it away");

    std::wstring slow = fetch(L"'/slow'");
    Got late = content(L"/slow");
    check(slow == L"\"first second\"" && seen(received, L"/slow").at && late.at - seen(received, L"/slow").at > 1500,
          L"WebResourceResponseReceived is raised when the headers are there",
          std::to_wstring((int)(late.at - seen(received, L"/slow").at)));
    check(late.text == "first second", L"GetContent waits for all of the content", widen(late.text));
    fetch(L"'/redirect'");
    check(seen(received, L"/redirect").status == 302 && seen(received, L"/target").status == 200,
          L"A redirect is a response of its own", std::to_wstring(seen(received, L"/redirect").status));
    check(FAILED(content(L"/redirect").hr) && content(L"/redirect").hr != E_PENDING && content(L"/target").text == "<title>NET:/target</title>GET",
          L"GetContent fails for the redirect, and works for its target");
    fetch(L"'/missing'");
    check(seen(received, L"/missing").status == 404 && content(L"/missing").text == "gone", L"GetContent of a 404");
    fetch(L"'/gzip'");
    std::string unpacked;
    for (int i = 0; i < 20; i++) unpacked += "unpacked text ";
    check(content(L"/gzip").text == unpacked, L"GetContent gives unpacked content", widen(content(L"/gzip").text.substr(0, 60)));
    std::wstring big = exec_async(v, L"fetch('/big').then(r => r.text()).then(t => __r = t.length + ' ' + /^b+$/.test(t))");
    check(big == L"\"3000000 true\"" && content(L"/big").text == std::string(3000000, 'b'),
          L"GetContent of 3 MB, and the page has it too", big + L" " + std::to_wstring(content(L"/big").text.size()));
    std::wstring served = fetch(L"'/served'");
    check(served == L"\"served text\"" && seen(received, L"/served").status == 201 && content(L"/served").text == "served text",
          L"GetContent of a response of the application", widen(content(L"/served").text));
    fetch(L"'/kept'");
    content(L"/kept");
    pump_ms(300);
    bool again = false;
    std::string second;
    if (kept) kept->GetContent(Handler<ICoreWebView2WebResourceResponseViewGetContentCompletedHandler>(
        [&](HRESULT, IStream* stream) { second = stream_text(stream); again = true; return S_OK; }));
    wait_until([&] { return again; }, 3000);
    check(again && second == "<title>NET:/kept</title>GET", L"GetContent works again later", widen(second));
    if (kept) { kept->Release(); kept = nullptr; }
    fetch(L"'http://127.0.0.1:1/refused'");
    pump_ms(200);
    bool refused = false;
    for (auto& s : received) if (s.path.find(L"refused") != std::wstring::npos) refused = true;
    check(!refused, L"A request without a response raises no WebResourceResponseReceived");
    check(!early, L"GetContent never completes inside the call");

    ICoreWebView2_3* wv3 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring dir = std::wstring(temp) + L"webbodies";
    CreateDirectoryW(dir.c_str(), nullptr);
    write_temp_file(dir + L"\\folder.html", "<title>folder</title>from the folder");
    wv3->SetVirtualHostNameToFolderMapping(L"bodies.test", dir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    navigate(v, L"https://bodies.test/folder.html");
    check(content(L"https://bodies.test/folder.html").text == "<title>folder</title>from the folder",
          L"GetContent of a file in a mapped folder", widen(content(L"https://bodies.test/folder.html").text));
    navigate(v, base + L"/page2");

    // a download keeps its content, and is not given to GetContent
    ICoreWebView2_4* wv4 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    static std::wstring target;
    target = dir + L"\\content.bin";
    DeleteFileW(target.c_str());
    static ICoreWebView2DownloadOperation* download;
    EventRegistrationToken download_token = {};
    if (wv4) wv4->add_DownloadStarting(Handler<ICoreWebView2DownloadStartingEventHandler>(
        [](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) {
            args->put_ResultFilePath(target.c_str());
            args->put_Handled(TRUE);
            args->get_DownloadOperation(&download);
            return S_OK;
        }), &download_token);
    v.webview->Navigate((base + L"/file").c_str());
    wait_until([&] {
        COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
        if (download) download->get_State(&state);
        return state != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    }, 10000);
    WIN32_FILE_ATTRIBUTE_DATA info = {};
    GetFileAttributesExW(target.c_str(), GetFileExInfoStandard, &info);
    check(info.nFileSizeLow == 700000, L"A download is complete while responses are reported",
          std::to_wstring(info.nFileSizeLow));
    Got file = content(L"/file");
    check(file.hr != E_PENDING && !file.stream, L"GetContent gives nothing for a download",
          std::to_wstring(file.text.size()) + L" hr " + std::to_wstring((unsigned)file.hr));

    // a form, sent as a navigation
    navigate(v, base + L"/page3");
    exec(v, L"document.body.innerHTML = '<form method=post action=/form><input name=q value=1></form>'; document.forms[0].submit()");
    check(content(L"/form").text == "<title>NET:/form</title>POST" && seen(asked, L"/form").text == "q=1" &&
              server.body("POST /form") == "q=1",
          L"A form's fields are in Content", widen(seen(asked, L"/form").text));

    v.webview->RemoveWebResourceRequestedFilter(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    ICoreWebView2_22* wv22 = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_22, (void**)&wv22);
    if (wv22) {
        check(wv22->AddWebResourceRequestedFilterWithRequestSourceKinds(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                  COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_NONE) == E_INVALIDARG,
              L"A filter for no kind of source is refused");
        wv22->AddWebResourceRequestedFilterWithRequestSourceKinds(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                                                                  COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_SHARED_WORKER);
        fetch(L"'/kinds1'");
        wv22->AddWebResourceRequestedFilterWithRequestSourceKinds(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                                                                  COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT);
        fetch(L"'/kinds2'");
        wv22->RemoveWebResourceRequestedFilterWithRequestSourceKinds(L"*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                                                                     COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT);
        fetch(L"'/kinds3'");
        check(seen(asked, L"/kinds1").path.empty() && !seen(asked, L"/kinds2").path.empty() && seen(asked, L"/kinds3").path.empty(),
              L"A filter for shared workers does not get a page's requests, one for documents does");
        wv22->Release();
    }

    // closed with an answer on its way
    contents.clear();
    received.clear();
    exec(v, L"fetch('/slow'); 1");
    check(wait_until([&] { return !seen(received, L"/slow").path.empty(); }, 2000), L"A response is on its way");
    v.controller->Close();
    pump_ms(300);
    check(contents.size() == 1 && FAILED(contents[0].hr), L"Close ends a GetContent that waits",
          std::to_wstring(contents.size()));
    v.webview->remove_WebResourceRequested(requested);
    if (download) { download->Release(); download = nullptr; }
    if (wv4) wv4->Release();
    wv3->Release();
    wv2->Release();
}

// Where downloads go. Nothing is written to the user's own Downloads folder: a download there
// is cancelled
static DWORD file_size(const std::wstring& path)   // 0: not there
{
    WIN32_FILE_ATTRIBUTE_DATA info = {};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) ? info.nFileSizeLow : 0;
}

static std::vector<std::wstring> files_in(const std::wstring& folder)
{
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW data;
    HANDLE find = FindFirstFileW((folder + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) return names;
    do {
        // where a file came from is a file of its own on Wine: "a.txt:Zone.Identifier"
        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !wcschr(data.cFileName, L':')) names.push_back(data.cFileName);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    return names;
}

static void test_download_paths(View& v)
{
    wprintf(L"== where downloads go ==\n");
    ICoreWebView2_4* wv4 = nullptr;
    ICoreWebView2_13* wv13 = nullptr;
    ICoreWebView2Profile* profile = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    v.webview->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13);
    if (wv13) wv13->get_Profile(&profile);
    if (!wv4 || !profile) { check(false, L"downloads: interfaces"); return; }
    LPWSTR known = nullptr;
    SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &known);
    const std::wstring downloads = take_str(known);
    auto folder_of = [](ICoreWebView2Profile* p) {
        LPWSTR text = nullptr;
        p->get_DefaultDownloadFolderPath(&text);
        return take_str(text);
    };
    std::wstring shown, put;
    bool cancel = true;
    ICoreWebView2DownloadOperation* op = nullptr;
    EventRegistrationToken token = {};
    auto listen = [&] {
        wv4->add_DownloadStarting(Handler<ICoreWebView2DownloadStartingEventHandler>(
            [&](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) {
                LPWSTR text = nullptr;
                args->get_ResultFilePath(&text);
                shown = take_str(text);
                args->get_DownloadOperation(&op);
                if (!put.empty()) args->put_ResultFilePath(put.c_str());
                if (cancel) args->put_Cancel(TRUE);
                return S_OK;
            }), &token);
    };
    // a new page each time: a page's second download without a click is held back.
    // Gives the operation's state, -1 without one
    auto download = [&](const wchar_t* name) {
        if (op) { op->Release(); op = nullptr; }
        shown.clear();
        navigate_to_string(v, std::wstring(L"<p>") + name);
        exec(v, std::wstring(L"a = document.createElement('a'); a.href = URL.createObjectURL(new Blob(['hello']));"
                             L"a.download = '") + name + L"'; document.body.append(a); a.click()");
        COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
        wait_until([&] { if (op) op->get_State(&state); return state != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 5000);
        return op ? (int)state : -1;
    };

    listen();
    check(!downloads.empty() && folder_of(profile) == downloads, L"downloads: the profile's folder is Downloads at first",
          folder_of(profile));
    int state = download(L"wv2 path test.txt");
    check(shown.rfind(downloads + L"\\wv2 path test", 0) == 0, L"downloads: ResultFilePath is a whole path in Downloads", shown);
    check(state == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED, L"downloads: a cancelled one is interrupted", std::to_wstring(state));

    WCHAR temp[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp);
    const std::wstring root = std::wstring(temp) + L"wv2_behavior_test_downloads_" + std::to_wstring(GetTickCount64());
    const std::wstring folder = root + L"\\own";   // not there yet
    cancel = false;
    check(profile->put_DefaultDownloadFolderPath(L"relative") == E_INVALIDARG &&
          profile->put_DefaultDownloadFolderPath(L"") == E_INVALIDARG && folder_of(profile) == downloads,
          L"downloads: a folder that is no whole path is refused", folder_of(profile));
    check(profile->put_DefaultDownloadFolderPath(folder.c_str()) == S_OK && folder_of(profile) == folder,
          L"downloads: the application's folder", folder_of(profile));
    if (folder_of(profile) != folder) {   // the rest is not for the user's folder
        wv4->remove_DownloadStarting(token);
        return;
    }
    download(L"a.txt");
    check(shown == folder + L"\\a.txt" && file_size(shown) == 5, L"downloads: into the application's folder", shown);
    download(L"a.txt");
    check(shown == folder + L"\\a (1).txt" && file_size(shown) == 5, L"downloads: a second one of the name has its own file", shown);

    put = root + L"\\new\\deeper\\b.txt";
    state = download(L"b.txt");
    check(state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED && file_size(put) == 5,
          L"downloads: a ResultFilePath whose folder is missing", std::to_wstring(state) + L" " + std::to_wstring(file_size(put)));
    put = folder + L"\\a.txt";
    HANDLE file = CreateFileW(put.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    CloseHandle(file);
    state = download(L"c.txt");
    check(state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED && file_size(put) == 5,
          L"downloads: a ResultFilePath that exists is written over", std::to_wstring(file_size(put)));
    put.clear();

    // Downloads is a link to a folder outside the prefix on most systems
    typedef char* (CDECL *unix_name_t)(const WCHAR*);
    auto unix_name = (unix_name_t)(void*)GetProcAddress(GetModuleHandleW(L"kernel32"), "wine_get_unix_file_name");
    char* unix_root = unix_name ? unix_name(root.c_str()) : nullptr;
    if (unix_root) {
        WCHAR wide[1024] = L"";
        MultiByteToWideChar(CP_UTF8, 0, unix_root, -1, wide, 1024);
        HeapFree(GetProcessHeap(), 0, unix_root);
        const std::wstring target = L"/tmp/wv2-test-downloads-" + std::to_wstring(GetTickCount64()), link = std::wstring(wide) + L"/link";
        run_sh((L"mkdir " + target + L" && ln -s " + target + L" '" + link + L"'").c_str());
        profile->put_DefaultDownloadFolderPath((root + L"\\link").c_str());
        state = download(L"l.txt");
        LPWSTR text = nullptr;
        if (op) op->get_ResultFilePath(&text);
        const std::wstring after = take_str(text);
        check(state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED && shown == root + L"\\link\\l.txt" && after == shown && file_size(after) == 5,
              L"downloads: the path stays as it was told, also in a linked folder", shown + L" " + after);
        run_sh((L"rm " + target + L"/l.txt; rm -f " + target + L"/l.txt:Zone.Identifier; rm '" + link + L"'; rmdir " + target).c_str());
        profile->put_DefaultDownloadFolderPath(folder.c_str());
    }

    // one that takes a while: the browser writes it under another name first
    navigate_to_string(v, L"<p>large");
    if (op) { op->Release(); op = nullptr; }
    exec(v, L"a = document.createElement('a'); a.href = URL.createObjectURL(new Blob([new Uint8Array(6e7)])); a.download = 'large.bin';"
            L"document.body.append(a); a.click()");
    COREWEBVIEW2_DOWNLOAD_STATE large = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    wait_until([&] { if (op) op->get_State(&large); return large != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 20000);
    pump_ms(500);
    std::wstring parts;
    for (const std::wstring& name : files_in(folder)) if (name.rfind(L"large", 0) == 0) parts += name + L" ";
    check(large == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED && parts == L"large.bin " && file_size(folder + L"\\large.bin") == 60000000,
          L"downloads: a large one ends as one file of its name", std::to_wstring(large) + L" " + parts);
    DeleteFileW((folder + L"\\large.bin").c_str());

    // cancelled while it is written
    navigate_to_string(v, L"<p>cancelled");
    if (op) { op->Release(); op = nullptr; }
    exec(v, L"a = document.createElement('a'); a.href = URL.createObjectURL(new Blob([new Uint8Array(4e8)])); a.download = 'big.bin';"
            L"document.body.append(a); a.click()");
    wait_until([&] { return op != nullptr; }, 8000);
    pump_ms(50);
    if (op) op->Cancel();
    COREWEBVIEW2_DOWNLOAD_STATE ended = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
    wait_until([&] { if (op) op->get_State(&ended); return ended != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 8000);
    // Cancelled at the start, Chromium may be moving the file to its place still: it can come then, and goes
    // again. So it has to be away for a while.
    std::wstring big;
    const DWORD since = GetTickCount();
    DWORD seen = since;
    wait_until([&] {
        std::wstring now;
        for (const std::wstring& name : files_in(folder)) if (name.rfind(L"big", 0) == 0) now += name + L" ";
        if (!now.empty()) { seen = GetTickCount(); big = now; }
        return GetTickCount() - seen > 1500;
    }, 12000);
    if (seen != since) wprintf(L"  %ls was there until %lu ms after the end\n", big.c_str(), seen - since);
    if (GetTickCount() - seen > 1500) big.clear();
    check(ended == COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED && big.empty(), L"downloads: nothing is left of a cancelled one",
          std::to_wstring(ended) + L" " + big);
    wv4->remove_DownloadStarting(token);

    View other;
    if (create_view(other, L"downloads: another WebView")) {
        ICoreWebView2_13* other13 = nullptr;
        ICoreWebView2Profile* same = nullptr;
        other.webview->QueryInterface(IID_ICoreWebView2_13, (void**)&other13);
        if (other13) other13->get_Profile(&same);
        check(same && folder_of(same) == folder, L"downloads: another WebView of the profile has the folder too",
              same ? folder_of(same) : L"");
        if (same) same->Release();
        if (other13) other13->Release();

        // both are asked about before either is saved
        ICoreWebView2_4* views[2] = {wv4, nullptr};
        other.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&views[1]);
        ICoreWebView2Deferral* held[2] = {};
        EventRegistrationToken tokens[2] = {};
        for (int i = 0; i < 2; i++)
            views[i]->add_DownloadStarting(Handler<ICoreWebView2DownloadStartingEventHandler>(
                [&, i](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) { return args->GetDeferral(&held[i]); }),
                &tokens[i]);
        View* both[2] = {&v, &other};
        const wchar_t* text[2] = {L"first", L"second"};
        for (int i = 0; i < 2; i++) {
            navigate_to_string(*both[i], L"<p>twice");
            exec(*both[i], std::wstring(L"a = document.createElement('a'); a.href = URL.createObjectURL(new Blob(['") + text[i] +
                 L"'])); a.download = 'twice.txt'; document.body.append(a); a.click()");
        }
        check(wait_until([&] { return held[0] && held[1]; }, 8000), L"downloads: two of one name at the same time are asked about");
        for (auto* deferral : held) if (deferral) { deferral->Complete(); deferral->Release(); }
        // the second's number can be 2: the browser uses the next name for a moment itself
        std::vector<DWORD> sizes;
        wait_until([&] {
            sizes.clear();
            for (const std::wstring& name : files_in(folder))
                if (name.rfind(L"twice", 0) == 0) sizes.push_back(file_size(folder + L"\\" + name));
            std::sort(sizes.begin(), sizes.end());
            return sizes == std::vector<DWORD>{5, 6};
        }, 8000);
        check(sizes == std::vector<DWORD>{5, 6}, L"downloads: two of one name at the same time have their own files",
              std::to_wstring(sizes.size()));
        for (int i = 0; i < 2; i++) views[i]->remove_DownloadStarting(tokens[i]);
        views[1]->Release();
    }
    close_view(other);

    navigate_to_string(v, L"<p>no handler");
    exec(v, L"a = document.createElement('a'); a.href = URL.createObjectURL(new Blob(['hello'])); a.download = 'd.txt';"
            L"document.body.append(a); a.click()");
    wait_until([&] { return file_size(folder + L"\\d.txt") != 0; }, 8000);
    check(file_size(folder + L"\\d.txt") == 5, L"downloads: into the folder without a handler too");

    profile->put_DefaultDownloadFolderPath(downloads.c_str());
    if (op) op->Release();
    pump_ms(300);
    std::wstring left;
    int count = 0;
    for (const std::wstring& name : files_in(folder)) {
        left += name + L" ";
        count++;
        DeleteFileW((folder + L"\\" + name).c_str());
    }
    check(count == 5, L"downloads: no other files are left in the folder", left);
    DeleteFileW((root + L"\\new\\deeper\\b.txt").c_str());
    for (const wchar_t* name : {L"\\own", L"\\new\\deeper", L"\\new", L""}) RemoveDirectoryW((root + name).c_str());
    profile->Release();
    wv13->Release();
    wv4->Release();
}

// 300000 of 1000000 bytes, then the connection breaks; the next request for the path is answered
// unless broken_server_silent.
// "/norange" cannot give the rest of a file
static volatile LONG broken_server_silent;
static char broken_file_byte(int at) { return (char)(at * 7 % 251); }
static DWORD WINAPI broken_server_thread(void* param)
{
    TinyServer* server = (TinyServer*)param;
    const int total = 1000000;
    std::string all(total, 0);
    for (int i = 0; i < total; i++) all[i] = broken_file_byte(i);
    for (;;) {
        SOCKET c = accept(server->listener, nullptr, nullptr);
        if (c == INVALID_SOCKET) return 0;
        std::string req;
        char buf[4096];
        while (req.find("\r\n\r\n") == std::string::npos) {
            int got = recv(c, buf, sizeof(buf), 0);
            if (got <= 0) break;
            req.append(buf, got);
        }
        const std::string line = req.substr(0, req.find("\r\n"));
        if (req.empty() || line.find("range") == std::string::npos) { closesocket(c); continue; }
        const bool ranges = line.find("/range") != std::string::npos, first = server->find(line).empty();
        EnterCriticalSection(&server->cs);
        server->requests.push_back(req.substr(0, req.find("\r\n\r\n")));
        LeaveCriticalSection(&server->cs);
        if (broken_server_silent) {
            linger reset = {1, 0};
            setsockopt(c, SOL_SOCKET, SO_LINGER, (char*)&reset, sizeof(reset));
            closesocket(c);
            continue;
        }
        const size_t range = req.find("bytes=");
        const int start = ranges && range != std::string::npos ? atoi(req.c_str() + range + 6) : 0;
        std::string head = start ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " + std::to_string(start) + "-999999/1000000\r\n"
                                 : "HTTP/1.1 200 OK\r\n";
        if (ranges) head += "Accept-Ranges: bytes\r\nETag: \"a\"\r\nLast-Modified: Wed, 01 Jan 2025 00:00:00 GMT\r\n";
        head += "Content-Type: text/plain\r\nContent-Disposition: attachment; filename=" + std::string(ranges ? "range" : "norange") +
                ".txt\r\nConnection: close\r\nContent-Length: " + std::to_string(total - start) + "\r\n\r\n";
        send(c, head.data(), (int)head.size(), 0);
        if (first) {
            send(c, all.data(), 300000, 0);
            if (line.find("?end") != std::string::npos) {   // it ends in order, only too early
                shutdown(c, SD_SEND);
                while (recv(c, buf, sizeof(buf), 0) > 0) {}
            } else {
                Sleep(4000);
                linger reset = {1, 0};
                setsockopt(c, SOL_SOCKET, SO_LINGER, (char*)&reset, sizeof(reset));
            }
        } else {
            for (int at = start; at < total;) {
                int sent = send(c, all.data() + at, total - at, 0);
                if (sent <= 0) break;
                at += sent;
            }
            shutdown(c, SD_SEND);
            while (recv(c, buf, sizeof(buf), 0) > 0) {}
        }
        closesocket(c);
    }
}

// A download whose connection breaks halfway: what there is of it has its name, and it can be resumed
static void test_broken_downloads(View& v)
{
    static TinyServer server;
    ICoreWebView2_4* wv4 = nullptr;
    ICoreWebView2_13* wv13 = nullptr;
    ICoreWebView2Profile* profile = nullptr;
    v.webview->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    v.webview->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13);
    if (wv13) wv13->get_Profile(&profile);
    if (!wv4 || !profile || !tiny_server_start(server, broken_server_thread)) { check(false, L"broken download: interfaces, server"); return; }
    LPWSTR text = nullptr;
    profile->get_DefaultDownloadFolderPath(&text);
    const std::wstring before = take_str(text), base = L"http://127.0.0.1:" + std::to_wstring(server.port);
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    const std::wstring folder = std::wstring(temp) + L"wv2_behavior_test_broken_" + std::to_wstring(GetTickCount64());
    CreateDirectoryW(folder.c_str(), nullptr);
    profile->put_DefaultDownloadFolderPath(folder.c_str());
    std::vector<ICoreWebView2DownloadOperation*> ops;
    std::wstring own;
    EventRegistrationToken token = {};
    wv4->add_DownloadStarting(Handler<ICoreWebView2DownloadStartingEventHandler>(
        [&](ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) {
            ICoreWebView2DownloadOperation* op = nullptr;
            args->get_DownloadOperation(&op);
            args->put_Handled(TRUE);
            if (!own.empty()) args->put_ResultFilePath(own.c_str());
            ops.push_back(op);
            return S_OK;
        }), &token);
    auto state_of = [](ICoreWebView2DownloadOperation* op) {
        COREWEBVIEW2_DOWNLOAD_STATE state;
        op->get_State(&state);
        return state;
    };
    // state, reason, CanResume
    auto shown = [&](ICoreWebView2DownloadOperation* op) {
        COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON reason;
        BOOL can = FALSE;
        op->get_InterruptReason(&reason);
        op->get_CanResume(&can);
        return std::to_wstring(state_of(op)) + L" " + std::to_wstring(reason) + L" " + std::to_wstring(can);
    };
    auto path_of = [](ICoreWebView2DownloadOperation* op) { LPWSTR p = nullptr; op->get_ResultFilePath(&p); return take_str(p); };
    // the names and sizes in the folder; Edge also keeps where a file is from
    auto files = [&] {
        std::wstring all;
        for (const std::wstring& name : files_in(folder))
            if (name.find(L"Zone.Identifier") == std::wstring::npos)
                all += L"[" + name + L" " + std::to_wstring(file_size(folder + L"\\" + name)) + L"]";
        return all;
    };
    auto start = [&](const wchar_t* path) {
        const size_t count = ops.size();
        navigate_to_string(v, L"<a id=a href='" + base + path + L"'>x</a>");
        exec(v, L"a.click()");
        wait_until([&] { return ops.size() > count; }, 5000);
        if (ops.size() > count) return ops.back();
        check(false, L"broken download: starts", path);
        return (ICoreWebView2DownloadOperation*)nullptr;
    };
    auto broken = [&](ICoreWebView2DownloadOperation* op) {
        wait_until([&] { return state_of(op) != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 8000);
        pump_ms(300);
    };
    auto whole = [&](const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        std::string data(1000001, 0);
        DWORD got = 0;
        ReadFile(file, data.data(), (DWORD)data.size(), &got, nullptr);
        CloseHandle(file);
        bool same = got == 1000000;
        for (DWORD i = 0; same && i < got; i++) same = data[i] == broken_file_byte(i);
        return same;
    };

    if (ICoreWebView2DownloadOperation* op = start(L"/range?1")) {
        check(shown(op) == L"0 0 0", L"broken download: one that goes on is not to be resumed", shown(op));
        broken(op);
        check(shown(op) == L"1 12 1", L"broken download: interrupted, and can be resumed", shown(op));
        check(files() == L"[range.txt 300000]" && path_of(op) == folder + L"\\range.txt",
              L"broken download: what there is of it has its name", files() + path_of(op));
        op->Cancel();
        op->Pause();
        pump_ms(500);
        check(shown(op) == L"1 12 1" && files() == L"[range.txt 300000]", L"broken download: Cancel and Pause change nothing", shown(op) + files());
        op->Resume();
        wait_until([&] { return ops.back() != op && state_of(ops.back()) != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 8000);
        pump_ms(300);
        check(ops.back() != op && shown(ops.back()) == L"2 12 0" && shown(op) == L"0 12 0",
              L"broken download: resumed with a new operation", shown(ops.back()) + L", the old one " + shown(op));
        const std::wstring all = files(), request = widen(server.find("GET /range?1"));
        check(whole(path_of(ops.back())) && all.find(L'[') == all.rfind(L'['), L"broken download: resumed, one whole file", all + path_of(ops.back()));
        check(request.find(L"bytes=300000-") != std::wstring::npos, L"broken download: only the rest is asked for", request);
        DeleteFileW(path_of(ops.back()).c_str());
    }
    if (start(L"/range?end")) {
        // the browser asks for the rest by itself, with a new operation
        wait_until([&] { return state_of(ops.back()) != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 15000);
        pump_ms(300);
        const std::wstring all = files(), request = widen(server.find("GET /range?end"));
        check(whole(path_of(ops.back())) && all.find(L'[') == all.rfind(L'['), L"broken download: ended too early, continued by itself",
              all + path_of(ops.back()) + L" " + shown(ops.back()));
        check(request.find(L"bytes=300000-") != std::wstring::npos, L"broken download: with a request for the rest", request);
        DeleteFileW(path_of(ops.back()).c_str());
    }
    if (ICoreWebView2DownloadOperation* op = start(L"/norange?2")) {
        broken(op);
        check(shown(op) == L"1 12 1" && files().empty(), L"broken download: nothing is left if the rest cannot be asked for", shown(op) + files());
        op->Resume();
        wait_until([&] { return ops.back() != op && state_of(ops.back()) != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS; }, 8000);
        pump_ms(300);
        check(whole(path_of(ops.back())), L"broken download: resumed from its start", files());
        DeleteFileW(path_of(ops.back()).c_str());
    }
    if (ICoreWebView2DownloadOperation* op = start(L"/range?twice")) {
        broken(op);
        broken_server_silent = TRUE;
        op->Resume();
        pump_ms(3000);
        op = ops.back();
        // (Edge 116 names "range (1).txt" here, which is not there)
        check(shown(op) == L"1 12 1" && path_of(op) == folder + L"\\range.txt" && files() == L"[range.txt 300000]",
              L"broken download: broken again, with its name", shown(op) + files() + path_of(op));
        broken_server_silent = FALSE;
        op->Resume();
        wait_until([&] { return state_of(ops.back()) == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED; }, 8000);
        pump_ms(300);
        check(whole(path_of(ops.back())), L"broken download: resumed the second time", files());
        for (const std::wstring& name : files_in(folder)) DeleteFileW((folder + L"\\" + name).c_str());
    }
    own = folder + L"\\own.txt";
    if (ICoreWebView2DownloadOperation* op = start(L"/range?own")) {
        broken(op);
        check(path_of(op) == own && files() == L"[own.txt 300000]", L"broken download: at the application's path", files() + path_of(op));
        own = L"";
        op->Resume();
        op->Cancel();
        pump_ms(2500);
        check(shown(ops.back()) == L"1 26 0" && files().empty(), L"broken download: cancelled at once after Resume", shown(ops.back()) + files());
        for (const std::wstring& name : files_in(folder)) DeleteFileW((folder + L"\\" + name).c_str());
    }
    if (ICoreWebView2DownloadOperation* op = start(L"/range?3")) {
        pump_ms(500);
        op->Pause();
        wait_until([&] { return shown(op) == L"1 28 1"; }, 1000);
        const std::wstring paused = shown(op);
        op->Resume();
        wait_until([&] { return shown(op) == L"0 0 0"; }, 1000);
        check(paused == L"1 28 1" && shown(op) == L"0 0 0", L"broken download: paused and resumed, not broken", paused + L", " + shown(op));
        op->Cancel();
        broken(op);
        check(shown(op) == L"1 26 0" && files().empty(), L"broken download: cancelled", shown(op) + files());
    }
    wv4->remove_DownloadStarting(token);
    for (auto op : ops) op->Release();
    profile->put_DefaultDownloadFolderPath(before.c_str());
    for (const std::wstring& name : files_in(folder)) DeleteFileW((folder + L"\\" + name).c_str());
    RemoveDirectoryW(folder.c_str());
    profile->Release();
    wv13->Release();
    wv4->Release();
}

int wmain(int argc, wchar_t** argv)
{
    if (const WCHAR* aware = _wgetenv(L"WV2_TEST_AWARE"))
        SetProcessDpiAwarenessContext(wcscmp(aware, L"monitor") ? DPI_AWARENESS_CONTEXT_SYSTEM_AWARE
                                                                : DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WCHAR temp_path[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp_path);
    std::wstring user_data = std::wstring(temp_path) + L"wv2_behavior_test_" + std::to_wstring(GetCurrentProcessId());
    std::wstring only = argc > 1 ? argv[1] : L"";
    if (only == L"refresh_monitors") return refresh_monitors(false);
    if (only == L"refresh_monitors_same") return refresh_monitors(true);
    if (only == L"foreign_child" && argc > 2) return foreign_child((HWND)(ULONG_PTR)wcstoull(argv[2], nullptr, 10));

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
        {L"web_bodies", test_web_bodies},
        {L"settings", test_settings},
        {L"navigation", test_navigation},
        {L"new_window", test_new_window},
        {L"history", test_history_and_close},
        {L"event_order", test_event_order},
        {L"replaced_late", test_replaced_late},
        {L"resource_filters", test_resource_filters},
        {L"resource_network", test_resource_network},
        {L"message_source", test_message_source},
        {L"host_objects", test_host_objects},
        {L"error_records", test_error_records},
        {L"json", test_json},
        {L"json_limits", test_json_limits},
        {L"method_members", test_method_members},
        {L"running_methods", test_running_methods},
        {L"script_gesture", test_script_gesture},
        {L"returned_objects", test_returned_objects},
        {L"script_dialogs", test_script_dialogs},
        {L"close", test_close},
        {L"print", test_print},
        {L"file_source", test_file_source},
        {L"drive_paths", test_drive_paths},
        {L"open_close", test_open_close},
        {L"visibility", test_visibility},
        {L"release_in_handler", test_release_in_handler},
        {L"frame_navigation_events", test_frame_navigation_events},
        {L"frame_navigation_pairs", test_frame_navigation_pairs},
        {L"frame_replaced_late", test_frame_replaced_late},
        {L"frame_replaced_by_nothing", test_frame_replaced_by_nothing},
        {L"frame_cancel_page_loads", test_frame_cancel_page_loads},
        {L"cancel_worker_page", test_cancel_worker_page},
        {L"navigation_waits", test_navigation_waits},
        {L"process_failed", test_process_failed},
        {L"external_links", test_external_links},
        {L"navigation_handler_pumps", test_navigation_handler_pumps},
        {L"settings_defaults", test_settings_defaults},
        {L"keyboard_focus", test_keyboard_focus},
        {L"mouse_position", test_mouse_position},
        {L"scale", test_scale},
        {L"scale_change", test_scale_change},
        {L"click_opens_list", test_click_opens_list},
        {L"context_menu_items", test_context_menu_items},
        {L"focus_two_windows", test_focus_two_windows},
        {L"focus_stays", test_focus_stays},
        {L"download_paths", test_download_paths},
        {L"broken_downloads", test_broken_downloads},
        {L"user_settings", test_user_settings},
        {L"cross_site_frames", test_cross_site_frames},
        {L"close_while_waited_on", test_close_while_waited_on},
        {L"release_without_close", test_release_without_close},
        {L"release_on_other_thread", test_release_on_other_thread},
        {L"function_arguments", test_function_arguments},
        {L"wrong_thread", test_wrong_thread},
        {L"reparent", test_reparent},
        {L"early_environment", test_early_environment},
        {L"host_crash", test_host_crash},
    };
    // "2/3": the second of three shares of the tests
    int share = 0, shares = 0, number = 0;
    if (swscanf(only.c_str(), L"%d/%d", &share, &shares) == 2 && shares > 0) only.clear();
    else shares = 0;
    for (auto& t : tests) {
        if (!only.empty() && only != t.name) continue;
        if (shares && number++ % shares != share - 1) continue;
        View v;
        bool ok = create_view(v, t.name);
        check(ok, (std::wstring(L"controller for ") + t.name).c_str());
        if (IsIconic(v.hwnd)) {
            // Seen once: Wine took a new window for minimized that the window manager showed. The tests
            // that use the mouse would click at -32000.
            wprintf(L"NOTE the new window counts as minimized, restored\n");
            ShowWindow(v.hwnd, SW_RESTORE);
            wait_until([&]{ return !IsIconic(v.hwnd); }, 3000);
            pump_ms(500);
        }
        g_got_focus = 0;
        if (ok) t.fn(v);
        // WebViews in different windows must not go on taking the focus from each other
        if (g_got_focus > 100)
            check(false, (std::wstring(L"the focus stays somewhere: ") + t.name).c_str(), std::to_wstring(g_got_focus) + L" times");
        close_view(v);
        pump_ms(200);
    }

    g_env->Release();
    wprintf(L"BEHAVIOR TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    return g_failures ? 1 : 0;
}
