#pragma once
// Window accessors that differ between Hyprland versions. 0.57 split CWindow
// into a backend (X11/Wayland), metadata and presentation; 0.56 kept these as
// members. main.cpp uses only these helpers, so it reads the same on both.
//
// Include after Window.hpp. Uses only public API on 0.57.

#ifdef XCSD_HYPRLAND_057
namespace XcsdCompat {
    // The X11 window ID, set when the backend is created (CreateNotify, before map).
    inline std::optional<xcb_window_t> x11id(const PHLWINDOW& w) {
        if (!w || !w->backend().isX11())
            return std::nullopt;
        return sc<xcb_window_t>(w->backend().clientID().id);
    }
    inline const std::string& title(const PHLWINDOW& w) {
        return w->metadata().title();
    }
    inline bool mapped(const PHLWINDOW& w) {
        return w->mapped();
    }
    inline bool overrideRedirect(const PHLWINDOW& w) {
        return w->backend().isX11() && w->backend().traits().overrideRedirect;
    }
    inline void refreshDecorations(const PHLWINDOW& w) {
        w->presentation().refreshValues();
    }
    // A suppress_event = "maximize" window rule applies to this window.
    inline bool suppressesMaximize(const PHLWINDOW& w) {
        return w->fullscreenPolicy().requestSuppression().maximize;
    }
    // Set _NET_WM_STATE_MAXIMIZED_* on the X11 window (no-op when unchanged).
    // Hyprland has this setter but never calls it.
    inline void reportMaximized(const PHLWINDOW& w, bool maximized) {
        if (w->backend().isX11())
            w->backend().setMaximized(maximized);
    }
    // Announce a client's minimize request exactly as Hyprland does for one
    // from a foreign-toplevel client: socket2 "minimized" and the event bus
    // (Lua hl.on("window.minimize")). Hyprland itself drops X11 iconify
    // requests; what minimizing means is left to the desktop's config.
    inline bool requestMinimize(const PHLWINDOW& w) {
        IPC::Socket2::sock()->postEvent({.event = "minimized", .data = std::format("{:x},1", rc<uintptr_t>(w.get()))});
        Event::bus()->m_events.window.minimize.emit(w, true);
        return true;
    }
    // _NET_WM_STATE_HIDDEN and Hyprland's own record of it (which also makes
    // its later WM_STATE writes, on remap, say Iconic). WM_STATE is main.cpp's.
    constexpr bool MINIMIZE_SUPPORTED = true;
    // A special workspace not shown on any monitor: where a minimized window waits.
    inline bool hiddenSpecial(const PHLWORKSPACE& ws) {
        return ws && ws->type() == Workspace::eWorkspaceType::SPECIAL && !ws->visible();
    }
    inline PHLWORKSPACE workspace(const PHLWINDOW& w) {
        return w->m_workspace;
    }
    // _NET_WM_PING (Hyprland answers at once for apps without it); pong is
    // emitted for the latest ping only.
    inline void ping(const PHLWINDOW& w) {
        w->backend().ping();
    }
    template <typename F>
    inline CHyprSignalListener listenPong(const PHLWINDOW& w, F&& fn) {
        return w->backend().m_events.pong.listen(std::forward<F>(fn));
    }
    inline void reportHidden(const PHLWINDOW& w, bool hidden) {
        if (w->backend().isX11())
            w->backend().setMinimized(hidden);
    }
}
#else
namespace XcsdCompat {
    inline std::optional<xcb_window_t> x11id(const PHLWINDOW& w) {
        const auto xs = w ? w->m_xwaylandSurface.lock() : nullptr;
        if (!xs)
            return std::nullopt;
        return xs->m_xID;
    }
    inline const std::string& title(const PHLWINDOW& w) {
        return w->m_title;
    }
    inline bool mapped(const PHLWINDOW& w) {
        return w->m_isMapped;
    }
    inline bool overrideRedirect(const PHLWINDOW& w) {
        return w->isX11OverrideRedirect();
    }
    inline void refreshDecorations(const PHLWINDOW& w) {
        w->updateDecorationValues();
    }
    inline bool suppressesMaximize(const PHLWINDOW& w) {
        return w->m_suppressedEvents & Desktop::View::SUPPRESS_MAXIMIZE;
    }
    // As 0.57's CX11Backend::setMaximized: the flag, then resend the state.
    inline void reportMaximized(const PHLWINDOW& w, bool maximized) {
        const auto xs = w ? w->m_xwaylandSurface.lock() : nullptr;
        if (!xs || xs->m_maximized == maximized)
            return;
        xs->m_maximized = maximized;
        xs->setFullscreen(xs->m_fullscreen);
    }
    // 0.56 has no window.minimize event to announce a request on.
    inline bool requestMinimize(const PHLWINDOW&) {
        return false;
    }
    // 0.56 has no minimize event, so the minimize path (and these) never runs.
    constexpr bool MINIMIZE_SUPPORTED = false;
    inline bool hiddenSpecial(const PHLWORKSPACE&) {
        return false;
    }
    inline PHLWORKSPACE workspace(const PHLWINDOW&) {
        return nullptr;
    }
    inline void ping(const PHLWINDOW&) {}
    template <typename F>
    inline CHyprSignalListener listenPong(const PHLWINDOW&, F&&) {
        return nullptr;
    }
    inline void reportHidden(const PHLWINDOW& w, bool hidden) {
        if (const auto xs = w ? w->m_xwaylandSurface.lock() : nullptr)
            xs->setMinimized(hidden);
    }
}
#endif
