// Interfaces of WebView2 SDK 1.0.4402.50 that 1.0.2478.35 lacks (public SDK headers only):
// interface versions, controller options 3/4, find in page, and the other new members.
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

#ifndef E_BOUNDS  /* missing from older MinGW headers */
#define E_BOUNDS ((HRESULT)0x8000000BL)
#endif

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

static std::wstring take(LPWSTR s) { std::wstring r = s ? s : L""; CoTaskMemFree(s); return r; }
static std::wstring hexs(HRESULT hr) { wchar_t b[16]; swprintf(b, 16, L"%08lx", (unsigned long)hr); return b; }

#define UNKNOWN_IMPL() \
    LONG ref_ = 1; \
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); } \
    ULONG STDMETHODCALLTYPE Release() override { \
        LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r; }
#define QI_ANY() \
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override { *out = this; AddRef(); return S_OK; }

template <class F> static bool wait_for(F f, DWORD ms)
{
    ULONGLONG end = GetTickCount64() + ms;
    while (!f() && GetTickCount64() < end) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (f()) break;
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 5, QS_ALLINPUT);
    }
    return f();
}

struct EnvDone : ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    ICoreWebView2Environment* env = nullptr;
    bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2Environment* e) override {
        env = e; if (env) env->AddRef(); done = true; return S_OK;
    }
};

struct ControllerDone : ICoreWebView2CreateCoreWebView2ControllerCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    ICoreWebView2Controller* controller = nullptr;
    bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2Controller* c) override {
        controller = c; if (c) c->AddRef(); done = true; return S_OK;
    }
};

struct NavDone : ICoreWebView2NavigationCompletedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) override {
        count++; return S_OK;
    }
};

struct ScriptDone : ICoreWebView2ExecuteScriptCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    std::wstring json;
    bool done = false;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, LPCWSTR r) override { json = r ? r : L""; done = true; return S_OK; }
};

static std::wstring run_script(ICoreWebView2* wv, const wchar_t* script)
{
    ScriptDone* d = new ScriptDone();
    wv->ExecuteScript(script, d);
    wait_for([&] { return d->done; }, 15000);
    std::wstring r = d->json;
    d->Release();
    return r;
}

struct FindStarted : ICoreWebView2FindStartCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    bool done = false;
    HRESULT hr = E_FAIL;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT h) override { hr = h; done = true; return S_OK; }
};

struct FindEvent : ICoreWebView2FindActiveMatchIndexChangedEventHandler,
                   ICoreWebView2FindMatchCountChangedEventHandler {
    LONG ref_ = 1;
    int count = 0;
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return (ULONG)r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void** out) override {
        *out = static_cast<ICoreWebView2FindActiveMatchIndexChangedEventHandler*>(this); AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Find*, IUnknown*) override { count++; return S_OK; }
};

static void test_find(ICoreWebView2Environment* env, ICoreWebView2* wv)
{
    ICoreWebView2Environment15* env15 = nullptr;
    ICoreWebView2_28* wv28 = nullptr;
    env->QueryInterface(IID_ICoreWebView2Environment15, (void**)&env15);
    wv->QueryInterface(IID_ICoreWebView2_28, (void**)&wv28);
    if (!env15 || !wv28) { check(false, L"find interfaces"); return; }

    ICoreWebView2FindOptions* opts = nullptr;
    HRESULT hr = env15->CreateFindOptions(&opts);
    check(SUCCEEDED(hr) && opts, L"Environment15 CreateFindOptions", hexs(hr));
    if (!opts) return;
    BOOL b = FALSE;
    opts->get_ShouldHighlightAllMatches(&b);
    check(b == TRUE, L"FindOptions ShouldHighlightAllMatches defaults to TRUE");
    opts->put_IsCaseSensitive(TRUE);
    opts->get_IsCaseSensitive(&b);
    check(b == TRUE, L"FindOptions IsCaseSensitive round trip");
    opts->put_IsCaseSensitive(FALSE);
    opts->put_FindTerm(L"apple");
    LPWSTR term = nullptr;
    opts->get_FindTerm(&term);
    check(take(term) == L"apple", L"FindOptions FindTerm round trip");

    ICoreWebView2Find* find = nullptr;
    hr = wv28->get_Find(&find);
    check(SUCCEEDED(hr) && find, L"ICoreWebView2_28 Find", hexs(hr));
    if (!find) return;
    ICoreWebView2Find* find2 = nullptr;
    wv28->get_Find(&find2);
    check(find2 == find, L"Find returns the same object");
    if (find2) find2->Release();

    INT32 count = 0, index = 0;
    find->get_MatchCount(&count);
    find->get_ActiveMatchIndex(&index);
    check(count == -1 && index == -1, L"no find session: MatchCount and ActiveMatchIndex -1",
          std::to_wstring(count) + L" " + std::to_wstring(index));
    check(find->FindNext() != S_OK, L"FindNext without a session fails");

    FindEvent* count_ev = new FindEvent(), *index_ev = new FindEvent();
    EventRegistrationToken t1, t2;
    find->add_MatchCountChanged(count_ev, &t1);
    find->add_ActiveMatchIndexChanged(index_ev, &t2);

    FindStarted* started = new FindStarted();
    hr = find->Start(opts, started);
    check(SUCCEEDED(hr), L"Find Start", hexs(hr));
    wait_for([&] { return started->done; }, 10000);
    check(started->done && started->hr == S_OK, L"Find Start completes", hexs(started->hr));
    // results may come in several updates
    wait_for([&] { INT32 c = 0; find->get_MatchCount(&c); return c == 4; }, 5000);
    find->get_MatchCount(&count);
    find->get_ActiveMatchIndex(&index);
    check(count == 4, L"Find counts the 4 case-insensitive matches", std::to_wstring(count));
    check(index == 1, L"Find activates the first match", std::to_wstring(index));
    check(count_ev->count > 0 && index_ev->count > 0, L"MatchCountChanged and ActiveMatchIndexChanged raised");
    started->Release();

    find->FindNext();
    wait_for([&] { INT32 i = 0; find->get_ActiveMatchIndex(&i); return i == 2; }, 5000);
    find->get_ActiveMatchIndex(&index);
    check(index == 2, L"FindNext moves to match 2", std::to_wstring(index));
    find->FindPrevious();
    wait_for([&] { INT32 i = 0; find->get_ActiveMatchIndex(&i); return i == 1; }, 5000);
    find->get_ActiveMatchIndex(&index);
    check(index == 1, L"FindPrevious moves back to match 1", std::to_wstring(index));
    find->FindPrevious();
    wait_for([&] { INT32 i = 0; find->get_ActiveMatchIndex(&i); return i == 4; }, 5000);
    find->get_ActiveMatchIndex(&index);
    check(index == 4, L"FindPrevious wraps around to the last match", std::to_wstring(index));

    opts->put_IsCaseSensitive(TRUE);
    opts->put_FindTerm(L"Apple");
    started = new FindStarted();
    find->Start(opts, started);
    wait_for([&] { return started->done; }, 10000);
    wait_for([&] { INT32 c = 0; find->get_MatchCount(&c); return c == 1; }, 5000);
    find->get_MatchCount(&count);
    check(started->hr == S_OK && count == 1, L"case-sensitive Find counts 1 match", std::to_wstring(count));
    started->Release();

    opts->put_FindTerm(L"zzzz");
    started = new FindStarted();
    find->Start(opts, started);
    wait_for([&] { return started->done; }, 10000);
    find->get_MatchCount(&count);
    find->get_ActiveMatchIndex(&index);
    check(started->hr == S_OK && count == 0 && index == -1, L"Find without matches: 0 matches, no active match",
          std::to_wstring(count) + L" " + std::to_wstring(index));
    started->Release();

    opts->put_FindTerm(L"");
    check(find->Start(opts, nullptr) == E_INVALIDARG, L"Find Start with an empty term is E_INVALIDARG");

    check(find->Stop() == S_OK, L"Find Stop");
    find->get_MatchCount(&count);
    check(count == -1, L"after Stop, MatchCount is -1", std::to_wstring(count));
    find->remove_MatchCountChanged(t1);
    find->remove_ActiveMatchIndexChanged(t2);
    count_ev->Release();
    index_ev->Release();
    find->Release();
    opts->Release();
    wv28->Release();
    env15->Release();
}

static bool write_file(const std::wstring& path, const char* text)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    WriteFile(f, text, (DWORD)strlen(text), &n, nullptr);
    CloseHandle(f);
    return true;
}

static std::string read_file(const std::wstring& path)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "<missing>";
    char buf[256] = {};
    DWORD n = 0;
    ReadFile(f, buf, sizeof(buf) - 1, &n, nullptr);
    CloseHandle(f);
    return std::string(buf, n);
}

static void test_file_system_handles(ICoreWebView2Environment* env, ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2Environment14* env14 = nullptr;
    ICoreWebView2_23* wv23 = nullptr;
    env->QueryInterface(IID_ICoreWebView2Environment14, (void**)&env14);
    wv->QueryInterface(IID_ICoreWebView2_23, (void**)&wv23);
    if (!env14 || !wv23) { check(false, L"file system handle interfaces"); return; }

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2fs_test", file = dir + L"\\read.txt";
    CreateDirectoryW(dir.c_str(), nullptr);
    DeleteFileW((dir + L"\\new.txt").c_str());
    write_file(file, "hello from the app");

    ICoreWebView2FileSystemHandle* bad = nullptr;
    check(env14->CreateWebFileSystemFileHandle(L"relative\\x.txt", COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_ONLY,
                                               &bad) == E_INVALIDARG, L"a relative path is E_INVALIDARG");
    ICoreWebView2FileSystemHandle *fh = nullptr, *dh = nullptr;
    HRESULT hr = env14->CreateWebFileSystemFileHandle(file.c_str(), COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_ONLY, &fh);
    check(SUCCEEDED(hr) && fh, L"CreateWebFileSystemFileHandle", hexs(hr));
    hr = env14->CreateWebFileSystemDirectoryHandle(dir.c_str(), COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_WRITE, &dh);
    check(SUCCEEDED(hr) && dh, L"CreateWebFileSystemDirectoryHandle", hexs(hr));
    if (!fh || !dh) return;
    COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND kind;
    COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION perm;
    LPWSTR p = nullptr;
    dh->get_Kind(&kind);
    dh->get_Permission(&perm);
    dh->get_Path(&p);
    check(kind == COREWEBVIEW2_FILE_SYSTEM_HANDLE_KIND_DIRECTORY && perm == COREWEBVIEW2_FILE_SYSTEM_HANDLE_PERMISSION_READ_WRITE &&
          take(p) == dir, L"FileSystemHandle Kind, Permission and Path");

    IUnknown* items[3] = { fh, dh, nullptr };
    ICoreWebView2ObjectCollection* coll = nullptr;
    hr = env14->CreateObjectCollection(3, items, &coll);
    check(SUCCEEDED(hr) && coll, L"CreateObjectCollection", hexs(hr));
    if (!coll) return;
    UINT32 n = 0;
    coll->get_Count(&n);
    check(n == 3, L"ObjectCollection Count", std::to_wstring(n));
    coll->InsertValueAtIndex(0, fh);
    coll->RemoveValueAtIndex(0);
    coll->get_Count(&n);
    IUnknown* first = nullptr;
    coll->GetValueAtIndex(0, &first);
    check(n == 3 && first == fh, L"ObjectCollection InsertValueAtIndex and RemoveValueAtIndex");
    if (first) first->Release();
    check(coll->GetValueAtIndex(3, &first) == E_BOUNDS, L"ObjectCollection GetValueAtIndex out of range is E_BOUNDS");
    check(coll->RemoveValueAtIndex(5) == E_BOUNDS, L"ObjectCollection RemoveValueAtIndex out of range is E_BOUNDS");

    IUnknown* wrong[1] = { wv };
    ICoreWebView2ObjectCollection* wrong_coll = nullptr;
    env14->CreateObjectCollection(1, wrong, &wrong_coll);
    check(wv23->PostWebMessageAsJsonWithAdditionalObjects(L"{}", wrong_coll) == E_INVALIDARG,
          L"posting an unsupported object is E_INVALIDARG");
    if (wrong_coll) wrong_coll->Release();

    int before = nav->count;
    wv->NavigateToString(LR"(<!doctype html><html><body>fs<script>
window.__fs = 'waiting';
chrome.webview.addEventListener('message', async (e) => {
  try {
    const objs = e.additionalObjects, [f, d, n] = objs, r = {};
    r.count = objs.length; r.nul = n === null; r.data = e.data;
    r.fkind = f.kind; r.fname = f.name; r.finst = f instanceof FileSystemFileHandle;
    r.text = await (await f.getFile()).text();
    r.fperm = await f.queryPermission({mode: 'readwrite'});
    try { await f.createWritable(); r.roWrite = 'allowed'; } catch (x) { r.roWrite = x.name; }
    r.dkind = d.kind; r.dinst = d instanceof FileSystemDirectoryHandle;
    const nf = await d.getFileHandle('new.txt', {create: true});
    const w = await nf.createWritable();
    await w.write('written '); await w.write({type: 'write', position: 8, data: 'by the page'}); await w.close();
    r.back = await (await nf.getFile()).text();
    const sub = await d.getDirectoryHandle('sub', {create: true});
    r.resolve = JSON.stringify(await d.resolve(sub));
    r.same = await sub.isSameEntry(await d.getDirectoryHandle('sub'));
    r.list = []; for await (const [k, h] of d.entries()) r.list.push(k + ':' + h.kind); r.list.sort();
    await d.removeEntry('sub');
    try { await d.getFileHandle('..'); r.trav = 'allowed'; } catch (x) { r.trav = x.name; }
    try { await d.getFileHandle('missing.txt'); r.missing = 'found'; } catch (x) { r.missing = x.name; }
    try { __wv2_fs('read', 'forged', ''); r.forged = 'allowed'; } catch (x) { r.forged = 'refused'; }
    window.__fs = JSON.stringify(r);
  } catch (x) { window.__fs = 'error ' + x.name + ' ' + x.message; }
});
</script></body></html>)");
    wait_for([&] { return nav->count > before; }, 20000);
    hr = wv23->PostWebMessageAsJsonWithAdditionalObjects(L"{\"hello\":1}", coll);
    check(SUCCEEDED(hr), L"PostWebMessageAsJsonWithAdditionalObjects", hexs(hr));
    std::wstring res;
    wait_for([&] {
        res = run_script(wv, L"window.__fs");
        return res != L"\"waiting\"";
    }, 15000);
    wprintf(L"INFO fs result %ls\n", res.c_str());
    auto has = [&](const wchar_t* s) { return res.find(s) != std::wstring::npos; };
    check(has(L"\\\"count\\\":3") && has(L"\\\"nul\\\":true") && has(L"\\\"hello\\\":1"),
          L"the page gets the message and 3 additional objects, the last null");
    check(has(L"\\\"fkind\\\":\\\"file\\\"") && has(L"\\\"fname\\\":\\\"read.txt\\\"") && has(L"\\\"finst\\\":true"),
          L"a FileSystemFileHandle named read.txt");
    check(has(L"\\\"text\\\":\\\"hello from the app\\\""), L"getFile reads the granted file");
    check(has(L"\\\"fperm\\\":\\\"prompt\\\"") && has(L"\\\"roWrite\\\":\\\"NotAllowedError\\\""),
          L"a read-only handle cannot be written");
    check(has(L"\\\"dkind\\\":\\\"directory\\\"") && has(L"\\\"dinst\\\":true"), L"a FileSystemDirectoryHandle");
    check(has(L"\\\"back\\\":\\\"written by the page\\\""), L"createWritable writes a new file in the granted folder");
    check(read_file(dir + L"\\new.txt") == "written by the page", L"the application sees the page's file");
    check(has(L"\\\"resolve\\\":\\\"[\\\\\\\"sub\\\\\\\"]\\\"") && has(L"\\\"same\\\":true"),
          L"getDirectoryHandle, resolve and isSameEntry");
    check(has(L"new.txt:file") && has(L"read.txt:file") && has(L"sub:directory"), L"entries lists the folder");
    check(GetFileAttributesW((dir + L"\\sub").c_str()) == INVALID_FILE_ATTRIBUTES, L"removeEntry removes the folder");
    check(has(L"\\\"trav\\\":\\\"TypeError\\\"") && has(L"\\\"missing\\\":\\\"NotFoundError\\\""),
          L"'..' is refused and a missing file is NotFoundError");
    check(has(L"\\\"forged\\\":\\\"refused\\\""), L"a forged handle token is refused");
    coll->Release();
    fh->Release();
    dh->Release();
    wv23->Release();
    env14->Release();
}

struct SaveAsDone : ICoreWebView2ShowSaveAsUICompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    bool done = false;
    HRESULT hr = E_PENDING;
    COREWEBVIEW2_SAVE_AS_UI_RESULT result = (COREWEBVIEW2_SAVE_AS_UI_RESULT)-1;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT h, COREWEBVIEW2_SAVE_AS_UI_RESULT r) override {
        hr = h; result = r; done = true; return S_OK;
    }
};

struct SaveAsShowing : ICoreWebView2SaveAsUIShowingEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    std::wstring path, mime, default_path;
    COREWEBVIEW2_SAVE_AS_KIND kind = COREWEBVIEW2_SAVE_AS_KIND_DEFAULT;
    bool cancel = false, allow_replace = true, defer = false, bad_kind_rejected = false;
    int count = 0;
    ICoreWebView2Deferral* deferral = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2SaveAsUIShowingEventArgs* a) override {
        count++;
        LPWSTR s = nullptr;
        a->get_ContentMimeType(&s); mime = take(s);
        a->get_SaveAsFilePath(&s); default_path = take(s);
        bad_kind_rejected = a->put_Kind((COREWEBVIEW2_SAVE_AS_KIND)9) == E_INVALIDARG;
        a->put_SuppressDefaultDialog(TRUE);
        a->put_SaveAsFilePath(path.c_str());
        a->put_Kind(kind);
        a->put_AllowReplace(allow_replace);
        a->put_Cancel(cancel);
        if (defer) a->GetDeferral(&deferral);
        return S_OK;
    }
};

struct SecurityCheck : ICoreWebView2SaveFileSecurityCheckStartingEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    std::wstring origin, ext, path;
    bool cancel = false;
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2SaveFileSecurityCheckStartingEventArgs* a) override {
        count++;
        LPWSTR s = nullptr;
        a->get_DocumentOriginUri(&s); origin = take(s);
        a->get_FileExtension(&s); ext = take(s);
        a->get_FilePath(&s); path = take(s);
        a->put_CancelSave(cancel);
        return S_OK;
    }
};

static std::wstring file_url(const std::wstring& path)
{
    std::wstring u = L"file:///" + path;
    for (auto& c : u) if (c == L'\\') c = L'/';
    return u;
}

static void test_save_as(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_25* wv25 = nullptr;
    ICoreWebView2_26* wv26 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_25, (void**)&wv25);
    wv->QueryInterface(IID_ICoreWebView2_26, (void**)&wv26);
    if (!wv25 || !wv26) { check(false, L"Save As interfaces"); return; }

    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2saveas", out = dir + L"\\out";
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW(out.c_str(), nullptr);
    write_file(dir + L"\\style.css", "body { color: rgb(1, 2, 3); }");
    write_file(dir + L"\\note.txt", "plain text file");
    // a 1x1 PNG
    static const unsigned char png[] = {0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0,0,0,0x0d,0x49,0x48,0x44,0x52,0,0,0,1,0,0,0,1,8,6,0,0,0,0x1f,0x15,0xc4,0x89,0,0,0,0x0d,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0xf8,0xcf,0xc0,0xf0,0x1f,0,5,0,1,0xff,0x89,0x99,0x3d,0x1d,0,0,0,0,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,0x82};
    {
        HANDLE f = CreateFileW((dir + L"\\dot.png").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD n; WriteFile(f, png, sizeof(png), &n, nullptr); CloseHandle(f);
    }
    write_file(dir + L"\\page.html", "<!doctype html><html><head><title>Saved: page?</title>"
               "<link rel=stylesheet href=style.css></head><body><p id=t>save me</p><img src=dot.png></body></html>");
    const wchar_t* names[] = {L"complete.html", L"htmlonly.html", L"single.mhtml", L"exists.txt", L"note.txt"};
    for (auto n : names) DeleteFileW((out + L"\\" + n).c_str());
    write_file(out + L"\\exists.txt", "keep");

    int before = nav->count;
    wv->Navigate(file_url(dir + L"\\page.html").c_str());
    wait_for([&] { return nav->count > before; }, 20000);

    SaveAsShowing* showing = new SaveAsShowing();
    SecurityCheck* security = new SecurityCheck();
    EventRegistrationToken t1, t2;
    wv25->add_SaveAsUIShowing(showing, &t1);
    wv26->add_SaveFileSecurityCheckStarting(security, &t2);
    auto save = [&](const std::wstring& path, COREWEBVIEW2_SAVE_AS_KIND kind) {
        showing->path = path;
        showing->kind = kind;
        SaveAsDone* d = new SaveAsDone();
        HRESULT hr = wv25->ShowSaveAsUI(d);
        if (SUCCEEDED(hr)) wait_for([&] { return d->done; }, 20000);
        COREWEBVIEW2_SAVE_AS_UI_RESULT r = d->result;
        if (FAILED(hr)) r = (COREWEBVIEW2_SAVE_AS_UI_RESULT)-2;
        d->Release();
        return r;
    };

    check(save(out + L"\\complete.html", COREWEBVIEW2_SAVE_AS_KIND_DEFAULT) == COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS,
          L"silent Save As, default kind");
    check(showing->mime == L"text/html", L"SaveAsUIShowing ContentMimeType", showing->mime);
    check(showing->default_path.find(L"Saved_ page_.html") != std::wstring::npos, L"the default path is named after the title",
          showing->default_path);
    check(showing->bad_kind_rejected, L"an unknown Kind is E_INVALIDARG");
    std::string html = read_file(out + L"\\complete.html");
    check(html.find("save me") != std::string::npos && html.find("complete_files/dot.png") != std::string::npos &&
          html.find("complete_files/style.css") != std::string::npos, L"a complete save points at its saved resources");
    check(read_file(out + L"\\complete_files\\style.css").find("rgb(1, 2, 3)") != std::string::npos &&
          GetFileAttributesW((out + L"\\complete_files\\dot.png").c_str()) != INVALID_FILE_ATTRIBUTES,
          L"a complete save writes the page's resources");
    check(security->count == 1 && security->ext == L".html" && security->path == out + L"\\complete.html" &&
          security->origin == L"file://", L"SaveFileSecurityCheckStarting with path, extension and origin",
          security->origin + L" " + security->ext);

    check(save(out + L"\\htmlonly.html", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS &&
          read_file(out + L"\\htmlonly.html").find("<p id=\"t\">save me</p>") != std::string::npos,
          L"Save As HTML only");
    check(save(out + L"\\single.mhtml", COREWEBVIEW2_SAVE_AS_KIND_SINGLE_FILE) == COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS &&
          read_file(out + L"\\single.mhtml").find("MIME-Version") != std::string::npos, L"Save As single file (MHTML)");

    showing->allow_replace = false;
    check(save(out + L"\\exists.txt", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_FILE_ALREADY_EXISTS &&
          read_file(out + L"\\exists.txt") == "keep", L"an existing file without AllowReplace is FILE_ALREADY_EXISTS");
    showing->allow_replace = true;
    check(save(L"relative.html", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH,
          L"a relative path is INVALID_PATH");
    check(save(L"Q:\\nowhere\\x.html", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_INVALID_PATH,
          L"a missing folder is INVALID_PATH");
    showing->cancel = true;
    check(save(out + L"\\cancel.html", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED,
          L"Cancel is CANCELLED");
    showing->cancel = false;
    security->cancel = true;
    check(save(out + L"\\cancel.html", COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY) == COREWEBVIEW2_SAVE_AS_UI_RESULT_CANCELLED &&
          GetFileAttributesW((out + L"\\cancel.html").c_str()) == INVALID_FILE_ATTRIBUTES, L"CancelSave stops the save");
    security->cancel = false;

    // a deferral holds the save until it completes
    showing->defer = true;
    showing->path = out + L"\\deferred.html";
    showing->kind = COREWEBVIEW2_SAVE_AS_KIND_HTML_ONLY;
    DeleteFileW(showing->path.c_str());
    SaveAsDone* d = new SaveAsDone();
    wv25->ShowSaveAsUI(d);
    wait_for([&] { return showing->deferral != nullptr; }, 15000);
    wait_for([&] { return false; }, 500);
    check(!d->done, L"a deferral holds Save As");
    if (showing->deferral) { showing->deferral->Complete(); showing->deferral->Release(); showing->deferral = nullptr; }
    wait_for([&] { return d->done; }, 15000);
    check(d->result == COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS, L"Save As finishes when the deferral completes");
    d->Release();
    showing->defer = false;

    before = nav->count;
    wv->Navigate(file_url(dir + L"\\note.txt").c_str());
    wait_for([&] { return nav->count > before; }, 20000);
    check(save(out + L"\\note.txt", COREWEBVIEW2_SAVE_AS_KIND_COMPLETE) == COREWEBVIEW2_SAVE_AS_UI_RESULT_KIND_NOT_SUPPORTED,
          L"a text document cannot be saved as a complete page");
    check(save(out + L"\\note.txt", COREWEBVIEW2_SAVE_AS_KIND_DEFAULT) == COREWEBVIEW2_SAVE_AS_UI_RESULT_SUCCESS &&
          read_file(out + L"\\note.txt") == "plain text file" && showing->mime == L"text/plain",
          L"a text document is saved as it was loaded", showing->mime);

    wv25->remove_SaveAsUIShowing(t1);
    wv26->remove_SaveFileSecurityCheckStarting(t2);
    showing->Release();
    security->Release();
    wv25->Release();
    wv26->Release();
}

struct AllowNotifications : ICoreWebView2PermissionRequestedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    int asked = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* a) override {
        COREWEBVIEW2_PERMISSION_KIND k;
        a->get_PermissionKind(&k);
        if (k == COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS) { asked++; a->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW); }
        return S_OK;
    }
};

struct CloseRequested : ICoreWebView2NotificationCloseRequestedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    int count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Notification*, IUnknown*) override { count++; return S_OK; }
};

struct NotificationSeen : ICoreWebView2NotificationReceivedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    int count = 0;
    std::wstring origin, title, body, tag, lang, icon;
    COREWEBVIEW2_TEXT_DIRECTION_KIND dir = COREWEBVIEW2_TEXT_DIRECTION_KIND_DEFAULT;
    BOOL renotify = FALSE, require = FALSE, silent = FALSE;
    double timestamp = 0;
    std::vector<UINT64> vibrate;
    ICoreWebView2Notification* last = nullptr;
    CloseRequested* closer = new CloseRequested();
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2NotificationReceivedEventArgs* a) override {
        count++;
        LPWSTR s = nullptr;
        a->get_SenderOrigin(&s); origin = take(s);
        ICoreWebView2Notification* n = nullptr;
        a->get_Notification(&n);
        n->get_Title(&s); title = take(s);
        n->get_Body(&s); body = take(s);
        n->get_Tag(&s); tag = take(s);
        n->get_Language(&s); lang = take(s);
        n->get_IconUri(&s); icon = take(s);
        n->get_Direction(&dir);
        n->get_ShouldRenotify(&renotify);
        n->get_RequiresInteraction(&require);
        n->get_IsSilent(&silent);
        n->get_Timestamp(&timestamp);
        UINT32 c = 0; UINT64* v = nullptr;
        n->GetVibrationPattern(&c, &v);
        vibrate.assign(v, v + c);
        CoTaskMemFree(v);
        EventRegistrationToken t;
        n->add_CloseRequested(closer, &t);
        a->put_Handled(TRUE);
        if (last) last->Release();
        last = n;
        return S_OK;
    }
};

static void test_notifications(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_24* wv24 = nullptr;
    ICoreWebView2_3* wv3 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_24, (void**)&wv24);
    wv->QueryInterface(IID_ICoreWebView2_3, (void**)&wv3);
    if (!wv24 || !wv3) { check(false, L"notification interfaces"); return; }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2notify";
    CreateDirectoryW(dir.c_str(), nullptr);
    write_file(dir + L"\\page.html", "<!doctype html><title>notify</title><body>notify</body>");
    wv3->SetVirtualHostNameToFolderMapping(L"wv2notify.example", dir.c_str(), COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
    AllowNotifications* allow = new AllowNotifications();
    NotificationSeen* seen = new NotificationSeen();
    EventRegistrationToken t1, t2;
    wv->add_PermissionRequested(allow, &t1);
    wv24->add_NotificationReceived(seen, &t2);
    int before = nav->count;
    wv->Navigate(L"https://wv2notify.example/page.html");
    wait_for([&] { return nav->count > before; }, 20000);

    run_script(wv, L"window.__perm = 'asking'; Notification.requestPermission().then(p => window.__perm = p); 1");
    std::wstring perm;
    wait_for([&] { perm = run_script(wv, L"window.__perm"); return perm != L"\"asking\""; }, 15000);
    // the permission is remembered in the profile, as in Edge: the application is asked the first time
    check(perm == L"\"granted\"", L"Notification.requestPermission is granted through PermissionRequested",
          perm + L" asked " + std::to_wstring(allow->asked));

    run_script(wv, LR"(window.__ev = [];
      const n = new Notification('Hello', {body: 'from the page', tag: 't1', lang: 'en', dir: 'rtl', icon: '/i.png',
                                           requireInteraction: true, silent: true, vibrate: [100, 50, 200], timestamp: 1700000000000});
      window.__n = n;
      ['show', 'click', 'close', 'error'].forEach(t => n.addEventListener(t, () => window.__ev.push(t)));
      n.onclick = () => window.__ev.push('onclick'); 1)");
    wait_for([&] { return seen->count > 0; }, 10000);
    check(seen->count == 1 && seen->title == L"Hello" && seen->body == L"from the page" && seen->tag == L"t1" &&
          seen->lang == L"en", L"NotificationReceived with title, body, tag and language");
    check(seen->origin == L"https://wv2notify.example", L"SenderOrigin", seen->origin);
    check(seen->dir == COREWEBVIEW2_TEXT_DIRECTION_KIND_RIGHT_TO_LEFT && seen->require && seen->silent && !seen->renotify,
          L"Direction, RequiresInteraction, IsSilent and ShouldRenotify");
    check(seen->icon == L"https://wv2notify.example/i.png", L"IconUri is absolute", seen->icon);
    check(seen->timestamp == 1700000000000.0 && seen->vibrate.size() == 3 && seen->vibrate[2] == 200,
          L"Timestamp and GetVibrationPattern");
    if (seen->last) {
        seen->last->ReportShown();
        seen->last->ReportClicked();
        std::wstring ev;
        wait_for([&] { ev = run_script(wv, L"window.__ev.join(',')"); return ev.find(L"onclick") != std::wstring::npos; }, 5000);
        check(ev == L"\"show,onclick,click\"", L"ReportShown and ReportClicked fire show and click in the page", ev);
        run_script(wv, L"window.__n.close(); 1");
        wait_for([&] { return seen->closer->count > 0; }, 5000);
        check(seen->closer->count == 1, L"the page's close() raises CloseRequested");
        seen->last->ReportClosed();
        wait_for([&] { ev = run_script(wv, L"window.__ev.join(',')"); return ev.find(L"close") != std::wstring::npos; }, 5000);
        check(ev == L"\"show,onclick,click,close\"", L"ReportClosed fires close in the page", ev);
    }
    std::wstring props = run_script(wv, LR"((() => { const n = new Notification('p', {data: {a: 1}});
      return [Notification.permission, n.title, n.body, n.dir, n.data.a, n instanceof EventTarget, Notification.maxActions].join(','); })())");
    check(props == L"\"granted,p,,auto,1,true,2\"", L"the page's Notification properties", props);
    std::wstring renot = run_script(wv, L"(() => { try { new Notification('x', {renotify: true}); return 'made'; } catch (e) { return e.name; } })()");
    check(renot == L"\"TypeError\"", L"renotify without a tag is a TypeError", renot);

    // not handled: the desktop shows it, and the page's close() closes it there
    wv24->remove_NotificationReceived(t2);
    run_script(wv, LR"(window.__dev = [];
      const d = new Notification('WebView2 test notification', {body: 'A test shows this for a moment.'});
      window.__d = d;
      ['show', 'close', 'error'].forEach(t => d.addEventListener(t, () => window.__dev.push(t))); 1)");
    std::wstring dev;
    wait_for([&] { dev = run_script(wv, L"window.__dev.join(',')"); return dev != L"\"\""; }, 8000);
    check(dev == L"\"show\"", L"an unhandled notification is shown on the desktop", dev);
    wait_for([&] { return false; }, 1500);
    run_script(wv, L"window.__d.close(); 1");
    wait_for([&] { dev = run_script(wv, L"window.__dev.join(',')"); return dev.find(L"close") != std::wstring::npos; }, 8000);
    check(dev == L"\"show,close\"", L"the page's close() closes the desktop notification", dev);

    wv->remove_PermissionRequested(t1);
    if (seen->last) seen->last->Release();
    seen->last = nullptr;
    allow->Release();
    seen->Release();
    wv3->Release();
    wv24->Release();
}

struct CdpCall : ICoreWebView2CallDevToolsProtocolMethodCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    bool done = false;
    std::wstring json;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, LPCWSTR r) override { json = r ? r : L""; done = true; return S_OK; }
};

struct CaptureStarting : ICoreWebView2ScreenCaptureStartingEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    int count = 0;
    std::wstring source;
    ICoreWebView2Deferral* deferral = nullptr;
    bool defer = false;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2ScreenCaptureStartingEventArgs* a) override {
        count++;
        ICoreWebView2FrameInfo* fi = nullptr;
        if (SUCCEEDED(a->get_OriginalSourceFrameInfo(&fi)) && fi) {
            LPWSTR s = nullptr; fi->get_Source(&s); source = take(s); fi->Release();
        }
        a->put_Cancel(TRUE);
        if (defer) a->GetDeferral(&deferral);
        return S_OK;
    }
};

static void test_screen_capture(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_27* wv27 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_27, (void**)&wv27);
    if (!wv27) { check(false, L"ICoreWebView2_27"); return; }
    int before = nav->count;
    wv->Navigate(L"https://wv2notify.example/page.html");
    wait_for([&] { return nav->count > before; }, 20000);
    CaptureStarting* cap = new CaptureStarting();
    EventRegistrationToken t;
    wv27->add_ScreenCaptureStarting(cap, &t);
    auto start = [&]() {
        CdpCall* c = new CdpCall();
        wv->CallDevToolsProtocolMethod(L"Runtime.evaluate", LR"({"expression": "window.__cap = 'waiting'; navigator.mediaDevices.getDisplayMedia({video: true}).then(() => window.__cap = 'granted', (e) => window.__cap = e.name); 1", "userGesture": true})", c);
        wait_for([&] { return c->done; }, 10000);
        c->Release();
    };
    start();
    std::wstring r;
    wait_for([&] { r = run_script(wv, L"window.__cap"); return r != L"\"waiting\""; }, 15000);
    check(cap->count == 1 && r == L"\"NotAllowedError\"", L"ScreenCaptureStarting with Cancel stops getDisplayMedia", r);
    check(cap->source == L"https://wv2notify.example/page.html", L"ScreenCaptureStarting OriginalSourceFrameInfo", cap->source);

    cap->defer = true;
    start();
    wait_for([&] { return cap->deferral != nullptr; }, 10000);
    wait_for([&] { return false; }, 500);
    r = run_script(wv, L"window.__cap");
    check(r == L"\"waiting\"", L"a ScreenCaptureStarting deferral holds the request", r);
    if (cap->deferral) { cap->deferral->Complete(); cap->deferral->Release(); cap->deferral = nullptr; }
    wait_for([&] { r = run_script(wv, L"window.__cap"); return r != L"\"waiting\""; }, 15000);
    check(r == L"\"NotAllowedError\"", L"the request ends when the deferral completes", r);
    wv27->remove_ScreenCaptureStarting(t);
    cap->Release();
    wv27->Release();
}

struct ChildFrames : ICoreWebView2FrameChildFrameCreatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    std::vector<std::wstring> names;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2Frame*, ICoreWebView2FrameCreatedEventArgs* a) override {
        ICoreWebView2Frame* f = nullptr;
        a->get_Frame(&f);
        LPWSTR n = nullptr;
        if (f) { f->get_Name(&n); f->Release(); }
        names.push_back(take(n));
        return S_OK;
    }
};

struct TopFrames : ICoreWebView2FrameCreatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    std::vector<std::wstring> names;
    ChildFrames* children = new ChildFrames();
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2FrameCreatedEventArgs* a) override {
        ICoreWebView2Frame* f = nullptr;
        a->get_Frame(&f);
        LPWSTR n = nullptr;
        if (f) {
            f->get_Name(&n);
            ICoreWebView2Frame7* f7 = nullptr;
            if (SUCCEEDED(f->QueryInterface(IID_ICoreWebView2Frame7, (void**)&f7)) && f7) {
                EventRegistrationToken t;
                f7->add_FrameCreated(children, &t);
                f7->Release();
            }
            f->Release();
        }
        names.push_back(take(n));
        return S_OK;
    }
};

static void test_nested_frames(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_4* wv4 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_4, (void**)&wv4);
    if (!wv4) { check(false, L"ICoreWebView2_4"); return; }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2notify";
    write_file(dir + L"\\inner.html", "<!doctype html><body>inner</body>");
    write_file(dir + L"\\outer.html", "<!doctype html><body>outer<iframe name=inner src=inner.html></iframe></body>");
    write_file(dir + L"\\top.html", "<!doctype html><body>top<iframe name=outer src=outer.html></iframe></body>");
    TopFrames* top = new TopFrames();
    EventRegistrationToken t;
    wv4->add_FrameCreated(top, &t);
    int before = nav->count;
    wv->Navigate(L"https://wv2notify.example/top.html");
    wait_for([&] { return nav->count > before; }, 20000);
    wait_for([&] { return !top->children->names.empty(); }, 5000);
    check(top->names.size() == 1 && top->names[0] == L"outer", L"the WebView's FrameCreated reports only the top-level iframe",
          std::to_wstring(top->names.size()));
    check(top->children->names.size() == 1 && top->children->names[0] == L"inner",
          L"ICoreWebView2Frame7 FrameCreated reports the nested iframe", std::to_wstring(top->children->names.size()));
    wv4->remove_FrameCreated(t);
    top->children->Release();
    top->Release();
    wv4->Release();
}

struct WorkerLog {
    std::vector<std::wstring> messages, created_urls, sources;
    int destroyed = 0;
    std::vector<ICoreWebView2DedicatedWorker*> workers;
};

struct WorkerMessages : ICoreWebView2DedicatedWorkerWebMessageReceivedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    WorkerLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DedicatedWorker*, ICoreWebView2WebMessageReceivedEventArgs* a) override {
        LPWSTR j = nullptr;
        a->get_WebMessageAsJson(&j);
        log->messages.push_back(take(j));
        return S_OK;
    }
};

struct WorkerGone : ICoreWebView2DedicatedWorkerDestroyingEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    WorkerLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DedicatedWorker*, IUnknown*) override { log->destroyed++; return S_OK; }
};

static void watch_worker(WorkerLog* log, ICoreWebView2DedicatedWorkerCreatedEventArgs* a);

struct NestedWorker : ICoreWebView2DedicatedWorkerDedicatedWorkerCreatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    WorkerLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2DedicatedWorker*, ICoreWebView2DedicatedWorkerCreatedEventArgs* a) override {
        watch_worker(log, a);
        return S_OK;
    }
};

static void watch_worker(WorkerLog* log, ICoreWebView2DedicatedWorkerCreatedEventArgs* a)
{
    ICoreWebView2DedicatedWorker* w = nullptr;
    a->get_Worker(&w);
    if (!w) return;
    LPWSTR u = nullptr;
    w->get_ScriptUri(&u);
    log->created_urls.push_back(take(u));
    ICoreWebView2FrameInfo* fi = nullptr;
    a->get_OriginalSourceFrameInfo(&fi);
    LPWSTR src = nullptr;
    if (fi) { fi->get_Source(&src); fi->Release(); }
    log->sources.push_back(take(src));
    EventRegistrationToken t;
    WorkerMessages* m = new WorkerMessages(); m->log = log; w->add_WebMessageReceived(m, &t); m->Release();
    WorkerGone* g = new WorkerGone(); g->log = log; w->add_Destroying(g, &t); g->Release();
    NestedWorker* n = new NestedWorker(); n->log = log; w->add_DedicatedWorkerCreated(n, &t); n->Release();
    log->workers.push_back(w);   // keeps the reference
}

struct WorkerCreated : ICoreWebView2DedicatedWorkerCreatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    WorkerLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2*, ICoreWebView2DedicatedWorkerCreatedEventArgs* a) override {
        watch_worker(log, a);
        return S_OK;
    }
};

static bool has_message(WorkerLog* log, const wchar_t* m)
{
    for (auto& s : log->messages) if (s == m) return true;
    return false;
}

static void test_workers(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_29* wv29 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_29, (void**)&wv29);
    if (!wv29) { check(false, L"ICoreWebView2_29"); return; }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2notify";
    write_file(dir + L"\\worker.js",
        "self.chrome.webview.addEventListener('message', (e) => self.chrome.webview.postMessage({echo: e.data}));\n"
        "self.chrome.webview.postMessage('ready');\n"
        // its script is requested by the worker, not a page: the virtual host serves it too
        "self.inner = new Worker('inner.js');\n"
        "self.inner.onerror = () => self.chrome.webview.postMessage('inner error');\n");
    write_file(dir + L"\\inner.js", "self.chrome.webview.postMessage('inner');\n");
    write_file(dir + L"\\workers.html", "<!doctype html><body><script>window.w = new Worker('worker.js');</script></body>");
    WorkerLog log;
    WorkerCreated* created = new WorkerCreated();
    created->log = &log;
    EventRegistrationToken t;
    wv29->add_DedicatedWorkerCreated(created, &t);
    int before = nav->count;
    wv->Navigate(L"https://wv2notify.example/workers.html");
    wait_for([&] { return nav->count > before; }, 20000);
    wait_for([&] { return has_message(&log, L"\"ready\"") && has_message(&log, L"\"inner\""); }, 10000);
    check(log.created_urls.size() == 2 && log.created_urls[0] == L"https://wv2notify.example/worker.js",
          L"DedicatedWorkerCreated gives the worker's full script URI", log.created_urls.empty() ? L"none" : log.created_urls[0]);
    check(log.created_urls.size() == 2 && log.created_urls[1] == L"https://wv2notify.example/inner.js",
          L"a worker's DedicatedWorkerCreated reports the worker it creates", std::to_wstring(log.created_urls.size()));
    check(!log.sources.empty() && log.sources[0] == L"https://wv2notify.example/workers.html",
          L"OriginalSourceFrameInfo is the page that created the worker", log.sources.empty() ? L"" : log.sources[0]);
    check(has_message(&log, L"\"ready\""), L"a worker's chrome.webview.postMessage raises WebMessageReceived");
    { std::wstring all; for (auto& m : log.messages) all += m + L" | ";
      check(has_message(&log, L"\"inner\""), L"a nested worker's messages arrive on its own worker object", all); }
    if (!log.workers.empty()) {
        log.workers[0]->PostWebMessageAsJson(L"{\"x\":1}");
        log.workers[0]->PostWebMessageAsString(L"hi");
    }
    wait_for([&] { return has_message(&log, L"{\"echo\":\"hi\"}"); }, 5000);
    check(has_message(&log, L"{\"echo\":{\"x\":1}}"), L"PostWebMessageAsJson reaches the worker's message listener");
    check(has_message(&log, L"{\"echo\":\"hi\"}"), L"PostWebMessageAsString arrives as a string");
    run_script(wv, L"window.w.terminate(); 1");
    wait_for([&] { return log.destroyed >= 2; }, 5000);
    check(log.destroyed >= 2, L"terminating a worker raises Destroying on it and its nested worker", std::to_wstring(log.destroyed));
    wv29->remove_DedicatedWorkerCreated(t);
    for (auto* w : log.workers) w->Release();
    created->Release();
    wv29->Release();
}

struct SwLog {
    std::vector<std::wstring> scopes, messages;
    int activated = 0, unregistering = 0, shared_created = 0;
    std::wstring active_script, shared_script, shared_origin, reg_origin;
    ICoreWebView2ServiceWorker* active = nullptr;
};

struct SwMessages : ICoreWebView2ServiceWorkerWebMessageReceivedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    SwLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2ServiceWorker*, ICoreWebView2WebMessageReceivedEventArgs* a) override {
        LPWSTR j = nullptr;
        a->get_WebMessageAsJson(&j);
        log->messages.push_back(take(j));
        return S_OK;
    }
};

static void sw_keep_active(SwLog* log, ICoreWebView2ServiceWorker* w)
{
    if (!w || log->active) return;
    LPWSTR u = nullptr;
    w->get_ScriptUri(&u);
    log->active_script = take(u);
    w->AddRef();
    log->active = w;
    SwMessages* m = new SwMessages();
    m->log = log;
    EventRegistrationToken t;
    w->add_WebMessageReceived(m, &t);
    m->Release();
}

struct SwActivated : ICoreWebView2ServiceWorkerActivatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    SwLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2ServiceWorkerRegistration* r, ICoreWebView2ServiceWorkerActivatedEventArgs* a) override {
        log->activated++;
        ICoreWebView2ServiceWorker* w = nullptr;
        a->get_ActiveServiceWorker(&w);
        if (!w) r->get_ActiveServiceWorker(&w);
        sw_keep_active(log, w);
        if (w) w->Release();
        return S_OK;
    }
};

struct SwUnregistering : ICoreWebView2ServiceWorkerRegistrationUnregisteringEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    SwLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2ServiceWorkerRegistration*, IUnknown*) override {
        log->unregistering++;
        return S_OK;
    }
};

struct SwRegistered : ICoreWebView2ServiceWorkerRegisteredEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    SwLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2ServiceWorkerManager*, ICoreWebView2ServiceWorkerRegisteredEventArgs* a) override {
        ICoreWebView2ServiceWorkerRegistration* r = nullptr;
        a->get_ServiceWorkerRegistration(&r);
        if (!r) return S_OK;
        LPWSTR s = nullptr, o = nullptr;
        r->get_ScopeUri(&s);
        r->get_Origin(&o);
        log->scopes.push_back(take(s));
        log->reg_origin = take(o);
        EventRegistrationToken t;
        SwActivated* act = new SwActivated(); act->log = log; r->add_ServiceWorkerActivated(act, &t); act->Release();
        SwUnregistering* un = new SwUnregistering(); un->log = log; r->add_Unregistering(un, &t); un->Release();
        r->Release();
        return S_OK;
    }
};

struct SwList : ICoreWebView2GetServiceWorkerRegistrationsCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    bool done = false;
    UINT32 count = 0;
    std::wstring first_scope;
    ICoreWebView2ServiceWorker* active = nullptr;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2ServiceWorkerRegistrationCollectionView* c) override {
        if (c) {
            c->get_Count(&count);
            ICoreWebView2ServiceWorkerRegistration* r = nullptr;
            if (count && SUCCEEDED(c->GetValueAtIndex(0, &r)) && r) {
                LPWSTR s = nullptr;
                r->get_ScopeUri(&s);
                first_scope = take(s);
                r->get_ActiveServiceWorker(&active);
                r->Release();
            }
        }
        done = true;
        return S_OK;
    }
};

struct SharedCreated : ICoreWebView2SharedWorkerCreatedEventHandler {
    UNKNOWN_IMPL() QI_ANY()
    SwLog* log;
    HRESULT STDMETHODCALLTYPE Invoke(ICoreWebView2SharedWorkerManager*, ICoreWebView2SharedWorkerCreatedEventArgs* a) override {
        ICoreWebView2SharedWorker* w = nullptr;
        a->get_Worker(&w);
        if (!w) return S_OK;
        LPWSTR u = nullptr, o = nullptr;
        w->get_ScriptUri(&u);
        w->get_Origin(&o);
        log->shared_script = take(u);
        log->shared_origin = take(o);
        log->shared_created++;
        w->Release();
        return S_OK;
    }
};

struct SharedList : ICoreWebView2GetSharedWorkersCompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    bool done = false;
    UINT32 count = 0;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT, ICoreWebView2SharedWorkerCollectionView* c) override {
        if (c) c->get_Count(&count);
        done = true;
        return S_OK;
    }
};

static void test_service_workers(ICoreWebView2* wv, NavDone* nav)
{
    ICoreWebView2_13* wv13 = nullptr;
    ICoreWebView2Profile* prof = nullptr;
    ICoreWebView2Profile9* p9 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13);
    if (wv13) wv13->get_Profile(&prof);
    if (prof) prof->QueryInterface(IID_ICoreWebView2Profile9, (void**)&p9);
    if (!p9) { check(false, L"ICoreWebView2Profile9"); return; }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring dir = std::wstring(tmp) + L"wv2notify";
    write_file(dir + L"\\sw.html", "<!doctype html><body>service workers</body>");
    write_file(dir + L"\\sw.js",
        "self.addEventListener('install', () => self.skipWaiting());\n"
        "self.addEventListener('activate', (e) => e.waitUntil(self.clients.claim()));\n"
        "self.chrome.webview.addEventListener('message', (e) => self.chrome.webview.postMessage({echo: e.data}));\n");
    write_file(dir + L"\\shared.js", "onconnect = (e) => e.ports[0].postMessage('hi');\n");
    int before = nav->count;
    wv->Navigate(L"https://wv2notify.example/sw.html");
    wait_for([&] { return nav->count > before; }, 20000);
    // registrations left from an earlier run
    run_script(wv, L"navigator.serviceWorker.getRegistrations().then((rs) => Promise.all(rs.map((r) => r.unregister())))"
                   L".then(() => window.clean = 1); 1");
    wait_for([&] { return run_script(wv, L"window.clean || 0") == L"1"; }, 5000);

    BOOL apis = TRUE;
    p9->get_AreWebViewScriptApisEnabledForServiceWorkers(&apis);
    check(!apis, L"AreWebViewScriptApisEnabledForServiceWorkers is FALSE by default");
    p9->put_AreWebViewScriptApisEnabledForServiceWorkers(TRUE);
    ICoreWebView2ServiceWorkerManager* swm = nullptr;
    ICoreWebView2SharedWorkerManager* shm = nullptr;
    p9->get_ServiceWorkerManager(&swm);
    p9->get_SharedWorkerManager(&shm);
    check(swm && shm, L"Profile9 gives the service and shared worker managers");
    if (!swm || !shm) { if (swm) swm->Release(); if (shm) shm->Release(); p9->Release(); prof->Release(); wv13->Release(); return; }
    SwList* empty = new SwList();
    swm->GetServiceWorkerRegistrations(empty);
    wait_for([&] { return empty->done; }, 5000);
    check(empty->done && empty->count == 0, L"GetServiceWorkerRegistrations: none before one is registered",
          std::to_wstring(empty->count));
    empty->Release();

    SwLog log;
    EventRegistrationToken t1, t2;
    SwRegistered* reg = new SwRegistered(); reg->log = &log;
    swm->add_ServiceWorkerRegistered(reg, &t1);
    SharedCreated* sc = new SharedCreated(); sc->log = &log;
    shm->add_SharedWorkerCreated(sc, &t2);
    run_script(wv, L"navigator.serviceWorker.register('sw.js').catch((e) => window.reg_err = String(e)); window.shared = new SharedWorker('shared.js');"
                   L" window.shared.port.onmessage = (e) => window.shared_said = e.data; 1");
    wait_for([&] { return log.activated > 0 && log.active && log.shared_created > 0; }, 15000);
    check(log.scopes.size() == 1 && log.scopes[0] == L"https://wv2notify.example/",
          L"ServiceWorkerRegistered gives the registration and its scope",
          log.scopes.empty() ? run_script(wv, L"String(window.reg_err)") : log.scopes[0]);
    check(log.reg_origin == L"https://wv2notify.example/", L"a registration's Origin", log.reg_origin);
    check(log.activated > 0, L"ServiceWorkerActivated is raised");
    check(log.active_script == L"https://wv2notify.example/sw.js", L"the active service worker's ScriptUri", log.active_script);
    if (log.active) log.active->PostWebMessageAsJson(L"{\"n\":7}");
    wait_for([&] { for (auto& m : log.messages) if (m == L"{\"echo\":{\"n\":7}}") return true; return false; }, 5000);
    { bool got = false; for (auto& m : log.messages) if (m == L"{\"echo\":{\"n\":7}}") got = true;
      check(got, L"a service worker's chrome.webview receives PostWebMessageAsJson and answers", log.messages.empty() ? L"none" : log.messages[0]); }

    SwList* list = new SwList();
    swm->GetServiceWorkerRegistrations(list);
    wait_for([&] { return list->done; }, 5000);
    check(list->count == 1 && list->first_scope == L"https://wv2notify.example/", L"GetServiceWorkerRegistrations lists it",
          std::to_wstring(list->count));
    check(list->active != nullptr, L"a listed registration has its ActiveServiceWorker");
    if (list->active) list->active->Release();
    list->Release();
    // a manager asked for when the worker was there already, in a second WebView
    {
        ICoreWebView2_2* wv2 = nullptr;
        ICoreWebView2Environment* env = nullptr;
        wv->QueryInterface(IID_ICoreWebView2_2, (void**)&wv2);
        if (wv2) { wv2->get_Environment(&env); wv2->Release(); }
        ControllerDone* cd = new ControllerDone();
        HWND parent = CreateWindowExW(0, L"STATIC", L"second", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 300, 200,
                                      nullptr, nullptr, nullptr, nullptr);
        if (env) env->CreateCoreWebView2Controller(parent, cd);
        wait_for([&] { return cd->done; }, 30000);
        ICoreWebView2* second = nullptr;
        ICoreWebView2_13* second13 = nullptr;
        ICoreWebView2Profile* profile = nullptr;
        ICoreWebView2Profile9* profile9 = nullptr;
        ICoreWebView2ServiceWorkerManager* manager = nullptr;
        if (cd->controller) cd->controller->get_CoreWebView2(&second);
        if (second) second->QueryInterface(IID_ICoreWebView2_13, (void**)&second13);
        if (second13) second13->get_Profile(&profile);
        if (profile) profile->QueryInterface(IID_ICoreWebView2Profile9, (void**)&profile9);
        if (profile9) profile9->get_ServiceWorkerManager(&manager);
        wait_for([] { return false; }, 500);
        SwList* there = new SwList();
        if (manager) manager->GetServiceWorkerRegistrations(there);
        wait_for([&] { return there->done; }, 5000);
        check(there->count == 1 && there->first_scope == L"https://wv2notify.example/",
              L"GetServiceWorkerRegistrations lists one from before its manager", std::to_wstring(there->count));
        if (there->active) there->active->Release();
        there->Release();
        if (manager) manager->Release();
        if (profile9) profile9->Release();
        if (profile) profile->Release();
        if (second13) second13->Release();
        if (second) second->Release();
        if (cd->controller) { cd->controller->Close(); cd->controller->Release(); }
        cd->Release();
        if (env) env->Release();
        DestroyWindow(parent);
    }
    SwList* scoped = new SwList();
    swm->GetServiceWorkerRegistrationsForScope(L"https://wv2notify.example/nothing/", scoped);
    wait_for([&] { return scoped->done; }, 5000);
    check(scoped->done && scoped->count == 0, L"GetServiceWorkerRegistrationsForScope filters by scope");
    scoped->Release();

    check(log.shared_script == L"https://wv2notify.example/shared.js", L"SharedWorkerCreated gives the shared worker", log.shared_script);
    check(log.shared_origin == L"https://wv2notify.example/", L"a shared worker's Origin", log.shared_origin);
    SharedList* sl = new SharedList();
    shm->GetSharedWorkers(sl);
    check(sl->done && sl->count == 1, L"GetSharedWorkers lists it", std::to_wstring(sl->count));
    sl->Release();

    run_script(wv, L"navigator.serviceWorker.getRegistrations().then((rs) => rs.forEach((r) => r.unregister())); 1");
    wait_for([&] { return log.unregistering > 0; }, 10000);
    check(log.unregistering > 0, L"unregistering raises Unregistering");

    swm->remove_ServiceWorkerRegistered(t1);
    shm->remove_SharedWorkerCreated(t2);
    if (log.active) log.active->Release();
    reg->Release();
    sc->Release();
    swm->Release();
    shm->Release();
    p9->Release();
    prof->Release();
    wv13->Release();
}

static void test_versions(ICoreWebView2Environment* env, ICoreWebView2Controller* ctl, ICoreWebView2* wv)
{
    struct { const IID* iid; const wchar_t* name; } wvs[] = {
        { &IID_ICoreWebView2_23, L"ICoreWebView2_23" }, { &IID_ICoreWebView2_24, L"ICoreWebView2_24" },
        { &IID_ICoreWebView2_25, L"ICoreWebView2_25" }, { &IID_ICoreWebView2_26, L"ICoreWebView2_26" },
        { &IID_ICoreWebView2_27, L"ICoreWebView2_27" }, { &IID_ICoreWebView2_28, L"ICoreWebView2_28" },
        { &IID_ICoreWebView2_29, L"ICoreWebView2_29" },
    };
    for (auto& v : wvs) {
        IUnknown* p = nullptr;
        HRESULT hr = wv->QueryInterface(*v.iid, (void**)&p);
        check(SUCCEEDED(hr) && p, v.name, hexs(hr));
        if (p) p->Release();
    }
    IUnknown* p = nullptr;
    HRESULT hr = env->QueryInterface(IID_ICoreWebView2Environment14, (void**)&p);
    check(SUCCEEDED(hr) && p, L"ICoreWebView2Environment14", hexs(hr));
    if (p) p->Release();
    p = nullptr;
    hr = env->QueryInterface(IID_ICoreWebView2Environment15, (void**)&p);
    check(SUCCEEDED(hr) && p, L"ICoreWebView2Environment15", hexs(hr));
    if (p) p->Release();

    ICoreWebView2_13* wv13 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_13, (void**)&wv13);
    ICoreWebView2Profile* profile = nullptr;
    if (wv13) wv13->get_Profile(&profile);
    p = nullptr;
    hr = profile ? profile->QueryInterface(IID_ICoreWebView2Profile9, (void**)&p) : E_FAIL;
    check(SUCCEEDED(hr) && p, L"ICoreWebView2Profile9", hexs(hr));
    if (p) p->Release();
    if (profile) profile->Release();
    if (wv13) wv13->Release();
    (void)ctl;
}

static void test_controller_options(ICoreWebView2Environment* env, HWND hwnd)
{
    ICoreWebView2Environment10* env10 = nullptr;
    env->QueryInterface(IID_ICoreWebView2Environment10, (void**)&env10);
    if (!env10) { check(false, L"Environment10"); return; }
    ICoreWebView2ControllerOptions* opts = nullptr;
    env10->CreateCoreWebView2ControllerOptions(&opts);
    ICoreWebView2ControllerOptions3* o3 = nullptr;
    ICoreWebView2ControllerOptions4* o4 = nullptr;
    if (opts) { opts->QueryInterface(IID_ICoreWebView2ControllerOptions3, (void**)&o3); opts->QueryInterface(IID_ICoreWebView2ControllerOptions4, (void**)&o4); }
    check(o3 && o4, L"ControllerOptions3 and ControllerOptions4");
    if (!o3 || !o4) return;
    COREWEBVIEW2_COLOR c = {};
    o3->get_DefaultBackgroundColor(&c);
    check(c.A == 255 && c.R == 255 && c.G == 255 && c.B == 255, L"ControllerOptions3 DefaultBackgroundColor defaults to white");
    COREWEBVIEW2_COLOR half = { 128, 1, 2, 3 };
    check(o3->put_DefaultBackgroundColor(half) == E_INVALIDARG, L"semi-transparent DefaultBackgroundColor rejected");
    COREWEBVIEW2_COLOR green = { 255, 0, 160, 0 };
    o3->put_DefaultBackgroundColor(green);
    BOOL b = TRUE;
    o4->get_AllowHostInputProcessing(&b);
    check(b == FALSE, L"ControllerOptions4 AllowHostInputProcessing defaults to FALSE");
    o4->put_AllowHostInputProcessing(TRUE);
    o4->get_AllowHostInputProcessing(&b);
    check(b == TRUE, L"ControllerOptions4 AllowHostInputProcessing round trip");

    ControllerDone* cd = new ControllerDone();
    env10->CreateCoreWebView2ControllerWithOptions(hwnd, opts, cd);
    wait_for([&] { return cd->done; }, 60000);
    ICoreWebView2Controller2* ctl2 = nullptr;
    if (cd->controller) cd->controller->QueryInterface(IID_ICoreWebView2Controller2, (void**)&ctl2);
    COREWEBVIEW2_COLOR got = {};
    if (ctl2) ctl2->get_DefaultBackgroundColor(&got);
    check(ctl2 && got.A == 255 && got.R == 0 && got.G == 160 && got.B == 0,
          L"a controller created with ControllerOptions3 has its background color");
    if (ctl2) ctl2->Release();
    if (cd->controller) { cd->controller->Close(); cd->controller->Release(); }
    cd->Release();
    o3->Release();
    o4->Release();
    opts->Release();
    env10->Release();
}

// Save As: the WebView closes while its file dialog is open. The dialog returns into an
// operation that must still exist, and the completion handler runs once.
struct SaveAsCount : ICoreWebView2ShowSaveAsUICompletedHandler {
    UNKNOWN_IMPL() QI_ANY()
    int calls = 0;
    HRESULT hr = E_PENDING;
    HRESULT STDMETHODCALLTYPE Invoke(HRESULT h, COREWEBVIEW2_SAVE_AS_UI_RESULT) override {
        calls++; hr = h; return S_OK;
    }
};
static HWND g_saveas_dialog;
static BOOL CALLBACK find_dialog(HWND hwnd, LPARAM)
{
    WCHAR cls[64];
    if (GetClassNameW(hwnd, cls, 64) && !wcscmp(cls, L"#32770") && IsWindowVisible(hwnd)) {
        g_saveas_dialog = hwnd;
        return FALSE;
    }
    return TRUE;
}
static ICoreWebView2Controller* g_saveas_controller;
static int g_saveas_stage;
static void CALLBACK saveas_timer(HWND, UINT, UINT_PTR, DWORD)
{
    g_saveas_dialog = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), find_dialog, 0);
    if (!g_saveas_dialog) return;
    if (g_saveas_stage == 0 && g_saveas_controller) {
        g_saveas_stage = 1;
        g_saveas_controller->Close();   // inside the dialog's message loop
    } else if (g_saveas_stage == 1) {
        g_saveas_stage = 2;
        PostMessageW(g_saveas_dialog, WM_COMMAND, IDCANCEL, 0);
    }
}

static void test_save_as_close(ICoreWebView2Environment* env, HWND hwnd, ICoreWebView2* main_wv)
{
    ControllerDone* cd = new ControllerDone();
    env->CreateCoreWebView2Controller(hwnd, cd);
    wait_for([&] { return cd->done; }, 60000);
    if (!cd->controller) { check(false, L"save as close: controller"); cd->Release(); return; }
    ICoreWebView2* wv = nullptr;
    cd->controller->get_CoreWebView2(&wv);
    NavDone* nav = new NavDone();
    EventRegistrationToken tok;
    wv->add_NavigationCompleted(nav, &tok);
    wv->NavigateToString(L"<title>save</title><p>save</p>");
    wait_for([&] { return nav->count > 0; }, 20000);
    ICoreWebView2_25* wv25 = nullptr;
    wv->QueryInterface(IID_ICoreWebView2_25, (void**)&wv25);
    SaveAsCount* done = new SaveAsCount();
    g_saveas_controller = cd->controller;
    g_saveas_stage = 0;
    UINT_PTR timer = SetTimer(nullptr, 0, 300, saveas_timer);
    HRESULT hr = wv25 ? wv25->ShowSaveAsUI(done) : E_NOINTERFACE;
    wait_for([&] { return g_saveas_stage == 2 && done->calls > 0; }, 20000);
    wait_for([] { return false; }, 1000);
    KillTimer(nullptr, timer);
    g_saveas_controller = nullptr;
    check(SUCCEEDED(hr) && g_saveas_stage == 2, L"save as close: the dialog opened and the WebView closed under it",
          std::to_wstring(g_saveas_stage));
    check(done->calls == 1, L"save as close: the completion handler ran once", std::to_wstring(done->calls));
    check(FAILED(done->hr), L"save as close: it reports the WebView gone", hexs(done->hr));
    done->Release();
    if (wv25) wv25->Release();
    wv->Release();
    nav->Release();
    cd->controller->Release();
    cd->Release();
    check(run_script(main_wv, L"1 + 1") == L"2", L"save as close: the loader still works");
}

int wmain(int argc, wchar_t** argv)
{
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    wchar_t udf[MAX_PATH];
    GetTempPathW(MAX_PATH, udf);
    wcscat(udf, L"wv2_newapi_test");
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Wv2NewApi";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"New API test", WS_OVERLAPPEDWINDOW, 60, 60, 900, 600,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNA);

    EnvDone* ed = new EnvDone();
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(nullptr, udf, nullptr, ed);
    wait_for([&] { return ed->done; }, 60000);
    if (FAILED(hr) || !ed->env) { wprintf(L"FAIL environment %08lx\n", hr); return 1; }
    ControllerDone* cd = new ControllerDone();
    ed->env->CreateCoreWebView2Controller(hwnd, cd);
    wait_for([&] { return cd->done; }, 60000);
    if (!cd->controller) { wprintf(L"FAIL controller\n"); return 1; }
    RECT rc = client_area(hwnd);
    cd->controller->put_Bounds(rc);
    ICoreWebView2* wv = nullptr;
    cd->controller->get_CoreWebView2(&wv);
    NavDone* nav = new NavDone();
    EventRegistrationToken tok;
    wv->add_NavigationCompleted(nav, &tok);
    wv->NavigateToString(L"<!doctype html><html><body><p>apple pie</p><p>Apple tart</p>"
                         L"<p>an apple a day</p><p>banana</p><p>pineapple</p></body></html>");
    wait_for([&] { return nav->count > 0; }, 60000);
    check(nav->count > 0, L"page loaded");

    if (argc > 1 && !wcscmp(argv[1], L"save_as_close")) {   // just this one
        test_save_as_close(ed->env, hwnd, wv);
        wprintf(L"NEWAPI TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
        return g_failures ? 1 : 0;
    }
    test_versions(ed->env, cd->controller, wv);
    test_find(ed->env, wv);
    test_file_system_handles(ed->env, wv, nav);
    test_save_as(wv, nav);
    test_notifications(wv, nav);
    test_screen_capture(wv, nav);
    test_nested_frames(wv, nav);
    test_workers(wv, nav);
    test_service_workers(wv, nav);
    test_controller_options(ed->env, hwnd);
    test_save_as_close(ed->env, hwnd, wv);

    wprintf(L"NEWAPI TEST SUMMARY passes=%d failures=%d\n", g_passes, g_failures);
    fflush(stdout);
    wv->remove_NavigationCompleted(tok);
    nav->Release();
    wv->Release();
    cd->controller->Close();
    cd->controller->Release();
    wait_for([] { return false; }, 1000);
    (void)argc; (void)argv; (void)run_script;
    return g_failures ? 1 : 0;
}
