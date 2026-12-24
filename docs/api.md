# WebView2 API coverage

WebView2-Linux implements the WebView2 COM API of the public WebView2 SDK, up to SDK
1.0.4402.50, and the page-side `chrome.webview` JavaScript API. This page lists what is
implemented and the known gaps; [known-issues.md](known-issues.md) lists behaviour that
still differs from Microsoft's WebView2.

## Implemented

- All five public loader exports, including
  `GetAvailableCoreWebView2BrowserVersionStringWithOptions`.
- `ICoreWebView2Environment` through `Environment13`, `Controller` through
  `Controller4`, `ICoreWebView2CompositionController` through
  `CompositionController4`, `ICoreWebView2` through `ICoreWebView2_22`, and
  `ICoreWebView2Settings` through `Settings9`.
- HWND hosting (`CreateCoreWebView2Controller`, `WithOptions`) and composition
  hosting (`CreateCoreWebView2CompositionController`, `WithOptions`) sharing
  the CEF host; controller options (`ProfileName`, `IsInPrivateModeEnabled`,
  `ScriptLocale`), pointer info, shared buffers, print settings, and
  `CreateWebResourceRequest` / `CreateContextMenuItem` objects.
- Navigation (`Navigate`, `NavigateToString`,
  `NavigateWithWebResourceRequest`, back, forward, reload, stop), virtual host
  name-to-folder mapping, `Source`, `DocumentTitle`, status bar text, favicon
  URI/`GetFavicon`, suspend/resume, mute, memory target level, and download
  dialog state.
- Script bridge: `ExecuteScript`, `ExecuteScriptWithResult` with structured
  results/exceptions, `AddScriptToExecuteOnDocumentCreated`,
  `RemoveScriptToExecuteOnDocumentCreated`, `PostWebMessageAsJson`,
  `PostWebMessageAsString`, page-side `chrome.webview.postMessage` and
  message events, plus `AddHostObjectToScript` / `RemoveHostObjectFromScript`
  over an `IDispatch` bridge. `PostSharedBufferToScript` raises
  `sharedbufferreceived` in the target frame (or main page) with the buffer
  and parsed `additionalData`, for both `ICoreWebView2` and
  `ICoreWebView2Frame5`. Shared buffers are backed by a temporary file mapping
  and mapped read-only/read-write into the renderer: the renderer V8 helper
  (`CefRenderProcessHandler` + `CefV8Handler`) synchronizes the JS ArrayBuffer
  with the shared file through a 2 ms timer, so native writes become visible
  to JS and JS writes to a `READ_WRITE` buffer are mirrored back to the
  Windows mapping (true polled bidirectional synchronization; not zero-copy).
  CEF 156's `CefV8Value::CreateArrayBuffer` is compiled out under
  `V8_ENABLE_SANDBOX` (returns null), and `CefV8BackingStore::Create` only
  allocates isolate-local V8-owned memory with no API to adopt or share the
  file mapping across processes.
- Profiles and options: controller options (`ProfileName`,
  `IsInPrivateModeEnabled`, `ScriptLocale`) are applied; named and in-private
  profiles use separate `CefRequestContext`s (isolated cookie jars, profile
  paths, in-private using an in-memory context, and locale applied as
  `accept_language_list`). `Settings2::UserAgent` is propagated to CEF through
  a DevTools user-agent override (and reset when set empty).
- Environment options: `AdditionalBrowserArguments` reach Chromium (switches
  only; the host's own, like `--user-data-dir` or `--type`, are left out), and
  the `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS` environment variable takes their place,
  `Language` sets the UI language and `Accept-Language`, and
  `CustomSchemeRegistrations` register their schemes in every Chromium
  process (secure context and authority honoured; served through
  `WebResourceRequested`).
- Profile settings: `PreferredColorScheme` sets `prefers-color-scheme` for
  every WebView2 of the profile; `IsPasswordAutosaveEnabled` and
  `IsGeneralAutofillEnabled` turn Chromium's password saving and autofill on
  and off; browsing history is never kept, as in WebView2.
  `ClearBrowsingData`, `ClearBrowsingDataInTimeRange` and
  `ClearBrowsingDataAll` clear what the kinds name (cookies, the HTTP cache,
  local storage, IndexedDB, cache storage, service workers, file systems) and
  complete when Chromium has. Chromium clears site storage origin by origin,
  so the host keeps the origins a profile loaded in `<profile>/wv2-origins`;
  with a time range, the storage of the sites loaded within it is cleared,
  and cookies by when they were created.
- 32-bit applications: the loader is also built for i386, and its Unix calls
  have WoW64 versions, so 32-bit WebView2 applications use the same host. The
  API, options and permission tests run as 32-bit programs too.
- Permission requests: each request raises `PermissionRequested` (or the
  frame's, for an iframe), in the order the frames asked, as WebView2 does:
  Chromium's habit of blocking a site's prompts for a while after they were
  dismissed a few times is off. Chromium asks for an iframe's permission on
  behalf of the page around it and merges identical requests made together
  into one prompt, whose answer applies to all of them.
- Files on disk: the profile is `<UDF>\EBWebView`, as with Edge. An application
  that starts while another uses the folder gets `<UDF>\EBWebView-2` and so on,
  and `ProfilePath` says so (see [known issues](known-issues.md)). Chromium's
  background services an embedded control has no use for are off (component
  updates such as DRM and speech engines, the optimization guide,
  translation, media router, metrics files, crash reports), so a new profile
  is about 3 MB instead of about 150 MB. The HTTP cache (up to 100 MB) is in
  `~/.cache/wine-webview2/<hash>`, outside the Wine prefix; a cache whose
  profile folder was deleted is removed on the next start. Chromium's own log
  is written only with `WV2HOST_LOG` set.
- DevTools: `CallDevToolsProtocolMethod` (and `ForSession`),
  `GetDevToolsProtocolEventReceiver`, CDP event delivery to loader
  subscribers, and `WV2HOST_DEBUG_PORT` remote debugging.
- Requests: `WebResourceRequested` gives the request's body, and takes the
  application's changes to it (`put_Content`) and its response;
  `WebResourceResponseReceived` is raised when a response's headers arrive,
  redirects included, and `GetContent` completes when the content has. Source
  kinds other than documents are accepted but never matched
  (see [known issues](known-issues.md)).
- Host services: host-backed `CookieManager`/`Cookie` shared with
  CEF's browser cookie jar, `PrintToPdf` / `PrintToPdfStream` / print UI,
  `CapturePreview`, CEF `CefDownloadHandler`-backed `DownloadStarting` /
  `DownloadOperation`, `CreatePrintSettings` (`PrintSettings2`), and CEF
  JS-dialog / permission-prompt / basic-auth / certificate-error bridges.
- Events and their newer argument interfaces: navigation/history/load/title/
  DOM/content/web-message/new-window (types 2/3), resource requested/response,
  script dialogs, permissions, downloads, frame created/destroyed, context
  menu request, process failure, accelerator keys (type 2), status bar, audio,
  favicon, auth, server/client certificates, external-URI launch, non-client
  regions, browser process exit, and environment process-info events.
- Frames (`ICoreWebView2Frame` through `Frame5`) are created/destroyed from
  CEF `CefFrameHandler` notifications with name and lifecycle events. A frame
  keeps the same WebView2 identity across iframe navigation (CEF may replace
  its `CefFrame` object). `frame.ExecuteScript`, frame-to-app and app-to-frame
  web messages, `NavigationStarting`/`ContentLoading`/`DOMContentLoaded`/
  `NavigationCompleted`, `PermissionRequested` (for CEF media-access requests,
  which carry a frame), and frame shared-buffer delivery are wired to the
  host.
- Context menus: CEF's default menu model is serialized into
  `ICoreWebView2ContextMenuRequestedEventArgs::MenuItems` (including nested
  submenus), `Handled`/`SelectedCommandId` reply back to the host, matching
  custom items raise `CustomItemSelected`, and selected built-in commands
  (navigation, editing, print) are executed by the host. When `Handled` is
  false, edited/inserted/removed/reordered `MenuItems` are serialized back to
  the host, which rebuilds the CEF native popup; custom item clicks from the
  native popup send a command event back and raise `CustomItemSelected`.
- Certificates: server certificate errors and client certificate requests
  carry metadata extracted from CEF's X.509 objects (subject, issuer,
  DER-serial hex, display name, validity times, PEM and issuer chain); client
  certificate selection returns the chosen certificate index to CEF.
- Browser extension API: `AddBrowserExtension` validates the unpacked
  extension's `manifest.json`, extracts the name and assigns a deterministic
  32-character `a`-`p` ID; `GetBrowserExtensions`, `Enable` and `Remove` manage
  the profile's extension list. Installed extensions are persisted as small
  marker files under `<ProfilePath>\Extensions\<id>.txt` (source path plus
  enabled state), reloaded when a profile object is created, and removed when
  the extension is removed. The host reads `content_scripts` from the manifest
  and installs each matching JS/CSS file as a `Page.addScriptToEvaluateOnNewDocument`
  script on the view: match patterns (`*`, schemes, `*.host` and path `*`),
  `rules`/`js`/`css`, `run_at: document_start` and the default
  `document_idle`/`document_end` (DOMContentLoaded) timing are handled.
  Background execution is supported for MV2 `background.scripts`/`background.page`
  and MV3 `background.service_worker` (classic and `type: "module"`): the host
  runs each enabled extension's background in a hidden CEF browser bound to the
  profile's request context. Content scripts and background contexts share a
  `chrome.runtime` bridge (`id`, `getURL`, `getManifest`, `sendMessage` with
  callbacks/Promises, `onMessage` with `sendResponse`/async return, `onInstalled`,
  `connect`/`onConnect` named ports with `postMessage`/`onMessage`/`disconnect`/
  `onDisconnect`, `openOptionsPage`, sender URL/id/tab info), `chrome.tabs`
  (`query` with active/url/windowId filters, `get`, `getCurrent`, `update`
  (url/navigation/muted), `reload`, `goBack`, `goForward`, `sendMessage`,
  `connect` to a tab/frame, `executeScript`, `create`, `remove`, `duplicate`),
  `chrome.windows` (`getAll`, `get`, `getCurrent`, `getLastFocused`, `update`,
  `create`, `remove`, constants), `chrome.action` (`onClicked`,
  title/popup/badge/badge-color/enabled getters and setters plus `setIcon`,
  global or per-tab via `tabId` with tab overrides of title/popup/badge text/
  badge color/icon/enabled and `No tab with id` rejection for unknown tabs)
  with a native X11 action bar per view (uses the view tab's effective action
  state, decodes extension PNG/JPEG icons via `CefImage`, renders them plus
  badge text/colors), action-click activeTab grants, and a dedicated CEF popup
  window loading the effective popup for that tab and anchored below/above the
  clicked action-bar button (centered horizontally and clamped to the screen;
  clicking an open action popup toggles it closed), `chrome.scripting.executeScript`
  (`func`/`args`/`code`, main-frame or frame-targeted), `chrome.declarativeNetRequest`
  (`getDynamicRules`/`updateDynamicRules`, session rules, static manifest
  `rule_resources`, `getEnabledRulesets`/`updateEnabledRulesets`,
  `isRegexSupported`; host interceptor applies block/redirect/upgradeScheme/
  allow/allowAllRequests/modifyHeaders request and response-header rules;
  response-header modifications wrap controlled resource handlers or proxy
  standard HTTP(S) loads through `CefURLRequest`, and `allowAllRequests`
  tracks allowed frame URLs per view to exempt subresources), extension
  `chrome.alarms` (create/get/getAll/
  clear/clearAll and background/extension-page `onAlarm` firing), `chrome.notifications`
  (create/update/clear/getAll/getPermissionLevel; create/update display or
  replace a real OS notification through the session
  `org.freedesktop.Notifications` service via `gdbus` (`notify-send` fallback),
  resolves `iconUrl` extension/data-URL icons to a file path or temporary image
  for the desktop daemon and passes `buttons` as DBus actions, and clear/removal closes it via
  `CloseNotification`, with the in-memory registry retained for API state; a
  `dbus-monitor` worker parses `ActionInvoked`/`NotificationClosed` signals and
  relays `onClicked`, `onButtonClicked` and `onClosed` with `byUser` to
  extension contexts), `chrome.contextMenus`
  (create/update/remove/removeAll registry with id generation; matching items
  with `contexts`, `documentUrlPatterns`, `targetUrlPatterns`, `enabled`,
  `visible`, `icons`, checkbox/radio/separator/submenu properties are injected
  into the CEF native context menu model, and selection through either the
  native menu `OnContextMenuCommand` or WebView2 `ContextMenuRequested` command
  selection dispatches `chrome.contextMenus.onClicked` with `info`/`tab` to the
  background and extension pages, toggling checkbox/radio checked state). When
  default CEF/Chromium menu model (or extension items declaring `icons`) is
  serialized and rendered by a native override-redirect X11 context-menu
  overlay. It renders extension PNG/JPEG icons via `CefImage`, built-in 16×16
  icons for non-extension native commands (Back/Forward/Reload/Stop/Print/Save
  As/View Source/Inspect/Cast/Undo/Redo/Cut/Copy/Paste/Delete/Select All/Find/
  Spellcheck/Link), indicators for checkbox/radio rows, enabled/disabled state,
  separators, submenus and hover highlighting. Selection dispatches through the
  native action map for both CEF `MENU_ID_*` constants and observed Chromium
  command IDs (for example `33000` Back, `33001` Forward, `33002` Reload,
  `35003` Print, `35004` Save As, `35002` View Source, `35011` Cast, `50162`
  Inspect) plus label-based fallback; `chrome.webRequest` event listeners
  (`onBeforeRequest`, `onBeforeSendHeaders`, `onSendHeaders`, `onHeadersReceived`,
  `onResponseStarted`, `onBeforeRedirect`, `onCompleted`, `onErrorOccurred`
  with URL/type/tab filters); blocking listeners require `webRequestBlocking`
  plus host permission and support `onBeforeRequest` `{cancel:true}` /
  `{redirectUrl}`, `onBeforeSendHeaders` `{requestHeaders}` modification,
  `onHeadersReceived` `{cancel:true}` / `{redirectUrl}` / `{responseHeaders}`
  modification, and `onAuthRequired` returning `{authCredentials:{username,
  password}}` or `{cancel:true}` (sync, Promise, or callback style), falling
  back to WebView2 `BasicAuthenticationRequested` when no extension supplies
  credentials. The host pauses CEF resource loads
  asynchronously across request stages and wraps response handlers (wrapping
  virtual-host/custom-handler handlers or proxying standard HTTP(S) through
  `CefURLRequest` with stored credentials and `UR_FLAG_STOP_ON_REDIRECT`) so
  blocking `onHeadersReceived` decisions are applied before headers/body reach
  the renderer and intermediate 3xx hops re-enter the request pipeline with
  their own `onHeadersReceived` decisions. Proxy response bodies stream to the
  renderer in chunks through async `CefResourceHandler::Read` callbacks, and
  Range requests are served through async `CefResourceHandler::Skip` handling
  for both ignored-Range full `200` bodies and `206` partial `Content-Range`
  bodies (single leading offsets). Multi-range requests pass through an
  upstream `multipart/byteranges` `206` response untouched with raw
  `Content-Type` parameters (such as the MIME boundary) preserved; if the
  proxy receives a multi-range request, it strips `Range` on the upstream
  `CefURLRequest` and obtains the full body, then synthesizes a `206
  multipart/byteranges` response (or passes through an upstream multipart
  response unchanged) and seeks through the body to emit each requested range
  part with its own `Content-Range` header. Non-overlapping ranges with known
  length stream directly; overlapping ranges, unknown-length chunked upstream
  bodies, and compressed upstream responses decoded by `CefURLRequest` are
  buffered and synthesized once complete, resolving open-ended ranges against
  the final decoded length. Buffered input stays in memory up to 4 MiB and then
  spills to an unlinked temporary file with bounded memory; synthesized output
  is streamed to `Read()` in segments backed by that spool file, removing the
  previous 256 MiB in-memory cap. HTTP authentication challenges (including
  through the proxy) dispatch extension `webRequest.onAuthRequired` first and
  then WebView2 `BasicAuthenticationRequested` with credentials or cancel;
  remaining webRequest events stay observational; and
  `chrome.storage`
  areas `local`, `sync`, `session` (`get` with key/array/defaults, `set`,
  `remove`, `clear`, `onChanged`).
  Content scripts and CSS run in a per-extension isolated world
  (`Page.addScriptToEvaluateOnNewDocument` with `worldName`) so page scripts
  cannot see content-script globals or `chrome.*`; content-script bridge calls
  use the DevTools binding when available or a DOM event relay to the main
  world, and host replies into isolated worlds are relayed through DOM events.
  Isolated subframe script IDs are propagated by tracking
  `Runtime.executionContextCreated` for `wv2-ext-*` worlds and evaluating the
  frame id into that execution context, with a DOM attribute
  (`data-wv2-frame-id`) fallback from `mark_frame`.
  Manifest `permissions`, `host_permissions`, and `web_accessible_resources`
  are enforced: `storage`, `scripting`, `declarativeNetRequest`, and
  `webRequest` APIs are gated on their manifest permissions, `tabs` URL/title
  fields require `tabs` or a matching host permission, `scripting.executeScript`
  requires scripting plus host access (or the extension's own page), webRequest
  listeners validate permission and host-filter access and events check the
  request URL against host permissions, DNR rules only apply when the extension
  has DNR permission and host access to the request URL, and web pages can
  fetch extension resources only when listed in `web_accessible_resources` with
  a matching origin pattern (MV3 `resources`/`matches`/`extension_ids`, MV2
  resource list); extension pages/background retain access to their own files.
  `chrome.permissions` implements `contains`, `getAll`, `request`, and `remove`
  with manifest `optional_permissions` / `optional_host_permissions` validation;
  `request` requires a recent trusted user gesture in the requesting frame,
  surfaces an explicit allow/deny prompt through WebView2's
  `PermissionRequested` event (unknown kind with the extension origin URI,
  default deny), and granted optional APIs/hosts update runtime gating and are
  broadcast to the background and extension frames so API availability and host
  access change dynamically. Non-private profiles persist granted optional
  permissions/origins to `<ProfilePath>\Extensions\<id>.permissions.json` and
  restore them into fresh runtimes/extension page bootstrap (in-private profiles
  remain session-only). Trusted input events (`pointerdown`, `mousedown`,
  `keydown`, `touchstart`, `click` with `isTrusted`) are tracked per frame and
  cleared on main-frame navigation. `activeTab` grants temporary host access
  (script execution and tabs URL/title visibility) only to the active primary
  WebView tab after a recent trusted user gesture in that tab, persists for the
  document URL, and is re-established by a new gesture after navigation.
  `chrome.runtime.getURL()` still returns
  `chrome-extension://` URLs while page
  fetch/XHR calls rewrite them to the internal `wv2-extension` scheme.
  `chrome.tabs.create`/`duplicate` create real hidden CEF browsers under a
  hidden X parent in the profile request context (inheriting virtual-host
  mappings), register the extension/content-script relay before the initial
  navigation, and track window/active metadata alongside each hidden `View`;
  `tabs.update`/`reload`/`goBack`/`goForward` operate on the real hidden
  browser, `tabs.get`/`query` report its live URL/title, and content scripts,
  `tabs.sendMessage` and `executeScript` run against its real document.
  `chrome.tabs.remove` and `chrome.windows.remove` close the hidden CEF
  browsers. `chrome.windows.create` gives its hidden CEF tab a synthetic window
  id; created tabs/windows remain host-internal extension tabs rather than new
  WebView2 controllers, and their window geometry/focus metadata is synthetic.
  Extension popup/options pages are served via
  a registered internal `wv2-extension://` scheme (Chromium reserves the
  `chrome-extension` scheme in CEF; host events/tabs/API URLs map it to
  `chrome-extension://<id>/...`) and get a `chrome.runtime`/`tabs`/`windows`/
  `storage` bootstrap injected before page scripts; relative page resources
  resolve through the extension scheme handler.
  Persistent storage is stored as JSON at
  `<ProfilePath>\Extensions\<id>.storage.json`; in-private profiles keep storage
  in memory. Messages to a still-starting background are queued, and disabling
  or removing an extension stops its background and removes its registered
  content scripts.
- Remaining SDK behaviour closed in this pass:
  `ICoreWebView2NewWindowRequestedEventArgs::put_NewWindow` navigates the
  supplied WebView2 to the popup URI; `NewWindowRequestedEventArgs3`
  `WindowFeatures` now carries CEF popup position/size flags and dimensions
  (`HasPosition`, `Left`, `Top`, `HasSize`, `Width`, `Height`, plus popup
  chrome visibility), `Name` carries the `window.open` target frame name, and
  `OriginalSourceFrameInfo` carries the opener frame name/source;
  `NavigationStartingEventArgs3::NavigationKind` maps CEF transition
  reload/back-forward/new-document state, `ContentLoadingEventArgs::IsErrorPage`
  reports failed navigations and `NavigationCompleted` maps Chromium net errors
  to `WebErrorStatus`; controller background color is applied to the page via
  CDP `Emulation.setDefaultBackgroundColorOverride`; composition
  `get_AutomationProvider` returns a real provider object; host-object methods
  returning `IDispatch`/`IUnknown` COM objects resolve to nested JS proxies
  that can call further members; shared-buffer `IStream` implements clone,
  revert and lock methods.
- SDK surface audit: `tests/native/audit_sdk.py` parses the public
  1.0.2478.35 `WebView2.h` interface method set and the loader `*_vtbl.h`
  implementations. Current audit reports 229 SDK interfaces, 72 loader vtable
  interfaces, 0 loader coverage failures (the only excluded interfaces are the
  8 caller-owned `EnvironmentOptions*/CustomSchemeRegistration` interfaces),
  and reports the 47 SDK interfaces with methods not yet referenced by the
  native test sources for follow-up coverage work (down from 77 after
  controller, navigation-kind/error-page, settings, print-settings,
  cookie/header and pointer-info coverage was added).
- Process info collections (`GetProcessInfos`, `GetProcessExtendedInfos`),
  profile objects through `Profile8` with permission settings, cookies and
  clear-data callbacks, and a minimal `IRawElementProviderSimple` automation
  provider.
- `scripts/install.sh` installs the loader and `wv2host` with its CEF files into a Wine
  installation; see [installing.md](installing.md).

Explicit scope-outs and remaining limits:

- **Shared-buffer synchronization is polled rather than zero-copy.** The JS
  ArrayBuffer is a renderer-side buffer synced against the file-backed mapping
  every 2 ms in both directions (native writes propagate to JS; `READ_WRITE`
  JS mutations propagate to native). Changes have up to ~2-4 ms visibility
  latency; `READ_ONLY` buffers only sync native-to-JS. V8's sandbox in CEF 156
  prevents wrapping external file memory directly as an ArrayBuffer.
- **Chrome extension runtime scope:** content scripts/CSS, background
  pages/service workers, popup/options pages, `chrome.runtime` messaging and
  ports, `chrome.tabs` query/get/getCurrent/update/reload/goBack/goForward/
  sendMessage/connect/create/remove/duplicate, `chrome.windows` getAll/get/
  getCurrent/getLastFocused/update/create/remove, `chrome.scripting`/
  `tabs.executeScript`, isolated content-script worlds, host-side
  `declarativeNetRequest` interception, `chrome.webRequest` event delivery with
  blocking cancel/redirect/request-header and onHeadersReceived response-header
  modification, `chrome.permissions` optional permission/host API and
  activeTab temporary active-tab access, `chrome.alarms`,
  `chrome.notifications` (with OS notification display/close) and
  `chrome.contextMenus` native menu integration with `chrome.storage` bridging
  execute as above. Still not implemented:
  `chrome.webRequest` blocking on events beyond `onBeforeRequest`/
  `onBeforeSendHeaders`/`onHeadersReceived`/`onAuthRequired`,
  `chrome.tabs.update` beyond url/muted, DNR response-header proxy
  edge cases and `allowAllRequests` persistence across navigations
  (optional-permission prompts are routed through
  WebView2's `PermissionRequested` event; activeTab is gated by a trusted page
  gesture or an action-bar click), optional-permission grants persist for non-private profiles while in-private
  profiles remain session-only, and the full Chrome permissions surface
  (advanced webRequestBlocking semantics, etc.),
  service-worker lifecycle events beyond load; notification center/persistence
  behavior follows the desktop daemon; created tabs/windows are hidden CEF browsers with synthetic window
  metadata (not new host-visible WebView2 controllers; `window.open` popups from
  hidden tabs are suppressed).
  CEF does not ship
  Chromium's extension engine; full extension support would require additional
  custom APIs or a browser engine with extension support. Existing open pages
  need a reload to receive a newly added content script, matching normal
  extension behavior. Extension pages internally load on `wv2-extension://`
  (page-visible `location.href` uses that scheme) while API/event URLs expose
  `chrome-extension://<id>/...`. The marker format is plain UTF-8: line 1 is
  the extension folder path, line 2 is `1`/`0` for enabled; in-private profiles
  keep extensions and storage in memory only.
- **Frame permission attribution for CEF's generic prompt callback uses
  renderer API intent plus fallback.** Media permission requests carry the
  requesting frame directly from CEF (resolved through the shared frame-id
  mapping). For CEF's generic permission prompt (no frame parameter), the
  renderer injects a lightweight wrapper around geolocation, Notification,
  clipboard, MIDI, file-picker, screen-details/window-management, sensor
  constructors and media-play entry points via `CefRenderProcessHandler` and
  reports the requesting frame over a process message (works in
  out-of-process iframes); the host maps that frame to the WebView2 frame id
  and rewrites the event URI to the frame's origin, including multiple
  same-origin iframes where origin/focused-frame fallback is ambiguous. Prompts
  from page mechanisms that are not instrumented fall back to
  origin/focused-frame matching and then the main WebView event.
- CEF's `CefContextMenuHandler::OnContextMenuCommand` only provides the command
  id (not the frame/params at click time); custom command events are dispatched
  to the menu items snapshot from the most recent context-menu request.

## Newer SDK interfaces (1.0.4402.50)

`scripts/fetch-sdk.sh 1.0.4402.50` downloads the newest stable SDK; `tests/native/test_newapi.cpp`
(built by `tests/native/build.sh` when that SDK is there) covers:

- Find (`ICoreWebView2Find`), `CreateFindOptions`.
- File system handles (`Environment14`): `CreateWebFileSystemFileHandle`/`DirectoryHandle`,
  `CreateObjectCollection`, `PostWebMessageAsJsonWithAdditionalObjects`. The page gets
  `FileSystemFileHandle`/`FileSystemDirectoryHandle` objects backed by the host through
  per-handle random tokens; paths with `..` and writes to read-only handles are refused.
- Save As (`ICoreWebView2_25`/`26`): `ShowSaveAsUI`, `SaveAsUIShowing` with every kind
  (HTML only, single file MHTML, complete with a `_files` folder), deferrals, the Windows
  Save dialog, `SaveFileSecurityCheckStarting` (also for downloads), and Ctrl+S.
- Notifications (`ICoreWebView2_24`): `NotificationReceived` with every property,
  `ReportShown/Clicked/Closed`, `CloseRequested`; unhandled notifications go to the desktop
  notification service.
- `ScreenCaptureStarting` on the WebView and frames, with deferrals.
- Nested frames: `ICoreWebView2Frame7.FrameCreated` (the WebView's event reports only
  top-level iframes, as in Edge).
- Dedicated workers (`ICoreWebView2_29`, `Frame8`, `ICoreWebView2DedicatedWorker`): created
  events on the WebView, frames and workers, `ScriptUri`, `OriginalSourceFrameInfo`,
  `self.chrome.webview` messaging both ways, `Destroying`.
- Service and shared workers (`ICoreWebView2Profile9`): the managers, registrations
  (`ScopeUri`, `Origin`, `ActiveServiceWorker`, `ServiceWorkerActivated`, `Unregistering`),
  `GetServiceWorkerRegistrations(ForScope)`, service worker messaging with
  `AreWebViewScriptApisEnabledForServiceWorkers`, `SharedWorkerCreated`, `GetSharedWorkers`.
  The host follows workers through DevTools sessions (`Target.setAutoAttach` with
  `waitForDebuggerOnStart`, so `chrome.webview` is there before the worker's script).
- `EnvironmentOptions8.ScrollBarStyle` (Fluent overlay scroll bars).
- `CallDevToolsProtocolMethodForSession`, with events of the session.

Virtual host mappings also serve requests no page makes (service worker scripts, scripts
of workers started by workers): CEF sends those to no browser's handler, so the host
registers a scheme handler factory for each mapped host.

Still open from this SDK:

- `CompositionController5.DragStarting`: the browser draws into a real X11 child window
  and Chromium starts its own XDND drag, which cannot wait for the application.
- `ProcessFailedEventArgs4.CrashReport` is null, which the API documents for a failure that
  produced no report: the browser writes no crash dumps, so there is no report id an
  application could look up. Kept that way on purpose (no dump files on every crash).
- Service workers that start without a page in their scope get `chrome.webview` only once
  the host attaches, after their script started.

