# UI layer: Qt Quick / QML. QML module URI "Vindauga"; C++ types are exposed to QML
# via QML_ELEMENT.
qt_add_library(vindauga_ui STATIC)

target_link_libraries(vindauga_ui PUBLIC
    vindauga_core
    Qt6::Quick Qt6::Qml Qt6::QuickControls2
)
target_include_directories(vindauga_ui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/backend)
target_compile_definitions(vindauga_ui PUBLIC VINDAUGA_VERSION="${PROJECT_VERSION}")

set(VINDAUGA_UI_SOURCES
    backend/AppController.h
    backend/AppController.cpp
    backend/ConnectionListModel.h
    backend/ConnectionListModel.cpp
    backend/ResourceListModel.h
    backend/ResourceListModel.cpp
    backend/UpdateController.h
    backend/UpdateController.cpp
)

# AadWebAuthenticator needs Qt6::WebEngineQuick; these sources are only built when
# VINDAUGA_WITH_RDP is ON.
if(VINDAUGA_WITH_RDP)
    list(APPEND VINDAUGA_UI_SOURCES
        backend/AadWebAuthenticator.h
        backend/AadWebAuthenticator.cpp
        backend/CertificateTrustDialog.h
        backend/CertificateTrustDialog.cpp
        backend/RdstlsCredentialDialog.h
        backend/RdstlsCredentialDialog.cpp
        backend/KeyboardCapture.h
        backend/KeyboardCapture.cpp
        backend/RdpItem.h
        backend/RdpItem.cpp
        backend/RdpRenderNode.h
        backend/RdpRenderNode.cpp
        backend/X11KeymapGuard.h
        backend/X11KeymapGuard.cpp
    )
    target_link_libraries(vindauga_ui PUBLIC Qt6::WebEngineQuick)
    # X11KeymapGuard: libxkbcommon (the same library Chromium compiles keymaps with) and
    # libxcb (to read/write _XKB_RULES_NAMES on the root window). Both are already hard
    # runtime dependencies of Qt Gui / the xcb plugin; only the build-time headers are
    # new. PkgConfig is found in the top-level CMakeLists.
    pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
    pkg_check_modules(XCB REQUIRED IMPORTED_TARGET xcb)
    target_link_libraries(vindauga_ui PRIVATE PkgConfig::XKBCOMMON PkgConfig::XCB)
    # KeyboardCapture: the keyboard-shortcuts-inhibit Wayland protocol, which Qt does not
    # implement. libwayland-client is already a runtime dependency of Qt's Wayland plugin;
    # only the headers and wayland-scanner (same package) are new at build time.
    pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
    target_link_libraries(vindauga_ui PRIVATE PkgConfig::WAYLAND_CLIENT)
    find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
    set(INHIBIT_XML ${CMAKE_CURRENT_SOURCE_DIR}/protocols/keyboard-shortcuts-inhibit-unstable-v1.xml)
    set(INHIBIT_OUT ${CMAKE_CURRENT_BINARY_DIR}/protocols/keyboard-shortcuts-inhibit-unstable-v1)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/protocols)
    add_custom_command(
        OUTPUT ${INHIBIT_OUT}-client-protocol.h ${INHIBIT_OUT}-protocol.c
        COMMAND ${WAYLAND_SCANNER} client-header ${INHIBIT_XML} ${INHIBIT_OUT}-client-protocol.h
        COMMAND ${WAYLAND_SCANNER} private-code ${INHIBIT_XML} ${INHIBIT_OUT}-protocol.c
        DEPENDS ${INHIBIT_XML}
        VERBATIM
    )
    target_sources(vindauga_ui PRIVATE
        ${INHIBIT_OUT}-client-protocol.h ${INHIBIT_OUT}-protocol.c)
    target_include_directories(vindauga_ui PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/protocols)
    # RdpRenderNode uses QRhi/QSGRenderNode directly for partial GPU texture uploads;
    # <rhi/qrhi.h> requires Qt6::GuiPrivate.
    target_link_libraries(vindauga_ui PUBLIC Qt6::GuiPrivate)
endif()

# SessionPage.qml uses RdpItem, which only exists with VINDAUGA_WITH_RDP. That is the
# top-level default, and the rest of the GUI makes no sense without RDP support, so
# there is no conditional branch here.
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(vindauga_ui
    URI Vindauga
    VERSION 1.0
    QML_FILES
        qml/Theme.qml
        qml/Main.qml
        qml/ConnectionsPage.qml
        qml/SessionPage.qml
        qml/SessionToolbar.qml
        qml/SettingsPage.qml
        qml/UpdateBanner.qml
        qml/DButton.qml
        qml/DSwitch.qml
        qml/SvgIcon.qml
        qml/SettingsSection.qml
        qml/SettingsRow.qml
    SOURCES
        ${VINDAUGA_UI_SOURCES}
)

# Compiles rdprender.vert/.frag to portable .qsb bytecode with the same GLSL target
# versions ("300 es,130") as Qt's "Scene Graph - Custom QSGRenderNode" example. BASE is
# set so the resource path becomes ":/vindauga/shaders/rdprender.vert.qsb" rather than
# repeating the "backend/shaders/" prefix.
if(VINDAUGA_WITH_RDP)
    qt6_add_shaders(vindauga_ui "rdp_shaders"
        GLSL "300 es,130"
        PREFIX "/vindauga/shaders"
        BASE "backend/shaders"
        FILES
            "backend/shaders/rdprender.vert"
            "backend/shaders/rdprender.frag"
    )
endif()
