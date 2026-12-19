# Known issues

Behaviour that still differs from Microsoft's WebView2, from a review against the WebView2
documentation. Fixes are welcome; each item says what an application would notice.

## Can break applications

- **Some settings are stored but not applied.** `IsScriptEnabled`, `IsWebMessageEnabled` and
  `AreHostObjectsAllowed` can be set and read back, but scripts, web messages and host
  objects stay available. Do not rely on them to isolate untrusted content.
  `IsZoomControlEnabled`, `IsStatusBarEnabled`, `IsBuiltInErrorPageEnabled`,
  `IsSwipeNavigationEnabled` and `IsPinchZoomEnabled` are not applied either.
- **`NavigationCompleted` is missing for cancelled, stopped and replaced navigations**, and the
  `NavigationId` can be wrong for redirects and overlapping navigations.
- **`NewWindowRequested` with a deferral** stalls the page for 10 seconds, and a window opened
  through `NewWindow` loses its link to the page that opened it.
- **`NavigationStarting` handlers that take longer than 10 seconds** (for example one that
  shows a dialog) are ignored, and the page waits meanwhile.
- **`WebResourceRequested` filters** ignore the resource context and only understand the
  `*` wildcard.
- **`ExecuteScript` results and `WebMessageAsJson`** are re-encoded: whole numbers can come
  back as `123.0`, and object keys can change order.
- **Registering a `ScriptDialogOpening` handler** turns the default script dialogs off, even
  with `AreDefaultScriptDialogsEnabled` left on.
- **After `Close()`** events can still arrive, and pending calls do not complete.
- **`Print()`** shows the print dialog, ignores the print settings and reports success at
  once.
- **`WebMessageReceived.Source` for local files** is the Linux path of the file instead of its
  `file:///C:/...` address.

## Change behaviour

- `ZoomFactorChanged` is raised during `put_ZoomFactor` instead of afterwards.
- `MoveFocusRequested` has no default action, and `MoveFocus` ignores the reason.
- HTTP 4xx and 5xx responses are reported as successful navigations, and some network
  errors map to other `WebErrorStatus` values.
- `HistoryChanged` is raised only when `CanGoBack` or `CanGoForward` change, and late.
- `SourceChanged.IsNewDocument` is always true.
- `ExecuteScript` called during a navigation runs in the old document.
- `chrome.webview` message events are not `MessageEvent` objects, and a listener that
  throws stops the listeners after it.
- Creating a controller does not fail with `E_ABORT` when its parent window is destroyed.
- Two environments on the same user data folder with different options are not refused.
- `BrowserProcessExited` is never reported as a normal exit, and `ProcessFailed` is not
  raised for renderer crashes.
- Some completion handlers run before the call returns, and events can be raised
  re-entrantly.
- DevTools Protocol calls from the application share the host's own session.
- `RasterizationScale` is not the monitor's scale, and setting it has no effect.
- Some setting defaults differ from the documented ones.

## Not supported

- Intercepting the start of a drag from the page.
- Crash reports: no crash dumps are written, so `ProcessFailed` has no dump files.
- Chrome extensions are partly emulated: see [api.md](api.md).
