import 'dart:io';

import 'package:code_assets/code_assets.dart';
import 'package:crypto/crypto.dart';
import 'package:hooks/hooks.dart';
import 'package:native_toolchain_c/native_toolchain_c.dart';

const revision = '37e1d40462b03be7ef4309f4ed22493042d3f6a5';
// sha256 of upstream/libdivecomputer.tar.gz, the git archive of [revision].
// A different archive must fail the build, not ship.
const archiveDigest =
    'b56509ce62db1e07b4e210bde6accef4a31069f32a1d55bbb6adf70df0d15280';

void main(List<String> args) async {
  await build(args, (input, output) async {
    if (!input.config.buildCodeAssets) return;

    final archive = input.packageRoot.resolve(
      'upstream/libdivecomputer.tar.gz',
    );
    output.dependencies.add(archive);
    final digest = sha256.convert(await File.fromUri(archive).readAsBytes());
    if (digest.toString() != archiveDigest) {
      throw StateError('libdivecomputer archive does not match $revision');
    }
    final source = input.outputDirectory.resolve('source-$revision/');
    await Directory.fromUri(source).create(recursive: true);
    final result = await Process.run('tar', [
      '-xzf',
      archive.toFilePath(),
      '-C',
      source.toFilePath(),
    ]);
    if (result.exitCode != 0) {
      throw ProcessException(
        'tar',
        [],
        result.stderr.toString(),
        result.exitCode,
      );
    }

    // Upstream contrib/README requires these two generated headers.
    final version = source.resolve('include/libdivecomputer/version.h');
    final inputHeader = File.fromUri(
      source.resolve('include/libdivecomputer/version.h.in'),
    );
    final template = await inputHeader.readAsString();
    final header = await File.fromUri(version).writeAsString(
      template
          .replaceAll('@DC_VERSION@', '0.10.0-devel')
          .replaceAll('@DC_VERSION_MAJOR@', '0')
          .replaceAll('@DC_VERSION_MINOR@', '10')
          .replaceAll('@DC_VERSION_MICRO@', '0'),
    );
    // CBuilder tracks include files as inputs. Preserve the template timestamp
    // so generating this header does not invalidate the running build.
    await header.setLastModified(await inputHeader.lastModified());
    await File.fromUri(source.resolve('src/revision.h'))
        .writeAsString('#define DC_VERSION_REVISION "$revision"\n');

    // Reuse the upstream POSIX library source list, excluding its CLI.
    final makefile = await File.fromUri(
      source.resolve('contrib/android/Android.mk'),
    ).readAsString();
    final library = makefile.split(r'include $(BUILD_SHARED_LIBRARY)').first;
    final files = RegExp(r'src/[a-z0-9_]+\.c\b').allMatches(library);
    final android = input.config.code.targetOS == OS.android;
    await CBuilder.library(
      name: 'divecomputer',
      assetName: 'catalog.dart',
      linkModePreference: LinkModePreference.dynamic,
      sources: [
        'src/ble_session.c',
        for (final file in files) source.resolve(file[0]!).toFilePath(),
      ],
      includes: [source.resolve('include/').toFilePath()],
      defines: {
        for (final feature in [
          'VERSION_SUFFIX',
          'PTHREAD_H',
          'STRERROR_R',
          'CLOCK_GETTIME',
          'LOCALTIME_R',
          'GMTIME_R',
          'TIMEGM',
          'STRUCT_TM_TM_GMTOFF',
        ])
          'HAVE_$feature': '1',
        // The drivers parse bytes from whatever answers to the right name.
        '_FORTIFY_SOURCE': '2',
      },
      flags: [
        '-fstack-protector-strong',
        if (android) '-Wl,-z,max-page-size=16384',
      ],
      libraries: [if (android) 'm'],
    ).run(input: input, output: output);
  });
}
