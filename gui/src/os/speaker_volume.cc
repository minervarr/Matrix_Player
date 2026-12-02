#ifdef MATRIX_HAVE_XBOOM

#include "os/speaker_volume.hh"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>

#include "xboom/platform/linux/rfcomm.hpp"
#include "xboom/runner.hpp"
#include "xboom/session.hpp"

struct SpeakerVolume::Impl {
    mutable std::mutex mu;
    std::unique_ptr<xboom::SessionRunner> runner;
    std::atomic<bool> cancel{false};
    bool connecting = false;
    int  pending = 0;          // steps asked for while connecting
    std::string error;

    // Sends one step. Caller holds mu.
    void sendStep(int delta) {
        if (!runner) return;
        // Never invent a level: the speaker has to have said one.
        std::optional<int> next = runner->session().next_volume_step(delta);
        if (!next) {
            error = "The speaker has not reported its volume yet.";
            return;
        }
        xboom::IoResult r = runner->send(runner->session().build_volume(*next));
        if (r.status != xboom::IoStatus::Ok) error = "Speaker volume write failed.";
        else error.clear();
    }

    std::function<void()> onChange;
    // The runner the reader thread may read the level from. Set before start(),
    // so a frame can never arrive before it is valid; the runner is stopped
    // (reader joined) before it is destroyed, so it cannot dangle.
    std::atomic<xboom::SessionRunner*> live{nullptr};
    std::atomic<int> lastSeen{-2};   // last level announced; -2 = none yet

    // Reader thread. Wakes the UI only when the LEVEL changed: the link also
    // carries keepalives and state blocks, and the app is render-on-demand.
    void onFrame() {
        xboom::SessionRunner* rn = live.load();
        if (!rn || !onChange) return;
        xboom::SessionState st = rn->snapshot();
        int level = st.last_volume ? *st.last_volume
                  : st.reported_volume ? *st.reported_volume : -1;
        if (level < 0) return;
        if (lastSeen.exchange(level) != level) onChange();
    }

    void connectWorker(std::shared_ptr<Impl> self, std::string macStr) {
        namespace lx = xboom::platform::linux_os;
        std::unique_ptr<xboom::SessionRunner> r;
        std::string err;
        try {
            auto addr = xboom::BluetoothAddress::parse(macStr);
            if (!addr) throw std::runtime_error("bad Bluetooth address " + macStr);
            lx::ConnectOptions opt;
            opt.address = *addr;
            lx::ConnectedSpeaker sp = lx::connect_speaker(opt);
            // Reader thread: announce only a CHANGED level. Impl outlives the
            // runner (stop() joins the reader before Impl is released).
            xboom::RunnerCallbacks cb;
            Impl* raw = self.get();
            cb.on_frame = [raw](const xboom::Frame&) { raw->onFrame(); };
            r = std::make_unique<xboom::SessionRunner>(std::move(sp.transport),
                                                       xboom::SessionConfig{}, cb);
            self->live.store(r.get());
            // Probe bytes may hold the App Connect request; feed them first so
            // the handshake is answered.
            xboom::IngestResult hs = r->session().ingest(
                xboom::ByteSpan(sp.initial_bytes), xboom::Clock::now());
            for (const xboom::Frame& ack : hs.automatic_outbound) (void)r->send(ack);
            r->start();
            for (const xboom::Frame& q : r->session().build_full_query()) (void)r->send(q);
            // Wait (bounded) for the speaker to tell us where its volume is.
            auto until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            while (!self->cancel.load() && std::chrono::steady_clock::now() < until) {
                xboom::SessionState s = r->snapshot();
                if (s.reported_volume || s.last_volume) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        } catch (const std::exception& e) {
            err = e.what();
        }

        std::lock_guard<std::mutex> lk(self->mu);
        self->connecting = false;
        if (self->cancel.load()) {
            if (r) r->stop();
            return;
        }
        if (!err.empty() || !r) {
            self->error = "Speaker control link failed: " + err;
            std::printf("[SpeakerVolume] %s\n", self->error.c_str());
            return;
        }
        self->runner = std::move(r);
        std::printf("[SpeakerVolume] linked to %s\n", macStr.c_str());
        int p = self->pending;
        self->pending = 0;
        if (p != 0) self->sendStep(p);
    }
};

SpeakerVolume::SpeakerVolume() = default;
SpeakerVolume::~SpeakerVolume() { close(); }

void SpeakerVolume::open(const std::string& mac) {
    if (impl_ && mac_ == mac) return;
    close();
    mac_ = mac;
    impl_ = std::make_shared<Impl>();
    impl_->connecting = true;
    impl_->onChange = onChange_;
    std::shared_ptr<Impl> self = impl_;
    // Detached on purpose: close() must not make the UI thread wait out an
    // 8 s connect. The worker owns a shared_ptr and tidies up after itself.
    std::thread([self, mac] { self->connectWorker(self, mac); }).detach();
}

void SpeakerVolume::close() {
    if (!impl_) return;
    impl_->cancel.store(true);
    std::unique_ptr<xboom::SessionRunner> r;
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        r = std::move(impl_->runner);
    }
    impl_->live.store(nullptr);
    if (r) r->stop();
    impl_.reset();
    mac_.clear();
}

bool SpeakerVolume::isOpen() const { return impl_ != nullptr; }

void SpeakerVolume::step(int delta) {
    if (!impl_) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->connecting) { impl_->pending += delta; return; }
    impl_->sendStep(delta);
}

SpeakerVolume::Status SpeakerVolume::status() const {
    Status s;
    if (!impl_) return s;
    std::lock_guard<std::mutex> lk(impl_->mu);
    s.connecting = impl_->connecting;
    s.error = impl_->error;
    if (impl_->runner) {
        xboom::SessionState st = impl_->runner->snapshot();
        s.max = st.volume_max;
        if (st.last_volume) s.level = *st.last_volume;
        else if (st.reported_volume) s.level = *st.reported_volume;
        s.ready = s.level >= 0;
    }
    return s;
}

#endif  // MATRIX_HAVE_XBOOM
