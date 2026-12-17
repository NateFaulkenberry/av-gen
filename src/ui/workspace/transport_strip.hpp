#pragma once

// ADR-2895: the transport strip, one function for both workspaces. Edit docks it under its viewport and Inspect does
// the same: play or pause, stop, a frame back and forward, the time and length, a scrub bar, loop, rate and volume.
// Play, pause, stop, loop, rate and volume are Studio's own transport (the hooks); a seek, from the scrub bar or a
// step, goes through `sequencer.set_playhead` so the engine alone decides whether a show's clock may move.

#include "ui/edit/transport_logic.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <functional>

namespace avgen::ui::workspace {

struct TransportHooks {
    std::function<edit::TransportFacts()> transport;
    std::function<void()> play;
    std::function<void()> pause;
    std::function<void()> stop;
    std::function<void(bool)> setLoop;
    std::function<void(double)> setRate;
    std::function<void(float)> setVolume;
};

class TransportStrip {
public:
    TransportStrip(session::SessionClient& client, studio::StudioStore& store) : client_(&client), store_(&store) {}
    void draw(const TransportHooks& hooks); // the strip's contents, inside whatever window the caller opened
    void seek(double seconds);              // the newest wanted position wins (sent when the last answer is in)
    void reset();                           // a project change forgets a pending seek

private:
    session::SessionClient* client_;
    studio::StudioStore* store_;
    edit::SeekCoalescer seeks_;
    session::CallHandle seekCall_;
    bool scrubbing_ = false;
    double scrubSeconds_ = 0.0;
};

} // namespace avgen::ui::workspace
