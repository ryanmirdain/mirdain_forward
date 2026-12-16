cmake_minimum_required(VERSION 3.21)
# Qt 6.9's supported macOS baseline, also advertised in release appcasts.
if(CMAKE_HOST_APPLE AND NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "12.0" CACHE STRING "Minimum macOS version" FORCE)
endif()
project(mirdain_forward VERSION 1.8.0 LANGUAGES C CXX)

include(FetchContent)
if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()
set(BUILD_TESTS OFF CACHE BOOL "Build dependency tests" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "Build dependency examples" FORCE)
set(BUILD_FUZZERS OFF CACHE BOOL "Build dependency fuzzers" FORCE)
set(INSTALL_PROJECT OFF CACHE BOOL "Install miniz separately" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static third-party libraries" FORCE)
FetchContent_Declare(miniz
    URL https://codeload.github.com/richgel999/miniz/tar.gz/77d0dce8627735138c51770d1799a1ef48f2117d
    URL_HASH SHA256=baa14349e7c5efb4a493a03af7d2f29d0ef45d87d488567fe5360edb33f8b7ba
    TIMEOUT 60
)
FetchContent_MakeAvailable(miniz)
include(cmake/Bgcode.cmake)

# Builds only Mirdain Forward Link, without the app, its pages, Widgets or HttpServer: the
# command line Link for computers without Forward, such as a print farm's Linux box.
option(FORWARD_LINK_ONLY "Build only Mirdain Forward Link (forward_link)" OFF)
if(FORWARD_LINK_ONLY)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Network WebSockets Mqtt Concurrent)
else()
    find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Network HttpServer WebSockets Mqtt Concurrent)
endif()
find_package(OpenSSL 3 REQUIRED)
qt_standard_project_setup()

# Printer protocols (sending, monitoring, filaments) and the .mirdain archive reader, without
# windows or menus, so a headless process can share them with the app.
qt_add_library(forward_printers STATIC
    src/archive/ZipArchive.h src/archive/ZipArchive.cpp
    src/printers/PrinterSendJob.h
    src/printers/PrinterSender.h src/printers/PrinterSender.cpp
    src/printers/PrinterMonitor.h
    src/printers/CameraFeed.h
    src/printers/PrinterProbe.h src/printers/PrinterProbe.cpp
    src/printers/PlateFile.h src/printers/PlateFile.cpp
    src/printers/ElegooSender.h src/printers/ElegooSender.cpp
    src/printers/PrusaSender.h src/printers/PrusaSender.cpp
    src/printers/PrusaBgcode.h src/printers/PrusaBgcode.cpp
    src/printers/BambuSender.h src/printers/BambuSender.cpp
    src/printers/BambuDiscovery.h src/printers/BambuDiscovery.cpp
    src/printers/BambuFtpsUpload.h src/printers/BambuFtpsUpload.cpp
    src/printers/BambuFilaments.h src/printers/BambuFilaments.cpp
    src/printers/BambuMonitor.h src/printers/BambuMonitor.cpp
    src/printers/BambuProbe.h src/printers/BambuProbe.cpp
    src/printers/BambuCamera.h src/printers/BambuCamera.cpp
    src/printers/MoonrakerMonitor.h src/printers/MoonrakerMonitor.cpp
    src/printers/OctoPrintMonitor.h src/printers/OctoPrintMonitor.cpp
    src/printers/DuetMonitor.h src/printers/DuetMonitor.cpp
    src/printers/RepetierMonitor.h src/printers/RepetierMonitor.cpp
    src/printers/MirdainMonitor.h src/printers/MirdainMonitor.cpp
    src/printers/PrusaMonitor.h src/printers/PrusaMonitor.cpp
    src/printers/UltimakerMonitor.h src/printers/UltimakerMonitor.cpp
    src/printers/SimplyPrintMonitor.h src/printers/SimplyPrintMonitor.cpp
    src/printers/Esp3dMonitor.h src/printers/Esp3dMonitor.cpp
    src/printers/ElegooMonitor.h src/printers/ElegooMonitor.cpp
    src/printers/BambuMqtt.h
    src/printers/UploadProgress.h src/printers/UploadProgress.cpp
    src/printers/MoonrakerSender.h src/printers/MoonrakerSender.cpp
    src/printers/OctoPrintSender.h src/printers/OctoPrintSender.cpp
    src/printers/FlashforgeSender.h src/printers/FlashforgeSender.cpp
    src/printers/CrealitySender.h src/printers/CrealitySender.cpp
    src/printers/DuetSender.h src/printers/DuetSender.cpp
    src/printers/SnapmakerSender.h src/printers/SnapmakerSender.cpp
    src/printers/UltimakerSender.h src/printers/UltimakerSender.cpp
    src/printers/DremelSender.h src/printers/DremelSender.cpp
    src/printers/Esp3dSender.h src/printers/Esp3dSender.cpp
    src/printers/MksSender.h src/printers/MksSender.cpp
    src/printers/SimplyPrintSender.h src/printers/SimplyPrintSender.cpp
    src/printers/FlashforgeLegacySender.h src/printers/FlashforgeLegacySender.cpp
    src/printers/QidiLegacySender.h src/printers/QidiLegacySender.cpp
    src/printers/RepetierSender.h src/printers/RepetierSender.cpp
    src/printers/MirdainSender.h src/printers/MirdainSender.cpp
)
# Bambu X1, H2 and X2 cameras and Prusa Buddy3D cameras stream RTSP, which FFmpeg reads where it's
# installed: only in the C++ command line Link. The app links no FFmpeg; its Rust Link runs the
# ffmpeg program shipped beside it instead (below).
if(FORWARD_LINK_ONLY)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(FFMPEG IMPORTED_TARGET libavformat libavcodec libswscale libavutil)
    endif()
endif()
# FFMPEG_FOUND stays in the cache of a build directory that found it before.
if(FORWARD_LINK_ONLY AND FFMPEG_FOUND)
    target_sources(forward_printers PRIVATE src/printers/RtspCamera.h src/printers/RtspCamera.cpp)
    target_compile_definitions(forward_printers PRIVATE FORWARD_RTSP)
    target_link_libraries(forward_printers PRIVATE PkgConfig::FFMPEG)
else()
    message(STATUS "FFmpeg not found: RTSP cameras (Bambu X1, H2, X2 and Prusa Buddy3D) won't show")
endif()
target_include_directories(forward_printers PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(forward_printers PUBLIC cxx_std_17)
# ZipArchive.h includes miniz.h, so miniz is public.
target_link_libraries(forward_printers PUBLIC Qt6::Network Qt6::WebSockets Qt6::Mqtt Qt6::Concurrent miniz
    PRIVATE mirdain_bgcode OpenSSL::SSL)
if(MSVC)
    target_compile_options(forward_printers PRIVATE /utf-8)
endif()

# Forward's settings and Mirdain sign-in, without windows, shared by the app and Link (which only
# reads the settings).
qt_add_library(forward_account STATIC
    src/app/AppConfig.h src/app/AppConfig.cpp
    src/app/Account.h src/app/Account.cpp
    src/app/LocalAddress.h
)
target_include_directories(forward_account PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(forward_account PUBLIC cxx_std_17)
target_link_libraries(forward_account PUBLIC Qt6::Network)

# Called with Forward's own session from its pages; override only for local test builds.
set(FORWARD_API_URL "https://api.mirdainsystems.com" CACHE STRING "Mirdain API that Forward's pages and Link use")

# Mirdain Forward Link: connects Mirdain for the organization's printers on this network, without
# windows. The app starts it from beside its own executable. The app ships the Rust Link
# (link-rs/, built below); the C++ Link here is built only for the command line Link on its own.
if(FORWARD_LINK_ONLY)
qt_add_executable(forward_link
    src/link/main.cpp
    src/link/LinkService.h src/link/LinkService.cpp
    src/link/LinkSignIn.h src/link/LinkSignIn.cpp
    src/link/LinkConsole.h src/link/LinkConsole.cpp
    src/link/OrganizationSocket.h src/link/OrganizationSocket.cpp
    src/link/PrinterLink.h src/link/PrinterLink.cpp
    src/link/MirdainPrinter.h src/link/MirdainPrinter.cpp
    src/link/StatusReport.h src/link/StatusReport.cpp
    src/link/StatusChannel.h src/link/StatusChannel.cpp
    src/link/LinkStatus.h
)
target_link_libraries(forward_link PRIVATE forward_printers forward_account Qt6::WebSockets)
target_compile_definitions(forward_link PRIVATE FORWARD_API_URL="${FORWARD_API_URL}")
    # Installed as bin/forward_link beside lib/, which holds the Qt libraries it ships with.
    if(APPLE)
        set_target_properties(forward_link PROPERTIES INSTALL_RPATH "@executable_path/../lib")
    else()
        set_target_properties(forward_link PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")
    endif()
    # Its own component: the fetched libraries bring install rules of their own.
    install(TARGETS forward_link RUNTIME DESTINATION bin COMPONENT link)
    return()
endif()

# The Rust Link, built by cargo into the build directory (never into link-rs/), with this build's
# API as its default --api-url. Cargo decides what needs rebuilding, so it runs on every build.
find_program(cargo cargo HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)
set(rust_link_dir "${CMAKE_CURRENT_BINARY_DIR}/link-rs")
set(rust_link "${rust_link_dir}/release/mirdain_link${CMAKE_EXECUTABLE_SUFFIX}")
add_custom_target(mirdain_link ALL
    COMMAND "${CMAKE_COMMAND}" -E env "FORWARD_API_URL=${FORWARD_API_URL}"
        "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}"
        "${cargo}" build --release --locked
            --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/Cargo.toml" --target-dir "${rust_link_dir}"
    BYPRODUCTS "${rust_link}"
    COMMENT "Building Mirdain Forward Link (Rust)"
    VERBATIM
)
# The notices of the Rust crates Link is built from, which their licenses require shipping.
find_program(cargo_about cargo-about HINTS "$ENV{HOME}/.cargo/bin" REQUIRED)
set(link_notices "${rust_link_dir}/mirdain_link-THIRD-PARTY-LICENSES.txt")
add_custom_command(OUTPUT "${link_notices}"
    COMMAND "${cargo}" about generate --locked
        --manifest-path "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/Cargo.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/packaging/about.hbs" -o "${link_notices}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/Cargo.lock" "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/about.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/packaging/about.hbs"
    COMMENT "Listing the Rust Link's third-party licenses"
    VERBATIM
)
add_custom_target(mirdain_link_notices ALL DEPENDS "${link_notices}")

# The ffmpeg program the Rust Link runs, as its own process, for RTSP cameras: never linked into
# Forward or Link. FORWARD_FFMPEG_DIR names a folder that link-rs/packaging/build-ffmpeg.sh built
# (CI builds Windows' in MSYS2); without it, macOS and Linux builds build one here, once.
set(FORWARD_FFMPEG_DIR "" CACHE PATH "Folder with a prebuilt ffmpeg from link-rs/packaging/build-ffmpeg.sh")
set(ffmpeg_dir "${FORWARD_FFMPEG_DIR}")
if(NOT ffmpeg_dir AND NOT WIN32)
    set(ffmpeg_dir "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg")
    add_custom_command(OUTPUT "${ffmpeg_dir}/ffmpeg" "${ffmpeg_dir}/FFmpeg-LICENSE" "${ffmpeg_dir}/FFmpeg-SOURCE.txt"
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/packaging/build-ffmpeg.sh"
            "${CMAKE_CURRENT_BINARY_DIR}/ffmpeg-build" "${ffmpeg_dir}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/link-rs/packaging/build-ffmpeg.sh"
        COMMENT "Building ffmpeg for RTSP cameras"
        VERBATIM
    )
    add_custom_target(forward_ffmpeg ALL DEPENDS "${ffmpeg_dir}/ffmpeg")
endif()
if(ffmpeg_dir)
    set(ffmpeg_files "${ffmpeg_dir}/ffmpeg${CMAKE_EXECUTABLE_SUFFIX}" "${ffmpeg_dir}/FFmpeg-LICENSE" "${ffmpeg_dir}/FFmpeg-SOURCE.txt")
else()
    message(WARNING "No FORWARD_FFMPEG_DIR: this build ships no ffmpeg, so Link shows no RTSP cameras")
endif()

qt_add_executable(mirdain_forward MACOSX_BUNDLE
    src/main.cpp
    src/app/AppPreferences.h src/app/AppPreferences.cpp
    src/app/Notifications.h src/app/Notifications.cpp
    src/app/MirdainDialog.h src/app/MirdainDialog.cpp
    src/app/SetupServer.h src/app/SetupServer.cpp
    src/platform/StartupRegistration.h
    src/platform/SupportedBrowser.h
    src/platform/RemovableDrives.h
    # The tray menu's printer list, so it stays with the app.
    src/printers/OrganizationPrinters.h src/printers/OrganizationPrinters.cpp
    src/platform/SlicerWindow.h src/platform/SlicerWindow.cpp
    src/platform/ForwardWindow.h
    src/platform/ApplicationReopen.h
    src/platform/DragWatcher.h
    src/platform/NotificationOverlay.h
    src/platform/ShellMenu.h
    src/gwaith/GwaithConversation.h src/gwaith/GwaithConversation.cpp
    src/gwaith/GwaithAutoSlice.h src/gwaith/GwaithAutoSlice.cpp
    src/gwaith/GwaithRuns.h src/gwaith/GwaithRuns.cpp
)
qt_add_resources(mirdain_forward assets PREFIX "/" FILES
    assets/mirdain-mark.png
    assets/fonts/Aileron-Regular.otf
    assets/fonts/Aileron-SemiBold.otf
)

# Forward's own pages (onboarding, Add Printer): a React app in web/, built into one HTML file.
find_program(npm NAMES npm.cmd npm REQUIRED)
set(web_dir "${CMAKE_CURRENT_SOURCE_DIR}/web")
set(web_output "${CMAKE_CURRENT_BINARY_DIR}/web/index.html")
file(GLOB_RECURSE web_sources CONFIGURE_DEPENDS "${web_dir}/src/*")
add_custom_command(OUTPUT "${web_dir}/node_modules/.package-lock.json"
    COMMAND "${npm}" ci --no-audit --no-fund
    WORKING_DIRECTORY "${web_dir}"
    DEPENDS "${web_dir}/package-lock.json"
    COMMENT "Installing web page dependencies"
    VERBATIM
)
add_custom_command(OUTPUT "${web_output}"
    COMMAND "${npm}" run build -- --outDir "${CMAKE_CURRENT_BINARY_DIR}/web" --emptyOutDir
    WORKING_DIRECTORY "${web_dir}"
    DEPENDS ${web_sources} "${web_dir}/index.html" "${web_dir}/vite.config.ts" "${web_dir}/tsconfig.json"
        "${web_dir}/node_modules/.package-lock.json"
    COMMENT "Building Forward's pages"
    VERBATIM
)
set_source_files_properties("${web_output}" PROPERTIES GENERATED TRUE)
qt_add_resources(mirdain_forward pages PREFIX "/web" BASE "${CMAKE_CURRENT_BINARY_DIR}/web" FILES "${web_output}")
target_include_directories(mirdain_forward PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(mirdain_forward PRIVATE cxx_std_17)
add_dependencies(mirdain_forward mirdain_link mirdain_link_notices)
if(TARGET forward_ffmpeg)
    add_dependencies(mirdain_forward forward_ffmpeg)
endif()
target_link_libraries(mirdain_forward PRIVATE forward_printers forward_account Qt6::Widgets Qt6::Network Qt6::HttpServer Qt6::WebSockets Qt6::Mqtt Qt6::Concurrent)
set_target_properties(mirdain_forward PROPERTIES
    WIN32_EXECUTABLE TRUE
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.mirdainsystems.forward"
    MACOSX_BUNDLE_BUNDLE_NAME "Mirdain Slicer"
    MACOSX_BUNDLE_ICON_FILE "Icon.icns"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
)

include(cmake/Updates.cmake)
# Gwaith slices models dropped on the drop panel; override only for local test builds.
set(FORWARD_GWAITH_URL "https://gwaith.mirdainsystems.com" CACHE STRING "Gwaith service that slices dropped models")
# A local Gwaith (plain HTTP) stores uploads on a local S3 server at host.docker.internal, whose
# plain-HTTP upload links App Transport Security would block in the slicer window. Only such
# development builds allow them; release builds use HTTPS Gwaith and get no exception.
set(FORWARD_DEV_TRANSPORT_SECURITY "")
if(FORWARD_GWAITH_URL MATCHES "^http://")
    set(FORWARD_DEV_TRANSPORT_SECURITY "
    <key>NSAppTransportSecurity</key>
    <dict><key>NSExceptionDomains</key><dict>
        <key>host.docker.internal</key><dict><key>NSExceptionAllowsInsecureHTTPLoads</key><true/></dict>
    </dict></dict>")
endif()
# Loaded by Open Slicer; override only for local test builds, e.g. http://localhost:5173/.
set(FORWARD_SLICER_URL "https://slicer.mirdainsystems.com/" CACHE STRING "Web slicer opened in the slicer window")
target_compile_definitions(mirdain_forward PRIVATE FORWARD_API_URL="${FORWARD_API_URL}" FORWARD_SLICER_URL="${FORWARD_SLICER_URL}"
    FORWARD_GWAITH_URL="${FORWARD_GWAITH_URL}")
# Lets Safari's Develop menu inspect the slicer window and Forward's own pages (macOS 13.3+).
option(FORWARD_WEB_INSPECTOR "Make Forward's web views inspectable, for local test builds" OFF)
if(FORWARD_WEB_INSPECTOR)
    target_compile_definitions(mirdain_forward PRIVATE FORWARD_WEB_INSPECTOR)
endif()

if(APPLE)
    set_target_properties(mirdain_forward PROPERTIES OUTPUT_NAME "Mirdain Slicer")
    # TLS and platform plugins must resolve the bundled libraries first.
    set_property(TARGET mirdain_forward APPEND PROPERTY BUILD_RPATH "@executable_path/../Frameworks")
    enable_language(OBJCXX)
    target_sources(mirdain_forward PRIVATE
        src/platform/macos/StartupRegistration.mm
        src/platform/macos/SupportedBrowser.mm
        src/platform/macos/RemovableDrives.cpp
        src/platform/macos/SlicerWindow.mm
        src/platform/macos/ForwardWindow.mm
        src/platform/macos/ApplicationReopen.mm
        src/platform/macos/DragWatcher.mm
        src/platform/macos/NotificationOverlay.mm
        src/platform/macos/MirdainStyle.h src/platform/macos/MirdainStyle.mm
        src/platform/generic/ShellMenu.cpp
    )
    set_source_files_properties(
        src/platform/macos/StartupRegistration.mm
        src/platform/macos/SupportedBrowser.mm
        src/platform/macos/SlicerWindow.mm
        src/platform/macos/ForwardWindow.mm
        src/platform/macos/ApplicationReopen.mm
        src/platform/macos/DragWatcher.mm
        src/platform/macos/NotificationOverlay.mm
        src/platform/macos/MirdainStyle.mm
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc"
    )
    find_library(service_management ServiceManagement REQUIRED)
    find_library(appkit AppKit REQUIRED)
    find_library(disk_arbitration DiskArbitration REQUIRED)
    find_library(webkit WebKit REQUIRED)
    find_library(core_text CoreText REQUIRED)
    find_library(quartz_core QuartzCore REQUIRED)
    target_link_libraries(mirdain_forward PRIVATE "${service_management}" "${appkit}" "${disk_arbitration}" "${webkit}" "${core_text}" "${quartz_core}")
    target_sources(mirdain_forward PRIVATE assets/Icon.icns)
    set_source_files_properties(assets/Icon.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(mirdain_forward PRIVATE packaging/OpenSSL-LICENSE.txt)
    set_source_files_properties(packaging/OpenSSL-LICENSE.txt PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(mirdain_forward PRIVATE ${bgcode_licenses})
    set_source_files_properties(${bgcode_licenses} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_property(TARGET mirdain_forward APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/Icon.icns"
        "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in"
    )
    get_filename_component(qt_prefix "${Qt6_DIR}/../../.." ABSOLUTE)
    find_program(macdeployqt macdeployqt HINTS "${qt_prefix}/bin" REQUIRED)
    set(deploy_library_paths "-libpath=${qt_prefix}/lib")
    find_program(brew brew)
    if(brew)
        execute_process(COMMAND "${brew}" --prefix OUTPUT_VARIABLE brew_prefix OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        list(APPEND deploy_library_paths "-libpath=${brew_prefix}/lib")
    endif()
    # Homebrew's libbrotlidec loads @rpath/libbrotlicommon, which macdeployqt
    # cannot resolve from its Homebrew location. Pre-place it where it searches.
    find_library(brotlicommon_library NAMES libbrotlicommon.1.dylib HINTS "${brew_prefix}/lib" REQUIRED)
    # Relinking restores Qt's development paths. Remove old deployed plugins so
    # the executable and Cocoa plugin cannot load different copies of Qt.
    add_custom_command(TARGET mirdain_forward PRE_LINK
        COMMAND "${CMAKE_COMMAND}" -E rm -rf
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Frameworks"
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/PlugIns"
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Resources/qt.conf"
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/_CodeSignature"
        VERBATIM
    )
    # ffmpeg beside Link, signed like it, with FFmpeg's license and source notice in Resources,
    # where they travel with the app.
    set(bundle_ffmpeg)
    if(ffmpeg_dir)
        set(bundle_ffmpeg
            COMMAND "${CMAKE_COMMAND}" -E copy "${ffmpeg_dir}/ffmpeg" "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/MacOS/ffmpeg"
            COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/MacOS/ffmpeg"
            COMMAND "${CMAKE_COMMAND}" -E copy "${ffmpeg_dir}/FFmpeg-LICENSE" "${ffmpeg_dir}/FFmpeg-SOURCE.txt"
                "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/Resources/")
    endif()
    add_custom_command(TARGET mirdain_forward POST_BUILD
        COMMAND /usr/bin/ditto "${sparkle_SOURCE_DIR}/Sparkle.framework"
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Frameworks/Sparkle.framework"
        COMMAND "${CMAKE_COMMAND}" -E copy "${brotlicommon_library}"
            "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Frameworks/libbrotlicommon.1.dylib"
        COMMAND /bin/chmod u+w "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Frameworks/libbrotlicommon.1.dylib"
        # Intel Homebrew dylibs are unsigned, and macdeployqt won't sign one it didn't deploy.
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:mirdain_forward>/Contents/Frameworks/libbrotlicommon.1.dylib"
        COMMAND "${macdeployqt}" "$<TARGET_BUNDLE_DIR:mirdain_forward>" ${deploy_library_paths} -codesign=-
        # The Rust Link sits beside the app's executable; it uses no Qt, so only it is signed, then
        # the bundle is sealed again around it.
        COMMAND "${CMAKE_COMMAND}" -E copy "${rust_link}" "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/MacOS/mirdain_link"
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/MacOS/mirdain_link"
        COMMAND "${CMAKE_COMMAND}" -E copy "${link_notices}" "$<TARGET_BUNDLE_CONTENT_DIR:mirdain_forward>/Resources/"
        ${bundle_ffmpeg}
        COMMAND /usr/bin/codesign --force --sign - "$<TARGET_BUNDLE_DIR:mirdain_forward>"
        # Finder uses the bundle directory's date to invalidate cached icons.
        COMMAND "${CMAKE_COMMAND}" -E touch "$<TARGET_BUNDLE_DIR:mirdain_forward>"
        COMMENT "Bundling Qt frameworks and plugins"
        VERBATIM
    )
    # Release builds replace the ad-hoc signatures with Developer ID ones.
    set(FORWARD_CODESIGN_IDENTITY "" CACHE STRING "Developer ID Application identity; empty signs ad-hoc")
    if(FORWARD_CODESIGN_IDENTITY)
        add_custom_command(TARGET mirdain_forward POST_BUILD
            COMMAND /bin/sh "${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/sign.sh"
                "$<TARGET_BUNDLE_DIR:mirdain_forward>" "${FORWARD_CODESIGN_IDENTITY}"
            COMMENT "Signing with ${FORWARD_CODESIGN_IDENTITY}"
            VERBATIM
        )
    endif()
elseif(WIN32)
    target_sources(mirdain_forward PRIVATE
        src/platform/windows/StartupRegistration.cpp
        src/platform/windows/RemovableDrives.cpp
        src/platform/generic/SupportedBrowser.cpp
        src/platform/windows/SlicerWindow.cpp
        src/platform/windows/ForwardWindow.cpp
        src/platform/windows/ShellMenu.cpp
        src/platform/generic/ApplicationReopen.cpp
        src/platform/generic/DragWatcher.cpp
        src/platform/windows/NotificationOverlay.cpp
    )
    # WebView2 SDK headers and static loader; the runtime ships with Windows 10 and 11.
    FetchContent_Declare(webview2
        URL https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/1.0.4258.31
        URL_HASH SHA256=56f7f4b8bf9aee4b8efefbbdd4f67d5f74ebd1b100ed0806da71bf76af481aa9
        DOWNLOAD_NAME webview2.zip
        TIMEOUT 60
    )
    FetchContent_MakeAvailable(webview2)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(webview2_arch x64)
    else()
        set(webview2_arch x86)
    endif()
    target_include_directories(mirdain_forward PRIVATE "${webview2_SOURCE_DIR}/build/native/include")
    target_link_libraries(mirdain_forward PRIVATE "${webview2_SOURCE_DIR}/build/native/${webview2_arch}/WebView2LoaderStatic.lib" version)
else()
    target_sources(mirdain_forward PRIVATE
        src/platform/generic/StartupRegistration.cpp
        src/platform/generic/RemovableDrives.cpp
        src/platform/generic/SupportedBrowser.cpp
        src/platform/generic/SlicerWindow.cpp
        src/platform/generic/ForwardWindow.cpp
        src/platform/generic/ApplicationReopen.cpp
        src/platform/generic/DragWatcher.cpp
        src/platform/generic/NotificationOverlay.cpp
        src/platform/generic/ShellMenu.cpp
    )
endif()

if(WIN32)
    configure_file(packaging/windows/windows.rc.in "${CMAKE_CURRENT_BINARY_DIR}/windows.rc" @ONLY)
    target_sources(mirdain_forward PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/windows.rc")
    if(MSVC)
        target_compile_options(mirdain_forward PRIVATE /utf-8)
    endif()
    find_program(windeployqt windeployqt HINTS "${Qt6_DIR}/../../../bin" REQUIRED)
    get_filename_component(openssl_root "${OPENSSL_INCLUDE_DIR}" DIRECTORY)
    add_custom_command(TARGET mirdain_forward POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/packaging/OpenSSL-LICENSE.txt" "$<TARGET_FILE_DIR:mirdain_forward>/OpenSSL-LICENSE.txt"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different ${bgcode_licenses} "$<TARGET_FILE_DIR:mirdain_forward>"
        COMMAND "${windeployqt}" "$<IF:$<CONFIG:Debug>,--debug,--release>"
            --compiler-runtime --no-translations --openssl-root "${openssl_root}" "$<TARGET_FILE:mirdain_forward>"
        COMMENT "Bundling Qt DLLs and plugins"
        VERBATIM
    )
endif()

if(NOT APPLE)
    # The Rust Link beside the app's executable, where it starts Link, with the ffmpeg it runs for
    # RTSP cameras and the notices of what both are built from.
    add_custom_command(TARGET mirdain_forward POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${rust_link}" "${link_notices}" ${ffmpeg_files}
            "$<TARGET_FILE_DIR:mirdain_forward>"
        VERBATIM
    )
endif()

if(APPLE)
    include(cmake/MacPackaging.cmake)
endif()
