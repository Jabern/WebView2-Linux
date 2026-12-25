# Building WebView2-Linux

The [CI workflow](../.github/workflows/build.yml) runs every step below on Ubuntu 24.04 and
is the reference for the exact packages and commands.

## What you need

- The Wine 12.0-rc1 source and Wine's build dependencies, including the MinGW
  cross-compilers for x86_64 and i686 (`x86_64-w64-mingw32-gcc`, `i686-w64-mingw32-gcc`
  and their `g++`).
- XDamage and XFixes development files (`libxdamage-dev`, `libxfixes-dev`): the patches use XDamage, the host both.
- XInput 2 headers (`libxi-dev`), for the host.
- A C++20 compiler (`g++`), CMake and the X11 development files, for the host.
- The CEF binary distribution for Linux 64-bit, version
  `156.0.14+g4fa4ab5+chromium-156.0.8078.48`, from
  <https://cef-builds.spotifycdn.com/index.html>. The minimal distribution is enough.

## 1. Wine with the patches

```bash
git clone --depth 1 --branch wine-12.0-rc1 https://gitlab.winehq.org/wine/wine.git wine-src
cd wine-src
git apply /path/to/WebView2-Linux/wine-patches/*.patch
cd ..
mkdir build-wine && cd build-wine
../wine-src/configure --prefix=/opt/wine-webview2 --enable-archs=i386,x86_64
make -j"$(nproc)"
cd ..
```

Check that `configure` found XDamage: `grep SONAME_LIBXDAMAGE build-wine/include/config.h`.

| Patch | What it does |
| --- | --- |
| `0001-winex11-compose-child-windows.patch` | Composes child windows, including other processes' child windows, into their top-level X window, so content drawn into an embedded window shows up and repaints. |
| `0002-winex11-native-child-windows.patch` | Gives child windows marked as native an X window of their own for the browser to draw into, keeps it hidden, clipped and out of the way of the mouse when its window or a parent is hidden, and keeps the Win32 focus when X focus moves into the browser. |

## 2. The loader

`loader/build.sh` builds the DLL and its Unix library against the configured, built Wine
tree, without changing that tree:

```bash
sh WebView2-Linux/loader/build.sh wine-src build-wine out/loader
```

It writes `out/loader/x86_64-windows/webview2loader.dll`,
`out/loader/x86_64-unix/webview2loader.so` and, when the Wine build includes i386,
`out/loader/i386-windows/webview2loader.dll`.

The loader can also be built inside the Wine tree: copy `loader/` to
`wine-src/dlls/webview2loader/`, add `dlls/webview2loader` to `configure.ac` with
`WINE_CONFIG_MAKEFILE(dlls/webview2loader)`, run `tools/make_makefiles` and `autoreconf`, and
build Wine as usual.

## 3. The host

Build CEF's C++ wrapper library once, then the host:

```bash
tar -xjf cef_binary_156.0.14+g4fa4ab5+chromium-156.0.8078.48_linux64_minimal.tar.bz2
mv cef_binary_156.0.14+g4fa4ab5+chromium-156.0.8078.48_linux64_minimal cef
cmake -S cef -B cef/build -DCMAKE_BUILD_TYPE=Release
make -C cef/build -j"$(nproc)" libcef_dll_wrapper
sh WebView2-Linux/host/build.sh "$PWD/cef" "$PWD/out/wv2host"
```

## 4. Installing into the Wine build

Install Wine (`make -C build-wine install`, or `DESTDIR=` for a staging folder), then put the
loader in its `lib/wine/` and the host with the CEF files in `lib/wine-webview2/`:

```bash
W=/opt/wine-webview2/lib
install -m644 out/loader/x86_64-windows/webview2loader.dll $W/wine/x86_64-windows/
install -m644 out/loader/i386-windows/webview2loader.dll $W/wine/i386-windows/
install -m644 out/loader/x86_64-unix/webview2loader.so $W/wine/x86_64-unix/
mkdir -p $W/wine-webview2
install -m755 out/wv2host $W/wine-webview2/
cp -a cef/Release/libcef.so cef/Release/libvk_swiftshader.so cef/Release/libvulkan.so.1 \
      cef/Release/v8_context_snapshot.bin cef/Release/vk_swiftshader_icd.json $W/wine-webview2/
cp -a cef/Resources/. $W/wine-webview2/
echo 156.0.8078.48 > $W/wine-webview2/version
```

The `version` file holds the Chromium version that applications see through
`GetAvailableCoreWebView2BrowserVersionString`.

## Regenerating the interface tables

`loader/webview2.idl` is the interface definition of the public WebView2 SDK.
`loader/*_vtbl.h` are generated from the header widl makes from it: after updating the IDL,
run `loader/gen_vtbls.sh path/to/webview2.h`, with the `webview2.h` from the loader's build
folder.
