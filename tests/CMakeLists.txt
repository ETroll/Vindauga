qt_add_executable(test_smoke test_smoke.cpp)
target_link_libraries(test_smoke PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME smoke COMMAND test_smoke)

qt_add_executable(test_feedparser test_feedparser.cpp)
target_link_libraries(test_feedparser PRIVATE vindauga_core Qt6::Test Qt6::Core)
target_compile_definitions(test_feedparser PRIVATE FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME feedparser COMMAND test_feedparser)

qt_add_executable(test_authmanager test_authmanager.cpp)
target_link_libraries(test_authmanager PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME authmanager COMMAND test_authmanager)

qt_add_executable(test_feedclient test_feedclient.cpp)
target_link_libraries(test_feedclient PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME feedclient COMMAND test_feedclient)

qt_add_executable(test_feedcache test_feedcache.cpp)
target_link_libraries(test_feedcache PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME feedcache COMMAND test_feedcache)

qt_add_executable(test_appsettings test_appsettings.cpp)
target_link_libraries(test_appsettings PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME appsettings COMMAND test_appsettings)

qt_add_executable(test_connectionstore test_connectionstore.cpp)
target_link_libraries(test_connectionstore PRIVATE vindauga_core Qt6::Test Qt6::Core)
target_compile_definitions(test_connectionstore PRIVATE FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
add_test(NAME connectionstore COMMAND test_connectionstore)

qt_add_executable(test_pressedinputtracker test_pressedinputtracker.cpp)
target_link_libraries(test_pressedinputtracker PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME pressedinputtracker COMMAND test_pressedinputtracker)

qt_add_executable(test_keyboardcapturestate test_keyboardcapturestate.cpp)
target_link_libraries(test_keyboardcapturestate PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME keyboardcapturestate COMMAND test_keyboardcapturestate)

qt_add_executable(test_desktopfeatures test_desktopfeatures.cpp)
target_link_libraries(test_desktopfeatures PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME desktopfeatures COMMAND test_desktopfeatures)

qt_add_executable(test_logonidentity test_logonidentity.cpp)
target_link_libraries(test_logonidentity PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME logonidentity COMMAND test_logonidentity)

qt_add_executable(test_gatewayurlescape test_gatewayurlescape.cpp)
target_link_libraries(test_gatewayurlescape PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME gatewayurlescape COMMAND test_gatewayurlescape)

qt_add_executable(test_update test_update.cpp)
target_link_libraries(test_update PRIVATE vindauga_core Qt6::Test Qt6::Core)
add_test(NAME update COMMAND test_update)

if(VINDAUGA_WITH_RDP)
    qt_add_executable(test_rdpsession test_rdpsession.cpp)
    target_link_libraries(test_rdpsession PRIVATE vindauga_core Qt6::Test Qt6::Core)
    target_compile_definitions(test_rdpsession PRIVATE FIXTURES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")
    add_test(NAME rdpsession COMMAND test_rdpsession)

    # Tests AadWebAuthenticator against a locally simulated redirect; no real network
    # or MFA. Runs on the offscreen platform since there is no visible window.
    qt_add_executable(test_aadwebauthenticator test_aadwebauthenticator.cpp)
    target_link_libraries(test_aadwebauthenticator PRIVATE vindauga_ui Qt6::Test Qt6::Core)
    add_test(NAME aadwebauthenticator COMMAND test_aadwebauthenticator)

    # Pure logic (parse/compile/repair); no X server, but needs xkeyboard-config in
    # /usr/share/X11/xkb (skipped otherwise).
    qt_add_executable(test_x11keymapguard test_x11keymapguard.cpp)
    target_link_libraries(test_x11keymapguard PRIVATE vindauga_ui Qt6::Test Qt6::Core)
    add_test(NAME x11keymapguard COMMAND test_x11keymapguard)
    set_tests_properties(aadwebauthenticator PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")

    # Verifies only that RdpRenderNode's compiled .qsb shader resources exist and are
    # valid; the QRhi pipeline itself requires a GPU-backed session.
    qt_add_executable(test_rdprendernode test_rdprendernode.cpp)
    target_link_libraries(test_rdprendernode PRIVATE vindauga_ui Qt6::Test Qt6::Core Qt6::GuiPrivate)
    add_test(NAME rdprendernode COMMAND test_rdprendernode)
    set_tests_properties(rdprendernode PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
endif()
