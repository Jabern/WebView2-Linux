# How WebView2-Linux works

```
 Windows application (PE)
   │  calls the WebView2 COM API
   ▼
 webview2loader.dll  (Wine built-in, PE)
   │  Wine Unix call
   ▼
 webview2loader.so   (Unix side)  ── Unix socket ──►  wv2host  (Linux, CEF)
                                                         │
                                                         ▼
                                       Chromium draws into an X window
                                       that Wine places inside the
                                       application's window
```

**The loader.** Applications load `WebView2Loader.dll` and call its five exports
(`CreateCoreWebView2EnvironmentWithOptions` and the rest). Wine's built-in
`webview2loader.dll` implements them and the COM objects behind them: the environment,
controllers, composition controllers, the WebView, settings, profiles, frames, cookies,
downloads and every event and argument interface. It is an ordinary Wine DLL, built for both
x86_64 and i386, so 64-bit and 32-bit applications are covered.

**The host.** For each user data folder the loader starts one `wv2host` process through its
Unix library and talks to it over a Unix socket. The messages are defined in
`host/wv2ipc.h`, which both build from; the loader refuses a `wv2host` whose protocol
version differs from its own. `wv2host` runs Chromium through CEF, with one browser for each WebView.
Requests from the application (navigate, run a script, post a message, set a cookie) go to
the host; events from Chromium (navigation, messages from the page, permission requests,
downloads) come back and are raised on the application's thread, as in WebView2.

**Windows.** Each controller creates a Win32 child window marked as a native child. With the
patches in `wine-patches/`, Wine's X11 driver gives that window an X window of its own,
keeps it in the right place and stacking order, hides and clips it when its window or a parent
is hidden, and keeps the Win32 focus when X focus moves into it. The host embeds its
Chromium browser in that X window, so pages draw, scroll and take keyboard and mouse input
directly.

**Pages and paths.** Pages at `file:///C:/...` addresses keep them, as on Windows: the host
serves their files, and the listings of folders, from the Wine prefix's `drive_c` folder. Virtual host name
mappings, custom schemes and `WebResourceRequested` are served by the host from the
application's answers.

**Script bridge.** The page-side `chrome.webview` object (`postMessage`, message events,
`hostObjects`, shared buffers) is set up by the host in every frame. Host objects are
`IDispatch` objects of the application, called from the page through the loader.

**Profiles.** The profile is in `<user data folder>\EBWebView`, as with Microsoft's
WebView2. The host holds a lock on `wv2host.lock` in it; the host of another application on the
same user data folder finds it taken and uses `EBWebView-2`, and so on. Named and InPrivate
profiles have separate cookie jars and storage. Background services an embedded browser has no
use for (component updates, metrics, translation) are off.
