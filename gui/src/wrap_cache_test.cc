// wrap_cache_test — the regression for the frozen "Speaker volume" row: the
// same row position asked for NEW text must re-wrap, and a row inserted above
// must never be served another row's lines.
#undef NDEBUG
#include <cassert>
#include "wrap_cache.hh"

int main() {
    std::vector<WrapEntry> c;
    int wraps = 0;
    auto rw = [&](WrapEntry& e) { ++wraps; e.lines = { e.text }; };

    // Same text, same slot: wrapped once, then reused.
    assert(wrapSlot(c, 0, "17 / 30", 10.f, 0, rw)[0] == "17 / 30");
    assert(wrapSlot(c, 0, "17 / 30", 10.f, 0, rw)[0] == "17 / 30");
    assert(wraps == 1);

    // THE BUG: same position, new text. Must show the new text.
    assert(wrapSlot(c, 0, "30 / 30", 10.f, 0, rw)[0] == "30 / 30");
    assert(wraps == 2);

    // Size or style change re-wraps too.
    wrapSlot(c, 0, "30 / 30", 12.f, 0, rw); assert(wraps == 3);
    wrapSlot(c, 0, "30 / 30", 12.f, 1, rw); assert(wraps == 4);

    // A row appearing above shifts the others by one: each slot is re-made
    // from what it is now asked for, never served the old neighbour's lines.
    std::vector<WrapEntry> d;
    wrapSlot(d, 0, "Codec", 10.f, 0, rw);
    wrapSlot(d, 1, "Re-encoded", 10.f, 0, rw);
    assert(wrapSlot(d, 0, "Speaker volume 3 / 30", 10.f, 0, rw)[0] == "Speaker volume 3 / 30");
    assert(wrapSlot(d, 1, "Codec", 10.f, 0, rw)[0] == "Codec");
    assert(wrapSlot(d, 2, "Re-encoded", 10.f, 0, rw)[0] == "Re-encoded");
    return 0;
}
