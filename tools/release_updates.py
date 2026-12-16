"""Prepare Forward's Ed25519 keys and signed release metadata."""

import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import tarfile
import tomllib

ROOT = Path(__file__).resolve().parents[1]
REPOSITORY = "ryanmirdain/mirdain_forward"
FEED_BASE = "https://mirdainsystems.com/forward/updates"
PLATFORMS = {
    "macos-arm64": ("MACOS", "macos", "12.0", "mirdain_slicer-macos-arm64.dmg"),
    "macos-x86_64": ("MACOS", "macos", "12.0", "mirdain_slicer-macos-x86_64.dmg"),
    "windows-x64": ("WINDOWS", "windows-x64", "10.0.17763", "mirdain_slicer-windows-x64-setup.exe"),
}
KEY_PLATFORMS = ("MACOS", "WINDOWS", "LINUX")
# The Rust Link's Linux packages, from link-rs.yml: feed name -> release file. mirdain_link --update
# reads FEED_BASE/<feed>.xml and checks each package with the LINUX key built into it.
LINK_PACKAGES = {
    "link-linux-x86_64": "mirdain_link-linux-x86_64.tar.gz",
    "link-linux-arm64": "mirdain_link-linux-arm64.tar.gz",
}


def version_for_tag(tag):
    if not re.fullmatch(r"v\d+\.\d+\.\d+", tag):
        raise ValueError("Release tags must have the form v1.2.3")
    version = re.search(r"project\(mirdain_forward VERSION ([\d.]+)", (ROOT / "CMakeLists.txt").read_text())[1]
    if tag != f"v{version}":
        raise ValueError("The release tag must match CMakeLists.txt's project version")
    return version


def load_key(platform):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    name = f"FORWARD_UPDATE_PRIVATE_KEY_{platform}"
    encoded = os.environ.get(name, "").strip()
    if not encoded:
        raise ValueError(f"Missing release secret: {name}")
    # Keys are raw 32-byte Ed25519 seeds, base64 encoded; no key bytes are logged.
    key = Ed25519PrivateKey.from_private_bytes(base64.b64decode(encoded, validate=True))
    public_name = f"FORWARD_UPDATE_PUBLIC_KEY_{platform}"
    public = os.environ.get(public_name, "").strip()
    if not public or key.public_key().public_bytes_raw() != base64.b64decode(public, validate=True):
        raise ValueError(f"{name} does not match {public_name}")
    return key


def key_paths(directory, platform):
    return directory / f"{platform.lower()}-private.key", directory / f"{platform.lower()}-public.key"


def init_keys(args):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    # This command is only run by the operator, never automatically in CI.
    args.directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    for platform in KEY_PLATFORMS:
        private_path, public_path = key_paths(args.directory, platform)
        # Never replaces an existing release identity; only adds missing ones.
        if private_path.exists() or public_path.exists():
            print(f"Keeping the existing {platform} key")
            continue
        key = Ed25519PrivateKey.generate()
        with os.fdopen(os.open(private_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600), "w") as file:
            file.write(base64.b64encode(key.private_bytes_raw()).decode() + "\n")
        public_path.write_text(base64.b64encode(key.public_key().public_bytes_raw()).decode() + "\n")
        print(f"Created {private_path} and {public_path}; back up this directory securely.")


def configure_github(args):
    from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

    # gh reads each private value through stdin; it never appears in argv/stdout.
    for platform in KEY_PLATFORMS:
        private_path, public_path = key_paths(args.directory, platform)
        key = Ed25519PrivateKey.from_private_bytes(base64.b64decode(private_path.read_text().strip(), validate=True))
        public = public_path.read_text().strip()
        if key.public_key().public_bytes_raw() != base64.b64decode(public, validate=True):
            raise ValueError(f"Public/private key mismatch for {platform}")
        subprocess.run(["gh", "secret", "set", f"FORWARD_UPDATE_PRIVATE_KEY_{platform}",
                        "--repo", REPOSITORY, "--env", "release"], input=private_path.read_bytes(), check=True)
        subprocess.run(["gh", "variable", "set", f"FORWARD_UPDATE_PUBLIC_KEY_{platform}",
                        "--repo", REPOSITORY, "--body", public], check=True)
    for platform in PLATFORMS:
        subprocess.run(["gh", "variable", "set", f"FORWARD_UPDATE_FEED_{platform.upper().replace('-', '_')}",
                        "--repo", REPOSITORY, "--body", f"{FEED_BASE}/{platform}.xml"], check=True)
    print("Configured GitHub public variables and the release environment's private signing secrets.")


def preflight(args):
    version = version_for_tag(args.tag)
    for platform in KEY_PLATFORMS:
        load_key(platform)
    for platform in PLATFORMS:
        name = f"FORWARD_UPDATE_FEED_{platform.upper().replace('-', '_')}"
        if os.environ.get(name) != f"{FEED_BASE}/{platform}.xml":
            raise ValueError(f"Set {name} to {FEED_BASE}/{platform}.xml")
    print(f"Release configuration ready for {version}")


def build_metadata(args):
    version = version_for_tag(args.tag)
    platform, _, minimum, filename = PLATFORMS[args.platform]
    configuration = (args.build / "generated/UpdaterConfig.h").read_text()
    public = os.environ[f"FORWARD_UPDATE_PUBLIC_KEY_{platform}"].strip()
    feed = f"{FEED_BASE}/{args.platform}.xml"
    if "ForwardUpdatesConfigured = true" not in configuration or public not in configuration or feed not in configuration:
        raise ValueError("Release binary must be built with the expected feed and public key")
    args.output.write_text(json.dumps({"version": version, "platform": args.platform,
        "public_key": public, "feed": feed, "minimum_os": minimum, "filename": filename,
        "commit": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()}, indent=2) + "\n")


def sign(args):
    version = version_for_tag(args.tag)
    commit = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip()
    args.output.mkdir(parents=True, exist_ok=True)
    packages = []
    for platform, (key_platform, os_name, minimum, filename) in PLATFORMS.items():
        metadata = json.loads((args.assets / f"{platform}.json").read_text())
        expected = {"version": version, "platform": platform, "public_key": os.environ[f"FORWARD_UPDATE_PUBLIC_KEY_{key_platform}"].strip(),
                    "feed": f"{FEED_BASE}/{platform}.xml", "minimum_os": minimum, "filename": filename, "commit": commit}
        if metadata != expected:
            raise ValueError(f"Release build metadata mismatch for {platform}")
        key = load_key(key_platform)
        package = (args.assets / filename).read_bytes()
        signature = key.sign(package)
        key.public_key().verify(signature, package)
        packages.append({
            "platform": platform, "os": os_name, "filename": filename,
            "url": f"https://github.com/{REPOSITORY}/releases/download/{args.tag}/{filename}",
            "length": len(package), "sha256": hashlib.sha256(package).hexdigest(),
            "edSignature": base64.b64encode(signature).decode(),
            "minimumSystemVersion": minimum,
        })
    link_version = tomllib.loads((ROOT / "link-rs/Cargo.toml").read_text())["package"]["version"]
    key = load_key("LINUX")
    public = os.environ["FORWARD_UPDATE_PUBLIC_KEY_LINUX"].strip()
    for feed, filename in LINK_PACKAGES.items():
        path = args.assets / filename
        with tarfile.open(path) as archive:
            binary = archive.extractfile(f"{filename.removesuffix('.tar.gz')}/bin/mirdain_link").read()
        # mirdain_link --update only trusts packages signed with the key built into it.
        if public.encode() not in binary:
            raise ValueError(f"{filename} must be built with FORWARD_UPDATE_PUBLIC_KEY_LINUX")
        package = path.read_bytes()
        signature = key.sign(package)
        key.public_key().verify(signature, package)
        packages.append({
            "platform": feed, "os": "linux", "filename": filename, "version": link_version,
            "url": f"https://github.com/{REPOSITORY}/releases/download/{args.tag}/{filename}",
            "length": len(package), "sha256": hashlib.sha256(package).hexdigest(),
            "edSignature": base64.b64encode(signature).decode(),
        })
    (args.output / "signatures.json").write_text(json.dumps({
        "version": version, "tag": args.tag, "commit": commit, "packages": packages,
    }, indent=2) + "\n")
    (args.output / "SHA256SUMS").write_text("".join(f"{package['sha256']}  {package['filename']}\n" for package in packages))
    print(f"Signed Forward {version}'s installers and Link {link_version}'s Linux packages; signatures and sizes are in signatures.json")


def main():
    global ROOT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=ROOT,
                        help="Tagged source checkout (when release tooling is from a newer workflow commit)")
    commands = parser.add_subparsers(dest="command", required=True)
    for name in ("init-keys", "configure-github"):
        command = commands.add_parser(name)
        command.add_argument("--directory", type=Path, default=ROOT / ".release-keys")
        command.set_defaults(run=init_keys if name == "init-keys" else configure_github)
    command = commands.add_parser("preflight")
    command.add_argument("--tag", required=True)
    command.set_defaults(run=preflight)
    command = commands.add_parser("build-metadata")
    command.add_argument("--tag", required=True)
    command.add_argument("--platform", choices=PLATFORMS, required=True)
    command.add_argument("--build", type=Path, default=ROOT / "build")
    command.add_argument("--output", type=Path, required=True)
    command.set_defaults(run=build_metadata)
    command = commands.add_parser("sign")
    command.add_argument("--tag", required=True)
    command.add_argument("--assets", type=Path, required=True)
    command.add_argument("--output", type=Path, required=True)
    command.set_defaults(run=sign)
    args = parser.parse_args()
    ROOT = args.source.resolve()
    args.run(args)


if __name__ == "__main__":
    main()
