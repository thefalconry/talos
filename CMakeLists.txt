# SPDX-License-Identifier: GPL-2.0-only
cmake_minimum_required(VERSION 3.21)

project(Talos
    VERSION 1.0.10
    DESCRIPTION "Talos, a desktop and mobile client for the Talon agent"
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
if(APPLE)
    # The Mac's own interfaces (accessibility, Touch ID, notifications) are
    # Objective-C; those few files are Objective-C++.
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

# GitHub "owner/repo" whose releases the in-app updater watches.
set(TALOS_UPDATE_REPO "thefalconry/talos" CACHE STRING "GitHub owner/repo for client updates")
if(TALOS_UPDATE_REPO STREQUAL "")
    set(TALOS_UPDATE_REPO "thefalconry/talos" CACHE STRING "GitHub owner/repo for client updates" FORCE)
endif()
if(NOT TALOS_UPDATE_REPO MATCHES "^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$")
    message(FATAL_ERROR "TALOS_UPDATE_REPO must be a GitHub owner/repo")
endif()
option(TALOS_BUILD_TESTS "Build the unit tests" ON)
# The Android application id. A different one installs beside the real app,
# for trying a build on a phone without touching the copy in use there.
set(TALOS_ANDROID_ID "dev.talos.client" CACHE STRING "Android application id")
# Android tells builds apart by this number and will not install one over a
# higher one: 1.0.4 is 10004, so it rises with every release by itself.
math(EXPR TALOS_ANDROID_VERSION_CODE
    "${PROJECT_VERSION_MAJOR} * 10000 + ${PROJECT_VERSION_MINOR} * 100 + ${PROJECT_VERSION_PATCH}")

find_package(Qt6 6.8 REQUIRED COMPONENTS
    Core Gui Network Concurrent Qml Quick QuickControls2 Widgets)
find_package(Qt6 6.8 QUIET OPTIONAL_COMPONENTS
    Multimedia TextToSpeech Positioning DBus Test)

qt_standard_project_setup(REQUIRES 6.8)

# ── Vendored crypto (Argon2id + XChaCha20-Poly1305 for the app lock) ────────
add_library(monocypher STATIC third_party/monocypher/monocypher.c)
target_include_directories(monocypher PUBLIC third_party/monocypher)
set_target_properties(monocypher PROPERTIES C_STANDARD 99 AUTOMOC OFF)

# ── Core: protocol, state, mesh. No QML, so the tests link it directly. ─────
qt_add_library(talos_core STATIC
    src/core/Profile.h src/core/Profile.cpp
    src/core/SseParser.h
    src/core/BridgeClient.h src/core/BridgeClient.cpp
    src/core/Models.h src/core/Models.cpp
    src/core/Markdown.h src/core/Markdown.cpp
    src/core/Store.h src/core/Store.cpp
    src/core/SecretStore.h src/core/SecretStore.cpp
    src/core/Session.h src/core/Session.cpp
    src/core/MediaStore.h src/core/MediaStore.cpp
    src/core/BridgeLinks.h src/core/BridgeLinks.cpp
    src/core/AppLog.h src/core/AppLog.cpp
    src/core/Files.h src/core/Files.cpp
    src/core/Math.h src/core/Math.cpp
    src/core/Flow.h src/core/Flow.cpp
    src/core/Crypto.h src/core/Crypto.cpp
    src/mesh/DeviceExec.h src/mesh/DeviceExec.cpp
    src/mesh/MeshService.h src/mesh/MeshService.cpp
    src/mesh/Platform.h src/mesh/Platform.cpp
    src/mesh/SelfUpdate.h src/mesh/SelfUpdate.cpp
    src/mesh/ReleaseInstall.h src/mesh/ReleaseInstall.cpp
    src/mesh/ServiceInstall.h src/mesh/ServiceInstall.cpp
    src/mesh/Headless.h src/mesh/Headless.cpp
    src/mesh/ScreenControl.h src/mesh/ScreenControl.cpp
)
target_include_directories(talos_core PUBLIC src)
target_link_libraries(talos_core PUBLIC
    Qt6::Core Qt6::Gui Qt6::Network Qt6::Concurrent Qt6::Qml
    PRIVATE monocypher)
target_compile_definitions(talos_core PUBLIC
    TALOS_VERSION="${PROJECT_VERSION}"
    TALOS_UPDATE_REPO="${TALOS_UPDATE_REPO}"
    QT_NO_CAST_FROM_ASCII QT_NO_CAST_TO_ASCII)
if(TARGET Qt6::Positioning)
    target_link_libraries(talos_core PUBLIC Qt6::Positioning)
    target_compile_definitions(talos_core PUBLIC TALOS_HAVE_POSITIONING)
endif()
if(TARGET Qt6::DBus AND UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_libraries(talos_core PUBLIC Qt6::DBus)
    target_compile_definitions(talos_core PUBLIC TALOS_HAVE_DBUS)
endif()
if(APPLE AND NOT IOS)
    target_sources(talos_core PRIVATE src/mesh/ScreenControlMac.mm)
    set_source_files_properties(src/mesh/ScreenControlMac.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(talos_core PRIVATE
        "-framework Security" "-framework CoreFoundation" "-framework IOKit"
        "-framework SystemConfiguration" "-framework AppKit" "-framework ApplicationServices" "-framework Carbon")
endif()
if(WIN32)
    target_link_libraries(talos_core PRIVATE crypt32)
endif()

# ── App ─────────────────────────────────────────────────────────────────────
qt_add_executable(talos
    src/main.cpp
    src/app/App.h src/app/App.cpp
    src/app/AppLock.h src/app/AppLock.cpp
    src/app/Biometric.h src/app/Biometric.cpp
    src/app/Updater.h src/app/Updater.cpp
    src/app/Voice.h src/app/Voice.cpp
    src/app/Desktop.h src/app/Desktop.cpp
    src/app/CodeHighlighter.h src/app/CodeHighlighter.cpp
    src/app/IconItem.h src/app/IconItem.cpp
    src/app/NoNetwork.h src/app/NoNetwork.cpp
    src/app/FlowChartItem.h src/app/FlowChartItem.cpp
    src/app/GlobalShortcut.h src/app/GlobalShortcut.cpp
    src/app/FilePicker.h src/app/FilePicker.cpp
    src/app/LinuxTheme.h src/app/LinuxTheme.cpp
    src/app/TouchpadScroll.h src/app/TouchpadScroll.cpp
)

set(TALON_QML_SINGLETONS qml/Theme.qml)
set_source_files_properties(${TALON_QML_SINGLETONS} PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
file(GLOB_RECURSE TALON_QML_FILES RELATIVE ${CMAKE_CURRENT_SOURCE_DIR} CONFIGURE_DEPENDS qml/*.qml)
foreach(f ${TALON_QML_FILES})
    get_filename_component(alias ${f} NAME)
    set_source_files_properties(${f} PROPERTIES QT_RESOURCE_ALIAS ${alias})
endforeach()

qt_add_qml_module(talos
    URI Talos
    VERSION 1.0
    # Under the engine's default import path (qrc:/qt/qml/Talos), so the
    # module is found wherever the program is installed, not only when its
    # build directory happens to sit beside it.
    RESOURCE_PREFIX /qt/qml
    QML_FILES ${TALON_QML_FILES}
)

target_include_directories(talos PRIVATE src)
target_link_libraries(talos PRIVATE
    talos_core Qt6::Quick Qt6::QuickControls2 Qt6::Widgets)
if(APPLE AND NOT IOS)
    target_sources(talos PRIVATE
        src/app/BiometricMac.mm
        src/app/DesktopMac.h src/app/DesktopMac.mm)
    set_source_files_properties(src/app/BiometricMac.mm src/app/DesktopMac.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(talos PRIVATE
        "-framework Carbon" "-framework LocalAuthentication" "-framework UserNotifications")
endif()
if(ANDROID AND Qt6_VERSION VERSION_LESS 6.9)
    # Without SafeArea the app is drawn under the status bar, the navigation
    # bar and the keyboard, with nothing to say where they are.
    message(FATAL_ERROR "Android builds need Qt 6.9 or later (found ${Qt6_VERSION})")
endif()
if(ANDROID)
    # QtAndroidPrivate::startActivity, for the system speech recogniser.
    if(NOT TARGET Qt6::CorePrivate)
        find_package(Qt6 REQUIRED COMPONENTS CorePrivate)
    endif()
    target_link_libraries(talos PRIVATE Qt6::CorePrivate)

    # Qt has no TLS of its own on Android: it loads these two at run time,
    # and without them the app can neither make an https connection nor open
    # a client certificate. packaging/android/build-openssl.sh builds them.
    set(TALOS_ANDROID_OPENSSL_DIR "${CMAKE_SOURCE_DIR}/build-openssl/${ANDROID_ABI}"
        CACHE PATH "Directory holding libssl_3.so and libcrypto_3.so for the target ABI")
    foreach(lib libcrypto_3.so libssl_3.so)
        if(NOT EXISTS "${TALOS_ANDROID_OPENSSL_DIR}/${lib}")
            message(FATAL_ERROR
                "${lib} is missing from ${TALOS_ANDROID_OPENSSL_DIR}. "
                "Run packaging/android/build-openssl.sh, or set TALOS_ANDROID_OPENSSL_DIR.")
        endif()
        set_property(TARGET talos APPEND PROPERTY
            QT_ANDROID_EXTRA_LIBS "${TALOS_ANDROID_OPENSSL_DIR}/${lib}")
    endforeach()

    # Only the plugins the app can load go into the package. Left to
    # itself the packager takes every plugin of every module in reach:
    # text-to-speech links Qt Multimedia, and with that came a whole FFmpeg
    # (some 17 MB) the app never plays anything through, along with the QML
    # debugger and position sources for receivers on a serial port.
    qt_import_plugins(talos
        EXCLUDE_BY_TYPE multimedia qmltooling
        EXCLUDE Qt6::QTextToSpeechMockPlugin
                Qt6::QGeoPositionInfoSourceFactoryNmeaPlugin
                Qt6::QGeoPositionInfoSourceFactoryPollPlugin)
endif()
# The ring is synthesised and played through Qt Multimedia on desktop;
# Android uses the phone's own ringtone instead.
if(TARGET Qt6::Multimedia AND NOT ANDROID)
    target_link_libraries(talos PRIVATE Qt6::Multimedia)
    target_compile_definitions(talos PRIVATE TALOS_HAVE_MULTIMEDIA)
endif()
if(TARGET Qt6::TextToSpeech)
    target_link_libraries(talos PRIVATE Qt6::TextToSpeech)
    target_compile_definitions(talos PRIVATE TALOS_HAVE_TTS)
endif()

# Translations: compiled into the program, so a package is still one file.
# Without Qt's linguist tools the app simply ships in English.
find_package(Qt6 QUIET OPTIONAL_COMPONENTS LinguistTools)
if(TARGET Qt6::lrelease)
    qt_add_translations(TARGETS talos
        TS_FILES i18n/talos_es.ts i18n/talos_hi.ts
        RESOURCE_PREFIX /i18n
        LUPDATE_OPTIONS -no-obsolete -locations none)
else()
    message(STATUS "Qt linguist tools not found: building without translations")
endif()

# QML is shipped as bytecode, not compiled to C++. The compiled form calls
# into Qt's private API, which ties a binary to one exact Qt build; bytecode
# only needs the public one, so the same package keeps working when the
# distribution updates Qt.
set_target_properties(talos PROPERTIES QT_QMLCACHEGEN_ARGUMENTS "--only-bytecode")


if(APPLE AND NOT IOS)
    # The oldest macOS the bundle says it runs on is the one it was built
    # for. With no deployment target named, the compiler takes this Mac's
    # own version, so that is what the bundle must say too.
    if(CMAKE_OSX_DEPLOYMENT_TARGET)
        set(TALOS_MACOS_MINIMUM "${CMAKE_OSX_DEPLOYMENT_TARGET}")
    else()
        execute_process(COMMAND sw_vers -productVersion
            OUTPUT_VARIABLE TALOS_MACOS_MINIMUM OUTPUT_STRIP_TRAILING_WHITESPACE)
        string(REGEX MATCH "^[0-9]+\\.[0-9]+" TALOS_MACOS_MINIMUM "${TALOS_MACOS_MINIMUM}")
    endif()
    target_sources(talos PRIVATE packaging/macos/Talos.icns)
    set_source_files_properties(packaging/macos/Talos.icns PROPERTIES
        MACOSX_PACKAGE_LOCATION Resources)
    # Talos.app, as an app is named; the program inside goes by the same.
    set_target_properties(talos PROPERTIES OUTPUT_NAME Talos)
endif()

set_target_properties(talos PROPERTIES
    WIN32_EXECUTABLE TRUE
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_GUI_IDENTIFIER dev.talos.client
    MACOSX_BUNDLE_BUNDLE_NAME "Talos"
    MACOSX_BUNDLE_BUNDLE_VERSION ${PROJECT_VERSION}
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/Info.plist.in
    QT_ANDROID_PACKAGE_SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/android
    QT_ANDROID_PACKAGE_NAME ${TALOS_ANDROID_ID}
    QT_ANDROID_VERSION_NAME ${PROJECT_VERSION}
    QT_ANDROID_VERSION_CODE ${TALOS_ANDROID_VERSION_CODE}
    QT_ANDROID_TARGET_SDK_VERSION 37
    QT_ANDROID_MIN_SDK_VERSION 28
)

include(GNUInstallDirs)
if(NOT ANDROID)
    install(TARGETS talos
        BUNDLE DESTINATION .
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(UNIX AND NOT APPLE AND NOT ANDROID)
    install(FILES packaging/linux/dev.talos.client.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES assets/talos.svg
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
        RENAME dev.talos.client.svg)
endif()

# ── Tests ───────────────────────────────────────────────────────────────────
if(TALOS_BUILD_TESTS AND TARGET Qt6::Test AND NOT ANDROID)
    enable_testing()
    add_executable(talos_tests tests/tst_core.cpp)
    set_target_properties(talos_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    if(MSVC)
        target_link_options(talos_tests PRIVATE /SUBSYSTEM:CONSOLE)
    endif()
    target_link_libraries(talos_tests PRIVATE talos_core Qt6::Test)
    target_compile_definitions(talos_tests PRIVATE
        TALOS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME talos_tests COMMAND talos_tests)

    # Touchpad scrolling against a real Flickable, without a display.
    add_executable(talos_scroll_tests tests/tst_scroll.cpp src/app/TouchpadScroll.cpp)
    set_target_properties(talos_scroll_tests PROPERTIES WIN32_EXECUTABLE FALSE)
    target_include_directories(talos_scroll_tests PRIVATE src)
    target_link_libraries(talos_scroll_tests PRIVATE Qt6::Quick Qt6::Test)
    add_test(NAME talos_scroll_tests COMMAND talos_scroll_tests)
    set_tests_properties(talos_scroll_tests PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
endif()
