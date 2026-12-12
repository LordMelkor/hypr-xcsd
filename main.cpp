// hypr-xcsd: native move/resize for XWayland windows that draw their own
// title bar ("client-side decorations"), and a tag so Omarchy's title bar can
// be hidden on them.
//
// Hyprland advertises _NET_WM_MOVERESIZE but CXWM::handleClientMessage drops
// it, so X11 apps (games and launchers, GTK/Qt/Electron under X11, ...) can't be dragged or
// resized by their own title bar and edges. Two X11 function hooks:
//
//   CXWM::handleClientMessage  _NET_WM_MOVERESIZE -> the same native drag that
//                              Wayland's xdg move/resize requests start.
//   CXWM::readProp             _MOTIF_WM_HINTS "no decorations" -> tag
//                              x11-csd (re-evaluated whenever the hint changes).
//
// The first hook also honours _NET_WM_STATE maximize from an x11-csd window
// that a suppress_event = "maximize" rule blocks, when it follows a click on
// that window: the hidden server bar was its only other maximize control.
// x11-csd windows are told when they are maximized (Hyprland never reports
// it to X11 apps), so their own button can show and request restore.
//
// Likewise an x11-csd window's own minimize button (ICCCM WM_CHANGE_STATE
// IconicState), which Hyprland drops, is announced as Hyprland's standard
// minimize request (socket2 "minimized", Lua window.minimize) when it follows
// a click on the focused window. The desktop's config decides what minimizing
// does; xcsd.lua routes it to Omarchy's minimize-to-dock. While the window
// then waits on a special workspace the app is told it is iconic, so toolkits
// that latch their own minimize (Qt) can minimize again after a restore.
//
// Drag state lives in Hyprland's drag controller. The plugin-owned x11-csd
// tag mirrors explicit Motif no-decoration hints, never move/resize capability.
// A cancellable Wayland idle source drains X events after the load sweep.
// Init fails closed (throws, so
// Hyprland unloads us) unless all required hooks resolve uniquely and install.

#include <hyprland/src/plugins/PluginAPI.hpp>
#include <hyprland/src/xwayland/XSurface.hpp>
#include <hyprland/src/xwayland/XWM.hpp>

#include <hyprland/src/xwayland/XWayland.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
// Hyprland 0.57 moved Window.hpp into view/window/ and split CWindow into a
// backend, metadata and presentation (see compat.hpp).
#if __has_include(<hyprland/src/desktop/view/window/Window.hpp>)
#define XCSD_HYPRLAND_057
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/desktop/view/window/WindowMetadata.hpp>
#include <hyprland/src/desktop/view/window/WindowFullscreenPolicy.hpp>
#include <hyprland/src/render/pass/SurfacePassElement.hpp>
#include <hyprland/src/render/pass/Pass.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/view/Subsurface.hpp>
#include <hyprland/src/ipc/s2/S2.hpp>
#include <hyprland/src/protocols/XDGShell.hpp>
#include <hyprland/src/protocols/XDGDecoration.hpp>
#include <hyprland/src/protocols/ServerDecorationKDE.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/protocols/core/Subcompositor.hpp>
#else
#include <hyprland/src/desktop/view/Window.hpp>
#endif
#include <hyprland/src/desktop/rule/windowRule/WindowRuleApplicator.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/Compositor.hpp>
#include <lua.hpp>
#include <hyprland/src/event/EventBus.hpp>

#include <chrono>
#include <list>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include "decoration-policy.hpp"
#include "hook-signatures.hpp"
#include "compat.hpp"

// XWM's X connection is private (CXWM::getConnection()). Reach that one member
// through a pointer taken in an explicit template instantiation, where C++
// skips access checks, instead of redefining `private` across Hyprland's
// headers (which changed their class definitions as seen by this plugin).
namespace XcsdPrivate {
    using GetConnectionFn = xcb_connection_t* (CXWM::*)();
    GetConnectionFn getConnectionPtr();
    template <GetConnectionFn P>
    struct Access {
        friend GetConnectionFn getConnectionPtr() {
            return P;
        }
    };
    template struct Access<&CXWM::getConnection>;
#ifdef XCSD_HYPRLAND_057
    // The same for CXWM::windowForXID, to read a window's WM_PROTOCOLS.
    using WindowForXIDFn = SP<CXWaylandSurface> (CXWM::*)(xcb_window_t);
    WindowForXIDFn windowForXIDPtr();
    template <WindowForXIDFn P>
    struct AccessSurface {
        friend WindowForXIDFn windowForXIDPtr() {
            return P;
        }
    };
    template struct AccessSurface<&CXWM::windowForXID>;

    // What a Wayland window asked for its frame is kept by Hyprland's
    // decoration protocols in private members: xdg-decoration objects keyed by
    // their xdg_toplevel's wl_resource (itself private to the toplevel), and
    // KDE server-decoration objects in a list. Read the same way.
    template <typename Tag, typename Tag::type M>
    struct Member {
        friend typename Tag::type get(Tag) {
            return M;
        }
    };
    struct ToplevelResource {
        using type = SP<CXdgToplevel> CXDGToplevelResource::*;
        friend type get(ToplevelResource);
    };
    template struct Member<ToplevelResource, &CXDGToplevelResource::m_resource>;
    struct XdgDecorations {
        using type = std::unordered_map<wl_resource*, UP<CXDGDecoration>> CXDGDecorationProtocol::*;
        friend type get(XdgDecorations);
    };
    template struct Member<XdgDecorations, &CXDGDecorationProtocol::m_decorations>;
    struct KdeDecorations {
        using type = std::vector<UP<CServerDecorationKDE>> CServerDecorationKDEProtocol::*;
        friend type get(KdeDecorations);
    };
    template struct Member<KdeDecorations, &CServerDecorationKDEProtocol::m_decos>;
    // And each decoration object's resource, to tell the window its mode.
    struct XdgDecorationResource {
        using type = SP<CZxdgToplevelDecorationV1> CXDGDecoration::*;
        friend type get(XdgDecorationResource);
    };
    template struct Member<XdgDecorationResource, &CXDGDecoration::m_resource>;
    struct KdeDecorationResource {
        using type = SP<COrgKdeKwinServerDecoration> CServerDecorationKDE::*;
        friend type get(KdeDecorationResource);
    };
    template struct Member<KdeDecorationResource, &CServerDecorationKDE::m_resource>;
#endif
}

static xcb_connection_t* xwmConnection(CXWM* wm) {
    return (wm->*XcsdPrivate::getConnectionPtr())();
}

// Debug trace: set HYPR_XCSD_DEBUG=1 in Hyprland's environment (hl.env) to
// log decisions to $XDG_RUNTIME_DIR/hypr-xcsd.log.
template <typename... A>
static void dbg(const char* fmt, A... a) {
    static const bool on = [] { const char* v = getenv("HYPR_XCSD_DEBUG"); return v && std::string(v) == "1"; }();
    if (!on)
        return;
    static FILE* f = [] {
        const char* d = getenv("XDG_RUNTIME_DIR");
        return fopen((std::string(d ? d : "/tmp") + "/hypr-xcsd.log").c_str(), "a");
    }();
    if (!f)
        return;
    fprintf(f, fmt, a...);
    fputc('\n', f);
    fflush(f);
}

static HANDLE         g_handle     = nullptr;
static CFunctionHook* g_hookCM     = nullptr;
static CFunctionHook* g_hookProp   = nullptr;

static const char*    TAG          = "x11-csd";     // reserved: plugin-owned static tags
static const char*    WAYLAND_TAG  = "wayland-csd";
static wl_event_source* g_drainIdle = nullptr;

// _NET_WM_MOVERESIZE directions (EWMH)
enum : uint32_t {
    MR_SIZE_TOPLEFT = 0, MR_SIZE_TOP, MR_SIZE_TOPRIGHT, MR_SIZE_RIGHT, MR_SIZE_BOTTOMRIGHT,
    MR_SIZE_BOTTOM, MR_SIZE_BOTTOMLEFT, MR_SIZE_LEFT, MR_MOVE, MR_SIZE_KEYBOARD, MR_MOVE_KEYBOARD, MR_CANCEL,
};

static PHLWINDOW windowForXID(xcb_window_t xid) {
    for (const auto& w : Desktop::windowState()->windows()) {
        if (XcsdCompat::x11id(w) == xid)
            return w;
    }
    return nullptr;
}

static bool hasTag(const PHLWINDOW& w, const char* tag = TAG) {
    return w->m_ruleApplicator->m_tagKeeper.isTagged(tag, true);
}

// What an X11 app is told about being maximized mirrors Hyprland's client
// fullscreen mode, for x11-csd windows only; everything else stays as Hyprland
// leaves it (never reported). Hyprland owns the mode; this only reflects it.
static void syncReportedMaximize(const PHLWINDOW& w) {
    if (!w || !XcsdCompat::x11id(w) || XcsdCompat::overrideRedirect(w))
        return;
    const bool maximized = hasTag(w) && XcsdCompat::mapped(w) &&
        Fullscreen::controller()->getFullscreenModes(w).client == Fullscreen::FSMODE_MAXIMIZED;
    XcsdCompat::reportMaximized(w, maximized);
}

static void stepIconic(const PHLWINDOW& w, Xcsd::IconicEvent event);

// Static tag (survives rule re-evaluation), same effect as `hl.dsp.window.tag`.
static void setTag(const PHLWINDOW& w, bool on, const char* tag = TAG) {
    if (hasTag(w, tag) == on)
        return;
    dbg("tag %s%s %s mapped=%d", on ? "+" : "-", tag, XcsdCompat::title(w).c_str(), (int)XcsdCompat::mapped(w));
    w->m_ruleApplicator->m_tagKeeper.applyTag(std::string(on ? "+" : "-") + tag);
    if (tag == TAG) {
        syncReportedMaximize(w);
        if (!on)
            stepIconic(w, Xcsd::IconicEvent::Untagged);
    }
    if (XcsdCompat::mapped(w)) {
        // Visible windows already update decorations and notify plugins here.
        w->m_ruleApplicator->propertiesChanged(Desktop::Rule::RULE_PROP_TAG);
        if (w->isHidden()) {
            XcsdCompat::refreshDecorations(w);
            Event::bus()->m_events.window.updateRules.emit(w);
        }
    }
}

// Motif hints: flags, functions, decorations, input_mode, status. Flag bit 1
// (MWM_HINTS_DECORATIONS) means the decorations field is valid; 0 = none.
static bool motifNoDecorations(xcb_get_property_reply_t* reply) {
    if (!reply)
        return false;
    const auto* fields = static_cast<const uint32_t*>(xcb_get_property_value(reply));
    return Xcsd::requestsNoDecorations(reply->format,
        {fields, static_cast<size_t>(xcb_get_property_value_length(reply)) / sizeof(uint32_t)});
}

static void applyMotif(const PHLWINDOW& w, xcb_get_property_reply_t* reply) {
    if (!w)
        return;
    // Only an explicit valid "no decorations" hint suppresses the server bar.
    // Missing/deleted/malformed hints and explicit decorations all restore it.
    setTag(w, motifNoDecorations(reply));
}

static xcb_get_property_reply_t* fetchMotif(xcb_connection_t* conn, xcb_window_t xid) {
    const auto cookie = xcb_get_property(conn, 0, xid, HYPRATOMS["_MOTIF_WM_HINTS"], XCB_GET_PROPERTY_TYPE_ANY, 0, 5);
    return xcb_get_property_reply(conn, cookie, nullptr);
}

// Hyprland keeps the release that ends a native drag, so an X11 app would never
// see it, think the button is still held, and ignore its next press: every
// other title-bar drag would do nothing. When a drag this plugin started ends
// on a release, forward that release to the window. It is forwarded only after
// the drag has started, never at the start: GTK cancels a move or resize when
// it sees its button's release (EWMH _NET_WM_MOVERESIZE_CANCEL).
//
// The drag keeps pointer focus on the window (no exclusive grab, as with
// Super + drag). An exclusive grab clears pointer focus at once, and XWayland
// then marks the button released without telling the app.
static PHLWINDOWREF        g_dragWindow;
static CHyprSignalListener g_buttonListener;

// The click that arms the maximize gate: the surface a press went to, and the
// time of that press or of its release on the same surface (apps act on
// either). Only a press arms, so a release can't re-arm a click a request
// already consumed. Only the maximize and minimize gates read it.
static WP<CWLSurfaceResource>                 g_clickSurface;
static std::chrono::steady_clock::time_point g_clickTime;
static CHyprSignalListener                   g_fullscreenListener;

// Per window whose minimize the plugin answers: Xcsd::Iconic (table in
// decoration-policy.hpp). Owned here; driven by the iconify gate, workspace
// moves, focus, a special workspace being shown, unmap, untagging, unload, and
// this record's own timer (grace or ack timeout) and pong. std::list: timer
// and pong callbacks hold a pointer to their record.
struct SIconicWindow {
    PHLWINDOWREF        window;
    Xcsd::Iconic        state = Xcsd::Iconic::None;
    wl_event_source*    timer  = nullptr; // Pending: grace; Hiding/Bouncing: pong, ack timeout
    uint32_t            pingSeq = 0;      // Hiding/Bouncing: the ping whose answer is awaited
    bool                ponged  = false;  // the answer arrived (handled from the timer)
};
static std::list<SIconicWindow> g_iconic;
static CHyprSignalListener      g_moveListener, g_activeListener, g_closeListener, g_specialListener;
static uint32_t                 g_pingSeq = 0;

// ICCCM WM_STATE plus _NET_WM_STATE_HIDDEN, as a WM reports a minimized window.
static void reportIconic(const PHLWINDOW& w, bool iconic) {
    const auto id = XcsdCompat::x11id(w);
    if (!id || !g_pXWayland || !g_pXWayland->m_wm)
        return;
    dbg("report %s xid=0x%x", iconic ? "iconic" : "normal", *id);
    XcsdCompat::reportHidden(w, iconic);
    auto*          conn     = xwmConnection(g_pXWayland->m_wm.get());
    const uint32_t state[2] = {iconic ? Xcsd::ICCCM_ICONIC_STATE : 1U /* NormalState */, XCB_WINDOW_NONE};
    xcb_change_property(conn, XCB_PROP_MODE_REPLACE, *id, HYPRATOMS["WM_STATE"], HYPRATOMS["WM_STATE"], 32, 2, state);
    xcb_flush(conn);
}

static void stepIconic(SIconicWindow& e, Xcsd::IconicEvent event);
static bool armIconicTimer(SIconicWindow& e, int64_t ms);

// _NET_WM_PING sent only to the app. Hyprland's own ping can't be used: it is
// sent with PropertyChangeMask, which the XWM itself selects on client windows,
// so Hyprland receives its own ping and takes it as the pong; and it ignores
// the real pong, which EWMH clients (Qt, GTK) send to the root window. With no
// event mask the server delivers it only to the window's creator, and onPong
// matches the answer here. False when the app doesn't take part in pings.
static bool sendPing(const PHLWINDOW& w, uint32_t seq) {
#ifdef XCSD_HYPRLAND_057
    const auto id = XcsdCompat::x11id(w);
    if (!id || !g_pXWayland || !g_pXWayland->m_wm)
        return false;
    const auto xs = (g_pXWayland->m_wm.get()->*XcsdPrivate::windowForXIDPtr())(*id);
    if (!xs || std::ranges::find(xs->m_protocols, HYPRATOMS["_NET_WM_PING"]) == xs->m_protocols.end())
        return false;
    xcb_client_message_event_t ev = {};
    ev.response_type              = XCB_CLIENT_MESSAGE;
    ev.format                     = 32;
    ev.window                     = *id;
    ev.type                       = HYPRATOMS["WM_PROTOCOLS"];
    ev.data.data32[0]             = HYPRATOMS["_NET_WM_PING"];
    ev.data.data32[1]             = seq;
    ev.data.data32[2]             = *id;
    auto* conn                    = xwmConnection(g_pXWayland->m_wm.get());
    xcb_send_event(conn, 0, *id, XCB_EVENT_MASK_NO_EVENT, reinterpret_cast<const char*>(&ev));
    xcb_flush(conn);
    return true;
#else
    return false;
#endif
}

// The app's answer (EWMH: sent to the root window, the ping's data unchanged).
// Handled from the timer, as the other ways an answer is settled.
static void onPong(xcb_window_t id, uint32_t seq) {
    for (auto& e : g_iconic)
        if (e.pingSeq && e.pingSeq == seq && XcsdCompat::x11id(e.window.lock()) == id) {
            dbg("pong xid=0x%x", id);
            e.pingSeq = 0;
            e.ponged  = true;
            armIconicTimer(e, 1);
        }
}

static int onIconicTimer(void* data) {
    auto& e = *static_cast<SIconicWindow*>(data);
    try {
        if (Xcsd::iconicWaits(e.state))
            stepIconic(e, Xcsd::iconicTimeout(e.state)); // grace, or pong / no ping support / timeout
    } catch (...) {}
    return 0;
}

// ms 0 creates the timer without arming it.
static bool armIconicTimer(SIconicWindow& e, int64_t ms) {
    if (!e.timer)
        e.timer = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, onIconicTimer, &e);
    return e.timer && wl_event_source_timer_update(e.timer, (int)ms) == 0;
}

// Removes the record and everything that can call back into it.
static void dropIconic(std::list<SIconicWindow>::iterator it) {
    if (it->timer)
        wl_event_source_remove(it->timer);
    g_iconic.erase(it);
}

// The only place the machine's state changes. Its side effects: the report to
// the app, and the timer and pong listener each state needs. If a timer can't
// be set up, the record ends: the app is told normal if it was told iconic,
// and is never told iconic without a way back.
static void stepIconic(SIconicWindow& e, Xcsd::IconicEvent event) {
    using Xcsd::Iconic;
    const auto w    = e.window.lock();
    const auto prev = e.state;
    auto       step = Xcsd::iconicStep(prev, event);
    dbg("iconic %d -> %d (event %d, report %d)", (int)prev, (int)step.next, (int)event, (int)step.report);
    auto toldIconic = [](Iconic s) { return s == Iconic::Hiding || s == Iconic::Reported || s == Iconic::Bouncing; };

    bool ok = true;
    switch (Xcsd::iconicTimer(prev, event, step, e.ponged)) {
        case Xcsd::IconicTimer::Grace: ok = armIconicTimer(e, Xcsd::ICONIFY_HIDE_GRACE_MS); break;
        case Xcsd::IconicTimer::AckTimeout: ok = armIconicTimer(e, Xcsd::ICONIFY_ACK_TIMEOUT_MS); break;
        case Xcsd::IconicTimer::Settle: ok = armIconicTimer(e, 1); break;
        case Xcsd::IconicTimer::Disarm:
            if (e.timer)
                armIconicTimer(e, 0);
            break;
        case Xcsd::IconicTimer::Keep: break;
    }
    if (!ok) {
        dbg("iconic: no timer");
        step = {Iconic::None, toldIconic(prev) ? Xcsd::IconicReport::Normal : Xcsd::IconicReport::Nothing};
    }

    e.state = step.next;
    if (step.next != Iconic::Hiding && step.next != Iconic::Bouncing)
        e.pingSeq = 0; // only these wait for an answer
    if (step.next == Iconic::None)
        dropIconic(std::ranges::find_if(g_iconic, [&](const auto& x) { return &x == &e; }));
    if (!w)
        return;
    switch (step.report) {
        case Xcsd::IconicReport::Normal: reportIconic(w, false); break;
        case Xcsd::IconicReport::ClearRecord: XcsdCompat::reportHidden(w, false); break;
        case Xcsd::IconicReport::IconicAwaitAck: {
            reportIconic(w, true);
            // A pong for a ping sent after the report means the app has read it
            // (onPong). An app without _NET_WM_PING gets a short fixed wait.
            e.ponged  = false;
            e.pingSeq = ++g_pingSeq ? g_pingSeq : ++g_pingSeq; // never 0
            if (!sendPing(w, e.pingSeq)) {
                e.pingSeq = 0;
                e.ponged  = true;
                armIconicTimer(e, Xcsd::ICONIFY_NO_PING_MS);
            }
            break;
        }
        case Xcsd::IconicReport::Nothing: break;
    }
}

// Event for a window: Request and Refused create its record; other events on
// a window without one do nothing.
static void stepIconic(const PHLWINDOW& w, Xcsd::IconicEvent event) {
    if (!XcsdCompat::MINIMIZE_SUPPORTED)
        return;
    for (auto it = g_iconic.begin(); it != g_iconic.end();)
        it = it->window.expired() ? (dropIconic(it++), it) : std::next(it);
    auto it = std::ranges::find_if(g_iconic, [&](const auto& e) { return e.window.lock() == w; });
    if (it == g_iconic.end()) {
        if (event != Xcsd::IconicEvent::Request && event != Xcsd::IconicEvent::Refused)
            return;
        it = g_iconic.insert(g_iconic.end(), SIconicWindow{.window = w});
    }
    stepIconic(*it, event);
}

static void clearIconic() {
    while (!g_iconic.empty())
        dropIconic(g_iconic.begin());
}

// Unload hand-off. The marker lives on the X window, so it outlasts this
// library; the next load reads and deletes it. Interned at load.
static xcb_atom_t g_unfinishedAtom = XCB_ATOM_NONE;

static void internUnfinishedAtom(xcb_connection_t* conn) {
    static constexpr std::string_view NAME = "_HYPR_XCSD_MINIMIZE_UNFINISHED";
    auto* r = xcb_intern_atom_reply(conn, xcb_intern_atom(conn, 0, NAME.size(), NAME.data()), nullptr);
    g_unfinishedAtom = r ? r->atom : XCB_ATOM_NONE;
    free(r);
}

// Unloading: answer what can be answered now (Reset), and mark windows whose
// answer is still owed so the next load finishes it.
static void handOffIconic() {
    if (!g_pXWayland || !g_pXWayland->m_wm)
        return;
    auto* conn = xwmConnection(g_pXWayland->m_wm.get());
    if (g_unfinishedAtom == XCB_ATOM_NONE && !g_iconic.empty())
        internUnfinishedAtom(conn); // Xwayland started after this load
    std::vector<PHLWINDOW> windows;
    for (const auto& e : g_iconic) {
        const auto w  = e.window.lock();
        const auto id = XcsdCompat::x11id(w);
        if (!w || !id)
            continue;
        if (Xcsd::iconicUnfinished(e.state) && g_unfinishedAtom != XCB_ATOM_NONE) {
            const uint32_t one = 1;
            xcb_change_property(conn, XCB_PROP_MODE_REPLACE, *id, g_unfinishedAtom, XCB_ATOM_CARDINAL, 32, 1, &one);
            dbg("hand off xid=0x%x", *id);
        }
        windows.push_back(w);
    }
    for (const auto& w : windows)
        stepIconic(w, Xcsd::IconicEvent::Reset);
    xcb_flush(conn);
}

// Loading: finish a hand-off from the previous load.
static void resumeIconic(xcb_connection_t* conn, const PHLWINDOW& w, xcb_window_t id) {
    if (!XcsdCompat::MINIMIZE_SUPPORTED || g_unfinishedAtom == XCB_ATOM_NONE)
        return;
    auto* r = xcb_get_property_reply(conn, xcb_get_property(conn, 1 /* delete */, id, g_unfinishedAtom, XCB_ATOM_CARDINAL, 0, 1), nullptr);
    const bool marked = r && r->format == 32 && xcb_get_property_value_length(r) > 0;
    free(r);
    if (!marked || !XcsdCompat::mapped(w))
        return;
    dbg("resume xid=0x%x", id);
    // Tracking resumes only for a window still eligible; anything else just
    // gets its answer (a bounded bounce).
    if (hasTag(w) && XcsdCompat::hiddenSpecial(XcsdCompat::workspace(w))) {
        stepIconic(w, Xcsd::IconicEvent::Request);
        stepIconic(w, Xcsd::IconicEvent::Hidden);
    } else
        stepIconic(w, Xcsd::IconicEvent::Refused);
}

static void onButton(IPointer::SButtonEvent e, Event::SCallbackInfo& info) {
    if (!info.cancelled) {
        const auto focus = g_pSeatManager->m_state.pointerFocus.lock();
        if (e.state == WL_POINTER_BUTTON_STATE_PRESSED) {
            g_clickSurface = focus;
            g_clickTime    = std::chrono::steady_clock::now();
        } else if (focus && g_clickSurface.lock() == focus)
            g_clickTime = std::chrono::steady_clock::now();
    }
    if (e.state != WL_POINTER_BUTTON_STATE_RELEASED || !g_dragWindow)
        return;
    const auto w = g_dragWindow.lock();
    const auto t = g_layoutManager->dragController()->target();
    if (!w || !t || t->window() != w) { // our drag already ended another way
        g_dragWindow.reset();
        return;
    }
    // Consumed by someone else (e.g. a title bar plugin): the drag goes on.
    if (info.cancelled)
        return;
    // This release ends our drag, and Hyprland keeps it.
    g_dragWindow.reset();
    const auto surf = w->resource();
    if (!surf || g_pSeatManager->m_state.pointerFocus.lock() != surf)
        return;
    g_pSeatManager->sendPointerButton(e.timeMs, e.button, WL_POINTER_BUTTON_STATE_RELEASED);
}

static void onMoveResize(xcb_client_message_event_t* e) {
    const auto w = windowForXID(e->window);
    dbg("moveresize xid=0x%x dir=%u window=%d held=%d dragging=%d", e->window, e->data.data32[2], !!w,
        (int)g_pInputManager->hasHeldButtons(), (int)!!g_layoutManager->dragController()->target());
    if (!w || !XcsdCompat::mapped(w) || w->isHidden() || XcsdCompat::overrideRedirect(w))
        return;

    const auto& dc  = g_layoutManager->dragController();
    const auto  dir = e->data.data32[2];

    if (dir == MR_CANCEL) {
        if (const auto t = dc->target(); t && t->window() == w)
            g_layoutManager->endDragTarget();
        return;
    }
    if (dir > MR_MOVE) // keyboard-driven variants: not supported
        return;

    // Interaction capability is independent of decoration policy: a decorated
    // client can have a resize grip without providing titlebar/close controls.

    // Only start while a button is actually held (the release ends the drag
    // natively); never start a second drag.
    if (dc->target() || !g_pInputManager->hasHeldButtons())
        return;

    static const Layout::eRectCorner CORNER[8] = {
        Layout::CORNER_TOPLEFT,     Layout::CORNER_TOP,    Layout::CORNER_TOPRIGHT,  Layout::CORNER_RIGHT,
        Layout::CORNER_BOTTOMRIGHT, Layout::CORNER_BOTTOM, Layout::CORNER_BOTTOMLEFT, Layout::CORNER_LEFT,
    };

    if (dir == MR_MOVE)
        g_layoutManager->beginDragTarget(w->layoutTarget(), MBIND_MOVE, std::nullopt, false);
    else
        g_layoutManager->beginDragTarget(w->layoutTarget(), MBIND_RESIZE, CORNER[dir], false);

    if (const auto t = dc->target(); t && t->window() == w)
        g_dragWindow = w;
}

static int64_t msSinceClick() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_clickTime).count();
}

// The window surface a pressed surface belongs to: Wayland apps draw parts of a
// window (Chromium's content, video) in subsurfaces of its main surface.
static SP<CWLSurfaceResource> clickedWindowSurface() {
    auto surf = g_clickSurface.lock();
#ifdef XCSD_HYPRLAND_057
    if (surf && surf->m_role && surf->m_role->role() == SURFACE_ROLE_SUBSURFACE) {
        const auto sub = static_cast<CSubsurfaceRole*>(surf->m_role.get())->m_subsurface.lock();
        surf           = sub ? sub->t1Parent() : nullptr;
    }
#endif
    return surf;
}

static bool clickedRecently(const PHLWINDOW& w, int64_t elapsed) {
    const auto surf = w->resource();
    return Xcsd::followsClick(surf && clickedWindowSurface() == surf, elapsed);
}

// Both protocols share the click gate and the fullscreen controller. The
// caller checks the tag and suppression and interprets the client's request.
static void honourMaximize(const PHLWINDOW& w, Fullscreen::eFullscreenMode client, std::optional<bool> want) {
    const auto elapsed = msSinceClick();
    const bool clicked = clickedRecently(w, elapsed);
    dbg("maximize want=%d clicked=%d elapsed=%lld client=%d", want ? (int)*want : -1, (int)clicked, (long long)elapsed, (int)client);
    if (!clicked || client == Fullscreen::FSMODE_FULLSCREEN)
        return;
    // A title-bar press may have started a drag, which ends maximize itself.
    if (const auto t = g_layoutManager->dragController()->target(); t && t->window() == w) {
        g_clickSurface.reset();
        return;
    }

    const auto change = Xcsd::maximizeChange(want, client == Fullscreen::FSMODE_MAXIMIZED);
    if (!change)
        return;
    // One click, one change: a second message in the same second (an app
    // sending VERT and HORZ separately, or maximizing itself) needs a new click.
    g_clickSurface.reset();
    Fullscreen::controller()->setFullscreenMode(w, std::nullopt, *change ? Fullscreen::FSMODE_MAXIMIZED : Fullscreen::FSMODE_NONE);
    syncReportedMaximize(w);
}

static void onWmState(xcb_client_message_event_t* e) {
    const auto w = windowForXID(e->window);
    if (!w || !XcsdCompat::mapped(w) || w->isHidden() || XcsdCompat::overrideRedirect(w) || !hasTag(w) ||
        !XcsdCompat::suppressesMaximize(w))
        return;

    const uint32_t a1 = e->data.data32[1], a2 = e->data.data32[2];
    const uint32_t vert = HYPRATOMS["_NET_WM_STATE_MAXIMIZED_VERT"], horz = HYPRATOMS["_NET_WM_STATE_MAXIMIZED_HORZ"];
    const bool     namesMaximize = a1 == vert || a1 == horz || a2 == vert || a2 == horz;
    const auto client = namesMaximize ? Fullscreen::controller()->getFullscreenModes(w).client : Fullscreen::FSMODE_NONE;
    if (const auto want = Xcsd::requestedMaximized(e->data.data32[0], namesMaximize, client == Fullscreen::FSMODE_MAXIMIZED)) {
        dbg("wmstate maximize xid=0x%x action=%u", e->window, e->data.data32[0]);
        honourMaximize(w, client, want);
    }
}

// x11-csd windows have the server bar, and its minimize button, hidden, so the
// app's own button is the only one left. Hyprland files an iconify request and
// never acts on it. Announce it as Hyprland's own minimize request only right
// after a click on the focused window: apps also iconify themselves (some
// fullscreen games on focus loss), and the desktop's minimize moves the window
// and focus. Restore stays with the dock. What the app is told meanwhile, and
// for a refused request, is the Xcsd::Iconic machine (stepIconic).
static void onChangeState(xcb_client_message_event_t* e) {
    // Without a minimize event (0.56) leave the request, and the click, alone.
    if (!XcsdCompat::MINIMIZE_SUPPORTED || !Xcsd::requestsIconify(e->format, e->data.data32[0]))
        return;
    const auto w = windowForXID(e->window);
    if (!w || !XcsdCompat::mapped(w) || w->isHidden() || XcsdCompat::overrideRedirect(w) || !hasTag(w))
        return;

    const auto elapsed = msSinceClick();
    const bool clicked = clickedRecently(w, elapsed);
    const bool focused = Desktop::focusState()->window() == w;
    dbg("iconify xid=0x%x clicked=%d focused=%d elapsed=%lld", e->window, (int)clicked, (int)focused, (long long)elapsed);
    const auto t = g_layoutManager->dragController()->target();
    if (!Xcsd::honoursMinimize(clicked, focused, t && t->window() == w)) {
        // Refused: tell the app so, or a toolkit that latched its request
        // (Qt) ignores every later minimize. Not while a request is pending.
        stepIconic(w, Xcsd::IconicEvent::Refused);
        return;
    }
    g_clickSurface.reset(); // one click, one minimize
    // Pending before the announcement: a handler may move the window at once.
    stepIconic(w, Xcsd::IconicEvent::Request);
    XcsdCompat::requestMinimize(w);
}

typedef void (*origClientMessage)(void*, xcb_client_message_event_t*);
static void hkClientMessage(void* thisptr, xcb_client_message_event_t* e) {
    if (e->format == 32 && e->type == HYPRATOMS["_NET_WM_MOVERESIZE"]) {
        try {
            onMoveResize(e);
        } catch (...) {}
        return;
    }
    ((origClientMessage)g_hookCM->m_original)(thisptr, e);
    // After Hyprland, so a fullscreen atom in the same message is applied first.
    if (e->format == 32 && e->type == HYPRATOMS["_NET_WM_STATE"]) {
        try {
            onWmState(e);
        } catch (...) {}
    } else if (e->type == HYPRATOMS["WM_CHANGE_STATE"]) {
        try {
            onChangeState(e);
        } catch (...) {}
    } else if (e->format == 32 && e->type == HYPRATOMS["WM_PROTOCOLS"] && e->data.data32[0] == HYPRATOMS["_NET_WM_PING"]) {
        try {
            onPong(e->data.data32[2], e->data.data32[1]);
        } catch (...) {}
    }
}

typedef void (*origReadProp)(void*, SP<CXWaylandSurface>, uint32_t, xcb_get_property_reply_t*);
static void hkReadProp(void* thisptr, SP<CXWaylandSurface> xs, uint32_t atom, xcb_get_property_reply_t* reply) {
    ((origReadProp)g_hookProp->m_original)(thisptr, xs, atom, reply);
    try {
        if (!xs || xs->m_overrideRedirect)
            return;
        const auto w = windowForXID(xs->m_xID);
        if (!w)
            return;
        if (atom == HYPRATOMS["_MOTIF_WM_HINTS"]) {
            // Includes deletion replies; no extra round trip for PropertyNotify.
            applyMotif(w, reply);
        } else if (atom == HYPRATOMS["_NET_WM_WINDOW_TYPE"]) {
            // readWindowData can run more than once and outside XWM::onEvent.
            // Query before initial mapping as well, to avoid a duplicate bar.
            auto* wm = (CXWM*)thisptr;
            auto* r = fetchMotif(xwmConnection(wm), xs->m_xID);
            applyMotif(w, r);
            free(r);
        }
    } catch (...) {}
}

#ifdef XCSD_HYPRLAND_057
// Native Wayland windows. Hyprland files an app's set_minimized in its state
// request and drops it (CWindow::onUpdateState acts on fullscreen and maximize
// only), and Omarchy's bar sits over windows that draw their own frame. Per
// Wayland window: the wayland-csd tag from its decoration requests (read again
// on every commit, since a request can change, e.g. Chromium's "use system
// title bar"), and its own minimize and maximize buttons answered with the
// same click gates as X11. xdg-shell has no minimized state.
struct SWaylandWindow {
    PHLWINDOWREF        window;
    CHyprSignalListener commit, state;
};
static std::list<SWaylandWindow> g_wayland;
static CHyprSignalListener       g_createListener, g_openListener, g_floatingListener, g_rulesListener;

static SP<CXDGToplevelResource> xdgToplevel(const PHLWINDOW& w) {
    const auto surf = w->resource();
    if (!surf || !surf->m_role || surf->m_role->role() != SURFACE_ROLE_XDG_SHELL)
        return nullptr;
    const auto xdg = static_cast<CXDGSurfaceRole*>(surf->m_role.get())->m_xdgSurface.lock();
    return xdg ? xdg->m_toplevel.lock() : nullptr;
}

// Hyprland owns the mode and the pending configure. Its first commit
// schedules the initial size, then map forces MAXIMIZED before openLate.
// Correct the same pending array before it goes on the wire. No saved mode:
// rederive it at each map/layout change and return to stock on untag/unload.
// The next initial commit after unmap starts again without a layout.
static void reportWaylandFrame(const PHLWINDOW& w, const SP<CXDGToplevelResource>& toplevel, bool ownFrame) {
    const auto& resource = toplevel.get()->*get(XcsdPrivate::ToplevelResource{});
    if (!resource || !resource->resource() || !toplevel->m_owner)
        return;
    const bool mapped = XcsdCompat::mapped(w);
    const bool floating = mapped && w->isFloating();
    const auto client = mapped ? Fullscreen::controller()->getFullscreenModes(w).client : Fullscreen::FSMODE_NONE;
    const auto want = Xcsd::xdgFrameStates(ownFrame, mapped, floating, client == Fullscreen::FSMODE_MAXIMIZED);
    toplevel->setMaximized(want.maximized);
    // There is no setTiled. Requeue the current size only if an edge changes:
    // setSize coalesces with pending size/state updates and schedules both
    // xdg_toplevel.configure and the matching xdg_surface.configure.
    if (resource->version() < 2)
        return;
    auto& states = toplevel->m_pendingApply.states;
    const auto before = states.size();
    for (auto edge : {XDG_TOPLEVEL_STATE_TILED_LEFT, XDG_TOPLEVEL_STATE_TILED_RIGHT,
                      XDG_TOPLEVEL_STATE_TILED_TOP, XDG_TOPLEVEL_STATE_TILED_BOTTOM}) {
        if (!want.tiled)
            std::erase(states, edge);
        else if (std::ranges::find(states, edge) == states.end())
            states.push_back(edge);
    }
    if (states.size() != before)
        toplevel->setSize(toplevel->m_pendingApply.size);
}

static void onWaylandLayout(PHLWINDOW w) {
    try {
        if (w && XcsdCompat::mapped(w) && hasTag(w, WAYLAND_TAG))
            if (const auto t = xdgToplevel(w))
                reportWaylandFrame(w, t, true);
    } catch (...) {}
}

// A window's decoration objects, and what it asked each for its frame.
struct SFrameRequests {
    CXDGDecoration*       xdg = nullptr;
    CServerDecorationKDE* kde = nullptr;
    Xcsd::FrameAsk        xdgAsk = Xcsd::FrameAsk::Absent, kdeAsk = Xcsd::FrameAsk::Absent;
    bool                  ownFrame() const {
        return Xcsd::drawsOwnFrame(xdgAsk, kdeAsk);
    }
};

static SFrameRequests frameRequests(const PHLWINDOW& w, const SP<CXDGToplevelResource>& toplevel) {
    using XcsdPrivate::ToplevelResource, XcsdPrivate::XdgDecorations, XcsdPrivate::KdeDecorations;
    SFrameRequests r;
    if (PROTO::xdgDecoration) {
        // Looked up by the live toplevel's resource, never by walking the map:
        // a key can outlive its toplevel while a client is torn down.
        const auto& resource = toplevel.get()->*get(ToplevelResource{});
        const auto& decos    = PROTO::xdgDecoration.get()->*get(XdgDecorations{});
        if (resource && resource->resource())
            if (const auto it = decos.find(resource->resource()); it != decos.end() && it->second && it->second->good()) {
                r.xdg    = it->second.get();
                r.xdgAsk = Xcsd::frameAsk(true, r.xdg->mostRecentlyRequested);
            }
    }
    if (const auto surf = w->resource(); surf && PROTO::serverDecorationKDE) {
        for (const auto& d : PROTO::serverDecorationKDE.get()->*get(KdeDecorations{})) {
            if (d && d->m_surf == surf && d->good()) {
                r.kde    = d.get();
                r.kdeAsk = Xcsd::frameAsk(true, d->m_mostRecentlyRequested);
                break;
            }
        }
    }
    return r;
}

// Tell each decoration object the mode that matches the bar (frameModeReply).
// An xdg-decoration configure takes effect with the next xdg_surface configure.
static void answerFrameRequests(const SFrameRequests& r, const SP<CXDGToplevelResource>& toplevel, bool loaded) {
    const bool own = r.ownFrame();
    if (r.xdg)
        if (const auto mode = Xcsd::frameModeReply(own, loaded, r.xdg->mostRecentlySent))
            if (const auto& res = r.xdg->*get(XcsdPrivate::XdgDecorationResource{}); res && res->resource()) {
                res->sendConfigure(static_cast<zxdgToplevelDecorationV1Mode>(*mode));
                r.xdg->mostRecentlySent = *mode;
                if (const auto owner = toplevel->m_owner.lock())
                    owner->scheduleConfigure();
            }
    if (r.kde)
        if (const auto mode = Xcsd::frameModeReply(own, loaded, r.kde->m_mostRecentlySent))
            if (const auto& res = r.kde->*get(XcsdPrivate::KdeDecorationResource{}); res && res->resource()) {
                res->sendMode(*mode);
                r.kde->m_mostRecentlySent = *mode;
            }
}

// 0.57 starts its crop and hit testing at surface (0,0). Clients with
// shadows place the visible frame at the committed xdg geometry instead.
// Translate only transient draw/input/damage coordinates, never layout,
// client sizes or pending state.
static CFunctionHook* g_pass   = nullptr;
static CFunctionHook* g_opaque = nullptr;
static CFunctionHook* g_coords = nullptr;
static CFunctionHook* g_at     = nullptr;
static CFunctionHook* g_box    = nullptr;
static CFunctionHook* g_damage = nullptr;

static Vector2D frameOrigin(const PHLWINDOW& w) {
    if (!w || !XcsdCompat::mapped(w) || w->backend().isX11() || !w->resource())
        return {};
    const auto box = w->backend().geometry().box;
    const auto size = w->resource()->m_current.size;
    if (!Xcsd::insetFrame(box.x, box.y, box.w, box.h, size.x, size.y) || !hasTag(w, WAYLAND_TAG))
        return {};
    return box.pos();
}

static Vector2D toplevelOrigin(CWLSurfaceResource* surface) {
    if (!surface || !surface->m_role || surface->m_role->role() != SURFACE_ROLE_XDG_SHELL)
        return {};
    const auto hl = surface->m_hlSurface.lock();
    return hl ? frameOrigin(Desktop::View::CWindow::fromView(hl->view())) : Vector2D{};
}

static void alignPass(CSurfacePassElement::SRenderData& data) {
    const auto origin = frameOrigin(data.pWindow);
    if (origin == Vector2D{})
        return;
    if (data.popup) {
        // The renderer has already subtracted the parent's offset here.
        data.pos += origin;
    } else if (data.mainSurface) {
        // Preserve the existing clip, including workspace animations. Give
        // the renderer the full surface so its own UV/viewport math still
        // applies, then clip the shadow back to the original layout box.
        const auto monitor = data.pMonitor.lock();
        if (!monitor || !data.surface)
            return;
        CBox clip{data.pos - monitor->m_position, Vector2D{data.w, data.h}};
        clip.scale(monitor->m_scale).round();
        if (!data.clipBox.empty())
            clip = clip.intersection(data.clipBox);
        if (clip.empty())
            return;
        data.clipBox = clip;
        data.pos -= origin;
        const auto extra = data.surface->m_current.size - data.pWindow->backend().geometry().box.size();
        data.w += extra.x;
        data.h += extra.y;
    } else
        data.localPos -= origin;
}

static void hkPass(Render::CRenderPass* self, UP<IPassElement>&& element) {
    if (element && element->type() == EK_SURFACE)
        alignPass(static_cast<CSurfacePassElement*>(element.get())->m_data);
    reinterpret_cast<decltype(&hkPass)>(g_pass->m_original)(self, std::move(element));
}

// The pass subtracts opaque pixels from the damage of everything below.
// Limit that claim to the effective clip set by alignPass.
static CRegion hkOpaque(CSurfacePassElement* self, Render::CRenderContext& ctx) {
    auto opaque = reinterpret_cast<decltype(&hkOpaque)>(g_opaque->m_original)(self, ctx);
    const auto& data = self->m_data;
    if (opaque.empty() || !data.mainSurface || data.popup || data.clipBox.empty() || frameOrigin(data.pWindow) == Vector2D{})
        return opaque;
    const auto monitor = data.pMonitor.lock();
    if (!monitor || !data.surface)
        return {};
    const auto& clip   = data.clipBox;
    const auto  [x, w] = Xcsd::opaqueSpan(clip.x, clip.w, monitor->m_scale);
    const auto  [y, h] = Xcsd::opaqueSpan(clip.y, clip.h, monitor->m_scale);
    if (w <= 0 || h <= 0)
        return {};
    opaque.intersect(x, y, w, h);
    return opaque;
}

// Hyprland caches these coordinates for old/new damageBox calls on moves
// and unmaps. They also feed getSurfaceBoxGlobal and damageSurface, so
// those hooks must only translate the toplevel itself. Popups own a view.
static Vector2D hkCoords(const Desktop::View::CSubsurface* self) {
    const auto coords = reinterpret_cast<decltype(&hkCoords)>(g_coords->m_original)(self);
    const auto hl = self->wlSurface();
    const auto surface = hl ? hl->resource() : nullptr;
    if (!surface || !surface->m_role || surface->m_role->role() != SURFACE_ROLE_SUBSURFACE)
        return coords;
    const auto sub = static_cast<CSubsurfaceRole*>(surface->m_role.get())->m_subsurface.lock();
    return sub ? coords - toplevelOrigin(sub->t1Parent().get()) : coords;
}

static std::pair<SP<CWLSurfaceResource>, Vector2D> hkAt(CWLSurfaceResource* self, const Vector2D& pos, bool input) {
    const auto offset = input ? toplevelOrigin(self) : Vector2D{};
    return reinterpret_cast<decltype(&hkAt)>(g_at->m_original)(self, pos + offset, input);
}

// Held-button motion uses the global surface box instead of at(). Damage
// is also intersected with this box's size before translation to the output.
static std::optional<CBox> hkBox(const Desktop::View::CWLSurface* self) {
    auto box = reinterpret_cast<decltype(&hkBox)>(g_box->m_original)(self);
    if (box) {
        const auto surf = self->resource();
        const auto origin = toplevelOrigin(surf.get());
        if (origin != Vector2D{})
            *box = CBox{box->pos() - origin, surf->m_current.size};
    }
    return box;
}

// Hyprland passes the window or subsurface position separately from that box.
static void hkDamage(Render::IHyprRenderer* self, SP<CWLSurfaceResource> surface, double x, double y, double scale) {
    const auto origin = toplevelOrigin(surface.get());
    reinterpret_cast<decltype(&hkDamage)>(g_damage->m_original)(self, std::move(surface), x - origin.x, y - origin.y, scale);
}

// Judge the window's frame, tell it the matching mode, tag it.
static void syncFrame(const PHLWINDOW& w, const SP<CXDGToplevelResource>& toplevel, bool atMap = false) {
    const auto r = frameRequests(w, toplevel);
    const bool own = r.ownFrame();
    if (Xcsd::needsFrameReport(own, hasTag(w, WAYLAND_TAG), atMap || !XcsdCompat::mapped(w)))
        reportWaylandFrame(w, toplevel, own);
    answerFrameRequests(r, toplevel, true);
    setTag(w, own, WAYLAND_TAG);
}

// The first buffer emits map instead of commit. Re-read the requests here:
// the plugin may have loaded after the initial empty commit, or the client
// may have changed its decoration request before attaching that buffer.
static void onWaylandMap(PHLWINDOW w) {
    try {
        if (w && !w->backend().isX11() && XcsdCompat::mapped(w))
            if (const auto t = xdgToplevel(w))
                syncFrame(w, t, true);
    } catch (...) {}
}

// Hyprland tells each toplevel it supports fullscreen and maximize, not
// minimize, so toolkits that read it (GTK4) disable their minimize button.
// The plugin answers minimize, so add it. xdg-shell: the last
// wm_capabilities before a configure applies; a window that already had its
// first configure needs a new one (scheduleConfigure). On unload the list
// goes back to Hyprland's.
static void advertiseMinimize(const SP<CXDGToplevelResource>& toplevel, bool on, bool reconfigure) {
    const auto& resource = toplevel.get()->*get(XcsdPrivate::ToplevelResource{});
    if (!resource || !resource->resource() || resource->version() < 5)
        return;
    std::vector<uint32_t> caps = {XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN, XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE};
    if (on)
        caps.push_back(XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
    wl_array arr;
    wl_array_init(&arr);
    if (void* p = wl_array_add(&arr, caps.size() * sizeof(uint32_t)))
        memcpy(p, caps.data(), caps.size() * sizeof(uint32_t));
    resource->sendWmCapabilities(&arr);
    wl_array_release(&arr);
    if (reconfigure)
        if (const auto owner = toplevel->m_owner.lock())
            owner->scheduleConfigure();
}

// The toplevel's request flags are set only while stateChanged is emitted.
static void onWaylandState(const PHLWINDOW& w, const SP<CXDGToplevelResource>& toplevel) {
    if (!XcsdCompat::mapped(w) || w->isHidden())
        return;
    if (toplevel->m_state.requestsMinimize.value_or(false)) {
        const auto elapsed  = msSinceClick();
        const bool clicked  = clickedRecently(w, elapsed);
        const bool focused  = Desktop::focusState()->window() == w;
        const auto t        = g_layoutManager->dragController()->target();
        const bool dragging = t && t->window() == w;
        dbg("wl minimize %s clicked=%d focused=%d dragging=%d elapsed=%lld", XcsdCompat::title(w).c_str(), (int)clicked, (int)focused,
            (int)dragging, (long long)elapsed);
        if (Xcsd::honoursMinimize(clicked, focused, dragging)) {
            g_clickSurface.reset(); // one click, one minimize
            XcsdCompat::requestMinimize(w);
        }
    }
    // Omarchy's bar answers maximize for windows it decorates; self-framed
    // windows only have their own button. Unsuppressed requests are Hyprland's.
    if (const auto request = toplevel->m_state.requestsMaximize; request && hasTag(w, WAYLAND_TAG) && XcsdCompat::suppressesMaximize(w)) {
        const auto client = Fullscreen::controller()->getFullscreenModes(w).client;
        honourMaximize(w, client, request);
        // Reconcile even a denied request with the controller's current mode.
        reportWaylandFrame(w, toplevel, true);
        // xdg-shell requires a configure even for a denied or redundant request.
        toplevel->setSize(toplevel->m_pendingApply.size);
    }
}

// A load sweep can reach a window after its first configure. Record it
// before changing its frame or advertising capabilities, even if untagged.
static void trackWayland(const PHLWINDOW& w, std::vector<PHLWINDOW>* sweep = nullptr) {
    if (!w || w->backend().isX11())
        return;
    const auto toplevel = xdgToplevel(w);
    if (!toplevel)
        return;
    g_wayland.remove_if([&w](const SWaylandWindow& e) { return e.window.expired() || e.window.lock() == w; });
    PHLWINDOWREF              ref = w;
    WP<CXDGToplevelResource>  tl  = toplevel;
    auto&                     e   = g_wayland.emplace_back(SWaylandWindow{.window = ref});
    e.commit = w->backend().m_events.commit.listen([ref, tl](bool) {
        try {
            const auto w = ref.lock();
            const auto t = tl.lock();
            if (w && t)
                syncFrame(w, t);
        } catch (...) {}
    });
    e.state = toplevel->m_events.stateChanged.listen([ref, tl] {
        try {
            const auto w = ref.lock();
            const auto t = tl.lock();
            if (w && t)
                onWaylandState(w, t);
        } catch (...) {}
    });
    if (sweep)
        sweep->push_back(w);
    // A new toplevel has no decoration object yet (clients create it after
    // the toplevel), so it is judged on its commits; the first comes before map.
    if (XcsdCompat::mapped(w))
        syncFrame(w, toplevel);
    advertiseMinimize(toplevel, true, sweep != nullptr);
}
#endif

// Hook a Hyprland function only if its full signature is exactly the one our
// replacement is written for. Matching the name alone would let an upstream
// parameter change through, and calling it with the old arguments would
// corrupt or crash the compositor. Any mismatch fails init instead.
static CFunctionHook* hookExact(const std::string& name, const std::string& signature, void* dest) {
    const SFunctionMatch* found = nullptr;
    const auto            matches = HyprlandAPI::findFunctionsByName(g_handle, name);
    for (const auto& m : matches) {
        if (m.demangled != signature)
            continue;
        if (found)
            throw std::runtime_error("hypr-xcsd: ambiguous symbol " + signature);
        found = &m;
    }
    if (!found)
        throw std::runtime_error("hypr-xcsd: Hyprland no longer has " + signature + "; the plugin needs updating");
    auto* hook = HyprlandAPI::createFunctionHook(g_handle, found->address, dest);
    if (!hook || !hook->hook())
        throw std::runtime_error("hypr-xcsd: failed to hook " + signature);
    return hook;
}

// An owned native idle source can be cancelled even when another idle callback
// unloads us. No plugin std::function is left in Hyprland's copied idle batch.
static void cancelDrain() {
    if (g_drainIdle) {
        wl_event_source_remove(g_drainIdle);
        g_drainIdle = nullptr;
    }
}

static void clearTags(const std::vector<PHLWINDOW>& windows) {
    for (const auto& w : windows) {
        if (XcsdCompat::x11id(w))
            setTag(w, false);
        else {
#ifdef XCSD_HYPRLAND_057
            // Back to Hyprland's answers: no minimize, server-side frames (the
            // bar returns with the tag gone).
            if (const auto toplevel = xdgToplevel(w)) {
                if (hasTag(w, WAYLAND_TAG))
                    reportWaylandFrame(w, toplevel, false);
                answerFrameRequests(frameRequests(w, toplevel), toplevel, false);
                advertiseMinimize(toplevel, false, true);
            }
#endif
            setTag(w, false, WAYLAND_TAG);
        }
    }
}

static void sweepExisting(std::vector<PHLWINDOW>& touched) {
#ifdef XCSD_HYPRLAND_057
    for (const auto& w : Desktop::windowState()->windows())
        trackWayland(w, &touched);
#endif
    if (!g_pXWayland || !g_pXWayland->m_wm)
        return;
    auto* conn = xwmConnection(g_pXWayland->m_wm.get());
    internUnfinishedAtom(conn);
    for (const auto& w : Desktop::windowState()->windows()) {
        const auto id = XcsdCompat::x11id(w);
        if (!id || XcsdCompat::overrideRedirect(w))
            continue;
        touched.push_back(w);
        auto* r = fetchMotif(conn, *id);
        applyMotif(w, r); // the window is known; avoid another O(W) lookup
        free(r);
        resumeIconic(conn, w, *id);
    }
    g_drainIdle = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void*) {
        g_drainIdle = nullptr;
        if (g_pXWayland && g_pXWayland->m_wm)
            g_pXWayland->m_wm->onEvent(-1, WL_EVENT_READABLE);
    }, nullptr);
    if (!g_drainIdle)
        throw std::runtime_error("hypr-xcsd: cannot schedule X event drain");
}

// Hyprland frees our hooks on unload or failed init, but this library can stay
// resident and be initialised again, keeping its statics. Drop the pointers so
// no stale hook from a previous load is ever mistaken for a live one.
static void forgetHooks() {
    g_hookCM   = nullptr;
    g_hookProp = nullptr;
    g_buttonListener.reset();
    g_fullscreenListener.reset();
    g_moveListener.reset();
    g_activeListener.reset();
    g_closeListener.reset();
    g_specialListener.reset();
#ifdef XCSD_HYPRLAND_057
    g_pass = g_opaque = g_coords = g_at = g_box = g_damage = nullptr;
    g_createListener.reset();
    g_openListener.reset();
    g_floatingListener.reset();
    g_rulesListener.reset();
    g_wayland.clear();
#endif
    clearIconic();
    g_dragWindow.reset();
    g_clickSurface.reset();
}

// Read-only integration point: no second drag state machine in Lua.
static int luaDragActive(lua_State* L) {
    lua_pushboolean(L, g_layoutManager && !!g_layoutManager->dragController()->target());
    return 1;
}

// Window addresses are opaque identifiers supplied by Hyprland's Lua API.
// Compare with live windows rather than dereferencing a caller's address.
static int luaOverrideRedirect(lua_State* L) {
    const char* address = luaL_checkstring(L, 1);
    uintptr_t id = 0;
    try {
        size_t end = 0;
        id = std::stoull(address, &end, 16);
        if (address[end] != '\0') {
            lua_pushnil(L);
            return 1;
        }
    } catch (...) {
        lua_pushnil(L);
        return 1;
    }
    for (const auto& w : Desktop::windowState()->windows()) {
        if (reinterpret_cast<uintptr_t>(w.get()) == id) {
            lua_pushboolean(L, XcsdCompat::overrideRedirect(w));
            return 1;
        }
    }
    lua_pushnil(L);
    return 1;
}

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    g_handle = handle;

    if (std::string(__hyprland_api_get_hash()) != __hyprland_api_get_client_hash())
        throw std::runtime_error("hypr-xcsd: built for a different Hyprland");

    // Rollback must not send a capabilities configure to windows we never
    // reached, including when hook registration fails before the sweep.
    std::vector<PHLWINDOW> touched;
    try {
        g_hookCM   = hookExact("handleClientMessage", SIG_CLIENT_MESSAGE, (void*)&hkClientMessage);
        g_hookProp = hookExact("readProp", SIG_READ_PROP, (void*)&hkReadProp);
        g_buttonListener = Event::bus()->m_events.input.mouse.button.listen(onButton);
        // Keybinds, drag-away and Omarchy's unmaximize_others change it too.
        g_fullscreenListener = Event::bus()->m_events.window.fullscreen.listen([](PHLWINDOW w) {
            try {
                syncReportedMaximize(w);
#ifdef XCSD_HYPRLAND_057
                onWaylandLayout(w);
#endif
            } catch (...) {}
        });
        g_moveListener = Event::bus()->m_events.window.moveToWorkspace.listen([](PHLWINDOW w, PHLWORKSPACE ws) {
            try {
                if (ws)
                    stepIconic(w, XcsdCompat::hiddenSpecial(ws) ? Xcsd::IconicEvent::Hidden : Xcsd::IconicEvent::Unhidden);
            } catch (...) {}
        });
        g_activeListener = Event::bus()->m_events.window.active.listen([](PHLWINDOW w, Desktop::eFocusReason) {
            try {
                stepIconic(w, Xcsd::IconicEvent::Unhidden);
            } catch (...) {}
        });
        // A special workspace shown on a monitor shows every window on it.
        g_specialListener = Event::bus()->m_events.workspace.specialActive.listen([](PHLWORKSPACE ws, PHLMONITOR) {
            try {
                if (!ws || XcsdCompat::hiddenSpecial(ws))
                    return;
                std::vector<PHLWINDOW> shown;
                for (const auto& e : g_iconic)
                    if (const auto w = e.window.lock(); w && XcsdCompat::workspace(w) == ws)
                        shown.push_back(w);
                for (const auto& w : shown)
                    stepIconic(w, Xcsd::IconicEvent::Unhidden);
            } catch (...) {}
        });
        g_closeListener = Event::bus()->m_events.window.close.listen([](PHLWINDOW w) {
            try {
                // A Wayland surface can remap before the click grace expires.
                if (w && w->resource() == clickedWindowSurface())
                    g_clickSurface.reset();
                stepIconic(w, Xcsd::IconicEvent::Unmapped);
            } catch (...) {}
        });
#ifdef XCSD_HYPRLAND_057
        g_pass   = hookExact("CRenderPass3add", SIG_PASS, (void*)&hkPass);
        g_opaque = hookExact("opaqueRegion", SIG_OPAQUE, (void*)&hkOpaque);
        g_coords = hookExact("coordsGlobal", SIG_COORDS, (void*)&hkCoords);
        g_at     = hookExact("CWLSurfaceResource2at", SIG_AT, (void*)&hkAt);
        g_box    = hookExact("getSurfaceBoxGlobal", SIG_BOX, (void*)&hkBox);
        g_damage = hookExact("damageSurface", SIG_DAMAGE, (void*)&hkDamage);
        g_openListener = Event::bus()->m_events.window.openLate.listen(onWaylandMap);
        g_floatingListener = Event::bus()->m_events.window.floating.listen(onWaylandLayout);
        // A client-only mode change updates rules but skips window.fullscreen.
        // Keep the latter too: hidden windows skip rule updates. Unchanged
        // pending flags don't schedule a configure.
        g_rulesListener = Event::bus()->m_events.window.updateRules.listen(onWaylandLayout);
        // Before the first configure, so the tag is set before rules apply at map.
        g_createListener = Event::bus()->m_events.window.create.listen([](PHLWINDOW w) {
            try {
                trackWayland(w);
            } catch (...) {}
        });
#endif
        if (!HyprlandAPI::addLuaFunction(handle, "xcsd", "drag_active", luaDragActive))
            throw std::runtime_error("hypr-xcsd: cannot expose native drag state");
        if (!HyprlandAPI::addLuaFunction(handle, "xcsd", "override_redirect", luaOverrideRedirect))
            throw std::runtime_error("hypr-xcsd: cannot expose X11 popup classification");
        dbg("init ok");
        sweepExisting(touched);
        return {"hypr-xcsd", "Native move/resize for XWayland client-side-decorated windows", "local", "1.2"};
    } catch (...) {
        cancelDrain();
        // A resumed request is handed on again, as on unload.
        try { handOffIconic(); } catch (...) {}
        try { clearTags(touched); } catch (...) {}
        // Hyprland removes hooks/Lua functions on failed init; EXIT is skipped.
        forgetHooks();
        throw;
    }
}

APICALL EXPORT void PLUGIN_EXIT() {
    // End our own drag now, so its physical release reaches the app normally
    // instead of being kept by Hyprland with no listener left to forward it.
    if (const auto w = g_dragWindow.lock()) {
        if (const auto t = g_layoutManager->dragController()->target(); t && t->window() == w)
            g_layoutManager->endDragTarget();
    }
    cancelDrain();
    handOffIconic();
    // Give the title bars back; hooks and Lua functions are removed by Hyprland.
    clearTags(Desktop::windowState()->windows());
    forgetHooks();
}
