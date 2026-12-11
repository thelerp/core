cmake_minimum_required(VERSION 3.21)
project(SettingsCore VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Qt6 6.4 REQUIRED COMPONENTS Core Gui Quick Qml Network DBus)
find_package(Qt6 QUIET COMPONENTS GuiPrivate)
find_package(ZLIB REQUIRED)
qt_standard_project_setup(REQUIRES 6.4)

include(GNUInstallDirs)

set(SETTINGSCORE_QML_INSTALL_DIR
    "${CMAKE_INSTALL_LIBDIR}/lerp/qml"
    CACHE STRING "Install directory for SettingsCore/Lerp* QML modules (relative to CMAKE_INSTALL_PREFIX or absolute)")

option(SETTINGSCORE_BUILD_TESTS "Build the SettingsCore QtTest suites" ON)
option(SETTINGSCORE_INSTALL_SYSHELPER "Install lerp-syshelper D-Bus and Polkit files" OFF)

set(SETTINGSCORE_SCHEMA_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/../qml/LerpCore/settings/schema"
    CACHE PATH "Directory containing defaults.json and schema.json")

foreach(file defaults.json schema.json)
    if(NOT EXISTS "${SETTINGSCORE_SCHEMA_DIR}/${file}")
        message(FATAL_ERROR "SettingsCore: missing ${SETTINGSCORE_SCHEMA_DIR}/${file}")
    endif()
endforeach()

file(READ "${SETTINGSCORE_SCHEMA_DIR}/defaults.json" SETTINGSCORE_DEFAULTS_JSON)
file(READ "${SETTINGSCORE_SCHEMA_DIR}/schema.json" SETTINGSCORE_SCHEMA_JSON)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${SETTINGSCORE_SCHEMA_DIR}/defaults.json"
    "${SETTINGSCORE_SCHEMA_DIR}/schema.json")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/EmbeddedData.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/EmbeddedData.h"
    @ONLY)
include(cmake/GenerateSchemaKeys.cmake)

# Resolve each backing library beside its QML plugin so staged builds work via
# QML_IMPORT_PATH without LD_LIBRARY_PATH.
function(lerp_stage_qml_backing target)
    set_target_properties(${target} ${target}plugin PROPERTIES
        BUILD_RPATH "$ORIGIN"
        INSTALL_RPATH "$ORIGIN"
        BUILD_WITH_INSTALL_RPATH ON
    )
    add_custom_command(TARGET ${target}plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${target}>"
            "$<TARGET_FILE_DIR:${target}plugin>/$<TARGET_FILE_NAME:${target}>"
    )
endfunction()

add_library(settings_core STATIC
    src/Defaults.cpp
    src/Defaults.h
    src/Json.cpp
    src/Json.h
    src/Schema.cpp
    src/Schema.h
    src/SettingsFile.cpp
    src/SettingsFile.h
)
target_include_directories(settings_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_BINARY_DIR}"
)
target_link_libraries(settings_core PUBLIC Qt6::Core)

qt_add_qml_module(settingscore
    URI SettingsCore
    VERSION 1.0
    SOURCES
        src/SettingsStore.cpp
        src/SettingsStore.h
        src/StateStore.cpp
        src/StateStore.h
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/SettingsCore"
)
target_link_libraries(settingscore PRIVATE settings_core Qt6::Qml Qt6::DBus)
lerp_stage_qml_backing(settingscore)

add_library(lerpfiles_common OBJECT
    src/FileUtils.cpp
    src/FileUtils.h
    src/ThemeIconCache.cpp
    src/ThemeIconCache.h
)
target_include_directories(lerpfiles_common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lerpfiles_common PUBLIC Qt6::Core Qt6::Gui)

add_library(lerp_clear_icon OBJECT
    src/ClearIconBuilder.cpp
    src/ClearIconBuilder.h
    src/clear/ClearIconRenderer.cpp
    src/clear/ClearIconRenderer.h
    src/clear/ClearThemeDiscovery.cpp
    src/clear/ClearThemeDiscovery.h
    src/clear/IconLayerSplitter.cpp
    src/clear/IconLayerSplitter.h
    src/clear/IconMaskOps.cpp
    src/clear/IconMaskOps.h
    src/clear/SvgLayerTree.cpp
    src/clear/SvgLayerTree.h
)
target_include_directories(lerp_clear_icon PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lerp_clear_icon PUBLIC Qt6::Core Qt6::Gui)

qt_add_qml_module(lerpfiles
    URI LerpFiles
    VERSION 1.0
    SOURCES
        src/PathInfo.cpp
        src/PathInfo.h
        src/PosixHelpers.h
        src/Thumbnails.cpp
        src/Thumbnails.h
        src/DesktopFiles.cpp
        src/DesktopFiles.h
        src/XdgDirs.cpp
        src/XdgDirs.h
        src/Trash.cpp
        src/Trash.h
        src/AtomicFile.cpp
        src/AtomicFile.h
        src/IconCache.cpp
        src/IconCache.h
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpFiles"
)
target_include_directories(lerpfiles PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lerpfiles PRIVATE lerpfiles_common Qt6::Core Qt6::Gui Qt6::Qml ZLIB::ZLIB)
lerp_stage_qml_backing(lerpfiles)

# Staged beside LerpFiles so module installation copies it without a second step.
qt_add_executable(lerp-icon-cache
    src/iconcache_main.cpp
)
target_include_directories(lerp-icon-cache PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lerp-icon-cache PRIVATE lerpfiles_common lerp_clear_icon Qt6::Core Qt6::Gui)
set_target_properties(lerp-icon-cache PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpFiles"
)
install(TARGETS lerp-icon-cache RUNTIME DESTINATION "${SETTINGSCORE_QML_INSTALL_DIR}/LerpFiles" COMPONENT Runtime)

qt_add_qml_module(lerpplugins
    URI LerpPlugins
    VERSION 1.0
    SOURCES
        src/PluginScanner.cpp
        src/PluginScanner.h
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpPlugins"
)
target_include_directories(lerpplugins PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(lerpplugins PRIVATE Qt6::Core Qt6::Qml)
lerp_stage_qml_backing(lerpplugins)

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(WAYLAND_CLIENT QUIET IMPORTED_TARGET wayland-client)
    pkg_check_modules(GIO QUIET IMPORTED_TARGET gio-2.0)
    pkg_check_modules(GIO_UNIX QUIET IMPORTED_TARGET gio-unix-2.0)
    pkg_check_modules(LIBPULSE QUIET IMPORTED_TARGET libpulse)
    pkg_check_modules(CUPS QUIET IMPORTED_TARGET cups)
    pkg_check_modules(SANE QUIET IMPORTED_TARGET sane-backends)
    pkg_check_modules(ALPM QUIET IMPORTED_TARGET libalpm)
    pkg_check_modules(FLATPAK QUIET IMPORTED_TARGET flatpak)
    pkg_check_modules(AVCODEC QUIET IMPORTED_TARGET libavcodec libavutil)
endif()
find_program(WAYLAND_SCANNER wayland-scanner)

set(LERP_BLUR_PROTO_SOURCES)
if(TARGET PkgConfig::WAYLAND_CLIENT AND WAYLAND_SCANNER AND TARGET Qt6::GuiPrivate)
    set(LERP_BLUR_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/lerp-blur-v1.xml")
    set(LERP_BLUR_HDR "${CMAKE_CURRENT_BINARY_DIR}/lerp-blur-v1-client-protocol.h")
    set(LERP_BLUR_SRC "${CMAKE_CURRENT_BINARY_DIR}/lerp-blur-v1-protocol.c")
    add_custom_command(
        OUTPUT "${LERP_BLUR_HDR}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${LERP_BLUR_XML}" "${LERP_BLUR_HDR}"
        DEPENDS "${LERP_BLUR_XML}"
        VERBATIM
    )
    add_custom_command(
        OUTPUT "${LERP_BLUR_SRC}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${LERP_BLUR_XML}" "${LERP_BLUR_SRC}"
        DEPENDS "${LERP_BLUR_XML}"
        VERBATIM
    )
    set(LERP_BLUR_PROTO_SOURCES "${LERP_BLUR_HDR}" "${LERP_BLUR_SRC}")
endif()

set(LERP_DATA_CONTROL_PROTO_SOURCES)
if(TARGET PkgConfig::WAYLAND_CLIENT AND WAYLAND_SCANNER)
    foreach(_proto IN ITEMS ext-data-control-v1 wlr-data-control-unstable-v1)
        set(_xml "${CMAKE_CURRENT_SOURCE_DIR}/protocols/${_proto}.xml")
        set(_hdr "${CMAKE_CURRENT_BINARY_DIR}/${_proto}-client-protocol.h")
        set(_src "${CMAKE_CURRENT_BINARY_DIR}/${_proto}-protocol.c")
        add_custom_command(
            OUTPUT "${_hdr}"
            COMMAND "${WAYLAND_SCANNER}" client-header "${_xml}" "${_hdr}"
            DEPENDS "${_xml}"
            VERBATIM
        )
        add_custom_command(
            OUTPUT "${_src}"
            COMMAND "${WAYLAND_SCANNER}" private-code "${_xml}" "${_src}"
            DEPENDS "${_xml}"
            VERBATIM
        )
        list(APPEND LERP_DATA_CONTROL_PROTO_SOURCES "${_hdr}" "${_src}")
    endforeach()
endif()

qt_add_qml_module(lerpsystem
    URI LerpSystem
    VERSION 1.0
    SOURCES
        src/AsyncTask.h
        src/KeyedListModel.h
        src/PortalSettings.cpp
        src/PortalSettings.h
        src/PortalDialogs.cpp
        src/PortalDialogs.h
        src/Brightness.cpp
        src/Brightness.h
        src/CapsLock.cpp
        src/CapsLock.h
        src/SystemInhibitor.cpp
        src/SystemInhibitor.h
        src/HyprlandRequest.cpp
        src/HyprlandRequest.h
        src/NetworkHelpers.cpp
        src/NetworkHelpers.h
        src/ThemeSync.cpp
        src/ThemeSync.h
        src/ProcessInfo.cpp
        src/ProcessInfo.h
        src/BackdropShape.cpp
        src/BackdropShape.h
        src/DBusHelpers.h
        src/DlopenHelpers.h
        src/HyprIpcHelpers.h
        src/PosixHelpers.h
        src/GSettingsBridge.cpp
        src/GSettingsBridge.h
        src/SystemInfo.cpp
        src/SystemInfo.h
        src/ClipboardBridge.cpp
        src/ClipboardBridge.h
        src/UDisks2Bridge.cpp
        src/UDisks2Bridge.h
        src/ImeBridge.cpp
        src/ImeBridge.h
        src/RecorderBridge.cpp
        src/RecorderBridge.h
        ${LERP_BLUR_PROTO_SOURCES}
        ${LERP_DATA_CONTROL_PROTO_SOURCES}
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpSystem"
)
target_include_directories(lerpsystem PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(lerpsystem PRIVATE Qt6::Core Qt6::Gui Qt6::Quick Qt6::DBus Qt6::Network Qt6::Qml ${CMAKE_DL_LIBS})
if(TARGET PkgConfig::WAYLAND_CLIENT)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_WAYLAND_CLIENT=1)
    target_link_libraries(lerpsystem PRIVATE PkgConfig::WAYLAND_CLIENT)
endif()
if(TARGET PkgConfig::GIO)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_GIO=1)
    target_link_libraries(lerpsystem PRIVATE PkgConfig::GIO)
endif()
if(TARGET PkgConfig::GIO_UNIX)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_GIO_UNIX=1)
    target_link_libraries(lerpsystem PRIVATE PkgConfig::GIO_UNIX)
endif()
if(TARGET PkgConfig::LIBPULSE)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_PULSE=1)
    target_link_libraries(lerpsystem PRIVATE PkgConfig::LIBPULSE)
endif()
if(AVCODEC_FOUND)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_AVCODEC=1)
    target_include_directories(lerpsystem PRIVATE ${AVCODEC_INCLUDE_DIRS})
endif()
if(LERP_BLUR_PROTO_SOURCES)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_BLUR_PROTOCOL=1)
    target_link_libraries(lerpsystem PRIVATE Qt6::GuiPrivate)
endif()
if(LERP_DATA_CONTROL_PROTO_SOURCES)
    target_compile_definitions(lerpsystem PRIVATE LERP_HAVE_DATA_CONTROL=1)
endif()
lerp_stage_qml_backing(lerpsystem)

qt_add_qml_module(lerpsettingsbackend
    URI LerpSettingsBackend
    VERSION 1.0
    SOURCES
        src/SystemdBridge.cpp
        src/SystemdBridge.h
        src/AccountsBridge.cpp
        src/AccountsBridge.h
        src/NetworkBridge.cpp
        src/NetworkBridge.h
        src/SecurityBridge.cpp
        src/SecurityBridge.h
        src/PowerBridge.cpp
        src/PowerBridge.h
        src/PrintersBridge.cpp
        src/PrintersBridge.h
        src/A11yBridge.cpp
        src/A11yBridge.h
        src/UpdatesBridge.cpp
        src/UpdatesBridge.h
        src/ShortcutsBridge.cpp
        src/ShortcutsBridge.h
    OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpSettingsBackend"
)
target_include_directories(lerpsettingsbackend PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src" PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(lerpsettingsbackend PUBLIC lerpsystem PRIVATE Qt6::Core Qt6::Gui Qt6::DBus Qt6::Network Qt6::Qml ${CMAKE_DL_LIBS})
if(TARGET PkgConfig::GIO)
    target_compile_definitions(lerpsettingsbackend PRIVATE LERP_HAVE_GIO=1)
    target_link_libraries(lerpsettingsbackend PRIVATE PkgConfig::GIO)
endif()
if(CUPS_FOUND)
    target_compile_definitions(lerpsettingsbackend PRIVATE LERP_HAVE_CUPS=1)
    target_include_directories(lerpsettingsbackend PRIVATE ${CUPS_INCLUDE_DIRS})
endif()
if(SANE_FOUND)
    target_compile_definitions(lerpsettingsbackend PRIVATE LERP_HAVE_SANE=1)
    target_include_directories(lerpsettingsbackend PRIVATE ${SANE_INCLUDE_DIRS})
endif()
if(ALPM_FOUND)
    target_compile_definitions(lerpsettingsbackend PRIVATE LERP_HAVE_ALPM=1)
    target_include_directories(lerpsettingsbackend PRIVATE ${ALPM_INCLUDE_DIRS})
endif()
if(FLATPAK_FOUND)
    target_compile_definitions(lerpsettingsbackend PRIVATE LERP_HAVE_FLATPAK=1)
    target_include_directories(lerpsettingsbackend PRIVATE ${FLATPAK_INCLUDE_DIRS})
endif()
lerp_stage_qml_backing(lerpsettingsbackend)
set_target_properties(lerpsettingsbackend lerpsettingsbackendplugin PROPERTIES
    BUILD_RPATH "$ORIGIN:$ORIGIN/../LerpSystem"
    INSTALL_RPATH "$ORIGIN:$ORIGIN/../LerpSystem"
)

add_executable(lerp-syshelper
    syshelper/main.cpp
    syshelper/SysHelper.cpp
    syshelper/SysHelper.h
)
target_include_directories(lerp-syshelper PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/syshelper")
target_link_libraries(lerp-syshelper PRIVATE Qt6::Core Qt6::DBus)
set(LERP_SYSHELPER_EXEC "/usr/libexec/lerp-syshelper" CACHE STRING "Installed path for lerp-syshelper")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/syshelper/org.lerp.SysHelper.service.in"
    "${CMAKE_CURRENT_BINARY_DIR}/org.lerp.SysHelper.service"
    @ONLY)

if(SETTINGSCORE_INSTALL_SYSHELPER)
    install(TARGETS lerp-syshelper
        RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}")
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/syshelper/org.lerp.SysHelper.conf"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/dbus-1/system.d"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/syshelper/org.lerp.syshelper.policy"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/polkit-1/actions"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)

    set(_lerp_syshelper_exec_saved "${LERP_SYSHELPER_EXEC}")
    set(LERP_SYSHELPER_EXEC "${CMAKE_INSTALL_FULL_LIBEXECDIR}/lerp-syshelper")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/syshelper/org.lerp.SysHelper.service.in"
        "${CMAKE_CURRENT_BINARY_DIR}/syshelper-install/org.lerp.SysHelper.service"
        @ONLY)
    set(LERP_SYSHELPER_EXEC "${_lerp_syshelper_exec_saved}")
    unset(_lerp_syshelper_exec_saved)

    install(FILES "${CMAKE_CURRENT_BINARY_DIR}/syshelper-install/org.lerp.SysHelper.service"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/dbus-1/system-services"
        PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ)
endif()

install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/qml/SettingsCore"
                  "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpFiles"
                  "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpPlugins"
                  "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpSystem"
                  "${CMAKE_CURRENT_BINARY_DIR}/qml/LerpSettingsBackend"
        DESTINATION "${SETTINGSCORE_QML_INSTALL_DIR}"
        COMPONENT Runtime
        FILES_MATCHING
            PATTERN "qmldir"
            PATTERN "*.qmltypes"
            PATTERN "*.qml"
            PATTERN "*.qrc"
            PATTERN "*.so"
            PATTERN "*.dylib"
            PATTERN "*.dll")

if(SETTINGSCORE_BUILD_TESTS)
    enable_testing()
    find_package(Qt6 6.4 REQUIRED COMPONENTS Test)

    set(SETTINGSCORE_TESTS
        tst_defaults
        tst_overlays
        tst_settingsfile
        tst_store
        tst_state
        tst_qmlmodule
        tst_overlay_qml
    )

    foreach(test IN LISTS SETTINGSCORE_TESTS)
        add_executable(${test} "tests/${test}.cpp")
        target_link_libraries(${test} PRIVATE
            settingscore
            settings_core
            Qt6::DBus
            Qt6::Qml
            Qt6::Test
        )
        target_include_directories(${test} PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/src"
            "${CMAKE_CURRENT_BINARY_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests"
        )
        target_compile_definitions(${test} PRIVATE
            SETTINGSCORE_SCHEMA_DIR="${SETTINGSCORE_SCHEMA_DIR}"
            SETTINGSCORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
            SETTINGSCORE_QML_DIR="${CMAKE_CURRENT_BINARY_DIR}/qml"
            SETTINGSCORE_FACADE_FILE="${CMAKE_CURRENT_SOURCE_DIR}/../qml/LerpCore/Settings.qml"
            SETTINGSCORE_OVERLAY_CONSUMER="${CMAKE_CURRENT_SOURCE_DIR}/tests/overlay-consumer.qml"
        )
        add_test(NAME ${test} COMMAND ${test})
        set_tests_properties(${test} PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
            TIMEOUT 30)
    endforeach()

    add_executable(tst_pathinfo tests/tst_pathinfo.cpp)
    target_link_libraries(tst_pathinfo PRIVATE lerpfiles Qt6::Gui Qt6::Qml Qt6::Test)
    target_include_directories(tst_pathinfo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME tst_pathinfo COMMAND tst_pathinfo)
    set_tests_properties(tst_pathinfo PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 30)

    add_executable(tst_thumbnails tests/tst_thumbnails.cpp)
    target_link_libraries(tst_thumbnails PRIVATE lerpfiles Qt6::Gui Qt6::Qml Qt6::Test)
    target_include_directories(tst_thumbnails PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(tst_thumbnails PRIVATE
        SETTINGSCORE_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(NAME tst_thumbnails COMMAND tst_thumbnails)
    set_tests_properties(tst_thumbnails PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 120)

    add_executable(tst_iconcache
        tests/tst_iconcache.cpp
    )
    target_link_libraries(tst_iconcache PRIVATE lerpfiles lerp_clear_icon Qt6::Gui Qt6::Qml Qt6::Test)
    target_include_directories(tst_iconcache PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME tst_iconcache COMMAND tst_iconcache)
    set_tests_properties(tst_iconcache PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 60)

    add_executable(tst_pluginscan tests/tst_pluginscan.cpp)
    target_link_libraries(tst_pluginscan PRIVATE lerpplugins Qt6::Qml Qt6::Test)
    target_include_directories(tst_pluginscan PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME tst_pluginscan COMMAND tst_pluginscan)
    set_tests_properties(tst_pluginscan PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 30)

    add_executable(tst_desktop_files tests/tst_desktop_files.cpp)
    target_link_libraries(tst_desktop_files PRIVATE lerpfiles Qt6::Gui Qt6::Qml Qt6::Test)
    target_include_directories(tst_desktop_files PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    add_test(NAME tst_desktop_files COMMAND tst_desktop_files)
    set_tests_properties(tst_desktop_files PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 30)

    add_executable(tst_system
        tests/tst_system.cpp
        syshelper/SysHelper.cpp
        syshelper/SysHelper.h
    )
    target_link_libraries(tst_system PRIVATE lerpsettingsbackend lerpsystem Qt6::Gui Qt6::Quick Qt6::DBus Qt6::Network Qt6::Qml Qt6::Test)
    target_include_directories(tst_system PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/syshelper")
    add_test(NAME tst_system COMMAND tst_system)
    set_tests_properties(tst_system PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen"
        TIMEOUT 30)

    add_test(
        NAME tst_arch_contract
        COMMAND /bin/sh "${CMAKE_CURRENT_SOURCE_DIR}/tests/arch-contract.sh"
            "${CMAKE_CURRENT_BINARY_DIR}"
            "${CMAKE_CURRENT_SOURCE_DIR}/.."
    )
endif()
