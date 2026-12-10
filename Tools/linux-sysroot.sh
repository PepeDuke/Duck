#!/bin/sh
# Packs the files clang needs to build Linux programs on another system: the C
# library's headers and link files, the startup objects and libgcc, and the C++
# headers the Net runtime compiles against. Run it on the Linux the programs
# will run on (or an older one: a program built against an older glibc runs
# on newer ones), for example in WSL:
#
#   wsl sh Tools/linux-sysroot.sh build/linux-sysroot.tar.gz
#
# Needs gcc and g++ (for libgcc and the C++ headers) and libc6-dev. Symbolic
# links are stored as the files they point to, so the archive unpacks on
# Windows too. The CPU is the one this runs on.
set -eu
output=${1:-linux-sysroot.tar.gz}
case "$output" in /*) ;; *) output="$(pwd)/$output" ;; esac
triple=$(gcc -dumpmachine)
version=$(gcc -dumpversion | cut -d. -f1)

cd /
paths="usr/include usr/lib/gcc/$triple/$version"
for file in crt1.o Scrt1.o crti.o crtn.o \
            libc.so libc.so.6 libc_nonshared.a libm.so libm.so.6 libmvec.so.1 libmvec.a libm.a \
            libpthread.so.0 libpthread.a libdl.so.2 libdl.a librt.so.1 librt.a \
            libgcc_s.so.1; do
    # Both places: the C library's linker scripts name /lib, others /usr/lib.
    for directory in "usr/lib/$triple" "lib/$triple"; do
        [ -e "$directory/$file" ] && paths="$paths $directory/$file"
    done
done
# The dynamic loader, under the name programs ask for.
for loader in lib64/ld-linux-x86-64.so.2 lib/ld-linux-aarch64.so.1 "lib/$triple/ld-linux-x86-64.so.2" "lib/$triple/ld-linux-aarch64.so.1"; do
    [ -e "$loader" ] && paths="$paths $loader"
done

tar -czhf "$output" $paths
echo "$output: sysroot for $triple (glibc $(ldd --version | head -1 | awk '{print $NF}'), gcc $version)"
