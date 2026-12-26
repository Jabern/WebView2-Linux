// Extended WebView2 API tests against the native loader (public SDK headers only).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <stdio.h>
#include <wchar.h>
#include <math.h>
#include <string>
#include <functional>
#include <vector>
#include "WebView2.h"
#include "client_area.h"

extern "C" {
__declspec(dllimport) HRESULT WINAPI CreateCoreWebView2EnvironmentWithOptions(
    PCWSTR, PCWSTR, ICoreWebView2EnvironmentOptions*,
    ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler*);
__declspec(dllimport) HRESULT WINAPI GetAvailableCoreWebView2BrowserVersionString(PCWSTR, LPWSTR*);
}

static double page_ratio = 1;   // devicePixelRatio of the page without zoom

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
        Sleep(10);
    }
    return pred();
}
static void pump_ms(int ms) { wait_until([]{ return false; }, ms); }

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

static std::wstring take_str(LPWSTR s) { std::wstring r = s ? s : L""; if (s) CoTaskMemFree(s); return r; }
static std::string stream_bytes(IStream* s);
static bool contains(const std::wstring& s, const wchar_t* sub) { return s.find(sub) != std::wstring::npos; }

template <typename Getter, typename Putter>
static bool bool_setting_roundtrip(Getter get, Putter put) {
    BOOL v = FALSE;
    if (FAILED(get(&v))) return false;
    if (FAILED(put(FALSE))) return false;
    BOOL f = TRUE;
    if (FAILED(get(&f)) || f != FALSE) return false;
    if (FAILED(put(TRUE))) return false;
    BOOL t = FALSE;
    if (FAILED(get(&t)) || t != TRUE) return false;
    return true;
}

// --- simple one-shot callback wrappers ---
template <typename IFACE, typename... Args>
struct OnceHandler : IFACE {
    std::function<void(Args...)> cb;
    bool called = false;
    template <typename... A>
    void set(std::function<void(A...)> fn) { cb = std::move(fn); }
};

template <typename IFACE, typename... Args>
static IFACE* make_once(std::function<void(Args...)> cb, std::function<bool()>* called)
{
    struct H : IFACE {
        LONG ref = 1;
        std::function<void(Args...)> cb;
        bool* called;
        H(std::function<void(Args...)> c, bool* cl) : cb(std::move(c)), called(cl) {}
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
            if (!out) return E_POINTER;
            if (IsEqualIID(iid, IID_IUnknown) || IsEqualIID(iid, __uuidof(IFACE))) {
                *out = static_cast<IFACE*>(this); AddRef(); return S_OK;
            }
            *out = nullptr; return E_NOINTERFACE;
        }
        ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
        ULONG STDMETHODCALLTYPE Release() override {
            LONG r = InterlockedDecrement(&ref); if (!r) delete this; return (ULONG)r;
        }
        HRESULT STDMETHODCALLTYPE Invoke(Args... args) override {
            *called = true;
            if (cb) cb(args...);
            return S_OK;
        }
    };
    return new H(std::move(cb), called);
}

struct Unknown : IUnknown {
    LONG ref = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (IsEqualIID(iid, IID_IUnknown)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref); if (!r) delete this; return (ULONG)r;
    }
};

// --- controller/environment handlers ---
struct EnvDone : ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    COM_HEAD(EnvDone, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler)
    HRESULT hr = E_FAIL; ICoreWebView2Environment* env = nullptr; bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2Environment* v) override {
        hr = e; env = v; if (env) env->AddRef(); done = true; return S_OK;
    }
};
struct CtrlDone : ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    COM_HEAD(CtrlDone, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler)
    HRESULT hr = E_FAIL; ICoreWebView2Controller* ctrl = nullptr; bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2Controller* c) override {
        hr = e; ctrl = c; if (ctrl) ctrl->AddRef(); done = true; return S_OK;
    }
};
struct CompDone : ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler {
    COM_HEAD(CompDone, ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler)
    HRESULT hr = E_FAIL; ICoreWebView2CompositionController* ctrl = nullptr; bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2CompositionController* c) override {
        hr = e; ctrl = c; if (ctrl) ctrl->AddRef(); done = true; return S_OK;
    }
};

struct ScriptResultDone : ICoreWebView2ExecuteScriptWithResultCompletedHandler {
    COM_HEAD(ScriptResultDone, ICoreWebView2ExecuteScriptWithResultCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; bool succeeded = false; std::wstring json, strVal, excName, excMsg, excJson;
    bool hasStr = false; bool hasException = false; UINT32 line = 0, column = 0;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2ExecuteScriptResult* result) override {
        hr = e; done = true;
        if (!result) return S_OK;
        BOOL ok = FALSE; result->get_Succeeded(&ok); succeeded = !!ok;
        LPWSTR j = nullptr; result->get_ResultAsJson(&j); json = take_str(j);
        LPWSTR s = nullptr; BOOL hs = FALSE; result->TryGetResultAsString(&s, &hs); strVal = take_str(s); hasStr = !!hs;
        ICoreWebView2ScriptException* ex = nullptr; result->get_Exception(&ex);
        if (ex) {
            hasException = true;
            LPWSTR n = nullptr, m = nullptr, tj = nullptr;
            ex->get_Name(&n); ex->get_Message(&m); ex->get_ToJson(&tj);
            excName = take_str(n); excMsg = take_str(m); excJson = take_str(tj);
            ex->get_LineNumber(&line); ex->get_ColumnNumber(&column);
            ex->Release();
        }
        return S_OK;
    }
};

static bool run_script_result(const std::wstring& js, ScriptResultDone& out)
{
    out.done = false;
    out.hr = E_FAIL; out.succeeded = false; out.hasException = false; out.hasStr = false;
    out.json.clear(); out.strVal.clear(); out.excName.clear(); out.excMsg.clear(); out.excJson.clear();
    return true;
}

struct NavStartingArgsCheck : ICoreWebView2NavigationStartingEventHandler {
    COM_HEAD(NavStartingArgsCheck, ICoreWebView2NavigationStartingEventHandler)
    int count = 0; bool v2 = false, v3 = false, headers = false, ancOk = false, kindOk = false;
    bool cancelApiOk = false, lastRedirected = false; UINT64 lastNavId = 0;
    std::vector<COREWEBVIEW2_NAVIGATION_KIND> kinds;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) override {
        count++;
        {
            BOOL c = TRUE, rd = TRUE; UINT64 nid = 0;
            args->get_Cancel(&c);
            args->put_Cancel(FALSE);
            args->get_Cancel(&c);
            cancelApiOk = (c == FALSE);
            args->get_IsRedirected(&rd);
            lastRedirected = rd == TRUE;
            args->get_NavigationId(&nid);
            lastNavId = nid;
        }
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2NavigationStartingEventArgs2, (void**)&p)) && p) {
            v2 = true;
            ICoreWebView2NavigationStartingEventArgs2* a2 = (ICoreWebView2NavigationStartingEventArgs2*)p;
            ICoreWebView2HttpRequestHeaders* rh = nullptr;
            if (SUCCEEDED(a2->get_RequestHeaders(&rh)) && rh) {
                headers = true;
                BOOL has = FALSE; rh->Contains(L"User-Agent", &has);
                rh->Release();
            }
            LPWSTR val = nullptr; a2->get_AdditionalAllowedFrameAncestors(&val);
            std::wstring initial = take_str(val);
            a2->put_AdditionalAllowedFrameAncestors(L"https://allowed.test");
            val = nullptr; a2->get_AdditionalAllowedFrameAncestors(&val);
            std::wstring updated = take_str(val);
            ancOk = updated == L"https://allowed.test";
            (void)initial;
            p->Release();
        }
        p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2NavigationStartingEventArgs3, (void**)&p)) && p) {
            v3 = true;
            COREWEBVIEW2_NAVIGATION_KIND kind = COREWEBVIEW2_NAVIGATION_KIND_RELOAD;
            ICoreWebView2NavigationStartingEventArgs3* a3 = (ICoreWebView2NavigationStartingEventArgs3*)p;
            kindOk = SUCCEEDED(a3->get_NavigationKind(&kind)) && kind == COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT;
            kinds.push_back(kind);
            p->Release();
        }
        return S_OK;
    }
};

struct ContentLoadingArgsCheck : ICoreWebView2ContentLoadingEventHandler {
    COM_HEAD(ContentLoadingArgsCheck, ICoreWebView2ContentLoadingEventHandler)
    int count = 0, errorCount = 0; bool lastIsError = false; UINT64 lastId = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ContentLoadingEventArgs* args) override {
        count++;
        BOOL err = FALSE; args->get_IsErrorPage(&err); lastIsError = err == TRUE;
        if (lastIsError) errorCount++;
        args->get_NavigationId(&lastId);
        return S_OK;
    }
};

struct NavCompletedArgsCheck : ICoreWebView2NavigationCompletedEventHandler {
    COM_HEAD(NavCompletedArgsCheck, ICoreWebView2NavigationCompletedEventHandler)
    int count = 0; BOOL lastSuccess = TRUE;
    COREWEBVIEW2_WEB_ERROR_STATUS lastWebError = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
    UINT64 lastNavId = 0; int lastHttpStatus = -1; bool hasV2 = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) override {
        count++;
        args->get_IsSuccess(&lastSuccess);
        args->get_WebErrorStatus(&lastWebError);
        args->get_NavigationId(&lastNavId);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2NavigationCompletedEventArgs2, (void**)&p)) && p) {
            hasV2 = true;
            ICoreWebView2NavigationCompletedEventArgs2* a2 = (ICoreWebView2NavigationCompletedEventArgs2*)p;
            a2->get_HttpStatusCode(&lastHttpStatus);
            p->Release();
        }
        return S_OK;
    }
};

struct SourceChangedArgsCheck : ICoreWebView2SourceChangedEventHandler {
    COM_HEAD(SourceChangedArgsCheck, ICoreWebView2SourceChangedEventHandler)
    int count = 0; bool lastNewDocument = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2SourceChangedEventArgs* args) override {
        count++;
        BOOL v = FALSE; args->get_IsNewDocument(&v); lastNewDocument = v == TRUE;
        return S_OK;
    }
};

struct DomContentLoadedArgsCheck : ICoreWebView2DOMContentLoadedEventHandler {
    COM_HEAD(DomContentLoadedArgsCheck, ICoreWebView2DOMContentLoadedEventHandler)
    int count = 0; UINT64 lastNavId = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs* args) override {
        count++;
        args->get_NavigationId(&lastNavId);
        return S_OK;
    }
};

struct WebMessageArgsCheck : ICoreWebView2WebMessageReceivedEventHandler {
    COM_HEAD(WebMessageArgsCheck, ICoreWebView2WebMessageReceivedEventHandler)
    int count = 0; bool v2 = false, additional = false; std::wstring last;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        count++;
        LPWSTR j = nullptr; args->get_WebMessageAsJson(&j); last = take_str(j);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2WebMessageReceivedEventArgs2, (void**)&p)) && p) {
            v2 = true;
            ICoreWebView2WebMessageReceivedEventArgs2* a2 = (ICoreWebView2WebMessageReceivedEventArgs2*)p;
            ICoreWebView2ObjectCollectionView* coll = nullptr;
            if (SUCCEEDED(a2->get_AdditionalObjects(&coll)) && coll) {
                UINT32 n = 99; coll->get_Count(&n); additional = (n == 0);
                coll->Release();
            }
            p->Release();
        }
        return S_OK;
    }
};

struct NewWindowArgsCheck : ICoreWebView2NewWindowRequestedEventHandler {
    COM_HEAD(NewWindowArgsCheck, ICoreWebView2NewWindowRequestedEventHandler)
    int count = 0; bool v3 = false, features = false, frameInfo = false, handledOk = false;
    bool frameInfo2KindOk = false, frameInfo2ParentOk = false;
    bool useNewWindow = false, newWindowOk = false; ICoreWebView2* target = nullptr;
    std::wstring uri, name, frameSource;
    bool wfHasPosition = false, wfHasSize = false;
    UINT32 wfLeft = 0, wfTop = 0, wfWidth = 0, wfHeight = 0;
    bool wfMenu = true, wfStatus = true, wfToolbar = true, wfScroll = true;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) override {
        count++;
        LPWSTR u = nullptr; args->get_Uri(&u); uri = take_str(u);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2NewWindowRequestedEventArgs3, (void**)&p)) && p) {
            v3 = true;
            ICoreWebView2NewWindowRequestedEventArgs3* a3 = (ICoreWebView2NewWindowRequestedEventArgs3*)p;
            ICoreWebView2WindowFeatures* wf = nullptr;
            if (SUCCEEDED(a3->get_WindowFeatures(&wf)) && wf) {
                BOOL hp = TRUE;
                features = SUCCEEDED(wf->get_HasPosition(&hp)) && hp == FALSE;
                wfHasPosition = hp == TRUE;
                BOOL hs = FALSE; wf->get_HasSize(&hs); wfHasSize = hs == TRUE;
                wf->get_Left(&wfLeft); wf->get_Top(&wfTop);
                wf->get_Width(&wfWidth); wf->get_Height(&wfHeight);
                BOOL v = TRUE;
                wf->get_ShouldDisplayMenuBar(&v); wfMenu = v == TRUE;
                v = TRUE; wf->get_ShouldDisplayStatus(&v); wfStatus = v == TRUE;
                v = TRUE; wf->get_ShouldDisplayToolbar(&v); wfToolbar = v == TRUE;
                v = TRUE; wf->get_ShouldDisplayScrollBars(&v); wfScroll = v == TRUE;
                wf->Release();
            }
            ICoreWebView2FrameInfo* fi = nullptr;
            if (SUCCEEDED(a3->get_OriginalSourceFrameInfo(&fi)) && fi) {
                LPWSTR fi_name = nullptr; frameInfo = SUCCEEDED(fi->get_Name(&fi_name)) && fi_name != nullptr;
                if (fi_name) CoTaskMemFree(fi_name);
                LPWSTR src = nullptr; fi->get_Source(&src); frameSource = take_str(src);
                ICoreWebView2FrameInfo2* fi2 = nullptr;
                if (SUCCEEDED(fi->QueryInterface(IID_ICoreWebView2FrameInfo2, (void**)&fi2)) && fi2) {
                    COREWEBVIEW2_FRAME_KIND fk = COREWEBVIEW2_FRAME_KIND_UNKNOWN;
                    frameInfo2KindOk = SUCCEEDED(fi2->get_FrameKind(&fk)) && fk == COREWEBVIEW2_FRAME_KIND_MAIN_FRAME;
                    ICoreWebView2FrameInfo* parent = (ICoreWebView2FrameInfo*)0x1;
                    HRESULT phr = fi2->get_ParentFrameInfo(&parent);
                    frameInfo2ParentOk = SUCCEEDED(phr) && parent == nullptr;
                    fi2->Release();
                }
                fi->Release();
            }
            LPWSTR nm = nullptr; a3->get_Name(&nm); name = take_str(nm);
            if (useNewWindow && target) {
                a3->put_NewWindow(target);
                ICoreWebView2* got = nullptr; a3->get_NewWindow(&got);
                newWindowOk = got == target;
                if (got) got->Release();
            } else {
                a3->put_Handled(TRUE);
            }
            BOOL handled = FALSE; a3->get_Handled(&handled); handledOk = !!handled;
            p->Release();
        }
        return S_OK;
    }
};

struct AddExtensionDone : ICoreWebView2ProfileAddBrowserExtensionCompletedHandler {
    COM_HEAD(AddExtensionDone, ICoreWebView2ProfileAddBrowserExtensionCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; ICoreWebView2BrowserExtension* ext = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2BrowserExtension* x) override {
        hr = e; if (ext) ext->Release(); ext = x; if (ext) ext->AddRef(); done = true; return S_OK;
    }
};
struct GetExtensionsDone : ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler {
    COM_HEAD(GetExtensionsDone, ICoreWebView2ProfileGetBrowserExtensionsCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; ICoreWebView2BrowserExtensionList* list = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2BrowserExtensionList* l) override {
        hr = e; if (list) list->Release(); list = l; if (list) list->AddRef(); done = true; return S_OK;
    }
};
struct CustomMenuSelectedHandler : ICoreWebView2CustomItemSelectedEventHandler {
    COM_HEAD(CustomMenuSelectedHandler, ICoreWebView2CustomItemSelectedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2ContextMenuItem*, IUnknown*) override { count++; return S_OK; }
};
struct ContextMenuCheck : ICoreWebView2ContextMenuRequestedEventHandler {
    COM_HEAD(ContextMenuCheck, ICoreWebView2ContextMenuRequestedEventHandler)
    int count = 0; UINT32 menuCount = 0; bool inserted = false;
    ICoreWebView2ContextMenuItem* custom = nullptr;
    bool deferralOk = false, doubleCompleteOk = false, selectedGetOk = false;
    bool targetOk = false, locationOk = false;
    COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND targetKind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE;
    std::wstring targetPage, targetFrame, targetLink, targetSelection;
    POINT loc = {-1, -1};
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) override {
        count++;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        args->get_Location(&loc);
        locationOk = loc.x >= 0 && loc.y >= 0;
        ICoreWebView2ContextMenuTarget* target = nullptr;
        if (SUCCEEDED(args->get_ContextMenuTarget(&target)) && target) {
            target->get_Kind(&targetKind);
            BOOL mf = FALSE, ed = TRUE; target->get_IsRequestedForMainFrame(&mf);
            target->get_IsEditable(&ed);
            LPWSTR pu = nullptr, fu = nullptr, lu = nullptr, st = nullptr;
            target->get_PageUri(&pu); targetPage = take_str(pu);
            target->get_FrameUri(&fu); targetFrame = take_str(fu);
            target->get_LinkUri(&lu); targetLink = take_str(lu);
            target->get_SelectionText(&st); targetSelection = take_str(st);
            targetOk = mf == TRUE && ed == FALSE && !targetPage.empty() && !targetFrame.empty();
            target->Release();
        }
        ICoreWebView2ContextMenuItemCollection* coll = nullptr;
        args->get_MenuItems(&coll);
        if (coll) {
            coll->get_Count(&menuCount);
            if (custom) {
                INT32 cid = 0;
                if (SUCCEEDED(coll->InsertValueAtIndex(0, custom)) && SUCCEEDED(custom->get_CommandId(&cid))) {
                    args->put_SelectedCommandId(cid);
                    INT32 got = -1;
                    selectedGetOk = SUCCEEDED(args->get_SelectedCommandId(&got)) && got == cid;
                    inserted = true;
                }
            }
            args->put_Handled(TRUE);
            coll->Release();
        }
        return S_OK;
    }
};
struct ContextMenuTargetCheck : ICoreWebView2ContextMenuRequestedEventHandler {
    COM_HEAD(ContextMenuTargetCheck, ICoreWebView2ContextMenuRequestedEventHandler)
    int count = 0;
    COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND kind = COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE;
    bool hasLinkUri = false, hasLinkText = false, hasSourceUri = false, hasSelection = false;
    std::wstring linkUri, linkText, sourceUri, selectionText;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) override {
        count++;
        ICoreWebView2ContextMenuTarget* target = nullptr;
        if (args && SUCCEEDED(args->get_ContextMenuTarget(&target)) && target) {
            target->get_Kind(&kind);
            BOOL v = FALSE;
            target->get_HasLinkUri(&v); hasLinkUri = v == TRUE;
            v = FALSE; target->get_HasLinkText(&v); hasLinkText = v == TRUE;
            v = FALSE; target->get_HasSourceUri(&v); hasSourceUri = v == TRUE;
            v = FALSE; target->get_HasSelection(&v); hasSelection = v == TRUE;
            LPWSTR a = nullptr;
            target->get_LinkUri(&a); linkUri = take_str(a);
            a = nullptr; target->get_LinkText(&a); linkText = take_str(a);
            a = nullptr; target->get_SourceUri(&a); sourceUri = take_str(a);
            a = nullptr; target->get_SelectionText(&a); selectionText = take_str(a);
            target->Release();
        }
        if (args) args->put_Handled(TRUE);
        return S_OK;
    }
};

struct ExtensionContextMenuCheck : ICoreWebView2ContextMenuRequestedEventHandler {
    COM_HEAD(ExtensionContextMenuCheck, ICoreWebView2ContextMenuRequestedEventHandler)
    std::wstring targetLabel = L"Extension Menu Item";
    int count = 0; bool sawItem = false, selected = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ContextMenuRequestedEventArgs* args) override {
        count++;
        ICoreWebView2ContextMenuItemCollection* coll = nullptr;
        if (args) args->get_MenuItems(&coll);
        if (coll) {
            UINT32 n = 0; coll->get_Count(&n);
            for (UINT32 i = 0; i < n; i++) {
                ICoreWebView2ContextMenuItem* item = nullptr;
                if (SUCCEEDED(coll->GetValueAtIndex(i, &item)) && item) {
                    LPWSTR label = nullptr; item->get_Label(&label);
                    std::wstring l = take_str(label);
                    if (l == targetLabel) {
                        INT32 cmd = 0;
                        if (SUCCEEDED(item->get_CommandId(&cmd)) &&
                            SUCCEEDED(args->put_SelectedCommandId(cmd))) {
                            sawItem = true;
                            if (SUCCEEDED(args->put_Handled(TRUE))) selected = true;
                        }
                    }
                    item->Release();
                    if (selected) break;
                }
            }
            coll->Release();
        }
        return S_OK;
    }
};

struct EnableExtensionDone : ICoreWebView2BrowserExtensionEnableCompletedHandler {
    COM_HEAD(EnableExtensionDone, ICoreWebView2BrowserExtensionEnableCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};
struct RemoveExtensionDone : ICoreWebView2BrowserExtensionRemoveCompletedHandler {
    COM_HEAD(RemoveExtensionDone, ICoreWebView2BrowserExtensionRemoveCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};

// Actual resource handler (simple inline)
struct ResourceHandler : ICoreWebView2WebResourceRequestedEventHandler {
    COM_HEAD(ResourceHandler, ICoreWebView2WebResourceRequestedEventHandler)
    ICoreWebView2Environment* env = nullptr;
    int count = 0; bool v2 = false, sourceKind = false, sawHeader = false, sawAsyncHeader = false;
    bool resourceContextOk = false, deferralOk = false, doubleCompleteOk = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) override {
        count++;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        ICoreWebView2WebResourceRequest* wreq = nullptr;
        if (SUCCEEDED(args->get_Request(&wreq)) && wreq) {
            ICoreWebView2HttpRequestHeaders* hdrs = nullptr;
            if (SUCCEEDED(wreq->get_Headers(&hdrs)) && hdrs) {
                LPWSTR hv = nullptr;
                if (SUCCEEDED(hdrs->GetHeader(L"X-WV2-Injected", &hv)) && hv) {
                    sawHeader = wcscmp(hv, L"yes") == 0;
                    CoTaskMemFree(hv);
                }
                hv = nullptr;
                if (SUCCEEDED(hdrs->GetHeader(L"X-WV2-Async", &hv)) && hv) {
                    sawAsyncHeader = wcscmp(hv, L"yes") == 0;
                    CoTaskMemFree(hv);
                }
                hdrs->Release();
            }
            wreq->Release();
        }
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2WebResourceRequestedEventArgs2, (void**)&p)) && p) {
            v2 = true;
            ICoreWebView2WebResourceRequestedEventArgs2* a2 = (ICoreWebView2WebResourceRequestedEventArgs2*)p;
            COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS k = COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT;
            sourceKind = SUCCEEDED(a2->get_RequestedSourceKind(&k)) && k == COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_DOCUMENT;
            COREWEBVIEW2_WEB_RESOURCE_CONTEXT rctx = COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL;
            resourceContextOk = SUCCEEDED(a2->get_ResourceContext(&rctx)) &&
                                rctx == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT;
            p->Release();
        }
        const char* html = "<!doctype html><html><head><title>RES2</title></head><body><div id='r2'>ok</div></body></html>";
        IStream* s = SHCreateMemStream((const BYTE*)html, (UINT)strlen(html));
        ICoreWebView2WebResourceResponse* resp = nullptr;
        if (env && s && SUCCEEDED(env->CreateWebResourceResponse(s, 200, L"OK", L"Content-Type: text/html\r\n", &resp)) && resp) {
            args->put_Response(resp);
            resp->Release();
        }
        if (s) s->Release();
        return S_OK;
    }
};

struct GenericEvent : IUnknown {
    LONG ref = 1;
    int count = 0;
    std::function<void()> cb;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        // Accept any event handler IID (all have same IUnknown + Invoke shape).
        *out = this; AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override {
        LONG r = InterlockedDecrement(&ref); if (!r) delete this; return (ULONG)r;
    }
};
// Event handler classes with the right COM vtable layout.
struct EvMuted : ICoreWebView2IsMutedChangedEventHandler {
    COM_HEAD(EvMuted, ICoreWebView2IsMutedChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { count++; return S_OK; }
};
struct EvAudio : ICoreWebView2IsDocumentPlayingAudioChangedEventHandler {
    COM_HEAD(EvAudio, ICoreWebView2IsDocumentPlayingAudioChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { count++; return S_OK; }
};
struct EvDialog : ICoreWebView2IsDefaultDownloadDialogOpenChangedEventHandler {
    COM_HEAD(EvDialog, ICoreWebView2IsDefaultDownloadDialogOpenChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { count++; return S_OK; }
};
struct EvFavicon : ICoreWebView2FaviconChangedEventHandler {
    COM_HEAD(EvFavicon, ICoreWebView2FaviconChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { count++; return S_OK; }
};
struct EvStatus : ICoreWebView2StatusBarTextChangedEventHandler {
    COM_HEAD(EvStatus, ICoreWebView2StatusBarTextChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, IUnknown*) override { count++; return S_OK; }
};
struct EvCursor : ICoreWebView2CursorChangedEventHandler {
    COM_HEAD(EvCursor, ICoreWebView2CursorChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2CompositionController*, IUnknown*) override { count++; return S_OK; }
};
struct EvZoom : ICoreWebView2ZoomFactorChangedEventHandler {
    COM_HEAD(EvZoom, ICoreWebView2ZoomFactorChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, IUnknown*) override { count++; return S_OK; }
};
struct EvRaster : ICoreWebView2RasterizationScaleChangedEventHandler {
    COM_HEAD(EvRaster, ICoreWebView2RasterizationScaleChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, IUnknown*) override { count++; return S_OK; }
};
struct EvMoveFocus : ICoreWebView2MoveFocusRequestedEventHandler {
    COM_HEAD(EvMoveFocus, ICoreWebView2MoveFocusRequestedEventHandler)
    int count = 0; COREWEBVIEW2_MOVE_FOCUS_REASON reason = COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, ICoreWebView2MoveFocusRequestedEventArgs* args) override {
        count++; if (args) args->get_Reason(&reason); return S_OK;
    }
};
struct EvAccel : ICoreWebView2AcceleratorKeyPressedEventHandler {
    COM_HEAD(EvAccel, ICoreWebView2AcceleratorKeyPressedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs*) override { count++; return S_OK; }
};

struct CdpDone : ICoreWebView2CallDevToolsProtocolMethodCompletedHandler {
    COM_HEAD(CdpDone, ICoreWebView2CallDevToolsProtocolMethodCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; std::wstring json;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, LPCWSTR j) override {
        hr = e; json = j ? j : L""; done = true; return S_OK;
    }
};

struct CaptureDone : ICoreWebView2CapturePreviewCompletedHandler {
    COM_HEAD(CaptureDone, ICoreWebView2CapturePreviewCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};

struct PrintToPdfDone : ICoreWebView2PrintToPdfCompletedHandler {
    COM_HEAD(PrintToPdfDone, ICoreWebView2PrintToPdfCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; bool ok = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, BOOL success) override { hr = e; ok = !!success; done = true; return S_OK; }
};

struct PrintStreamDone : ICoreWebView2PrintToPdfStreamCompletedHandler {
    COM_HEAD(PrintStreamDone, ICoreWebView2PrintToPdfStreamCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; IStream* stream = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, IStream* s) override {
        hr = e; stream = s; if (stream) stream->AddRef(); done = true; return S_OK;
    }
};

struct CdpEventReceived : ICoreWebView2DevToolsProtocolEventReceivedEventHandler {
    COM_HEAD(CdpEventReceived, ICoreWebView2DevToolsProtocolEventReceivedEventHandler)
    int count = 0; std::wstring json;
    bool args2Ok = false, sessionGetOk = false; std::wstring sessionId;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args) override {
        count++;
        LPWSTR j = nullptr; args->get_ParameterObjectAsJson(&j); json = take_str(j);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2DevToolsProtocolEventReceivedEventArgs2, (void**)&p)) && p) {
            args2Ok = true;
            ICoreWebView2DevToolsProtocolEventReceivedEventArgs2* a2 =
                (ICoreWebView2DevToolsProtocolEventReceivedEventArgs2*)p;
            LPWSTR sid = nullptr;
            sessionGetOk = SUCCEEDED(a2->get_SessionId(&sid));
            sessionId = take_str(sid);
            p->Release();
        }
        return S_OK;
    }
};

struct ProcessExtDone : ICoreWebView2GetProcessExtendedInfosCompletedHandler {
    COM_HEAD(ProcessExtDone, ICoreWebView2GetProcessExtendedInfosCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; ICoreWebView2ProcessExtendedInfoCollection* coll = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2ProcessExtendedInfoCollection* c) override {
        hr = e; coll = c; if (coll) coll->AddRef(); done = true; return S_OK;
    }
};

struct ProcessInfosChanged : ICoreWebView2ProcessInfosChangedEventHandler {
    COM_HEAD(ProcessInfosChanged, ICoreWebView2ProcessInfosChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Environment*, IUnknown*) override { count++; return S_OK; }
};

struct PermissionHandler : ICoreWebView2PermissionRequestedEventHandler {
    COM_HEAD(PermissionHandler, ICoreWebView2PermissionRequestedEventHandler)
    int count = 0; std::wstring uri; COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    BOOL userInitiated = FALSE; bool v2 = false, v3 = false; COREWEBVIEW2_PERMISSION_STATE choice = COREWEBVIEW2_PERMISSION_STATE_ALLOW;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) override {
        count++;
        LPWSTR u = nullptr; args->get_Uri(&u); uri = take_str(u);
        args->get_PermissionKind(&kind); args->get_IsUserInitiated(&userInitiated);
        args->put_State(choice);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2PermissionRequestedEventArgs2, (void**)&p)) && p) {
            v2 = true;
            ((ICoreWebView2PermissionRequestedEventArgs2*)p)->put_Handled(TRUE);
            BOOL h = FALSE; ((ICoreWebView2PermissionRequestedEventArgs2*)p)->get_Handled(&h);
            p->Release();
        }
        p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2PermissionRequestedEventArgs3, (void**)&p)) && p) {
            v3 = true;
            ((ICoreWebView2PermissionRequestedEventArgs3*)p)->put_SavesInProfile(FALSE);
            BOOL sp = TRUE; ((ICoreWebView2PermissionRequestedEventArgs3*)p)->get_SavesInProfile(&sp);
            p->Release();
        }
        return S_OK;
    }
};

struct ExtPermissionPromptHandler : ICoreWebView2PermissionRequestedEventHandler {
    COM_HEAD(ExtPermissionPromptHandler, ICoreWebView2PermissionRequestedEventHandler)
    int count = 0, deny_at = 1;
    std::wstring uri; COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    BOOL userInitiated = FALSE; bool v2 = false, v3 = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) override {
        count++;
        LPWSTR u = nullptr; args->get_Uri(&u); uri = take_str(u);
        args->get_PermissionKind(&kind); args->get_IsUserInitiated(&userInitiated);
        args->put_State(count == deny_at ? COREWEBVIEW2_PERMISSION_STATE_DENY : COREWEBVIEW2_PERMISSION_STATE_ALLOW);
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2PermissionRequestedEventArgs2, (void**)&p)) && p) {
            v2 = true;
            ((ICoreWebView2PermissionRequestedEventArgs2*)p)->put_Handled(TRUE);
            p->Release();
        }
        p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2PermissionRequestedEventArgs3, (void**)&p)) && p) {
            v3 = true;
            ((ICoreWebView2PermissionRequestedEventArgs3*)p)->put_SavesInProfile(FALSE);
            p->Release();
        }
        return S_OK;
    }
};

struct ScriptDialogHandler : ICoreWebView2ScriptDialogOpeningEventHandler {
    COM_HEAD(ScriptDialogHandler, ICoreWebView2ScriptDialogOpeningEventHandler)
    int count = 0; COREWEBVIEW2_SCRIPT_DIALOG_KIND kind = COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT;
    std::wstring uri, message, defaultText, resultText;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ScriptDialogOpeningEventArgs* args) override {
        count++;
        LPWSTR u = nullptr, m = nullptr, d = nullptr;
        args->get_Uri(&u); args->get_Kind(&kind); args->get_Message(&m); args->get_DefaultText(&d);
        uri = take_str(u); message = take_str(m); defaultText = take_str(d);
        args->put_ResultText(L"dialog-result");
        LPWSTR rt = nullptr; args->get_ResultText(&rt); resultText = take_str(rt);
        args->Accept();
        return S_OK;
    }
};

struct FrameCreatedHandler : ICoreWebView2FrameCreatedEventHandler {
    COM_HEAD(FrameCreatedHandler, ICoreWebView2FrameCreatedEventHandler)
    int count = 0;
    ICoreWebView2Frame* frame = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* args) override {
        count++;
        ICoreWebView2Frame* f = nullptr;
        if (args && SUCCEEDED(args->get_Frame(&f)) && f) {
            if (frame) frame->Release();
            frame = f;  // keep reference
        }
        return S_OK;
    }
};
struct FrameDestroyedHandler : ICoreWebView2FrameDestroyedEventHandler {
    COM_HEAD(FrameDestroyedHandler, ICoreWebView2FrameDestroyedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, IUnknown*) override { count++; return S_OK; }
};
struct FrameNameChangedHandler : ICoreWebView2FrameNameChangedEventHandler {
    COM_HEAD(FrameNameChangedHandler, ICoreWebView2FrameNameChangedEventHandler)
    int count = 0; std::wstring name;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame* frame, IUnknown*) override {
        count++;
        LPWSTR n = nullptr; if (frame) frame->get_Name(&n); name = take_str(n);
        return S_OK;
    }
};
struct ExecuteScriptDone : ICoreWebView2ExecuteScriptCompletedHandler {
    COM_HEAD(ExecuteScriptDone, ICoreWebView2ExecuteScriptCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; std::wstring result;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, LPCWSTR r) override {
        hr = e; result = r ? r : L""; done = true; return S_OK;
    }
};
struct FrameNavStartingHandler : ICoreWebView2FrameNavigationStartingEventHandler {
    COM_HEAD(FrameNavStartingHandler, ICoreWebView2FrameNavigationStartingEventHandler)
    int count = 0; std::wstring uri;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2NavigationStartingEventArgs* args) override {
        count++; LPWSTR u = nullptr; if (args) args->get_Uri(&u); uri = take_str(u); return S_OK;
    }
};
struct FrameContentLoadingHandler : ICoreWebView2FrameContentLoadingEventHandler {
    COM_HEAD(FrameContentLoadingHandler, ICoreWebView2FrameContentLoadingEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2ContentLoadingEventArgs*) override { count++; return S_OK; }
};
struct FrameNavCompletedHandler : ICoreWebView2FrameNavigationCompletedEventHandler {
    COM_HEAD(FrameNavCompletedHandler, ICoreWebView2FrameNavigationCompletedEventHandler)
    int count = 0; BOOL success = FALSE;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2NavigationCompletedEventArgs* args) override {
        count++; if (args) args->get_IsSuccess(&success); return S_OK;
    }
};
struct FrameDomLoadedHandler : ICoreWebView2FrameDOMContentLoadedEventHandler {
    COM_HEAD(FrameDomLoadedHandler, ICoreWebView2FrameDOMContentLoadedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2DOMContentLoadedEventArgs*) override { count++; return S_OK; }
};
struct FramePermissionHandler : ICoreWebView2FramePermissionRequestedEventHandler {
    COM_HEAD(FramePermissionHandler, ICoreWebView2FramePermissionRequestedEventHandler)
    int count = 0; std::wstring uri; COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
    bool v2 = false, v3 = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2PermissionRequestedEventArgs2* args) override {
        count++;
        LPWSTR u = nullptr; args->get_Uri(&u); uri = take_str(u);
        args->get_PermissionKind(&kind);
        args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
        args->put_Handled(TRUE);
        v2 = true;
        IUnknown* p = nullptr;
        if (SUCCEEDED(args->QueryInterface(IID_ICoreWebView2PermissionRequestedEventArgs3, (void**)&p)) && p) {
            v3 = true;
            ((ICoreWebView2PermissionRequestedEventArgs3*)p)->put_SavesInProfile(FALSE);
            p->Release();
        }
        return S_OK;
    }
};
struct FrameMessageHandler : ICoreWebView2FrameWebMessageReceivedEventHandler {
    COM_HEAD(FrameMessageHandler, ICoreWebView2FrameWebMessageReceivedEventHandler)
    int count = 0; std::wstring json;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2WebMessageReceivedEventArgs* args) override {
        count++;
        LPWSTR j = nullptr; if (args) args->get_WebMessageAsJson(&j);
        json = take_str(j);
        return S_OK;
    }
};

struct ResponseContentHandler : ICoreWebView2WebResourceResponseViewGetContentCompletedHandler {
    COM_HEAD(ResponseContentHandler, ICoreWebView2WebResourceResponseViewGetContentCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; std::string bytes, all;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, IStream* content) override {
        hr = e; done = true;
        if (content) all += bytes = stream_bytes(content);
        return S_OK;
    }
};
struct ResponseReceivedHandler : ICoreWebView2WebResourceResponseReceivedEventHandler {
    COM_HEAD(ResponseReceivedHandler, ICoreWebView2WebResourceResponseReceivedEventHandler)
    int count = 0; std::wstring req_uri, reason; int status = 0; bool headers_ok = false;
    bool got_expected = false; int expected_status = 0; std::wstring expected_uri; bool expected_headers = false;
    ResponseContentHandler* content = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) override {
        count++;
        ICoreWebView2WebResourceRequest* req = nullptr;
        ICoreWebView2WebResourceResponseView* resp = nullptr;
        if (args) { args->get_Request(&req); args->get_Response(&resp); }
        if (req) {
            LPWSTR u = nullptr; req->get_Uri(&u); req_uri = take_str(u); req->Release();
        }
        if (resp) {
            resp->get_StatusCode(&status);
            LPWSTR rp = nullptr; resp->get_ReasonPhrase(&rp); reason = take_str(rp);
            ICoreWebView2HttpResponseHeaders* h = nullptr;
            if (SUCCEEDED(resp->get_Headers(&h)) && h) {
                ICoreWebView2HttpHeadersCollectionIterator* it = nullptr;
                BOOL has = FALSE;
                headers_ok = SUCCEEDED(h->GetIterator(&it)) && it && SUCCEEDED(it->get_HasCurrentHeader(&has));
                if (it) it->Release();
                h->Release();
            }
            if (content) {
                if (content->done) { content->done = false; content->bytes.clear(); content->hr = E_FAIL; }
                resp->GetContent(content);
                if (!got_expected && contains(req_uri, L"appassets.test") && status == 200) {
                    got_expected = true; expected_status = status; expected_uri = req_uri;
                    expected_headers = headers_ok;
                }
            }
            resp->Release();
        }
        return S_OK;
    }
};
struct BasicAuthHandler : ICoreWebView2BasicAuthenticationRequestedEventHandler {
    COM_HEAD(BasicAuthHandler, ICoreWebView2BasicAuthenticationRequestedEventHandler)
    int count = 0;
    bool cancelMode = false, didRespond = false, didCancel = false;
    bool responseGettersOk = false, deferralOk = false, doubleCompleteOk = false;
    std::wstring uri, challenge, user = L"alice", pass = L"s3cret";
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2BasicAuthenticationRequestedEventArgs* args) override {
        count++;
        if (!args) return S_OK;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        LPWSTR u = nullptr, ch = nullptr;
        args->get_Uri(&u); args->get_Challenge(&ch);
        uri = take_str(u); challenge = take_str(ch);
        if (cancelMode) {
            args->put_Cancel(TRUE);
            didCancel = true;
        } else {
            ICoreWebView2BasicAuthenticationResponse* resp = nullptr;
            if (SUCCEEDED(args->get_Response(&resp)) && resp) {
                resp->put_UserName(user.c_str());
                resp->put_Password(pass.c_str());
                LPWSTR gu = nullptr, gp = nullptr;
                resp->get_UserName(&gu); resp->get_Password(&gp);
                responseGettersOk = take_str(gu) == user && take_str(gp) == pass;
                resp->Release();
                didRespond = true;
            }
        }
        return S_OK;
    }
};
struct DnrHeaderCaptureHandler : ICoreWebView2WebResourceResponseReceivedEventHandler {
    COM_HEAD(DnrHeaderCaptureHandler, ICoreWebView2WebResourceResponseReceivedEventHandler)
    int count = 0; bool saw = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2WebResourceResponseReceivedEventArgs* args) override {
        count++;
        ICoreWebView2WebResourceResponseView* resp = nullptr;
        if (args) args->get_Response(&resp);
        if (resp) {
            ICoreWebView2HttpResponseHeaders* h = nullptr;
            if (SUCCEEDED(resp->get_Headers(&h)) && h) {
                LPWSTR v = nullptr;
                if (SUCCEEDED(h->GetHeader(L"X-DNR-Header", &v)) && v) {
                    saw = wcscmp(v, L"present") == 0;
                    CoTaskMemFree(v);
                }
                h->Release();
            }
            resp->Release();
        }
        return S_OK;
    }
};

struct FaviconDone : ICoreWebView2GetFaviconCompletedHandler {
    COM_HEAD(FaviconDone, ICoreWebView2GetFaviconCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; std::string bytes;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, IStream* stream) override {
        hr = e; done = true;
        if (stream) bytes = stream_bytes(stream);
        return S_OK;
    }
};

struct EvDownloadState : ICoreWebView2StateChangedEventHandler {
    COM_HEAD(EvDownloadState, ICoreWebView2StateChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DownloadOperation*, IUnknown*) override { count++; return S_OK; }
};
struct EvBytesReceived : ICoreWebView2BytesReceivedChangedEventHandler {
    COM_HEAD(EvBytesReceived, ICoreWebView2BytesReceivedChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DownloadOperation*, IUnknown*) override { count++; return S_OK; }
};
struct EvEstimatedEndTime : ICoreWebView2EstimatedEndTimeChangedEventHandler {
    COM_HEAD(EvEstimatedEndTime, ICoreWebView2EstimatedEndTimeChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DownloadOperation*, IUnknown*) override { count++; return S_OK; }
};
struct DownloadHandler : ICoreWebView2DownloadStartingEventHandler {
    COM_HEAD(DownloadHandler, ICoreWebView2DownloadStartingEventHandler)
    int count = 0; std::wstring targetPath, initialPath, uri, mime, contentDisposition;
    ICoreWebView2DownloadOperation* op = nullptr;
    EvDownloadState* stateEv = nullptr;
    EvBytesReceived* bytesEv = nullptr;
    EvEstimatedEndTime* estEv = nullptr;
    EventRegistrationToken stateTok = {}, bytesTok = {}, estTok = {};
    bool deferralOk = false, doubleCompleteOk = false;
    bool cancel = false, handled = true;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2DownloadStartingEventArgs* args) override {
        count++;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        args->get_DownloadOperation(&op);
        if (op) {
            LPWSTR u = nullptr, m = nullptr, d = nullptr;
            op->get_Uri(&u); op->get_MimeType(&m); op->get_ContentDisposition(&d);
            uri = take_str(u); mime = take_str(m); contentDisposition = take_str(d);
            stateEv = new EvDownloadState();
            op->add_StateChanged(stateEv, &stateTok);
            bytesEv = new EvBytesReceived();
            op->add_BytesReceivedChanged(bytesEv, &bytesTok);
            estEv = new EvEstimatedEndTime();
            op->add_EstimatedEndTimeChanged(estEv, &estTok);
        }
        LPWSTR p = nullptr; args->get_ResultFilePath(&p); initialPath = take_str(p);
        args->put_ResultFilePath(targetPath.c_str());
        args->put_Cancel(cancel ? TRUE : FALSE);
        args->put_Handled(handled ? TRUE : FALSE);
        return S_OK;
    }
};

struct PermDone : ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler {
    COM_HEAD(PermDone, ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; ICoreWebView2PermissionSettingCollectionView* coll = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2PermissionSettingCollectionView* c) override {
        hr = e; coll = c; if (coll) coll->AddRef(); done = true; return S_OK;
    }
};

struct CookiesDone : ICoreWebView2GetCookiesCompletedHandler {
    COM_HEAD(CookiesDone, ICoreWebView2GetCookiesCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; ICoreWebView2CookieList* list = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, ICoreWebView2CookieList* l) override {
        hr = e; list = l; if (list) list->AddRef(); done = true; return S_OK;
    }
};

struct SimpleDone : IUnknown {
    LONG ref = 1; bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) { done = true; hr = e; return S_OK; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref); if (!r) delete this; return (ULONG)r; }
};

struct TrySuspendDone : ICoreWebView2TrySuspendCompletedHandler {
    COM_HEAD(TrySuspendDone, ICoreWebView2TrySuspendCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL; bool ok = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e, BOOL success) override { hr = e; ok = !!success; done = true; return S_OK; }
};
struct ClearCertDone : ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler {
    COM_HEAD(ClearCertDone, ICoreWebView2ClearServerCertificateErrorActionsCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};
struct ClearBrowsingDone : ICoreWebView2ClearBrowsingDataCompletedHandler {
    COM_HEAD(ClearBrowsingDone, ICoreWebView2ClearBrowsingDataCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};
struct ProfileDeletedHandler : ICoreWebView2ProfileDeletedEventHandler {
    COM_HEAD(ProfileDeletedHandler, ICoreWebView2ProfileDeletedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Profile*, IUnknown*) override { count++; return S_OK; }
};
struct EvGotFocus : ICoreWebView2FocusChangedEventHandler {
    COM_HEAD(EvGotFocus, ICoreWebView2FocusChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, IUnknown*) override { count++; return S_OK; }
};
struct EvLostFocus : ICoreWebView2FocusChangedEventHandler {
    COM_HEAD(EvLostFocus, ICoreWebView2FocusChangedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Controller*, IUnknown*) override { count++; return S_OK; }
};
struct ClientCertHandler : ICoreWebView2ClientCertificateRequestedEventHandler {
    COM_HEAD(ClientCertHandler, ICoreWebView2ClientCertificateRequestedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ClientCertificateRequestedEventArgs*) override { return S_OK; }
};
struct ExternalUriHandler : ICoreWebView2LaunchingExternalUriSchemeEventHandler {
    COM_HEAD(ExternalUriHandler, ICoreWebView2LaunchingExternalUriSchemeEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2LaunchingExternalUriSchemeEventArgs*) override { return S_OK; }
};
struct ExternalUriCheck : ICoreWebView2LaunchingExternalUriSchemeEventHandler {
    COM_HEAD(ExternalUriCheck, ICoreWebView2LaunchingExternalUriSchemeEventHandler)
    int count = 0;
    std::wstring uri, origin;
    bool userInitiated = true, cancelRoundtrip = false, deferralOk = false, doubleCompleteOk = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2LaunchingExternalUriSchemeEventArgs* args) override {
        count++;
        LPWSTR u = nullptr, o = nullptr;
        args->get_Uri(&u); uri = take_str(u);
        args->get_InitiatingOrigin(&o); origin = take_str(o);
        BOOL ui = TRUE; args->get_IsUserInitiated(&ui); userInitiated = ui == TRUE;
        ICoreWebView2Deferral* def = nullptr;
        if (SUCCEEDED(args->GetDeferral(&def)) && def) {
            deferralOk = SUCCEEDED(def->Complete());
            doubleCompleteOk = def->Complete() == HRESULT_FROM_WIN32(ERROR_INVALID_STATE);
            def->Release();
        }
        args->put_Cancel(TRUE);
        BOOL c = FALSE; args->get_Cancel(&c); cancelRoundtrip = c == TRUE;
        return S_OK;
    }
};
struct NonClientRegionHandler : ICoreWebView2NonClientRegionChangedEventHandler {
    COM_HEAD(NonClientRegionHandler, ICoreWebView2NonClientRegionChangedEventHandler)
    int count = 0; COREWEBVIEW2_NON_CLIENT_REGION_KIND kind = COREWEBVIEW2_NON_CLIENT_REGION_KIND_NOWHERE;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2CompositionController*,
                                     ICoreWebView2NonClientRegionChangedEventArgs* args) override {
        count++;
        if (args) args->get_RegionKind(&kind);
        return S_OK;
    }
};
struct BrowserExitedHandler : ICoreWebView2BrowserProcessExitedEventHandler {
    COM_HEAD(BrowserExitedHandler, ICoreWebView2BrowserProcessExitedEventHandler)
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Environment*, ICoreWebView2BrowserProcessExitedEventArgs*) override { return S_OK; }
};
struct SetPermDone : ICoreWebView2SetPermissionStateCompletedHandler {
    COM_HEAD(SetPermDone, ICoreWebView2SetPermissionStateCompletedHandler)
    bool done = false; HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT e) override { hr = e; done = true; return S_OK; }
};

static std::wstring file_path(const std::wstring& dir, const wchar_t* name) { return dir + L"\\" + name; }
static bool write_text_file(const std::wstring& path, const char* text)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0; WriteFile(h, text, (DWORD)strlen(text), &written, nullptr); CloseHandle(h);
    return written == strlen(text);
}
static const unsigned char kTestIconPng[] = {
    137,80,78,71,13,10,26,10,0,0,0,13,73,72,68,82,0,0,0,16,0,0,0,16,8,2,0,0,0,144,145,104,54,
    0,0,0,35,73,68,65,84,120,156,99,188,163,161,193,64,10,96,34,73,53,195,168,6,226,0,19,145,234,
    224,96,84,3,49,128,228,80,2,0,201,89,1,76,240,32,90,212,0,0,0,0,73,69,78,68,174,66,96,130
};
static bool write_bytes_file(const std::wstring& path, const unsigned char* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0; WriteFile(h, data, (DWORD)len, &written, nullptr); CloseHandle(h);
    return written == len;
}
static std::string read_file_bytes(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    std::string out; char buf[4096]; DWORD n = 0;
    while (ReadFile(h, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    CloseHandle(h); return out;
}
static std::string read_host_log_env() {
    wchar_t buf[2048];
    DWORD n = GetEnvironmentVariableW(L"WV2HOST_LOG", buf, 2048);
    if (!n || !buf[0]) return "";
    std::wstring path(buf, n);
    if (path[0] == L'/') {
        std::wstring win = L"Z:";
        for (wchar_t c : path) win += (c == L'/' ? L'\\' : c);
        path = win;
    }
    return read_file_bytes(path);
}

static bool write_context_menu_trigger(const std::string& label) {
    wchar_t buf[2048];
    DWORD n = GetEnvironmentVariableW(L"WV2_TEST_CONTEXT_MENU_TRIGGER", buf, 2048);
    if (!n || !buf[0]) return false;
    std::wstring path(buf, n);
    if (path[0] == L'/') {
        std::wstring win = L"Z:";
        for (wchar_t c : path) win += (c == L'/' ? L'\\' : c);
        path = win;
    }
    return write_text_file(path, label.c_str());
}
static bool write_action_trigger() {
    wchar_t buf[2048];
    DWORD n = GetEnvironmentVariableW(L"WV2_TEST_ACTION_TRIGGER", buf, 2048);
    if (!n || !buf[0]) return false;
    std::wstring path(buf, n);
    if (path[0] == L'/') {
        std::wstring win = L"Z:";
        for (wchar_t c : path) win += (c == L'/' ? L'\\' : c);
        path = win;
    }
    return write_text_file(path, "go");
}

static std::string stream_bytes(IStream* s) {
    if (!s) return "";
    LARGE_INTEGER zero = {0}; s->Seek(zero, STREAM_SEEK_SET, nullptr);
    std::string out; char buf[4096]; ULONG n = 0;
    while (SUCCEEDED(s->Read(buf, sizeof(buf), &n)) && n) out.append(buf, n);
    return out;
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WCHAR temp_path[MAX_PATH] = L"";
    GetTempPathW(MAX_PATH, temp_path);
    std::wstring default_ud = std::wstring(temp_path) + L"wv2_ext_test_" + std::to_wstring(GetCurrentProcessId());
    const wchar_t* user_data = argc > 1 ? argv[1] : default_ud.c_str();

    WNDCLASSW wc = {};
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT { return DefWindowProcW(hwnd, msg, wp, lp); };
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2ExtTestWnd";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"Ext", WS_OVERLAPPEDWINDOW, 60, 60, 800, 600,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNA);

    // ---- environment + simple environment objects ----
    EnvDone* ed = new EnvDone();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, user_data, nullptr, ed);
    check(SUCCEEDED(hr), L"CreateCoreWebView2EnvironmentWithOptions");
    bool env_wait = wait_until([]{ return false; }, 1); (void)env_wait;
    // Wait without lambdas? use proper poll:
    {
        ULONGLONG start = GetTickCount64();
        while (!ed->done && GetTickCount64() - start < 30000) {
            MSG msg; while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
            Sleep(10);
        }
    }
    check(ed->done && SUCCEEDED(ed->hr) && ed->env != nullptr, L"Environment ready");
    ICoreWebView2Environment* env = ed->env;
    ICoreWebView2Environment13* env13 = nullptr;
    env->QueryInterface(IID_ICoreWebView2Environment13, (void**)&env13);
    check(env13 != nullptr, L"Environment QI v13");

    // Environment metadata getters and NewBrowserVersionAvailable registration
    {
        ICoreWebView2Environment7* e7 = nullptr;
        LPWSTR udf = nullptr, frf = nullptr;
        HRESULT e7hr = env->QueryInterface(IID_ICoreWebView2Environment7, (void**)&e7);
        HRESULT udhr = (e7 && SUCCEEDED(e7hr)) ? e7->get_UserDataFolder(&udf) : E_NOINTERFACE;
        std::wstring uds = take_str(udf);
        ICoreWebView2Environment11* e11 = nullptr;
        HRESULT e11hr = env->QueryInterface(IID_ICoreWebView2Environment11, (void**)&e11);
        HRESULT frhr = (e11 && SUCCEEDED(e11hr)) ? e11->get_FailureReportFolderPath(&frf) : E_NOINTERFACE;
        std::wstring frs = take_str(frf);
        Unknown* nv = new Unknown();
        EventRegistrationToken nvtok = {};
        HRESULT nvadd = env->add_NewBrowserVersionAvailable((ICoreWebView2NewBrowserVersionAvailableEventHandler*)nv, &nvtok);
        HRESULT nvrem = SUCCEEDED(nvadd) ? env->remove_NewBrowserVersionAvailable(nvtok) : E_FAIL;
        nv->Release();
        check(SUCCEEDED(udhr) && !uds.empty() && SUCCEEDED(frhr) && contains(frs, L"Crashpad") &&
              SUCCEEDED(nvadd) && SUCCEEDED(nvrem),
              L"Environment7 UserDataFolder, Environment11 FailureReportFolderPath, version event registration",
              L"udf=" + uds + L" frf=" + frs);
        if (e7) e7->Release();
        if (e11) e11->Release();
    }

    ICoreWebView2Environment8* env8 = nullptr;
    env->QueryInterface(IID_ICoreWebView2Environment8, (void**)&env8);
    ICoreWebView2ProcessInfoCollection* procs = nullptr;
    check(env8 && SUCCEEDED(env8->GetProcessInfos(&procs)) && procs != nullptr, L"GetProcessInfos");
    if (procs) {
        UINT count = 0; procs->get_Count(&count);
        check(count >= 1, L"ProcessInfoCollection count");
        ICoreWebView2ProcessInfo* pi = nullptr;
        if (count && SUCCEEDED(procs->GetValueAtIndex(0, &pi)) && pi) {
            INT32 pid = 0; COREWEBVIEW2_PROCESS_KIND kind = COREWEBVIEW2_PROCESS_KIND_UTILITY;
            check(SUCCEEDED(pi->get_ProcessId(&pid)) && pid > 0, L"ProcessInfo PID");
            check(SUCCEEDED(pi->get_Kind(&kind)) && kind == COREWEBVIEW2_PROCESS_KIND_BROWSER, L"ProcessInfo kind browser");
            pi->Release();
        }
        procs->Release();
    }
    ProcessInfosChanged* pic = new ProcessInfosChanged();
    EventRegistrationToken tok = {};
    check(env8 && SUCCEEDED(env8->add_ProcessInfosChanged(pic, &tok)), L"add_ProcessInfosChanged");
    if (env8) env8->remove_ProcessInfosChanged(tok);

    ProcessExtDone* ped = new ProcessExtDone();
    check(env13 && SUCCEEDED(env13->GetProcessExtendedInfos(ped)), L"GetProcessExtendedInfos call");
    wait_until([&]{ return ped->done; }, 5000);
    check(ped->done && SUCCEEDED(ped->hr) && ped->coll != nullptr, L"GetProcessExtendedInfos callback");
    if (ped->coll) {
        UINT count = 0; ped->coll->get_Count(&count);
        check(count >= 1, L"ProcessExtendedInfoCollection count");
        ICoreWebView2ProcessExtendedInfo* info = nullptr;
        if (count && SUCCEEDED(ped->coll->GetValueAtIndex(0, &info)) && info) {
            ICoreWebView2ProcessInfo* pi = nullptr;
            ICoreWebView2FrameInfoCollection* frames = nullptr;
            check(SUCCEEDED(info->get_ProcessInfo(&pi)) && pi != nullptr, L"ProcessExtendedInfo ProcessInfo");
            check(SUCCEEDED(info->get_AssociatedFrameInfos(&frames)) && frames != nullptr, L"ProcessExtendedInfo FrameInfos");
            if (pi) { INT32 pid = 0; pi->get_ProcessId(&pid); check(pid > 0, L"ProcessExtendedInfo PID"); pi->Release(); }
            if (frames) { ICoreWebView2FrameInfoCollectionIterator* it = nullptr; if (SUCCEEDED(frames->GetIterator(&it)) && it) { BOOL has = TRUE; it->get_HasCurrent(&has); check(has == FALSE, L"FrameInfos empty"); it->Release(); } frames->Release(); }
            info->Release();
        }
        ped->coll->Release();
    }

    // ControllerOptions
    ICoreWebView2Environment10* env10 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment10, (void**)&env10);
    ICoreWebView2ControllerOptions* opts = nullptr;
    check(env10 && SUCCEEDED(env10->CreateCoreWebView2ControllerOptions(&opts)) && opts != nullptr, L"CreateCoreWebView2ControllerOptions");
    if (opts) {
        LPWSTR pn = nullptr; opts->put_ProfileName(L"ExtProfile"); opts->get_ProfileName(&pn);
        check(take_str(pn) == L"ExtProfile", L"ControllerOptions ProfileName");
        opts->put_IsInPrivateModeEnabled(TRUE); BOOL ip = FALSE; opts->get_IsInPrivateModeEnabled(&ip);
        check(ip == TRUE, L"ControllerOptions IsInPrivateModeEnabled");
        opts->put_IsInPrivateModeEnabled(FALSE);  // use a persistent named profile for the main controller
        ICoreWebView2ControllerOptions2* opts2 = nullptr;
        check(SUCCEEDED(opts->QueryInterface(IID_ICoreWebView2ControllerOptions2, (void**)&opts2)) && opts2, L"ControllerOptions QI v2");
        if (opts2) {
            LPWSTR sl = nullptr; opts2->put_ScriptLocale(L"en-US"); opts2->get_ScriptLocale(&sl);
            check(take_str(sl) == L"en-US", L"ControllerOptions2 ScriptLocale");
            opts2->Release();
        }
    }

    // CreateWebResourceRequest
    ICoreWebView2Environment2* env2 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment2, (void**)&env2);
    if (env2) {
        const char* body = "post-body";
        IStream* bodyStream = SHCreateMemStream((const BYTE*)body, (UINT)strlen(body));
        ICoreWebView2WebResourceRequest* req = nullptr;
        hr = env2->CreateWebResourceRequest(L"https://example.test/path", L"POST", bodyStream,
            L"Content-Type: text/plain\r\nX-Test: yes\r\n", &req);
        check(SUCCEEDED(hr) && req != nullptr, L"CreateWebResourceRequest");
        if (req) {
            LPWSTR uri = nullptr, method = nullptr; req->get_Uri(&uri); req->get_Method(&method);
            check(take_str(uri) == L"https://example.test/path" && take_str(method) == L"POST", L"WebResourceRequest uri/method");
            ICoreWebView2HttpRequestHeaders* rh = nullptr; req->get_Headers(&rh);
            if (rh) {
                LPWSTR v = nullptr; check(SUCCEEDED(rh->GetHeader(L"x-test", &v)) && take_str(v) == L"yes", L"WebResourceRequest headers");
                /* rh stays in use below and is released there */
            }
            IStream* content = nullptr; req->get_Content(&content);
            check(content && stream_bytes(content) == body, L"WebResourceRequest content");
            if (content) content->Release();

            // Request setters and request-header SetHeader/RemoveHeader/GetHeaders/iterator
            bool req_setters = false, req_headers_api = false;
            if (rh) {
                rh->SetHeader(L"X-Added", L"one");
                rh->SetHeader(L"X-Added", L"two");
                LPWSTR av = nullptr; bool set_ok = SUCCEEDED(rh->GetHeader(L"x-added", &av)) && take_str(av) == L"two";
                rh->RemoveHeader(L"X-Added");
                BOOL has = TRUE; rh->Contains(L"X-Added", &has);
                bool removed_ok = has == FALSE;
                ICoreWebView2HttpHeadersCollectionIterator* it = nullptr;
                HRESULT ih = rh->GetHeaders(L"X-Test", &it);
                bool iter_ok = SUCCEEDED(ih) && it != nullptr;
                int iter_count = 0;
                if (iter_ok) {
                    BOOL hc = FALSE; it->get_HasCurrentHeader(&hc);
                    while (hc == TRUE) {
                        LPWSTR hn = nullptr, hv = nullptr;
                        if (FAILED(it->GetCurrentHeader(&hn, &hv))) { iter_ok = false; break; }
                        std::wstring ns = take_str(hn), vs = take_str(hv);
                        if (_wcsicmp(ns.c_str(), L"X-Test") == 0) iter_count++;
                        BOOL more = FALSE; it->MoveNext(&more);
                        it->get_HasCurrentHeader(&hc);
                        if (!more && hc) { iter_ok = false; break; }
                    }
                    it->Release();
                }
                ICoreWebView2HttpHeadersCollectionIterator* all = nullptr;
                int all_count = 0;
                if (SUCCEEDED(rh->GetIterator(&all)) && all) {
                    BOOL hc = FALSE; all->get_HasCurrentHeader(&hc);
                    while (hc == TRUE) {
                        LPWSTR hn = nullptr, hv = nullptr;
                        if (FAILED(all->GetCurrentHeader(&hn, &hv))) { all_count = -100; break; }
                        CoTaskMemFree(hn); CoTaskMemFree(hv);
                        all_count++;
                        BOOL more = FALSE; all->MoveNext(&more);
                        all->get_HasCurrentHeader(&hc);
                    }
                    all->Release();
                }
                req_headers_api = set_ok && removed_ok && iter_ok && iter_count == 1 && all_count >= 2;
                rh->Release();
            }
            const char* body2 = "put-body";
            IStream* body2s = SHCreateMemStream((const BYTE*)body2, (UINT)strlen(body2));
            req->put_Uri(L"https://example.test/changed");
            req->put_Method(L"PUT");
            req->put_Content(body2s);
            LPWSTR uri2 = nullptr, method2 = nullptr; req->get_Uri(&uri2); req->get_Method(&method2);
            IStream* content2 = nullptr; req->get_Content(&content2);
            req_setters = take_str(uri2) == L"https://example.test/changed" && take_str(method2) == L"PUT" &&
                          content2 && stream_bytes(content2) == body2;
            if (content2) content2->Release();
            if (body2s) body2s->Release();
            check(req_setters, L"WebResourceRequest put_Uri/put_Method/put_Content");
            check(req_headers_api, L"HttpRequestHeaders SetHeader/RemoveHeader/GetHeaders/iterator GetCurrentHeader/MoveNext");
            req->Release();
        }
        if (bodyStream) bodyStream->Release();

        // WebResourceResponse setters and response headers
        const char* rbody = "resp-body";
        IStream* rstream = SHCreateMemStream((const BYTE*)rbody, (UINT)strlen(rbody));
        ICoreWebView2WebResourceResponse* resp = nullptr;
        hr = env2->CreateWebResourceResponse(rstream, 200, L"OK",
            L"Content-Type: text/plain\r\nX-Resp: a\r\nX-Resp: b\r\n", &resp);
        check(SUCCEEDED(hr) && resp != nullptr, L"CreateWebResourceResponse");
        if (resp) {
            resp->put_StatusCode(201);
            resp->put_ReasonPhrase(L"Created");
            int sc = 0; LPWSTR rp = nullptr; resp->get_StatusCode(&sc); resp->get_ReasonPhrase(&rp);
            const char* rbody2 = "resp-updated";
            IStream* rstream2 = SHCreateMemStream((const BYTE*)rbody2, (UINT)strlen(rbody2));
            resp->put_Content(rstream2);
            IStream* rc = nullptr; resp->get_Content(&rc);
            bool resp_setters = sc == 201 && take_str(rp) == L"Created" && rc && stream_bytes(rc) == rbody2;
            if (rc) rc->Release();
            if (rstream2) rstream2->Release();
            check(resp_setters, L"WebResourceResponse put_StatusCode/put_ReasonPhrase/put_Content");

            ICoreWebView2HttpResponseHeaders* resh = nullptr; resp->get_Headers(&resh);
            bool resp_headers_ok = false;
            if (resh) {
                resh->AppendHeader(L"X-Added", L"c");
                LPWSTR hv = nullptr;
                bool appended = SUCCEEDED(resh->GetHeader(L"X-Added", &hv)) && take_str(hv) == L"c";
                ICoreWebView2HttpHeadersCollectionIterator* rit = nullptr;
                int multi = 0, total = 0;
                if (SUCCEEDED(resh->GetHeaders(L"X-Resp", &rit)) && rit) {
                    BOOL hc = FALSE; rit->get_HasCurrentHeader(&hc);
                    while (hc == TRUE) {
                        LPWSTR hn = nullptr, v = nullptr;
                        if (FAILED(rit->GetCurrentHeader(&hn, &v))) { multi = -100; break; }
                        CoTaskMemFree(hn); CoTaskMemFree(v);
                        multi++;
                        BOOL more = FALSE; rit->MoveNext(&more);
                        rit->get_HasCurrentHeader(&hc);
                    }
                    rit->Release();
                }
                ICoreWebView2HttpHeadersCollectionIterator* rall = nullptr;
                if (SUCCEEDED(resh->GetIterator(&rall)) && rall) {
                    BOOL hc = FALSE; rall->get_HasCurrentHeader(&hc);
                    while (hc == TRUE) {
                        LPWSTR hn = nullptr, v = nullptr;
                        if (FAILED(rall->GetCurrentHeader(&hn, &v))) { total = -100; break; }
                        CoTaskMemFree(hn); CoTaskMemFree(v);
                        total++;
                        BOOL more = FALSE; rall->MoveNext(&more);
                        rall->get_HasCurrentHeader(&hc);
                    }
                    rall->Release();
                }
                resp_headers_ok = appended && multi == 2 && total >= 4;
                resh->Release();
            }
            check(resp_headers_ok, L"HttpResponseHeaders AppendHeader/GetHeaders/iterator");
            resp->Release();
        }
        if (rstream) rstream->Release();
        env2->Release();
    }

    // PointerInfo
    ICoreWebView2Environment3* env3 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment3, (void**)&env3);
    if (env3) {
        ICoreWebView2PointerInfo* pinfo = nullptr;
        check(SUCCEEDED(env3->CreateCoreWebView2PointerInfo(&pinfo)) && pinfo, L"CreateCoreWebView2PointerInfo");
        if (pinfo) {
            POINT loc = {0, 0}, loc2 = {123, 456};
            pinfo->put_PixelLocation(loc2); pinfo->get_PixelLocation(&loc);
            DWORD kind = 1; pinfo->put_PointerKind(kind); DWORD k2 = 0; pinfo->get_PointerKind(&k2);
            check(loc.x == 123 && loc.y == 456 && k2 == 1, L"PointerInfo get/put");

            bool pok = true;
            pinfo->put_PointerId(42); UINT32 u32 = 0; pok = SUCCEEDED(pinfo->get_PointerId(&u32)) && u32 == 42 && pok;
            pinfo->put_FrameId(7); u32 = 0; pok = SUCCEEDED(pinfo->get_FrameId(&u32)) && u32 == 7 && pok;
            pinfo->put_PointerFlags(0x10001); u32 = 0; pok = SUCCEEDED(pinfo->get_PointerFlags(&u32)) && u32 == 0x10001 && pok;
            RECT r1 = {1, 2, 30, 40}, r2 = {0, 0, 0, 0};
            pinfo->put_PointerDeviceRect(r1); pok = SUCCEEDED(pinfo->get_PointerDeviceRect(&r2)) && r2.left == 1 && r2.top == 2 && r2.right == 30 && r2.bottom == 40 && pok;
            RECT dr1 = {5, 6, 70, 80}; r2 = {0,0,0,0};
            pinfo->put_DisplayRect(dr1); pok = SUCCEEDED(pinfo->get_DisplayRect(&r2)) && r2.left == 5 && r2.top == 6 && r2.right == 70 && r2.bottom == 80 && pok;
            POINT p1 = {11, 12}, p2 = {0, 0};
            pinfo->put_HimetricLocation(p1); pok = SUCCEEDED(pinfo->get_HimetricLocation(&p2)) && p2.x == 11 && p2.y == 12 && pok;
            POINT p3 = {21, 22}; p2 = {0, 0};
            pinfo->put_PixelLocationRaw(p3); pok = SUCCEEDED(pinfo->get_PixelLocationRaw(&p2)) && p2.x == 21 && p2.y == 22 && pok;
            POINT p4 = {31, 32}; p2 = {0, 0};
            pinfo->put_HimetricLocationRaw(p4); pok = SUCCEEDED(pinfo->get_HimetricLocationRaw(&p2)) && p2.x == 31 && p2.y == 32 && pok;
            pinfo->put_Time(123456); DWORD dw = 0; pok = SUCCEEDED(pinfo->get_Time(&dw)) && dw == 123456 && pok;
            pinfo->put_HistoryCount(9); u32 = 0; pok = SUCCEEDED(pinfo->get_HistoryCount(&u32)) && u32 == 9 && pok;
            pinfo->put_InputData(77); INT32 i32 = 0; pok = SUCCEEDED(pinfo->get_InputData(&i32)) && i32 == 77 && pok;
            pinfo->put_KeyStates(0x55); dw = 0; pok = SUCCEEDED(pinfo->get_KeyStates(&dw)) && dw == 0x55 && pok;
            pinfo->put_PerformanceCount(9876543210ULL); UINT64 u64 = 0; pok = SUCCEEDED(pinfo->get_PerformanceCount(&u64)) && u64 == 9876543210ULL && pok;
            pinfo->put_ButtonChangeKind(3); i32 = 0; pok = SUCCEEDED(pinfo->get_ButtonChangeKind(&i32)) && i32 == 3 && pok;
            pinfo->put_PenFlags(0x1); u32 = 0; pok = SUCCEEDED(pinfo->get_PenFlags(&u32)) && u32 == 0x1 && pok;
            pinfo->put_PenMask(0x3); u32 = 0; pok = SUCCEEDED(pinfo->get_PenMask(&u32)) && u32 == 0x3 && pok;
            pinfo->put_PenPressure(512); u32 = 0; pok = SUCCEEDED(pinfo->get_PenPressure(&u32)) && u32 == 512 && pok;
            pinfo->put_PenRotation(45); u32 = 0; pok = SUCCEEDED(pinfo->get_PenRotation(&u32)) && u32 == 45 && pok;
            pinfo->put_PenTiltX(-15); i32 = 0; pok = SUCCEEDED(pinfo->get_PenTiltX(&i32)) && i32 == -15 && pok;
            pinfo->put_PenTiltY(25); i32 = 0; pok = SUCCEEDED(pinfo->get_PenTiltY(&i32)) && i32 == 25 && pok;
            pinfo->put_TouchFlags(0x4); u32 = 0; pok = SUCCEEDED(pinfo->get_TouchFlags(&u32)) && u32 == 0x4 && pok;
            pinfo->put_TouchMask(0x6); u32 = 0; pok = SUCCEEDED(pinfo->get_TouchMask(&u32)) && u32 == 0x6 && pok;
            RECT tc1 = {7, 8, 17, 18}; r2 = {0,0,0,0};
            pinfo->put_TouchContact(tc1); pok = SUCCEEDED(pinfo->get_TouchContact(&r2)) && r2.left == 7 && r2.top == 8 && r2.right == 17 && r2.bottom == 18 && pok;
            RECT tcr1 = {9, 10, 19, 20}; r2 = {0,0,0,0};
            pinfo->put_TouchContactRaw(tcr1); pok = SUCCEEDED(pinfo->get_TouchContactRaw(&r2)) && r2.left == 9 && r2.top == 10 && r2.right == 19 && r2.bottom == 20 && pok;
            pinfo->put_TouchOrientation(90); u32 = 0; pok = SUCCEEDED(pinfo->get_TouchOrientation(&u32)) && u32 == 90 && pok;
            pinfo->put_TouchPressure(256); u32 = 0; pok = SUCCEEDED(pinfo->get_TouchPressure(&u32)) && u32 == 256 && pok;
            check(pok, L"PointerInfo all get/put accessors");
            pinfo->Release();
        }
        env3->Release();
    }

    // PrintSettings
    ICoreWebView2Environment6* env6 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment6, (void**)&env6);
    if (env6) {
        ICoreWebView2PrintSettings* ps = nullptr;
        check(SUCCEEDED(env6->CreatePrintSettings(&ps)) && ps != nullptr, L"CreatePrintSettings");
        if (ps) {
            COREWEBVIEW2_PRINT_ORIENTATION ori = COREWEBVIEW2_PRINT_ORIENTATION_LANDSCAPE;
            ps->get_Orientation(&ori); check(ori == COREWEBVIEW2_PRINT_ORIENTATION_PORTRAIT, L"PrintSettings default orientation");
            ps->put_ScaleFactor(1.5); double scale = 0; ps->get_ScaleFactor(&scale); check(scale == 1.5, L"PrintSettings ScaleFactor");
            ps->put_HeaderTitle(L"My Header"); LPWSTR ht = nullptr; ps->get_HeaderTitle(&ht);
            check(take_str(ht) == L"My Header", L"PrintSettings HeaderTitle");
            bool ps_ok = true;
            double d = 0;
            ps->put_PageWidth(9.25); ps_ok = SUCCEEDED(ps->get_PageWidth(&d)) && d == 9.25 && ps_ok;
            ps->put_PageHeight(10.5); ps_ok = SUCCEEDED(ps->get_PageHeight(&d)) && d == 10.5 && ps_ok;
            ps->put_MarginTop(0.25); ps_ok = SUCCEEDED(ps->get_MarginTop(&d)) && d == 0.25 && ps_ok;
            ps->put_MarginBottom(0.5); ps_ok = SUCCEEDED(ps->get_MarginBottom(&d)) && d == 0.5 && ps_ok;
            ps->put_MarginLeft(0.75); ps_ok = SUCCEEDED(ps->get_MarginLeft(&d)) && d == 0.75 && ps_ok;
            ps->put_MarginRight(1.25); ps_ok = SUCCEEDED(ps->get_MarginRight(&d)) && d == 1.25 && ps_ok;
            BOOL pb = FALSE;
            ps->put_ShouldPrintBackgrounds(TRUE); ps_ok = SUCCEEDED(ps->get_ShouldPrintBackgrounds(&pb)) && pb == TRUE && ps_ok;
            ps->put_ShouldPrintSelectionOnly(TRUE); ps_ok = SUCCEEDED(ps->get_ShouldPrintSelectionOnly(&pb)) && pb == TRUE && ps_ok;
            ps->put_ShouldPrintHeaderAndFooter(TRUE); ps_ok = SUCCEEDED(ps->get_ShouldPrintHeaderAndFooter(&pb)) && pb == TRUE && ps_ok;
            ps->put_FooterUri(L"https://footer.test"); LPWSTR fu = nullptr;
            ps_ok = SUCCEEDED(ps->get_FooterUri(&fu)) && take_str(fu) == L"https://footer.test" && ps_ok;
            ps->put_Orientation(COREWEBVIEW2_PRINT_ORIENTATION_LANDSCAPE);
            COREWEBVIEW2_PRINT_ORIENTATION ori2 = COREWEBVIEW2_PRINT_ORIENTATION_PORTRAIT;
            ps_ok = SUCCEEDED(ps->get_Orientation(&ori2)) && ori2 == COREWEBVIEW2_PRINT_ORIENTATION_LANDSCAPE && ps_ok;
            check(ps_ok, L"PrintSettings width/height/margins/flags/FooterUri/Orientation accessors");
            ICoreWebView2PrintSettings2* ps2 = nullptr;
            check(SUCCEEDED(ps->QueryInterface(IID_ICoreWebView2PrintSettings2, (void**)&ps2)) && ps2, L"PrintSettings QI v2");
            if (ps2) {
                ps2->put_PageRanges(L"1-2"); LPWSTR pr = nullptr; ps2->get_PageRanges(&pr);
                check(take_str(pr) == L"1-2", L"PrintSettings2 PageRanges");
                ps2->put_PrinterName(L"TestPrinter"); LPWSTR pnm = nullptr; ps2->get_PrinterName(&pnm);
                check(take_str(pnm) == L"TestPrinter", L"PrintSettings2 PrinterName");
                bool ps2_ok = true;
                COREWEBVIEW2_PRINT_COLLATION col = COREWEBVIEW2_PRINT_COLLATION_DEFAULT;
                ps2->put_Collation(COREWEBVIEW2_PRINT_COLLATION_COLLATED);
                ps2_ok = SUCCEEDED(ps2->get_Collation(&col)) && col == COREWEBVIEW2_PRINT_COLLATION_COLLATED && ps2_ok;
                COREWEBVIEW2_PRINT_COLOR_MODE cmode = COREWEBVIEW2_PRINT_COLOR_MODE_DEFAULT;
                ps2->put_ColorMode(COREWEBVIEW2_PRINT_COLOR_MODE_GRAYSCALE);
                ps2_ok = SUCCEEDED(ps2->get_ColorMode(&cmode)) && cmode == COREWEBVIEW2_PRINT_COLOR_MODE_GRAYSCALE && ps2_ok;
                INT32 copies = 0;
                ps2->put_Copies(3); ps2_ok = SUCCEEDED(ps2->get_Copies(&copies)) && copies == 3 && ps2_ok;
                COREWEBVIEW2_PRINT_DUPLEX dup = COREWEBVIEW2_PRINT_DUPLEX_DEFAULT;
                ps2->put_Duplex(COREWEBVIEW2_PRINT_DUPLEX_TWO_SIDED_LONG_EDGE);
                ps2_ok = SUCCEEDED(ps2->get_Duplex(&dup)) && dup == COREWEBVIEW2_PRINT_DUPLEX_TWO_SIDED_LONG_EDGE && ps2_ok;
                COREWEBVIEW2_PRINT_MEDIA_SIZE ms = COREWEBVIEW2_PRINT_MEDIA_SIZE_DEFAULT;
                ps2->put_MediaSize(COREWEBVIEW2_PRINT_MEDIA_SIZE_CUSTOM);
                ps2_ok = SUCCEEDED(ps2->get_MediaSize(&ms)) && ms == COREWEBVIEW2_PRINT_MEDIA_SIZE_CUSTOM && ps2_ok;
                INT32 pps = 0;
                ps2->put_PagesPerSide(2); ps2_ok = SUCCEEDED(ps2->get_PagesPerSide(&pps)) && pps == 2 && ps2_ok;
                check(ps2_ok, L"PrintSettings2 Collation/ColorMode/Copies/Duplex/MediaSize/PagesPerSide");
                ps2->Release();
            }
            ps->Release();
        }
        env6->Release();
    }

    // SharedBuffer
    ICoreWebView2Environment12* env12 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment12, (void**)&env12);
    if (env12) {
        ICoreWebView2SharedBuffer* sb = nullptr;
        hr = env12->CreateSharedBuffer(4096, &sb);
        check(SUCCEEDED(hr) && sb, L"CreateSharedBuffer");
        if (sb) {
            UINT64 sz = 0; sb->get_Size(&sz); check(sz == 4096, L"SharedBuffer Size");
            BYTE* buf = nullptr; sb->get_Buffer(&buf); check(buf != nullptr, L"SharedBuffer Buffer");
            HANDLE h = nullptr; sb->get_FileMappingHandle(&h); check(h != nullptr, L"SharedBuffer FileMappingHandle");
            if (buf) memcpy(buf, "shared-data", 11);
            IStream* st = nullptr; hr = sb->OpenStream(&st);
            check(SUCCEEDED(hr) && st != nullptr, L"SharedBuffer OpenStream");
            if (st) {
                std::string data = stream_bytes(st);
                check(data.size() >= 11 && data.compare(0, 11, "shared-data") == 0, L"SharedBuffer stream read");
                ULONG w = 0; st->Seek({0,0}, STREAM_SEEK_SET, nullptr); st->Write("XYZ", 3, &w);
                check(buf && memcmp(buf, "XYZ", 3) == 0, L"SharedBuffer stream write");
                st->Release();
            }
            sb->Close(); sb->Release();
        }
        env12->Release();
    }

    // ---- Context menu items/collections (Environment9) ----
    {
        ICoreWebView2Environment9* env9 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment9, (void**)&env9);
        check(env9 != nullptr, L"Environment QI v9");
        if (env9) {
            const char* iconBytes = "PNG-ICON-BYTES";
            IStream* iconStream = SHCreateMemStream((const BYTE*)iconBytes, (UINT)strlen(iconBytes));
            ICoreWebView2ContextMenuItem* item = nullptr;
            hr = env9->CreateContextMenuItem(L"My Item", iconStream, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, &item);
            if (iconStream) iconStream->Release();
            check(SUCCEEDED(hr) && item != nullptr, L"CreateContextMenuItem");
            ICoreWebView2ContextMenuItem* item2 = nullptr;
            env9->CreateContextMenuItem(L"Child Item", nullptr, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_CHECK_BOX, &item2);
            if (item) {
                LPWSTR label = nullptr; item->get_Label(&label);
                INT32 cid = 0; item->get_CommandId(&cid);
                COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND kind = COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_SEPARATOR;
                item->get_Kind(&kind);
                BOOL en = FALSE; item->get_IsEnabled(&en);
                check(take_str(label) == L"My Item" && cid > 0 && kind == COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND && en == TRUE,
                      L"ContextMenuItem properties");
                IStream* gotIcon = nullptr;
                HRESULT ghir = item->get_Icon(&gotIcon);
                bool iconOk = SUCCEEDED(ghir) && gotIcon && stream_bytes(gotIcon) == "PNG-ICON-BYTES";
                if (gotIcon) gotIcon->Release();
                LPWSTR skd = nullptr; HRESULT skhr = item->get_ShortcutKeyDescription(&skd);
                bool skOk = SUCCEEDED(skhr) && skd != nullptr && take_str(skd) == L"";
                check(iconOk && skOk, L"ContextMenuItem Icon and ShortcutKeyDescription");
                item->put_IsEnabled(FALSE); item->get_IsEnabled(&en);
                item->put_IsChecked(TRUE); BOOL chk = FALSE; item->get_IsChecked(&chk);
                check(en == FALSE && chk == TRUE, L"ContextMenuItem enabled/checked");
                ICoreWebView2ContextMenuItemCollection* coll = nullptr;
                check(SUCCEEDED(item->get_Children(&coll)) && coll, L"ContextMenuItem Children");
                if (coll) {
                    UINT32 n = 99; coll->get_Count(&n);
                    check(n == 0, L"ContextMenuItemCollection initially empty");
                    if (item2) {
                        check(SUCCEEDED(coll->InsertValueAtIndex(0, item2)), L"ContextMenuItemCollection InsertValueAtIndex");
                        coll->get_Count(&n);
                        ICoreWebView2ContextMenuItem* got = nullptr;
                        coll->GetValueAtIndex(0, &got);
                        LPWSTR gl = nullptr; if (got) { got->get_Label(&gl); got->Release(); }
                        check(n == 1 && take_str(gl) == L"Child Item", L"ContextMenuItemCollection GetValueAtIndex");
                        check(SUCCEEDED(coll->RemoveValueAtIndex(0)), L"ContextMenuItemCollection RemoveValueAtIndex");
                        coll->get_Count(&n); check(n == 0, L"ContextMenuItemCollection empty after remove");
                    }
                    coll->Release();
                }
                item->Release();
            }
            if (item2) item2->Release();
            env9->Release();
        }
    }

    // ---- controller/webview ----
    CtrlDone* cd = new CtrlDone();
    hr = env10->CreateCoreWebView2ControllerWithOptions(hwnd, opts, cd);
    check(SUCCEEDED(hr), L"CreateCoreWebView2ControllerWithOptions call");
    wait_until([&]{ return cd->done; }, 30000);
    check(cd->done && SUCCEEDED(cd->hr) && cd->ctrl != nullptr, L"CreateCoreWebView2ControllerWithOptions callback");
    ICoreWebView2Controller* ctrl = cd->ctrl;
    if (!ctrl) { wprintf(L"TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures); return 1; }
    // not the bounds it starts with, which are empty when the window is minimized for a moment
    check(SUCCEEDED(ctrl->put_Bounds(client_area(hwnd))), L"put_Bounds to the client area");
    ICoreWebView2* wv = nullptr;
    check(SUCCEEDED(ctrl->get_CoreWebView2(&wv)) && wv != nullptr, L"get_CoreWebView2");
    ICoreWebView2_22* wv22 = nullptr; wv->QueryInterface(IID_ICoreWebView2_22, (void**)&wv22);
    check(wv22 != nullptr, L"WebView QI v22");

    UINT32 browser_pid = 0; wv->get_BrowserProcessId(&browser_pid);
    check(browser_pid > 0, L"BrowserProcessId");

    // ---- Settings getters/setters across Settings..Settings8 ----
    {
        ICoreWebView2Settings* st = nullptr;
        HRESULT sthr = wv->get_Settings(&st);
        check(SUCCEEDED(sthr) && st != nullptr, L"get_Settings");
        if (st) {
            bool s_ok = true;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_IsScriptEnabled(v); },
                                          [&](BOOL v){ return st->put_IsScriptEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_IsWebMessageEnabled(v); },
                                          [&](BOOL v){ return st->put_IsWebMessageEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_AreDefaultScriptDialogsEnabled(v); },
                                          [&](BOOL v){ return st->put_AreDefaultScriptDialogsEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_IsStatusBarEnabled(v); },
                                          [&](BOOL v){ return st->put_IsStatusBarEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_AreDevToolsEnabled(v); },
                                          [&](BOOL v){ return st->put_AreDevToolsEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_AreDefaultContextMenusEnabled(v); },
                                          [&](BOOL v){ return st->put_AreDefaultContextMenusEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_AreHostObjectsAllowed(v); },
                                          [&](BOOL v){ return st->put_AreHostObjectsAllowed(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_IsZoomControlEnabled(v); },
                                          [&](BOOL v){ return st->put_IsZoomControlEnabled(v); }) && s_ok;
            s_ok = bool_setting_roundtrip([&](BOOL* v){ return st->get_IsBuiltInErrorPageEnabled(v); },
                                          [&](BOOL v){ return st->put_IsBuiltInErrorPageEnabled(v); }) && s_ok;
            check(s_ok, L"Settings boolean get/put round-trips");

            ICoreWebView2Settings3* s3 = nullptr;
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings3, (void**)&s3)) && s3) {
                bool ok3 = bool_setting_roundtrip([&](BOOL* v){ return s3->get_AreBrowserAcceleratorKeysEnabled(v); },
                                                  [&](BOOL v){ return s3->put_AreBrowserAcceleratorKeysEnabled(v); });
                check(ok3, L"Settings3 AreBrowserAcceleratorKeysEnabled get/put");
                s3->Release();
            } else check(false, L"Settings3 QI");
            ICoreWebView2Settings5* s5 = nullptr;
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings5, (void**)&s5)) && s5) {
                bool ok5 = bool_setting_roundtrip([&](BOOL* v){ return s5->get_IsPinchZoomEnabled(v); },
                                                  [&](BOOL v){ return s5->put_IsPinchZoomEnabled(v); });
                check(ok5, L"Settings5 IsPinchZoomEnabled get/put");
                s5->Release();
            } else check(false, L"Settings5 QI");
            ICoreWebView2Settings6* s6 = nullptr;
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings6, (void**)&s6)) && s6) {
                bool ok6 = bool_setting_roundtrip([&](BOOL* v){ return s6->get_IsSwipeNavigationEnabled(v); },
                                                  [&](BOOL v){ return s6->put_IsSwipeNavigationEnabled(v); });
                check(ok6, L"Settings6 IsSwipeNavigationEnabled get/put");
                s6->Release();
            } else check(false, L"Settings6 QI");
            ICoreWebView2Settings7* s7 = nullptr;
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings7, (void**)&s7)) && s7) {
                COREWEBVIEW2_PDF_TOOLBAR_ITEMS items = COREWEBVIEW2_PDF_TOOLBAR_ITEMS_NONE;
                HRESULT g7 = s7->get_HiddenPdfToolbarItems(&items);
                COREWEBVIEW2_PDF_TOOLBAR_ITEMS setitems = (COREWEBVIEW2_PDF_TOOLBAR_ITEMS)(
                    COREWEBVIEW2_PDF_TOOLBAR_ITEMS_PRINT | COREWEBVIEW2_PDF_TOOLBAR_ITEMS_SAVE);
                HRESULT p7 = s7->put_HiddenPdfToolbarItems(setitems);
                COREWEBVIEW2_PDF_TOOLBAR_ITEMS got7 = COREWEBVIEW2_PDF_TOOLBAR_ITEMS_NONE;
                HRESULT g7b = s7->get_HiddenPdfToolbarItems(&got7);
                s7->put_HiddenPdfToolbarItems(COREWEBVIEW2_PDF_TOOLBAR_ITEMS_NONE);
                check(SUCCEEDED(g7) && SUCCEEDED(p7) && SUCCEEDED(g7b) && got7 == setitems,
                      L"Settings7 HiddenPdfToolbarItems get/put");
                s7->Release();
            } else check(false, L"Settings7 QI");
            ICoreWebView2Settings8* s8 = nullptr;
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings8, (void**)&s8)) && s8) {
                bool ok8 = bool_setting_roundtrip([&](BOOL* v){ return s8->get_IsReputationCheckingRequired(v); },
                                                  [&](BOOL v){ return s8->put_IsReputationCheckingRequired(v); });
                check(ok8, L"Settings8 IsReputationCheckingRequired get/put");
                s8->Release();
            } else check(false, L"Settings8 QI");
            st->Release();
        }
    }

    // event handlers
    NavStartingArgsCheck* navh = new NavStartingArgsCheck(); wv->add_NavigationStarting(navh, &tok);
    WebMessageArgsCheck* wmh = new WebMessageArgsCheck(); wv->add_WebMessageReceived(wmh, &tok);
    NewWindowArgsCheck* nwh = new NewWindowArgsCheck(); wv->add_NewWindowRequested(nwh, &tok);
    EvMuted* mutedEv = new EvMuted();
    EventRegistrationToken mutedTok = {}, audioTok = {}, dlTok = {}, favTok = {}, statusTok = {};
    if (wv22) wv22->add_IsMutedChanged(mutedEv, &mutedTok);
    EvAudio* audioEv = new EvAudio();
    if (wv22) wv22->add_IsDocumentPlayingAudioChanged(audioEv, &audioTok);
    EvDialog* dlEv = new EvDialog();
    if (wv22) wv22->add_IsDefaultDownloadDialogOpenChanged(dlEv, &dlTok);
    EvFavicon* favEv = new EvFavicon();
    if (wv22) wv22->add_FaviconChanged(favEv, &favTok);
    EvStatus* statusEv = new EvStatus();
    if (wv22) wv22->add_StatusBarTextChanged(statusEv, &statusTok);

    // Navigate to initial HTML
    const wchar_t* html = L"<!doctype html><html><head><title>EXT_PAGE</title><link rel='icon' href='data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAFgwJ/lK3J5wAAAABJRU5ErkJggg=='></head>"
        L"<body style='background:#fff'><div id='content'>ext</div><a href='https://example.test/'>link</a></body></html>";
    check(SUCCEEDED(wv->NavigateToString(html)), L"NavigateToString extended");
    // Wait for title
    bool page_loaded = false;
    {
        LPWSTR t = nullptr;
        wait_until([&]{
            LPWSTR tmp = nullptr; wv->get_DocumentTitle(&tmp);
            bool ok = tmp && wcscmp(tmp, L"EXT_PAGE") == 0;
            if (tmp) CoTaskMemFree(tmp);
            return ok;
        }, 20000);
        wv->get_DocumentTitle(&t); page_loaded = t && wcscmp(t, L"EXT_PAGE") == 0; if (t) CoTaskMemFree(t);
    }
    check(page_loaded, L"Extended page title loaded");
    check(navh->count >= 1 && navh->v2 && navh->v3 && navh->headers && navh->ancOk && navh->kindOk,
          L"NavigationStarting args v2/v3");
    check(navh->cancelApiOk && navh->lastNavId > 0 && navh->lastRedirected == false && !navh->kinds.empty() &&
          navh->kinds.back() == COREWEBVIEW2_NAVIGATION_KIND_NEW_DOCUMENT,
          L"NavigationStarting Cancel/IsRedirected/NavigationId metadata");

    // ---- Controller surface: visibility, bounds, zoom, background, scale, parent, events ----
    {
        auto eval_js = [&](const wchar_t* js) -> std::wstring {
            ScriptResultDone* sd = new ScriptResultDone();
            wv22->ExecuteScriptWithResult(js, sd);
            wait_until([&]{ return sd->done; }, 5000);
            std::wstring out = (sd->done && sd->succeeded) ? sd->json : L"";
            sd->Release();
            return out;
        };
        BOOL vis = FALSE;
        HRESULT vhr = ctrl->get_IsVisible(&vis);
        ctrl->put_IsVisible(FALSE); BOOL vis2 = TRUE; ctrl->get_IsVisible(&vis2);
        ctrl->put_IsVisible(TRUE); BOOL vis3 = FALSE; ctrl->get_IsVisible(&vis3);
        check(SUCCEEDED(vhr) && vis == TRUE && vis2 == FALSE && vis3 == TRUE,
              L"Controller IsVisible get/put");

        RECT orig_bounds = {0, 0, 0, 0};
        ctrl->get_Bounds(&orig_bounds);
        // 1.5 at 150 %. This program is not DPI aware: a unit of the page is one of its pixels at any
        // scale. Where the scale is not a whole number Chromium rounds the page up to whole units.
        page_ratio = _wtof(eval_js(L"window.devicePixelRatio").c_str());
        if (page_ratio < 0.1) page_ratio = 1;
        const int rounding = page_ratio == floor(page_ratio) ? 0 : 1;
        RECT new_bounds = {50, 60, 650, 460};
        ctrl->put_Bounds(new_bounds);
        RECT got_bounds = {0, 0, 0, 0};
        ctrl->get_Bounds(&got_bounds);
        std::wstring viewport;
        bool bounds_resize_ok = false;
        for (int attempt = 0; attempt < 60; attempt++) {
            viewport = eval_js(L"String(window.innerWidth) + 'x' + String(window.innerHeight)");
            int vw = 0, vh = 0;
            if (swscanf(viewport.c_str() + (viewport[0] == L'"'), L"%dx%d", &vw, &vh) == 2 &&
                vw >= 600 && vw <= 600 + rounding && vh >= 400 && vh <= 400 + rounding) { bounds_resize_ok = true; break; }
            pump_ms(50);
        }
        check(got_bounds.left == 50 && got_bounds.top == 60 && got_bounds.right == 650 &&
              got_bounds.bottom == 460 && bounds_resize_ok,
              L"Controller Bounds get/put resizes page viewport", viewport);

        EvZoom zh;
        EventRegistrationToken ztok = {};
        HRESULT zreg = ctrl->add_ZoomFactorChanged(&zh, &ztok);
        double z0 = 0, z1 = 0;
        ctrl->get_ZoomFactor(&z0);
        ctrl->put_ZoomFactor(1.5);
        ctrl->get_ZoomFactor(&z1);
        std::wstring zoom_view;
        bool zoom_page_ok = false;
        for (int attempt = 0; attempt < 60; attempt++) {
            zoom_view = eval_js(L"String(window.devicePixelRatio) + '|' + String(window.innerWidth) + 'x' + String(window.innerHeight)");
            double ratio = 0;
            int zw = 0;
            if (swscanf(zoom_view.c_str() + (zoom_view[0] == L'"'), L"%lf|%dx", &ratio, &zw) == 2 &&
                fabs(ratio - 1.5 * page_ratio) < 0.01 && zw >= 400 && zw <= 400 + rounding) { zoom_page_ok = true; break; }
            pump_ms(50);
        }
        check(zreg == S_OK && zh.count == 0 && z0 == 1.0 && z1 == 1.5 && zoom_page_ok,
              L"Controller ZoomFactor put/get and page zoom, without an event", zoom_view);
        if (zreg == S_OK) ctrl->remove_ZoomFactorChanged(ztok);

        HRESULT sbz = ctrl->SetBoundsAndZoomFactor(orig_bounds, 1.0);
        RECT restored = {0, 0, 0, 0}; double z2 = 0;
        ctrl->get_Bounds(&restored); ctrl->get_ZoomFactor(&z2);
        check(SUCCEEDED(sbz) && restored.left == orig_bounds.left && restored.top == orig_bounds.top &&
              restored.right == orig_bounds.right && restored.bottom == orig_bounds.bottom && z2 == 1.0,
              L"Controller SetBoundsAndZoomFactor restores bounds/zoom");

        ICoreWebView2Controller2* c2 = nullptr;
        if (SUCCEEDED(ctrl->QueryInterface(IID_ICoreWebView2Controller2, (void**)&c2)) && c2) {
            COREWEBVIEW2_COLOR bg = {255, 255, 0, 0};
            COREWEBVIEW2_COLOR bg2 = {0, 0, 0, 0};
            HRESULT bhr = c2->put_DefaultBackgroundColor(bg);
            c2->get_DefaultBackgroundColor(&bg2);
            bool bg_logged = false;
            for (int attempt = 0; attempt < 30; attempt++) {
                std::string hl = read_host_log_env();
                if (hl.find("set_background view=1 argb=ffff0000") != std::string::npos) { bg_logged = true; break; }
                pump_ms(50);
            }
            COREWEBVIEW2_COLOR white = {255, 255, 255, 255};
            c2->put_DefaultBackgroundColor(white);
            check(SUCCEEDED(bhr) && bg2.A == 255 && bg2.R == 255 && bg2.G == 0 && bg2.B == 0 && bg_logged,
                  L"Controller DefaultBackgroundColor get/put and host CDP override");
            c2->Release();
        }

        ICoreWebView2Controller3* c3 = nullptr;
        if (SUCCEEDED(ctrl->QueryInterface(IID_ICoreWebView2Controller3, (void**)&c3)) && c3) {
            EvRaster re;
            EventRegistrationToken rtok = {};
            HRESULT rreg = c3->add_RasterizationScaleChanged(&re, &rtok);
            double rs0 = 0, rs1 = 0;
            c3->get_RasterizationScale(&rs0);
            c3->put_RasterizationScale(1.5);
            c3->get_RasterizationScale(&rs1);
            // the monitor's counts again after that
            const int in_call = re.count;
            double rs2 = 0;
            wait_until([&]{ return re.count >= 1; }, 3000);
            c3->get_RasterizationScale(&rs2);
            c3->put_ShouldDetectMonitorScaleChanges(FALSE);
            BOOL detect = TRUE; c3->get_ShouldDetectMonitorScaleChanges(&detect);
            c3->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
            COREWEBVIEW2_BOUNDS_MODE bm = COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS;
            c3->get_BoundsMode(&bm);
            check(rreg == S_OK && !in_call && re.count == 1 && rs0 == 1.0 && rs1 == 1.5 && rs2 == 1.0 &&
                  detect == FALSE && bm == COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS,
                  L"Controller3 RasterizationScale/BoundsMode/ScaleChanges");
            if (rreg == S_OK) c3->remove_RasterizationScaleChanged(rtok);
            c3->Release();
        }

        ICoreWebView2Controller4* c4 = nullptr;
        if (SUCCEEDED(ctrl->QueryInterface(IID_ICoreWebView2Controller4, (void**)&c4)) && c4) {
            BOOL drop = TRUE;
            c4->put_AllowExternalDrop(FALSE);
            c4->get_AllowExternalDrop(&drop);
            check(drop == FALSE, L"Controller4 AllowExternalDrop get/put");
            c4->put_AllowExternalDrop(TRUE);
            c4->Release();
        }

        HWND pwnd = nullptr;
        ctrl->get_ParentWindow(&pwnd);
        HRESULT pput = ctrl->put_ParentWindow(hwnd);
        HRESULT pnotify = ctrl->NotifyParentWindowPositionChanged();
        EvMoveFocus mf;
        EventRegistrationToken mftok = {};
        HRESULT mfreg = ctrl->add_MoveFocusRequested(&mf, &mftok);
        EvAccel ak;
        EventRegistrationToken aktok = {};
        HRESULT akreg = ctrl->add_AcceleratorKeyPressed(&ak, &aktok);
        HRESULT mfrc = ctrl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        pump_ms(100);
        if (mfreg == S_OK) ctrl->remove_MoveFocusRequested(mftok);
        if (akreg == S_OK) ctrl->remove_AcceleratorKeyPressed(aktok);
        check(pwnd == hwnd && SUCCEEDED(pput) && SUCCEEDED(pnotify) &&
              mfreg == S_OK && akreg == S_OK && SUCCEEDED(mfrc),
              L"Controller ParentWindow/MoveFocus/event registration");
    }

    // Settings2::UserAgent applied to page navigator/requests, and reset to default.
    {
        ICoreWebView2Settings* st = nullptr;
        ICoreWebView2Settings2* st2 = nullptr;
        if (SUCCEEDED(wv->get_Settings(&st)) && st) {
            if (SUCCEEDED(st->QueryInterface(IID_ICoreWebView2Settings2, (void**)&st2)) && st2) {
                check(SUCCEEDED(st2->put_UserAgent(L"WineWV2-Replica/1.0")), L"Settings2 put_UserAgent");
                LPWSTR ua = nullptr; st2->get_UserAgent(&ua);
                check(take_str(ua) == L"WineWV2-Replica/1.0", L"Settings2 get_UserAgent");
                pump_ms(400);
                ScriptResultDone* uaSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(L"navigator.userAgent", uaSd);
                wait_until([&]{ return uaSd->done; }, 5000);
                check(uaSd->done && uaSd->succeeded && contains(uaSd->json, L"WineWV2-Replica/1.0"),
                      L"Custom UserAgent in page", uaSd->json);
                uaSd->Release();
                st2->put_UserAgent(L"");
                pump_ms(400);
                ScriptResultDone* resetSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(L"navigator.userAgent", resetSd);
                wait_until([&]{ return resetSd->done; }, 5000);
                check(resetSd->done && resetSd->succeeded && !contains(resetSd->json, L"WineWV2-Replica/1.0"),
                      L"UserAgent reset to default", resetSd->json);
                resetSd->Release();
                st2->Release();
            }
            st->Release();
        }
    }

    // ---- ExecuteScriptWithResult ----
    {
        ScriptResultDone* sd = new ScriptResultDone();
        check(wv22 && SUCCEEDED(wv22->ExecuteScriptWithResult(L"(function(){return {a:1,b:'x'}})()", sd)), L"ExecuteScriptWithResult call");
        wait_until([&]{ return sd->done; }, 10000);
        check(sd->done && SUCCEEDED(sd->hr) && sd->succeeded && contains(sd->json, L"\"a\":1") && !sd->hasStr, L"ExecuteScriptWithResult object result", sd->json);
        sd->done = false;
        wv22->ExecuteScriptWithResult(L"'hello world'", sd);
        wait_until([&]{ return sd->done; }, 10000);
        check(sd->done && sd->succeeded && sd->hasStr && sd->strVal == L"hello world", L"ExecuteScriptWithResult string result", sd->strVal);
        sd->done = false;
        wv22->ExecuteScriptWithResult(L"void 0", sd);
        wait_until([&]{ return sd->done; }, 10000);
        check(sd->done && sd->succeeded && sd->json == L"null" && !sd->hasStr, L"ExecuteScriptWithResult undefined", sd->json);
        sd->done = false;
        wv22->ExecuteScriptWithResult(L"throw new Error('boom_ext')", sd);
        wait_until([&]{ return sd->done; }, 10000);
        check(sd->done && SUCCEEDED(sd->hr) && !sd->succeeded && sd->hasException &&
              contains(sd->excMsg, L"boom_ext") && sd->excName == L"Error" && !sd->excJson.empty(),
              L"ExecuteScriptWithResult exception", sd->excMsg);
        sd->Release();
    }

    // ---- Script dialogs (CEF JSDialogHandler bridge) ----
    {
        ScriptDialogHandler* sdh = new ScriptDialogHandler();
        EventRegistrationToken dtok = {};
        // the event replaces the default dialogs only when they are turned off
        ICoreWebView2Settings* dst = nullptr;
        if (SUCCEEDED(wv->get_Settings(&dst)) && dst) dst->put_AreDefaultScriptDialogsEnabled(FALSE);
        check(wv22 && SUCCEEDED(wv22->add_ScriptDialogOpening(sdh, &dtok)), L"add_ScriptDialogOpening");
        ScriptResultDone* sd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(L"confirm('sure?')", sd);
        wait_until([&]{ return sdh->count >= 1 && sd->done; }, 8000);
        check(sdh->count == 1 && sdh->kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM && sdh->message == L"sure?" &&
              sd->done && sd->succeeded && sd->json == L"true", L"ScriptDialogOpening confirm accepted", sd->json);
        int before = sdh->count;
        sd->done = false;
        wv22->ExecuteScriptWithResult(L"prompt('name?', 'def')", sd);
        wait_until([&]{ return sdh->count > before && sd->done; }, 8000);
        check(sdh->count == before + 1 && sdh->kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT &&
              sdh->message == L"name?" && sdh->defaultText == L"def" &&
              sdh->resultText == L"dialog-result" && sd->done && sd->succeeded &&
              sd->json == L"\"dialog-result\"", L"ScriptDialogOpening prompt result", sd->json);
        sd->Release();
        wv22->remove_ScriptDialogOpening(dtok);
        if (dst) { dst->put_AreDefaultScriptDialogsEnabled(TRUE); dst->Release(); }
        sdh->Release();
    }

    // ---- WebView state methods ----
    {
        TrySuspendDone* td = new TrySuspendDone();
        wv22->TrySuspend(td);
        wait_until([&]{ return td->done; }, 3000);
        BOOL susp = FALSE; wv22->get_IsSuspended(&susp);
        check(td->done && SUCCEEDED(td->hr) && td->ok && susp, L"TrySuspend");
        wv22->Resume(); wv22->get_IsSuspended(&susp);
        check(!susp, L"Resume");
        td->Release();
    }
    {
        BOOL muted = TRUE; wv22->put_IsMuted(FALSE); wv22->get_IsMuted(&muted);
        check(muted == FALSE, L"get/put IsMuted false");
        int before = mutedEv->count;
        wv22->put_IsMuted(TRUE); wv22->get_IsMuted(&muted);
        check(muted == TRUE && mutedEv->count == before + 1, L"IsMutedChanged event");
        BOOL playing = TRUE; wv22->get_IsDocumentPlayingAudio(&playing);
        check(playing == FALSE, L"get_IsDocumentPlayingAudio default");
        wv22->put_DefaultDownloadDialogCornerAlignment(COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT_TOP_LEFT);
        COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT ca; wv22->get_DefaultDownloadDialogCornerAlignment(&ca);
        POINT margin = {12, 34}, outMargin = {0,0};
        wv22->put_DefaultDownloadDialogMargin(margin); wv22->get_DefaultDownloadDialogMargin(&outMargin);
        check(ca == COREWEBVIEW2_DEFAULT_DOWNLOAD_DIALOG_CORNER_ALIGNMENT_TOP_LEFT && outMargin.x == 12 && outMargin.y == 34,
              L"DefaultDownloadDialog corner/margin");
        wv22->OpenDefaultDownloadDialog(); BOOL open = FALSE; wv22->get_IsDefaultDownloadDialogOpen(&open);
        check(open && dlEv->count >= 1, L"OpenDefaultDownloadDialog event");
        wv22->CloseDefaultDownloadDialog(); wv22->get_IsDefaultDownloadDialogOpen(&open);
        check(!open, L"CloseDefaultDownloadDialog");
        wv22->put_MemoryUsageTargetLevel(COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW);
        COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL lvl; wv22->get_MemoryUsageTargetLevel(&lvl);
        check(lvl == COREWEBVIEW2_MEMORY_USAGE_TARGET_LEVEL_LOW, L"MemoryUsageTargetLevel");
        LPWSTR sbtext = nullptr; wv22->get_StatusBarText(&sbtext); take_str(sbtext);
        LPWSTR fav = nullptr; wv22->get_FaviconUri(&fav); std::wstring favs = take_str(fav);
        check(contains(favs, L"data:image/png") || !favs.empty(), L"FaviconUri populated", favs);
        ClearCertDone* cert = new ClearCertDone();
        wv22->ClearServerCertificateErrorActions(cert);
        check(cert->done && SUCCEEDED(cert->hr), L"ClearServerCertificateErrorActions");
        cert->Release();
        FaviconDone* fdone = new FaviconDone();
        wv22->GetFavicon(COREWEBVIEW2_FAVICON_IMAGE_FORMAT_PNG, fdone);
        wait_until([&]{ return fdone->done; }, 5000);
        check(fdone->done && SUCCEEDED(fdone->hr) && fdone->bytes.size() > 20 &&
              (unsigned char)fdone->bytes[1] == 'P' && (unsigned char)fdone->bytes[2] == 'N' &&
              (unsigned char)fdone->bytes[3] == 'G', L"GetFavicon PNG stream",
              L"hr=" + std::to_wstring((long)fdone->hr) + L" size=" + std::to_wstring(fdone->bytes.size()));
        fdone->Release();
    }

    // ---- Profile & CookieManager ----
    {
        ICoreWebView2Profile* profile = nullptr;
        check(SUCCEEDED(wv22->get_Profile(&profile)) && profile != nullptr, L"get_Profile");
        if (profile) {
            ICoreWebView2Profile8* prof8 = nullptr;
            check(SUCCEEDED(profile->QueryInterface(IID_ICoreWebView2Profile8, (void**)&prof8)) && prof8, L"Profile QI v8");
            LPWSTR name = nullptr; profile->get_ProfileName(&name);
            std::wstring pname = take_str(name);
            check(pname == L"ExtProfile", L"Profile ProfileName", pname);
            LPWSTR path = nullptr; profile->get_ProfilePath(&path);
            std::wstring ppath = take_str(path);
            check(contains(ppath, L"ExtProfile"), L"Profile ProfilePath", ppath);
            BOOL priv = TRUE; profile->get_IsInPrivateModeEnabled(&priv);
            check(priv == FALSE, L"Profile IsInPrivateModeEnabled false");
            profile->put_DefaultDownloadFolderPath(L"C:\\Temp"); LPWSTR df = nullptr; profile->get_DefaultDownloadFolderPath(&df);
            check(take_str(df) == L"C:\\Temp", L"Profile DefaultDownloadFolderPath");
            profile->put_PreferredColorScheme(COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK);
            COREWEBVIEW2_PREFERRED_COLOR_SCHEME scheme; profile->get_PreferredColorScheme(&scheme);
            check(scheme == COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK, L"Profile PreferredColorScheme");
            if (prof8) {
                prof8->put_IsPasswordAutosaveEnabled(TRUE); BOOL pa = FALSE; prof8->get_IsPasswordAutosaveEnabled(&pa);
                prof8->put_IsGeneralAutofillEnabled(FALSE); BOOL ga = TRUE; prof8->get_IsGeneralAutofillEnabled(&ga);
                check(pa == TRUE && ga == FALSE, L"Profile6 autosave/autofill");
            }
            ICoreWebView2Profile3* prof3 = nullptr;
            if (SUCCEEDED(profile->QueryInterface(IID_ICoreWebView2Profile3, (void**)&prof3)) && prof3) {
                COREWEBVIEW2_TRACKING_PREVENTION_LEVEL lvl = COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_NONE;
                HRESULT tgh = prof3->get_PreferredTrackingPreventionLevel(&lvl);
                prof3->put_PreferredTrackingPreventionLevel(COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_BALANCED);
                COREWEBVIEW2_TRACKING_PREVENTION_LEVEL lvl2 = COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_NONE;
                HRESULT tgh2 = prof3->get_PreferredTrackingPreventionLevel(&lvl2);
                prof3->put_PreferredTrackingPreventionLevel(COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_NONE);
                check(SUCCEEDED(tgh) && SUCCEEDED(tgh2) && lvl2 == COREWEBVIEW2_TRACKING_PREVENTION_LEVEL_BALANCED,
                      L"Profile3 PreferredTrackingPreventionLevel get/put");
                prof3->Release();
            } else check(false, L"Profile3 QI");
            ClearBrowsingDone* clear = new ClearBrowsingDone();
            if (prof8) prof8->ClearBrowsingData(COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_PROFILE, clear);
            wait_until([&]{ return clear->done; }, 15000);  // completes asynchronously, as with Edge
            check(prof8 && clear->done && SUCCEEDED(clear->hr), L"Profile ClearBrowsingData");
            clear->Release();
            ICoreWebView2Profile2* prof2 = nullptr;
            bool clear_range_ok = false, clear_all_ok = false;
            if (SUCCEEDED(profile->QueryInterface(IID_ICoreWebView2Profile2, (void**)&prof2)) && prof2) {
                ClearBrowsingDone* cr = new ClearBrowsingDone();
                HRESULT crh = prof2->ClearBrowsingDataInTimeRange(COREWEBVIEW2_BROWSING_DATA_KINDS_ALL_PROFILE,
                    0.0, 1.0, cr);
                wait_until([&]{ return cr->done; }, 15000);
                clear_range_ok = SUCCEEDED(crh) && cr->done && SUCCEEDED(cr->hr);
                cr->Release();
                ClearBrowsingDone* ca = new ClearBrowsingDone();
                HRESULT cah = prof2->ClearBrowsingDataAll(ca);
                wait_until([&]{ return ca->done; }, 15000);
                clear_all_ok = SUCCEEDED(cah) && ca->done && SUCCEEDED(ca->hr);
                ca->Release();
                prof2->Release();
            }
            check(clear_range_ok && clear_all_ok, L"Profile2 ClearBrowsingDataInTimeRange/ClearBrowsingDataAll");
            SetPermDone* sp = new SetPermDone();
            if (prof8) prof8->SetPermissionState(COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION, L"https://example.test",
                COREWEBVIEW2_PERMISSION_STATE_ALLOW, sp);
            check(prof8 && sp->done && SUCCEEDED(sp->hr), L"Profile SetPermissionState");
            sp->Release();
            PermDone* pd = new PermDone();
            if (prof8) prof8->GetNonDefaultPermissionSettings(pd);
            wait_until([&]{ return pd->done; }, 3000);
            bool found = false, foundState = false;
            if (pd->done && SUCCEEDED(pd->hr) && pd->coll) {
                UINT32 n = 0; pd->coll->get_Count(&n);
                for (UINT32 i = 0; i < n; i++) {
                    ICoreWebView2PermissionSetting* ps = nullptr;
                    if (SUCCEEDED(pd->coll->GetValueAtIndex(i, &ps)) && ps) {
                        LPWSTR orig = nullptr; ps->get_PermissionOrigin(&orig);
                        COREWEBVIEW2_PERMISSION_STATE pst = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
                        ps->get_PermissionState(&pst);
                        if (take_str(orig) == L"https://example.test") {
                            found = true;
                            foundState = pst == COREWEBVIEW2_PERMISSION_STATE_ALLOW;
                        }
                        ps->Release();
                    }
                }
                pd->coll->Release();
            }
            check(found && foundState, L"Profile GetNonDefaultPermissionSettings PermissionState");
            pd->Release();
            if (prof8) {
                std::wstring extdir = file_path(user_data, L"exttest");
                CreateDirectoryW(extdir.c_str(), nullptr);
                bool wrote_manifest = write_text_file(file_path(extdir, L"manifest.json"),
                    "{\"name\":\"Wine Test Extension\",\"version\":\"1.0\",\"manifest_version\":3,"
                    "\"permissions\":[\"storage\",\"tabs\",\"webRequest\",\"webRequestBlocking\",\"declarativeNetRequest\",\"scripting\",\"alarms\",\"notifications\",\"contextMenus\"],"
                    "\"host_permissions\":[\"https://ext.test/*\",\"https://webreq.test/*\",\"https://frameassets.test/*\",\"http://127.0.0.1/*\"],"
                    "\"action\":{\"default_popup\":\"popup.html\"},"
                    "\"options_ui\":{\"page\":\"options.html\",\"open_in_tab\":true},"
                    "\"declarative_net_request\":{\"rule_resources\":[{\"id\":\"static_rules\",\"enabled\":true,\"path\":\"rules.json\"}]},"
                    "\"background\":{\"service_worker\":\"bg.js\"},"
                    "\"content_scripts\":[{\"matches\":[\"https://ext.test/*\"],"
                    "\"js\":[\"content.js\"],\"css\":[\"style.css\"]}]}");
                write_text_file(file_path(extdir, L"rules.json"),
                    "[{\"id\":201,\"priority\":1,\"action\":{\"type\":\"block\"},"
                    "\"condition\":{\"urlFilter\":\"||staticblocked.test^\"}}]");
                write_bytes_file(file_path(extdir, L"note.png"), kTestIconPng, sizeof(kTestIconPng));
                write_bytes_file(file_path(extdir, L"icon.png"), kTestIconPng, sizeof(kTestIconPng));
                write_text_file(file_path(extdir, L"popup.html"),
                    "<!doctype html><html><head><title>POPUP_PAGE</title></head>"
                    "<body><div id='popup'>popup</div><script src='popup.js'></script></body></html>");
                write_text_file(file_path(extdir, L"popup.js"),
                    "window.__popupGetUrl = chrome.runtime.getURL('popup.html');\n"
                    "window.__popupReply = null;\n"
                    "chrome.runtime.sendMessage({ping: 'from-popup'}, function(r) { window.__popupReply = r && r.echo; });\n"
                    "chrome.windows.getAll({populate: true}, function(wins) {\n"
                    "  window.__winsCount = wins && wins.length;\n"
                    "  window.__winsTabs = wins && wins[0] && wins[0].tabs && wins[0].tabs.length;\n"
                    "});\n"
                    "chrome.windows.getCurrent(function(win) { window.__winId = win && win.id; });\n"
                    "chrome.tabs.getCurrent(function(tab) {\n"
                    "  window.__currentTab = tab;\n"
                    "  if (tab) {\n"
                    "    chrome.tabs.get(tab.id, function(t2) { window.__tabGet = t2; });\n"
                    "    chrome.tabs.update(tab.id, {}, function(t3) { window.__tabUpdated = t3; });\n"
                    "    chrome.scripting.executeScript({target: {tabId: tab.id}, func: function(seed) { return seed + 41; }, args: [1]}, function(res) { window.__scriptResult = res && res[0] && res[0].result; });\n"
                    "    chrome.tabs.executeScript(tab.id, {code: \"'code-ok'\"}, function(r) { window.__tabsScriptResult = r && r[0]; });\n"
                    "  }\n"
                    "});\n"
                    "chrome.tabs.create({url: 'https://ext.test/created.html'}, function(tab) {\n"
                    "  window.__createdTab = tab;\n"
                    "  if (!tab) return;\n"
                    "  chrome.tabs.duplicate(tab.id, function(dup) {\n"
                    "    window.__dupTab = dup;\n"
                    "    chrome.tabs.remove([tab.id, dup.id], function() { window.__removedTabs = true; });\n"
                    "  });\n"
                    "});\n"
                    "chrome.windows.create({url: 'https://ext.test/win.html'}, function(win) {\n"
                    "  window.__newWin = win;\n"
                    "  if (!win) return;\n"
                    "  chrome.windows.remove(win.id, function() { window.__winRemoved = true; });\n"
                    "});\n"
                    "window.__dnrState = 'init';\n"
                    "Promise.resolve()\n"
                    ".then(function(){ return chrome.declarativeNetRequest.getEnabledRulesets(); })\n"
                    ".then(function(ids){ window.__dnrEnabled = ids;\n"
                    "  return chrome.declarativeNetRequest.isRegexSupported({regex: '^https://.*', isCaseSensitive: false}); })\n"
                    ".then(function(r){ window.__dnrRegex = r && r.isSupported;\n"
                    "  return chrome.declarativeNetRequest.updateDynamicRules({removeRuleIds: [101, 102, 103, 104, 105], addRules: [\n"
                    "    {id: 101, priority: 1, action: {type: 'redirect', redirect: {url: 'https://ext.test/redirected.html'}},\n"
                    "     condition: {urlFilter: '||ext.test/start.html'}},\n"
                    "    {id: 102, priority: 1, action: {type: 'block'},\n"
                    "     condition: {urlFilter: '||ext.test/blocked.txt'}},\n"
                    "    {id: 103, priority: 1, action: {type: 'modifyHeaders', responseHeaders: [{header: 'X-DNR-Header', operation: 'set', value: 'present'}]},\n"
                    "     condition: {urlFilter: '||ext.test/dnr-header.html'}},\n"
                    "    {id: 104, priority: 1, action: {type: 'allowAllRequests'},\n"
                    "     condition: {urlFilter: '||ext.test/allowall.html', resourceTypes: ['main_frame']}},\n"
                    "    {id: 105, priority: 1, action: {type: 'block'},\n"
                    "     condition: {urlFilter: '||ext.test/allowall-sub.txt', resourceTypes: ['xmlhttprequest']}}\n"
                    "  ]}); })\n"
                    ".then(function(){ return chrome.declarativeNetRequest.getDynamicRules(); })\n"
                    ".then(function(rules){ window.__dnrRules = rules;\n"
                    "  return chrome.declarativeNetRequest.updateSessionRules({removeRuleIds: [201], addRules: [\n"
                    "    {id: 201, priority: 1, action: {type: 'block'}, condition: {urlFilter: '||ext.test/session-block.txt'}}\n"
                    "  ]}); })\n"
                    ".then(function(){ return chrome.declarativeNetRequest.getSessionRules(); })\n"
                    ".then(function(rules){ window.__sessionRules = rules; window.__dnrState = 'ready'; })\n"
                    ".catch(function(e){ window.__dnrState = 'error:' + e; });\n"
                    "window.__alarmGet = 'pending'; window.__notifState = 'init'; window.__cmState = 'init';\n"
                    "chrome.alarms.create('test-alarm', {when: Date.now() + 150}, function(){ window.__alarmCreated = true; });\n"
                    "chrome.alarms.get('test-alarm', function(a){ window.__alarmGet = a && a.name; });\n"
                    "chrome.notifications.create('note1', {type: 'basic', title: 'WV2-OS-Notify', message: 'OS body', iconUrl: chrome.runtime.getURL('note.png')}, function(id) {\n"
                    "  window.__noteId = id;\n"
                    "  chrome.notifications.getAll(function(all) {\n"
                    "    window.__noteKeys = all ? Object.keys(all) : [];\n"
                    "    chrome.notifications.getPermissionLevel(function(lvl) {\n"
                    "      window.__notePerm = lvl;\n"
                    "      chrome.notifications.clear('note1', function(ok) { window.__noteCleared = ok; window.__notifState = 'done'; });\n"
                    "    });\n"
                    "  });\n"
                    "});\n"
                    "chrome.contextMenus.create({id: 'cm1', title: 'Menu One'}, function(id) {\n"
                    "  window.__cmCreated = id;\n"
                    "  chrome.contextMenus.update('cm1', {title: 'Menu Two'}, function() {\n"
                    "    window.__cmUpdated = true;\n"
                    "    chrome.contextMenus.remove('cm1', function() {\n"
                    "      window.__cmRemoved = true;\n"
                    "      chrome.contextMenus.create({id: 'cm2', title: 'Other'}, function() {\n"
                    "        chrome.contextMenus.removeAll(function() { window.__cmAllRemoved = true; window.__cmState = 'done'; });\n"
                    "      });\n"
                    "    });\n"
                    "  });\n"
                    "});\n");
                write_text_file(file_path(extdir, L"options.html"),
                    "<!doctype html><html><head><title>OPTIONS_PAGE</title></head>"
                    "<body><div id='options'>options</div><script src='options.js'></script></body></html>");
                write_text_file(file_path(extdir, L"options.js"),
                    "window.__optionsHref = location.href;\n"
                    "window.__optionsId = chrome.runtime.id;\n"
                    "chrome.runtime.sendMessage({ping: 'from-options'}, function(r) { window.__optionsReply = r && r.echo; });\n"
                    "chrome.tabs.getCurrent(function(tab) { window.__optionsTabId = tab && tab.id; });\n");
                write_text_file(file_path(extdir, L"bg.js"),
                    "chrome.storage.local.set({bgStarted: true});\n"
                    "if (chrome.alarms) {\n"
                    "  chrome.alarms.onAlarm.addListener(function(a) {\n"
                    "    chrome.storage.local.set({alarmFired: a.name, alarmScheduled: a.scheduledTime});\n"
                    "  });\n"
                    "}\n"
                    "if (chrome.webRequest) {\n"
                    "  chrome.webRequest.onBeforeRequest.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test') >= 0) chrome.storage.local.set({wrBefore: d.url, wrType: d.type, wrTabId: d.tabId});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onBeforeSendHeaders.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test/webrequest.html') >= 0) chrome.storage.local.set({wrBeforeSend: d.url});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onSendHeaders.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test/webrequest.html') >= 0) chrome.storage.local.set({wrSendHeaders: d.url});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onHeadersReceived.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test/webrequest.html') >= 0) chrome.storage.local.set({wrHeadersReceived: d.statusCode});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onResponseStarted.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test/webrequest.html') >= 0) chrome.storage.local.set({wrResponseStarted: d.statusCode});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onCompleted.addListener(function(d) {\n"
                    "    if (d.url.indexOf('webreq.test') >= 0) chrome.storage.local.set({wrCompleted: d.url, wrStatus: d.statusCode});\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']});\n"
                    "  chrome.webRequest.onBeforeRequest.addListener(function(d) {\n"
                    "    if (d.url.indexOf('wq-blocked') >= 0) return {cancel: true};\n"
                    "    if (d.url.indexOf('wq-redirect-src') >= 0) return {redirectUrl: 'https://ext.test/redirected.html'};\n"
                    "  }, {urls: ['https://ext.test/*', 'https://webreq.test/*'], types: ['main_frame', 'xmlhttprequest']}, ['blocking']);\n"
                    "  chrome.webRequest.onBeforeSendHeaders.addListener(function(d) {\n"
                    "    if (d.url.indexOf('wq-header') >= 0) {\n"
                    "      var hs = (d.requestHeaders || []).slice();\n"
                    "      hs.push({name: 'X-WV2-Injected', value: 'yes'});\n"
                    "      return {requestHeaders: hs};\n"
                    "    }\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']}, ['blocking', 'requestHeaders']);\n"
                    "  chrome.webRequest.onBeforeSendHeaders.addListener(function(d) {\n"
                    "    if (d.url.indexOf('wq-async-header') >= 0) {\n"
                    "      return Promise.resolve().then(function() {\n"
                    "        var hs = (d.requestHeaders || []).slice();\n"
                    "        hs.push({name: 'X-WV2-Async', value: 'yes'});\n"
                    "        return {requestHeaders: hs};\n"
                    "      });\n"
                    "    }\n"
                    "  }, {urls: ['https://webreq.test/*'], types: ['main_frame']}, ['blocking', 'requestHeaders']);\n"
                    "  chrome.webRequest.onHeadersReceived.addListener(function(d) {\n"
                    "    if (d.url.indexOf('wq-reshdr') >= 0) {\n"
                    "      var hs = (d.responseHeaders || []).slice();\n"
                    "      hs.push({name: 'X-WR-Added', value: 'yes'});\n"
                    "      return {responseHeaders: hs};\n"
                    "    }\n"
                    "    if (d.url.indexOf('wq-rescancel') >= 0) return {cancel: true};\n"
                    "    if (d.url.indexOf('wq-resredirect-src') >= 0) return {redirectUrl: 'https://ext.test/wq-resredirected.html'};\n"
                    "    if (d.url.indexOf('http://127.0.0.1:18765/') >= 0) {\n"
                    "      var hs = (d.responseHeaders || []).slice();\n"
                    "      if (d.url.indexOf('/proxy-redirect1') >= 0) chrome.storage.local.set({wrProxyHop1: d.statusCode});\n"
                    "      if (d.url.indexOf('/proxy-redirect2') >= 0) chrome.storage.local.set({wrProxyHop2: d.statusCode});\n"
                    "      if (d.url.indexOf('/proxy-final') >= 0) { chrome.storage.local.set({wrProxyFinal: d.statusCode}); hs.push({name: 'X-Proxy-Added', value: 'yes'}); }\n"
                    "      if (d.url.indexOf('/proxy-stream') >= 0) { chrome.storage.local.set({wrProxyStream: d.statusCode}); hs.push({name: 'X-Proxy-Added', value: 'yes'}); }\n"
                    "      if (d.url.indexOf('/proxy-big') >= 0) chrome.storage.local.set({wrProxyBig: d.statusCode});\n"
                    "      if (d.url.indexOf('/proxy-cookie') >= 0) chrome.storage.local.set({wrProxyCookie: d.statusCode});\n"
                    "      if (d.url.indexOf('/proxy-range-multi') >= 0) chrome.storage.local.set({wrProxyRangeMulti: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-ignore-multi') >= 0) chrome.storage.local.set({wrProxyRangeSynth: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-overlap') >= 0) chrome.storage.local.set({wrProxyRangeOverlap: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-unknown') >= 0) chrome.storage.local.set({wrProxyRangeUnknown: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-gzip') >= 0) chrome.storage.local.set({wrProxyRangeGzip: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-spool') >= 0) chrome.storage.local.set({wrProxyRangeSpool: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range-206') >= 0) chrome.storage.local.set({wrProxyRange206: d.statusCode});\n"
                    "      else if (d.url.indexOf('/proxy-range') >= 0) chrome.storage.local.set({wrProxyRange: d.statusCode});\n"
                    "      return {responseHeaders: hs};\n"
                    "    }\n"
                    "  }, {urls: ['https://ext.test/*', 'http://127.0.0.1/*'], types: ['main_frame', 'xmlhttprequest']}, ['blocking', 'responseHeaders']);\n"
                    "  chrome.webRequest.onAuthRequired.addListener(function(d, cb) {\n"
                    "    if (d.url.indexOf('/proxy-auth-ext') < 0) return;\n"
                    "    chrome.storage.local.set({wrAuthUrl: d.url, wrAuthRealm: d.realm, wrAuthScheme: d.scheme,\n"
                    "      wrAuthIsProxy: d.isProxy, wrAuthHost: d.challenger && d.challenger.host,\n"
                    "      wrAuthPort: d.challenger && d.challenger.port});\n"
                    "    if (d.url.indexOf('/proxy-auth-ext-cancel') >= 0) {\n"
                    "      chrome.storage.local.set({wrAuthCancelUrl: d.url});\n"
                    "      return {cancel: true};\n"
                    "    }\n"
                    "    if (d.url.indexOf('/proxy-auth-ext-cb') >= 0) {\n"
                    "      chrome.storage.local.set({wrAuthCbUrl: d.url});\n"
                    "      cb({authCredentials: {username: 'bob', password: 'cbpass'}});\n"
                    "      return;\n"
                    "    }\n"
                    "    return {authCredentials: {username: 'u1', password: 'p1'}};\n"
                    "  }, {urls: ['http://127.0.0.1/*'], types: ['main_frame']}, ['blocking']);\n"
                    "}\n"
                    "if (chrome.notifications) {\n"
                    "  chrome.notifications.onClicked.addListener(function(id) { chrome.storage.local.set({notifClicked: id}); });\n"
                    "  chrome.notifications.onButtonClicked.addListener(function(id, idx) { chrome.storage.local.set({notifButton: id + ':' + idx}); });\n"
                    "  chrome.notifications.onClosed.addListener(function(id, byUser) { chrome.storage.local.set({notifClosed: id, notifClosedByUser: !!byUser}); });\n"
                    "}\n"
                    "if (chrome.contextMenus) {\n"
                    "  chrome.contextMenus.onClicked.addListener(function(info, tab) {\n"
                    "    chrome.storage.local.set({ctxMenuItem: info.menuItemId, ctxPageUrl: info.pageUrl || '',\n"
                    "      ctxLinkUrl: info.linkUrl || '', ctxTabUrl: tab && tab.url || '', ctxEditable: !!info.editable,\n"
                    "      ctxChecked: info.checked, ctxWasChecked: info.wasChecked, ctxParent: info.parentMenuItemId || ''});\n"
                    "  });\n"
                    "}\n"
                    "chrome.runtime.onConnect.addListener(function(port) {\n"
                    "  if (port.name === 'test-port') {\n"
                    "    port.onMessage.addListener(function(msg) {\n"
                    "      port.postMessage({fromPortBg: true, value: msg.hello + '-ack', senderId: port.sender && port.sender.id});\n"
                    "      setTimeout(function() { port.disconnect(); }, 50);\n"
                    "    });\n"
                    "  }\n"
                    "});\n"
                    "chrome.runtime.onMessage.addListener(function(msg, sender, sendResponse) {\n"
                    "  if (msg && msg.ping) {\n"
                    "    chrome.storage.local.set({lastPing: msg.ping}, function() {\n"
                    "      chrome.storage.local.get(['lastPing'], function(v) {\n"
                    "        sendResponse({echo: 'bg-pong:' + msg.ping, stored: v.lastPing, senderId: sender && sender.id, senderFrameId: sender && sender.frameId});\n"
                    "        chrome.runtime.sendMessage({fromBg: 'hello-from-bg'});\n"
                    "        chrome.tabs.query({active: true, url: 'https://ext.test/*'}, function(tabs) {\n"
                    "          var info = {kind: 'tabs', tabsCount: tabs && tabs.length, tabsUrl: tabs && tabs[0] && tabs[0].url, tabsTitle: tabs && tabs[0] && tabs[0].title};\n"
                    "          if (tabs && tabs.length) {\n"
                    "            chrome.tabs.sendMessage(tabs[0].id, {fromTabs: 'tabs-from-bg'}, function(resp) {\n"
                    "              info.tabsReply = resp && resp.fromContent;\n"
                    "              chrome.runtime.sendMessage(info);\n"
                    "              try {\n"
                    "                var p = chrome.tabs.connect(tabs[0].id, {name: 'bg-to-cs-port'});\n"
                    "                p.onMessage.addListener(function(m) {\n"
                    "                  if (m && m.fromTabConnect) chrome.runtime.sendMessage({fromBg: 'tab-connect:' + m.fromTabConnect, kind: 'tabconnect'});\n"
                    "                });\n"
                    "                p.postMessage({hello: 'bg-port'});\n"
                    "              } catch (e) { info.tabConnectError = String(e); chrome.runtime.sendMessage(info); }\n"
                    "            });\n"
                    "          } else {\n"
                    "            chrome.runtime.sendMessage(info);\n"
                    "          }\n"
                    "        });\n"
                    "      });\n"
                    "    });\n"
                    "    return true;\n"
                    "  }\n"
                    "});\n");
                write_text_file(file_path(extdir, L"content.js"),
                    "window.__extRan = (window.__extRan || 0) + 1;\n"
                    "document.documentElement.setAttribute('data-ext','yes');\n"
                    "document.documentElement.setAttribute('data-ext-ran', String(window.__extRan));\n"
                    "window.__extChanged = null;\n"
                    "function __wv2Publish() {\n"
                    "  try { document.documentElement.setAttribute('data-ext-state', JSON.stringify({\n"
                    "    ran: window.__extRan, reply: window.__extReply, storage: window.__extStorage,\n"
                    "    changed: window.__extChanged, fromBg: window.__extFromBg, fromTabs: window.__extFromTabs,\n"
                    "    tabsInfo: window.__extTabsInfo, portReply: window.__extPortReply,\n"
                    "    portSender: window.__extPortSenderId, portDisc: window.__extPortDisconnected,\n"
                    "    tabConnect: window.__extTabConnect, tabReply: window.__extTabConnectReply,\n"
                    "    err: window.__extPortError })); } catch (e) {}\n"
                    "}\n"
                    "chrome.storage.onChanged.addListener(function(changes, area) {\n"
                    "  window.__extChanged = {area: area, keys: Object.keys(changes)};\n"
                    "  __wv2Publish();\n"
                    "});\n"
                    "chrome.runtime.onConnect.addListener(function(port) {\n"
                    "  if (port.name === 'bg-to-cs-port') {\n"
                    "    port.onMessage.addListener(function(msg) {\n"
                    "      window.__extTabConnect = msg.hello;\n"
                    "      port.postMessage({fromTabConnect: msg.hello + '-cs'});\n"
                    "      __wv2Publish();\n"
                    "    });\n"
                    "  }\n"
                    "});\n"
                    "chrome.runtime.onMessage.addListener(function(msg, sender, sendResponse) {\n"
                    "  if (msg && msg.fromBg && msg.kind !== 'tabconnect') window.__extFromBg = msg.fromBg;\n"
                    "  if (msg && msg.kind === 'tabs') window.__extTabsInfo = msg;\n"
                    "  if (msg && msg.kind === 'tabconnect') window.__extTabConnectReply = msg.fromBg;\n"
                    "  if (msg && msg.fromTabs) {\n"
                    "    window.__extFromTabs = msg.fromTabs;\n"
                    "    sendResponse({fromContent: 'tabs-ack'});\n"
                    "  }\n"
                    "  __wv2Publish();\n"
                    "});\n"
                    "function __wv2SendPing() {\n"
                    "  chrome.runtime.sendMessage({ping: 'from-content'}, function(resp) {\n"
                    "    window.__extReply = resp || null;\n"
                    "    chrome.storage.local.get(['bgStarted','lastPing'], function(v) {\n"
                    "      window.__extStorage = {bgStarted: v.bgStarted, lastPing: v.lastPing, missingAbsent: !('missing' in v)};\n"
                    "      __wv2Publish();\n"
                    "    });\n"
                    "    try {\n"
                    "      var port = chrome.runtime.connect({name: 'test-port'});\n"
                    "      port.onMessage.addListener(function(m) {\n"
                    "        if (m && m.fromPortBg) {\n"
                    "          window.__extPortReply = m.value;\n"
                    "          window.__extPortSenderId = m.senderId;\n"
                    "          __wv2Publish();\n"
                    "        }\n"
                    "      });\n"
                    "      port.onDisconnect.addListener(function() { window.__extPortDisconnected = true; __wv2Publish(); });\n"
                    "      port.postMessage({hello: 'port-from-content'});\n"
                    "      __wv2Publish();\n"
                    "    } catch (e) { window.__extPortError = String(e); __wv2Publish(); }\n"
                    "  });\n"
                    "}\n"
                    "__wv2Publish();\n"
                    "if (document.readyState === 'complete') __wv2SendPing();\n"
                    "else window.addEventListener('load', __wv2SendPing, {once:true});\n");
                write_text_file(file_path(extdir, L"style.css"),
                    "body { background-color: rgb(1, 2, 3) !important; }");
                AddExtensionDone* add = new AddExtensionDone();
                HRESULT ahr = prof8->AddBrowserExtension(extdir.c_str(), add);
                wait_until([&]{ return add->done; }, 3000);
                check(wrote_manifest && SUCCEEDED(ahr) && add->done && SUCCEEDED(add->hr) && add->ext != nullptr,
                      L"Profile AddBrowserExtension", L"hr=" + std::to_wstring((long)add->hr));
                if (add->ext) {
                    LPWSTR eid = nullptr, ename = nullptr;
                    add->ext->get_Id(&eid); add->ext->get_Name(&ename);
                    std::wstring ids = take_str(eid), names = take_str(ename);
                    BOOL en = FALSE; add->ext->get_IsEnabled(&en);
                    bool idshape = ids.size() == 32;
                    for (wchar_t c : ids) if (c < L'a' || c > L'p') idshape = false;
                    check(idshape && names == L"Wine Test Extension" && en == TRUE,
                          L"BrowserExtension Id/Name/IsEnabled", ids + L"|" + names);
                    std::wstring marker = ppath + L"\\Extensions\\" + ids + L".txt";
                    std::string marker_bytes = read_file_bytes(marker);
                    check(marker_bytes.size() >= 3 && marker_bytes.compare(marker_bytes.size() - 3, 3, "\n1\n") == 0,
                          L"BrowserExtension persisted marker", std::to_wstring(marker_bytes.size()));

                    // Content script + CSS execute on matching documents.
                    pump_ms(600);
                    std::wstring extweb = file_path(user_data, L"extweb");
                    CreateDirectoryW(extweb.c_str(), nullptr);
                    write_text_file(file_path(extweb, L"index.html"),
                        "<!doctype html><html><head><title>EXTWEB_PAGE</title></head><body>extweb</body></html>");
                    write_text_file(file_path(extweb, L"start.html"),
                        "<!doctype html><html><head><title>DNR_START</title></head><body>start</body></html>");
                    write_text_file(file_path(extweb, L"redirected.html"),
                        "<!doctype html><html><head><title>DNR_REDIRECTED</title></head><body>redirected</body></html>");
                    write_text_file(file_path(extweb, L"frame-isolated.html"),
                        "<!doctype html><html><head><title>ISO_FRAME</title></head><body>iso</body></html>");
                    write_text_file(file_path(extweb, L"blocked.txt"), "secret");
                    write_text_file(file_path(extweb, L"created.html"),
                        "<!doctype html><html><head><title>CREATED_PAGE</title></head><body><div id='created'>created</div>"
                        "<script>var n = Number(sessionStorage.getItem('wv2Loads') || '0') + 1;"
                        "sessionStorage.setItem('wv2Loads', String(n));"
                        "document.documentElement.setAttribute('data-loads', String(n));</script></body></html>");
                    write_text_file(file_path(extweb, L"win.html"),
                        "<!doctype html><html><head><title>WIN_PAGE</title></head><body><div id='win'>win</div></body></html>");
                    write_text_file(file_path(extweb, L"dnr-header.html"),
                        "<!doctype html><html><head><title>DNR_HEADER_PAGE</title></head><body>hdr</body></html>");
                    write_text_file(file_path(extweb, L"allowall.html"),
                        "<!doctype html><html><head><title>ALLOW_ALL_START</title></head><body><script>"
                        "fetch('allowall-sub.txt').then(function(r){return r.text();})"
                        ".then(function(t){document.title='ALLOWED:'+t;}, function(){document.title='BLOCKED';});"
                        "</script></body></html>");
                    write_text_file(file_path(extweb, L"allowall-sub.txt"), "allowsub");
                    write_text_file(file_path(extweb, L"session-block.txt"), "SESSION_LEAK");
                    write_text_file(file_path(extweb, L"webrequest.html"),
                        "<!doctype html><html><head><title>WEBREQ_PAGE</title></head><body>webreq</body></html>");
                    write_text_file(file_path(extweb, L"wq-reshdr.txt"), "reshdrbody");
                    write_text_file(file_path(extweb, L"wq-rescancel.txt"), "rescancelbody");
                    write_text_file(file_path(extweb, L"wq-resredirect-src.html"),
                        "<!doctype html><html><head><title>WR_RES_SRC</title></head><body>src</body></html>");
                    write_text_file(file_path(extweb, L"wq-resredirected.html"),
                        "<!doctype html><html><head><title>WR_RES_REDIRECTED</title></head><body>redirected</body></html>");
                    write_text_file(file_path(extweb, L"active-target.html"),
                        "<!doctype html><html><head><title>ACTIVE_TARGET</title></head><body>"
                        "<button id='atbtn' style='position:absolute;left:0;top:0;width:120px;height:40px'>go</button>"
                        "<div id='at'>active-target-body</div></body></html>");
                    write_text_file(file_path(extweb, L"action-target.html"),
                        "<!doctype html><html><head><title>ACTION_TARGET</title></head><body><div id='act'>action target</div></body></html>");
                    wv22->SetVirtualHostNameToFolderMapping(L"ext.test", extweb.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                    wv->Navigate(L"https://ext.test/index.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"EXTWEB_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(400);
                    ScriptResultDone* extSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"(() => { const de = document.documentElement;"
                        L" return (de.getAttribute('data-ext') === 'yes' && de.getAttribute('data-ext-ran') === '1' &&"
                        L" typeof window.__extRan === 'undefined' &&"
                        L" !(window.chrome && window.chrome.runtime && window.chrome.runtime.id))"
                        L" ? 'ext-ran' : 'ext-missing'; })()", extSd);
                    wait_until([&]{ return extSd->done; }, 5000);
                    check(extSd->done && extSd->succeeded && contains(extSd->json, L"ext-ran"),
                          L"BrowserExtension content script executed", extSd->json);
                    extSd->Release();
                    ScriptResultDone* cssSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"getComputedStyle(document.body).backgroundColor", cssSd);
                    wait_until([&]{ return cssSd->done; }, 5000);
                    check(cssSd->done && cssSd->succeeded && contains(cssSd->json, L"rgb(1, 2, 3)"),
                          L"BrowserExtension CSS injected", cssSd->json);
                    cssSd->Release();

                    // Background service worker: chrome.runtime messaging + chrome.storage bridging.
                    std::wstring bgCheckJson;
                    std::wstring bgCheckScript =
                        L"(() => { const st = JSON.parse(document.documentElement.getAttribute('data-ext-state') || '{}');"
                        L" const r = st.reply, s = st.storage, c = st.changed;"
                        L" return (r && r.echo === 'bg-pong:from-content' && r.stored === 'from-content' &&"
                        L" r.senderId === '" + ids + L"' && s && s.bgStarted === true &&"
                        L" s.lastPing === 'from-content' && s.missingAbsent === true &&"
                        L" st.fromBg === 'hello-from-bg' && c && c.area === 'local' &&"
                        L" c.keys.indexOf('lastPing') >= 0) ? 'ext-bg-ok' :"
                        L" JSON.stringify(st); })()";
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* bgSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(bgCheckScript.c_str(), bgSd);
                        wait_until([&]{ return bgSd->done; }, 5000);
                        if (bgSd->done && bgSd->succeeded) bgCheckJson = bgSd->json;
                        bool ok = contains(bgCheckJson, L"ext-bg-ok");
                        bgSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(bgCheckJson, L"ext-bg-ok"),
                          L"Extension background messaging + storage + onChanged", bgCheckJson);
                    std::string storage_bytes = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                    check(storage_bytes.find("bgStarted") != std::string::npos &&
                          storage_bytes.find("from-content") != std::string::npos,
                          L"Extension storage persisted to profile file", std::to_wstring(storage_bytes.size()));

                    // chrome.tabs query/sendMessage.
                    std::wstring tabsCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* tSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => { const st = JSON.parse(document.documentElement.getAttribute('data-ext-state') || '{}');"
                            L" const t = st.tabsInfo;"
                            L" return (t && t.tabsCount === 1 && t.tabsUrl === 'https://ext.test/index.html' &&"
                            L" t.tabsTitle === 'EXTWEB_PAGE' && t.tabsReply === 'tabs-ack' &&"
                            L" st.fromTabs === 'tabs-from-bg') ? 'ext-tabs-ok' :"
                            L" JSON.stringify(st); })()", tSd);
                        wait_until([&]{ return tSd->done; }, 5000);
                        if (tSd->done && tSd->succeeded) tabsCheckJson = tSd->json;
                        bool ok = contains(tabsCheckJson, L"ext-tabs-ok");
                        tSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(tabsCheckJson, L"ext-tabs-ok"),
                          L"Extension chrome.tabs query/sendMessage bridge", tabsCheckJson);

                    // chrome.runtime.connect and chrome.tabs.connect ports.
                    std::wstring portCheckScript =
                        L"(() => { const st = JSON.parse(document.documentElement.getAttribute('data-ext-state') || '{}');"
                        L" return (st.portReply === 'port-from-content-ack' &&"
                        L" st.portSender === '" + ids + L"' &&"
                        L" st.portDisc === true && st.tabConnect === 'bg-port' &&"
                        L" st.tabReply === 'tab-connect:bg-port-cs') ? 'ext-ports-ok' :"
                        L" JSON.stringify(st); })()";
                    std::wstring portCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* pSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(portCheckScript.c_str(), pSd);
                        wait_until([&]{ return pSd->done; }, 5000);
                        if (pSd->done && pSd->succeeded) portCheckJson = pSd->json;
                        bool ok = contains(portCheckJson, L"ext-ports-ok");
                        pSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(portCheckJson, L"ext-ports-ok"),
                          L"Extension runtime/tabs ports messaging and disconnect", portCheckJson);

                    // Isolated content-script subframe frame id propagation.
                    ScriptResultDone* isoCreate = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"(function(){var f=document.createElement('iframe');f.name='isoFrame';"
                        L"f.onload=()=>{window.isoLoaded=true;};"
                        L"f.src='https://ext.test/frame-isolated.html';document.body.appendChild(f);return 'added';})()", isoCreate);
                    wait_until([&]{ return isoCreate->done; }, 5000);
                    isoCreate->Release();
                    std::wstring isoCheckJson;
                    for (int attempt = 0; attempt < 80; attempt++) {
                        ScriptResultDone* is = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            // not before its page is there: Chromium keeps the window of an empty
                            // iframe that was looked into, and runs no new document scripts in it
                            L"(() => { if (!window.isoLoaded) return 'loading';"
                            L" const f=document.querySelector('iframe[name=isoFrame]');"
                            L" const st=JSON.parse(document.documentElement.getAttribute('data-ext-state') || '{}');"
                            L" if (!f || !f.contentDocument) return JSON.stringify({wait:true});"
                            L" const fs=JSON.parse(f.contentDocument.documentElement.getAttribute('data-ext-state') || '{}');"
                            L" const child=fs.reply && fs.reply.senderFrameId;"
                            L" const parent=st.reply && st.reply.senderFrameId;"
                            L" return (typeof child === 'number' && child > 0 && parent === 0) ? 'iso-frame-fid-ok' :"
                            L" JSON.stringify({parent:parent, child:child, childState:fs, parentState:st}); })()", is);
                        wait_until([&]{ return is->done; }, 5000);
                        if (is->done && is->succeeded) isoCheckJson = is->json;
                        bool ok = contains(isoCheckJson, L"iso-frame-fid-ok");
                        is->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(isoCheckJson, L"iso-frame-fid-ok"),
                          L"Extension isolated content-script subframe frame id", isoCheckJson);

                    // chrome.webRequest onBeforeRequest / onCompleted events.
                    wv22->SetVirtualHostNameToFolderMapping(L"webreq.test", extweb.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                    wv->Navigate(L"https://webreq.test/webrequest.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"WEBREQ_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    std::wstring wrCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        std::string st = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        bool ok = st.find("\"wrBefore\":\"https://webreq.test/webrequest.html\"") != std::string::npos &&
                                  st.find("\"wrCompleted\":\"https://webreq.test/webrequest.html\"") != std::string::npos &&
                                  st.find("\"wrType\":\"main_frame\"") != std::string::npos &&
                                  st.find("\"wrStatus\":200") != std::string::npos;
                        if (ok) { wrCheckJson = L"webrequest-ok"; break; }
                        wrCheckJson = std::wstring(st.begin(), st.end());
                        pump_ms(100);
                    }
                    check(contains(wrCheckJson, L"webrequest-ok"),
                          L"Extension chrome.webRequest onBeforeRequest/onCompleted events", wrCheckJson);

                    std::wstring wrLifecycleJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        std::string st = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        bool ok = st.find("\"wrBeforeSend\":\"https://webreq.test/webrequest.html\"") != std::string::npos &&
                                  st.find("\"wrSendHeaders\":\"https://webreq.test/webrequest.html\"") != std::string::npos &&
                                  st.find("\"wrHeadersReceived\":200") != std::string::npos &&
                                  st.find("\"wrResponseStarted\":200") != std::string::npos;
                        if (ok) { wrLifecycleJson = L"wr-lifecycle-ok"; break; }
                        wrLifecycleJson = std::wstring(st.begin(), st.end());
                        pump_ms(100);
                    }
                    check(contains(wrLifecycleJson, L"wr-lifecycle-ok"),
                          L"Extension webRequest onBeforeSendHeaders/onSendHeaders/onHeadersReceived/onResponseStarted events",
                          wrLifecycleJson);

                    // webRequest blocking redirect + cancel.
                    wv->Navigate(L"https://ext.test/wq-redirect-src.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"DNR_REDIRECTED") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(150);
                    ScriptResultDone* wrRedirSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"document.title", wrRedirSd);
                    wait_until([&]{ return wrRedirSd->done; }, 5000);
                    check(wrRedirSd->done && wrRedirSd->succeeded && contains(wrRedirSd->json, L"DNR_REDIRECTED"),
                          L"Extension webRequest blocking redirect", wrRedirSd->json);
                    wrRedirSd->Release();
                    ScriptResultDone* wrCancelStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__wqBlocked='pending'; fetch('https://ext.test/wq-blocked.txt')"
                        L".then(function(r){return r.text();}).then(function(t){window.__wqBlocked='loaded:'+t;},"
                        L" function(){window.__wqBlocked='blocked';}); 'started'", wrCancelStart);
                    wait_until([&]{ return wrCancelStart->done; }, 5000);
                    wrCancelStart->Release();
                    std::wstring wrCancelJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* cs = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__wqBlocked === 'blocked' ? 'wr-cancel-ok' : String(window.__wqBlocked))()", cs);
                        wait_until([&]{ return cs->done; }, 5000);
                        if (cs->done && cs->succeeded) wrCancelJson = cs->json;
                        bool ok = contains(wrCancelJson, L"wr-cancel-ok");
                        cs->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(wrCancelJson, L"wr-cancel-ok"),
                          L"Extension webRequest blocking cancel", wrCancelJson);

                    // webRequest blocking onHeadersReceived response header modification.
                    ScriptResultDone* resHdrStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__wqResHdr='pending';"
                        L"fetch('https://ext.test/wq-reshdr.txt').then(function(r){"
                        L"  window.__wqResHdrStatus=r.status; window.__wqResHdrVal=r.headers.get('X-WR-Added');"
                        L"  return r.text();"
                        L"}).then(function(t){ window.__wqResHdr='ok:'+window.__wqResHdrVal+':'+t+':'+window.__wqResHdrStatus; },"
                        L" function(){ window.__wqResHdr='blocked'; }); 'started'", resHdrStart);
                    wait_until([&]{ return resHdrStart->done; }, 5000);
                    resHdrStart->Release();
                    std::wstring resHdrJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* rs = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__wqResHdr === 'ok:yes:reshdrbody:200' ? 'wr-reshdr-ok' : String(window.__wqResHdr))()", rs);
                        wait_until([&]{ return rs->done; }, 5000);
                        if (rs->done && rs->succeeded) resHdrJson = rs->json;
                        bool ok = contains(resHdrJson, L"wr-reshdr-ok");
                        rs->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(resHdrJson, L"wr-reshdr-ok"),
                          L"Extension webRequest blocking onHeadersReceived response header modification", resHdrJson);

                    // webRequest blocking onHeadersReceived cancel.
                    ScriptResultDone* resCancelStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__wqResCancel='pending'; fetch('https://ext.test/wq-rescancel.txt')"
                        L".then(function(r){return r.text();}).then(function(t){window.__wqResCancel='loaded:'+t;},"
                        L" function(){window.__wqResCancel='blocked';}); 'started'", resCancelStart);
                    wait_until([&]{ return resCancelStart->done; }, 5000);
                    resCancelStart->Release();
                    std::wstring resCancelJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* rc = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__wqResCancel === 'blocked' ? 'wr-rescancel-ok' : String(window.__wqResCancel))()", rc);
                        wait_until([&]{ return rc->done; }, 5000);
                        if (rc->done && rc->succeeded) resCancelJson = rc->json;
                        bool ok = contains(resCancelJson, L"wr-rescancel-ok");
                        rc->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(resCancelJson, L"wr-rescancel-ok"),
                          L"Extension webRequest blocking onHeadersReceived cancel", resCancelJson);

                    // webRequest blocking onHeadersReceived redirect.
                    wv->Navigate(L"https://ext.test/wq-resredirect-src.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"WR_RES_REDIRECTED") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(100);
                    ScriptResultDone* resRedirSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"document.title", resRedirSd);
                    wait_until([&]{ return resRedirSd->done; }, 5000);
                    check(resRedirSd->done && resRedirSd->succeeded && contains(resRedirSd->json, L"WR_RES_REDIRECTED"),
                          L"Extension webRequest blocking onHeadersReceived redirect", resRedirSd->json);
                    resRedirSd->Release();

                    // Real HTTP proxy path: intermediate redirect headers, cookies and large body.
                    wv->Navigate(L"http://127.0.0.1:18765/proxy-redirect1");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"PROXY_FINAL") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    std::string proxy_state;
                    bool proxy_hops_ok = false;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        proxy_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        if (proxy_state.find("\"wrProxyHop1\":302") != std::string::npos &&
                            proxy_state.find("\"wrProxyHop2\":302") != std::string::npos &&
                            proxy_state.find("\"wrProxyFinal\":200") != std::string::npos) {
                            proxy_hops_ok = true;
                            break;
                        }
                        pump_ms(100);
                    }
                    check(proxy_hops_ok, L"Extension webRequest proxy intermediate redirect headers",
                          std::wstring(proxy_state.begin(), proxy_state.end()));

                    ScriptResultDone* proxyFetch = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__proxyFetch='pending';"
                        L"(async function(){ try {"
                        L"  document.cookie='proxytoken=abc123; path=/';"
                        L"  var r=await fetch('/proxy-final');"
                        L"  var finalHeader=r.headers.get('X-Proxy-Added');"
                        L"  var finalText=await r.text();"
                        L"  var c=await fetch('/proxy-cookie', {credentials:'include'});"
                        L"  var cookieText=await c.text();"
                        L"  var b=await fetch('/proxy-big');"
                        L"  var bigText=await b.text();"
                        L"  window.__proxyFetch=JSON.stringify({finalHeader:finalHeader,"
                        L"    finalHasTitle: finalText.indexOf('PROXY_FINAL') >= 0, cookie: cookieText,"
                        L"    bigLen: bigText.length, bigHead: bigText.slice(0,16), bigTail: bigText.slice(-16)});"
                        L"} catch(e) { window.__proxyFetch='err:'+e; } })(); 'started'", proxyFetch);
                    wait_until([&]{ return proxyFetch->done; }, 5000);
                    proxyFetch->Release();
                    std::wstring proxyFetchJson;
                    bool proxy_fetch_ok = false;
                    for (int attempt = 0; attempt < 100; attempt++) {
                        ScriptResultDone* pf = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"(() => String(window.__proxyFetch))()", pf);
                        wait_until([&]{ return pf->done; }, 5000);
                        if (pf->done && pf->succeeded) proxyFetchJson = pf->json;
                        bool ok = contains(proxyFetchJson, L"\\\"bigLen\\\":2097152") &&
                                  contains(proxyFetchJson, L"\\\"finalHeader\\\":\\\"yes\\\"") &&
                                  contains(proxyFetchJson, L"\\\"finalHasTitle\\\":true") &&
                                  contains(proxyFetchJson, L"proxytoken=abc123") &&
                                  contains(proxyFetchJson, L"\\\"bigHead\\\":\\\"0123456789ABCDEF\\\"") &&
                                  contains(proxyFetchJson, L"\\\"bigTail\\\":\\\"0123456789ABCDEF\\\"");
                        pf->Release();
                        if (ok) { proxy_fetch_ok = true; break; }
                        pump_ms(100);
                    }
                    proxy_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                    bool proxy_events_ok = proxy_state.find("\"wrProxyBig\":200") != std::string::npos &&
                                           proxy_state.find("\"wrProxyCookie\":200") != std::string::npos;
                    check(proxy_fetch_ok && proxy_events_ok,
                          L"Extension webRequest proxy response headers, cookies and large body",
                          proxyFetchJson + L" | " + std::wstring(proxy_state.begin(), proxy_state.end()));

                    // Streamed response: first chunk must reach the renderer long before
                    // the server finishes the 2-second delayed body.
                    ScriptResultDone* streamStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__proxyStream='pending';"
                        L"(async function(){ try {"
                        L"  var t0=performance.now();"
                        L"  var r=await fetch('/proxy-stream', {cache:'no-store'});"
                        L"  var hdr=r.headers.get('X-Proxy-Added');"
                        L"  var st=r.status;"
                        L"  var reader=r.body.getReader();"
                        L"  var decoder=new TextDecoder();"
                        L"  var firstText='', allText='', firstMs=-1;"
                        L"  for (;;) {"
                        L"    var part=await reader.read();"
                        L"    if (part.done) break;"
                        L"    var s=decoder.decode(part.value, {stream:true});"
                        L"    if (firstMs < 0) { firstText=s; firstMs=performance.now()-t0; }"
                        L"    allText += s;"
                        L"  }"
                        L"  allText += decoder.decode();"
                        L"  window.__proxyStream=JSON.stringify({status:st,header:hdr,firstText:firstText,"
                        L"    allText:allText,firstMs:Math.round(firstMs),totalMs:Math.round(performance.now()-t0)});"
                        L"} catch(e) { window.__proxyStream='err:'+e; } })(); 'started'", streamStart);
                    wait_until([&]{ return streamStart->done; }, 5000);
                    streamStart->Release();
                    std::wstring streamJson;
                    bool proxy_stream_ok = false;
                    for (int attempt = 0; attempt < 120; attempt++) {
                        ScriptResultDone* ps = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"(() => String(window.__proxyStream))()", ps);
                        wait_until([&]{ return ps->done; }, 5000);
                        if (ps->done && ps->succeeded) streamJson = ps->json;
                        bool started_ok = contains(streamJson, L"STREAM_FIRST") &&
                                          contains(streamJson, L"STREAM_SECONDSTREAM_LAST") &&
                                          contains(streamJson, L"\\\"status\\\":200") &&
                                          contains(streamJson, L"\\\"header\\\":\\\"yes\\\"");
                        int first_ms = -1, total_ms = -1;
                        size_t fp = streamJson.find(L"firstMs\\\":");
                        if (fp != std::wstring::npos) first_ms = _wtoi(streamJson.c_str() + fp + 10);
                        size_t tp = streamJson.find(L"totalMs\\\":");
                        if (tp != std::wstring::npos) total_ms = _wtoi(streamJson.c_str() + tp + 10);
                        bool timing_ok = first_ms >= 0 && first_ms < 1200 && total_ms >= 1700 &&
                                         (total_ms - first_ms) >= 1000;
                        ps->Release();
                        if (started_ok && timing_ok) { proxy_stream_ok = true; break; }
                        pump_ms(100);
                    }
                    proxy_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                    bool stream_event_ok = proxy_state.find("\"wrProxyStream\":200") != std::string::npos;
                    check(proxy_stream_ok && stream_event_ok,
                          L"Extension webRequest proxy streamed response chunks arrive incrementally",
                          streamJson + L" | " + std::wstring(proxy_state.begin(), proxy_state.end()));

                    // Proxied Range requests: CEF's stream reader calls Skip(offset); the
                    // proxy must skip both ignored-Range (200) and honored-Range (206) bodies.
                    wv->Navigate(L"http://127.0.0.1:18765/proxy-page");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"PROXY_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    ScriptResultDone* rangeStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__proxyRange='pending';"
                        L"(async function(){ try {"
                        L"  var r1=await fetch('/proxy-range', {headers:{'Range':'bytes=1000003-'}, cache:'no-store'});"
                        L"  var s1=r1.status; var t1=await r1.text();"
                        L"  var r2=await fetch('/proxy-range-206', {headers:{'Range':'bytes=1000-'}, cache:'no-store'});"
                        L"  var s2=r2.status; var cr2=r2.headers.get('Content-Range'); var t2=await r2.text();"
                        L"  var r3=await fetch('/proxy-range-multi', {headers:{'Range':'bytes=100-199,1000-1099'}, cache:'no-store'});"
                        L"  var s3=r3.status; var ct3=r3.headers.get('Content-Type'); var t3=await r3.text();"
                        L"  var r4=await fetch('/proxy-range-ignore-multi', {headers:{'Range':'bytes=100-199,1000-1099'}, cache:'no-store'});"
                        L"  var s4=r4.status; var ct4=r4.headers.get('Content-Type'); var t4=await r4.text();"
                        L"  var r5=await fetch('/proxy-range-overlap', {headers:{'Range':'bytes=100-250,150-300'}, cache:'no-store'});"
                        L"  var s5=r5.status; var ct5=r5.headers.get('Content-Type'); var t5=await r5.text();"
                        L"  var r6=await fetch('/proxy-range-unknown', {headers:{'Range':'bytes=100-199,1000-'}, cache:'no-store'});"
                        L"  var s6=r6.status; var ct6=r6.headers.get('Content-Type'); var t6=await r6.text();"
                        L"  var r7=await fetch('/proxy-range-gzip', {headers:{'Range':'bytes=100-199,1000-'}, cache:'no-store'});"
                        L"  var s7=r7.status; var ct7=r7.headers.get('Content-Type'); var t7=await r7.text();"
                        L"  var r8=await fetch('/proxy-range-spool', {headers:{'Range':'bytes=100-199,4194304-5242879'}, cache:'no-store'});"
                        L"  var s8=r8.status; var ct8=r8.headers.get('Content-Type'); var t8=await r8.text();"
                        L"  window.__proxyRange=JSON.stringify({s1:s1, len1:t1.length, head1:t1.slice(0,16),"
                        L"    tail1:t1.slice(-16), s2:s2, cr2:cr2, len2:t2.length, head2:t2.slice(0,16),"
                        L"    tail2:t2.slice(-16), s3:s3, ct3:ct3, len3:t3.length,"
                        L"    hasBoundary:t3.indexOf('--WV2BOUNDARY--') >= 0,"
                        L"    hasP1:t3.indexOf('456789ABCDEF0123') >= 0, hasP2:t3.indexOf('89ABCDEF01234567') >= 0,"
                        L"    crP1:t3.indexOf('Content-Range: bytes 100-199/2000') >= 0,"
                        L"    crP2:t3.indexOf('Content-Range: bytes 1000-1099/2000') >= 0,"
                        L"    s4:s4, ct4:ct4, len4:t4.length,"
                        L"    synthBoundary:t4.indexOf('--WV2PROXYBOUNDARY--') >= 0,"
                        L"    synthCt:t4.indexOf('Content-Type: text/plain') >= 0,"
                        L"    synthCr1:t4.indexOf('Content-Range: bytes 100-199/2097152') >= 0,"
                        L"    synthCr2:t4.indexOf('Content-Range: bytes 1000-1099/2097152') >= 0,"
                        L"    synthP1:t4.indexOf('456789ABCDEF0123') >= 0,"
                        L"    synthP2:t4.indexOf('89ABCDEF01234567') >= 0,"
                        L"    s5:s5, ct5:ct5, oBoundary:t5.indexOf('--WV2PROXYBOUNDARY--') >= 0,"
                        L"    oCr1:t5.indexOf('Content-Range: bytes 100-250/2097152') >= 0,"
                        L"    oCr2:t5.indexOf('Content-Range: bytes 150-300/2097152') >= 0,"
                        L"    oP1:t5.indexOf('456789ABCDEF0123') >= 0,"
                        L"    oP2:t5.indexOf('6789ABCDEF012345') >= 0,"
                        L"    s6:s6, ct6:ct6, uBoundary:t6.indexOf('--WV2PROXYBOUNDARY--') >= 0,"
                        L"    uCr1:t6.indexOf('Content-Range: bytes 100-199/2000') >= 0,"
                        L"    uCr2:t6.indexOf('Content-Range: bytes 1000-1999/2000') >= 0,"
                        L"    uP1:t6.indexOf('456789ABCDEF0123') >= 0,"
                        L"    uP2:t6.indexOf('89ABCDEF01234567') >= 0,"
                        L"    uTail:t6.endsWith('0123456789ABCDEF\\r\\n--WV2PROXYBOUNDARY--\\r\\n'),"
                        L"    s7:s7, gBoundary:t7.indexOf('--WV2PROXYBOUNDARY--') >= 0,"
                        L"    gCr1:t7.indexOf('Content-Range: bytes 100-199/2097152') >= 0,"
                        L"    gCr2:t7.indexOf('Content-Range: bytes 1000-2097151/2097152') >= 0,"
                        L"    gP1:t7.indexOf('456789ABCDEF0123') >= 0,"
                        L"    gP2:t7.indexOf('89ABCDEF01234567') >= 0,"
                        L"    gTail:t7.endsWith('0123456789ABCDEF\\r\\n--WV2PROXYBOUNDARY--\\r\\n'),"
                        L"    s8:s8, len8:t8.length,"
                        L"    spBoundary:t8.indexOf('--WV2PROXYBOUNDARY--') >= 0,"
                        L"    spCr1:t8.indexOf('Content-Range: bytes 100-199/5242880') >= 0,"
                        L"    spCr2:t8.indexOf('Content-Range: bytes 4194304-5242879/5242880') >= 0,"
                        L"    spP1:t8.indexOf('456789ABCDEF0123') >= 0,"
                        L"    spP2:t8.indexOf('0123456789ABCDEF') >= 0,"
                        L"    spLen:t8.length > 1048576,"
                        L"    spTail:t8.endsWith('0123456789ABCDEF\\r\\n--WV2PROXYBOUNDARY--\\r\\n')});"
                        L"} catch(e) { window.__proxyRange='err:'+e; } })(); 'started'", rangeStart);
                    wait_until([&]{ return rangeStart->done; }, 5000);
                    rangeStart->Release();
                    std::wstring rangeJson;
                    bool range_body_ok = false;
                    for (int attempt = 0; attempt < 120; attempt++) {
                        ScriptResultDone* pr = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"(() => String(window.__proxyRange))()", pr);
                        wait_until([&]{ return pr->done; }, 5000);
                        if (pr->done && pr->succeeded) rangeJson = pr->json;
                        bool ok = contains(rangeJson, L"\\\"s1\\\":200") &&
                                  contains(rangeJson, L"\\\"len1\\\":1097149") &&
                                  contains(rangeJson, L"\\\"head1\\\":\\\"3456789ABCDEF012\\\"") &&
                                  contains(rangeJson, L"\\\"tail1\\\":\\\"0123456789ABCDEF\\\"") &&
                                  contains(rangeJson, L"\\\"s2\\\":206") &&
                                  contains(rangeJson, L"\\\"len2\\\":64536") &&
                                  contains(rangeJson, L"\\\"head2\\\":\\\"89ABCDEF01234567\\\"") &&
                                  contains(rangeJson, L"\\\"tail2\\\":\\\"0123456789ABCDEF\\\"") &&
                                  contains(rangeJson, L"bytes 1000-65535/65536") &&
                                  contains(rangeJson, L"\\\"s3\\\":206") &&
                                  contains(rangeJson, L"multipart/byteranges; boundary=WV2BOUNDARY") &&
                                  contains(rangeJson, L"\\\"hasBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"hasP1\\\":true") &&
                                  contains(rangeJson, L"\\\"hasP2\\\":true") &&
                                  contains(rangeJson, L"\\\"crP1\\\":true") &&
                                  contains(rangeJson, L"\\\"crP2\\\":true") &&
                                  contains(rangeJson, L"\\\"s4\\\":206") &&
                                  contains(rangeJson, L"multipart/byteranges; boundary=WV2PROXYBOUNDARY") &&
                                  contains(rangeJson, L"\\\"synthBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"synthCt\\\":true") &&
                                  contains(rangeJson, L"\\\"synthCr1\\\":true") &&
                                  contains(rangeJson, L"\\\"synthCr2\\\":true") &&
                                  contains(rangeJson, L"\\\"synthP1\\\":true") &&
                                  contains(rangeJson, L"\\\"synthP2\\\":true") &&
                                  contains(rangeJson, L"\\\"s5\\\":206") &&
                                  contains(rangeJson, L"\\\"oBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"oCr1\\\":true") &&
                                  contains(rangeJson, L"\\\"oCr2\\\":true") &&
                                  contains(rangeJson, L"\\\"oP1\\\":true") &&
                                  contains(rangeJson, L"\\\"oP2\\\":true") &&
                                  contains(rangeJson, L"\\\"s6\\\":206") &&
                                  contains(rangeJson, L"\\\"uBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"uCr1\\\":true") &&
                                  contains(rangeJson, L"\\\"uCr2\\\":true") &&
                                  contains(rangeJson, L"\\\"uP1\\\":true") &&
                                  contains(rangeJson, L"\\\"uP2\\\":true") &&
                                  contains(rangeJson, L"\\\"uTail\\\":true") &&
                                  contains(rangeJson, L"\\\"s7\\\":206") &&
                                  contains(rangeJson, L"\\\"gBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"gCr1\\\":true") &&
                                  contains(rangeJson, L"\\\"gCr2\\\":true") &&
                                  contains(rangeJson, L"\\\"gP1\\\":true") &&
                                  contains(rangeJson, L"\\\"gP2\\\":true") &&
                                  contains(rangeJson, L"\\\"gTail\\\":true") &&
                                  contains(rangeJson, L"\\\"s8\\\":206") &&
                                  contains(rangeJson, L"\\\"spBoundary\\\":true") &&
                                  contains(rangeJson, L"\\\"spCr1\\\":true") &&
                                  contains(rangeJson, L"\\\"spCr2\\\":true") &&
                                  contains(rangeJson, L"\\\"spP1\\\":true") &&
                                  contains(rangeJson, L"\\\"spP2\\\":true") &&
                                  contains(rangeJson, L"\\\"spLen\\\":true") &&
                                  contains(rangeJson, L"\\\"spTail\\\":true");
                        pr->Release();
                        if (ok) { range_body_ok = true; break; }
                        if (rangeJson.find(L"err:") != std::wstring::npos) break;
                        pump_ms(100);
                    }
                    proxy_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                    bool range_events_ok = proxy_state.find("\"wrProxyRange\":200") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRange206\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeMulti\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeSynth\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeOverlap\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeUnknown\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeGzip\":206") != std::string::npos &&
                                           proxy_state.find("\"wrProxyRangeSpool\":206") != std::string::npos;
                    std::string range_host_log = read_host_log_env();
                    bool synth_logged = range_host_log.find("proxy_multipart_synth") != std::string::npos;
                    bool overlap_logged = range_host_log.find(
                        "proxy_multipart_synth url=http://127.0.0.1:18765/proxy-range-overlap total=2097152 parts=2 boundary=WV2PROXYBOUNDARY mode=buffered") != std::string::npos;
                    bool unknown_logged = range_host_log.find(
                        "proxy_multipart_synth_done url=http://127.0.0.1:18765/proxy-range-unknown total=2000 parts=2") != std::string::npos;
                    bool gzip_logged = range_host_log.find(
                        "proxy_multipart_synth url=http://127.0.0.1:18765/proxy-range-gzip total=-1 parts=2 boundary=WV2PROXYBOUNDARY mode=buffered encoded=1") != std::string::npos &&
                        range_host_log.find(
                        "proxy_multipart_synth_done url=http://127.0.0.1:18765/proxy-range-gzip total=2097152 parts=2") != std::string::npos;
                    bool spool_logged = range_host_log.find(
                        "proxy_multipart_spool url=http://127.0.0.1:18765/proxy-range-spool") != std::string::npos &&
                        range_host_log.find(
                        "proxy_multipart_spool_finalize url=http://127.0.0.1:18765/proxy-range-spool total=5242880 parts=2") != std::string::npos &&
                        range_host_log.find(
                        "proxy_multipart_synth_done url=http://127.0.0.1:18765/proxy-range-spool total=5242880 parts=2") != std::string::npos;
                    check(range_body_ok && range_events_ok,
                          L"Extension webRequest proxy Range/Skip handling (full, partial, multipart and synthesized parts)",
                          rangeJson + L" | " + std::wstring(proxy_state.begin(), proxy_state.end()));
                    check(range_body_ok && synth_logged,
                          L"Extension webRequest proxy synthesizes multipart Range parts from full upstream body",
                          rangeJson + L" | log=" + std::to_wstring(synth_logged ? 1 : 0));
                    check(range_body_ok && overlap_logged && unknown_logged,
                          L"Extension webRequest proxy multipart Range synthesis supports overlapping and unknown-length bodies",
                          rangeJson + L" | overlap_log=" + std::to_wstring(overlap_logged ? 1 : 0) +
                          L" unknown_log=" + std::to_wstring(unknown_logged ? 1 : 0));
                    check(range_body_ok && gzip_logged,
                          L"Extension webRequest proxy multipart Range synthesis decodes compressed upstream body",
                          rangeJson + L" | gzip_log=" + std::to_wstring(gzip_logged ? 1 : 0));
                    check(range_body_ok && spool_logged,
                          L"Extension webRequest proxy multipart Range synthesis spools large bodies to disk",
                          rangeJson + L" | spool_log=" + std::to_wstring(spool_logged ? 1 : 0));

                    // BasicAuthenticationRequested must also fire for requests served
                    // through the webRequest response proxy, including cancel.
                    ICoreWebView2_10* wv10 = nullptr;
                    if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_10, (void**)&wv10)) && wv10) {
                        BasicAuthHandler* bah = new BasicAuthHandler();
                        EventRegistrationToken baTok = {};
                        HRESULT baReg = wv10->add_BasicAuthenticationRequested(bah, &baTok);
                        wv->Navigate(L"http://127.0.0.1:18765/proxy-auth");
                        bool auth_title_ok = wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"PROXY_AUTH_OK") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        check(baReg == S_OK && auth_title_ok && bah->count >= 1 && bah->didRespond &&
                                  contains(bah->uri, L"http://127.0.0.1:18765/proxy-auth") &&
                                  bah->challenge == L"wv2proxy" && bah->responseGettersOk &&
                                  bah->deferralOk && bah->doubleCompleteOk,
                              L"BasicAuthenticationRequested credentials through proxy",
                              L"count=" + std::to_wstring(bah->count) + L" title=" +
                              std::to_wstring(auth_title_ok ? 1 : 0) + L" uri=" + bah->uri +
                              L" challenge=" + bah->challenge +
                              L" respGet=" + std::to_wstring(bah->responseGettersOk ? 1 : 0) +
                              L" defer=" + std::to_wstring(bah->deferralOk && bah->doubleCompleteOk ? 1 : 0));
                        bah->cancelMode = true;
                        bah->didCancel = false;
                        int before_cancel = bah->count;
                        wv->Navigate(L"http://127.0.0.1:18765/proxy-auth-deny");
                        bool cancel_seen = wait_until([&]{
                            return bah->didCancel && bah->count > before_cancel;
                        }, 8000);
                        check(cancel_seen, L"BasicAuthenticationRequested cancel through proxy",
                              L"count=" + std::to_wstring(bah->count) + L" challenge=" + bah->challenge);

                        // Extension chrome.webRequest.onAuthRequired supplies credentials
                        // (sync return), supports callback style, and can cancel without
                        // falling through to WebView2 BasicAuthenticationRequested.
                        int auth_count_before_ext = bah->count;
                        wv->Navigate(L"http://127.0.0.1:18765/proxy-auth-ext");
                        bool auth_ext_title_ok = wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"PROXY_AUTH_OK") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        std::string auth_ext_state;
                        bool auth_ext_state_ok = false;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            auth_ext_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (auth_ext_state.find("\"wrAuthUrl\":\"http://127.0.0.1:18765/proxy-auth-ext\"") != std::string::npos &&
                                auth_ext_state.find("\"wrAuthRealm\":\"wv2proxyauth\"") != std::string::npos &&
                                auth_ext_state.find("\"wrAuthScheme\":\"basic\"") != std::string::npos &&
                                auth_ext_state.find("\"wrAuthIsProxy\":false") != std::string::npos &&
                                auth_ext_state.find("\"wrAuthHost\":\"127.0.0.1\"") != std::string::npos &&
                                auth_ext_state.find("\"wrAuthPort\":18765") != std::string::npos) {
                                auth_ext_state_ok = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        check(auth_ext_title_ok && auth_ext_state_ok && bah->count == auth_count_before_ext,
                              L"Extension webRequest.onAuthRequired supplies credentials",
                              L"title=" + std::to_wstring(auth_ext_title_ok ? 1 : 0) +
                              L" webview2_events=" + std::to_wstring(bah->count - auth_count_before_ext) +
                              L" | " + std::wstring(auth_ext_state.begin(), auth_ext_state.end()));

                        wv->Navigate(L"http://127.0.0.1:18765/proxy-auth-ext-cb");
                        bool auth_cb_title_ok = wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"PROXY_AUTH_OK") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        std::string auth_cb_state;
                        bool auth_cb_state_ok = false;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            auth_cb_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (auth_cb_state.find("\"wrAuthCbUrl\":\"http://127.0.0.1:18765/proxy-auth-ext-cb\"") != std::string::npos &&
                                auth_cb_state.find("\"wrAuthRealm\":\"wv2proxyauthcb\"") != std::string::npos) {
                                auth_cb_state_ok = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        check(auth_cb_title_ok && auth_cb_state_ok && bah->count == auth_count_before_ext,
                              L"Extension webRequest.onAuthRequired callback-style credentials",
                              L"title=" + std::to_wstring(auth_cb_title_ok ? 1 : 0) +
                              L" webview2_events=" + std::to_wstring(bah->count - auth_count_before_ext) +
                              L" | " + std::wstring(auth_cb_state.begin(), auth_cb_state.end()));

                        wv->Navigate(L"http://127.0.0.1:18765/proxy-auth-ext-cancel");
                        std::string auth_cancel_state;
                        bool auth_cancel_state_ok = false;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            auth_cancel_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (auth_cancel_state.find("\"wrAuthCancelUrl\":\"http://127.0.0.1:18765/proxy-auth-ext-cancel\"") != std::string::npos) {
                                auth_cancel_state_ok = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        pump_ms(300);
                        LPWSTR cancel_title = nullptr;
                        wv->get_DocumentTitle(&cancel_title);
                        bool cancel_title_ok = !cancel_title || wcscmp(cancel_title, L"PROXY_AUTH_OK") != 0;
                        if (cancel_title) CoTaskMemFree(cancel_title);
                        check(auth_cancel_state_ok && cancel_title_ok && bah->count == auth_count_before_ext,
                              L"Extension webRequest.onAuthRequired cancel",
                              L"title_ok=" + std::to_wstring(cancel_title_ok ? 1 : 0) +
                              L" webview2_events=" + std::to_wstring(bah->count - auth_count_before_ext) +
                              L" | " + std::wstring(auth_cancel_state.begin(), auth_cancel_state.end()));

                        pump_ms(300);
                        wv10->remove_BasicAuthenticationRequested(baTok);
                        wv10->Release();
                        bah->Release();
                    } else {
                        check(false, L"BasicAuthenticationRequested interface available", L"");
                    }

                    // webRequest blocking onBeforeSendHeaders modification observed by WebResourceRequested.
                    wv22->ClearVirtualHostNameToFolderMapping(L"webreq.test");
                    ResourceHandler* hdrRh = new ResourceHandler(); hdrRh->env = env; env->AddRef();
                    EventRegistrationToken hdrTok = {};
                    wv->add_WebResourceRequested(hdrRh, &hdrTok);
                    wv->AddWebResourceRequestedFilter(L"https://webreq.test/wq-*header*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                    wv->Navigate(L"https://webreq.test/wq-header");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"RES2") == 0 && hdrRh->count >= 1;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    hdrRh->sawHeader = hdrRh->sawHeader && hdrRh->sawAsyncHeader == false;
                    bool sync_hdr_ok = hdrRh->sawHeader;
                    hdrRh->sawHeader = false;
                    wv->Navigate(L"https://webreq.test/wq-async-header");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"RES2") == 0 && hdrRh->count >= 2 && hdrRh->sawAsyncHeader;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    check(hdrRh->count >= 2 && sync_hdr_ok && hdrRh->sawAsyncHeader,
                          L"Extension webRequest blocking header modification (sync + Promise)",
                          L"count=" + std::to_wstring(hdrRh->count) + L" sync=" + std::to_wstring(sync_hdr_ok) +
                          L" async=" + std::to_wstring(hdrRh->sawAsyncHeader));
                    wv->remove_WebResourceRequested(hdrTok);
                    wv->RemoveWebResourceRequestedFilter(L"https://webreq.test/wq-*header*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                    env->Release();
                    hdrRh->Release();

                    // Chrome-extension popup page + chrome.tabs/chrome.windows methods.
                    std::wstring popup_url = L"chrome-extension://" + ids + L"/popup.html";
                    wv->Navigate(popup_url.c_str());
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"POPUP_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(300);
                    std::wstring popupCheckScript =
                        L"(() => { const u = 'chrome-extension://" + ids + L"';"
                        L" return (window.__popupGetUrl === u + '/popup.html' &&"
                        L" window.__popupReply === 'bg-pong:from-popup' && window.__winsCount === 1 &&"
                        L" window.__winsTabs === 1 && window.__winId === 1 && window.__currentTab &&"
                        L" window.__currentTab.url === u + '/popup.html' && window.__tabGet &&"
                        L" window.__tabGet.id === window.__currentTab.id && window.__tabUpdated &&"
                        L" window.__tabUpdated.id === window.__currentTab.id &&"
                        L" window.__createdTab && window.__createdTab.url === 'https://ext.test/created.html' &&"
                        L" window.__dupTab && window.__dupTab.id !== window.__createdTab.id &&"
                        L" window.__dupTab.url === 'https://ext.test/created.html' && window.__removedTabs === true &&"
                        L" window.__newWin && window.__newWin.id > 1 && window.__newWin.tabs &&"
                        L" window.__newWin.tabs.length === 1 && window.__newWin.tabs[0].url === 'https://ext.test/win.html' &&"
                        L" window.__winRemoved === true) ? 'ext-popup-ok' :"
                        L" JSON.stringify({url:window.__popupGetUrl, reply:window.__popupReply,"
                        L" wins:window.__winsCount, tabs:window.__winsTabs, winId:window.__winId,"
                        L" cur:window.__currentTab, get:window.__tabGet, upd:window.__tabUpdated,"
                        L" created:window.__createdTab, dup:window.__dupTab, rm:window.__removedTabs,"
                        L" nw:window.__newWin, wrm:window.__winRemoved}); })()";
                    std::wstring popupCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* pcSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(popupCheckScript.c_str(), pcSd);
                        wait_until([&]{ return pcSd->done; }, 5000);
                        if (pcSd->done && pcSd->succeeded) popupCheckJson = pcSd->json;
                        bool ok = contains(popupCheckJson, L"ext-popup-ok");
                        pcSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(popupCheckJson, L"ext-popup-ok"),
                          L"Extension popup page chrome-extension URL + tabs/windows APIs", popupCheckJson);

                    // chrome.contextMenus integration: extension items appear in the native
                    // CEF context menu model and native selection dispatches onClicked.
                    {
                        ScriptResultDone* cmInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__ctxReady=false; chrome.contextMenus.removeAll(function(){"
                            L" chrome.contextMenus.create({id:'ctx-item-1', title:'Extension Menu Item', contexts:['page']}, function(){"
                            L"  chrome.contextMenus.create({id:'ctx-check-1', title:'Extension Check', type:'checkbox', checked:false, contexts:['page']}, function(){"
                            L"   window.__ctxReady=true; }); }); }); 'ok'", cmInit);
                        wait_until([&]{ return cmInit->done; }, 5000);
                        cmInit->Release();
                        for (int attempt = 0; attempt < 50; attempt++) {
                            ScriptResultDone* cr = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"window.__ctxReady === true ? 'y' : 'n'", cr);
                            wait_until([&]{ return cr->done; }, 5000);
                            bool ready = cr->done && cr->succeeded && contains(cr->json, L"y");
                            cr->Release();
                            if (ready) break;
                            pump_ms(100);
                        }
                        ICoreWebView2_11* wv11 = nullptr;
                        bool cmreg = SUCCEEDED(wv22->QueryInterface(IID_ICoreWebView2_11, (void**)&wv11)) && wv11;
                        ExtensionContextMenuCheck* cmh = new ExtensionContextMenuCheck();
                        EventRegistrationToken cmtok = {};
                        if (cmreg) cmreg = SUCCEEDED(wv11->add_ContextMenuRequested(cmh, &cmtok));
                        auto trigger_right_click = [&]() {
                            for (const wchar_t* ev : {
                                    L"{\"type\":\"mousePressed\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":2,\"clickCount\":1}",
                                    L"{\"type\":\"mouseReleased\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":0,\"clickCount\":1}"}) {
                                CdpDone* cd = new CdpDone();
                                wv22->CallDevToolsProtocolMethod(L"Input.dispatchMouseEvent", ev, cd);
                                wait_until([&]{ return cd->done; }, 3000);
                                cd->Release();
                            }
                        };
                        trigger_right_click();
                        bool got_cm = wait_until([&]{ return cmh->count > 0; }, 5000);
                        std::string stbytes;
                        bool clicked = false;
                        for (int attempt = 0; attempt < 50 && got_cm; attempt++) {
                            stbytes = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (stbytes.find("\"ctxMenuItem\":\"ctx-item-1\"") != std::string::npos &&
                                stbytes.find("\"ctxPageUrl\":\"chrome-extension://" + std::string(ids.begin(), ids.end()) + "/popup.html\"") != std::string::npos) {
                                clicked = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        check(got_cm && cmh->sawItem && cmh->selected && clicked,
                              L"Extension contextMenus native menu injection and onClicked dispatch",
                              L"events=" + std::to_wstring(cmh->count) + L" saw=" + std::to_wstring(cmh->sawItem) +
                              L" selected=" + std::to_wstring(cmh->selected) + L" clicked=" + std::to_wstring(clicked) +
                              L" storage=" + std::wstring(stbytes.begin(), stbytes.end()));

                        if (got_cm && cmh->selected) {
                            cmh->targetLabel = L"Extension Check";
                            cmh->sawItem = false;
                            cmh->selected = false;
                            int before = cmh->count;
                            trigger_right_click();
                            wait_until([&]{ return cmh->count > before; }, 5000);
                            bool checkbox_ok = false;
                            for (int attempt = 0; attempt < 50; attempt++) {
                                stbytes = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                                if (stbytes.find("\"ctxMenuItem\":\"ctx-check-1\"") != std::string::npos &&
                                    stbytes.find("\"ctxWasChecked\":false") != std::string::npos &&
                                    stbytes.find("\"ctxChecked\":true") != std::string::npos) {
                                    checkbox_ok = true;
                                    break;
                                }
                                pump_ms(100);
                            }
                            check(cmh->sawItem && cmh->selected && checkbox_ok,
                                  L"Extension contextMenus checkbox state toggle on native click",
                                  std::wstring(stbytes.begin(), stbytes.end()));
                        }
                        if (wv11) {
                            if (cmreg) wv11->remove_ContextMenuRequested(cmtok);
                            wv11->Release();
                        }
                        cmh->Release();
                        ScriptResultDone* cmClear = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"chrome.contextMenus.removeAll(); 'cleared'", cmClear);
                        wait_until([&]{ return cmClear->done; }, 5000);
                        cmClear->Release();
                    }

                    // Native X11 context-menu overlay fallback for extension items with
                    // icons: renders the icon and dispatches the selected command.
                    {
                        pump_ms(250);
                        ScriptResultDone* cmiInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__ctxIconReady=false; chrome.contextMenus.removeAll(function(){"
                            L" chrome.contextMenus.create({id:'ctx-icon-1', title:'Extension Icon Item', contexts:['page'], icons:[{path:'icon.png', size:16}]}, function(){"
                            L"  chrome.contextMenus.create({id:'ctx-icon-check', title:'Extension Icon Check', type:'checkbox', checked:false, contexts:['page'], icons:[{path:'icon.png', size:16}]}, function(){"
                            L"   window.__ctxIconReady=true; }); }); }); 'ok'", cmiInit);
                        wait_until([&]{ return cmiInit->done; }, 5000);
                        cmiInit->Release();
                        for (int attempt = 0; attempt < 50; attempt++) {
                            ScriptResultDone* cr = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"window.__ctxIconReady === true ? 'y' : 'n'", cr);
                            wait_until([&]{ return cr->done; }, 5000);
                            bool ready = cr->done && cr->succeeded && contains(cr->json, L"y");
                            cr->Release();
                            if (ready) break;
                            pump_ms(100);
                        }
                        auto right_click_icon = [&]() {
                            for (const wchar_t* ev : {
                                L"{\"type\":\"mousePressed\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":2,\"clickCount\":1}",
                                L"{\"type\":\"mouseReleased\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":0,\"clickCount\":1}"}) {
                                CdpDone* cd = new CdpDone();
                                wv22->CallDevToolsProtocolMethod(L"Input.dispatchMouseEvent", ev, cd);
                                wait_until([&]{ return cd->done; }, 3000);
                                cd->Release();
                            }
                        };
                        std::string cm_log_before = read_host_log_env();
                        right_click_icon();
                        bool overlay_seen = wait_until([&]{
                            std::string hl = read_host_log_env();
                            return hl.find("context_menu_overlay_open", cm_log_before.size()) != std::string::npos &&
                                   hl.find("label=Extension Icon Item", cm_log_before.size()) != std::string::npos;
                        }, 5000);
                        bool trig1 = write_context_menu_trigger("Extension Icon Item");
                        std::string icon_state;
                        bool icon_clicked = false;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            icon_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (icon_state.find("\"ctxMenuItem\":\"ctx-icon-1\"") != std::string::npos) {
                                icon_clicked = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        std::string cm_icon_log = read_host_log_env();
                        bool icon_render_ok = cm_icon_log.find("context_menu_icon_loaded") != std::string::npos &&
                                              cm_icon_log.find("icon.png") != std::string::npos &&
                                              cm_icon_log.find("context_menu_overlay_select") != std::string::npos &&
                                              cm_icon_log.find("label=Extension Icon Item") != std::string::npos &&
                                              cm_icon_log.find("has_icon=1") != std::string::npos;
                        check(overlay_seen && trig1 && icon_clicked && icon_render_ok,
                              L"Extension contextMenus native X11 overlay renders icons and dispatches selection",
                              std::wstring(icon_state.begin(), icon_state.end()));

                        std::string cm_log_before2 = read_host_log_env();
                        right_click_icon();
                        bool overlay2_seen = wait_until([&]{
                            std::string hl = read_host_log_env();
                            return hl.find("context_menu_overlay_open", cm_log_before2.size()) != std::string::npos &&
                                   hl.find("label=Extension Icon Check", cm_log_before2.size()) != std::string::npos;
                        }, 5000);
                        bool trig2 = write_context_menu_trigger("Extension Icon Check");
                        std::string check_state;
                        bool checkbox_overlay_ok = false;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            check_state = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                            if (check_state.find("\"ctxMenuItem\":\"ctx-icon-check\"") != std::string::npos &&
                                check_state.find("\"ctxWasChecked\":false") != std::string::npos &&
                                check_state.find("\"ctxChecked\":true") != std::string::npos) {
                                checkbox_overlay_ok = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        check(overlay2_seen && trig2 && checkbox_overlay_ok,
                              L"Extension contextMenus native X11 overlay checkbox toggle",
                              std::wstring(check_state.begin(), check_state.end()));
                        ScriptResultDone* cmiClear = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"chrome.contextMenus.removeAll(); 'cleared'", cmiClear);
                        wait_until([&]{ return cmiClear->done; }, 5000);
                        cmiClear->Release();
                    }

                    // Native built-in menu icons and observed Chromium command IDs:
                    // the overlay renders built-in icons for default CEF menu items and
                    // dispatches the clicked native Reload command.
                    {
                        wv->Navigate(L"https://ext.test/action-target.html");
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"ACTION_TARGET") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(150);
                        ScriptResultDone* nrInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(L"window.__nativeReloadAlive='yes'; 'ok'", nrInit);
                        wait_until([&]{ return nrInit->done; }, 5000);
                        nrInit->Release();
                        auto right_click_native = [&]() {
                            for (const wchar_t* ev : {
                                L"{\"type\":\"mousePressed\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":2,\"clickCount\":1}",
                                L"{\"type\":\"mouseReleased\",\"x\":30,\"y\":30,\"button\":\"right\",\"buttons\":0,\"clickCount\":1}"}) {
                                CdpDone* cd = new CdpDone();
                                wv22->CallDevToolsProtocolMethod(L"Input.dispatchMouseEvent", ev, cd);
                                wait_until([&]{ return cd->done; }, 3000);
                                cd->Release();
                            }
                        };
                        std::string native_before = read_host_log_env();
                        right_click_native();
                        bool native_overlay_seen = wait_until([&]{
                            std::string hl = read_host_log_env();
                            size_t start = native_before.size();
                            return hl.find("context_menu_overlay_open", start) != std::string::npos &&
                                   hl.find("has_icon=1 label=&Reload", start) != std::string::npos &&
                                   hl.find("context_menu_native_icon", start) != std::string::npos;
                        }, 5000);
                        bool trig_reload = write_context_menu_trigger("&Reload");
                        bool reloaded = false;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* nr = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => typeof window.__nativeReloadAlive === 'undefined' ? 'reloaded' : 'alive')()", nr);
                            wait_until([&]{ return nr->done; }, 5000);
                            if (nr->done && nr->succeeded && contains(nr->json, L"reloaded")) {
                                reloaded = true;
                                nr->Release();
                                break;
                            }
                            nr->Release();
                            pump_ms(100);
                        }
                        std::string native_log = read_host_log_env();
                        size_t rel_pos = native_log.find("context_menu_overlay_select", native_before.size());
                        bool native_select_logged = rel_pos != std::string::npos &&
                            native_log.find("label=&Reload", rel_pos) != std::string::npos &&
                            native_log.find("context_menu_native_icon", native_before.size()) != std::string::npos &&
                            native_log.find("action=reload", native_before.size()) != std::string::npos;
                        check(native_overlay_seen && trig_reload && reloaded && native_select_logged,
                              L"Native X11 context-menu overlay renders built-in icons and dispatches native Reload command",
                              L"overlay=" + std::to_wstring(native_overlay_seen ? 1 : 0) +
                              L" trig=" + std::to_wstring(trig_reload ? 1 : 0) +
                              L" reloaded=" + std::to_wstring(reloaded ? 1 : 0) +
                              L" select=" + std::to_wstring(native_select_logged ? 1 : 0));
                        wv->Navigate(popup_url.c_str());
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"POPUP_PAGE") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(150);
                    }

                    // chrome.tabs.create backs the tab with a real hidden CEF browser:
                    // real loaded title/URL, content script, messaging and executeScript.
                    {
                        ScriptResultDone* rtInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rt = {phase:'creating', polls:0};"
                            L"chrome.tabs.create({url:'https://ext.test/created.html'}, function(tab){"
                            L"  window.__rt.tab = tab; window.__rt.phase = tab ? 'created' : 'no-tab'; }); 'ok'", rtInit);
                        wait_until([&]{ return rtInit->done; }, 5000);
                        rtInit->Release();
                        std::wstring rtPhaseJson;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* ps = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => { if (window.__rt && window.__rt.phase === 'created') {"
                                L"  window.__rt.phase = 'waiting'; window.__rt.polls = 0;"
                                L"  (function poll(){ chrome.tabs.get(window.__rt.tab.id, function(t){"
                                L"    window.__rt.last = t;"
                                L"    if (t && t.title === 'CREATED_PAGE' && t.url === 'https://ext.test/created.html') {"
                                L"      chrome.tabs.sendMessage(window.__rt.tab.id, {fromTabs:'real-hidden'}, function(resp){"
                                L"        window.__rt.msg = resp;"
                                L"        chrome.tabs.executeScript(window.__rt.tab.id, {code:"
                                L"          `JSON.stringify({attr:document.documentElement.getAttribute('data-ext'),body:document.getElementById('created').textContent,href:location.href,loads:document.documentElement.getAttribute('data-loads')})`},"
                                L"          function(r){ window.__rt.exec = r && r[0]; window.__rt.phase = 'ready'; });"
                                L"      });"
                                L"    } else if (++window.__rt.polls < 80) setTimeout(poll, 100);"
                                L"    else window.__rt.phase = 'timeout:' + JSON.stringify(t);"
                                L"  }); })();"
                                L" } return window.__rt ? window.__rt.phase : 'missing'; })()", ps);
                            wait_until([&]{ return ps->done; }, 5000);
                            if (ps->done && ps->succeeded) rtPhaseJson = ps->json;
                            bool ok = contains(rtPhaseJson, L"ready") || contains(rtPhaseJson, L"timeout");
                            ps->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        std::wstring rtCheckScript =
                            L"(() => { const r = window.__rt; let exec = null; try { exec = JSON.parse(r.exec); } catch(e) {}"
                            L" return (r.phase === 'ready' && r.tab && r.tab.url === 'https://ext.test/created.html' &&"
                            L" r.last && r.last.title === 'CREATED_PAGE' && r.msg && r.msg.fromContent === 'tabs-ack' &&"
                            L" exec && exec.attr === 'yes' && exec.body === 'created' && exec.loads === '1') ? 'real-tab-ok' :"
                            L" JSON.stringify({phase:r.phase, tab:r.tab, last:r.last, msg:r.msg, exec:r.exec}); })()";
                        std::wstring rtCheckJson;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            ScriptResultDone* cs = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(rtCheckScript.c_str(), cs);
                            wait_until([&]{ return cs->done; }, 5000);
                            if (cs->done && cs->succeeded) rtCheckJson = cs->json;
                            bool ok = contains(rtCheckJson, L"real-tab-ok");
                            cs->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(rtCheckJson, L"real-tab-ok"),
                              L"Extension tabs.create hidden CEF tab load/content script/executeScript", rtCheckJson);

                        // tabs.update navigates the real hidden browser; goBack returns in history.
                        ScriptResultDone* updInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rt.polls = 0; window.__rt.phase = 'navigating';"
                            L"chrome.tabs.update(window.__rt.tab.id, {url:'https://ext.test/win.html'}, function(t){"
                            L"  window.__rt.upd = t; (function poll(){ chrome.tabs.get(window.__rt.tab.id, function(g){"
                            L"    window.__rt.last = g;"
                            L"    if (g && g.title === 'WIN_PAGE' && g.url === 'https://ext.test/win.html') window.__rt.phase = 'navigated';"
                            L"    else if (++window.__rt.polls < 80) setTimeout(poll, 100);"
                            L"    else window.__rt.phase = 'navtimeout:' + JSON.stringify(g);"
                            L"  }); })(); }); 'ok'", updInit);
                        wait_until([&]{ return updInit->done; }, 5000);
                        updInit->Release();
                        std::wstring navPhaseJson;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* ns = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => { if (window.__rt.phase === 'navigated') return 'navigated';"
                                L" return String(window.__rt.phase); })()", ns);
                            wait_until([&]{ return ns->done; }, 5000);
                            if (ns->done && ns->succeeded) navPhaseJson = ns->json;
                            bool ok = contains(navPhaseJson, L"navigated") || contains(navPhaseJson, L"navtimeout");
                            ns->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(navPhaseJson, L"navigated"),
                              L"Extension tabs.update navigates hidden CEF browser", navPhaseJson);

                        ScriptResultDone* backInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rt.polls = 0; window.__rt.phase = 'goingback';"
                            L"chrome.tabs.goBack(window.__rt.tab.id, function(){"
                            L"  (function poll(){ chrome.tabs.get(window.__rt.tab.id, function(g){"
                            L"    window.__rt.last = g;"
                            L"    if (g && g.title === 'CREATED_PAGE' && g.url === 'https://ext.test/created.html') {"
                            L"      chrome.tabs.executeScript(window.__rt.tab.id, {code:`document.documentElement.getAttribute('data-ext')`},"
                            L"        function(r){ window.__rt.backAttr = r && r[0]; window.__rt.phase = 'wentback'; });"
                            L"    } else if (++window.__rt.polls < 80) setTimeout(poll, 100);"
                            L"    else window.__rt.phase = 'backtimeout:' + JSON.stringify(g);"
                            L"  }); })(); }); 'ok'", backInit);
                        wait_until([&]{ return backInit->done; }, 5000);
                        backInit->Release();
                        std::wstring backPhaseJson;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* bs = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => { if (window.__rt.phase === 'wentback') return 'wentback:' + window.__rt.backAttr;"
                                L" return String(window.__rt.phase); })()", bs);
                            wait_until([&]{ return bs->done; }, 5000);
                            if (bs->done && bs->succeeded) backPhaseJson = bs->json;
                            bool ok = contains(backPhaseJson, L"wentback:yes") || contains(backPhaseJson, L"backtimeout");
                            bs->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(backPhaseJson, L"wentback:yes"),
                              L"Extension tabs.goBack hidden CEF history + content script", backPhaseJson);

                        // tabs.reload reloads the hidden browser and re-injects content scripts.
                        ScriptResultDone* relInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rt.polls = 0; window.__rt.phase = 'reloading';"
                            L"chrome.tabs.executeScript(window.__rt.tab.id, {code:`document.documentElement.getAttribute('data-loads')`}, function(b){"
                            L"window.__rt.loads = Number(b && b[0]);"
                            L"chrome.tabs.reload(window.__rt.tab.id, {}, function(){"
                            L"  setTimeout(function poll(){ chrome.tabs.executeScript(window.__rt.tab.id, {code:"
                            L"    `JSON.stringify({attr:document.documentElement.getAttribute('data-ext'),loads:document.documentElement.getAttribute('data-loads')})`},"
                            L"    function(r){ window.__rt.reloadAttr = r && r[0];"
                            L"      var v = null; try { v = JSON.parse(window.__rt.reloadAttr); } catch(e) {}"
                            L"      if (v && v.attr === 'yes' && Number(v.loads) === window.__rt.loads + 1) window.__rt.phase = 'reloaded';"
                            L"      else if (++window.__rt.polls < 80) setTimeout(poll, 100);"
                            L"      else window.__rt.phase = 'reloadtimeout:' + window.__rt.reloadAttr;"
                            L"    }); }, 150); }); }); 'ok'", relInit);
                        wait_until([&]{ return relInit->done; }, 5000);
                        relInit->Release();
                        std::wstring relPhaseJson;
                        for (int attempt = 0; attempt < 100; attempt++) {
                            ScriptResultDone* rs = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => String(window.__rt.phase))()", rs);
                            wait_until([&]{ return rs->done; }, 5000);
                            if (rs->done && rs->succeeded) relPhaseJson = rs->json;
                            bool ok = contains(relPhaseJson, L"reloaded") || contains(relPhaseJson, L"reloadtimeout");
                            rs->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(relPhaseJson, L"reloaded"),
                              L"Extension tabs.reload hidden CEF browser + content script reinjection", relPhaseJson);

                        // Closing the tab closes the hidden browser and removes it from queries.
                        ScriptResultDone* closeInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rt.phase = 'closing';"
                            L"chrome.tabs.remove(window.__rt.tab.id, function(){ window.__rt.removed = true;"
                            L"  chrome.tabs.query({}, function(tabs){ window.__rt.queryAfter = tabs; window.__rt.phase = 'closed'; });"
                            L"}); 'ok'", closeInit);
                        wait_until([&]{ return closeInit->done; }, 5000);
                        closeInit->Release();
                        std::wstring closeJson;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            ScriptResultDone* cl = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => { const r = window.__rt; return (r.phase === 'closed' && r.removed === true &&"
                                L" Array.isArray(r.queryAfter) && r.queryAfter.length === 1 &&"
                                L" r.queryAfter[0].id !== r.tab.id) ? 'closed-ok' :"
                                L" JSON.stringify({phase:r.phase, removed:r.removed, after:r.queryAfter}); })()", cl);
                            wait_until([&]{ return cl->done; }, 5000);
                            if (cl->done && cl->succeeded) closeJson = cl->json;
                            bool ok = contains(closeJson, L"closed-ok");
                            cl->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(closeJson, L"closed-ok"),
                              L"Extension tabs.remove closes hidden CEF browser", closeJson);
                    }

                    // chrome.windows.create backs its tab with a real hidden CEF window/tab.
                    {
                        ScriptResultDone* wcInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rw = {phase:'creating', polls:0};"
                            L"chrome.windows.create({url:'https://ext.test/win.html'}, function(win){"
                            L"  if (!win) { window.__rw.phase = 'no-window'; return; }"
                            L"  window.__rw.win = win; window.__rw.tabId = win.tabs && win.tabs[0] && win.tabs[0].id;"
                            L"  window.__rw.phase = 'created';"
                            L"  (function poll(){ chrome.tabs.get(window.__rw.tabId, function(t){"
                            L"    window.__rw.last = t;"
                            L"    if (t && t.title === 'WIN_PAGE' && t.url === 'https://ext.test/win.html') {"
                            L"      chrome.tabs.executeScript(window.__rw.tabId, {code:"
                            L"        `document.getElementById('win').textContent + '|' + document.documentElement.getAttribute('data-ext')`},"
                            L"        function(r){ window.__rw.exec = r && r[0];"
                            L"          chrome.windows.getAll({populate:true}, function(wins){ window.__rw.wins = wins; window.__rw.phase = 'ready'; });"
                            L"        });"
                            L"    } else if (++window.__rw.polls < 80) setTimeout(poll, 100);"
                            L"    else window.__rw.phase = 'timeout:' + JSON.stringify(t);"
                            L"  }); })(); }); 'ok'", wcInit);
                        wait_until([&]{ return wcInit->done; }, 5000);
                        wcInit->Release();
                        std::wstring wcPhaseJson;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* ws = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => String(window.__rw ? window.__rw.phase : 'missing'))()", ws);
                            wait_until([&]{ return ws->done; }, 5000);
                            if (ws->done && ws->succeeded) wcPhaseJson = ws->json;
                            bool ok = contains(wcPhaseJson, L"ready") || contains(wcPhaseJson, L"timeout");
                            ws->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        std::wstring wcCheckScript =
                            L"(() => { const r = window.__rw; const win = r.win; const wins = r.wins || [];"
                            L" const found = wins.some(function(w){ return win && w.id === win.id && w.tabs && w.tabs.length === 1 &&"
                            L"   w.tabs[0].id === r.tabId && w.tabs[0].title === 'WIN_PAGE' && w.tabs[0].url === 'https://ext.test/win.html'; });"
                            L" return (r.phase === 'ready' && r.last && r.last.windowId === win.id &&"
                            L" r.exec === 'win|yes' && found) ? 'real-win-ok' :"
                            L" JSON.stringify({phase:r.phase, last:r.last, exec:r.exec, win:win, wins:wins}); })()";
                        std::wstring wcCheckJson;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            ScriptResultDone* wc = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(wcCheckScript.c_str(), wc);
                            wait_until([&]{ return wc->done; }, 5000);
                            if (wc->done && wc->succeeded) wcCheckJson = wc->json;
                            bool ok = contains(wcCheckJson, L"real-win-ok");
                            wc->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(wcCheckJson, L"real-win-ok"),
                              L"Extension windows.create hidden CEF window real tab load/executeScript", wcCheckJson);

                        ScriptResultDone* wrInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__rw.phase = 'closing';"
                            L"chrome.windows.remove(window.__rw.win.id, function(){ window.__rw.removed = true;"
                            L"  chrome.windows.getAll({populate:true}, function(wins){ window.__rw.winsAfter = wins; window.__rw.phase = 'closed'; });"
                            L"}); 'ok'", wrInit);
                        wait_until([&]{ return wrInit->done; }, 5000);
                        wrInit->Release();
                        std::wstring wrJson;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            ScriptResultDone* wr = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => { const r = window.__rw; const after = r.winsAfter || [];"
                                L" return (r.phase === 'closed' && r.removed === true &&"
                                L" after.length === 1 && after[0].id === 1) ? 'win-closed-ok' :"
                                L" JSON.stringify({phase:r.phase, removed:r.removed, after:after}); })()", wr);
                            wait_until([&]{ return wr->done; }, 5000);
                            if (wr->done && wr->succeeded) wrJson = wr->json;
                            bool ok = contains(wrJson, L"win-closed-ok");
                            wr->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(wrJson, L"win-closed-ok"),
                              L"Extension windows.remove closes hidden CEF window browser", wrJson);
                    }

                    // chrome.alarms API + background onAlarm event.
                    std::wstring alarmCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        std::string st = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        ScriptResultDone* as = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__alarmGet === 'test-alarm' ? 'alarm-ok' : String(window.__alarmGet))()", as);
                        wait_until([&]{ return as->done; }, 5000);
                        bool ok = st.find("\"alarmFired\":\"test-alarm\"") != std::string::npos &&
                                  as->done && as->succeeded && contains(as->json, L"alarm-ok");
                        if (ok) alarmCheckJson = L"alarm-ok";
                        else alarmCheckJson = std::wstring(st.begin(), st.end()) + L" | " + (as->done ? as->json : L"");
                        as->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(alarmCheckJson, L"alarm-ok"),
                          L"Extension alarms create/get + onAlarm event", alarmCheckJson);

                    // chrome.notifications API.
                    std::wstring notifCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ns = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => (window.__notifState === 'done' && window.__noteId === 'note1' &&"
                            L" Array.isArray(window.__noteKeys) && window.__noteKeys.indexOf('note1') >= 0 &&"
                            L" window.__notePerm === 'granted' && window.__noteCleared === true)"
                            L" ? 'notif-ok' : JSON.stringify({state:window.__notifState, id:window.__noteId,"
                            L" keys:window.__noteKeys, perm:window.__notePerm, cleared:window.__noteCleared}))()", ns);
                        wait_until([&]{ return ns->done; }, 5000);
                        if (ns->done && ns->succeeded) notifCheckJson = ns->json;
                        bool ok = contains(notifCheckJson, L"notif-ok");
                        ns->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(notifCheckJson, L"notif-ok"),
                          L"Extension notifications create/getAll/clear/permission level", notifCheckJson);
                    std::string ext_host_log;
                    bool notif_os_ok = false;
                    for (int attempt = 0; attempt < 30; attempt++) {
                        ext_host_log = read_host_log_env();
                        if (ext_host_log.find("notification_os_shown id=note1 os_id=") != std::string::npos &&
                            ext_host_log.find("title=WV2-OS-Notify") != std::string::npos &&
                            ext_host_log.find("notification_icon id=note1") != std::string::npos &&
                            ext_host_log.find("note.png") != std::string::npos &&
                            ext_host_log.find("notification_os_closed id=note1 os_id=") != std::string::npos) {
                            notif_os_ok = true;
                            break;
                        }
                        pump_ms(100);
                    }
                    check(notif_os_ok,
                          L"Extension notifications show/close OS notification UI",
                          std::wstring(ext_host_log.begin(), ext_host_log.end()));

                    // OS notification click/button/close callbacks relayed from DBus signals.
                    ScriptResultDone* n2sd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__note2='pending';"
                        L"chrome.notifications.create('note2', {type:'basic', title:'WV2-ACTION-NOTIFY', message:'Action body',"
                        L" buttons:[{title:'First'},{title:'Second'}]}, function(id){ window.__note2 = id; }); 'ok'", n2sd);
                    wait_until([&]{ return n2sd->done; }, 5000);
                    n2sd->Release();
                    bool action_clicked = false, action_button = false, action_closed = false;
                    for (int attempt = 0; attempt < 100; attempt++) {
                        std::string st = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        if (!action_clicked && st.find("\"notifClicked\":\"note2\"") != std::string::npos) action_clicked = true;
                        if (!action_button && st.find("\"notifButton\":\"note2:1\"") != std::string::npos) action_button = true;
                        if (action_clicked && action_button) break;
                        pump_ms(100);
                    }
                    ScriptResultDone* n2clr = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"chrome.notifications.clear('note2'); 'ok'", n2clr);
                    wait_until([&]{ return n2clr->done; }, 5000);
                    n2clr->Release();
                    std::string st_notify;
                    for (int attempt = 0; attempt < 60; attempt++) {
                        st_notify = read_file_bytes(ppath + L"\\Extensions\\" + ids + L".storage.json");
                        if (st_notify.find("\"notifClosed\":\"note2\"") != std::string::npos &&
                            st_notify.find("\"notifClosedByUser\":false") != std::string::npos) {
                            action_closed = true;
                            break;
                        }
                        pump_ms(100);
                    }
                    check(action_clicked && action_button && action_closed,
                          L"Extension notifications onClicked/onButtonClicked/onClosed callbacks",
                          std::wstring(st_notify.begin(), st_notify.end()));

                    // chrome.contextMenus API.
                    std::wstring cmCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* cms = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => (window.__cmState === 'done' && window.__cmCreated === 'cm1' &&"
                            L" window.__cmUpdated === true && window.__cmRemoved === true &&"
                            L" window.__cmAllRemoved === true) ? 'cm-ok' : JSON.stringify({state:window.__cmState,"
                            L" created:window.__cmCreated, updated:window.__cmUpdated, removed:window.__cmRemoved,"
                            L" all:window.__cmAllRemoved}))()", cms);
                        wait_until([&]{ return cms->done; }, 5000);
                        if (cms->done && cms->succeeded) cmCheckJson = cms->json;
                        bool ok = contains(cmCheckJson, L"cm-ok");
                        cms->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(cmCheckJson, L"cm-ok"),
                          L"Extension contextMenus create/update/remove/removeAll", cmCheckJson);

                    std::wstring dnrStateJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ds = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => { return (window.__dnrState === 'ready' && Array.isArray(window.__dnrEnabled) &&"
                            L" window.__dnrEnabled.indexOf('static_rules') >= 0 && window.__dnrRegex === true &&"
                            L" Array.isArray(window.__dnrRules) && window.__dnrRules.length === 5 &&"
                            L" Array.isArray(window.__sessionRules) && window.__sessionRules.length === 1 &&"
                            L" window.__sessionRules[0].id === 201) ? 'ext-dnr-ok' :"
                            L" JSON.stringify({state:window.__dnrState, enabled:window.__dnrEnabled,"
                            L" regex:window.__dnrRegex, rules:window.__dnrRules, session:window.__sessionRules}); })()", ds);
                        wait_until([&]{ return ds->done; }, 5000);
                        if (ds->done && ds->succeeded) dnrStateJson = ds->json;
                        bool ok = contains(dnrStateJson, L"ext-dnr-ok");
                        ds->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(dnrStateJson, L"ext-dnr-ok"),
                          L"Extension declarativeNetRequest static/dynamic/session rules API", dnrStateJson);

                    // DNR response header modification.
                    DnrHeaderCaptureHandler* dnrHdr = new DnrHeaderCaptureHandler();
                    EventRegistrationToken dnrHdrTok = {};
                    wv22->add_WebResourceResponseReceived(dnrHdr, &dnrHdrTok);
                    wv->Navigate(L"https://ext.test/dnr-header.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"DNR_HEADER_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(200);
                    check(dnrHdr->count > 0 && dnrHdr->saw,
                          L"Extension declarativeNetRequest response header modification",
                          L"count=" + std::to_wstring(dnrHdr->count) + L" saw=" + std::to_wstring(dnrHdr->saw));
                    wv22->remove_WebResourceResponseReceived(dnrHdrTok);
                    dnrHdr->Release();

                    // DNR session rule blocks matching request.
                    ScriptResultDone* sessStart = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__sessionBlocked='pending'; fetch('https://ext.test/session-block.txt')"
                        L".then(function(r){return r.text();}).then(function(t){window.__sessionBlocked='loaded:'+t;},"
                        L" function(){window.__sessionBlocked='blocked';}); 'started'", sessStart);
                    wait_until([&]{ return sessStart->done; }, 5000);
                    sessStart->Release();
                    std::wstring sessCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ss = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__sessionBlocked === 'blocked' ? 'dnr-session-ok' : String(window.__sessionBlocked))()", ss);
                        wait_until([&]{ return ss->done; }, 5000);
                        if (ss->done && ss->succeeded) sessCheckJson = ss->json;
                        bool ok = contains(sessCheckJson, L"dnr-session-ok");
                        ss->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(sessCheckJson, L"dnr-session-ok"),
                          L"Extension declarativeNetRequest session rule block", sessCheckJson);

                    // DNR allowAllRequests exempts subresources in the allowed frame.
                    wv->Navigate(L"https://ext.test/allowall.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"ALLOWED:allowsub") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(100);
                    ScriptResultDone* allowSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"document.title", allowSd);
                    wait_until([&]{ return allowSd->done; }, 5000);
                    check(allowSd->done && allowSd->succeeded && contains(allowSd->json, L"ALLOWED:allowsub"),
                          L"Extension declarativeNetRequest allowAllRequests", allowSd->json);
                    allowSd->Release();
                    wv->Navigate(L"https://ext.test/start.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"DNR_REDIRECTED") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(200);
                    ScriptResultDone* dnrRedirectSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"document.title", dnrRedirectSd);
                    wait_until([&]{ return dnrRedirectSd->done; }, 5000);
                    check(dnrRedirectSd->done && dnrRedirectSd->succeeded && contains(dnrRedirectSd->json, L"DNR_REDIRECTED"),
                          L"Extension declarativeNetRequest redirect action", dnrRedirectSd->json);
                    dnrRedirectSd->Release();
                    ScriptResultDone* dnrFetchSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"fetch('https://ext.test/blocked.txt').then(function(r){return r.text();})"
                        L".then(function(t){window.__dnrFetch='loaded:'+t;}, function(){window.__dnrFetch='blocked';}); 'started'", dnrFetchSd);
                    wait_until([&]{ return dnrFetchSd->done; }, 5000);
                    dnrFetchSd->Release();
                    std::wstring dnrFetchJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* fs = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => window.__dnrFetch === 'blocked' ? 'ext-dnr-block-ok' : JSON.stringify({fetch:window.__dnrFetch}))()", fs);
                        wait_until([&]{ return fs->done; }, 5000);
                        if (fs->done && fs->succeeded) dnrFetchJson = fs->json;
                        bool ok = contains(dnrFetchJson, L"ext-dnr-block-ok");
                        fs->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(dnrFetchJson, L"ext-dnr-block-ok"),
                          L"Extension declarativeNetRequest block action", dnrFetchJson);
                    wv->Navigate(popup_url.c_str());
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"POPUP_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(300);
                    std::wstring scriptCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* scSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => (window.__scriptResult === 42 && window.__tabsScriptResult === 'code-ok')"
                            L" ? 'ext-script-ok' : JSON.stringify({scripting:window.__scriptResult,"
                            L" tabs:window.__tabsScriptResult}))()", scSd);
                        wait_until([&]{ return scSd->done; }, 5000);
                        if (scSd->done && scSd->succeeded) scriptCheckJson = scSd->json;
                        bool ok = contains(scriptCheckJson, L"ext-script-ok");
                        scSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(scriptCheckJson, L"ext-script-ok"),
                          L"Extension scripting.executeScript + tabs.executeScript", scriptCheckJson);

                    // chrome.runtime.openOptionsPage navigates to the extension options page.
                    ScriptResultDone* openOpt = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"chrome.runtime.openOptionsPage(); 'opening'", openOpt);
                    wait_until([&]{ return openOpt->done; }, 5000);
                    openOpt->Release();
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"OPTIONS_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(300);
                    std::wstring optionsCheckScript =
                        L"(() => { const u = 'chrome-extension://" + ids + L"';"
                        L" const hrefOk = window.__optionsHref === u + '/options.html' ||"
                        L" window.__optionsHref === 'wv2-extension://" + ids + L"' + '/options.html';"
                        L" return (hrefOk && window.__optionsId === '" + ids + L"' &&"
                        L" window.__optionsReply === 'bg-pong:from-options' && window.__optionsTabId > 0)"
                        L" ? 'ext-options-ok' : JSON.stringify({href:window.__optionsHref,"
                        L" id:window.__optionsId, reply:window.__optionsReply, tab:window.__optionsTabId}); })()";
                    std::wstring optionsCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ocSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(optionsCheckScript.c_str(), ocSd);
                        wait_until([&]{ return ocSd->done; }, 5000);
                        if (ocSd->done && ocSd->succeeded) optionsCheckJson = ocSd->json;
                        bool ok = contains(optionsCheckJson, L"ext-options-ok");
                        ocSd->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(optionsCheckJson, L"ext-options-ok"),
                          L"Extension options page via chrome.runtime.openOptionsPage", optionsCheckJson);

                    // Second extension without permissions: API gating + WAR enforcement.
                    std::wstring permdir = file_path(user_data, L"permtest");
                    CreateDirectoryW(permdir.c_str(), nullptr);
                    write_text_file(file_path(permdir, L"manifest.json"),
                        "{\"name\":\"No Permission Extension\",\"version\":\"1.0\",\"manifest_version\":3,"
                        "\"web_accessible_resources\":[{\"resources\":[\"public.txt\"],"
                        "\"matches\":[\"https://ext.test/*\"]}]}");
                    write_text_file(file_path(permdir, L"public.txt"), "PUBLIC_RES");
                    write_text_file(file_path(permdir, L"private.txt"), "PRIVATE_RES");
                    write_text_file(file_path(permdir, L"page.html"),
                        "<!doctype html><html><head><title>NOPERM_PAGE</title></head><body><script>"
                        "window.__permTabUrl='pending';"
                        "chrome.tabs.query({active:true}, function(tabs){"
                        "  var t=tabs&&tabs[0];"
                        "  window.__permTabUrl=t?(Object.prototype.hasOwnProperty.call(t,'url')?'has':'hidden'):'none';"
                        "  window.__permWebRequest=typeof chrome.webRequest;"
                        "  window.__permDnr=typeof chrome.declarativeNetRequest;"
                        "  window.__permScripting=typeof chrome.scripting;"
                        "  window.__permStorage=typeof chrome.storage;"
                        "});"
                        "fetch(chrome.runtime.getURL('private.txt')).then(function(r){return r.text();})"
                        "  .then(function(t){window.__ownFetch='ok:'+t;}, function(){window.__ownFetch='fail';});"
                        "</script></body></html>");
                    AddExtensionDone* add2 = new AddExtensionDone();
                    HRESULT ahr2 = prof8->AddBrowserExtension(permdir.c_str(), add2);
                    wait_until([&]{ return add2->done; }, 3000);
                    std::wstring ids2;
                    if (add2->ext) {
                        LPWSTR eid2 = nullptr; add2->ext->get_Id(&eid2); ids2 = take_str(eid2);
                    }
                    std::wstring perm_url = L"chrome-extension://" + ids2 + L"/page.html";
                    wv->Navigate(perm_url.c_str());
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"NOPERM_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(300);
                    std::wstring permCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ps = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => (window.__permTabUrl === 'hidden' &&"
                            L" window.__permWebRequest === 'undefined' && window.__permDnr === 'undefined' &&"
                            L" window.__permScripting === 'undefined' && window.__permStorage === 'undefined' &&"
                            L" typeof chrome.alarms === 'undefined' && typeof chrome.notifications === 'undefined' &&"
                            L" typeof chrome.contextMenus === 'undefined' &&"
                            L" window.__ownFetch === 'ok:PRIVATE_RES') ? 'ext-perm-ok' :"
                            L" JSON.stringify({tabUrl:window.__permTabUrl, wr:window.__permWebRequest,"
                            L" dnr:window.__permDnr, scripting:window.__permScripting,"
                            L" storage:window.__permStorage, own:window.__ownFetch}))()", ps);
                        wait_until([&]{ return ps->done; }, 5000);
                        if (ps->done && ps->succeeded) permCheckJson = ps->json;
                        bool ok = contains(permCheckJson, L"ext-perm-ok");
                        ps->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(permCheckJson, L"ext-perm-ok"),
                          L"Extension permissions gate tabs fields/webRequest/DNR/scripting/storage", permCheckJson);

                    wv->Navigate(L"https://ext.test/index.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"EXTWEB_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    ScriptResultDone* warStart = new ScriptResultDone();
                    std::wstring warScript =
                        L"window.__warPublic='pending'; window.__warPrivate='pending';"
                        L"fetch('chrome-extension://" + ids2 + L"/public.txt').then(function(r){return r.text();})"
                        L"  .then(function(t){window.__warPublic='ok:'+t;}, function(){window.__warPublic='blocked';});"
                        L"fetch('chrome-extension://" + ids2 + L"/private.txt').then(function(r){return r.text();})"
                        L"  .then(function(t){window.__warPrivate='ok:'+t;}, function(){window.__warPrivate='blocked';});"
                        L"'started'";
                    wv22->ExecuteScriptWithResult(warScript.c_str(), warStart);
                    wait_until([&]{ return warStart->done; }, 5000);
                    warStart->Release();
                    std::wstring warCheckJson;
                    for (int attempt = 0; attempt < 50; attempt++) {
                        ScriptResultDone* ws = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"(() => (window.__warPublic === 'ok:PUBLIC_RES' && window.__warPrivate === 'blocked')"
                            L" ? 'ext-war-ok' : JSON.stringify({pub:window.__warPublic, priv:window.__warPrivate}))()", ws);
                        wait_until([&]{ return ws->done; }, 5000);
                        if (ws->done && ws->succeeded) warCheckJson = ws->json;
                        bool ok = contains(warCheckJson, L"ext-war-ok");
                        ws->Release();
                        if (ok) break;
                        pump_ms(100);
                    }
                    check(contains(warCheckJson, L"ext-war-ok"),
                          L"Extension web_accessible_resources enforcement", warCheckJson);

                    if (add2->ext) {
                        RemoveExtensionDone* rm2 = new RemoveExtensionDone();
                        add2->ext->Remove(rm2);
                        wait_until([&]{ return rm2->done; }, 2000);
                        rm2->Release();
                        add2->ext->Release();
                    }
                    add2->Release();

                    // Optional permissions + optional host permissions + activeTab extension.
                    {
                        std::wstring oadir = file_path(user_data, L"optact");
                        CreateDirectoryW(oadir.c_str(), nullptr);
                        write_text_file(file_path(oadir, L"manifest.json"),
                            "{\"name\":\"Optional Active Extension\",\"version\":\"1.0\",\"manifest_version\":3,"
                            "\"permissions\":[\"activeTab\",\"scripting\",\"storage\"],"
                            "\"optional_permissions\":[\"alarms\",\"notifications\"],"
                            "\"optional_host_permissions\":[\"https://ext.test/*\"],"
                            "\"action\":{\"default_title\":\"Optional Action\",\"default_popup\":\"popup.html\","
                            "\"default_icon\":{\"16\":\"icon.png\"}},"
                            "\"background\":{\"service_worker\":\"bg.js\"}}");
                        write_bytes_file(file_path(oadir, L"icon.png"), kTestIconPng, sizeof(kTestIconPng));
                        write_text_file(file_path(oadir, L"page.html"),
                            "<!doctype html><html><head><title>OPTACT_PAGE</title></head><body>optact</body></html>");
                        write_text_file(file_path(oadir, L"popup.html"),
                            "<!doctype html><html><head><title>OPTACT_POPUP</title></head><body><div id='pop'>opt popup</div><script>"
                            "(async function(){"
                            " try {"
                            "  var tabs = await chrome.tabs.query({active:true});"
                            "  var t = tabs && tabs[0];"
                            "  var tid = t && t.id;"
                            "  var title = await chrome.action.getTitle({});"
                            "  var popup = await chrome.action.getPopup({});"
                            "  var tabTitleBefore = await chrome.action.getTitle({tabId: tid});"
                            "  var tabBadgeBefore = await chrome.action.getBadgeText({tabId: tid});"
                            "  var tabColor = await chrome.action.getBadgeBackgroundColor({tabId: tid});"
                            "  var globalColor = await chrome.action.getBadgeBackgroundColor({});"
                            "  await chrome.action.setBadgeText({text:'OA'});"
                            "  var badge = await chrome.action.getBadgeText({});"
                            "  var tabBadgeAfter = await chrome.action.getBadgeText({tabId: tid});"
                            "  await chrome.action.setTitle({title:'Optional Action Title'});"
                            "  var title2 = await chrome.action.getTitle({});"
                            "  var tabTitleAfter = await chrome.action.getTitle({tabId: tid});"
                            "  await chrome.storage.local.set({popupOpened:true,"
                            "    actionActiveUrl: (t && t.url) || 'hidden',"
                            "    actionActiveTitle: (t && t.title) || 'hidden',"
                            "    actionTitle: title, actionPopup: popup,"
                            "    actionBadge: badge, actionTitle2: title2,"
                            "    actionPopupTabTitle: tabTitleBefore, actionPopupTabBadge: tabBadgeBefore,"
                            "    actionPopupTabBadgeAfterGlobal: tabBadgeAfter,"
                            "    actionPopupTabTitleAfterGlobal: tabTitleAfter,"
                            "    actionPopupTabColor: tabColor, actionPopupGlobalColor: globalColor});"
                            " } catch(e) { chrome.storage.local.set({popupError:String(e)}); }"
                            "})();"
                            "</script></body></html>");
                        write_text_file(file_path(oadir, L"bg.js"),
                            "setInterval(function(){\n"
                            "  if (typeof chrome.tabs === 'undefined' || typeof chrome.scripting === 'undefined') return;\n"
                            "  chrome.tabs.query({active:true}, function(tabs){\n"
                            "    if (!tabs || !tabs.length) return;\n"
                            "    var t = tabs[0];\n"
                            "    if (!t || !t.url || t.url.indexOf('active-target.html') < 0) return;\n"
                            "    chrome.scripting.executeScript({target:{tabId:t.id}, func:function(){\n"
                            "      return document.title + '|' + (document.getElementById('at') ? document.getElementById('at').textContent : '');\n"
                            "    }}, function(res){\n"
                            "      if (res && res[0] && res[0].result) {\n"
                            "        chrome.storage.local.set({activeTabResult: res[0].result, activeTabUrl: t.url, activeTabTitle: t.title});\n"
                            "      } else {\n"
                            "        chrome.storage.local.set({activeTabError: 'denied'});\n"
                            "      }\n"
                            "    });\n"
                            "  });\n"
                            "}, 150);\n");
                        AddExtensionDone* add3 = new AddExtensionDone();
                        HRESULT ahr3 = prof8->AddBrowserExtension(oadir.c_str(), add3);
                        wait_until([&]{ return add3->done; }, 3000);
                        std::wstring ids3;
                        if (add3->ext) {
                            LPWSTR eid3 = nullptr; add3->ext->get_Id(&eid3); ids3 = take_str(eid3);
                        }
                        check(SUCCEEDED(ahr3) && add3->done && SUCCEEDED(add3->hr) && add3->ext && ids3.size() == 32,
                              L"Optional permission extension added", ids3);

                        wv->Navigate((L"chrome-extension://" + ids3 + L"/page.html").c_str());
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"OPTACT_PAGE") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(200);

                        // Pre-create a hidden tab, then set up a user-clickable button.
                        ScriptResultDone* oaSetup = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.addEventListener('unhandledrejection', function(e){ e.preventDefault(); });"
                            L"window.__oa = {phase:'setup'}; window.__oaTabId = 0;"
                            L"(function(){ var b=document.createElement('button'); b.id='oaGrantBtn'; b.textContent='Grant';"
                            L" b.style.cssText='position:absolute;left:0;top:0;width:160px;height:50px;z-index:9999';"
                            L" document.body.appendChild(b);"
                            L" b.addEventListener('click', function(){ if (window.__oaRun) window.__oaRun(); });"
                            L" chrome.tabs.create({url:'https://ext.test/created.html', active:false}, function(tab){"
                            L"   window.__oaTabId = tab && tab.id || 0;"
                            L"   setTimeout(function(){ window.__oa.phase = window.__oaTabId ? 'tab-ready' : 'no-tab'; }, 800);"
                            L" });"
                            L"})(); 'ok'", oaSetup);
                        wait_until([&]{ return oaSetup->done; }, 5000);
                        oaSetup->Release();
                        std::wstring oaSetupPhase;
                        for (int attempt = 0; attempt < 100; attempt++) {
                            ScriptResultDone* sp = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"(() => String(window.__oa ? window.__oa.phase : 'missing'))()", sp);
                            wait_until([&]{ return sp->done; }, 5000);
                            if (sp->done && sp->succeeded) oaSetupPhase = sp->json;
                            bool ok = contains(oaSetupPhase, L"tab-ready") || contains(oaSetupPhase, L"timeout");
                            sp->Release();
                            if (ok) break;
                            pump_ms(100);
                        }

                        // Tab-specific chrome.action state: primary tab overrides the
                        // action bar; a hidden tab gets distinct title/popup/badge/icon and
                        // per-tab enable/disable; invalid tab ids reject.
                        ScriptResultDone* atSetup = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__actionSetup='pending';"
                            L"(async function(){"
                            L" try {"
                            L"  var tabs = await chrome.tabs.query({active:true});"
                            L"  var primary = tabs[0].id;"
                            L"  var hid = window.__oaTabId;"
                            L"  await chrome.action.setTitle({tabId: primary, title:'Tab Action Title'});"
                            L"  await chrome.action.setBadgeText({tabId: primary, text:'TB'});"
                            L"  await chrome.action.setBadgeBackgroundColor({tabId: primary, color:'#00cc00'});"
                            L"  await chrome.action.setTitle({tabId: hid, title:'Hidden Tab Title'});"
                            L"  await chrome.action.setPopup({tabId: hid, popup:'tabpopup.html'});"
                            L"  await chrome.action.setBadgeText({tabId: hid, text:'HT'});"
                            L"  await chrome.action.setBadgeBackgroundColor({tabId: hid, color:'#112233'});"
                            L"  await chrome.action.setIcon({tabId: hid, path:'icon.png'});"
                            L"  await chrome.action.disable(hid);"
                            L"  var hiddenDisabled = await chrome.action.isEnabled(hid);"
                            L"  await chrome.action.enable(hid);"
                            L"  var hiddenEnabled = await chrome.action.isEnabled(hid);"
                            L"  var primaryTitle = await chrome.action.getTitle({tabId: primary});"
                            L"  var globalTitle = await chrome.action.getTitle({});"
                            L"  var primaryBadge = await chrome.action.getBadgeText({tabId: primary});"
                            L"  var globalBadge = await chrome.action.getBadgeText({});"
                            L"  var hiddenPopup = await chrome.action.getPopup({tabId: hid});"
                            L"  var globalPopup = await chrome.action.getPopup({});"
                            L"  var hiddenTitle = await chrome.action.getTitle({tabId: hid});"
                            L"  var hiddenBadge = await chrome.action.getBadgeText({tabId: hid});"
                            L"  var hiddenColor = await chrome.action.getBadgeBackgroundColor({tabId: hid});"
                            L"  var primaryColor = await chrome.action.getBadgeBackgroundColor({tabId: primary});"
                            L"  var primaryEnabled = await chrome.action.isEnabled(primary);"
                            L"  await chrome.storage.local.set({atPrimaryTitle:primaryTitle,"
                            L"    atGlobalTitle:globalTitle, atPrimaryBadge:primaryBadge,"
                            L"    atGlobalBadge:globalBadge, atHiddenPopup:hiddenPopup,"
                            L"    atGlobalPopup:globalPopup, atHiddenTitle:hiddenTitle,"
                            L"    atHiddenBadge:hiddenBadge, atHiddenColor:hiddenColor,"
                            L"    atPrimaryColor:primaryColor, atPrimaryEnabled:primaryEnabled,"
                            L"    atHiddenDisabled:hiddenDisabled, atHiddenEnabled:hiddenEnabled});"
                            L"  var invalid = 'resolved';"
                            L"  try { await chrome.action.setTitle({tabId:999999, title:'bad'}); }"
                            L"  catch(e) { invalid = 'rejected'; }"
                            L"  await chrome.storage.local.set({atInvalid:invalid});"
                            L"  window.__actionSetup='done';"
                            L" } catch(e) { window.__actionSetup='err:'+((e && e.message) || e); }"
                            L"})(); 'ok'", atSetup);
                        wait_until([&]{ return atSetup->done; }, 5000);
                        atSetup->Release();
                        std::wstring atSetupPhase;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            ScriptResultDone* as = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"(() => String(window.__actionSetup))()", as);
                            wait_until([&]{ return as->done; }, 5000);
                            if (as->done && as->succeeded) atSetupPhase = as->json;
                            bool ok = contains(atSetupPhase, L"done") || contains(atSetupPhase, L"err:");
                            as->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        std::string ids3a(ids3.begin(), ids3.end());
                        std::string atStorage = read_file_bytes(ppath + L"\\Extensions\\" + ids3 + L".storage.json");
                        std::string hidPopupWant = "chrome-extension://" + ids3a + "/tabpopup.html";
                        std::string globPopupWant = "chrome-extension://" + ids3a + "/popup.html";
                        bool tab_action_ok =
                            contains(atSetupPhase, L"done") &&
                            atStorage.find("\"atPrimaryTitle\":\"Tab Action Title\"") != std::string::npos &&
                            atStorage.find("\"atGlobalTitle\":\"Optional Action\"") != std::string::npos &&
                            atStorage.find("\"atPrimaryBadge\":\"TB\"") != std::string::npos &&
                            atStorage.find("\"atGlobalBadge\":\"\"") != std::string::npos &&
                            atStorage.find("\"atHiddenPopup\":\"" + hidPopupWant + "\"") != std::string::npos &&
                            atStorage.find("\"atGlobalPopup\":\"" + globPopupWant + "\"") != std::string::npos &&
                            atStorage.find("\"atHiddenTitle\":\"Hidden Tab Title\"") != std::string::npos &&
                            atStorage.find("\"atHiddenBadge\":\"HT\"") != std::string::npos &&
                            atStorage.find("\"atHiddenColor\":[17,34,51,255]") != std::string::npos &&
                            atStorage.find("\"atPrimaryColor\":[0,204,0,255]") != std::string::npos &&
                            atStorage.find("\"atPrimaryEnabled\":true") != std::string::npos &&
                            atStorage.find("\"atHiddenDisabled\":false") != std::string::npos &&
                            atStorage.find("\"atHiddenEnabled\":true") != std::string::npos &&
                            atStorage.find("\"atInvalid\":\"rejected\"") != std::string::npos;
                        check(tab_action_ok, L"Extension chrome.action per-tab state and getters",
                              atSetupPhase + L" | " + std::wstring(atStorage.begin(), atStorage.end()));

                        // permissions.request without a user gesture must reject.
                        ScriptResultDone* oaNoGest = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__oaNoGesture='pending';"
                            L"chrome.permissions.request({permissions:['notifications']}).then(function(v){"
                            L"  window.__oaNoGesture='resolved:'+v;"
                            L"}, function(e){ window.__oaNoGesture='rejected:'+((e&&e.message)||e); }); 'ok'", oaNoGest);
                        wait_until([&]{ return oaNoGest->done; }, 5000);
                        oaNoGest->Release();
                        std::wstring oaNoGestJson;
                        for (int attempt = 0; attempt < 50; attempt++) {
                            ScriptResultDone* ng = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"(() => String(window.__oaNoGesture))()", ng);
                            wait_until([&]{ return ng->done; }, 5000);
                            if (ng->done && ng->succeeded) oaNoGestJson = ng->json;
                            bool ok = contains(oaNoGestJson, L"rejected");
                            ng->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(contains(oaNoGestJson, L"rejected") && contains(oaNoGestJson, L"user gesture"),
                              L"Extension permissions.request requires user gesture", oaNoGestJson);

                        ExtPermissionPromptHandler* epph = new ExtPermissionPromptHandler();
                        epph->deny_at = 1;
                        EventRegistrationToken eptok = {};
                        bool epph_registered = SUCCEEDED(wv22->add_PermissionRequested(epph, &eptok));

                        ScriptResultDone* oaRunInit = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__oaRun = function(){ var o=window.__oa, tabId=window.__oaTabId;"
                            L" if (!tabId) { o.phase='no-tab'; return; }"
                            L" chrome.tabs.executeScript(tabId, {code:'document.title'}, function(r){ o.beforeExec = r ? r[0] : 'denied';"
                            L"  chrome.permissions.contains({permissions:['alarms','notifications'], origins:['https://ext.test/*']}, function(v){ o.containsBefore = v;"
                            L"   chrome.permissions.getAll(function(all){ o.allBefore = all;"
                            L"    chrome.permissions.request({permissions:['notifications']}, function(denied){ o.denied = denied;"
                            L"     chrome.permissions.contains({permissions:['notifications']}, function(cd){ o.containsDenied = cd; o.notificationsDeniedType = typeof chrome.notifications;"
                            L"      chrome.permissions.request({permissions:['alarms'], origins:['https://ext.test/*']}, function(granted){"
                            L"       o.granted = granted; o.alarmsAfter = typeof chrome.alarms; o.notificationsAfter = typeof chrome.notifications;"
                            L"       chrome.permissions.contains({permissions:['alarms'], origins:['https://ext.test/*']}, function(c1){ o.containsAfter = c1;"
                            L"        chrome.permissions.getAll(function(all1){ o.allAfter = all1;"
                            L"         chrome.alarms.create('opt-alarm', {when: Date.now() + 5000}, function(){"
                            L"          chrome.tabs.executeScript(tabId, {code:'document.title'}, function(r2){ o.afterExec = r2 ? r2[0] : 'denied';"
                            L"           chrome.permissions.request({permissions:['webRequest']}, function(bad){ o.badRequest = bad;"
                            L"            chrome.permissions.contains({permissions:['webRequest']}, function(cbad){ o.containsBad = cbad;"
                            L"             chrome.permissions.remove({permissions:['alarms'], origins:['https://ext.test/*']}, function(removed){"
                            L"              o.removed = removed; o.alarmsRemoved = typeof chrome.alarms;"
                            L"              chrome.permissions.contains({permissions:['alarms'], origins:['https://ext.test/*']}, function(c2){ o.containsRemoved = c2;"
                            L"               chrome.tabs.executeScript(tabId, {code:'document.title'}, function(r3){ o.afterRemovedExec = r3 ? r3[0] : 'denied';"
                            L"                chrome.tabs.remove(tabId, function(){ o.phase='done'; });"
                            L"               });"
                            L"              });"
                            L"             });"
                            L"            });"
                            L"           });"
                            L"          });"
                            L"         });"
                            L"        });"
                            L"       });"
                            L"      });"
                            L"     });"
                            L"    });"
                            L"   });"
                            L"  });"
                            L" });"
                            L"}; 'ok'", oaRunInit);
                        wait_until([&]{ return oaRunInit->done; }, 5000);
                        oaRunInit->Release();

                        auto click_page = [&](int x, int y) {
                            for (const wchar_t* ev : {
                                    L"{\"type\":\"mousePressed\",\"x\":20,\"y\":20,\"button\":\"left\",\"buttons\":1,\"clickCount\":1}",
                                    L"{\"type\":\"mouseReleased\",\"x\":20,\"y\":20,\"button\":\"left\",\"buttons\":0,\"clickCount\":1}"}) {
                                CdpDone* cd = new CdpDone();
                                wv22->CallDevToolsProtocolMethod(L"Input.dispatchMouseEvent", ev, cd);
                                wait_until([&]{ return cd->done; }, 3000);
                                cd->Release();
                            }
                        };
                        click_page(20, 20);
                        std::wstring oaPhase;
                        for (int attempt = 0; attempt < 120; attempt++) {
                            ScriptResultDone* os = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(L"(() => String(window.__oa ? window.__oa.phase : 'missing'))()", os);
                            wait_until([&]{ return os->done; }, 5000);
                            if (os->done && os->succeeded) oaPhase = os->json;
                            bool done = contains(oaPhase, L"done") || contains(oaPhase, L"timeout") || contains(oaPhase, L"nohidden") || contains(oaPhase, L"no-tab");
                            os->Release();
                            if (done) break;
                            pump_ms(100);
                        }
                        std::wstring oaCheckScript =
                            L"(() => { const o = window.__oa;"
                            L" const pBefore = (o.allBefore && o.allBefore.permissions) || [];"
                            L" const pAfter = (o.allAfter && o.allAfter.permissions) || [];"
                            L" const oAfter = (o.allAfter && o.allAfter.origins) || [];"
                            L" return (o.phase === 'done' && o.containsBefore === false &&"
                            L" pBefore.indexOf('activeTab') >= 0 && pBefore.indexOf('scripting') >= 0 &&"
                            L" pBefore.indexOf('tabs') < 0 &&"
                            L" pBefore.indexOf('alarms') < 0 && pBefore.indexOf('notifications') < 0 &&"
                            L" o.beforeExec === 'denied' && o.denied === false && o.containsDenied === false &&"
                            L" o.notificationsDeniedType === 'undefined' && o.granted === true &&"
                            L" o.alarmsAfter === 'object' && o.notificationsAfter === 'undefined' &&"
                            L" o.containsAfter === true && pAfter.indexOf('alarms') >= 0 &&"
                            L" oAfter.indexOf('https://ext.test/*') >= 0 && o.afterExec === 'CREATED_PAGE' &&"
                            L" o.badRequest !== true && o.containsBad === false && o.removed === true &&"
                            L" o.alarmsRemoved === 'undefined' && o.containsRemoved === false &&"
                            L" o.afterRemovedExec === 'denied') ? 'opt-perm-ok' : JSON.stringify(o); })()";
                        std::wstring oaCheckJson;
                        for (int attempt = 0; attempt < 60; attempt++) {
                            ScriptResultDone* oc = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(oaCheckScript.c_str(), oc);
                            wait_until([&]{ return oc->done; }, 5000);
                            if (oc->done && oc->succeeded) oaCheckJson = oc->json;
                            bool ok = contains(oaCheckJson, L"opt-perm-ok");
                            oc->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        std::wstring promptUriWant = L"chrome-extension://" + ids3 + L"/";
                        bool prompt_ok = epph_registered && epph->count == 2 &&
                                         epph->kind == COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION &&
                                         epph->userInitiated == TRUE && epph->v2 && epph->v3 &&
                                         contains(epph->uri, promptUriWant.c_str());
                        check(contains(oaCheckJson, L"opt-perm-ok") && prompt_ok,
                              L"Extension optional permissions/host permissions prompt, deny and allow paths",
                              oaCheckJson + L" prompts=" + std::to_wstring(epph->count) + L" uri=" + epph->uri);
                        if (epph_registered) wv22->remove_PermissionRequested(eptok);
                        epph->Release();
                        std::wstring perm_file = ppath + L"\\Extensions\\" + ids3 + L".permissions.json";
                        std::string perm_bytes = read_file_bytes(perm_file);
                        check(perm_bytes.find("\"permissions\":[]") != std::string::npos &&
                              perm_bytes.find("\"origins\":[]") != std::string::npos &&
                              perm_bytes.find("alarms") == std::string::npos,
                              L"Extension optional permission grants persisted/removed on disk",
                              std::wstring(perm_bytes.begin(), perm_bytes.end()));

                        // activeTab is withheld until a trusted user gesture in the active tab.
                        wv->Navigate(L"https://ext.test/active-target.html");
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"ACTIVE_TARGET") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(700);
                        std::string oaPreStorage = read_file_bytes(ppath + L"\\Extensions\\" + ids3 + L".storage.json");
                        bool withheld = oaPreStorage.find("\"activeTabResult\"") == std::string::npos &&
                                        oaPreStorage.find("\"activeTabError\"") == std::string::npos;
                        check(withheld, L"Extension activeTab withheld without user gesture",
                              std::wstring(oaPreStorage.begin(), oaPreStorage.end()));

                        click_page(20, 20);
                        std::string oaStorage;
                        bool activeOk = false;
                        for (int attempt = 0; attempt < 80; attempt++) {
                            oaStorage = read_file_bytes(ppath + L"\\Extensions\\" + ids3 + L".storage.json");
                            if (oaStorage.find("\"activeTabResult\":\"ACTIVE_TARGET|active-target-body\"") != std::string::npos &&
                                oaStorage.find("\"activeTabUrl\":\"https://ext.test/active-target.html\"") != std::string::npos &&
                                oaStorage.find("\"activeTabError\"") == std::string::npos) {
                                activeOk = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        check(activeOk, L"Extension activeTab temporary host access after user gesture",
                              std::wstring(oaStorage.begin(), oaStorage.end()));

                        // Native action bar click opens the extension action popup and grants activeTab.
                        wv->Navigate(L"https://ext.test/action-target.html");
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"ACTION_TARGET") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        bool trigger_written = write_action_trigger();
                        std::string actionStorage;
                        bool actionOk = false;
                        for (int attempt = 0; attempt < 100; attempt++) {
                            actionStorage = read_file_bytes(ppath + L"\\Extensions\\" + ids3 + L".storage.json");
                            if (actionStorage.find("\"popupOpened\":true") != std::string::npos &&
                                actionStorage.find("\"actionActiveUrl\":\"https://ext.test/action-target.html\"") != std::string::npos &&
                                actionStorage.find("\"actionActiveTitle\":\"ACTION_TARGET\"") != std::string::npos &&
                                actionStorage.find("\"actionTitle\":\"Optional Action\"") != std::string::npos &&
                                actionStorage.find("\"actionTitle2\":\"Optional Action Title\"") != std::string::npos &&
                                actionStorage.find("\"actionBadge\":\"OA\"") != std::string::npos &&
                                actionStorage.find("chrome-extension://" + std::string(ids3.begin(), ids3.end()) + "/popup.html") != std::string::npos) {
                                actionOk = true;
                                break;
                            }
                            pump_ms(100);
                        }
                        std::string action_host_log = read_host_log_env();
                        bool action_host_ok = action_host_log.find("action_clicked") != std::string::npos &&
                                              action_host_log.find("action_popup_open") != std::string::npos &&
                                              action_host_log.find("action_icon_loaded") != std::string::npos &&
                                              action_host_log.find("icon.png") != std::string::npos;
                        check(trigger_written && actionOk && action_host_ok,
                              L"Extension action bar UI popup and action-click activeTab grant",
                              std::wstring(actionStorage.begin(), actionStorage.end()));

                        bool popup_tab_state_ok =
                            actionStorage.find("\"actionPopupTabTitle\":\"Tab Action Title\"") != std::string::npos &&
                            actionStorage.find("\"actionPopupTabBadge\":\"TB\"") != std::string::npos &&
                            actionStorage.find("\"actionPopupTabBadgeAfterGlobal\":\"TB\"") != std::string::npos &&
                            actionStorage.find("\"actionPopupTabTitleAfterGlobal\":\"Tab Action Title\"") != std::string::npos &&
                            actionStorage.find("\"actionPopupTabColor\":[0,204,0,255]") != std::string::npos &&
                            actionStorage.find("\"actionPopupGlobalColor\":[0,0,0,255]") != std::string::npos;
                        check(popup_tab_state_ok,
                              L"Extension action popup reads tab-specific action state",
                              std::wstring(actionStorage.begin(), actionStorage.end()));

                        auto parse_log_int = [](const std::string& line, const std::string& key, int* out) -> bool {
                            size_t pos = line.find(" " + key + "=");
                            if (pos == std::string::npos) return false;
                            pos += key.size() + 2;
                            char* end = nullptr;
                            long v = strtol(line.c_str() + pos, &end, 10);
                            if (end == line.c_str() + pos) return false;
                            *out = static_cast<int>(v);
                            return true;
                        };
                        std::string button_line, popup_line;
                        {
                            size_t start = 0;
                            while (start <= action_host_log.size()) {
                                size_t nl = action_host_log.find('\n', start);
                                std::string line = action_host_log.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
                                if (line.find("action_button_state ") == 0 &&
                                    line.find(" ext=" + ids3a + " ") != std::string::npos &&
                                    line.find(" label=Tab Action Title") != std::string::npos &&
                                    line.find(" badge=TB") != std::string::npos) {
                                    button_line = line;
                                }
                                if (line.find("action_popup_open ") == 0 &&
                                    line.find(" ext=" + ids3a + " ") != std::string::npos) {
                                    popup_line = line;
                                }
                                if (nl == std::string::npos) break;
                                start = nl + 1;
                            }
                        }
                        int btn_sx = 0, btn_sy = 0, btn_w = 0, btn_h = 0;
                        int pop_x = 0, pop_y = 0, pop_w = 0, pop_h = 0, pop_xid = 0;
                        int anc_x = 0, anc_y = 0, anc_w = 0, anc_h = 0;
                        int scr_w = 0, scr_h = 0;
                        bool geometry_fields = !button_line.empty() && !popup_line.empty() &&
                            parse_log_int(button_line, "screen_x", &btn_sx) &&
                            parse_log_int(button_line, "screen_y", &btn_sy) &&
                            parse_log_int(button_line, "w", &btn_w) &&
                            parse_log_int(button_line, "h", &btn_h) &&
                            parse_log_int(popup_line, "xid", &pop_xid) &&
                            parse_log_int(popup_line, "x", &pop_x) &&
                            parse_log_int(popup_line, "y", &pop_y) &&
                            parse_log_int(popup_line, "w", &pop_w) &&
                            parse_log_int(popup_line, "h", &pop_h) &&
                            parse_log_int(popup_line, "anchor_x", &anc_x) &&
                            parse_log_int(popup_line, "anchor_y", &anc_y) &&
                            parse_log_int(popup_line, "anchor_w", &anc_w) &&
                            parse_log_int(popup_line, "anchor_h", &anc_h) &&
                            parse_log_int(popup_line, "screen_w", &scr_w) &&
                            parse_log_int(popup_line, "screen_h", &scr_h);
                        bool popup_anchor_ok = false;
                        std::string geom_line;
                        if (geometry_fields) {
                            int exp_x = anc_x + anc_w / 2 - pop_w / 2;
                            if (exp_x < 0) exp_x = 0;
                            if (exp_x + pop_w > scr_w) exp_x = std::max(0, scr_w - pop_w);
                            int exp_y = anc_y + anc_h + 4;
                            if (exp_y + pop_h > scr_h) exp_y = anc_y - pop_h - 4;
                            if (exp_y < 0) exp_y = 0;
                            if (exp_y + pop_h > scr_h) exp_y = std::max(0, scr_h - pop_h);
                            popup_anchor_ok = anc_x == btn_sx && anc_y == btn_sy &&
                                              anc_w == btn_w && anc_h == btn_h &&
                                              pop_w == (int)lround(360 * page_ratio) && pop_h == (int)lround(260 * page_ratio) &&
                                              pop_x == exp_x && pop_y == exp_y &&
                                              (pop_y >= anc_y + anc_h || pop_y + pop_h <= anc_y);
                            // When the external click helper log is wired in, also verify
                            // the real X11 popup window geometry matches the computed anchor.
                            const char* click_log_env = getenv("WV2_TEST_ACTION_LOG");
                            if (popup_anchor_ok && click_log_env && *click_log_env) {
                                std::string click_log_path(click_log_env);
                                std::wstring click_log_w(click_log_path.begin(), click_log_path.end());
                                std::string want_xid = "popup geometry xid=" + std::to_string(pop_xid) + " ";
                                for (int attempt = 0; attempt < 100; attempt++) {
                                    std::string click_log = read_file_bytes(click_log_w);
                                    size_t pos = click_log.find(want_xid);
                                    if (pos != std::string::npos) {
                                        size_t eol = click_log.find('\n', pos);
                                        geom_line = click_log.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
                                        break;
                                    }
                                    pump_ms(50);
                                }
                                int gx = 0, gy = 0, gw = 0, gh = 0;
                                popup_anchor_ok = !geom_line.empty() &&
                                    parse_log_int(geom_line, "X", &gx) &&
                                    parse_log_int(geom_line, "Y", &gy) &&
                                    parse_log_int(geom_line, "WIDTH", &gw) &&
                                    parse_log_int(geom_line, "HEIGHT", &gh) &&
                                    gx == pop_x && gy == pop_y && gw == pop_w && gh == pop_h;
                            }
                        }
                        check(popup_anchor_ok,
                              L"Extension action popup window anchors to clicked action button",
                              L"button=" + std::wstring(button_line.begin(), button_line.end()) +
                              L" popup=" + std::wstring(popup_line.begin(), popup_line.end()) +
                              L" x11=" + std::wstring(geom_line.begin(), geom_line.end()));

                        if (add3->ext) {
                            RemoveExtensionDone* rm3 = new RemoveExtensionDone();
                            add3->ext->Remove(rm3);
                            wait_until([&]{ return rm3->done; }, 2000);
                            rm3->Release();
                            add3->ext->Release();
                        }
                        add3->Release();

                        // Seed persisted optional grants and re-add the extension so a fresh
                        // runtime loads them from disk without any prompt.
                        wait_until([&]{ return GetFileAttributesW(perm_file.c_str()) == INVALID_FILE_ATTRIBUTES; }, 3000);
                        write_text_file(perm_file,
                            "{\"permissions\":[\"alarms\"],\"origins\":[\"https://ext.test/*\"]}");
                        AddExtensionDone* add4 = new AddExtensionDone();
                        HRESULT ahr4 = prof8->AddBrowserExtension(oadir.c_str(), add4);
                        wait_until([&]{ return add4->done; }, 3000);
                        std::wstring ids4;
                        if (add4->ext) {
                            LPWSTR eid4 = nullptr; add4->ext->get_Id(&eid4); ids4 = take_str(eid4);
                        }
                        wv->Navigate((L"chrome-extension://" + ids4 + L"/page.html").c_str());
                        wait_until([&]{
                            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"OPTACT_PAGE") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(200);
                        ScriptResultDone* persistSd = new ScriptResultDone();
                        wv22->ExecuteScriptWithResult(
                            L"window.__persistedOpt='pending';"
                            L"chrome.permissions.contains({permissions:['alarms'], origins:['https://ext.test/*']}, function(v){"
                            L"  window.__persistedOpt = v;"
                            L"}); 'ok'", persistSd);
                        wait_until([&]{ return persistSd->done; }, 5000);
                        persistSd->Release();
                        std::wstring persistJson;
                        for (int attempt = 0; attempt < 50; attempt++) {
                            ScriptResultDone* ps = new ScriptResultDone();
                            wv22->ExecuteScriptWithResult(
                                L"(() => (window.__persistedOpt === true && typeof chrome.alarms === 'object')"
                                L" ? 'perm-persist-ok' : JSON.stringify({opt:window.__persistedOpt,"
                                L" alarms:typeof chrome.alarms}))()", ps);
                            wait_until([&]{ return ps->done; }, 5000);
                            if (ps->done && ps->succeeded) persistJson = ps->json;
                            bool ok = contains(persistJson, L"perm-persist-ok");
                            ps->Release();
                            if (ok) break;
                            pump_ms(100);
                        }
                        check(SUCCEEDED(ahr4) && ids4 == ids3 && contains(persistJson, L"perm-persist-ok"),
                              L"Extension optional permissions persist across runtime reload", persistJson);
                        if (add4->ext) {
                            RemoveExtensionDone* rm4 = new RemoveExtensionDone();
                            add4->ext->Remove(rm4);
                            wait_until([&]{ return rm4->done; }, 2000);
                            rm4->Release();
                            add4->ext->Release();
                        }
                        add4->Release();
                    }

                    wv22->ClearVirtualHostNameToFolderMapping(L"ext.test");
                    wv->NavigateToString(L"<html><head><title>EXT_PAGE</title></head><body>ext</body></html>");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"EXT_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 5000);

                    EnableExtensionDone* en_done = new EnableExtensionDone();
                    add->ext->Enable(FALSE, en_done);
                    wait_until([&]{ return en_done->done; }, 2000);
                    add->ext->get_IsEnabled(&en);
                    check(en_done->done && SUCCEEDED(en_done->hr) && en == FALSE, L"BrowserExtension Enable");
                    en_done->Release();
                    marker_bytes = read_file_bytes(marker);
                    check(marker_bytes.size() >= 3 && marker_bytes.compare(marker_bytes.size() - 3, 3, "\n0\n") == 0,
                          L"BrowserExtension persisted disabled state", std::to_wstring(marker_bytes.size()));

                    // Disabling an extension prevents its content scripts from running on new documents.
                    wv22->SetVirtualHostNameToFolderMapping(L"ext.test", extweb.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                    wv->Navigate(L"https://ext.test/index.html");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"EXTWEB_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    pump_ms(300);
                    ScriptResultDone* disSd = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"(typeof window.__extRan === 'undefined' && !document.documentElement.getAttribute('data-ext')) ? 'ext-disabled' : 'ext-still-ran'", disSd);
                    wait_until([&]{ return disSd->done; }, 5000);
                    check(disSd->done && disSd->succeeded && contains(disSd->json, L"ext-disabled"),
                          L"BrowserExtension disabled skips content script", disSd->json);
                    disSd->Release();
                    wv22->ClearVirtualHostNameToFolderMapping(L"ext.test");
                    wv->NavigateToString(L"<html><head><title>EXT_PAGE</title></head><body>ext</body></html>");
                    wait_until([&]{
                        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"EXT_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 5000);

                    // A second controller/profile instance on the same profile reloads persisted extension state.
                    {
                        HINSTANCE inst = GetModuleHandleW(nullptr);
                        HWND hwnd3 = CreateWindowExW(0, L"Wv2ExtTestWnd", L"ExtReload", WS_OVERLAPPEDWINDOW, 900, 340,
                                                     320, 200, nullptr, nullptr, inst, nullptr);
                        ShowWindow(hwnd3, SW_SHOWNA);
                        CtrlDone* cd3 = new CtrlDone();
                        env10->CreateCoreWebView2ControllerWithOptions(hwnd3, opts, cd3);
                        wait_until([&]{ return cd3->done; }, 20000);
                        bool reloaded = false;
                        if (cd3->ctrl) {
                            ICoreWebView2* w3 = nullptr;
                            ICoreWebView2_22* w322 = nullptr;
                            if (SUCCEEDED(cd3->ctrl->get_CoreWebView2(&w3)) && w3) {
                                w3->QueryInterface(IID_ICoreWebView2_22, (void**)&w322);
                                ICoreWebView2Profile* pr = nullptr;
                                if (w322 && SUCCEEDED(w322->get_Profile(&pr)) && pr) {
                                    ICoreWebView2Profile8* pr8 = nullptr;
                                    if (SUCCEEDED(pr->QueryInterface(IID_ICoreWebView2Profile8, (void**)&pr8)) && pr8) {
                                        GetExtensionsDone* gd2 = new GetExtensionsDone();
                                        pr8->GetBrowserExtensions(gd2);
                                        wait_until([&]{ return gd2->done; }, 3000);
                                        if (gd2->list) {
                                            UINT cnt2 = 0; gd2->list->get_Count(&cnt2);
                                            for (UINT i = 0; i < cnt2; i++) {
                                                ICoreWebView2BrowserExtension* e2 = nullptr;
                                                if (SUCCEEDED(gd2->list->GetValueAtIndex(i, &e2)) && e2) {
                                                    LPWSTR n2 = nullptr; BOOL en2 = TRUE;
                                                    e2->get_Name(&n2); e2->get_IsEnabled(&en2);
                                                    if (take_str(n2) == L"Wine Test Extension" && en2 == FALSE) reloaded = true;
                                                    e2->Release();
                                                }
                                            }
                                            gd2->list->Release();
                                        }
                                        gd2->Release();
                                        pr8->Release();
                                    }
                                    pr->Release();
                                }
                                if (w322) w322->Release();
                                w3->Release();
                            }
                            cd3->ctrl->Close();
                            cd3->ctrl->Release();
                        }
                        cd3->Release();
                        DestroyWindow(hwnd3);
                        check(reloaded, L"Profile reloads persisted browser extension");
                    }

                    GetExtensionsDone* gd = new GetExtensionsDone();
                    prof8->GetBrowserExtensions(gd);
                    wait_until([&]{ return gd->done; }, 3000);
                    bool found = false; UINT count = 0;
                    if (gd->done && SUCCEEDED(gd->hr) && gd->list) {
                        gd->list->get_Count(&count);
                        for (UINT i = 0; i < count; i++) {
                            ICoreWebView2BrowserExtension* e2 = nullptr;
                            if (SUCCEEDED(gd->list->GetValueAtIndex(i, &e2)) && e2) {
                                LPWSTR n2 = nullptr; e2->get_Name(&n2);
                                if (take_str(n2) == L"Wine Test Extension") found = true;
                                e2->Release();
                            }
                        }
                    }
                    check(gd->done && SUCCEEDED(gd->hr) && count >= 1 && found, L"Profile GetBrowserExtensions");
                    if (gd->list) gd->list->Release();
                    gd->Release();

                    RemoveExtensionDone* rm = new RemoveExtensionDone();
                    add->ext->Remove(rm);
                    wait_until([&]{ return rm->done; }, 2000);
                    check(rm->done && SUCCEEDED(rm->hr), L"BrowserExtension Remove");
                    check(GetFileAttributesW(marker.c_str()) == INVALID_FILE_ATTRIBUTES, L"BrowserExtension removes persisted marker");
                    rm->Release();
                    add->ext->Release();
                }
                add->Release();
            }
            if (prof8) prof8->Release();
            profile->Release();
        }

        ICoreWebView2CookieManager* cm = nullptr;
        check(SUCCEEDED(wv22->get_CookieManager(&cm)) && cm != nullptr, L"get_CookieManager");
        if (cm) {
            ICoreWebView2Cookie* c = nullptr;
            check(SUCCEEDED(cm->CreateCookie(L"name1", L"val1", L"example.test", L"/", &c)) && c, L"CookieManager CreateCookie");
            if (c) {
                c->put_IsHttpOnly(TRUE); BOOL ih = FALSE; c->get_IsHttpOnly(&ih);
                check(ih == TRUE, L"Cookie put/get IsHttpOnly");
                COREWEBVIEW2_COOKIE_SAME_SITE_KIND ssk = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;
                c->get_SameSite(&ssk);
                check(ssk == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX, L"Cookie default SameSite LAX");
                bool ck_ok = true;
                LPWSTR dom = nullptr, path = nullptr, cv = nullptr;
                c->get_Domain(&dom); ck_ok = take_str(dom) == L"example.test" && ck_ok;
                c->get_Path(&path); ck_ok = take_str(path) == L"/" && ck_ok;
                BOOL sess = FALSE; c->get_IsSession(&sess); ck_ok = sess == TRUE && ck_ok;
                double exp0 = 0; c->get_Expires(&exp0);
                c->put_Expires(123456.5); double exp1 = 0; c->get_Expires(&exp1);
                ck_ok = exp1 == 123456.5 && ck_ok;
                c->get_IsSession(&sess); ck_ok = sess == FALSE && ck_ok;
                c->put_Value(L"val-updated"); ck_ok = SUCCEEDED(c->get_Value(&cv)) && take_str(cv) == L"val-updated" && ck_ok;
                BOOL sec = FALSE; c->get_IsSecure(&sec);
                c->put_IsSecure(TRUE); sec = FALSE; c->get_IsSecure(&sec); ck_ok = sec == TRUE && ck_ok;
                c->put_SameSite(COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT);
                ssk = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE; c->get_SameSite(&ssk);
                ck_ok = ssk == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT && ck_ok;
                check(ck_ok, L"Cookie Domain/Path/Expires/IsSession/IsSecure/Value/SameSite accessors");
                // keep session cookie simple for the copy/get test
                c->put_Expires(-1.0);
                ICoreWebView2Cookie* copy = nullptr;
                check(SUCCEEDED(cm->CopyCookie(c, &copy)) && copy, L"CookieManager CopyCookie");
                if (copy) { cm->AddOrUpdateCookie(copy); copy->Release(); }
                c->Release();
            }
            CookiesDone* cd2 = new CookiesDone();
            cm->GetCookies(L"https://example.test/", cd2);
            wait_until([&]{ return cd2->done; }, 3000);
            bool got = false;
            if (cd2->done && SUCCEEDED(cd2->hr) && cd2->list) {
                UINT n = 0; cd2->list->get_Count(&n);
                for (UINT i = 0; i < n; i++) {
                    ICoreWebView2Cookie* cc = nullptr;
                    if (SUCCEEDED(cd2->list->GetValueAtIndex(i, &cc)) && cc) {
                        LPWSTR nm = nullptr; cc->get_Name(&nm);
                        if (take_str(nm) == L"name1") got = true;
                        cc->Release();
                    }
                }
                cd2->list->Release();
            }
            check(got, L"CookieManager GetCookies");
            cd2->Release();
            cm->DeleteAllCookies();
            CookiesDone* cd3 = new CookiesDone();
            cm->GetCookies(L"https://example.test/", cd3);
            wait_until([&]{ return cd3->done; }, 3000);
            UINT n = 99; if (cd3->done && cd3->list) cd3->list->get_Count(&n);
            check(n == 0, L"CookieManager DeleteAllCookies");
            if (cd3->list) cd3->list->Release();
            cd3->Release();

            auto add_cookie = [&](const wchar_t* name, const wchar_t* value, const wchar_t* domain, const wchar_t* path, ICoreWebView2Cookie** out) -> HRESULT {
                ICoreWebView2Cookie* ck = nullptr;
                HRESULT h = cm->CreateCookie(name, value, domain, path, &ck);
                if (SUCCEEDED(h) && ck) {
                    h = cm->AddOrUpdateCookie(ck);
                    if (out) { *out = ck; } else ck->Release();
                }
                return h;
            };
            auto cookie_names = [&](const wchar_t* uri) -> std::wstring {
                CookiesDone* d = new CookiesDone();
                cm->GetCookies(uri, d);
                wait_until([&]{ return d->done; }, 3000);
                std::wstring names;
                if (d->done && d->list) {
                    UINT cnt = 0; d->list->get_Count(&cnt);
                    for (UINT i = 0; i < cnt; i++) {
                        ICoreWebView2Cookie* cc = nullptr;
                        if (SUCCEEDED(d->list->GetValueAtIndex(i, &cc)) && cc) {
                            LPWSTR nm = nullptr; cc->get_Name(&nm);
                            names += take_str(nm) + L",";
                            cc->Release();
                        }
                    }
                    d->list->Release();
                }
                d->Release();
                return names;
            };
            bool del_ok = true;
            ICoreWebView2Cookie* d1 = nullptr;
            del_ok = SUCCEEDED(add_cookie(L"del_one", L"1", L"example.test", L"/", &d1)) && d1 &&
                     SUCCEEDED(cm->DeleteCookie(d1)) && del_ok;
            if (d1) d1->Release();
            pump_ms(100);
            {
                std::wstring left = cookie_names(L"https://example.test/");
                del_ok = contains(left, L"del_one") == false && del_ok;
            }
            del_ok = SUCCEEDED(add_cookie(L"del_two", L"2", L"example.test", L"/", nullptr)) &&
                     SUCCEEDED(add_cookie(L"del_three", L"3", L"example.test", L"/", nullptr)) && del_ok;
            del_ok = SUCCEEDED(cm->DeleteCookies(L"del_two", L"https://example.test/")) && del_ok;
            pump_ms(100);
            {
                std::wstring left = cookie_names(L"https://example.test/");
                del_ok = contains(left, L"del_two") == false && contains(left, L"del_three") && del_ok;
            }
            del_ok = SUCCEEDED(cm->DeleteCookiesWithDomainAndPath(L"del_three", L"example.test", L"/")) && del_ok;
            pump_ms(100);
            {
                std::wstring left = cookie_names(L"https://example.test/");
                del_ok = contains(left, L"del_three") == false && del_ok;
            }
            check(del_ok, L"CookieManager DeleteCookie/DeleteCookies/DeleteCookiesWithDomainAndPath");
            cm->Release();
        }
    }

    // ---- Controller profile options isolate cookie jars ----
    {
        ICoreWebView2ControllerOptions* oopts = nullptr;
        if (env10 && SUCCEEDED(env10->CreateCoreWebView2ControllerOptions(&oopts)) && oopts) {
            oopts->put_ProfileName(L"OtherProfile");
            oopts->put_IsInPrivateModeEnabled(FALSE);
            HINSTANCE inst = GetModuleHandleW(nullptr);
            HWND hwnd2 = CreateWindowExW(0, L"Wv2ExtTestWnd", L"ExtOther", WS_OVERLAPPEDWINDOW, 900, 60, 360, 240,
                                         nullptr, nullptr, inst, nullptr);
            ShowWindow(hwnd2, SW_SHOWNA);
            CtrlDone* cd2 = new CtrlDone();
            hr = env10->CreateCoreWebView2ControllerWithOptions(hwnd2, oopts, cd2);
            check(SUCCEEDED(hr), L"Create second controller with options call");
            wait_until([&]{ return cd2->done; }, 20000);
            check(cd2->done && SUCCEEDED(cd2->hr) && cd2->ctrl != nullptr, L"Second controller callback");
            if (cd2->ctrl) {
                ICoreWebView2* owv = nullptr;
                ICoreWebView2_22* owv22 = nullptr;
                if (SUCCEEDED(cd2->ctrl->get_CoreWebView2(&owv)) && owv) {
                    owv->QueryInterface(IID_ICoreWebView2_22, (void**)&owv22);
                    ICoreWebView2Profile* oprof = nullptr;
                    if (owv22 && SUCCEEDED(owv22->get_Profile(&oprof)) && oprof) {
                        LPWSTR on = nullptr, op = nullptr;
                        oprof->get_ProfileName(&on); oprof->get_ProfilePath(&op);
                        std::wstring oname = take_str(on), opath = take_str(op);
                        check(oname == L"OtherProfile" && contains(opath, L"OtherProfile"), L"Second controller profile options",
                              oname + L"|" + opath);
                        oprof->Release();
                    }
                    ICoreWebView2CookieManager* mainCm = nullptr, *otherCm = nullptr;
                    if (wv22 && SUCCEEDED(wv22->get_CookieManager(&mainCm)) && mainCm &&
                        owv22 && SUCCEEDED(owv22->get_CookieManager(&otherCm)) && otherCm) {
                        ICoreWebView2Cookie* c = nullptr;
                        if (SUCCEEDED(mainCm->CreateCookie(L"iso", L"main", L"iso.test", L"/", &c)) && c) {
                            mainCm->AddOrUpdateCookie(c); c->Release();
                        }
                        pump_ms(400);
                        auto count_cookies = [](ICoreWebView2CookieManager* mgr) {
                            CookiesDone* d = new CookiesDone();
                            mgr->GetCookies(L"https://iso.test/", d);
                            wait_until([&]{ return d->done; }, 3000);
                            UINT n = 99;
                            if (d->done && d->list) d->list->get_Count(&n);
                            if (d->list) d->list->Release();
                            d->Release();
                            return (int)n;
                        };
                        int main_count = count_cookies(mainCm);
                        int other_count = count_cookies(otherCm);
                        check(main_count >= 1 && other_count == 0, L"Profiles isolate cookie jars",
                              L"main=" + std::to_wstring(main_count) + L" other=" + std::to_wstring(other_count));
                    }
                    if (mainCm) mainCm->Release();
                    if (otherCm) otherCm->Release();
                    if (owv22) owv22->Release();
                    if (owv) owv->Release();
                }
                cd2->ctrl->Close();
                cd2->ctrl->Release();
            }
            cd2->Release();
            if (hwnd2) DestroyWindow(hwnd2);
            oopts->Release();
        }
    }

    // ---- WebMessageReceivedEventArgs2 & NewWindowRequestedEventArgs3 ----
    {
        int before = wmh->count;
        ScriptResultDone* sd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(L"chrome.webview.postMessage({hello:'ext'}); 'ok'", sd);
        wait_until([&]{ return wmh->count > before; }, 3000);
        check(wmh->count > before && wmh->v2 && wmh->additional && contains(wmh->last, L"hello"), L"WebMessageReceivedEventArgs2 AdditionalObjects");
        sd->Release();
        int nwbefore = nwh->count;
        CdpDone* nwcdp = new CdpDone();
        wv22->CallDevToolsProtocolMethod(L"Runtime.evaluate",
            L"{\"expression\":\"window.open('https://example.test/popup'); 'opened'\",\"userGesture\":true}", nwcdp);
        wait_until([&]{ return nwh->count > nwbefore; }, 5000);
        nwcdp->Release();
        check(nwh->count > nwbefore && nwh->v3 && nwh->features && nwh->frameInfo && nwh->handledOk &&
              nwh->frameInfo2KindOk && nwh->frameInfo2ParentOk,
              L"NewWindowRequestedEventArgs3 WindowFeatures/OriginalSourceFrameInfo/FrameInfo2",
              std::to_wstring(nwh->count - nwbefore) + L" v3=" + std::to_wstring(nwh->v3) + L" f=" + std::to_wstring(nwh->features) + L" fi=" + std::to_wstring(nwh->frameInfo) + L" h=" + std::to_wstring(nwh->handledOk) + L" fi2=" + std::to_wstring(nwh->frameInfo2KindOk && nwh->frameInfo2ParentOk) + L" uri=" + nwh->uri);
        LPWSTR opener_src = nullptr; wv->get_Source(&opener_src);
        std::wstring opener_url = take_str(opener_src);
        int nwbefore_feat = nwh->count;
        CdpDone* nwfeat = new CdpDone();
        wv22->CallDevToolsProtocolMethod(L"Runtime.evaluate",
            L"{\"expression\":\"window.open('https://example.test/popup-features','FeatureName','left=11,top=22,width=333,height=222,menubar=no,status=no,toolbar=no,scrollbars=no'); 'opened'\",\"userGesture\":true}", nwfeat);
        wait_until([&]{ return nwh->count > nwbefore_feat; }, 5000);
        nwfeat->Release();
        bool nw_feat_ok = nwh->count > nwbefore_feat && nwh->name == L"FeatureName" &&
            nwh->wfHasPosition && nwh->wfLeft == 11 && nwh->wfTop == 22 &&
            nwh->wfHasSize && nwh->wfWidth == 333 && nwh->wfHeight == 222 &&
            !nwh->wfMenu && !nwh->wfStatus && !nwh->wfToolbar && !nwh->wfScroll &&
            !opener_url.empty() && nwh->frameSource == opener_url;
        check(nw_feat_ok,
              L"NewWindowRequestedEventArgs3 WindowFeatures position/size/name/source",
              L"count=" + std::to_wstring(nwh->count - nwbefore_feat) + L" name=" + nwh->name +
              L" pos=" + std::to_wstring(nwh->wfHasPosition ? 1 : 0) + L"," + std::to_wstring(nwh->wfLeft) + L"," + std::to_wstring(nwh->wfTop) +
              L" size=" + std::to_wstring(nwh->wfHasSize ? 1 : 0) + L"," + std::to_wstring(nwh->wfWidth) + L"," + std::to_wstring(nwh->wfHeight) +
              L" vis=" + std::to_wstring(nwh->wfMenu ? 1 : 0) + std::to_wstring(nwh->wfStatus ? 1 : 0) +
              std::to_wstring(nwh->wfToolbar ? 1 : 0) + std::to_wstring(nwh->wfScroll ? 1 : 0) +
              L" src=" + nwh->frameSource + L" opener=" + opener_url);
        int nwbefore2 = nwh->count;
        nwh->useNewWindow = true; nwh->target = wv; nwh->newWindowOk = false;
        ScriptResultDone* nwwinSd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"window.open('data:text/html,<html><head><title>NEWWIN_OK</title></head><body>newwin</body></html>','_blank'); 'opened'", nwwinSd);
        bool nwwin_loaded = wait_until([&]{
            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
            bool ok = t && wcscmp(t, L"NEWWIN_OK") == 0;
            if (t) CoTaskMemFree(t);
            return ok;
        }, 8000);
        nwh->useNewWindow = false; nwh->target = nullptr;
        check(nwh->count > nwbefore2 && nwh->newWindowOk && nwh->handledOk && nwwin_loaded,
              L"NewWindowRequested put_NewWindow navigates target WebView2",
              L"count=" + std::to_wstring(nwh->count - nwbefore2) + L" set=" + std::to_wstring(nwh->newWindowOk) +
              L" handled=" + std::to_wstring(nwh->handledOk) + L" loaded=" + std::to_wstring(nwwin_loaded));
        nwwinSd->Release();
    }

    // ---- FrameCreated / Frame5 / Destroyed ----
    {
        FrameCreatedHandler* fch = new FrameCreatedHandler();
        EventRegistrationToken ftok = {};
        check(SUCCEEDED(wv22->add_FrameCreated(fch, &ftok)), L"add_FrameCreated");
        ScriptResultDone* sd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.createElement('iframe');f.name='childframe';f.src='about:blank';document.body.appendChild(f);return 'added';})()", sd);
        wait_until([&]{ return fch->count > 0 && sd->done; }, 8000);
        check(fch->count > 0 && fch->frame != nullptr, L"FrameCreated event raised");
        if (fch->frame) {
            ICoreWebView2Frame5* f5 = nullptr;
            check(SUCCEEDED(fch->frame->QueryInterface(IID_ICoreWebView2Frame5, (void**)&f5)) && f5, L"Frame QI v5");
            UINT32 fid = 0; BOOL dead = TRUE;
            check(SUCCEEDED(fch->frame->IsDestroyed(&dead)) && dead == FALSE, L"Frame IsDestroyed false on create");
            if (f5) {
                check(SUCCEEDED(f5->get_FrameId(&fid)) && fid > 0, L"Frame FrameId", std::to_wstring(fid));
            }
            LPWSTR fname = nullptr; fch->frame->get_Name(&fname);
            check(take_str(fname) == L"childframe", L"Frame Name", L"");
            if (f5) {
                FrameNameChangedHandler* fnch = new FrameNameChangedHandler();
                EventRegistrationToken fnctok = {};
                HRESULT fnAdd = f5->add_NameChanged(fnch, &fnctok);
                // NameChanged follows the frame's window.name, as in WebView2: the name
                // attribute of the iframe element only names the frame when it is created
                ScriptResultDone* renSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(
                    L"(function(){var f=document.querySelector('iframe');f.src='data:text/html,<body>renamed</body>';return 'renamed';})()", renSd);
                wait_until([&]{ return renSd->done; }, 5000);
                pump_ms(800);
                ExecuteScriptDone* renFrame = new ExecuteScriptDone();
                f5->ExecuteScript(L"window.name = 'renamedframe'; window.name", renFrame);
                wait_until([&]{ return renFrame->done && fnch->count > 0; }, 5000);
                renFrame->Release();
                LPWSTR fname2 = nullptr; fch->frame->get_Name(&fname2);
                std::wstring fname2s = take_str(fname2);
                HRESULT fnRem = (SUCCEEDED(fnAdd) && f5) ? f5->remove_NameChanged(fnctok) : E_FAIL;
                check(SUCCEEDED(fnAdd) && fnRem == S_OK && renSd->done &&
                      fnch->count > 0 && fnch->name == L"renamedframe" && fname2s == L"renamedframe",
                      L"Frame NameChanged event and remove_NameChanged",
                      L"count=" + std::to_wstring(fnch->count) + L" name=" + fname2s);
                renSd->Release();
                fnch->Release();
                VARIANT objVar; VariantInit(&objVar); objVar.vt = VT_I4; objVar.lVal = 7;
                LPCWSTR origins[] = {L"https://example.test"};
                HRESULT aho = f5->AddHostObjectToScriptWithOrigins(L"frameObj", &objVar, 1, origins);
                HRESULT rho = f5->RemoveHostObjectFromScript(L"frameObj");
                check(aho == S_OK && rho == S_OK, L"Frame AddHostObjectToScriptWithOrigins/RemoveHostObjectFromScript");
                VariantClear(&objVar);
            }

            // Frame.ExecuteScript runs in the frame's own JS context and returns JSON.
            ExecuteScriptDone* fsd = new ExecuteScriptDone();
            hr = f5->ExecuteScript(L"window.__frameVal = 41; window.__frameVal + 1", fsd);
            wait_until([&]{ return fsd->done; }, 5000);
            check(SUCCEEDED(hr) && fsd->done && SUCCEEDED(fsd->hr) && fsd->result == L"42",
                  L"Frame ExecuteScript result", fsd->result);
            fsd->Release();
            ScriptResultDone* mainSd = new ScriptResultDone();
            wv22->ExecuteScriptWithResult(L"typeof window.__frameVal", mainSd);
            wait_until([&]{ return mainSd->done; }, 3000);
            check(mainSd->done && mainSd->succeeded && contains(mainSd->json, L"undefined"),
                  L"Frame script scope separate from main", mainSd->json);
            mainSd->Release();

            // Frame web messages: frame -> app, and app -> frame.
            FrameMessageHandler* fmh = new FrameMessageHandler();
            EventRegistrationToken fmtok = {};
            check(SUCCEEDED(f5->add_WebMessageReceived(fmh, &fmtok)), L"Frame add_WebMessageReceived");
            ExecuteScriptDone* fpost = new ExecuteScriptDone();
            f5->ExecuteScript(L"chrome.webview.postMessage({from:'frame'}); 'posted'", fpost);
            wait_until([&]{ return fmh->count > 0 && fpost->done; }, 5000);
            check(fmh->count > 0 && contains(fmh->json, L"frame"), L"Frame WebMessageReceived", fmh->json);
            f5->remove_WebMessageReceived(fmtok);
            fmh->Release();
            fpost->Release();

            ExecuteScriptDone* flisten = new ExecuteScriptDone();
            f5->ExecuteScript(
                L"window.__got=[]; chrome.webview.addEventListener('message', function(e){ window.__got.push(e.data); }); 'ok'", flisten);
            wait_until([&]{ return flisten->done; }, 5000);
            bool fmsg_ok = false;
            std::wstring fmsg_detail;
            if (flisten->done && SUCCEEDED(flisten->hr)) {
                if (f5) {
                    f5->PostWebMessageAsJson(L"{\"n\":7}");
                    f5->PostWebMessageAsString(L"hi-frame");
                }
                pump_ms(300);
                ExecuteScriptDone* fgot = new ExecuteScriptDone();
                f5->ExecuteScript(L"JSON.stringify(window.__got)", fgot);
                wait_until([&]{ return fgot->done; }, 5000);
                fmsg_detail = fgot->result;
                fmsg_ok = fgot->done && SUCCEEDED(fgot->hr) && contains(fgot->result, L"hi-frame") &&
                           contains(fgot->result, L"7");
                fgot->Release();
            }
            check(fmsg_ok, L"Frame PostWebMessageAsJson/AsString", fmsg_detail);
            flisten->Release();

            // PostSharedBufferToScript to the frame and to the main page.
            {
                ICoreWebView2Environment12* env12b = nullptr;
                env->QueryInterface(IID_ICoreWebView2Environment12, (void**)&env12b);
                ExecuteScriptDone* fblisten = new ExecuteScriptDone();
                f5->ExecuteScript(
                    L"window.__sb=null; chrome.webview.addEventListener('sharedbufferreceived', function(e){ window.__sb={txt:new TextDecoder().decode(new Uint8Array(e.getBuffer())), tag:e.additionalData && e.additionalData.tag}; }); 'ok'", fblisten);
                wait_until([&]{ return fblisten->done; }, 5000);
                ICoreWebView2SharedBuffer* sb2 = nullptr;
                if (env12b && SUCCEEDED(env12b->CreateSharedBuffer(64, &sb2)) && sb2 && f5) {
                    BYTE* b = nullptr; sb2->get_Buffer(&b);
                    if (b) memcpy(b, "frame-shared", 12);
                    check(SUCCEEDED(f5->PostSharedBufferToScript(sb2, COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY, L"{\"tag\":\"sbf\"}")),
                          L"Frame PostSharedBufferToScript call");
                    pump_ms(300);
                    ExecuteScriptDone* fbread = new ExecuteScriptDone();
                    f5->ExecuteScript(L"window.__sb ? window.__sb.txt + '|' + window.__sb.tag : 'none'", fbread);
                    wait_until([&]{ return fbread->done; }, 5000);
                    check(fbread->done && SUCCEEDED(fbread->hr) && contains(fbread->result, L"frame-shared") &&
                          contains(fbread->result, L"sbf"), L"Frame sharedbufferreceived event", fbread->result);
                    fbread->Release();
                    sb2->Release();
                }
                fblisten->Release();
                if (env12b) env12b->Release();
            }
            {
                ICoreWebView2Environment12* env12c = nullptr;
                env->QueryInterface(IID_ICoreWebView2Environment12, (void**)&env12c);
                ScriptResultDone* mlisten = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(
                    L"window.__msb=null; chrome.webview.addEventListener('sharedbufferreceived', function(e){ window.__msb={txt:new TextDecoder().decode(new Uint8Array(e.getBuffer())), tag:e.additionalData && e.additionalData.tag}; }); 'ok'", mlisten);
                wait_until([&]{ return mlisten->done; }, 5000);
                ICoreWebView2SharedBuffer* sb3 = nullptr;
                if (env12c && SUCCEEDED(env12c->CreateSharedBuffer(64, &sb3)) && sb3) {
                    BYTE* b = nullptr; sb3->get_Buffer(&b);
                    if (b) memcpy(b, "main-shared", 11);
                    check(SUCCEEDED(wv22->PostSharedBufferToScript(sb3, COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_ONLY, L"{\"tag\":\"msb\"}")),
                          L"PostSharedBufferToScript call");
                    pump_ms(300);
                    ScriptResultDone* mread = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"window.__msb ? window.__msb.txt + '|' + window.__msb.tag : 'none'", mread);
                    wait_until([&]{ return mread->done; }, 5000);
                    check(mread->done && mread->succeeded && contains(mread->json, L"main-shared") && contains(mread->json, L"msb"),
                          L"SharedBufferReceived JS event", mread->json);
                    mread->Release();
                    sb3->Release();
                }
                mlisten->Release();
                if (env12c) env12c->Release();
            }
            {
                // Live READ_WRITE shared buffer synchronization in both directions.
                ICoreWebView2Environment12* env12d = nullptr;
                env->QueryInterface(IID_ICoreWebView2Environment12, (void**)&env12d);
                ScriptResultDone* rwListen = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(
                    L"window.__rw=null; chrome.webview.addEventListener('sharedbufferreceived', function(e){ window.__rw = new Uint8Array(e.getBuffer()); }); 'ok'", rwListen);
                wait_until([&]{ return rwListen->done; }, 5000);
                ICoreWebView2SharedBuffer* sb4 = nullptr;
                if (env12d && SUCCEEDED(env12d->CreateSharedBuffer(64, &sb4)) && sb4) {
                    BYTE* b = nullptr; sb4->get_Buffer(&b);
                    if (b) memcpy(b, "init", 5);
                    HRESULT phr = wv22->PostSharedBufferToScript(sb4, COREWEBVIEW2_SHARED_BUFFER_ACCESS_READ_WRITE, L"{\"rw\":true}");
                    pump_ms(200);
                    ScriptResultDone* read1 = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__rw ? String.fromCharCode.apply(null, Array.from(window.__rw.slice(0,4))) : 'none'", read1);
                    wait_until([&]{ return read1->done; }, 5000);
                    bool initial_ok = SUCCEEDED(phr) && read1->done && read1->succeeded && contains(read1->json, L"init");
                    read1->Release();
                    if (b) memcpy(b, "NAT!", 5);
                    pump_ms(200);
                    ScriptResultDone* read2 = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"window.__rw ? String.fromCharCode.apply(null, Array.from(window.__rw.slice(0,4))) : 'none'", read2);
                    wait_until([&]{ return read2->done; }, 5000);
                    bool native_to_js = read2->done && read2->succeeded && contains(read2->json, L"NAT!");
                    read2->Release();
                    ScriptResultDone* wrote = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(L"if (window.__rw) { window.__rw[0]=74; window.__rw[1]=83; } 'wrote'", wrote);
                    wait_until([&]{ return wrote->done; }, 5000);
                    wrote->Release();
                    pump_ms(250);
                    bool js_to_native = b && b[0] == 'J' && b[1] == 'S' && b[2] == 'T' && b[3] == '!';
                    check(initial_ok && native_to_js && js_to_native, L"SharedBuffer READ_WRITE live synchronization",
                          L"init=" + std::to_wstring(initial_ok) + L" n2j=" + std::to_wstring(native_to_js) +
                          L" j2n=" + std::to_wstring(js_to_native));
                    ScriptResultDone* released = new ScriptResultDone();
                    wv22->ExecuteScriptWithResult(
                        L"(function(){ if (!window.__rw) return -1; var b = window.__rw.buffer;"
                        L" chrome.webview.releaseBuffer(b); return b.byteLength; })()", released);
                    wait_until([&]{ return released->done; }, 5000);
                    check(released->done && released->succeeded && released->json == L"0",
                          L"chrome.webview.releaseBuffer empties the buffer", released->json);
                    released->Release();
                    sb4->Release();
                }
                rwListen->Release();
                if (env12d) env12d->Release();
            }

            // Frame navigation events and DOMContentLoaded.
            {
                FrameNavStartingHandler* fns = new FrameNavStartingHandler();
                FrameContentLoadingHandler* fcl = new FrameContentLoadingHandler();
                FrameNavCompletedHandler* fnc = new FrameNavCompletedHandler();
                FrameDomLoadedHandler* fdl = new FrameDomLoadedHandler();
                EventRegistrationToken nstok = {}, cltok = {}, nctok = {}, dltok = {};
                bool regs = f5 &&
                    SUCCEEDED(f5->add_NavigationStarting(fns, &nstok)) &&
                    SUCCEEDED(f5->add_ContentLoading(fcl, &cltok)) &&
                    SUCCEEDED(f5->add_NavigationCompleted(fnc, &nctok)) &&
                    SUCCEEDED(f5->add_DOMContentLoaded(fdl, &dltok));
                ScriptResultDone* navSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(
                    L"(function(){var f=document.querySelector('iframe');if(!f)return 'none';f.src='data:text/html,<html><body>frame-nav-ok2</body></html>';return 'nav';})()", navSd);
                bool got = wait_until([&]{ return fns->count > 0 && fcl->count > 0 && fnc->count > 0 && fdl->count > 0; }, 6000);
                check(regs && got && fnc->success == TRUE,
                      L"Frame navigation and DOMContentLoaded events",
                      L"ns=" + std::to_wstring(fns->count) + L" cl=" + std::to_wstring(fcl->count) +
                      L" nc=" + std::to_wstring(fnc->count) + L" dl=" + std::to_wstring(fdl->count));
                if (f5) {
                    f5->remove_NavigationStarting(nstok);
                    f5->remove_ContentLoading(cltok);
                    f5->remove_NavigationCompleted(nctok);
                    f5->remove_DOMContentLoaded(dltok);
                }
                fns->Release(); fcl->Release(); fnc->Release(); fdl->Release();
                navSd->Release();
            }

            FrameDestroyedHandler* fdh = new FrameDestroyedHandler();
            EventRegistrationToken dtok2 = {};
            fch->frame->add_Destroyed(fdh, &dtok2);
            ScriptResultDone* sd2 = new ScriptResultDone();
            wv22->ExecuteScriptWithResult(
                L"(function(){var f=document.querySelector('iframe');if(f)f.parentNode.removeChild(f);return 'removed';})()", sd2);
            wait_until([&]{ return fdh->count > 0; }, 6000);
            BOOL dead2 = FALSE; fch->frame->IsDestroyed(&dead2);
            check(fdh->count > 0 && dead2 == TRUE, L"Frame Destroyed event and IsDestroyed");
            fch->frame->remove_Destroyed(dtok2);
            fdh->Release();
            sd2->Release();
            if (f5) f5->Release();
        }
        sd->Release();
        wv22->remove_FrameCreated(ftok);
        if (fch->frame) fch->frame->Release();
        fch->Release();
    }

    // ---- DevTools CDP + event receiver ----
    {
        CdpDone* cdp = new CdpDone();
        hr = wv22->CallDevToolsProtocolMethod(L"Runtime.evaluate",
            L"{\"expression\":\"2+3\",\"returnByValue\":true}", cdp);
        wait_until([&]{ return cdp->done; }, 5000);
        check(SUCCEEDED(hr) && cdp->done && SUCCEEDED(cdp->hr) && contains(cdp->json, L"5"), L"CallDevToolsProtocolMethod Runtime.evaluate", cdp->json);
        cdp->Release();
        CdpDone* cdpS = new CdpDone();
        hr = wv22->CallDevToolsProtocolMethodForSession(L"", L"Runtime.evaluate",
            L"{\"expression\":\"6*7\",\"returnByValue\":true}", cdpS);
        wait_until([&]{ return cdpS->done; }, 5000);
        check(SUCCEEDED(hr) && cdpS->done && SUCCEEDED(cdpS->hr) && contains(cdpS->json, L"42"),
              L"CallDevToolsProtocolMethodForSession Runtime.evaluate", cdpS->json);
        cdpS->Release();

        ICoreWebView2DevToolsProtocolEventReceiver* receiver = nullptr;
        hr = wv22->GetDevToolsProtocolEventReceiver(L"Runtime.consoleAPICalled", &receiver);
        check(SUCCEEDED(hr) && receiver != nullptr, L"GetDevToolsProtocolEventReceiver");
        CdpEventReceived* evh = new CdpEventReceived();
        if (receiver) {
            receiver->add_DevToolsProtocolEventReceived(evh, &tok);
            ScriptResultDone* sd = new ScriptResultDone();
            wv22->ExecuteScriptWithResult(L"console.log('wv2_cdp_event'); 1", sd);
            wait_until([&]{ return evh->count > 0; }, 5000);
            check(evh->count > 0 && contains(evh->json, L"wv2_cdp_event") && evh->args2Ok && evh->sessionGetOk,
                  L"DevTools protocol event received Args2 SessionId", evh->json);
            sd->Release();
            receiver->remove_DevToolsProtocolEventReceived(tok);
            receiver->Release();
        }
        evh->Release();
    }

    // ---- CapturePreview ----
    {
        IStream* png = nullptr;
        CreateStreamOnHGlobal(nullptr, TRUE, &png);
        CaptureDone* cap = new CaptureDone();
        hr = wv22->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, png, cap);
        wait_until([&]{ return cap->done; }, 10000);
        std::string bytes = stream_bytes(png);
        check(SUCCEEDED(hr) && cap->done && SUCCEEDED(cap->hr) && bytes.size() > 100 &&
              bytes.size() > 4 && (unsigned char)bytes[1] == 'P' && (unsigned char)bytes[2] == 'N' && (unsigned char)bytes[3] == 'G',
              L"CapturePreview PNG stream", std::to_wstring(bytes.size()));
        cap->Release(); png->Release();
    }

    // ---- PrintToPdf / PrintToPdfStream ----
    {
        std::wstring pdfPath = file_path(user_data, L"ext_print.pdf");
        HANDLE h = CreateFileW(pdfPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        ICoreWebView2PrintSettings* ps = nullptr; if (env6) env6->CreatePrintSettings(&ps);
        PrintToPdfDone* pd = new PrintToPdfDone();
        hr = wv22->PrintToPdf(pdfPath.c_str(), ps, pd);
        wait_until([&]{ return pd->done; }, 10000);
        std::string pdf = read_file_bytes(pdfPath);
        check(SUCCEEDED(hr) && pd->done && SUCCEEDED(pd->hr) && pd->ok && pdf.size() > 100 && pdf.compare(0,4,"%PDF") == 0,
              L"PrintToPdf writes PDF", std::to_wstring(pdf.size()));
        pd->Release();
        PrintStreamDone* sd = new PrintStreamDone();
        hr = wv22->PrintToPdfStream(ps, sd);
        wait_until([&]{ return sd->done; }, 10000);
        std::string spdf = sd->stream ? stream_bytes(sd->stream) : "";
        check(SUCCEEDED(hr) && sd->done && SUCCEEDED(sd->hr) && spdf.size() > 100 && spdf.compare(0,4,"%PDF") == 0,
              L"PrintToPdfStream returns PDF stream", std::to_wstring(spdf.size()));
        if (sd->stream) sd->stream->Release();
        sd->Release();
        if (ps) ps->Release();
    }

    // ---- WebResourceRequestedEventArgs2 ----
    {
        ResourceHandler* rh = new ResourceHandler(); rh->env = env; env->AddRef();
        wv->add_WebResourceRequested(rh, &tok);
        wv->AddWebResourceRequestedFilter(L"https://wv2.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        NavStartingArgsCheck* unused = nullptr; (void)unused;
        wv->Navigate(L"https://wv2.test/ext");
        wait_until([&]{ return rh->count > 0; }, 5000);
        check(rh->count > 0 && rh->v2 && rh->sourceKind && rh->resourceContextOk &&
              rh->deferralOk && rh->doubleCompleteOk,
              L"WebResourceRequestedEventArgs2 RequestedSourceKind/ResourceContext/Deferral");
        // wait page loaded with title RES2
        bool res_title = false;
        wait_until([&]{
            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
            bool ok = t && wcscmp(t, L"RES2") == 0;
            if (t) CoTaskMemFree(t);
            return ok;
        }, 5000);
        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
        res_title = t && wcscmp(t, L"RES2") == 0; if (t) CoTaskMemFree(t);
        check(res_title, L"WebResourceRequested page loaded");
        wv->remove_WebResourceRequested(tok);
        wv->RemoveWebResourceRequestedFilter(L"https://wv2.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
        env->Release();
        rh->Release();
    }

    // ---- Virtual host mapping + NavigateWithWebResourceRequest ----
    {
        std::wstring vdir = file_path(user_data, L"vhost");
        CreateDirectoryW(vdir.c_str(), nullptr);
        std::wstring vfile = file_path(vdir, L"index.html");
        write_text_file(vfile, "<!doctype html><html><head><title>VHOST_OK</title></head><body><h1 id='h'>virtual</h1></body></html>");
        hr = wv22->SetVirtualHostNameToFolderMapping(L"appassets.test", vdir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        check(SUCCEEDED(hr), L"SetVirtualHostNameToFolderMapping");
        ResponseReceivedHandler* rrh = new ResponseReceivedHandler();
        rrh->content = new ResponseContentHandler();
        EventRegistrationToken rtok = {};
        check(SUCCEEDED(wv22->add_WebResourceResponseReceived(rrh, &rtok)), L"add_WebResourceResponseReceived");
        wv->Navigate(L"https://appassets.test/index.html");
        bool vh_loaded = false;
        wait_until([&]{
            LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
            bool ok = t && wcscmp(t, L"VHOST_OK") == 0;
            if (t) CoTaskMemFree(t);
            return ok;
        }, 8000);
        LPWSTR t = nullptr; wv->get_DocumentTitle(&t);
        vh_loaded = t && wcscmp(t, L"VHOST_OK") == 0; if (t) CoTaskMemFree(t);
        check(vh_loaded, L"Virtual host serves folder file");
        auto has_content = [&]{ return rrh->content->all.find("VHOST_OK") != std::string::npos; };
        wait_until([&]{ return rrh->count > 0 && has_content(); }, 4000);
        check(rrh->got_expected && rrh->expected_headers && has_content(),
              L"WebResourceResponseReceived args/content",
              L"count=" + std::to_wstring(rrh->count) + L" status=" + std::to_wstring(rrh->expected_status) +
              L" uri=" + rrh->expected_uri + L" hdr=" + std::to_wstring(rrh->expected_headers) + L" content=" + std::to_wstring(has_content()));
        wv22->remove_WebResourceResponseReceived(rtok);
        if (rrh->content) rrh->content->Release();
        rrh->Release();

        // CookieManager cookies are shared with CEF's browser cookie jar
        {
            ICoreWebView2CookieManager* pageCm = nullptr;
            ICoreWebView2Cookie* pc = nullptr;
            if (SUCCEEDED(wv22->get_CookieManager(&pageCm)) && pageCm) {
                if (SUCCEEDED(pageCm->CreateCookie(L"pagecookie", L"1", L"appassets.test", L"/", &pc)) && pc) {
                    check(SUCCEEDED(pageCm->AddOrUpdateCookie(pc)), L"CookieManager AddOrUpdateCookie host sync");
                    pc->Release();
                }
                pageCm->Release();
            }
            pump_ms(400);
            ScriptResultDone* cookieSd = new ScriptResultDone();
            wv22->ExecuteScriptWithResult(L"document.cookie", cookieSd);
            wait_until([&]{ return cookieSd->done; }, 5000);
            check(cookieSd->done && cookieSd->succeeded && contains(cookieSd->json, L"pagecookie=1"),
                  L"CookieManager cookie visible to page", cookieSd->json);
            cookieSd->Release();
        }

        // PermissionRequested via geolocation on the secure virtual host page
        std::wstring geofile = file_path(vdir, L"geo.html");
        write_text_file(geofile, "<!doctype html><html><head><title>GEO_PAGE</title></head><body><script>"
            "if (navigator.mediaDevices && navigator.mediaDevices.getUserMedia) navigator.mediaDevices.getUserMedia({audio:true}).then(function(){}, function(){});</script></body></html>");
        PermissionHandler* ph = new PermissionHandler();
        EventRegistrationToken ptok = {};
        check(SUCCEEDED(wv22->add_PermissionRequested(ph, &ptok)), L"add_PermissionRequested");
        wv->Navigate(L"https://appassets.test/geo.html");
        wait_until([&]{ return ph->count > 0; }, 6000);
        check(ph->count > 0 && (ph->kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE || ph->kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA) &&
              contains(ph->uri, L"appassets.test") && ph->v2 && ph->v3,
              L"PermissionRequested media args", std::to_wstring(ph->count) + L" kind=" + std::to_wstring((int)ph->kind) + L" uri=" + ph->uri);
        wv22->remove_PermissionRequested(ptok);
        ph->Release();

        // FramePermissionRequested from an iframe on the secure virtual host page.
        std::wstring iframegeo = file_path(vdir, L"iframe_geo.html");
        write_text_file(iframegeo, "<!doctype html><html><body><script>"
            "if (navigator.mediaDevices && navigator.mediaDevices.getUserMedia) navigator.mediaDevices.getUserMedia({audio:true}).then(function(){}, function(){});</script></body></html>");
        FramePermissionHandler* fph = new FramePermissionHandler();
        FrameCreatedHandler* fch2 = new FrameCreatedHandler();
        EventRegistrationToken fptok = {}, fctok = {};
        check(SUCCEEDED(wv22->add_FrameCreated(fch2, &fctok)), L"add_FrameCreated for frame permission");
        ScriptResultDone* fpsd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.createElement('iframe');f.name='permframe';document.body.appendChild(f);return 'added';})()", fpsd);
        wait_until([&]{ return fpsd->done && fch2->frame != nullptr; }, 5000);
        ICoreWebView2Frame5* pf5 = nullptr;
        if (fch2->frame) fch2->frame->QueryInterface(IID_ICoreWebView2Frame5, (void**)&pf5);
        check(pf5 != nullptr && SUCCEEDED(pf5->add_PermissionRequested(fph, &fptok)), L"Frame add_PermissionRequested");
        ScriptResultDone* fpset = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.querySelector('iframe[name=permframe]');if(f)f.src='https://appassets.test/iframe_geo.html';return 'set';})()", fpset);
        wait_until([&]{ return fph->count > 0; }, 7000);
        check(fph->count > 0 && (fph->kind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE || fph->kind == COREWEBVIEW2_PERMISSION_KIND_CAMERA) &&
              contains(fph->uri, L"appassets.test") && fph->v2 && fph->v3,
              L"FramePermissionRequested media args", std::to_wstring(fph->count) + L" kind=" + std::to_wstring((int)fph->kind) + L" uri=" + fph->uri);
        if (pf5) { pf5->remove_PermissionRequested(fptok); pf5->Release(); }
        wv22->remove_FrameCreated(fctok);
        if (fch2->frame) fch2->frame->Release();
        fch2->Release(); fph->Release(); fpsd->Release(); fpset->Release();

        // Non-media (geolocation) frame permission attribution via distinct iframe origin.
        std::wstring iframegp = file_path(vdir, L"iframe_geo_perm.html");
        write_text_file(iframegp, "<!doctype html><html><body><script>"
            "try { if (window.Notification && Notification.requestPermission) Notification.requestPermission(); } catch(e) {}"
            "if (navigator.geolocation) navigator.geolocation.getCurrentPosition(function(){}, function(){});"
            "</script></body></html>");
        wv22->SetVirtualHostNameToFolderMapping(L"frameassets.test", vdir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        FramePermissionHandler* gph = new FramePermissionHandler();
        FrameCreatedHandler* gch = new FrameCreatedHandler();
        EventRegistrationToken gptok = {}, gctok = {};
        wv22->add_FrameCreated(gch, &gctok);
        ScriptResultDone* gpsd = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.createElement('iframe');f.name='permframegeo';f.setAttribute('allow','geolocation');document.body.appendChild(f);return 'added';})()", gpsd);
        wait_until([&]{ return gpsd->done && gch->frame != nullptr; }, 5000);
        ICoreWebView2Frame5* gf5 = nullptr;
        if (gch->frame) gch->frame->QueryInterface(IID_ICoreWebView2Frame5, (void**)&gf5);
        check(gf5 != nullptr && SUCCEEDED(gf5->add_PermissionRequested(gph, &gptok)), L"Frame add_PermissionRequested geolocation");
        ScriptResultDone* gpset = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.querySelector('iframe[name=permframegeo]');if(f)f.src='https://frameassets.test/iframe_geo_perm.html';return 'set';})()", gpset);
        wait_until([&]{ return gph->count > 0; }, 7000);
        check(gph->count > 0 && (gph->kind == COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION ||
              gph->kind == COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS) &&
              contains(gph->uri, L"frameassets.test"),
              L"FramePermissionRequested geolocation frame attribution",
              L"count=" + std::to_wstring(gph->count) + L" kind=" + std::to_wstring((int)gph->kind) + L" uri=" + gph->uri);
        if (gf5) { gf5->remove_PermissionRequested(gptok); gf5->Release(); }
        wv22->remove_FrameCreated(gctok);
        if (gch->frame) gch->frame->Release();
        gch->Release(); gph->Release(); gpsd->Release(); gpset->Release();

        // Non-media frame permission attribution with two same-origin iframes:
        // the exact requesting frame is identified from renderer API intent even
        // though origin/focused-frame fallback is ambiguous.
        write_text_file(file_path(vdir, L"iframe_idle_same.html"),
            "<!doctype html><html><head><title>IDLE_SAME</title></head><body>idle same</body></html>");
        write_text_file(file_path(vdir, L"iframe_geo_target.html"),
            "<!doctype html><html><head><title>TARGET_SAME</title></head><body>target same</body></html>");
        write_text_file(file_path(vdir, L"sameperm_main.html"),
            "<!doctype html><html><head><title>SAME_MAIN</title></head><body>same main</body></html>");
        wv22->SetVirtualHostNameToFolderMapping(L"sameperm.test", vdir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
        wv->Navigate(L"https://sameperm.test/sameperm_main.html");
        wait_until([&]{
            LPWSTR tt = nullptr; wv->get_DocumentTitle(&tt);
            bool ok = tt && wcscmp(tt, L"SAME_MAIN") == 0;
            if (tt) CoTaskMemFree(tt);
            return ok;
        }, 8000);
        FramePermissionHandler* sph = new FramePermissionHandler();
        FrameCreatedHandler* sch = new FrameCreatedHandler();
        EventRegistrationToken sptok = {}, sctok = {};
        wv22->add_FrameCreated(sch, &sctok);
        ScriptResultDone* ss1 = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.createElement('iframe');f.name='idleSame';"
            L"f.src='https://sameperm.test/iframe_idle_same.html';document.body.appendChild(f);return 'ok';})()", ss1);
        wait_until([&]{ return ss1->done; }, 5000);
        ss1->Release();
        wait_until([&]{ return sch->count >= 1 && sch->frame != nullptr; }, 5000);
        pump_ms(200);
        int frames_before = sch->count;
        ScriptResultDone* ss2 = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.createElement('iframe');f.name='targetSame';"
            L"f.setAttribute('allow','geolocation; notifications');"
            L"f.src='about:blank';document.body.appendChild(f);return 'ok';})()", ss2);
        wait_until([&]{ return ss2->done; }, 5000);
        ss2->Release();
        wait_until([&]{ return sch->count > frames_before && sch->frame != nullptr; }, 5000);
        ICoreWebView2Frame* targetFrame = sch->frame;
        if (targetFrame) targetFrame->AddRef();
        ICoreWebView2Frame5* sf5 = nullptr;
        if (targetFrame) targetFrame->QueryInterface(IID_ICoreWebView2Frame5, (void**)&sf5);
        check(sf5 != nullptr && SUCCEEDED(sf5->add_PermissionRequested(sph, &sptok)),
              L"Frame add_PermissionRequested same-origin geolocation");
        ScriptResultDone* ss4 = new ScriptResultDone();
        wv22->ExecuteScriptWithResult(
            L"(function(){var f=document.querySelector('iframe[name=targetSame]');"
            L"if(f)f.src='https://sameperm.test/iframe_geo_perm.html';return 'ok';})()", ss4);
        wait_until([&]{ return ss4->done; }, 5000);
        ss4->Release();
        wait_until([&]{ return sph->count > 0; }, 7000);
        check(sph->count > 0 && (sph->kind == COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION ||
              sph->kind == COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS) &&
              contains(sph->uri, L"sameperm.test"),
              L"FramePermissionRequested exact same-origin iframe attribution",
              L"count=" + std::to_wstring(sph->count) + L" kind=" + std::to_wstring((int)sph->kind) + L" uri=" + sph->uri);
        if (sf5) { sf5->remove_PermissionRequested(sptok); sf5->Release(); }
        if (targetFrame) targetFrame->Release();
        if (sch->frame) sch->frame->Release();
        sch->Release(); sph->Release();
        wv22->remove_FrameCreated(sctok);
        wv22->ClearVirtualHostNameToFolderMapping(L"sameperm.test");
        wv22->ClearVirtualHostNameToFolderMapping(L"frameassets.test");
        wv22->ClearVirtualHostNameToFolderMapping(L"appassets.test");

        ICoreWebView2Environment2* e2 = nullptr; env->QueryInterface(IID_ICoreWebView2Environment2, (void**)&e2);
        if (e2) {
            ICoreWebView2WebResourceRequest* req = nullptr;
            if (SUCCEEDED(e2->CreateWebResourceRequest(L"https://appassets.test/index.html", L"GET", nullptr, nullptr, &req)) && req) {
                // mapping cleared, so remap to test NavigateWithWebResourceRequest
                wv22->SetVirtualHostNameToFolderMapping(L"appassets.test", vdir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
                wv->NavigateToString(L"<html><head><title>BEFORE_REQ</title></head><body>before</body></html>");
                wait_until([&]{ LPWSTR tt=nullptr; wv->get_DocumentTitle(&tt); bool ok=tt && wcscmp(tt,L"BEFORE_REQ")==0; if(tt) CoTaskMemFree(tt); return ok; }, 3000);
                hr = wv22->NavigateWithWebResourceRequest(req);
                wait_until([&]{ LPWSTR tt=nullptr; wv->get_DocumentTitle(&tt); bool ok=tt && wcscmp(tt,L"VHOST_OK")==0; if(tt) CoTaskMemFree(tt); return ok; }, 8000);
                LPWSTR tt = nullptr; wv->get_DocumentTitle(&tt);
                check(SUCCEEDED(hr) && tt && wcscmp(tt, L"VHOST_OK") == 0, L"NavigateWithWebResourceRequest",
                      L"hr=" + std::to_wstring((long)hr) + L" title=" + (tt ? tt : L"(null)"));
                if (tt) CoTaskMemFree(tt);
                req->Release();
            }
            e2->Release();
        }
    }

    // ---- DownloadStarting / DownloadOperation ----
    {
        DownloadHandler* dh = new DownloadHandler();
        std::wstring dlPath = file_path(user_data, L"dl_out.txt");
        DeleteFileW(dlPath.c_str());
        dh->targetPath = dlPath;
        EventRegistrationToken dtok = {};
        check(SUCCEEDED(wv22->add_DownloadStarting(dh, &dtok)), L"add_DownloadStarting");
        CdpDone* cdp = new CdpDone();
        wv22->CallDevToolsProtocolMethod(L"Runtime.evaluate",
            L"{\"expression\":\"(function(){var a=document.createElement('a');var b=new Blob(['hello-download'],{type:'text/plain'});a.href=URL.createObjectURL(b);a.download='dl_blob.txt';document.body.appendChild(a);a.click();return 'clicked';})()\",\"userGesture\":true}", cdp);
        bool got_event = wait_until([&]{ return dh->count > 0; }, 8000);
        bool completed = false;
        if (got_event && dh->op) {
            completed = wait_until([&]{
                COREWEBVIEW2_DOWNLOAD_STATE st = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
                dh->op->get_State(&st);
                return st == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED;
            }, 10000);
        }
        std::string content = read_file_bytes(dlPath);
        check(got_event, L"DownloadStarting event raised");
        check(dh->op != nullptr && dh->uri.find(L"blob:") == 0, L"DownloadOperation Uri", dh->uri);
        check(dh->op != nullptr && dh->initialPath.size() > 0, L"DownloadStarting initial ResultFilePath", dh->initialPath);
        check(completed && content == "hello-download", L"Download completes to requested path", std::to_wstring(content.size()));
        LPWSTR rp = nullptr; if (dh->op) dh->op->get_ResultFilePath(&rp);
        check(dh->op && take_str(rp) == dlPath, L"DownloadOperation ResultFilePath");
        check(dh->deferralOk && dh->doubleCompleteOk, L"DownloadStarting GetDeferral/Complete");
        if (dh->op) {
            BOOL cr = TRUE; dh->op->get_CanResume(&cr);
            check(dh->stateEv && dh->stateEv->count >= 1, L"DownloadOperation StateChanged event");
            INT64 recv = -1, total = -1;
            dh->op->get_BytesReceived(&recv);
            dh->op->get_TotalBytesToReceive(&total);
            COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON ir = COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_FILE_FAILED;
            dh->op->get_InterruptReason(&ir);
            LPWSTR eet = nullptr; HRESULT eethr = dh->op->get_EstimatedEndTime(&eet);
            bool getters_ok = SUCCEEDED(eethr) && eet != nullptr && recv == 14 && total >= 0 &&
                              ir == COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON_NONE;
            if (eet) CoTaskMemFree(eet);
            check(getters_ok, L"DownloadOperation BytesReceived/TotalBytesToReceive/EstimatedEndTime/InterruptReason",
                  L"recv=" + std::to_wstring(recv) + L" total=" + std::to_wstring(total) +
                  L" ir=" + std::to_wstring((int)ir));
            check(dh->bytesEv && dh->bytesEv->count >= 1, L"DownloadOperation BytesReceivedChanged event");
            check(dh->op->remove_BytesReceivedChanged(dh->bytesTok) == S_OK &&
                  dh->op->remove_EstimatedEndTimeChanged(dh->estTok) == S_OK &&
                  dh->op->remove_StateChanged(dh->stateTok) == S_OK,
                  L"DownloadOperation event removal");
            dh->op->Release();
        }
        if (dh->stateEv) dh->stateEv->Release();
        if (dh->bytesEv) dh->bytesEv->Release();
        if (dh->estEv) dh->estEv->Release();
        wv22->remove_DownloadStarting(dtok);
        dh->Release();
        cdp->Release();

        // Streaming HTTP download: Pause and Resume while bytes are arriving
        DownloadHandler* dh2 = new DownloadHandler();
        std::wstring dlPath2 = file_path(user_data, L"dl_slow.bin");
        DeleteFileW(dlPath2.c_str());
        dh2->targetPath = dlPath2;
        EventRegistrationToken dtok2 = {};
        HRESULT add2 = wv22->add_DownloadStarting(dh2, &dtok2);
        wv->Navigate(L"http://127.0.0.1:18765/download-slow");
        bool got_slow = wait_until([&]{ return dh2->count > 0 && dh2->op != nullptr; }, 8000);
        HRESULT pauseHr = E_FAIL, resumeHr = E_FAIL;
        bool slow_completed = false;
        if (got_slow && dh2->op) {
            wait_until([&]{
                INT64 br = 0; dh2->op->get_BytesReceived(&br); return br > 0;
            }, 3000);
            pauseHr = dh2->op->Pause();
            pump_ms(100);
            resumeHr = dh2->op->Resume();
            slow_completed = wait_until([&]{
                COREWEBVIEW2_DOWNLOAD_STATE st = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
                dh2->op->get_State(&st);
                return st == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED;
            }, 10000);
        }
        std::string slowContent = read_file_bytes(dlPath2);
        check(add2 == S_OK && got_slow && SUCCEEDED(pauseHr) && SUCCEEDED(resumeHr) && slow_completed &&
              slowContent.size() == 61440 && slowContent.compare(0, 12, "SLOWDOWNLOAD") == 0 &&
              dh2->bytesEv && dh2->bytesEv->count >= 1,
              L"DownloadOperation Pause/Resume slow streaming download",
              L"got=" + std::to_wstring(got_slow ? 1 : 0) + L" pause=" + std::to_wstring((long)pauseHr) +
              L" resume=" + std::to_wstring((long)resumeHr) + L" size=" + std::to_wstring(slowContent.size()) +
              L" bytesEv=" + std::to_wstring(dh2->bytesEv ? dh2->bytesEv->count : -1));
        if (dh2->op) dh2->op->Release();
        if (dh2->stateEv) dh2->stateEv->Release();
        if (dh2->bytesEv) dh2->bytesEv->Release();
        if (dh2->estEv) dh2->estEv->Release();
        if (SUCCEEDED(add2)) wv22->remove_DownloadStarting(dtok2);
        dh2->Release();
    }

    // ---- Composition controller ----
    {
        CompDone* comp = new CompDone();
        hr = env10->CreateCoreWebView2CompositionControllerWithOptions(hwnd, opts, comp);
        check(SUCCEEDED(hr), L"CreateCoreWebView2CompositionControllerWithOptions call");
        wait_until([&]{ return comp->done; }, 15000);
        check(comp->done && SUCCEEDED(comp->hr) && comp->ctrl != nullptr, L"Composition controller callback");
        if (comp->ctrl) {
            ICoreWebView2CompositionController4* cc4 = nullptr;
            check(SUCCEEDED(comp->ctrl->QueryInterface(IID_ICoreWebView2CompositionController4, (void**)&cc4)) && cc4, L"CompositionController QI v4");
            ICoreWebView2Controller4* inner = nullptr;
            check(SUCCEEDED(comp->ctrl->QueryInterface(IID_ICoreWebView2Controller4, (void**)&inner)) && inner, L"CompositionController QI Controller4");
            ICoreWebView2* compWv = nullptr;
            if (inner) {
                check(SUCCEEDED(inner->get_CoreWebView2(&compWv)) && compWv, L"Composition controller CoreWebView2");
                RECT rc = {0, 0, 800, 600}; inner->put_Bounds(rc);
            }
            if (cc4) {
                Unknown* unk = new Unknown();
                check(SUCCEEDED(cc4->put_RootVisualTarget(unk)), L"put_RootVisualTarget");
                IUnknown* got = nullptr; cc4->get_RootVisualTarget(&got);
                check(got != nullptr, L"get_RootVisualTarget");
                if (got) { got->Release(); }
                COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS keys = COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE;
                check(SUCCEEDED(cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE, keys, 0, POINT{10, 10})), L"Composition SendMouseInput");

                // Context menu request: default CEF model serialized to MenuItems, custom item
                // inserted and selected with Handled=true raises CustomItemSelected.
                if (compWv) {
                    compWv->NavigateToString(L"<html><head><title>COMP_PAGE</title></head><body style='width:600px;height:400px'>menu target</body></html>");
                    wait_until([&]{
                        LPWSTR t = nullptr; compWv->get_DocumentTitle(&t);
                        bool ok = t && wcscmp(t, L"COMP_PAGE") == 0;
                        if (t) CoTaskMemFree(t);
                        return ok;
                    }, 8000);
                    ICoreWebView2Environment9* cenv9 = nullptr;
                    env->QueryInterface(IID_ICoreWebView2Environment9, (void**)&cenv9);
                    ICoreWebView2ContextMenuItem* citem = nullptr;
                    if (cenv9) cenv9->CreateContextMenuItem(L"Custom Menu Cmd", nullptr, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND_COMMAND, &citem);
                    CustomMenuSelectedHandler* selh = new CustomMenuSelectedHandler();
                    EventRegistrationToken seltok = {}, cmtok = {};
                    if (citem) citem->add_CustomItemSelected(selh, &seltok);
                    ContextMenuCheck* cmh = new ContextMenuCheck(); cmh->custom = citem;
                    ICoreWebView2_11* cwv11 = nullptr;
                    bool cmreg = SUCCEEDED(compWv->QueryInterface(IID_ICoreWebView2_11, (void**)&cwv11)) && cwv11 &&
                                 SUCCEEDED(cwv11->add_ContextMenuRequested(cmh, &cmtok));
                    check(cmreg, L"Composition add_ContextMenuRequested");
                    pump_ms(300);
                    cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE, keys, 0, POINT{120, 120});
                    cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN,
                                        COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON, 0, POINT{120, 120});
                    cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP,
                                        COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{120, 120});
                    wait_until([&]{ return cmh->count > 0 && selh->count > 0; }, 6000);
                    check(cmh->count > 0 && cmh->menuCount > 0 && cmh->inserted && selh->count > 0,
                          L"ContextMenuRequested default items and custom selection",
                          L"events=" + std::to_wstring(cmh->count) + L" items=" + std::to_wstring(cmh->menuCount) +
                          L" inserted=" + std::to_wstring(cmh->inserted) + L" selected=" + std::to_wstring(selh->count));
                    check(cmh->deferralOk && cmh->doubleCompleteOk && cmh->selectedGetOk && cmh->locationOk &&
                          cmh->targetOk && cmh->targetKind == COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE,
                          L"ContextMenuRequested Location/SelectedCommandId/Target/Deferral",
                          L"defer=" + std::to_wstring(cmh->deferralOk ? 1 : 0) +
                          L" sel=" + std::to_wstring(cmh->selectedGetOk ? 1 : 0) +
                          L" loc=" + std::to_wstring(cmh->loc.x) + L"," + std::to_wstring(cmh->loc.y) +
                          L" target=" + std::to_wstring(cmh->targetOk ? 1 : 0) +
                          L" kind=" + std::to_wstring((int)cmh->targetKind) +
                          L" page=" + cmh->targetPage + L" frame=" + cmh->targetFrame);
                    if (cwv11) {
                        if (cmreg) cwv11->remove_ContextMenuRequested(cmtok);
                        cwv11->Release();
                    }
                    // Context menu target variants: link, image, selected text
                    {
                        ICoreWebView2_11* cwv11b = nullptr;
                        ContextMenuTargetCheck* tch = new ContextMenuTargetCheck();
                        EventRegistrationToken tgtTok = {};
                        bool tgtReg = SUCCEEDED(compWv->QueryInterface(IID_ICoreWebView2_11, (void**)&cwv11b)) &&
                                      cwv11b && SUCCEEDED(cwv11b->add_ContextMenuRequested(tch, &tgtTok));
                        const wchar_t* tgtHtml =
                            L"<html><head><title>COMP_TARGET</title></head><body style='margin:0;width:600px;height:400px'>"
                            L"<a href='https://example.test/target-link' style='display:block;width:400px;height:60px'>Link Text Here</a>"
                            L"<img src='data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAFgwJ/lK3J5wAAAABJRU5ErkJggg==' style='display:block;width:80px;height:60px'>"
                            L"<div id='sel' style='width:400px;height:60px'>Selected Words</div></body></html>";
                        compWv->NavigateToString(tgtHtml);
                        wait_until([&]{
                            LPWSTR t = nullptr; compWv->get_DocumentTitle(&t);
                            bool ok = t && wcscmp(t, L"COMP_TARGET") == 0;
                            if (t) CoTaskMemFree(t);
                            return ok;
                        }, 8000);
                        pump_ms(250);
                        auto right_click_at = [&](int x, int y) {
                            cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE,
                                                COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{x, y});
                            cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN,
                                                COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON, 0, POINT{x, y});
                            cc4->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP,
                                                COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{x, y});
                        };
                        int b1 = tch->count;
                        right_click_at(60, 30);
                        bool gotLink = wait_until([&]{ return tch->count > b1; }, 4000);
                        pump_ms(100);
                        bool linkTargetOk = gotLink && tch->kind == COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_PAGE &&
                            tch->hasLinkUri && tch->linkUri == L"https://example.test/target-link" &&
                            !tch->hasSelection && !tch->hasSourceUri;
                        check(tgtReg && linkTargetOk, L"ContextMenuTarget link metadata",
                              L"count=" + std::to_wstring(tch->count) + L" kind=" + std::to_wstring((int)tch->kind) +
                              L" hasLink=" + std::to_wstring(tch->hasLinkUri ? 1 : 0) + L" link=" + tch->linkUri +
                              L" hasText=" + std::to_wstring(tch->hasLinkText ? 1 : 0));
                        int b2 = tch->count;
                        right_click_at(40, 90);
                        bool gotImg = wait_until([&]{ return tch->count > b2; }, 4000);
                        pump_ms(100);
                        bool imgTargetOk = gotImg && tch->kind == COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_IMAGE &&
                            tch->hasSourceUri && contains(tch->sourceUri, L"data:image/png;base64,") && !tch->hasLinkUri;
                        check(imgTargetOk, L"ContextMenuTarget image metadata",
                              L"count=" + std::to_wstring(tch->count) + L" kind=" + std::to_wstring((int)tch->kind) +
                              L" hasSource=" + std::to_wstring(tch->hasSourceUri ? 1 : 0) + L" src=" + tch->sourceUri);
                        ICoreWebView2_22* cwv22 = nullptr;
                        compWv->QueryInterface(IID_ICoreWebView2_22, (void**)&cwv22);
                        CdpDone* selCd = new CdpDone();
                        if (cwv22)
                            cwv22->CallDevToolsProtocolMethod(L"Runtime.evaluate",
                                L"{\"expression\":\"(function(){var d=document.getElementById('sel');var r=document.createRange();r.selectNodeContents(d);var s=getSelection();s.removeAllRanges();s.addRange(r);return 'selected';})()\"}",
                                selCd);
                        wait_until([&]{ return selCd->done; }, 3000);
                        pump_ms(150);
                        int b3 = tch->count;
                        right_click_at(60, 150);
                        bool gotSel = wait_until([&]{ return tch->count > b3; }, 4000);
                        pump_ms(100);
                        bool selTargetOk = gotSel && tch->kind == COREWEBVIEW2_CONTEXT_MENU_TARGET_KIND_SELECTED_TEXT &&
                            tch->hasSelection && tch->selectionText == L"Selected Words" && !tch->hasLinkUri;
                        check(selTargetOk, L"ContextMenuTarget selected text metadata",
                              L"count=" + std::to_wstring(tch->count) + L" kind=" + std::to_wstring((int)tch->kind) +
                              L" hasSel=" + std::to_wstring(tch->hasSelection ? 1 : 0) + L" sel=" + tch->selectionText);
                        if (cwv22) cwv22->Release();
                        selCd->Release();
                        if (cwv11b) {
                            if (tgtReg) cwv11b->remove_ContextMenuRequested(tgtTok);
                            cwv11b->Release();
                        }
                        tch->Release();
                    }
                    if (citem) {
                        citem->remove_CustomItemSelected(seltok);
                        citem->Release();
                    }
                    if (cenv9) cenv9->Release();
                    cmh->Release(); selh->Release();
                }
                ICoreWebView2PointerInfo* pi = nullptr;
                if (env3) env3->CreateCoreWebView2PointerInfo(&pi);
                if (pi) {
                    check(SUCCEEDED(cc4->SendPointerInput(COREWEBVIEW2_POINTER_EVENT_KIND_UPDATE, pi)), L"Composition SendPointerInput");
                    pi->Release();
                }
                HCURSOR cur = nullptr; UINT32 cid = 0;
                check(SUCCEEDED(cc4->get_Cursor(&cur)) && cur && SUCCEEDED(cc4->get_SystemCursorId(&cid)) && cid != 0, L"Composition Cursor/SystemCursorId");
                COREWEBVIEW2_NON_CLIENT_REGION_KIND region = COREWEBVIEW2_NON_CLIENT_REGION_KIND_NOWHERE;
                check(SUCCEEDED(cc4->GetNonClientRegionAtPoint(POINT{20, 20}, &region)) && region == COREWEBVIEW2_NON_CLIENT_REGION_KIND_CLIENT, L"Composition GetNonClientRegionAtPoint");
                ICoreWebView2RegionRectCollectionView* rects = nullptr;
                check(SUCCEEDED(cc4->QueryNonClientRegion(COREWEBVIEW2_NON_CLIENT_REGION_KIND_CAPTION, &rects)) && rects, L"Composition QueryNonClientRegion");
                if (rects) { UINT32 n = 99; rects->get_Count(&n); check(n == 0, L"Composition NonClientRegion count 0"); rects->Release(); }
                DWORD effect = DROPEFFECT_COPY;
                check(SUCCEEDED(cc4->DragEnter(nullptr, 0, POINT{5,5}, &effect)) && effect == DROPEFFECT_COPY, L"Composition DragEnter");
                effect = DROPEFFECT_COPY;
                check(SUCCEEDED(cc4->DragOver(0, POINT{5,5}, &effect)), L"Composition DragOver");
                check(SUCCEEDED(cc4->DragLeave()), L"Composition DragLeave");
                effect = DROPEFFECT_COPY;
                check(SUCCEEDED(cc4->Drop(nullptr, 0, POINT{5,5}, &effect)), L"Composition Drop");
                EvCursor* cursorEv = new EvCursor();
                EventRegistrationToken ctok = {};
                check(SUCCEEDED(cc4->add_CursorChanged(cursorEv, &ctok)), L"Composition add_CursorChanged");
                cc4->remove_CursorChanged(ctok);
                cursorEv->Release();
                EvGotFocus* gfEv = new EvGotFocus(); EventRegistrationToken gftok = {};
                EvLostFocus* lfEv = new EvLostFocus(); EventRegistrationToken lftok = {};
                HRESULT gfAdd = inner ? inner->add_GotFocus(gfEv, &gftok) : E_FAIL;
                HRESULT gfRem = (SUCCEEDED(gfAdd) && inner) ? inner->remove_GotFocus(gftok) : E_FAIL;
                HRESULT lfAdd = inner ? inner->add_LostFocus(lfEv, &lftok) : E_FAIL;
                HRESULT lfRem = (SUCCEEDED(lfAdd) && inner) ? inner->remove_LostFocus(lftok) : E_FAIL;
                check(SUCCEEDED(gfAdd) && SUCCEEDED(gfRem) && SUCCEEDED(lfAdd) && SUCCEEDED(lfRem),
                      L"Controller GotFocus/LostFocus event registration");
                gfEv->Release(); lfEv->Release();
                NonClientRegionHandler* ncr = new NonClientRegionHandler();
                EventRegistrationToken ncrtok = {};
                HRESULT ncrAdd = cc4->add_NonClientRegionChanged(ncr, &ncrtok);
                HRESULT ncrRem = SUCCEEDED(ncrAdd) ? cc4->remove_NonClientRegionChanged(ncrtok) : E_FAIL;
                check(SUCCEEDED(ncrAdd) && SUCCEEDED(ncrRem),
                      L"Composition NonClientRegionChanged event registration");
                ncr->Release();
                IUnknown* provider = nullptr;
                HRESULT aphr = cc4->get_AutomationProvider(&provider);
                check(SUCCEEDED(aphr) && provider != nullptr, L"Composition get_AutomationProvider");
                if (provider) provider->Release();
                cc4->Release();
                unk->Release();
            }
            if (compWv) compWv->Release();
            if (inner) { inner->Close(); inner->Release(); }
        }
        if (comp->ctrl) comp->ctrl->Release();
    }

    // ---- Remaining interface metadata, event removals and profile deletion ----
    {
        HRESULT rmMuted = wv22 ? wv22->remove_IsMutedChanged(mutedTok) : E_FAIL;
        HRESULT rmAudio = wv22 ? wv22->remove_IsDocumentPlayingAudioChanged(audioTok) : E_FAIL;
        HRESULT rmDialog = wv22 ? wv22->remove_IsDefaultDownloadDialogOpenChanged(dlTok) : E_FAIL;
        HRESULT rmFav = wv22 ? wv22->remove_FaviconChanged(favTok) : E_FAIL;
        HRESULT rmStatus = wv22 ? wv22->remove_StatusBarTextChanged(statusTok) : E_FAIL;
        check(SUCCEEDED(rmMuted) && SUCCEEDED(rmAudio) && SUCCEEDED(rmDialog) &&
              SUCCEEDED(rmFav) && SUCCEEDED(rmStatus),
              L"WebView event removal methods",
              L"muted=" + std::to_wstring((long)rmMuted) + L" audio=" + std::to_wstring((long)rmAudio) +
              L" dialog=" + std::to_wstring((long)rmDialog) + L" fav=" + std::to_wstring((long)rmFav) +
              L" status=" + std::to_wstring((long)rmStatus));

        ICoreWebView2_2* wv2e = nullptr;
        ICoreWebView2Environment* envFromWv = nullptr;
        HRESULT envGetHr = E_FAIL;
        if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2e)) && wv2e)
            envGetHr = wv2e->get_Environment(&envFromWv);
        check(SUCCEEDED(envGetHr) && envFromWv != nullptr, L"WebView2 get_Environment");
        if (envFromWv) envFromWv->Release();
        if (wv2e) wv2e->Release();

        ICoreWebView2_5* wv5 = nullptr;
        ClientCertHandler* cch = new ClientCertHandler();
        EventRegistrationToken cctok = {};
        HRESULT ccAdd = E_FAIL, ccRem = E_FAIL;
        if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_5, (void**)&wv5)) && wv5) {
            ccAdd = wv5->add_ClientCertificateRequested(cch, &cctok);
            if (SUCCEEDED(ccAdd)) ccRem = wv5->remove_ClientCertificateRequested(cctok);
        }
        check(SUCCEEDED(ccAdd) && SUCCEEDED(ccRem), L"ClientCertificateRequested event registration");
        if (wv5) wv5->Release();
        cch->Release();

        ICoreWebView2_18* wv18 = nullptr;
        ExternalUriCheck* euh = new ExternalUriCheck();
        bool pageActivated = false;
        EventRegistrationToken eutok = {};
        HRESULT euAdd = E_FAIL, euRem = E_FAIL;
        if (SUCCEEDED(wv->QueryInterface(IID_ICoreWebView2_18, (void**)&wv18)) && wv18) {
            euAdd = wv18->add_LaunchingExternalUriScheme(euh, &eutok);
            if (SUCCEEDED(euAdd)) {
                // an earlier click in the page leaves it user-activated for 5 s, and then the
                // engine rightly reports the navigation as user-initiated
                ScriptResultDone* actSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(L"navigator.userActivation.isActive", actSd);
                wait_until([&]{ return actSd->done; }, 3000);
                pageActivated = actSd->json == L"true";
                actSd->Release();
                ScriptResultDone* mailSd = new ScriptResultDone();
                wv22->ExecuteScriptWithResult(
                    L"setTimeout(function(){ location.href='mailto:test@example.com'; }, 0); 'started'", mailSd);
                wait_until([&]{ return mailSd->done; }, 3000);
                wait_until([&]{ return euh->count > 0; }, 5000);
                pump_ms(100);
                euRem = wv18->remove_LaunchingExternalUriScheme(eutok);
                mailSd->Release();
            }
        }
        check(SUCCEEDED(euAdd) && SUCCEEDED(euRem) && euh->count >= 1 &&
              euh->uri == L"mailto:test@example.com" && euh->userInitiated == pageActivated &&
              !euh->origin.empty() && euh->cancelRoundtrip && euh->deferralOk && euh->doubleCompleteOk,
              L"LaunchingExternalUriScheme event metadata/cancel/deferral",
              L"count=" + std::to_wstring(euh->count) + L" uri=" + euh->uri + L" origin=" + euh->origin +
              L" user=" + std::to_wstring(euh->userInitiated ? 1 : 0));
        if (wv18) wv18->Release();
        euh->Release();

        HRESULT tmhr = wv22 ? wv22->OpenTaskManagerWindow() : E_FAIL;
        HWND tmwnd = nullptr;
        bool tmFound = wait_until([&]{ tmwnd = FindWindowW(L"Wv2TaskManagerWnd", nullptr); return tmwnd != nullptr; }, 3000);
        bool tmOk = SUCCEEDED(tmhr) && tmFound && tmwnd != nullptr;
        if (tmwnd) {
            PostMessageW(tmwnd, WM_CLOSE, 0, 0);
            wait_until([&]{ return FindWindowW(L"Wv2TaskManagerWnd", nullptr) == nullptr; }, 3000);
        }
        check(tmOk, L"OpenTaskManagerWindow creates native task window");

        ICoreWebView2Environment4* env4 = nullptr;
        IUnknown* autoProv = nullptr;
        HRESULT apHr = E_FAIL;
        if (SUCCEEDED(env->QueryInterface(IID_ICoreWebView2Environment4, (void**)&env4)) && env4)
            apHr = env4->GetAutomationProviderForWindow(hwnd, &autoProv);
        check(SUCCEEDED(apHr) && autoProv != nullptr, L"Environment4 GetAutomationProviderForWindow");
        if (autoProv) autoProv->Release();
        if (env4) env4->Release();

        ICoreWebView2Environment3* env3c = nullptr;
        CompDone* comp3 = new CompDone();
        HRESULT comp3hr = E_FAIL;
        if (SUCCEEDED(env->QueryInterface(IID_ICoreWebView2Environment3, (void**)&env3c)) && env3c)
            comp3hr = env3c->CreateCoreWebView2CompositionController(hwnd, comp3);
        wait_until([&]{ return comp3->done; }, 15000);
        check(SUCCEEDED(comp3hr) && comp3->done && SUCCEEDED(comp3->hr) && comp3->ctrl != nullptr,
              L"Environment3 CreateCoreWebView2CompositionController");
        if (comp3->ctrl) {
            ICoreWebView2Controller4* comp3inner = nullptr;
            if (SUCCEEDED(comp3->ctrl->QueryInterface(IID_ICoreWebView2Controller4, (void**)&comp3inner)) && comp3inner) {
                comp3inner->Close();
                comp3inner->Release();
            }
            comp3->ctrl->Release();
        }
        comp3->Release();
        if (env3c) env3c->Release();

        ICoreWebView2Environment5* env5 = nullptr;
        BrowserExitedHandler* beh = new BrowserExitedHandler();
        EventRegistrationToken betok = {};
        HRESULT beAdd = E_FAIL, beRem = E_FAIL;
        if (SUCCEEDED(env->QueryInterface(IID_ICoreWebView2Environment5, (void**)&env5)) && env5) {
            beAdd = env5->add_BrowserProcessExited(beh, &betok);
            if (SUCCEEDED(beAdd)) beRem = env5->remove_BrowserProcessExited(betok);
        }
        check(SUCCEEDED(beAdd) && SUCCEEDED(beRem), L"BrowserProcessExited event registration");
        if (env5) env5->Release();
        beh->Release();

        HRESULT fAdd = E_FAIL, fRem = E_FAIL;
        if (wv22) {
            fAdd = wv22->AddWebResourceRequestedFilterWithRequestSourceKinds(
                L"https://sourcekind.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
            if (SUCCEEDED(fAdd))
                fRem = wv22->RemoveWebResourceRequestedFilterWithRequestSourceKinds(
                    L"https://sourcekind.test/*", COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
                    COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
        }
        check(SUCCEEDED(fAdd) && SUCCEEDED(fRem),
              L"WebResourceRequestedFilterWithRequestSourceKinds add/remove");

        ICoreWebView2Profile* profile = nullptr;
        ICoreWebView2Profile8* prof8 = nullptr;
        ProfileDeletedHandler* pdh = new ProfileDeletedHandler();
        EventRegistrationToken pdtok = {};
        HRESULT pAdd = E_FAIL, pDel = E_FAIL, pRem = E_FAIL;
        if (SUCCEEDED(wv22->get_Profile(&profile)) && profile &&
            SUCCEEDED(profile->QueryInterface(IID_ICoreWebView2Profile8, (void**)&prof8)) && prof8) {
            pAdd = prof8->add_Deleted(pdh, &pdtok);
            pDel = prof8->Delete();
            if (SUCCEEDED(pAdd)) pRem = prof8->remove_Deleted(pdtok);
        }
        check(SUCCEEDED(pAdd) && SUCCEEDED(pDel) && SUCCEEDED(pRem) && pdh->count >= 1,
              L"Profile8 Delete and Deleted event",
              L"count=" + std::to_wstring(pdh->count) + L" del=" + std::to_wstring((long)pDel));
        if (prof8) prof8->Release();
        if (profile) profile->Release();
        pdh->Release();
    }

    // ---- Navigation kinds, error-page ContentLoading, completion and source metadata ----
    {
        ContentLoadingArgsCheck* clh = new ContentLoadingArgsCheck();
        EventRegistrationToken cltok = {};
        HRESULT clreg = wv->add_ContentLoading(clh, &cltok);
        NavCompletedArgsCheck* nch = new NavCompletedArgsCheck();
        EventRegistrationToken nctok = {};
        HRESULT ncreg = wv->add_NavigationCompleted(nch, &nctok);
        SourceChangedArgsCheck* sch = new SourceChangedArgsCheck();
        EventRegistrationToken sctok = {};
        HRESULT screg = wv->add_SourceChanged(sch, &sctok);
        DomContentLoadedArgsCheck* dlh = new DomContentLoadedArgsCheck();
        EventRegistrationToken dltok = {};
        ICoreWebView2_2* wv2 = nullptr;
        HRESULT dlreg = FAILED(wv->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2)) || !wv2
            ? E_NOINTERFACE : wv2->add_DOMContentLoaded(dlh, &dltok);

        // Reload reports RELOAD navigation kind
        size_t beforeKinds = navh->kinds.size();
        HRESULT rlhr = wv->Reload();
        bool reloadKind = false;
        wait_until([&]{
            return navh->kinds.size() > beforeKinds &&
                   navh->kinds.back() == COREWEBVIEW2_NAVIGATION_KIND_RELOAD;
        }, 6000);
        if (navh->kinds.size() > beforeKinds)
            reloadKind = navh->kinds.back() == COREWEBVIEW2_NAVIGATION_KIND_RELOAD;
        check(SUCCEEDED(rlhr) && reloadKind,
              L"NavigationStartingEventArgs3 NavigationKind RELOAD");

        // Navigate two documents, then GoBack reports BACK_OR_FORWARD
        wv->NavigateToString(L"<html><head><title>HIST_A</title></head><body>A</body></html>");
        auto current_title = [&]() -> std::wstring {
            LPWSTR t = nullptr; wv->get_DocumentTitle(&t); return take_str(t);
        };
        wait_until([&]{ return current_title() == L"HIST_A"; }, 8000);
        std::wstring titleA = current_title();
        wv->NavigateToString(L"<html><head><title>HIST_B</title></head><body>B</body></html>");
        wait_until([&]{ return current_title() == L"HIST_B"; }, 8000);
        std::wstring titleB = current_title();
        BOOL canBack = FALSE; wv->get_CanGoBack(&canBack);
        beforeKinds = navh->kinds.size();
        int srcBefore = sch->count;
        HRESULT gbhr = wv->GoBack();
        bool backKind = false;
        wait_until([&]{
            return navh->kinds.size() > beforeKinds &&
                   navh->kinds.back() == COREWEBVIEW2_NAVIGATION_KIND_BACK_OR_FORWARD;
        }, 6000);
        if (navh->kinds.size() > beforeKinds)
            backKind = navh->kinds.back() == COREWEBVIEW2_NAVIGATION_KIND_BACK_OR_FORWARD;
        wait_until([&]{ return current_title() == L"HIST_A"; }, 8000);
        std::wstring titleBack = current_title();
        check(titleA == L"HIST_A" && titleB == L"HIST_B" && canBack && SUCCEEDED(gbhr) && backKind &&
              titleBack == L"HIST_A",
              L"NavigationStartingEventArgs3 NavigationKind BACK_OR_FORWARD via GoBack",
              L"A=" + titleA + L" B=" + titleB + L" back=" + titleBack);

        // Failed navigation: error-page ContentLoading and failed completion metadata
        size_t errBefore = clh->errorCount;
        size_t ncsBefore = nch->count;
        wv->Navigate(L"http://127.0.0.1:13337/unreachable");
        wait_until([&]{ return clh->errorCount > errBefore && nch->count > ncsBefore; }, 12000);
        pump_ms(150);
        bool failedMeta = nch->count > ncsBefore && !nch->lastSuccess &&
                          nch->lastWebError != COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN &&
                          nch->lastNavId > 0 && nch->hasV2;
        check(clh->errorCount > errBefore && clh->lastIsError && failedMeta,
              L"ContentLoading IsErrorPage and NavigationCompleted error metadata",
              L"err=" + std::to_wstring(clh->errorCount) + L" isErr=" + std::to_wstring(clh->lastIsError ? 1 : 0) +
              L" success=" + std::to_wstring(nch->lastSuccess ? 1 : 0) +
              L" webErr=" + std::to_wstring((int)nch->lastWebError) +
              L" id=" + std::to_wstring(nch->lastNavId));

        // SourceChanged/DOMContentLoaded navigation metadata observed during history navigations
        check(clreg == S_OK && ncreg == S_OK && screg == S_OK && dlreg == S_OK &&
              clh->count > 0 && dlh->count > 0 && dlh->lastNavId > 0 &&
              sch->count > srcBefore && sch->lastNewDocument,
              L"SourceChanged IsNewDocument and DOMContentLoaded NavigationId",
              L"cl=" + std::to_wstring(clh->count) + L" dl=" + std::to_wstring(dlh->count) +
              L" src=" + std::to_wstring(sch->count) + L" newDoc=" + std::to_wstring(sch->lastNewDocument ? 1 : 0));

        if (dlreg == S_OK && wv2) wv2->remove_DOMContentLoaded(dltok);
        if (wv2) wv2->Release();
        if (screg == S_OK) wv->remove_SourceChanged(sctok);
        if (ncreg == S_OK) wv->remove_NavigationCompleted(nctok);
        if (clreg == S_OK) wv->remove_ContentLoading(cltok);
        clh->Release(); nch->Release(); sch->Release(); dlh->Release();
    }

    // close down
    ctrl->Close();
    ctrl->Release();
    if (wv22) wv22->Release();
    if (wv) wv->Release();
    if (opts) opts->Release();
    if (env13) env13->Release();
    if (env8) env8->Release();
    if (env10) env10->Release();
    if (env) env->Release();
    if (ed) ed->Release();
    wprintf(L"EXTENDED TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    return g_failures ? 1 : 0;
}
