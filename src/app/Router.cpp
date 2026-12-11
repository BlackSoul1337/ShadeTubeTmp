#include "app/Router.h"

namespace st::app {

namespace {

// "#play" on a list's or an artist's id asks the page to start playing once it has loaded. It is a one-time request:
// the history keeps the route without it, so Back / Forward and a rebuild (the phone layout switch) show the page
// without playing it again. Search queries are left alone ("#play" may be what the user typed).
bool takePlay(Route& r) {
    switch (r.kind) {
    case RouteKind::Album:
    case RouteKind::Playlist:
    case RouteKind::Liked:
    case RouteKind::Artist:
    case RouteKind::SmartList: break;
    default: return false;
    }
    const auto hash = r.id.find("#play");
    if (hash == std::string::npos) return false;
    r.id.resize(hash);
    return true;
}

} // namespace

void Router::navigate(const Route& requested, bool replace) {
    Route route = requested;
    const bool play = takePlay(route);
    // Play on the page that is already open: it is built again in place (to play), not pushed a second time.
    const bool again = play && route == current();
    if (route == current() && !replace && !again) {
        // Re-selecting the current page scrolls it to the top.
        if (currentPage) {
            if (auto* p = currentPage()) p->restoreScroll(0);
        }
        return;
    }
    if (currentPage) {
        if (auto* p = currentPage()) history_[index_].scroll = p->scrollOffset();
    }
    const float keep = again ? history_[index_].scroll : 0;
    if (again) replace = true;
    change_ = {current(), route, replace ? Nav::Replace : Nav::Push};
    if (replace) {
        history_[index_] = {route, keep};
    } else {
        history_.resize(index_ + 1);
        history_.push_back({route, 0});
        ++index_;
        if (history_.size() > 64) {   // bounded history
            history_.erase(history_.begin());
            --index_;
        }
    }
    show(play ? requested : route, keep);
}

void Router::back() {
    if (!canBack()) return;
    if (currentPage) {
        if (auto* p = currentPage()) history_[index_].scroll = p->scrollOffset();
    }
    change_ = {current(), history_[index_ - 1].route, Nav::Back};
    --index_;
    show(history_[index_].route, history_[index_].scroll);
}

void Router::forward() {
    if (!canForward()) return;
    if (currentPage) {
        if (auto* p = currentPage()) history_[index_].scroll = p->scrollOffset();
    }
    change_ = {current(), history_[index_ + 1].route, Nav::Forward};
    ++index_;
    show(history_[index_].route, history_[index_].scroll);
}

void Router::show(Route build, float scroll) {
    auto page = factory_(build);
    if (!page) return;
    Page* raw = page.get();
    if (onShow) onShow(std::move(page));
    if (scroll > 0) raw->restoreScroll(scroll);
    raw->onShown();
    if (onChanged) onChanged();
}

} // namespace st::app
