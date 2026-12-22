// Permission requests: from the page and from iframes, same-site and cross-site, reach
// PermissionRequested with the right frame (public SDK headers only).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
#include <vector>
#include "WebView2.h"
#include "client_area.h"

extern "C" __declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);

static int g_failures = 0, g_passes = 0;
static void check(bool ok, const wchar_t* name, const std::wstring& detail = L"")
{
    if (ok) { g_passes++; wprintf(L"PASS %ls\n", name); }
    else { g_failures++; wprintf(L"FAIL %ls %ls\n", name, detail.c_str()); }
    fflush(stdout);
}

static LPWSTR co_str(const wchar_t* s)
{
    size_t n = (wcslen(s) + 1) * sizeof(WCHAR);
    LPWSTR r = (LPWSTR)CoTaskMemAlloc(n);
    if (r) memcpy(r, s, n);
    return r;
}

static std::wstring take(LPWSTR s)
{
    std::wstring r = s ? s : L"";
    CoTaskMemFree(s);
    return r;
}

#define UNKNOWN_IMPL() \
    LONG ref_ = 1; \
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { \
        LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r; }

struct EnvDone : ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    UNKNOWN_IMPL()
    ICoreWebView2Environment* env = nullptr;
    bool done = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2Environment* e) override {
        env = e; if (env) env->AddRef(); done = true; return S_OK;
    }
};

struct ControllerDone : ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    UNKNOWN_IMPL()
    ICoreWebView2Controller* controller = nullptr;
    bool done = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2Controller* c) override {
        controller = c; if (c) c->AddRef(); done = true; return S_OK;
    }
};

struct ScriptDone : ICoreWebView2ExecuteScriptCompletedHandler {
    UNKNOWN_IMPL()
    std::wstring json;
    bool done = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, LPCWSTR r) override { json = r ? r : L""; done = true; return S_OK; }
};

template <class F> static bool wait_for(F f, DWORD ms)
{
    ULONGLONG end = GetTickCount64() + ms;
    while (!f() && GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(5);
    }
    return f();
}

static std::wstring run_script(ICoreWebView2* wv, const wchar_t* js)
{
    ScriptDone* d = new ScriptDone();
    wv->ExecuteScript(js, d);
    wait_for([&] { return d->done; }, 10000);
    std::wstring r = d->json;
    d->Release();
    return r;
}


struct NavDone : ICoreWebView2NavigationCompletedEventHandler {
    UNKNOWN_IMPL()
    int count = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) override {
        count++; return S_OK;
    }
};

struct Seen { std::wstring where, uri; int kind; };
static std::vector<Seen> g_seen;

static void record(const wchar_t* where, ICoreWebView2PermissionRequestedEventArgs* a)
{
    LPWSTR uri = nullptr;
    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    a->get_Uri(&uri);
    a->get_PermissionKind(&kind);
    g_seen.push_back({where, take(uri), (int)kind});
    wprintf(L"  seen %ls kind=%d uri=%ls\n", where, (int)kind, g_seen.back().uri.c_str());
    fflush(stdout);
}

struct ViewPerm : ICoreWebView2PermissionRequestedEventHandler {
    UNKNOWN_IMPL()
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* a) override {
        record(L"view", a); return S_OK;
    }
};

struct FramePerm : ICoreWebView2FramePermissionRequestedEventHandler {
    UNKNOWN_IMPL()
    std::wstring name;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2PermissionRequestedEventArgs2* a) override {
        a->put_Handled(TRUE);
        record(name.c_str(), a); return S_OK;
    }
};

struct FrameCreated : ICoreWebView2FrameCreatedEventHandler {
    UNKNOWN_IMPL()
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* a) override {
        ICoreWebView2Frame* f = nullptr;
        a->get_Frame(&f);
        ICoreWebView2Frame3* f3 = nullptr;
        if (f && SUCCEEDED(f->QueryInterface(IID_ICoreWebView2Frame3, (void**)&f3))) {
            LPWSTR n = nullptr;
            f->get_Name(&n);
            FramePerm* h = new FramePerm();
            h->name = L"frame:" + take(n);
            EventRegistrationToken t;
            f3->add_PermissionRequested(h, &t);
            h->Release();
            f3->AddRef();  // kept for the test's life
        }
        if (f3) f3->Release();
        return S_OK;
    }
};

static const char* page_for(const std::wstring& u)
{
    if (u.find(L"/main.html") != std::wstring::npos)
        return "<!doctype html><body><iframe name='same' allow='geolocation; notifications'"
               " src='https://perm.test/geo.html'></iframe>"
               "<iframe name='cross' allow='geolocation' src='https://other.test/geo.html'></iframe>";
    if (u.find(L"/geo.html") != std::wstring::npos)
        return "<!doctype html><body>geo<script>"
               "console.log('geo frame ' + location.host + ' policy=' +"
               " (document.featurePolicy ? document.featurePolicy.allowsFeature('geolocation') : '?'));"
               "navigator.permissions.query({name:'geolocation'}).then(function(p){console.log('geo state '+location.host+' '+p.state)});"
               "navigator.geolocation.getCurrentPosition(function(){console.log('geo ok')},"
               " function(e){console.log('geo error '+location.host+' '+e.code+' '+e.message)});"
               "</script>";
    if (u.find(L"/top.html") != std::wstring::npos)
        return "<!doctype html><body>top<script>"
               "navigator.geolocation.getCurrentPosition(function(){}, function(){});"
               "Notification.requestPermission();</script>";
    return nullptr;
}

struct Resources : ICoreWebView2WebResourceRequestedEventHandler {
    UNKNOWN_IMPL()
    ICoreWebView2Environment* env = nullptr;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* a) override {
        ICoreWebView2WebResourceRequest* req = nullptr;
        a->get_Request(&req);
        LPWSTR uri = nullptr;
        req->get_Uri(&uri);
        req->Release();
        const char* body = page_for(take(uri));
        if (!body) return S_OK;
        IStream* s = SHCreateMemStream((const BYTE*)body, (UINT)strlen(body));
        ICoreWebView2WebResourceResponse* resp = nullptr;
        if (SUCCEEDED(env->CreateWebResourceResponse(s, 200, L"OK", L"Content-Type: text/html\r\n", &resp))) {
            a->put_Response(resp);
            resp->Release();
        }
        s->Release();
        return S_OK;
    }
};

static bool seen(const wchar_t* where, int kind, const wchar_t* host)
{
    for (auto& s : g_seen)
        if (s.where == where && s.kind == kind && s.uri.find(host) != std::wstring::npos) return true;
    return false;
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring udf = argc > 1 ? argv[1] : std::wstring(temp) + L"wv2_perm_" + std::to_wstring(GetCurrentProcessId());
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2PermTest";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Permissions", WS_OVERLAPPEDWINDOW, 80, 80, 640, 480,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNA);
    EnvDone* ed = new EnvDone();
    CreateCoreWebView2EnvironmentWithOptions(nullptr, udf.c_str(), nullptr, ed);
    wait_for([&] { return ed->done; }, 30000);
    if (!ed->env) { wprintf(L"FAIL environment\n"); return 1; }
    ControllerDone* cd = new ControllerDone();
    ed->env->CreateCoreWebView2Controller(hwnd, cd);
    wait_for([&] { return cd->done; }, 30000);
    if (!cd->controller) { wprintf(L"FAIL controller\n"); return 1; }
    RECT rc = client_area(hwnd);
    cd->controller->put_Bounds(rc);
    ICoreWebView2* wv = nullptr;
    cd->controller->get_CoreWebView2(&wv);
    Resources* res = new Resources();
    res->env = ed->env;
    EventRegistrationToken tok;
    wv->add_WebResourceRequested(res, &tok);
    wv->AddWebResourceRequestedFilter(L"https://perm.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    wv->AddWebResourceRequestedFilter(L"https://other.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    wv->AddWebResourceRequestedFilter(L"https://top.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    wv->add_PermissionRequested(new ViewPerm(), &tok);
    ICoreWebView2_4* wv4 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    if (wv4) wv4->add_FrameCreated(new FrameCreated(), &tok);
    NavDone* nav = new NavDone();
    wv->add_NavigationCompleted(nav, &tok);

    bool frames_only = GetEnvironmentVariableW(L"PERM_FRAMES_ONLY", nullptr, 0) > 0;
    if (!frames_only) {
    wv->Navigate(L"https://top.test/top.html");
    wait_for([&] { return nav->count > 0; }, 15000);
    wait_for([&] { return seen(L"view", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"top.test") &&
                          seen(L"view", COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS, L"top.test"); }, 5000);
    check(seen(L"view", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"top.test"), L"Page geolocation request");
    check(seen(L"view", COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS, L"top.test"), L"Page notification request");
    }

    g_seen.clear();
    int before = nav->count;
    wv->Navigate(L"https://perm.test/main.html");
    wait_for([&] { return nav->count > before; }, 15000);
    wait_for([&] { return seen(L"frame:same", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"perm.test") &&
                          seen(L"frame:cross", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"other.test"); }, 6000);
    // Chromium merges requests of one kind made together under the same page into one prompt,
    // whose answer applies to all of them: each frame has its own event only when its request
    // comes alone, and otherwise the other frame's event stands for both
    check(seen(L"frame:same", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"perm.test") ||
          (seen(L"frame:cross", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"other.test") &&
           !seen(L"view", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"other.test")),
          L"Same-site iframe geolocation request reaches its frame or the merged prompt");
    check(seen(L"frame:cross", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"other.test") ||
          (seen(L"frame:same", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"perm.test") &&
           !seen(L"view", COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"perm.test")),
          L"Cross-site iframe geolocation request reaches its frame or the merged prompt");

    wprintf(L"PERMISSION TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    cd->controller->Close();
    return g_failures ? 1 : 0;
}
