# Configuration and troubleshooting

WebView2-Linux needs no configuration. These environment variables change its behaviour or
help find problems.

| Variable | Read by | What it does |
| --- | --- | --- |
| `WINEDLLOVERRIDES=webview2loader=b` | Wine | Makes sure Wine uses the built-in loader. Use `webview2loader=n` to use Microsoft's loader instead. |
| `WINE_WEBVIEW2_HOST=/path/to/wv2host` | the loader | Runs this host instead of `lib/wine-webview2/wv2host` next to Wine's `lib/wine`. |
| `WEBVIEW2_DEFAULT_BACKGROUND_COLOR` | the loader | The default background colour of new WebViews, as in Microsoft's WebView2 (`AARRGGBB` in hex, for example `00FFFFFF` for transparent). |
| `WINE_WEBVIEW2_AWAIT_TASKS=1` | the loader | Pages get the results of .NET methods that return a `Task` also with an old .NET library, which may end the application when one fails: see [known issues](known-issues.md). `0` turns it off for all. |
| `WV2HOST_LOG=/path/to/file` | the host | Logs the requests and events between the loader and the host, and Chromium's own log next to it. |
| `WV2HOST_LOG_TIMES=1` | the host | Adds times to `WV2HOST_LOG`. |
| `WV2HOST_DEBUG_PORT=9222` | the host | Turns on Chromium's remote debugging on that port: open `http://localhost:9222` in a Chromium-based browser to inspect the pages. |
| `XDG_CACHE_HOME` | the host | The HTTP caches go to `$XDG_CACHE_HOME/wine-webview2/` instead of `~/.cache/wine-webview2/`. |

## Troubleshooting

**The WebView stays empty.** Check that the host starts: run the application with
`WV2HOST_LOG=/tmp/wv2host.log` and read the log. If it has no lines, the loader did not find
the host or the host could not start: check that `lib/wine-webview2/wv2host` is there and
executable, and run `ldd lib/wine-webview2/libcef.so | grep 'not found'` for missing system
libraries.

**The page draws in the wrong place or over other windows.** WebView2-Linux needs Wine built
with the patches in `wine-patches/`. Without them the browser has no child window of its own.

**The application still uses Microsoft's WebView2.** Set
`WINEDLLOVERRIDES=webview2loader=b`, and check with `WINEDEBUG=+loaddll` that
`WebView2Loader.dll` is reported as `builtin`.

**Wayland.** The browser draws into X windows, so under Wayland it runs through XWayland,
like Wine's X11 driver.

**Sandbox.** The host runs Chromium without its sandbox, as Wine runs the application itself
without one: pages run with the rights of the user running Wine. Only load content you would
open in the application on Windows.
