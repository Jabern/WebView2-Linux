# WebView2-Linux

WebView2-Linux is an implementation of Microsoft Edge WebView2 for Windows applications
running under [Wine](https://www.winehq.org/) on Linux.

Windows applications that show web content through WebView2 (sign-in pages, help panes,
embedded web UIs, editors) get a native Chromium engine running on Linux. The Microsoft
Edge WebView2 Runtime is not needed and is not used.

It has two parts:

- **The loader**: Wine's own `WebView2Loader.dll`, a built-in Wine DLL. It implements the
  WebView2 COM API that applications call: environments, controllers, the WebView, settings,
  events, host objects, cookies, downloads, printing and the rest.
- **The host**: `wv2host`, a Linux program built on the
  [Chromium Embedded Framework](https://bitbucket.org/chromiumembedded/cef) (CEF). The loader
  starts it and talks to it over a Unix socket. It draws each WebView into an X window that
  Wine places inside the application's window, so pages render, scroll and take input
  natively.

## Status

- Built and tested on Wine 12.0-rc1 with the two patches in [`wine-patches/`](wine-patches).
- CEF 156 (Chromium 156).
- 64-bit and 32-bit (WoW64) Windows applications.
- The WebView2 API of the public SDK up to 1.0.4402.50: see [docs/api.md](docs/api.md).
- The test suite in [`tests/`](tests) passes: rendering, input, the API (64-bit and
  32-bit), environment options, permissions, the newer SDK interfaces, the extended API and
  TLS certificates.
- Some behaviour still differs from Microsoft's WebView2: see
  [docs/known-issues.md](docs/known-issues.md).

## Installing

Each [release](https://github.com/Jabern/WebView2-Linux/releases) has two archives:

| Archive | What it is |
| --- | --- |
| `wine-12.0-rc1-webview2-linux-<version>-x86_64.tar.xz` | Wine 12.0-rc1 with the patches and WebView2-Linux installed. Unpack it anywhere and use its `bin/wine`. |
| `webview2-linux-<version>-x86_64.tar.xz` | WebView2-Linux only, for a Wine you build yourself with the patches. |

```bash
tar -xJf wine-12.0-rc1-webview2-linux-<version>-x86_64.tar.xz
WINEPREFIX=~/my-prefix ./wine-12.0-rc1-webview2-linux-<version>-x86_64/bin/wine YourApp.exe
```

Applications pick it up with no configuration. See [docs/installing.md](docs/installing.md)
for the details, the add-on archive and how to remove it.

## Building

See [docs/building.md](docs/building.md). In short: build Wine with the patches in
`wine-patches/`, build the loader against that Wine build with `loader/build.sh`, and build
the host against a CEF binary distribution with `host/build.sh`. The
[CI workflow](.github/workflows/build.yml) does all of it.

## Documentation

- [Installing](docs/installing.md)
- [Building](docs/building.md)
- [Configuration and troubleshooting](docs/configuration.md)
- [How it works](docs/architecture.md)
- [API coverage](docs/api.md)
- [Known issues](docs/known-issues.md)
- [Testing](docs/testing.md)

## Repository layout

| Path | What it is |
| --- | --- |
| `loader/` | The Wine DLL `webview2loader.dll` and its Unix library, with `build.sh` |
| `host/` | `wv2host`, the CEF browser host, with `build.sh` |
| `wine-patches/` | The Wine patches WebView2-Linux needs, for Wine 12.0-rc1 |
| `scripts/` | `install.sh` (installs a release into a Wine) and `fetch-sdk.sh` (gets the WebView2 SDK for the tests) |
| `tests/` | Test applications and the scripts that run them |
| `docs/` | Documentation |

## License

WebView2-Linux is licensed under the GNU Lesser General Public License, version 2.1 or
later, like Wine: see [LICENSE](LICENSE). It includes and links third-party components under
their own licenses: see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

WebView2, Microsoft Edge and Windows are trademarks of Microsoft Corporation. This project
is not affiliated with or endorsed by Microsoft.
