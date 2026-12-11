#!/usr/bin/env bash
# Packages Mirdain Forward Link from a FORWARD_LINK_ONLY build as dist/<name>.tar.gz, with the Qt
# libraries and TLS plugins it loads, and on macOS any other non-system library (Homebrew's
# OpenSSL), so it runs without Qt installed:
#   <name>/bin/forward_link, bin/qt.conf   (points Qt at ../plugins)
#   <name>/lib/                            (Qt's libraries or frameworks; the rpath is ../lib)
#   <name>/plugins/tls/
# Usage: package.sh <build dir> <Qt prefix> <name> [files to add beside bin/, such as licenses]
set -euo pipefail
shopt -s nullglob
build=$1 qt=$2 name=$3
shift 3
stage="$build/package/$name"
rm -rf "$stage"
cmake --install "$build" --prefix "$stage" --component link
mkdir -p "$stage/lib" "$stage/plugins"
# Homebrew's Qt keeps its plugins under share/qt.
plugins="$qt/plugins"
[[ -d "$plugins" ]] || plugins="$qt/share/qt/plugins"
cp -R "$plugins/tls" "$stage/plugins/"
printf '[Paths]\nPrefix=..\nPlugins=plugins\n' > "$stage/bin/qt.conf"
if (($#)); then cp "$@" "$stage/"; fi

if [[ $(uname) == Linux ]]; then
    # ldd lists every library, transitively; Qt's own (ICU included) come from its prefix, and
    # their RUNPATH ($ORIGIN, and $ORIGIN/../../lib for plugins) finds them in lib/.
    for file in "$stage/bin/forward_link" "$stage"/plugins/tls/*.so; do ldd "$file"; done \
        | awk -v lib="$qt/lib/" 'index($3, lib) == 1 { print $3 }' | sort -u \
        | while read -r library; do cp -L "$library" "$stage/lib/"; done
else
    # Copies each framework and non-system library a file loads into lib/, and points the file
    # at @rpath, which the executable's @executable_path/../lib covers for everything it loads.
    # origins holds the directory each queued file was copied from (bash 3.2 has no maps).
    queue=("$stage/bin/forward_link" "$stage"/plugins/tls/*.dylib)
    origins=()
    for file in "${queue[@]}"; do origins+=("$qt/lib"); done
    while ((${#queue[@]})); do
        file=${queue[0]} origin=${origins[0]}
        queue=("${queue[@]:1}")
        origins=("${origins[@]:1}")
        changed=false
        while read -r dep; do
            case $dep in
                /usr/lib/* | /System/*) ;;
                # Qt's frameworks: @rpath/QtCore.framework/Versions/A/QtCore from Qt's own
                # installer, an absolute path from Homebrew's.
                *.framework/*)
                    source=${dep%%.framework/*}.framework
                    framework=$(basename "$source")
                    binary="$framework/${dep#"$source"/}"
                    [[ $dep == @rpath/* ]] && source="$qt/lib/$framework"
                    if [[ ! -e "$stage/lib/$framework" ]]; then
                        cp -R "$source" "$stage/lib/"
                        chmod -R u+w "$stage/lib/$framework"
                        install_name_tool -id "@rpath/$binary" "$stage/lib/$binary"
                        queue+=("$stage/lib/$binary")
                        origins+=("$(dirname "$source")")
                    fi
                    if [[ $dep != "@rpath/$binary" ]]; then
                        install_name_tool -change "$dep" "@rpath/$binary" "$file"
                        changed=true
                    fi ;;
                /*)
                    library=$(basename "$dep")
                    if [[ ! -e "$stage/lib/$library" ]]; then
                        cp "$dep" "$stage/lib/"
                        chmod u+w "$stage/lib/$library"
                        install_name_tool -id "@rpath/$library" "$stage/lib/$library"
                        queue+=("$stage/lib/$library")
                        origins+=("$(dirname "$dep")")
                    fi
                    install_name_tool -change "$dep" "@rpath/$library" "$file"
                    changed=true ;;
                # A library beside the one that loads it, as Homebrew's brotli loads libbrotlicommon.
                @rpath/*)
                    library=${dep#@rpath/}
                    if [[ ! -e "$stage/lib/$library" && -e "$origin/$library" ]]; then
                        cp "$origin/$library" "$stage/lib/"
                        chmod u+w "$stage/lib/$library"
                        queue+=("$stage/lib/$library")
                        origins+=("$origin")
                    fi ;;
            esac
        done < <(otool -L "$file" | tail -n +2 | awk '{ print $1 }')
        # Rewriting load commands breaks the signature, which Apple silicon requires.
        if $changed; then codesign --force --sign - "$file"; fi
    done
    # cmake --install rewrote the rpath, and copied libraries and frameworks got new IDs.
    codesign --force --sign - "$stage/bin/forward_link"
    for library in "$stage"/lib/*.dylib "$stage"/lib/*.framework; do codesign --force --sign - "$library"; done
fi

mkdir -p dist
tar -C "$build/package" -czf "dist/$name.tar.gz" "$name"
echo "dist/$name.tar.gz"
