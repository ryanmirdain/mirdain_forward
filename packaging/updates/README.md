# Signed Forward installer releases

Push a version tag such as `v1.1.0` after pushing the matching source commit to
main. **Release Forward** builds macOS arm64, macOS Intel, and Windows x64
installers, signs each finished package with Ed25519, and publishes it to a
public GitHub Release. There is no automatic XML generation, website commit,
or Aperture workflow dispatch.

The same release carries the Rust Link's Linux packages,
`mirdain_link-linux-x86_64.tar.gz` and `mirdain_link-linux-arm64.tar.gz`
(`link-rs.yml`), signed with the LINUX key. Link has its own version
(`link-rs/Cargo.toml`). `link-rs/packaging/install.sh` installs the package
in the same feed; `mirdain_link --update` reads
`https://mirdainsystems.com/forward/updates/link-linux-<arch>.xml`, made from
`link-linux.xml.in` with the `link-linux-*` entries of `signatures.json`, and
only installs a package signed with the LINUX key built into it.

## One-time signing configuration

Keep these secrets in Forward's GitHub Actions environment named `release`:

- `FORWARD_UPDATE_PRIVATE_KEY_MACOS`
- `FORWARD_UPDATE_PRIVATE_KEY_WINDOWS`
- `FORWARD_UPDATE_PRIVATE_KEY_LINUX`

Keep these public repository variables:

- `FORWARD_UPDATE_PUBLIC_KEY_MACOS`
- `FORWARD_UPDATE_PUBLIC_KEY_WINDOWS`
- `FORWARD_UPDATE_PUBLIC_KEY_LINUX`
- `FORWARD_UPDATE_FEED_MACOS_ARM64`: `https://mirdainsystems.com/forward/updates/macos-arm64.xml`
- `FORWARD_UPDATE_FEED_MACOS_X86_64`: `https://mirdainsystems.com/forward/updates/macos-x86_64.xml`
- `FORWARD_UPDATE_FEED_WINDOWS_X64`: `https://mirdainsystems.com/forward/updates/windows-x64.xml`

Feed URLs are embedded into the desktop apps so they can check the XML that
we maintain on the website. They do not give the release job access to Aperture.
`APERTURE_PUBLISH_TOKEN` is no longer used or required.

Existing configured keys need no changes. For a new installation of the release
system, create the `release` environment, authenticate GitHub CLI, then run:

```sh
python3 -m venv .release-venv
.release-venv/bin/python -m pip install -r tools/release-requirements.txt
.release-venv/bin/python tools/release_updates.py init-keys
.release-venv/bin/python tools/release_updates.py configure-github
```

On Windows use `.release-venv/Scripts/python.exe`. The operator-only `init-keys`
command creates separate key pairs under ignored `.release-keys/`; it only adds
missing ones and never overwrites existing files. Securely back up that directory. Private seeds
are base64-encoded raw 32-byte values and are created with mode 0600 on Unix.
`configure-github` uploads private values through stdin to environment secrets
and configures the public keys and feed URLs. It does not rotate keys.

## Windows code signing

Windows release builds are signed with Azure Artifact Signing (formerly Trusted
Signing) as Mirdain Systems once it is configured: every `.exe` and `.dll` in
the app, the setup installer, and its uninstaller. Until then releases are
built unsigned as before. Signing happens before the Ed25519 update signature,
so the signed bytes are the ones the update feed verifies.

1. Create an Artifact Signing account, complete organization identity
   validation, and create a **Public Trust** certificate profile
   (https://aka.ms/artifactsigning).
2. Create an app registration (service principal) with a client secret, and
   give it the **Artifact Signing Certificate Profile Signer** role on the
   certificate profile.
3. Add the secret `FORWARD_SIGNING_CLIENT_SECRET` to the `release` environment.
4. Add these repository variables:
   - `FORWARD_SIGNING_ENDPOINT`: the account's regional endpoint, such as
     `https://eus.codesigning.azure.net`; a mismatched region fails with 403
   - `FORWARD_SIGNING_ACCOUNT`: the account name; setting it turns signing on
   - `FORWARD_SIGNING_PROFILE`: the certificate profile name
   - `FORWARD_SIGNING_TENANT_ID` and `FORWARD_SIGNING_CLIENT_ID`: the app
     registration's tenant and client IDs

`packaging/windows/sign.ps1` does the signing and works locally too: set the
three `FORWARD_SIGNING_*` account variables, run `az login`, then pass it the
files. To sign a local installer, compile it with
`ISCC /DSign "/Sforward=pwsh -NoProfile -File $q<repo>\packaging\windows\sign.ps1$q $f" build\installer.iss`.

SmartScreen warnings fade as the certificate builds download reputation; signing
shows Mirdain Systems as the publisher immediately and is required for Smart
App Control.

## macOS code signing

macOS release builds are signed with the Developer ID Application certificate
of Mirdain Systems Inc. (team `NYDPRB5WDB`, expires 2027-12-26) once it is
configured: Sparkle's helpers, every bundled framework, dylib and plugin, then
the app, all with hardened runtime and a secure timestamp. Until then, and in
non-release builds, the app is signed ad-hoc. Signing happens before the DMG is
built and before the Ed25519 update signature.

1. Add the `.p12` and its password as `release` environment secrets, without
   either one passing through a file or shell history:
   ```sh
   base64 -i identity.p12 | gh secret set FORWARD_MACOS_CERTIFICATE_P12 --env release
   gh secret set FORWARD_MACOS_CERTIFICATE_PASSWORD --env release
   ```
2. Add the repository variable `FORWARD_MACOS_SIGNING_IDENTITY`:
   `Developer ID Application: Mirdain Systems Inc. (NYDPRB5WDB)`. Setting it
   turns signing on.

`packaging/macos/sign.sh` does the signing. Locally, with the certificate in
your login keychain, configure with
`-DFORWARD_CODESIGN_IDENTITY="Developer ID Application: Mirdain Systems Inc. (NYDPRB5WDB)"`
and every build signs the app.

### Notarization

Once signing is configured, release DMGs are also Developer ID signed,
notarized with Apple, and stapled, so a downloaded DMG opens with only the
ordinary "downloaded from the internet" prompt. A rejected submission fails the
release and prints Apple's log naming the offending file.

1. In App Store Connect, under **Users and Access > Integrations > Team Keys**,
   create a key with the **Developer** role and download its `.p8` (Apple offers
   the download only once).
2. Add it as a `release` environment secret:
   ```sh
   gh secret set FORWARD_NOTARY_KEY_P8 --env release < AuthKey_KEYID.p8
   ```
3. Add the repository variables `FORWARD_NOTARY_KEY_ID` (the key's ID) and
   `FORWARD_NOTARY_ISSUER_ID` (the issuer ID shown above the key list). Setting
   the key ID turns notarization on.

The ticket is stapled to the DMG. The app copied out of it is checked against
Apple's ticket online on first launch.

## Publish a version

1. Update `project(... VERSION ...)` in `CMakeLists.txt`.
2. Optionally write `packaging/updates/notes/VERSION.md` for the GitHub Release
   description. Otherwise GitHub generates release notes.
3. Commit and push main, then push its matching tag, such as `v1.1.0`.

Tags must have three numeric version components and match CMake's project
version. All component widths are accepted, including `v1.12.3`. The tag must
point to a commit contained in main. A normal main push only builds temporary
Actions artifacts; a version-tag push publishes the signed permanent downloads.
An existing tag can also be selected with **Actions > Release Forward > Run
workflow**. A retry from main uses the corrected workflow/tooling while retaining
the source commit identified by the original tag.

The workflow validates signing keys and build configuration, builds all three
platforms, verifies each artifact's source/version/public-key metadata, and signs
the final installers. It uploads everything to a draft GitHub Release and only
publishes the release after all uploads succeed. Published releases are never
replaced by this workflow; fix an already published build with a higher version.
Failed unpublished draft uploads may be retried.

## Permanent downloads and manual XML

The release contains:

- `mirdain_slicer-macos-arm64.dmg`
- `mirdain_slicer-macos-x86_64.dmg`
- `mirdain_slicer-windows-x64-setup.exe`
- `signatures.json`
- `SHA256SUMS`

For example, the Apple Silicon v1.1.0 installer has this permanent versioned URL:

```text
https://github.com/ryanmirdain/mirdain_forward/releases/download/v1.1.0/mirdain_slicer-macos-arm64.dmg
```

`signatures.json` records the tag, version, source commit, and each installer's
`url`, `length`, `edSignature`, `sha256`, platform, and `minimumSystemVersion`.
The signatures are detached Ed25519 signatures over the exact installer bytes.
Use those values when we manually write the website XML:

| JSON field | XML field |
| --- | --- |
| top-level `version` | enclosure `sparkle:version` and `sparkle:shortVersionString` |
| package `url` | enclosure `url` |
| package `length` | enclosure `length` |
| package `edSignature` | enclosure `sparkle:edSignature` |
| package `os` | enclosure `sparkle:os` |
| package `minimumSystemVersion` | item `sparkle:minimumSystemVersion` |

Write the release notes into each XML item's description or link them to a
release-notes page. For Windows also use
`sparkle:installerArguments="/SILENT /SP- /NOICONS"`. Templates in this directory
are reference examples; replace all placeholders before publishing them.
The XMLs live under `public/forward/updates/` on Aperture's deployed `main`
branch. Update and deploy that site separately after
the installers are published. Until the XML is updated, clients continue seeing
the previous release. No cross-repository credentials are involved in releasing
Forward anymore.

## Platform signing and compatibility

This pipeline signs update packages for Sparkle/WinSparkle verification. macOS
builds get Developer ID signatures and notarization once configured (see macOS
code signing). Windows builds get Authenticode signatures once
Artifact Signing is configured (see Windows code signing). Update-package signatures do not remove
OS publisher warnings. OS signing happens before packaging and Ed25519 signing;
never change installer bytes after calculating an update signature.

Release installers target macOS 12.0 and Windows 10.0.17763. Keep the deployment
targets, installer minimum, and `PLATFORMS` in `tools/release_updates.py` aligned
when requirements change. Existing clients need one manual installation of an
updater-enabled release. Windows portable ZIPs remain regular CI artifacts,
not published updater payloads; use the setup installer for updates.
