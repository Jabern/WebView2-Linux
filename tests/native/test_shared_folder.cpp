// Copyright 2026 Jabern
// SPDX-License-Identifier: LGPL-2.1-or-later
//
// Several application processes on one user data folder. The test starts itself as those
// applications: "test_shared_folder.exe app FOLDER NAME". Each one makes a WebView, reports what
// it got in FOLDER\NAME.txt, and stays until FOLDER\NAME.quit is there.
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

template <class I, class A, class B, class F>
struct Handler : I {
    LONG refs = 1;
    F f;
    explicit Handler(F fn) : f(fn) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (iid != IID_IUnknown) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        *out = this;
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE Invoke(A a, B b) override {
        f(a, b);
        return S_OK;
    }
};
template <class I, class A, class B, class F>
static Handler<I, A, B, F>* handler(F f) { return new Handler<I, A, B, F>(f); }

static bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

template <class F>
static bool wait_for(DWORD ms, F done) {
    DWORD start = GetTickCount();
    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (done()) return true;
        if (GetTickCount() - start > ms) return false;
        Sleep(10);
    }
}

// ---- the application ----

static void write_report(const std::wstring& path, const std::wstring& text) {
    std::wstring tmp = path + L".tmp";
    if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
        fwrite(text.data(), sizeof(wchar_t), text.size(), f);
        fclose(f);
        MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

static int app(const std::wstring& folder, const std::wstring& name) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SharedFolderApp";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, name.c_str(), WS_OVERLAPPEDWINDOW, 60, 60, 500, 400,
                                nullptr, nullptr, wc.hInstance, nullptr);
    ShowWindow(hwnd, SW_SHOWNA);

    ICoreWebView2Environment* env = nullptr;
    ICoreWebView2Controller* controller = nullptr;
    ICoreWebView2* view = nullptr;
    HRESULT result = E_PENDING;
    std::wstring profile_path, before, after, report = folder + L"\\" + name + L".txt";

    CreateCoreWebView2EnvironmentWithOptions(nullptr, (folder + L"\\udf").c_str(), nullptr,
        handler<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler, HRESULT, ICoreWebView2Environment*>(
            [&](HRESULT hr, ICoreWebView2Environment* e) {
                result = hr;
                if ((env = e)) env->AddRef();
            }));
    wait_for(70000, [&] { return result != E_PENDING; });
    if (env) {
        result = E_PENDING;
        env->CreateCoreWebView2Controller(hwnd,
            handler<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler, HRESULT, ICoreWebView2Controller*>(
                [&](HRESULT hr, ICoreWebView2Controller* c) {
                    result = hr;
                    if ((controller = c)) controller->AddRef();
                }));
        wait_for(70000, [&] { return result != E_PENDING; });
    }
    if (controller) {
        controller->put_Bounds(client_area(hwnd));
        controller->get_CoreWebView2(&view);

        ICoreWebView2_13* view13 = nullptr;
        ICoreWebView2Profile* profile = nullptr;
        if (SUCCEEDED(view->QueryInterface(IID_ICoreWebView2_13, (void**)&view13)) && SUCCEEDED(view13->get_Profile(&profile))) {
            LPWSTR path = nullptr;
            if (SUCCEEDED(profile->get_ProfilePath(&path)) && path) profile_path = path;
            CoTaskMemFree(path);
            profile->Release();
        }
        if (view13) view13->Release();

        ICoreWebView2_3* view3 = nullptr;
        if (SUCCEEDED(view->QueryInterface(IID_ICoreWebView2_3, (void**)&view3))) {
            view3->SetVirtualHostNameToFolderMapping(L"shared.example", (folder + L"\\site").c_str(),
                                                    COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_ALLOW);
            view3->Release();
        }
        bool loaded = false;
        EventRegistrationToken token;
        view->add_NavigationCompleted(
            handler<ICoreWebView2NavigationCompletedEventHandler, ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*>(
                [&](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) { loaded = true; }), &token);
        view->Navigate(L"https://shared.example/index.html");
        wait_for(30000, [&] { return loaded; });

        auto run = [&](const std::wstring& script) {
            bool done = false;
            std::wstring json = L"(no answer)";
            view->ExecuteScript(script.c_str(),
                handler<ICoreWebView2ExecuteScriptCompletedHandler, HRESULT, LPCWSTR>([&](HRESULT hr, LPCWSTR text) {
                    if (SUCCEEDED(hr) && text) json = text;
                    done = true;
                }));
            wait_for(15000, [&] { return done; });
            return json;
        };
        before = run(L"document.cookie");
        after = run(L"document.cookie = 'who=" + name + L"; max-age=86400'; document.cookie");
    }
    wchar_t hr_text[16];
    swprintf(hr_text, 16, L"%08lx", result);
    write_report(report, std::wstring(hr_text) + L"\n" + profile_path + L"\n" + before + L"\n" + after + L"\n");

    wait_for(120000, [&] { return exists(folder + L"\\" + name + L".quit"); });
    if (controller) controller->Close();
    if (view) view->Release();
    if (controller) controller->Release();
    if (env) env->Release();
    DestroyWindow(hwnd);
    return 0;
}

// ---- the test ----

static int passes, failures;

static void check(bool ok, const char* what, const std::wstring& detail) {
    printf("%s %s", ok ? "PASS" : "FAIL", what);
    if (!ok) printf(" [%ls]", detail.c_str());
    printf("\n");
    fflush(stdout);
    ok ? passes++ : failures++;
}

struct App {
    std::wstring folder, name, hr, profile, before, after;
    PROCESS_INFORMATION process = {};

    App(const std::wstring& f, const wchar_t* n) : folder(f), name(n) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring command = L"\"" + std::wstring(exe) + L"\" app \"" + folder + L"\" " + name;
        STARTUPINFOW si = {};
        si.cb = sizeof(si);
        CreateProcessW(nullptr, &command[0], nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &process);
    }
    // Waits for the application's report. Right after the file appears it may not open yet: its
    // writer is still renaming it.
    bool report() {
        return wait_for(90000, [&] { return read_report(); });
    }
    bool read_report() {
        std::wstring text;
        FILE* f = _wfopen((folder + L"\\" + name + L".txt").c_str(), L"rb");
        if (!f) return false;
        wchar_t c;
        while (fread(&c, sizeof(c), 1, f) == 1) text += c;
        fclose(f);
        std::wstring* fields[] = {&hr, &profile, &before, &after};
        size_t at = 0;
        for (std::wstring* field : fields) {
            size_t end = text.find(L'\n', at);
            if (end == std::wstring::npos) return false;
            *field = text.substr(at, end - at);
            at = end + 1;
        }
        return true;
    }
    bool works() { return hr == L"00000000" && after.find(L"who=" + name) != std::wstring::npos; }
    std::wstring detail() { return L"hr " + hr + L", profile " + profile + L", cookie " + before + L" -> " + after; }
    // the profile's folder below the user data folder: EBWebView, EBWebView-2...
    std::wstring slot() {
        std::wstring prefix = folder + L"\\udf\\";
        if (profile.compare(0, prefix.size(), prefix)) return profile;
        return profile.substr(prefix.size(), profile.find(L'\\', prefix.size()) - prefix.size());
    }
    void quit() {
        if (FILE* f = _wfopen((folder + L"\\" + name + L".quit").c_str(), L"wb")) fclose(f);
        if (WaitForSingleObject(process.hProcess, 30000)) crash();
        else close();
    }
    void crash() {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 10000);
        close();
    }
    void close() {
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    }
};

int wmain(int argc, wchar_t** argv) {
    if (argc == 4 && !wcscmp(argv[1], L"app")) return app(argv[2], argv[3]);

    wchar_t temp[MAX_PATH];
    GetTempPathW(MAX_PATH, temp);
    std::wstring folder = std::wstring(temp) + L"wv2_shared_folder_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(folder.c_str(), nullptr);
    CreateDirectoryW((folder + L"\\site").c_str(), nullptr);
    if (FILE* f = _wfopen((folder + L"\\site\\index.html").c_str(), L"wb")) {
        fputs("<!doctype html><title>shared</title>shared", f);
        fclose(f);
    }

    {
        App one(folder, L"one");
        one.report();
        check(one.works(), "the first application gets a WebView", one.detail());
        check(one.slot() == L"EBWebView", "the first application has the folder's own profile", one.detail());
        App two(folder, L"two");
        two.report();
        check(two.works(), "a second application on the folder gets a WebView", two.detail());
        check(two.slot() == L"EBWebView-2", "the second application reports a profile of its own", two.detail());
        App three(folder, L"three");
        three.report();
        check(three.works(), "a third application on the folder gets a WebView", three.detail());
        check(three.slot() == L"EBWebView-3", "the third application reports a profile of its own", three.detail());
        check(two.before == L"\"\"" && three.before == L"\"\"", "profiles do not share cookies",
              two.before + L" " + three.before);
        three.quit();
        two.quit();
        one.quit();
    }
    {
        // at once after the last one closed: its browser may still be leaving
        App again(folder, L"again");
        again.report();
        check(again.works(), "an application started right after the others closed gets a WebView", again.detail());
        check(again.slot() == L"EBWebView", "it has the folder's own profile again", again.detail());
        check(again.before == L"\"who=one\"", "with the first application's cookies", again.detail());

        App second(folder, L"second");
        second.report();
        check(second.works(), "a second application gets a WebView again", second.detail());
        check(second.slot() == L"EBWebView-2" && second.before == L"\"who=two\"",
              "the second application's profile is kept for the next second one", second.detail());

        again.crash();
        App after_crash(folder, L"after_crash");
        after_crash.report();
        check(after_crash.works(), "an application started after the first one crashed gets a WebView",
              after_crash.detail());
        check(after_crash.slot() == L"EBWebView", "a crash frees the folder's own profile", after_crash.detail());
        after_crash.quit();
        second.quit();
    }
    {
        App left(folder, L"left"), right(folder, L"right");
        left.report();
        right.report();
        check(left.works(), "of two applications started at once, the first gets a WebView", left.detail());
        check(right.works(), "of two applications started at once, the second gets a WebView", right.detail());
        check((left.slot() == L"EBWebView" && right.slot() == L"EBWebView-2") ||
              (left.slot() == L"EBWebView-2" && right.slot() == L"EBWebView"),
              "they have different profiles", left.detail() + L"; " + right.detail());
        left.quit();
        right.quit();
    }
    printf("SHARED FOLDER TEST SUMMARY passes=%d failures=%d\n", passes, failures);
    return failures ? 1 : 0;
}
