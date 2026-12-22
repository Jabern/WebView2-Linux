// End-to-end WebView2 API tests against the native loader (public SDK headers only).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include <functional>
#include "WebView2.h"
#include "client_area.h"

extern "C" {
__declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
__declspec(dllimport) HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionString(PCWSTR, LPWSTR*);
__declspec(dllimport) HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionStringWithOptions(
    PCWSTR, ICoreWebView2EnvironmentOptions*, LPWSTR*);
__declspec(dllimport) HRESULT WINAPI CompareBrowserVersions(PCWSTR, PCWSTR, int*);
}

static int g_failures = 0;
static int g_passes = 0;

static void check(bool ok, const wchar_t* name, const wchar_t* detail = L"")
{
    if (ok) { g_passes++; wprintf(L"PASS %ls\n", name); }
    else { g_failures++; wprintf(L"FAIL %ls %ls\n", name, detail); }
    fflush(stdout);
}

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

struct State {
    HWND hwnd = nullptr;
    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* webview = nullptr;
    int nav_completed = 0;
    int nav_starting = 0;
    int dom_loaded = 0;
    int content_loading = 0;
    int source_changed = 0;
    int title_changed = 0;
    int history_changed = 0;
    int web_message_count = 0;
    int resource_count = 0;
    int blocked_cancel = 0;
    int phase = 1;
    ULONGLONG phase_start = 0;
    bool started_checks = false;
    bool first_nav_seen = false;
    bool script_inflight = false;
    bool blocked_nav_done = false;
    bool resource_nav_done = false;
    std::wstring last_title;
    std::wstring last_source;
    std::wstring last_message_json;
} g;

static void run_script(const wchar_t* js, std::function<void(HRESULT, std::wstring)> cb);
static void begin_checks();
static void finish_test();

class ScriptDone : public ICoreWebView2ExecuteScriptCompletedHandler {
public:
    COM_HEAD(ScriptDone, ICoreWebView2ExecuteScriptCompletedHandler)
    std::function<void(HRESULT, std::wstring)> cb;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, LPCWSTR result) override {
        std::wstring s = result ? result : L"";
        wprintf(L"  script hr=0x%08lx json=%ls\n", (unsigned long)hr, s.c_str()); fflush(stdout);
        if (cb) cb(hr, s);
        return S_OK;
    }
};

static void run_script(const wchar_t* js, std::function<void(HRESULT, std::wstring)> cb)
{
    ScriptDone* h = new ScriptDone();
    h->cb = std::move(cb);
    HRESULT hr = g.webview ? g.webview->ExecuteScript(js, h) : E_FAIL;
    if (FAILED(hr)) { wprintf(L"ExecuteScript failed hr=0x%08lx\n", (unsigned long)hr); g_failures++; }
    h->Release();
}

class DocScriptDone : public ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler {
public:
    COM_HEAD(DocScriptDone, ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, LPCWSTR id) override {
        check(SUCCEEDED(hr) && id && *id, L"AddScriptToExecuteOnDocumentCreated callback");
        return S_OK;
    }
};

class NavStartingHandler : public ICoreWebView2NavigationStartingEventHandler {
public:
    COM_HEAD(NavStartingHandler, ICoreWebView2NavigationStartingEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) override {
        g.nav_starting++;
        LPWSTR uri = nullptr; if (args) args->get_Uri(&uri);
        std::wstring u = uri ? uri : L""; if (uri) CoTaskMemFree(uri);
        wprintf(L"EVENT NavigationStarting uri=%ls\n", u.c_str()); fflush(stdout);
        if (u.find(L"blocked") != std::wstring::npos) {
            args->put_Cancel(TRUE);
            g.blocked_cancel = 1;
        }
        return S_OK;
    }
};

class ContentLoadingHandler : public ICoreWebView2ContentLoadingEventHandler {
public:
    COM_HEAD(ContentLoadingHandler, ICoreWebView2ContentLoadingEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs*) override { g.content_loading++; return S_OK; }
};
class SourceChangedHandler : public ICoreWebView2SourceChangedEventHandler {
public:
    COM_HEAD(SourceChangedHandler, ICoreWebView2SourceChangedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2SourceChangedEventArgs*) override { g.source_changed++; return S_OK; }
};
class HistoryChangedHandler : public ICoreWebView2HistoryChangedEventHandler {
public:
    COM_HEAD(HistoryChangedHandler, ICoreWebView2HistoryChangedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { g.history_changed++; return S_OK; }
};
class DomLoadedHandler : public ICoreWebView2DOMContentLoadedEventHandler {
public:
    COM_HEAD(DomLoadedHandler, ICoreWebView2DOMContentLoadedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs*) override { g.dom_loaded++; return S_OK; }
};

class TitleChangedHandler : public ICoreWebView2DocumentTitleChangedEventHandler {
public:
    COM_HEAD(TitleChangedHandler, ICoreWebView2DocumentTitleChangedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2* sender, IUnknown*) override {
        g.title_changed++;
        LPWSTR t = nullptr; if (sender && SUCCEEDED(sender->get_DocumentTitle(&t)) && t) { g.last_title = t; CoTaskMemFree(t); }
        wprintf(L"EVENT DocumentTitleChanged title=%ls\n", g.last_title.c_str()); fflush(stdout);
        return S_OK;
    }
};

class NavCompletedHandler : public ICoreWebView2NavigationCompletedEventHandler {
public:
    COM_HEAD(NavCompletedHandler, ICoreWebView2NavigationCompletedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) override {
        g.nav_completed++;
        BOOL ok = FALSE; args->get_IsSuccess(&ok);
        wprintf(L"EVENT NavigationCompleted success=%d title=%ls\n", ok, g.last_title.c_str()); fflush(stdout);
        if (!g.started_checks && ok) {
            g.first_nav_seen = true;
        } else if (g.phase == 30 && ok) {
            g.resource_nav_done = true;
            g.phase = 31;
            g.phase_start = GetTickCount64();
        }
        return S_OK;
    }
};

class WebMessageHandler : public ICoreWebView2WebMessageReceivedEventHandler {
public:
    COM_HEAD(WebMessageHandler, ICoreWebView2WebMessageReceivedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        g.web_message_count++;
        LPWSTR js = nullptr, src = nullptr;
        if (args) { args->get_WebMessageAsJson(&js); args->get_Source(&src); }
        g.last_message_json = js ? js : L"";
        wprintf(L"EVENT WebMessageReceived json=%ls source=%ls\n", g.last_message_json.c_str(), src ? src : L""); fflush(stdout);
        if (js) CoTaskMemFree(js); if (src) CoTaskMemFree(src);
        return S_OK;
    }
};

class ResourceRequestedHandler : public ICoreWebView2WebResourceRequestedEventHandler {
public:
    COM_HEAD(ResourceRequestedHandler, ICoreWebView2WebResourceRequestedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) override {
        LPWSTR uri = nullptr; ICoreWebView2WebResourceRequest* req = nullptr;
        if (args) args->get_Request(&req);
        if (req) { req->get_Uri(&uri); req->Release(); }
        std::wstring u = uri ? uri : L""; if (uri) CoTaskMemFree(uri);
        wprintf(L"EVENT WebResourceRequested uri=%ls\n", u.c_str()); fflush(stdout);
        g.resource_count++;
        const char* body = "<!doctype html><html><head><title>RESOURCE_TITLE</title></head>"
                           "<body style='background:#00cc66'><h1 id='r'>resource-body</h1>"
                           "<script>chrome.webview.postMessage({resource:true});</script></body></html>";
        IStream* stream = SHCreateMemStream((const BYTE*)body, (UINT)strlen(body));
        ICoreWebView2WebResourceResponse* resp = nullptr;
        HRESULT hr = g.env->CreateWebResourceResponse(stream, 200, L"OK",
            L"Content-Type: text/html\r\nX-WV2-Test: yes\r\n", &resp);
        if (stream) stream->Release();
        if (SUCCEEDED(hr) && resp) {
            args->put_Response(resp);
            resp->Release();
        } else {
            wprintf(L"CreateWebResourceResponse failed hr=0x%08lx\n", (unsigned long)hr); fflush(stdout);
            g_failures++;
        }
        return S_OK;
    }
};

class NewWindowHandler : public ICoreWebView2NewWindowRequestedEventHandler {
public:
    COM_HEAD(NewWindowHandler, ICoreWebView2NewWindowRequestedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) override {
        LPWSTR uri = nullptr; if (args) args->get_Uri(&uri);
        wprintf(L"EVENT NewWindowRequested uri=%ls\n", uri ? uri : L""); fflush(stdout);
        if (uri) CoTaskMemFree(uri);
        if (args) args->put_Handled(TRUE);
        return S_OK;
    }
};

// Minimal IDispatch host object with Add(a, b) -> a+b.
class HostObject : public IDispatch {
public:
    LONG ref_ = 1;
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
        if (!wcscmp(names[0], L"Add")) { ids[0] = 1; return S_OK; }
        if (!wcscmp(names[0], L"Child")) { ids[0] = 2; return S_OK; }
        return DISP_E_UNKNOWNNAME;
    }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD, DISPPARAMS* params,
                                    VARIANT* result, EXCEPINFO*, UINT*) override {
        if (id == 2) {
            if (!result) return E_POINTER;
            VariantInit(result);
            HostObject* child = new HostObject();
            V_VT(result) = VT_DISPATCH;
            V_DISPATCH(result) = child;  // reference transferred to the VARIANT
            return S_OK;
        }
        if (id != 1 || !params || params->cArgs != 2) return DISP_E_BADPARAMCOUNT;
        VARIANT a, b; VariantInit(&a); VariantInit(&b);
        VariantCopy(&a, &params->rgvarg[1]); VariantCopy(&b, &params->rgvarg[0]);
        VariantChangeType(&a, &a, 0, VT_I4); VariantChangeType(&b, &b, 0, VT_I4);
        int av = V_I4(&a), bv = V_I4(&b);
        VariantClear(&a); VariantClear(&b);
        if (result) { VariantInit(result); V_VT(result) = VT_I4; V_I4(result) = av + bv; }
        return S_OK;
    }
};

class CtrlReady : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public:
    COM_HEAD(CtrlReady, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* controller) override {
        check(SUCCEEDED(hr) && controller != nullptr, L"CreateCoreWebView2Controller callback");
        if (FAILED(hr) || !controller) { finish_test(); return S_OK; }
        g.controller = controller; controller->AddRef();
        RECT rc = client_area(g.hwnd);
        controller->put_Bounds(rc);
        controller->put_IsVisible(TRUE);
        IUnknown* p = nullptr;
        HRESULT q;
        q = controller->QueryInterface(IID_ICoreWebView2Controller2, (void**)&p); check(SUCCEEDED(q) && p, L"Controller QI v2"); if (p) { p->Release(); p = nullptr; }
        q = controller->QueryInterface(IID_ICoreWebView2Controller3, (void**)&p); check(SUCCEEDED(q) && p, L"Controller QI v3"); if (p) { p->Release(); p = nullptr; }
        q = controller->QueryInterface(IID_ICoreWebView2Controller4, (void**)&p); check(SUCCEEDED(q) && p, L"Controller QI v4"); if (p) { p->Release(); p = nullptr; }
        controller->get_CoreWebView2(&g.webview);
        check(g.webview != nullptr, L"get_CoreWebView2");
        if (!g.webview) { finish_test(); return S_OK; }

        q = g.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v2"); if (p) { p->Release(); p = nullptr; }
        q = g.webview->QueryInterface(IID_ICoreWebView2_8, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v8"); if (p) { p->Release(); p = nullptr; }
        q = g.webview->QueryInterface(IID_ICoreWebView2_19, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v19"); if (p) { p->Release(); p = nullptr; }
        q = g.webview->QueryInterface(IID_ICoreWebView2_20, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v20");
        if (p) { ICoreWebView2_20* w20 = (ICoreWebView2_20*)p; UINT32 fid = 123; check(SUCCEEDED(w20->get_FrameId(&fid)) && fid == 0, L"WebView get_FrameId"); p->Release(); p = nullptr; }
        q = g.webview->QueryInterface(IID_ICoreWebView2_21, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v21"); if (p) { p->Release(); p = nullptr; }
        q = g.webview->QueryInterface(IID_ICoreWebView2_22, (void**)&p); check(SUCCEEDED(q) && p, L"WebView QI v22"); if (p) { p->Release(); p = nullptr; }

        ICoreWebView2Settings* settings = nullptr;
        g.webview->get_Settings(&settings);
        check(settings != nullptr, L"get_Settings");
        if (settings) {
            q = settings->QueryInterface(IID_ICoreWebView2Settings8, (void**)&p); check(SUCCEEDED(q) && p, L"Settings QI v8"); if (p) { p->Release(); p = nullptr; }
            q = settings->QueryInterface(IID_ICoreWebView2Settings9, (void**)&p); check(SUCCEEDED(q) && p, L"Settings QI v9");
            if (p) {
                ICoreWebView2Settings9* s9 = (ICoreWebView2Settings9*)p;
                BOOL ncr = TRUE; s9->put_IsNonClientRegionSupportEnabled(FALSE); s9->get_IsNonClientRegionSupportEnabled(&ncr);
                check(ncr == FALSE, L"Settings IsNonClientRegionSupportEnabled put/get");
                p->Release(); p = nullptr;
            }
            BOOL b = FALSE;
            settings->get_IsScriptEnabled(&b); check(b == TRUE, L"Settings IsScriptEnabled default");
            settings->get_IsWebMessageEnabled(&b); check(b == TRUE, L"Settings IsWebMessageEnabled default");
            settings->put_IsStatusBarEnabled(FALSE); settings->get_IsStatusBarEnabled(&b); check(b == FALSE, L"Settings put/get IsStatusBarEnabled");
            settings->Release();
        }

        EventRegistrationToken tok;
        NavStartingHandler* h1 = new NavStartingHandler(); g.webview->add_NavigationStarting(h1, &tok); h1->Release();
        ContentLoadingHandler* h2 = new ContentLoadingHandler(); g.webview->add_ContentLoading(h2, &tok); h2->Release();
        SourceChangedHandler* h3 = new SourceChangedHandler(); g.webview->add_SourceChanged(h3, &tok); h3->Release();
        HistoryChangedHandler* h4 = new HistoryChangedHandler(); g.webview->add_HistoryChanged(h4, &tok); h4->Release();
        NavCompletedHandler* h5 = new NavCompletedHandler(); g.webview->add_NavigationCompleted(h5, &tok); h5->Release();
        DomLoadedHandler* h6 = new DomLoadedHandler();
        {
            ICoreWebView2_2* wv2 = nullptr;
            if (SUCCEEDED(g.webview->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2)) && wv2) {
                wv2->add_DOMContentLoaded(h6, &tok); wv2->Release();
            }
        }
        h6->Release();
        TitleChangedHandler* h7 = new TitleChangedHandler(); g.webview->add_DocumentTitleChanged(h7, &tok); h7->Release();
        WebMessageHandler* h8 = new WebMessageHandler(); g.webview->add_WebMessageReceived(h8, &tok); h8->Release();
        ResourceRequestedHandler* h9 = new ResourceRequestedHandler(); g.webview->add_WebResourceRequested(h9, &tok); h9->Release();
        NewWindowHandler* h10 = new NewWindowHandler(); g.webview->add_NewWindowRequested(h10, &tok); h10->Release();

        DocScriptDone* ds = new DocScriptDone();
        check(SUCCEEDED(g.webview->AddScriptToExecuteOnDocumentCreated(L"window.__pre = 'preloaded';", ds)),
              L"AddScriptToExecuteOnDocumentCreated call");
        ds->Release();

        HostObject* ho = new HostObject();
        VARIANT var; VariantInit(&var); V_VT(&var) = VT_DISPATCH; V_DISPATCH(&var) = ho;
        check(SUCCEEDED(g.webview->AddHostObjectToScript(L"app", &var)), L"AddHostObjectToScript call");
        ho->Release();

        check(SUCCEEDED(g.webview->AddWebResourceRequestedFilter(L"https://wv2.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL)),
              L"AddWebResourceRequestedFilter call");

        const wchar_t* html =
            L"<!doctype html><html><head><title>DOC1</title><script>"
            L"window.__msgs=[];"
            L"document.addEventListener('DOMContentLoaded',function(){ if(window.chrome&&chrome.webview){"
            L" chrome.webview.addEventListener('message', function(e){ window.__msgs.push(typeof e.data==='string' ? 's:'+e.data : 'j:'+JSON.stringify(e.data)); });"
            L"}});"
            L"</script></head><body style='background:#ffffff'><h1>API TEST</h1></body></html>";
        check(SUCCEEDED(g.webview->NavigateToString(html)), L"NavigateToString call");
        return S_OK;
    }
};

class EnvReady : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public:
    COM_HEAD(EnvReady, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* env) override {
        check(SUCCEEDED(hr) && env != nullptr, L"Environment completed");
        if (FAILED(hr) || !env) { finish_test(); return S_OK; }
        g.env = env; env->AddRef();
        LPWSTR ver = nullptr;
        check(SUCCEEDED(env->get_BrowserVersionString(&ver)) && ver && ver[0], L"Environment BrowserVersionString");
        if (ver) { wprintf(L"  browser version %ls\n", ver); CoTaskMemFree(ver); }
        IUnknown* p = nullptr;
        HRESULT q = env->QueryInterface(IID_ICoreWebView2Environment12, (void**)&p);
        check(SUCCEEDED(q) && p, L"Environment QI v12");
        if (p) p->Release();
        q = env->QueryInterface(IID_ICoreWebView2Environment13, (void**)&p);
        check(SUCCEEDED(q) && p, L"Environment QI v13");
        if (p) p->Release();
        CtrlReady* ready = new CtrlReady();
        check(SUCCEEDED(env->CreateCoreWebView2Controller(g.hwnd, ready)), L"CreateCoreWebView2Controller call");
        ready->Release();
        return S_OK;
    }
};

static void finish_test()
{
    if (g.phase >= 100) return;
    g.phase = 100;
    wprintf(L"TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures); fflush(stdout);
    if (g.controller) { g.controller->Close(); }
    PostQuitMessage(g_failures ? 1 : 0);
}

static void begin_checks()
{
    g.phase = 10;
    run_script(L"window.__pre + ':' + (1+2)", [](HRESULT hr, std::wstring r) {
        check(SUCCEEDED(hr) && r == L"\"preloaded:3\"", L"ExecuteScript + document script", r.c_str());
        g.phase = 11;
        run_script(L"chrome.webview.postMessage({ping:42}); 'sent'", [](HRESULT hr, std::wstring) {
            check(SUCCEEDED(hr), L"postMessage from page");
            g.phase = 121;
            g.webview->PostWebMessageAsJson(L"{\"a\":1}");
            g.webview->PostWebMessageAsString(L"hello");
            g.phase_start = GetTickCount64();
        });
    });
}

static void on_timer()
{
    if (g.phase == 1 && g.last_title == L"DOC1" && g.dom_loaded >= 1 && !g.started_checks) {
        g.started_checks = true;
        begin_checks();
    } else if (g.phase == 121 && !g.script_inflight) {
        g.script_inflight = true;
        run_script(L"window.__msgs.length >= 2 ? window.__msgs.join('|') : 'pending'", [](HRESULT hr, std::wstring r) {
            g.script_inflight = false;
            if (g.phase != 121 || r == L"\"pending\"") return;
            check(SUCCEEDED(hr) && r.find(L"j:{\\\"a\\\":1}") != std::wstring::npos && r.find(L"s:hello") != std::wstring::npos,
                  L"PostWebMessageAsJson/AsString", r.c_str());
            g.phase = 13;
            run_script(L"window.__hostP = chrome.webview.hostObjects.app.Add(20,22).then(function(r){ window.__hostResult = r; }); 'started'", [](HRESULT hr, std::wstring) {
                check(SUCCEEDED(hr), L"Host object call started");
                g.phase = 14;
                g.phase_start = GetTickCount64();
            });
        });
    } else if (g.phase == 14 && !g.script_inflight) {
        g.script_inflight = true;
        run_script(L"typeof window.__hostResult === 'undefined' ? 'pending' : String(window.__hostResult)", [](HRESULT hr, std::wstring r) {
            g.script_inflight = false;
            if (g.phase != 14 || r == L"\"pending\"") return;
            check(SUCCEEDED(hr) && r == L"\"42\"", L"Host object Add(20,22) returns 42", r.c_str());
            g.phase = 141;
            g.phase_start = GetTickCount64();
            run_script(L"chrome.webview.hostObjects.app.Child().then(function(c){ return c.Add(7,8); }).then(function(r){ window.__hostChildResult = r; }); 'started'", [](HRESULT rhr, std::wstring) {
                check(SUCCEEDED(rhr), L"Host object returned object call started");
            });
        });
    } else if (g.phase == 141 && GetTickCount64() - g.phase_start > 8000) {
        check(false, L"Host object method returns nested host object", L"timed out");
        g.phase = 15;
        run_script(L"(function(){ window.open('https://wv2.test/popup'); return 'opened'; })()", [](HRESULT, std::wstring) {
            g.phase = 16;
            g.phase_start = GetTickCount64();
        });
    } else if (g.phase == 141 && !g.script_inflight) {
        g.script_inflight = true;
        run_script(L"typeof window.__hostChildResult === 'undefined' ? 'pending' : String(window.__hostChildResult)", [](HRESULT hr, std::wstring r) {
            g.script_inflight = false;
            if (g.phase != 141 || r == L"\"pending\"") return;
            check(SUCCEEDED(hr) && r == L"\"15\"", L"Host object method returns nested host object", r.c_str());
            g.phase = 15;
            run_script(L"(function(){ window.open('https://wv2.test/popup'); return 'opened'; })()", [](HRESULT, std::wstring) {
                g.phase = 16;
                g.phase_start = GetTickCount64();
            });
        });
    } else if (g.phase == 16 && GetTickCount64() - g.phase_start > 1500) {
        check(SUCCEEDED(g.webview->Navigate(L"https://wv2.test/hello")), L"Navigate to filtered resource");
        g.phase_start = GetTickCount64();
        g.phase = 30;
    } else if (g.phase == 31 && !g.script_inflight) {
        g.phase = 32;
        g.script_inflight = true;
        run_script(L"document.getElementById('r') ? document.getElementById('r').textContent : 'missing'", [](HRESULT hr, std::wstring r) {
            check(SUCCEEDED(hr) && r == L"\"resource-body\"", L"WebResourceRequested supplied page content", r.c_str());
            check(g.resource_count >= 1, L"WebResourceRequested handler called");
            check(g.last_title == L"RESOURCE_TITLE", L"Resource page title event", g.last_title.c_str());
            check(g.web_message_count >= 2, L"Resource page postMessage received");
            check(g.dom_loaded >= 1, L"DOMContentLoaded event");
            check(g.content_loading >= 2, L"ContentLoading event");
            check(g.source_changed >= 1, L"SourceChanged event");
            g.script_inflight = false;
            g.webview->Navigate(L"https://wv2.test/blocked");
            g.phase = 40;
            g.phase_start = GetTickCount64();
        });
    } else if (g.phase == 40 && GetTickCount64() - g.phase_start > 1200) {
        check(g.blocked_cancel == 1, L"NavigationStarting Cancel cancels navigation");
        finish_test();
    } else if (g.phase == 14 && GetTickCount64() - g.phase_start > 8000) {
        check(false, L"Host object timed out");
        finish_test();
    }
}

static LRESULT CALLBACK test_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_TIMER && wp == 7) { on_timer(); return 0; }
    if (msg == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t* ver = nullptr;
    HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(nullptr, &ver);
    check(SUCCEEDED(hr) && ver && ver[0], L"GetAvailableCoreWebView2BrowserVersionString");
    if (ver) { wprintf(L"  version=%ls\n", ver); CoTaskMemFree(ver); }
    ver = nullptr;
    hr = GetAvailableCoreWebView2BrowserVersionStringWithOptions(nullptr, nullptr, &ver);
    check(SUCCEEDED(hr) && ver && ver[0], L"GetAvailableCoreWebView2BrowserVersionStringWithOptions");
    if (ver) CoTaskMemFree(ver);
    int cmp = 99;
    check(SUCCEEDED(CompareBrowserVersions(L"1.2.0", L"1.10.0", &cmp)) && cmp == -1, L"CompareBrowserVersions 1.2 < 1.10");
    check(SUCCEEDED(CompareBrowserVersions(L"2.0", L"1.99", &cmp)) && cmp == 1, L"CompareBrowserVersions 2.0 > 1.99");
    check(SUCCEEDED(CompareBrowserVersions(L"1.0.0", L"1.0", &cmp)) && cmp == 0, L"CompareBrowserVersions equal");

    WNDCLASSW wc = {};
    wc.lpfnWndProc = test_wndproc;  // a function: a lambda can't be CALLBACK on 32-bit
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2ApiTestWnd";
    RegisterClassW(&wc);
    g.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Native WV2 API Test", WS_OVERLAPPEDWINDOW,
                             80, 80, 860, 620, nullptr, nullptr, wc.hInstance, nullptr);
    check(g.hwnd != nullptr, L"CreateWindowExW");
    ShowWindow(g.hwnd, SW_SHOWNA); UpdateWindow(g.hwnd);
    SetTimer(g.hwnd, 7, 150, nullptr);

    EnvReady* er = new EnvReady();
    const wchar_t* user_data = argc > 1 ? argv[1] : L"C:\\wv2_api_test";
    hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data, nullptr, er);
    check(SUCCEEDED(hr), L"CreateCoreWebView2EnvironmentWithOptions call");
    er->Release();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return g_failures ? 1 : 0;
}
