# host.webview's platform views (app/PluginWebView_*.cpp, docs/DEVELOPMENT.md 3.99) against local test pages (no site
# on the internet is opened):
#   Linux: app/PluginWebView_linux.cpp (WebKitGTK 6.0); needs a display (CI: xvfb-run).
#   Windows: app/PluginWebView_win.cpp (WebView2); needs the WebView2 Runtime and a desktop session.
if(WIN32)
    add_executable(pluginwebview_test pluginwebview_test.cpp ${CMAKE_SOURCE_DIR}/src/app/PluginWebView_win.cpp)
    target_link_libraries(pluginwebview_test PRIVATE st_plugins st_core webview2 ole32 ws2_32)
    if(MSVC)
        # The WebView2 static loader is built with the release static CRT (as for the app).
        target_link_options(pluginwebview_test PRIVATE $<$<CONFIG:Debug>:/NODEFAULTLIB:libcmt>)
    endif()
    return()
endif()
pkg_check_modules(ST_PLUGIN_WEB REQUIRED IMPORTED_TARGET gtk4 webkitgtk-6.0)
add_executable(pluginwebview_test pluginwebview_test.cpp ${CMAKE_SOURCE_DIR}/src/app/PluginWebView_linux.cpp)
target_link_libraries(pluginwebview_test PRIVATE st_plugins st_core PkgConfig::ST_PLUGIN_WEB)
