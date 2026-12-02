// speaker_volume_test — the pure half of os/speaker_volume.hh: the BlueZ path
// -> MAC rule the control link is opened by, and the level clamp. No BlueZ, no
// xboom library, no hardware. Plain assert(), NDEBUG undefined, same as its
// siblings.
#undef NDEBUG
#include <cassert>
#include "os/speaker_volume.hh"

int main() {
    using namespace speakervol;
    assert(macFromBluezPath("/org/bluez/hci0/dev_54_15_89_22_C5_D9") == "54:15:89:22:C5:D9");
    assert(macFromBluezPath("/org/bluez/hci1/dev_aa_bb_cc_dd_ee_ff") == "aa:bb:cc:dd:ee:ff");
    assert(macFromBluezPath("").empty());
    assert(macFromBluezPath("/org/bluez/hci0").empty());
    assert(macFromBluezPath("/org/bluez/hci0/dev_54_15_89_22_C5").empty());      // short
    assert(macFromBluezPath("/org/bluez/hci0/dev_54_15_89_22_C5_ZZ").empty());   // not hex
    assert(macFromBluezPath("/org/bluez/hci0/dev_54:15:89:22:C5:D9").empty());   // wrong sep

    assert(clampLevel(15, +1, 30) == 16);
    assert(clampLevel(30, +1, 30) == 30);
    assert(clampLevel(0, -1, 30) == 0);
    assert(clampLevel(5, -10, 30) == 0);
    assert(clampLevel(5, +1, -1) == 0);  // a nonsense max never yields a negative level
    return 0;
}
