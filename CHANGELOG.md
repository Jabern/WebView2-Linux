# Changelog

## v0.6

Applications may see other results than before, as in Edge:

- A script the application runs with `ExecuteScript` has the rights of a click, as in Edge: a window it opens
  has `IsUserInitiated`, it may show the page on the full screen, and a page with a `beforeunload` handler then
  asks whether to leave it. `ExecuteScript` of an iframe does not give them.
- A page that calls a method of a .NET host object that returns a `Task` gets the result of the task, or its
  error, if the application comes with the .NET library of SDK 1.0.4402 or later, and does not set an older
  `TargetCompatibleBrowserVersion`. With an older one it still
  gets `null` at once, see [known issues](docs/known-issues.md).
- A page that arrived just after the application had gone to another one got the `NavigationId` of that other
  one, which then had the wrong events. Each page has the events of its own navigation now. With an iframe,
  such a page was reported as cancelled, and then as another navigation.
- The title of a page without one is its address, as in Edge, and `DocumentTitleChanged` tells of it before
  `NavigationCompleted`; with `NavigateToString` it is `about:blank`. For a page shown again by `GoBack` it
  comes before `DOMContentLoaded`.
- `HttpStatusCode` of a page that was stopped, replaced or cut off after it had begun is the status it came
  with; it was 0.
- A page whose connection ends in the middle stays as far as it came, and its navigation fails at once. Before,
  an error page took its place.

Still open: three navigations at one moment. If a page is just arriving while two more navigations start, and it
is shown still, it would have the `NavigationId` of a later one. That has not been seen, see
[known issues](docs/known-issues.md).

## v0.5

Applications may see other results than before, as in Edge:

- A page that reads a method of a host object, without calling it, gets a function. Before, a method of a .NET
  object that takes no arguments was called, and others gave an exception. With `hostObjects.sync`, a property
  that fails with an error now throws; before, it gave a function.
- `NavigationCompleted` reports HTTP 4xx and 5xx responses as failed, with their status in `HttpStatusCode`.
  That is 0 for files and for pages given with `NavigateToString`; it was 200.
- Stopped and replaced navigations report `CONNECTION_ABORTED`, not `OPERATION_CANCELED`. That is left for
  the ones the application cancelled.
- After `NavigateToString`, `Source` is `about:blank`, also that of messages from the page, and the `Uri` of
  `NavigationStarting` is the `data:` address. It was the other way round.
- A script still running at `Close()` completes from inside `Close()`, with `null`, on the thread of the
  WebView.

Fixed:

- No error record (`IErrorInfo`) stays on the application's thread after any completed handler or stream of the
  application either, also when it is called from inside a call of the application.
- Each navigation completes once, when its page has loaded. Before, a page could be reported as loaded, or
  twice, when the one it replaced ended, or right after a navigation that failed.
- The events of a navigation come in the order they have in Edge: `NavigationStarting`, `SourceChanged`,
  `ContentLoading`, `HistoryChanged`, `DocumentTitleChanged`, `DOMContentLoaded`, `NavigationCompleted`.
  Before, `NavigationCompleted` often came before `DOMContentLoaded`.
- `HistoryChanged` is raised for each navigation; `SourceChanged` and `DocumentTitleChanged` only if there is
  a new address or title. `SourceChanged` tells whether there is a new document.
- `NavigationStarting` is raised for `about:blank`; it is too late to cancel it then.
- `SourceChanged` is not raised if the new page has the address of the one before.
- `Uri` of `NavigationStarting` for `NavigateToString` is the whole `data:` address, with the page in it.
- Whether a page that is replaced while it loads has `IsSuccess` depends on the moment, as in Edge.

Added:

- The loader writes a line to the standard error output when an application gets an event or a result while
  one of its handlers runs a message loop, once for each event, handler and WebView. Edge does not deliver any then, see
  [known issues](docs/known-issues.md).

## v0.4.1

- A call into the application that fails, a host object's or an event handler's, no longer leaves its error
  record (`IErrorInfo`) on the application's thread. A .NET application could take it for the error of a later
  call and end with an exception it does not expect. That could happen, for example, after a page had read a
  method of a host object that takes arguments. Microsoft's WebView2 leaves such records (seen with version 116).
- `window.close()` in a page raises `WindowCloseRequested`, if the page is the only one in its history or was
  opened by another page. Before, it ended the page and left a WebView that did nothing more.
- `GoBack` and `GoForward` also go to the entries a page made without a click, with `history.pushState` for
  example. Before, they left the page. The first page an application shows has nothing to go back to.
- `NewWindowRequested` is raised for windows a script opens without a click. Without a handler they open.
- `Navigate` refuses what is no address, such as `example.com` without `https://`, with `E_INVALIDARG`, and
  takes the path of a file, such as `C:\page.html`.

## v0.4

- Keys typed beside a page while the mouse pointer rested on it were lost: a text box or a command line in
  the same window did not get them. Now it does.
- Pages follow Wine's scale when it changes while an application runs, as in Edge: a page keeps its size in
  an application that Wine enlarges, and is laid out again, sharp, in one that is aware of its monitor's
  DPI. That one gets `RasterizationScaleChanged`.
- `RasterizationScale` works: with `ShouldDetectMonitorScaleChanges` off, the page is drawn at the scale the
  application sets, and `Bounds` count in its units with `USE_RASTERIZATION_SCALE`. Without that the
  monitor's scale soon counts again, with an event.
- After such a change, the mouse and pointer positions an application gives a composition controller, the
  size of `CapturePreview`, the first size of a new WebView and the location of a context menu are right.

## v0.3

- Display scaling: pages are drawn at the scale set in Wine (`LogPixels`), sharp instead of small or
  enlarged. In an application that is DPI aware `devicePixelRatio` and `RasterizationScale` are that scale.
  In one that is not, only the page knows it: sizes, positions, input and `CapturePreview` stay in the
  application's own pixels. The context menu, the extension bar and extension popups grow with it. At
  100 % pages are as before. A program reads the scale when it starts, and an application's own
  `--force-device-scale-factor` counts instead.
  Two limits: at other scales than 100 % up to two units at a page's right and lower edge can be cut off,
  and input methods have not been tried there.
- A page that is on the screen again, or was painted over, is drawn anew. This is meant for pages that
  rarely stayed black after their window was minimized and restored, until the next restore; that was only
  brought about in a test that takes the picture away.
- `BoundsMode` is applied: with `USE_RASTERIZATION_SCALE`, `Bounds` are in units of the page.
- The loader and the browser host have to be of the same version, as always; the protocol is a new one.
- Items an application adds to the context menu can be chosen. They were always shown as disabled, and never
  as checked.
- The labels in the context menu have no "&" before their access keys any more, and "…" and the letters
  of all languages are drawn, as far as a font has them. That needs Pango (`libpangocairo-1.0.so.0`);
  without it, one font has to have them.
- Wine patches: at a scale other than 100 %, a WebView in a program that is not DPI aware was too far to
  the upper left, unless it was at its window's corner, and too much of it was cut off when it reached
  out of its parent window. This needs Wine built again.

## v0.2.3

- The first click on a drop-down list in a page that does not have the keyboard opens the list, and it
  stays. It was closed at once, since v0.2.1. A page no longer believes to have the focus because the
  mouse pointer is over it.
- A download whose connection breaks can be resumed: `Resume` asks for the rest and `DownloadStarting`
  is raised again, with a new operation. Until then what there is of the file is at `ResultFilePath`,
  where an empty file was left before.
- `CanResume` is FALSE while a download goes on, `InterruptReason` gives the reason instead of always
  `NETWORK_FAILED`, and a paused download is `INTERRUPTED` with `USER_PAUSED`.
- No empty file is left when an application answers `DownloadStarting` after the WebView was closed or
  the download was cancelled.

## v0.2.2

- `ResultFilePath` of a download is a whole path: in the profile's `DefaultDownloadFolderPath`, at first
  Windows' Downloads folder. It was only a file name, and the file went to the application's current
  directory. A file of that name that is there already is kept; the new one is called `name (1)`.
- `DefaultDownloadFolderPath` is used, is kept with the profile, and refuses what is no whole path.
- Downloads of an application without a `DownloadStarting` handler go to that folder too, no longer to
  the Linux user's.
- A download to a folder that is not there makes the folder. It was reported as completed, but the file
  was not there.
- "Save image as", "Save link as" and the like in the page's context menu save, and ask where to. They did
  nothing. With a `DownloadStarting` handler the application decides, without a dialog.
- The loader and `wv2host` of this version belong together: one of another version is refused.

## v0.2.1

- Two WebViews in windows of their own that are given the focus one right after the other no longer
  take it from each other, for up to seconds. It stays with the second.
- `MoveFocus`, or `SetFocus` on the WebView's window, no longer takes the keyboard from another
  application. The page gets it when its window is the active one.
- A page that loads no longer takes the focus from the control that has it, nor does a page below
  the mouse pointer when its window is activated. Only the application and a click give it to a page.
- A click in a page gives it the focus. After the focus had been elsewhere, some did not.
- An iframe's navigation the application cancels always completes with `OPERATION_CANCELED`. Since
  v0.2 it was now and then `CONNECTION_ABORTED`.
- The loader and `wv2host` of this version belong together.

## v0.2

- The browser no longer stands still while a `NavigationStarting` or `FrameNavigationStarting`
  handler runs, for example one that shows a dialog: WebViews of other threads go on, and pages
  keep updating. Some navigations still stop it, see [known issues](docs/known-issues.md).
- `NavigationStarting` is raised, and `Cancel` works, when the user or the application goes back
  or forward to a page Chromium had kept in memory. Such a page was shown without asking.
- Closing a WebView while its `NavigationStarting` handler runs asks nothing of the server. The
  undecided navigation's request was still sent.
- A page's speculation rules no longer load other pages ahead, as with WebView2.
- Going back or forward loads the page again, where Chromium showed the one it had kept in
  memory. What was typed or scrolled there can be lost.
- Settings that did nothing work: `AreDevToolsEnabled`, `IsZoomControlEnabled`,
  `IsPinchZoomEnabled`, `IsBuiltInErrorPageEnabled`, `IsStatusBarEnabled`, and
  `IsBrowserAcceleratorKeyEnabled` of an accelerator key's arguments.
- `ZoomFactorChanged` is raised when the user zooms, and no longer when the application sets
  `ZoomFactor`. That factor stays when the page goes on to another site, and Ctrl+0 returns to it.
- F12 opens the developer tools in a window of their own; it could take over the page. Browser
  shortcuts an application has no use for, such as Ctrl+N, no longer open browser windows.
- The items of the context menu have WebView2's names, and Inspect works.
- `Source` is the failed address after a navigation that failed.
- `WebResourceRequested` gives the body a page sends (`Request.Content`; not one with a blob), and
  a body the application sets is sent. Both did nothing.
- `WebResourceResponseReceived` is raised when the headers of a response arrive instead of when all
  of it has, for redirects too, and no longer for requests without a response.
  `WebResourceResponseView.GetContent` gives the content; it was always empty.
- `AddWebResourceRequestedFilterWithRequestSourceKinds` heeds the kinds.
- A navigation waits until `IsScriptEnabled` has reached the page's process. A script at the start
  of the page could run although the application had just turned scripts off. Some navigations
  cannot wait, see [known issues](docs/known-issues.md).
- A page keeps the keyboard when the window manager activates its window after the application has
  given it the focus, as at the start of an application. What was typed went nowhere until the page
  was clicked. The same when it got the focus before its window was on the screen.
- When the focus goes from a page to a control in the same window, the control gets the keys. The
  page went on getting them.
- The loader and `wv2host` of this version belong together: neither works with one of v0.1.11.
- Not tested with real applications: sign-in, downloads, and applications that set
  `AreDevToolsEnabled` or `ZoomFactor`. The tests of this repository cover them only in part.

## v0.1.11

- A page no longer stays grey after its window was minimized and restored. When an application
  painted its own windows over a page that does not change, that stayed on top of it.
- Iframes of another site than their page work like others: scripts added with
  `AddScriptToExecuteOnDocumentCreated` run in them, `chrome.webview` and host objects are there,
  and the frame's `ExecuteScript` completes. They have a process of their own, which these did not
  reach.
- Iframes are told apart by their DevTools id. Two with the same name, or without one, could be
  taken for one frame, also from one page to the next. An iframe no longer loses its frame object
  when a navigation to another site has no page, and one without a name has an empty `Name`.
- An application's own `Target.setAutoAttach` works next to the host's.
- Security: host objects that an application added to an iframe for one site only
  (`AddHostObjectToScriptWithOrigins`) could be used by a page of another site in that iframe: it
  had to send the iframe on to the trusted site and go on calling until it was gone. Applications
  that do not add host objects to iframes are not affected.

## v0.1.10

- Fixed a crash: a second application (or a second copy of one) on a user data folder that is in
  use could not create a WebView (0x80004005), which ended applications that do not expect it,
  and an empty browser window opened over it. It now gets its WebView, with a profile of its own:
  its sign-ins and cookies are not the first application's. A browser no longer stays behind for
  up to 15 seconds after both have closed.
- Fixed: a page stayed black, and got no clicks, after its window was minimized and restored in
  some cases, such as a pane floated in a window of its own. It also happened to a new window the
  window manager was slow to show. The fix is in the Wine patches.
- `ICoreWebView2`'s `FrameNavigationStarting` and `FrameNavigationCompleted` are raised, for
  iframes at any depth. Applications could subscribe to them, but were never called, so an
  iframe address they meant to block was loaded. Every iframe navigation completes once under
  its own id, also one that is cancelled, replaced, or ends without a page.
- `ProcessFailed` is raised when the process of a page, of an iframe or of the GPU crashes, so
  an application can reload the page. Before, only the end of the whole browser was reported.
- Links for other applications (`mailto:` and the like) work: the user is asked, and the link
  is opened with the application registered for it. Before, they did nothing. As with
  WebView2, `LaunchingExternalUriScheme` is raised for iframes too and only when an application is
  registered, and `NavigationStarting` and `NavigationCompleted` are raised for such a link.
  After one question the user must click before a page can ask again. Schemes the application registered are no longer taken for these.
- `CallDevToolsProtocolMethod` can be called without a completed handler.

## v0.1.9

- CreateCoreWebView2EnvironmentWithOptions completes before it returns, on the caller's thread,
  as WebView2 does. v0.1.8 completed on the next message, too late for an application that sets
  a WebView's Source in the same code: it still failed with "already initialized with a
  different CoreWebView2Environment".
- Known: on some runs 9 of the extended test's 314 checks fail; v0.1.8 does it too. The window
  manager can minimize the test's new window for a moment. A view created then starts with empty
  bounds, and the test relied on them. Fixed in the test after the release: it sets the bounds.

## v0.1.8

- The environment is handed to the application right away, as WebView2 does, not once the
  browser has started. Applications that set a WebView's Source while they waited for the
  environment they create no longer fail with "already initialized with a different
  CoreWebView2Environment". Controllers asked for before the browser is up wait for it, and a
  browser that fails reaches the application through the controllers' completed handlers and
  BrowserProcessExited.

## v0.1.7

- Wine: a WebView docked back in a window that draws with OpenGL or Vulkan itself shows its
  page again instead of black. When that window's own drawing surface moves out of or back into
  its X window, the windows of other processes inside it show their last frames again.
- Wine: a window whose X children can't be moved to the hidden parent no longer ends the
  process (BadWindow and BadMatch there are expected), and they are moved even when listing
  the window's children fails.

## v0.1.6

- Wine: a pane docked back shows all of its WebView again. A window that gets a new
  surface loses the shape its old surface left on its X window (where its parents cut it off
  before it moved), which kept most of the docked pane from showing.

## v0.1.5

- Controllers and environments released last on another thread than their own are freed on
  their own thread, and messages for them stop reaching them first; their windows no longer
  keep the browser process running.
- A page's functions passed to a host object call that fails before taking its arguments
  (no such object or member, too many arguments) are released in the page.
- Navigations wait for the application's `NavigationStarting` handlers for as long as they
  take, as in WebView2, instead of going ahead after five minutes.
- `install.sh` copies everything in before it replaces anything: an install that fails
  while copying leaves the old one as it was.
- Wine: a pane docked back from its floating window shows its WebView again (its X window
  was destroyed with the floating window's); X windows of other processes' child windows are
  kept when a window is docked or floated; a child window whose X parent could not be
  changed tries again later.
- Requests the browser still waits on when a WebView closes are answered (deny or cancel).
- Host object arguments are checked as JSON whole, in one pass, before they are parsed.

## v0.1.4

- A page's functions given to host objects arrive as `IDispatch` objects that call the
  function, as in WebView2, instead of null.
- Controllers and WebViews are freed when the application releases them without `Close`.
- Objects a host object returns to a page are released when the page lets them go, or when
  it navigates.
- `PostWebMessageAsJson` and host object results are checked as JSON first; host object
  calls take at most 16 arguments.
- A browser that does not start in 60 seconds is stopped, and so is one that does not exit.
- Calls to a WebView or controller from another thread fail with `RPC_E_WRONG_THREAD`.
- Save As keeps its operation while the file dialog is open; client certificate requests
  keep their host until their arguments are released; every request the browser waits on is
  answered when a view closes.
- Wine: a WebView's window follows its parent when the application moves it to another
  window (docking and floating panels), and the window it moves into keeps its keyboard and
  mouse events.
- Host object arguments that are not valid JSON are refused instead of hanging the application.
- `install.sh` checks that the Wine it installs into is the one it was built for.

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
