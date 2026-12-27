# Known issues

Behaviour that still differs from Microsoft's WebView2, from a review against the WebView2
documentation. Fixes are welcome; each item says what an application would notice.

## Security

- **The browser runs without Chromium's sandbox.** Its renderer processes have the rights of
  the user running the application, so a bug in the renderer that a web page exploits is not
  contained as it is on Windows. Show content you trust, as you would in any embedded
  browser that is not sandboxed.

## Can break applications

- **A window opened through `NewWindowRequested` has no link to the page that opened it.**
  With a `NewWindowRequested` handler, `window.open` returns `null` in the page, and the
  WebView given as `NewWindow` loads the address as a new page (a form posted to a new window
  is loaded with GET), so sign-in pop-ups that report back through `window.opener` do not
  work there.

## Change behaviour

- `IsSwipeNavigationEnabled` has no effect: a swipe never goes back or forward here.
  `IsPasswordAutosaveEnabled`, `IsGeneralAutofillEnabled`, `IsReputationCheckingRequired`,
  `IsNonClientRegionSupportEnabled` and `HiddenPdfToolbarItems` can be set and read back but are
  not applied either.
- With `IsBuiltInErrorPageEnabled` off, Chromium's page for a crashed renderer is still shown;
  only the page for a failed navigation is left blank.
- Settings for keys, zoom and DevTools apply at once, not from the next navigation on.
- `IsScriptEnabled` can come too late for a script at the start of the page when going back or
  forward, for a site that has or had a service worker, for a custom scheme, in an iframe of
  another site, or when the page before it hangs.
- Two WebViews of one profile that show the same site share its zoom on screen: Chromium keeps
  it by site. Each still reports its own `ZoomFactor`. A `RasterizationScale` of their own is shared too.
- While a `NavigationStarting` or `FrameNavigationStarting` handler runs, calls to the WebViews
  of its thread complete only once it has returned, as with Microsoft's WebView2. For some
  navigations the application's other WebViews stand still meanwhile too: going back or forward,
  sites that have or had a service worker, and `blob:`, extension and custom scheme addresses.
  In a WebView of the handler's thread there is no context menu until it returns, and its
  `AcceleratorKeyPressed` cannot set `Handled`.
- Going back or forward always loads the page again: pages are not kept in memory, since
  Chromium shows a kept page without asking the application.
- `FrameNavigationStarting`, and `NavigationStarting` of the frame, are raised for an iframe
  with `srcdoc` or an `about:` address when it is already loading: setting `Cancel` has no
  effect.
- `fetch()` requests are reported with the `XML_HTTP_REQUEST` resource context, and a
  `WebResourceRequested` filter for `FETCH` also takes `XMLHttpRequest` requests.
- `WebResourceRequested` is not raised for the requests of shared and service workers, and
  `WebResourceResponseReceived` not for `data:` addresses.
- A request's `Content` is null, and the body is sent as it is, if it is over 32 MB or has a blob
  or a stream in it, such as a `FormData` with a file.
- `GetContent` fails for a response the application held on to while over 256 MB of later ones
  arrived.
- After `Close()`, pending `ExecuteScriptWithResult`, DevTools Protocol, `CapturePreview`, `PrintToPdf`,
  `Print` and `GetFavicon` calls fail with `HRESULT_FROM_WIN32(ERROR_INVALID_STATE)`; pending
  cookie calls do not complete. (When the browser process is gone, all of them fail.)
- `Print()` prints through the CUPS `lp` command; without CUPS it reports
  `PRINTER_UNAVAILABLE`. Of the print settings it applies the printer, copies, orientation,
  page size and ranges, margins, scale, backgrounds and headers and footers.
- `MoveFocusRequested` has no default action, and `MoveFocus` ignores the reason.
- A new WebView takes the keyboard for a tenth of a second or longer. If its window is not the active
  one, that can activate it.
- Downloads in windows a page opens by itself go to the Linux user's Downloads folder, not to
  `DefaultDownloadFolderPath`. An InPrivate WebView has a download folder of its own.
- After a download broke off and was resumed, its file keeps the name; Edge gives it a new one, such as
  `file (1).txt`.
- On a slow or very busy machine an iframe of another site rarely has no `chrome.webview` and answers no
  `ExecuteScript` until it is loaded again.
- While a download runs, an empty file has its name; it stays if the browser ends first. A folder that
  cannot be written to means the Downloads folder.
- "Save image as" and "Save link as" ask the server again, without a referrer: a site can refuse that,
  and what a form was sent for is not saved.
- While the mouse pointer is over a page and a control beside it has the keyboard: if the focus goes to
  another window between a key's press and its release, as when a dialog opens, the release can be lost.
  Input methods (ibus, fcitx) and a second keyboard layout have not been tried there.
- Without XInput 2 and XDamage in the X server, a page takes the focus when it loads, and a control of the
  application does not get the keys while the mouse pointer is over a page in the same window.
- A touch gives a page the focus only where scripts run: not with `IsScriptEnabled` off, not in a
  sandboxed iframe without scripts, and not in a page that has replaced itself with `document.open`.
- When the window manager does not let an application come to the front, a WebView that the
  application gives the focus then can still take the keyboard from another application.
- `FrameNavigationCompleted` reports HTTP 4xx and 5xx responses as successful, and some network
  errors map to other `WebErrorStatus` values.
- When an application, or a page with an iframe, goes on to another page twice while the first is just
  arriving, the first is reported as aborted at once. Should it be shown still, it would have the
  `NavigationId` of a later one. That has not been seen: of 441 iframe pages that arrived after the next
  navigation had started, 4 at most were followed by a third at that moment, and none of these was shown.
- When the page of an iframe is still being read and its own site's page sends the iframe elsewhere, the iframe
  raises `DOMContentLoaded` before its `NavigationCompleted`; Edge raises only the latter.
- What a page posts while it loads can arrive after `NavigationCompleted`, and not in order with the
  results of scripts.
- `Source` is the address of a page at a `data:` address; in Edge it is empty.
- `window.closed` stays false after a page called `window.close()`.
- `ExecuteScript` called during a navigation runs in the old document.
- `chrome.webview` message events are not `MessageEvent` objects, and a listener that
  throws stops the listeners after it.
- Creating a controller does not fail with `E_ABORT` when its parent window is destroyed.
- Two environments on the same user data folder with different options are not refused.
- Applications running at the same time on one user data folder, such as two instances of the
  same program, do not share a browser. The first uses the folder's `EBWebView` profile; one
  started meanwhile uses `EBWebView-2`, the next `EBWebView-3`. Each profile has its own
  sign-ins, cookies, storage and cache. They stay on disk, and which one an application gets
  depends only on which are free when it starts. Where the folder's file system has no file
  locks, the second application still fails to create a WebView.
- The host shows the page again when something is painted over it in its window. Content that an
  application draws over a page on purpose, without a window of its own, does not stay there.
  Without a GPU it takes 0.3 to 1.3 seconds. Something painted within 20 ms after the host showed
  the page again stays on top until the page changes. It needs XDamage 1.1 in the X server.
- A page whose picture is lost while its window is minimized is drawn anew when the X server reports it
  visible again. With a window manager that keeps minimized windows mapped there may be no such report.
- `Target.setAutoAttach` always works with `flatten`, together with the host's own. Workers that
  the host follows for `DedicatedWorkerCreated` and the like are not reported to the application's
  DevTools events. `Page.disable` and `Runtime.disable` succeed without an effect.
- `RemoveScriptToExecuteOnDocumentCreated` also takes effect in the next page of an iframe of
  another site that is there already; WebView2 goes on running the script in it.
- The question before a link opens another application is a plain message box in English, without
  "always allow". It names the site of the page, also when an iframe in the page is behind the
  link, and `InitiatingOrigin` is the origin of the frame that goes to the link, not of another
  frame that sent it there. The first question needs no click.
- `BrowserProcessExited` is never reported as a normal exit.
- `ProcessFailed` has no exit code for a crashed iframe, and tells how the GPU process ended only
  on Linux 6.15 or newer. It is not raised for utility processes. The report of a page that does
  not respond has not been tested. An iframe whose process crashed is reported as destroyed, and
  as a new frame when it loads again; WebView2 keeps the frame.
- Some completion handlers run before the call returns.
- While a handler of the application runs a message loop, a modal dialog's for example, the application still
  gets events and results. In Edge (version 116) nothing comes until the handler has returned, but for a new
  environment: no event of any WebView, no result of `ExecuteScript`, and no new controller. A dialog that a
  handler opens with a WebView in it works here and stays blank there. Open such dialogs after the handler
  has returned, for example with `PostMessage`. (While a `NavigationStarting` handler runs, nothing comes here
  either.) The loader writes a line that starts with `webview2:` to the standard error output when this happens:
  once for each event, handler and WebView, and at most 64 lines. It does not tell of the focus and scale events.
- DevTools Protocol calls from the application share the host's own session.
- When Wine's scale changes while an application runs, `screen.width` and `outerWidth` in its pages, and the
  size of the browser's own menus, scroll bars and dialogs, count with the scale it started with. A page
  follows within half a second, and once Wine has given its window the new scale: that can take until the
  window is moved. The new scale and `ZoomFactor` together enlarge a page to 5 times its first scale at most.
- After such a change, and with a `ZoomFactor`, a page of a site that the profile has not shown at that size
  starts at another one and is laid out again when it begins to load. A script at its start can read the
  wrong `devicePixelRatio` and `innerWidth`; a `resize` event follows.
- With a `RasterizationScale` of the application's own, `devicePixelRatio` is that scale and `CapturePreview`
  has the size of the WebView. In Edge the first stays the monitor's, and the picture has the size of the
  page in units, times the monitor's scale. A scale is applied from 0.25 to 5 only.
- In an application that Wine enlarges, a page is drawn at Wine's scale and has a `devicePixelRatio` of
  1.5 at 150 %. In Edge it has 1 and is enlarged, which is blurred.
- At other scales than 100 %, and after a change from one, a page can be a unit wider and higher than its
  WebView, or two at a scale such as 125 %, and that much of its right and lower edge is cut off.
- Not tried at other scales than 100 %: input methods, and a real touchscreen.
- A page that calls a method of a .NET host object that returns a `Task` gets `null` at once if the application
  comes with the .NET library of an SDK before 1.0.4402, or an unknown one. The loader goes by the
  `TargetCompatibleBrowserVersion` of the environment, which is the library's own unless the application sets
  another, and in .NET, not in .NET Framework, by the version of the library file too. It then writes a line with
  the name of the method, once for each, to the standard error output. Older libraries, 1.0.1938 and 1.0.2478 for example, throw a
  `NullReferenceException` on the application's thread when such a `Task` fails or has no result. That can end
  the application, as it does with Edge (seen with 116). With the environment variable
  `WINE_WEBVIEW2_AWAIT_TASKS=1` the page gets the results as in Edge, and the application takes that risk. The
  error of a task the library has failed at comes only when .NET next collects its garbage.
- With `hostObjects.sync`, a method of a .NET host object that returns a `Task` always gives `null` at once. Edge
  gives the result of a task that has ended already; with one that still runs, Edge 116 ended the application.
- A page that opens two windows at one click, or in one script of the application, gets `IsUserInitiated` for
  both. In Edge only the first has it.
- `document.execCommand('copy')` in a script of the application returns `false`; in Edge it copies.
- Some setting defaults differ from the documented ones.

## Not supported

- Intercepting the start of a drag from the page.
- Crash reports: no crash dumps are written, so `ProcessFailed` has no dump files.
- Chrome extensions are partly emulated: see [api.md](api.md).
