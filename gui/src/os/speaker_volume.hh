#pragma once
// The SPEAKER's own volume, over the speaker's own control link.
//
// An LG XBOOM speaker takes level commands on a Bluetooth RFCOMM/SPP channel
// that has nothing to do with the A2DP stream. Moving it changes the speaker's
// amplifier and never a sample of ours, so it does not touch bit-perfection or
// the signal chain: the A2DP socket BtOutput writes is not involved at all.
//
// The protocol lives in framework/xboom (reapj_lgSpeaker); this file is the
// thin, app-shaped half. Two rules carry the design:
//
//  1. The connect NEVER runs on the caller's thread. connect_speaker() can
//     spend seconds probing channels, and the caller is the UI thread inside
//     a key event. open() starts a worker and returns; a step requested while
//     it is still connecting is remembered and applied once the speaker has
//     said what its level is.
//  2. A level is never invented. next_volume_step() is empty until the speaker
//     has reported one, and then there is nothing to step from — that is
//     reported as an error in words, not guessed as "15".
//
// The PURE half (macFromBluezPath, clampLevel) is header-only so
// speaker_volume_test links it without BlueZ or the xboom library.
#include <algorithm>
#include <functional>
#include <memory>
#include <string>

namespace speakervol {

// "/org/bluez/hci0/dev_54_15_89_22_C5_D9" -> "54:15:89:22:C5:D9", or "" when
// the path is not a BlueZ device path. BtOutput holds the path, not the MAC,
// until a track has been played, and the control link needs the MAC.
inline std::string macFromBluezPath(const std::string& path) {
    const std::string tag = "/dev_";
    size_t at = path.rfind(tag);
    if (at == std::string::npos) return {};
    std::string raw = path.substr(at + tag.size());
    if (raw.size() != 17) return {};
    std::string mac;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (i % 3 == 2) {
            if (c != '_') return {};
            mac += ':';
        } else {
            bool hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
            if (!hex) return {};
            mac += c;
        }
    }
    return mac;
}

// One step of `delta` from `level`, held inside [0, max].
inline int clampLevel(int level, int delta, int max) {
    return std::clamp(level + delta, 0, max < 0 ? 0 : max);
}

}  // namespace speakervol

#ifdef MATRIX_HAVE_XBOOM

class SpeakerVolume {
public:
    struct Status {
        bool connecting = false;
        bool ready = false;      // linked AND the speaker has reported a level
        int  level = -1;         // -1 until the speaker says
        int  max = 0;
        std::string error;       // empty when nothing is wrong
    };

    SpeakerVolume();
    ~SpeakerVolume();
    SpeakerVolume(const SpeakerVolume&) = delete;
    SpeakerVolume& operator=(const SpeakerVolume&) = delete;

    // Called (from the link's reader thread) when the speaker's level CHANGES
    // — not on every frame; keepalive chatter must not wake the renderer. Set
    // before open(). The callback must be thread-safe and must not call
    // back into this object.
    void setOnChange(std::function<void()> cb) { onChange_ = std::move(cb); }

    // Starts connecting to `mac` on a worker thread and returns at once.
    // A no-op when already open to the same speaker.
    void open(const std::string& mac);

    // Drops the link. Safe at any time, including mid-connect: the worker is
    // told to stand down and releases what it built itself.
    void close();

    bool isOpen() const;
    const std::string& mac() const { return mac_; }

    // +1 / -1 step on the speaker's own scale. Thread-safe. While connecting
    // the step is remembered; once ready it is sent. Never blocks.
    void step(int delta);

    Status status() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
    std::string mac_;
    std::function<void()> onChange_;
};

#endif  // MATRIX_HAVE_XBOOM
