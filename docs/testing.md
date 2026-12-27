# Testing

The tests in `tests/native/` are Windows programs written against the public WebView2 SDK.
They run under a Wine with WebView2-Linux installed and check its behaviour.

## What you need

- A Wine build with WebView2-Linux installed (a release runtime, or your own build).
- The MinGW C++ compiler (`x86_64-w64-mingw32-g++`, `i686-w64-mingw32-g++`) and
  `x86_64-w64-mingw32-dlltool`.
- An X display (`DISPLAY`), `xdotool`, Python 3 and Pillow (`python3-pil`).
- The WebView2 SDK, which the tests compile against:

```bash
scripts/fetch-sdk.sh 1.0.2478.35
scripts/fetch-sdk.sh 1.0.4402.50   # for the newer-interfaces test
```

## Running

```bash
WINE=/path/to/wine/bin/wine tests/native/run_all.sh
```

The tests open windows and click into them. To keep them off your desktop, run them on
a screen of their own, as CI does:

```bash
WINE=/path/to/wine/bin/wine tests/native/run_headless.sh
```

It runs the suite in a headless mutter (with Xwayland), on a new D-Bus session with a small
notification service (`tests/native/notify_service.py`), and passes
`--password-store=basic` to the browser: a new D-Bus session starts a desktop wallet that
nobody can unlock, and Chromium would wait on it before loading cookies. It also passes
`--use-fake-device-for-media-stream`: on a machine with no camera or microphone, such as a CI
runner, Chromium refuses media requests without asking for permission. Keys typed on a
headless screen are lost and its image cannot be read, so the input and resize test and the
rendering smoke test are skipped there (`WV2_HEADLESS`).
It needs mutter, Xwayland, `xdpyinfo`, `xdotool` and Python's `gi` and `PIL`.

It builds the tests, creates a test prefix (in `$WV2_TEST_TMP`, by default
`/tmp/wv2-tests`, or `WINEPREFIX` if set), and runs:

| Test | What it checks |
| --- | --- |
| rendering smoke test | A page renders into the application's window |
| input and resize test | Mouse, keyboard and resizing reach the page |
| API test | The core API: environment, controller, WebView, settings, navigation, scripts, messages, host objects, cookies |
| environment options and profile test | Environment options and profiles |
| permission request test | Permission requests from pages and frames |
| newer SDK interfaces test | Interfaces up to SDK 1.0.4402.50 |
| 32-bit tests | The API, options and permission tests as 32-bit programs |
| extended API test | Frames, downloads, printing, DevTools, resources, workers and more |
| behaviour test | Documented behaviour applications rely on: settings that take effect, navigation events, deferrals, resource filters, script results, dialogs, `Close()`, printing, local files |
| TLS certificate test | Certificate errors and certificate details |

All tests run, also after one that failed; the failed ones are named at the end. Logs and screenshots go to
`tests/native/artifacts/`, or the folder in `WV2_ARTIFACTS`.

`WV2_PARTS` runs only some of `screen api extended behavior scaling folders`. To save time, parts can run at
the same time (`behavior1`, `behavior2` and `behavior3` are shares of `behavior`), each with a `WINEPREFIX`, `WV2_TEST_TMP` and `WV2_ARTIFACTS` of its own; build the tests before
with `tests/native/build.sh`, and set `WV2_BUILT=1`.

## Comparing with Microsoft's WebView2

`tests/parity/` runs the same page scripts against WebView2-Linux and against a Microsoft
WebView2 runtime installed in a prefix, and compares the answers. See
[tests/parity/README.md](../tests/parity/README.md).

`tests/native/dotnet_tasks.cs` is a program to run by hand, for host objects of real .NET whose methods return a
`Task`; its first lines tell how. Run with .NET Framework 4.8 and .NET 10, and with the libraries of SDK 1.0.1938.49,
1.0.2478.35 and 1.0.4402.50.
