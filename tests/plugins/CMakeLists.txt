# Sync plugins (src/plugins, core/Crypto, http::sendLimited; docs/DEVELOPMENT.md 3.99): manifests, installing from a
# folder and a .zip (unsafe paths refused), settings and storage, the QuickJS runtime (promises, deadlines, cancel,
# memory cap, no imports), host.http.fetch against a local server (allowed_domains on every redirect hop), crypto.
# Offline: everything runs in a temp folder and on 127.0.0.1.
add_executable(plugins_test plugins_test.cpp)
target_link_libraries(plugins_test PRIVATE st_plugins st_core)
target_compile_definitions(plugins_test PRIVATE ST_EXAMPLES_DIR="${PROJECT_SOURCE_DIR}/examples")
if(WIN32)
    target_link_libraries(plugins_test PRIVATE ws2_32)
else()
    target_link_libraries(plugins_test PRIVATE PkgConfig::ST_GLIB)   # ../common/TestPlatform.h
endif()
