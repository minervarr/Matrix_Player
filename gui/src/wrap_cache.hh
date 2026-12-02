#pragma once
// The Signal chain page's wrapped-text cache, and the ONE rule for reusing it.
//
// It used to be keyed by row POSITION and flushed by a hand-maintained
// signature of "the strings that can change". A row nobody remembered to add
// to the signature (the speaker's volume) stayed frozen at its first value
// until something unrelated happened to flush it, and a row that appeared
// mid-session shifted every later row onto another row's cached lines.
//
// A slot is now reusable only when it was wrapped from EXACTLY what is being
// asked for. Correctness no longer depends on anyone enumerating anything, and
// the steady state is still one string compare per row, with no wrapping.
// PURE (no Canvas, no fonts): wrap_cache_test links nothing.
#include <string>
#include <vector>

struct WrapEntry {
    std::string text;                 // what the lines were wrapped FROM
    float       size  = 0.0f;
    int         style = 0;
    std::vector<std::string> lines;
};

inline bool wrapEntryMatches(const WrapEntry& e, const std::string& text,
                             float size, int style) {
    return e.size == size && e.style == style && e.text == text;
}

// The slot for this row. `rewrap` is called only when the slot is missing or
// was made from something else; it fills `entry.lines` for entry.text.
template <class Rewrap>
const std::vector<std::string>& wrapSlot(std::vector<WrapEntry>& cache, size_t idx,
                                         const std::string& text, float size, int style,
                                         Rewrap rewrap) {
    if (idx >= cache.size()) cache.resize(idx + 1);
    WrapEntry& e = cache[idx];
    if (!wrapEntryMatches(e, text, size, style) || (e.lines.empty() && !text.empty())) {
        e.text = text; e.size = size; e.style = style;
        e.lines.clear();
        rewrap(e);
    }
    return e.lines;
}
