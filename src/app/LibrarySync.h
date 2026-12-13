#pragma once
// The library sync outbox in the app (docs/DEVELOPMENT.md 3.98): owns the one app::libsync::Outbox, loads and saves
// sync-outbox.json in the data folder and wires app::Library's records into it. The plugins that take the events
// (app/plugins) and the runner that hands them out come on top of this.
//
// UI thread only.
#include "app/SyncOutbox.h"

#include <cstdint>
#include <functional>

namespace st::app::libsync {

// The outbox (nullptr before initLibrarySync()).
Outbox* outbox();
// Wall-clock unix milliseconds (the outbox's clock).
int64_t nowMs();
// The outbox changed (new events, a plugin's answer): saved at the next housekeeping tick.
void markDirty();
// Called after the library recorded new events (the sync runner debounces on it).
void onRecorded(std::function<void()> fn);

} // namespace st::app::libsync
