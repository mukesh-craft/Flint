#!/usr/bin/env bash
# Runs INSIDE the cill-linux-base container (see Dockerfile).
# Builds runtime objects + Rust flint_std + adapter + backend archive,
# then SwiftPM-builds the Swift frontend and runs its Xvfb self-test.
set -eu
set -o pipefail
cd /work
mkdir -p cill/platform/linux/build /tmp/cillobj
gcc -O2 -c runtime/runtime.c -o /tmp/cillobj/runtime.o
gcc -O2 -c runtime/flint_aegis.c -o /tmp/cillobj/flint_aegis.o
gcc -O2 -c runtime/flint_util.c -o /tmp/cillobj/flint_util.o
gcc -O2 -c runtime/flint_net.c -o /tmp/cillobj/flint_net.o
gcc -O2 $(pkg-config --cflags gtk4 webkitgtk-6.0 2>/dev/null || pkg-config --cflags gtk4 webkit2gtk-4.1) -c cill/platform/linux/adapter.c -o /tmp/cillobj/adapter.o
cargo build --release --manifest-path runtime/rust/Cargo.toml 2>&1 | tail -n 3
mkdir -p /tmp/flintstd && (cd /tmp/flintstd && ar x /work/runtime/rust/target/release/libflint_std.a)
for o in /tmp/flintstd/*.o; do objcopy --remove-section=.linker-options "$o" "$o.stripped" && mv "$o.stripped" "$o"; done
ar rcs cill/platform/linux/build/libcill_backend.a \
    cill/platform/linux/backend_linux.o \
    /tmp/cillobj/runtime.o /tmp/cillobj/flint_aegis.o \
    /tmp/cillobj/flint_util.o /tmp/cillobj/flint_net.o /tmp/cillobj/adapter.o \
    /tmp/flintstd/*.o
cp cill/platform/linux/adapter.h cill/platform/linux/swift/Sources/CillLinuxAdapter/adapter.h
# SwiftPM's autolink-extract cannot read the Rust objects built by the
# container's newer LLVM, so verify with direct swiftc (same sources;
# Package.swift remains the dev-machine path).
swiftc -O -c cill/platform/linux/swift/Sources/CillLinuxApp/main.swift \
    -Xcc -fmodule-map-file=cill/platform/linux/swift/Sources/CillLinuxAdapter/module.modulemap \
    -o /tmp/cill_linux_main.o 2>&1 | tail -n 5
gcc -O2 /tmp/cill_linux_main.o cill/platform/linux/build/libcill_backend.a \
    $(pkg-config --libs gtk4 webkitgtk-6.0) -lsqlite3 -lcurl -lpthread -lm -L/usr/lib/swift/linux -lswiftCore -lFoundation -lFoundationEssentials -lswiftDispatch -ldispatch \
    -o /tmp/cill_linux_swift_app 2>&1 | tail -n 10
echo ---XVFB_SWIFT_SELFTEST---
LD_LIBRARY_PATH=/usr/lib/swift/linux:${LD_LIBRARY_PATH:-} xvfb-run -a /tmp/cill_linux_swift_app --selftest; echo SWIFT_LINUX_SELFTEST_RC:$?
