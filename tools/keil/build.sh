#!/bin/sh
# Builds the µVision driver for Windows with MinGW-w64 (macOS: brew install mingw-w64)
# and packs it with the installer: dist/GdbEsp32-keil.zip
set -e
cd "$(dirname "$0")"

SOURCES="src/agdi.cc src/register_view.cc src/setup_dialog.cc src/debug_session.cc src/gdb_client.cc src/tcp_socket.cc src/mdns.cc src/driver_config.cc src/i18n.cc src/i18n_win.cc src/flm.cc src/flm_upload.cc src/http_client.cc src/json.cc src/keil_project.cc src/upload_algorithm.cc src/rtt_printf.cc"
CXXFLAGS="-std=c++17 -O2 -Wall -Wno-unknown-pragmas -Wno-multichar -Wno-write-strings -DWIN32_LEAN_AND_MEAN -DNOMINMAX -D_WIN32_WINNT=0x0601 -Isrc -isystem vendor/arm_agdi -isystem vendor/compat"
LDFLAGS="-shared -static -static-libgcc -static-libstdc++ -s -Wl,--enable-stdcall-fixup"
LIBS="-lws2_32 -liphlpapi -luser32 -lgdi32 -ladvapi32 -lcomdlg32"

build() {
    arch=$1
    prefix=$2
    out=build/$arch
    mkdir -p "$out"
    echo "== $arch"
    "$prefix-windres" -Isrc src/driver.rc -O coff -o "$out/driver.res.o"
    # shellcheck disable=SC2086
    "$prefix-g++" $CXXFLAGS $SOURCES "$out/driver.res.o" src/GdbEsp32.def $LDFLAGS $LIBS -o "$out/GdbEsp32.dll"

    # Only system DLLs may be needed on the PC
    imports=$("$prefix-objdump" -p "$out/GdbEsp32.dll" | sed -n 's/^[[:space:]]*DLL Name: //p' | tr 'A-Z' 'a-z' | sort -u)
    for dll in $imports; do
        case $dll in
            kernel32.dll|user32.dll|gdi32.dll|ws2_32.dll|iphlpapi.dll|msvcrt.dll|advapi32.dll|comdlg32.dll|api-ms-win-crt-*) ;;
            *) echo "unexpected import: $dll" >&2; exit 1 ;;
        esac
    done
    for name in EnumUvARM7 DllUv3Cap AG_Init AG_MemAcc AG_GoStep AG_BreakFunc AG_MemAccX; do
        "$prefix-objdump" -p "$out/GdbEsp32.dll" | grep -q "[[:space:]]$name\$" || { echo "missing export $name" >&2; exit 1; }
    done
    echo "imports: $(echo $imports)"
}

build x64 x86_64-w64-mingw32
build x86 i686-w64-mingw32

rm -rf build/package dist
mkdir -p build/package/x64 build/package/x86 dist
cp build/x64/GdbEsp32.dll build/package/x64/
cp build/x86/GdbEsp32.dll build/package/x86/
cp install.bat uninstall.bat install.ps1 build/package/
cp README.md build/package/README.md
(cd build/package && zip -qr ../../dist/GdbEsp32-keil.zip .)
echo "dist/GdbEsp32-keil.zip"
