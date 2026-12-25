# libdivecomputer source for the SCUBAzen app

The [SCUBAzen](https://scubazenapp.com) dive log for iOS and Android downloads dives over Bluetooth with [libdivecomputer](https://www.libdivecomputer.org/), a library by Jef Driesen and contributors. This repository holds the source code of the library as the app ships it.

| App version | libdivecomputer commit | Changes to libdivecomputer |
| --- | --- | --- |
| 2.1.1 | [`37e1d40`](https://github.com/libdivecomputer/libdivecomputer/tree/37e1d40462b03be7ef4309f4ed22493042d3f6a5) (December 17, 2026) | none |
| 2.1.0 | [`37e1d40`](https://github.com/libdivecomputer/libdivecomputer/tree/37e1d40462b03be7ef4309f4ed22493042d3f6a5) (December 17, 2026) | none |

Each app version has a matching tag here.

## What is in here

| File | Purpose |
| --- | --- |
| `upstream/libdivecomputer.tar.gz` | The complete libdivecomputer source at the commit above, made with `git archive`. SHA-256: `b56509ce62db1e07b4e210bde6accef4a31069f32a1d55bbb6adf70df0d15280` |
| `src/ble_session.c` | SCUBAzen's adapter. It passes Bluetooth packets between the phone and the library's drivers, and it is compiled into the same library file. |
| `hook/build.dart`, `pubspec.yaml` | The build script the app uses. |
| `build.sh` | A shell version of the same build, for use without Flutter. |
| `COPYING` | The GNU Lesser General Public License, version 2.1. |

The build generates two headers, `version.h` and `revision.h`, which libdivecomputer's own build also generates. The rest of the SCUBAzen app is a separate, closed-source program that calls this library, and its source is not here.

## Build it

You need a C compiler, `tar` and a Unix shell.

```sh
# Linux
EXTRA_FLAGS=-DHAVE_LINUX_SERIAL_H=1 sh build.sh libdivecomputer.so

# Android arm64, with the Android NDK's clang
CC=aarch64-linux-android24-clang EXTRA_FLAGS=-Wl,-z,max-page-size=16384 \
  sh build.sh libdivecomputer.so

# iOS arm64, on a Mac with Xcode
CC="xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=15.0" \
  EXTRA_FLAGS=-Wl,-install_name,@rpath/divecomputer.framework/divecomputer \
  sh build.sh divecomputer
```

The Linux builds of 2.1.0 and 2.1.1 were tested with GCC and Clang. The app itself is built with `hook/build.dart`.

## Use a modified version in the app

The app loads the library at run time from its own file:

- **Android:** `lib/<abi>/libdivecomputer.so` in the APK
- **iOS:** `Frameworks/divecomputer.framework/divecomputer` in the app bundle

To use your own build, keep the exported `dc_*` and `sz_ble_*` functions compatible, replace that file and sign the app again with your own key or certificate. Apple and Google sign the copies they distribute, so you can't swap the file inside an app installed from a store.

## License

libdivecomputer is free software under the GNU Lesser General Public License, version 2.1 or (at your option) any later version. SCUBAzen's adapter and build scripts are released under the same license. The software comes with no warranty. See `COPYING`.

libdivecomputer is copyright Jef Driesen, Linus Torvalds, John Van Ostrand, Anton Lundin, Ryan Gardner, David Carron, Jan Matoušek and Janice McLaughlin. Each source file names its own copyright holders. `src/aes.c` and `src/aes.h` in the archive are in the public domain. The adapter is copyright 2026 SCUBAzen, LLC.

## Fixes and questions

SCUBAzen sends fixes to libdivecomputer itself back to [the main project](https://github.com/libdivecomputer/libdivecomputer), which is also the place to report driver bugs. For questions about this repository, write to info@scubazenapp.com.
