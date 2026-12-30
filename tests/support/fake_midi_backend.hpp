#pragma once

// A stand-in for this Mac's MIDI ports: the devices on a "rack" that a test plugs and unplugs. Nothing real is opened.

#include "control/midi_backend.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace avgen::testsupport {

struct FakeMidiRack {
    class Backend final : public control::detail::MidiInputBackend {
    public:
        Backend(FakeMidiRack& rack, control::detail::MidiInbox& inbox)
            : rack_(rack), inbox_(inbox) {
            rack_.backend = this;
        }
        Result<void> open(const std::string& filter) override {
            close();
            filter_ = filter;
            open_ = true;
            for (const std::string& name : rack_.present) {
                connect(name);
            }
            if (connected_.empty() && !control::detail::midiFilterIsWildcard(filter)) {
                open_ = false;
                return fail("no MIDI source matches '{}'", filter);
            }
            return {};
        }
        void close() override {
            for (const auto& [name, slot] : connected_) {
                inbox_.disconnectDevice(slot);
            }
            connected_.clear();
            open_ = false;
        }
        [[nodiscard]] bool isOpen() const override { return open_; }
        [[nodiscard]] std::vector<std::string> connectedSources() const override {
            std::vector<std::string> names;
            for (const auto& [name, slot] : connected_) {
                names.push_back(name);
            }
            return names;
        }
        void connect(const std::string& name) {
            if (open_ && control::detail::midiFilterMatches(filter_, name)) {
                connected_[name] = inbox_.connectDevice("fake:" + name, name, false);
            }
        }
        void disconnect(const std::string& name) {
            if (const auto it = connected_.find(name); it != connected_.end()) {
                inbox_.disconnectDevice(it->second);
                connected_.erase(it);
            }
        }
        // A message from `name`; false when it is not being listened to.
        bool send(const std::string& name, control::MidiKind kind, std::uint8_t data1, std::uint8_t data2) {
            const auto it = connected_.find(name);
            if (it == connected_.end()) {
                return false;
            }
            control::MidiMessage m{};
            m.kind = kind;
            m.data1 = data1;
            m.data2 = data2;
            m.device = it->second;
            inbox_.push({&m, 1});
            return true;
        }

    private:
        FakeMidiRack& rack_;
        control::detail::MidiInbox& inbox_;
        std::string filter_;
        bool open_ = false;
        std::map<std::string, std::uint16_t> connected_;
    };

    std::vector<std::string> present;
    Backend* backend = nullptr;

    [[nodiscard]] control::MidiInput::BackendFactory factory() {
        return [this](control::detail::MidiInbox& inbox) { return std::make_unique<Backend>(*this, inbox); };
    }
    void plug(const std::string& name) {
        present.push_back(name);
        backend->connect(name);
    }
    void unplug(const std::string& name) {
        std::erase(present, name);
        backend->disconnect(name);
    }
    bool noteOn(const std::string& name, std::uint8_t key) {
        return backend->send(name, control::MidiKind::NoteOn, key, 100);
    }
};

} // namespace avgen::testsupport
