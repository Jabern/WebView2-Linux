#!/usr/bin/env python3
"""Audit the interfaces of a public WebView2 SDK against the native loader.

    audit_sdk.py [VERSION]    1.0.4402.50 if none is given; fetch-sdk.sh gets it

Checks that every SDK interface implemented by the runtime has a matching
loader vtable (directly or via a derived interface) with all declared methods,
then reports SDK methods not referenced by the native test sources.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
SDK_HEADER = ROOT / "sdk" / (sys.argv[1] if len(sys.argv) > 1 else "1.0.4402.50") / "build/native/include/WebView2.h"
LOADER_DIR = ROOT / "loader"
TESTS_DIR = ROOT / "tests/native"
CALLER_OWNED = {
    "ICoreWebView2EnvironmentOptions",
    "ICoreWebView2EnvironmentOptions2",
    "ICoreWebView2EnvironmentOptions3",
    "ICoreWebView2EnvironmentOptions4",
    "ICoreWebView2EnvironmentOptions5",
    "ICoreWebView2EnvironmentOptions6",
    "ICoreWebView2EnvironmentOptions7",
    "ICoreWebView2EnvironmentOptions8",
    "ICoreWebView2CustomSchemeRegistration",
}

# docs/api.md says why
NOT_SUPPORTED = {
    "ICoreWebView2CrashReport",
    "ICoreWebView2DragStartingEventArgs",
}

def parse_sdk():
    text = SDK_HEADER.read_text(errors="ignore").replace("\r\n", "\n")
    interfaces = {}
    children = {}
    pat = r'MIDL_INTERFACE\("([^"]+)"\)\s*(ICoreWebView2\w+)\s*:\s*public\s+([^\n{]+)\n\s*\{'
    for m in re.finditer(pat, text):
        iid, name, base = m.group(1), m.group(2), m.group(3).strip()
        start = m.end()
        endm = re.search(r"\n\s{0,8}\};", text[start:])
        body = text[start:start + endm.start()] if endm else ""
        methods = re.findall(r"STDMETHODCALLTYPE\s+(\w+)\s*\(", body)
        interfaces[name] = {"iid": iid, "base": base, "methods": methods}
        children.setdefault(base, []).append(name)
    return interfaces, children

def parse_loader():
    loader = {}
    for path in LOADER_DIR.glob("*_vtbl.h"):
        text = path.read_text(errors="ignore")
        m = re.search(r"static const (ICoreWebView2\w+)Vtbl \w+ =\s*\{(.*?)\n\};", text, re.S)
        if not m:
            continue
        name = m.group(1)
        entries = []
        for line in m.group(2).splitlines():
            entry = line.strip().rstrip(",")
            if not entry or entry.startswith(("/*", "//")):
                continue
            entries.append(entry)
        loader[name] = entries
    return loader

def parse_holders():
    """Interfaces that one object with a single value or a list stands for, without a table of their own"""
    text = "\n".join(p.read_text(errors="ignore") for p in LOADER_DIR.glob("*.c"))
    return set(re.findall(r"(?:holder_create|raise_with)\([^;]*?&IID_(ICoreWebView2\w+)", text, re.S))

def main():
    interfaces, children = parse_sdk()
    loader = parse_loader()
    holders = parse_holders()

    def descendants(name):
        out = []
        for child in children.get(name, []):
            out.append(child)
            out.extend(descendants(child))
        return out

    def has_method(vtbl, method):
        return any(e == method or e.endswith("_" + method) for e in loader.get(vtbl, []))

    failures = []
    for name, entries in loader.items():
        if name not in interfaces:
            failures.append(f"{name}: loader vtable has no matching SDK interface")
            continue
        expected = set(interfaces[name]["methods"])
        base = interfaces[name]["base"]
        while base in interfaces:
            expected.update(interfaces[base]["methods"])
            base = interfaces[base]["base"]
        missing = sorted(m for m in expected if m not in ("QueryInterface", "AddRef", "Release")
                         and not has_method(name, m))
        if missing:
            failures.append(f"{name}: missing loader vtable methods {missing}")

    for name, info in interfaces.items():
        if name in loader or name in CALLER_OWNED or name in NOT_SUPPORTED or name in holders:
            continue
        if name.endswith("EventHandler") or name.endswith("CompletedHandler"):
            continue
        desc_vtbls = [d for d in descendants(name) if d in loader]
        missing = []
        for method in info["methods"]:
            if method in ("QueryInterface", "AddRef", "Release"):
                continue
            if not any(has_method(d, method) for d in desc_vtbls):
                missing.append(method)
        if missing:
            failures.append(f"{name}: no vtable implementation for methods {sorted(missing)}")

    tests = "\n".join(p.read_text(errors="ignore") for p in TESTS_DIR.glob("*.cpp"))
    untested = []
    for name, info in interfaces.items():
        if name.endswith("EventHandler") or name.endswith("CompletedHandler") or name in CALLER_OWNED | NOT_SUPPORTED:
            continue
        missing = []
        for method in info["methods"]:
            if method in ("QueryInterface", "AddRef", "Release"):
                continue
            if not re.search(r"(?<![A-Za-z0-9_])" + re.escape(method) + r"(?![A-Za-z0-9_])", tests):
                missing.append(method)
        if missing:
            untested.append((name, sorted(set(missing))))

    print(f"SDK interfaces: {len(interfaces)}")
    print(f"Loader vtable interfaces: {len(loader)}")
    print(f"Caller-owned option interfaces excluded: {len(CALLER_OWNED)}")
    print(f"Implemented by a shared object: {len([n for n in holders if n in interfaces])}")
    print(f"Not supported: {', '.join(sorted(n for n in NOT_SUPPORTED if n in interfaces))}")
    print(f"Loader coverage failures: {len(failures)}")
    for line in failures:
        print("  FAIL", line)
    print(f"Interfaces with SDK methods not referenced by native tests: {len(untested)}")
    for name, methods in untested:
        print(f"  {name}: {', '.join(methods)}")
    return 1 if failures else 0

if __name__ == "__main__":
    sys.exit(main())
