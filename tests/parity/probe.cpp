// probe.exe SNIPPETS_FILE [USERDATA]: runs each JavaScript snippet (one per line) in a WebView2
// page that has a host object "app", and prints "PROBE <n> <result>". The same file run with our
// loader and with Microsoft's loader + Edge shows where behaviour differs.
// Each line is an expression; if it yields a Promise the settled value (or "rejected: <message>")
// is printed. Lines starting with '#' are skipped.
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "WebView2.h"

#define COM_HEAD(cls, iface) \
    LONG ref_ = 1; \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override { \
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_##iface)) { *out = this; AddRef(); return S_OK; } \
        *out = nullptr; return E_NOINTERFACE; } \
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }

static HWND g_hwnd; static ICoreWebView2Controller* g_ctrl; static ICoreWebView2* g_wv;
static std::vector<std::wstring> g_snips; static size_t g_next; static int g_phase; static ULONGLONG g_t0;
static bool g_inflight;

// Host object: Add(a,b), Child() -> new object, Echo(x) -> x, Fail() -> DISP_E_EXCEPTION,
// Name (property, read/write), Count (property, read-only), Arr() -> SAFEARRAY of 3 ints.
class Host : public IDispatch {
public:
    LONG ref_ = 1; int depth_; std::wstring name_ = L"host";
    Host(int d) : depth_(d) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, IID_IDispatch)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE; }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE GetTypeInfoCount(UINT* c) override { *c = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetTypeInfo(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetIDsOfNames(REFIID, LPOLESTR* n, UINT c, LCID, DISPID* id) override {
        static const wchar_t* names[] = { L"Add", L"Child", L"Echo", L"Fail", L"Name", L"Count", L"Arr", L"Depth" };
        for (UINT k = 0; k < c; k++) id[k] = DISPID_UNKNOWN;
        for (int i = 0; i < 8; i++) if (!wcscmp(n[0], names[i])) { id[0] = i + 1; return S_OK; }
        printf("  host GetIDsOfNames(%ls) unknown\n", n[0]); fflush(stdout);
        return DISP_E_UNKNOWNNAME; }
    HRESULT STDMETHODCALLTYPE Invoke(DISPID id, REFIID, LCID, WORD flags, DISPPARAMS* p, VARIANT* r, EXCEPINFO* ei, UINT*) override {
        printf("  host Invoke id=%ld flags=%#x args=%u named=%u\n", id, flags, p ? p->cArgs : 0, p ? p->cNamedArgs : 0); fflush(stdout);
        if (r) VariantInit(r);
        switch (id) {
        case 1: { if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
            if (!p || p->cArgs != 2) return DISP_E_BADPARAMCOUNT;
            VARIANT a, b; VariantInit(&a); VariantInit(&b);
            if (FAILED(VariantChangeType(&a, &p->rgvarg[1], 0, VT_R8)) || FAILED(VariantChangeType(&b, &p->rgvarg[0], 0, VT_R8))) return DISP_E_TYPEMISMATCH;
            if (r) { V_VT(r) = VT_R8; V_R8(r) = V_R8(&a) + V_R8(&b); } return S_OK; }
        case 2: if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
            if (r) { V_VT(r) = VT_DISPATCH; V_DISPATCH(r) = new Host(depth_ + 1); } return S_OK;
        case 3: if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
            if (!p || p->cArgs < 1) return DISP_E_BADPARAMCOUNT;
            printf("  host Echo vt=%#x\n", V_VT(&p->rgvarg[p->cArgs - 1])); fflush(stdout);
            if (V_VT(&p->rgvarg[p->cArgs - 1]) == VT_DISPATCH && V_DISPATCH(&p->rgvarg[p->cArgs - 1])) {
                IDispatch* d = V_DISPATCH(&p->rgvarg[p->cArgs - 1]); LPOLESTR nm = (LPOLESTR)L"a"; DISPID did;
                VARIANT pv; VariantInit(&pv); DISPPARAMS none = {};
                HRESULT h1 = d->GetIDsOfNames(IID_NULL, &nm, 1, 0, &did);
                HRESULT h2 = SUCCEEDED(h1) ? d->Invoke(did, IID_NULL, 0, DISPATCH_PROPERTYGET, &none, &pv, nullptr, nullptr) : h1;
                printf("  host Echo object .a -> %#lx vt=%#x\n", h2, V_VT(&pv)); VariantClear(&pv); fflush(stdout); }
            if (V_VT(&p->rgvarg[p->cArgs - 1]) == (VT_ARRAY | VT_VARIANT)) {
                LONG lb = 0, ub = -1; SafeArrayGetLBound(V_ARRAY(&p->rgvarg[p->cArgs - 1]), 1, &lb); SafeArrayGetUBound(V_ARRAY(&p->rgvarg[p->cArgs - 1]), 1, &ub);
                printf("  host Echo array of %ld\n", ub - lb + 1); fflush(stdout); }
            if (r) VariantCopy(r, &p->rgvarg[p->cArgs - 1]); return S_OK;
        case 4: if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
            if (ei) { memset(ei, 0, sizeof(*ei)); ei->bstrDescription = SysAllocString(L"probe failure"); ei->scode = E_FAIL; } return DISP_E_EXCEPTION;
        case 5: if (flags & (DISPATCH_PROPERTYPUT | DISPATCH_PROPERTYPUTREF)) {
                VARIANT s; VariantInit(&s); if (FAILED(VariantChangeType(&s, &p->rgvarg[0], 0, VT_BSTR))) return DISP_E_TYPEMISMATCH;
                name_ = V_BSTR(&s); VariantClear(&s); return S_OK; }
            if (r) { V_VT(r) = VT_BSTR; V_BSTR(r) = SysAllocString(name_.c_str()); } return S_OK;
        case 6: if (flags & DISPATCH_PROPERTYPUT) return DISP_E_MEMBERNOTFOUND;
            if (r) { V_VT(r) = VT_I4; V_I4(r) = 7; } return S_OK;
        case 7: { if (!(flags & DISPATCH_METHOD)) return DISP_E_MEMBERNOTFOUND;
            SAFEARRAY* sa = SafeArrayCreateVector(VT_VARIANT, 0, 3);
            for (LONG i = 0; i < 3; i++) { VARIANT v; VariantInit(&v); V_VT(&v) = VT_I4; V_I4(&v) = (i + 1) * 10; SafeArrayPutElement(sa, &i, &v); }
            if (r) { V_VT(r) = VT_ARRAY | VT_VARIANT; V_ARRAY(r) = sa; } else SafeArrayDestroy(sa); return S_OK; }
        case 8: if (r) { V_VT(r) = VT_I4; V_I4(r) = depth_; } return S_OK;
        }
        return DISP_E_MEMBERNOTFOUND; }
};

class ScriptDone : public ICoreWebView2ExecuteScriptCompletedHandler {
public: COM_HEAD(ScriptDone, ICoreWebView2ExecuteScriptCompletedHandler)
    size_t idx_; bool poll_; ScriptDone(size_t i, bool poll) : idx_(i), poll_(poll) {}
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, LPCWSTR json) override {
        g_inflight = false;
        if (!poll_) { if (FAILED(hr)) { printf("PROBE %zu execfail %#lx\n", idx_ + 1, hr); g_next++; g_phase = 0; } else { g_phase = 2; g_t0 = GetTickCount64(); } return S_OK; }
        std::wstring s = json ? json : L"";
        if (s == L"\"__pending__\"") { if (GetTickCount64() - g_t0 > 6000) { printf("PROBE %zu timeout\n", idx_ + 1); g_next++; g_phase = 0; } return S_OK; }
        printf("PROBE %zu %ls\n", idx_ + 1, s.c_str()); fflush(stdout); g_next++; g_phase = 0; return S_OK; }
};

static void step() {
    if (g_inflight || g_phase == 9) return;
    if (g_next >= g_snips.size()) { printf("PROBE DONE %zu\n", g_snips.size()); fflush(stdout); g_phase = 9; g_ctrl->Close(); PostQuitMessage(0); return; }
    if (g_phase == 0) {
        std::wstring js = L"(function(){ window.__r = '__pending__'; let v; try { v = (" + g_snips[g_next] + L"); } catch (e) { window.__r = 'threw: ' + (e && e.message !== undefined ? e.message : String(e)); return; }"
            L" const fmt = x => { try { if (x === undefined) return 'undefined'; if (typeof x === 'function') return 'function'; if (typeof x === 'object' && x !== null && !(x instanceof Array) && Object.getPrototypeOf(x) !== Object.prototype) return 'object:' + Object.prototype.toString.call(x); return typeof x + ':' + JSON.stringify(x); } catch (e) { return 'unprintable:' + typeof x; } };"
            L" let isThen = false; try { isThen = !!v && (typeof v === 'object' || typeof v === 'function') && typeof v.then === 'function'; } catch (e) {} if (isThen) Promise.resolve(v).then(x => window.__r = 'resolved ' + fmt(x), e => window.__r = 'rejected: ' + (e && e.message !== undefined ? e.message : String(e))); else window.__r = fmt(v); })(); 1";
        g_inflight = true; g_phase = 1; g_wv->ExecuteScript(js.c_str(), new ScriptDone(g_next, false));
    } else if (g_phase == 2) {
        g_inflight = true; g_wv->ExecuteScript(L"window.__r", new ScriptDone(g_next, true));
    }
}

class NavDone : public ICoreWebView2NavigationCompletedEventHandler {
public: COM_HEAD(NavDone, ICoreWebView2NavigationCompletedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* a) override {
        BOOL ok = FALSE; a->get_IsSuccess(&ok); printf("NAV ok=%d\n", ok); fflush(stdout);
        if (g_phase == -1) { g_phase = 0; SetTimer(g_hwnd, 1, 50, nullptr); } return S_OK; }
};
class MsgRecv : public ICoreWebView2WebMessageReceivedEventHandler {
public: COM_HEAD(MsgRecv, ICoreWebView2WebMessageReceivedEventHandler)
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* a) override {
        LPWSTR j = nullptr; a->get_WebMessageAsJson(&j); LPWSTR s = nullptr; HRESULT hs = a->TryGetWebMessageAsString(&s);
        printf("  message json=%ls asString=%s%ls\n", j ? j : L"", SUCCEEDED(hs) ? "" : "FAILED ", SUCCEEDED(hs) && s ? s : L"");
        fflush(stdout); CoTaskMemFree(j); CoTaskMemFree(s); return S_OK; }
};
class CtrlDone : public ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
public: COM_HEAD(CtrlDone, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Controller* c) override {
        if (FAILED(hr) || !c) { printf("PROBE controller failed %#lx\n", hr); PostQuitMessage(1); return S_OK; }
        g_ctrl = c; c->AddRef(); c->get_CoreWebView2(&g_wv);
        RECT rc; GetClientRect(g_hwnd, &rc); c->put_Bounds(rc);
        VARIANT v; VariantInit(&v); V_VT(&v) = VT_DISPATCH; V_DISPATCH(&v) = new Host(0);
        g_wv->AddHostObjectToScript(L"app", &v); VariantClear(&v);
        EventRegistrationToken t; g_wv->add_NavigationCompleted(new NavDone(), &t); g_wv->add_WebMessageReceived(new MsgRecv(), &t);
        g_phase = -1;
        g_wv->NavigateToString(L"<!doctype html><html><head><title>probe</title></head><body><h1>probe</h1><iframe id=f srcdoc='<p>child</p>'></iframe></body></html>");
        return S_OK; }
};
class EnvDone : public ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
public: COM_HEAD(EnvDone, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT hr, ICoreWebView2Environment* e) override {
        if (FAILED(hr) || !e) { printf("PROBE environment failed %#lx\n", hr); PostQuitMessage(1); return S_OK; }
        LPWSTR ver = nullptr; e->get_BrowserVersionString(&ver); printf("BROWSER %ls\n", ver ? ver : L"?"); CoTaskMemFree(ver);
        e->CreateCoreWebView2Controller(g_hwnd, new CtrlDone()); return S_OK; }
};

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_TIMER) { step(); return 0; }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) { printf("usage: probe SNIPPETS [USERDATA]\n"); return 2; }
    FILE* f = _wfopen(argv[1], L"rb"); if (!f) { printf("cannot open %ls\n", argv[1]); return 2; }
    std::string line; int ch; std::string all; while ((ch = fgetc(f)) != EOF) all += (char)ch; fclose(f);
    size_t pos = 0; while (pos <= all.size()) { size_t e = all.find('\n', pos); if (e == std::string::npos) e = all.size();
        std::string l = all.substr(pos, e - pos); if (!l.empty() && l.back() == '\r') l.pop_back();
        if (!l.empty() && l[0] != '#') { int n = MultiByteToWideChar(CP_UTF8, 0, l.c_str(), -1, nullptr, 0); std::wstring w(n, 0);
            MultiByteToWideChar(CP_UTF8, 0, l.c_str(), -1, &w[0], n); w.resize(n - 1); g_snips.push_back(w); }
        pos = e + 1; }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = {}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"probe";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, L"probe", L"probe", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 50, 50, 640, 480, nullptr, nullptr, wc.hInstance, nullptr);
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, argc > 2 ? argv[2] : nullptr, nullptr, new EnvDone());
    if (FAILED(hr)) { printf("PROBE create failed %#lx\n", hr); return 1; }
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    return 0;
}
