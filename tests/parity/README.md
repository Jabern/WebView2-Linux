# Compatibility tests against Microsoft's WebView2

These tests run the same page scripts with WebView2-Linux and with Microsoft's WebView2
runtime, both under Wine, and compare what the page sees. They check that pages and host
objects behave the same way with both.

## Files

- `probe.cpp`: a small WebView2 application. It adds a host object `app` and runs one
  JavaScript expression per line of a list, printing each result as `PROBE n result`;
  promises are awaited. The host object has the methods `Add(a, b)`, `Child()` (a new object),
  `Echo(x)`, `Fail()` (throws) and `Arr()` (a SAFEARRAY), and the properties `Name`
  (read/write), `Count` (read-only) and `Depth`.
- `hostobjects.txt`: host objects, through async and `sync` proxies.
- `webview.txt`: the `chrome.webview` object, messaging and the page environment.
- `probe.sh`: runs `probe.exe` on a list, with WebView2-Linux (`ours`) or Microsoft's
  runtime (`edge`).
- `cmp.py`: compares the two outputs line by line.

## Building

From this folder, after `scripts/fetch-sdk.sh` and `tests/native/build.sh` (which makes the
import library):

    x86_64-w64-mingw32-g++ -std=c++17 -O2 -static -municode \
        -I ../native/include -I ../../sdk/1.0.2478.35/build/native/include \
        -o probe.exe probe.cpp -L ../native/build -lWebView2Loader -lole32 -loleaut32 -luser32 -luuid

## Running

    PREFIX=~/wv2-prefix WINE_BIN=/path/to/wine/bin PROBE_EXE=$PWD/probe.exe ./probe.sh ours hostobjects

For the comparison run, `probe.sh edge` needs `SDK_LOADER` (the x64 `WebView2Loader.dll` from
the SDK) and `EDGE_DIR` (the Windows path of a WebView2 runtime folder in the prefix). Then:

    python3 cmp.py hostobjects.txt $TMPDIR/wv2-parity/probe-ours/hostobjects.out \
        $TMPDIR/wv2-parity/probe-edge/hostobjects.out

Microsoft's runtime under Wine isn't Windows: where its answer depends on Wine (an error
message text, for example), Windows may answer differently.
