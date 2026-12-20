# Changelog

## v0.1.3

- Messages from a page (`postMessage`, host object calls, extension calls) carry the frame
  and extension Chromium says they come from; a page can no longer claim another frame's or
  an extension's.
- Host objects are for the top-level document only, as in WebView2; iframes get them through
  `AddHostObjectToScriptWithOrigins`, which now works, for the origins listed. Objects
  returned to script get names a page cannot guess.
- When the browser process exits, every call waiting on it fails (scripts, DevTools calls,
  captures, printing, cookies, clearing data, service worker lists, Save As), and the process
  is reaped.
- `file:///X:/` and virtual host addresses find files in any case, as on Windows, and
  `file:///` addresses work on every drive of the prefix, not only `C:`.
- `IsVisible = FALSE` hides the page too: `document.visibilityState` is `"hidden"`.
- An application may release its last references to a WebView in an event handler.
- `IsSwipeNavigationEnabled` and `IsReputationCheckingRequired` start `TRUE`, as in WebView2.
- The loader refuses a `wv2host` from a build with another protocol version, and says why.
- Fixed races between Chromium's threads over the WebViews' state.
- `docs/known-issues.md` notes that the browser runs without Chromium's sandbox.

## v0.1.2

- `file:///C:/` folders are listed at their own address, with their `C:` path as the
  title and links that stay on `file:///C:/`.
- A request the application does not answer in `WebResourceRequested` goes to the network,
  as on Windows, with the address, method and headers the handler left on it.
  `args.Response` is null until the handler sets one; before, reading it made an empty
  response that ended the navigation.
- Requests through extensions that block `webRequest` reach `WebResourceRequested` too.
- The headers of a request given to `NavigateWithWebResourceRequest` are no longer garbled.
- `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS` is read, and takes the place of the options'
  `AdditionalBrowserArguments`.
- Desktop-notification clicks and closes reach the extension when they happen.

## v0.1.1

- Pages at `file:///C:/` addresses keep them in the page itself: `location.href` and
  `document.URL` give the `C:` address, as on Windows, instead of the Linux path, and the
  page loads its files by relative addresses. Folders still open at their Linux path.

## v0.1.0

First release.

- Wine's built-in `WebView2Loader.dll` implementing the WebView2 COM API up to SDK
  1.0.4402.50, for 64-bit and 32-bit applications.
- `wv2host`, the browser host, on CEF 156 (Chromium 156.0.8078.48).
- Two winex11 patches for Wine 12.0-rc1 that give the browser a child window of its own.
- Releases: Wine 12.0-rc1 with WebView2-Linux installed, and WebView2-Linux on its own.
- Behaviour that matches WebView2 on Windows: script, web message and host object
  settings apply; every navigation gets its own NavigationCompleted; a deferred
  NewWindowRequested does not block the browser; WebResourceRequested filters match by
  resource context; script results and web messages keep the page's JSON; script dialog
  events follow AreDefaultScriptDialogsEnabled; Close() stops events and fails pending
  calls; Print() prints without a dialog; local pages report their `file:///C:/` address.
