// Environment options reach the engine: AdditionalBrowserArguments, Language and
// CustomSchemeRegistrations (public SDK headers only).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <stdio.h>
#include <wchar.h>
#include <string>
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

struct SchemeReg : ICoreWebView2CustomSchemeRegistration {
    UNKNOWN_IMPL()
    std::wstring name;
    BOOL secure = TRUE, authority = TRUE;
    explicit SchemeReg(const wchar_t* n) : name(n) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2CustomSchemeRegistration)) {
            *out = this; AddRef(); return S_OK;
        }
        *out = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE get_SchemeName(LPWSTR* v) override { *v = co_str(name.c_str()); return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TreatAsSecure(BOOL* v) override { *v = secure; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_TreatAsSecure(BOOL v) override { secure = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAllowedOrigins(UINT32* count, LPWSTR** origins) override {
        *count = 0; *origins = nullptr; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetAllowedOrigins(UINT32, LPCWSTR*) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_HasAuthorityComponent(BOOL* v) override { *v = authority; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_HasAuthorityComponent(BOOL v) override { authority = v; return S_OK; }
};

struct Options : ICoreWebView2EnvironmentOptions, ICoreWebView2EnvironmentOptions4 {
    UNKNOWN_IMPL()
    std::wstring args, lang;
    SchemeReg* scheme = new SchemeReg(L"app");
    ~Options() { scheme->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_ICoreWebView2EnvironmentOptions))
            *out = static_cast<ICoreWebView2EnvironmentOptions*>(this);
        else if (IsEqualIID(iid, IID_ICoreWebView2EnvironmentOptions4))
            *out = static_cast<ICoreWebView2EnvironmentOptions4*>(this);
        else { *out = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR* v) override { *v = co_str(args.c_str()); return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR v) override { args = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Language(LPWSTR* v) override { *v = co_str(lang.c_str()); return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR v) override { lang = v; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR* v) override { *v = co_str(L""); return S_OK; }
    HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL* v) override { *v = FALSE; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCustomSchemeRegistrations(UINT32* count,
            ICoreWebView2CustomSchemeRegistration*** out) override {
        *out = (ICoreWebView2CustomSchemeRegistration**)CoTaskMemAlloc(sizeof(**out));
        (*out)[0] = scheme;
        scheme->AddRef();
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCustomSchemeRegistrations(UINT32, ICoreWebView2CustomSchemeRegistration**) override {
        return S_OK;
    }
};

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

struct ClearDone : ICoreWebView2ClearBrowsingDataCompletedHandler {
    UNKNOWN_IMPL()
    bool done = false;
    HRESULT hr = E_PENDING;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT h) override { hr = h; done = true; return S_OK; }
};

struct NavDone : ICoreWebView2NavigationCompletedEventHandler {
    UNKNOWN_IMPL()
    int count = 0;
    BOOL success = FALSE;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) override {
        a->get_IsSuccess(&success); count++; return S_OK;
    }
};

// Serves app://local/index.html and app://local/data.json
struct Resources : ICoreWebView2WebResourceRequestedEventHandler {
    UNKNOWN_IMPL()
    ICoreWebView2Environment* env = nullptr;
    int count = 0;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* a) override {
        ICoreWebView2WebResourceRequest* req = nullptr;
        a->get_Request(&req);
        LPWSTR uri = nullptr;
        req->get_Uri(&uri);
        std::wstring u = take(uri);
        req->Release();
        count++;
        const char* body;
        const wchar_t* type;
        if (u.find(L"data.json") != std::wstring::npos) {
            body = "{\"value\":\"data-ok\"}";
            type = L"Content-Type: application/json\r\n";
        } else if (u.rfind(L"https://site.test/", 0) == 0) {
            body = "<!doctype html><title>SITE</title><p>site";
            type = L"Content-Type: text/html\r\n";
        } else if (u.find(L"index.html") != std::wstring::npos) {
            body = "<!doctype html><title>OPTIONS</title><script>"
                   "fetch('app://local/data.json').then(r=>r.json()).then(j=>{window.__fetched=j.value})"
                   ".catch(e=>{window.__fetched='error:'+e})</script>";
            type = L"Content-Type: text/html\r\n";
        } else {
            return S_OK;
        }
        IStream* s = SHCreateMemStream((const BYTE*)body, (UINT)strlen(body));
        ICoreWebView2WebResourceResponse* resp = nullptr;
        if (SUCCEEDED(env->CreateWebResourceResponse(s, 200, L"OK", type, &resp))) {
            a->put_Response(resp);
            resp->Release();
        }
        s->Release();
        return S_OK;
    }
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

static std::string read_host_command_line(ICoreWebView2Environment* env)
{
    ICoreWebView2Environment8* e8 = nullptr;
    std::string out;
    if (FAILED(env->QueryInterface(IID_ICoreWebView2Environment8, (void**)&e8))) return out;
    ICoreWebView2ProcessInfoCollection* infos = nullptr;
    if (SUCCEEDED(e8->GetProcessInfos(&infos)) && infos) {
        UINT32 n = 0;
        infos->get_Count(&n);
        for (UINT32 i = 0; i < n; i++) {
            ICoreWebView2ProcessInfo* pi = nullptr;
            COREWEBVIEW2_PROCESS_KIND kind;
            INT32 pid = 0;
            if (FAILED(infos->GetValueAtIndex(i, &pi))) continue;
            pi->get_Kind(&kind);
            pi->get_ProcessId(&pid);
            pi->Release();
            if (kind != COREWEBVIEW2_PROCESS_KIND_BROWSER) continue;
            // the host is a Linux process: read its command line through the Z: drive
            wchar_t path[64];
            swprintf(path, 64, L"Z:\\proc\\%d\\cmdline", pid);
            HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            char buf[8192];
            DWORD got = 0;
            if (ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr)) {
                for (DWORD k = 0; k < got; k++) if (!buf[k]) buf[k] = ' ';
                out.assign(buf, got);
            }
            CloseHandle(h);
        }
        infos->Release();
    }
    e8->Release();
    return out;
}

// The process is there a moment before it runs the host: on a busy computer its command line
// is still this test's, or empty
static std::string host_command_line(ICoreWebView2Environment* env)
{
    std::string out;
    for (int i = 0; i < 200; i++) {
        out = read_host_command_line(env);
        if (out.find("--ipc-fd=") != std::string::npos) break;
        Sleep(50);
    }
    return out;
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WCHAR temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring udf = argc > 1 ? argv[1] : std::wstring(temp) + L"wv2_options_" + std::to_wstring(GetCurrentProcessId());

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2OptionsTest";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Options", WS_OVERLAPPEDWINDOW, 80, 80, 640, 480,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNA);

    // WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS replaces the options' arguments: off for these checks
    WCHAR saved_env[1024] = L"";
    bool had_env = GetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", saved_env, 1024) > 0;
    SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", nullptr);

    Options* opts = new Options();
    opts->args = L"--autoplay-policy=no-user-gesture-required \"--wv2-test-quoted=a b\" "
                 L"--user-data-dir=C:\\elsewhere --enable-features=WV2OptionsTest";
    if (had_env) opts->args += std::wstring(L" ") + saved_env;  // e.g. --password-store=basic for a test screen
    opts->lang = L"fr-FR";
    EnvDone* ed = new EnvDone();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, udf.c_str(), opts, ed);
    check(SUCCEEDED(hr) && wait_for([&] { return ed->done; }, 30000) && ed->env, L"Environment with options");
    if (!ed->env) return 1;
    ICoreWebView2Environment* env = ed->env;

    std::string cmd = host_command_line(env);
    check(cmd.find("--autoplay-policy=no-user-gesture-required") != std::string::npos,
          L"AdditionalBrowserArguments reach the engine");
    check(cmd.find("--enable-features=WV2OptionsTest") != std::string::npos,
          L"AdditionalBrowserArguments keep their order and values");
    check(cmd.find("user-data-dir") == std::string::npos && cmd.find("wv2-test-quoted") == std::string::npos,
          L"Reserved browser arguments are left out");
    check(cmd.find("--lang=fr-FR") != std::string::npos, L"Language reaches the engine");
    check(cmd.find("--wv2-scheme=app,1,1") != std::string::npos, L"Custom scheme reaches the engine");

    // the environment variable takes the place of AdditionalBrowserArguments
    {
        std::wstring env_value = std::wstring(L"--enable-features=WV2EnvArgsTest ") + (had_env ? saved_env : L"");
        SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", env_value.c_str());
        EnvDone* ed2 = new EnvDone();
        std::wstring udf2 = udf + L"_env";
        CreateCoreWebView2EnvironmentWithOptions(nullptr, udf2.c_str(), opts, ed2);
        bool ok = wait_for([&] { return ed2->done; }, 30000) && ed2->env;
        std::string cmd2 = ok ? host_command_line(ed2->env) : "";
        check(cmd2.find("WV2EnvArgsTest") != std::string::npos &&
              cmd2.find("--autoplay-policy") == std::string::npos,
              L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS replaces AdditionalBrowserArguments");
        if (ed2->env) ed2->env->Release();
        SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS", had_env ? saved_env : nullptr);
    }

    ControllerDone* cd = new ControllerDone();
    env->CreateCoreWebView2Controller(hwnd, cd);
    wait_for([&] { return cd->done; }, 30000);
    check(cd->controller != nullptr, L"Controller");
    if (!cd->controller) return 1;
    RECT rc = client_area(hwnd);
    cd->controller->put_Bounds(rc);
    ICoreWebView2* wv = nullptr;
    cd->controller->get_CoreWebView2(&wv);

    Resources* res = new Resources();
    res->env = env;
    EventRegistrationToken tok;
    wv->add_WebResourceRequested(res, &tok);
    wv->AddWebResourceRequestedFilter(L"app://*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    NavDone* nav = new NavDone();
    wv->add_NavigationCompleted(nav, &tok);
    wv->Navigate(L"app://local/index.html");
    wait_for([&] { return nav->count > 0; }, 15000);
    check(nav->count > 0 && nav->success, L"Navigate to a custom scheme served by WebResourceRequested",
          L"count=" + std::to_wstring(nav->count) + L" success=" + std::to_wstring(nav->success));

    wait_for([&] { return run_script(wv, L"window.__fetched || ''") != L"\"\""; }, 5000);
    std::wstring r = run_script(wv, L"JSON.stringify({lang: navigator.language, secure: window.isSecureContext,"
                                    L" proto: location.protocol, host: location.host, fetched: window.__fetched})");
    check(r.find(L"\\\"lang\\\":\\\"fr") != std::wstring::npos, L"navigator.language follows Language", r);
    check(r.find(L"\\\"secure\\\":true") != std::wstring::npos, L"TreatAsSecure makes a secure context", r);
    check(r.find(L"\\\"proto\\\":\\\"app:\\\"") != std::wstring::npos &&
          r.find(L"\\\"host\\\":\\\"local\\\"") != std::wstring::npos, L"HasAuthorityComponent: app://host/path", r);
    check(r.find(L"data-ok") != std::wstring::npos, L"fetch() of a custom scheme URL", r);

    // ---- profile: PreferredColorScheme and ClearBrowsingData ----
    ICoreWebView2_13* wv13 = nullptr;
    ICoreWebView2Profile* profile = nullptr;
    if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13)) && wv13) wv13->get_Profile(&profile);
    check(profile != nullptr, L"Profile");
    if (profile) {
        const wchar_t* dark_q = L"matchMedia('(prefers-color-scheme: dark)').matches";
        profile->put_PreferredColorScheme(COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK);
        bool dark = wait_for([&] { return run_script(wv, dark_q) == L"true"; }, 3000);
        profile->put_PreferredColorScheme(COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT);
        bool light = wait_for([&] { return run_script(wv, dark_q) == L"false"; }, 3000);
        check(dark && light, L"PreferredColorScheme sets prefers-color-scheme");
        profile->put_PreferredColorScheme(COREWEBVIEW2_PREFERRED_COLOR_SCHEME_AUTO);

        wv->AddWebResourceRequestedFilter(L"https://site.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        int before = nav->count;
        wv->Navigate(L"https://site.test/index.html");
        wait_for([&] { return nav->count > before; }, 10000);
        run_script(wv, L"localStorage.setItem('kept','1'); document.cookie='c=1; max-age=99999; path=/'; 1");
        std::wstring stored = run_script(wv, L"(localStorage.getItem('kept') || '') + '|' + document.cookie");
        check(stored == L"\"1|c=1\"", L"Site data stored", stored);

        ICoreWebView2Profile2* p2 = nullptr;
        profile->QueryInterface(IID_ICoreWebView2Profile2, (void**)&p2);
        ClearDone* old_range = new ClearDone();
        if (p2) p2->ClearBrowsingDataInTimeRange(COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_SITE, 0.0, 1.0, old_range);
        wait_for([&] { return old_range->done; }, 20000);
        std::wstring kept = run_script(wv, L"(localStorage.getItem('kept') || '') + '|' + document.cookie");
        check(old_range->done && kept == L"\"1|c=1\"", L"ClearBrowsingDataInTimeRange keeps newer data", kept);
        old_range->Release();
        ClearDone* cl = new ClearDone();
        HRESULT chr = p2 ? p2->ClearBrowsingData(COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_SITE, cl) : E_NOINTERFACE;
        wait_for([&] { return cl->done; }, 20000);
        check(SUCCEEDED(chr) && cl->done && SUCCEEDED(cl->hr), L"ClearBrowsingData completes");
        cl->Release();
        before = nav->count;
        wv->Reload();
        wait_for([&] { return nav->count > before; }, 10000);
        std::wstring after = run_script(wv, L"(localStorage.getItem('kept') || '') + '|' + document.cookie");
        check(after == L"\"|\"", L"ClearBrowsingData removes local storage and cookies", after);
        if (p2) p2->Release();
        profile->Release();
    }
    if (wv13) wv13->Release();

    wv->Release();
    cd->controller->Close();
    cd->controller->Release();
    env->Release();
    opts->Release();
    wprintf(L"OPTIONS TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    return g_failures ? 1 : 0;
}
