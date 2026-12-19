# Third-party notices

WebView2-Linux is licensed under the GNU Lesser General Public License 2.1 or later (see
[LICENSE](LICENSE)). It uses the following components under their own licenses.

## WebView2 SDK interface definition

`loader/webview2.idl` is the interface definition from Microsoft's WebView2 SDK, used to
generate the COM interfaces the loader implements. It is distributed under the BSD-style
license in [loader/webview2.idl.LICENSE](loader/webview2.idl.LICENSE).
Copyright (C) Microsoft Corporation.

The test applications are compiled against the WebView2 SDK, which `scripts/fetch-sdk.sh`
downloads from NuGet; the SDK is not part of this repository.

## Chromium Embedded Framework and Chromium

`wv2host` links the Chromium Embedded Framework (CEF), and the release archives include the
CEF binary distribution's run-time files (`libcef.so` and its resources). CEF is distributed
under the BSD 3-clause license, included in the release archives as
`lib/wine-webview2/LICENSE.CEF.txt`. Copyright (c) 2008-2020 Marshall A. Greenblatt and
Google Inc.

CEF contains Chromium and the third-party components Chromium uses, under their own
licenses. Their notices are part of the CEF distribution; a running browser shows them at
`chrome://credits`.

## Wine

The files in `wine-patches/` are changes to Wine and are licensed like Wine, under the GNU
Lesser General Public License 2.1 or later. The release runtime archive contains Wine,
built from the Wine source at <https://gitlab.winehq.org/wine/wine> with these patches.
