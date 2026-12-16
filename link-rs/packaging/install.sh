#!/usr/bin/env bash
# Installs Mirdain Forward Link on Linux (x86_64 or arm64) and runs it as the systemd service
# mirdain-forward-link, as the user who runs this:
#   curl -fsSL https://mirdainsystems.com/link/install.sh | bash
# It installs the release in Link's feed, the one --update reads, to ~/.local/share/mirdain-forward-link,
# puts mirdain_link on the PATH, links this computer to an organization if it isn't yet, then starts
# the service.
# Update later with: mirdain_link --update
set -euo pipefail

# All in a function, so bash has read the whole script before anything reads the terminal.
main() {
    [[ $(uname -s) == Linux ]] || { echo "Mirdain Forward Link's installer is for Linux." >&2; exit 1; }
    [[ $EUID -ne 0 ]] || { echo "Run this as the user Link should run as, without sudo: it asks for sudo itself." >&2; exit 1; }
    case $(uname -m) in
        x86_64 | amd64) arch=x86_64 ;;
        aarch64 | arm64) arch=arm64 ;;
        *) echo "Mirdain Forward Link isn't built for $(uname -m)." >&2; exit 1 ;;
    esac

    # The same feed mirdain_link --update reads, so both install the same release.
    local feed="https://mirdainsystems.com/forward/updates/link-linux-$arch.xml"
    local folder="${XDG_DATA_HOME:-$HOME/.local/share}/mirdain-forward-link"
    local xml url length version
    # Not local: the EXIT trap runs after main has returned.
    work=$(mktemp -d)
    trap 'rm -rf "$work"' EXIT

    xml=$(curl -fsSL "$feed")
    url=$(sed -n 's/.* url="\([^"]*\)".*/\1/p' <<< "$xml")
    length=$(sed -n 's/.* length="\([^"]*\)".*/\1/p' <<< "$xml")
    version=$(sed -n 's/.* sparkle:version="\([^"]*\)".*/\1/p' <<< "$xml")
    echo "Downloading Mirdain Forward Link $version…"
    curl -fsSL -o "$work/link.tar.gz" "$url"
    [[ $(stat -c %s "$work/link.tar.gz") == "$length" ]] || { echo "The download is incomplete; nothing was installed." >&2; exit 1; }

    mkdir -p "$work/new" "$(dirname "$folder")"
    tar -xzf "$work/link.tar.gz" -C "$work/new" --strip-components=1
    # Replaced whole; a running service keeps its old files until --install-service restarts it.
    rm -rf "$folder"
    mv "$work/new" "$folder"

    echo "Putting mirdain_link on the PATH (/usr/local/bin) with sudo…"
    sudo ln -sf "$folder/bin/mirdain_link" /usr/local/bin/mirdain_link
    "$folder/bin/mirdain_link" --install-service
}

main "$@"
