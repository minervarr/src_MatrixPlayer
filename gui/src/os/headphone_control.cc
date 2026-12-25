#include "os/headphone_control.hh"

#ifdef MATRIX_HAVE_SONY

#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

extern "C" {
#include "sony/sony_link.h"
#include "sony/sony_linux.h"
#include "sony/sony_messages.h"
#include "sony/sony_v1.h"
}

namespace headphones {

namespace {

uint32_t nowMs() {
    using namespace std::chrono;
    return static_cast<uint32_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// The service the headphones expose their control channel on (observed on the XM4).
constexpr uint8_t kUuid[16] = {0x96, 0xCC, 0x20, 0x3E, 0x50, 0x68, 0x46, 0xAD,
                               0xB3, 0x2D, 0xE3, 0x16, 0xF5, 0xE0, 0x69, 0xBA};

struct Command {
    std::vector<uint8_t> write;     // the setting to send
    std::vector<uint8_t> readback;  // the read request that confirms it
    std::function<bool(const State&)> confirmed;
    std::string what;               // for the error text
};

}  // namespace

struct HeadphoneControl::Impl {
    mutable std::mutex mu;
    State st;
    std::deque<Command> queue;
    std::atomic<bool> cancel{false};
    std::function<void()> onChange;
    std::thread worker;

    sony_link link{};
    int delivered = 0;

    void notify() { if (onChange) onChange(); }

    static void onFrame(void* user, const sony_frame* f) {
        auto* self = static_cast<Impl*>(user);
        self->delivered++;
        bool changed;
        {
            std::lock_guard<std::mutex> lk(self->mu);
            changed = applyPayload(self->st, f->payload, f->payload_len);
        }
        if (changed) self->notify();
    }

    // Pump the link for up to `ms`, or until `until()` holds.
    template <class Pred>
    bool pump(uint32_t ms, Pred until) {
        const uint32_t t0 = nowMs();
        while (!cancel.load() && nowMs() - t0 < ms) {
            if (sony_link_step(&link, nowMs(), 100) != SONY_OK) return false;
            if (until()) return true;
        }
        return until();
    }

    bool sendAndWait(const std::vector<uint8_t>& payload, bool expectReply) {
        const int before = delivered;
        if (sony_link_send(&link, SONY_DT_DATA_MDR, payload.data(), payload.size(), nowMs()) != SONY_OK)
            return false;
        return pump(5000, [&] { return link.sess.state == SONY_SESS_IDLE &&
                                       (!expectReply || delivered > before); });
    }

    void fail(const std::string& why) {
        {
            std::lock_guard<std::mutex> lk(mu);
            st.error = why;
        }
        notify();
    }

    void run(std::string mac) {
        uint8_t addr[6];
        sony_transport raw{};
        if (sony_linux_parse_mac(mac.c_str(), addr) != 0) { fail("Bad Bluetooth address " + mac); return; }
        if (sony_linux_connect(addr, kUuid, 0, 8000, &raw) != 0) {
            fail("Headphone control link failed: the headphones did not accept the connection.");
            return;
        }
        sony_session_config cfg{1000, 3, 0};
        sony_link_init(&link, &raw, &cfg, &Impl::onFrame, this);

        // Handshake, then ask for everything we show. Reads only.
        uint8_t hs[2];
        sony_msg_get_protocol_info(hs);
        if (!sendAndWait({hs[0], hs[1]}, true)) { fail("The headphones did not answer the handshake."); raw.close(raw.ctx); return; }
        {
            std::lock_guard<std::mutex> lk(mu);
            st.linked = true;
            st.error.clear();
        }
        notify();
        size_t n = 0;
        const Request* reqs = initialRequests(&n);
        for (size_t i = 0; i < n && !cancel.load(); ++i) sendAndWait({reqs[i].bytes[0], reqs[i].bytes[1]}, true);

        uint32_t lastPoll = nowMs();
        while (!cancel.load()) {
            Command c;
            bool have = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!queue.empty()) { c = std::move(queue.front()); queue.pop_front(); have = true; }
            }
            if (have) {
                bool ok = sendAndWait(c.write, false) && sendAndWait(c.readback, true);
                bool matches;
                { std::lock_guard<std::mutex> lk(mu); matches = ok && c.confirmed(st); }
                if (!ok) fail("The headphones did not answer while changing " + c.what + ".");
                else if (!matches) fail("The headphones did not confirm the change of " + c.what + ".");
                else { { std::lock_guard<std::mutex> lk(mu); st.error.clear(); } notify(); }
                continue;
            }
            if (sony_link_step(&link, nowMs(), 100) != SONY_OK) {
                fail("The headphones closed the control link.");
                break;
            }
            if (nowMs() - lastPoll > 30000) {  // keep the battery figure honest
                lastPoll = nowMs();
                sendAndWait({0x10, 0x00}, true);
            }
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            st.linked = false;
        }
        if (raw.close) raw.close(raw.ctx);
    }

    void enqueue(Command c) {
        std::lock_guard<std::mutex> lk(mu);
        queue.push_back(std::move(c));
    }
};

HeadphoneControl::HeadphoneControl() = default;
HeadphoneControl::~HeadphoneControl() { close(); }

void HeadphoneControl::open(const std::string& mac) {
    if (impl_ && mac_ == mac) return;
    close();
    mac_ = mac;
    impl_ = std::make_shared<Impl>();
    impl_->onChange = onChange_;
    Impl* raw = impl_.get();
    impl_->worker = std::thread([raw, mac] { raw->run(mac); });
}

void HeadphoneControl::close() {
    if (!impl_) return;
    impl_->cancel.store(true);
    if (impl_->worker.joinable()) impl_->worker.join();  // bounded: every wait inside polls cancel
    impl_.reset();
    mac_.clear();
}

State HeadphoneControl::state() const {
    if (!impl_) return {};
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->st;
}

void HeadphoneControl::setNoiseMode(NoiseMode mode, int level) {
    if (!impl_) return;
    uint8_t b[8];
    size_t n = 0;
    switch (mode) {
    case NoiseMode::Off:             n = sony_v1_build_nc_off(0, b); break;
    case NoiseMode::NoiseCancelling: n = sony_v1_build_nc_dual(0, b); break;
    case NoiseMode::Ambient:         n = sony_v1_build_ambient_on(0, static_cast<uint8_t>(level), b); break;
    default: return;
    }
    if (n == 0) return;
    Command c;
    c.write.assign(b, b + n);
    c.readback = {0x66, 0x02};
    c.what = "noise cancelling";
    c.confirmed = [mode, level](const State& s) {
        return s.noise == mode && (mode != NoiseMode::Ambient || s.ambientLevel == level);
    };
    impl_->enqueue(std::move(c));
}

void HeadphoneControl::setEqPreset(int preset) {
    if (!impl_ || preset < 0 || preset > 0xFF) return;
    uint8_t b[4];
    size_t n = sony_v1_build_eq_preset(static_cast<uint8_t>(preset), b);
    Command c;
    c.write.assign(b, b + n);
    c.readback = {0x56, 0x01};
    c.what = "the equaliser";
    c.confirmed = [preset](const State& s) { return s.eqPreset == preset; };
    impl_->enqueue(std::move(c));
}

void HeadphoneControl::refresh() {
    if (!impl_) return;
    size_t n = 0;
    const Request* reqs = initialRequests(&n);
    for (size_t i = 0; i < n; ++i) {
        Command c;
        c.readback = {reqs[i].bytes[0], reqs[i].bytes[1]};
        c.confirmed = [](const State&) { return true; };
        c.what = "the state";
        // a read only: write is empty, so send just the read
        c.write = c.readback;
        impl_->enqueue(std::move(c));
    }
}

}  // namespace headphones

#endif  // MATRIX_HAVE_SONY
