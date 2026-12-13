# Library sync outbox (app/SyncOutbox, app/SyncPayload; docs/DEVELOPMENT.md 3.98): payloads, the per-plugin queue,
# backoff and retry_after_ms, dead letters, several plugins, external_id_updates merged into later batches, compaction,
# the JSON file. Standalone, offline.
add_executable(syncoutbox_test syncoutbox_test.cpp ${CMAKE_SOURCE_DIR}/src/app/SyncPayload.cpp
                               ${CMAKE_SOURCE_DIR}/src/app/SyncOutbox.cpp)
target_link_libraries(syncoutbox_test PRIVATE st_catalog st_core)
if(NOT WIN32)
    target_link_libraries(syncoutbox_test PRIVATE PkgConfig::ST_GLIB)   # ../common/TestPlatform.h
endif()
