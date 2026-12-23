#!/bin/sh
# Build the builtin webview2loader against a configured, built Wine tree, without
# changing that tree: the DLL and its Unix library go to OUT.
#
#   build.sh WINE_SRC WINE_BUILD OUT
#
# WINE_SRC    Wine source tree (headers)
# WINE_BUILD  its out-of-tree build directory, already built (tools, import libraries)
# OUT         output: OUT/x86_64-windows/webview2loader.dll, OUT/x86_64-unix/webview2loader.so,
#             and OUT/i386-windows/webview2loader.dll for 32-bit applications (WoW64), when the
#             Wine build has i386 and i686-w64-mingw32-gcc is installed
#
# The flags are those Wine's own makefile uses for a DLL with a Unix library.
set -eu
W=$(cd "$1" && pwd); B=$(cd "$2" && pwd); OUT=$3
S=$(cd "$(dirname "$0")" && pwd)
OBJ="$OUT/obj"
mkdir -p "$OBJ/pe" "$OBJ/pe32" "$OBJ/unix" "$OUT/x86_64-windows" "$OUT/x86_64-unix"
CCACHE=$(command -v ccache || true)

INC="-I$OBJ -I$S -I$S/../host -I$B/include -I$W/include"  # ../host: wv2ipc.h, shared with wv2host
PE_FLAGS="-D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD -Wall -fno-strict-aliasing -Wempty-body
 -Wignored-qualifiers -Winit-self -Wno-packed-not-aligned -Wshift-overflow=2 -Wtype-limits
 -Wunused-but-set-parameter -Wvla -Wwrite-strings -Wpointer-arith -Wlogical-op -ffunction-sections
 -Wno-misleading-indentation -Wformat-overflow -Wnonnull -mlong-double-64 -mcx16 -mcmodel=small
 -gdwarf-4 -Wdeclaration-after-statement -Wstrict-prototypes -Wabsolute-value -g -O2"
UNIX_FLAGS="-D__WINESRC__ -DWINE_UNIX_LIB -Wall -pipe -fcf-protection=none -fvisibility=hidden
 -fno-stack-protector -fno-strict-aliasing -Wdeclaration-after-statement -Wempty-body
 -Wignored-qualifiers -Winit-self -Wlogical-op -Wno-packed-not-aligned -Wpointer-arith
 -Wshift-overflow=2 -Wstrict-prototypes -Wtype-limits -Wunused-but-set-parameter -Wvla
 -Wwrite-strings -Wno-misleading-indentation -gdwarf-4 -fPIC -fasynchronous-unwind-tables -g -O2"

# interface header from the DLL's own IDL
"$B/tools/widl/widl" -o "$OBJ/webview2.h" -h --nostdinc $INC -I"$W/include/msvcrt" \
    -D_UCRT -D__WINESRC__ "$S/webview2.idl"

objs=
for c in "$S"/*.c; do
    name=$(basename "$c" .c)
    [ "$name" = unixlib ] && continue
    # shellcheck disable=SC2086
    $CCACHE x86_64-w64-mingw32-gcc -c -o "$OBJ/pe/$name.o" "$c" $INC -I"$W/include/msvcrt" $PE_FLAGS
    objs="$objs $OBJ/pe/$name.o"
done

L=x86_64-windows
# shellcheck disable=SC2086
"$B/tools/winegcc/winegcc" -o "$OUT/x86_64-windows/webview2loader.dll" --wine-objdir "$B" \
    --cc-cmd="$CCACHE x86_64-w64-mingw32-gcc" -b x86_64-w64-mingw32 -Wl,--wine-builtin -shared \
    "$S/webview2loader.spec" $objs \
    "$B/dlls/oleaut32/$L/liboleaut32.a" "$B/dlls/ole32/$L/libole32.a" "$B/dlls/shell32/$L/libshell32.a" \
    "$B/dlls/user32/$L/libuser32.a" "$B/dlls/shlwapi/$L/libshlwapi.a" "$B/dlls/advapi32/$L/libadvapi32.a" "$B/dlls/comdlg32/$L/libcomdlg32.a" "$B/libs/uuid/$L/libuuid.a" "$B/libs/winecrt0/$L/libwinecrt0.a" \
    "$B/libs/compiler-rt/$L/libcompiler-rt.a" "$B/dlls/ucrtbase/$L/libucrtbase.a" \
    "$B/dlls/kernel32/$L/libkernel32.a" "$B/dlls/ntdll/$L/libntdll.a"

# 32-bit PE, for applications running under WoW64; its Unix calls go to the same .so
if [ -d "$B/dlls/ntdll/i386-windows" ] && command -v i686-w64-mingw32-gcc >/dev/null; then
    PE32_FLAGS="-D_UCRT -D__WINESRC__ -D__WINE_PE_BUILD -Wall -fno-strict-aliasing -Wempty-body
 -Wignored-qualifiers -Winit-self -Wno-packed-not-aligned -Wshift-overflow=2 -Wtype-limits
 -Wunused-but-set-parameter -Wvla -Wwrite-strings -Wpointer-arith -Wlogical-op -ffunction-sections
 -Wno-misleading-indentation -fno-omit-frame-pointer -mpreferred-stack-boundary=2 -mlong-double-64
 -msse2 -gdwarf-4 -Wdeclaration-after-statement -Wstrict-prototypes -Wabsolute-value -g -O2"
    mkdir -p "$OUT/i386-windows"
    objs32=
    for c in "$S"/*.c; do
        name=$(basename "$c" .c)
        [ "$name" = unixlib ] && continue
        # shellcheck disable=SC2086
        $CCACHE i686-w64-mingw32-gcc -c -o "$OBJ/pe32/$name.o" "$c" $INC -I"$W/include/msvcrt" $PE32_FLAGS
        objs32="$objs32 $OBJ/pe32/$name.o"
    done
    L=i386-windows
    # shellcheck disable=SC2086
    "$B/tools/winegcc/winegcc" -o "$OUT/i386-windows/webview2loader.dll" --wine-objdir "$B" \
        --cc-cmd="$CCACHE i686-w64-mingw32-gcc" -b i686-w64-mingw32 -Wl,--wine-builtin -shared \
        -Wl,--disable-stdcall-fixup "$S/webview2loader.spec" $objs32 \
        "$B/dlls/oleaut32/$L/liboleaut32.a" "$B/dlls/ole32/$L/libole32.a" "$B/dlls/shell32/$L/libshell32.a" \
        "$B/dlls/user32/$L/libuser32.a" "$B/dlls/shlwapi/$L/libshlwapi.a" "$B/dlls/advapi32/$L/libadvapi32.a" "$B/dlls/comdlg32/$L/libcomdlg32.a" "$B/libs/uuid/$L/libuuid.a" "$B/libs/winecrt0/$L/libwinecrt0.a" \
        "$B/libs/compiler-rt/$L/libcompiler-rt.a" "$B/dlls/ucrtbase/$L/libucrtbase.a" \
        "$B/dlls/kernel32/$L/libkernel32.a" "$B/dlls/ntdll/$L/libntdll.a"
    echo "built $OUT/i386-windows/webview2loader.dll"
fi

# shellcheck disable=SC2086
$CCACHE gcc -m64 -c -o "$OBJ/unix/unixlib.o" "$S/unixlib.c" $INC $UNIX_FLAGS
gcc -m64 -o "$OUT/x86_64-unix/webview2loader.so" -shared -Wl,-Bsymbolic -Wl,-soname,webview2loader.so \
    -Wl,-z,defs "$OBJ/unix/unixlib.o" "$B/dlls/ntdll/ntdll.so"
echo "built $OUT/x86_64-windows/webview2loader.dll $OUT/x86_64-unix/webview2loader.so"
