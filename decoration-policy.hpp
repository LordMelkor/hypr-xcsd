#pragma once
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace Xcsd {
// Motif flags/functions/decorations. Absent or invalid hints restore the bar.
constexpr bool requestsNoDecorations(uint8_t format, std::span<const uint32_t> fields) {
    return format == 32 && fields.size() >= 3 && (fields[0] & 2U) && fields[2] == 0;
}

// EWMH _NET_WM_STATE action (0 remove, 1 add, 2 toggle) applied to the
// maximized state once per message: VERT and HORZ arrive together, and
// toggling per atom would cancel out. nullopt: no maximize atom or bad action.
// Hyprland (0.56, 0.57) never reports _NET_WM_STATE_MAXIMIZED_* to X11 apps;
// hypr-xcsd does for x11-csd windows, so apps that track it send "remove" to
// restore. Some never read it and send "add" from their button every time
// (Steam did before the report). For those "add" while maximized can only
// mean restore, so "add" flips (Hyprland 0.56 also toggles on any maximize
// request; 0.57 treats "add" as set); "remove" only ever restores.
constexpr std::optional<bool> requestedMaximized(uint32_t action, bool namesMaximize, bool maximized) {
    if (!namesMaximize)
        return std::nullopt;
    switch (action) {
        case 0: return false;
        case 1:
        case 2: return !maximized;
        default: return std::nullopt;
    }
}

// A maximize request from an app's own button follows a pointer click on that
// window. Requiring one keeps Omarchy's suppression for maximizes an app makes
// on its own (restoring state, re-asserting). The X message has no usable
// timestamp or source, so the compositor's input record decides.
constexpr int64_t CLICK_GRACE_MS = 1000;
constexpr bool followsClick(bool sameWindow, int64_t elapsedMs) {
    return sameWindow && elapsedMs >= 0 && elapsedMs <= CLICK_GRACE_MS;
}

// ICCCM WM_CHANGE_STATE carries the state a client asks for; IconicState (3)
// is how every toolkit's iconify (XIconifyWindow) asks to be minimized.
// WithdrawnState means unmapping, not minimizing, even though Hyprland files
// it as a minimize request; NormalState is a restore the desktop's dock owns.
constexpr uint32_t ICCCM_ICONIC_STATE = 3;
constexpr bool requestsIconify(uint8_t format, uint32_t state) {
    return format == 32 && state == ICCCM_ICONIC_STATE;
}

// An app's own minimize is honoured only as the user's: a click on the window
// while it has focus, and not a click that started a drag (which owns the
// press). Apps and games also minimize themselves (fullscreen games on focus
// loss), and the desktop's minimize moves the window and focus.
constexpr bool honoursMinimize(bool clicked, bool focused, bool dragging) {
    return clicked && focused && !dragging;
}

// What a native Wayland window asked for its frame, per decoration protocol:
// xdg-decoration (zxdg_toplevel_decoration_v1) or KDE server-decoration
// (org_kde_kwin_server_decoration, used by GTK3). Both number client 1 and
// server 2. Hyprland answers "server" to every request, so the request, not
// the answer, shows whether the app draws its own frame.
enum class FrameAsk { Absent, Unset, Client, Server };
constexpr FrameAsk frameAsk(bool present, uint32_t requestedMode) {
    if (!present)
        return FrameAsk::Absent;
    return requestedMode == 1 ? FrameAsk::Client : requestedMode == 2 ? FrameAsk::Server : FrameAsk::Unset;
}
// The window draws its own frame (tag wayland-csd, no server bar) when it asked
// for client-side decorations, or uses neither protocol (GTK4 always draws its
// own). A protocol object with no request, or KDE's "none", leaves the choice to
// the compositor, whose default is server-side: those windows keep the bar.
// xdg-decoration is the standard one, so it decides when both are present.
constexpr bool drawsOwnFrame(FrameAsk xdg, FrameAsk kde) {
    if (xdg != FrameAsk::Absent)
        return xdg == FrameAsk::Client;
    if (kde != FrameAsk::Absent)
        return kde == FrameAsk::Client;
    return true;
}

// The mode a window's decoration object should have been told, so that what it
// draws matches whether the server bar is hidden. Hyprland answers "server" to
// every request, and a conforming client then draws no frame: with the bar
// hidden it would have none. So a window judged to draw its own frame is told
// "client" while the plugin is loaded, and "server" (Hyprland's answer) again
// otherwise. nullopt: the object already has that mode.
constexpr std::optional<uint32_t> frameModeReply(bool ownFrame, bool loaded, uint32_t sentMode) {
    const uint32_t want = ownFrame && loaded ? 1 : 2;
    if (sentMode == want)
        return std::nullopt;
    return want;
}

// Initial commit resets a remap; map overwrites client flags even if the
// tag hasn't changed. Ordinary commits need a report only on transitions.
// Never rewrite stock flags for a window that stayed server-decorated.
constexpr bool needsFrameReport(bool ownFrame, bool tagged, bool initialOrMap) {
    return ownFrame != tagged || (ownFrame && initialOrMap);
}

// Hyprland seeds every v2+ toplevel with all four tiled edges, then
// forces maximized at map to discourage CSD. Restore those defaults on
// untag/unload. Before map a self-framed window has no layout yet.
struct XdgFrameStates {
    bool maximized;
    bool tiled;
    constexpr bool operator==(const XdgFrameStates&) const = default;
};
constexpr XdgFrameStates xdgFrameStates(bool ownFrame, bool mapped, bool floating, bool maximized) {
    if (!ownFrame)
        return {mapped, true};
    return {mapped && maximized, mapped && !floating};
}

// A frame may include subsurfaces outside the root. Only compensate
// when the entire xdg geometry is inset in the committed main surface.
constexpr bool insetFrame(double x, double y, double w, double h, double sw, double sh) {
    return (x > 0 || y > 0) && x >= 0 && y >= 0 && w > 0 && h > 0 && x + w <= sw && y + h <= sh;
}

// A draw clip is in output pixels. Only whole logical pixels inside it
// can occlude a neighbour when Hyprland scales the opaque region back.
inline std::pair<double, double> opaqueSpan(double start, double length, double scale) {
    const auto first = std::ceil(start / scale);
    const auto end   = std::floor((start + length) / scale);
    return {first, end > first ? end - first : 0};
}

// xdg-shell set/unset supplies the desired state directly. X11 first
// translates its EWMH action with requestedMaximized. Only a change consumes
// the click. A Wayland echo still gets a configure.
constexpr std::optional<bool> maximizeChange(std::optional<bool> request, bool maximized) {
    if (request == maximized)
        return std::nullopt;
    return request;
}

// What an app that asked to be minimized is told, per window. Hyprland has
// no minimized state; the desktop minimizes by moving the window to a special
// (hidden) workspace. A WM that refuses an iconify leaves WM_STATE Normal, but
// some toolkits (Qt) mark themselves minimized when they ask and ignore every
// later minimize until they see the WM report iconic and then normal. A
// client reads a property when it handles its change notification, not when
// it changed, so it only sees iconic if that is still the value then. Every
// iconic report is therefore followed by a _NET_WM_PING, and the app is not
// told normal again before it has answered (X events arrive in order, so the
// answer proves it read iconic), or the answer timed out.
//
//   state     event                      next      tell the app
//   None      Request                    Pending   -   (grace timer runs)
//   None      Refused                    Bouncing  IconicAwaitAck
//   Pending   Hidden                     Hiding    IconicAwaitAck
//   Pending   GraceExpired, Untagged     Bouncing  IconicAwaitAck  (desktop didn't hide it)
//   Pending   Unmapped, Reset            None      -
//   Pending   others                     Pending   -
//   Hiding    Acked                      Reported  -
//   Hiding    Unhidden, Untagged         Bouncing  -   (normal once it answers)
//   Hiding    Reset                      None      Normal
//   Hiding    Unmapped                   None      ClearRecord
//   Hiding    others                     Hiding    -
//   Reported  Unhidden, Untagged, Reset  None      Normal
//   Reported  Unmapped                   None      ClearRecord (Hyprland writes WM_STATE on unmap/remap)
//   Reported  others                     Reported  -
//   Bouncing  Acked, Reset               None      Normal
//   Bouncing  Request                    Pending   Normal  (a new click: its own grace;
//                                                  a latched app can't ask, so no
//                                                  round trip is owed)
//   Bouncing  Hidden                     Hiding    -   (already told iconic)
//   Bouncing  Unmapped                   None      ClearRecord
//   Bouncing  others                     Bouncing  -
//   None      others                     None      -
//
// Request: an iconify the gate accepted and announced. Refused: one it
// didn't (no click, not focused, dragging). Hidden: moved to a special
// workspace that isn't shown. Unhidden: moved anywhere shown, focused, or its
// special workspace shown. Acked: the pong, or a timeout. Untagged: the
// window lost x11-csd. Reset: the plugin unloads (or fails to load), with no
// time left to wait for an answer; a window whose answer is still owed is then
// marked on the X window (iconicUnfinished) and the next load resumes it:
// Request and Hidden if it is tagged and hidden, otherwise Refused.
enum class Iconic { None, Pending, Hiding, Reported, Bouncing };
enum class IconicEvent { Request, Refused, Hidden, Unhidden, GraceExpired, Acked, Unmapped, Untagged, Reset };
enum class IconicReport { Nothing, IconicAwaitAck, Normal, ClearRecord };
struct IconicStep {
    Iconic       next;
    IconicReport report = IconicReport::Nothing;
    constexpr bool operator==(const IconicStep&) const = default;
};
constexpr int64_t ICONIFY_HIDE_GRACE_MS  = 2000; // the desktop's minimize to land
constexpr int64_t ICONIFY_ACK_TIMEOUT_MS = 2000; // a hung app's pong
constexpr int64_t ICONIFY_NO_PING_MS     = 250;  // apps without _NET_WM_PING
constexpr IconicStep iconicStep(Iconic s, IconicEvent e) {
    using enum IconicEvent;
    using R = IconicReport;
    switch (s) {
        case Iconic::None:
            if (e == Request)
                return {Iconic::Pending};
            if (e == Refused)
                return {Iconic::Bouncing, R::IconicAwaitAck};
            return {Iconic::None};
        case Iconic::Pending:
            switch (e) {
                case Hidden: return {Iconic::Hiding, R::IconicAwaitAck};
                case GraceExpired:
                case Untagged: return {Iconic::Bouncing, R::IconicAwaitAck};
                case Unmapped:
                case Reset: return {Iconic::None};
                default: return {Iconic::Pending};
            }
        case Iconic::Hiding:
            switch (e) {
                case Acked: return {Iconic::Reported};
                case Unhidden:
                case Untagged: return {Iconic::Bouncing};
                case Reset: return {Iconic::None, R::Normal};
                case Unmapped: return {Iconic::None, R::ClearRecord};
                default: return {Iconic::Hiding};
            }
        case Iconic::Reported:
            switch (e) {
                case Unhidden:
                case Untagged:
                case Reset: return {Iconic::None, R::Normal};
                case Unmapped: return {Iconic::None, R::ClearRecord};
                default: return {Iconic::Reported};
            }
        case Iconic::Bouncing:
            switch (e) {
                case Acked:
                case Reset: return {Iconic::None, R::Normal};
                case Request: return {Iconic::Pending, R::Normal};
                case Hidden: return {Iconic::Hiding};
                case Unmapped: return {Iconic::None, R::ClearRecord};
                default: return {Iconic::Bouncing};
            }
    }
    return {Iconic::None};
}
// Each record has one timer, and the states that wait need it running:
// Pending waits for the desktop (grace), Hiding and Bouncing for the app's
// answer (ack timeout). So no record waits forever: when the timer fires,
// Pending gets GraceExpired and Hiding/Bouncing get Acked (iconicTimeout).
//   Grace       (re)start the desktop's grace: entering Pending, or a new click
//   AckTimeout  a new ping went out, or a restore came before the answer
//   Settle      the answer already came: finish on the next loop turn
//   Disarm      nothing left to wait for (Reported, or the record ends)
//   Keep        a self-loop of a waiting state: its timer is already running
// An app without _NET_WM_PING has no answer to wait for; the runtime then
// shortens AckTimeout to ICONIFY_NO_PING_MS.
enum class IconicTimer { Keep, Grace, AckTimeout, Settle, Disarm };
constexpr bool iconicWaits(Iconic s) {
    return s == Iconic::Pending || s == Iconic::Hiding || s == Iconic::Bouncing;
}
constexpr IconicTimer iconicTimer(Iconic prev, IconicEvent e, IconicStep step, bool answered) {
    if (step.next == Iconic::Pending)
        return prev != Iconic::Pending || e == IconicEvent::Request ? IconicTimer::Grace : IconicTimer::Keep;
    if (step.report == IconicReport::IconicAwaitAck)
        return IconicTimer::AckTimeout;
    if (step.next == Iconic::Bouncing && prev == Iconic::Hiding)
        return answered ? IconicTimer::Settle : IconicTimer::AckTimeout;
    if (!iconicWaits(step.next))
        return IconicTimer::Disarm;
    return IconicTimer::Keep;
}
constexpr IconicEvent iconicTimeout(Iconic s) {
    return s == Iconic::Pending ? IconicEvent::GraceExpired : IconicEvent::Acked;
}
// Unloading mid-request: the app may still be latched, so the next load must
// finish the answer.
constexpr bool iconicUnfinished(Iconic s) {
    return s == Iconic::Pending || s == Iconic::Hiding || s == Iconic::Bouncing;
}
}
