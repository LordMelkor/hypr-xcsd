#include "../decoration-policy.hpp"
#include <array>
#include <cassert>
int main() {
    using Xcsd::requestsNoDecorations;
    const std::array<uint32_t, 5> none{2, 0, 0, 0, 0};
    const std::array<uint32_t, 5> server{2, 0, 1, 0, 0};
    const std::array<uint32_t, 5> unspecified{0, 0, 0, 0, 0};
    assert(requestsNoDecorations(32, none));
    assert(!requestsNoDecorations(32, server));
    assert(!requestsNoDecorations(32, unspecified));
    assert(!requestsNoDecorations(8, none));
    assert(!requestsNoDecorations(0, {}));
    assert(!requestsNoDecorations(32, std::span(none).first(2)));
    // Tag changes over time are exercised on a real window in x11-decoration.py.

    using Xcsd::requestedMaximized;
    assert(requestedMaximized(1, true, false) == true);   // add (Steam's click) maximizes
    assert(requestedMaximized(1, true, true) == false);   // the app was never told: its next add restores
    assert(requestedMaximized(0, true, true) == false);   // remove
    assert(requestedMaximized(0, true, false) == false);
    assert(requestedMaximized(2, true, false) == true);   // toggle, once per message
    assert(requestedMaximized(2, true, true) == false);
    assert(!requestedMaximized(1, false, false));          // e.g. only _NET_WM_STATE_FULLSCREEN
    assert(!requestedMaximized(3, true, false));           // invalid action

    using Xcsd::followsClick;
    assert(followsClick(true, 0));
    assert(followsClick(true, 1000));
    assert(!followsClick(true, 1001)); // self-maximize later
    assert(!followsClick(false, 10));                     // click was on another window
    assert(!followsClick(true, -1));                      // clock went backwards

    using Xcsd::requestsIconify;
    assert(requestsIconify(32, 3));   // IconicState: an app's own minimize button
    assert(!requestsIconify(32, 1));  // NormalState: restore belongs to the dock
    assert(!requestsIconify(32, 0));  // WithdrawnState: unmap, not minimize
    assert(!requestsIconify(8, 3));   // malformed message

    using Xcsd::honoursMinimize;
    assert(honoursMinimize(true, true, false));
    assert(!honoursMinimize(false, true, false)); // the app minimized itself
    assert(!honoursMinimize(true, false, false)); // e.g. a game minimizing on focus loss
    assert(!honoursMinimize(true, true, true));   // the press started a title-bar drag

    // Who draws a Wayland window's frame, from what it asked each protocol.
    using Xcsd::FrameAsk, Xcsd::frameAsk, Xcsd::drawsOwnFrame;
    assert(frameAsk(false, 1) == FrameAsk::Absent);
    assert(frameAsk(true, 0) == FrameAsk::Unset);  // object, no request (or KDE "none")
    assert(frameAsk(true, 1) == FrameAsk::Client);
    assert(frameAsk(true, 2) == FrameAsk::Server);
    assert(frameAsk(true, 7) == FrameAsk::Unset);
    assert(!drawsOwnFrame(FrameAsk::Server, FrameAsk::Client)); // xdg-decoration decides when both exist
    assert(drawsOwnFrame(FrameAsk::Client, FrameAsk::Server));
    assert(!drawsOwnFrame(FrameAsk::Absent, FrameAsk::Unset));
    assert(drawsOwnFrame(FrameAsk::Absent, FrameAsk::Absent));  // GTK4/libadwaita
    assert(drawsOwnFrame(FrameAsk::Absent, FrameAsk::Client));  // GTK3 header bar
    assert(!drawsOwnFrame(FrameAsk::Absent, FrameAsk::Server)); // GTK3 plain window
    assert(drawsOwnFrame(FrameAsk::Client, FrameAsk::Absent));  // Chromium's own frame
    assert(!drawsOwnFrame(FrameAsk::Server, FrameAsk::Absent)); // Qt, terminals, Chromium's system title bar
    assert(!drawsOwnFrame(FrameAsk::Unset, FrameAsk::Absent));  // left to the compositor: server

    // What the decoration object is told back, so it agrees with the bar.
    using Xcsd::frameModeReply;
    assert(frameModeReply(true, true, 2) == 1u);   // Hyprland said server to a self-framed window
    assert(!frameModeReply(true, true, 1));        // already told client
    assert(!frameModeReply(false, true, 2));       // keeps the bar: Hyprland's answer stands
    assert(frameModeReply(false, true, 1) == 2u);  // switched to asking for server: bar returns
    assert(frameModeReply(true, false, 1) == 2u);  // unload: Hyprland's answer again, with the bar

    using Xcsd::needsFrameReport;
    assert(needsFrameReport(true, false, true));   // loaded between initial configure and map
    assert(needsFrameReport(true, true, true));    // map forces maximized despite the existing tag
    assert(!needsFrameReport(false, false, true)); // server frame stays stock at map
    assert(needsFrameReport(false, true, false));  // give the frame back on untag
    assert(needsFrameReport(true, false, false));  // switch to client decorations mid-life
    assert(!needsFrameReport(true, true, false));  // ordinary redraw

    using Xcsd::XdgFrameStates, Xcsd::xdgFrameStates, Xcsd::maximizeChange;
    constexpr XdgFrameStates normal{false, false}, maximized{true, false}, tiled{false, true}, both{true, true};
    assert(xdgFrameStates(true, false, false, true) == normal); // initial configure, even on remap
    assert(xdgFrameStates(true, true, true, false) == normal);
    assert(xdgFrameStates(true, true, true, true) == maximized);
    assert(xdgFrameStates(true, true, false, false) == tiled);
    assert(xdgFrameStates(true, true, false, true) == both);
    assert(xdgFrameStates(false, true, true, false) == both);   // give Hyprland its defaults back
    assert(xdgFrameStates(false, false, true, false) == tiled);

    using Xcsd::insetFrame;
    assert(insetFrame(14, 12, 800, 560, 828, 589));
    assert(insetFrame(0, 12, 800, 560, 800, 572));
    assert(insetFrame(10, 0, 800, 560, 810, 560));
    assert(!insetFrame(0, 0, 800, 560, 840, 600));
    assert(!insetFrame(-2, 3, 800, 560, 840, 600));
    assert(!insetFrame(2, 3, 800, 560, 801, 600));
    assert(!insetFrame(2, 3, 800, 560, 840, 562));
    assert(!insetFrame(2, 3, 0, 560, 840, 600));

    using Xcsd::opaqueSpan;
    assert((opaqueSpan(700, 800, 1) == std::pair{700., 800.}));
    assert((opaqueSpan(11, 20, 1.5) == std::pair{8., 12.}));
    assert((opaqueSpan(-11, 20, 1.5) == std::pair{-7., 13.}));
    assert((opaqueSpan(1, 1, 2) == std::pair{1., 0.}));

    assert(maximizeChange(true, false) == true);
    assert(maximizeChange(false, true) == false);
    assert(!maximizeChange(true, true));
    assert(!maximizeChange(false, false));

    // X11 iconify contract. Each event specifies the next state, what the
    // client is told and how long we can wait. A restore before the pong
    // must defer Normal. A stale pong cannot end a new request's grace.
    using Xcsd::Iconic, Xcsd::IconicEvent, Xcsd::IconicStep, Xcsd::IconicTimer;
    using enum IconicEvent;
    using R = Xcsd::IconicReport;
    using T = IconicTimer;
    struct Outcome {
        IconicStep step;
        T timer;
        T afterPong = timer;
    };
    constexpr Outcome idle{{Iconic::None}, T::Disarm};
    constexpr Outcome start{{Iconic::Pending}, T::Grace}, retry{{Iconic::Pending, R::Normal}, T::Grace};
    constexpr Outcome pending{{Iconic::Pending}, T::Keep};
    constexpr Outcome hide{{Iconic::Hiding, R::IconicAwaitAck}, T::AckTimeout}, hiding{{Iconic::Hiding}, T::Keep};
    constexpr Outcome refuse{{Iconic::Bouncing, R::IconicAwaitAck}, T::AckTimeout}, bouncing{{Iconic::Bouncing}, T::Keep};
    constexpr Outcome restore{{Iconic::Bouncing}, T::AckTimeout, T::Settle};
    constexpr Outcome reported{{Iconic::Reported}, T::Disarm}, finish{{Iconic::None, R::Normal}, T::Disarm};
    constexpr Outcome clear{{Iconic::None, R::ClearRecord}, T::Disarm};
    constexpr IconicEvent events[] = {Request, Refused, Hidden, Unhidden, GraceExpired, Acked, Unmapped, Untagged, Reset};
    struct Row {
        Iconic from;
        bool waiting;
        std::array<Outcome, std::size(events)> outcomes;
    };
    constexpr Row rows[] = {
        //                         Request   Refused   Hidden    Unhidden  GraceExpired  Acked     Unmapped  Untagged  Reset
        {Iconic::None,     false, {start,    refuse,   idle,     idle,     idle,         idle,     idle,     idle,     idle}},
        {Iconic::Pending,  true,  {start,    pending,  hide,     pending,  refuse,       pending,  idle,     refuse,   idle}},
        {Iconic::Hiding,   true,  {hiding,   hiding,   hiding,   restore,  hiding,       reported, clear,    restore,  finish}},
        {Iconic::Reported, false, {reported, reported, reported, finish,   reported,     reported, clear,    finish,   finish}},
        {Iconic::Bouncing, true,  {retry,    bouncing, hiding,   bouncing, bouncing,     finish,   clear,    bouncing, finish}},
    };
    for (const auto& row : rows) {
        // Every outstanding answer needs a timer and a hand-off on unload.
        assert(Xcsd::iconicWaits(row.from) == row.waiting);
        assert(Xcsd::iconicUnfinished(row.from) == row.waiting);
        for (size_t i = 0; i < std::size(events); ++i) {
            const auto step = Xcsd::iconicStep(row.from, events[i]);
            const auto& expected = row.outcomes[i];
            assert(step == expected.step);
            assert(Xcsd::iconicTimer(row.from, events[i], step, false) == expected.timer);
            assert(Xcsd::iconicTimer(row.from, events[i], step, true) == expected.afterPong);
        }
    }
    // No desktop action, no client reply: grace must initiate the iconic
    // round trip and an answer timeout must finish it even for a hung app.
    assert(Xcsd::iconicTimeout(Iconic::Pending) == GraceExpired);
    assert(Xcsd::iconicTimeout(Iconic::Hiding) == Acked);
    assert(Xcsd::iconicTimeout(Iconic::Bouncing) == Acked);
}
