# Sync plugins (docs/DEVELOPMENT.md 3.99): manifests, installed packages, the QuickJS runtime and its host API. Core
# only (no UI, no app state): the app's sync runner and settings page use it.
add_library(st_plugins STATIC
    Host.cpp Host.h
    Manifest.cpp Manifest.h
    Runtime.cpp Runtime.h
    SettingsForm.cpp SettingsForm.h
    Store.cpp Store.h
    WebView.cpp WebView.h
    Zip.cpp Zip.h
)
target_link_libraries(st_plugins PUBLIC st_core PRIVATE quickjs_ng)
