# libssh2 1.11.1 — offline source provenance

- Official release: https://libssh2.org/download/libssh2-1.11.1.tar.gz
- Official fixed source tag: https://github.com/libssh2/libssh2/tree/libssh2-1.11.1
- Archive SHA256: `d9ec76cbe34db98eec3539fe2c899d26b0c837cb3eb466a56b0f109cabf658f7`
- License: BSD-3-Clause. The unchanged upstream `COPYING` is retained beside the
  archive as `libssh2-COPYING` and remains inside the archive.

The official archive is unchanged. CMake checks this exact SHA256 before
extracting into the build directory; configure/build never downloads sources.
It builds a static OpenSSL/zlib backend using the project's existing bundled
static dependencies and the main project's MSVC runtime selection.

SLink's separately maintained `src/ssh/libssh2_extensions.c` is compiled into
the same target with the matching private headers and generated configuration.
It adds a narrow final-destruction operation for already-abandoned sessions
without remote listeners and a stable-packet keepalive step which preserves
EAGAIN. It does not change the upstream public function implementations.

The extension was first checked against an independently built 1.11.1 in-memory
allocation matrix and a disposable, pinned, encrypted loopback SSH fixture.
Those bounded tests do not establish arbitrary rekey/listener/SFTP state safety.
Applications access only the opaque declarations in
`include/ssh/libssh2_extensions.h`, never the private struct layout.

The previous `3rd/lib/libssh2.lib` is retained as an unused file for now. Main
targets link the new source-built target, not both implementations. There is
no added runtime DLL, dependency download, version bump or publication step.
