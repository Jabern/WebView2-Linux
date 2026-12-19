# Known issues

Behaviour that still differs from Microsoft's WebView2, from a review against the WebView2
documentation. Fixes are welcome; each item says what an application would notice.

## Can break applications

- **A window opened through `NewWindowRequested` has no link to the page that opened it.**
  With a `NewWindowRequested` handler, `window.open` returns `null` in the page, and the
  WebView given as `NewWindow` loads the address as a new page (a form posted to a new window
  is loaded with GET), so sign-in pop-ups that report back through `window.opener` do not
  work there.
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

- `IsZoomControlEnabled`, `IsStatusBarEnabled`, `IsBuiltInErrorPageEnabled`,
  `IsSwipeNavigationEnabled` and `IsPinchZoomEnabled` can be set and read back but are not
  applied. (`IsScriptEnabled`, `IsWebMessageEnabled` and `AreHostObjectsAllowed` are.)
- While a `NavigationStarting` handler runs, the other WebViews of the application do not
  update, and calls to them complete once the handler has returned.
- `NavigationCompleted` of frames (`ICoreWebView2Frame`) is not raised for frame navigations
  the application cancels.
- `fetch()` requests are reported with the `XML_HTTP_REQUEST` resource context, and a
  `WebResourceRequested` filter for `FETCH` also takes `XMLHttpRequest` requests.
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
