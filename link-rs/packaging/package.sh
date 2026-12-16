#!/usr/bin/env bash
# Packages the Rust Mirdain Forward Link as dist/<name>.tar.gz, with the ffmpeg program it runs for
# RTSP cameras beside it (build-ffmpeg.sh), so it needs nothing installed but the system's C library:
#   <name>/bin/mirdain_link
#   <name>/bin/ffmpeg                  (its own process; Link looks for it beside itself)
#   <name>/THIRD-PARTY-LICENSES.txt    (the Rust crates Link is built from, by cargo-about)
#   <name>/FFmpeg-LICENSE, FFmpeg-SOURCE.txt, OpenSSL-LICENSE.txt
# Needs cargo-deny and cargo-about. Usage: package.sh <name>
set -euo pipefail
name=$1
crate=$(cd "$(dirname "$0")/.." && pwd)
repo=$(cd "$crate/.." && pwd)
work="$crate/target/package"
stage="$work/$name"

if [[ $(uname) == Darwin ]]; then
    # Link's macOS baseline (CMAKE_OSX_DEPLOYMENT_TARGET in CMakeLists.txt).
    export MACOSX_DEPLOYMENT_TARGET=12.0
fi
cd "$crate"
# Only permissively licensed crates go into Link.
cargo deny check licenses
cargo build --release --locked
"$crate/packaging/build-ffmpeg.sh" "$work/ffmpeg-build" "$work/ffmpeg"

rm -rf "$stage"
mkdir -p "$stage/bin"
cp target/release/mirdain_link "$work/ffmpeg/ffmpeg" "$stage/bin/"
cp "$work/ffmpeg/FFmpeg-LICENSE" "$work/ffmpeg/FFmpeg-SOURCE.txt" "$repo/packaging/OpenSSL-LICENSE.txt" "$stage/"
cargo about generate --locked packaging/about.hbs -o "$stage/THIRD-PARTY-LICENSES.txt"

mkdir -p "$repo/dist"
tar -C "$work" -czf "$repo/dist/$name.tar.gz" "$name"
echo "$repo/dist/$name.tar.gz"
