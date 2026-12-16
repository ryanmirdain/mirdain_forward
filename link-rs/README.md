# Mirdain Forward Link (Rust)

`mirdain_link`, a Rust rewrite of `forward_link` (the C++/Qt Link in `src/link/`), built only from permissively
licensed crates. It is meant to replace the C++ binary without changes to Forward's `src/main.cpp`:
the CLI and the status socket protocol are the same.

```bash
cargo build --release              # target/release/mirdain_link
cargo deny check licenses          # MIT, Apache-2.0, BSD, ISC, Zlib, Unicode and similar only
```

## Install on Linux

```bash
curl -fsSL https://mirdainsystems.com/link/install.sh | bash
```

`packaging/install.sh` (which `/link/install.sh` on mirdainsystems.com redirects to) installs the
release in Link's feed for x86_64 or arm64 to
`~/.local/share/mirdain-forward-link`, links `/usr/local/bin/mirdain_link` to it and runs
`mirdain_link --install-service`. `mirdain_link --update` replaces that folder with the release in
`https://mirdainsystems.com/forward/updates/link-linux-<arch>.xml` when it's newer than Link's own
version, after checking its Ed25519 signature against the release key built in with
`FORWARD_UPDATE_PUBLIC_KEY_LINUX`. It stops the service for the swap and starts it again.
`mirdain_link --uninstall` removes the service, `/usr/local/bin/mirdain_link`, the installed folder
and the Link token in `link.json`, so installing again asks for a new code.

## RTSP cameras through FFmpeg

Bambu X1, H2 and X2 cameras and Prusa Buddy3D cameras stream RTSP. Link reads them by running
FFmpeg as a separate process (`src/printers/rtsp.rs`): FFmpeg is never linked into Link, which
only reads the JPEGs FFmpeg writes to its stdout, about one a second and at most 1280 wide.

Link runs the `ffmpeg` executable (`ffmpeg.exe` on Windows) found beside `mirdain_link`, else
`ffmpeg` on PATH. Without one, an RTSP camera shows "Couldn’t start FFmpeg…" as its error, and
the printer still connects.

## Packaging

```bash
packaging/package.sh mirdain_link-macos-arm64   # dist/mirdain_link-macos-arm64.tar.gz
```

The package script checks licenses with `cargo deny`, builds Link, and builds `ffmpeg` from
FFmpeg 9.0.2's pinned source with `packaging/build-ffmpeg.sh`. It needs `cargo-deny`,
`cargo-about` (`cargo install --locked cargo-about --features cli`), `pkg-config`, OpenSSL's
development files and, on x86, NASM. The tarball holds:

- `bin/mirdain_link` and `bin/ffmpeg`.
- `ffmpeg` is a minimal build: RTSP, H.264, HEVC, MJPEG, fps, scale and format. OpenSSL is linked
  in statically, so it needs only the system's libraries.
- `THIRD-PARTY-LICENSES.txt`: the Rust crates' notices, from `cargo about`.
- `FFmpeg-LICENSE` (LGPL-3.0), `FFmpeg-SOURCE.txt` (the source URL, hash and configure line) and
  `OpenSSL-LICENSE.txt`.

`.github/workflows/link-rs.yml` builds it for Linux x86_64 and arm64 (Ubuntu 22.04's glibc) and
for macOS arm64 and x86_64 (macOS 12+). It checks that both programs run and need nothing outside
the system, then uploads the tarballs.

Forward's app ships the same pair. Its CMake build makes the Rust Link with cargo and
`mirdain_link-THIRD-PARTY-LICENSES.txt` with cargo-about. It builds `ffmpeg` once with
`build-ffmpeg.sh` on macOS and Linux; on Windows, CI builds `ffmpeg.exe` in MSYS2 with Schannel for
TLS and passes `-DFORWARD_FFMPEG_DIR`. The app bundle has both programs in `Contents/MacOS` and the
notices in `Contents/Resources` and the DMG's Licenses folder. The Windows install folder holds them
beside `mirdain_forward.exe`. The app itself no longer links FFmpeg: only the C++ command line Link
(`FORWARD_LINK_ONLY`) still does.

Set `FORWARD_API_URL` at build time to change the default `--api-url`, as CMake's
`FORWARD_API_URL` does for the C++ build.

## What's ported

- **CLI:** `--api-url`, `--forward-login`, `--organization`, `--parent-pid` (Unix: exits when the
  parent changes, checked every 2 s), `--plain`, `--version`, and on Linux `--install-service`
  (writes and starts the `mirdain-forward-link` systemd unit through sudo), `--update` and
  `--uninstall`.
- **Status socket** (`LinkStatus.h`): it connects to `$TMPDIR/mirdain-forward-link`, or
  `\\.\pipe\mirdain-forward-link` on Windows, and retries every 3 s. It sends compact JSON lines:
  `printers`/`error` (the latest list is re-sent on connect), `task`, `notice` and
  `printers_changed`. Keys are sorted and whole numbers carry no fraction, as Qt writes them.
- **Sign-in:** Forward's refresh token from `printers.json`, read-only, refreshed through Cognito.
  Or Link's own device-code sign-in, kept in `link.json`, which is forgotten when revoked. Both
  files sit in Qt's AppDataLocation for "Mirdain Forward".
- **Service:** printer listing on start, on `printers:changed`, on reconnect and every 5 minutes.
  It checks the network every 30 s, reconnecting every printer when it changes, and keeps the
  organization socket alive with ping/pong.
- **Printer link:** the monitor first, then the `/api/v1/mirdain/ws` socket. It handles standby and
  leader, status updates, keepalive and pong checks, camera previews while someone views the
  printer, and blocking camera, pause, resume and cancel answers.
- **Task queue** (`MirdainPrinter`): claiming, download, plate files (`.gcode.3mf` via `zip`),
  sends with retries, the start timeout, printer error logging, and complete, failed or cancelled.
- **Live terminal console** (`LinkConsole`).
- **Every printer protocol** in `src/printers`, each sender and monitor:
  - Bambu (MQTT over TLS, FTPS, the P1/A1 camera, the RTSP camera, filament mapping)
  - PrusaLink, with Digest auth (plain G-code, as Mirdain's slicer outputs it)
  - Moonraker, OctoPrint, Duet, Repetier, Ultimaker and SimplyPrint
  - Elegoo SDCP, Creality, ESP3D, Snapmaker, MKS, Flashforge, Flashforge legacy and Qidi legacy
  - Dremel and Mirdain

## Behaviour gaps

- **TLS** uses rustls with `ring`, not aws-lc-rs, so OpenSSL-licensed code stays out. That allows
  ECDHE cipher suites only, so a printer that offers only RSA key exchange won't connect.
- **Timeouts** are total-request limits with the C++ values. Qt's reset on activity. Uploads still
  have none.
- **Error and log wording:** transport errors carry reqwest/tungstenite text instead of Qt's. Log
  lines are plain, without QDebug's quoting.
- **CLI errors:** an unknown option exits with code 2 (clap) instead of 1, and `--help` looks
  different.
- **Standby** drops the task queue as well as the monitor. The C++ kept a queue that pointed at the
  freed monitor.
- **Snapmaker and Ultimaker** touchscreen approvals are kept per printer address for the whole
  process.
- **Untested:** nothing has run against real printers or Mirdain. Forward's build and packaging
  still ship the C++ `forward_link`.
