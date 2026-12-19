# Changelog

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
