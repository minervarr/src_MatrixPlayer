#pragma once
// The HEADPHONES' own settings, over their own control link.
//
// Sony headphones take settings (noise cancelling, ambient level, equaliser
// preset) on a Bluetooth RFCOMM channel that is separate from the A2DP stream.
// Changing them never touches a sample of ours, so bit-perfection and the signal
// chain are not involved. The protocol lives in framework/sony (portable C11)
// and framework/sony_linux (kernel RFCOMM transport); this is the app-shaped half.
//
// Same rules as os/speaker_volume.hh:
//  1. Nothing blocks the caller. open() starts a worker and returns; a request
//     made while connecting is queued and sent once the link answers.
//  2. Nothing is invented. A setting is reported as it was READ BACK from the
//     headphones after the write; if the read-back does not match, State.error
//     says so in words and the old value stays.
#include <functional>
#include <memory>
#include <string>

#include "os/headphone_state.hh"

#ifdef MATRIX_HAVE_SONY

namespace headphones {

class HeadphoneControl {
public:
    HeadphoneControl();
    ~HeadphoneControl();
    HeadphoneControl(const HeadphoneControl&) = delete;
    HeadphoneControl& operator=(const HeadphoneControl&) = delete;

    // Called from the worker thread when the state CHANGES. Thread-safe, no
    // re-entry into this object. Set before open().
    void setOnChange(std::function<void()> cb) { onChange_ = std::move(cb); }

    // Connects to the headphones at `mac` ("AA:BB:CC:DD:EE:FF") on a worker thread.
    void open(const std::string& mac);
    void close();
    bool isOpen() const { return impl_ != nullptr; }
    const std::string& mac() const { return mac_; }

    // Writes, then reads back. Thread-safe, never blocks.
    void setNoiseMode(NoiseMode mode, int ambientLevel = 10);  // level 2..20, Ambient only
    void setEqPreset(int preset);
    void refresh();                                            // re-reads everything

    State state() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::string mac_;
    std::function<void()> onChange_;
};

}  // namespace headphones

#endif  // MATRIX_HAVE_SONY
