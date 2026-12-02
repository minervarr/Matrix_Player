// bt_claim_test: the pure half of os/bt_claim — where the drop-in goes, what is
// in it, and how we tell it is ours. Debug-only, assert-based, same convention
// as ui_icons_test. Never touches the machine.
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <string>

#include "os/bt_claim.hh"

int main() {
    using namespace btclaim;

    assert(dropinFileName() == "matrix-player-bt-release.conf");

    // XDG wins when set; otherwise ~/.config.
    assert(dropinDir("/home/a", "") == "/home/a/.config/wireplumber/wireplumber.conf.d");
    assert(dropinDir("/home/a", "/x/cfg") == "/x/cfg/wireplumber/wireplumber.conf.d");

    // Ours is recognised; a hand-written file that merely quotes the marker, or
    // an unrelated one, is not.
    const std::string c = dropinContents();
    assert(isManagedContents(c));
    assert(!isManagedContents(""));
    assert(!isManagedContents("monitor.bluez.properties = {}\n"));
    assert(!isManagedContents("\n" + c));
    assert(!isManagedContents("# my own\n# managed by Matrix Player\n"));

    // The whole point of the file: a2dp_source is absent from the roles.
    const size_t at = c.find("bluez5.roles");
    assert(at != std::string::npos);
    const std::string line = c.substr(at, c.find('\n', at) - at);
    assert(line.find("a2dp_source") == std::string::npos);
    assert(line.find("a2dp_sink") != std::string::npos);
    assert(line.find("hsp_hs") == std::string::npos);
    // hfp_ag MUST stay: without it this speaker refuses host connections
    // (measured: 3/3 create-socket failures vs 3/3 successes).
    assert(line.find("hfp_ag") != std::string::npos);
    // Handsfree cannot interrupt the stream because the card is disabled.
    assert(c.find("device.disabled = true") != std::string::npos);
    assert(c.find("~bluez_card.*") != std::string::npos);

    // A drop-in from the previous version is ours but not current, so claim()
    // rewrites it instead of leaving the old roles in force.
    assert(isCurrentContents(c));
    const std::string old3 = std::string("# managed by Matrix Player\n") +
        "monitor.bluez.properties = {\n  bluez5.roles = [ a2dp_sink hsp_hs hfp_ag ]\n}\n";
    assert(isManagedContents(old3) && !isCurrentContents(old3));
    assert(!isCurrentContents("# managed by Matrix Player\n"));
    assert(!isCurrentContents(""));

    puts("bt_claim_test: ok");
    return 0;
}
