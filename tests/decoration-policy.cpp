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
    // Full transition sequence: no hint -> CSD -> SSD -> deleted -> malformed -> CSD.
    assert(!requestsNoDecorations(0, {}));
    assert(requestsNoDecorations(32, none));
    assert(!requestsNoDecorations(32, server));
    assert(!requestsNoDecorations(0, {}));
    assert(!requestsNoDecorations(32, std::span(none).first(1)));
    assert(requestsNoDecorations(32, none));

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
    assert(followsClick(true, Xcsd::CLICK_GRACE_MS));
    assert(!followsClick(true, Xcsd::CLICK_GRACE_MS + 1)); // self-maximize later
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
    assert(frameModeReply(true, true, true, 2) == 1u);   // Hyprland said server to a self-framed window
    assert(!frameModeReply(true, true, true, 1));        // already told client
    assert(!frameModeReply(true, false, true, 2));       // keeps the bar: Hyprland's answer stands
    assert(frameModeReply(true, false, true, 1) == 2u);  // switched to asking for server: bar returns
    assert(frameModeReply(true, true, false, 1) == 2u);  // unload: Hyprland's answer again, with the bar
    assert(!frameModeReply(false, true, true, 0));       // no object (GTK4): nothing to tell

    // A Wayland app's maximize request (set or unset alike) flips.
    assert(requestedMaximized(Xcsd::XDG_MAXIMIZE_ACTION, true, false) == true);
    assert(requestedMaximized(Xcsd::XDG_MAXIMIZE_ACTION, true, true) == false);

    // The minimized-report machine: every state against every event.
    using Xcsd::Iconic, Xcsd::IconicEvent, Xcsd::IconicReport, Xcsd::IconicStep, Xcsd::iconicStep;
    using enum IconicEvent;
    using R = IconicReport;
    constexpr IconicEvent ALL[]    = {Request, Refused, Hidden, Unhidden, GraceExpired, Acked, Unmapped, Untagged, Reset};
    constexpr Iconic      STATES[] = {Iconic::None, Iconic::Pending, Iconic::Hiding, Iconic::Reported, Iconic::Bouncing};
    auto expect = [](Iconic s, IconicEvent e) -> IconicStep {
        switch (s) {
            case Iconic::None:
                return e == Request ? IconicStep{Iconic::Pending} :
                    e == Refused    ? IconicStep{Iconic::Bouncing, R::IconicAwaitAck} : // undo a refused request
                                      IconicStep{Iconic::None};
            case Iconic::Pending:
                return e == Hidden                     ? IconicStep{Iconic::Hiding, R::IconicAwaitAck} :
                    e == GraceExpired || e == Untagged ? IconicStep{Iconic::Bouncing, R::IconicAwaitAck} : // dock off
                    e == Unmapped || e == Reset        ? IconicStep{Iconic::None} :
                                                         IconicStep{Iconic::Pending}; // e.g. GTK's second iconify
            case Iconic::Hiding:
                return e == Acked                  ? IconicStep{Iconic::Reported} :
                    e == Unhidden || e == Untagged ? IconicStep{Iconic::Bouncing} : // quick restore: wait for the answer
                    e == Reset                     ? IconicStep{Iconic::None, R::Normal} :
                    e == Unmapped                  ? IconicStep{Iconic::None, R::ClearRecord} :
                                                     IconicStep{Iconic::Hiding};
            case Iconic::Reported:
                return e == Unhidden || e == Untagged || e == Reset ? IconicStep{Iconic::None, R::Normal} :
                    e == Unmapped                                   ? IconicStep{Iconic::None, R::ClearRecord} :
                                                                      IconicStep{Iconic::Reported};
            case Iconic::Bouncing:
                return e == Acked || e == Reset ? IconicStep{Iconic::None, R::Normal} :
                    e == Request                ? IconicStep{Iconic::Pending, R::Normal} : // new click, new grace
                    e == Hidden                 ? IconicStep{Iconic::Hiding} :
                    e == Unmapped               ? IconicStep{Iconic::None, R::ClearRecord} :
                                                  IconicStep{Iconic::Bouncing};
        }
        return {Iconic::None};
    };
    for (auto s : STATES)
        for (auto e : ALL)
            assert(iconicStep(s, e) == expect(s, e));
    // Invariant: a state the app was told iconic in is only left for another
    // such state or with Normal/ClearRecord: a visible window is never left
    // believing it is iconic.
    auto toldIconic = [](Iconic s) { return s == Iconic::Hiding || s == Iconic::Reported || s == Iconic::Bouncing; };
    for (auto s : STATES)
        for (auto e : ALL) {
            const auto step = iconicStep(s, e);
            if (toldIconic(s))
                assert(toldIconic(step.next) || step.report == R::Normal || step.report == R::ClearRecord);
            // ...and only entered with the report that tells it (and pings).
            if (!toldIconic(s) && toldIconic(step.next))
                assert(step.report == R::IconicAwaitAck);
            // Normal is only ever said after the answer (Acked), or when there
            // is none to wait for: unload, unmap, a fresh request.
            if (step.report == R::Normal && s != Iconic::Reported)
                assert(e == Acked || e == Reset || e == Request);
        }
    for (auto s : STATES)
        assert(iconicStep(s, Reset).next == Iconic::None);
    // Review cases. Refused, clicked Request, stale Acked, Hidden: ends hidden-and-told.
    {
        auto s = iconicStep(Iconic::None, Refused).next;
        s      = iconicStep(s, Request).next;
        s      = iconicStep(s, Acked).next;
        assert(iconicStep(s, Hidden) == (IconicStep{Iconic::Hiding, R::IconicAwaitAck}));
    }
    // Hidden then restored before the app answered: normal only after the answer.
    {
        auto s = iconicStep(iconicStep(Iconic::None, Request).next, Hidden).next;
        assert(iconicStep(s, Unhidden) == IconicStep{Iconic::Bouncing});
        assert(iconicStep(Iconic::Bouncing, Acked) == (IconicStep{Iconic::None, R::Normal}));
    }
    // The timer: no record waits without one running, and its firing ends the wait.
    using Xcsd::IconicTimer, Xcsd::iconicTimer, Xcsd::iconicWaits, Xcsd::iconicTimeout;
    for (auto s : STATES)
        for (auto e : ALL)
            for (bool answered : {false, true}) {
                const auto step = iconicStep(s, e);
                const auto t    = iconicTimer(s, e, step, answered);
                if (iconicWaits(step.next)) {
                    assert(t != IconicTimer::Disarm);
                    // Keep only where the same wait goes on with its timer running:
                    // a self-loop, or Bouncing -> Hiding on the same ping.
                    auto awaitsAnswer = [](Iconic x) { return x == Iconic::Hiding || x == Iconic::Bouncing; };
                    if (t == IconicTimer::Keep)
                        assert(s == step.next || (awaitsAnswer(s) && awaitsAnswer(step.next)));
                    // A new click's request gets its own grace.
                    if (e == Request && step.next == Iconic::Pending)
                        assert(t == IconicTimer::Grace);
                } else
                    assert(t == IconicTimer::Disarm);
                // A new ping is always given the full answer timeout.
                if (step.report == R::IconicAwaitAck)
                    assert(t == IconicTimer::AckTimeout);
                // Settling at once only after the answer came.
                if (t == IconicTimer::Settle)
                    assert(answered);
            }
    // Firing only the timer ends every wait: grace, then at most one answer timeout.
    for (auto s : STATES) {
        auto cur = s;
        for (int i = 0; i < 3 && iconicWaits(cur); i++)
            cur = iconicStep(cur, iconicTimeout(cur)).next;
        assert(!iconicWaits(cur));
    }
    // The case the adversarial review found: a carried-out minimize waits for
    // the answer with the timeout running, not disarmed.
    assert(iconicTimer(Iconic::Pending, Hidden, iconicStep(Iconic::Pending, Hidden), false) == IconicTimer::AckTimeout);
    // Unload hand-off: exactly the states whose answer is still owed.
    for (auto s : STATES)
        assert(Xcsd::iconicUnfinished(s) == (s == Iconic::Pending || s == Iconic::Hiding || s == Iconic::Bouncing));
}
