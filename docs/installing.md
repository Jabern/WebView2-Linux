# Installing WebView2-Linux

WebView2-Linux runs on 64-bit x86 Linux with an X11 desktop or XWayland. It needs a Wine
with the patches in `wine-patches/` of this repository: without them the browser has no
window to draw into.

## The complete runtime

The archive `wine-12.0-rc1-webview2-linux-<version>-x86_64.tar.xz` is Wine 12.0-rc1 with the
patches applied and WebView2-Linux installed. It is relocatable: unpack it anywhere.

```bash
tar -xJf wine-12.0-rc1-webview2-linux-<version>-x86_64.tar.xz
export PATH="$PWD/wine-12.0-rc1-webview2-linux-<version>-x86_64/bin:$PATH"
WINEPREFIX=~/my-prefix wine YourApp.exe
```

Wine's run-time dependencies (X11, FreeType, Vulkan and so on) come from your
distribution, as for any Wine build. The browser needs the libraries Chromium needs, which
most desktop systems already have: GLib, NSS and NSPR, ATK and AT-SPI, D-Bus, CUPS, cairo,
Pango, libgbm, libxkbcommon, libudev, ALSA, expat, and the X11 libraries (libX11, libxcb,
Xcomposite, Xdamage, Xext, Xfixes, Xrandr). If the host can't start, `ldd` on
`lib/wine-webview2/libcef.so` shows what is missing.

## The add-on archive

The archive `webview2-linux-<version>-x86_64.tar.xz` holds only WebView2-Linux, for a Wine
you build yourself with the patches in `wine-patches/`. Its `install.sh` copies the files
into that Wine installation, the folder with `bin/wine` and `lib/wine`:

```bash
tar -xJf webview2-linux-<version>-x86_64.tar.xz
cd webview2-linux-<version>-x86_64
./install.sh /path/to/wine
```

To remove it:

```bash
./install.sh --uninstall /path/to/wine
```

It installs:

| File | What it is |
| --- | --- |
| `lib/wine/x86_64-windows/webview2loader.dll` | The loader, for 64-bit applications |
| `lib/wine/i386-windows/webview2loader.dll` | The loader, for 32-bit applications (WoW64) |
| `lib/wine/x86_64-unix/webview2loader.so` | The loader's Unix side, which starts the host |
| `lib/wine-webview2/` | `wv2host` and the CEF files it runs on |

## How applications pick it up

Applications load `WebView2Loader.dll`, and Wine uses its built-in `webview2loader.dll`
even when the application ships Microsoft's `WebView2Loader.dll` next to its executable.
No Edge WebView2 Runtime needs to be installed in the prefix.

To be explicit, or if an application or a launcher changed the DLL load order, set:

```bash
WINEDLLOVERRIDES="webview2loader=b"
```

To use Microsoft's loader and a Microsoft WebView2 runtime instead, for comparison, set
`webview2loader=n`.

## Files it writes

- The browser profile is in the user data folder the application chooses, in its
  `EBWebView` folder, as with Microsoft's WebView2. Applications that use the same folder at
  the same time have `EBWebView-2`, `EBWebView-3` and so on there.
- The HTTP cache of each profile is in `~/.cache/wine-webview2/` (or
  `$XDG_CACHE_HOME/wine-webview2/`), outside the Wine prefix. A cache whose profile was
  deleted is removed the next time the host starts.
