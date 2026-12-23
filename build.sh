#!/bin/sh
# Builds libdivecomputer with SCUBAzen's adapter, using the same sources,
# defines and flags as hook/build.dart. Run it from this folder.
#
#   sh build.sh [output file]
#
# Set CC to cross-compile, for example to an Android NDK clang.
# Set EXTRA_FLAGS for target-specific flags (see README.md).
set -eu
out=${1:-libdivecomputer.so}
revision=37e1d40462b03be7ef4309f4ed22493042d3f6a5
rm -rf ./build/source
mkdir -p ./build/source
tar -xzf upstream/libdivecomputer.tar.gz -C ./build/source
s=build/source

# The two headers that the library's own build normally generates.
sed -e 's/@DC_VERSION@/0.10.0-devel/' -e 's/@DC_VERSION_MAJOR@/0/' \
    -e 's/@DC_VERSION_MINOR@/10/' -e 's/@DC_VERSION_MICRO@/0/' \
    $s/include/libdivecomputer/version.h.in > $s/include/libdivecomputer/version.h
printf '#define DC_VERSION_REVISION "%s"\n' "$revision" > $s/src/revision.h

# The library's own source list, without its command-line tools.
files=$(sed '/BUILD_SHARED_LIBRARY/,$d' $s/contrib/android/Android.mk |
    grep -o 'src/[a-z0-9_]*\.c' | sed "s|^|$s/|")

# shellcheck disable=SC2086
${CC:-cc} -shared -fPIC -O3 -DNDEBUG -fstack-protector-strong -D_FORTIFY_SOURCE=2 \
    -DHAVE_VERSION_SUFFIX=1 -DHAVE_PTHREAD_H=1 -DHAVE_STRERROR_R=1 \
    -DHAVE_CLOCK_GETTIME=1 -DHAVE_LOCALTIME_R=1 -DHAVE_GMTIME_R=1 \
    -DHAVE_TIMEGM=1 -DHAVE_STRUCT_TM_TM_GMTOFF=1 \
    -I$s/include src/ble_session.c $files ${EXTRA_FLAGS:-} -lm -o "$out"
echo "built $out"
