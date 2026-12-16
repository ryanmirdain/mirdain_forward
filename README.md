# Mirdain Forward

Licensed under the [GNU General Public License v3.0](LICENSE) (GPL-3.0-only).
Third-party components retain their respective licenses.

Minimal Qt C++ menu bar / system tray app beside Mirdain's web slicer. Its Link process connects
the organization's printers on this network to Mirdain and prints their task queue; models dropped
on a printer go to Gwaith, which slices them and queues the print; and the slicer reaches it on
**127.0.0.1:18744** to save plates to USB, find a Bambu printer's serial number, and check a
printer connection. It reaches ELEGOO, PrusaLink, Bambu LAN, Klipper (Moonraker), OctoPrint,
Flashforge LAN, Creality LAN, Duet (RepRapFirmware), Snapmaker 2.0, UltiMaker S-line, Dremel, ESP3D,
MKS Wi-Fi, legacy Flashforge, and legacy QIDI printers, Repetier-Server, and SimplyPrint's cloud.

On launch Forward opens its window: onboarding on first launch, the slicer after.
The menu starts with Open Slicer and the organization, followed by Gwaith Activity, Link, Check
for Updates, Preferences, and Quit. Only one Save to USB runs at a time; its progress shows as a
notification, and the tray tooltip keeps the last status.

## Onboarding and Forward's pages

`web/` is a React app (Vite, TypeScript) that CMake builds into a single
`index.html` (script and styles inlined) and embeds as the `:/web/index.html` Qt
resource; the build needs Node.js and npm. `src/app/SetupServer.cpp` serves it at
`http://127.0.0.1:18744/`, with Forward's fonts at `/fonts/`, and answers the
`/api/app/*` routes it calls. Those routes accept only Forward's own origin
(`127.0.0.1:18744` or `localhost:18744`, checked against `Host` and `Origin`).

On first launch the window shows onboarding:

1. **Preferences**: launch at sign-in, notifications, and automatic update
   checks. **Preferences…** in the menu reopens this page at `#/preferences`.
2. **Sign in**: Forward opens Cognito's hosted sign-in in the default browser
   (authorization code with PKCE, redirected to `http://localhost:18744/callback`),
   and the page polls `/api/app/state` until Forward has exchanged the code.
   `src/app/Account.cpp` keeps the refresh token in `printers.json` and calls the
   Mirdain API with it, so the pages never see a token and the API needs no CORS
   for localhost.
3. **Organization**: choosing one calls `SetupServer::switchOrganization`, which
   loads the organization's slicer printers that have a connection
   (`overrides.mirdain_connection`) and replaces the menu's printers with them.
   Forward refreshes them on each launch, and whenever Link hears from Mirdain that the
   organization's printers changed (`printers_changed` on Link's status socket).
   **Organization: …** in the menu changes it later.
Onboarding then opens the web slicer on its Add Printer tab (`?add_printer=1`), where printers
are added as organization printers. Forward has no Add Printer page of its own: the slicer's
Forward bridge `addPrinter` method opens the same slicer tab.
Forward's menu opens `#/organization` and `#/preferences`.

For hot reload, run Forward, then `npm run dev` in `web/` and open
`http://127.0.0.1:5174/`; Vite proxies `/api/app` and `/fonts` to Forward. Test
builds can point at another API with `-DFORWARD_API_URL=…`.

Automatic startup is registered only when you explicitly enable it. On macOS
13+, `src/platform/macos/StartupRegistration.mm` uses ServiceManagement's
[`SMAppService.mainAppService`](https://developer.apple.com/documentation/servicemanagement/smappservice/mainapp?language=objc)
to register the existing menu bar app, without a separate helper. If macOS needs
approval, Forward directs you to Login Items in System Settings. Earlier macOS
versions and Linux show the startup option as unavailable.

On Windows, `src/platform/windows/StartupRegistration.cpp` uses Qt's `QSettings` registry support
to store the quoted executable path as **Mirdain Forward** in
[`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`](https://learn.microsoft.com/en-us/windows/win32/setupapi/run-and-runonce-registry-keys).
It affects only the current user and requires no administrator access. Disabling
the option removes that value. Windows may delay startup after sign-in.

Move the macOS app or extract the complete Windows app folder to its permanent
location before enabling startup. After moving a registered Windows app, disable
and re-enable startup from the new location to update the path. Preferences also
offers **Open startup settings…**. The Windows checkbox indicates the Run entry
is registered; Windows Settings or Task Manager can disable it separately.
Forward never re-registers startup merely because it launches or its saved
preference is enabled, so OS-level changes are respected. Reopening Forward
while it is already running opens the slicer window: macOS sends the running app a
reopen event, and on other platforms the second instance posts `/show` to the running
one before exiting.

`AppPreferences` owns the preferences that the preferences page reads and saves. `StartupRegistration`
and `NotificationOverlay` provide platform-specific behavior behind shared class
interfaces. `AppConfig` reads and atomically writes sections of the existing
`printers.json`, preserving both printer settings and app preferences:

```json
{
  "printers": {},
  "preferences": {
    "onboarding_complete": true,
    "launch_at_sign_in": false,
    "notifications_enabled": false
  },
  "account": {
    "refresh_token": "…",
    "email": "maker@example.com",
    "organization": {"id": 1, "name": "Workshop"}
  }
}
```

The saved startup choice records the user's last selection; the preferences UI
reads current OS registration instead of automatically applying that choice.
Older files containing only `printers` remain readable.

## App updates

Forward integrates Sparkle 2.10.1 on macOS and WinSparkle 0.9.4 on Windows.
CMake downloads the pinned SDKs with SHA-256 verification and bundles the
framework/DLL. **Check for Updates…** uses the native updater UI. Preferences
offers **Automatically check for updates**, initially off.
Update preferences are stored by each native updater (NSUserDefaults on macOS,
WinSparkle's registry settings on Windows), so changes in native update dialogs
are reflected in Preferences. Forward does not duplicate them in `printers.json`.
The updater starts after setup finishes. Users choose when to install; Forward
does not enable unattended installation.

Configure both public release values at CMake configure time:

```sh
cmake -S . -B build \
  -DFORWARD_UPDATE_FEED_URL="https://downloads.example.com/forward/macos-arm64.xml" \
  -DFORWARD_UPDATE_PUBLIC_KEY="YOUR_BASE64_ED25519_PUBLIC_KEY"
```

Use a separate feed for each macOS architecture and for Windows x64. Feed URLs
must use HTTPS; a public verification key is required. With neither value set,
development builds still bundle the updater but disable update controls and do
not contact an update server. Supplying only one value fails configuration.
Linux builds show unavailable update controls.

macOS delays an updater-requested relaunch until the current transfer completes
and refuses new transfers while that installation is pending. On Windows, an
installation attempt during a transfer is declined with a message asking the user
to finish the transfer and install again. Once shutdown is reserved, new requests
are rejected before any download or print command. Checks and update downloads
can run during transfers. This guard concerns sending a plate; it does not wait
for a printer to finish printing after accepting a print request.

Windows updates require installation using the new per-user Inno Setup installer.
Portable ZIP copies do not enable updating, since an installer would otherwise
create a different installation instead of replacing the running copy. The
installer records its directory in HKCU and preserves the user's app data.
Its running-app mutex prevents replacement while Forward is running, including
when the installer is launched manually. Updates reuse the existing installation
directory and launch Forward afterward. Existing portable users should quit
Forward, run the installer once, and, if startup was enabled, disable it in the
old copy and enable it in the installed copy.

Existing releases without an updater require one manual installation of an
updater-enabled release. Publishing feeds and signed packages is separate from
building the application. See [release instructions](packaging/updates/README.md)
for CI variables, feed templates, signing, and publishing order.

## Notifications

Everything goes through `Notifications` (`src/app/Notifications.h`), which shows any number at
once, one under another. A part of Forward that wants to say something calls `open()` with the
notification's content (a reason, title and body, an indicator: none, spinner, progress bar,
done, failed or attention, and an optional click handler) and keeps the `Notification` handle it
returns: its subscription. While it works it changes the notification with `update()`; when it's
done it calls `release()`, which takes the notification away at once, after a delay, or (with
`-1`) when the user closes it. Destroying the handle releases it at once.

The user's × belongs to `Notifications`: it takes the notification away for good, runs the
handle's `onDismissed` handler, and ignores the handle's later updates (`active()` turns false).
Gwaith runs, which reopen from the **Gwaith Activity** menu, open a new notification then.

**Notifications** in Preferences turns them all off: `open()` then returns a handle that shows
nothing. It's on by default.

On macOS, notifications appear in Forward's own card under the menu bar icon
(`platform/macos/NotificationOverlay.mm`), with a notch pointing at the icon: one
row per notification, its indicator, title, and body. A row's × dismisses it, and
clicking it elsewhere activates it. Forward no longer uses macOS's notification
center, so it never asks for notification permission.

Windows and Linux show `QSystemTrayIcon::showMessage()` notifications: title and
body only, and only for reasons worth interrupting for there (a plate sent or saved
to USB, a failed plate, a failed Gwaith run). Progress and finished Gwaith runs are
omitted, since those notifications can't update in place or open a run.

What shows:

- Each Save to USB is one notification: a spinner, then **Saved to USB** or the failure.
- Each Mirdain task a printer Link leads prints, titled with the printer: the task received, its
  download and the send to the printer with progress bars. It goes away once the printer
  starts, and nothing shows while it prints. Link reports these steps over its status socket
  (`src/link/LinkStatus.h`), so only the Forward whose Link leads the printer shows them. The
  print's end is a new notification: **Finished**, **Cancelled**, or the failure.
- Each Gwaith auto-slice run, following its progress until dismissed.

Finished transfers and finished prints close themselves after 8 seconds; a failed
print, and Gwaith runs, stay until dismissed.

## Gwaith auto-slice

Models dropped on a printer in the drop panel (macOS) go to Gwaith, which slices them in
the background (`src/gwaith/`). After the drop, the panel asks for optional notes for
Gwaith (Return or **Slice** sends them, **Skip** sends none, and × or Esc cancels the
drop). More models dropped on the notes card join the drop, which then reads "3 files". Each drop is a
`GwaithAutoSlice`: it uploads the models to a new Gwaith conversation and asks Gwaith in
plain text, with the notes, to slice them for that printer with as few questions as possible,
then print them there: export the part (`slicer_part_export`), close it (`slicer_part_close`,
which leaves the session open for review), save it to the library (`server_import_part`), and
queue it on the printer (`server_add_task`, one task per plate). Link then prints it like any
other task. The run follows the conversation over Gwaith's socket (reconnecting and replaying the
history if it drops), and reports Gwaith's current step and the slicing session Gwaith created.

`GwaithRuns` shows each run as a notification. When Gwaith finishes having called
`server_add_task`, the row reads **Print queued on** the printer; otherwise it shows **!**
and asks the user to open the run in the slicer. A run's row is clickable once it has a
session: clicking opens that session and its chat in the slicer. Before Gwaith creates one,
the row shows no hover or hand cursor and ignores clicks.
**Gwaith Activity** in the menu (titled with how many are working, hidden until there is one) lists every Gwaith
conversation Forward is running (one entry
per conversation, for its latest run), each with an icon for where it stands and what Gwaith
is doing: the tool it is calling, the heading of its latest reasoning summary, or writing its
reply. Each entry has **Open in Slicer** (its session
and chat) and **Cancel** (asks Gwaith to stop through `POST …/conversations/{id}/stop`; the
run then ends as failed, "Cancelled."), and **Show Notifications** brings back dismissed runs.
`FORWARD_GWAITH_URL` (CMake) sets the Gwaith service; `./build.sh dev` uses
`http://localhost:8001`. Drops (`GwaithAutoSlice`) are built on one Gwaith client, `GwaithConversation`: it attaches files, sends one
message over the socket, follows the answer, reconnects and catches up from the history, and keeps
the tools Gwaith called. `GwaithAutoSlice` gives only its message and
reads what it needs from the answer.

On Windows, right-clicking an `.stl` or `.3mf` in Explorer offers **Send to Gwaith**
with one entry per Forward printer (on Windows 11, under **Show more options**).
Forward writes that menu to `HKCU\Software\Classes` while signed in to an
organization, rewriting it whenever its printers change, and removes it when signed
out; the installer deletes it on uninstall (`platform/windows/ShellMenu.cpp`). An
entry launches `mirdain_forward.exe --gwaith-printer <id> "<file>"`: a running
Forward takes the file over through `/show`, and each selected file starts its own
run, without the macOS notes step.

## Saved settings

Forward has no per-printer settings: every print it starts asks for the printer's bed leveling
where the protocol can (ELEGOO's SDCP `Calibration_switch`, Bambu's `bed_leveling` and
`bed_levelling`), as Link's prints do. PrusaLink's upload-and-print API has no leveling option,
so leveling follows the sliced G-code's start sequence there.

Forward's settings (its sign-in, organization, app preferences, and the organization's printers
with a connection, for Gwaith drop targets) are loaded at startup and saved atomically to `printers.json` under
Qt's `QStandardPaths::AppDataLocation`:

| Platform | Default file |
| --- | --- |
| macOS | `~/Library/Application Support/Mirdain Forward/printers.json` |
| Windows | `%APPDATA%/Mirdain Forward/printers.json` |
| Linux | `~/.local/share/Mirdain Forward/printers.json` (honors `XDG_DATA_HOME`) |

Download URLs, authorization, and printer credentials are not saved.

## Link on its own

Forward starts Link (the Rust `mirdain_link`, beside its executable) with `--forward-login`, so Link uses
Forward's sign-in and organization from `printers.json`, which it only reads. Started with no
arguments, as on a print farm's headless computer, Link signs in on its own with a Link token
instead: it prints a code and a link to the web slicer, where a member who isn't a guest approves
the computer for one of their organizations (Link a computer, in the account menu). Link polls
meanwhile and replaces a code that expires. The token, its organization, and the API it was made on
are saved in `link.json` beside `printers.json`; Link asks for a new code when started against
another API, or after Mirdain stops accepting the token (it was revoked, or its creator left the
organization).

In a terminal, Link on its own draws a live display (`src/link/LinkConsole.cpp`): the code to
approve, then its printers' states, the prints they run, and its latest log lines, redrawn in
place; a line too long for the terminal scrolls through its text. `--plain`, `NO_COLOR`, output
that isn't a terminal (systemd, a pipe or a file), and `--forward-login` keep plain log lines.

```bash
forward_link --api-url http://localhost:8000
```

On Linux, `forward_link --install-service` runs Link as the systemd service
`mirdain-forward-link`. If the computer isn't linked yet, it links it first. The service runs this
binary, from where it is, as the user who ran the command, so it uses that user's Link token. Run
it without sudo; it calls sudo itself to write the unit to `/etc/systemd/system/` and to enable
and restart the service. Running it again updates the unit, for example after moving the binary.

To build Link alone, without the app, its pages, npm, Widgets or HttpServer, configure with
`-DFORWARD_LINK_ONLY=ON` and package it with `packaging/link/package.sh`, which bundles the Qt
libraries and TLS plugins it loads into a tarball in `dist/`. The `Build Link` workflow
(`.github/workflows/link.yml`) does this for Linux (x86_64, arm64) and macOS (arm64, x86_64).
For RTSP cameras it first builds a static FFmpeg with only the RTSP demuxer, the H.264, HEVC and
MJPEG decoders and the MJPEG encoder (LGPL-3.0, for OpenSSL's RTSPS), and links it into
`forward_link`: the package ships no FFmpeg libraries and needs none on the computer.

```bash
cmake -S . -B build-link -DFORWARD_LINK_ONLY=ON -DCMAKE_PREFIX_PATH="$(brew --prefix qt)"
cmake --build build-link
packaging/link/package.sh build-link "$(brew --prefix qt)" forward_link-macos-arm64
```

## Source layout

```text
src/
  main.cpp              HTTP forwarding and app lifecycle
  app/                  Shared JSON config and preferences UI
  archive/              ZIP archive reader
  platform/             Startup, notification, updater, and USB drive interfaces
    macos/              Native macOS implementations
    windows/            Windows startup registration and Qt notifications
    generic/            Fallback notifications and unsupported startup
  printers/             Printer settings, senders, and send jobs
packaging/
  macos/                App bundle Info.plist template
  windows/              Executable resource template
assets/                 App icons and tray artwork
```

CMake selects the platform implementations. Project headers use paths relative
to `src/`, such as `platform/NotificationOverlay.h` and `printers/PrinterSender.h`.

## Adding printer protocols

`PrinterSender::create(protocol)` constructs a sender without connection details or network
activity. Each plate Forward sends gets its own sender, deleted when the transfer ends, and Link
creates one for each printer it leads. `autoLevelBedEnabled()` is always true: a sender asks for
the printer's bed leveling where its protocol can (ELEGOO, Bambu, and Flashforge's
`levelingBeforePrint`).

`fileFormat()` selects plain G-code or the native plate archive.
`send(PrinterFile, connection)` creates a temporary `PrinterSendJob`. Each job owns its connection validation, sockets,
timers, upload state, and print request, and is discarded on completion or
failure. The sender can send again with a fresh job.
Constructing a sender never contacts a printer; network activity
starts only when sending a file. Progress and completion signals are forwarded
through the sender to the shared HTTP/tray response flow.

To add another protocol, add its sources under `src/printers/`, subclass
`PrinterSender`, declare its protocol, default
port, file format, and supported settings, and implement `createJob()` using a
`PrinterSendJob` subclass. Add its sources to CMake and a branch to
`PrinterSender::create(protocol)`. The HTTP handler, JSON persistence, archive
download, plate selection, and settings menu remain shared.

## Build and run

Requires Qt 6.8+ with Widgets, Network, HTTP Server, WebSockets, MQTT, and Concurrent, CMake,
a C/C++17 compiler, and OpenSSL 3 development libraries. CMake downloads and statically
links pinned miniz 3.1.2, Prusa libbgcode, Heatshrink 0.4.1, and zlib 1.3.1 sources
on first configure; no external unzip or G-code conversion tool is needed.
Dependency examples, fuzzers, and tests are disabled.
Bambu uploads use Qt's OpenSSL TLS backend directly, with TLS session reuse
between the control and data connections. macOS and Windows builds bundle the
OpenSSL runtime. Credentials stay in memory rather than process arguments.

### macOS

```sh
cmake -S . -B build -DCMAKE_PREFIX_PATH="$(brew --prefix qt)"
cmake --build build --parallel
open "build/Mirdain Forward.app"

# Build a distributable disk image (also builds the app if needed).
cmake --build build --target package
```

On macOS, every link automatically bundles Qt's frameworks and plugins and
ad-hoc signs the app. No separate `macdeployqt` command is needed. Stale deployed
files are removed before linking, so rebuilding cannot mix bundled and Homebrew
Qt libraries. `LSUIElement` keeps the app in the menu bar without a Dock icon.
Allow local network access if macOS requests it.

Packaging uses CPack's DragNDrop generator to create
`dist/mirdain_forward-macos-arm64.dmg` on Apple Silicon or
`dist/mirdain_forward-macos-x86_64.dmg` on Intel. Explicit multi-architecture
builds use the `universal` suffix. The DMG contains the deployed app, an
**Applications** shortcut, and a **Licenses** folder. Open it, drag
`Mirdain Forward.app` to **Applications**, eject the image, and launch the app
from Applications before enabling automatic startup. Packaging verifies the
app's signature and preserves its bundled frameworks, plugins, and permissions.
These builds use ad-hoc signing unless `FORWARD_CODESIGN_IDENTITY` names a Developer
ID identity; only release DMGs are notarized with Apple. See
[update release instructions](packaging/updates/README.md) before publishing updates.

### Windows

Install Visual Studio 2022 C++ build tools, OpenSSL 3 for x64, and Qt's MSVC 2022 x64 kit, including
the HTTP Server, WebSockets, and Image Formats modules. Build and install the
matching Qt MQTT module from source as shown in the workflow below; it is not
included in the public SDK binaries. From a Visual Studio developer PowerShell
prompt (adjust the Qt and OpenSSL paths for your installation):

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DCMAKE_PREFIX_PATH=C:/Qt/6.9.2/msvc2022_64 -DOPENSSL_ROOT_DIR="C:/Program Files/OpenSSL-Win64"
cmake --build build --config Release --parallel
.\build\Release\mirdain_forward.exe
```

Each link runs `windeployqt` to copy Qt DLLs, OpenSSL DLLs, plugins, and compiler runtime files
beside the executable. For a portable copy, distribute the whole `build/Release` folder.
For an installed copy with updater support, first add the README and licenses
as in CI, then compile `build/installer.iss` with Inno Setup 6. This template
expects the multi-configuration `build/Release` output above. The installer
is written to `dist/mirdain_forward-windows-x64-setup.exe`. The executable
uses the supplied app icon and runs in the system tray without a console window.
Printer credentials and the localhost API work the same way as on macOS.

On Linux, use your Qt installation's CMake prefix and run `build/mirdain_forward`
in a desktop environment with a system tray and the OpenSSL 3 runtime installed.

## GitHub Actions builds

The **Build apps** workflow in `.github/workflows/build.yml` runs on pushes to
`main`, pull requests, and manual **Actions > Build apps > Run workflow** runs.
It uses pinned action revisions and Qt 6.9.2, caches the SDK, and builds:

| Artifact | Runner | Contents |
| --- | --- | --- |
| `mirdain_forward-macos-arm64` | `macos-15` | Apple Silicon DMG with bundled Qt app and Applications shortcut |
| `mirdain_forward-macos-x86_64` | `macos-15-intel` | Intel DMG with bundled Qt app and Applications shortcut |
| `mirdain_forward-windows-x64` | `windows-2022` | Per-user setup installer and portable ZIP with Qt DLLs, plugins, and compiler runtime |

Qt MQTT is built from the pinned Qt 6.9.2 source revision and installed into the
CI SDK because the public SDK catalog does not provide MQTT binaries. It uses
Ninja with a single Release configuration; build and install are separate steps
so installation only runs after a successful build. Its tests and examples are
disabled. Windows ZIPs also include the MSVC runtime DLLs
beside the executable so they can run without a separate runtime installation.

Once the workflow file is pushed, open a completed run's **Artifacts** section
to download your platform's artifact. Artifacts are kept for 14 days. Unzip the
macOS artifact to find the DMG; Windows artifacts contain both the setup installer and the portable app ZIP. macOS DMGs
preserve the app bundle's symlinks and permissions. macOS DMGs collect licenses
in a **Licenses** folder and omit the README. Windows ZIPs include the README
and licenses. Third-party licenses include libbgcode (AGPL-3.0), Heatshrink, and zlib.
macOS release builds are Developer ID signed and notarized once configured
([setup](packaging/updates/README.md#macos-code-signing)); other macOS builds are ad-hoc signed.
Windows release builds are signed once Artifact Signing
is configured ([setup](packaging/updates/README.md#windows-code-signing)); other Windows builds are unsigned. This
workflow builds and packages only; it does not run tests or publish releases.
The separate **Release Forward** workflow handles version tags, update signing,
and permanent GitHub Release downloads after one-time configuration. Website XML
feeds are maintained separately using the published `signatures.json`.
See [release setup](packaging/updates/README.md).

## Local requests

The web slicer reaches Forward at `http://127.0.0.1:18744`, or through the native bridge inside
Forward's slicer window, for these. Forward prints nothing itself: prints go through Mirdain's
task queue, which Link runs.

### Save to USB

`POST http://127.0.0.1:18744/usb` with `{"url": "…", "download_headers": {"Authorization": "Bearer …"}}`
downloads one plate file (the slicer's `.gcode` or `.gcode.3mf` plate output, named
by its `Content-Disposition` filename) and copies it to the root of the first
mounted, writable USB drive or SD card (`src/platform/*/RemovableDrives.cpp`:
DiskArbitration on macOS, `DRIVE_REMOVABLE` on Windows, `/media` or `/run/media`
on Linux). Existing files are kept; the copy gets a `-2`, `-3`, … suffix.

After saving, Forward ejects the drive (`diskutil eject` on macOS, a volume
lock/dismount/eject on Windows, `udisksctl` unmount and power-off on Linux).

Success is HTTP 200 with `{"ok":true,"filename":"…","drive":"…","path":"…","ejected":true}`.
If the file was saved but the eject failed (for example, another app has the drive
open), `ejected` is `false` and `eject_error` gives the reason.
With no drive connected it returns 404 with `{"code":"no_usb","error":"…"}`
before downloading. It shares the one-transfer limit with plate sends (409), and
download or write failures return 502 with `{"error":"…"}`.

### Bambu serial number

`POST http://127.0.0.1:18744/bambu-serial` with `{"host": "192.168.1.100"}` asks the Bambu Lab
printer at that address for its serial number over SSDP (bridge method `bambu-serial` in the
slicer window), as Add Printer's `/api/app/bambu-serial` does. The slicer's Add Printer page
uses it to fill in the serial number. Success is HTTP 200 with `{"ok":true,"serial":"…"}`;
404 with `{"error":"…"}` when the host does not resolve or no printer answers within nine
seconds. It does not count as a transfer.

### Printer monitoring

A monitor (`PrinterSender::createMonitor`, `src/printers/PrinterMonitor.h`, which defines the
status shape and control rules every backend follows) keeps a live connection to one printer.
Link runs one for each printer it leads. `bambu_lan`, `moonraker`, `octoprint`, `duet`, `repetier`, `mirdain`,
`prusalink`, `ultimaker_api`, `simplyprint`, `esp3d`, and `elegoo_sdcp` implement one; the rest
(Creality, Flashforge, Dremel, MKS, legacy QIDI, Snapmaker), whose printers have no published
API, have none.

`control()` takes `{"action": "pause" | "resume" | "stop" | "home"}` or
`{"action": "move", "axis": "x" | "y" | "z" | "e", "distance": 10}`, sent over the monitor's
connection:

- A move is relative: up to 100 mm for X, Y, and Z, and 50 mm for E.
- It throws when the printer is not connected, or when a home or move is sent while the printer
  is printing; otherwise the next status shows its effect.
- `{"action": "speed", "level": 1 | 2 | 3 | 4}` sets the print's speed profile: silent,
  standard, sport, or ludicrous. It throws unless a print is running or paused. The status's
  `job.speed_level` reports the current one.
- Bambu sends pause, resume, and stop as print commands, speed as `print_speed`, and home and
  move as `gcode_line`.

Monitors reconnect on their own five seconds after a failed or dropped connection, and
keep trying until stopped; the camera reconnects separately. While that happens the status has
`"connected": false` and `"retrying": true`, `attempt` counts the reconnects since the printer
last reported, and `error` holds the last failure. Control commands are never retried.

```json
{"connected":true,"retrying":false,"attempt":0,"error":null,"updated_at":1764892800000,"state":"RUNNING",
 "job":{"name":"Bracket","file":"/data/Metadata/plate_1.gcode","progress":42,"remaining_minutes":31,
        "layer":12,"total_layers":200,"stage":0,"speed_level":2},
 "temperatures":{"bed":60,"bed_target":60,"nozzle":220,"nozzle_target":220,"chamber":null},
 "fans":{"part":"15","aux":"0","chamber":"0","heatbreak":"15"},
 "errors":{"print_error":0,"hms":[]},
 "filaments":[…],
 "camera":{"connected":true,"image":"data:image/jpeg;base64,…","captured_at":1764892799000,"error":null},
 "capabilities":{"move":true,"speed":true,"camera":true,"z":"bed"},
 "report":{…}}
```

Fields are `null` until the printer reports them. `state` uses Bambu's names (IDLE, PREPARE,
RUNNING, PAUSE, FINISH, FAILED), to which the other backends map their printers' states.
`capabilities` says what `control()` takes for this printer: `move` (home and jogging),
`speed`, and whether there's a `camera`; a command the printer doesn't support throws. `z`
is what Z moves: `"bed"` where Z+ lowers the bed (Bambu P1, X1, H2, UltiMaker), `"head"` where Z+
raises the toolhead (A1, Klipper, Prusa, most others). Printers with a feed-rate percentage take
speed levels as 50, 100, 124, and 166 %. `filaments` is mirdain_server's
`PrinterFilamentUnit` list (`src/printers/BambuFilaments.h`). `report` is Bambu's whole `print` report, merged from the deltas that P1 and A1
printers send between full reports.

Bambu's monitor (`src/printers/BambuMonitor.cpp`) holds one LAN MQTT session and requests
`pushall` once it subscribes. The first full report chooses the camera:

- P1 and A1 printers stream JPEG frames over TLS on port 6000 (`src/printers/BambuCamera.cpp`).
- Printers that report an RTSP `ipcam.rtsp_url`, such as X1 and H2, stream H.264 over RTSPS on
  port 322, which FFmpeg reads (`src/printers/RtspCamera.cpp`) where Forward is built with it.

PrusaLink printers use PrusaLink's `/api/v1/cameras/snap` unless their connection has `camera_ip`:
a Buddy3D camera's address, read at `rtsp://<camera_ip>/live`, or any camera's `rtsp://` URL.

The other backends poll their printer's HTTP API every 2 seconds (SimplyPrint every 3), or hold
its WebSocket. Cameras are JPEG snapshots refreshed about every 1.5 seconds, where the printer
has one. None of these has been tried on a real printer yet; the OctoPrint, UltiMaker, Repetier,
and ELEGOO details were checked against those projects' source and published clients.

| Backend | Status from | Controls | Camera |
|---|---|---|---|
| `moonraker` (`MoonrakerMonitor.cpp`) | `printer/objects/query`; layers when the G-code sets them; a temperature sensor named "chamber" | pause, resume, cancel; home and jogs (refused on unhomed axes, wrapped in `SAVE_GCODE_STATE`), `M220` speed | the first Moonraker webcam's snapshot URL |
| `octoprint` (`OctoPrintMonitor.cpp`) | `/api/job` and `/api/printer` (a 409 means OctoPrint isn't operational: unconnected, or in an error state the job report describes) | job pause/cancel; printhead home and jog, tool extrude, feed rate. OctoPrint can't report the feed rate, so `speed_level` is the last one Forward set | OctoPrint's own `/downloads/camera/current` with the API key, when `/api/settings` shows an enabled webcam that takes snapshots (needs the WEBCAM permission) |
| `duet` (`DuetMonitor.cpp`) | the object model through `rr_model` (standalone) or `/machine/status` (SBC) | G-code: `M25`, `M24`, home, jogs, `M220`. Stop pauses first and sends `M0` once paused, because RRF cancels only a paused print | none |
| `repetier` (`RepetierMonitor.cpp`) | `listPrinter` and `stateList` for the printer's slug | `@pause`, `continueJob`, `stopJob`, `setSpeedMultiply`; home and jogs through `send`. Moves are refused while a print is paused, because Marlin keeps a jog's G90/M83 when the print resumes | the server's snapshot proxy, `/printer/camjpg/<slug>?cam=0`, falling back to the first webcam's `staticUrl` |
| `mirdain` (`MirdainMonitor.cpp`) | the Mirdain Link Client's `/status`, which already uses these state names; layers from the client's parsed G-code | pause, resume, stop through `/control`; no moves or speed | none |
| `prusalink` (`PrusaMonitor.cpp`) | `/api/v1/status`, and `/api/v1/job` for the file name | pause, resume, stop through `/api/v1/job/{id}`; no moves or speed (PrusaLink has no G-code endpoint) | `/api/v1/cameras/snap`, which few printers serve |
| `ultimaker_api` (`UltimakerMonitor.cpp`) | `/api/v1/printer` and `/api/v1/print_job`; loaded materials per extruder (without IDs or colors) | `/api/v1/print_job/state` with Digest auth, using `auth_id`/`auth_key` or the credentials a send got approved on the touchscreen (kept for the process, by address); no moves or speed | `/api/v1/camera/0/snapshot` |
| `simplyprint` (`SimplyPrintMonitor.cpp`) | `printers/Get?pid=` on the cloud API, within its rate limit | `printers/actions/Pause`, `Resume`, `Cancel`; home and jogs through `SendGcode` (Print Farm plan, idle printers only); no speed | none (SimplyPrint has no live frame) |
| `esp3d` (`Esp3dMonitor.cpp`) | `M105`, `M27`, `M114`, `M220` through `/command`, read back from the WebUI terminal WebSocket (`websocket_port`, default the HTTP port + 1); a paused SD print looks like a running one | `M25`, `M24`, `M524`, home, jogs, `M220` | none |
| `elegoo_sdcp` (`ElegooMonitor.cpp`) | SDCP status pushed over the WebSocket on port 3030 after UDP discovery, also requested (Cmd 0) with each 10-second heartbeat because idle printers can stop pushing. FDM fields and status codes follow ELEGOO's own SDK (elegoo-link); print time is in seconds | SDCP commands 129, 131, 130 (pause, resume, stop); speed with Cmd 403 `PrintSpeedPct` at ELEGOO's presets (50, 100, 130, 160 %). No moves: ELEGOO's motion commands are unconfirmed, and a wrong command can crash the firmware mid-print | the MJPEG stream on port 3031 (turned on with Cmd 386), held open, keeping the latest frame |

## Connection protocols

### ELEGOO (`elegoo_sdcp`)

```json
{"protocol":"elegoo_sdcp","host":"10.0.0.220","port":3030}
```

The port defaults to 3030. Uploads use ELEGOO's 1 MiB multipart protocol with a
whole-file MD5 checksum. The app discovers the MainboardID over UDP port 3000,
checks the printer is idle over WebSocket, and sends SDCP Cmd 128 with the
uploaded `/local/` path. Automatic bed leveling follows the saved printer setting;
time-lapse is disabled, and platform type comes from the slice's bed type
(textured versus smooth/cool).
Success requires the start-command acknowledgment.

### PrusaLink (`prusalink`)

```json
{"protocol":"prusalink","host":"10.0.0.221","api_key":"YOUR_API_KEY"}
```

Alternatively, use HTTP Digest credentials:

```json
{"protocol":"prusalink","host":"10.0.0.221","username":"maker","password":"YOUR_PASSWORD"}
```

The port defaults to 80. `username` defaults to `maker`; an API key takes
precedence when both authentication methods are configured. `storage` optionally
selects `usb`, `local`, or `sdcard`. The app checks printer readiness first.
Modern PrusaLink uses the first available writable storage unless configured,
then PUTs the G-code with `Print-After-Upload: ?1` and `Overwrite: ?0`.
Upload filenames use at most 32 characters from the original stem plus a fresh
UUID and the file extension, keeping the URL within the firmware's 168-byte limit.
When `/api/version` reports printer firmware 5.1.0 or newer and PUT support,
Forward first converts the extracted G-code to `.bgcode` with
[Prusa's libbgcode](https://github.com/prusa3d/libbgcode). Conversion runs in the
background using MeatPack with comments, Heatshrink 12/4 compression, and CRC32
checksums. Commands and comments are retained, and thumbnails and print/printer
metadata are included in the binary blocks. The menu shows compression followed
by upload progress for the compressed size. The plate file itself is unchanged.
Older printers and firmware that does not report its version receive plain G-code.
Legacy PrusaLink uses multipart upload with `select=true` and `print=true`,
defaulting to `local` storage. Success requires a successful HTTP response to
upload-and-print. Upload progress shows percentage, transferred/total MiB, and
approximate KiB/s at most once per second, then indicates that the app is waiting
for the upload-and-print response. Legacy multipart totals include the form data.
Leveling follows the sliced G-code's start sequence.

These are native requests, so the printer does not need browser CORS support.
See the [PrusaLink API specification](https://github.com/prusa3d/Prusa-Link-Web/blob/master/spec/openapi.yaml).

### Bambu LAN (`bambu_lan`)

```json
{
  "protocol":"bambu_lan",
  "host":"10.0.0.222",
  "serial_number":"YOUR_PRINTER_SERIAL",
  "access_code":"YOUR_LAN_ACCESS_CODE"
}
```

Enable LAN Only mode and, on firmware with authorization controls, Developer Mode.
This sender uses direct LAN access; it does not use Bambu Cloud or Bambu Connect.
See [Bambu's Developer Mode explanation](https://blog.bambulab.com/updates-and-third-party-integration-with-bambu-connect/).
`port` defaults to MQTT TLS port 8883; `ftp_port` defaults to implicit FTPS port
990. Both services authenticate as `bblp` with the LAN access code. The app accepts
the printer's self-signed TLS certificate for these LAN connections.

The app checks the MQTT status, uploads the native `.gcode.3mf` over FTPS,
checks the printer is still idle, then publishes `project_file` with the archive's
actual `Metadata/plate_N.gcode` path and G-code MD5. The archive's
`Metadata/project_settings.config` identifies the printer model: H2D/X2D use the
storage root and `ftp:///` print URLs; other models use `/cache` and
`file:///sdcard/cache/` URLs, matching `mirdain_printer_client`. Missing model
metadata defaults to `/cache`.

Before sending any `.gcode.3mf`, Forward rebuilds the ZIP without directories
named `Objects` (including `3D/Objects/`). All retained entries are copied in
compressed form, preserving their contents and compression without recompressing
the G-code. This also reduces uploads from older saved projects.

FTPS reuses the control TLS session for the passive data connection. As in the
printer client, servers advertising `vsFTPd` receive TLS `close_notify`; other
servers, including P1P, get a direct data-socket close to avoid hanging on TLS
shutdown. Uploads keep a bounded 256 KiB queue fed with 8 KiB writes and show
percentage, transferred/total MiB, and approximate KiB/s once per second.
Uploads fail after 15 seconds without data progress or a command reply;
there is no overall time limit while the upload continues making progress. Success still
requires the server's final FTP completion reply. P1P/P1S allow 180 seconds for
the subsequent print acknowledgment; other models allow 30 seconds.
Success requires the matching MQTT command acknowledgment, not just successful
upload or MQTT delivery. The start request uses the saved bed-leveling setting
and disables time-lapse, flow calibration, vibration calibration, and layer inspection.

Forward matches each sliced filament to a loaded spool the same way
mirdain_printer_client does. It reads `Metadata/mirdain_filament_bindings.json`
(version 3) from the plate and the AMS and external-spool inventory from the
printer's `pushall` status report, then picks the first spool with the same
material ID, color, and extruder, checking AMS units by ID before external spools.
Failing that, a binding with a `type` takes the closest-colored spool on its
extruder whose `tray_type` matches it (ignoring case, a finish such as
`PLA Matte` counting as PLA), within CIE76 delta E 15.
A sliced filament with no matching spool keeps the plate's own layout: filament N
goes to global tray N (AMS `N / 4`, slot `N % 4`), while matched filaments keep
their spools. A printer with no AMS still gets `254` for every filament.
The start command carries `use_ams`, `ams_mapping` (tray IDs per slice filament,
`-1` for unused), and, with an AMS, `ams_mapping2`. A printer with no AMS sends
`use_ams=false` and `254` for every filament. An optional
`"color_overrides":{"0":"#RRGGBB"}` on the connection replaces a filament's
required color, keyed by zero-based slice filament index.
To bypass matching, set `ams_mapping` on the connection, optionally with
`"use_ams":true`: Forward then sends that array unchanged (or `[254]` without
`use_ams`). Use the native plate's slicer filament order and global slot IDs
(`AMS index * 4 + slot index`, `-1` for unused).
The preset must be sliced for the target Bambu printer. This implements the
standard LAN `project_file` flow; firmware requiring signed commands remains
unsupported without Developer Mode. No physical Prusa or Bambu printer was used
to verify this implementation.

### Klipper (`moonraker`)

```json
{"protocol":"moonraker","host":"10.0.0.223","port":7125}
```

The port defaults to Moonraker's 7125; use the Mainsail or Fluidd port (often 80)
when only the front end's proxy is reachable. `api_key` is optional and is sent as
`X-Api-Key` for installations with authorization enabled. Forward requires Klipper's
`ready` state and an idle `print_stats` state (`standby`, `complete`, `cancelled`,
or `error`), then uploads the G-code to the `gcodes` root with `print=true`.
Upload names keep at most 48 characters of the original stem plus a short UUID,
so a send never overwrites an existing file. Success requires Moonraker's
`print_started: true`; a queued upload is reported as a failure. Leveling follows
the sliced G-code and the printer's macros. See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for brand caveats and
[Moonraker's file upload API](https://moonraker.readthedocs.io/en/latest/web_api/#file-upload).

### OctoPrint (`octoprint`)

```json
{"protocol":"octoprint","host":"10.0.0.224","api_key":"YOUR_API_KEY"}
```

The port defaults to 80 and `api_key` is required. Forward checks the key with
`/api/version`, requires `/api/printer` to report an operational, ready, idle
printer (HTTP 409 means OctoPrint is not connected to it), then uploads to `local`
storage with `select=true` and `print=true`. Upload names keep at most 48
characters of the original stem plus a short UUID. Success requires the upload
response's `effectivePrint`. Leveling follows the sliced G-code. See
[OctoPrint's file operations API](https://docs.octoprint.org/en/master/api/files.html#upload-file-or-create-folder).

### Flashforge LAN (`flashforge_lan`)

```json
{"protocol":"flashforge_lan","host":"10.0.0.225","serial_number":"YOUR_SERIAL","check_code":"YOUR_CHECK_CODE"}
```

For the Adventurer 5M, 5M Pro, and AD5X with LAN mode enabled. The port defaults
to 8898. Forward posts the serial number and check code to `/detail` and requires
an idle status (`ready`, `completed`, or `cancel`), then uploads to `/uploadGcode`
with `printNow: true`. Automatic bed leveling follows the saved printer setting;
flow calibration, first-layer inspection, time-lapse, and the AD5X material
station are off. Success requires response `code` 0. See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for model caveats.

### Creality LAN (`creality_lan`)

```json
{"protocol":"creality_lan","host":"10.0.0.226"}
```

For K1- and K2-family printers on stock firmware. `port` (HTTP, default 80) serves
`/info` and `/upload/<name>`; `ws_port` (default 9999) is the WebSocket control
channel. Forward reads the model from `/info` to choose the G-code directory,
checks the WebSocket status is not printing or paused, uploads, then sends an
`opGcodeFile` start. The firmware does not acknowledge starts, so success is a
printing status or the K1 firmware's disconnect after the command; 30 seconds
without either is a failure. CFS color mapping is not used. See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### Duet (`duet`)

```json
{"protocol":"duet","host":"10.0.0.227","password":"OPTIONAL_BOARD_PASSWORD"}
```

For RepRapFirmware 3+ on Duet boards. The port defaults to 80 and `password` to
`reprap` (any password works when the board has none). Forward tries the
standalone `rr_connect` and falls back to an SBC's `/machine/connect`, requires
`state.status` to be `idle`, uploads to `0:/gcodes/`, sends `M32`, then polls the
status until it reads `processing` (up to 20 seconds). See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### Snapmaker 2.0 (`snapmaker_http`)

```json
{"protocol":"snapmaker_http","host":"10.0.0.228"}
```

For the A150, A250, and A350. The port defaults to 8080. Without a token, Forward
requests one with `/api/v1/connect` and waits up to 60 seconds for it to be
approved on the touchscreen; the approved token is kept in memory for later sends,
or can be given as `token`. Forward requires an idle status, uploads with
`/api/v1/prepare_print` (`type=3DP`), and succeeds when `/api/v1/start_print`
returns HTTP 200. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### UltiMaker (`ultimaker_api`)

```json
{"protocol":"ultimaker_api","host":"10.0.0.229"}
```

For S-line printers. The port defaults to 80. Without remembered credentials (or
`auth_id` and `auth_key`), Forward requests them with `/api/v1/auth/request` and
waits up to 60 seconds for them to be allowed on the touchscreen. It requires
`/api/v1/printer/status` to be `idle`, then posts the G-code to `/api/v1/print_job`
with HTTP Digest authentication. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for
caveats.

### Dremel (`dremel_lan`)

```json
{"protocol":"dremel_lan","host":"10.0.0.230"}
```

For the 3D45 and 3D40. The port defaults to 80 and there is no authentication.
Forward posts `GETPRINTERSTATUS` to `/command` and requires `status` `ready`
with the door closed, uploads to `/print_file_uploads` (field `print_file`), posts
`PRINT=<name>`, then polls status until the job is building (up to 20 seconds).
See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### ESP3D (`esp3d`)

```json
{"protocol":"esp3d","host":"10.0.0.231"}
```

For Marlin printers with an ESP3D Wi-Fi module and an SD card. The port defaults
to 80 and there is no authentication. Forward sends `M27` and stops if the reply
shows an SD print in progress, uploads to `/upload_serial` with an 8.3 filename,
then sends `M23 <name>` and `M24` through `/command?plain=`. ESP3D gives no start
confirmation. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### MKS Wi-Fi (`mks_wifi`)

```json
{"protocol":"mks_wifi","host":"10.0.0.232"}
```

For printers with an MKS Robin Wi-Fi module. `port` (HTTP upload) defaults to 80
and `console_port` (TCP G-code console) to 8080; there is no authentication.
Forward sends `M27` on the console and stops if an SD print is running, posts the
raw G-code to `/upload?X-Filename=<name>`, then sends `M23 <name>` and `M24`,
each answered by `ok`. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### SimplyPrint (`simplyprint`)

```json
{"protocol":"simplyprint","host":"api.simplyprint.io","company_id":"123","printer_id":"4567","api_key":"YOUR_API_KEY"}
```

For printers linked to a SimplyPrint account; Forward talks to SimplyPrint's cloud
API, not the printer. File uploads need the Print Farm plan. Forward checks with
`printers/Get` that the printer is online and `operational`, uploads to
`files.simplyprint.io/{company}/files/Upload`, then calls
`printers/actions/CreateJob` with the returned `file_id`. See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### Flashforge legacy (`flashforge_legacy`)

```json
{"protocol":"flashforge_legacy","host":"10.0.0.233"}
```

For the Adventurer 3/4, Guider, Creator, and Artemis. The port defaults to the
FlashPrint console's 8899 and there is no authentication. Forward sends
`~M601 S1`, `~M650`, and `~M119` (requiring `MachineStatus: READY`), then
`~M28 <size> 0:/user/<name>` and the raw G-code, `~M29`, and `~M23` to print;
each command waits for `ok`. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for the
data-framing caveat.

### QIDI legacy (`qidi_legacy`)

```json
{"protocol":"qidi_legacy","host":"10.0.0.234"}
```

For the X-Plus, X-Max, and X-CF Pro before QIDI's Klipper models. The port
defaults to UDP 3000 and there is no authentication. Forward sends `M4001` and
`M4000` (requiring the idle flag), `M28 <name>`, checksummed 1280-byte blocks that
each wait for `ok` or `resend`, `M29`, then `M6030 ":<name>" I1`. See
[FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### Repetier-Server (`repetier`)

```json
{"protocol":"repetier","host":"10.0.0.235","printer_slug":"my_printer","api_key":"YOUR_API_KEY"}
```

The port defaults to 3344. Forward checks `/printer/list` for the slug and
requires it online and idle, then uploads to `/printer/job/<slug>` with
`autostart=true`. See [FORWARD_SUPPORT.md](FORWARD_SUPPORT.md) for caveats.

### Mirdain Link Client (`mirdain`)

```json
{"protocol":"mirdain","host":"10.0.0.240"}
```

A printer run by `mirdain_link_client`, a small Python agent beside the printer that streams the
G-code over USB serial itself (a Prusa, for now). The port defaults to 8780. Forward posts the
G-code to `/print?filename=…`, which uploads and starts it in one request (HTTP 409 while it
prints). Its monitor polls `/status` every 2 seconds and sends pause, resume and stop to
`/control`. The client has no authentication yet.

`GET http://127.0.0.1:18744/health` returns
`{"ok":true,"service":"mirdain_forward","version":"…"}` without contacting a
printer or starting a transfer. The Forward download page uses this endpoint
during guided setup. It must receive this response before saving the printer
profile and forwarding the user to the slicer. Older releases without this
endpoint need to be updated before completing guided setup.

The server handles CORS preflights for `https://slicer.mirdainsystems.com`,
`https://mirdainsystems.com`, `https://www.mirdainsystems.com`, and local development
on `localhost` or `127.0.0.1` at ports 3000 and 5173. Other browser origins are
rejected. Requests without an Origin header, such as native clients, are allowed.
The server binds only to IPv4 loopback. The browser may request **loopback/local
network access**; CORS between the website and this app is handled here, and
the app's native requests to the printer are not subject to browser CORS.

The web slicer reaches `/usb`, `/bambu-serial` and `/probe` this way, or through the native
bridge inside Forward's slicer window.
