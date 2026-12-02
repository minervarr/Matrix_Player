#pragma once
// Claiming the Bluetooth adapter from PipeWire, and giving it back.
//
// --- why this exists ---------------------------------------------------------
//
// BlueZ hands a device's A2DP transport to whichever endpoint it configured,
// and PipeWire registers an A2DP *source* endpoint ONCE, for the whole adapter.
// So this player's own endpoint (backends/bluetooth/) loses the speaker to
// PipeWire the moment it connects. Measured on PipeWire 1.6.12 / BlueZ 5.88:
// releasing the single card (`pactl set-card-profile bluez_card.X off`) leaves
// the transport idle but still configured with PipeWire's endpoint, and our
// open failed 3 times out of 3. Per-device release is not available; the only
// thing that works is stopping WirePlumber from registering that endpoint,
// which is `bluez5.roles` WITHOUT `a2dp_source`, and which is read when
// WirePlumber starts. Hence a drop-in file plus a restart.
//
// --- the contract ------------------------------------------------------------
//
//   * claim() runs only when the listener pressed Apply with Bluetooth chosen,
//     after the panel's warning. release() runs when the player closes, when a
//     non-Bluetooth output is applied, and at startup if a crash left the
//     drop-in behind. Never silently at launch.
//   * The drop-in file IS the state. Its first line says it is ours, so there
//     is no second marker that could drift from it. held() reads the file.
//   * Cost, stated in the panel: other apps cannot use Bluetooth output or its
//     microphone through PipeWire while it is held (every Bluetooth card is
//     disabled, so Handsfree cannot be switched to: that tears A2DP down and
//     stops the music), and each transition drops ALL PipeWire audio for a
//     second or two. hfp_ag stays in the roles because this speaker will not
//     accept a host connection without it.
//   * Nothing here touches the audio path.
#include <string>

namespace btclaim {

// PURE: no filesystem, no process. bt_claim_test links these alone.
std::string dropinFileName();                                   // "matrix-player-bt-release.conf"
std::string dropinDir(const std::string& home, const std::string& xdgConfig);
std::string dropinContents();
bool        isManagedContents(const std::string& text);         // is it OUR file?
bool        isCurrentContents(const std::string& text);         // ours, AND this version's

// The rest touches the machine.
std::string dropinPath();         // resolved from $XDG_CONFIG_HOME / $HOME
bool held();                      // our drop-in exists
bool serverRunning();             // is WirePlumber active (else nothing to claim)

// Both return true on success. On failure `err` is a sentence for the panel.
// claim() and release() are no-ops that return true when already in the
// requested state, so callers need not check held() first.
bool claim(std::string& err);
bool release(std::string& err);

}  // namespace btclaim
