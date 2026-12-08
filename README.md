# Mirdain Forward

Licensed under the [GNU General Public License v3.0](LICENSE) (GPL-3.0-only).
Third-party components retain their respective licenses.

Minimal Qt C++ menu bar / system tray app. It listens on **127.0.0.1:18744**,
downloads a `.mirdain` archive, and sends the selected slice's requested plate
(`plate`, zero-based, default 0) to an
ELEGOO, PrusaLink, Bambu LAN, Klipper (Moonraker), OctoPrint, Flashforge LAN, Creality LAN, Duet (RepRapFirmware), Snapmaker 2.0, UltiMaker S-line, Dremel, ESP3D, MKS Wi-Fi, legacy Flashforge, or legacy QIDI printer, through Repetier-Server, or through SimplyPrint's cloud, then requests printing. No queue.
Printer names, IDs, and settings are saved locally; printer credentials arrive in
each request.

On launch Forward opens its window: onboarding on first launch, the slicer after.
The menu starts with Open Slicer, Add Printer…, and the organization, then lists the
organization's Forward printers, followed by Check for Updates, Preferences, the
current transfer status, and Quit. Only one
transfer runs at a time. Success means the printer accepted the print request, not that the
first layer has begun. Busy printers are not interrupted. Start commands are
never automatically retried; after an unconfirmed start, check the printer
before sending again.

ELEGOO, PrusaLink, Moonraker, OctoPrint, Flashforge, Creality, Duet, Snapmaker, UltiMaker, Dremel, ESP3D, MKS, SimplyPrint, Repetier-Server, and legacy Flashforge and QIDI receive the plain `.gcode` inside the native plate package;
Bambu receives the original `.gcode.3mf`. Temporary downloads are deleted after
each transfer. Archive members are read without extracting a directory tree.
Long menu status messages are ellipsized; the tray tooltip retains the full text.

## Onboarding and Forward's pages

`web/` is a React app (Vite, TypeScript) that CMake builds into a single
`index.html` (script and styles inlined) and embeds as the `:/web/index.html` Qt
resource; the build needs Node.js and npm. `src/app/SetupServer.cpp` serves it at
`http://127.0.0.1:18744/`, with Forward's fonts at `/fonts/`, and answers the
`/api/app/*` routes it calls. Those routes accept only Forward's own origin
(`127.0.0.1:18744` or `localhost:18744`, checked against `Host` and `Origin`).

On first launch the window shows onboarding:

1. **Preferences**: launch at sign-in, plate notifications, and automatic update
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
   Forward refreshes them on each launch. **Organization: …** in the menu changes it later.
4. **Get started**: Add a printer (highlighted) or open the slicer.

Add Printer (`web/src/AddPrinter.tsx`, also **Add Printer…** in the menu) is
copied from Aperture's `ForwardSetup.tsx` without its Verify Forward step, along with
`SelectPicker`, `PrinterPresetDialog`, the setup styles, and the Order Parts step
animation. Forward's menu opens `#/add-printer` and `#/organization`.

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

Everything goes through `Notifications::post` (`src/app/Notifications.h`). A
notification has an ID (posting the same ID updates it in place), a reason, a title
and body, an indicator (none, spinner, progress bar, done, or failed), a timeout in
milliseconds or `-1` to stay until dismissed, and click and dismiss handlers.

On macOS, notifications appear in Forward's own card under the menu bar icon
(`platform/macos/NotificationOverlay.mm`), with a notch pointing at the icon: one
row per notification, its indicator, title, and body. A row's × dismisses it, and
clicking it elsewhere activates it. Forward no longer uses macOS's notification
center, so it never asks for notification permission.

Windows and Linux show `QSystemTrayIcon::showMessage()` notifications: title and
body only, and only for reasons worth interrupting for there (a plate sent or saved
to USB, a failed plate, a failed Gwaith run). Progress and finished Gwaith runs are
omitted, since those notifications can't update in place or open a run.

With plate notifications on in Preferences, each transfer is one notification: a
spinner following the transfer's progress ("Downloading the plate…", the printer's
own steps, saving and ejecting a USB drive), then **Print requested**, **Saved to
USB**, or the failure. Plate notifications close themselves 8 seconds after the
transfer ends; Gwaith runs stay until dismissed.

## Gwaith auto-slice

Models dropped on a printer in the drop panel (macOS) go to Gwaith, which slices them in
the background (`src/gwaith/`). After the drop, the panel asks for optional notes for
Gwaith (Return or **Slice** sends them, **Skip** sends none, and × or Esc cancels the
drop). More models dropped on the notes card join the drop, which then reads "3 files". Each drop is a
`GwaithAutoSlice`: it uploads the models to a new Gwaith conversation, asks Gwaith in
plain text to slice them for that Forward printer with as few questions as possible and
to export a `.mirdain` before finishing, adding the notes, and follows the conversation over Gwaith's socket (reconnecting and
replaying the history if it drops). It reports Gwaith's current step, the slicing
session Gwaith created (cleared again if Gwaith disconnects from it), and the
last `.mirdain` Gwaith attached.

`GwaithRuns` shows each run as a notification. When Gwaith finishes, it downloads that
`.mirdain`, loads the printer's connection from the main API for this send only, and
sends the plate like **Send and print**, with the transfer's progress in the run's row.
With no `.mirdain` or no printer, the row shows **!** and says why, asking the user to
open the run in the slicer while its session is still open. A run's row is clickable
only while it has a session: clicking opens that session and its chat in the slicer.
Before Gwaith creates one, or after it disconnects from it (ending it), the row shows no
hover or hand cursor and ignores clicks.
**Gwaith Activity** in the menu (titled with how many are working, hidden until there is one) lists every Gwaith
conversation Forward is running, these runs and MCP clients' `ask_gwaith` alike (one entry
per conversation, for its latest run), each with an icon for where it stands and what Gwaith
is doing: the tool it is calling, the heading of its latest reasoning summary, or writing its
reply; for a drop, also the plate's transfer. Each entry has **Open in Slicer** (its session
and chat) and **Cancel** (asks Gwaith to stop through `POST …/conversations/{id}/stop`; the
run then ends as failed, "Cancelled."), and **Show Notifications** brings back dismissed runs.
`FORWARD_GWAITH_URL` (CMake) sets the Gwaith service; `./build.sh dev` uses
`http://localhost:8001`. Drops (`GwaithAutoSlice`) and the MCP server's `ask_gwaith`
(`McpGwaithRun`) share one Gwaith client, `GwaithConversation`: it attaches files, sends one
message over the socket, follows the answer, reconnects and catches up from the history, and keeps
the tools Gwaith called and the `.mirdain` it attached. Each subclass gives only its message and
reads what it needs from the answer.

On Windows, right-clicking an `.stl` or `.3mf` in Explorer offers **Send to Gwaith**
with one entry per Forward printer (on Windows 11, under **Show more options**).
Forward writes that menu to `HKCU\Software\Classes` while signed in to an
organization, rewriting it whenever its printers change, and removes it when signed
out; the installer deletes it on uninstall (`platform/windows/ShellMenu.cpp`). An
entry launches `mirdain_forward.exe --gwaith-printer <id> "<file>"`: a running
Forward takes the file over through `/show`, and each selected file starts its own
run, without the macOS notes step.

## Claude (MCP)

Forward serves a [Model Context Protocol](https://modelcontextprotocol.io) server at
`http://127.0.0.1:18744/mcp` (`src/mcp/`), so Claude, or any MCP client on this machine,
can work with Mirdain through Forward's account: slicing sessions, Gwaith, and the
organization's Forward printers. It uses MCP's Streamable HTTP transport with plain JSON
replies (no server-sent events) and is a self-contained module: `McpHost` lists the few
things it takes from the rest of Forward, and leaving `McpServer` unconstructed removes it.

The menu's **MCP** submenu connects a client. **Connect Claude…** runs the command below
with `--scope user` (every project), finding `claude` where its installers put it, then on the PATH
(never the Claude desktop app's `WindowsApps` alias, which opens the app), after removing any
earlier entry. **Connect Codex…** writes an
`[mcp_servers.mirdain-forward]` table into `$CODEX_HOME/config.toml` (default
`~/.codex/config.toml`), replacing an earlier one and keeping the rest of the file. Either
falls back to copying what connects it when it can't. **Connect Other Client…** copies a
JSON entry in the common `mcpServers` form (`type`, `url`, `headers`). Forward's popups,
these included, are `MirdainDialog`s (`src/app/MirdainDialog.h`), its shared dark card style.

```bash
claude mcp add --transport http mirdain-forward http://127.0.0.1:18744/mcp --header "Authorization: Bearer <token>"
```

Every request needs that pairing token, created on first use and kept in `printers.json`
(section `mcp`, key `token`); delete the key to issue a new one. Requests with an `Origin`
header (browsers) or another `Host` than `127.0.0.1:18744` or `localhost:18744` are refused,
so web pages cannot reach the tools, including through DNS rebinding.

The `initialize` reply's `serverInfo` carries a title, the website, and Forward's app icon as a
PNG data URI (`assets/mcp-icon.png`), for clients that show servers' icons.

| Tool | What it does |
|---|---|
| `list_printers` | The organization's Forward printers and their `printer_id`. |
| `create_session` | A blank web slicer session (one empty slice). It never opens the slicer window. |
| `open_in_slicer` | Shows a session, with its Gwaith chat, in the slicer window. Its description tells the client to use it only when the user asks. |
| `ask_gwaith` | Sends Gwaith a message about a session (`session_id` is required), in the session's own conversation, the chat its slicer window shows; a session without one gets a new conversation, linked to it first. The tool cannot choose another conversation. Optional `files` (absolute paths to STL, 3MF or STEP files on this computer, at most 20) are uploaded to the conversation first and listed in the message with their attachment IDs, which Gwaith's import takes; other paths are refused. The message carries the same context block as the web slicer's chat. It waits up to `wait_seconds` (default 25, at most 45: MCP clients give up after about a minute) for Gwaith's answer: its reply text, the tools it called, and any `.mirdain` it attached. A turn still running returns `status: "running"` with a `run_id`. |
| `gwaith_run` | Waits again for a running Gwaith turn, by `run_id` or, if that was lost, by `session_id` (its latest run). Runs are kept until Forward quits. |
| `send_to_printer` | Sends one plate of a session's sliced output, or of the `.mirdain` a Gwaith run attached, to a Forward printer, through the same path as `/send`. |
| `stop_gwaith` | Stops a running Gwaith turn, by `run_id` or the latest running one about `session_id`, Forward's auto-slice runs included, as the menu's **Cancel** does (`POST …/conversations/{id}/stop`). Gwaith stops at its next step; the run then ends as failed, "Cancelled.". |
| `printer_status` | A Forward printer's live status (`PrinterMonitor::status()` without the camera frame and raw report) through the same monitor the slicer's printer page uses, started if there is none and kept while read (it stops after a minute without one). Waits up to 12 s for the printer to report. |
| `printer_camera` | The printer's latest camera frame, as MCP image content (JPEG), from the same monitor. Waits up to 20 s for a frame. |

`send_to_printer` is marked destructive, so MCP clients ask the user before calling it;
Forward itself does not ask again. Saved parts are not reachable through MCP: it cannot
list the parts library or open or print a saved part.

## Printer settings

Printers are remembered when a valid **Send and print** request arrives. Open
**printer name > Auto-level bed** in the menu bar / system tray to
change its setting. It defaults to enabled and applies to subsequent requests.
Settings unsupported by a printer's sender are hidden. The printer submenus are
disabled during a transfer.

The custom printer ID is the storage key, so renaming a printer or changing its
connection preserves its settings. Requests without a custom printer ID use the
protocol, hostname, and port as their key and display name instead.

Settings and app preferences are loaded at startup and saved atomically to `printers.json` under
Qt's `QStandardPaths::AppDataLocation`:

| Platform | Default file |
| --- | --- |
| macOS | `~/Library/Application Support/Mirdain Forward/printers.json` |
| Windows | `%APPDATA%/Mirdain Forward/printers.json` |
| Linux | `~/.local/share/Mirdain Forward/printers.json` (honors `XDG_DATA_HOME`) |

For example:

```json
{
  "printers": {
    "custom:printer-uuid": {
      "custom_printer_id": "printer-uuid",
      "custom_printer_name": "Workshop Bambu",
      "name": "Workshop Bambu",
      "protocol": "bambu_lan",
      "settings": {
        "auto_level_bed": true
      }
    }
  }
}
```

Only printer identity, protocol, printer settings, and app preferences are persisted. Download URLs,
authorization, and printer credentials are not saved.
For ELEGOO the setting controls SDCP `Calibration_switch` (1 or 0); for Bambu it
controls `bed_leveling` and `bed_levelling`. PrusaLink's upload-and-print API has
no leveling option, so its toggle is disabled and leveling follows the sliced
G-code's start sequence.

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
  mcp/                  MCP server for Claude: tools, pairing token, Gwaith runs
packaging/
  macos/                App bundle Info.plist template
  windows/              Executable resource template
assets/                 App icons and tray artwork
```

CMake selects the platform implementations. Project headers use paths relative
to `src/`, such as `platform/NotificationOverlay.h` and `printers/PrinterSender.h`.

## Adding printer protocols

`PrinterSettings` retains one `PrinterSender` in memory for each registered
printer, including printers restored at startup. `PrinterSender::create(protocol)`
constructs a sender without connection details or network activity. Its virtual
`loadJson()` and `toJson()` methods restore and serialize printer identity and
settings using the JSON format above.

The menu uses `supportsAutoLevelBed()` and `autoLevelBedEnabled()` to read each
sender's capabilities and current value, and calls `setAutoLevelBedEnabled()`
when the user changes it. Capability support belongs to the concrete sender;
the menu contains no protocol-specific checks. ELEGOO and Bambu support this
setting, as does Flashforge (`levelingBeforePrint`), while PrusaLink, Moonraker, OctoPrint, Creality, Duet, Snapmaker, UltiMaker, Dremel, ESP3D, MKS, SimplyPrint, Repetier-Server, and legacy Flashforge and QIDI inherit the default unsupported capability.

`fileFormat()` selects plain G-code or the native plate archive.
`send(PrinterFile, connection)` creates a temporary `PrinterSendJob` with the
sender's current setting. Each job owns its connection validation, sockets,
timers, upload state, and print request, and is discarded on completion or
failure. The retained sender survives and can send again with a fresh job.
Constructing or restoring a sender never contacts a printer; network activity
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

## Request

`POST http://127.0.0.1:18744/send` with `Content-Type: application/json`:

```json
{
  "url": "https://example.com/download/part.mirdain",
  "custom_printer_id": "printer-uuid",
  "custom_printer_name": "Workshop printer",
  "connection": {
    "protocol": "elegoo_sdcp",
    "host": "10.0.0.220",
    "port": 3030
  }
}
```

Use a publicly downloadable or signed URL, or provide
`"download_headers": {"Authorization": "Bearer …"}` for an authenticated archive.
Only this Authorization header is forwarded to the download URL; it is not sent
to the printer or saved. Authenticated downloads reject cross-origin redirects.
The web slicer supplies its session-scoped slicing grant and archive endpoint.
Omit `slice_id` to send the first slice in the manifest (in version 7 archives, the first
slice that has been sliced), or include `"slice_id": "the-slice-id"` to select one. Forward
reads both manifest layouts, each with its own handler in `main.cpp`: up to version 6 a
slice's output paths, format and bed type are on the slice; in version 7 they are under its
`complete_slice` (`plates["<n>"].path`), and the bed type comes from the plate package's
`Metadata/project_settings.config`. In either case, it sends
plate coordinate 0 (Plate 1 in the slicer).

Success is HTTP 200 with
`{"ok":true,"print_requested":true,"filename":"…gcode","plate":0}`.
Invalid requests return 400, overlapping transfers return 409, and failed
downloads, invalid archives, rejected uploads, or failed starts return 502 with
`{"error":"…"}`. A timeout after sending start may mean the command was accepted;
check the printer before retrying. The app does not automatically retry start.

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
before downloading. It shares the one-transfer limit with `/send` (409), and
download or write failures return 502 with `{"error":"…"}`.

### Bambu serial number

`POST http://127.0.0.1:18744/bambu-serial` with `{"host": "192.168.1.100"}` asks the Bambu Lab
printer at that address for its serial number over SSDP (bridge method `bambu-serial` in the
slicer window), as Add Printer's `/api/app/bambu-serial` does. The slicer's Add Printer page
uses it to fill in the serial number. Success is HTTP 200 with `{"ok":true,"serial":"…"}`;
404 with `{"error":"…"}` when the host does not resolve or no printer answers within nine
seconds. It does not count as a transfer.

### Loaded filaments

`POST http://127.0.0.1:18744/filaments` with `{"connection": {…}, "printer_model": "Bambu Lab P1S"}`
reads the printer's loaded spools (bridge method `filaments` in the slicer window). Each
backend may return a query from `PrinterSender::createFilamentsQuery` (`src/printers/PrinterFilaments.h`).
Only `bambu_lan` implements one; other protocols return 501 with
`{"code":"not_implemented","error":"…"}`, and an unknown protocol returns 400.
Forward connects over LAN MQTT, requests `pushall`, and answers from the full status report
(`src/printers/BambuFilaments.cpp`, a port of `mirdain_printer_client`'s `_filament_units`).
`printer_model` is optional; it supplies extruders for P1P/P1S/X1C firmware that omits AMS info.
It does not count as a transfer, so it runs during one.

Success is HTTP 200 with mirdain_server's `PrinterFilamentUnit` list, external spools first:

```json
{"ok":true,"filaments":[
  {"id":null,"filaments":[{"slot_id":"255","material_id":"GFL99","color":"#FFFFFF","extruder":0}]},
  {"id":"0","ams_type":1,"filaments":[{"slot_id":"0","material_id":"GFA00","color":"#161616","extruder":0}]}
]}
```

`material_id` is Bambu's `tray_info_idx` (`null` when unset) and `color` is `#RRGGBB` or `null`.
Connection failures and a 15-second timeout return 502 with `{"error":"…"}`.

### Printer monitoring

Three routes keep a live connection to one printer (bridge methods `monitor-start`,
`monitor-status`, and `monitor-stop` in the slicer window). Each backend may return a monitor
from `PrinterSender::createMonitor` (`src/printers/PrinterMonitor.h`, which defines the status
shape and control rules every backend follows). `bambu_lan`, `moonraker`, `octoprint`, `duet`,
`repetier`, `prusalink`, `ultimaker_api`, `simplyprint`, `esp3d`, and `elegoo_sdcp` implement one;
the rest (Creality, Flashforge, Dremel, MKS, legacy QIDI, Snapmaker), whose printers have no
published API, return 501 with `{"code":"not_implemented","error":"…"}`. Monitoring is not a
transfer, so it runs during one.

- `POST /monitor/start` with `{"connection": {…}, "printer_model": "Bambu Lab P1S"}` opens the
  connections and returns `{"ok":true,"monitor_id":"bambu-lan://192.168.1.20:8883"}`. The ID is
  the printer's address, plus its `printer_id` or `printer_slug` where several printers share one
  (SimplyPrint, Repetier-Server), so there is one monitor per printer: starting it again replaces
  the monitor, and any new credentials take effect.
- `POST /monitor/status` with `{"monitor_id": "…"}` returns everything the printer last reported.
  It returns 404 with `{"code":"not_monitoring"}` for an unknown ID.
- `POST /monitor/control` with `{"monitor_id": "…", "action": "pause" | "resume" | "stop" | "home"}`
  or `{"monitor_id": "…", "action": "move", "axis": "x" | "y" | "z" | "e", "distance": 10}` sends a
  command over the monitor's connection.
  - A move is relative: up to 100 mm for X, Y, and Z, and 50 mm for E.
  - `{"ok":true}` means the command was sent; the next status shows its effect.
  - It returns 409 with `{"error":"…"}` when the printer is not connected, or when a home or move
    is sent while the printer is printing.
  - `{"action": "speed", "level": 1 | 2 | 3 | 4}` sets the print's speed profile: silent,
    standard, sport, or ludicrous. It returns 409 unless a print is running or paused. The status's
    `job.speed_level` reports the current one.
  - Bambu sends pause, resume, and stop as print commands, speed as `print_speed`, and home and
    move as `gcode_line`.
- `POST /monitor/stop` with `{"monitor_id": "…"}` closes the connections. It always returns
  `{"ok":true}`.

A monitor whose status has not been fetched for 60 seconds is stopped, so poll at least that
often. Monitors reconnect on their own five seconds after a failed or dropped connection, and
keep trying until stopped; the camera reconnects separately. While that happens the status has
`"connected": false` and `"retrying": true`, `attempt` counts the reconnects since the printer
last reported, and `error` holds the last failure. Control commands are never retried.

```json
{"ok":true,"monitor_id":"bambu-lan://192.168.1.20:8883",
 "connected":true,"retrying":false,"attempt":0,"error":null,"updated_at":1764892800000,"state":"RUNNING",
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
`capabilities` says what `/monitor/control` takes for this printer: `move` (home and jogging),
`speed`, and whether there's a `camera`; a command the printer doesn't support returns 409. `z`
is what Z moves: `"bed"` where Z+ lowers the bed (Bambu P1, X1, H2, UltiMaker), `"head"` where Z+
raises the toolhead (A1, Klipper, Prusa, most others). Printers with a feed-rate percentage take
speed levels as 50, 100, 124, and 166 %. `filaments` has the same format as
`/filaments`. `report` is Bambu's whole `print` report, merged from the deltas that P1 and A1
printers send between full reports.

Bambu's monitor (`src/printers/BambuMonitor.cpp`) holds one LAN MQTT session and requests
`pushall` once it subscribes. The first full report chooses the camera:

- P1 and A1 printers stream JPEG frames over TLS on port 6000 (`src/printers/BambuCamera.cpp`).
- Printers that report an RTSP `ipcam.rtsp_url`, such as X1 and H2, get a `camera.error`
  instead, because Forward does not read RTSP.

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
by upload progress for the compressed size. The saved `.mirdain` archive is unchanged.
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

The web slicer's **Send and print** button uses `/send` directly without
availability polling; an unreachable app causes the send request to fail. Browser integration:

```js
const response = await fetch('http://127.0.0.1:18744/send', {
  method: 'POST',
  headers: { 'Content-Type': 'application/json' },
  targetAddressSpace: 'loopback',
  body: JSON.stringify({
    url: downloadUrl,
    download_headers: { Authorization: `Bearer ${slicingToken}` },
    connection: mirdain_connection,
    slice_id: sliceId,
    custom_printer_id: customPrinterId,
    custom_printer_name: customPrinterName,
  }),
})
const result = await response.json()
if (!response.ok) throw new Error(result.error)
```
