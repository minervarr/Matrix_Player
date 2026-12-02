#include "player_view.hh"
#include "app_paths.hh"
#include "arc/fs/paths.hh"   // the storage layout: where home/config/state live
#include "ui_text.hh"
#include "log_util.h"
#include "ui_fonts.hh"
#include "ui_icons.hh"
#include "ui_min_text_size.gen.h"   // kMinReadableTextSizePx, emitted by the build
#include "bar_a.hh"
#include "terminus_glyph.hh"
#include "art_texture.hh"
#include "img_decode.hh"
#include "text_util.hh"
#include "utf8.hh"
#ifdef MATRIX_HAVE_BLUETOOTH
#include "os/bt_claim.hh"   // claim/release the adapter from PipeWire
#endif
#include <cstdio>
#include <cstdlib>
#include <climits>
#include <cmath>
#include <chrono>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <stdexcept>
#include <filesystem>
#include <fstream>

#include <soxr.h>
#include "core/dsp/requantize.h"   // ae::Requantizer — Reference EQ output stage
#include "core/facets.h"       // facets::albumYear — Album carries no year field
#include "grid_layout.hh"  // the grid's shape and its row-snapped scroll
#include "theme_layout.hh"
#include "album_disc.hh"   // one disc page's height and its end scroll
#include "album_stage.hh"  // sleeve, track list and ruler as one group

static int pickOutputRate(int inRate, const std::vector<int>& supported) {
    for (int r : supported)
        if (r % inRate == 0) return r;
    for (int r : supported)
        if (r > inRate) return r;
    return supported.empty() ? 48000 : supported.back();
}

// The Reference EQ's one word-length reduction is ae::Requantizer
// (framework/audio_engine/core/include/core/dsp/requantize.h), owned by
// PlayerWindow as requant_ so its dither sequence and per-channel feedback
// continue across callbacks and are reset at every track start. It replaced
// TpdfQuantizer/NoiseShapedQuantizer here, which scaled to the int32 grid and
// so never rounded to the device's 16/24-bit grid at all.

#ifdef _WIN32
// Only used for wasapiDeviceId_ (WASAPI device IDs are wchar_t at the OS
// boundary) — everything else uses UTF-8 std::string directly (see
// currentTitle_/currentArtist_ and the Audio Settings panel).
static std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}
static std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    if (!s.empty() && s.back() == '\0') s.pop_back();
    return s;
}
#endif

// Encode one Unicode codepoint as UTF-8, appended to out. Shared by
// onCharPortable() (album search) and onPanelChar() (EQ profile search) —
// both receive codepoints the same way (see onCharPortable's own comment on
// why no wide-char detour is needed here).
static void appendUtf8(std::string& out, uint32_t codepoint) {
    char u8[4]; int n = 0;
    if (codepoint < 0x80) {
        u8[n++] = (char)codepoint;
    } else if (codepoint < 0x800) {
        u8[n++] = (char)(0xC0 | (codepoint >> 6));
        u8[n++] = (char)(0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        u8[n++] = (char)(0xE0 | (codepoint >> 12));
        u8[n++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        u8[n++] = (char)(0x80 | (codepoint & 0x3F));
    } else {
        u8[n++] = (char)(0xF0 | (codepoint >> 18));
        u8[n++] = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        u8[n++] = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        u8[n++] = (char)(0x80 | (codepoint & 0x3F));
    }
    out.append(u8, n);
}

// Portable home directory, for the folder-picker panel's initial location.
//
// Through arc::fs so the answer is right on a phone. It used to read $HOME
// directly, which on Android is "/" or unset — so the picker opened at the
// filesystem root and the listener had to walk down through /apex, /vendor and
// /system to reach anything of theirs. arc::fs::layout() answers with shared
// storage's own home directory there, and with $HOME / %USERPROFILE% on the
// two desktops, which is what this always meant.
static std::string userHomeDir() {
    const std::string home = arc::fs::layout(APP_SHELL_LOG_NAME).home;
    return home.empty() ? std::string("/") : home;
}

static const char* backendDisplayName(AudioBackend b) {
    switch (b) {
    case AudioBackend::Usb:    return "USB Direct";
    case AudioBackend::Wasapi: return "WASAPI";
    case AudioBackend::Alsa:   return "ALSA";
    case AudioBackend::Jack:   return "JACK";
    case AudioBackend::AAudio: return "AAudio";
    case AudioBackend::Aoas:   return "AOAS (shared USB)";
    case AudioBackend::Bluetooth: return "Bluetooth (A2DP)";
    }
    return "?";
}

// ── GDI -> Canvas bridges (Phase 6) ──────────────────────────────────────────
// recalcLayout() keeps computing the same int LayoutRects it always did;
// these just let drawFrame() consume them (and the existing ColorRef
// palette) without re-deriving layout math or a parallel color table.
static Rect toRect(const LayoutRect& r) {
    return { (float)r.left, (float)r.top, (float)(r.right - r.left), (float)(r.bottom - r.top) };
}
static Color toColor(ColorRef c, float a = 1.0f) {
    return { GetRValue(c) / 255.0f, GetGValue(c) / 255.0f, GetBValue(c) / 255.0f, a };
}

// The app's palette/selection language for the reusable vk_canvas widgets
// (radio rows + scroll lists), defined once so every settings panel shares one
// look. Defaults in the framework reproduce vk_canvas's own col:: theme; these
// override them with Matrix Player's green accent + bottom-border selection.
static widgets::RadioStyle matrixRadioStyle() {
    widgets::RadioStyle s;
    // The idle mark is a 2px bitmap ring. Separator is a hairline grey and
    // vanishes at that stroke; dim is the same ink as the captions.
    s.dotOn   = toColor(CLR_ACCENT);   s.dotOff  = toColor(CLR_TEXT_DIM);
    s.textOn  = toColor(CLR_ACCENT);   s.textOff = toColor(CLR_TEXT_PRIMARY);
    s.hoverBg = toColor(CLR_HOVER);              // grey pill behind a hovered row
    s.selBg   = toColor(CLR_ACCENT, 0.16f);      // accent-tint pill behind the selected row
    s.selBar  = toColor(CLR_ACCENT);             // thin green left bar on the selected row
    s.radius  = UI_CORNER_RADIUS;
    return s;
}
static widgets::ScrollListStyle matrixListStyle() {
    widgets::ScrollListStyle s;
    s.background  = toColor(CLR_BG_MAIN);         // invisible against the page bg
    s.rowText     = toColor(CLR_TEXT_PRIMARY);
    s.hoverBg     = toColor(CLR_HOVER);           // grey pill on hover
    s.selection   = widgets::ListSelectionStyle::Pill;
    s.pillColor   = toColor(CLR_ACCENT, 0.16f);   // accent-tint pill on the selected row
    s.pillText    = toColor(CLR_ACCENT);          // green text on the selected row
    s.selectedBar = toColor(CLR_ACCENT);          // thin green left bar
    s.radius      = UI_CORNER_RADIUS;
    s.fitWidth    = true;                          // hug each row's text (matches radio rows)
    return s;
}

static LayoutRect drawSettingsRadio(Canvas& canvas, const LayoutRect& rc,
                                    bool sel, bool hover, const std::string& label,
                                    float textSize) {
    const auto s = matrixRadioStyle();
    return panels::drawTerminusRadioRow(canvas, rc, sel, hover, label, textSize,
                                        s.dotOn, s.dotOff, s.textOn, s.textOff,
                                        s.hoverBg, s.selBg, s.selBar);
}

static std::vector<panels::TerminusListRow> drawSettingsList(
    Canvas& canvas, const LayoutRect& area, const std::vector<std::string>& items,
    int selected, float scrollY, float rowH, int hover, float textSize, float inset) {
    const auto s = matrixListStyle();
    return panels::drawTerminusScrollList(canvas, area, items, selected, scrollY, rowH, hover,
                                          textSize, s.rowText, s.hoverBg, s.pillColor,
                                          s.pillText, s.selectedBar, inset);
}

// drawSearchField() moved to bar_a.cc: bar A's search box needs it, and a
// second copy is how two search fields start looking different.

// truncateToWidth / splitTwoLines / wrapText / stripHtmlToPlain moved into
// vk_canvas (core/text_util.hh) so other apps can reuse them.

// splitNameModifier() and its two helpers used to live here, file-static.
// They moved to core/src/variants.cpp when album-variant grouping arrived:
// the grouping and this file MUST split names identically, or a group's key
// disagrees with the tile that represents it. See core/include/core/variants.h.

// ── Window creation ──────────────────────────────────────────────────────────
// MAIN_CLASS, kFixedWindowStyle/kFixedWindowExStyle, and the window-creation/
// message-loop/monitor-rect logic that used to live in this section now live
// in os/windows_host.cc (WindowsHost) / os/linux_host.cc (LinuxHost) — see
// host.hh. Hotkey IDs are in hotkey_ids.hh (shared by both hosts).

// Defined further down, next to the icon bake it exists to protect.
static void pruneStaleCaches(const std::string& dir, const std::string& keepPath);

bool PlayerWindow::create(std::unique_ptr<Host> injectedHost) {
    host_ = injectedHost ? std::move(injectedHost) : make_host();
    // A platform may have no ambient host to build — Android's needs the
    // activity handle only its entry point holds, so it is always injected.
    // Refusing here turns "nobody injected one" into a clean startup failure.
    if (!host_) return false;

    // The OS's transport, wired straight through to this app's own. The handler
    // is called on the PLATFORM's thread — Android's main thread, not this one
    // — so it must not touch anything here directly; posting is what hands the
    // work to the app thread, exactly as the gapless coordinator and the AOAS
    // ownership callback already do. Registered before the window exists
    // because a headset press can arrive at any moment after that.
    media_session::setCommandHandler([this](media_session::Command c) {
        switch (c) {
        case media_session::Command::Stop: host_->postAppEvent((int)AppEvent::RequestStop); break;
        case media_session::Command::Next: host_->postAppEvent((int)AppEvent::RequestNext); break;
        case media_session::Command::Prev: host_->postAppEvent((int)AppEvent::RequestPrev); break;
        case media_session::Command::Play: host_->postAppEvent((int)AppEvent::RequestPlay); break;
        }
    });

    // The Bluetooth route. Same rule as above: these fire on the platform's
    // thread, and all three do nothing but ring the doorbell — the app thread
    // reads the actual state, because it is the only thread allowed to touch
    // the database that says which codec this pair of headphones should get.
    bt_codec::setDeviceConnectedHandler([this](const bt_codec::Device&) {
        host_->postAppEvent((int)AppEvent::BtRouteChanged);
    });
    bt_codec::setDeviceGoneHandler([this](const std::string&) {
        host_->postAppEvent((int)AppEvent::BtRouteChanged);
    });
    bt_codec::setAppliedHandler([this](const std::string&, bool, int) {
        host_->postAppEvent((int)AppEvent::BtRouteChanged);
    });
    bt_codec::start();

    // Fixed, non-resizable window: the app sets its size once (true
    // fullscreen) and never leaves it to interactive resize/maximize.
    //
    // Orientation is therefore derived from the shape that size gives us — on
    // desktop that is the monitor's own shape, so a vertical monitor gets the
    // vertical layout; on Android it is whatever the device reports, and
    // rotation follows for free. Alt+L overrides it either way. Nothing is
    // asked of the OS here, which is the point.
    if (!host_->init(this)) return false;

    // The window-move mechanism, now that there is no title bar to drag:
    // Alt+F/J snap to the left/right edge (a horizontal monitor), Alt+C/U to
    // the bottom/top (a vertical one), Alt+G/H re-centre, Alt+L flips the
    // layout. Registered HERE rather than inside a host because which key
    // means what is the app's business — the host is told, and on Windows it
    // needs the window to exist first, which is why this follows init().
    host_->registerHotkey(kHotkeySnapLeft,          'F');
    host_->registerHotkey(kHotkeySnapRight,         'J');
    host_->registerHotkey(kHotkeySnapBottom,        'C');
    host_->registerHotkey(kHotkeySnapTop,           'U');
    host_->registerHotkey(kHotkeySnapCenterG,       'G');
    host_->registerHotkey(kHotkeySnapCenterH,       'H');
    host_->registerHotkey(kHotkeyToggleOrientation, 'L');

    // What this platform can and cannot do, said out loud once — CLAUDE.md,
    // "Optional capabilities", rule 4. Costs a line and turns "it surprised me
    // on the phone" into something read before the code is written.
    // One capability today, because one is all that is genuinely ASKABLE — and
    // a line that listed guesses would be worse than no line. Every future
    // entry belongs to whichever class owns the platform branches, the way
    // ArtWindow owns this one; nothing here may become an #ifdef.
    printf("[Caps] second screen: %s\n", ArtWindow::isSupported() ? "yes" : "no");
    fflush(stdout);

    // Vulkan rendering (vk_canvas). Must come after host_->init() (the
    // surface provider wraps the now-created native window) and before the
    // window is shown, so the first frame presents as soon as it's visible.
    try {
        // 3 swapchain images: enough for MAILBOX on desktop (the default 4
        // is an Android compositor-hitch allowance) — saves one full-screen
        // RGBA8 image (~8 MB at 1080p).
        renderer_ = std::make_unique<Renderer>(host_->surfaceProvider(), host_->assetReader(),
                                               /*desiredSwapchainImages=*/3);
    } catch (const std::exception& e) {
        host_->showErrorMessage("Vulkan initialization failed", e.what());
        return false;
    }

    // (UI icons are drawn as native vector shapes each frame — see
    // drawUiIcon(). No SVG rasterization or icon textures at startup.)

    // Open DB and restore the library BEFORE font setup below — baking
    // script-fallback glyphs (Cyrillic/Greek/CJK/…) needs to scan the
    // library's actual track/album/artist text for which non-Latin
    // codepoints it must cover.
    // ── Startup phase timing (MATRIX_TIMING=1) ──────────────────────────────
    //
    // Off by default, compiled in always. The one number this file used to
    // carry about startup was a comment — "~150 ms of a ~730 ms startup" —
    // which is a measurement nobody can repeat and which nothing keeps honest.
    // A phase that is not timed is a phase whose cost is a guess, and the
    // library restore below is O(albums²) with no number attached to it at all.
    const bool timing = std::getenv("MATRIX_TIMING") != nullptr;
    auto t0 = std::chrono::steady_clock::now();
    auto phase = [&](const char* what) {
        if (!timing) return;
        auto now = std::chrono::steady_clock::now();
        printf("[startup] %-18s %6.1f ms\n", what,
               std::chrono::duration<double, std::milli>(now - t0).count());
        t0 = now;
    };

    std::string exeDir = host_->exeDir();
    db_.open(app_paths::stateDir() + "matrix_player.db");
    phase("db open");

    // Ask the Bluetooth route once, now that there is a database to answer
    // with: onBtRouteChanged() re-applies whatever codec was saved for the
    // pair of headphones it finds, so it CANNOT run before db_.open() — the
    // handlers registered above are only doorbells and this is the first
    // read. On Android those handlers do the rest; on Linux there are none
    // yet (BlueZ signals are not watched), so the route is sampled at the
    // three moments it can matter: here, when playback starts, and when the
    // Audio Settings panel opens.
    onBtRouteChanged();

    // Orientation preference. An absent key means "automatic", which is the
    // right default for a fresh install: the window's own shape is a better
    // first guess than any stored value. Only an explicit "0" disables it.
    orientation_.autoEnabled = (db_.loadSetting("orientation_auto") != "0");
    orientation_.manual = (db_.loadSetting("orientation_manual") == "v")
        ? UiOrientation::Vertical : UiOrientation::Horizontal;

    // Restore library from DB
    {
        // Two hash lookups where there used to be two nested scans. This runs
        // synchronously, before the first frame, and both loops were shaped
        // like the library: the dedup was O(albums²) and the track join was
        // O(tracks × albums) — on a real collection, tens of millions of string
        // compares to answer questions a map answers once each. Nothing about
        // the RESULT changes: albums_ keeps its insertion order (the map only
        // answers "seen already"), and each track still lands on the first
        // album whose name matches, because only one entry per name is kept —
        // the same album the linear `break` would have found.
        auto raw = db_.loadAlbums();
        albums_.reserve(raw.size());
        std::unordered_set<std::string> seen;
        seen.reserve(raw.size() * 2);
        for (auto& a : raw) {
            // U+001F between the halves, the same separator last_played_album
            // uses: a name and an artist that concatenate to the same string
            // must not collide, and no tag carries a unit separator.
            std::string key = a.name + "\x1f" + a.artist;
            if (!seen.insert(std::move(key)).second) continue;
            albums_.push_back(std::move(a));
        }
        if (!albums_.empty()) {
            // Keyed on BOTH names, because the two sides of this join do not
            // agree on what "album" means. Track::album is the ALBUM TAG
            // (core/src/library.cpp:452); Album::name is the FOLDER name
            // (library.cpp:216). In a library whose folders are download
            // hashes — o241ulhlce88b, kshhopakagi1b — those never match, so
            // the old `a.name == t.album` comparison joined NOTHING and every
            // launch restored albums with zero tracks until the background
            // scan finished and replaced them wholesale.
            //
            // That was invisible in two ways and expensive in a third: the
            // album view was empty for the first second, the scan always
            // looked like a change (so onScanDone ran its full teardown), and
            // clearGridArtTexCache() in that teardown meant every cover was
            // decoded a second time on every launch.
            //
            // displayName is the ALBUM tag whenever the tracks agree on one
            // and the folder name otherwise (library.cpp:221-224), so the two
            // keys together cover both layouts. emplace keeps the first, which
            // is the same album the old linear scan's `break` would have found.
            std::unordered_map<std::string, Album*> byName;
            byName.reserve(albums_.size() * 4);
            for (auto& a : albums_) {
                byName.emplace(a.name, &a);
                if (!a.displayName.empty() && a.displayName != a.name)
                    byName.emplace(a.displayName, &a);
            }
            auto allTracks = db_.loadTracks();
            for (auto& t : allTracks) {
                auto it = byName.find(t.album);
                if (it != byName.end()) it->second->tracks.push_back(t);
            }
            for (auto& a : albums_) a.sortTracks();

            // Re-derive the structured fields (displayName/quality/mode/
            // country) from each album's folder. Rows written before those
            // columns existed carry the raw name as displayName, and the
            // incremental rescan skips unchanged files so it would never
            // heal them — parse here instead (cheap: regex + path split per
            // album). The next saveAlbums() persists the result.
            auto roots = db_.loadMusicRoots();
            for (auto& a : albums_) {
                if (a.tracks.empty()) continue;
                const std::string& fp = a.tracks[0].filePath;
                size_t sep = fp.find_last_of("\\/");
                if (sep == std::string::npos) continue;
                std::string folder = fp.substr(0, sep);
                std::string root;
                for (auto& r : roots)
                    if (folder.rfind(r, 0) == 0 && r.size() > root.size()) root = r;
                parseAlbumFolder(folder, root, a);
                // The same second step the scan takes (core/library.h). Without
                // it the restore stops at the FOLDER-derived name, so a library
                // whose folders are download ids rendered every tile as its
                // hash — "kshhopakagi1b" instead of "4ÆM" — until the scan
                // finished and replaced the albums wholesale. This block never
                // used to run at all: it is guarded on tracks being present,
                // and before the join above was fixed they never were.
                applyMetaAlbumName(a);
            }
        }
        rebuildAlbumGroups();   // must precede rebuildGridIndices — it feeds it
        rebuildGridIndices();
    }
    phase("library restore");

    // UI font (fonts/ is copied next to the exe by the CMake build step).
    {
        auto toUtf8Path = [&](const char* rel) -> std::string {
            return exeDir + rel;
        };

        std::string fontPath = toUtf8Path(ui_fonts::regular());
        fontsDir_ = toUtf8Path("fonts/");

        // The vector fallback face, read through the host rather than opened
        // as a file: on Android these bytes come out of the APK, where there
        // is no path to open. Same bytes either way — see Host::dataReader().
        {
            std::vector<uint8_t> bytes;
            if (host_->dataReader().read(fontPath.c_str(), bytes) && !bytes.empty())
                uiFont_.loadFromMemory(bytes.data(), bytes.size());
        }

        // Sweep the MTSDF atlas caches this build no longer writes. They are
        // ~45-67 MB each, and the raster path has no disk cache at all — a
        // rasterized glyph costs 10-50us against MTSDF's 1-10ms, so the whole
        // few-thousand-cell set is baked at startup faster than a cache file
        // could be read. That deletes the version word, the fingerprinted
        // filename, and every way a stale bake could be served.
        pruneStaleCaches(app_paths::stateDir(), std::string());

        // The faces. Order matters only for the fallbacks: a codepoint the
        // primary face lacks is served by the first fallback that has it.
        AssetReader& loader = host_->dataReader();
        if (msdfFont_.open(loader, fontPath.c_str())) {
            // Bold (headers/titles), Italic (artist/secondary text), and Mono
            // (repurposing the unused Math slot — this app never renders math)
            // for numeric readouts so digits don't jitter as they change.
            msdfFont_.addStyle(loader, toUtf8Path(ui_fonts::bold()).c_str(),   FontStyle::Bold);
            msdfFont_.addStyle(loader, toUtf8Path(ui_fonts::italic()).c_str(), FontStyle::Italic);
            msdfFont_.addStyle(loader, toUtf8Path(ui_fonts::mono()).c_str(),   FontStyle::Math);

            // Icons first, then the scripts New Computer Modern does not cover.
            // Under MTSDF this order was load-bearing — the sheet had a hard
            // 4096px ceiling and whatever came last was silently dropped, which
            // is precisely how Japanese and Korean ended up baking nothing.
            // Here it only decides which face wins a codepoint two of them
            // both have, but the order is kept because it is still the right
            // priority.
            //
            // The face comes from ui_icons.gen.h, not from fonts/icons/. It is
            // 1.8 KB and its codepoints are compiled into that same header, so
            // shipping the bytes separately let a packager omit one half of an
            // interface that only works as a pair.
            if (!msdfFont_.addOverrideFromMemory(kIconFontOtf, kIconFontOtfSize))
                std::fprintf(stderr,
                             "[Fonts] embedded icon face failed to load; "
                             "icons will use primitive shapes\n");

            // Song / Mincho / Batang: the Ming-Mincho-Myeongjo serif tradition,
            // with the stroke contrast and terminal serifs that make them read
            // as one family with New Computer Modern's serif Latin. The sans
            // cuts bundled beside them (Hei, Gothic, Dotum) and the
            // calligraphic ones (Kai, Fang, Gungseo, Pilgi) are deliberately
            // NOT registered — whichever face won a codepoint would decide the
            // look, and a track list would come out in mixed handwriting.
            //
            // Chinese -> Japanese -> Korean, and the order matters: all three
            // cover Han and Kana, and only the Korean face has Hangul.
            msdfFont_.addFallback(loader, (fontsDir_ + "fandol/FandolSong-Regular.otf").c_str());
            msdfFont_.addFallback(loader, (fontsDir_ + "haranoaji/HaranoAjiMincho-Regular.otf").c_str());
            msdfFont_.addFallback(loader, (fontsDir_ + "unfonts-core/UnBatang.ttf").c_str());

            // The matched Bold cuts. Grid titles, page headers and album titles
            // are all drawn FontStyle::Bold, so without these a Korean or
            // Chinese title renders at regular weight beside bold Latin — the
            // text is there, at the wrong weight, which is easy to miss.
            // Italic and Mono get no chain on purpose: these scripts have no
            // italic tradition, so they resolve to the regular face and share
            // its cells (see RasterFont::keyForStyle).
            msdfFont_.addFallback(loader, (fontsDir_ + "fandol/FandolSong-Bold.otf").c_str(),
                                  FontStyle::Bold);
            msdfFont_.addFallback(loader, (fontsDir_ + "haranoaji/HaranoAjiMincho-Bold.otf").c_str(),
                                  FontStyle::Bold);
            msdfFont_.addFallback(loader, (fontsDir_ + "unfonts-core/UnBatangBold.ttf").c_str(),
                                  FontStyle::Bold);
        }
    }

    // Glyph rasterization in compute. Brought up before the first bake so the
    // cache knows which path it is on from the start; if it fails, nothing is
    // enabled and everything stays on FreeType.
    // Glyph rasterization in compute — CORRECT, and currently SLOWER, so it is
    // off by default.
    //
    // Measured end to end at 8K (startup bake only, `--only zzzz`): FreeType
    // ~945 ms, compute ~1450 ms. The earlier "213 -> 159 ms" claim was not a
    // like-for-like measurement — that timer lives inside ensureGlyphs() and
    // stops before runGlyphBaker() is even called, so in GPU mode it timed
    // outline extraction and none of the GPU work.
    //
    // It is not shader throughput: the Intel iGPU and the RTX 3050 come out the
    // same to within noise, which rules out compute speed. The cost is
    // structural — the atlas is baked TWICE at 8K because growing it recreates
    // the image, plus a per-batch vkQueueWaitIdle and a serial per-edge upload.
    // Raising the batch budget to make it one dispatch was tried and made it
    // worse (1950 ms), so batch count is not it either.
    //
    // MATRIX_GPU_GLYPHS=1 turns it on. Quality is not the issue and never was:
    // area_raster_test holds the two rasterizers to within 4/255 on identical
    // geometry, and the rendered difference is 0.07% of pixels.
    if (std::getenv("MATRIX_GPU_GLYPHS") && renderer_ &&
        glyphBaker_.init(renderer_->vkDevice(),
                                      renderer_->vkPhysicalDevice(),
                                      host_->assetReader(),
                                      renderer_->vkCommandPool(),
                                      renderer_->vkQueue())) {
        msdfFont_.useGpuBake(true);
    }

    // NOT created here. See ensureArtWindow() — it opens a second Vulkan
    // device and (before sharing) re-read ~39 MB of faces, at launch, for a
    // window most sessions never open.
    recalcLayout();
    phase("layout");
    // Needs metrics_, which recalcLayout() just computed: the sizes to bake at
    // ARE the type roles. Anything drawn at a size not in that set (icon boxes,
    // the art window) is picked up by the miss path after the first frame that
    // asks for it — see refreshGlyphs().
    refreshGlyphs();
    phase("glyph bake");

    // Last-played album (grid indicator, Fix C): stored as "name\x1fartist"
    // rather than an index, since the album list's order/indices shift
    // across rescans — matched by name+artist at draw time instead.
    {
        std::string lastPlayed = db_.loadSetting("last_played_album");
        size_t sep = lastPlayed.find('\x1f');
        if (sep != std::string::npos) {
            lastPlayedAlbumName_  = lastPlayed.substr(0, sep);
            lastPlayedArtistName_ = lastPlayed.substr(sep + 1);
        }
    }

    // NO resume point is read here, deliberately — see savePlaybackStateNow()
    // and the design law it serves: a record is heard from its start, because
    // the player exists to carry the artist's intended development, not to
    // return you to the middle of it. Dropping back in where you left off is
    // the same convenience as a scrubber, and this app has no scrubber and no
    // pause for the same reason.
    //
    // playback_state itself is left in place (db.cpp's SCHEMA) and still
    // records WHICH file was last playing; only the position is neither
    // written nor honoured.

    // Load EQ profiles — on a thread, because nothing needs them yet.
    //
    // This is ~150 ms of a ~730 ms startup: 8666 profiles out of a 4.8 MB JSON,
    // parsed and sorted, on the thread that is trying to put a window on screen.
    // Nothing drawn before the listener touches anything reads it — the sidebar's
    // DRIVER'S AUTOEQ block is fed from the eq_headphones TABLE, not from here —
    // and the first real reader is applyDeviceEq() at track start.
    //
    // See ensureEqProfiles() for the rule that makes this safe.
    //
    // Through dataReader(), not through a path, and for exactly the reason the
    // typefaces above go the same way: on Android there is no file to open —
    // eq_profiles.json is an entry inside the APK. exeDir() is "" there, so
    // `exeDir + "eq_profiles.json"` WAS the asset name and was handed to an
    // ifstream that could never find it. Every Android launch logged
    // "[EQ][ERROR] Failed to open eq_profiles.json" and the catalogue was
    // empty, so the EQ panel's All Profiles tab listed nothing and its search
    // box had nothing to search. Same bytes on the desktop, where the reader
    // is an ordinary file read rooted at exeDir().
    //
    // The read happens on this thread: both hosts' readers are stateless per
    // call (AAssetManager_open is documented thread-safe; the desktop one
    // opens its own ifstream), and the typeface reads above have already
    // finished on the calling thread before this one starts.
    eqProfilesThread_ = std::thread([this, exeDir] {
        const std::string name = exeDir + "eq_profiles.json";
        AssetReader& loader = host_->dataReader();
        std::vector<uint8_t> bytes;
        if (!loader.read(name.c_str(), bytes) || bytes.empty()) {
            fprintf(stderr, "[EQ][ERROR] Failed to read %s\n", name.c_str());
            return;
        }
        eqProfiles_.loadFromMemory(reinterpret_cast<const char*>(bytes.data()),
                                   bytes.size(), name);
    });

    setupWatchers();
    startBackgroundScan();
    phase("watchers+scan");

    // Load audio mode
    bitperfectMode_.store(db_.loadSetting("audio_mode") == "bitperfect");

    // Chrome theme. Missing or unknown stays Matrix, which is what the tokens
    // already are, so a fresh database does not change the look.
#ifndef NDEBUG
    checkBuiltinThemes();
#endif
    // Before the saved id is applied, so a file dropped beside the database
    // is already in the list when that id is looked up.
    reloadAllThemes();
    themeSavedId_ = db_.loadSetting("ui_theme");
    themeDynamic_ = db_.loadSetting("ui_theme_mode") == "dynamic";
    themePlaying_ = false;
    themeHeldId_.clear();
    themeArtPath_.clear();
    applyPlaybackTheme();

    // Scroll direction, one per input kind. Defaults are each platform's own
    // norm, so an empty database behaves exactly as the app always has: a
    // finger drags the content with it, a wheel keeps the traditional sense.
    // Stored as the string "1" so that a missing key -- which loadSetting
    // returns as "" -- IS the default, the same trick audio_mode uses.
    scrollInvertTouch_ = db_.loadSetting("scroll_invert_touch") == "1";
    scrollInvertWheel_ = db_.loadSetting("scroll_invert_wheel") == "1";

    // Load audio backend. Default (nothing saved yet) is WASAPI Exclusive on
    // Windows / ALSA on Linux — never USB. USB is bit-perfect and the primary
    // path once chosen, but probing for it unconditionally on a fresh install
    // means a listener with no DAC plugged in sees a driver error as their
    // very first impression. The USB-open block below only ever runs when
    // audioBackend_ == Usb, so this default is what keeps that probe (and the
    // libusbK/Zadig check it implies) tied to an explicit opt-in.
    {
        std::string backend = db_.loadSetting("audio_backend");
#ifdef _WIN32
        audioBackend_ = AudioBackend::Wasapi;
        if (backend == "usb") audioBackend_ = AudioBackend::Usb;
#else
#if defined(MATRIX_HAVE_AAUDIO)
        audioBackend_ = AudioBackend::AAudio;
#elif defined(MATRIX_HAVE_ALSA)
        audioBackend_ = AudioBackend::Alsa;
#else
        audioBackend_ = AudioBackend::Usb;
#endif
        if (backend == "usb") audioBackend_ = AudioBackend::Usb;
#ifdef MATRIX_HAVE_ALSA
        if (backend == "alsa") audioBackend_ = AudioBackend::Alsa;
#endif
#ifdef MATRIX_HAVE_JACK
        if (backend == "jack") audioBackend_ = AudioBackend::Jack;
#endif
#ifdef MATRIX_HAVE_AAUDIO
        if (backend == "aaudio") audioBackend_ = AudioBackend::AAudio;
#endif
#ifdef MATRIX_HAVE_AOAS
        if (backend == "aoas") audioBackend_ = AudioBackend::Aoas;
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
        if (backend == "bt") audioBackend_ = AudioBackend::Bluetooth;
#endif
#endif
    }
#ifdef _WIN32
    wasapiMode_ = (db_.loadSetting("wasapi_mode") == "shared")
                  ? WasapiMode::Shared : WasapiMode::Exclusive;
    auto devIdUtf8 = db_.loadSetting("wasapi_device_id");
    wasapiDeviceId_ = utf8ToWide(devIdUtf8);
#else
#ifdef MATRIX_HAVE_ALSA
    {
        auto saved = db_.loadSetting("alsa_device_id");
        alsaDeviceId_ = saved.empty() ? "default" : saved;
    }
#endif
#ifdef MATRIX_HAVE_JACK
    jackStartPort_ = db_.loadSetting("jack_port");
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    // BlueZ's object path, not the MAC: the path is what BluetoothSink opens
    // by, and it is derived from the MAC anyway (/org/bluez/hciN/dev_XX_...),
    // so nothing is lost by storing the one the backend actually uses.
    btDevicePath_ = db_.loadSetting("bt_device_path");
    // A claim left behind by a crash, with Bluetooth no longer the saved
    // output, would keep every other app off Bluetooth for no reason.
    if (audioBackend_ != AudioBackend::Bluetooth) {
        std::string err;
        if (!btclaim::release(err)) printf("[Bluetooth] release failed: %s\n", err.c_str());
    }
#endif
#endif

    // Headphone switcher state. Loaded here — after audioBackend_ is settled,
    // since getActiveDeviceKey() reads it — so the sidebar block shows the
    // right pair before anything has played. Nothing is applied to EqManager
    // yet; onPlay() does that through applyDeviceEq() once a rate is known.
    reloadEqHeadphones();
    {
        EqAssignment assign;
        if (db_.loadEqAssignment(getActiveDeviceKey(), assign) ||
            db_.loadEqAssignment("global", assign)) {
            eqCurrent_ = assign;
            eqCurrentTentative_ = !isKnownHeadphone(assign);
        }
    }

    if (audioBackend_ == AudioBackend::Usb) {
        auto vidStr = db_.loadSetting("usb_vid");
        auto pidStr = db_.loadSetting("usb_pid");
        uint16_t vid = vidStr.empty() ? (uint16_t)0x32BB : (uint16_t)strtoul(vidStr.c_str(), nullptr, 16);
        uint16_t pid = pidStr.empty() ? (uint16_t)0x0004 : (uint16_t)strtoul(pidStr.c_str(), nullptr, 16);

        usbOpen_ = usbDriver_.open(vid, pid);
        if (usbOpen_) {
            usbDriver_.parseDescriptors();
            auto rates = usbDriver_.getOutputRates();
            printf("[USB] DAC opened (VID=%04X PID=%04X). Supported rates:", vid, pid);
            for (int r : rates) printf(" %d", r);
            printf("\n");
        } else {
            printf("[USB][ERROR] Failed to open DAC VID=%04X PID=%04X\n", vid, pid);
            char msgBuf[96];
            snprintf(msgBuf, sizeof(msgBuf),
                "USB DAC not found (VID=%04X PID=%04X) \xE2\x80\x94 check Audio Settings.",
                vid, pid);
            audioNotice_ = msgBuf;
        }
        output_ = std::make_unique<UsbAudioOutput>(usbDriver_);
    }
#ifdef _WIN32
    else if (audioBackend_ == AudioBackend::Wasapi) {
        output_ = std::make_unique<WasapiOutput>(wasapiDeviceId_, wasapiMode_);
        printf("[Audio] WASAPI backend selected (%s mode)\n",
               wasapiMode_ == WasapiMode::Exclusive ? "exclusive" : "shared");
    }
#else
#ifdef MATRIX_HAVE_ALSA
    else if (audioBackend_ == AudioBackend::Alsa) {
        output_ = std::make_unique<AlsaOutput>(alsaDeviceId_);
        printf("[Audio] ALSA backend selected (device=%s)\n", alsaDeviceId_.c_str());
    }
#endif
#ifdef MATRIX_HAVE_JACK
    else if (audioBackend_ == AudioBackend::Jack) {
        output_ = std::make_unique<JackOutput>(jackStartPort_);
        printf("[Audio] JACK backend selected (start port=%s)\n",
               jackStartPort_.empty() ? "auto" : jackStartPort_.c_str());
    }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    else if (audioBackend_ == AudioBackend::Bluetooth) {
        // Constructed, not connected: BtOutput registers its endpoint on the
        // first configure(), because until a track is chosen there is no rate
        // to negotiate for and no reason to take a device off the sound server.
        output_ = std::make_unique<BtOutput>(btDevicePath_);
        printf("[Audio] Bluetooth A2DP backend selected (device=%s)\n",
               btDevicePath_.empty() ? "none chosen" : btDevicePath_.c_str());
    }
#endif
#ifdef MATRIX_HAVE_AAUDIO
    else if (audioBackend_ == AudioBackend::AAudio) {
        output_ = std::make_unique<AAudioOutput>();
        printf("[Audio] AAudio backend selected\n");
    }
#endif
#ifdef MATRIX_HAVE_AOAS
    else if (audioBackend_ == AudioBackend::Aoas) {
        output_ = std::make_unique<AoasOutput>();
        printf("[Audio] AOAS relay backend selected (shared USB via the AOAS service)\n");
    }
#endif
#endif

    // Arm the first frame explicitly rather than relying on an initial
    // resize/configure event to do it: this window is fixed-size and
    // non-resizable, so on Wayland no such event is guaranteed to arrive
    // before the compositor is itself waiting on our first buffer commit to
    // map the surface (a real deadlock otherwise — confirmed by tracing
    // WAYLAND_DEBUG=1 output: the surface never gets attach()/commit() and
    // the window never appears, even though the process runs and logs look
    // healthy). Windows happens to get an implicit initial WM_SIZE that
    // covers this, but that's a fragile assumption to depend on there too.
    invalidate();

    host_->showWindow();
    return true;
}

// Delete atlas caches written for a superseded icon set or font. Each is
// ~45 MB, and the fingerprinted filename (ui_fonts.hh) means a new one appears
// on every icon change — without this they would pile up silently.
static void pruneStaleCaches(const std::string& dir, const std::string& keepPath) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string keep = fs::path(keepPath).filename().string();
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (ec) return;
        if (!e.is_regular_file(ec)) continue;
        const std::string n = e.path().filename().string();
        if (n == keep) continue;
        const std::string suf = ui_fonts::cacheSuffix();
        if (n.size() < suf.size() || n.compare(n.size() - suf.size(), suf.size(), suf) != 0)
            continue;
        if (fs::remove(e.path(), ec))
            printf("[Fonts] pruned stale atlas cache %s\n", n.c_str());
    }
}

// Bake every codepoint this app can draw, at every size it draws them at,
// then push the grown atlas to the GPU. Idempotent: cells already present are
// skipped, so calling it again after a rescan costs only what is genuinely new.
//
// This one function replaces the MTSDF path's bakeIconGlyphs() +
// bakeFallbackGlyphs() pair and their disk-cache dance (re-hydrate the CPU
// atlas, append, save, release). A raster atlas is never released and never
// written, because there is nothing expensive to avoid recomputing.
void PlayerWindow::refreshGlyphs() {
    if (!renderer_) return;

    // ── What to draw ────────────────────────────────────────────────────────
    std::vector<uint32_t> cps;

    // ASCII + Latin-1, Greek and Cyrillic: cheap, bounded, and enough to cover
    // most European-language metadata outright with no library scan involved.
    for (uint32_t cp = 0x0020; cp <= 0x00FF; cp++) cps.push_back(cp);
    for (uint32_t cp = 0x0370; cp <= 0x04FF; cp++) cps.push_back(cp);

    // Latin Extended-A/B — Polish, Czech, Turkish, Vietnamese base letters.
    for (uint32_t cp = 0x0100; cp <= 0x024F; cp++) cps.push_back(cp);

    // General punctuation this UI's own prose and real metadata actually use.
    // An em dash coming out as a blank gap is worse than a wrong glyph:
    // nothing about a gap says a character is missing, so the sentence just
    // reads broken.
    static const uint32_t kPunct[] = {
        0x2010, 0x2013, 0x2014,          // hyphen, en dash, em dash
        0x2018, 0x2019, 0x201C, 0x201D,  // curly quotes (and the apostrophe
                                         // Unicode-correct metadata uses)
        0x2020, 0x2021, 0x2022, 0x2026,  // daggers, bullet, ellipsis
        0x2032, 0x2033, 0x2039, 0x203A,  // primes, single guillemets
        0x2190, 0x2192,                  // arrows
    };
    cps.insert(cps.end(), std::begin(kPunct), std::end(kPunct));

    // The UI icons, which are ordinary glyphs in an ordinary face.
    cps.insert(cps.end(), std::begin(kIconCodepoints), std::end(kIconCodepoints));

    // Everything else — CJK, Hangul, Kana — comes from the library itself.
    // Baking the Han block eagerly (20,000+ codepoints) is out of proportion
    // to what a music library's metadata ever contains.
    //
    // displayName and Track::album are scanned as well as name: `name` is the
    // raw FOLDER key, which in a downloader-managed library is an opaque hash
    // and carries none of the script the record is actually titled in.
    {
        std::lock_guard<std::mutex> lk(albumsMu_);
        auto scan = [&](const std::string& s) {
            for (size_t i = 0; i < s.size(); ) {
                uint32_t cp = utf8::nextCodepoint(s, i);
                if (cp >= 0x100) cps.push_back(cp);
            }
        };
        for (auto& a : albums_) {
            scan(a.name);
            scan(a.displayName);
            scan(a.artist);
            for (auto& t : a.tracks) {
                scan(t.title);
                scan(t.artist);
                scan(t.albumArtist);
                scan(t.album);
            }
        }
    }

    // ── At what sizes ───────────────────────────────────────────────────────
    //
    // The type roles, and nothing else. caption and secondary share a size by
    // design (they are separated by the colour ladder and by style), so this
    // is four distinct values, not five. Every other size the app happens to
    // ask for — icon boxes derived from layout geometry, the art window's own
    // scale — arrives through the miss path instead of being guessed at here.
    const UiTextSizes& t = metrics_.text;
    const std::vector<int> sizes = {
        (int)(t.caption   + 0.5f), (int)(t.secondary + 0.5f),
        (int)(t.body      + 0.5f), (int)(t.title     + 0.5f),
        (int)(t.header    + 0.5f),
    };

    // A resize changes every role size, and cells are keyed by size — so
    // without this the old set stays baked forever and each resize adds
    // another. Start the sheet over instead; the sizes that are actually being
    // drawn are re-baked immediately below, and anything else comes back
    // through the miss path the first time it is asked for.
    if (sizes != glyphSizes_) {
        if (!glyphSizes_.empty()) msdfFont_.reset();
        glyphSizes_ = sizes;
    }

    // Deduplicate: the library scan above yields the same codepoint once per
    // track that uses it. Every duplicate costs a hash probe per style per
    // size, and a Latin letter appears in essentially every title.
    std::sort(cps.begin(), cps.end());
    cps.erase(std::unique(cps.begin(), cps.end()), cps.end());

    if (msdfFont_.ensureGlyphs(cps, sizes) > 0 || !renderer_->msdfReady())
        renderer_->initMsdf(msdfFont_);

    runGlyphBaker();
}

// Rasterize whatever the cache placed but has not yet drawn, in compute,
// straight into the atlas image.
//
// Ordering is load-bearing: initMsdf() must have created (or recreated) the
// image first, because the baker writes INTO it. And when the atlas grows a
// page the image is a new one and therefore empty — every cell baked into the
// old handle is gone — so a changed handle means bake everything again rather
// than only what is new. That is why RasterFont keeps its outlines.
void PlayerWindow::runGlyphBaker() {
    if (!renderer_ || !glyphBaker_.ready() || !msdfFont_.atlasOnGpu()) return;
    const VkImage atlas = renderer_->msdfAtlasImage();
    if (atlas == VK_NULL_HANDLE) return;

    // A GENERATION, not the handle. Vulkan recycles VkImage handles, so
    // destroying the 2-page atlas and creating the 3-page one gave back the
    // same value — the check said "same image", the re-bake was skipped, and
    // every glyph baked into the old one was gone. That read on screen as the
    // whole UI losing its text while the album art stayed perfect.
    const uint32_t gen = renderer_->msdfAtlasGeneration();
    if (gen != bakedAtlasGen_) {
        msdfFont_.setGpuBakedCount(0);
        bakedAtlasGen_ = gen;
    }
    const uint32_t layers = renderer_->msdfAtlasLayers();

    uint32_t sp = 0, sx = 0, sy = 0, sn = 0;
    if (msdfFont_.takeSolidCell(sp, sx, sy, sn)) {
        std::vector<uint8_t> opaque((size_t)sn * sn, 0xFF);
        glyphBaker_.blit(opaque.data(), sn, sn, sp, sx, sy, atlas, layers);
    }

    const auto& cells = msdfFont_.gpuCells();
    const size_t from = msdfFont_.gpuBakedCount();
    if (from >= cells.size()) return;

    std::vector<GlyphBaker::Job> jobs;
    jobs.reserve(cells.size() - from);
    for (size_t i = from; i < cells.size(); ++i)
        jobs.push_back(GlyphBaker::Job{&cells[i].glyph, cells[i].page,
                                       cells[i].x, cells[i].y});
    glyphBaker_.bake(jobs, atlas, layers);
    msdfFont_.setGpuBakedCount(cells.size());
}

// Drain whatever the last frame asked for and did not have. See
// RasterFont::hasMisses(): a per-size cache cannot know every size in advance,
// so it learns them from what is actually drawn. Costs one frame of a missing
// glyph the first time a size appears, and nothing afterwards.
void PlayerWindow::bakeGlyphMisses() {
    if (!renderer_ || !msdfFont_.hasMisses()) return;
    if (msdfFont_.bakeMisses() > 0) {
        renderer_->initMsdf(msdfFont_);
        runGlyphBaker();
        // No markDirty() here, and its absence is the honest version. This runs
        // at the TOP of drawFrame(), so the frame about to be built already has
        // the cells — there is nothing to redraw. The call that used to sit
        // here could never have worked anyway: markDirty() ASSIGNS
        // pendingFrames_ = 1 and run() decrements it the moment drawFrame()
        // returns, so anything armed from inside a frame is erased by that
        // frame's own consumption. The re-arm that matters is in run(), after
        // the decrement, and it keys on hasMisses() rather than on this bake.
    }
}

void PlayerWindow::markDirty() {
    // ONE frame per dirty event, because one frame is what a dirty event costs.
    //
    // This used to arm `swapchainImageCount() + 1` — five frames with the
    // four-image swapchain the app actually gets — "so a state change reaches
    // every image in the swapchain's rotation instead of leaving some
    // presenting stale content". That reasoning describes a renderer that
    // accumulates into its images. This one does not: the colour attachment is
    // VK_ATTACHMENT_LOAD_OP_CLEAR (vk_canvas renderer.cc) and drawFrame()
    // repaints the whole surface from that cleared attachment every time — it
    // says so itself, at the `No canvas.clear()` comment. No frame inherits a
    // pixel from the image before it, so the image that gets presented is the
    // same picture whether it is drawn once or five times.
    //
    // What the five cost: every hover, every focus change and every 250 ms
    // SeekUpdate tick while music plays paid for five full layout+draw passes
    // and five vsync-paced submissions. Scrolling is unaffected either way —
    // it re-arms this on every wheel delta that actually changes a row — so
    // the whole of it
    // was spent on discrete events, which is most of what a phone does with a
    // screen on. The saving is exactly the arming factor — five full repaints
    // per isolated event became one — and vk_canvas's own per-second
    // `render: N fps` line is where to watch it while music plays.
    //
    // If a platform ever genuinely presents a stale image, the honest answer is
    // 2 (the one being drawn, plus one), not 5 — and the failure would be
    // visible rather than subtle. Guard against calls that land before
    // renderer_ exists: a resize can fire synchronously during window creation,
    // and that resize handler calls invalidate().
    pendingFrames_ = 1;
}

void PlayerWindow::invalidate() {
    host_->invalidate();
    markDirty();
}

void PlayerWindow::onHostResized() {
    if (renderer_) renderer_->notifyResized();
    recalcLayout();
    invalidate();
}

void PlayerWindow::onHostLayoutInvalidated() {
    recalcLayout();
    invalidate();
}

void PlayerWindow::onHostExposed() {
    markDirty();
}

void PlayerWindow::run() {
    // Dirty-flag render-on-demand: only draw while pendingFrames_ (armed by
    // markDirty()/invalidate()) is nonzero; otherwise host_->pump() blocks
    // instead of busy-spinning, so the app drops to ~0% CPU whenever nothing
    // on screen actually needs to change. Timers and async completions wake
    // the wait normally and mark dirty from their own handlers.
    while (running_) {
        // Exclusive keyboard: hold it from the first iteration, whatever is
        // playing or open, so the compositor's own shortcuts (volume keys,
        // $mod bindings) never answer before this window. All-or-nothing by
        // the protocol's design; quitting is therefore in-app (Escape, Enter)
        // and the compositor decides when it applies (it only holds while this
        // window has keyboard focus). Idempotent, so cheap every iteration.
        if (!shortcutsGrab_) {
            shortcutsGrab_ = true;
            host_->setShortcutsGrab(true);
        }
        // renderer_ can be null on a platform whose surface comes and goes
        // (see onSurfaceLost) — while it is, there is nothing to draw and
        // nothing to stay awake for, so pump() blocks instead of spinning on
        // a dirty flag nobody can service. On both desktops it is never null
        // and this reads exactly as it did.
        bool haveWork = renderer_ && (pendingFrames_ > 0 || artWin_.hasPendingFrames());
        host_->pump(haveWork);
        if (host_->quitRequested()) { running_ = false; break; }

        // renderer_ is re-tested HERE, after the pump, and that is the whole
        // point: pump() is where a platform delivers "your surface is gone"
        // (Android's APP_CMD_TERM_WINDOW -> onSurfaceLost), so a decision made
        // before it can be false by now. It was, briefly, and it crashed on
        // the very first launch after the system bars were hidden — hiding
        // them recreates the window, so the app destroys and rebuilds its
        // Renderer during startup. drawFrame() dereferences renderer_ on its
        // second line and does not check.
        if (renderer_ && pendingFrames_ > 0) {
            drawFrame();
            pendingFrames_--;

            // ── Arm the frame that will BAKE what this one could not draw ────
            //
            // AFTER the decrement, and that is the entire point. markDirty()
            // ASSIGNS pendingFrames_ = 1, so anything that calls it from inside
            // drawFrame() is undone by the line above — including
            // bakeGlyphMisses()'s own "redraw now that the glyphs exist", which
            // has therefore never once taken effect.
            //
            // What that cost: RasterFont bakes on demand, and layoutByKey()
            // returns the pen UNCHANGED for a cell it does not have — so a
            // glyph that has not been baked is not a blank box, it is a letter
            // that is simply absent, with the ones around it closed up over it.
            // "LDAC" draws as "LAC", "SBC" as "SC", "Forget" as "orget",
            // "990 kbps" as "9". The design says that costs ONE frame; without
            // a second frame ever being armed it cost forever, and every tap
            // that changed a label rolled the dice again on whichever cells
            // happened to exist by then.
            //
            // hasMisses() cannot spin: bakeMisses() clears the record, and a
            // cell no face can serve goes to unservable_, which recordMiss()
            // then refuses to re-record.
            if (msdfFont_.hasMisses()) markDirty();
        }
        // ArtWindow is a second window on this same thread with its own
        // Renderer — no second message pump, so drive its frame here too.
        if (artWin_.isVisible()) artWin_.renderIfDirty();

        // Hold the display awake exactly while the fullscreen art is up.
        // Synced here rather than at each show()/hide() call site because the
        // window also closes itself (Escape inside ArtWindow) — a release
        // missed that way would pin the screen on for the rest of the session.
        bool wantAwake = artWin_.isVisible();
        if (wantAwake != keepAwake_) {
            keepAwake_ = wantAwake;
            host_->setKeepAwake(wantAwake);
        }
    }
}

// UI icons are glyphs in the shared MTSDF atlas (see ui_icons.hh) — real
// Inkscape-authored curves, tinted at draw time, riding the text pass that
// already runs every frame.
//
// Everything below this line is the FALLBACK for when those glyphs aren't
// available (icon font missing, or an atlas too full to take them): the
// original native vector construction on a 36-unit grid, matching the SVG
// viewBox coordinates the artwork is still authored in. Keeping it means a
// missing font degrades to the old look rather than to blank buttons.
static void drawUiIconPrimitive(Canvas& c, const LayoutRect& rc, UiIcon icon, Color col) {
    Rect r = toRect(rc);
    float s = std::min(r.w, r.h);
    float ox = r.x + (r.w - s) * 0.5f, oy = r.y + (r.h - s) * 0.5f;
    auto X = [&](float u) { return ox + u / 36.0f * s; };
    auto Y = [&](float v) { return oy + v / 36.0f * s; };
    switch (icon) {
    case UiIcon::Play:
        c.triangle(X(13), Y(7), X(13), Y(29), X(28), Y(18), col);
        break;
    case UiIcon::Stop:
        c.rect(X(10), Y(10), s * 16 / 36, s * 16 / 36, col, s * 2 / 36);
        break;
    case UiIcon::Prev:
        c.rect(X(6), Y(10), s * 3 / 36, s * 16 / 36, col, s * 1 / 36);
        c.triangle(X(27), Y(8), X(14), Y(18), X(27), Y(28), col);
        break;
    case UiIcon::Next:
        c.triangle(X(9), Y(8), X(22), Y(18), X(9), Y(28), col);
        c.rect(X(27), Y(10), s * 3 / 36, s * 16 / 36, col, s * 1 / 36);
        break;
    case UiIcon::Settings: {
        // 5-tooth gear: circular hub + 5 teeth at 72° increments, using the
        // same rotation transform vk_canvas already exposes — no new
        // primitive needed.
        float cx = X(18), cy = Y(18);
        float hubR = s * 10.0f / 36.0f;
        c.rect(cx - hubR, cy - hubR, hubR * 2, hubR * 2, col, hubR);
        float toothW = s * 7.0f / 36.0f, toothH = s * 9.0f / 36.0f;
        for (int i = 0; i < 5; i++) {
            float angle = i * (2.0f * 3.14159265f / 5.0f);
            c.setRotation(angle, cx, cy);
            c.rect(cx - toothW * 0.5f, cy - hubR - toothH * 0.55f,
                   toothW, toothH, col, toothW * 0.3f);
            c.clearRotation();
        }
        break;
    }
    case UiIcon::Warning:
        // drawUiIcon() routes this to drawWarningIconPrimitive() before ever
        // reaching here; listed so the switch stays exhaustive (-Wswitch).
        break;
    case UiIcon::Quality:
        // Deliberately draws NOTHING, and is listed rather than omitted so the
        // switch stays exhaustive (this case was simply missing, which is the
        // -Wswitch warning that rode along in every build).
        //
        // The quality mark is a hollow spark whose meaning is its draw-time
        // COLOUR, and this fallback path cannot cut holes — every primitive
        // lands in one pass in one colour, the same limitation
        // drawWarningIconPrimitive() documents. A solid full-chroma star is
        // exactly what quality.svg was hollowed to avoid: against a palette of
        // near-black and greys it shouts, and it would shout on every track of
        // a CD-quality library. Absent metadata degrades better than loud
        // wrong metadata, which is not true of the warning banner — hence the
        // different choice there.
        break;
    }
}

// Same 36-unit-grid fallback construction, for the bitperfect warning
// banner's triangle-with-exclamation-mark.
//
// KNOWN LIMITATION of this fallback: the "!" bar and dot are filled in the
// SAME colour as the triangle and land in the same pass, so they composite
// invisibly — this path can only ever draw a solid triangle. The glyph path
// above cuts the "!" out as real holes, which is what the icon was always
// meant to be. Not worth fixing here: it is the degraded path.
static void drawWarningIconPrimitive(Canvas& c, const LayoutRect& rc, Color col) {
    Rect r = toRect(rc);
    float s = std::min(r.w, r.h);
    float ox = r.x + (r.w - s) * 0.5f, oy = r.y + (r.h - s) * 0.5f;
    auto X = [&](float u) { return ox + u / 36.0f * s; };
    auto Y = [&](float v) { return oy + v / 36.0f * s; };
    c.triangle(X(18), Y(4), X(4), Y(32), X(32), Y(32), col);
    c.rect(X(16), Y(13), s * 4 / 36, s * 12 / 36, col);   // "!" bar
    c.rect(X(16), Y(28), s * 4 / 36, s * 4 / 36, col);    // "!" dot
}

// The entry points the drawing code actually calls: atlas glyph first, the
// primitive construction only if that glyph isn't baked.
static void drawUiIcon(Canvas& c, const LayoutRect& rc, UiIcon icon, Color col) {
    if (drawUiIconGlyph(c, rc, icon, col)) return;
    if (icon == UiIcon::Warning) drawWarningIconPrimitive(c, rc, col);
    else                         drawUiIconPrimitive(c, rc, icon, col);
}

static void drawWarningIcon(Canvas& c, const LayoutRect& rc, Color col) {
    drawUiIcon(c, rc, UiIcon::Warning, col);
}

// Album art or the standard placeholder tile — grid tiles, track panel
// header, and transport thumb all share this instead of open-coding the
// texture-valid check.
static void drawArtOrPlaceholder(Canvas& c, TextureHandle tex,
                                 float x, float y, float w, float h) {
    if (tex != kInvalidTexture) c.imageFg(tex, x, y, w, h);
    else c.rect(x, y, w, h, toColor(CLR_TILE_PLACEHOLDER));
}

// The artist/modifier line's advance derives from the title size —
// hardcoded pixel advances went stale the moment the type scale changed
// (lines overlapped).
static float titleArtistAdvance(float titleSize) { return titleSize * 1.35f; }

// Base-name-priority single-line draw (see splitNameModifier): the base name
// is ellipsized only against the full maxW; the modifier renders dim italic
// after it only when the base fit whole, and it alone absorbs any further
// truncation. Track rows and the transport now-playing title share this.
static void drawNameWithModifier(Canvas& c, const std::string& name,
                                 float x, float y, float maxW, float size,
                                 ColorRef baseColor, FontStyle baseStyle) {
    std::string base, mod;
    splitNameModifier(name, base, mod);
    std::string t = truncateToWidth(c, base, maxW, size, baseStyle);
    c.textStyled(t, x, y, size, toColor(baseColor), baseStyle);
    if (mod.empty() || t != base) return;
    float pad = size * 0.6f;
    float used = c.textWidthStyled(base, size, baseStyle) + pad;
    float remain = maxW - used;
    if (remain < size * 1.5f) return;  // no room for anything legible
    std::string m = truncateToWidth(c, mod, remain, size, FontStyle::Italic);
    c.textStyled(m, x + used, y, size, toColor(CLR_TEXT_DIM), FontStyle::Italic);
}

// ── Album-view sidecar content (description / bio files) ────────────────────

namespace fsys = std::filesystem;

static std::string readWholeFile(const fsys::path& p, size_t maxBytes = 64 * 1024) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return {};
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (s.size() > maxBytes) s.resize(maxBytes);
    return s;
}

// First text sidecar in `dir` whose (lowercased) name contains one of the
// given needles — e.g. {"bio"} finds "Artist Bio.html". HTML-looking content
// is flattened to plain text.
static std::string loadSidecarText(const fsys::path& dir,
                                   std::initializer_list<const char*> needles) {
    std::error_code ec;
    for (auto& entry : fsys::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        auto ext = entry.path().extension().u8string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".txt" && ext != ".html" && ext != ".htm" && ext != ".md") continue;
        auto stem = entry.path().stem().u8string();
        std::transform(stem.begin(), stem.end(), stem.begin(), ::tolower);
        for (const char* n : needles) {
            if (stem.find(n) == std::string::npos) continue;
            std::string raw = readWholeFile(entry.path());
            if (raw.empty()) return {};
            bool looksHtml = (ext == ".html" || ext == ".htm" ||
                              raw.find('<') != std::string::npos);
            return looksHtml ? stripHtmlToPlain(raw) : raw;  // text_util.hh
        }
    }
    return {};
}

// "24/96" — compact badge for the track panel header, derived from real
// track metadata (not the folder-name suffix).
static std::string formatQualityBadge(int sampleRate, int bitDepth) {
    if (sampleRate <= 0 || bitDepth <= 0) return {};
    char buf[32];
    double khz = sampleRate / 1000.0;
    if (khz == (int)khz) snprintf(buf, sizeof(buf), "%d/%d", bitDepth, (int)khz);
    else                 snprintf(buf, sizeof(buf), "%d/%.1f", bitDepth, khz);
    return buf;
}

void PlayerWindow::drawFrame() {
    // Bake what the LAST frame asked the glyph cache for and did not have —
    // icon boxes and the art window draw at sizes the type roles do not
    // enumerate. One frame late is the contract; see RasterFont::hasMisses().
    //
    // This runs BEFORE any quad is built, and that ordering is load-bearing.
    // It used to run at the end, immediately before renderer_->draw(): a bake
    // there grows the atlas and re-uploads a taller image, while every quad
    // already in msdfQuads_ had its V normalised against the OLD height — so
    // the entire frame sampled the wrong rows of the sheet. It also put a
    // vkDeviceWaitIdle and a vkQueueWaitIdle between scene-building and
    // submit, which is the worst possible place for them.
    bakeGlyphMisses();

    frameCurves_.clear();
    frameShapes_.clear();
    frameImages_.clear();
    frameImagesFg_.clear();
    msdfQuads_.clear();
    Canvas canvas(frameCurves_, renderer_->width(), renderer_->height(),
                  &uiFont_, 0.0f, 0.0f, 0.0f, 0.0f);
    canvas.useImages(&frameImages_);
    canvas.useImagesFg(&frameImagesFg_);
    // SDF shape fast path: all rect/segment/triangle draws become per-shape
    // quads (Renderer's shape pipeline) — the compute rasterizer never runs
    // and its ~17 MB of screen-size buffers are never even allocated.
    canvas.useShapes(&frameShapes_);
    if (msdfFont_.valid())
        canvas.useMsdf(&msdfFont_, &msdfQuads_);
    // No canvas.clear(): it draws an opaque full-screen vector rect rather
    // than a true framebuffer clear — the render pass already clears to
    // black, and a screen-wide clear here would hide album art drawn as a
    // background image layer. Each panel below fills only its own rect.


    // ── The artwork owns the WHOLE window, or it is not the feature ─────────
    // Not a scene inside the content area: this one replaces the app. Black,
    // the picture centred, and NOTHING else — no bars, no title, no button.
    // It was built as a content-area scene first, which left the two bars
    // framing a photograph and a caption under it that nobody asked for.
    //
    // Returning here rather than gating each block below is deliberate: the
    // one thing that must never happen is a stray rect or glyph from the
    // ordinary frame surviving into this. Nothing is drawn, so nothing can.
    // Note this is the raw window, insets and all — the safe rectangle is for
    // things that must be READ, and a photograph is not harmed by a cutout.
    if (overlay_ == ContentOverlay::AlbumArt && !settingsOpen_) {
        drawArtOverlay(canvas, { 0, 0, (int)renderer_->width(),
                                       (int)renderer_->height() });
        renderer_->draw(frameCurves_, /*overlay_rotation_deg=*/0, frameImages_,
                        frameImagesFg_, msdfQuads_, frameShapes_);
        return;
    }

    // The main Settings session owns the safe area. The rails are empty then
    // (see recalcLayout); skipping the draw keeps a zero bar from being asked
    // to lay itself out. The catalogue opened from the AutoEQ switcher is not
    // that session — panelFromSidebar_ keeps the rails.
    if (!settingsImmersive())
        drawBarA(canvas, barAModel());

    // ── Main content: album grid, settings page, or (below) the full-page
    // album view that replaces the grid while an album is focused ─────────
    // ── The chip strip: what the query currently says ──────────────────────
    // Drawn above the grid because that is where the width is, and because a
    // filter belongs beside the results it produced. Clicking a chip removes
    // it — the whole query is one row of things you can take back.
    chipRects_.clear();
    suggestRects_.clear();
    if (rcChips_.right > rcChips_.left) {
        Rect cs = toRect(rcChips_);
        canvas.rect(cs.x, cs.y, cs.w, cs.h, toColor(CLR_BG_MAIN));
        canvas.rect(cs.x, cs.y + cs.h - metrics_.stroke(1.0f), cs.w,
                    metrics_.stroke(1.0f), toColor(themeRule()));

        const float sz    = metrics_.text.secondary;
        const float padX  = metrics_.space(10.0f);
        const float gap   = metrics_.space(8.0f);
        const float chipH = metrics_.space(34.0f);
        const float rowH  = metrics_.space(46.0f);
        float x = cs.x + metrics_.space(20.0f);
        float y = cs.y + (rowH - chipH) * 0.5f;

        for (size_t i = 0; i < searchChips_.size(); i++) {
            // The connective is DERIVED (facets::sameGroup) and merely shown:
            // OR between alternatives, AND between different questions. It is
            // drawn in CLR_TEXT_DIM and upper case — never CLR_ACCENT, which
            // §4 reserves for state — and that contrast is also what tells it
            // apart from a record actually CALLED "AND": a title lives inside
            // a chip, in ordinary text, while the connective sits outside and
            // dimmed.
            if (i > 0) {
                const char* conn = facets::sameGroup(searchChips_[i - 1], searchChips_[i])
                                       ? "OR" : "AND";
                float cw = canvas.textWidthStyled(conn, sz, FontStyle::Roman);
                canvas.textStyled(conn, x, y + (chipH - sz) * 0.5f, sz,
                                  toColor(CLR_TEXT_DIM), FontStyle::Roman);
                x += cw + gap;
            }
            const std::string& label = searchChips_[i].value;
            float tw = canvas.textWidthStyled(label, sz, FontStyle::Roman);
            float xw = canvas.textWidthStyled("\xC3\x97", sz, FontStyle::Roman);  // ×
            float w  = padX + tw + gap + xw + padX;

            bool hot = hoverChipIdx_ == (int)i;
            canvas.rect(x, y, w, chipH, toColor(hot ? CLR_HOVER : CLR_INPUT_BG),
                        UI_CORNER_RADIUS);
            canvas.textStyled(label, x + padX, y + (chipH - sz) * 0.5f, sz,
                              toColor(CLR_TEXT_PRIMARY), FontStyle::Roman);
            canvas.textStyled("\xC3\x97", x + padX + tw + gap, y + (chipH - sz) * 0.5f, sz,
                              toColor(hot ? CLR_TEXT_PRIMARY : CLR_TEXT_DIM), FontStyle::Roman);

            chipRects_.push_back({ (int)x, (int)y, (int)(x + w), (int)(y + chipH) });
            x += w + gap;
        }

        // ── Suggestions, on their own row, laid out across the strip ────────
        // A row of choices rather than a vertical dropdown, because this is
        // the space that actually exists: it is wide, it is reserved, and
        // nothing is drawn underneath it to bleed through.
        if (searchFocused_ && !searchSuggest_.empty()) {
            float sx = cs.x + metrics_.space(20.0f);
            float sy = cs.y + (searchChips_.empty() ? 0.0f : rowH)
                     + (rowH - chipH) * 0.5f;

            for (size_t i = 0; i < searchSuggest_.size(); i++) {
                const facets::Suggestion& s = searchSuggest_[i];
                std::string count = std::to_string(s.count);
                float lw = canvas.textWidthStyled(s.label, sz, FontStyle::Roman);
                float cw = canvas.textWidthStyled(count, sz, FontStyle::Math);
                float w  = padX + lw + gap + cw + padX;
                if (sx + w > cs.x + cs.w - metrics_.space(20.0f)) break;  // no wrap: one row

                bool hot = (int)i == hoverSuggestIdx_ || (int)i == searchSuggestSel_;
                // A DISABLED row means "this exists, but not with what you
                // already picked" — the count reads 0 and the row stays put so
                // the listener can see it and learn what is blocking it. A
                // value the library does not hold at all never gets here:
                // facets::suggest() builds its candidates from the albums.
                canvas.rect(sx, sy, w, chipH,
                            toColor(hot && s.enabled ? CLR_HOVER : CLR_INPUT_BG),
                            UI_CORNER_RADIUS);
                canvas.textStyled(s.label, sx + padX, sy + (chipH - sz) * 0.5f, sz,
                                  toColor(s.enabled ? CLR_TEXT_PRIMARY : CLR_TEXT_DIM),
                                  FontStyle::Roman);
                canvas.textStyled(count, sx + padX + lw + gap, sy + (chipH - sz) * 0.5f, sz,
                                  toColor(CLR_TEXT_DIM), FontStyle::Math);

                suggestRects_.push_back({ (int)sx, (int)sy, (int)(sx + w), (int)(sy + chipH) });
                sx += w + gap;
            }
        }
    }

    if (!settingsOpen_ && overlay_ == ContentOverlay::None && !trackPanelOpen_) {
        Rect g = toRect(rcGrid_);
        canvas.rect(g.x, g.y, g.w, g.h, toColor(CLR_BG_MAIN));

        // Empty states are centred by MEASURING the string, not by subtracting a
        // guessed half-width (the old `- 160` / `- 120`, each hardcoded for one
        // string at one text size and already visibly off before the type scale
        // changed underneath them).
        auto emptyState = [&](const std::string& msg) {
            float w = canvas.textWidthStyled(msg, metrics_.text.body, FontStyle::Italic);
            canvas.textStyled(msg, g.x + (g.w - w) * 0.5f, g.y + metrics_.space(100.0f),
                              metrics_.text.body, toColor(CLR_TEXT_DIM), FontStyle::Italic);
        };

        // The fifth section draws into exactly this area, at exactly this
        // point — it is a sibling of the album grid, not something laid over
        // it. Everything already drawn (the sidebar) and everything drawn
        // below (the transport bar) is untouched and stays live.
        if (navSection_ == NavSection::Playlists) {
            drawPlaylistSection(canvas, rcGrid_);
        } else if (albums_.empty()) {
            emptyState("No albums yet. Use the gear icon below to add a music folder.");
        } else if (gridIndices_.empty()) {
            std::string msg;
            // A chip set that matched nothing gets the REASON, not a shrug.
            // "No 24-bit in 1990s — your 24-bit releases are from 2002 onward"
            // is the whole point of the guided search: the listener learns
            // where the thing they asked for actually lives instead of facing
            // an empty page and guessing which of their choices was wrong.
            //
            // Computed on demand and CACHED. It used to run here every frame,
            // and it is not one library scan but up to nine — explainEmpty()
            // walks the library once per chip, and searchEmptyReason() calls it
            // again for every blocked suggestion row. Sixty times a second, to
            // redraw a sentence that only changes when the query does. Same
            // pattern as eqAssignLine_/markEqAssignmentDirty().
            if (searchEmptyDirty_) {
                facets::EmptyReason why = searchEmptyReason();
                searchEmptyMsg_   = why.empty ? why.message : std::string();
                searchEmptyDirty_ = false;
            }
            if (!searchEmptyMsg_.empty()) {
                msg = searchEmptyMsg_;
            } else if (!searchQuery_.empty()) {
                msg = "No matches for \"" + searchQuery_ + "\"";
            } else {
                const char* filterLabel =
                    albumTypeFilter_ == AlbumTypeFilter::Ep     ? "EPs" :
                    albumTypeFilter_ == AlbumTypeFilter::Single ? "Singles" :
                    albumTypeFilter_ == AlbumTypeFilter::Remix  ? "Remixes" :
                    albumTypeFilter_ == AlbumTypeFilter::Compilation ? "Compilations" :
                    albumTypeFilter_ == AlbumTypeFilter::Live   ? "Live records"
                                                                : "Albums";
                msg = std::string("No ") + filterLabel + " yet";
            }
            emptyState(msg);
        } else {
            canvas.setClip(g.x, g.y, g.w, g.h);
            int tileStepX = gridStepX_;   // resolved in recalcLayout()
            int tileStepY = gridStepY_;   // whole rows -- see grid_layout.hh
            int firstRow = std::max(0, gridScrollY_ / tileStepY);
            // Exactly the rows on screen, and never the one below them. The
            // old `+ 1` drew a partial row by design; a whole-row grid has
            // none, and drawing it anyway would put a sliver back.
            int lastRow = firstRow + gridRows_ - 1;

            // Warm the rows just outside the viewport, one above and one
            // below. Covers are only ever decoded for a tile being DRAWN, so
            // scrolling used to walk into a fresh wall of placeholders every
            // row: the decode could not start until the tile was already on
            // screen and late. Asking for the texture is what queues the
            // decode (getGridArtTexture returns kInvalidTexture and enqueues),
            // so a bare call is the whole prefetch.
            //
            // Deliberately ONE row, not the whole section: the work is bounded
            // by the viewport rather than by the library, so a 5000-album grid
            // costs exactly what a 20-album grid does, and the LRU (96 keys)
            // is never thrashed by speculation. Nothing off-screen is drawn —
            // this only starts the decode earlier.
            for (int row = std::max(0, firstRow - 1); row <= lastRow + 1; row++) {
                if (row >= firstRow && row <= lastRow) continue;   // drawn below
                for (int col = 0; col < gridCols_; col++) {
                    int tile = row * gridCols_ + col;
                    if (tile >= (int)gridIndices_.size()) break;
                    (void)getGridArtTexture(gridIndices_[tile]);
                }
            }

            for (int row = firstRow; row <= lastRow; row++) {
                for (int col = 0; col < gridCols_; col++) {
                    int tile = row * gridCols_ + col;
                    if (tile >= (int)gridIndices_.size()) break;
                    int idx = gridIndices_[tile];   // real albums_ index

                    float x = (float)(rcGrid_.left + gridPadXpx_ + col * tileStepX + (tileStepX - gridArtSize_) / 2);
                    float y = (float)(rcGrid_.top + gridPadYpx_ + row * tileStepY - gridScrollY_);
                    float a = (float)gridArtSize_;

                    bool nowPlaying = isPlaying_ && idx == displayAlbum_;

                    // Hover: neutral grey focus frame (hover is never accent —
                    // accent signals state only). A grey rounded rect slightly
                    // larger than the art reads as a border halo once the art
                    // (drawn above the vector layer) covers its center.
                    if (hoverAlbumIdx_ == idx && !nowPlaying && selectedAlbumIdx_ != idx) {
                        canvas.rect(x - metrics_.space(SP_XS), y - metrics_.space(SP_XS),
                                    a + metrics_.space(12.0f), a + metrics_.space(12.0f),
                                    toColor(CLR_HOVER), UI_CORNER_RADIUS);
                    }
                    // No quality-tier frame here, deliberately. A colour per
                    // tile described nothing worth the noise on a grid that is
                    // already busy with the artwork itself — and it will make
                    // even less sense once one tile stands for a whole set of
                    // quality/edition variants (see TODO.md). Quality is read
                    // in one place now: the per-track mark in the album view.

                    // Now-playing ring: one solid square band hugging the art.
                    // This used to be a three-layer rounded glow (0.20/0.45/1.0
                    // at radii 12/10/8) — the last real exception to "square
                    // throughout" (§1.3). Curves and a soft falloff read as a
                    // different UI's vocabulary next to this one's hard edges,
                    // and the fade bought nothing the solid band doesn't say
                    // outright.
                    //
                    // NOW-PLAYING ONLY — not selection. Selection is the user
                    // saying "show me this"; this band is the app saying "this
                    // is what you are hearing". They were briefly the same
                    // ring at two alphas, and it lied: open any album, press
                    // Escape, and that album wore the playing colour. A state
                    // the user can point at is not a state.
                    //
                    // The four bands are laid out NOT to overlap — horizontals
                    // full width, verticals only the art's own height. Full
                    // height on both would paint each corner twice, and at any
                    // alpha under 1 the second pass composites over the first,
                    // so the corners came out brighter than the edges.
                    if (nowPlaying) {
                        const float d = metrics_.space(3.0f);
                        const Color c = toColor(CLR_ACCENT);
                        canvas.rect(x - d, y - d, a + d * 2, d, c);   // top
                        canvas.rect(x - d, y + a, a + d * 2, d, c);   // bottom
                        canvas.rect(x - d, y,     d,         a, c);   // left
                        canvas.rect(x + a, y,     d,         a, c);   // right
                    }

                    // A REMIX GROUP gets a 2x2 mosaic of its members' covers
                    // instead of the best member's alone. An edition group can
                    // wear one cover honestly — a deluxe is the same record
                    // with more on it — but a remix set is different music by
                    // different hands, so showing only one would misrepresent
                    // what is behind the tile. Albums/EPs/singles keep the
                    // single cover (see drawVariantMosaic).
                    if (!drawVariantMosaic(canvas, idx, x, y, a))
                        drawArtOrPlaceholder(canvas, getGridArtTexture(idx), x, y, a, a);

                    // No title, no artist, no year under the cover. Those
                    // strings are the program's, and a grid of them competes
                    // with the picture. Search still reads the tags. The
                    // now-playing ring above is the one mark that is a state.
                }
            }
            canvas.clearClip();
        }
    } else if (settingsOpen_ && activePanel_ != SettingsPanel::None) {
        // A settings panel (Phase 7) takes over the whole content area,
        // replacing the settings-page row list below until closed.
        drawActivePanel(canvas, rcGrid_);
    } else if (settingsOpen_) {
        // The header is the way out. Exit is only drawn here; a sub-menu
        // replaces this page and its own header says Return.
        panels::drawHeader(canvas, rcGrid_, "Settings", metrics_.scale,
                           metrics_.text.header, rcSettingsExit_, true,
                           hoverSettingsExit_, "Exit", metrics_.text.body);

        auto centeredIn = [&](const std::string& s, const Rect& r, float sz,
                              ColorRef clr) {
            const std::string shown = terminusEllipsize(s, sz, r.w);
            const float w = terminusTextWidth(shown, sz);
            drawTerminusText(canvas, shown, r.x + std::max(0.0f, (r.w - w) * 0.5f),
                             r.y + r.h * 0.5f - sz * 0.5f, sz, toColor(clr));
        };

        bool bp = bitperfectMode_.load();
        // The current mode only. Naming the destination as well ("switch
        // to Reference EQ") is 782px at the 32px body strike, and this row
        // is space(718) wide, so the sentence was cut. "REFERENCE EQ MODE
        // - CLICK TO SWITCH" is the longer of the two and measures 552px,
        // which leaves about 80px of air on each side at that width.
        // CLICK on a pointer, TAP where the finger is the switch.
        const char* how = (host_ && host_->inputIsTouch()) ? "TAP" : "CLICK";
        std::string modeLabel = std::string(bp ? "BITPERFECT MODE - "
                                               : "REFERENCE EQ MODE - ")
                              + how + " TO SWITCH";

        struct SettItem { LayoutRect rc; std::string label; int idx; };
        SettItem items[] = {
            { rcSettingsAddFolder_,  "Add Music Folder",      0 },
            { rcSettingsManage_,     "Manage Music Folders",  1 },
            { rcSettingsAudio_,      "Audio Output Settings", 2 },
            { rcSettingsEq_,         "EQ / AutoEQ Profiles",  3 },
            { rcSettingsInterface_,  "Interface",             4 },
            { rcSettingsThemes_,     "Themes",                5 },
            { rcSettingsBitperfect_, modeLabel,              6 },
        };
        for (auto& item : items) {
            Rect r = toRect(item.rc);
            bool isActiveModeRow = (item.idx == 6 && bp);
            if (hoverSettingsItem_ == item.idx && !isActiveModeRow)
                canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_HOVER), UI_CORNER_RADIUS);
            ColorRef border = isActiveModeRow ? CLR_ACCENT : themeRule();
            float bt = isActiveModeRow ? metrics_.stroke(2.0f) : metrics_.stroke(1.0f);
            canvas.rect(r.x, r.y, r.w, bt, toColor(border));
            canvas.rect(r.x, r.y + r.h - bt, r.w, bt, toColor(border));
            canvas.rect(r.x, r.y, bt, r.h, toColor(border));
            canvas.rect(r.x + r.w - bt, r.y, bt, r.h, toColor(border));
            ColorRef textClr = (item.idx == 3 && bp) ? CLR_TEXT_DIM
                             : isActiveModeRow ? CLR_ACCENT : CLR_TEXT_PRIMARY;
            centeredIn(item.label, r, metrics_.text.body, textClr);
        }
    }

    // ── Album view (full page — replaces the grid while open) ───────────
    // Two territories, never both on screen: album world (pinned cover +
    // name, scrolling tracks / other versions) and artist world (ABOUT /
    // photo / bio), reached by one more snap past the last album-world row.
    if (!settingsOpen_ && overlay_ == ContentOverlay::None && trackPanelOpen_)
        drawAlbumView(canvas);

    // ── Full-page scenes (see ContentOverlay) ────────────────────────────
    // Drawn INSTEAD of the grid / album view / playlists, never over them.
    // That is not a preference: this renderer emits background images, then
    // the vector layer, then foreground images, then glyphs — so a backdrop
    // rect laid over the grid would also cover an image drawn after it, and
    // text drawn earlier would still show through. Replacing the content
    // sidesteps the whole ordering problem, and is the same "hide it, don't
    // float over it" rule bar A's search and AutoEQ list already follow.
    if (!settingsOpen_ && overlay_ != ContentOverlay::None) {
        // AlbumArt never reaches here — it took the whole window and returned
        // long before bar A. This branch is the signal chain's, which IS a
        // content-area scene on purpose: it is read WHILE something plays, so
        // the transport has to stay under the listener's hands.
        if (overlay_ == ContentOverlay::SignalChain)
            drawSignalChain(canvas, rcGrid_);
        else if (overlay_ == ContentOverlay::EqSwitcher)
            drawEqSwitcher(canvas, rcGrid_);
    }

    // ── Bar B: the transport ─────────────────────────────────────────────
    // Hidden for the same reason bar A is: the main Settings session has
    // collapsed both rails. Drawing this block against an empty transport
    // rect paints the buttons at the origin.
    if (!settingsImmersive()) {
        Rect t = toRect(rcTransport_);

        // ── One authoring frame, two orientations ───────────────────────────
        //
        // Bar B is LAID OUT once, for a WIDE bar. In the horizontal layout the
        // bar is tall instead, and the -90 degree turn about its own centre —
        // the same counter-clockwise turn that maps the whole vertical layout
        // onto the horizontal one — is what puts each thing back where the
        // layout meant it. `authored()` converts a real screen rect into those
        // wide-bar coordinates; in the vertical layout it is the identity.
        //
        // NOTHING IN THIS BAR IS DRAWN ROTATED ANY MORE. The rotation is now
        // only a coordinate system for PLACEMENT, and every glyph comes out
        // upright. That follows the frame's own rule rather than abandoning
        // it: text is turned when its LENGTH runs along the bar, which is why
        // bar A's initials never were. What used to be long here — the
        // now-playing title — is gone (see the ordinal below), and what
        // remains is a track number, a five-character state tag and a clock.
        //
        // The ARTWORK and the three BUTTONS were always outside the rotation.
        // Canvas::image() does not honour setRotation() at all (canvas.hh:124)
        // — and the buttons must not rotate even though rect() would: a Prev
        // triangle turned on its side points up, which is a different
        // instruction.
        const bool barBVert = (curOrientation_ == UiOrientation::Vertical);
        const float bpx = t.x + t.w * 0.5f, bpy = t.y + t.h * 0.5f;
        auto authored = [&](const LayoutRect& r) -> Rect {
            if (barBVert) return toRect(r);
            const float ax0 = bpx - ((float)r.bottom - bpy);
            const float ax1 = bpx - ((float)r.top    - bpy);
            const float ay0 = bpy + ((float)r.left   - bpx);
            const float ay1 = bpy + ((float)r.right  - bpx);
            return { ax0, ay0, ax1 - ax0, ay1 - ay0 };
        };
        canvas.rect(t.x, t.y, t.w, t.h, toColor(CLR_BG_TRANSPORT));
        // The hairline goes on the bar's INNER edge, the one facing the
        // content: the top in Vertical, the left in Horizontal.
        const float bHair = metrics_.stroke(1.0f);
        if (barBVert) canvas.rect(t.x, t.y, t.w, bHair, toColor(themeRule()));
        else          canvas.rect(t.x, t.y, bHair, t.h, toColor(themeRule()));

        Rect artR = toRect(rcTransportArt_);
        drawArtOrPlaceholder(canvas, transportArtTex_, artR.x, artR.y, artR.w, artR.h);

        const Rect infoR = authored(rcTransportInfo_);

        // ── What is playing: the track's ORDINAL, drawn upright ───────────
        // The title and artist used to live here and no longer do. At a bar
        // thickness of space(130) the name never fitted, and in the
        // horizontal layout it came out rotated on its side down the whole
        // bar. It was also the one thing here that repeats: the THUMBNAIL
        // says which record is playing and does not change when the listener
        // browses elsewhere, so what is genuinely missing is which track of
        // it. The name has not been dropped — touching the thumbnail opens it
        // full size with the title and artist under it.
        //
        // Upright in BOTH orientations, which follows the frame's own rule
        // rather than breaking it: text is rotated when its LENGTH runs along
        // the bar (the now-playing title once did, the AutoEQ profile name
        // still does). A one-to-four character ordinal is the same case as
        // bar A's initials, which have never rotated either.
        //
        // Authored coordinates place it; the DRAW is unrotated. mapPoint()
        // inverts the turn for a single point, so the anchor lands exactly
        // where the wide-bar layout put it.
        auto mapPoint = [&](float ax, float ay) -> std::pair<float, float> {
            if (barBVert) return { ax, ay };
            return { bpx + (ay - bpy), bpy - (ax - bpx) };
        };
        {
            // WHAT kind of record, and only then WHICH track of it. A "1" on a
            // single is a number that was never in doubt — every single has
            // one track, so the digit carries no information at all, while the
            // word does: a one-track release can equally be a single, a remix
            // or a live recording, and nothing else on this bar says which.
            //
            // So the type is always shown, and the number joins it only when
            // there IS more than one track to be at. Same rule as the disc
            // prefix below, one level up.
            const TransportOrdinal to = transportOrdinal(currentAlbum_, currentTrack_);
            const char* type      = to.type;
            const char* typeShort = to.typeShort;
            const std::string& ord = to.ord;

            const float typeSz = metrics_.text.caption;

            // ── The budget, on whichever axis is actually constrained ────────
            //
            // BOTH orientations are constrained; this used to believe only one
            // was. Upright text runs ACROSS the bar in the horizontal layout,
            // so its room is the bar's thickness. In the vertical layout it
            // runs ALONG the bar — where the room is not the window's width
            // but THIS LABEL'S CELL, which ends where the transport buttons
            // begin. Reading that as "unconstrained" (hardCap 0) is what let
            // "ALBUM  ·  D1 · 1" — 154 units of text into an 86-unit cell on a
            // 720px phone — run out under the Prev button.
            //
            // The cell, not a constant, so it answers any width: the same
            // vertical layout on a 1920 desktop gives this cell 686 units and
            // the full label simply fits.
            const float sidePad   = metrics_.space(SP_MD);
            const float thickness = barBVert ? t.h : t.w;

            // ── The mass-to-label gap, measured from INK ─────────────────────
            //
            // Both ends of the bar author this gap as one tPad to the CELL, and
            // that was believed to make them symmetric. It does not, because
            // the two masses are not the same kind of thing: the artwork FILLS
            // its 92-unit cell, and the clock is text CENTRED in a cell of the
            // same width, carrying its centring slack inside its own box. So
            // the DSP tag stood ~47 units from the clock's ink while the type
            // label stood 20 from the artwork's edge — measured on a 720px
            // phone, and plainly lopsided once seen.
            //
            // Equalised by giving the left label the same optical gap the right
            // one already has: one tPad, plus the slack the clock's cell holds.
            // Derived, not the number 47, so it stays true at any scale.
            //
            // The reference string is a canonical "0:00" rather than the LIVE
            // clock, deliberately: the clock is mono, so 0:00 and 9:59 measure
            // the same, but a track crossing ten minutes would otherwise shift
            // this label sideways. A gap that twitches as the seconds run would
            // be a worse fault than the one being fixed.
            // CENTRED in its cell, and the cell IS the span from the artwork
            // to the buttons (see recalcLayout). Anchoring it hard against the
            // artwork is what made its two gaps unequal to each other: the
            // mass gap was authored and the button gap was whatever remained,
            // so a longer word ate the clearance in front of the Prev button.
            // Centred, the pair moves together and the buttons keep their room
            // whatever the label says. The DSP tag at the far end is centred
            // in its mirror-image cell for the same reason.
            //
            // The cap RESERVES that clearance rather than spending it. Capping
            // at the cell's full width let the ladder climb back up to a rung
            // that filled the span end to end — measured at 12 units of air on
            // either side, which is worse than the overrun this started as.
            // A label may take the span less one SP_LG at each end; centred,
            // it then sits at least that far from both the artwork and the
            // buttons, and further when the text is short.
            const float minClear = metrics_.space(SP_LG);
            const float hardCap  = barBVert
                ? std::max(0.0f, infoR.w - minClear * 2.0f)
                : (thickness - sidePad * 2.0f);

            // ── The ladder ───────────────────────────────────────────────────
            //
            // Rungs widest-first; the drawn form is the widest that FITS,
            // measured — the same rule the DSP tag at the other end follows for
            // its own short form, and the reason neither answers to
            // orientation.
            //
            // What it gives up, and in what order, is the decision here: the
            // separators close up first (they cost nothing), then the release
            // TYPE goes, and the track number is what survives. The thumbnail
            // beside this label already says which record is playing; what it
            // cannot say is which track of it. A bare "1" on a single would be
            // the opposite case — a digit that was never in doubt — which is
            // why an ordinal-less record never reaches the lower rungs: its
            // ladder is just the type word, long form then short.
            //
            // The full form is untouched at any width where it already fits.
            const bool hasOrd = !ord.empty();
            std::vector<std::string> rungs;
            if (!type) {
                rungs.push_back("\xE2\x80\x94");        // nothing playing
            } else if (!hasOrd) {
                rungs.push_back(type);
                if (typeShort && typeShort != type) rungs.push_back(typeShort);
            } else {
                const std::string& tight = to.ordTight.empty() ? ord : to.ordTight;
                rungs.push_back(std::string(type) + "  \xC2\xB7  " + ord);
                if (typeShort && typeShort != type)
                    rungs.push_back(std::string(typeShort) + "  \xC2\xB7  " + ord);
                rungs.push_back(std::string(type) + " \xC2\xB7 " + tight);
                if (typeShort && typeShort != type)
                    rungs.push_back(std::string(typeShort) + " \xC2\xB7 " + tight);
                rungs.push_back(ord);
                rungs.push_back(tight);
                if (!to.num.empty()) rungs.push_back(to.num);
            }

            // The last rung is the floor: when even it overruns there is
            // nothing left to give up, and a number cut in half would be worse
            // than one that is merely tight.
            const std::string* pick = &rungs.back();
            for (const std::string& r : rungs) {
                if (hardCap <= 0.0f ||
                    canvas.textWidthStyled(r, typeSz, FontStyle::Math) <= hardCap) {
                    pick = &r;
                    break;
                }
            }
            const std::string& oneLine = *pick;
            const float cellW = canvas.textWidthStyled(oneLine, typeSz, FontStyle::Math);

            // Anchored beside the artwork it qualifies — the near end of its
            // cell, not the middle of it. That is what mirrors the DSP tag,
            // which sits against the clock at its own end.
            auto [sx, sy] = mapPoint(infoR.x + infoR.w * 0.5f,
                                     infoR.y + infoR.h * 0.5f);
            canvas.textStyled(oneLine, sx - cellW * 0.5f, sy - typeSz * 0.5f, typeSz,
                              toColor(hasOrd ? CLR_TEXT_SECONDARY : CLR_TEXT_DIM),
                              FontStyle::Math);
        }

        // Three buttons only — prev / play-stop / next, same combined
        // play-stop toggle. No pause: this user only ever
        // stops or starts from zero. The center control is the state, so
        // it wears the accent in both poses — green on Matrix, the cover's
        // own mark in Dynamic. Prev and next are travel, and they stay the
        // ink. Drawn UNROTATED at their real rects: recalcLayout() already
        // placed them along the bar's long axis, and a rotated Prev
        // triangle would point up rather than back.
        struct BtnDef { LayoutRect rc; int idx; UiIcon icon; ColorRef clr; };
        BtnDef buttons[] = {
            { rcBtnPrev_, 0, UiIcon::Prev, CLR_TEXT_PRIMARY },
            { rcBtnPlay_, 1, isPlaying_ ? UiIcon::Stop : UiIcon::Play, CLR_ACCENT },
            { rcBtnNext_, 2, UiIcon::Next, CLR_TEXT_PRIMARY },
        };
        for (auto& b : buttons) {
            if (hoverTransportBtn_ == b.idx) {
                Rect r = toRect(b.rc);
                canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_HOVER), UI_CORNER_RADIUS);
            }
            drawUiIcon(canvas, b.rc, b.icon, toColor(b.clr));
        }

        // ── Far end: the DSP state, then the clock, stacked and upright ──
        // Three short lines rather than one long one, and not for style: at a
        // bar thickness of space(130) the upright budget is 130 - 2*SP_MD =
        // 92 units, which "2:34 / 3:14" does not fit and "2:34" does. The
        // stack is what the measurement allows. It is used in BOTH
        // orientations so the frame stays one layout instead of two.
        {
            // Reflects what the chain ACHIEVED (bpState_, set in onPlay), not
            // what the toggle requested — claiming BITPERFECT while silently
            // truncating would be exactly the dishonesty this badge exists to
            // prevent. Before playback starts bpState_ is Off, so fall back to
            // the toggle for the idle label.
            const DspBadge badge = dspBadge();
            const char* dsp      = badge.full;       // full form
            const char* dspShort = badge.shortForm;  // when 92 units will not take it
            ColorRef    dspClr   = badge.color;

            // BOTH axes are constrained, and believing otherwise cost this
            // label the same bug the type label at the far end had. Upright
            // text runs ACROSS the bar in the horizontal layout, so its room is
            // the bar's thickness — 130 - 2*SP_MD = 92 units, which
            // "NOT BITPERFECT" overruns and "ALTERED" does not. In the vertical
            // layout the same text runs ALONG the bar, and the room there is
            // not the window's width but THIS TAG'S CELL (rcDspBadge_), which
            // is 85 units on a 720px phone — so "NOT BITPERFECT" overran there
            // too and ran out under the Next button, exactly as the type label
            // did under Prev. The short form still answers a MEASURED overrun
            // and never an orientation; what changed is that the measurement
            // is now taken on both.
            const float sidePad = metrics_.space(SP_MD);
            const float capSz   = metrics_.text.caption;
            const float secSz   = metrics_.text.secondary;
            // The bar's THICKNESS, which is its width when it stands on the
            // right and its height when it lies along the bottom. Taking t.w
            // unconditionally is how the cluster first came out a full window
            // wide in the vertical layout and landed on top of the buttons.
            const float thickness = barBVert ? t.h : t.w;
            // Same reserve as the type label at the other end (see there): the
            // cell is the whole span to the clock, and the tag may take it
            // less one SP_LG at each end so the Next button keeps its room.
            const float hardCap = barBVert
                ? std::max(0.0f, authored(rcDspBadge_).w - metrics_.space(SP_LG) * 2.0f)
                : (thickness - sidePad * 2.0f);
            const bool  fitsFull = hardCap <= 0.0f ||
                canvas.textWidthStyled(dsp, capSz, FontStyle::Math) <= hardCap;
            const char* tag = fitsFull ? dsp : dspShort;

            char elapsedBuf[32], totalBuf[32];
            snprintf(elapsedBuf, sizeof(elapsedBuf), "%d:%02d",
                     seekPosMs_ / 60000, (seekPosMs_ % 60000) / 1000);
            snprintf(totalBuf, sizeof(totalBuf), "%d:%02d",
                     seekTotalMs_ / 60000, (seekTotalMs_ % 60000) / 1000);

            const float lineGap = metrics_.space(SP_XS);

            // ── The clock: the artwork's mirror, at the far end ───────────
            // Two rows, centred in a cell the artwork's own size and the same
            // distance from its end of the bar. That pairing is the whole
            // balance: a square of 92 on one side, two rows of type on the
            // other, each with its label facing the centre.
            {
                const Rect cR = authored(rcTransportClock_);
                const float blockH = secSz + lineGap + capSz;
                // A real float, not a structured binding: the lambda below
                // captures the x, and capturing a binding is C++20.
                const auto clock = mapPoint(cR.x + cR.w * 0.5f, cR.y + cR.h * 0.5f);
                const float cx = clock.first;
                const float cy = clock.second;
                float ly = cy - blockH * 0.5f;
                auto line = [&](const char* str, float sz, ColorRef clr) {
                    float w = canvas.textWidthStyled(str, sz, FontStyle::Math);
                    canvas.textStyled(str, cx - w * 0.5f, ly, sz, toColor(clr),
                                      FontStyle::Math);
                    ly += sz + lineGap;
                };
                line(elapsedBuf, secSz, CLR_TEXT_SECONDARY);
                line(totalBuf,   capSz, CLR_TEXT_DIM);
            }

            // ── The DSP tag: the type label's mirror, and the button ──────
            // Against the clock at its own end, one line, on the bar's centre
            // line. It used to sit on top of the clock as one three-line
            // column hugging the far edge, which left the whole span between
            // the Next button and that column empty — the bar read heavy on
            // one side. rcDspBadge_ is now geometry (see recalcLayout) and
            // covers the tag alone, so the clock is no longer a button.
            {
                const Rect bR = authored(rcDspBadge_);
                const float w = canvas.textWidthStyled(tag, capSz, FontStyle::Math);
                // CENTRED in its cell, which runs from the buttons to the
                // clock's ink — the mirror image of the type label's cell, so
                // the two labels sit at mirrored distances from both the
                // buttons and their own masses. It used to hug the clock end,
                // which fixed the gap to the clock and left the gap to the
                // Next button to be whatever remained.
                auto [bx, by] = mapPoint(bR.x + bR.w * 0.5f,
                                         bR.y + bR.h * 0.5f);
                canvas.textStyled(tag, bx - w * 0.5f, by - capSz * 0.5f, capSz,
                                  toColor(hoverDspBadge_ ? CLR_TEXT_PRIMARY : dspClr),
                                  FontStyle::Math);
            }
        }
    }

    // (No on-screen orientation toggle — Alt+L switches Horizontal/Vertical.)

    // ── Audio notice strip (non-modal, both platforms) — see audioNotice_ ──
    if (!audioNotice_.empty()) {
        Rect w = toRect(rcAudioNotice_);
        canvas.rect(w.x, w.y, w.w, w.h, toColor(CLR_WARNING, UI_SELECT_TINT_ALPHA));
        const float hair = metrics_.stroke(1.0f);
        canvas.rect(w.x, w.y, w.w, hair, toColor(CLR_WARNING));                // top hairline
        canvas.rect(w.x, w.y + w.h - hair, w.w, hair, toColor(CLR_WARNING));   // bottom hairline

        float iconSize = w.h - metrics_.space(8.0f);
        float iconX = w.x + metrics_.space(8.0f), iconY = w.y + metrics_.space(4.0f);
        LayoutRect iconRc = { (int)iconX,             (int)iconY,
                              (int)(iconX + iconSize), (int)(iconY + iconSize) };
        drawWarningIcon(canvas, iconRc, toColor(CLR_WARNING));

        float textX = iconRc.right + metrics_.space(8.0f);
        float textY = w.y + w.h * 0.5f - metrics_.text.secondary * 0.5f;
        canvas.text(audioNotice_, textX, textY, metrics_.text.secondary, toColor(CLR_WARNING));
    }

    renderer_->draw(frameCurves_, /*overlay_rotation_deg=*/0, frameImages_, frameImagesFg_, msdfQuads_, frameShapes_);
}

// ── Layout ───────────────────────────────────────────────────────────────────

void PlayerWindow::recalcLayout() {
    // host_->init() (CreateWindowExW on Windows) can synchronously deliver a
    // WM_SIZE before it returns, reaching here via onHostLayoutInvalidated()
    // while renderer_ is still null (it isn't constructed until create()
    // resumes after host_->init() — see player_view.cc's create()). The real
    // layout pass runs once construction actually reaches that point; this
    // one is a spurious pre-construction echo, not a resize to honor.
    if (!renderer_) return;
    int W = (int)renderer_->width(), H = (int)renderer_->height();

    // WHICH TILE IS AT THE TOP-LEFT, read while the members still describe the
    // OLD layout. Restored at the bottom of this function, once the new column
    // count is known.
    //
    // Without it a resize is measured in pixels, and a pixel offset means a
    // different row the moment gridCols_ changes — so widening the window
    // teleported the listener somewhere else in the library. Worse, nothing
    // re-clamped the offset at all: packing the same albums into more columns
    // shrinks gridTotalHeight_, leaving gridScrollY_ past the end, and
    // drawFrame()'s firstRow then started beyond the last tile and emitted
    // NOTHING — a blank content area with no empty-state message either
    // (gridIndices_ is not empty, so that branch is not taken). It looked like
    // the library had vanished until the next scroll re-clamped it.
    //
    // Only the tile-COUNT changing was ever guarded, by resetting to 0 after
    // rebuildGridIndices() (search, section switch, filter, rescan).
    const int anchorTile = gridAnchorTile(gridScrollY_,
                                          gridStepY_,
                                          gridCols_);

    // The usable rectangle, which is the window minus whatever the hardware
    // has already taken (see Host::safeInsets — zero on both desktops). Read
    // BEFORE orientation and metrics on purpose: both are questions about the
    // space the app actually has, and a phone in a landscape fold can lose
    // enough width to a cutout to change the answer.
    const SafeInsets ins = host_->safeInsets();
    const int L = ins.left,      T = ins.top;
    const int R = W - ins.right, B = H - ins.bottom;
    const int safeW = R - L, safeH = B - T;

    // Resolved ONCE per layout pass, so every drawing and hit-testing site in
    // the frame reads the same answer even while a resize is in flight.
    curOrientation_ = orientation_.resolve(safeW, safeH);

    // Type roles + geometry factor, both from the window's SHORT SIDE — see
    // computeUiMetrics()'s comment. Identical to the old `(float)H` for every
    // window wider than tall, which is every window that existed before the
    // vertical layout.
    metrics_ = computeUiMetrics((float)std::min(safeW, safeH), kMinReadableTextSizePx);

    // Every fixed-pixel value below is authored at the 1080 reference height
    // and passed through metrics_.space() — see ui_metrics.hh. Values that used
    // to read `X * us` were re-authored as trunc(X * 1.63389), the old factor at
    // 1080: TRUNCATED, not rounded, because the original code cast with (int).
    // Rounding instead shifts these by a pixel each and compounds to ~8px on the
    // settings rows. Values consumed as floats keep their fraction; values that
    // were bare kept their number.
    // ── The frame: two symmetric bars, the content centred between them ──────
    //
    // ONE thickness for both, and it is the transport bar's own — the value
    // this app has always drawn its now-playing strip at. Bar A (navigation)
    // and bar B (transport) face each other across the content area, and the
    // horizontal layout is the vertical one rotated 90 degrees
    // counter-clockwise: bar A goes top -> left, bar B goes bottom -> right.
    //
    // The old sidebar was space(277), 2.1x this. Nothing that lived in it
    // survives at 130 with text, which is why bar A is a rail of letters.
    const int barThickness = (int)metrics_.space(130.0f);

    // The frame is laid out inside the SAFE rectangle (L/T/R/B above), not the
    // window. On both desktops those are the same thing — safeInsets() is zero
    // and this reads exactly as it did. On a phone the difference is the camera
    // cutout, which is a hole in the glass and cannot be drawn under at any
    // brightness. Everything else in the app derives from these three rects, so
    // this is the only place that has to know.
    //
    // The main Settings session drops both rails and gives the page the whole
    // safe rect, in either orientation. Empty rail rects fail every hit test,
    // which is what keeps a letter from being a way out.
    if (settingsImmersive()) {
        rcBarA_ = {};
        rcBarB_ = {};
        rcGrid_ = { L, T, R, B };
    } else if (curOrientation_ == UiOrientation::Vertical) {
        rcBarA_ = { L, T, R, T + barThickness };
        rcBarB_ = { L, B - barThickness, R, B };
        rcGrid_ = { L, T + barThickness, R, B - barThickness };
    } else {
        rcBarA_ = { L, T, L + barThickness, B };
        rcBarB_ = { R - barThickness, T, R, B };
        rcGrid_ = { L + barThickness, T, R - barThickness, B };
    }
    // Kept as the names the rest of the file already reads. rcSidebar_ IS
    // bar A and rcTransport_ IS bar B — one rectangle each, not a second copy.
    rcSidebar_   = rcBarA_;
    rcTransport_ = rcBarB_;

    // Where everything inside bar A goes. Pure arithmetic, and deliberately
    // not inlined here: see rail_layout.hh, and rail_layout_test, which pins
    // every anchor in all eight states without needing a window.
    if (settingsImmersive()) {
        rail_ = {};
        rcNavAlbum_ = rcNavEp_ = rcNavSingle_ = rcNavCompilation_ = {};
        rcNavLive_ = rcNavRemix_ = rcNavPlaylists_ = rcNavSettings_ = {};
        rcSearch_ = {};
    } else {
        RailInput ri;
        ri.bar         = rcBarA_;
        ri.orient      = curOrientation_;
        ri.bitPerfect  = bitperfectMode_.load();
        ri.searchOpen  = searchOpen_;
        ri.cell        = barThickness;              // square by default
        ri.eqBoxExtent = (int)metrics_.space(300.0f);
        ri.pad         = (int)metrics_.space(10.0f);
        ri.gap         = (int)metrics_.space(16.0f);
        rail_ = computeRailLayout(ri);

        // The existing hit-testing and drawing read these rects by name, so the
        // rail feeds them rather than replacing them — one source of geometry.
        rcNavAlbum_       = rail_.letters[kRailAlbums];
        rcNavEp_          = rail_.letters[kRailEps];
        rcNavSingle_      = rail_.letters[kRailSingles];
        rcNavCompilation_ = rail_.letters[kRailCompilations];
        rcNavLive_        = rail_.letters[kRailLive];
        rcNavRemix_       = rail_.letters[kRailRemixes];
        rcNavPlaylists_   = rail_.letters[kRailPlaylists];
        rcNavSettings_    = rail_.settings;
        rcSearch_         = rail_.search;
    }
    // "MATRIX PLAYER" has no home in a 130px rail and is gone: the brand was
    // a sidebar header, and there is no sidebar. Kept empty rather than
    // deleted so nothing that still reads it draws at a stale position.
    rcBrand_          = {};
    rcTrackPanel_ = trackPanelOpen_ ? rcGrid_ : LayoutRect{ 0, 0, 0, 0 };

    // The search strip eats into the GRID only, and only when it has something
    // to say: the chips currently applied, and — while the box has focus — the
    // suggestions on offer. It is deliberately not part of rcTrackPanel_/the
    // settings page: those are full pages the listener opened on purpose.
    // Taking it off rcGrid_ here — after rcTrackPanel_ is assigned — means the
    // draw loop, gridHitTest() and the scroll extent all pick the new top edge
    // up on their own.
    //
    // It RESERVES space rather than floating over the grid, and that is not a
    // stylistic choice: the renderer draws every rect (frameCurves_) before
    // every glyph (msdfQuads_), so a panel painted last still comes out UNDER
    // any text painted earlier. An overlay dropdown here renders as the
    // sidebar's nav labels showing straight through it — seen, not guessed.
    rcChips_ = { 0, 0, 0, 0 };
    // ...and not while a full-page SCENE owns the content area either. The
    // chip strip belongs to the grid it filters; carving its height off
    // rcGrid_.top while the signal chain or the artwork is up stole 58-104 px
    // from a page that has nothing to do with the search, and did it invisibly
    // -- the strip is not drawn there, so the space simply went missing.
    if (!settingsOpen_ && !trackPanelOpen_ && overlay_ == ContentOverlay::None) {
        int rowH = (int)metrics_.space(46.0f);
        int rows = (searchChips_.empty() ? 0 : 1)
                 + ((searchFocused_ && !searchSuggest_.empty()) ? 1 : 0);
        if (rows > 0) {
            int chipsH = rowH * rows + (int)metrics_.space(12.0f);
            rcChips_ = { rcGrid_.left, rcGrid_.top, rcGrid_.right, rcGrid_.top + chipsH };
            rcGrid_.top += chipsH;
        }
    }

    // Grid columns — a target tile pitch rather than a fixed column count.
    // The album grid's pitch is the larger one: the cover is the whole tile,
    // and a denser grid spent the difference on titles the program wrote.
    // Playlists keep the older pitch because their tiles still carry a name.
    static constexpr int kPlaylistTilePitch = 250;
    static constexpr int kAlbumTilePitch    = 400;
    static constexpr int kMinGridArtSize  = 80;   // legible floor; drop a column instead of going below it
    static constexpr int kGridArtMargin   = 30;   // gap reserved around the art within its cell

    // These were bare literals (never scaled), so they keep their numbers
    // and merely gain space() — a no-op at the reference height, and it
    // makes tile density track the window on a taller display.
    const bool playlists = navSection_ == NavSection::Playlists;
    const int tilePitch  = (int)metrics_.space(playlists ? (float)kPlaylistTilePitch
                                                         : (float)kAlbumTilePitch);
    const int minArtSize = (int)metrics_.space((float)kMinGridArtSize);
    const int artMargin  = (int)metrics_.space((float)kGridArtMargin);

    gridPadXpx_ = (int)metrics_.space((float)gridPadX_);

    // Playlists still reserve a name block. The album grid reserves only the
    // same air the columns already leave beside a cover, so the art can take
    // the row. See gridRowGap_'s comment in the header.
    if (playlists) {
        gridRowGap_ = (int)(titleArtistAdvance(metrics_.text.body) * 2.0f
                            + metrics_.text.secondary * 1.35f + metrics_.space(29.41f));
    } else {
        gridRowGap_ = artMargin;
    }

    // -- The grid's shape: the nearest column count, and whole rows ---------
    //
    // See grid_layout.hh for the two defects this replaces. In short: the
    // column count used to be FLOORED, which turned a 720 px portrait screen
    // into 2 columns and 6 tiles while the same area sideways held 10; and
    // rows were stacked at a fixed height until the viewport ran out, so the
    // last row on screen was a fraction whose artist and year were cut off.
    // Now whole rows fill the height exactly, and the art is sized to fit
    // both its column and its row. The side pad applies top and bottom too,
    // so the air around the grid is one number on all four edges.
    const int usableW = rcGrid_.right - rcGrid_.left - gridPadXpx_ * 2;
    const int usableH = rcGrid_.bottom - rcGrid_.top - gridPadXpx_ * 2;
    const grid::Shape shape = grid::computeShape(usableW, usableH, tilePitch,
                                                 artMargin, gridRowGap_, minArtSize);
    gridCols_ = shape.cols;
    if (shape.art != gridArtSize_) {
        // Tile size changed (resize, monitor change, panel open/close) -- cached
        // art was decoded for the old size, so it must reload at the new one.
        gridArtSize_ = shape.art;
        clearGridArtTexCache();
    }
    gridTileSize_ = gridArtSize_ + artMargin;
    gridStepX_    = shape.cellW;
    gridStepY_    = shape.pitch;
    gridRows_     = shape.rows;
    // The first row's art top. It used to be gridTopPad() -- the side pad plus
    // half the cell's horizontal slack -- and is now the side pad plus the
    // centring offset inside a stretched row, which plays the same part.
    gridPadYpx_   = gridPadXpx_ + shape.artOffsetY;

    // Track rows likewise scale with their text.
    trackRowHeight_ = (int)metrics_.space(SP_XL);

    // Tile count is whichever section is showing — the Playlists section draws
    // its three tiles on this same geometry, so the scroll extent has to come
    // from the same place or the wheel would clamp against the album grid's.
    int tileCount = (navSection_ == NavSection::Playlists)
                        ? 3 : (int)gridIndices_.size();
    int albumRows = (tileCount + gridCols_ - 1) / gridCols_;
    // The scroll extent in WHOLE rows. snapScroll() caps an offset at
    // maxRow pitches, so this makes that cap a row boundary like every other
    // stop. It was not before -- the old extent added the top pad once more,
    // so the last legal offset landed a few pixels past a boundary and the
    // final screen of any library began with a cut row.
    const int maxRow = std::max(0, albumRows - gridRows_);
    gridTotalHeight_ = maxRow * gridStepY_ + (rcGrid_.bottom - rcGrid_.top);

    // An empty bar still produces positive-area button rects near the origin:
    // barB() adds its offsets to rcBarB_'s edges, and a click would land on a
    // control nobody can see. The warning strip does not belong to the bar, so
    // it is laid out in both branches.
    if (settingsImmersive()) {
        rcTransportArt_ = {};
        rcTransportInfo_ = {};
        rcTransportClock_ = {};
        rcBtnPrev_ = {};
        rcBtnPlay_ = {};
        rcBtnNext_ = {};
        rcDspBadge_ = {};
        int warnH = (int)metrics_.space(45.0f);
        rcAudioNotice_ = { rcGrid_.left, rcGrid_.bottom - warnH,
                           rcGrid_.right, rcGrid_.bottom };
    } else {
    // ── Bar B (the transport), in whichever orientation ─────────────────────
    //
    // Laid out along the bar's own long axis and mapped at the end, the same
    // one-layout-and-a-rotation rule bar A follows. The axis runs from the
    // ART end outward, and `cross` is measured from the bar's INNER edge (the
    // one facing the content), so the rotation carries the insets too:
    //
    //   Vertical (bottom bar): along = left -> right, cross = top -> bottom
    //   Horizontal (right bar): along = bottom -> top, cross = left -> right
    const bool barBVertical = (curOrientation_ == UiOrientation::Vertical);
    const int  barBLong = barBVertical ? (rcBarB_.right - rcBarB_.left)
                                       : (rcBarB_.bottom - rcBarB_.top);
    auto barB = [&](int a0, int a1, int c0, int c1) -> LayoutRect {
        if (barBVertical)
            return { rcBarB_.left + a0, rcBarB_.top + c0,
                     rcBarB_.left + a1, rcBarB_.top + c1 };
        return { rcBarB_.left + c0, rcBarB_.bottom - a1,
                 rcBarB_.left + c1, rcBarB_.bottom - a0 };
    };

    int tPad = (int)metrics_.space(SP_MD);
    int artSide = barThickness - 2 * tPad;

    // The artwork is the one thing that must NOT rotate, and cannot: Canvas
    // honours setRotation() for text but not for image() (canvas.hh). It is
    // square, so it does not need to — same thumbnail, both orientations.
    rcTransportArt_ = barB(tPad, tPad + artSide, tPad, tPad + artSide);

    // Bitperfect-mismatch warning strip: an overlay along the bar's inner
    // edge. Doesn't reserve/shrink grid space — this is a rare, transient
    // event, not worth a permanent layout dependency.
    //
    // ALWAYS a wide, short strip along the bottom of the content area, in both
    // orientations — and that is not a preference, it is what the drawing code
    // has always assumed. drawFrame() sizes the warning icon as `w.h - 8` and
    // then places the text to its right, which is only sane while the rect is
    // wider than it is tall.
    //
    // It used to be orientation-dependent, and the horizontal branch produced
    // a 45-px-WIDE column running the full height of the screen beside bar B.
    // Three symptoms, one cause: the strip appeared down the right-hand edge; a
    // ~700 px warning triangle was drawn because the icon takes its size from
    // the rect's HEIGHT; and the message itself was pushed off the strip
    // entirely by that icon, so the banner rendered with no text in it at all.
    //
    // Identical to the old VERTICAL branch, by construction rather than by
    // coincidence: in the vertical layout rcGrid_.bottom IS rcBarB_.top, and
    // rcGrid_'s side edges ARE bar B's. In the horizontal layout the same
    // expression spans from bar A's inner edge to bar B's, which is the strip
    // that has room for a sentence.
    int warnH = (int)metrics_.space(45.0f);
    rcAudioNotice_ = { rcGrid_.left, rcGrid_.bottom - warnH,
                       rcGrid_.right, rcGrid_.bottom };

    // Centre buttons: the app's primary interactive elements. Three of them,
    // prev / play-stop / next (no pause, no separate stop), centred on the
    // long axis and on the thickness.
    int btnSize   = (int)metrics_.space(71.0f);
    int btnGap    = (int)metrics_.space(SP_MD);
    int totalBtnL = btnSize * 3 + btnGap * 2;

    // ── The fulcrum sits at the centre of what you can SEE ───────────────
    //
    // Not at barBLong/2, which is where it used to sit and which is the centre
    // of the empty bar rather than of the composition standing in it. The two
    // masses do not reach equally far in: the artwork FILLS its 92-unit cell
    // and its ink ends one pad from the left, while the clock is text CENTRED
    // in a cell of the same width, so its ink stops ~26 units short of its own
    // cell edge. Centring the buttons geometrically therefore left 136 units
    // of room on the left and 161 on the right — and with four gaps to place
    // in unequal rooms, equalising the two MASS gaps could only be paid for by
    // unbalancing the two BUTTON gaps (measured on a 720px phone: 47/34/58/47).
    //
    // So the group is centred between the artwork's ink and the clock's ink
    // instead. Both spans then come out the same length, each label centres in
    // its own span, and the mirrored pairs are equal by construction rather
    // than by arithmetic that has to be redone whenever a word changes length.
    //
    // Measured against a canonical "0:00" and not the live clock: the clock is
    // mono, so 0:00 and 9:59 are the same width, but a track crossing ten
    // minutes would otherwise move the transport buttons under the listener's
    // thumb. Buttons that migrate while the seconds run would be a far worse
    // fault than the asymmetry this fixes.
    // The clock's slack, measured through a scratch Canvas rather than by
    // re-deriving the font's advances here: textWidthStyled is the ONE
    // implementation of "how wide is this string", and a second copy of that
    // walk living in the layout is exactly how two font metrics drift apart.
    // The Canvas writes nothing (measuring never touches its output vector),
    // so a throwaway one costs a vector that stays empty. Layout runs on
    // resize, not per frame.
    float clockSlack = 0.0f;
    if (msdfFont_.valid()) {
        std::vector<float> scratch;
        Canvas measure(scratch, 1, 1, &uiFont_, 0.0f, 0.0f, 0.0f, 0.0f);
        measure.useMsdf(&msdfFont_, nullptr);
        const float refW = measure.textWidthStyled("0:00", metrics_.text.secondary,
                                                   FontStyle::Math);
        clockSlack = std::max(0.0f, ((float)artSide - refW) * 0.5f);
    }
    const int artInkEnd   = tPad + artSide;
    const int clockCellA0 = barBLong - tPad - artSide;
    const int clockInkA0  = clockCellA0 + (int)(clockSlack + 0.5f);
    // Clamped so a window too narrow to hold the composition still produces a
    // sane layout instead of buttons walking off their own bar.
    const int btnA0 = std::max(tPad, (artInkEnd + clockInkA0 - totalBtnL) / 2);
    int btnA      = btnA0;
    int btnC      = (barThickness - btnSize) / 2;
    rcBtnPrev_ = barB(btnA, btnA + btnSize, btnC, btnC + btnSize);
    btnA += btnSize + btnGap;
    rcBtnPlay_ = barB(btnA, btnA + btnSize, btnC, btnC + btnSize);
    btnA += btnSize + btnGap;
    rcBtnNext_ = barB(btnA, btnA + btnSize, btnC, btnC + btnSize);

    // ── The bar is a BALANCE, and the play button is its fulcrum ─────────
    //
    // Each half is built the same way — a MASS and a LABEL — and the labels
    // face the centre:
    //
    //   [pad][artwork][gap][TYPE]   <  ▮  >   [MODE][gap][clock][pad]
    //          mass         label              label        mass
    //
    // The artwork (a 92 square) and the clock (two rows) are the two masses;
    // the release type and the DSP state are the two labels. Both ends use
    // the SAME pad and the SAME mass-to-label gap, so the symmetry does not
    // depend on how long any word happens to be.
    //
    // It is ONE composition, not one per orientation: authored() maps it, and
    // in the narrow bar the two halves simply run along the bar's length —
    // artwork above its type, clock below its tag — which is how the cluster
    // already stacked. Bar B is still laid out once, for a wide bar.
    //
    // The cross axis is the bar's own centre line for EVERYTHING here. The
    // info cell used to open with space(26) against a space(19) bottom, which
    // put its centre at 68.5 of a 130 bar instead of 65 — every label centred
    // inside it therefore sat 3.5 units low. That was a leftover from when
    // this cell held a title AND an artist with their own leading, and it is
    // a bug, not a decision. Do not put it back.
    // The label cells run from their mass to the buttons, less one pad. They
    // used to stop space(76) short, which in the NARROW bar left a cell of 28
    // units for a word 60 wide: the text was anchored at the cell's far edge
    // and drawn straight out of it, so the DSP tag rendered a few pixels below
    // its own hit rect and a finger on the word missed the button. Nothing
    // moves on screen by widening it — both labels are anchored at the ends
    // that face their masses — but the rect now contains what it draws.
    // Each label's cell IS the span between its mass and the buttons, and the
    // label is centred in it (see the draw). The cell used to stop one pad
    // short of the buttons and the label was anchored hard against its mass,
    // which is what made the two gaps on one side unequal to each other. A
    // cell that is the whole span, with the text centred, gives the mirrored
    // pair for free — and keeps the rect containing what it draws, which is
    // what the DSP tag needs to stay hit-testable.
    const int infoA0 = artInkEnd;
    const int infoA1 = btnA0;
    rcTransportInfo_ = barB(infoA0, infoA1, tPad, barThickness - tPad);

    // The clock's cell is exactly the artwork's size, because it is the mirror
    // of the artwork: same span, same distance from its own end of the bar.
    const int clockA1 = barBLong - tPad;
    const int clockA0 = clockA1 - artSide;
    rcTransportClock_ = barB(clockA0, clockA1, tPad, barThickness - tPad);

    // The DSP tag: the mirror of the type label, and a button. It is computed
    // HERE rather than in the draw (where it used to be) so it is geometry
    // like everything else — and it no longer swallows the clock, which is
    // now a separate cell at the far end.
    // The mirror of the info cell: from the buttons to the clock's INK, with
    // the tag centred in it. Reaching to the ink rather than to the clock's
    // cell edge is what makes this span the same length as the info cell.
    const int modeA1 = clockInkA0;
    const int modeA0 = btnA0 + totalBtnL;
    rcDspBadge_ = barB(modeA0, modeA1, tPad, barThickness - tPad);
    }

    // (The album view has no on-screen close button — Escape closes it.)

    // Settings page items — geometry scales with the same text factor as
    // the panels (fixed 400x50 rows under height-scaled text looked cramped
    // and off-center at 1080p), centered on the content area with a uniform
    // vertical rhythm.
    //
    // Everything here is measured from rcGrid_, never from the window. settTop
    // used to be an absolute window y, which is the same number only while the
    // content area starts at y=0 — true in Horizontal, where bar A is the LEFT
    // column and the content owns the full height, and false everywhere else.
    // In Vertical bar A is the TOP strip, so the content begins space(130) down
    // plus the status-bar inset, and a list anchored at an absolute 147 was
    // drawn over the "Settings" title and up into the rail itself. Reading
    // rcGrid_.top costs nothing on the desktop — it is 0 there, so not one
    // pixel moves — and it is the only version that is right on a phone.
    //
    // The header is the same 91-unit bar drawHeader paints, and the first row
    // starts one pad below it. The main session gives this page the whole safe
    // rect, so that header is the top of the window rather than a title
    // floating under bar A.
    const int settPad = (int)metrics_.space(24.0f);
    int settCx   = (rcGrid_.left + rcGrid_.right) / 2;
    int settTop  = rcGrid_.top + (int)(91.0f * metrics_.scale) + settPad;
    // The rows are a fixed 718 wide at the reference, which is wider than a
    // 720px phone is: clamped to the content area so they keep a margin
    // instead of running edge to edge, or past the edge once a cutout eats in.
    int rowHalfW = std::min((int)metrics_.space(359.0f),
                            std::max(0, (rcGrid_.right - rcGrid_.left) / 2 - settPad));
    int rowH     = (int)metrics_.space(84.0f);
    int rowGap   = (int)metrics_.space(22.0f);
    // Seven rows, and this list has no scroll of its own — onPanelWheel serves
    // the PANELS, and the settings page is not one — so the last row has to be
    // reachable at every height. A phone in Horizontal is ~720 tall and the
    // rhythm authored at 1080 does not fit in it: give up the gap first, then
    // the row height, and each only as far as it actually has to go. At every
    // size where today's rhythm already fits, neither branch is entered.
    {
        const int kSettRows = 7;
        const int avail = std::max(0, rcGrid_.bottom - settPad - settTop);
        if (kSettRows * rowH + (kSettRows - 1) * rowGap > avail) {
            rowGap = std::max(0, (avail - kSettRows * rowH) / (kSettRows - 1));
            if (kSettRows * rowH + (kSettRows - 1) * rowGap > avail)
                rowH = std::max(1, (avail - (kSettRows - 1) * rowGap) / kSettRows);
        }
    }
    int rowStep  = rowH + rowGap;
    auto settRow = [&](int i) -> LayoutRect {
        return { settCx - rowHalfW, settTop + i * rowStep,
                 settCx + rowHalfW, settTop + i * rowStep + rowH };
    };
    rcSettingsAddFolder_  = settRow(0);
    rcSettingsManage_     = settRow(1);
    rcSettingsAudio_      = settRow(2);
    rcSettingsEq_         = settRow(3);
    rcSettingsInterface_  = settRow(4);
    rcSettingsThemes_     = settRow(5);
    rcSettingsBitperfect_ = settRow(6);

    // Put the anchor tile back at the top-left, now that gridCols_ and
    // gridTotalHeight_ are final, and clamp — because the new grid may be
    // shorter than the old one, and an offset past the end draws nothing at
    // all (see the anchor capture at the top of this function).
    //
    // Both numbers are current here: rcGrid_ and gridTotalHeight_ are both
    // assigned above. snapScroll() lands on a whole row, so a shorter grid
    // cannot leave the offset between two steps.
    gridScrollY_ = gridScrollForAnchor(anchorTile,
                                       gridStepY_, gridCols_);
    gridScrollY_ = snapScroll(gridScrollY_, gridTotalHeight_,
                              rcGrid_.bottom - rcGrid_.top, gridStepY_);
}

// ── Orientation, and the window-position hotkeys ─────────────────────────────
// The monitor-fitting/positioning math lives in os/windows_host.cc /
// os/linux_host.cc — see host.hh's class comment for why Linux's versions of
// adaptToCurrentMonitor/snapToEdge are real no-ops (Wayland clients cannot
// query monitor work areas or set their own position).

// Alt+L. Leaves automatic orientation and flips to the other layout; a later
// window resize will NOT take the choice back (see UiOrientationState).
//
// There is no host call here on purpose. Orientation is a layout decision, not
// a window size — which is exactly why it works on Wayland, where the old
// applyUiMode() path could only ask the compositor and wait for a configure.
void PlayerWindow::toggleOrientation() {
    // PlayerWindow caches no window size of its own: recalcLayout() reads it
    // straight off the renderer each pass, and so does this. The null guard
    // matters because a hotkey can arrive before create() constructs it.
    if (!renderer_) return;
    orientation_.toggleManual((int)renderer_->width(), (int)renderer_->height());
    db_.saveSetting("orientation_auto", orientation_.autoEnabled ? "1" : "0");
    db_.saveSetting("orientation_manual",
                    orientation_.manual == UiOrientation::Vertical ? "v" : "h");
    recalcLayout();
    invalidate();
}

void PlayerWindow::adaptToCurrentMonitor() {
    host_->adaptToCurrentMonitor();
}


// ── Art cache (Vulkan textures) ──────────────────────────────────────────────

TextureHandle PlayerWindow::getGridArtTexture(int albumIdx, int sizeClass) {
    const int key = artKey(albumIdx, sizeClass);
    auto it = gridArtTexCache_.find(key);
    if (it != gridArtTexCache_.end()) {
        gridArtLastUse_[key] = ++artUseTick_;
        return it->second;
    }
    if (albumIdx < 0 || albumIdx >= (int)albums_.size()) return kInvalidTexture;

    // Decode at the size it will be DRAWN at. A mosaic quadrant is half the
    // tile's edge, and there is no mip chain to fall back on (see
    // onArtDecoded), so handing back the full-size texture would alias.
    const int target = (sizeClass == ArtHalf) ? std::max(1, gridArtSize_ / 2)
                                              : gridArtSize_;

    // Not cached: queue an async decode (once) and show the placeholder this
    // frame — onArtDecoded() invalidates when the texture is ready.
    if (artDecodePending_.emplace(key, 1).second) {
        ensureArtDecodeThreads();
        {
            std::lock_guard<std::mutex> lk(artDecodeMu_);
            artDecodeQueue_.push_back({key, albums_[albumIdx].artPath,
                                       target, target, ImageFit::kPerAxis,
                                       artCacheGen_.load()});
        }
        artDecodeCv_.notify_one();
    }
    return kInvalidTexture;
}

// Spun up lazily, on the first cover anyone actually asks for, so a session
// that never shows a grid never pays for the threads. Capped at 4: a screenful
// is about six tiles, the work is bounded by memory bandwidth and flash reads
// rather than by cores, and this must leave the decode and gapless threads room
// on a phone whose whole job right now is not stuttering the audio.
void PlayerWindow::ensureArtDecodeThreads() {
    if (!artDecodeThreads_.empty()) return;
    const unsigned hw = std::thread::hardware_concurrency();
    const int n = (int)std::clamp<unsigned>(hw ? hw / 2 : 2u, 2u, 4u);
    artDecodeThreads_.reserve((size_t)n);
    for (int i = 0; i < n; i++)
        artDecodeThreads_.emplace_back([this]{ artDecodeWorker(); });
}

void PlayerWindow::artDecodeWorker() {
    FileByteReader reader;
    for (;;) {
        ArtDecodeJob job;
        {
            std::unique_lock<std::mutex> lk(artDecodeMu_);
            artDecodeCv_.wait(lk, [&]{ return artDecodeQuit_ || !artDecodeQueue_.empty(); });
            if (artDecodeQuit_) return;
            job = std::move(artDecodeQueue_.front());
            artDecodeQueue_.pop_front();
        }
        // Stale job from before a rescan: skip the decode entirely, but still
        // report back so the main thread clears its pending mark.
        ArtDecodeResult res;
        res.key = job.key;
        res.path = job.path;
        res.gen = job.gen;
        if (job.gen == artCacheGen_.load() && !job.path.empty()) {
            std::vector<uint8_t> bytes;
            // Timed because this is the one stage a listener actually waits on:
            // a cover that takes half a second to decode is half a second of
            // black square, and without a number nobody can tell a slow decoder
            // from a slow disk. Read and decode are separated for the same
            // reason — they have different fixes.
            const auto t0 = std::chrono::steady_clock::now();
            const bool ok = reader.read(job.path.c_str(), bytes) && !bytes.empty();
            const auto t1 = std::chrono::steady_clock::now();
            if (ok) {
                DecodedImage img = decodeImageScaled(bytes.data(), bytes.size(),
                                                     job.targetW, job.targetH,
                                                     job.fit);
                const auto t2 = std::chrono::steady_clock::now();
                using ms = std::chrono::duration<double, std::milli>;
                printf("[Art] %s -> %dx%d  read %.0f ms (%.1f MB), decode %.0f ms\n",
                       job.path.c_str(), img.w, img.h,
                       ms(t1 - t0).count(), (double)bytes.size() / (1024.0 * 1024.0),
                       ms(t2 - t1).count());
                fflush(stdout);
                res.rgba = std::move(img.rgba);
                res.w = img.w; res.h = img.h;
            }
        }
        {
            std::lock_guard<std::mutex> lk(artDecodeMu_);
            artDecodeDone_.push_back(std::move(res));
        }
        host_->postAppEvent((int)AppEvent::ArtDecoded);
    }
}

void PlayerWindow::onArtDecoded() {
    std::vector<ArtDecodeResult> done;
    {
        std::lock_guard<std::mutex> lk(artDecodeMu_);
        done.swap(artDecodeDone_);
    }
    bool anyNew = false;
    for (auto& r : done) {
        artDecodePending_.erase(r.key);
        if (r.gen != artCacheGen_.load()) continue;  // rescan invalidated it
        // Artist portraits are not covers. Every other decode feeds the
        // path cache before the key-specific upload, which continues past
        // this point and would otherwise drop the pixels.
        if (r.key != kArtistArtKey && !r.path.empty() && !r.rgba.empty())
            noteCoverColors(r.path, r.rgba.data(), r.w, r.h);
        if (r.key == kArtistArtKey) {
            // The album-view artist photo. Single slot: apply the result only
            // if it is still the photo we WANT — the request may have moved on
            // to another album's artist while this was decoding, and painting
            // A's artist under B would be a stale-texture bug, not a feature.
            // Failed decodes cache kInvalidTexture so an album whose artist
            // has no image (or failed) doesn't re-queue a doomed job every
            // time it is opened — same behaviour the old synchronous path had.
            if (r.path != artistImgRequestPath_ || !renderer_) continue;
            if (artistImgTex_ != kInvalidTexture) renderer_->destroy_texture(artistImgTex_);
            artistImgTex_ = kInvalidTexture;
            if (!r.rgba.empty())
                artistImgTex_ = renderer_->create_texture(r.rgba.data(), (uint32_t)r.w,
                                                          (uint32_t)r.h, /*mips=*/false);
            artistImgCachePath_ = r.path;
            artistImgCachePx_ = r.rgba.empty() ? 0 : r.w;
            anyNew = true;
            continue;
        }
        if (r.key == kOverlayArtKey) {
            // The fullscreen art scene. overlayArtRequestPath_ is what the
            // newest openArtOverlay is waiting for; a result for a scene the
            // listener already left (or a request the drag-eject replaced) is
            // dropped rather than painted over a different picture. Cleared
            // here whether the decode succeeded or not so drawArtOverlay knows
            // a settled "no artwork" from a still-in-flight blank.
            if (r.path != overlayArtRequestPath_ || !renderer_) continue;
            overlayArtRequestPath_.clear();
            // ANY result replaces the previous texture — a new cover's decode,
            // successful or failed, must not leave the scene showing a picture
            // that no longer matches the path it claims to be.
            if (overlayArtTex_ != kInvalidTexture) renderer_->destroy_texture(overlayArtTex_);
            overlayArtTex_ = kInvalidTexture;
            overlayArtTexW_ = overlayArtTexH_ = 0;
            if (!r.rgba.empty()) {
                overlayArtTex_ = renderer_->create_texture(r.rgba.data(), (uint32_t)r.w,
                                                           (uint32_t)r.h, /*mips=*/false);
                // The SIZE, and not only the handle. Without these two the
                // scene could never draw anything: drawArtOverlay() guards on
                // `overlayArtTexW_ > 0 && overlayArtTexH_ > 0` and divides the
                // box by them, so a texture whose dimensions stayed at the zero
                // set three lines above is indistinguishable from no texture at
                // all — and the fullscreen view fell through to its "No
                // artwork" branch every time, on every platform, with a
                // perfectly good picture already uploaded to the GPU.
                //
                // r.w/r.h are the CONTAIN-FIT DRAWN size (decodeImageScaled
                // resamples to exactly that for ImageFit::kContain), which is
                // what the 1:1 blit below needs — not the file's native size.
                overlayArtTexW_ = r.w;
                overlayArtTexH_ = r.h;
            }
            // The KEY is the "resolved" record: set whether or not the decode
            // landed, so drawArtOverlay's per-frame no-op check treats this
            // path+box as done even when there is nothing to show (a file that
            // fails to open must not be re-queued and re-tried every frame).
            overlayArtTexPath_ = r.path;
            anyNew = true;
            continue;
        }
        if (gridArtTexCache_.count(r.key)) continue;  // duplicate job — keep the existing texture
        // Failed decodes cache kInvalidTexture so the tile keeps its
        // placeholder without re-queuing a doomed decode every frame —
        // same behavior the old synchronous path had.
        TextureHandle tex = kInvalidTexture;
        if (!r.rgba.empty())
            // Grid art is decoded to the tile size it's drawn at (≤2x) —
            // skip the mip chain: −33% VRAM per tile, no blit pass.
            tex = renderer_->create_texture(r.rgba.data(), (uint32_t)r.w, (uint32_t)r.h,
                                            /*mips=*/false);
        gridArtTexCache_[r.key] = tex;
        gridArtLastUse_[r.key] = ++artUseTick_;
        anyNew = true;
    }

    // LRU eviction: keep VRAM bounded on libraries with more albums than the
    // cap. Only entries not drawn recently get dropped, so everything visible
    // (stamped this frame via getGridArtTexture) always survives.
    while (gridArtTexCache_.size() > kMaxGridArtTextures) {
        int oldestKey = INT_MIN;
        uint64_t oldestTick = UINT64_MAX;
        for (auto& [key, tex] : gridArtTexCache_) {
            auto u = gridArtLastUse_.find(key);
            uint64_t tick = (u != gridArtLastUse_.end()) ? u->second : 0;
            if (tick < oldestTick) { oldestTick = tick; oldestKey = key; }
        }
        if (oldestKey == INT_MIN) break;
        auto e = gridArtTexCache_.find(oldestKey);
        if (e->second != kInvalidTexture) renderer_->destroy_texture(e->second);
        gridArtTexCache_.erase(e);
        gridArtLastUse_.erase(oldestKey);
    }

    if (anyNew) invalidate();
}

void PlayerWindow::stopArtDecodeThread() {
    {
        std::lock_guard<std::mutex> lk(artDecodeMu_);
        artDecodeQuit_ = true;
    }
    // notify_ALL, not notify_one: every worker is parked on this variable and
    // one wake would leave the rest asleep on a join that never returns.
    artDecodeCv_.notify_all();
    for (std::thread& t : artDecodeThreads_)
        if (t.joinable()) t.join();
    artDecodeThreads_.clear();
}

void PlayerWindow::clearGridArtTexCache() {
    artCacheGen_.fetch_add(1);   // invalidates queued/in-flight decodes
    artDecodePending_.clear();
    for (auto& [idx, tex] : gridArtTexCache_)
        if (tex != kInvalidTexture) renderer_->destroy_texture(tex);
    gridArtTexCache_.clear();
    gridArtLastUse_.clear();
}

void PlayerWindow::loadTrackPanelArtTexture(int albumIdx) {
    if (trackPanelArtTexAlbum_ == albumIdx && trackPanelArtTex_ != kInvalidTexture) return;
    if (renderer_ && trackPanelArtTex_ != kInvalidTexture) { renderer_->destroy_texture(trackPanelArtTex_); }
    trackPanelArtTex_ = kInvalidTexture;
    trackPanelArtTexAlbum_ = albumIdx;
    // Reachable with no Renderer for the same reason the transport thumbnail
    // is: applyTrackMetadata() calls this at a gapless boundary, and on Android
    // a boundary can land while the app is off screen and the surface gone.
    // The album index is remembered either way — it is CPU-side state — so
    // onSurfaceRecreated() can put the picture back.
    if (!renderer_) return;
    if (albumIdx >= 0 && albumIdx < (int)albums_.size()) {
        // Same target-size formula the album view's draw block uses, so the
        // texture always covers what's actually displayed.
        int targetSize = albumViewArtTargetSize();
        if (targetSize <= 0) targetSize = 320;
        FileByteReader reader;
        trackPanelArtTex_ = createTextureFromImageFile(*renderer_, reader,
                                                        albums_[albumIdx].artPath.c_str(),
                                                        targetSize, targetSize,
                                                        nullptr, nullptr, /*mips=*/false);
    }
}

struct AlbumIdentLayout {
    std::string base, mod, badge;
    std::vector<std::string> titleLines, modLines;
    float totalH = 0.f;
};

static AlbumIdentLayout layoutAlbumIdentity(Canvas& canvas, const UiMetrics& metrics,
                                            const Album& album, float textW) {
    AlbumIdentLayout id;
    splitNameModifier(album.displayName, id.base, id.mod);
    wrapText(canvas, id.base, textW, metrics.text.title, FontStyle::Bold, id.titleLines);
    if (!id.mod.empty())
        wrapText(canvas, id.mod, textW, metrics.text.secondary, FontStyle::Italic, id.modLines);
    float h = 0.f;
    h += (float)id.titleLines.size() * titleArtistAdvance(metrics.text.title);
    h += (float)id.modLines.size() * (metrics.text.secondary * 1.35f);
    if (!album.artist.empty())
        h += metrics.text.secondary * 1.35f;
    int maxRate = 0, maxBit = 0;
    for (const auto& t : album.tracks) {
        maxRate = std::max(maxRate, t.sampleRate);
        maxBit  = std::max(maxBit,  t.bitDepth);
    }
    id.badge = formatQualityBadge(maxRate, maxBit);
    if (int yr = facets::albumYear(album)) {
        std::string y0 = std::to_string(yr);
        id.badge = id.badge.empty() ? y0 : y0 + " · " + id.badge;
    }
    if (!id.badge.empty())
        h += metrics.text.caption * 1.8f;
    h += metrics.space(SP_XS);
    id.totalH = h;
    return id;
}

static void drawAlbumIdentityLine(Canvas& canvas, const std::string& s,
                                  float x, float y, float textW, float size,
                                  ColorRef color, FontStyle style, bool center) {
    if (s.empty()) return;
    float drawX = x;
    if (center) {
        const float w = canvas.textWidthStyled(s, size, style);
        drawX = x + std::max(0.0f, (textW - w) * 0.5f);
    }
    canvas.textStyled(s, drawX, y, size, toColor(color), style);
}

static void drawAlbumIdentityText(Canvas& canvas, const UiMetrics& metrics,
                                  const Album& album, const AlbumIdentLayout& id,
                                  float x, float y, float textW, bool center) {
    // Wide layout centers each line on the cover. Portrait flushes them
    // left: the block is a sentence about the sleeve beside it, and a
    // centered line in that column would drift away from the picture.
    for (const auto& ln : id.titleLines) {
        drawAlbumIdentityLine(canvas, ln, x, y, textW, metrics.text.title,
                              CLR_TEXT_PRIMARY, FontStyle::Bold, center);
        y += titleArtistAdvance(metrics.text.title);
    }
    for (const auto& ln : id.modLines) {
        drawAlbumIdentityLine(canvas, ln, x, y, textW, metrics.text.secondary,
                              CLR_TEXT_DIM, FontStyle::Italic, center);
        y += metrics.text.secondary * 1.35f;
    }
    if (!album.artist.empty()) {
        drawAlbumIdentityLine(canvas,
                              truncateToWidth(canvas, album.artist, textW,
                                              metrics.text.secondary, FontStyle::Italic),
                              x, y, textW, metrics.text.secondary,
                              CLR_TEXT_SECONDARY, FontStyle::Italic, center);
        y += metrics.text.secondary * 1.35f;
    }
    if (!id.badge.empty()) {
        drawAlbumIdentityLine(canvas, id.badge, x, y, textW, metrics.text.caption,
                              CLR_TEXT_DIM, FontStyle::Math, center);
    }
}

// Down-pointing cue in the music face. U+2193 DOWNWARDS ARROW is the
// Computer Modern arrow already in NewCM10-Regular: a stem, then two
// curves that meet at one point. It points down, so nothing is turned.
// The outlined triangle (U+2206) read as a math operator; a run of
// rectangles would read as Terminus. The modifier arrowhead in this
// face (U+02C5) is straight segments, and the curved chevron lives only
// in NewCMMath, which this page does not draw from.
// Ink box measured from the face: (28,-194)–(472,694) in a 1000-unit em.
// `top`/`bot`/`left`/`right` are the glyph's ink box in a 1000-unit em.
// textStyled is given the top of the em, so the pen is shifted until the
// ink's own middle sits on (cx, cy).
static void drawSerifArrow(Canvas& canvas, const char* utf8,
                          float cx, float cy, float inkH,
                          float top, float bot, float left, float right) {
    constexpr float kUpem = 1000.0f;
    const float inkFrac = (top - bot) / kUpem;
    const float size = std::max(1.0f, inkH / inkFrac);
    const float x = cx - ((left + right) * 0.5f) / kUpem * size;
    const float y = cy - (size - ((top + bot) * 0.5f) / kUpem * size);
    canvas.textStyled(utf8, x, y, size, toColor(CLR_TEXT_DIM), FontStyle::Roman);
}

static void drawSerifDownArrow(Canvas& canvas, float cx, float cy, float inkH) {
    // U+2193. Ink box measured from NewCM10-Regular.
    drawSerifArrow(canvas, "\xE2\x86\x93", cx, cy, inkH, 694.0f, -194.0f, 28.0f, 472.0f);
}

static void drawSerifUpArrow(Canvas& canvas, float cx, float cy, float inkH) {
    // U+2191. Ink box measured from the same face: (28,-201)–(472,694).
    drawSerifArrow(canvas, "\xE2\x86\x91", cx, cy, inkH, 694.0f, -201.0f, 28.0f, 472.0f);
}

bool PlayerWindow::hasArtistWorldContent() const {
    return !albumDescText_.empty() || !artistBioText_.empty()
        || !artistImgPath_.empty() || !albumCredits_.empty();
}

// One disc is one page of the track list. Tracks stay in file order; a new
// disc number opens the next page rather than another block under this one.
struct AlbumDiscSpan {
    int number = 0;
    int begin  = 0;   // inclusive track index
    int end    = 0;   // exclusive
};

static void collectDiscSpans(const std::vector<Track>& tracks,
                             std::vector<AlbumDiscSpan>& out) {
    out.clear();
    for (int i = 0; i < (int)tracks.size(); ++i) {
        const int d = tracks[i].discNumber;
        if (out.empty() || out.back().number != d)
            out.push_back(AlbumDiscSpan{ d, i, i + 1 });
        else
            out.back().end = i + 1;
    }
    if (out.empty()) out.push_back(AlbumDiscSpan{ 0, 0, 0 });
}

// What the arrow at the bottom of this page means. NextDisc is centered
// on the track list; Artist is centered on the whole content area, lower,
// because that turn leaves the album page entirely.
enum class AlbumCue { None, NextDisc, Artist };

static int64_t steadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int PlayerWindow::albumViewArtTargetSize() const {
    // Decode at the largest the layout can ever draw, so a short title never
    // upscales a too-small texture. Draw may shrink further to leave room
    // for tracks; mips=false, so a slightly smaller blit stays sharp.
    const int panelW = rcTrackPanel_.right - rcTrackPanel_.left;
    const int panelH = rcTrackPanel_.bottom - rcTrackPanel_.top;
    if (panelW <= 0 || panelH <= 0) return 320;
    const float pad = metrics_.space(SP_XL);
    const float minArt = metrics_.space(120.0f);
    if (curOrientation_ == UiOrientation::Vertical) {
        // Sleeve and label split the inner width. The label column is at
        // least as wide as the sleeve; height still has to leave four
        // track rows under the header. Draw may shrink further.
        const float gap = metrics_.space(SP_MD);
        const float inner = (float)panelW - pad * 2.0f;
        const float byW = std::max(0.0f, (inner - gap) * 0.5f);
        const float row = metrics_.space(SP_XL);
        const float byH = (float)panelH - pad * 2.0f - 4.0f * row - gap;
        return (int)std::max(minArt, std::min(byW, std::max(minArt, byH)));
    }
    const float byW = (float)panelW * 0.28f;
    const float byH = (float)panelH * 0.42f;
    const float leaveTracks = (float)panelW - pad * 3.0f - metrics_.space(400.0f);
    return (int)std::max(minArt, std::min(std::min(byW, byH), leaveTracks));
}

void PlayerWindow::drawAlbumView(Canvas& canvas) {
    Rect tp = toRect(rcTrackPanel_);
    canvas.rect(tp.x, tp.y, tp.w, tp.h, toColor(CLR_BG_TRACKPANEL));
    if (selectedAlbumIdx_ < 0 || selectedAlbumIdx_ >= (int)albums_.size()) return;
    const Album& album = albums_[selectedAlbumIdx_];

    if (albumWorld_ == AlbumWorld::Artist && !hasArtistWorldContent())
        albumWorld_ = AlbumWorld::Album;
    if (albumWorld_ == AlbumWorld::Artist)
        albumDiscStickyH_ = 0;

    const float pad    = metrics_.space(SP_XL);
    const float minArt = metrics_.space(120.0f);
    const float artGap = metrics_.space(SP_MD);
    const bool  wide   = (curOrientation_ == UiOrientation::Horizontal);

    std::vector<AlbumDiscSpan> discs;
    collectDiscSpans(album.tracks, discs);
    if (albumDiscIndex_ < 0 || albumDiscIndex_ >= (int)discs.size())
        albumDiscIndex_ = 0;
    albumDiscCount_ = (int)discs.size();
    const AlbumDiscSpan& disc = discs[(size_t)albumDiscIndex_];
    const bool multiDisc = discs.size() > 1;
    const bool lastDisc  = albumDiscIndex_ + 1 >= (int)discs.size();
    // Next disc: a short footer under the list, centered on the list group.
    // Artist page: a taller band under the whole content area, centered
    // on that area. The two never share a page — the list cue is gone
    // once there is no further disc.
    //
    // Both bands are reserved for the whole album, not only on the disc
    // that draws the arrow. The list frame is centred on the sleeve, and
    // that frame does not follow the current disc's track count. Sizing
    // it from the current disc, or from whichever arrow is live, is what
    // slid the sleeve when the disc changed.
    const AlbumCue cue = !lastDisc ? AlbumCue::NextDisc
                       : hasArtistWorldContent() ? AlbumCue::Artist
                                                  : AlbumCue::None;
    const float sceneBand = hasArtistWorldContent() ? metrics_.space(SP_XL) : 0.0f;
    const float discBand  = multiDisc ? metrics_.space(SP_LG) : 0.0f;

    canvas.setClip(tp.x, tp.y, tp.w, tp.h);

    // ── Sleeve size. The artist page uses it too: the photo is 1.5× this
    // square, so the size has to exist before that page returns. ────────
    // Wide: the track-list frame is centred on the picture, and the
    // sleeve, the list and the ruler are one group centred between the
    // bars. Tall albums centre that same group; the lines sit in the
    // column beside the sleeve. A tall single puts the sleeve at the top.
    float artSize = (float)albumViewArtTargetSize();
    AlbumIdentLayout ident;
    const float columnH = std::max(0.0f, tp.h - pad * 2.0f - sceneBand);
    // One label when this album has another disc. The rows scroll under
    // it on a long disc; a short disc carries the label with its rows.
    const float discHeaderH = multiDisc ? metrics_.space(SP_LG + SP_SM) : 0.0f;

    if (wide) {
        for (int i = 0; i < 4; i++) {
            ident = layoutAlbumIdentity(canvas, metrics_, album, artSize);
            float identBlock = artSize + artGap + ident.totalH;
            if (identBlock <= columnH || artSize <= minArt) break;
            float next = artSize - (identBlock - columnH);
            if (next >= artSize) break;
            artSize = std::max(minArt, next);
        }
        ident = layoutAlbumIdentity(canvas, metrics_, album, artSize);
    } else if (album.releaseType == Album::ReleaseType::Single) {
        // Tall single. The sleeve is the album's own square, centred at
        // the top. Height leaves the lines and a row, plus a row of air,
        // so the track has a remainder to sit in.
        const float availW = std::max(1.0f, tp.w - pad * 2.0f);
        const float gap = artGap;
        const float row = (float)std::max(1, trackRowHeight_);
        const float reading = metrics_.space(820.0f);
        const float textCol = std::max(1.0f, std::min(reading, availW));
        const float room = std::max(0.0f, columnH - discBand);
        artSize = std::min(artSize, std::max(minArt, (availW - gap) * 0.5f));
        artSize = std::min(artSize, availW);
        artSize = std::max(minArt, artSize);
        for (int i = 0; i < 6; ++i) {
            ident = layoutAlbumIdentity(canvas, metrics_, album, textCol);
            const float need = artSize + gap + ident.totalH + gap + row * 2.0f;
            if (need <= room + 0.5f || artSize <= minArt) break;
            const float next = artSize - std::max(need - room, metrics_.space(8.0f));
            if (next >= artSize) break;
            artSize = std::max(minArt, next);
        }
        ident = layoutAlbumIdentity(canvas, metrics_, album, textCol);
    } else {
        // Tall album. The sleeve and the lines split the inner width, and
        // the lines wrap to the column they will be centred in. Reserving
        // the stroke column here means a line still fits when the ruler
        // is added and the group recentres. The header must leave about
        // four track rows; the sleeve shrinks to make that true.
        const float availW = std::max(1.0f, tp.w - pad * 2.0f);
        const float gap = artGap;
        const float row = (float)std::max(1, trackRowHeight_);
        const float reading = metrics_.space(820.0f);
        const float reserve = metrics_.stroke(2.0f) + metrics_.space(SP_LG);
        const float minTracksH = 4.0f * row;
        const float gapUnder = metrics_.space(SP_MD);
        const float maxHeader = std::max(minArt,
            tp.h - minTracksH - gapUnder - pad * 2.0f - sceneBand - discBand);
        // The header shares the reading measure with the list. A sleeve
        // grown to half the panel would fill the width, leave the strokes
        // on the panel edge, and give the group nothing to centre in.
        const float block = std::min(reading, std::max(1.0f, availW - reserve));
        artSize = std::min(artSize, std::max(minArt, (block - gap) * 0.5f));
        artSize = std::min(artSize, maxHeader);
        artSize = std::max(minArt, artSize);
        const float minText = metrics_.space(120.0f);
        if (artSize + gap + minText > block)
            artSize = std::max(1.0f, block - gap - minText);
        auto columnFor = [&](float art) {
            return std::max(1.0f, block - art - gap);
        };
        for (int i = 0; i < 6; ++i) {
            ident = layoutAlbumIdentity(canvas, metrics_, album, columnFor(artSize));
            const float headerH = std::max(artSize, ident.totalH);
            if (headerH <= maxHeader + 0.5f || artSize <= minArt) break;
            const float next = artSize - std::max(headerH - maxHeader, metrics_.space(8.0f));
            if (next >= artSize) break;
            artSize = std::max(minArt, next);
        }
        ident = layoutAlbumIdentity(canvas, metrics_, album, columnFor(artSize));
    }

    // ── Artist world. Photo and name are one group. Each description
    // has its own heading, one step under the name. No cover, no tracks.
    if (albumWorld_ == AlbumWorld::Artist) {
        rcVariantTiles_.clear();
        const float scroll = (float)artistScrollY_;
        const float innerW = std::max(1.0f, tp.w - pad * 2.0f);
        const float colW = std::min(metrics_.space(820.0f), innerW);
        if (albumTextWrapW_ != colW) {
            albumDescLines_.clear();
            artistBioLines_.clear();
            creditSpans_.clear();
            if (!albumDescText_.empty())
                wrapText(canvas, albumDescText_, colW, metrics_.text.secondary,
                         FontStyle::Roman, albumDescLines_);
            if (!artistBioText_.empty())
                wrapText(canvas, artistBioText_, colW, metrics_.text.secondary,
                         FontStyle::Roman, artistBioLines_);
            // Peers share a size. The role is a caption reserved at the
            // right, measured at the size that line will draw, so a composer
            // and a lyricist are two lines of one act.
            auto roleCaption = [](const std::string& role) {
                std::string o = role;
                for (char& ch : o)
                    if (ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
                return o;
            };
            const bool settingLeads = credits::settingIsTheWork(albumCredits_);
            float roleCol = 0.0f;
            for (const auto& c : albumCredits_) {
                const bool musicSized = c.act == credits::Act::Music
                    || c.act == credits::Act::Setting;
                const float sz = musicSized ? metrics_.text.body : metrics_.text.secondary;
                roleCol = std::max(roleCol, canvas.textWidthStyled(
                    roleCaption(c.role), sz, FontStyle::Italic));
            }
            const float roleGap = metrics_.space(SP_SM);
            float nameMax = colW - roleCol - roleGap;
            const bool beside = nameMax >= metrics_.space(120.0f);
            if (!beside) nameMax = std::max(1.0f, colW);

            credits::Act prevAct = credits::Act::Music;
            bool anyAct = false;
            for (const auto& c : albumCredits_) {
                if (!anyAct || c.act != prevAct) {
                    CreditSpan h;
                    h.heading = true;
                    h.act = c.act;
                    h.line = credits::actHeading(c.act);
                    creditSpans_.push_back(std::move(h));
                    prevAct = c.act;
                    anyAct = true;
                }
                std::string names;
                for (const auto& person : c.people) {
                    if (person.empty()) continue;
                    if (!names.empty()) names += ", ";
                    names += person;
                }
                if (names.empty()) continue;
                const bool musicSized = c.act == credits::Act::Music
                    || c.act == credits::Act::Setting;
                const float sz = musicSized ? metrics_.text.body : metrics_.text.secondary;
                const FontStyle style = c.act == credits::Act::Issue
                    ? FontStyle::Italic : FontStyle::Roman;
                std::vector<std::string> wrapped;
                wrapText(canvas, names, nameMax, sz, style, wrapped);
                if (wrapped.empty()) wrapped.push_back(names);
                const std::string caption = roleCaption(c.role);
                const bool lead = c.act == credits::Act::Setting && settingLeads;
                bool rolePlaced = false;
                for (auto& ln : wrapped) {
                    if (ln.empty()) continue;
                    CreditSpan row;
                    row.act = c.act;
                    row.lead = lead;
                    row.line = std::move(ln);
                    if (beside && !rolePlaced) {
                        row.role = caption;
                        rolePlaced = true;
                    }
                    creditSpans_.push_back(std::move(row));
                }
                if (!beside) {
                    CreditSpan cap;
                    cap.roleLine = true;
                    cap.act = c.act;
                    cap.line = caption;
                    creditSpans_.push_back(std::move(cap));
                }
            }
            albumTextWrapW_ = colW;
        }

        std::vector<std::string> nameLines;
        if (!album.artist.empty())
            wrapText(canvas, album.artist, colW, metrics_.text.header,
                     FontStyle::Bold, nameLines);
        const float nameAdv = titleArtistAdvance(metrics_.text.header);
        const float nameH = (float)nameLines.size() * nameAdv;

        // The whole portrait fits in the inner canvas, then the layout
        // centres it there. Text lives below it and is reached by scrolling,
        // so the picture is not shrunk to leave a paragraph on screen.
        const float innerH = std::max(1.0f, tp.h - pad * 2.0f);
        float hero = artSize * 1.5f;
        hero = std::min(hero, innerW);
        hero = std::min(hero, innerH);
        if (hero < 1.0f) hero = 1.0f;

        const bool showImage = !artistImgPath_.empty();
        if (showImage && artistImgTex_ != kInvalidTexture
            && (int)hero > artistImgCachePx_ + 2)
            requestArtistImage(artistImgPath_, (int)hero);
        ArtistPageInput ap;
        ap.panelX = tp.x;
        ap.panelY = tp.y;
        ap.panelW = tp.w;
        ap.panelH = tp.h;
        ap.pad = pad;
        ap.heroGap = metrics_.space(SP_MD);
        ap.afterHero = metrics_.space(SP_XL);
        ap.imageSize = showImage ? hero : 0.0f;
        ap.nameH = nameH;
        ap.columnW = colW;
        const ArtistPage page = layoutArtistPage(ap);

        auto onScreen = [&](float y, float h) {
            return y + h >= tp.y && y <= tp.y + tp.h;
        };
        auto drawCentered = [&](const std::string& s, float x, float y, float w,
                                float size, ColorRef color, FontStyle style) {
            if (s.empty() || !onScreen(y, size)) return;
            const float tw = canvas.textWidthStyled(s, size, style);
            canvas.textStyled(s, x + std::max(0.0f, (w - tw) * 0.5f), y, size,
                              toColor(color), style);
        };

        // Same rule as the track list's down-arrow: the cue is there once
        // the page has rested at the boundary the next gesture crosses,
        // and it is not drawn on the portrait the rest of the time.
        if (artistLeaveCue_ && artistScrollY_ <= 0 &&
            page.arrowCy + 1.0f < page.imageY) {
            const float arrowY = page.arrowCy - scroll;
            if (onScreen(arrowY, metrics_.text.caption))
                drawSerifUpArrow(canvas, page.arrowCx, arrowY, metrics_.text.caption);
        }

        rcArtistImg_ = {};
        if (showImage) {
            const float imgTop = page.imageY - scroll;
            const float top = std::max(imgTop, tp.y);
            const float bottom = std::min(imgTop + page.imageSize, tp.y + tp.h);
            if (bottom > top) {
                rcArtistImg_ = LayoutRect{ (int)page.imageX, (int)top,
                                           (int)(page.imageX + page.imageSize), (int)bottom };
                if (artistImgTex_ != kInvalidTexture) {
                    const float v0 = (top - imgTop) / page.imageSize;
                    const float v1 = (bottom - imgTop) / page.imageSize;
                    canvas.imageFg(artistImgTex_, page.imageX, top, page.imageSize,
                                   bottom - top, 0.0f, v0, 1.0f, v1);
                } else {
                    canvas.rect(page.imageX, top, page.imageSize, bottom - top,
                                toColor(CLR_TILE_PLACEHOLDER));
                }
            }
        }

        float ny = page.nameY - scroll;
        for (const auto& ln : nameLines) {
            drawCentered(ln, page.nameX, ny, page.nameW, metrics_.text.header,
                         CLR_TEXT_PRIMARY, FontStyle::Bold);
            ny += nameAdv;
        }

        const float lineAdv = metrics_.text.secondary * 1.5f;
        const float titleAdv = titleArtistAdvance(metrics_.text.title);
        float yy = page.proseY - scroll;
        auto drawBody = [&](const std::vector<std::string>& lines) {
            for (const auto& ln : lines) {
                if (ln.empty()) { yy += lineAdv * 0.6f; continue; }
                if (onScreen(yy, lineAdv))
                    canvas.textStyled(ln, page.columnX, yy, metrics_.text.secondary,
                                      toColor(CLR_TEXT_SECONDARY), FontStyle::Roman);
                yy += lineAdv;
            }
        };
        auto drawHeading = [&](const std::string& heading) {
            std::vector<std::string> heads;
            wrapText(canvas, heading, page.columnW, metrics_.text.title,
                     FontStyle::Bold, heads);
            for (const auto& h : heads) {
                drawCentered(h, page.columnX, yy, page.columnW, metrics_.text.title,
                             CLR_TEXT_PRIMARY, FontStyle::Bold);
                yy += titleAdv;
            }
        };
        if (!artistBioLines_.empty()) {
            drawHeading("About the artist");
            yy += metrics_.space(SP_SM);
            drawBody(artistBioLines_);
            yy += metrics_.space(SP_XL);
        }
        if (!albumDescLines_.empty()) {
            std::string base, mod;
            splitNameModifier(album.displayName, base, mod);
            if (base.empty())
                base = album.displayName.empty() ? std::string("About this album")
                                                 : album.displayName;
            drawHeading(base);
            if (!mod.empty()) {
                drawCentered(mod, page.columnX, yy, page.columnW, metrics_.text.secondary,
                             CLR_TEXT_DIM, FontStyle::Italic);
                yy += metrics_.text.secondary * 1.35f;
            }
            yy += metrics_.space(SP_SM);
            drawBody(albumDescLines_);
        }
        if (!creditSpans_.empty()) {
            yy += metrics_.space(SP_XL);
            drawHeading("Credits");
            yy += metrics_.space(SP_SM);
            bool sawAct = false;
            for (const CreditSpan& span : creditSpans_) {
                if (span.heading) {
                    if (sawAct) yy += metrics_.space(SP_MD);
                    sawAct = true;
                    const float adv = titleArtistAdvance(metrics_.text.body);
                    if (onScreen(yy, adv))
                        canvas.textStyled(span.line, page.columnX, yy,
                                          metrics_.text.body,
                                          toColor(CLR_TEXT_PRIMARY), FontStyle::Bold);
                    yy += adv + metrics_.space(SP_SM);
                    continue;
                }
                if (span.roleLine) {
                    const float adv = metrics_.text.secondary * 1.2f;
                    if (onScreen(yy, adv))
                        canvas.textStyled(span.line, page.columnX, yy,
                                          metrics_.text.secondary,
                                          toColor(CLR_TEXT_DIM), FontStyle::Italic);
                    yy += adv + metrics_.space(SP_SM);
                    continue;
                }
                const bool musicSized = span.act == credits::Act::Music
                    || span.act == credits::Act::Setting;
                const float nameSize = musicSized ? metrics_.text.body
                                                  : metrics_.text.secondary;
                const float adv = nameSize * 1.5f;
                ColorRef nameColor = CLR_TEXT_DIM;
                FontStyle nameStyle = FontStyle::Roman;
                if (span.act == credits::Act::Music ||
                    (span.act == credits::Act::Setting && span.lead))
                    nameColor = CLR_TEXT_PRIMARY;
                else if (span.act == credits::Act::Setting ||
                         span.act == credits::Act::Performance)
                    nameColor = CLR_TEXT_SECONDARY;
                else if (span.act == credits::Act::Issue)
                    nameStyle = FontStyle::Italic;
                if (onScreen(yy, adv) && !span.line.empty()) {
                    canvas.textStyled(span.line, page.columnX, yy, nameSize,
                                      toColor(nameColor), nameStyle);
                    if (!span.role.empty()) {
                        const float rw = canvas.textWidthStyled(
                            span.role, nameSize, FontStyle::Italic);
                        float rx = page.columnX + page.columnW - rw;
                        if (rx < page.columnX) rx = page.columnX;
                        canvas.textStyled(span.role, rx, yy, nameSize,
                                          toColor(CLR_TEXT_DIM), FontStyle::Italic);
                    }
                }
                yy += adv;
            }
        }

        {
            const float textDocTop = nameH > 0.0f ? page.nameY : page.proseY;
            const float visTop = std::max(textDocTop - scroll, tp.y);
            const float visBot = std::min(yy, tp.y + tp.h);
            rcAlbumText_ = (visBot > visTop)
                ? LayoutRect{ (int)page.columnX, (int)visTop,
                              (int)(page.columnX + page.columnW), (int)visBot }
                : LayoutRect{ 0, 0, 0, 0 };
        }
        artistWorldContentH_ = (int)(yy + scroll - tp.y + pad);
        const int panelH = rcTrackPanel_.bottom - rcTrackPanel_.top;
        const int clamped = snapScroll(artistScrollY_, artistWorldContentH_,
                                       panelH, trackRowHeight_);
        if (clamped != artistScrollY_) { artistScrollY_ = clamped; markDirty(); }
        canvas.clearClip();
        return;
    }

    rcArtistImg_ = {};
    rcAlbumText_ = {};

    // Variant tiles depend on the column width, and the column width
    // depends on whether the ruler is reserved, which depends on the
    // strip. Two passes settle it: a narrower column can only make the
    // strip taller, so the reservation does not come back off.
    std::vector<int> discVariants;
    float varArt = 0.f, varGapX = 0.f, varStepX = 0.f, varAdv = 0.f;
    float varTileH = 0.f, varStepY = 0.f, varRowGap = 0.f, varCaptionBlock = 0.f;
    int varPerRow = 1;
    const char* varCaption = nullptr;
    if (lastDisc) {
        discVariants = otherVariantsOf(selectedAlbumIdx_);
        if (!discVariants.empty()) {
            varCaption = album.releaseType == Album::ReleaseType::Remix
                ? "MORE REMIXES" : "OTHER VERSIONS";
            varArt  = (float)gridArtSize_;
            varGapX = metrics_.space(SP_LG);
            varStepX = varArt + varGapX;
            varAdv  = titleArtistAdvance(metrics_.text.body);
            varTileH = varArt + metrics_.space(16.0f) + varAdv * 3.0f +
                       metrics_.text.caption * 1.6f;
            varRowGap = metrics_.space(SP_LG);
            varStepY  = varTileH + varRowGap;
            varCaptionBlock = metrics_.text.caption * 2.2f;
        }
    }
    auto stripFor = [&](float colW) {
        if (discVariants.empty()) return 0.0f;
        return albumVariantStripH((int)discVariants.size(), colW, varArt, varGapX,
                                 varTileH, varRowGap, varCaptionBlock);
    };

    float stripH = 0.0f;
    AlbumStage stage{};
    int discTrackCounts[kAlbumStageMaxDiscs];
    const int discN = (int)std::min(discs.size(), (size_t)kAlbumStageMaxDiscs);
    for (int i = 0; i < discN; ++i)
        discTrackCounts[i] = discs[(size_t)i].end - discs[(size_t)i].begin;
    for (int pass = 0; pass < 3; ++pass) {
        AlbumStageInput in;
        in.wide = wide;
        in.single = album.releaseType == Album::ReleaseType::Single;
        in.panelX = tp.x; in.panelY = tp.y; in.panelW = tp.w; in.panelH = tp.h;
        in.pad = pad;
        in.artGap = artGap;
        in.belowGap = artGap;
        in.columnGap = metrics_.space(SP_XL);
        in.rulerGap = metrics_.space(SP_LG);
        in.artSize = artSize;
        in.identH = ident.totalH;
        in.sceneBand = sceneBand;
        in.discBand = discBand;
        in.discHeaderH = discHeaderH;
        in.readingMeasure = metrics_.space(820.0f);
        in.rowOverhang = metrics_.space(7.0f);
        in.rowPitch = (float)std::max(1, trackRowHeight_);
        in.minList = metrics_.space(280.0f);
        in.trackCount = disc.end - disc.begin;
        in.stripH = lastDisc ? stripH : 0.0f;
        in.lastStripH = stripH;
        in.contentPad = pad;
        in.discCount = discN > 0 ? discN : 1;
        in.discIndex = albumDiscIndex_;
        for (int i = 0; i < discN; ++i) in.discTracks[i] = discTrackCounts[i];
        // One column. A stroke is a row tall; strokes of one disc sit a
        // small gap apart, and the next disc starts further down.
        in.markThin = metrics_.stroke(2.0f);
        in.markH = (float)std::max(1, trackRowHeight_);
        in.markHMin = metrics_.space(12.0f);
        in.markGap = metrics_.space(SP_SM);
        in.markGapMin = metrics_.space(4.0f);
        in.discGap = metrics_.space(SP_LG);
        in.discGapMin = metrics_.space(SP_MD);
        stage = layoutAlbumStage(in);
        const float measured = lastDisc ? stripFor(stage.colW) : 0.0f;
        if (measured == stripH) break;
        stripH = measured;
        if (pass == 2) {
            in.stripH = lastDisc ? stripH : 0.0f;
            in.lastStripH = stripH;
            stage = layoutAlbumStage(in);
        }
    }
    if (!discVariants.empty()) {
        varPerRow = std::max(1, varStepX > 0.f
                             ? (int)((stage.colW + varGapX) / varStepX) : 1);
    }

    const float artX = stage.artX, artY = stage.artY;
    const float textX = stage.textX, textY = stage.textY, textW = stage.textW;
    const bool centerLines = stage.centerLines;
    const float listX = stage.listX, listY = stage.listY;
    const float listW = stage.listW, listH = stage.listH;
    rcAlbumList_ = LayoutRect{ stage.listLeft, stage.listTop,
                               stage.listRight, stage.listBot };

    // Cover is FIXED — never subtracted by trackScrollY_. imageFg ignores
    // setClip, so it must sit inside the panel by construction, not by UV.
    drawArtOrPlaceholder(canvas, trackPanelArtTex_, artX, artY, artSize, artSize);
    drawAlbumIdentityText(canvas, metrics_, album, ident, textX, textY, textW, centerLines);

    albumDiscStickyH_ = multiDisc ? (int)discHeaderH : 0;
    // Glyphs composite after every rect, so a fill cannot hide titles
    // sliding under the disc label. The list is clipped below the header
    // slot at the top of the frame; names never enter that band. A short
    // disc carries the label down with its rows, and that label is drawn
    // after the clip is lifted.
    const float listClipY = listY + discHeaderH;
    const float listClipH = std::max(0.0f, listH - discHeaderH);

    // ── This disc: rows, then OTHER VERSIONS. The stage owns the box. ──
    canvas.setClip(listX, listClipY, listW, listClipH);
    const float colX = stage.colX;
    const float rowX = stage.rowX;
    const float rowW = stage.rowW;
    // Number, title, quality mark, duration, and the margins around them.
    // The disc label and the disc arrow share this centre. The ruler, when
    // the album needs one, sits outside this box; album_stage.hh centres
    // the larger group.
    const float groupCx = rowX + rowW * 0.5f;
    const float durRight = rowX + rowW - metrics_.space(10.0f);
    const float numColW = metrics_.space(49.0f), titleX = metrics_.space(75.0f);
    const float markSize = metrics_.text.caption;

    trackListLeft_  = (int)rowX;
    trackListRight_ = (int)(rowX + rowW);

    float durColW = canvas.textWidthStyled("88:88", metrics_.text.secondary, FontStyle::Math);
    const float markX = durRight - durColW - metrics_.space(SP_SM) - markSize;
    const float discRuleL   = rowX + metrics_.space(SP_MD);
    const float discRuleR   = rowX + rowW - metrics_.space(SP_MD);
    const float titleInset = stage.showTrackNumber ? titleX : metrics_.space(SP_MD);

    auto drawDiscSep = [&](int discNumber, float y) {
        char lbl[24];
        snprintf(lbl, sizeof(lbl), "DISC %d", discNumber);
        float lblW  = canvas.textWidthStyled(lbl, metrics_.text.caption, FontStyle::Bold);
        float midY  = y + discHeaderH * 0.5f;
        float labelX = groupCx - lblW * 0.5f;
        // Capitals share the header's middle with the rules.
        canvas.textStyled(lbl, labelX,
                          albumRowTextTop(midY, metrics_.text.caption, kAlbumRowCapEm),
                          metrics_.text.caption, toColor(CLR_TEXT_DIM), FontStyle::Bold);
        float gap   = metrics_.space(SP_MD);
        float rule  = metrics_.stroke(1.0f);
        float ruleY = midY - rule * 0.5f;
        if (labelX - gap > discRuleL)
            canvas.rect(discRuleL, ruleY, (labelX - gap) - discRuleL, rule,
                        toColor(themeRule()));
        if (discRuleR > labelX + lblW + gap)
            canvas.rect(labelX + lblW + gap, ruleY,
                        discRuleR - (labelX + lblW + gap), rule,
                        toColor(themeRule()));
    };

    // -1: this track is on another disc's page and must not hit-test.
    trackRowTop_.assign(album.tracks.size(), -1);

    // The stage measured this page. A list that fits has no range, so the
    // trailing pad cannot invent a scroll. A list that overflows keeps
    // albumDiscContentH. Place the scroll, then paint: a stand-in offset
    // draws every row above the clip, and the repaint asked for from
    // inside that frame is discarded.
    albumWorldContentH_ = stage.scrollContentH;
    const int viewH = stage.scrollViewH;
    if (viewH > 0) {
        const int pitch = std::max(1, trackRowHeight_);
        const int settled = albumScrollToEnd_
            ? albumDiscEndScroll(albumWorldContentH_, viewH, pitch)
            : snapScroll(trackScrollY_, albumWorldContentH_, viewH, pitch);
        if (settled != trackScrollY_)
            syncTrackScroll(settled);
        albumScrollToEnd_ = false;
    }
    const float scroll = (float)trackScrollY_;

    // One disc per page. Rows begin at the stage's origin: the middle of
    // a short block is the sleeve's middle, and a long disc fills the
    // frame from the top. The next disc is an arrow, not another block.
    const float rowH = (float)trackRowHeight_;
    float rowY = stage.rowOrigin - scroll;
    for (int i = disc.begin; i < disc.end; i++) {
        const Track& tr = album.tracks[i];

        trackRowTop_[i] = (int)(rowY + scroll);
        // Whole row or nothing: a title whose glyph band would be sliced by
        // the sticky clip is the names-under-the-label the listener sees.
        const bool visible = (rowY >= listClipY - 0.01f) &&
                             (rowY + rowH <= listClipY + listClipH + 0.01f);
        if (!visible) { rowY += rowH; continue; }

        bool isPlayingRow = (displayAlbum_ == selectedAlbumIdx_ && displayTrack_ == i && isPlaying_);
        if (isPlayingRow) {
            canvas.rect(rowX, rowY, rowW, rowH,
                        toColor(CLR_ACCENT, UI_SELECT_TINT_ALPHA), UI_CORNER_RADIUS);
            canvas.rect(rowX, rowY, metrics_.stroke(3.0f), rowH,
                        toColor(CLR_ACCENT), UI_CORNER_RADIUS);
        } else if (hoverTrackIdx_ == i) {
            canvas.rect(rowX, rowY, rowW, rowH, toColor(CLR_HOVER), UI_CORNER_RADIUS);
        }

        // One centre line: the cap height of the words, and the box of
        // the quality mark. The em sits lower, which is the floor.
        const float rowCenter = rowY + rowH * 0.5f;
        QualityColor tc = qualityColorFor(tr.sampleRate, false);
        if (tc.hasColor) {
            LayoutRect markRc{ (int)markX,
                               (int)(rowCenter - markSize * 0.5f),
                               (int)(markX + markSize),
                               (int)(rowCenter + markSize * 0.5f) };
            drawUiIconGlyph(canvas, markRc, UiIcon::Quality, toColor(tc.color));
        }

        if (stage.showTrackNumber) {
            int trackNum = tr.trackNumber > 0 ? tr.trackNumber : i + 1;
            std::string trackNumStr = std::to_string(trackNum);
            float trackNumW = canvas.textWidthStyled(trackNumStr, metrics_.text.body, FontStyle::Math);
            canvas.textStyled(trackNumStr, colX + numColW - trackNumW,
                            albumRowTextTop(rowCenter, metrics_.text.body, kAlbumRowMonoCapEm),
                            metrics_.text.body, toColor(isPlayingRow ? CLR_ACCENT : CLR_TEXT_SECONDARY), FontStyle::Math);
        }
        float titleMaxW = markX - metrics_.space(SP_MD) - (colX + titleInset);
        FontStyle rowStyle = isPlayingRow ? FontStyle::Bold : FontStyle::Roman;
        drawNameWithModifier(canvas, tr.title,
                             colX + titleInset,
                             albumRowTextTop(rowCenter, metrics_.text.body, kAlbumRowCapEm),
                             titleMaxW, metrics_.text.body,
                             isPlayingRow ? CLR_ACCENT : CLR_TEXT_PRIMARY, rowStyle);

        int durMs = tr.durationMs;
        if (durMs > 0) {
            char durBuf[16];
            snprintf(durBuf, sizeof(durBuf), "%d:%02d", durMs / 60000, (durMs % 60000) / 1000);
            float durW = canvas.textWidthStyled(durBuf, metrics_.text.secondary, FontStyle::Math);
            canvas.textStyled(durBuf, durRight - durW,
                            albumRowTextTop(rowCenter, metrics_.text.secondary, kAlbumRowMonoCapEm),
                            metrics_.text.secondary, toColor(CLR_TEXT_SECONDARY), FontStyle::Math);
        }

        rowY += rowH;
    }

    rcVariantTiles_.clear();
    // Other copies of this record belong to the album, so they sit on the
    // last disc's page — the one that ends in the artist-page arrow.
    // Geometry was measured with the page, from the text column, so this
    // loop cannot add a different amount than the scroll was placed against.
    if (!discVariants.empty()) {
        canvas.textStyled(varCaption, colX, rowY,
                          metrics_.text.caption, toColor(CLR_TEXT_DIM),
                          FontStyle::Bold);
        rowY += varCaptionBlock;

        for (size_t i = 0; i < discVariants.size(); i++) {
            int vIdx = discVariants[i];
            const Album& v = albums_[vIdx];
            float tx = colX + (float)((int)i % varPerRow) * varStepX;
            float ty = rowY + (float)((int)i / varPerRow) * varStepY;

            if (hoverVariantIdx_ == vIdx)
                canvas.rect(tx - metrics_.space(SP_XS), ty - metrics_.space(SP_XS),
                            varArt + metrics_.space(12.0f), varArt + metrics_.space(12.0f),
                            toColor(CLR_HOVER), UI_CORNER_RADIUS);

            TextureHandle tex = getGridArtTexture(vIdx);
            if (tex != kInvalidTexture) {
                // Crop to the LIST, not the panel: a tile scrolling under
                // the pinned cover would otherwise paint over it (imageFg
                // composites above the vector layer and ignores setClip).
                float top = std::max(ty, listClipY);
                float bot = std::min(ty + varArt, listClipY + listClipH);
                if (bot > top)
                    canvas.imageFg(tex, tx, top, varArt, bot - top,
                                   0.0f, (top - ty) / varArt,
                                   1.0f, (bot - ty) / varArt);
            } else {
                canvas.rect(tx, ty, varArt, varArt, toColor(CLR_TILE_PLACEHOLDER));
            }

            auto vCentered = [&](const std::string& s, float yy, float sz,
                                 ColorRef clr, FontStyle st) {
                if (s.empty()) return;
                float w = canvas.textWidthStyled(s, sz, st);
                canvas.textStyled(s, tx + std::max(0.0f, (varArt - w) * 0.5f),
                                  yy, sz, toColor(clr), st);
            };

            float ly = ty + varArt + metrics_.space(16.0f);
            std::string vBase, vMod;
            splitNameModifier(v.displayName, vBase, vMod);
            vCentered(truncateToWidth(canvas, vBase, varArt, metrics_.text.body, FontStyle::Bold),
                      ly, metrics_.text.body, CLR_TEXT_ALBUM_TITLE, FontStyle::Bold);
            vCentered(truncateToWidth(canvas, vMod, varArt, metrics_.text.secondary, FontStyle::Italic),
                      ly + varAdv, metrics_.text.secondary, CLR_TEXT_DIM, FontStyle::Italic);
            vCentered(truncateToWidth(canvas, v.artist, varArt, metrics_.text.secondary, FontStyle::Italic),
                      ly + varAdv * 2.0f, metrics_.text.secondary,
                      CLR_TEXT_SECONDARY, FontStyle::Italic);
            vCentered(variantFormatLabel(v), ly + varAdv * 3.0f,
                      metrics_.text.caption, CLR_TEXT_DIM, FontStyle::Math);

            float hTop = std::max(ty, listClipY);
            float hBot = std::min(ty + varTileH, listClipY + listClipH);
            if (hBot > hTop)
                rcVariantTiles_.emplace_back(
                    LayoutRect{ (int)tx, (int)hTop,
                                (int)(tx + varArt), (int)hBot }, vIdx);
        }
    }

    canvas.clearClip();

    // One disc is on screen. A long disc pins the label at the top of the
    // frame; a short disc carries it with the rows, so the block's middle
    // stays on the sleeve. occlude() drops a glyph whose centre lands here.
    if (multiDisc && discHeaderH > 0.0f && disc.end > disc.begin) {
        canvas.occlude(rowX, stage.headerY, rowW, discHeaderH);
        canvas.rect(rowX, stage.headerY, rowW, discHeaderH, toColor(CLR_BG_TRACKPANEL));
        drawDiscSep(disc.number, stage.headerY);
    }

    // One column. Strokes stack downward: a row tall, a short gap inside
    // a disc, a wider gap before the next disc. Every stroke is the same
    // width. The one on screen is primary; the others are dim. The column
    // is the album's, so changing disc does not move the sleeve.
    if (stage.rulerW > 0.0f && stage.markCount > 0) {
        std::vector<AlbumMark> marks((size_t)stage.markCount);
        const int pages = (stage.discActive >= 0 && stage.discActive < stage.discGroups)
            ? stage.discPages[stage.discActive] : 1;
        const int active = albumScrollMarkActive(
            trackScrollY_, albumWorldContentH_, stage.scrollViewH, pages);
        const int n = albumStageMarks(stage, active, marks.data(), (int)marks.size());
        for (int mi = 0; mi < n; ++mi)
            canvas.rect(marks[(size_t)mi].x, marks[(size_t)mi].y,
                        marks[(size_t)mi].w, marks[(size_t)mi].h,
                        toColor(marks[(size_t)mi].lit ? CLR_TEXT_PRIMARY
                                                     : CLR_TEXT_DIM));
    }

    // The arrow is not a control. Where it sits is the sentence. The disc
    // cue is the footer of the track-list group: its horizontal centre is
    // the group's, and its vertical centre is the footer's, on every disc
    // — a short list does not pull it up onto the rows. The artist cue is
    // lower, in the band under both columns, centered on the panel between
    // the bars. Shown only once this page has rested at its end.
    if (cue != AlbumCue::None && viewH > 0 && albumListAtEnd()) {
        const float ink = metrics_.text.caption;
        if (cue == AlbumCue::NextDisc && stage.footerH > 0.0f) {
            const float cx = stage.footerX + stage.footerW * 0.5f;
            const float cy = stage.footerY + stage.footerH * 0.5f;
            drawSerifDownArrow(canvas, cx, cy, ink);
        } else if (cue == AlbumCue::Artist && sceneBand > 0.0f) {
            const float cx = tp.x + tp.w * 0.5f;
            const float cy = tp.y + tp.h - pad - sceneBand * 0.5f;
            drawSerifDownArrow(canvas, cx, cy, ink);
        }
    }
}

bool PlayerWindow::albumListAtEnd() const {
    const int pitch = std::max(1, trackRowHeight_);
    const int viewH = rcAlbumList_.bottom - rcAlbumList_.top;
    if (viewH <= 0) return true;
    const int realMax = std::max(0, (albumWorldContentH_ - viewH) / pitch);
    return trackScrollY_ >= realMax * pitch;
}

void PlayerWindow::scrollAlbumView(int delta) {
    const int pitch = trackRowHeight_;
    if (pitch <= 0) return;

    if (albumWorld_ == AlbumWorld::Artist) {
        const int viewH = rcTrackPanel_.bottom - rcTrackPanel_.top;
        const int maxRow = std::max(0, (artistWorldContentH_ - viewH) / pitch);
        if (artistScrollY_ != artistRowScroll_.row * pitch) {
            artistRowScroll_ = grid::RowScroll{};
            artistRowScroll_.row  = artistScrollY_ / pitch;
            artistRowScroll_.free = (float)(artistRowScroll_.row * pitch);
        }
        // Shifted coordinates: display row 0 is shifted row 1, so a snap
        // through shifted row 0 leaves artist world without a mixed frame.
        grid::RowScroll shifted = artistRowScroll_;
        shifted.row  += 1;
        shifted.free += (float)pitch;
        const bool touch = host_ && host_->inputIsTouch();
        const bool atTop = artistScrollY_ <= 0;
        const float perUnit = touch ? 1.0f : (float)pitch / 120.0f;
        const int shiftedMax = maxRow + 1;
        if (!grid::scrollRows(shifted, -(float)delta * perUnit, pitch, shiftedMax))
            return;
        if (shifted.row <= 0) {
            // The notch that arrives at the top belongs to the roll that
            // got there. Leaving is a later gesture: on a wheel, two
            // detents close together once that roll has gone quiet; on a
            // touchscreen, the drag after the one that rested here. A
            // continuous roll up the biography stops on the portrait.
            bool turn = false;
            if (touch)
                turn = albumPagerArmed_;
            else
                turn = albumPagerWheel(albumPager_, delta, steadyMs(), !atTop) ==
                       AlbumPagerResult::Turn;
            if (!turn) {
                artistScrollY_ = 0;
                artistRowScroll_ = {};
                artistLeaveCue_ = true;
                invalidate();
                return;
            }
            albumWorld_ = AlbumWorld::Album;
            artistScrollY_ = 0;
            artistRowScroll_ = {};
            artistLeaveCue_ = false;
            albumPagerArmed_ = false;
            albumPager_ = {};
            albumPager_.arriving = true;
            albumPager_.tailUntilMs = steadyMs() + kAlbumPageGestureMs;
            hoverTrackIdx_ = -1;
            hoverVariantIdx_ = -1;
            invalidate();
            return;
        }
        artistRowScroll_.row  = shifted.row - 1;
        artistRowScroll_.free = shifted.free - (float)pitch;
        artistRowScroll_.dir  = shifted.dir;
        artistScrollY_ = artistRowScroll_.row * pitch;
        if (artistScrollY_ <= 0) {
            // Landed on the portrait from the text. This notch arms the
            // tail; it does not itself leave. The arrow may show now.
            artistLeaveCue_ = true;
            if (!touch)
                albumPagerWheel(albumPager_, delta, steadyMs(), true);
        } else {
            artistLeaveCue_ = false;
            albumPagerArmed_ = false;
            if (!touch) albumPager_ = {};
        }
        invalidate();
        return;
    }

    const int viewH = rcAlbumList_.bottom - rcAlbumList_.top;
    if (viewH <= 0) return;
    if (selectedAlbumIdx_ < 0 || selectedAlbumIdx_ >= (int)albums_.size()) return;

    std::vector<AlbumDiscSpan> discs;
    collectDiscSpans(albums_[selectedAlbumIdx_].tracks, discs);
    if (albumDiscIndex_ < 0 || albumDiscIndex_ >= (int)discs.size())
        albumDiscIndex_ = 0;
    albumDiscCount_ = (int)discs.size();
    const bool moreDisc = albumDiscIndex_ + 1 < albumDiscCount_;
    const bool prevDisc = albumDiscIndex_ > 0;

    const int realMax = std::max(0, (albumWorldContentH_ - viewH) / pitch);
    const bool atMax = albumListAtEnd();
    const bool atStart = trackScrollY_ <= 0;
    // After scrollDelta(), a negative value moves toward the end (see
    // scrollDiscrete: it feeds -delta into scrollRows).
    const bool towardEnd = delta < 0;
    const bool touch = host_ && host_->inputIsTouch();

    // One gesture turns one page. On a wheel the gesture is two detents
    // close together, after the roll that arrived here has gone quiet.
    // Notches of that roll are absorbed and do not themselves turn the
    // page; the second detent of the next gesture does, with no further
    // wait. Touch arms from onDragEnd, so the stroke that arrived does
    // not also turn the page.
    auto wheelTurns = [&](bool arrivedNow) {
        return albumPagerWheel(albumPager_, delta, steadyMs(), arrivedNow) ==
               AlbumPagerResult::Turn;
    };

    if (atMax && towardEnd && (moreDisc || hasArtistWorldContent())) {
        if (touch) {
            if (!albumPagerArmed_) return;
        } else if (!wheelTurns(false)) {
            return;
        }
        albumPagerArmed_ = false;
        albumScrollToEnd_ = false;
        hoverTrackIdx_ = -1;
        hoverVariantIdx_ = -1;
        if (moreDisc) {
            ++albumDiscIndex_;
            trackScrollY_ = 0;
            trackRowScroll_ = {};
            invalidate();
            return;
        }
        albumWorld_ = AlbumWorld::Artist;
        trackScrollY_ = realMax * pitch;
        trackRowScroll_.row  = realMax;
        trackRowScroll_.free = (float)(realMax * pitch);
        trackRowScroll_.dir  = 0;
        artistScrollY_ = 0;
        artistRowScroll_ = {};
        artistLeaveCue_ = false;
        invalidate();
        return;
    }
    if (!towardEnd && atStart && prevDisc) {
        if (touch) {
            if (!albumPagerArmed_) return;
        } else if (!wheelTurns(false)) {
            return;
        }
        albumPagerArmed_ = false;
        albumScrollToEnd_ = false;
        --albumDiscIndex_;
        // The previous disc, on its last row, before the next paint.
        // A 1<<30 stand-in used to mean "let the draw clamp this". That
        // paint put every row above the clip, the float measurement of
        // the stand-in clamped still past the last row, and the repaint
        // was never asked for.
        const AlbumDiscSpan& prev = discs[(size_t)albumDiscIndex_];
        const float headerH = albumDiscCount_ > 1
            ? metrics_.space(SP_LG + SP_SM) : 0.f;
        albumWorldContentH_ = albumDiscContentH(
            headerH, std::max(0, prev.end - prev.begin), pitch,
            0.f, metrics_.space(SP_XL));
        syncTrackScroll(albumDiscEndScroll(albumWorldContentH_, viewH, pitch));
        hoverTrackIdx_ = -1;
        hoverVariantIdx_ = -1;
        invalidate();
        return;
    }
    if (!towardEnd) albumPagerArmed_ = false;
    const bool wasAtEnd = atMax;
    const bool wasAtStart = atStart;
    scrollDiscrete(trackRowScroll_, trackScrollY_, delta, pitch,
                   albumWorldContentH_, viewH);
    if (touch) return;
    // The notch that lands on a boundary belongs to the roll. It arms the
    // tail; it is not the first half of the pair.
    if (towardEnd && !wasAtEnd && albumListAtEnd())
        albumPagerWheel(albumPager_, delta, steadyMs(), true);
    else if (!towardEnd && !wasAtStart && trackScrollY_ <= 0 && prevDisc)
        albumPagerWheel(albumPager_, delta, steadyMs(), true);
    else if (!albumListAtEnd() && trackScrollY_ > 0)
        albumPager_ = {};
}

void PlayerWindow::openAlbumView(int albumIdx) {
    selectedAlbumIdx_ = albumIdx;
    trackPanelOpen_ = true;
    albumWorld_ = AlbumWorld::Album;
    trackScrollY_ = 0;
    trackRowScroll_ = {};
    artistScrollY_ = 0;
    artistRowScroll_ = {};
    artistLeaveCue_ = false;
    albumPagerArmed_ = false;
    albumDiscIndex_ = 0;
    albumDiscCount_ = 1;
    albumScrollToEnd_ = false;
    albumPager_ = {};
    hoverTrackIdx_ = -1;

    // The album view belongs to the section that CONTAINS this release, and it
    // is reached from places that know nothing about the sidebar: the "other
    // versions" strip, and onPlay() retargeting the page at whatever started.
    // Without this, leaving the view dropped the listener into whichever
    // section happened to be selected before — a single playing under Remixes
    // put them back in Remixes, a section its own album is not in. Realigning
    // here means Escape always lands where the album actually lives.
    if (albumIdx >= 0 && albumIdx < (int)albums_.size()) {
        auto want = (AlbumTypeFilter)(int)albums_[albumIdx].releaseType;
        if (navSection_ != NavSection::Albums || albumTypeFilter_ != want) {
            navSection_      = NavSection::Albums;
            albumTypeFilter_ = want;
            rebuildGridIndices();
            gridScrollY_ = 0;
        }
    }
    // Layout first: loadTrackPanelArtTexture() sizes its texture from
    // rcTrackPanel_, which recalcLayout() just grew to the full page.
    recalcLayout();
    loadTrackPanelArtTexture(albumIdx);
    loadAlbumViewContent(albumIdx);
    invalidate();
}

std::string PlayerWindow::artistImagePathFor(int albumIdx) const {
    if (albumIdx < 0 || albumIdx >= (int)albums_.size()) return {};
    const Album& a = albums_[albumIdx];
    fsys::path albumDir;
    if (!a.tracks.empty())       albumDir = fsys::u8path(a.tracks[0].filePath).parent_path();
    else if (!a.artPath.empty()) albumDir = fsys::u8path(a.artPath).parent_path();
    if (albumDir.empty()) return {};

    // Same two sources, in the same order, as loadAlbumViewContent().
    if (StreamerDb* sdb = streamerDbForAlbumDir(albumDir.u8string()))
        if (auto info = sdb->artistInfoForAlbum(a.name))
            if (!info->imagePath.empty()) return info->imagePath;
    fsys::path artistDir = albumDir.parent_path();
    if (artistDir.filename().u8string() == "Singles")
        artistDir = artistDir.parent_path();
    if (artistDir.empty()) return {};
    return resolveArtPath(artistDir.u8string());
}

// The size the album-view artist photo is decoded to AND drawn at (one value,
// kept in sync by both callers). It is what made the photo not look washed out:
// decode at the size it is actually drawn, and WITHOUT mips — art_texture.hh
// spells out the trap (a ratio under 1:1 pulls in a blurrier mip level and a
// fixed 256 was too small for a 4x display; space() scales with resolution).
int PlayerWindow::artistImageTargetSize() const {
    // One and a half times the sleeve this panel would draw, and never
    // wider than the padded content. Draw may still shrink it to leave
    // the name on screen; decoding at this size keeps that blit at 1:1
    // or smaller.
    const int panelW = std::max(0, rcTrackPanel_.right - rcTrackPanel_.left);
    const float pad = metrics_.space(SP_XL);
    const float inner = std::max(0.0f, (float)panelW - pad * 2.0f);
    float hero = (float)albumViewArtTargetSize() * 1.5f;
    if (inner > 0.0f) hero = std::min(hero, inner);
    return std::max(64, (int)hero);
}

// Request the album-view artist photo at `path`, asynchronously — the photo is
// decoded on the existing art-worker pool so a huge artist.jpg cannot stall the
// UI thread when the album view opens. Single-slot semantics (see the members
// in player_view.hh): the most recent request is the one shown; cache reuse
// lives here so loadAlbumViewContent() stays a plain call.
//
// The async artist jobs share the grid-cover pool and its ArtDecoded delivery
// (kArtistArtKey routes the result to artistImgTex_ rather than the grid cache
// in onArtDecoded), which are both already wired on every platform including
// Android — nothing here is platform-specific.
void PlayerWindow::requestArtistImage(const std::string& path, int targetSize) {
    artistImgPath_ = path;                 // source file, for ArtWindow's viewer
    artistImgRequestPath_ = path;          // what a delivered result must match

    // Cache hit: the photo we want is already the texture we hold, at
    // least as large as this draw. A smaller texture would be scaled up.
    if (artistImgTex_ != kInvalidTexture && artistImgCachePath_ == path
        && artistImgCachePx_ + 2 >= targetSize)
        return;

    // Spawn the shared pool on first ask, exactly like grid covers do — and
    // only if we have a renderer. Lazy so a session that never opens an album
    // view never pays for threads; the pool cap and rationale are the ones
    // getGridArtTexture() documents.
    if (!renderer_) {
        // No renderer (surface gone, e.g. the album view open while the app is
        // backgrounded): nothing to upload into. artistImgRequestPath_ was set
        // above, so onSurfaceRecreated() re-requests this when a surface
        // exists again. NOT pushed to the pool — a job decoding with no
        // renderer to receive it is a wasted decode.
        return;
    }
    ensureArtDecodeThreads();

    // One pending artist job at a time (the single slot), so re-opening the
    // same album doesn't pile up duplicate decodes while the first is in flight.
    if (artDecodePending_.count(kArtistArtKey)) return;
    {
        std::lock_guard<std::mutex> lk(artDecodeMu_);
        artDecodeQueue_.push_back({kArtistArtKey, path, targetSize, targetSize,
                                   ImageFit::kPerAxis, artCacheGen_.load()});
    }
    artDecodePending_.emplace(kArtistArtKey, 1);
    artDecodeCv_.notify_one();
}

// Request the fullscreen art scene's texture, asynchronously. Same shape and
// rationale as requestArtistImage: the source is frequently a multi-megabyte
// JPEG and the decode resamples to the DISPLAY box (kContain — from the ORIGINAL
// file, never the thumbnail), so a synchronous decode would freeze the UI at the
// exact moment the listener asks to see the art at its best. The scene shows
// nothing (drawArtOverlay's "No artwork" fallback doubles as the pending blank)
// until onArtDecoded swaps the full-res texture in.
//
// Called from drawArtOverlay on EVERY frame the scene is visible, so it must be
// idempotent: no work once the resolved texture already matches the current
// path and box, and no duplicate job while one is in flight. Two callers rely
// on that: the ordinary open (draw repeats until onArtDecoded lands) and the
// gapless follow (applyTrackMetadata changes overlayArtPath_ mid-scene — the
// path check misses, so the new cover is requested next frame).
void PlayerWindow::requestOverlayArtTexture(int boxW, int boxH) {
    if (!renderer_ || overlayArtPath_.empty() || boxW <= 0 || boxH <= 0) return;
    // Resolved and still current: the per-frame draw is a no-op. The texture
    // may be kInvalidTexture when the decode failed — remembering THAT as
    // "done" is what stops a doomed job being re-requested every frame.
    if (overlayArtTexPath_ == overlayArtPath_ &&
        overlayArtReqW_ == boxW && overlayArtReqH_ == boxH)
        return;
    // Skip the same decode twice — the single slot: while one is in flight,
    // returning early here keeps a fresh draw from stacking a second job.
    if (artDecodePending_.count(kOverlayArtKey)) return;
    overlayArtRequestPath_ = overlayArtPath_;
    overlayArtReqW_ = boxW; overlayArtReqH_ = boxH;
    {
        std::lock_guard<std::mutex> lk(artDecodeMu_);
        artDecodeQueue_.push_back({kOverlayArtKey, overlayArtPath_, boxW, boxH,
                                   ImageFit::kContain, artCacheGen_.load()});
    }
    artDecodePending_.emplace(kOverlayArtKey, 1);
    artDecodeCv_.notify_one();
}

void PlayerWindow::loadAlbumViewContent(int albumIdx) {
    albumDescText_.clear();
    artistBioText_.clear();
    albumDescLines_.clear();
    artistBioLines_.clear();
    albumCredits_.clear();
    creditSpans_.clear();
    albumTextWrapW_ = -1.0f;
    if (artistImgTex_ != kInvalidTexture) {
        renderer_->destroy_texture(artistImgTex_);
        artistImgTex_ = kInvalidTexture;
    }
    // The request moves on with the album. Cleared BEFORE resolving the new
    // album's artist so a stale in-flight decode for the artist we are leaving
    // cannot match the new request (onArtDecoded checks artistImgRequestPath_).
    artistImgRequestPath_.clear();
    artistImgCachePath_.clear();
    artistImgCachePx_ = 0;
    artistImgPath_.clear();
    rcArtistImg_ = {};
    // The strip belongs to the album being left; clearing the hover too keeps
    // a stale highlight from landing on whichever tile inherits that slot.
    rcVariantTiles_.clear();
    hoverVariantIdx_ = -1;
    if (albumIdx < 0 || albumIdx >= (int)albums_.size()) return;
    const Album& a = albums_[albumIdx];

    // Composer, label, performer, and the rest, from the files themselves.
    // The downloader's label and copyright are added below when it has them.
    std::vector<std::string> creditTags;
    readAlbumCreditTags(a.tracks, creditTags);

    // Album folder from the tracks (fallback: the cover file's folder).
    fsys::path albumDir;
    if (!a.tracks.empty())      albumDir = fsys::u8path(a.tracks[0].filePath).parent_path();
    else if (!a.artPath.empty()) albumDir = fsys::u8path(a.artPath).parent_path();
    if (albumDir.empty()) {
        albumCredits_ = credits::fromTags(creditTags);
        return;
    }

    albumDescText_ = loadSidecarText(albumDir, { "desc", "info", "about" });

    // Prefer a .streamer/library.db owning this album (Album::name is that
    // DB's albums.id primary key) — the current downloader layout, where the
    // album folder's parent is a country code, not a per-artist folder, and
    // the database sits at the top of the downloader's own tree wherever that
    // happens to be relative to our music root.
    bool gotFromStreamer = false;
    if (StreamerDb* sdb = streamerDbForAlbumDir(albumDir.u8string())) {
        if (auto info = sdb->artistInfoForAlbum(a.name)) {
            if (!info->bioText.empty()) {
                // Bio text sidecars from this downloader are HTML fragments
                // (e.g. "<p>...</p>"), same as the legacy bio.html convention.
                bool looksHtml = info->bioText.find('<') != std::string::npos;
                artistBioText_ = looksHtml ? stripHtmlToPlain(info->bioText) : info->bioText;
            }
            if (!info->imagePath.empty())
                requestArtistImage(info->imagePath, artistImageTargetSize());
            // "From the streamer" is decided by whether the downloader HAS an
            // image, not by whether it has decoded yet — the decode went async,
            // so at this instant the texture is usually still invalid, but the
            // legacy sidecar folder must not take over a library that owns one.
            gotFromStreamer = !info->bioText.empty() || !info->imagePath.empty();
        }
        if (auto meta = sdb->albumInfoForAlbum(a.name)) {
            if (!meta->label.empty())
                creditTags.push_back("LABEL=" + meta->label);
            if (!meta->copyright.empty())
                creditTags.push_back("COPYRIGHT=" + meta->copyright);
        }
    }

    // Fallback: legacy sidecar convention — artist folder is one level up
    // (two for Singles/<Title> layouts) — for libraries with no .streamer db.
    if (!gotFromStreamer) {
        fsys::path artistDir = albumDir.parent_path();
        if (artistDir.filename().u8string() == "Singles")
            artistDir = artistDir.parent_path();
        if (!artistDir.empty()) {
            artistBioText_ = loadSidecarText(artistDir, { "bio" });
            std::string artistImg = resolveArtPath(artistDir.u8string());
            if (!artistImg.empty())
                requestArtistImage(artistImg, artistImageTargetSize());
        }
    }
    albumCredits_ = credits::fromTags(creditTags);
}

// The downloader library that owns this album folder, or nullptr.
//
// It WALKS UP from the album rather than probing down from the music root,
// because those are not the same directory and the difference is not fixed.
// The downloader's contract places library.db at the top of its OWN tree
// (<download_dir>/.streamer/library.db); where that tree sits relative to a
// music root is the listener's filing, not the format. On this desktop they
// coincide; on the phone the library is one level below the root, and the
// old "root, or one above root" probe therefore looked away from it and
// silently dropped every artist bio and photo. Album descriptions kept
// working the whole time — they are a sidecar INSIDE the album folder — so
// the page looked half-populated rather than broken, which is why this
// survived so long.
//
// UI THREAD ONLY. See streamerDbs_ for why that is load-bearing.
StreamerDb* PlayerWindow::streamerDbForAlbumDir(const std::string& albumDir) const {
    if (albumDir.empty()) return nullptr;

    // The root that contains this album — longest match, since one root may
    // sit inside another. It is the walk's bound and nothing else.
    std::string root;
    for (const std::string& r : musicRoots_)
        if (albumDir.rfind(r, 0) == 0 && r.size() > root.size()) root = r;
    if (root.empty()) return nullptr;

    for (const std::string& dir : streamerSearchPath(albumDir, root)) {
        auto it = streamerDbs_.find(dir);
        if (it != streamerDbs_.end())
            return it->second.isOpen() ? &it->second : nullptr;

        StreamerDb sdb;
        if (!sdb.openAt(dir)) continue;   // not this one — keep climbing
        printf("[Streamer] library.db at %s\n", dir.c_str());
        fflush(stdout);
        auto [pos, _] = streamerDbs_.emplace(dir, std::move(sdb));
        return &pos->second;
    }

    // Said once per root, not once per album: a library with no downloader
    // metadata is an ordinary library, and this must not become noise. It is
    // still worth saying at all — the absence of a file was invisible before,
    // and finding that out cost a database pull and a live logcat.
    if (streamerMissLogged_.insert(root).second) {
        printf("[Streamer] no .streamer/library.db at or under %s\n", root.c_str());
        fflush(stdout);
    }
    return nullptr;
}

void PlayerWindow::loadTransportArtTexture(const std::string& artPath) {
    // Recorded FIRST and unconditionally, because it is the CPU-side fact —
    // which cover the transport is showing — and everything below it is GPU
    // work that may not be possible right now. onSurfaceRecreated() reads it.
    transportArtPath_ = artPath;
    // The texture and the cover colors are separate caches. A hit on the
    // texture used to return before any pixels were available; Dynamic still
    // needs those pixels the first time this path is seen.
    const bool texHit = !artPath.empty()
        && transportArtTexPath_ == artPath
        && transportArtTex_ != kInvalidTexture;
    // A sample that was not ready (a 1×1 box before layout, a transparent
    // file) must not stick. The next decode of this path tries again.
    bool colorHit = artPath.empty();
    if (!colorHit) {
        auto it = coverColors_.find(artPath);
        colorHit = it != coverColors_.end() && it->second.ready;
    }
    if (texHit && colorHit) return;
    if (!texHit) {
        if (renderer_ && transportArtTex_ != kInvalidTexture)
            renderer_->destroy_texture(transportArtTex_);
        transportArtTex_ = kInvalidTexture;
        transportArtTexPath_ = artPath;
        // Single choke point for "the now-playing art changed" (onPlay, gapless
        // boundary flips via applyTrackMetadata) — keep the fullscreen art
        // window in sync while it's open. Which picture it wants depends on what
        // it was opened to show: the album cover, or the ARTIST behind the track
        // now playing (resolved live, since the playing album may not be the one
        // whose page is open).
        if (artWin_.isVisible()) {
            std::string img = artWinShowsArtist_ ? artistImagePathFor(displayAlbum_)
                                                 : artPath;
            if (!img.empty()) artWin_.updateImage(img);
        }
        // The in-app scene follows the same way, and for the same reason — it is
        // showing the record that is PLAYING, so a gapless boundary onto another
        // album has to move it. Only the album-cover case: the artist scene is
        // pinned to the page it was opened from.
        if (overlay_ == ContentOverlay::AlbumArt && !artWinShowsArtist_ &&
            !artPath.empty() && artPath != overlayArtPath_) {
            overlayArtPath_ = artPath;
            invalidate();   // ensureOverlayArtTexture() reloads on the next draw
        }
    }
    // NO RENDERER, NO TEXTURE — and this is not a corner case on Android, it
    // is every track boundary that happens while the listener is somewhere
    // else. APP_CMD_TERM_WINDOW fires the moment the app leaves the screen and
    // onSurfaceLost() destroys the Renderer, but the music does not stop: the
    // foreground service exists precisely so it does not. This function is
    // called from applyTrackMetadata(), which a gapless boundary reaches
    // through onTimer() with no drawing involved at all. The upload below is
    // skipped without a renderer; the color sample is CPU-side and still runs.
    // The picture comes back in onSurfaceRecreated().
    if (artPath.empty()) return;
    // One decode serves the thumbnail and the cover-color cache. The GPU
    // texture is not read back. mips stay on: this thumbnail is the size it
    // is drawn at, and createTextureFromImageFile used the same default.
    int targetW = rcTransportArt_.right - rcTransportArt_.left;
    int targetH = rcTransportArt_.bottom - rcTransportArt_.top;
    if (targetW < 1) targetW = 1;
    if (targetH < 1) targetH = 1;
    FileByteReader reader;
    std::vector<uint8_t> bytes;
    if (!reader.read(artPath.c_str(), bytes) || bytes.empty()) return;
    DecodedImage img = decodeImageScaled(bytes.data(), bytes.size(),
                                         targetW, targetH, ImageFit::kPerAxis);
    if (img.rgba.empty() || img.w <= 0 || img.h <= 0) return;
    noteCoverColors(artPath, img.rgba.data(), img.w, img.h);
    if (!texHit && renderer_)
        transportArtTex_ = renderer_->create_texture(img.rgba.data(),
                                                     (uint32_t)img.w, (uint32_t)img.h,
                                                     /*mips=*/true);
}

// ── Hit testing ──────────────────────────────────────────────────────────────

// Does this text contain what was typed? ONE definition, shared with the
// suggestions, and it is facets::normalize() on both sides.
//
// This used to be a byte-comparing containsNoCase() local to this file, which
// left the box behaving as two different searches: typing "bjork" OFFERED
// Björk as a chip and simultaneously filtered the grid to nothing, because the
// suggestion path folds accents and the grid path did not. The normalized
// needle is computed once per rebuild by the caller — never per album.
static bool nameContains(const std::string& hay, const std::string& needleNorm) {
    if (needleNorm.empty()) return true;
    return facets::normalize(hay).find(needleNorm) != std::string::npos;
}

void PlayerWindow::rebuildAlbumGroups() {
    albumGroups_ = groupAlbumVariants(albums_);
    albumGroupOf_.assign(albums_.size(), -1);
    for (int g = 0; g < (int)albumGroups_.size(); g++)
        for (int m : albumGroups_[g].members)
            albumGroupOf_[m] = g;

    // Rebuild the key → playable-copy index in the same pass, so it cannot be
    // stale while albums_ is fresh. A playlist is a list of trackKey()s and
    // several copies of the same music legitimately share one; the copy that
    // plays is the one on the album variantOutranks() prefers, which is the
    // very ranking the grid already uses to pick a group's tile. One rule, one
    // implementation.
    trackKeyIndex_.clear();
    trackKeyIndex_.reserve(albums_.size() * 12);
    for (int ai = 0; ai < (int)albums_.size(); ai++) {
        const Album& a = albums_[ai];
        for (int ti = 0; ti < (int)a.tracks.size(); ti++) {
            const std::string& key = a.tracks[ti].trackKey;
            if (key.empty()) continue;
            auto it = trackKeyIndex_.find(key);
            if (it == trackKeyIndex_.end()) {
                trackKeyIndex_.emplace(key, std::make_pair(ai, ti));
            } else if (it->second.first != ai &&
                       variantOutranks(a, albums_[it->second.first])) {
                // Better copy of the same music. The album-level comparison is
                // what decides: quality is a property of the release, not of
                // the one file, and comparing per track would let a single
                // odd-rate file drag a whole album's worth of history onto a
                // copy nobody wants to hear.
                it->second = std::make_pair(ai, ti);
            }
        }
    }
}

// The 2x2 mosaic a REMIX group's tile wears instead of one cover. Returns
// false when this album is not the primary of a multi-member remix group, so
// the caller falls back to the normal single-cover draw.
//
// Quadrant order is the group's own ranking (best first), reading left-to-
// right, top-to-bottom. Fewer than four members leave the remaining quadrants
// flat CLR_TILE_PLACEHOLDER — the tile's own background, so an empty quadrant
// reads as absence rather than as a broken image. MORE than four replaces the
// LAST quadrant with a fade into CLR_TILE_MORE_GREEN: three covers plus "and
// there is more", rather than an arbitrary fourth cover pretending to be the
// whole set.
bool PlayerWindow::drawVariantMosaic(Canvas& canvas, int albumIdx,
                                     float x, float y, float a) {
    if (albumIdx < 0 || albumIdx >= (int)albums_.size()) return false;
    if (albums_[albumIdx].releaseType != Album::ReleaseType::Remix) return false;
    if (albumIdx >= (int)albumGroupOf_.size()) return false;
    int g = albumGroupOf_[albumIdx];
    if (g < 0 || g >= (int)albumGroups_.size()) return false;
    const AlbumGroup& grp = albumGroups_[g];
    if (grp.members.size() < 2) return false;      // nothing to mosaic
    if (grp.primary != albumIdx) return false;     // only the tile draws it

    const int   n    = (int)grp.members.size();
    const float half = a * 0.5f;
    // The last quadrant becomes the "and more" fade once the group outgrows
    // the four slots. At exactly four, all four are covers.
    const bool  overflow = n > 4;
    const int   covers   = overflow ? 3 : std::min(n, 4);

    for (int q = 0; q < 4; q++) {
        float qx = x + (q % 2) * half;
        float qy = y + (q / 2) * half;
        if (q < covers) {
            // Half-size decode, not the full tile texture scaled down: there
            // is no mip chain here (see onArtDecoded), so a 2:1 minification
            // would alias. See getGridArtTexture's sizeClass.
            TextureHandle tex = getGridArtTexture(grp.members[q], ArtHalf);
            if (tex != kInvalidTexture) {
                canvas.imageFg(tex, qx, qy, half, half);
                continue;
            }
            // Not decoded yet (or no cover at all): the placeholder below.
        }
        if (q == 3 && overflow) {
            canvas.rectGradient(qx, qy, half, half,
                                toColor(CLR_TILE_PLACEHOLDER),
                                toColor(CLR_TILE_MORE_GREEN),
                                Canvas::GradientDir::Vertical);
        } else {
            canvas.rect(qx, qy, half, half, toColor(CLR_TILE_PLACEHOLDER));
        }
    }
    return true;
}

std::vector<int> PlayerWindow::otherVariantsOf(int albumIdx) const {
    std::vector<int> out;
    if (albumIdx < 0 || albumIdx >= (int)albumGroupOf_.size()) return out;
    int g = albumGroupOf_[albumIdx];
    if (g < 0 || g >= (int)albumGroups_.size()) return out;
    for (int m : albumGroups_[g].members)
        if (m != albumIdx) out.push_back(m);
    return out;
}

void PlayerWindow::rebuildGridIndices() {
    gridIndices_.clear();
    gridIndices_.reserve(albumGroups_.size());
    // Normalized ONCE for the whole rebuild — see nameContains().
    const std::string queryNorm = facets::normalize(searchQuery_);
    // One tile per GROUP, not per album — the group's best member represents
    // it (see rebuildAlbumGroups). The filter reads that member, since it is
    // what gets drawn.
    for (const AlbumGroup& grp : albumGroups_) {
        int i = grp.primary;
        if (i < 0 || i >= (int)albums_.size()) continue;
        const Album& a = albums_[i];
        if ((int)a.releaseType != (int)albumTypeFilter_) continue;
        // Both filters match on ANY member of the group. Without this,
        // grouping would HIDE results: a track title that only exists on the
        // variant sitting behind the tile would stop finding its own album.
        if (!searchChips_.empty()) {
            bool hit = false;
            for (size_t mi = 0; !hit && mi < grp.members.size(); mi++)
                hit = facets::matches(albums_[grp.members[mi]], searchChips_);
            if (!hit) continue;
        }
        if (!queryNorm.empty()) {
            bool hit = false;
            for (size_t mi = 0; !hit && mi < grp.members.size(); mi++) {
                const Album& m = albums_[grp.members[mi]];
                hit = nameContains(m.displayName, queryNorm) ||
                      nameContains(m.artist, queryNorm);
                for (size_t t = 0; !hit && t < m.tracks.size(); t++)
                    hit = nameContains(m.tracks[t].title, queryNorm);
            }
            if (!hit) continue;
        }
        gridIndices_.push_back(i);
    }

    // Within this filter: the artist you have the most of comes first, and
    // that artist's releases run from the oldest year. The names stay in
    // the data — search still reads them — and off the tile.
    std::vector<grid::ReleaseKey> orderKeys(albums_.size());
    for (int i : gridIndices_) {
        if (i < 0 || i >= (int)albums_.size()) continue;
        orderKeys[(size_t)i].artist = albums_[(size_t)i].artist;
        orderKeys[(size_t)i].year = facets::albumYear(albums_[(size_t)i]);
    }
    grid::orderByArtist(gridIndices_, orderKeys);
}

// ── Guided search ───────────────────────────────────────────────────────────

// The dropdown is a shortlist, not a catalogue. facets::suggest() already
// sorts reachable-first then by result size, so the rows that survive the cut
// are the ones worth offering; a longer list would cover the sidebar's nav.
static constexpr size_t kMaxSuggestRows = 8;

void PlayerWindow::refreshSuggestions() {
    // The one funnel every change to the query, the chips or the box's focus
    // goes through, which is why the empty-state cache is invalidated HERE
    // rather than at each of those call sites. The library changing is the
    // exception — nothing typed, so nothing refreshes — and onScanDone() marks
    // it itself.
    markSearchEmptyDirty();
    searchSuggest_.clear();
    searchSuggestSel_ = -1;
    if (!searchFocused_) return;
    // Suggestions come from the WHOLE library, not from the section currently
    // showing: asking for "1990s" while Singles is open is a question about
    // the library, and offering only what this tab holds would hide most of
    // the answer and report misleading counts.
    searchSuggest_ = facets::suggest(albums_, searchQuery_, searchChips_);
    if (searchSuggest_.size() > kMaxSuggestRows)
        searchSuggest_.resize(kMaxSuggestRows);
}

void PlayerWindow::acceptSuggestion(int i) {
    if (i < 0 || i >= (int)searchSuggest_.size()) return;
    // A disabled row is offered so the listener can SEE that the value exists
    // and learn what blocks it — accepting it would just empty the screen.
    if (!searchSuggest_[i].enabled) return;
    searchChips_.push_back(searchSuggest_[i].chip);
    searchQuery_.clear();          // the text became a chip; the box starts over
    refreshSuggestions();
    rebuildGridIndices();
    gridScrollY_ = 0;
    recalcLayout();                // the chip strip changes the grid's top edge
    invalidate();
}

void PlayerWindow::removeChip(int i) {
    if (i < 0 || i >= (int)searchChips_.size()) return;
    searchChips_.erase(searchChips_.begin() + i);
    refreshSuggestions();
    rebuildGridIndices();
    gridScrollY_ = 0;
    recalcLayout();
    invalidate();
}

facets::EmptyReason PlayerWindow::searchEmptyReason() const {
    facets::EmptyReason r = facets::explainEmpty(albums_, searchChips_);
    if (r.empty) return r;

    // The chips match something, yet the screen is empty — which normally
    // means the free text is aiming at an ATTRIBUTE rather than a name.
    // Typing "24" while 1990s is applied is a question about bit depth, and
    // answering it with «No matches for "24"» is technically true and useless:
    // the listener is left guessing whether they own no 24-bit at all.
    //
    // So if the suggestion row is already offering that very value and has it
    // blocked, explain THAT instead — the same sentence the listener would
    // have got by accepting it.
    for (const facets::Suggestion& s : searchSuggest_) {
        if (s.enabled) continue;
        std::vector<facets::Chip> probe = searchChips_;
        probe.push_back(s.chip);
        facets::EmptyReason why = facets::explainEmpty(albums_, probe);
        if (why.empty) return why;
    }
    return {};
}

int PlayerWindow::gridHitTest(int x, int y) const {
    if (trackPanelOpen_) return -1;  // grid is hidden behind the album view
    // The Playlists section stands on the SAME geometry (see
    // playlistTileHitTest), so without this a click meant for a playlist tile
    // would resolve to whichever album occupies that cell in the section that
    // is not showing — including from onLButtonDblClk, which hit-tests the
    // grid directly rather than going through the section dispatch.
    if (navSection_ == NavSection::Playlists) return -1;
    if (x < rcGrid_.left || x >= rcGrid_.right || y < rcGrid_.top || y >= rcGrid_.bottom)
        return -1;
    int tileStepX = gridStepX_;
    int tileStepY = gridStepY_;

    int col = (x - rcGrid_.left - gridPadXpx_) / tileStepX;
    int row = (y - rcGrid_.top - gridPadYpx_ + gridScrollY_) / tileStepY;
    if (col < 0 || col >= gridCols_ || row < 0) return -1;
    int idx = row * gridCols_ + col;
    if (idx >= (int)gridIndices_.size()) return -1;

    // Only the artwork itself is a target — the gaps, the text block below,
    // and the cell margins are dead space. Same art-position math as the
    // grid draw block in drawFrame().
    int artX = rcGrid_.left + gridPadXpx_ + col * tileStepX + (tileStepX - gridArtSize_) / 2;
    int artY = rcGrid_.top + gridPadYpx_ + row * tileStepY - gridScrollY_;
    if (x < artX || x >= artX + gridArtSize_ ||
        y < artY || y >= artY + gridArtSize_) return -1;

    return gridIndices_[idx];  // real albums_ index (search-filtered mapping)
}

// Portable PtInRect replacement — left/top inclusive, right/bottom exclusive
// (same semantics PtInRect always had).
static bool ptInRect(const LayoutRect& r, int x, int y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// Row index at (x,y) among the rows widgets::drawScrollList cached last frame,
// or -1 if none. Replaces panels::hitTestRows: the visible-row rects the widget
// returns already encode scroll offset and off-screen clipping.
static int hitTestListRows(const std::vector<widgets::ListRow>& rows, int x, int y) {
    for (auto& r : rows)
        if (r.rect.contains((float)x, (float)y)) return r.index;
    return -1;
}
static int hitTestListRows(const std::vector<panels::TerminusListRow>& rows, int x, int y) {
    for (auto& r : rows)
        if (x >= r.rect.left && x < r.rect.right && y >= r.rect.top && y < r.rect.bottom)
            return r.index;
    return -1;
}

int PlayerWindow::trackPanelHitTest(int x, int y) const {
    if (!trackPanelOpen_ || settingsOpen_) return -1;
    if (albumWorld_ != AlbumWorld::Album) return -1;
    if (x < trackListLeft_ || x >= trackListRight_) return -1;
    if (y < rcAlbumList_.top + albumDiscStickyH_ || y >= rcAlbumList_.bottom) return -1;
    if (selectedAlbumIdx_ < 0 || selectedAlbumIdx_ >= (int)albums_.size()) return -1;
    if (trackRowTop_.size() != albums_[selectedAlbumIdx_].tracks.size()) return -1;
    // trackRowTop_ holds each row's scroll-0 window Y (written by the album
    // view draw block); rows scroll with the page. A linear scan — album track
    // counts are in the dozens, and this runs once per mouse event.
    for (int i = 0; i < (int)trackRowTop_.size(); i++) {
        if (trackRowTop_[i] < 0) continue;
        int top = trackRowTop_[i] - trackScrollY_;
        if (y >= top && y < top + trackRowHeight_) return i;
    }
    return -1;
}

// Album index of the "OTHER VERSIONS" thumbnail at (x,y), or -1. The rects
// were recorded by the album view's draw block, already clipped to the
// visible band and already scroll-adjusted — unlike trackRowTop_, which
// stores scroll-0 positions — so this is a plain containment test.
int PlayerWindow::variantTileHitTest(int x, int y) const {
    if (!trackPanelOpen_ || settingsOpen_) return -1;
    if (albumWorld_ != AlbumWorld::Album) return -1;
    for (const auto& [rc, albumIdx] : rcVariantTiles_)
        if (ptInRect(rc, x, y)) return albumIdx;
    return -1;
}

// One hit-test, shared with Android (bar_a.cc), translated back into the
// integer vocabulary the rest of this file already speaks. The rects and the
// order they are tested in live beside the drawing that used them, which is
// what stops the two from disagreeing about where row 3 is.
int PlayerWindow::sidebarHitTest(int x, int y) const {
    return pickToSidebarHit(barAHitTest(barAModel(), x, y));
}

int PlayerWindow::transportBtnHitTest(int x, int y) const {
    if (ptInRect(rcBtnPrev_, x, y)) return 0;
    if (ptInRect(rcBtnPlay_, x, y)) return 1;
    if (ptInRect(rcBtnNext_, x, y)) return 2;
    return -1;
}

int PlayerWindow::settingsHitTest(int x, int y) const {
    if (ptInRect(rcSettingsAddFolder_, x, y)) return 0;
    if (ptInRect(rcSettingsManage_, x, y)) return 1;
    if (ptInRect(rcSettingsAudio_, x, y)) return 2;
    if (ptInRect(rcSettingsEq_, x, y)) return 3;
    if (ptInRect(rcSettingsInterface_, x, y)) return 4;
    if (ptInRect(rcSettingsThemes_, x, y)) return 5;
    if (ptInRect(rcSettingsBitperfect_, x, y)) return 6;
    return -1;
}

// ── Mouse handling ───────────────────────────────────────────────────────────

void PlayerWindow::onMouseMove(int x, int y) {
    if (activePanel_ != SettingsPanel::None) { onPanelMouseMove(x, y); return; }
#ifdef _WIN32
    // Win32 doesn't generate a "mouse left the window" event unless you ask
    // for it per-move; Wayland's wl_pointer.leave is unconditional (LinuxHost
    // calls onMouseLeave() straight from that), so there's nothing to arm there.
    if (!mouseTracking_) {
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, host_->nativeHandle(), 0 };
        TrackMouseEvent(&tme);
        mouseTracking_ = true;
    }
#endif

    // Scene hover. The art scene has no controls at all any more, so there is
    // nothing here for it — only the signal chain's Close.
    if (!settingsOpen_ && overlay_ == ContentOverlay::SignalChain) {
        bool hc = ptInRect(rcScClose_, x, y) != 0;
        if (hc != hoverScClose_) { hoverScClose_ = hc; invalidate(); }
    }

    if (!settingsOpen_ && overlay_ == ContentOverlay::EqSwitcher) {
        const bool hc = ptInRect(rcEsClose_, x, y) != 0;
        int hr = -1;
        if (ptInRect(rcEsContent_, x, y))
            for (size_t i = 0; i < esRows_.size(); i++)
                if (ptInRect(esRows_[i], x, y)) { hr = (int)i; break; }
        if (hc != hoverEsClose_ || hr != esHoverRow_) {
            hoverEsClose_ = hc;
            esHoverRow_   = hr;
            invalidate();
        }
    }

    // Chip / suggestion hover. Both lists are small and only exist while the
    // search is in use, so this runs before the rest rather than being folded
    // into a section-specific branch.
    {
        int oldChip = hoverChipIdx_, oldSugg = hoverSuggestIdx_;
        hoverChipIdx_ = hoverSuggestIdx_ = -1;
        for (size_t i = 0; i < suggestRects_.size(); i++)
            if (ptInRect(suggestRects_[i], x, y)) { hoverSuggestIdx_ = (int)i; break; }
        if (hoverSuggestIdx_ < 0)
            for (size_t i = 0; i < chipRects_.size(); i++)
                if (ptInRect(chipRects_[i], x, y)) { hoverChipIdx_ = (int)i; break; }
        if (oldChip != hoverChipIdx_ || oldSugg != hoverSuggestIdx_) invalidate();
    }

    int oldHoverAlbum = hoverAlbumIdx_;
    int oldHoverTrack = hoverTrackIdx_;
    int oldHoverVariant = hoverVariantIdx_;
    int oldHoverSidebar = hoverSidebarItem_;
    int oldHoverTransBtn = hoverTransportBtn_;
    int oldHoverSettings = hoverSettingsItem_;
    bool oldHoverExit = hoverSettingsExit_;
    bool oldHoverDsp = hoverDspBadge_;
    int oldPlRow = plHoverRow_, oldPlTile = plHoverTile_, oldPlTab = plHoverRangeTab_;

    hoverAlbumIdx_ = -1;
    hoverTrackIdx_ = -1;
    hoverVariantIdx_ = -1;
    hoverSidebarItem_ = -1;
    hoverTransportBtn_ = -1;
    hoverSettingsItem_ = -1;
    hoverSettingsExit_ = false;
    hoverDspBadge_ = false;
    // Cleared here with the rest, not inside the section's own hit-test, so a
    // pointer that leaves the content area for the sidebar drops this hover
    // too — the same reason every line above it is written this way.
    plHoverRow_ = plHoverTile_ = plHoverRangeTab_ = -1;

    if (ptInRect(rcSidebar_, x, y)) {
        hoverSidebarItem_ = sidebarHitTest(x, y);
    } else if (ptInRect(rcTransport_, x, y)) {
        hoverTransportBtn_ = transportBtnHitTest(x, y);
        hoverDspBadge_ = ptInRect(rcDspBadge_, x, y) != 0;
    } else if (trackPanelOpen_ && !settingsOpen_ && ptInRect(rcTrackPanel_, x, y)) {
        hoverVariantIdx_ = variantTileHitTest(x, y);
        // The strip lives below the track list, but a wide panel puts later
        // columns inside the list's x span — so the more specific rect wins,
        // the same way rcSearch_ beats the sidebar rows in cursorForPoint().
        hoverTrackIdx_   = hoverVariantIdx_ >= 0 ? -1 : trackPanelHitTest(x, y);
    } else if (ptInRect(rcGrid_, x, y)) {
        if (settingsOpen_) {
            // Exit sits in the header, inside the same content rect as the
            // rows. A point on it is not also a row.
            hoverSettingsExit_ = ptInRect(rcSettingsExit_, x, y) != 0;
            if (!hoverSettingsExit_)
                hoverSettingsItem_ = settingsHitTest(x, y);
        }
        else if (navSection_ == NavSection::Playlists)
            onPlaylistsMouseMove(x, y);
        else
            hoverAlbumIdx_ = gridHitTest(x, y);
    }

    bool changed = (plHoverRow_ != oldPlRow ||
                    plHoverTile_ != oldPlTile ||
                    plHoverRangeTab_ != oldPlTab ||
                    hoverAlbumIdx_ != oldHoverAlbum ||
                    hoverTrackIdx_ != oldHoverTrack ||
                    hoverVariantIdx_ != oldHoverVariant ||
                    hoverSidebarItem_ != oldHoverSidebar ||
                    hoverTransportBtn_ != oldHoverTransBtn ||
                    hoverSettingsItem_ != oldHoverSettings ||
                    hoverSettingsExit_ != oldHoverExit ||
                    hoverDspBadge_ != oldHoverDsp);
    if (changed)
        invalidate();

    applyCursorFor(x, y);
}

// Runs off the hover state onMouseMove just computed plus the few rects that
// are clickable without one (search box, artwork, prose column).
CursorShape PlayerWindow::cursorForPoint(int x, int y) const {
    // Typing surface first: it sits inside bar A, whose own cells are hands, so
    // the more specific rect has to win. Only while the field EXISTS, though —
    // closed, that same rect is the letter that opens it, and a text caret
    // over a button says the wrong thing about what a click will do.
    if (searchOpen_ && ptInRect(rcSearch_, x, y)) return CursorShape::Text;

    if (hoverSidebarItem_   >= 0) return CursorShape::Hand;
    if (hoverTransportBtn_  >= 0) return CursorShape::Hand;
    if (hoverDspBadge_)           return CursorShape::Hand;
    if (hoverTrackIdx_      >= 0) return CursorShape::Hand;
    if (hoverVariantIdx_    >= 0) return CursorShape::Hand;
    if (hoverAlbumIdx_      >= 0) return CursorShape::Hand;
    if (hoverSettingsItem_  >= 0) return CursorShape::Hand;
    if (settingsOpen_ && ptInRect(rcSettingsExit_, x, y)) return CursorShape::Hand;
    if (navSection_ == NavSection::Playlists && !settingsOpen_ &&
        (plHoverRow_ >= 0 || plHoverTile_ >= 0 || plHoverRangeTab_ >= 0))
        return CursorShape::Hand;

    // Inside a scene the whole content area is one click target (it closes),
    // so the whole content area gets the hand. The ART scene is different: it
    // took the whole window as a viewing surface, and a hand floating over a
    // picture tells the listener nothing they don't already know — the pointer
    // is hidden instead, the same policy ArtWindow applies to its window.
    if (!settingsOpen_ && overlay_ == ContentOverlay::AlbumArt)
        return CursorShape::Hidden;
    if (!settingsOpen_ && overlay_ != ContentOverlay::None && ptInRect(rcGrid_, x, y))
        return CursorShape::Hand;

    // Artwork opens the fullscreen view; the artist photo does too.
    if (transportArtTex_ != kInvalidTexture && ptInRect(rcTransportArt_, x, y))
        return CursorShape::Hand;
    if (rcArtistImg_.right > rcArtistImg_.left && ptInRect(rcArtistImg_, x, y))
        return CursorShape::Hand;

    // The prose column: not clickable, so NOT a hand — the text cursor says
    // "this is a page" without promising anything happens on click.
    if (trackPanelOpen_ && !settingsOpen_ &&
        rcAlbumText_.right > rcAlbumText_.left && ptInRect(rcAlbumText_, x, y))
        return CursorShape::Text;

    return CursorShape::Arrow;
}

void PlayerWindow::applyCursorFor(int x, int y) {
    lastMouseX_ = x;
    lastMouseY_ = y;
    applyCursor();
}

// The one place the pointer is set, used both by mouse moves (via
// applyCursorFor) and by the overlay open/close handlers — opening the art
// scene must hide the pointer without waiting for a move, and closing it must
// bring back whatever the point underneath asks for. cursorForPoint() is the
// only place the cursor is decided.
void PlayerWindow::applyCursor() {
    CursorShape want = cursorForPoint(lastMouseX_, lastMouseY_);
    if (want == lastCursor_) return;    // both hosts collapse repeats too
    lastCursor_ = want;
    host_->setCursor(want);
}

void PlayerWindow::onMouseLeave() {
    // Win32 arms WM_MOUSELEAVE per entry; the next move asks again. Every
    // other host ignores the flag. The highlight clear is the whole function.
    mouseTracking_ = false;

    // Every control that draws a hover. A finger lift, a cancelled gesture,
    // a stroke that became a scroll, and a pointer leaving the window all
    // arrive here, and all of them mean there is nothing under a pointer.
    //
    // The music-page set used to be the whole clear. A Settings row, a chip,
    // a theme, an EQ profile, the signal-chain close — anything not in it —
    // stayed grey after the finger had slid off and lifted, until the next
    // contact happened to move the pointer. The same stuck letter the
    // sidebar showed. A new hover flag that is not dropped here sticks the
    // same way.
    bool lit = false;
    auto dropI = [&](int& v)  { if (v != -1) { v = -1; lit = true; } };
    auto dropB = [&](bool& v) { if (v)       { v = false; lit = true; } };

    dropI(hoverAlbumIdx_);
    dropI(hoverTrackIdx_);
    dropI(hoverVariantIdx_);
    dropI(hoverSidebarItem_);
    dropI(hoverTransportBtn_);
    dropI(hoverSettingsItem_);
    dropB(hoverSettingsExit_);
    dropB(hoverDspBadge_);
    dropI(hoverChipIdx_);
    dropI(hoverSuggestIdx_);
    dropB(hoverScClose_);
    dropB(hoverEsClose_);
    dropI(esHoverRow_);
    dropI(plHoverRow_);
    dropI(plHoverTile_);
    dropI(plHoverRangeTab_);

    dropI(mfHoverRow_);
    dropB(mfHoverClose_);
    dropB(mfHoverRemove_);

    dropI(asHoverBackendRow_);
    dropI(asHoverDeviceRow_);
    dropI(asHoverBtCodecRow_);
    dropB(asHoverBtRate_);
    dropB(asHoverBtBits_);
    dropB(asHoverBtQuality_);
    dropB(asHoverBtEnable_);
    dropB(asHoverBtForget_);
#ifdef _WIN32
    dropI(asHoverModeRow_);
#endif
    dropB(asHoverClose_);
    dropB(asHoverApply_);

    dropI(eqHoverRow_);
    dropB(eqHoverClose_);
    dropB(eqHoverAssign_);
    dropB(eqHoverClear_);
    dropB(eqHoverTabRecommended_);
    dropB(eqHoverTabAll_);
    dropB(eqHoverTabMine_);
    dropB(eqHoverPin_);
    dropB(eqHoverRemove_);

    dropI(fpHoverRow_);
    dropB(fpHoverClose_);
    dropB(fpHoverSelect_);

    dropB(isHoverClose_);
    dropI(isHoverRow_);
    dropB(thHoverClose_);
    dropB(thHoverMode_);
    dropB(thHoverImport_);
    dropI(thHoverRow_);
    dropI(thHoverPlus_);

    if (lit) invalidate();
}

// The press ARMS the click and does nothing else — see the declaration for
// why. Hover has already been updated by the host's own onMouseMove. On a
// touch screen that move is synthesised at contact and again for every
// sample while the stroke is still a tap, so what is under the finger is
// already lit — and a slide off the control has already unlit it — by the
// time this runs. The lift drops the highlight through onMouseLeave; this
// function does not, because on the desktop the cursor is still there.
void PlayerWindow::onLButtonDown(int x, int y) {
    pressX_ = x;
    pressY_ = y;
    pressArmed_ = true;
}

// The release FIRES it, at the point the press landed rather than the point
// the finger left: a click belongs to what was pressed, and on glass the two
// are never quite the same pixel.
void PlayerWindow::onLButtonUp(int x, int y) {
    if (!pressArmed_) return;
    pressArmed_ = false;

    // The stroke moved. On Android a scroll has already disarmed this through
    // onMouseWheel, so what this catches is the case that produces no wheel at
    // all — a sideways drag, and every desktop drag, where the button is held
    // and the pointer travels without the wheel ever turning. Authored units,
    // so the distance means the same thing on a 27-inch monitor as on a phone.
    const int slop = (int)metrics_.space(12.0f);
    if (std::abs(x - pressX_) > slop || std::abs(y - pressY_) > slop) return;

    handleClick(pressX_, pressY_);
}

void PlayerWindow::handleClick(int x, int y) {
    if (activePanel_ != SettingsPanel::None) { onPanelClick(x, y); return; }

    // ── The artwork scene owns the window, so it is tested FIRST ──────────
    // (see onLButtonDblClk for why a single tap no longer closes it)
    // Unlike every other scene, this one is not rect-gated to the content
    // area: it took the whole window and neither bar was drawn. Testing the
    // transport first — as the signal chain rightly does — would fire the
    // play button and the DSP badge through a picture, off rects that describe
    // a bar nobody can see. So it intercepts everything, which makes it the
    // one scene that behaves like a panel while it is up. It SWALLOWS the tap
    // and does nothing: closing is a double tap, handled in onLButtonDblClk.
    if (!settingsOpen_ && overlay_ == ContentOverlay::AlbumArt) return;

    // The suggestion dropdown is tested FIRST: it floats over the nav rows,
    // so without this a click meant for "1990s" would land on whichever
    // section happens to sit underneath and change the view instead.
    for (size_t i = 0; i < suggestRects_.size(); i++) {
        if (ptInRect(suggestRects_[i], x, y)) { acceptSuggestion((int)i); return; }
    }
    // Clicking a chip takes it back — the query is a row of undoable choices.
    for (size_t i = 0; i < chipRects_.size(); i++) {
        if (ptInRect(chipRects_[i], x, y)) { removeChip((int)i); return; }
    }

    // Search box focus: clicking it starts typing; clicking anywhere else
    // releases focus (the query itself stays, still filtering).
    {
        const bool wasFocused = searchFocused_;
        // Only while the field EXISTS. When search is closed that same rect is
        // the Find cell that opens it, and focusing an absent field would arm
        // the suggestion row with nowhere to draw it.
        searchFocused_ = searchOpen_ && ptInRect(rcSearch_, x, y) != 0;

        // An EMPTY search -- no text, no chips -- closes when the tap lands
        // anywhere else. Opening search by mistake used to cost a trip to the
        // close cell at the far end; now it costs nothing. A search holding
        // anything stays open: a stray tap never discards what was typed.
        if (searchOpen_ && !searchFocused_ && searchQuery_.empty() && searchChips_.empty()) {
            closeSearch();
            // closeSearch() re-laid out bar A (the letters are back) and the
            // grid (the chip strip is gone) under the finger, so this tap is
            // spent on closing -- except where nothing moved: the transport,
            // and Settings, pinned at the near end in every state.
            if (!ptInRect(rcBarB_, x, y) && !ptInRect(rcNavSettings_, x, y)) return;
        } else if (searchFocused_ != wasFocused) {
            syncKeyboard();   // a phone has no keyboard until this box asks
            // Focus decides whether the suggestion row exists at all, so the
            // list is rebuilt on both edges: filled on focus (offering the
            // whole menu before a single letter is typed), dropped on blur.
            // recalcLayout() follows because that row occupies real space —
            // the grid's top edge moves with it.
            refreshSuggestions();
            recalcLayout();
            invalidate();
        }
        if (searchFocused_) return;
    }

    // Bitperfect warning banner: click anywhere on it dismisses.
    if (!audioNotice_.empty() && ptInRect(rcAudioNotice_, x, y)) {
        audioNotice_.clear();
        invalidate();
        return;
    }

    // Transport buttons — middle is the combined play-stop toggle, same
    // rule as the VK_SPACE handler.
    int btn = transportBtnHitTest(x, y);
    if (btn == 0) { onPrev(); return; }
    if (btn == 1) { if (isPlaying_) onStop(); else onPlay(); return; }
    if (btn == 2) { onNext(); return; }

    // Transport art -> fullscreen
    if (ptInRect(rcTransportArt_, x, y) && transportArtTex_ != kInvalidTexture) {
        onArtClick();
        return;
    }

    // The DSP badge is a button now, not a hover target. Tested here, in bar
    // B, so it stays reachable while a scene is open — including its own.
    if (ptInRect(rcDspBadge_, x, y)) {
        if (overlay_ == ContentOverlay::SignalChain) closeOverlay();
        else { overlay_ = ContentOverlay::SignalChain; scScrollY_ = 0; invalidate(); }
        return;
    }

    // ── A full-page scene, while one is open ─────────────────────────────
    // Rect-gated to the content area and tested AFTER the transport, which is
    // the whole difference between a scene and a panel: the music stays under
    // the listener's hands while they look at the cover. Everything that lands
    // inside the area belongs to the scene, so nothing below can fire — the
    // grid and the album view are not even drawn.
    if (!settingsOpen_ && overlay_ == ContentOverlay::SignalChain &&
        ptInRect(rcGrid_, x, y)) {
        // A page of text, not a picture: it closes by its Close button,
        // Escape or the back gesture, never by touching the words — a
        // reader's finger lands on a page constantly.
        if (ptInRect(rcScClose_, x, y)) closeOverlay();
        return;
    }

    if (!settingsOpen_ && overlay_ == ContentOverlay::EqSwitcher && ptInRect(rcGrid_, x, y)) {
        if (ptInRect(rcEsClose_, x, y)) { closeOverlay(); return; }
        if (!ptInRect(rcEsContent_, x, y)) return;      // a row scrolled under the header
        for (size_t i = 0; i < esRows_.size() && i < esEntries_.size(); i++) {
            if (!ptInRect(esRows_[i], x, y)) continue;
            const EsEntry e = esEntries_[i];
            closeOverlay();                             // a pick closes it, like any menu
            switch (e.kind) {
            case EsEntry::NoEq:  clearEqProfile(); break;
            case EsEntry::Trial: break;                 // already applied; re-assigning
                                                        // would restart its minute
            case EsEntry::Saved:
                if (e.idx < (int)eqHeadphones_.size()) {
                    const EqHeadphone& h = eqHeadphones_[e.idx];
                    selectEqProfile({ h.name, h.source, h.form });
                }
                break;
            case EsEntry::All:
                // The catalogue lives in the EQ Settings panel. It only draws
                // under settingsOpen_, and closeActivePanel() hands the view
                // back because of panelFromSidebar_ -- the old "Search more..."
                // route.
                onEqSettings();
                settingsOpen_     = true;
                panelFromSidebar_ = true;
                break;
            }
            return;
        }
        return;
    }

    // Artist photo -> fullscreen. Live only in artist world; the pinned
    // album cover in album world is not a click target. The photo is the
    // ONLY clickable thing on that page, and it carries no hover treatment:
    // it reads as a printed page, and a background that lights up under the
    // cursor is the wrong vocabulary for it.
    if (trackPanelOpen_ && albumWorld_ == AlbumWorld::Artist &&
        !artistImgPath_.empty() &&
        rcArtistImg_.right > rcArtistImg_.left && ptInRect(rcArtistImg_, x, y)) {
        // The same scene the transport thumbnail opens.
        //
        // A first attempt at this, long before the scene existed, drew the
        // photo OVER the album view and could not work: MSDF text composites
        // last, after all geometry (renderer.cc's record order), so the track
        // list and the bio printed straight through the photo and scrolled
        // while it sat still. That objection is about drawing a page on top of
        // another page — the scene REPLACES the content area, so there is no
        // text left underneath to bleed through.
        artWinShowsArtist_ = true;
        openArtOverlay(artistImgPath_);
        return;
    }

    // "OTHER VERSIONS" thumbnail -> open that variant in this same panel.
    // Tested before the track list for the reason onMouseMove states: on a
    // wide panel the strip's later columns fall inside the list's x span.
    // openAlbumView() already reloads art, sidecar content and scroll, so
    // navigating between variants needs nothing of its own.
    if (trackPanelOpen_ && !settingsOpen_) {
        int variant = variantTileHitTest(x, y);
        if (variant >= 0) {
            openAlbumView(variant);
            return;
        }
    }

    // Sidebar
    if (ptInRect(rcSidebar_, x, y)) {
        int nav = sidebarHitTest(x, y);
        // The sentinels MUST be tested before the `nav >= 0` branch below,
        // which casts whatever it gets into an AlbumTypeFilter.
        if (nav == kSidebarEqBoxHit) {
            // The box is the handle: touching it opens the switcher, touching
            // it again puts it away without changing anything.
            if (overlay_ == ContentOverlay::EqSwitcher) {
                closeOverlay();
            } else {
                settingsOpen_ = false;          // a scene only draws outside Settings
                overlay_      = ContentOverlay::EqSwitcher;
                esScrollY_    = 0;
                esHoverRow_   = -1;
                applyCursor();
                invalidate();
            }
            return;
        } else if (nav == kSidebarSearchHit) {
            openSearch();
            return;
        } else if (nav == kSidebarSearchCloseHit) {
            closeSearch();
            return;
        } else if (nav == kSidebarPlaylistsHit) {
            // Moving anywhere on bar A leaves any open scene. Without this a
            // filter tap under the signal chain changed the grid while the
            // scene stayed drawn over it -- the change was real and invisible.
            closeOverlay();
            // The seven content rows all obey one rule: a click takes you to
            // that section's ROOT — its grid of tiles — from wherever you are,
            // unless you are already standing there, in which case it does
            // nothing rather than throw away your scroll position. That
            // "unless" used to read "unless the filter already matches", which
            // meant clicking Singles from inside a single's album view did
            // nothing at all.
            const bool atRoot = !settingsOpen_ &&
                                navSection_ == NavSection::Playlists &&
                                plKind_ == PlaylistKind::None;
            if (!atRoot) {
                openPlaylistSection();
                navForwardValid_ = false;
            }
        } else if (nav == kSidebarSettingsHit) {
            closeOverlay();
            if (!settingsOpen_) enterSettings();
        } else if (nav >= 0) {
            closeOverlay();
            const bool atRoot = !settingsOpen_ && !trackPanelOpen_ &&
                                navSection_ == NavSection::Albums &&
                                albumTypeFilter_ == (AlbumTypeFilter)nav;
            if (!atRoot) {
                settingsOpen_ = false;
                trackPanelOpen_ = false;
                navSection_ = NavSection::Albums;
                albumTypeFilter_ = (AlbumTypeFilter)nav;
                rebuildGridIndices();
                gridScrollY_ = 0;
                navForwardValid_ = false;
                recalcLayout();
                invalidate();
            }
        }
        return;
    }

    // (No album view back button — Escape closes it.)

    // Album view track click
    if (trackPanelOpen_ && !settingsOpen_ && ptInRect(rcTrackPanel_, x, y)) {
        int track = trackPanelHitTest(x, y);
        printf("[Click] Album view track click (%d,%d): hit=%d, tracks=%d\n",
               x, y, track,
               (selectedAlbumIdx_ >= 0 && selectedAlbumIdx_ < (int)albums_.size())
                   ? (int)albums_[selectedAlbumIdx_].tracks.size() : -1);
        fflush(stdout);
        if (track >= 0) {
            // Leaving a playlist: picking a track by hand is exactly what
            // clearQueue()'s contract means by "only from click handlers".
            // Without this, queueActive() stays true for the rest of the
            // session and every later manual pick is logged as
            // StartCause::Playlist — which IS_AFFINITY excludes, so the
            // generated lists would slowly stop learning from real choices.
            // Nothing crashes and nothing looks wrong; only the history does.
            clearQueue();
            currentAlbum_ = selectedAlbumIdx_;
            currentTrack_ = track;
            onPlay();
        }
        return;
    }

    // Playlists section — the same content area, the same two levels (tile
    // grid, then one list opened) as the album grid immediately below.
    if (!settingsOpen_ && navSection_ == NavSection::Playlists && ptInRect(rcGrid_, x, y)) {
        onPlaylistsClick(x, y);
        return;
    }

    // Grid (albums view)
    if (!settingsOpen_ && !trackPanelOpen_ && ptInRect(rcGrid_, x, y)) {
        int idx = gridHitTest(x, y);
        if (idx >= 0) openAlbumView(idx);
        return;
    }

    // Settings page. Exit is the only on-screen way out: both rails are gone
    // for this session, so the letter that opened it cannot close it.
    if (settingsOpen_ && ptInRect(rcGrid_, x, y)) {
        if (ptInRect(rcSettingsExit_, x, y)) { leaveSettings(); return; }
        int sett = settingsHitTest(x, y);
        if (sett == 0) onAddFolder();
        if (sett == 1) onManageFolders();
        if (sett == 2) onAudioSettings();
        if (sett == 3) onEqSettings();
        if (sett == 4) onInterfaceSettings();
        if (sett == 5) onThemesSettings();
        if (sett == 6) toggleBitperfectMode();
        return;
    }
}

void PlayerWindow::onLButtonDblClk(int x, int y) {
    if (activePanel_ != SettingsPanel::None) return;  // no double-click behavior inside panels

    // ── Leaving the artwork takes TWO taps ───────────────────────────────
    // A single tap used to close it, and on a phone that is one careless
    // finger away from losing the picture you just opened — this scene is
    // meant to be left up and looked at. The double is the platform's own:
    // both hosts already synthesize it at 400 ms with a small radius (see
    // linux_host.cc and android_host.cc), so there is no second timer here
    // and no threshold of this scene's own to drift from the rest of the app.
    // Miss the window and the pair is simply not a double — tap again.
    if (!settingsOpen_ && overlay_ == ContentOverlay::AlbumArt) {
        closeOverlay();
        return;
    }

    // Double-click the transport thumbnail closes the fullscreen art view.
    // Single-click already opens it (handleClick -> onArtClick), so a fast
    // double-click nets an open-then-close flash — harmless, same layering
    // the grid-tile dblclk below already has (click opens album view, dblclk
    // also plays the first track).
    if (ptInRect(rcTransportArt_, x, y) && artWin_.isVisible()) {
        artWin_.hide();
        return;
    }

    // Double-click on grid tile: play first track
    if (!settingsOpen_ && !trackPanelOpen_ && ptInRect(rcGrid_, x, y)) {
        int idx = gridHitTest(x, y);
        if (idx >= 0) {
            // Leaving a playlist: picking a track by hand is exactly what
            // clearQueue()'s contract means by "only from click handlers".
            // Without this, queueActive() stays true for the rest of the
            // session and every later manual pick is logged as
            // StartCause::Playlist — which IS_AFFINITY excludes, so the
            // generated lists would slowly stop learning from real choices.
            // Nothing crashes and nothing looks wrong; only the history does.
            clearQueue();
            openAlbumView(idx);
            currentAlbum_ = idx;
            currentTrack_ = 0;
            onPlay();
        }
        return;
    }

    // Double-click on track panel: play that track
    if (trackPanelOpen_ && ptInRect(rcTrackPanel_, x, y)) {
        int track = trackPanelHitTest(x, y);
        if (track >= 0) {
            // Leaving a playlist: picking a track by hand is exactly what
            // clearQueue()'s contract means by "only from click handlers".
            // Without this, queueActive() stays true for the rest of the
            // session and every later manual pick is logged as
            // StartCause::Playlist — which IS_AFFINITY excludes, so the
            // generated lists would slowly stop learning from real choices.
            // Nothing crashes and nothing looks wrong; only the history does.
            clearQueue();
            currentAlbum_ = selectedAlbumIdx_;
            currentTrack_ = track;
            onPlay();
        }
        return;
    }
}

// ── Scrolling: the direction, decided once ───────────────────────────────────
//
// Every consumer below moves by scrollDelta(delta) then scrollDiscrete().
// Nothing else applies a sign, and nothing else re-derives a maximum -- which
// is the whole point, because the sign used to be written out at eight
// separate sites and the maximum at eight more.
//
// The base sense is SUBTRACTIVE: a positive delta lowers the offset. That is
// what makes a finger moving down the screen (Android sends the finger's own
// displacement) carry the content down with it, and a wheel pushed away from
// the listener (+120 on both desktops) move the view up. The two conventions
// already agree once expressed this way, which is why the app needs no idea
// which one it is holding -- until somebody wants it reversed, and then it
// needs to know exactly that, because reversing both from one flag gets one of
// them wrong. Hence Host::inputIsTouch().
int PlayerWindow::scrollDelta(int rawDelta) const {
    const bool invert = host_ && host_->inputIsTouch() ? scrollInvertTouch_
                                                       : scrollInvertWheel_;
    return invert ? -rawDelta : rawDelta;
}

// Draw-time heal: the offset is already a whole number of steps, and a shorter
// list or a taller view must not leave it between two. Content shorter than
// the view cannot scroll. Same maxRow the grid uses.
int PlayerWindow::snapScroll(int offset, int contentH, int viewH, int pitch) {
    if (pitch <= 0) return 0;
    const int maxRow = std::max(0, (contentH - viewH) / pitch);
    int row = offset / pitch;
    if (row < 0) row = 0;
    if (row > maxRow) row = maxRow;
    return row * pitch;
}

void PlayerWindow::syncTrackScroll(int y) {
    const int pitch = std::max(1, trackRowHeight_);
    if (y < 0) y = 0;
    trackScrollY_ = y;
    trackRowScroll_ = {};
    trackRowScroll_.row  = y / pitch;
    trackRowScroll_.free = (float)(trackRowScroll_.row * (float)pitch);
}

// -- Every surface scrolls by whole steps, and never animates ---------------
//
// Two positions, on purpose. `s` follows the input continuously -- the
// finger's own pixels on a touch screen, and on a desktop one wheel notch
// scaled to exactly one pitch. `offsetPx` is where the list snaps, always a
// whole number of steps; it is the only thing drawn or hit-tested. There is
// no in-between frame: the offset is one row or the next. A lift is a stop.
//
// It is also the cheapest version there is. A slow drag that has not crossed
// a threshold changes nothing on screen, so it asks for no frame at all --
// invalidate() only runs when the row actually changes.
void PlayerWindow::scrollDiscrete(grid::RowScroll& s, int& offsetPx, int delta,
                                  int pitch, int contentH, int viewH) {
    if (pitch <= 0) return;
    const int maxRow = std::max(0, (contentH - viewH) / pitch);

    // Something else moved the list since the last scroll -- a reset to the
    // top, a resize re-anchoring it, a search shortening it. The input
    // position is then meaningless; restart it from where the list now sits,
    // at rest, so the next movement is measured from here.
    if (offsetPx != s.row * pitch) {
        s      = grid::RowScroll{};
        s.row  = offsetPx / pitch;
        s.free = (float)(s.row * pitch);
    }

    // One notch is +/-120 on both desktops, so pitch/120 makes it one row.
    // A touchpad's small continuous deltas then add up to rows in proportion.
    // The sign: a positive delta LOWERS the offset (see scrollDelta()), and
    // scrollRows() counts toward the end as positive.
    const bool touch = host_ && host_->inputIsTouch();
    const float perUnit = touch ? 1.0f : (float)pitch / 120.0f;
    if (!grid::scrollRows(s, -(float)delta * perUnit, pitch, maxRow))
        return;
    offsetPx = s.row * pitch;
    invalidate();
}

void PlayerWindow::scrollGridRows(int delta) {
    scrollDiscrete(gridRowScroll_, gridScrollY_, delta, gridStepY_,
                   gridTotalHeight_, rcGrid_.bottom - rcGrid_.top);
}

// x,y are client-relative (the host converts from whatever coordinate space
// its own wheel event delivers — Windows' WM_MOUSEWHEEL is screen-relative
// and gets ScreenToClient()'d in windows_host.cc before calling this;
// Wayland's pointer coords are already surface-relative).
void PlayerWindow::onMouseWheel(int x, int y, int delta) {
    // A scroll is not a click, and on a touch screen this IS the drag: the
    // host turns a finger past its slop into wheel deltas, so the first one to
    // arrive is the moment the stroke stopped being a tap. Disarming here is
    // what keeps a scroll that started on an album tile from opening it.
    pressArmed_ = false;

    // The one place a raw host delta becomes a scroll. Everything below --
    // including onPanelWheel -- works in the app's own sense from here. A
    // finger drag arrives as 1:1 wheel units; there is no fling, so a lift
    // produces nothing more.
    delta = scrollDelta(delta);

    if (activePanel_ != SettingsPanel::None) { onPanelWheel(x, y, delta); return; }
    // A scene owns the content area, so the wheel stops here rather than
    // scrolling a grid nobody can see — which would otherwise leave the
    // listener somewhere they never scrolled to when the scene closes.
    // The art scene owns the whole window, so the wheel dies here wherever it
    // lands — there is no grid, no bar and nothing to scroll.
    if (!settingsOpen_ && overlay_ == ContentOverlay::AlbumArt) return;
    if (!settingsOpen_ && overlay_ != ContentOverlay::None && ptInRect(rcGrid_, x, y)) {
        if (overlay_ == ContentOverlay::SignalChain) {
            // Both numbers are measured BY the draw (the clamp there heals a
            // stale value in one frame, same contract as the album view) --
            // and crucially the viewport is the draw's own, not rcGrid_'s.
            // rcGrid_ is taller by the page header, so using it made this
            // ceiling 91*scale px lower than the draw's and the bottom of the
            // page unreachable; when the content landed between the two the
            // page would not scroll at all. See scViewH_. Pitch is the page's
            // own line advance, the same number drawSignalChain uses.
            const int pitch = std::max(1, (int)metrics_.space(30.0f));
            scrollDiscrete(scRowScroll_, scScrollY_, delta, pitch,
                           scContentH_, scViewH_);
        } else if (overlay_ == ContentOverlay::EqSwitcher) {
            const int pitch = std::max(1, (int)metrics_.space(SP_XL));
            scrollDiscrete(esRowScroll_, esScrollY_, delta, pitch,
                           esContentH_, esViewH_);
        }
        return;
    }
    if (trackPanelOpen_ && !settingsOpen_ && ptInRect(rcTrackPanel_, x, y)) {
        scrollAlbumView(delta);
        return;
    }

    // An opened playlist scrolls its own list; the tile grid falls through to
    // the grid scroll below, which is sized for it (see recalcLayout).
    if (!settingsOpen_ && navSection_ == NavSection::Playlists &&
        plKind_ != PlaylistKind::None && ptInRect(rcGrid_, x, y)) {
        int listH = plListArea_.bottom - plListArea_.top;
        int contentH = (int)plEntries_.size() * plRowH_;
        scrollDiscrete(plRowScroll_, plScrollY_, delta, plRowH_,
                       contentH, listH);
        return;
    }

    // !settingsOpen_ for the same reason every branch above it has it: the
    // Settings page is drawn INTO rcGrid_, so without this the wheel scrolled
    // the album grid hidden behind it -- and the listener came back to a
    // library sitting somewhere they never put it. That is exactly the failure
    // the comment at the top of this function describes and this branch was
    // the one place still open to it.
    if (!settingsOpen_ && !trackPanelOpen_ && ptInRect(rcGrid_, x, y))
        scrollGridRows(delta);
}

// ── Prev / Next ──────────────────────────────────────────────────────────────

void PlayerWindow::onNext() {
    if (currentAlbum_ < 0) return;
    // Where "next" lands, computed the same way auto-advance computes it: past
    // the last track we continue into the next album OF THIS SECTION. Skipping
    // that step used to dead-end the button at every album's end — and in
    // Singles, where every album holds one track, that meant Next did nothing
    // at all. Resolved under the lock, then released: onPlay() takes it too.
    int wantedAlbum, wantedTrack;
    int wantedQueuePos = -1;       // >= 0 only on the playlist path
    {
        std::lock_guard<std::mutex> lk(albumsMu_);
        if (queueActiveLocked()) {
            // A playlist crosses albums, so "next" is the next ENTRY, not the
            // next track of this album. At the end it stops, like the section
            // walk below does.
            const int next = queuePos_ + 1;
            if (next >= (int)queue_.size()) return;
            wantedQueuePos = next;
            wantedAlbum    = queue_[next].album;
            wantedTrack    = queue_[next].track;
        } else {
            if (currentAlbum_ >= (int)albums_.size()) return;
            wantedAlbum = currentAlbum_;
            wantedTrack = currentTrack_ + 1;
            if (wantedTrack >= (int)albums_[wantedAlbum].tracks.size()) {
                wantedAlbum = nextAlbumInSection(wantedAlbum);
                wantedTrack = 0;
            }
        }
    }
    if (wantedAlbum < 0) return;   // end of the section

    // Seamless path: if we're playing, the prepared nextDecoder_ matches the
    // requested track, and its (sampleRate, channels) match the running USB
    // output, hand off via the gapless coordinator. The output stream stays
    // alive — no stop()/configure()/start() cycle, no working-set re-lock
    // dance, no cold-start transient. prepareNextTrack() precomputes exactly
    // this pair, so the handoff now also covers a jump across an album
    // boundary — single to single included.
    //
    // Decoder::stop() does not fire the done callback (only natural EOF
    // does), so we signal gaplessSignal_ ourselves after stopping the
    // current decoder. flush() drops the ~3 s of stale tail still queued in
    // the ring so the user actually hears the next track promptly.
    if (isPlaying_ && active_ && output_ &&
        nextAlbum_ == wantedAlbum && nextTrack_ == wantedTrack) {
        Decoder* incoming = (active_ == &decoder_) ? &nextDecoder_ : &decoder_;
        if (incoming->sampleRate() == output_->getConfiguredRate() &&
            incoming->channels()   == output_->getConfiguredChannels()) {
            // Banked HERE, before the handoff, because this path never
            // returns to the code below: the coordinator picks it up and
            // applyTrackMetadata() does the rest. Without this the listener's
            // skip would be logged as an ordinary gapless advance — and
            // "tracks you bail out of" is exactly what that would hide.
            flushTrackStats(EndCause::Next);
            // Manual normally — the listener pressed Next. But inside a
            // playlist the play still CAME OUT of the playlist, and letting it
            // log as Manual would feed the very ranking the list was built
            // from. Choosing a row is not the same as earning one.
            gaplessStartCause_ = queueActive() ? StartCause::Playlist
                                               : StartCause::Manual;
            active_->stop();
            output_->flush();
            {
                std::lock_guard<std::mutex> lk(gaplessMu_);
                gaplessSignal_ = true;
            }
            gaplessCv_.notify_one();
            return;
        }
    }

    flushTrackStats(EndCause::Next);
    if (wantedQueuePos >= 0) {
        std::lock_guard<std::mutex> lk(albumsMu_);
        queuePos_ = wantedQueuePos;
    }
    currentAlbum_ = wantedAlbum;
    currentTrack_ = wantedTrack;
    onPlay();
}

void PlayerWindow::onPrev() {
    if (currentAlbum_ < 0 || currentTrack_ < 0) return;
    if (seekPosMs_ > 3000) {
        onSeek(0);   // rebases playedFrames_ to the current track's start
        return;      // same track restarted — not a track change, nothing to bank
    }
    // Where "previous" lands is resolved BEFORE anything is banked: at the head
    // of a queue or of a section there is nowhere to go, the track keeps
    // playing, and banking it first used to discard that listen from the log.
    // A playlist walks its own entries backwards, ignoring album boundaries
    // entirely; otherwise the previous track, or the LAST track of the previous
    // album of this section — the mirror of onNext(). Resolved under the lock,
    // then released: onPlay() takes it too.
    int wantedAlbum, wantedTrack;
    int wantedQueuePos = -1;       // >= 0 only on the playlist path
    {
        std::lock_guard<std::mutex> lk(albumsMu_);
        if (queueActiveLocked()) {
            if (queuePos_ <= 0) return;
            const int prev = queuePos_ - 1;
            wantedAlbum = queue_[prev].album;
            wantedTrack = queue_[prev].track;
            if (wantedAlbum < 0 || wantedAlbum >= (int)albums_.size() ||
                wantedTrack < 0 || wantedTrack >= (int)albums_[wantedAlbum].tracks.size()) return;
            wantedQueuePos = prev;
        } else if (currentTrack_ > 0) {
            wantedAlbum = currentAlbum_;
            wantedTrack = currentTrack_ - 1;
        } else {
            wantedAlbum = prevAlbumInSection(currentAlbum_);
            if (wantedAlbum < 0) return;   // start of the section
            wantedTrack = (int)albums_[wantedAlbum].tracks.size() - 1;
        }
    }

    // Every path from here changes track, so the outgoing one is banked once.
    flushTrackStats(EndCause::Prev);
    if (wantedQueuePos >= 0) {
        std::lock_guard<std::mutex> lk(albumsMu_);
        queuePos_ = wantedQueuePos;
    }
    currentAlbum_ = wantedAlbum;
    currentTrack_ = wantedTrack;
    onPlay();
}

// ── Bitperfect / DSP mode toggle ─────────────────────────────────────────────

void PlayerWindow::toggleBitperfectMode() {
    bool newMode = !bitperfectMode_.load();
    bitperfectMode_.store(newMode);
    db_.saveSetting("audio_mode", newMode ? "bitperfect" : "reference_eq");

    // Both directions take effect on the next track started, not mid-play.
    // (Don't clear the EQ engine here: the running Reference EQ callback checks
    // isActive() every chunk, so clearing would kill EQ live and make the switch
    // asymmetric. The bit-perfect branch of onPlay clears EQ itself next track.)
    printf("[Audio] Switched to %s mode (applies on next track)\n",
           newMode ? "BITPERFECT" : "REFERENCE EQ");
    invalidate();
}

// ── Settings panels (Phase 7) ────────────────────────────────────────────────
// vk_canvas-native replacements for the four native Win32 dialogs (Manage
// Folders / Audio Settings / EQ Settings / SHBrowseForFolderW), identical on
// both platforms — see panels/settings_panels.hh's header comment for why
// (full-page overlay, not a modal popup: Wayland has no owned-window
// primitive to build a real modal on).

void PlayerWindow::enterSettings() {
    if (settingsOpen_) return;
    settingsOpen_ = true;
    panelFromSidebar_ = false;
    hoverSettingsItem_ = -1;
    hoverSettingsExit_ = false;
    navForwardValid_ = false;
    // Once, on the way in. A sub-menu does not stop the music again, and
    // leaving does not start it. The switcher-borrowed EQ panel never comes
    // through here, so that path keeps playing.
    if (isPlaying_) onStop();
    recalcLayout();
    invalidate();
}

void PlayerWindow::leaveSettings() {
    settingsOpen_ = false;
    hoverSettingsItem_ = -1;
    hoverSettingsExit_ = false;
    recalcLayout();
    invalidate();
}

void PlayerWindow::closeActivePanel() {
    // Return, Escape and the back gesture all come through here. Music
    // Folders used to rescan only from its Done button, so leaving by Return
    // kept a removed root on screen until the next launch.
    // The theme import uses this same picker. Leaving it goes back to Themes;
    // closeActivePanel's usual landing is the settings home.
    if (activePanel_ == SettingsPanel::FolderPicker && fpForThemes_) {
        fpForThemes_ = false;
        activePanel_ = SettingsPanel::Themes;
        hoverSettingsItem_ = -1;
        updateTimerNeed();
        eqSearchFocused_ = false;
        syncKeyboard();
        invalidate();
        return;
    }
    // One part is a step inside Themes. Return, Escape and the back button
    // all come through here, so the first step is back to the four groups
    // and the second step leaves the page.
    if (activePanel_ == SettingsPanel::Themes && thGroup_ >= 0) {
        thGroup_ = -1;
        thScrollY_ = 0;
        thRowScroll_ = {};
        thHoverRow_ = -1;
        thHoverPlus_ = -1;
        invalidate();
        return;
    }
    if (activePanel_ == SettingsPanel::ManageFolders && mfChanged_) {
        mfChanged_ = false;
        watcher_.unwatchAll();
        setupWatchers();
        startBackgroundScan();
    }
    activePanel_ = SettingsPanel::None;
    // The row that opened this sub-menu stays gray unless this is cleared.
    // onMouseMove never reaches the settings page while a panel is up, so the
    // index freezes on the click and would still be lit on the way back.
    hoverSettingsItem_ = -1;
    updateTimerNeed();   // ...and stops watching, unless playback still needs it
    // The panel is what held the focused field, so the keyboard goes with it.
    // syncKeyboard() reads activePanel_, hence after the assignment.
    eqSearchFocused_ = false;
    syncKeyboard();
    // Swapping headphones is a hot action, not a trip into configuration: the
    // quick-switcher borrows the settings overlay to show the profile list, so
    // closing has to give the previous view back. Without this, Escape leaves
    // the listener parked on the Settings page they never asked for.
    if (panelFromSidebar_) {
        settingsOpen_     = false;
        panelFromSidebar_ = false;
    }
    invalidate();
}

void PlayerWindow::drawActivePanel(Canvas& canvas, const LayoutRect& area) {
    LayoutRect* closeRc = nullptr;
    bool hoverClose = false;
    switch (activePanel_) {
    case SettingsPanel::ManageFolders:
        drawManageFolders(canvas, area);
        closeRc = &mfCloseRc_; hoverClose = mfHoverClose_;
        break;
    case SettingsPanel::AudioSettings:
        drawAudioSettings(canvas, area);
        closeRc = &asCloseRc_; hoverClose = asHoverClose_;
        break;
    case SettingsPanel::EqSettings:
        drawEqSettings(canvas, area);
        closeRc = &eqCloseRc_; hoverClose = eqHoverClose_;
        break;
    case SettingsPanel::FolderPicker:
        drawFolderPicker(canvas, area);
        closeRc = &fpCloseRc_; hoverClose = fpHoverClose_;
        break;
    case SettingsPanel::Interface:
        drawInterfaceSettings(canvas, area);
        closeRc = &isCloseRc_; hoverClose = isHoverClose_;
        break;
    case SettingsPanel::Themes:
        drawThemes(canvas, area);
        closeRc = &thCloseRc_; hoverClose = thHoverClose_;
        break;
    case SettingsPanel::None:
        break;
    }
    // Close is painted inside panels::drawHeader when terminusChrome is set
    // (every Settings panel). Drawing it again here used to double-stamp the
    // Terminus rects (a sliced "E" on Interface). Hover still uses *closeRc.
    (void)closeRc;
    (void)hoverClose;
}

void PlayerWindow::onPanelMouseMove(int x, int y) {
    bool changed = false;
    switch (activePanel_) {
    case SettingsPanel::ManageFolders: {
        bool hc = ptInRect(mfCloseRc_, x, y);  if (hc != mfHoverClose_)  { mfHoverClose_  = hc; changed = true; }
        bool hr = ptInRect(mfBtnRemove_, x, y); if (hr != mfHoverRemove_) { mfHoverRemove_ = hr; changed = true; }
        int row = hitTestListRows(mfListRows_, x, y);
        if (row != mfHoverRow_) { mfHoverRow_ = row; changed = true; }
        break;
    }
    case SettingsPanel::AudioSettings: {
        bool hc = ptInRect(asCloseRc_, x, y); if (hc != asHoverClose_) { asHoverClose_ = hc; changed = true; }
        bool ha = ptInRect(asBtnApply_, x, y); if (ha != asHoverApply_) { asHoverApply_ = ha; changed = true; }
        int hb = -1;
        for (int i = 0; i < (int)asBackendRowRects_.size(); i++)
            if (ptInRect(asBackendRowRects_[i], x, y)) { hb = i; break; }
        if (hb != asHoverBackendRow_) { asHoverBackendRow_ = hb; changed = true; }

        int hdv = hitTestListRows(asDeviceListRows_, x, y);
        if (hdv != asHoverDeviceRow_) { asHoverDeviceRow_ = hdv; changed = true; }

        // Bluetooth codec section. Every rect is empty unless that section drew
        // this frame, so these all read false on the other backends.
        int hbt = -1;
        for (int i = 0; i < (int)asBtCodecRows_.size(); i++)
            if (ptInRect(asBtCodecRows_[i], x, y)) { hbt = i; break; }
        if (hbt != asHoverBtCodecRow_) { asHoverBtCodecRow_ = hbt; changed = true; }
        auto hoverRc = [&](const LayoutRect& rc, bool& flag) {
            const bool h = ptInRect(rc, x, y);
            if (h != flag) { flag = h; changed = true; }
        };
        hoverRc(asBtRateRc_,    asHoverBtRate_);
        hoverRc(asBtBitsRc_,    asHoverBtBits_);
        hoverRc(asBtQualityRc_, asHoverBtQuality_);
        hoverRc(asBtEnableRc_,  asHoverBtEnable_);
        hoverRc(asBtForgetRc_,  asHoverBtForget_);
#ifdef _WIN32
        AudioBackend sel = asBackendOptions_.empty() ? AudioBackend::Usb : asBackendOptions_[asBackendSelIdx_];
        int hm = -1;
        if (sel == AudioBackend::Wasapi)
            for (int i = 0; i < 2; i++) if (ptInRect(asModeRows_[i], x, y)) { hm = i; break; }
        if (hm != asHoverModeRow_) { asHoverModeRow_ = hm; changed = true; }
#endif
        break;
    }
    case SettingsPanel::EqSettings: {
        bool hc = ptInRect(eqCloseRc_, x, y); if (hc != eqHoverClose_) { eqHoverClose_ = hc; changed = true; }
        bool ha = ptInRect(eqBtnAssign_, x, y); if (ha != eqHoverAssign_) { eqHoverAssign_ = ha; changed = true; }
        bool hcl = ptInRect(eqBtnClear_, x, y); if (hcl != eqHoverClear_) { eqHoverClear_ = hcl; changed = true; }
        bool hp = ptInRect(eqBtnPin_, x, y); if (hp != eqHoverPin_) { eqHoverPin_ = hp; changed = true; }
        bool hr = ptInRect(eqBtnRemove_, x, y); if (hr != eqHoverRemove_) { eqHoverRemove_ = hr; changed = true; }
        bool htm = ptInRect(eqTabMine_, x, y); if (htm != eqHoverTabMine_) { eqHoverTabMine_ = htm; changed = true; }
        bool hta = ptInRect(eqTabAll_, x, y); if (hta != eqHoverTabAll_) { eqHoverTabAll_ = hta; changed = true; }
        bool htr = ptInRect(eqTabRecommended_, x, y); if (htr != eqHoverTabRecommended_) { eqHoverTabRecommended_ = htr; changed = true; }
        int row = hitTestListRows(eqListRows_, x, y);
        if (row != eqHoverRow_) { eqHoverRow_ = row; changed = true; }
        break;
    }
    case SettingsPanel::FolderPicker: {
        bool hc = ptInRect(fpCloseRc_, x, y);   if (hc != fpHoverClose_)  { fpHoverClose_  = hc; changed = true; }
        bool hs = ptInRect(fpBtnSelect_, x, y); if (hs != fpHoverSelect_) { fpHoverSelect_ = hs; changed = true; }
        int row = hitTestListRows(fpListRows_, x, y);
        if (row != fpHoverRow_) { fpHoverRow_ = row; changed = true; }
        break;
    }
    case SettingsPanel::Interface: {
        bool hc = ptInRect(isCloseRc_, x, y); if (hc != isHoverClose_) { isHoverClose_ = hc; changed = true; }
        int row = ptInRect(isRowTouch_, x, y) ? 0 : (ptInRect(isRowWheel_, x, y) ? 1 : -1);
        if (row != isHoverRow_) { isHoverRow_ = row; changed = true; }
        break;
    }
    case SettingsPanel::Themes: {
        bool hc = ptInRect(thCloseRc_, x, y);
        if (hc != thHoverClose_) { thHoverClose_ = hc; changed = true; }
        bool hm = ptInRect(thModeRc_, x, y);
        if (hm != thHoverMode_) { thHoverMode_ = hm; changed = true; }
        bool hi = ptInRect(thBody_, x, y) && ptInRect(thImportRc_, x, y);
        if (hi != thHoverImport_) { thHoverImport_ = hi; changed = true; }
        int plus = -1;
        if (!hm && !hi && ptInRect(thBody_, x, y)) {
            for (int g = 0; g < 4; ++g)
                if (ptInRect(thPlusRc_[g], x, y)) { plus = g; break; }
        }
        if (plus != thHoverPlus_) { thHoverPlus_ = plus; changed = true; }
        int row = -1;
        if (!hm && !hi && plus < 0 && ptInRect(thBody_, x, y))
            for (int i = 0; i < (int)thRowRc_.size(); i++)
                if (ptInRect(thRowRc_[(size_t)i], x, y)) { row = i; break; }
        if (row != thHoverRow_) { thHoverRow_ = row; changed = true; }
        break;
    }
    case SettingsPanel::None:
        break;
    }
    if (changed) invalidate();
}

void PlayerWindow::onPanelClick(int x, int y) {
    switch (activePanel_) {
    case SettingsPanel::ManageFolders: {
        if (ptInRect(mfCloseRc_, x, y)) {
            closeActivePanel();
            return;
        }
        if (ptInRect(mfBtnRemove_, x, y)) {
            if (mfSelectedRow_ >= 0 && mfSelectedRow_ < (int)mfRoots_.size()) {
                db_.removeMusicRoot(mfRoots_[mfSelectedRow_]);
                mfRoots_.erase(mfRoots_.begin() + mfSelectedRow_);
                mfSelectedRow_ = -1;
                mfChanged_ = true;
                invalidate();
            }
            return;
        }
        int row = hitTestListRows(mfListRows_, x, y);
        if (row >= 0) { mfSelectedRow_ = row; invalidate(); }
        return;
    }
    case SettingsPanel::AudioSettings: {
        if (ptInRect(asCloseRc_, x, y)) { closeActivePanel(); return; }  // cancel, no apply
        // With the other docked actions: before the scrolling body, so a row
        // that reaches this strip cannot take the click.
        if (ptInRect(asBtnApply_, x, y)) { applyAudioSettingsPanel(); return; }
        // Before the backend rows: the section's controls are drawn INSIDE the
        // AAudio branch, below them, and its rects are empty on every other
        // backend, so this can never swallow a click meant for something else.
        if (handleBluetoothCodecClick(x, y)) return;
        for (int i = 0; i < (int)asBackendRowRects_.size(); i++)
            if (ptInRect(asBackendRowRects_[i], x, y)) {
                asBackendSelIdx_ = i;
                asDeviceScrollY_ = 0;
                invalidate();
                return;
            }

        AudioBackend sel = asBackendOptions_.empty() ? AudioBackend::Usb : asBackendOptions_[asBackendSelIdx_];
        int devRow = hitTestListRows(asDeviceListRows_, x, y);
        if (sel == AudioBackend::Usb) {
            if (devRow >= 0) { asUsbSel_ = devRow; invalidate(); return; }
        }
#ifdef _WIN32
        else if (sel == AudioBackend::Wasapi) {
            if (devRow >= 0) { asWasapiSel_ = devRow; invalidate(); return; }
            for (int i = 0; i < 2; i++)
                if (ptInRect(asModeRows_[i], x, y)) { asExclusive_ = (i == 1); invalidate(); return; }
        }
#else
#ifdef MATRIX_HAVE_ALSA
        else if (sel == AudioBackend::Alsa) {
            if (devRow >= 0) { asAlsaSel_ = devRow; invalidate(); return; }
        }
#endif
#ifdef MATRIX_HAVE_JACK
        else if (sel == AudioBackend::Jack) {
            if (devRow >= 0) { asJackSel_ = devRow; invalidate(); return; }
        }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
        else if (sel == AudioBackend::Bluetooth) {
            if (devRow >= 0) { asBtSel_ = devRow; invalidate(); return; }
        }
#endif
#endif
        return;
    }
    case SettingsPanel::EqSettings: {
        if (ptInRect(eqCloseRc_, x, y)) { closeActivePanel(); return; }
        bool wasFocused = eqSearchFocused_;
        eqSearchFocused_ = ptInRect(eqSearchRc_, x, y);
        if (eqSearchFocused_ != wasFocused) { syncKeyboard(); invalidate(); }
        if (eqSearchFocused_) return;

        if (ptInRect(eqTabRecommended_, x, y)) {
            eqRecommendedOnly_ = !eqRecommendedOnly_;
            eqSelectedRow_ = -1;   // the row indices mean something else now
            eqScrollY_ = 0;
            eqRefilter();
            invalidate();
            return;
        }
        if (ptInRect(eqTabMine_, x, y) || ptInRect(eqTabAll_, x, y)) {
            bool mine = ptInRect(eqTabMine_, x, y);
            if (mine != eqShowMine_) {
                eqShowMine_ = mine;
                eqSelectedRow_ = -1;   // the row indices mean something else now
                eqScrollY_ = 0;
                eqRefilter();
                invalidate();
            }
            return;
        }
        // Selecting a profile goes through the one shared path — see
        // selectEqProfile(). It writes the assignment, applies the
        // coefficients live, and restarts the trial clock together.
        if (ptInRect(eqBtnAssign_, x, y)) {
            if (eqSelectedRow_ >= 0 && eqSelectedRow_ < (int)eqFilteredIndices_.size()) {
                ensureEqProfiles();   // indexes getAll() directly, below
                auto& p = eqProfiles_.getAll()[eqFilteredIndices_[eqSelectedRow_]];
                selectEqProfile({ p.name, p.source, p.form });
            }
            return;
        }
        if (ptInRect(eqBtnPin_, x, y)) {
            if (const EqHeadphone* sel = eqSelectedHeadphone()) {
                db_.setEqHeadphonePinned(sel->name, sel->source, sel->form, !sel->pinned);
                reloadEqHeadphones();   // invalidates sel
                invalidate();
            }
            return;
        }
        if (ptInRect(eqBtnRemove_, x, y)) {
            if (const EqHeadphone* sel = eqSelectedHeadphone()) {
                db_.removeEqHeadphone(sel->name, sel->source, sel->form);
                reloadEqHeadphones();
                // Removing the pair that is currently playing doesn't stop the
                // EQ — the assignment is untouched, so it drops back to being
                // on trial and can earn its row again.
                eqRefilter();
                eqSelectedRow_ = -1;
                invalidate();
            }
            return;
        }
        if (ptInRect(eqBtnClear_, x, y)) {
            clearEqProfile();
            return;
        }
        int row = hitTestListRows(eqListRows_, x, y);
        if (row >= 0) { eqSelectedRow_ = row; invalidate(); }
        return;
    }
    case SettingsPanel::Interface: {
        if (ptInRect(isCloseRc_, x, y)) { closeActivePanel(); return; }
        // Written the moment it is touched. There is no Apply on this page --
        // a direction is felt, not configured, so it takes effect on the very
        // next scroll and the listener can flick the list to check.
        if (ptInRect(isRowTouch_, x, y)) {
            scrollInvertTouch_ = !scrollInvertTouch_;
            db_.saveSetting("scroll_invert_touch", scrollInvertTouch_ ? "1" : "0");
            invalidate();
            return;
        }
        if (ptInRect(isRowWheel_, x, y)) {
            scrollInvertWheel_ = !scrollInvertWheel_;
            db_.saveSetting("scroll_invert_wheel", scrollInvertWheel_ ? "1" : "0");
            invalidate();
            return;
        }
        return;
    }
    case SettingsPanel::Themes: {
        if (ptInRect(thCloseRc_, x, y)) { closeActivePanel(); return; }
        if (ptInRect(thModeRc_, x, y)) {
            themeDynamic_ = !themeDynamic_;
            db_.saveSetting("ui_theme_mode", themeDynamic_ ? "dynamic" : "static");
            if (!themeDynamic_) {
                themeHeldId_.clear();
                themeHeldCover_ = false;
                themeCoverName_.clear();
            }
            applyPlaybackTheme();
            invalidate();
            return;
        }
        if (!ptInRect(thBody_, x, y)) return;
        for (int g = 0; g < 4; ++g) {
            if (!ptInRect(thPlusRc_[g], x, y)) continue;
            thGroup_ = g;
            thScrollY_ = 0;
            thRowScroll_ = {};
            thHoverRow_ = -1;
            thHoverPlus_ = -1;
            invalidate();
            return;
        }
        if (ptInRect(thImportRc_, x, y)) { openThemeImport(); return; }
        for (int i = 0; i < (int)thRowRc_.size() && i < themeCount(); i++) {
            if (!ptInRect(thRowRc_[(size_t)i], x, y)) continue;
            themeDynamic_ = false;
            themeSavedId_ = themeAt(i).id;
            themeHeldId_.clear();
            themeHeldCover_ = false;
            themeCoverName_.clear();
            db_.saveSetting("ui_theme_mode", "static");
            if (applyTheme(themeSavedId_.c_str()))
                db_.saveSetting("ui_theme", themeSavedId_);
            invalidate();
            return;
        }
        return;
    }
    case SettingsPanel::FolderPicker: {
        if (ptInRect(fpCloseRc_, x, y)) { closeActivePanel(); return; }
        if (ptInRect(fpBtnSelect_, x, y)) {
            if (fpForThemes_) {
                const ThemeCopyResult copied =
                    copyThemeFiles(fpCurrentDir_, app_paths::stateDir() + "themes");
                themeAlready_ = copied.already;
                reloadAllThemes();
                fpForThemes_ = false;
                activePanel_ = SettingsPanel::Themes;
                thGroup_ = -1;
                thSampleCount_ = -1;
                thScrollY_ = 0;
                thRowScroll_ = {};
                invalidate();
                return;
            }
            commitAddFolder(fpCurrentDir_);
            closeActivePanel();
            return;
        }
        int row = hitTestListRows(fpListRows_, x, y);
        if (row < 0) return;
        if (fpHasParent_ && row == 0) {
            fpLoadDir(std::filesystem::path(fpCurrentDir_).parent_path().string());
        } else {
            int idx = fpHasParent_ ? row - 1 : row;
            fpLoadDir((std::filesystem::path(fpCurrentDir_) / fpEntries_[idx]).string());
        }
        invalidate();
        return;
    }
    case SettingsPanel::None:
        break;
    }
}

void PlayerWindow::onPanelWheel(int x, int y, int delta) {
    const int pitch = std::max(1, (int)panelRowH());
    switch (activePanel_) {
    case SettingsPanel::ManageFolders: {
        int listH = mfListArea_.bottom - mfListArea_.top;
        int contentH = (int)mfRoots_.size() * pitch;
        scrollDiscrete(mfRowScroll_, mfScrollY_, delta, pitch, contentH, listH);
        return;
    }
    case SettingsPanel::EqSettings: {
        if (ptInRect(eqListArea_, x, y)) {
            int listH = eqListArea_.bottom - eqListArea_.top;
            int contentH = (int)eqFilteredIndices_.size() * pitch;
            scrollDiscrete(eqRowScroll_, eqScrollY_, delta, pitch, contentH, listH);
        } else if (ptInRect(eqBodyArea_, x, y)) {
            int bodyH = eqBodyArea_.bottom - eqBodyArea_.top;
            scrollDiscrete(eqBodyRowScroll_, eqBodyScrollY_, delta, pitch,
                           eqBodyContentH_, bodyH);
        }
        return;
    }
    case SettingsPanel::FolderPicker: {
        int rowCount = (int)fpEntries_.size() + (fpHasParent_ ? 1 : 0);
        int listH = fpListArea_.bottom - fpListArea_.top;
        int contentH = rowCount * pitch;
        scrollDiscrete(fpRowScroll_, fpScrollY_, delta, pitch, contentH, listH);
        return;
    }
    case SettingsPanel::AudioSettings: {
        if (ptInRect(asDeviceListArea_, x, y)) {
            AudioBackend sel = asBackendOptions_.empty() ? AudioBackend::Usb : asBackendOptions_[asBackendSelIdx_];
            int rowCount = 0;
            switch (sel) {
            case AudioBackend::Usb: rowCount = (int)asUsbDevices_.size(); break;
#ifdef _WIN32
            case AudioBackend::Wasapi: rowCount = (int)asWasapiDevices_.size() + 1; break;
#else
#ifdef MATRIX_HAVE_ALSA
            case AudioBackend::Alsa: rowCount = (int)asAlsaDevices_.size() + 1; break;
#endif
#ifdef MATRIX_HAVE_JACK
            case AudioBackend::Jack: rowCount = (int)asJackPorts_.size() + 1; break;
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
            case AudioBackend::Bluetooth: rowCount = (int)asBtDevices_.size(); break;
#endif
#endif
            default: break;
            }
            int listH = asDeviceListArea_.bottom - asDeviceListArea_.top;
            int contentH = rowCount * pitch;
            scrollDiscrete(asDeviceRowScroll_, asDeviceScrollY_, delta, pitch,
                           contentH, listH);
        } else if (ptInRect(asBodyArea_, x, y)) {
            int bodyH = asBodyArea_.bottom - asBodyArea_.top;
            scrollDiscrete(asBodyRowScroll_, asBodyScrollY_, delta, pitch,
                           asBodyContentH_, bodyH);
        }
        return;
    }
    case SettingsPanel::Themes: {
        int viewH = thBody_.bottom - thBody_.top;
        const int chipPitch = std::max(1, thChipPitch_);
        scrollDiscrete(thRowScroll_, thScrollY_, delta, chipPitch, thContentH_, viewH);
        return;
    }
    case SettingsPanel::Interface:
        // Nothing to scroll: two rows and a sentence, sized to fit.
    case SettingsPanel::None:
        (void)x; (void)y;
        return;
    }
}

// ── Manage Folders panel ─────────────────────────────────────────────────────

void PlayerWindow::onManageFolders() {
    hoverSettingsItem_ = -1;
    mfRoots_ = db_.loadMusicRoots();
    mfSelectedRow_ = -1;
    mfHoverRow_ = -1;
    mfScrollY_ = 0;
    mfChanged_ = false;
    mfHoverClose_ = mfHoverRemove_ = false;
    activePanel_ = SettingsPanel::ManageFolders;
    invalidate();
}

void PlayerWindow::drawManageFolders(Canvas& canvas, const LayoutRect& area) {
    LayoutRect content = panels::drawHeader(canvas, area, "Music Folders", metrics_.scale,
                                            metrics_.text.header, mfCloseRc_, true, mfHoverClose_,
                                            "Return", metrics_.text.body);
    float pad = metrics_.space(SP_LG);
    float btnH = metrics_.space(58.0f);

    const int col = (int)pad;
    LayoutRect listArea = { content.left + col, (int)(content.top + pad),
                            content.right - col, (int)(content.bottom - (btnH + pad * 2)) };
    mfListArea_ = listArea;
    float mfRowH = panelRowH();
    mfListRows_ = drawSettingsList(canvas, listArea, mfRoots_,
                                   mfSelectedRow_, (float)mfScrollY_, mfRowH,
                                   mfHoverRow_, metrics_.text.body,
                                   metrics_.space(SP_SM));
    panels::drawScrollbar(canvas, listArea, (int)((float)mfRoots_.size() * mfRowH), mfScrollY_, metrics_.scale);
    if (mfRoots_.empty()) {
        Rect a = toRect(listArea);
        panels::drawTerminusLabel(canvas, "No music folders added yet.",
                                  a.x + metrics_.space(22.0f), a.y + metrics_.space(22.0f),
                                  metrics_.text.body, a.w - metrics_.space(44.0f),
                                  metrics_.text.body * 1.4f, toColor(CLR_TEXT_DIM));
    }

    // Return is the way out (and it rescans). Done used to sit opposite
    // Remove and do the same thing, in the accent, which read as a commit.
    float btnW = metrics_.space(277.0f);
    int by = (int)(content.bottom - (btnH + pad));
    auto mfRects = panels::layoutButtonRow(
        content, pad, 1, btnW, 0.0f,
        metrics_.space(panels::kMinActionBtnW), by, (int)btnH, false, true);
    mfBtnRemove_ = mfRects.empty() ? LayoutRect{} : mfRects[0];
    panels::drawButton(canvas, mfBtnRemove_, "Remove Selected", mfHoverRemove_,
                       metrics_.text.body, false, true);
}

// ── Audio Settings panel ─────────────────────────────────────────────────────

void PlayerWindow::onAudioSettings() {
    asUsbDevices_ = UsbAudioDriver::enumerateUsbAudioDevices();
    asUsbSel_ = 0;
    {
        auto savedVid = db_.loadSetting("usb_vid");
        auto savedPid = db_.loadSetting("usb_pid");
        if (!savedVid.empty() && !savedPid.empty()) {
            uint16_t sv = (uint16_t)strtoul(savedVid.c_str(), nullptr, 16);
            uint16_t sp = (uint16_t)strtoul(savedPid.c_str(), nullptr, 16);
            for (int i = 0; i < (int)asUsbDevices_.size(); i++)
                if (asUsbDevices_[i].vid == sv && asUsbDevices_[i].pid == sp) { asUsbSel_ = i; break; }
        }
    }

    asBackendOptions_.clear();
    asBackendOptions_.push_back(AudioBackend::Usb);
#ifdef _WIN32
    asBackendOptions_.push_back(AudioBackend::Wasapi);
    asWasapiDevices_ = WasapiOutput::enumerateDevices();
    asWasapiSel_ = 0;
    {
        auto savedId = db_.loadSetting("wasapi_device_id");
        for (int i = 0; i < (int)asWasapiDevices_.size(); i++)
            if (wideToUtf8(asWasapiDevices_[i].id) == savedId) { asWasapiSel_ = i + 1; break; }
    }
    asExclusive_ = (db_.loadSetting("wasapi_mode") == "exclusive");
#else
#ifdef MATRIX_HAVE_AOAS
    // Second on Android, right after USB Direct: both are bit-perfect paths
    // to the same DAC — one via this process's own driver, one via the AOAS
    // relay that keeps the isochronous stream open across app switches.
    asBackendOptions_.push_back(AudioBackend::Aoas);
#endif
#ifdef MATRIX_HAVE_ALSA
    asBackendOptions_.push_back(AudioBackend::Alsa);
    asAlsaDevices_ = AlsaOutput::enumerateDevices();
    asAlsaSel_ = 0;
    {
        auto savedId = db_.loadSetting("alsa_device_id");
        for (int i = 0; i < (int)asAlsaDevices_.size(); i++)
            if (asAlsaDevices_[i].deviceId == savedId) { asAlsaSel_ = i + 1; break; }
    }
#endif
#ifdef MATRIX_HAVE_AAUDIO
    // No enumeration and no saved selection: AAudio has no device list to
    // offer. The row exists so the listener can switch BACK to it after
    // trying USB, which is the only choice this backend actually presents.
    asBackendOptions_.push_back(AudioBackend::AAudio);
#endif
#ifdef MATRIX_HAVE_JACK
    asBackendOptions_.push_back(AudioBackend::Jack);
    {
        // Ask the LIVE client when there already is one. A second libjack
        // client in the same process is the condition jack2 handles worst, and
        // there is no reason to open one to read a graph the playback client is
        // already attached to.
        if (audioBackend_ == AudioBackend::Jack && output_) {
            asJackPorts_ = static_cast<JackOutput*>(output_.get())->enumeratePorts();
        } else {
            // Throwaway client purely to query the graph — closed HERE, not
            // left to the end of scope, so the one call that can touch a dead
            // handle is written down where it happens.
            JackOutput probe;
            asJackPorts_ = probe.enumeratePorts();
            probe.close();
        }
    }
    asJackSel_ = 0;
    {
        auto savedPort = db_.loadSetting("jack_port");
        for (int i = 0; i < (int)asJackPorts_.size(); i++)
            if (asJackPorts_[i].portName == savedPort) { asJackSel_ = i + 1; break; }
    }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    // Last of the Linux backends, because it is the only one that is not
    // bit-perfect and the list reads as a ladder down from USB Direct.
    asBackendOptions_.push_back(AudioBackend::Bluetooth);
    asBtDevices_ = BtOutput::enumerateDevices();
    asBtSel_ = -1;     // no "(default)" row: a radio link has to be chosen
    {
        auto savedPath = db_.loadSetting("bt_device_path");
        for (int i = 0; i < (int)asBtDevices_.size(); i++)
            if (asBtDevices_[i].path == savedPath) { asBtSel_ = i; break; }
    }
#endif
#endif

    // The radio shows WHAT IS PLAYING, read straight off audioBackend_.
    //
    // It used to re-derive the answer from the saved "audio_backend" string,
    // and that is a second source of truth for a question that already has
    // one. The two disagreed in the case that matters most — a fresh install,
    // where nothing is saved: no string matched, the loop fell through to
    // index 0, and index 0 is ALWAYS USB Direct. Meanwhile create() defaults
    // to ALSA on Linux, WASAPI on Windows and AAudio on Android, never to USB
    // (probing for a DAC nobody plugged in makes a driver error the listener's
    // first impression). So the panel claimed USB Direct while the music came
    // out of the speakers.
    //
    // Found on a phone, but it was never Android's bug: a first-run Linux
    // build says USB Direct and plays through ALSA in exactly the same way.
    // The phone only made it audible.
    asBackendSelIdx_ = 0;
    for (int i = 0; i < (int)asBackendOptions_.size(); i++) {
        if (asBackendOptions_[i] == audioBackend_) { asBackendSelIdx_ = i; break; }
    }

    asHoverBackendRow_ = -1;
    asHoverDeviceRow_  = -1;
    asDeviceScrollY_ = 0;
    asHoverClose_ = asHoverApply_ = false;
    asBodyScrollY_ = 0;
    asBodyContentH_ = 0;
#ifdef _WIN32
    asHoverModeRow_ = -1;
#endif
    hoverSettingsItem_ = -1;
    activePanel_ = SettingsPanel::AudioSettings;
    btPollTick_ = 0;
    updateTimerNeed();   // the panel watches the route while it is on screen
    // The other moment: an association may have been granted, or headphones
    // connected, since this panel was last on screen.
    onBtRouteChanged();        // which headphones, and what is on the wire
    asBtCap_        = bt_codec::capability();
    asBtSelectable_ = bt_codec::selectableCodecs();
    asBtEditLoaded_ = false;   // re-seed from whatever is connected now
    invalidate();
}

void PlayerWindow::drawAudioSettings(Canvas& canvas, const LayoutRect& area) {
    LayoutRect content = panels::drawHeader(canvas, area, "Audio Output Settings", metrics_.scale,
                                            metrics_.text.header, asCloseRc_, true, asHoverClose_,
                                            "Return", metrics_.text.body);
    Rect c = toRect(content);
    float pad = metrics_.space(SP_LG);
    float btnH = metrics_.space(58.0f);
    asBodyArea_ = { content.left, content.top, content.right,
                    (int)((float)content.bottom - pad - btnH - pad) };
    int byApply = (int)(content.bottom - (btnH + pad));
    // One action fills the strip, same as Remove Selected and Select This Folder.
    auto asRects = panels::layoutButtonRow(content, pad, 1, metrics_.space(196.0f), 0.0f,
                                           metrics_.space(panels::kMinActionBtnW), byApply, (int)btnH,
                                           true, true);
    asBtnApply_ = asRects[0];
    panels::drawButton(canvas, asBtnApply_, "Apply", asHoverApply_, metrics_.text.body, true, true);

    const auto bodyClip = canvas.saveClip();
    canvas.setClip((float)asBodyArea_.left, (float)asBodyArea_.top,
                   (float)(asBodyArea_.right - asBodyArea_.left),
                   (float)(asBodyArea_.bottom - asBodyArea_.top));
    float y = (float)asBodyArea_.top + pad - (float)asBodyScrollY_;
    const float maxW = c.w - 2.0f * pad;
    const float lineH = metrics_.text.body * 1.4f;
    auto caption = [&](const char* s, ColorRef col) {
        y = panels::drawTerminusLabel(canvas, s, c.x + pad, y, metrics_.text.body,
                                      maxW, lineH, toColor(col));
    };

    caption("Output backend:", CLR_TEXT_DIM);
    y += metrics_.text.body * 0.4f;

    float rowH = metrics_.space(55.0f);
    asBackendRowRects_.assign(asBackendOptions_.size(), LayoutRect{});
    for (int i = 0; i < (int)asBackendOptions_.size(); i++) {
        LayoutRect rc = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + rowH) };
        bool sel = (i == asBackendSelIdx_);
        asBackendRowRects_[i] = drawSettingsRadio(canvas, rc, sel, (i == asHoverBackendRow_),
                                                  backendDisplayName(asBackendOptions_[i]),
                                                  metrics_.text.body);
        y += rowH;
    }
    y += metrics_.space(SP_MD);

    AudioBackend sel = asBackendOptions_.empty() ? AudioBackend::Usb : asBackendOptions_[asBackendSelIdx_];

    // The device list hugs its content and grows into whatever space is left
    // above the bottom-docked Apply button, instead of a fixed 6-row window.
    // With 10+ ALSA devices that fixed height hid everything past row 6 behind
    // a scroll with no affordance — drawScrollList clips silently and draws no
    // scrollbar, so a DAC in row 7 simply looked absent.
    float listBottomLimit = (float)asBodyArea_.bottom;
#ifdef _WIN32
    if (sel == AudioBackend::Wasapi)             // the Mode radios sit below the list
        listBottomLimit -= metrics_.space(SP_MD) + metrics_.text.body * 1.6f + 2.0f * rowH + metrics_.space(SP_MD);
#endif
    float listRowH = panelRowH();
    // 3-row floor keeps the empty-state messages below readable.
    auto listHeightFor = [&](int rowCount) {
        float minH  = 3.0f * listRowH;
        float avail = std::max(listBottomLimit - y, minH);
        return std::clamp((float)rowCount * listRowH, minH, avail);
    };

    if (sel == AudioBackend::Usb) {
        caption("USB DAC:", CLR_TEXT_DIM);
        std::vector<std::string> labels;
        for (auto& d : asUsbDevices_) labels.push_back(d.name);
        float listH = listHeightFor((int)labels.size());
        asDeviceListArea_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + listH) };
        asDeviceListRows_ = drawSettingsList(canvas, asDeviceListArea_, labels,
                                            asUsbSel_, (float)asDeviceScrollY_, listRowH,
                                            asHoverDeviceRow_, metrics_.text.body, pad);
        panels::drawScrollbar(canvas, asDeviceListArea_, (int)((float)labels.size() * listRowH),
                              asDeviceScrollY_, metrics_.scale);
        if (labels.empty()) {
            Rect a = toRect(asDeviceListArea_);
            panels::drawTerminusLabel(canvas, "No USB audio devices found.",
                                      a.x + metrics_.space(22.0f), a.y + metrics_.space(22.0f),
                                      metrics_.text.body, a.w - metrics_.space(44.0f), lineH,
                                      toColor(CLR_TEXT_DIM));
        }
        y += listH + metrics_.space(SP_MD);
    }
#ifdef _WIN32
    else if (sel == AudioBackend::Wasapi) {
        caption("Device:", CLR_TEXT_DIM);
        std::vector<std::string> labels;
        labels.push_back("(Default device)");
        for (auto& d : asWasapiDevices_) labels.push_back(wideToUtf8(d.name));
        float listH = listHeightFor((int)labels.size());
        asDeviceListArea_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + listH) };
        asDeviceListRows_ = drawSettingsList(canvas, asDeviceListArea_, labels,
                                            asWasapiSel_, (float)asDeviceScrollY_, listRowH,
                                            asHoverDeviceRow_, metrics_.text.body, pad);
        panels::drawScrollbar(canvas, asDeviceListArea_, (int)((float)labels.size() * listRowH),
                              asDeviceScrollY_, metrics_.scale);
        y += listH + metrics_.space(SP_MD);

        caption("Mode:", CLR_TEXT_DIM);
        static const char* kModeLabels[2] = {
            "Shared - other apps can play simultaneously",
            "Exclusive - lower latency, blocks other apps" };
        for (int i = 0; i < 2; i++) {
            LayoutRect rc = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + rowH) };
            bool s2 = (asExclusive_ == (i == 1));
            asModeRows_[i] = drawSettingsRadio(canvas, rc, s2, (i == asHoverModeRow_),
                                               kModeLabels[i], metrics_.text.body);
            y += rowH;
        }
        y += metrics_.space(SP_MD);
    }
#else
#ifdef MATRIX_HAVE_ALSA
    else if (sel == AudioBackend::Alsa) {
        caption("Device:", CLR_TEXT_DIM);
        std::vector<std::string> labels;
        labels.push_back("(System default)");
        for (auto& d : asAlsaDevices_) labels.push_back(d.name);
        float listH = listHeightFor((int)labels.size());
        asDeviceListArea_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + listH) };
        asDeviceListRows_ = drawSettingsList(canvas, asDeviceListArea_, labels,
                                            asAlsaSel_, (float)asDeviceScrollY_, listRowH,
                                            asHoverDeviceRow_, metrics_.text.body, pad);
        panels::drawScrollbar(canvas, asDeviceListArea_, (int)((float)labels.size() * listRowH),
                              asDeviceScrollY_, metrics_.scale);
        y += listH + metrics_.space(SP_MD);
    }
#endif
#ifdef MATRIX_HAVE_JACK
    else if (sel == AudioBackend::Jack) {
        caption("Starting port:", CLR_TEXT_DIM);
        std::vector<std::string> labels;
        labels.push_back("(Auto-connect to first available ports)");
        for (auto& p : asJackPorts_) labels.push_back(p.portName);
        float listH = listHeightFor((int)labels.size());
        asDeviceListArea_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + listH) };
        asDeviceListRows_ = drawSettingsList(canvas, asDeviceListArea_, labels,
                                            asJackSel_, (float)asDeviceScrollY_, listRowH,
                                            asHoverDeviceRow_, metrics_.text.body, pad);
        panels::drawScrollbar(canvas, asDeviceListArea_, (int)((float)labels.size() * listRowH),
                              asDeviceScrollY_, metrics_.scale);
        if (asJackPorts_.empty()) {
            Rect a = toRect(asDeviceListArea_);
            panels::drawTerminusLabel(canvas,
                "No running JACK server found (or no physical playback ports).",
                a.x + metrics_.space(22.0f), a.y + metrics_.space(98.0f),
                metrics_.text.body, a.w - metrics_.space(44.0f), lineH, toColor(CLR_TEXT_DIM));
        }
        y += listH + metrics_.space(SP_MD);
    }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    else if (sel == AudioBackend::Bluetooth) {
        caption("Headphones:", CLR_TEXT_DIM);
        std::vector<std::string> labels;
        for (auto& d : asBtDevices_) {
            // Three states, said on the row rather than discovered on Apply:
            // available, not connected, and already somebody else's. The last
            // one is the whole reason this backend can fail, so it is named
            // where the choice is made.
            std::string label = d.name;
            if (!d.connected)  label += "  - not connected";
            else if (d.busy)   label += "  - in use by another app";
            labels.push_back(std::move(label));
        }
        float listH = listHeightFor(std::max(1, (int)labels.size()));
        asDeviceListArea_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + listH) };
        asDeviceListRows_ = drawSettingsList(canvas, asDeviceListArea_, labels,
                                            asBtSel_, (float)asDeviceScrollY_, listRowH,
                                            asHoverDeviceRow_, metrics_.text.body, pad);
        panels::drawScrollbar(canvas, asDeviceListArea_, (int)((float)labels.size() * listRowH),
                              asDeviceScrollY_, metrics_.scale);
        if (asBtDevices_.empty()) {
            Rect a = toRect(asDeviceListArea_);
            panels::drawTerminusLabel(canvas,
                "No paired A2DP device. Pair and connect a pair of headphones first.",
                a.x + metrics_.space(22.0f), a.y + metrics_.space(98.0f),
                metrics_.text.body, a.w - metrics_.space(44.0f), lineH, toColor(CLR_TEXT_DIM));
        }
        y += listH + metrics_.space(SP_MD);

        // The one thing this backend is not, stated where it is chosen rather
        // than left to the signal chain to reveal after a track has started.
        caption("SBC is a lossy encode - this route can never be bit-perfect.", CLR_WARNING);
        // Said BEFORE Apply, because Apply is what restarts the sound server.
        // Once the claim is held the warning is a fact, not a question.
        if (btclaim::held()) {
            caption("Bluetooth is claimed from PipeWire. Other apps cannot use Bluetooth "
                    "output or its microphone until you close Matrix Player or apply another output.",
                    CLR_TEXT_DIM);
        } else {
            caption("Apply restarts the audio server (PipeWire) for 1-2 s. Other apps cannot "
                    "use Bluetooth output or its microphone until you close Matrix Player or apply another output.",
                    CLR_WARNING);
        }
        y += metrics_.space(SP_MD);
    }
#endif
#ifdef MATRIX_HAVE_AAUDIO
    else if (sel == AudioBackend::AAudio) {
        // No device list at all, and the empty rect matters: it is what the
        // hit-test reads, so leaving the previous backend's list rect behind
        // would keep those rows clickable under a panel that no longer draws
        // them.
        asDeviceListArea_ = {};
        asDeviceListRows_.clear();
        caption("Android chooses the output route itself, and follows it when you "
                "plug in headphones - there is no device to pick here.", CLR_TEXT_DIM);
        caption("16-bit output. Not a bit-perfect path for deeper sources.", CLR_TEXT_DIM);
        y += metrics_.space(SP_MD);

        // The one thing on this route that CAN be chosen. Android owns which
        // device the audio goes to; it does not own which codec carries it
        // there, and on a phone that encode is the largest thing in the chain.
        drawBluetoothCodecSection(canvas, c, y, pad);
    }
#endif
#ifdef MATRIX_HAVE_AOAS
    else if (sel == AudioBackend::Aoas) {
        // No device list, same reason as AAudio: the DAC belongs to the AOAS
        // service, and the empty rect matters (it is what the hit-test reads,
        // so a stale list rect would keep dead rows clickable).
        asDeviceListArea_ = {};
        asDeviceListRows_.clear();
        caption("Playback goes through the AOAS service, which owns the USB "
                "permission and the DAC's isochronous stream - bit-exact, "
                "and silent across app switches. AOAS must be installed and "
                "signed with the same key as this app. There is no device to pick here.",
                CLR_TEXT_DIM);
        y += metrics_.space(SP_MD);
    }
#endif
#endif

    asBodyContentH_ = (int)(y - ((float)asBodyArea_.top + pad - (float)asBodyScrollY_));
    asBodyScrollY_ = snapScroll(asBodyScrollY_, asBodyContentH_,
                                asBodyArea_.bottom - asBodyArea_.top,
                                std::max(1, (int)panelRowH()));
    canvas.restoreClip(bodyClip);
    canvas.clearClip();
}

// ── Bluetooth codec, inside the Audio Settings panel ────────────────────────
//
// Three states, and the panel says which one it is in rather than offering
// controls that quietly do nothing:
//
//   Unavailable  — no Bluetooth, or this ROM has no codec control at all.
//   ReadOnly     — the codec can be NAMED but not changed. Still worth drawing:
//                  the encode is happening either way, and saying so is the
//                  same duty the signal chain has. Offers the two doors that
//                  lead to Writable.
//   Writable     — the controls, and Apply saves them against this MAC.
//
// Seeded once per device from what is saved, falling back to what is actually
// running — so the panel opens showing the truth rather than a default nobody
// chose.
void PlayerWindow::seedBtEditFromDevice() {
    if (asBtEditLoaded_ || btDevice_.empty()) return;
    BtCodecPref saved;
    if (db_.loadBtCodec(btDevice_.mac, saved)) {
        asBtEdit_.codec       = saved.codec;
        asBtEdit_.sampleRate  = saved.sampleRate;
        asBtEdit_.bits        = saved.bits;
        asBtEdit_.channelMode = saved.channelMode ? saved.channelMode : bt_codec::kStereo;
        asBtEdit_.ldacQuality = saved.ldacQuality;
    } else if (btActive_.valid()) {
        asBtEdit_ = btActive_;
    } else {
        return;   // nothing to seed from yet; try again next frame
    }

    // ── The seed must be ONE bit, and a real one ────────────────────────────
    //
    // sampleRate and bits are AOSP bitmasks, and both label functions switch on
    // a single bit — so anything else falls through to "" and the button draws
    // EMPTY. Two values reach here that are not single bits: a BtCodecPref that
    // has never been written defaults both fields to 0 (core/include/core/db.h),
    // and a config read back from a stack that reported a CAPABILITY rather
    // than a selection carries a union such as 0xF (44.1|48|88.2|96) or 0x7
    // (16|24|32).
    //
    // A blank button is only half the damage. handleBluetoothCodecClick()
    // searches its list for the current value and leaves idx at 0 when it finds
    // nothing, so the first tap lands on entry ONE — 48 kHz, or 24-bit — and
    // the first entry can never be reached by tapping at all.
    //
    // Falling back to what is actually running, then to the lowest bit of a
    // union, then to the CD case, in that order: each step is a narrower claim
    // than the one before it, and the last is the only one that invents
    // anything.
    const auto oneBit = [](int v) { return v != 0 && (v & (v - 1)) == 0; };
    const auto lowestBit = [](int v) { return v & -v; };

    if (!oneBit(asBtEdit_.sampleRate)) {
        asBtEdit_.sampleRate =
            oneBit(btActive_.sampleRate) ? btActive_.sampleRate
          : asBtEdit_.sampleRate         ? lowestBit(asBtEdit_.sampleRate)
                                         : bt_codec::kRate44100;
    }
    if (!oneBit(asBtEdit_.bits)) {
        asBtEdit_.bits =
            oneBit(btActive_.bits) ? btActive_.bits
          : asBtEdit_.bits         ? lowestBit(asBtEdit_.bits)
                                   : bt_codec::kBits16;
    }
    if (asBtEdit_.channelMode == 0) asBtEdit_.channelMode = bt_codec::kStereo;
    // ldacQualityLabel() switches on 0..3 and blanks on anything else. The
    // Java side already folds AOSP's 1000-based constants down (activeConfig),
    // but a row saved before it did so would still be out of range.
    if (asBtEdit_.ldacQuality < bt_codec::kLdac990 ||
        asBtEdit_.ldacQuality > bt_codec::kLdacAdaptive)
        asBtEdit_.ldacQuality = bt_codec::kLdac990;

    asBtEditLoaded_ = true;
}

void PlayerWindow::drawBluetoothCodecSection(Canvas& canvas, const Rect& c, float& y, float pad) {
    // Cleared unconditionally: these rects are what the hit-test reads, so
    // leaving last frame's behind would keep controls clickable that are no
    // longer drawn — the same trap the device-list rect documents above.
    asBtCodecRows_.clear();
    asBtRateRc_ = asBtBitsRc_ = asBtQualityRc_ = asBtEnableRc_ = asBtForgetRc_ = LayoutRect{};

    const bt_codec::Capability cap = asBtCap_;   // cached; see the declaration
    if (cap == bt_codec::Capability::Unavailable && btDevice_.empty()) return;

    const float maxW = c.w - 2.0f * pad;
    const float lineH = metrics_.text.body * 1.5f;
    auto caption = [&](const std::string& s, ColorRef col, float sz) {
        y = panels::drawTerminusLabel(canvas, s, c.x + pad, y, sz, maxW, lineH, toColor(col));
    };

    caption("Bluetooth codec", CLR_TEXT_DIM, metrics_.text.body);

    if (btDevice_.empty()) {
        caption("No Bluetooth headphones connected.", CLR_TEXT_DIM, metrics_.text.body);
        return;
    }

    caption(btDevice_.name, CLR_TEXT_PRIMARY, metrics_.text.body);

    // What is actually running, always — this needs no permission and it is the
    // single most useful line on the page for a listener on Bluetooth.
    const std::string now = btActive_.valid() ? bt_codec::summary(btActive_)
                                              : std::string("unknown");
    caption("Now: " + now, btActive_.valid() ? CLR_WARNING : CLR_TEXT_DIM, metrics_.text.body);

    if (cap != bt_codec::Capability::Writable) {
        caption("This phone has not granted codec control. Two ways to get it:",
                CLR_TEXT_DIM, metrics_.text.body);

        const float btnH = metrics_.space(50.0f);
        asBtEnableRc_ = { (int)(c.x + pad), (int)y,
                          (int)(c.x + pad + metrics_.space(330.0f)), (int)(y + btnH) };
        panels::drawButton(canvas, asBtEnableRc_, "Pair as companion device",
                           asHoverBtEnable_, metrics_.text.body, false, true);
        y += btnH + metrics_.space(SP_SM);

        caption("...or, from a computer, once:", CLR_TEXT_DIM, metrics_.text.body);
        caption(bt_codec::adbGrantCommand(), CLR_TEXT_SECONDARY, metrics_.text.secondary);
        return;
    }

    seedBtEditFromDevice();

    // Codec, as radio rows — the same widget the backend list above uses, so
    // the two read as one page rather than two idioms.
    //
    // The rows are WHAT THESE HEADPHONES CAN TAKE, asked of the stack. They
    // used to be a fixed five (SBC, AAC, aptX, aptX HD, LDAC), which was wrong
    // in both directions on the hardware this was tested on: an LG-PL7 that
    // speaks only SBC and AAC was offered LDAC and two flavours of aptX, and
    // no device could ever be offered LC3, Opus or aptX Adaptive, because they
    // were not in the enum. A settings page that lists choices the device will
    // refuse is the same failure as one that hides choices it would accept.
    const float rowH = metrics_.space(48.0f);
    asBtCodecRows_.assign(asBtSelectable_.size(), LayoutRect{});
    for (int i = 0; i < (int)asBtSelectable_.size(); i++) {
        LayoutRect rc = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + rowH) };
        asBtCodecRows_[i] = drawSettingsRadio(canvas, rc,
                                              asBtEdit_.codec == asBtSelectable_[i].id,
                                              (i == asHoverBtCodecRow_),
                                              asBtSelectable_[i].name,
                                              metrics_.text.body);
        y += rowH;
    }
    if (asBtSelectable_.empty()) {
        // An empty list means the QUESTION went unanswered, never "this device
        // supports nothing" — see bt_codec.hh. Drawing no rows and saying
        // nothing would read as the second, which is a claim we cannot make.
        // LITERAL both before AND after the embedded device name — unwrapped
        // per the two-part rule; the name must not be re-cased mid-sentence.
        caption("This phone will not say which codecs " + btDevice_.name +
                " supports, so none can be offered.", CLR_TEXT_DIM, metrics_.text.body);
    }
    y += metrics_.space(SP_SM);

    // Rate, depth and LDAC quality cycle in place. Three more radio groups
    // would be fifteen rows for settings that are picked once and then left,
    // and the panel has a bottom.
    // Rate, depth and LDAC quality: each label is chosen from a small, fixed,
    // developer-authored set (see bt_codec.hh), not open-ended data — chrome,
    // wrapped like any other button.
    const float btnH = metrics_.space(50.0f);
    const float btnW = metrics_.space(200.0f);
    float bx = (float)c.x + pad;
    asBtRateRc_ = { (int)bx, (int)y, (int)(bx + btnW), (int)(y + btnH) };
    panels::drawButton(canvas, asBtRateRc_, bt_codec::sampleRateLabel(asBtEdit_.sampleRate),
                       asHoverBtRate_, metrics_.text.body, false, true);
    bx += btnW + metrics_.space(SP_SM);
    asBtBitsRc_ = { (int)bx, (int)y, (int)(bx + btnW), (int)(y + btnH) };
    panels::drawButton(canvas, asBtBitsRc_, bt_codec::bitDepthLabel(asBtEdit_.bits),
                       asHoverBtBits_, metrics_.text.body, false, true);
    bx += btnW + metrics_.space(SP_SM);
    // Only LDAC has a quality. Drawing the control for the others would be
    // offering a setting that codec does not have.
    if (asBtEdit_.codec == bt_codec::kLdac) {
        asBtQualityRc_ = { (int)bx, (int)y, (int)(bx + btnW), (int)(y + btnH) };
        panels::drawButton(canvas, asBtQualityRc_,
                           bt_codec::ldacQualityLabel(asBtEdit_.ldacQuality),
                           asHoverBtQuality_, metrics_.text.body, false, true);
    }
    y += btnH + metrics_.space(SP_SM);

    BtCodecPref existing;
    if (db_.loadBtCodec(btDevice_.mac, existing)) {
        asBtForgetRc_ = { (int)(c.x + pad), (int)y,
                          (int)(c.x + pad + metrics_.space(200.0f)), (int)(y + btnH) };
        panels::drawButton(canvas, asBtForgetRc_, "Forget", asHoverBtForget_, metrics_.text.body, false, true);
        y += btnH + metrics_.space(SP_SM);
    }

    caption("Apply saves this against these headphones and re-applies it "
            "whenever they reconnect.", CLR_TEXT_DIM, metrics_.text.secondary);
    if (!btNotice_.empty())
        caption(btNotice_, CLR_WARNING, metrics_.text.secondary);
}

// Returns true when the click was this section's. Each control cycles rather
// than opening a menu: a popup is a second surface to lay out and dismiss, and
// these are four short lists.
bool PlayerWindow::handleBluetoothCodecClick(int x, int y) {
    if (ptInRect(asBtEnableRc_, x, y)) {
        // The system dialog. The result is not read back — this app's activity
        // is the platform's own NativeActivity and has nowhere to override
        // onActivityResult — so the association is re-checked when Android
        // tells us, through nativeOnAssociationChanged.
        bt_codec::requestAssociation(btDevice_.mac);
        return true;
    }
    if (ptInRect(asBtForgetRc_, x, y)) {
        db_.clearBtCodec(btDevice_.mac);
        // Nothing is un-applied: the headphones keep whatever they negotiated.
        // Forgetting means "stop choosing for me", not "undo what is playing".
        btNotice_.clear();
        invalidate();
        return true;
    }
    for (int i = 0; i < (int)asBtCodecRows_.size(); i++) {
        if (!ptInRect(asBtCodecRows_[i], x, y)) continue;
        if (i >= (int)asBtSelectable_.size()) break;   // list refreshed under the click
        asBtEdit_.codec = asBtSelectable_[i].id;
        invalidate();
        return true;
    }
    if (ptInRect(asBtRateRc_, x, y)) {
        static const int kRates[] = { bt_codec::kRate44100, bt_codec::kRate48000,
                                      bt_codec::kRate88200, bt_codec::kRate96000 };
        int idx = 0;
        for (int i = 0; i < 4; i++) if (kRates[i] == asBtEdit_.sampleRate) idx = i;
        asBtEdit_.sampleRate = kRates[(idx + 1) % 4];
        invalidate();
        return true;
    }
    if (ptInRect(asBtBitsRc_, x, y)) {
        static const int kBits[] = { bt_codec::kBits16, bt_codec::kBits24, bt_codec::kBits32 };
        int idx = 0;
        for (int i = 0; i < 3; i++) if (kBits[i] == asBtEdit_.bits) idx = i;
        asBtEdit_.bits = kBits[(idx + 1) % 3];
        invalidate();
        return true;
    }
    if (ptInRect(asBtQualityRc_, x, y)) {
        asBtEdit_.ldacQuality = (asBtEdit_.ldacQuality + 1) % 4;
        invalidate();
        return true;
    }
    return false;
}

void PlayerWindow::applyAudioSettingsPanel() {
    onStop();

    // Close the OUTGOING backend here, by name, before the new one replaces it.
    // This used to be left to the unique_ptr assignment below — so a backend's
    // entire teardown ran inside a destructor inside a mouse-click callback,
    // which is where a JACK client whose server had already died took the whole
    // app down with no message (see JackSink::live()). onStop() only stops the
    // output; nothing called close() at all. Safe for every backend:
    // UsbAudioOutput::close() is a no-op by design (audio_output.h).
    if (output_) {
        output_->stop();
        output_->close();
    }
    output_.reset();

    AudioBackend sel = asBackendOptions_.empty() ? AudioBackend::Usb : asBackendOptions_[asBackendSelIdx_];
    audioBackend_ = sel;
#ifdef MATRIX_HAVE_XBOOM
    // The control link belongs to one Bluetooth output; any apply drops it and
    // the next volume key reopens it for whatever is chosen now.
    speakerVol_.close();
#endif

#if defined(MATRIX_HAVE_BLUETOOTH) && !defined(_WIN32)
    // Leaving Bluetooth hands the adapter back to PipeWire. Done here rather
    // than at the next launch so other apps get it back NOW. A no-op unless the
    // claim is held, so the common backends never pay for a restart.
    if (sel != AudioBackend::Bluetooth) {
        std::string err;
        if (!btclaim::release(err)) audioNotice_ = err;
        btClaimAsked_ = btClaimAcked_ = false;   // returning to Bluetooth asks again
    }
#endif

    if (sel == AudioBackend::Usb) {
        db_.saveSetting("audio_backend", "usb");
        if (asUsbSel_ >= 0 && asUsbSel_ < (int)asUsbDevices_.size()) {
            char buf[8];
            snprintf(buf, sizeof(buf), "%04X", asUsbDevices_[asUsbSel_].vid);
            db_.saveSetting("usb_vid", buf);
            snprintf(buf, sizeof(buf), "%04X", asUsbDevices_[asUsbSel_].pid);
            db_.saveSetting("usb_pid", buf);
        }
        auto vidStr = db_.loadSetting("usb_vid");
        auto pidStr = db_.loadSetting("usb_pid");
        uint16_t vid = vidStr.empty() ? (uint16_t)0x32BB : (uint16_t)strtoul(vidStr.c_str(), nullptr, 16);
        uint16_t pid = pidStr.empty() ? (uint16_t)0x0004 : (uint16_t)strtoul(pidStr.c_str(), nullptr, 16);
        usbDriver_.close();
        usbOpen_ = usbDriver_.open(vid, pid);
        if (usbOpen_) {
            usbDriver_.parseDescriptors();
        } else {
            char msgBuf[96];
            snprintf(msgBuf, sizeof(msgBuf),
                "USB DAC not found (VID=%04X PID=%04X) \xE2\x80\x94 check Audio Settings.",
                vid, pid);
            audioNotice_ = msgBuf;
            invalidate();
        }
        output_ = std::make_unique<UsbAudioOutput>(usbDriver_);
    }
#ifdef _WIN32
    else if (sel == AudioBackend::Wasapi) {
        db_.saveSetting("audio_backend", "wasapi");
        std::string devId;
        if (asWasapiSel_ > 0 && asWasapiSel_ <= (int)asWasapiDevices_.size())
            devId = wideToUtf8(asWasapiDevices_[asWasapiSel_ - 1].id);
        db_.saveSetting("wasapi_device_id", devId);
        db_.saveSetting("wasapi_mode", asExclusive_ ? "exclusive" : "shared");
        wasapiDeviceId_ = utf8ToWide(devId);
        wasapiMode_ = asExclusive_ ? WasapiMode::Exclusive : WasapiMode::Shared;
        output_ = std::make_unique<WasapiOutput>(wasapiDeviceId_, wasapiMode_);
    }
#else
#ifdef MATRIX_HAVE_ALSA
    else if (sel == AudioBackend::Alsa) {
        db_.saveSetting("audio_backend", "alsa");
        std::string devId;
        if (asAlsaSel_ > 0 && asAlsaSel_ <= (int)asAlsaDevices_.size())
            devId = asAlsaDevices_[asAlsaSel_ - 1].deviceId;
        db_.saveSetting("alsa_device_id", devId);
        alsaDeviceId_ = devId.empty() ? "default" : devId;
        output_ = std::make_unique<AlsaOutput>(alsaDeviceId_);
    }
#endif
#ifdef MATRIX_HAVE_JACK
    else if (sel == AudioBackend::Jack) {
        db_.saveSetting("audio_backend", "jack");
        std::string port;
        if (asJackSel_ > 0 && asJackSel_ <= (int)asJackPorts_.size())
            port = asJackPorts_[asJackSel_ - 1].portName;
        db_.saveSetting("jack_port", port);
        jackStartPort_ = port;
        output_ = std::make_unique<JackOutput>(jackStartPort_);
    }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    else if (sel == AudioBackend::Bluetooth) {
        db_.saveSetting("audio_backend", "bt");
        std::string path;
        if (asBtSel_ >= 0 && asBtSel_ < (int)asBtDevices_.size())
            path = asBtDevices_[asBtSel_].path;
        db_.saveSetting("bt_device_path", path);
        btDevicePath_ = path;
        // The listener has read the warning and pressed Apply: this is the
        // moment PipeWire is restarted. A failure is reported and the output
        // is still built, so its own error says what else is wrong.
        btClaimAcked_ = true;   // Apply IS the consent; onPlay need not ask again
        ensureBtClaim();
        output_ = std::make_unique<BtOutput>(btDevicePath_);
        if (path.empty())
            audioNotice_ = "No Bluetooth device chosen — pick a pair of headphones "
                           "in Audio Settings.";
    }
#endif
#ifdef MATRIX_HAVE_AAUDIO
    else if (sel == AudioBackend::AAudio) {
        db_.saveSetting("audio_backend", "aaudio");
        output_ = std::make_unique<AAudioOutput>();

        // The Bluetooth codec is saved and applied here, with the rest of this
        // panel's Apply. It is NOT part of the output backend — nothing above
        // this line touches it and it survives the backend being rebuilt —
        // but it IS one of the choices this page offers, and a listener who
        // presses Apply means all of them.
        if (!btDevice_.empty() && asBtEdit_.valid() &&
            bt_codec::capability() == bt_codec::Capability::Writable) {
            bt_codec::Config want = asBtEdit_;
            if (!want.channelMode) want.channelMode = bt_codec::kStereo;
            BtCodecPref pref;
            pref.mac         = btDevice_.mac;
            pref.deviceName  = btDevice_.name;
            pref.codec       = want.codec;
            pref.sampleRate  = want.sampleRate;
            pref.bits        = want.bits;
            pref.channelMode = want.channelMode;
            pref.ldacQuality = want.ldacQuality;
            // Saved BEFORE it is attempted, and deliberately so: the choice is
            // the listener's and it should outlive a stack that refuses it
            // today. The next reconnect tries again.
            db_.saveBtCodec(pref.mac, pref);
            // A deliberate request supersedes the automatic one, and marks this
            // device as already acted on: without this the apply below bounces
            // the link, the device returns looking new, and the AUTOMATIC path
            // would then apply the saved value on top of the one the listener
            // just asked for.
            btAutoAppliedMac_ = pref.mac;
            // NEVER APPLY WHAT IS ALREADY RUNNING. The automatic path already
            // refuses that, because setCodecConfigPreference tears A2DP down
            // even for a no-op, and on this phone the audio HAL's software
            // encoder port then stays DISABLED until the headphones reconnect
            // — silent music, PLAYING on screen. Apply used to send it every
            // time the listener saved AAudio, codec unchanged. Skip, still
            // save; a real codec change still goes out.
            if (btActive_.valid() && btActive_ == want) {
                btNotice_.clear();
            } else if (!bt_codec::apply(pref.mac, want)) {
                btNotice_ = "The Bluetooth stack refused " +
                            bt_codec::codecName(want.codec) + " \xE2\x80\x94 saved anyway, "
                            "and it will be tried again on the next connection.";
            } else {
                btSettleUntilMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch()).count()
                                 + kBtSettleMs;
                btNotice_.clear();
            }
        }
    }
#endif
#ifdef MATRIX_HAVE_AOAS
    else if (sel == AudioBackend::Aoas) {
        db_.saveSetting("audio_backend", "aoas");
        output_ = std::make_unique<AoasOutput>();
    }
#endif
#endif

    closeActivePanel();
}

// ── EQ Settings panel ────────────────────────────────────────────────────────

void PlayerWindow::onEqSettings() {
    hoverSettingsItem_ = -1;
    panelFromSidebar_ = false;   // the sidebar path re-arms this after calling
    eqDeviceKey_ = getActiveDeviceKey();
    markEqAssignmentDirty();     // the device just changed under the header line
    eqBitperfectActive_ = bitperfectMode_.load();
    eqSearch_.clear();
    eqSearchFocused_ = false;
    syncKeyboard();              // the panel opens with nothing focused
    eqSelectedRow_ = -1;
    eqHoverRow_ = -1;
    eqScrollY_ = 0;
    eqBodyScrollY_ = 0;
    eqHoverClose_ = eqHoverAssign_ = eqHoverClear_ = false;
    eqHoverTabAll_ = eqHoverTabMine_ = eqHoverPin_ = eqHoverRemove_ = false;
    eqHoverTabRecommended_ = false;
    // Opens on whichever tab has something to show: jumping a listener with a
    // saved set straight into 5000 catalogue entries buries the four rows they
    // actually use.
    reloadEqHeadphones();
    eqShowMine_ = !eqHeadphones_.empty();
    eqRefilter();
    activePanel_ = SettingsPanel::EqSettings;
    invalidate();
}

void PlayerWindow::eqRefilter() {
    ensureEqProfiles();
    eqFilteredIndices_.clear();
    std::string needle = eqSearch_;
    for (auto& ch : needle) ch = (char)std::tolower((unsigned char)ch);
    auto& all = eqProfiles_.getAll();
    for (int i = 0; i < (int)all.size(); i++) {
        // "My Drivers" is a filter over the SAME list and the same
        // selection, not a second list — one selection means Pin/Remove can
        // never act on a row other than the visibly highlighted one.
        if (eqShowMine_ &&
            !isKnownHeadphone({ all[i].name, all[i].source, all[i].form }))
            continue;
        std::string nameLower = all[i].name;
        for (auto& ch : nameLower) ch = (char)std::tolower((unsigned char)ch);
        if (!needle.empty() && nameLower.find(needle) == std::string::npos) continue;
        // One row per model: keep the first of each run of the same name.
        //
        // The catalogue is sorted (name, rank), so the first row of a name IS
        // the highest-ranked measurement of it -- the same one AutoEq's own
        // website shows, verified against its results/README.md for all 6032
        // models. This is deliberately the same shape as the take-first that
        // site uses rather than anything cleverer: the ordering already carries
        // the decision, so the filter only has to not undo it.
        //
        // Never applied to My Drivers: that view is the listener's own saved
        // rows, and hiding one because a better measurement of the same model
        // exists would hide a profile they are actually using.
        if (eqRecommendedOnly_ && !eqShowMine_ && !eqFilteredIndices_.empty() &&
            all[eqFilteredIndices_.back()].name == all[i].name)
            continue;
        eqFilteredIndices_.push_back(i);
    }
    if (eqSelectedRow_ >= (int)eqFilteredIndices_.size()) eqSelectedRow_ = -1;
    // ...and the SCROLL, for the same reason. The list can shrink under an
    // offset that was valid a moment ago -- searching, switching tabs, or
    // removing the row that made it long. widgets::drawScrollList clips rather
    // than clamping, so a stranded offset does not render as a short list, it
    // renders as an EMPTY one: a panel that looks broken rather than scrolled.
    // Two of the four callers already reset this by hand and the Remove path
    // did not; doing it here means none of them has to remember.
    const int listH = eqListArea_.bottom - eqListArea_.top;
    const int pitch = std::max(1, (int)panelRowH());
    eqScrollY_ = snapScroll(eqScrollY_,
                            (int)eqFilteredIndices_.size() * pitch, listH, pitch);
}

// The saved row eqSelectedRow_ points at, or nullptr — the bridge between the
// panel's profile-indexed list and eq_headphones. Pin/Remove need the saved
// entry (for its pinned flag), not just the profile.
const EqHeadphone* PlayerWindow::eqSelectedHeadphone() const {
    ensureEqProfiles();
    if (eqSelectedRow_ < 0 || eqSelectedRow_ >= (int)eqFilteredIndices_.size())
        return nullptr;
    const auto& p = eqProfiles_.getAll()[eqFilteredIndices_[eqSelectedRow_]];
    for (const auto& h : eqHeadphones_)
        if (h.name == p.name && h.source == p.source && h.form == p.form)
            return &h;
    return nullptr;
}

void PlayerWindow::drawEqSettings(Canvas& canvas, const LayoutRect& area) {
    ensureEqProfiles();
    LayoutRect content = panels::drawHeader(canvas, area, "EQ / AutoEQ Profiles", metrics_.scale,
                                            metrics_.text.header, eqCloseRc_, true, eqHoverClose_,
                                            "Return", metrics_.text.body);
    Rect c = toRect(content);
    float pad = metrics_.space(SP_LG);
    float y = c.y + pad;
    const float maxW = c.w - 2.0f * pad;
    // The bitmap is taller than the type role (32 px drawn for an ~18 px
    // secondary at the reference). Stepping by 1.5× the role put the next
    // line through the one above it — Device and the assignment read as
    // one crushed pair. The step is the cell plus the page's own pad, so
    // the two facts have the same air as the rest of this column.
    const float lineH = terminusDrawnHeight(metrics_.text.secondary) + pad;
    auto caption = [&](const std::string& s, ColorRef col, float sz) {
        y = panels::drawTerminusLabel(canvas, s, c.x + pad, y, sz, maxW, lineH, toColor(col));
    };

    // Mono, because "32BB:0004" is an identifier, not a name. The family
    // already carries a face that says so, and it is the one with the most
    // legibility headroom of the four (9.14px floor against the serif's
    // 18.29px — see min_text_size in the root CMakeLists). Driver and album
    // names stay serif: the rule is about what the string IS, not where it sits.
    // Both header lines come from the cache: the assignment is a database read,
    // and re-running it per frame bought nothing — see eqAssignLineDirty_.
    if (eqAssignLineDirty_) {
        eqDeviceLine_ = "Device: " + eqDeviceKey_;
        EqAssignment assign;
        if (db_.loadEqAssignment(eqDeviceKey_, assign) || db_.loadEqAssignment("global", assign))
            eqAssignLine_ = "Current EQ: " + assign.name;
        else
            eqAssignLine_ = "No EQ assigned";
        eqAssignLineDirty_ = false;
    }

    caption(eqDeviceLine_, CLR_TEXT_DIM, metrics_.text.secondary);
    caption(eqAssignLine_, CLR_ACCENT, metrics_.text.secondary);

    if (eqBitperfectActive_) {
        caption("Bitperfect mode active - EQ applies once Reference EQ mode is enabled.",
                CLR_TEXT_DIM, metrics_.text.secondary);
    }

    float btnH = metrics_.space(58.0f);
    int by = (int)(content.bottom - (btnH + pad));
    int eqBtnCount = eqShowMine_ ? 3 : 2;
    auto eqBtnRects = panels::layoutButtonRow(content, pad, eqBtnCount, metrics_.space(277.0f),
                                              metrics_.space(SP_MD), metrics_.space(panels::kMinActionBtnW),
                                              by, (int)btnH, true, true);
    eqBtnAssign_ = eqBtnRects[0];
    if (eqShowMine_) {
        const EqHeadphone* sel = eqSelectedHeadphone();
        eqBtnPin_    = eqBtnRects[1];
        eqBtnRemove_ = eqBtnRects[2];
        eqBtnClear_  = {};
        panels::drawButton(canvas, eqBtnAssign_, "Select", eqHoverAssign_, metrics_.text.body, true, true);
        panels::drawButton(canvas, eqBtnPin_,
                           (sel && sel->pinned) ? "Unpin" : "Pin",
                           eqHoverPin_, metrics_.text.body, false, true);
        panels::drawButton(canvas, eqBtnRemove_, "Remove", eqHoverRemove_, metrics_.text.body, false, true);
    } else {
        eqBtnClear_  = eqBtnRects[1];
        eqBtnPin_    = {};
        eqBtnRemove_ = {};
        panels::drawButton(canvas, eqBtnAssign_, "Assign to Device", eqHoverAssign_, metrics_.text.body, true, true);
        panels::drawButton(canvas, eqBtnClear_, "Clear", eqHoverClear_, metrics_.text.body, false, true);
    }

    eqBodyArea_ = { content.left, (int)y, content.right, by - (int)pad };
    const auto eqBodyClip = canvas.saveClip();
    canvas.setClip((float)eqBodyArea_.left, (float)eqBodyArea_.top,
                   (float)(eqBodyArea_.right - eqBodyArea_.left),
                   (float)std::max(0, eqBodyArea_.bottom - eqBodyArea_.top));
    y = (float)eqBodyArea_.top - (float)eqBodyScrollY_;

    // Two views over one list: the saved set, or the whole catalogue. This is
    // also the ONLY place a saved pair is pinned or removed — the sidebar
    // block stays a pure switcher, with no room for a per-row × at space(277).
    {
        float tabH = metrics_.space(52.0f);
        // Three now: the two views, plus which measurements the catalogue view
        // shows. The third is only meaningful over the catalogue -- My Drivers
        // is the listener's own saved rows and never collapses -- so it is
        // drawn inactive there rather than hidden, because a control that
        // appears and disappears as you change tabs is harder to find than one
        // that is simply not lit.
        auto tabRects = panels::layoutButtonRow(content, pad, 3, metrics_.space(200.0f),
                                                metrics_.space(SP_SM), metrics_.space(panels::kMinActionBtnW),
                                                (int)y, (int)tabH, /*alignRight=*/false, /*fill=*/true);
        eqTabMine_ = tabRects[0];
        eqTabAll_  = tabRects[1];
        eqTabRecommended_ = tabRects[2];
        auto tab = [&](const LayoutRect& rc, const char* label, bool active, bool hovered) {
            Rect r = toRect(rc);
            // Accent = state, hover = neutral (UI_DESIGN_SYSTEM.md §1.4).
            if (active)
                canvas.rect(r.x, r.y, r.w, r.h,
                            toColor(CLR_ACCENT, UI_SELECT_TINT_ALPHA), UI_CORNER_RADIUS);
            else if (hovered)
                canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_HOVER), UI_CORNER_RADIUS);
            if (active)
                canvas.rect(r.x, r.y + r.h - metrics_.stroke(2.0f), r.w,
                            metrics_.stroke(2.0f), toColor(CLR_ACCENT));
            const ColorRef col = active ? CLR_ACCENT : CLR_TEXT_SECONDARY;
            const std::string shown = terminusEllipsize(label, metrics_.text.body, r.w);
            const float tw = terminusTextWidth(shown, metrics_.text.body);
            drawTerminusText(canvas, shown, r.x + std::max(0.0f, (r.w - tw) * 0.5f),
                             r.y + r.h * 0.5f - metrics_.text.body * 0.5f,
                             metrics_.text.body, toColor(col));
        };
        tab(eqTabMine_, "My Drivers", eqShowMine_,  eqHoverTabMine_);
        tab(eqTabAll_,  "All Profiles",  !eqShowMine_, eqHoverTabAll_);
        tab(eqTabRecommended_, eqRecommendedOnly_ ? "Best only" : "Every source",
            !eqShowMine_ && eqRecommendedOnly_, eqHoverTabRecommended_);
        y += tabH + metrics_.space(SP_SM);
    }

    eqSearchRc_ = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + metrics_.space(55.0f)) };
    panels::drawTerminusSearchField(canvas, eqSearchRc_, eqSearch_, eqSearchFocused_,
                                    "Search profiles", metrics_.text.body);
    y += metrics_.space(55.0f) + pad;

    std::vector<std::string> labels;
    labels.reserve(eqFilteredIndices_.size());
    auto& all = eqProfiles_.getAll();
    for (int idx : eqFilteredIndices_) {
        std::string label = all[idx].name;
        if (!all[idx].form.empty()) label += "  (" + all[idx].form + ")";
        // WHICH measurement, once more than one of a model can be on screen.
        // Without it the All view is unreadable: 3036 rows of the old
        // catalogue shared an identical label with another row, so searching
        // "hd 650" gave twelve results of which six were indistinguishable and
        // picking between them was guesswork. AutoEq's own list says
        // "by <source>" / "on <rig>" for exactly this reason.
        if (!eqRecommendedOnly_ || eqShowMine_) {
            label += " / " + all[idx].source;
            if (!all[idx].rig.empty()) label += " / " + all[idx].rig;
        }
        // In the saved view, say which rows are pinned — pinned is the one
        // property that changes what Remove and the prune will do to a row.
        if (eqShowMine_) {
            for (const auto& h : eqHeadphones_) {
                if (h.name == all[idx].name && h.source == all[idx].source &&
                    h.form == all[idx].form) {
                    if (h.pinned) label += " - pinned";
                    break;
                }
            }
        }
        labels.push_back(label);
    }
    float eqRowH = panelRowH();
    // Viewport is whatever is left above the docked buttons, same rule as
    // Audio's device list: a catalogue of thousands must scroll INSIDE the
    // list, not stretch the list to the length of the catalogue and hope
    // the parent clip hides the rest.
    const float avail = std::max(eqRowH, (float)eqBodyArea_.bottom - y);
    const float listH = avail;
    // Same left and right as Device / the assignment / the search field.
    // The list used to run to the panel edge while those sat in by `pad`.
    const int col = (int)pad;
    LayoutRect listArea = { content.left + col, (int)y, content.right - col, (int)(y + listH) };
    eqListArea_ = listArea;
    eqListRows_ = drawSettingsList(canvas, listArea, labels,
                                   eqSelectedRow_, (float)eqScrollY_, eqRowH,
                                   eqHoverRow_, metrics_.text.body,
                                   metrics_.space(SP_SM));
    panels::drawScrollbar(canvas, listArea, (int)((float)labels.size() * eqRowH),
                          eqScrollY_, metrics_.scale);
    if (labels.empty()) {
        Rect a = toRect(listArea);
        // The saved view's empty state explains the rule rather than just
        // reporting nothing: "no profiles match" would read as a bug to
        // someone who has assigned a profile and not yet listened to it.
        // All THREE branches are fixed literals (no data embedded) — safe to
        // wrap uniformly regardless of which one is picked at runtime.
        const char* msg = eqShowMine_
            ? (eqSearch_.empty()
                 ? "No drivers saved yet - pick a profile under All Profiles "
                   "and listen for a minute."
                 : "No saved drivers match.")
            : "No profiles match.";
        panels::drawTerminusLabel(canvas, msg,
                                  a.x + metrics_.space(22.0f), a.y + metrics_.space(22.0f),
                                  metrics_.text.body, a.w - metrics_.space(44.0f),
                                  metrics_.text.body * 1.4f, toColor(CLR_TEXT_DIM));
    }

    eqBodyContentH_ = (int)((y + listH) - ((float)eqBodyArea_.top - (float)eqBodyScrollY_));
    eqBodyScrollY_ = snapScroll(eqBodyScrollY_, eqBodyContentH_,
                                std::max(0, eqBodyArea_.bottom - eqBodyArea_.top),
                                std::max(1, (int)panelRowH()));
    canvas.restoreClip(eqBodyClip);
    canvas.clearClip();
}

// ── Playlists section ───────────────────────────────────────────────────────
//
// Three generated lists, each of which IS its query (see core/include/core/db.h):
// nothing is stored, so nothing can drift from the listening log.
//
// This is a SECTION, not a panel — the fifth sidebar row, drawn into the same
// content area and with the same two levels the album section has: a grid of
// tiles, and one of them opened full-page. Everything outside the content area
// keeps working while it is up, which is the whole point of the change: as a
// borrowed settings overlay it swallowed every click and key in the window, so
// the four sibling rows, the Settings row and the play/stop key were all dead
// while a playlist was on screen.

namespace {
// Heavy Rotation and Forgotten Favourites are rankings and take a cap. Never
// Heard does NOT use this: its limit argument means the opposite thing (see
// loadPlaylist).
constexpr int kPlaylistLimit = 100;
// A play count that reads as a pattern rather than an accident. One play cannot
// be "forgotten" — there is nothing yet to forget; two is a false start or a
// double-tap; three is the first count at which "you used to come back to this"
// is a claim worth making.
constexpr int kForgottenMinPlays = 3;
// Deliberately INSIDE the 90-day "recent taste" window (RangePreset::Last90Days),
// so a record drops out of "recent" only after it has already been offered back.
constexpr int64_t kForgottenStaleSec = 60 * 86400;

struct RangeTab { RangePreset preset; const char* label; };
constexpr RangeTab kRangeTabs[5] = {
    { RangePreset::Last7Days,  "7 Days"    },
    { RangePreset::Last30Days, "30 Days"   },
    { RangePreset::Last90Days, "90 Days"   },
    { RangePreset::ThisYear,   "This Year" },
    { RangePreset::AllTime,    "All Time"  },
};
} // namespace

const char* PlayerWindow::playlistTitle(PlaylistKind k) {
    switch (k) {
    case PlaylistKind::HeavyRotation:       return "Heavy Rotation";
    case PlaylistKind::ForgottenFavourites: return "Forgotten Favourites";
    case PlaylistKind::NeverHeard:          return "Never Heard";
    case PlaylistKind::None:                break;
    }
    return "Playlists";
}

// A playlist's own subtitle — what the list MEANS, one line, the same text the
// tile prints under its art and the row list used to print in the chooser.
static const char* playlistSubtitle(int kindIdx) {
    switch (kindIdx) {
    case 0: return "What you have chosen and finished, most often.";
    case 1: return "Loved once, untouched for a while.";
    default: return "Everything you have never played.";
    }
}

void PlayerWindow::openPlaylistSection() {
    // Exactly what clicking Albums/EPs/Singles/Remixes does, plus the tiles'
    // artwork: leave whatever was showing, land on this section's grid.
    navSection_     = NavSection::Playlists;
    settingsOpen_   = false;
    trackPanelOpen_ = false;
    plKind_         = PlaylistKind::None;
    plEntries_.clear();
    plDurationMs_.clear();
    plListRows_.clear();
    plScrollY_       = 0;
    plHoverRow_      = -1;
    plHoverTile_     = -1;
    plHoverRangeTab_ = -1;
    gridScrollY_     = 0;
    loadPlaylistCovers();
    recalcLayout();
    invalidate();
}

void PlayerWindow::loadPlaylistCovers() {
    for (auto& c : plCovers_) c = PlaylistCover{};

    const int64_t now = (int64_t)time(nullptr);
    StatsRange range = rangeFor(plRangePreset_, now, localUtcOffsetMinutes(now));

    // Only the RANKED lists get a mosaic — a quadrant is a standing, and Never
    // Heard has none to give (see PlaylistCover's comment).
    const std::vector<TopEntry> ranked[2] = {
        db_.heavyRotation(range, kPlaylistLimit),
        db_.forgottenFavourites(kPlaylistLimit, kForgottenMinPlays,
                                now - kForgottenStaleSec),
    };

    // ONE lock for both lists, for the same reason loadPlaylist() takes one for
    // its whole resolve pass: albumsMu_ is the lock the gapless thread and
    // onPlay() contend for, and this runs on the UI thread.
    std::lock_guard<std::mutex> lk(albumsMu_);
    for (int k = 0; k < 2; k++) {
        PlaylistCover& cov = plCovers_[k];
        cov.ranked = true;
        for (const TopEntry& e : ranked[k]) {
            auto it = trackKeyIndex_.find(e.key);
            if (it == trackKeyIndex_.end()) continue;   // no copy on disk any more
            int ai = it->second.first;
            if (ai < 0 || ai >= (int)albums_.size()) continue;
            if (albums_[ai].artPath.empty()) continue;
            // Distinct RECORDS, not distinct rows: five tracks off one album
            // are five rows of the list but one cover, and painting it four
            // times would say the list is four albums deep when it is one.
            bool seen = false;
            for (int i = 0; i < cov.count && !seen; i++) seen = (cov.albums[i] == ai);
            if (seen) continue;
            if (cov.count == 4) { cov.more = true; break; }  // a fifth record: there IS more
            cov.albums[cov.count++] = ai;
        }
    }
}

void PlayerWindow::loadPlaylist(PlaylistKind kind) {
    plKind_ = kind;
    plEntries_.clear();
    plDurationMs_.clear();
    plListRows_.clear();
    plScrollY_  = 0;
    plHoverRow_ = -1;
    if (kind == PlaylistKind::None) { invalidate(); return; }

    const int64_t now = (int64_t)time(nullptr);

    switch (kind) {
    case PlaylistKind::HeavyRotation: {
        // rangeFor() reads no clock of its own — that is what makes it
        // testable — so the caller supplies both "now" and the offset.
        StatsRange range = rangeFor(plRangePreset_, now, localUtcOffsetMinutes(now));
        plEntries_ = db_.heavyRotation(range, kPlaylistLimit);
        break;
    }
    case PlaylistKind::ForgottenFavourites:
        plEntries_ = db_.forgottenFavourites(kPlaylistLimit, kForgottenMinPlays,
                                             now - kForgottenStaleSec);
        break;
    case PlaylistKind::NeverHeard:
        // 0 means NO LIMIT here, the opposite of every other query in Db (see
        // db_stats.cpp's neverHeard: capping it would quietly decide how much
        // of your own library you are allowed to meet). Written as a literal,
        // never as a shared variable with the two above, so a future edit
        // cannot collapse the two conventions into one.
        plEntries_ = db_.neverHeard(0);
        break;
    case PlaylistKind::None:
        break;
    }

    // TopEntry carries no duration, so resolve each key through the library —
    // ONCE, here, under a SINGLE albumsMu_ lock. Doing it per row per frame
    // would take the lock during every scroll frame, and albumsMu_ is the same
    // non-reentrant lock the gapless thread and onPlay() contend for.
    plDurationMs_.assign(plEntries_.size(), -1);
    {
        std::lock_guard<std::mutex> lk(albumsMu_);
        for (size_t i = 0; i < plEntries_.size(); i++) {
            auto it = trackKeyIndex_.find(plEntries_[i].key);
            if (it == trackKeyIndex_.end()) continue;   // no copy on disk any more
            int ai = it->second.first, ti = it->second.second;
            if (ai < 0 || ai >= (int)albums_.size()) continue;
            if (ti < 0 || ti >= (int)albums_[ai].tracks.size()) continue;
            plDurationMs_[i] = albums_[ai].tracks[ti].durationMs;
        }
    }
    invalidate();
}

// The 2x2 mosaic a RANKED playlist's tile wears instead of a cover it does not
// have. Quadrant numbering is the mathematical one the listener asked for, not
// reading order: quadrant 1 is TOP-RIGHT and holds first place, and the rest
// run anticlockwise — top-left, bottom-left, bottom-right. (drawVariantMosaic
// numbers its quadrants left-to-right instead; a remix group has no ranking to
// express, so nothing there points at a particular corner.)
//
// The fourth quadrant is the one that carries information: with exactly four
// records behind the list it is the fourth record's cover, and past that it
// fades to black — three covers plus "and there is more", rather than an
// arbitrary fourth pretending to be the whole list. Empty quadrants stay flat
// CLR_TILE_PLACEHOLDER, so absence reads as absence and not as a broken image.
void PlayerWindow::drawPlaylistTileArt(Canvas& canvas, int kindIdx,
                                       float x, float y, float a) {
    const PlaylistCover& cov = plCovers_[kindIdx];

    if (!cov.ranked) {
        // An UNORDERED list: a gradient, because there is no first place to put
        // in a corner. See PlaylistCover — a hand-made list would offer a
        // custom image or a solid colour here instead; a generated one has
        // nobody to ask.
        canvas.rectGradient(x, y, a, a,
                            toColor(CLR_TILE_PLACEHOLDER), toColor(CLR_BG_MAIN),
                            Canvas::GradientDir::Vertical);
        return;
    }

    const float half = a * 0.5f;
    // Rank order -> quadrant origin. Index is the rank (0 = first place).
    const float qx[4] = { x + half, x,        x,        x + half };
    const float qy[4] = { y,        y,        y + half, y + half };
    // Four records exactly: the fourth quadrant is the fourth cover. More than
    // four: it is the fade, and only three covers are drawn.
    const int covers = cov.more ? std::min(cov.count, 3) : cov.count;

    for (int q = 0; q < 4; q++) {
        if (q < covers) {
            // Half-size decode, not the tile texture scaled down — there is no
            // mip chain here (see onArtDecoded), so a 2:1 minification aliases.
            TextureHandle tex = getGridArtTexture(cov.albums[q], ArtHalf);
            if (tex != kInvalidTexture) {
                canvas.imageFg(tex, qx[q], qy[q], half, half);
                continue;
            }
            // Not decoded yet: the placeholder below, replaced on the next frame.
        }
        if (q == 3 && cov.more) {
            canvas.rectGradient(qx[q], qy[q], half, half,
                                toColor(CLR_TILE_PLACEHOLDER), toColor(CLR_BG_MAIN),
                                Canvas::GradientDir::Vertical);
        } else {
            canvas.rect(qx[q], qy[q], half, half, toColor(CLR_TILE_PLACEHOLDER));
        }
    }
}

// One tile per generated list, laid out on the album grid's own geometry
// (gridStepX_/gridArtSize_/gridPad*) so a playlist tile is the same object in
// the same place as an album tile — which is the point.
void PlayerWindow::drawPlaylistGrid(Canvas& canvas, const LayoutRect& area) {
    Rect g = toRect(area);
    canvas.setClip(g.x, g.y, g.w, g.h);

    const int tileStepX = gridStepX_;
    const int tileStepY = gridStepY_;

    for (int i = 0; i < 3; i++) {
        int col = i % gridCols_, row = i / gridCols_;
        float x = (float)(area.left + gridPadXpx_ + col * tileStepX
                          + (tileStepX - gridArtSize_) / 2);
        float y = (float)(area.top + gridPadYpx_ + row * tileStepY - gridScrollY_);
        float a = (float)gridArtSize_;

        if (plHoverTile_ == i)
            canvas.rect(x - metrics_.space(SP_XS), y - metrics_.space(SP_XS),
                        a + metrics_.space(12.0f), a + metrics_.space(12.0f),
                        toColor(CLR_HOVER), UI_CORNER_RADIUS);

        drawPlaylistTileArt(canvas, i, x, y, a);

        // Same text block as an album tile: name over one dim second line,
        // centred and confined to the art's width.
        float adv = titleArtistAdvance(metrics_.text.body);
        float ty  = y + a + metrics_.space(16.0f);
        auto centered = [&](const std::string& s, float yy, float sz,
                            ColorRef clr, FontStyle st) {
            float w = canvas.textWidthStyled(s, sz, st);
            canvas.textStyled(s, x + std::max(0.0f, (a - w) * 0.5f), yy,
                              sz, toColor(clr), st);
        };
        const char* name = playlistTitle((PlaylistKind)(i + 1));
        std::string l1, l2;
        splitTwoLines(canvas, name, a, metrics_.text.body, FontStyle::Bold, l1, l2);
        centered(l1, ty, metrics_.text.body, CLR_TEXT_ALBUM_TITLE, FontStyle::Bold);
        if (!l2.empty())
            centered(l2, ty + adv, metrics_.text.body, CLR_TEXT_ALBUM_TITLE, FontStyle::Bold);
        centered(truncateToWidth(canvas, playlistSubtitle(i), a,
                                 metrics_.text.secondary, FontStyle::Italic),
                 ty + adv * 2, metrics_.text.secondary, CLR_TEXT_SECONDARY, FontStyle::Italic);
    }

    canvas.clearClip();
}

// Same art-only target rule as gridHitTest(): the gaps and the text block below
// are dead space.
int PlayerWindow::playlistTileHitTest(int x, int y) const {
    if (x < rcGrid_.left || x >= rcGrid_.right || y < rcGrid_.top || y >= rcGrid_.bottom)
        return -1;
    const int tileStepX = gridStepX_;
    const int tileStepY = gridStepY_;
    int col = (x - rcGrid_.left - gridPadXpx_) / tileStepX;
    int row = (y - rcGrid_.top - gridPadYpx_ + gridScrollY_) / tileStepY;
    if (col < 0 || col >= gridCols_ || row < 0) return -1;
    int i = row * gridCols_ + col;
    if (i < 0 || i >= 3) return -1;

    int artX = rcGrid_.left + gridPadXpx_ + col * tileStepX + (tileStepX - gridArtSize_) / 2;
    int artY = rcGrid_.top + gridPadYpx_ + row * tileStepY - gridScrollY_;
    if (x < artX || x >= artX + gridArtSize_ ||
        y < artY || y >= artY + gridArtSize_) return -1;
    return i;
}

void PlayerWindow::drawPlaylistSection(Canvas& canvas, const LayoutRect& area) {
    if (plKind_ == PlaylistKind::None) drawPlaylistGrid(canvas, area);
    else                               drawPlaylists(canvas, area);
}

void PlayerWindow::playPlaylistFrom(int row) {
    if (row < 0 || row >= (int)plEntries_.size()) return;
    std::vector<std::string> keys;
    keys.reserve(plEntries_.size());
    for (auto& e : plEntries_) keys.push_back(e.key);
    // startQueue() resolves every key and drops what the library lost, so the
    // clicked index is re-anchored by key inside it. It sets the position but
    // does not start playback — the same "set, then onPlay()" idiom the album
    // view and grid already use.
    if (startQueue(keys, row)) onPlay();
}

// One opened list, full-page — the album view's counterpart on this side. Only
// ever called with plKind_ != None (drawPlaylistSection draws the tile grid for
// None), and it draws no Close affordance for the same reason the album view
// draws none: going back is Escape, or the mouse's back button.
void PlayerWindow::drawPlaylists(Canvas& canvas, const LayoutRect& area) {
    LayoutRect unusedCloseRc{};
    LayoutRect content = panels::drawHeader(canvas, area, playlistTitle(plKind_),
                                            metrics_.scale, metrics_.text.header,
                                            unusedCloseRc);
    Rect c = toRect(content);
    float pad = metrics_.space(SP_LG);
    float y = c.y + pad;

    // ── A list ──────────────────────────────────────────────────────────────
    // Range tabs, and ONLY for Heavy Rotation: it is the one query that takes a
    // StatsRange. Offering the control where it does nothing would be a lie
    // about what the other two lists are.
    if (plKind_ == PlaylistKind::HeavyRotation) {
        float tabH = metrics_.space(52.0f);
        float tabW = metrics_.space(150.0f);
        float gap  = metrics_.space(SP_SM);
        for (int i = 0; i < 5; i++) {
            float tx = c.x + pad + i * (tabW + gap);
            plRangeTabRc_[i] = { (int)tx, (int)y, (int)(tx + tabW), (int)(y + tabH) };
            Rect r = toRect(plRangeTabRc_[i]);
            bool active = (plRangePreset_ == kRangeTabs[i].preset);
            // Accent = state, hover = neutral (UI_DESIGN_SYSTEM.md §1.4).
            if (active)
                canvas.rect(r.x, r.y, r.w, r.h,
                            toColor(CLR_ACCENT, UI_SELECT_TINT_ALPHA), UI_CORNER_RADIUS);
            else if (plHoverRangeTab_ == i)
                canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_HOVER), UI_CORNER_RADIUS);
            if (active)
                canvas.rect(r.x, r.y + r.h - metrics_.stroke(2.0f), r.w,
                            metrics_.stroke(2.0f), toColor(CLR_ACCENT));
            float tw = canvas.textWidthStyled(kRangeTabs[i].label, metrics_.text.body, FontStyle::Roman);
            canvas.textStyled(kRangeTabs[i].label, r.x + std::max(0.0f, (r.w - tw) * 0.5f),
                              r.y + r.h * 0.5f - metrics_.text.body * 0.5f,
                              metrics_.text.body,
                              toColor(active ? CLR_ACCENT : CLR_TEXT_SECONDARY), FontStyle::Roman);
        }
        y += tabH + metrics_.space(SP_MD);
    } else {
        for (auto& rc : plRangeTabRc_) rc = {};
    }

    // A row stacks a title over an artist, so its height comes from those two
    // roles plus breathing room — not from kPanelRowH, which is sized for the
    // single line the settings panels draw and would let each row's artist
    // collide with the next row's title.
    plRowH_ = (int)(metrics_.text.body * 1.3f + metrics_.text.secondary * 1.35f
                    + metrics_.space(20.0f));

    // A bottom margin the height of a button row. It used to BE a button row
    // (the panel's Close); the list keeps the gap because running the last row
    // flush into the transport bar reads as truncation.
    float btnH = metrics_.space(58.0f);
    // Capped reading measure, the same rule (and the same number) as the album
    // view's track list: unbounded, a wide window puts a title a full screen
    // away from its own duration and the eye has to cross to pair them. The cap
    // scales with the type, so it holds a constant measure rather than a
    // constant pixel width.
    const int plListW = std::min(content.right - content.left,
                                 (int)metrics_.space(820.0f));
    plListArea_ = { content.left, (int)y, content.left + plListW,
                    (int)(content.bottom - (btnH + pad)) };

    // Same invariant the album grid needs, enforced here rather than in
    // recalcLayout() because this list's row height and viewport are measured
    // during the draw, a few lines up. A resize taller shrinks the maximum
    // scroll, and an offset past the end scrolls every row off the top.
    plScrollY_ = snapScroll(plScrollY_,
                            (int)plEntries_.size() * plRowH_,
                            plListArea_.bottom - plListArea_.top, plRowH_);

    if (plEntries_.empty()) {
        plListRows_.clear();
        const char* msg = "";
        switch (plKind_) {
        case PlaylistKind::HeavyRotation:
            msg = "Nothing in heavy rotation for this range yet. "
                  "A track counts here once you have played it all the way through.";
            break;
        case PlaylistKind::ForgottenFavourites:
            msg = "No forgotten favourites yet. "
                  "Records you loved and have not touched in a while will appear here.";
            break;
        case PlaylistKind::NeverHeard:
            // Two very different reasons this list can be empty, and only the
            // GUI can tell them apart: an empty library is a dead end, having
            // heard everything is an achievement.
            msg = albums_.empty()
                ? "No music yet. Add a folder from Settings to get started."
                : "You have heard everything in your library at least once.";
            break;
        case PlaylistKind::None:
            break;
        }
        Rect a = toRect(plListArea_);
        canvas.textStyled(msg, a.x + metrics_.space(22.0f), a.y + metrics_.space(22.0f),
                          metrics_.text.body, toColor(CLR_TEXT_DIM), FontStyle::Italic);
        return;
    }

    // drawScrollList draws ONE plain string per row in ONE style, and a ranked
    // row needs four differently-styled columns. So it is used for what it is
    // genuinely good at — scroll clipping, off-screen culling, the hover pill,
    // and rects to hit-test — by handing it blank strings, and the text is
    // drawn on top. fitWidth must be off: matrixListStyle() hugs a row to its
    // text, and a blank string would hug to nothing.
    {
        auto style = matrixListStyle();
        style.fitWidth = false;
        std::vector<std::string> blanks(plEntries_.size());
        plListRows_ = widgets::drawScrollList(canvas, toRect(plListArea_), blanks,
                                              -1, (float)plScrollY_, (float)plRowH_,
                                              plHoverRow_, widgets::kTextFree, style);
    }
    panels::drawScrollbar(canvas, plListArea_, (int)plEntries_.size() * plRowH_,
                          plScrollY_, metrics_.scale);

    canvas.setClip((float)plListArea_.left, (float)plListArea_.top,
                   (float)(plListArea_.right - plListArea_.left),
                   (float)(plListArea_.bottom - plListArea_.top));
    const float rankW = metrics_.space(78.0f);
    // panels::drawScrollbar docks inside the list's right edge, so the numbers
    // are inset past it rather than tucked under it.
    const float rightInset = metrics_.space(44.0f);
    const float durW  = metrics_.space(96.0f);
    const float playsW = metrics_.space(150.0f);
    for (auto& lr : plListRows_) {
        const int i = lr.index;
        if (i < 0 || i >= (int)plEntries_.size()) continue;
        const TopEntry& e = plEntries_[i];
        const float rx = lr.rect.x + metrics_.space(20.0f);
        const float ry = lr.rect.y + lr.rect.h * 0.5f;
        // Title sits above the row's midline, artist below it, so the pair
        // reads as one block with the numbers vertically centred beside them.
        const float titleY  = ry - metrics_.text.body * 0.95f;
        const float artistY = ry + metrics_.space(4.0f);

        // A rank prefix only where there IS a ranking. Never Heard is ordered
        // artist ⨯ album ⨯ disc ⨯ track — a browsing order — and "7th" would
        // claim a standing that ordering does not confer (see ui_text.hh).
        if (plKind_ != PlaylistKind::NeverHeard) {
            std::string rank = ordinal(i + 1);
            canvas.textStyled(rank, rx, ry - metrics_.text.secondary * 0.5f,
                              metrics_.text.secondary, toColor(CLR_TEXT_DIM), FontStyle::Math);
        }

        const float textX = rx + rankW;
        const float textW = lr.rect.x + lr.rect.w - rightInset - playsW - durW - textX;

        // A track can leave the library while its plays survive in the log —
        // the key stays, the title does not. Say so rather than drawing a gap.
        bool gone = e.label.empty();
        std::string title = gone ? std::string("(no longer in the library)") : e.label;
        canvas.textStyled(truncateToWidth(canvas, title, textW, metrics_.text.body,
                                          gone ? FontStyle::Italic : FontStyle::Bold),
                          textX, titleY, metrics_.text.body,
                          toColor(gone ? CLR_TEXT_DIM : CLR_TEXT_PRIMARY),
                          gone ? FontStyle::Italic : FontStyle::Bold);
        if (!e.subLabel.empty())
            canvas.textStyled(truncateToWidth(canvas, e.subLabel, textW, metrics_.text.secondary,
                                              FontStyle::Italic),
                              textX, artistY,
                              metrics_.text.secondary, toColor(CLR_TEXT_SECONDARY),
                              FontStyle::Italic);

        // Never Heard has no plays by definition (the query hardcodes 0), so
        // printing "0 plays" on every row would be noise saying nothing.
        if (plKind_ != PlaylistKind::NeverHeard && e.plays > 0) {
            std::string plays = std::to_string(e.plays) + (e.plays == 1 ? " play" : " plays");
            float pw = canvas.textWidthStyled(plays, metrics_.text.secondary, FontStyle::Math);
            canvas.textStyled(plays, lr.rect.x + lr.rect.w - rightInset - durW - pw,
                              ry - metrics_.text.secondary * 0.5f, metrics_.text.secondary,
                              toColor(CLR_TEXT_SECONDARY), FontStyle::Math);
        }

        if (i < (int)plDurationMs_.size() && plDurationMs_[i] > 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), "%d:%02d", plDurationMs_[i] / 60000,
                     (plDurationMs_[i] % 60000) / 1000);
            float dw = canvas.textWidthStyled(buf, metrics_.text.secondary, FontStyle::Math);
            canvas.textStyled(buf, lr.rect.x + lr.rect.w - rightInset - dw,
                              ry - metrics_.text.secondary * 0.5f, metrics_.text.secondary,
                              toColor(CLR_TEXT_SECONDARY), FontStyle::Math);
        }
    }
    canvas.clearClip();
}

// Writes this section's hover state ONLY. onMouseMove has already cleared it,
// exactly as it clears hoverAlbumIdx_/hoverSidebarItem_/... before hit-testing,
// and it compares against the values it saved to decide whether to redraw — so
// there is nothing to report back from here.
void PlayerWindow::onPlaylistsMouseMove(int x, int y) {
    if (plKind_ == PlaylistKind::None) {
        plHoverTile_ = playlistTileHitTest(x, y);
        return;
    }
    if (plKind_ == PlaylistKind::HeavyRotation)
        for (int i = 0; i < 5; i++)
            if (ptInRect(plRangeTabRc_[i], x, y)) { plHoverRangeTab_ = i; break; }
    plHoverRow_ = hitTestListRows(plListRows_, x, y);
}

void PlayerWindow::onPlaylistsClick(int x, int y) {
    if (plKind_ == PlaylistKind::None) {
        int tile = playlistTileHitTest(x, y);
        if (tile >= 0) {
            loadPlaylist((PlaylistKind)(tile + 1));
            // A new destination: whatever the last goBack() remembered is no
            // longer reachable forward from here.
            navForwardValid_ = false;
            recalcLayout();
        }
        return;
    }

    if (plKind_ == PlaylistKind::HeavyRotation) {
        for (int i = 0; i < 5; i++)
            if (ptInRect(plRangeTabRc_[i], x, y)) {
                if (plRangePreset_ != kRangeTabs[i].preset) {
                    plRangePreset_ = kRangeTabs[i].preset;
                    loadPlaylist(plKind_);   // the range IS the query
                    // ...and the tile behind it is that query's top four, so
                    // the grid would still be showing the old range's covers.
                    loadPlaylistCovers();
                }
                return;
            }
    }

    int row = hitTestListRows(plListRows_, x, y);
    if (row >= 0) playPlaylistFrom(row);
}

// ── Folder picker panel (also reached via "Add Music Folder") ───────────────
// Replaces SHBrowseForFolderW on BOTH platforms — not just stubbed on Linux —
// per the decision to keep every OS-chrome surface out of this otherwise
// fully custom-rendered app (see CLAUDE.md's design-decisions table).

void PlayerWindow::fpLoadDir(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p = dir.empty() ? fs::path(userHomeDir()) : fs::weakly_canonical(fs::path(dir), ec);
    if (ec) p = fs::path(userHomeDir());

    fpCurrentDir_ = p.string();
    fpEntries_.clear();
    std::error_code iterEc;
    for (auto it = fs::directory_iterator(p, fs::directory_options::skip_permission_denied, iterEc);
         !iterEc && it != fs::directory_iterator(); it.increment(iterEc)) {
        std::error_code isDirEc;
        if (it->is_directory(isDirEc) && !isDirEc) {
            std::string name = it->path().filename().string();
            if (!name.empty() && name[0] != '.')  // hide dotfiles, matches typical folder pickers
                fpEntries_.push_back(name);
        }
    }
    std::sort(fpEntries_.begin(), fpEntries_.end(), [](const std::string& a, const std::string& b) {
        return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end(),
            [](char x, char y) { return std::tolower((unsigned char)x) < std::tolower((unsigned char)y); });
    });
    fpHasParent_ = (p.parent_path() != p);
    fpScrollY_ = 0;
    fpHoverRow_ = -1;
}

void PlayerWindow::commitAddFolder(const std::string& root) {
    db_.addMusicRoot(root);
    watcher_.watchRoot(root, [this](const std::string&) {
        host_->postAppEvent((int)AppEvent::ScanDone, 1);
    });
    // The root bounds the .streamer walk (streamerDbForAlbumDir); the database
    // itself is opened lazily, on the first album view inside it.
    musicRoots_.push_back(root);
    streamerMissLogged_.erase(root);
    startBackgroundScan();
}

bool PlayerWindow::hasMusicRoots() { return !db_.loadMusicRoots().empty(); }

void PlayerWindow::onAddFolder() {
    hoverSettingsItem_ = -1;
    fpForThemes_ = false;
    fpLoadDir(fpCurrentDir_.empty() ? userHomeDir() : fpCurrentDir_);
    fpHoverClose_ = fpHoverSelect_ = false;
    activePanel_ = SettingsPanel::FolderPicker;
    invalidate();
}

void PlayerWindow::drawFolderPicker(Canvas& canvas, const LayoutRect& area) {
    LayoutRect content = panels::drawHeader(canvas, area,
                                            fpForThemes_ ? "Select Theme Folder"
                                                         : "Select Music Folder",
                                            metrics_.scale,
                                            metrics_.text.header, fpCloseRc_, true, fpHoverClose_,
                                            "Return", metrics_.text.body);
    Rect c = toRect(content);
    float pad = metrics_.space(SP_LG);

    const float pathMaxW = c.w - 2.0f * pad;
    drawTerminusText(canvas, terminusEllipsize(fpCurrentDir_, metrics_.text.secondary, pathMaxW),
                     c.x + pad, c.y + pad, metrics_.text.secondary, toColor(CLR_TEXT_DIM));

    float listTop = pad * 2.0f + metrics_.text.secondary * 1.4f;
    float btnH = metrics_.space(58.0f);
    // Return already leaves without choosing. Cancel was that same action
    // again, on the left, so the commit is the only button left down here.
    float btnW = metrics_.space(326.0f);
    int by = (int)(content.bottom - (btnH + pad));
    auto fpRects = panels::layoutButtonRow(
        content, pad, 1, btnW, 0.0f,
        metrics_.space(panels::kMinActionBtnW), by, (int)btnH, true, true);
    fpBtnSelect_ = fpRects.empty() ? LayoutRect{} : fpRects[0];
    panels::drawButton(canvas, fpBtnSelect_, "Select This Folder", fpHoverSelect_,
                       metrics_.text.body, true, true);

    const int col = (int)pad;
    LayoutRect listArea = { content.left + col, (int)(content.top + listTop),
                            content.right - col, (int)(content.bottom - (btnH + pad * 2.0f)) };
    fpListArea_ = listArea;

    std::vector<std::string> labels;
    labels.reserve(fpEntries_.size() + 1);
    if (fpHasParent_) labels.push_back(".. (parent folder)");
    labels.insert(labels.end(), fpEntries_.begin(), fpEntries_.end());

    float fpRowH = panelRowH();
    fpListRows_ = drawSettingsList(canvas, listArea, labels,
                                   -1, (float)fpScrollY_, fpRowH,
                                   fpHoverRow_, metrics_.text.body,
                                   metrics_.space(SP_SM));
    panels::drawScrollbar(canvas, listArea, (int)((float)labels.size() * fpRowH), fpScrollY_, metrics_.scale);
    if (labels.empty()) {
        Rect a = toRect(listArea);
        panels::drawTerminusLabel(canvas, "No subfolders here.",
                                  a.x + metrics_.space(22.0f), a.y + metrics_.space(22.0f),
                                  metrics_.text.body, a.w - metrics_.space(44.0f),
                                  metrics_.text.body * 1.4f, toColor(CLR_TEXT_DIM));
    }
}

// ── Album / Track selection (simplified for custom UI) ──────────────────────

void PlayerWindow::onAlbumSelected(int idx) {
    openAlbumView(idx);
}

void PlayerWindow::onTrackSelected(int idx) {
    currentTrack_ = idx;
}

// ── Playback ─────────────────────────────────────────────────────────────────

std::string PlayerWindow::getActiveDeviceKey() {
    switch (audioBackend_) {
    case AudioBackend::Wasapi: {
        auto devId = db_.loadSetting("wasapi_device_id");
        return devId.empty() ? "wasapi" : "wasapi:" + devId;
    }
    case AudioBackend::Alsa: return "alsa";
    case AudioBackend::Jack: return "jack";
    // The DAC behind the relay is not addressable by VID:PID through IAoas
    // (only deviceInfo(), a human-readable string), so this is one slot per
    // output, the same model "alsa"/"jack" use. AutoEQ assignments are keyed
    // by OUTPUT; if AOAS ever exposes descriptors through the contract, this
    // key should become VID:PID, because the EQ profile follows the DAC's
    // drivers, not the relay.
    case AudioBackend::Aoas: return "aoas";
    // AAudio picks the route itself and moves it under us, and for a long time
    // it never said WHERE to — so this was the bare string "aaudio", one AutoEQ
    // slot for the whole handset, with a comment admitting it.
    //
    // A Bluetooth sink can now be named, so it is. The key becomes the
    // headphones' MAC, which means a profile follows THE PAIR — across a
    // reconnect, and eventually across machines, because the same MAC is what
    // a Linux A2DP route would key on too. That was always the honest model
    // (a driver has a frequency response; a phone does not), and the only
    // reason it was not the model before was that the route was anonymous.
    //
    // Everything else on the phone — speaker, wired, USB through the OS —
    // still falls back to "aaudio", so assignments already saved under that key
    // keep working exactly as they did.
    case AudioBackend::AAudio:
        return btDevice_.empty() ? std::string("aaudio") : "a2dp:" + btDevice_.mac;
    // The desktop A2DP backend, keyed the SAME way and deliberately so: a
    // profile written for a pair of headphones on the phone is the same
    // profile on this machine, because the drivers are the same drivers.
    // btDevice_ is filled by onBtRouteChanged() from BlueZ here and from the
    // Bluetooth stack there, in one shape, for exactly this.
    case AudioBackend::Bluetooth:
        return btDevice_.empty() ? std::string("a2dp") : "a2dp:" + btDevice_.mac;
    case AudioBackend::Usb:
    default: {
        auto vid = db_.loadSetting("usb_vid");
        auto pid = db_.loadSetting("usb_pid");
        if (vid.empty()) vid = "32BB";
        if (pid.empty()) pid = "0004";
        return vid + ":" + pid;
    }
    }
}

std::string PlayerWindow::audioBackendLabel() const {
    switch (audioBackend_) {
    case AudioBackend::Wasapi: return "WASAPI";
    case AudioBackend::Alsa:   return "ALSA";
    case AudioBackend::Jack:   return "JACK";
    case AudioBackend::AAudio: return "AAudio";
    case AudioBackend::Aoas:   return "AOAS";
    case AudioBackend::Bluetooth: return "A2DP";
    case AudioBackend::Usb:
    default:                   return "USB";
    }
}

void PlayerWindow::applyDeviceEq(int sampleRate, int channels) {
    std::string key = getActiveDeviceKey();
    EqAssignment assign;
    if (!db_.loadEqAssignment(key, assign) &&
        !db_.loadEqAssignment("global", assign)) {
        eqManager_.clear();
        eqCurrent_ = {};
        eqCurrentTentative_ = false;
        return;
    }
    // Deliberately AFTER the early return above, not at the top of the
    // function. This is the one reader on the audio path — it runs at every
    // track start — and a listener with no profile assigned has no reason to
    // wait for a database they are not using.
    ensureEqProfiles();
    auto* profile = eqProfiles_.findByKey(assign.name, assign.source, assign.form);
    if (profile) {
        eqManager_.applyProfile(profile, sampleRate, channels);
        eqCurrent_ = assign;
        // A profile that survived a restart without ever earning its minute is
        // still on trial. The ASSIGNMENT persists deliberately — dropping it
        // would silently kill the listener's EQ if they closed the app 40
        // seconds in — but the list membership has to be earned all the same.
        eqCurrentTentative_ = !isKnownHeadphone(assign);
    } else {
        eqManager_.clear();
        eqCurrent_ = {};
        eqCurrentTentative_ = false;
    }
}

// ── Headphone quick-switcher ─────────────────────────────────────────────────

void PlayerWindow::reloadEqHeadphones() {
    eqHeadphones_ = db_.loadEqHeadphones(64);
    if (!eqCurrent_.name.empty())
        eqCurrentTentative_ = !isKnownHeadphone(eqCurrent_);
}

bool PlayerWindow::isKnownHeadphone(const EqAssignment& a) const {
    for (const auto& h : eqHeadphones_)
        if (h.name == a.name && h.source == a.source && h.form == a.form)
            return true;
    return false;
}

// Opening search collapses the filter letters and hands the space to the
// field. Settings does NOT move (computeRailLayout() pins it at the near end),
// so interrupting a filter to change a setting costs nothing typed.
void PlayerWindow::openSearch() {
    if (searchOpen_) return;
    searchOpen_    = true;
    searchFocused_ = true;
    refreshSuggestions();        // offer the whole menu before a letter is typed
    syncKeyboard();              // opening it IS focusing it
    recalcLayout();
    invalidate();
}

// The X puts everything back, query and chips included. That is what the
// listener is asking for by reaching for it -- a close button that left a live
// filter behind would leave the grid showing a subset with nothing on screen
// saying why.
void PlayerWindow::closeSearch() {
    if (!searchOpen_) return;
    searchOpen_    = false;
    searchFocused_ = false;
    searchQuery_.clear();
    searchChips_.clear();
    searchSuggest_.clear();
    syncKeyboard();
    markSearchEmptyDirty();
    rebuildGridIndices();
    gridScrollY_ = 0;
    recalcLayout();
    invalidate();
}

// ── Bar A: the navigation rail ───────────────────────────────────────────
//
// The drawing and the hit-testing both live in bar_a.cc now, and take plain
// values. This is the only thing left here: turning THIS app's state into those
// values. Android builds the same struct from its own state and gets the same
// bar -- which was the point, and which two methods reading fifteen members
// directly could never have delivered.
//
// Geometry still comes entirely from computeRailLayout() (rail_layout.hh), and
// the AutoEQ hit model still comes from recalcLayout(). Nothing below decides
// where anything goes.
BarAModel PlayerWindow::barAModel() const {
    BarAModel m;
    m.bar     = rcBarA_;
    m.orient  = curOrientation_;
    m.rail    = rail_;
    m.metrics = metrics_;

    m.searchOpen     = searchOpen_;
    m.searchFocused  = searchFocused_;
    m.settingsActive = settingsOpen_;
    m.eqSwitcherOpen = (!settingsOpen_ && overlay_ == ContentOverlay::EqSwitcher);
    m.searchQuery    = searchQuery_;

    // The rail's reading order is NOT AlbumTypeFilter's order (that enum is
    // frozen by the albums table), so the translation happens here, at the
    // app's own edge, and the shared layer never sees a release type.
    m.activeLetter = -1;
    if (!settingsOpen_ && navSection_ == NavSection::Albums) {
        switch (albumTypeFilter_) {
            case AlbumTypeFilter::Album:       m.activeLetter = kRailAlbums;       break;
            case AlbumTypeFilter::Ep:          m.activeLetter = kRailEps;          break;
            case AlbumTypeFilter::Single:      m.activeLetter = kRailSingles;      break;
            case AlbumTypeFilter::Compilation: m.activeLetter = kRailCompilations; break;
            case AlbumTypeFilter::Live:        m.activeLetter = kRailLive;         break;
            case AlbumTypeFilter::Remix:       m.activeLetter = kRailRemixes;      break;
        }
    }
    m.playlistsActive = (!settingsOpen_ && navSection_ == NavSection::Playlists);

    m.eqNone      = eqCurrent_.name.empty();
    m.eqTentative = eqCurrentTentative_;
    m.eqName      = eqCurrent_.name;

    m.hovered = sidebarHitToPick(hoverSidebarItem_);
    return m;
}

// The desktop's integer hover/hit vocabulary, in both directions. It stays an
// int in PlayerWindow because handleClick() and every hover comparison in
// this file already speak it, and because its low end IS AlbumTypeFilter --
// which is exactly the coupling the shared layer must not inherit.
BarAPick PlayerWindow::sidebarHitToPick(int nav) {
    if (nav < 0) return {};
    switch (nav) {
        case (int)AlbumTypeFilter::Album:       return { BarAItem::Filter, kRailAlbums };
        case (int)AlbumTypeFilter::Ep:          return { BarAItem::Filter, kRailEps };
        case (int)AlbumTypeFilter::Single:      return { BarAItem::Filter, kRailSingles };
        case (int)AlbumTypeFilter::Compilation: return { BarAItem::Filter, kRailCompilations };
        case (int)AlbumTypeFilter::Live:        return { BarAItem::Filter, kRailLive };
        case (int)AlbumTypeFilter::Remix:       return { BarAItem::Filter, kRailRemixes };
        case kSidebarPlaylistsHit:    return { BarAItem::Playlists, -1 };
        case kSidebarSettingsHit:     return { BarAItem::Settings, -1 };
        case kSidebarSearchHit:       return { BarAItem::Search, -1 };
        case kSidebarSearchCloseHit:  return { BarAItem::SearchClose, -1 };
        case kSidebarEqBoxHit:        return { BarAItem::EqBox, -1 };
        default:                      return {};
    }
}

int PlayerWindow::pickToSidebarHit(const BarAPick& p) {
    switch (p.item) {
        case BarAItem::Filter:
            switch (p.index) {
                case kRailAlbums:       return (int)AlbumTypeFilter::Album;
                case kRailEps:          return (int)AlbumTypeFilter::Ep;
                case kRailSingles:      return (int)AlbumTypeFilter::Single;
                case kRailCompilations: return (int)AlbumTypeFilter::Compilation;
                case kRailLive:         return (int)AlbumTypeFilter::Live;
                case kRailRemixes:      return (int)AlbumTypeFilter::Remix;
                default:                return -1;
            }
        case BarAItem::Playlists:   return kSidebarPlaylistsHit;
        case BarAItem::Settings:    return kSidebarSettingsHit;
        case BarAItem::Search:      return kSidebarSearchHit;
        case BarAItem::SearchClose: return kSidebarSearchCloseHit;
        case BarAItem::EqBox:       return kSidebarEqBoxHit;
        case BarAItem::None:        return -1;
    }
    return -1;
}


void PlayerWindow::selectEqProfile(const EqAssignment& a) {
    ensureEqProfiles();
    const EqProfile* profile = eqProfiles_.findByKey(a.name, a.source, a.form);
    if (!profile) return;

    db_.saveEqAssignment(getActiveDeviceKey(), a.name, a.source, a.form);
    markEqAssignmentDirty();
    eqCurrent_ = a;
    eqCurrentTentative_ = !isKnownHeadphone(a);

    // The new profile starts its own minute. statsMsHeard_ belongs to the
    // TRACK and is already well past zero mid-playback, so without this
    // baseline a swap late in a song would credit the new pair instantly.
    eqCreditedThisTrack_ = false;
    eqCreditBaselineMs_  = statsMsHeard_;

    // Bitperfect deliberately leaves the engine alone: the assignment is
    // recorded and takes effect the moment Reference EQ comes back.
    if (!bitperfectMode_.load()) {
        int sr = 44100, ch = 2;
        if (output_) {
            int r = output_->getConfiguredRate(), c = output_->getConfiguredChannels();
            if (r > 0) sr = r;
            if (c > 0) ch = c;
        }
        // EqManager swaps into its back buffer and flips an atomic, so this is
        // safe with audio running — the change lands on the next chunk, not
        // the next track (unlike the bitperfect toggle, which cannot be
        // switched mid-stream).
        eqManager_.applyProfile(profile, sr, ch);
    }
    invalidate();
}

// The other half of selectEqProfile(): the sidebar's "No AutoEQ" row and the EQ
// panel's Clear button, one implementation.
//
// The "global" delete is the load-bearing line. applyDeviceEq() runs at EVERY
// track start and falls back to a "global" assignment when the active device has
// none — so clearing the device key alone would let such a row resurrect the
// profile on the next song, and "No AutoEQ" would look broken rather than wrong.
// Nothing in this app has ever WRITTEN "global" (saveEqAssignment has exactly one
// call site, selectEqProfile, and it always passes getActiveDeviceKey()), so a
// row under that key can only be legacy: deleting it destroys nothing the UI is
// able to recreate.
void PlayerWindow::clearEqProfile() {
    db_.clearEqAssignment(getActiveDeviceKey());
    db_.clearEqAssignment("global");
    markEqAssignmentDirty();
    eqManager_.clear();
    eqCurrent_ = {};
    eqCurrentTentative_ = false;
    invalidate();
}

void PlayerWindow::onPlay(StartCause cause) {
    // How long the UI thread was held. A track change that blocks here is what
    // makes queued clicks replay as a double skip, so it is measured, not
    // assumed — a slow Bluetooth/USB re-open shows up in the log.
    struct PlayTimer {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~PlayTimer() {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            if (ms >= 100) { printf("[onPlay] UI thread held %lld ms\n", (long long)ms); fflush(stdout); }
        }
    } playTimer;
    // The main Settings session stopped playback on the way in and keeps it
    // stopped: Space, a media key and the gapless handoff all come through
    // here. Refusing before the clears below leaves a notice that was already
    // on screen where it was. The switcher-borrowed EQ panel is not this
    // session, and playback there is the point of that page.
    if (settingsImmersive()) return;

    // A fresh play attempt always dismisses a stale bitperfect warning,
    // including the stale-selection early-return path just below.
    audioNotice_.clear();
    // Likewise the achieved-state badge: it must never describe a past track.
    bpState_ = BpState::Off;
    bpDetail_.clear();
    // Same rule, and it matters more here: a stale chain would keep a whole
    // page of confident numbers about a track that stopped playing.
    chain_ = SignalChain{};

    // ── Do not start into a Bluetooth link that is being rebuilt ────────────
    //
    // applySavedBtCodec() has just asked the stack for a codec, and that drops
    // the A2DP transport and negotiates a new one. A track started now opens an
    // output onto a route that disappears underneath it a second or two later:
    // the stream is gone, writes fail from then on, and what the listener sees
    // is a track that will not play and a clock frozen where it started. It
    // then works perfectly on the next launch, because by then the saved codec
    // IS what the link is running and no request is sent at all — which is
    // exactly the "only the first time I open the app" shape this was reported
    // with.
    //
    // Refused, with the reason on screen, rather than started and lost. The
    // window is a few seconds and closes by itself.
    if (btSettleUntilMs_ > 0) {
        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
        if (now < btSettleUntilMs_) {
            audioNotice_ = "Bluetooth is switching codec \xE2\x80\x94 the link is "
                           "reconnecting. Press play again in a moment.";
            printf("[Audio] holding play: A2DP renegotiating for %lld more ms\n",
                   (long long)(btSettleUntilMs_ - now));
            fflush(stdout);
            invalidate();
            return;
        }
        btSettleUntilMs_ = 0;
    }

#if defined(MATRIX_HAVE_BLUETOOTH) && !defined(_WIN32)
    // ── First play on Bluetooth: say what is about to happen, once ──────────
    //
    // BlueZ hands the transport to PipeWire unless WirePlumber is told not to
    // register its A2DP source, which means a drop-in and a restart (btclaim).
    // That used to happen only from Apply in Audio Settings, so a saved
    // Bluetooth output failed on the first play of EVERY session until the
    // listener re-applied it by hand. The restart itself must not be silent,
    // so the consent moves here: the first play explains it, the next press of
    // play is the OK, and after that the session never asks again. Nothing is
    // asked when the claim is already held, or when there is no server to
    // restart.
    if (audioBackend_ == AudioBackend::Bluetooth && !btclaim::held() &&
        btclaim::serverRunning() && !btClaimAcked_) {
        if (!btClaimAsked_) {
            btClaimAsked_ = true;
            audioNotice_ = "Bluetooth output pauses the audio server (PipeWire) for 1-2 s; "
                           "other apps lose sound and Bluetooth until you leave this output. "
                           "Press play again to continue.";
            printf("[Bluetooth] first play: asking before claiming the adapter\n");
            fflush(stdout);
            invalidate();
            return;
        }
        btClaimAcked_ = true;
        if (!ensureBtClaim()) { invalidate(); return; }
    }
#endif

    Track t;
    {
        std::lock_guard<std::mutex> lk(albumsMu_);
        if (currentAlbum_ < 0 || currentAlbum_ >= (int)albums_.size() ||
            currentTrack_ < 0 || currentTrack_ >= (int)albums_[currentAlbum_].tracks.size()) {
            printf("[Play][ERROR] stale album=%d track=%d (albums=%zu), aborting\n",
                   currentAlbum_, currentTrack_, albums_.size());
            fflush(stdout);
            return;
        }
        t = albums_[currentAlbum_].tracks[currentTrack_];
    }
    printf("[Play] album=%d track=%d path='%s'\n",
           currentAlbum_, currentTrack_, t.filePath.c_str());
    fflush(stdout);

    {
        std::lock_guard<std::mutex> lk(gaplessMu_);
        stopGapless_.store(true);
        gaplessSignal_ = false;
        gaplessCv_.notify_one();
    }
    if (gaplessThread_.joinable()) gaplessThread_.join();
    stopGapless_.store(false);

    // Stop the sink BEFORE joining the decode threads: the decode thread
    // spends most of steady playback blocked inside output_->writeXBlocking()
    // waiting for ring space, which only unblocks early once the output's own
    // running_ flag drops / hDrainEvent_ fires. Joining decoder_/nextDecoder_
    // first can stall the UI thread for the full write timeout (30s).
    if (output_) output_->stop();
    decoder_.stop();
    nextDecoder_.close();
    active_ = &decoder_;

    // The one failure in this whole function that used to say NOTHING: no
    // notice, no state change, no repaint. isPlaying_ is still false here and
    // seekTotalMs_ is not set until a few lines below, so from the outside a
    // track that could not be opened is indistinguishable from a tap that never
    // registered — the clock simply keeps whatever it last showed. That is
    // exactly what "I press a track and nothing happens, the duration is
    // frozen" looks like, and it is the likeliest thing to hit on a phone,
    // where a file can be listed by MediaStore and still not be openable
    // (a storage grant that landed after this process was forked, a card
    // pulled, a path rewritten under us).
    //
    // Decoder::open already logs which file and why. This puts it on screen,
    // the same way every other audio failure here does.
    if (!decoder_.open(t.filePath)) {
        audioNotice_ = "Could not open this track \xE2\x80\x94 the file may be "
                       "missing, unreadable, or in a format this build cannot "
                       "decode.";
        printf("[Play][ERROR] decoder refused '%s'\n", t.filePath.c_str());
        fflush(stdout);
        invalidate();
        return;
    }

    // Stats before the UI state: beginTrackStats() banks the OUTGOING track,
    // and that needs seekPosMs_ as it stands now — it is zeroed a few lines
    // below for the new stream.
    //
    // Two paths reach here that are not the listener choosing a track, and
    // both have to say so or the log records a decision nobody made:
    if (playFromGapless_.exchange(false)) {
        // The previous track ran out and the next one needs a different device
        // format, so the coordinator bounced the restart through here. The
        // outgoing track finished; it was not replaced.
        flushTrackStats(EndCause::Natural);
        cause = StartCause::Gapless;
    }
    // StartCause::Resume has no producer any more (the resume it recorded was
    // removed — see create()). The value stays in the enum: play_events rows
    // already on disk carry it, and renumbering would relabel every one of
    // them. Same standing as StartCause::Shuffle, which has never had one.
    // A playlist overrides all of the above, Manual included. What matters
    // downstream is only that the play came OUT of a playlist: picking a row,
    // pressing Next in one, or shuffling it are all the same fact, and none of
    // them may feed the ranking the list was built from. See IS_AFFINITY.
    if (queueActive()) cause = StartCause::Playlist;
    beginTrackStats(t, cause);

    // Update UI state. Fresh stream: display cursor == decode cursor, and the
    // played-frames timeline restarts from zero.
    displayAlbum_ = currentAlbum_;
    displayTrack_ = currentTrack_;
    currentTitle_ = t.title;
    currentArtist_ = t.artist;

    lastPlayedAlbumName_  = albums_[currentAlbum_].name;
    lastPlayedArtistName_ = albums_[currentAlbum_].artist;
    db_.saveSetting("last_played_album", lastPlayedAlbumName_ + "\x1f" + lastPlayedArtistName_);

    int durationSec = t.durationMs > 0 ? t.durationMs / 1000
                    : static_cast<int>(active_->totalFrames() / (active_->sampleRate() ? active_->sampleRate() : 44100));
    seekTotalMs_ = durationSec * 1000;
    seekPosMs_ = 0;
    playedFrames_.store(0);
    displayTrackStartFrame_ = 0;
    { std::lock_guard<std::mutex> lk(boundariesMu_); boundaries_.clear(); }
    isPlaying_ = true;

    // Load transport art
    if (currentAlbum_ >= 0 && currentAlbum_ < (int)albums_.size()) {
        loadTransportArtTexture(albums_[currentAlbum_].artPath);
    }

    // Focus the album view on what's now playing — but never yank the page out
    // from under someone who is BROWSING. Playing a track from a playlist is
    // not a request to leave the playlist, any more than playing a track from
    // an album view is a request to leave it; the transport bar already says
    // what is playing. This was the whole shape of the old complaint: start a
    // track from a list and the app jumped to that track's album, so leaving
    // the list twice put you somewhere you had never navigated to.
    if (selectedAlbumIdx_ != currentAlbum_ && navSection_ != NavSection::Playlists)
        openAlbumView(currentAlbum_);

    invalidate();

    // output_ was already stopped above (before decoder_.stop()/join()).
    int fileSr = active_->sampleRate();
    int outSr  = fileSr;
    bool isBitperfect = bitperfectMode_.load();
    // Bit-perfect: request the file's native depth so the DAC negotiates a matched
    // format (16->16, 24->24). configure() auto-relaxes to the highest available
    // depth if the exact one is unsupported; dr_flac's s32 output is left-justified,
    // so feeding it into a wider slot stays bit-exact. Normal path always uses 32.
    int reqBits = isBitperfect ? active_->bitsPerSample() : 32;
    bool cfgOk = output_->configure(fileSr, active_->channels(), reqBits, isBitperfect);
    if (!cfgOk && !isBitperfect) {
        // Negotiate the best rate the device supports (USB: descriptor; every
        // other backend: its own probeRates(), empty/unknown by default).
        std::vector<int> supported = (audioBackend_ == AudioBackend::Usb)
            ? usbDriver_.getOutputRates()
            : output_->probeRates(active_->channels());
        outSr = pickOutputRate(fileSr, supported);
        cfgOk = output_->configure(outSr, active_->channels(), 32, false);
        printf("[Audio][WARN] %d Hz unsupported -> negotiated %d Hz\n", fileSr, outSr);
        fflush(stdout);
    }
    if (!cfgOk) {
        if (isBitperfect) {
            printf("[Bitperfect][ERROR] DAC does not support native sample rate %d Hz, aborting\n", fileSr);
            fflush(stdout);
            // The backend's own words first: Bluetooth refuses bit-perfect
            // outright (SBC is lossy), and blaming the sample rate for that
            // sent the listener hunting for a rate problem that does not exist.
            const std::string why = output_ ? output_->lastError() : std::string();
            if (!why.empty()) {
                audioNotice_ = why;
                bpDetail_    = why;
            } else {
                audioNotice_ = "DAC does not support native sample rate " + std::to_string(fileSr) +
                                      " Hz — Bitperfect playback aborted.";
                bpDetail_ = "Device cannot run " + std::to_string(fileSr) + " Hz natively";
            }
            bpState_  = BpState::Degraded;
            invalidate();
        } else {
            // Say WHICH backend and WHY. The old message named neither, and on
            // Linux it only reached stderr — so an ALSA card held by PipeWire
            // looked exactly like the app ignoring the click. audioNotice_ puts
            // it on screen; lastError() carries the driver's own words.
            const std::string why = output_ ? output_->lastError() : std::string();
            printf("[Audio][ERROR] %s output failed to configure at %d Hz%s%s\n",
                   audioBackendLabel().c_str(), fileSr,
                   why.empty() ? "" : ": ", why.c_str());
            fflush(stdout);
            audioNotice_ = audioBackendLabel() + " output failed to start" +
                           (why.empty() ? std::string(" at ") + std::to_string(fileSr) + " Hz."
                                        : std::string(" \xE2\x80\x94 ") + why + ".");
            invalidate();
        }
        active_->stop();
        isPlaying_ = false;
        themePlaybackEnded();
        return;
    }
    outSr = output_->getConfiguredRate();

    // Query device's maximum supported bit depth for the final quantize step.
    int deviceMaxBits = 32;
    if (audioBackend_ == AudioBackend::Usb) {
        deviceMaxBits = usbDriver_.getConfiguredBitDepth();
        if (deviceMaxBits <= 0) deviceMaxBits = 32;
    }
#ifdef _WIN32
    else if (audioBackend_ == AudioBackend::Wasapi && !isBitperfect) {
        auto* wasapi = static_cast<WasapiOutput*>(output_.get());
        deviceMaxBits = wasapi->getMaxBitDepth(outSr, active_->channels());
        if (deviceMaxBits <= 0) deviceMaxBits = 32;
    }
#endif
#ifdef MATRIX_HAVE_ALSA
    else if (audioBackend_ == AudioBackend::Alsa) {
        // What the card actually took (S32_LE / S24_3LE / S16_LE). Left at the
        // default 32, a card that fell back to S16 was fed int32 and narrowed
        // by the adapter's shift with no dither, while the readout said
        // nothing was lost.
        deviceMaxBits = output_->getConfiguredBits();
        if (deviceMaxBits <= 0) deviceMaxBits = 32;
    }
#endif
#ifdef MATRIX_HAVE_BLUETOOTH
    else if (audioBackend_ == AudioBackend::Bluetooth) {
        // SBC's input is S16 and BtOutput says so (getConfiguredBits() == 16).
        // Stating it makes the quantiser run once, at the right grid, and the
        // signal-chain page name it. (Over a lossy link the gain is inaudible;
        // the point is that the path now does what it says.)
        deviceMaxBits = output_->getConfiguredBits();
        if (deviceMaxBits <= 0) deviceMaxBits = 32;
    }
#endif
#ifdef MATRIX_HAVE_AAUDIO
    else if (audioBackend_ == AudioBackend::AAudio) {
        // Not a query: the stream is opened AAUDIO_FORMAT_PCM_I16 and there is
        // no deeper option to ask for. Stating it here is what makes the
        // signal-chain readout tell the truth about a 24-bit source on a
        // phone — it reports "truncated to 16-bit device" instead of claiming
        // bit-perfect, which is the whole job of that readout.
        deviceMaxBits = 16;
    }
#endif
#ifdef MATRIX_HAVE_AOAS
    else if (audioBackend_ == AudioBackend::Aoas) {
        // The relay negotiated this exact depth — the server never converts,
        // and acquireOwned() verified the match against activeFormat().
        // Stating the negotiated truth (rather than the default 32) is what
        // keeps the readout honest for a 24-bit relay stream.
        deviceMaxBits = output_->getConfiguredBits();
        if (deviceMaxBits <= 0) deviceMaxBits = 32;
    }
#endif
    printf("[Audio] device max bit depth: %d\n", deviceMaxBits);
    fflush(stdout);

    // ── Bit-perfect mode does not play a truncated source ────────────────────
    //
    // This is the one loss bit-perfect mode used to accept and merely LABEL: a
    // source deeper than the device, which configure() relaxes rather than
    // failing (UsbAudioDriver's "Relax: match rate, prefer highest bit depth",
    // and the USB adapter never passes the strict flag down at all). The track
    // played, the badge read ALTERED, and the readout explained itself — but it
    // played, which made bit-perfect mode mean "exact, or near enough" while a
    // rate mismatch a few lines above aborted outright. Two rules for one
    // switch.
    //
    // Now it refuses, the same as the rate case, because the listener asked for
    // one rule: if the path is not bit-perfect, say so and do not play it. The
    // reported depth is the one the device actually took, so this catches a DAC
    // that accepted 24 bits for a 32-bit file just as it catches AAudio's 16.
    if (isBitperfect && deviceMaxBits < active_->bitsPerSample()) {
        const int fileBits = active_->bitsPerSample();
        printf("[Bitperfect][ERROR] %d-bit source, %d-bit device — aborting\n",
               fileBits, deviceMaxBits);
        fflush(stdout);
        audioNotice_ = std::to_string(fileBits) + "-bit source cannot be played "
                       "bit-perfect on a " + std::to_string(deviceMaxBits) +
                       "-bit output — switch to Reference EQ to play it.";
        bpState_  = BpState::Degraded;
        bpDetail_ = std::to_string(fileBits) + "-bit source truncated to " +
                    std::to_string(deviceMaxBits) + "-bit device";
        chain_ = SignalChain{};   // nothing played, so describe nothing
        invalidate();
        output_->stop();
        active_->stop();
        isPlaying_ = false;
        themePlaybackEnded();
        return;
    }

    // ── Report what the chain ACTUALLY achieves, never what was merely asked ──
    // Everything needed is known only here: the negotiated rate and the device's
    // real bit depth. Each branch also states its reason, so the hover readout
    // can explain itself rather than leaving the user to infer it.
    {
        const int fileBits = active_->bitsPerSample();
        char why[192];
        if (!isBitperfect) {
            bpState_ = BpState::Off;
            if (fileSr != outSr)
                snprintf(why, sizeof(why), "Reference EQ — resampling %d \xE2\x86\x92 %d Hz", fileSr, outSr);
            else
                snprintf(why, sizeof(why), "Reference EQ — %d Hz, no resampling", outSr);
        } else if (deviceMaxBits < fileBits) {
            // The one real loss bit-perfect mode can still hit: a source deeper
            // than the device. configure() relaxes the depth rather than failing.
            bpState_ = BpState::Degraded;
            snprintf(why, sizeof(why), "NOT bit-perfect — %d-bit source truncated to %d-bit device",
                     fileBits, deviceMaxBits);
        } else if (audioBackend_ == AudioBackend::Jack) {
            // Our samples reach jackd intact (float32 carries 24 bits exactly),
            // but the server owns the final conversion to the device and may be
            // mixing other clients. Not something this process can verify.
            bpState_ = BpState::ViaServer;
            snprintf(why, sizeof(why), "Bit-exact to JACK (%d-bit @ %d Hz); the server owns final conversion",
                     fileBits, outSr);
        } else {
            bpState_ = BpState::Exact;
            snprintf(why, sizeof(why), "Bit-perfect — %d-bit @ %d Hz, sample-for-sample", fileBits, outSr);
        }
        bpDetail_ = why;
        printf("[Audio] signal path: %s\n", bpDetail_.c_str());
        fflush(stdout);

        // ── The same facts, kept instead of flattened into that sentence ──
        // Everything here is READ, never derived: the source half from the
        // decoder that opened the file, the declared half from the row the
        // scan wrote, and the output half from what configure() negotiated.
        chain_ = SignalChain{};
        chain_.valid       = true;
        chain_.codec       = active_->codecName();
        chain_.srcRate     = active_->sampleRate();
        chain_.srcBits     = fileBits;
        chain_.srcChannels = active_->channels();
        chain_.srcSubslotBytes = active_->subslotBytes();
        chain_.srcIsFloat  = active_->isFloat();
        chain_.srcIsDsd    = active_->isDsd();
        if (currentAlbum_ >= 0 && currentAlbum_ < (int)albums_.size() &&
            currentTrack_ >= 0 && currentTrack_ < (int)albums_[currentAlbum_].tracks.size()) {
            const Track& t = albums_[currentAlbum_].tracks[currentTrack_];
            chain_.declRate = t.sampleRate; chain_.declBits = t.bitDepth;
            chain_.declChannels = t.channels;
            chain_.fileSize = t.fileSize;   chain_.durationMs = t.durationMs;
        }
        chain_.bitperfect    = isBitperfect;
        chain_.backend       = audioBackendLabel();
        chain_.deviceName    = output_ ? output_->deviceName() : std::string();
        chain_.wire          = output_ ? output_->wireFormat()  : std::string();
        chain_.outRate       = outSr;
        chain_.outChannels   = output_ ? output_->getConfiguredChannels() : 0;
        chain_.outBits       = output_ ? output_->getConfiguredBits() : 0;
        chain_.deviceMaxBits = deviceMaxBits;
        // The last link, and on a phone routinely the loudest thing in the
        // chain: everything above describes the PCM handed to the OS, and over
        // A2DP the Bluetooth stack then ENCODES it, lossily, before it reaches
        // the headphones. Refreshed here rather than only on a route change,
        // because the stack renegotiates on its own and the readout must
        // describe the track that is starting now.
        // Re-sampled here, not merely read: on Linux nothing pushes a route
        // change at us, and the headphones may have connected since the last
        // time anything asked.
        btDevice_ = bt_codec::connectedDevice();
        btActive_ = btDevice_.empty() ? bt_codec::Config{} : bt_codec::activeConfig();
        chain_.btDevice = btDevice_.name;
        chain_.btCodec  = btActive_.valid() ? bt_codec::codecName(btActive_.codec) : std::string();
        chain_.btDetail = btActive_.valid() ? bt_codec::summary(btActive_)         : std::string();
        // Bit-perfect clears the EQ outright (see below), so the DSP half is
        // known here and is simply empty. The Reference-EQ path fills its own
        // resample/dither/EQ fields further down, where those exist.
        if (isBitperfect) chain_.quant = Quant::None;
        // The profile is looked up rather than asked of EqManager, which
        // retains only "is something loaded" — deliberately, since it is
        // touched by the audio thread. eqCurrent_ is the same key the sidebar
        // switcher and applyDeviceEq() both use.
        if (!eqCurrent_.name.empty()) {
            ensureEqProfiles();
            if (const EqProfile* p = eqProfiles_.findByKey(eqCurrent_.name, eqCurrent_.source,
                                                           eqCurrent_.form)) {
                chain_.eqProfile     = p->name;
                chain_.eqPreamp      = p->preamp;
                chain_.eqFilterCount = (int)p->filters.size();
                chain_.eqFilters     = p->filters;
            }
        }
    }

    int capturedOutSr  = outSr;
    int capturedFileSr = fileSr;
    int capturedDacCh  = output_->getConfiguredChannels();
    int capturedBits   = deviceMaxBits;
    auto* outPtr = output_.get();

    // Both modes decode the lossless int32 stream; Bit-Perfect writes it verbatim,
    // Reference EQ applies parametric EQ in place (double math, single rounded snap)
    // before the same int32 write. Exactly one branch below populates this callback.
    PcmS32Callback callbackI32;

  if (isBitperfect) {
    eqManager_.clear();
    if (capturedFileSr != capturedOutSr)
        printf("[Bitperfect][WARN] rate mismatch %d->%d should have aborted configure\n",
               capturedFileSr, capturedOutSr);
    printf("[Bitperfect] lossless int32 path: %d-bit source @ %d Hz -> DAC %d-bit\n",
           active_->bitsPerSample(), capturedOutSr, usbDriver_.getConfiguredBitDepth());
    callbackI32 = [this, outPtr](const int32_t* d, int n) {
        if (d == nullptr || n == 0) return;
        int srcCh  = active_->channels();
        int frames = srcCh > 0 ? n / srcCh : n;
        int got = outPtr->writeInt32Blocking(d, n);
        if (got < n) {
            static int64_t lastShortLog = 0;
            int64_t nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            if ((nowMs - lastShortLog) >= 1000) {
                printf("[Bitperfect][WARN] short write: wanted=%d got=%d\n", n, got);
                fflush(stdout);
                lastShortLog = nowMs;
            }
        }
        playedFrames_.fetch_add(frames, std::memory_order_relaxed);
    };
  } else {
    // Reference EQ pipeline:
    // - Rates match: EQ in 64-bit double, single quantize to int32, write. (fast path)
    // - Rates differ: EQ to double, soxr FLOAT64_I VHQ resample, TPDF dither +
    //   quantize once to device's max bit depth. (single quantization point)
    applyDeviceEq(capturedOutSr, active_->channels());
    printf("[ReferenceEQ] %d-bit source @ %d Hz -> device %d-bit @ %d Hz, EQ %s\n",
           active_->bitsPerSample(), capturedFileSr, capturedBits, capturedOutSr,
           eqManager_.isActive() ? "active" : "bypass");
    fflush(stdout);

    const bool needsResample = (capturedFileSr != capturedOutSr);
    const int  srcCh         = active_->channels();

    // ── Record the chain, once, where every part of it is still in scope ──
    // Reference-EQ path only; the bit-perfect branch fills its own copy above,
    // because the two paths genuinely run different stages and a single shared
    // "fill it in later" would have to guess which ran.
    chain_.resampled = needsResample;
    chain_.rsFrom    = capturedFileSr;
    chain_.rsTo      = capturedOutSr;
    // Not a label chosen here: soxr_quality_spec(SOXR_VHQ, 0) is what gets
    // created below, and this says exactly that and nothing more.
    chain_.rsQuality = needsResample ? "soxr VHQ (28-bit, ~140 dB SNR)" : nullptr;
    // ae::Requantizer's policy, mirrored, not re-decided: bypass at >= 32 bits,
    // plain correct rounding at 24, TPDF + first-order shaping at 16. On the
    // rates-match path nothing runs at all when the EQ is off and the source is
    // no deeper than the output (the samples are already on the grid). If that
    // policy ever moves, this is the second place that has to move with it.
    const bool reduceNeeded = needsResample || eqManager_.isActive() ||
                              active_->bitsPerSample() > capturedBits;
    if (capturedBits >= 32 || capturedBits <= 0 || !reduceNeeded) chain_.quant = Quant::None;
    else if (capturedBits == 16)    chain_.quant = Quant::NoiseShaped;
    else                            chain_.quant = Quant::Rounded;
    chain_.quantFromBits = 32;              // the EQ's own working grid
    chain_.quantToBits   = capturedBits;
    chain_.eqActive      = eqManager_.isActive();

    // Pre-allocate buffers outside the lambda — never allocate on the audio thread.
    // kDecodeChunk is the decoder's typical output frame count per callback.
    const int kDecodeChunk = 4096;
    const size_t kMaxInFrames = (size_t)(kDecodeChunk + 256);
    auto eqBuf = std::make_shared<std::vector<double>>(kMaxInFrames * srcCh);

    // soxr's output gets its OWN buffer sized by the actual rate ratio.
    //
    // It used to be the second half of eqBuf — the same size as the input half —
    // so soxr was handed an output capacity of kMaxInFrames regardless of ratio.
    // Upsampling needs MORE room than the input, and soxr only consumes as much
    // input as it can emit, so it stopped early and the loop ignored idone: the
    // rest of the chunk was dropped on the floor. At 44.1k -> 96k that discarded
    // over half of every chunk, permanently. Rates that matched the server took
    // the !needsResample fast path and were unaffected, which is why only some
    // tracks in a mixed album broke.
    const double rsRatio = (double)capturedOutSr / (double)capturedFileSr;
    const size_t rsFrames = (size_t)std::ceil(kMaxInFrames * rsRatio) + 64;  // +64 slack
    auto rsBuf = std::make_shared<std::vector<double>>(needsResample ? rsFrames * srcCh : 0);

    // The rates-match, narrower-than-32 path needs a double scratch too (the
    // resample path owns rsBuf otherwise).
    const int bitsIn = active_->bitsPerSample();
    const bool narrowFast = !needsResample && capturedBits < 32;
    auto rsBufFast = std::make_shared<std::vector<double>>(narrowFast ? kMaxInFrames * srcCh : 0);
    size_t outBufSz = needsResample ? rsFrames * srcCh : kMaxInFrames * srcCh;
    auto outBuf = std::make_shared<std::vector<int32_t>>(outBufSz);

    std::shared_ptr<void> resamplerPtr;
    if (needsResample) {
        soxr_io_spec_t  io = soxr_io_spec(SOXR_FLOAT64_I, SOXR_FLOAT64_I);
        soxr_quality_spec_t q = soxr_quality_spec(SOXR_VHQ, 0); // 28-bit, ~140 dB SNR
        soxr_t r = soxr_create((double)capturedFileSr, (double)capturedOutSr, srcCh,
                               nullptr, &io, &q, nullptr);
        if (r) {
            resamplerPtr = std::shared_ptr<void>(r, soxr_delete);
            printf("[ReferenceEQ] soxr VHQ resampler created %d->%d Hz\n",
                   capturedFileSr, capturedOutSr);
        } else {
            printf("[ReferenceEQ][ERROR] soxr_create failed\n");
        }
        fflush(stdout);
    }

    callbackI32 = [this, outPtr, eqBuf, rsBuf, rsBufFast, outBuf, resamplerPtr,
                   capturedBits, srcCh, needsResample, bitsIn, kMaxInFrames, rsFrames]
                  (const int32_t* d, int n) {
        if (d == nullptr || n == 0 || srcCh <= 0) return;

        if (!needsResample) {
            if (capturedBits >= 32) {
                // Fast path: rates match, a 32-bit output — EQ in double,
                // single snap to int32. Unchanged, and pinned by dsp_null_test.
                eqManager_.processInPlaceInt32(const_cast<int32_t*>(d), n);
            } else if (!eqManager_.isActive() && bitsIn <= capturedBits) {
                // Nothing to do to the signal and nothing to drop: the samples
                // are already on the output's grid, so they go out untouched.
                // Dithering here would ADD noise to a bit-exact stream.
            } else {
                // The output is narrower than the EQ's grid: stay in double and
                // round to the output's own grid exactly once.
                const int maxSamples = (int)(kMaxInFrames * (size_t)srcCh);
                for (int pos = 0; pos < n; pos += maxSamples) {
                    const int cnt = std::min(n - pos, maxSamples);
                    eqManager_.processToDouble(d + pos, rsBufFast->data(), cnt);
                    requant_.process(rsBufFast->data(), outBuf->data(), cnt, capturedBits, srcCh);
                    outPtr->writeInt32Blocking(outBuf->data(), cnt);
                }
                playedFrames_.fetch_add(n / srcCh, std::memory_order_relaxed);
                return;
            }
            outPtr->writeInt32Blocking(d, n);
            playedFrames_.fetch_add(n / srcCh, std::memory_order_relaxed);
            return;
        }

        // Resample path: single quantization point.
        // Sliced so a chunk larger than kMaxInFrames can never overrun eqBuf,
        // and looped on idone so no input frame is ever left unconsumed.
        const size_t inFrames = (size_t)n / srcCh;
        for (size_t pos = 0; pos < inFrames; ) {
            const size_t slice = std::min(inFrames - pos, kMaxInFrames);

            // 1. EQ int32 → double (no snap)
            eqManager_.processToDouble(d + pos * srcCh, eqBuf->data(), (int)(slice * srcCh));

            // 2. Resample double → double, draining until this slice is fully fed.
            size_t fed = 0;
            while (fed < slice) {
                size_t idone = 0, odone = 0;
                soxr_process(static_cast<soxr_t>(resamplerPtr.get()),
                             eqBuf->data() + fed * srcCh, slice - fed, &idone,
                             rsBuf->data(), rsFrames, &odone);
                if (idone == 0 && odone == 0) break;   // no progress: don't spin
                fed += idone;

                if (odone > 0) {
                    const int resampN = (int)(odone * srcCh);
                    // 3. TPDF dither + quantize once to the device's max bit depth
                    requant_.process(rsBuf->data(), outBuf->data(), resampN, capturedBits, srcCh);
                    outPtr->writeInt32Blocking(outBuf->data(), resampN);
                    playedFrames_.fetch_add(odone, std::memory_order_relaxed);
                }
            }
            pos += slice;
        }
    };

  } // end Reference EQ setup

    prepareNextTrack();
    active_->setDoneCallback([this] {
        std::lock_guard<std::mutex> lk(gaplessMu_);
        gaplessSignal_ = true;
        gaplessCv_.notify_one();
    });

    // A new stream starts from a clean dither sequence and zero error feedback:
    // one track's shaped-noise state must not leak into the next. Before the
    // decoder starts, so the callback thread cannot be using it.
    requant_.reset();

    // Both Bit-Perfect and Reference EQ decode via the lossless int32 path.
    active_->startAsyncInt32(callbackI32);

    int preBufferSamples = output_->getPreBufferSamples();
    if (!output_->waitForData(preBufferSamples, 2000))
        printf("[Audio][WARN] pre-buffer incomplete (%zu / %d samples)\n",
               output_->ringAvailable(), preBufferSamples);

    bool startOk = output_->start();
    printf("[onPlay] output_->start() returned %s\n", startOk ? "true" : "false");
    fflush(stdout);
    if (!startOk) {
        printf("[onPlay][ERROR] Audio output failed to start\n");
        fflush(stdout);
        audioNotice_ = audioBackendLabel() + " output failed to start \xE2\x80\x94 check Audio Settings.";
        invalidate();
        active_->stop();
        isPlaying_ = false;
        themePlaybackEnded();
        return;
    }
    // Names the backend that actually started. It said "USB" unconditionally,
    // which on a phone reads as confirmation that the USB path is running
    // while the sound is coming out of the speakers — the same class of lie
    // the backend radio was telling a few hundred lines up.
    printf("[onPlay] %s streaming started, ring=%zu\n",
           audioBackendLabel().c_str(), output_->ringAvailable());
    fflush(stdout);

    startGaplessCoordinator(callbackI32, capturedOutSr, capturedDacCh);
    updateTimerNeed();   // playback wants the tick; the panel may want it too

    // Audio is really flowing now, so tell the OS. Deliberately HERE and not at
    // the top of onPlay(): every early return above this line leaves nothing
    // playing, and a foreground service raised for a track that failed to open
    // would leave a transport notification on screen over silence.
    media_session::begin();
    media_session::update(nowPlayingForOs());

    // Audio is actually running. isPlaying_ was set much earlier, before
    // configure() could still refuse, so Dynamic does not watch that flag.
    themePlaying_ = true;
    setThemeAlbum(currentAlbum_);
    applyPlaybackTheme();
    invalidate();

    // Nothing seeks here. Every track starts at zero, including the one that
    // was playing when the app last closed — see create(). onSeek() survives
    // for onPrev()'s restart-this-track path, which is a return to the
    // beginning, not a jump into the middle.
}

// Reflects what the chain ACHIEVED (bpState_, set in onPlay), not what the
// toggle requested — claiming BITPERFECT while silently truncating would be
// exactly the dishonesty this badge exists to prevent. Before playback starts
// bpState_ is Off, so it falls back to the toggle for the idle label.
//
// The asterisk on ViaServer is not a lie in either direction: exact up to the
// server, which owns the final conversion.
PlayerWindow::DspBadge PlayerWindow::dspBadge() const {
    switch (bpState_) {
    case BpState::Exact:     return { "BITPERFECT",     "EXACT",   CLR_ACCENT };
    case BpState::ViaServer: return { "BITPERFECT*",    "EXACT*",  CLR_ACCENT };
    case BpState::Degraded:  return { "NOT BITPERFECT", "ALTERED", CLR_WARNING };
    case BpState::Off:
    default:
        return bitperfectMode_.load() && !isPlaying_
             ? DspBadge{ "BITPERFECT", "EXACT",  CLR_ACCENT }
             : DspBadge{ "REF EQ",     "REF EQ", CLR_TEXT_DIM };
    }
}

// Everything the OS needs to draw the transport it owns — the lock screen, the
// notification, a watch face. Assembled from exactly what bar B draws from, so
// the two cannot disagree about what is playing.
// Bar B's left label, as DATA: the release type and, when there is more than
// one track to be at, which one — "ALBUM", "EP \xC2\xB7 1", "ALBUM \xC2\xB7 D1 \xC2\xB7 2".
//
// Extracted from the draw switch for the same reason dspBadge() was: the OS
// notification says the same thing bar B says, and two copies of this would be
// two things to keep in step. The drawing still lays the two parts out at
// different sizes, which is why this returns them apart rather than joined.
PlayerWindow::TransportOrdinal PlayerWindow::transportOrdinal(int album, int track) const {
    TransportOrdinal out;
    if (album < 0 || album >= (int)albums_.size()) return out;
    const Album& alb = albums_[album];
    if (track < 0 || track >= (int)alb.tracks.size()) return out;
    const Track& tr = alb.tracks[track];

    switch (alb.releaseType) {
    case Album::ReleaseType::Ep:          out.type = "EP";     out.typeShort = "EP";    break;
    case Album::ReleaseType::Single:      out.type = "SINGLE"; out.typeShort = "SINGLE";break;
    case Album::ReleaseType::Remix:       out.type = "REMIX";  out.typeShort = "REMIX"; break;
    // The only one long enough to need a short form at all, and it is chosen
    // by MEASURING at the draw site, never by orientation.
    case Album::ReleaseType::Compilation: out.type = "COMPILATION"; out.typeShort = "COMP."; break;
    case Album::ReleaseType::Live:        out.type = "LIVE";   out.typeShort = "LIVE";  break;
    case Album::ReleaseType::Album:
    default:                              out.type = "ALBUM";  out.typeShort = "ALBUM"; break;
    }
    if (alb.tracks.size() > 1) {
        // The disc prefix appears only when there IS more than one disc. On a
        // single-disc record "D1" is noise that says nothing, and this bar has
        // no room for a word that adds nothing. Decided from the album's own
        // tracks, never stored.
        int maxDisc = 0;
        for (const Track& x : alb.tracks) maxDisc = std::max(maxDisc, x.discNumber);
        if (maxDisc > 1 && tr.discNumber > 0) {
            const std::string d = "D" + std::to_string(tr.discNumber);
            out.ord      = d + " \xC2\xB7 ";
            out.ordTight = d + "\xC2\xB7";
        }
        out.num = std::to_string(tr.trackNumber > 0 ? tr.trackNumber : track + 1);
        out.ord      += out.num;
        out.ordTight += out.num;
    }
    return out;
}

// The one line joined, as the OS wants it: "ALBUM \xC2\xB7 D1 \xC2\xB7 2".
std::string PlayerWindow::transportOrdinalLine(int album, int track) const {
    const TransportOrdinal to = transportOrdinal(album, track);
    if (!to.type) return {};
    if (to.ord.empty()) return to.type;
    return std::string(to.type) + " \xC2\xB7 " + to.ord;
}

media_session::NowPlaying PlayerWindow::nowPlayingForOs() const {
    media_session::NowPlaying np;
    // Bar B's line, not the track's name. The bar has said "ALBUM \xC2\xB7 D1 \xC2\xB7 2"
    // and not a title since the transport was reworked — a name never fitted
    // the bar's thickness and came out rotated on its side — and the
    // notification follows the bar, which was the whole instruction for it.
    // displayAlbum_/displayTrack_, never the decode cursor: at a gapless
    // boundary the decoder has already moved on, and the lock screen must say
    // what is being HEARD.
    np.title    = transportOrdinalLine(displayAlbum_, displayTrack_);
    if (np.title.empty()) np.title = currentTitle_;   // nothing known yet
    np.artist   = currentArtist_;
    np.dspTag   = dspBadge().shortForm;
    np.positionMs = seekPosMs_ > 0 ? seekPosMs_ : 0;
    np.durationMs = seekTotalMs_ > 0 ? seekTotalMs_ : 0;
    // displayAlbum_, not currentAlbum_: the DISPLAY cursor is what the listener
    // is hearing right now. At a gapless boundary the decode cursor has already
    // moved on to the next track, and taking the album from it would put the
    // wrong cover and the wrong record on the lock screen a few seconds early.
    if (displayAlbum_ >= 0 && displayAlbum_ < (int)albums_.size()) {
        np.album   = albums_[displayAlbum_].name;
        np.artPath = albums_[displayAlbum_].artPath;
    }
    return np;
}

void PlayerWindow::onStop() {
    // SILENCE FIRST. Everything below this line is bookkeeping, and none of it
    // is worth a millisecond of audio the listener has already asked to end:
    // this used to run two sqlite writes and a thread join before it reached
    // the output, so Stop was audibly late by the sum of them plus whatever the
    // backend still had buffered.
    //
    // Stopping the sink here also strictly HELPS the two things that follow.
    // The decode thread spends steady playback blocked inside
    // output_->writeXBlocking(), which only unblocks promptly once the output
    // stops — that is the ordering rule onPlay() states — and the gapless
    // coordinator's drain loop waits on pendingPlaybackMs(), which a stopped
    // output reports as 0. So the join below gets faster, not slower.
    //
    // Safe with respect to the clock the two calls after it read: seekPosMs_ is
    // written only by onTimer(), on this same thread, so it cannot move here.
    if (output_) output_->stop();

    // Second, and still before the bookkeeping: drop the foreground service,
    // the audio focus and the wake lock. Holding a "now playing" notification
    // over silence is its own kind of lie, and the wake lock is the whole
    // reason this process is allowed to keep the CPU up.
    media_session::end();

    // Both of these read seekPosMs_, so they still come before anything that
    // resets it.
    savePlaybackStateNow();
    flushTrackStats(EndCause::Stop);
    {
        std::lock_guard<std::mutex> lk(gaplessMu_);
        stopGapless_.store(true);
        gaplessSignal_ = false;
        gaplessCv_.notify_one();
    }
    if (gaplessThread_.joinable()) gaplessThread_.join();
    stopGapless_.store(false);

    // Nothing is playing, so the badge falls back to showing the mode toggle.
    bpState_ = BpState::Off;
    bpDetail_.clear();
    chain_ = SignalChain{};

    // The sink was already stopped at the top of this function — see the note
    // there. The decode threads are joined here, after it, which is the order
    // onPlay() explains.
    decoder_.stop();
    nextDecoder_.close();
    active_ = &decoder_;
    nextAlbum_ = nextTrack_ = -1;
    isPlaying_ = false;
    themePlaybackEnded();
    // AFTER isPlaying_ drops, because that flag is half of what it reads.
    updateTimerNeed();   // ...but only if the Audio Settings panel is not using it
    playedFrames_.store(0);
    displayTrackStartFrame_ = 0;
    { std::lock_guard<std::mutex> lk(boundariesMu_); boundaries_.clear(); }
    invalidate();
}

// Section walks. See the declarations in player_view.hh for why the playing
// album's own releaseType is the anchor rather than albumTypeFilter_.
int PlayerWindow::nextAlbumInSection(int album) const {
    if (album < 0 || album >= (int)albums_.size()) return -1;
    const auto type = albums_[album].releaseType;
    for (int i = album + 1; i < (int)albums_.size(); i++)
        if (albums_[i].releaseType == type && !albums_[i].tracks.empty()) return i;
    return -1;
}

int PlayerWindow::prevAlbumInSection(int album) const {
    if (album < 0 || album >= (int)albums_.size()) return -1;
    const auto type = albums_[album].releaseType;
    for (int i = album - 1; i >= 0; i--)
        if (albums_[i].releaseType == type && !albums_[i].tracks.empty()) return i;
    return -1;
}

// ── The playlist queue ──────────────────────────────────────────────────────
// A generated playlist crosses albums, which (currentAlbum_, currentTrack_ + 1)
// plus nextAlbumInSection() cannot express. When the queue is empty every path
// below falls through to exactly the old behaviour.

bool PlayerWindow::queueActive() const {
    std::lock_guard<std::mutex> lk(albumsMu_);
    return queueActiveLocked();
}

bool PlayerWindow::startQueue(const std::vector<std::string>& keys, int startIndex) {
    std::lock_guard<std::mutex> lk(albumsMu_);
    // Lay the keys down unresolved and let reresolveQueueLocked() do the
    // resolving — it is the same job it does after a rescan, and one resolver
    // means "what happens to a key the library no longer holds" is decided in
    // exactly one place.
    queue_.clear();
    queue_.reserve(keys.size());
    for (const std::string& k : keys) queue_.push_back({ k, -1, -1 });
    queuePos_ = (startIndex >= 0 && startIndex < (int)keys.size()) ? startIndex : 0;

    reresolveQueueLocked();
    if (queue_.empty()) { queuePos_ = -1; return false; }
    currentAlbum_ = queue_[queuePos_].album;
    currentTrack_ = queue_[queuePos_].track;
    return true;
}

void PlayerWindow::clearQueue() {
    std::lock_guard<std::mutex> lk(albumsMu_);
    queue_.clear();
    queuePos_ = -1;
}

void PlayerWindow::reresolveQueueLocked() {
    if (queue_.empty()) return;
    // Point every entry at the copy that should play, and drop the entries
    // whose music the library no longer has. A hole would be worse than an
    // absence: the log keeps deleted music on purpose, but a queue is a list
    // of things to PLAY and a gap in it is just a stall.
    //
    // The entry at queuePos_ is the anchor — after a rescan the listener must
    // still be on the same music, whatever moved around it. If the anchor
    // itself is gone, the queue restarts from the top, which is the only
    // honest answer when the thing it was pointing at no longer exists.
    const std::string anchor = (queuePos_ >= 0 && queuePos_ < (int)queue_.size())
                             ? queue_[queuePos_].trackKey : std::string();
    std::vector<QueueEntry> kept;
    kept.reserve(queue_.size());
    int newPos = 0;
    for (const QueueEntry& e : queue_) {
        auto it = trackKeyIndex_.find(e.trackKey);
        if (it == trackKeyIndex_.end()) continue;
        if (e.trackKey == anchor) newPos = (int)kept.size();
        kept.push_back({ e.trackKey, it->second.first, it->second.second });
    }
    if (kept.empty()) { queue_.clear(); queuePos_ = -1; return; }
    queue_    = std::move(kept);
    queuePos_ = newPos;   // always < kept.size(): it is read from it above
}

void PlayerWindow::prepareNextTrack() {
    {
        // The queue owns "what plays next" whenever it is active.
        //
        // It only READS queuePos_ here. The cursor tracks what is PLAYING, not
        // what has been preloaded, exactly as currentAlbum_/currentTrack_ do
        // beside nextAlbum_/nextTrack_ — so it advances where those advance
        // (the gapless coordinator, onNext, onPrev), never here. Advancing it
        // on preload would put the cursor one track ahead of the audio, and
        // Prev would then skip two.
        bool handled = false;
        std::string preloadPath;
        {
            std::lock_guard<std::mutex> lk(albumsMu_);
            if (queueActiveLocked()) {
                handled = true;
                const int next = queuePos_ + 1;
                nextAlbum_ = nextTrack_ = -1;
                // End of the playlist: stop rather than wrap or spill into the
                // library, mirroring nextAlbumInSection() returning -1 at the
                // end of a section.
                if (next < (int)queue_.size()) {
                    const int a = queue_[next].album, t = queue_[next].track;
                    if (a >= 0 && a < (int)albums_.size() &&
                        t >= 0 && t < (int)albums_[a].tracks.size()) {
                        nextAlbum_  = a;
                        nextTrack_  = t;
                        preloadPath = albums_[a].tracks[t].filePath;
                    }
                }
            }
        }
        // Disk I/O outside the lock, same rule as the album path below: it
        // must not be able to block onScanDone() for the length of a file open.
        if (handled) {
            if (!preloadPath.empty()) {
                Decoder* preload = (active_ == &decoder_) ? &nextDecoder_ : &decoder_;
                preload->close();
                preload->open(preloadPath);
            }
            return;
        }
    }

    int album = currentAlbum_;
    int track = currentTrack_ + 1;
    std::string preloadPath;
    {
        // Called from both the UI thread (onPlay()) and the background
        // gaplessThread_ (see startGaplessCoordinator()) — albumsMu_ keeps
        // this whole index computation atomic w.r.t. onScanDone() reassigning
        // albums_ wholesale on the UI thread mid-lookup.
        std::lock_guard<std::mutex> lk(albumsMu_);
        if (album < 0 || album >= (int)albums_.size()) {
            nextAlbum_ = nextTrack_ = -1;
            return;
        }
        // Exhausted this album — continue with the next one IN THE SAME
        // SECTION. A bare album++ walked albums_, which is the global list
        // (alphabetical, all four release types interleaved), so the queue
        // wandered into whatever sorted next library-wide.
        if (track >= (int)albums_[album].tracks.size()) {
            album = nextAlbumInSection(album);
            track = 0;
        }
        if (album < 0) {           // end of the section — nothing follows
            nextAlbum_ = nextTrack_ = -1;
            return;
        }
        nextAlbum_ = album;
        nextTrack_  = track;
        preloadPath = albums_[nextAlbum_].tracks[nextTrack_].filePath;
    }
    // Disk I/O deliberately happens outside the lock so it can't block
    // onScanDone() for the duration of a file open.
    Decoder* preload = (active_ == &decoder_) ? &nextDecoder_ : &decoder_;
    preload->close();
    preload->open(preloadPath);
}

void PlayerWindow::startGaplessCoordinator(PcmS32Callback cbI32, int outSr, int dacCh) {
    if (gaplessThread_.joinable()) gaplessThread_.join();
    // Capture the mode at play start: gapless continuation reuses the callback
    // built for this mode, so a later toggle only takes effect on the next onPlay.
    bool bitperfect = bitperfectMode_.load();
    gaplessThread_ = std::thread([this, cbI32, bitperfect, outSr, dacCh] {
        while (true) {
            std::unique_lock<std::mutex> lk(gaplessMu_);
            gaplessCv_.wait(lk, [this] { return gaplessSignal_ || stopGapless_.load(); });
            if (stopGapless_.load()) break;
            gaplessSignal_ = false;
            lk.unlock();

            printf("[%s][Gapless] EOF fired: playedFrames=%lld ring_avail=%zu\n",
                   logTs(),
                   (long long)playedFrames_.load(std::memory_order_relaxed),
                   output_->ringAvailable());
            fflush(stdout);

            if (nextAlbum_ < 0) break;

            Decoder* incoming = (active_ == &decoder_) ? &nextDecoder_ : &decoder_;
            // Compare incoming file properties against the *current* decoder, not the
            // WASAPI output rate. In shared mode outSr is the OS mix rate (often
            // 48000 Hz) which never matches a 44100 Hz file, causing every transition
            // to be incorrectly non-seamless. The real question is: does the next
            // track need a WASAPI reconfigure? Only when bit-depth changes (bitperfect)
            // or when sample rate / channel count change.
            bool rateMatch = (incoming->sampleRate() == active_->sampleRate() &&
                              incoming->channels()    == active_->channels());
            bool seamless  = rateMatch;
            if (bitperfect && incoming->bitsPerSample() != active_->bitsPerSample())
                seamless = false;
            printf("[%s][Gapless] incoming sr=%d ch=%d bits=%d | active sr=%d ch=%d bits=%d"
                   " | outSr=%d dacCh=%d | seamless=%s\n", logTs(),
                   incoming->sampleRate(), incoming->channels(), incoming->bitsPerSample(),
                   active_->sampleRate(), active_->channels(), active_->bitsPerSample(),
                   outSr, dacCh, seamless ? "true" : "false");
            fflush(stdout);

            // Advance the DECODE/nav cursor now (prepareNextTrack preloads from
            // here). The now-playing DISPLAY flip is deferred to the boundary so
            // the title/seekbar switch when the DAC actually reaches the new track.
            active_ = incoming;
            currentAlbum_ = nextAlbum_;
            currentTrack_ = nextTrack_;
            {
                // The queue's cursor advances with the decode cursor, in the
                // same breath, because prepareNextTrack() derived nextAlbum_/
                // nextTrack_ from queuePos_ + 1 and this is the moment that
                // preloaded track becomes the playing one.
                std::lock_guard<std::mutex> lk(albumsMu_);
                if (queuePos_ >= 0 && queuePos_ + 1 < (int)queue_.size()) queuePos_++;
            }
            // A seamless handoff never reaches onPlay(), so without this line
            // an automatic advance leaves no record of WHERE it went — which
            // is precisely what has to be checkable about it (it must stay
            // inside the playing album's section; see nextAlbumInSection).
            // Indices only: this runs on the gapless thread and reading
            // albums_ for a title would need albumsMu_ for a log line.
            printf("[%s][Gapless] advance -> album=%d track=%d\n",
                   logTs(), currentAlbum_, currentTrack_);
            fflush(stdout);

            if (seamless) {
                // Do NOT flush: the ring still holds the *end* of the finished
                // track. Letting the next decoder append after it is what makes
                // the transition gapless (and stops the ~3 s tail being cut).
                // Queue the boundary at the current written-frame total so the
                // timer flips the now-playing label when the DAC crosses it.
                {
                    std::lock_guard<std::mutex> lk(boundariesMu_);
                    boundaries_.push_back({ playedFrames_.load(std::memory_order_relaxed),
                                            nextAlbum_, nextTrack_ });
                }
                incoming->setDoneCallback([this] {
                    std::lock_guard<std::mutex> lk2(gaplessMu_);
                    gaplessSignal_ = true;
                    gaplessCv_.notify_one();
                });
                incoming->startAsyncInt32(cbI32);
            } else {
                // Different format -> the device must be reconfigured, which tears
                // down the stream. Drain the finished track's buffered tail first
                // so its last seconds play out instead of being discarded.
                while (output_ && output_->pendingPlaybackMs() > 30 &&
                       !stopGapless_.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
                // Tell onPlay() this restart is the coordinator advancing, not
                // a listener pressing play — the two look identical from there.
                playFromGapless_.store(true);
                host_->postAppEvent((int)AppEvent::RequestPlay);
                break;
            }

            prepareNextTrack();
        }
    });
}

// ── Listening stats ──────────────────────────────────────────────────────────
// An event opens the moment a track reaches the transport and closes when it
// leaves. Everything here counts from seekPosMs_, which onTimer() derives from
// frames the DAC has actually rendered (writes minus what is still buffered) —
// so this measures what was heard, never what was decoded.

// Adds the step the play position just took, if it looks like playback rather
// than a seek.
//
// Summing steps is the whole point. Reading the final position instead —
// which is what this used to do — calls a skip to the last minute of a track
// "a minute heard" when none of it sounded, and forgets a stretch replayed
// after a rewind. A jump larger than a few timer ticks is a seek, not
// listening, so it resets the baseline and contributes nothing; a backward
// jump does the same.
void PlayerWindow::accrueListenTime() {
    if (statsPath_.empty()) return;
    const int pos = seekPosMs_ > 0 ? seekPosMs_ : 0;
    if (statsLastPosMs_ >= 0) {
        const int step = pos - statsLastPosMs_;
        // The seek timer runs at 250 ms (see startTimer in onPlay), so a
        // healthy tick advances by roughly that. Anything past ~2 s in one
        // tick is a discontinuity — a seek, or the app having been starved —
        // not audio that reached the DAC.
        if (step > 0 && step <= 2000) statsMsHeard_ += step;
    }
    statsLastPosMs_ = pos;

    // A headphone profile earns its sidebar row here, off the same counter —
    // there is no second timer and no second thread. The listener's stated
    // problem was a list polluted by profiles picked once by mistake, and a
    // minute of audio that actually reached the DAC is the cheapest honest
    // evidence that a pair is really in use.
    //
    // This also fires once per track for a profile already in the list, which
    // is what keeps the ordering a true most-recently-used list rather than a
    // frozen record of first contact. One UPDATE per track.
    if (!eqCreditedThisTrack_ && !eqCurrent_.name.empty() &&
        statsMsHeard_ - eqCreditBaselineMs_ >= kEqCreditMs &&
        !bitperfectMode_.load() && eqManager_.isActive()) {
        db_.creditEqHeadphone(eqCurrent_.name, eqCurrent_.source, eqCurrent_.form,
                              (int64_t)time(nullptr));
        eqCreditedThisTrack_ = true;
        reloadEqHeadphones();      // clears eqCurrentTentative_
        invalidate();
    }
}

void PlayerWindow::beginTrackStats(const Track& t, StartCause cause) {
    // The outgoing track is banked first, and as Replaced: whatever ended it,
    // it was not the listener reaching for the next-track button.
    flushTrackStats(EndCause::Replaced);
    statsPath_       = t.filePath;
    statsKey_        = t.trackKey;
    statsDurationMs_ = t.durationMs;
    statsMsHeard_    = 0;
    statsLastPosMs_  = -1;
    statsEventId_    = db_.beginPlayEvent(statsKey_, statsPath_, t.durationMs,
                                          cause, (int64_t)time(nullptr));
    // Each track buys the active profile one recency refresh, no more; the
    // baseline goes with statsMsHeard_ back to zero.
    eqCreditedThisTrack_ = false;
    eqCreditBaselineMs_  = 0;
}

void PlayerWindow::flushTrackStats(EndCause cause) {
    if (statsPath_.empty()) return;
    accrueListenTime();              // pick up the stretch since the last tick

    // "Completed" = ran essentially to the end. The 90% threshold keeps a
    // track that played to its last second — or whose tagged duration is a
    // hair longer than the audio — out of the skip count. Untagged duration
    // (0) can't be judged either way, so it is never called complete and
    // never called a skip: EndCause is what the queries read for that, and a
    // track nobody skipped away from carries a cause that says so.
    const bool completed = statsDurationMs_ > 0 &&
                           statsMsHeard_ >= (int64_t)(statsDurationMs_ * 0.9);

    db_.endPlayEvent(statsEventId_, statsMsHeard_, completed, cause);

    statsEventId_    = 0;
    statsPath_.clear();
    statsKey_.clear();
    statsDurationMs_ = 0;
    statsMsHeard_    = 0;
    statsLastPosMs_  = -1;
}

// Snapshot of WHICH file was last playing — never of how far into it.
//
// positionMs is written as 0 on purpose. Storing the offset is what made
// resume-on-launch possible, and this player does not resume: a record is
// heard from its beginning, because that is how its development was built.
// The column stays (rewriting the schema to delete it would buy nothing) and
// nothing reads it.
//
// Volume is written as unity for the same kind of reason: this player has no
// volume control, the DAC owns level, so the column is reserved rather than
// guessed — see playback_state in db.cpp's SCHEMA.
void PlayerWindow::savePlaybackStateNow() {
    if (displayAlbum_ < 0 || displayAlbum_ >= (int)albums_.size()) return;
    const auto& tracks = albums_[displayAlbum_].tracks;
    if (displayTrack_ < 0 || displayTrack_ >= (int)tracks.size()) return;
    PlaybackState st;
    st.filePath   = tracks[displayTrack_].filePath;
    st.positionMs = 0;
    st.volume     = 1.0f;
    db_.savePlaybackState(st);
}

void PlayerWindow::onSeek(int posMs) {
    if (output_) output_->flush();   // clears ring -> pendingPlaybackMs ~= 0
    active_->seekMs(posMs);
    int outSr = output_ ? output_->getConfiguredRate() : active_->sampleRate();
    if (outSr <= 0) outSr = active_->sampleRate();
    // Rebase the monotonic written-frame counter onto the displayed track so
    // (played - displayTrackStartFrame_) reads back as posMs.
    playedFrames_.store(displayTrackStartFrame_ + (int64_t)posMs * outSr / 1000);
    { std::lock_guard<std::mutex> lk(boundariesMu_); boundaries_.clear(); }
    markDirty();
}

// The one place an AppEvent is decoded. Every Host carries the three integers
// without reading them, so this switch exists exactly once — it used to be
// written out four times over, once per backend plus once in the headless
// capture tool, each naming these methods directly.
void PlayerWindow::onAppEvent(int id, intptr_t p1, intptr_t p2) {
    switch ((AppEvent)id) {
    case AppEvent::TrackChange: applyTrackMetadata((int)p1, (int)p2); break;
    // p1 == 1 asks for the incremental pass rather than the finish handler.
    case AppEvent::ScanDone:
        if (p1 == 1) startBackgroundScan(); else onScanDone();
        break;
    case AppEvent::ArtDecoded:  onArtDecoded(); break;
    case AppEvent::RequestPlay: onPlay(); break;
    // The OS's transport, answered by the SAME methods the on-screen buttons
    // call. A lock-screen Stop and a Stop in bar B are the same act, so they
    // must not be able to behave differently — including "the next play starts
    // this track from zero", which onPlay() already guarantees for both.
    case AppEvent::RequestStop: if (isPlaying_) onStop(); break;
    case AppEvent::RequestNext: onNext(); break;
    case AppEvent::RequestPrev: onPrev(); break;
    case AppEvent::BtRouteChanged: onBtRouteChanged(); break;
    case AppEvent::SpeakerVolumeChanged: invalidate(); break;
    }
}

// A Bluetooth sink connected, went away, or finished negotiating. Runs on the
// app thread, which is what makes it safe to read the database here.
void PlayerWindow::onBtRouteChanged() {
    const bt_codec::Device was = btDevice_;
    btDevice_ = bt_codec::connectedDevice();
    btActive_ = bt_codec::activeConfig();
    // A companion association is per-device, so the answer genuinely changes
    // with the route — this is one of the two moments it can.
    asBtCap_  = bt_codec::capability();
    asBtSelectable_ = bt_codec::selectableCodecs();

    // The panel's own controls are seeded ONCE, from whatever was connected
    // when it opened (seedBtEditFromDevice, guarded by this flag). Dropping the
    // guard here is what lets a panel that is already on screen re-seed itself
    // when headphones arrive: without it the section redrew its heading and its
    // device name while the codec, rate and depth buttons still showed the
    // state of the empty route they were seeded from — which reads as the panel
    // half-updating, and was the reason closing and reopening it was the only
    // way to see the truth.
    //
    // Only on a genuine route CHANGE. An apply() verdict also lands here, and
    // re-seeding then would throw away an edit the listener has made and not
    // yet applied.
    if (was.mac != btDevice_.mac) asBtEditLoaded_ = false;

    if (btDevice_.empty()) {
        btNotice_.clear();
        chain_.btCodec.clear();
        chain_.btDetail.clear();
        chain_.btDevice.clear();
        invalidate();
        return;
    }

    // A newly arrived pair gets whatever was remembered for it. Not on every
    // event: an apply() verdict also lands here, and re-applying in response to
    // the verdict on the last apply is how a loop starts.
    if (was.mac != btDevice_.mac) applySavedBtCodec();

    // Whether the codec was set or merely observed, SAY what is running. This
    // costs no permission and it is the largest thing happening to the audio.
    chain_.btDevice = btDevice_.name;
    if (btActive_.valid()) {
        chain_.btCodec  = bt_codec::codecName(btActive_.codec);
        chain_.btDetail = bt_codec::summary(btActive_);
    } else {
        chain_.btCodec.clear();
        chain_.btDetail.clear();
    }
    invalidate();
}

// Re-apply the saved configuration for the connected sink.
//
// Nothing happens when there is nothing saved: a pair of headphones the
// listener has never configured must keep whatever the system negotiated, not
// be pushed onto this app's idea of a default. Choosing for them silently is
// the opposite of what a per-device setting is for.
void PlayerWindow::applySavedBtCodec() {
    if (btDevice_.empty()) return;
    BtCodecPref pref;
    if (!db_.loadBtCodec(btDevice_.mac, pref)) return;

    bt_codec::Config want;
    want.codec       = pref.codec;
    want.sampleRate  = pref.sampleRate;
    want.bits        = pref.bits;
    want.channelMode = pref.channelMode;
    want.ldacQuality = pref.ldacQuality;

    // ── Two guards, and neither is belt-and-braces: without them this loops,
    // and the loop is SILENT MUSIC. ────────────────────────────────────────
    //
    // Setting an A2DP codec is not a property write. The stack tears the link
    // down and renegotiates it, so for a second or two the device reports
    // itself disconnected and then connected again — and the audio stops,
    // because there is no transport to carry it. Verified on a moto g06 with
    // LG-PL7 headphones: the log showed "requested AAC ... -> sent" every ~14
    // seconds, each one restarting the track, the clock frozen at 0:00 and
    // nothing audible.
    //
    // 1. NEVER APPLY WHAT IS ALREADY RUNNING. This is the honest rule rather
    //    than the defensive one: the saved configuration was AAC 44.1/16 and
    //    the link was ALREADY running AAC 44.1/16, so every one of those
    //    applies bought exactly nothing and cost the music. btActive_ is read
    //    one line before this is called, so the comparison is free.
    if (btActive_.valid() && btActive_ == want) {
        btNotice_.clear();
        btAutoAppliedMac_ = btDevice_.mac;
        return;
    }

    // 2. ONE AUTOMATIC APPLY PER DEVICE. onBtRouteChanged() already refuses to
    //    re-apply unless the MAC changed — but the renegotiation in guard 1's
    //    comment makes the MAC go empty and come back, which IS a change, so
    //    that guard cannot see the loop it is standing in. This one can: it
    //    remembers the device we already acted on and does not act twice.
    //    Deliberately NOT reset when the device disconnects, for the same
    //    reason. The Audio Settings panel's Apply is a separate path and is
    //    never blocked by this — a listener asking for a codec always gets the
    //    attempt.
    if (btAutoAppliedMac_ == btDevice_.mac) return;
    btAutoAppliedMac_ = btDevice_.mac;

    if (bt_codec::capability() != bt_codec::Capability::Writable) {
        // Refused before it was attempted, and the listener is told which door
        // is shut rather than watching a saved setting quietly not happen.
        btNotice_ = "Saved codec for " + btDevice_.name +
                    " cannot be applied \xE2\x80\x94 this phone has not granted codec control.";
        return;
    }
    if (!bt_codec::apply(btDevice_.mac, want)) {
        btNotice_ = "The Bluetooth stack refused " + bt_codec::codecName(want.codec) +
                    " for " + btDevice_.name + ".";
        return;
    }
    // Sent. The link now goes down and comes back — see btSettleUntilMs_ — and
    // onPlay() holds off until it has, rather than starting a track into a
    // transport that is about to vanish under it.
    btSettleUntilMs_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now().time_since_epoch()).count()
                     + kBtSettleMs;
    btNotice_.clear();
}

// The platform may have been launched already knowing where the music is —
// Android carries it as an intent extra, and there is no file browser on the
// path to that answer. The host states the string and stops; deciding that a
// launch argument IS a music root is this app's business, and doing it here is
// what keeps AndroidHost from calling commitAddFolder() itself.
//
// Guarded on the database, not on a flag: this fires again on resume.
void PlayerWindow::onHostReady() {
    if (hasMusicRoots()) return;
    const std::string root = host_->launchArgument();
    if (root.empty()) return;
    printf("[Host] seeding music root from launch argument: %s\n", root.c_str());
    fflush(stdout);
    commitAddFolder(root);
}

// The union of everyone who needs the single timer. Idempotent, so every call
// site can just say "recompute" on any edge without tracking who else is using
// it. 250 ms is the seek clock's rate and the panel poll divides it down.
void PlayerWindow::updateTimerNeed() {
    const bool want = isPlaying_ ||
                      activePanel_ == SettingsPanel::AudioSettings;
    if (want == timerRunning_) return;
    timerRunning_ = want;
    if (want) host_->startTimer((int)TimerId::SeekUpdate, 250);
    else      host_->stopTimer((int)TimerId::SeekUpdate);
}

void PlayerWindow::pollBtRoute() {
    if (++btPollTick_ < kBtPollTicks) return;
    btPollTick_ = 0;

    // The MAC is the cheap question, and the only one that decides whether the
    // expensive ones are worth asking. onBtRouteChanged() re-reads the active
    // config, the capability and the selectable list, clears asBtEditLoaded_ so
    // the controls re-seed from the pair that just arrived, and invalidates.
    const bt_codec::Device now = bt_codec::connectedDevice();
    if (now.mac == btDevice_.mac) return;
    printf("[BT] route poll: '%s' -> '%s'\n",
           btDevice_.mac.c_str(), now.mac.c_str());
    fflush(stdout);
    onBtRouteChanged();
}

void PlayerWindow::onTimer(int /*timerId*/) {
    // Before the isPlaying_ gate: the panel is usually open with nothing
    // playing, which is exactly when headphones get switched on.
    if (activePanel_ == SettingsPanel::AudioSettings) pollBtRoute();

    if (!isPlaying_) return;

    if (output_ && output_->hasFaulted()) {
        const std::string why = output_->lastError();
        printf("[Audio][ERROR] %s device fault detected, stopping playback%s%s\n",
               audioBackendLabel().c_str(), why.empty() ? "" : ": ", why.c_str());
        fflush(stdout);
        onStop();
        // Release the faulted backend rather than leaving it half-alive for a
        // later destructor to trip over — for JACK, "faulted" can mean the
        // server died, and that handle must be let go now (see JackSink::live).
        output_->close();
        audioNotice_ = audioBackendLabel() + " output stopped" +
                       (why.empty() ? " \xE2\x80\x94 device fault."
                                    : std::string(" \xE2\x80\x94 ") + why + ".");
        invalidate();
        return;
    }

    int outSr = output_ ? output_->getConfiguredRate() : 0;
    if (outSr <= 0) outSr = active_->sampleRate();
    if (outSr <= 0) return;

    int pendingMs = output_ ? output_->pendingPlaybackMs() : 0;
    // Keep the clock moving through the final drain even after the decoder stops.
    if (!active_->isRunning() && pendingMs <= 0) {
        // The music MAY have run out — but this same condition is also what a
        // track change looks like for an instant, and telling them apart is
        // the whole reason for the counter below.
        //
        // onNext() does exactly two things in a row: active_->stop() and
        // output_->flush(). So isRunning() goes false and pendingMs goes to
        // zero together, and the very next 250 ms tick lands here in the
        // middle of a perfectly healthy skip. Ending the OS session there was
        // a real bug and an ugly one: end() calls stopSelf(), the service's
        // sInstance goes null, and every later update() then returns silently
        // — so the notification vanished on the first Next and could only come
        // back by stopping and starting inside the app.
        //
        // Two seconds of the condition HOLDING is the difference. A skip
        // replaces the decoder in milliseconds; the end of a section is a
        // state nothing will change until the listener acts.
        if (++drainIdleTicks_ < kDrainIdleTicksToEnd) return;

        // Now it is genuinely over: the last track of the section, or the
        // playlist ended and the coordinator found nothing to follow it.
        // isPlaying_ deliberately stays true (that is this app's existing
        // behaviour: the transport goes on showing what was last heard), but
        // the OS session must NOT: it holds a partial wake lock and an ongoing
        // notification, and leaving those up over silence would pin the CPU
        // awake for the rest of the session. end() is idempotent, so this
        // costs nothing on the ticks that follow.
        if (themePlaying_) themePlaybackEnded();
        media_session::end();
        return;
    }
    drainIdleTicks_ = 0;

    // Position the DAC has actually rendered = frames written minus what's still
    // buffered in the output (ring + in-flight queue).
    int64_t written = playedFrames_.load(std::memory_order_relaxed);
    int64_t played  = written - (int64_t)pendingMs * outSr / 1000;
    if (played < displayTrackStartFrame_) played = displayTrackStartFrame_;

    // Flip the now-playing label/seekbar for any boundary the DAC has crossed.
    std::vector<TrackBoundary> commit;
    {
        std::lock_guard<std::mutex> lk(boundariesMu_);
        while (!boundaries_.empty() && played >= boundaries_.front().frame) {
            commit.push_back(boundaries_.front());
            boundaries_.pop_front();
        }
    }
    for (const auto& b : commit) {
        displayTrackStartFrame_ = b.frame;
        applyTrackMetadata(b.album, b.track);
    }

    int64_t posMs = (played - displayTrackStartFrame_) * 1000 / outSr;
    if (posMs < 0) posMs = 0;
    if (seekTotalMs_ > 0 && posMs > seekTotalMs_) posMs = seekTotalMs_;
    seekPosMs_ = (int)posMs;
    accrueListenTime();
    // Bar B's clock, on the lock screen. seekPosMs_ is frames the DAC has
    // actually rendered, so the progress the OS draws is the same honest
    // position the bar shows — not the decoder's read head. Called at the full
    // 250 ms tick; media_session::update() drops the ones that would tell the
    // OS something it already knows, so this is not four IPC round trips a
    // second for a bar nobody can read that finely.
    media_session::update(nowPlayingForOs());
    invalidate();
}

void PlayerWindow::onArtClick() {
    // The path comes from the TRANSPORT, not from displayAlbum_. Those are
    // different questions and the old code asked the wrong one: the thumbnail
    // shows what is PLAYING, but it opened the cover of the album being
    // BROWSED — so walking to another record and touching the thumbnail put
    // the wrong sleeve on screen, full size, with no hint that it was wrong.
    if (transportArtTexPath_.empty()) return;

    // Once the art has been ejected to a window of its own, the thumbnail
    // stops being "open it here" and becomes "take me to it". Anything else
    // would put the same picture on two screens and leave the listener with
    // no player on either — which is precisely the state they left.
    if (artWin_.isVisible()) {
        artWin_.show(transportArtTexPath_);   // raises/refocuses it
        return;
    }
    openArtOverlay(transportArtTexPath_);
}

// ── The art scene ────────────────────────────────────────────────────────────
// Replaces ArtWindow as the destination of a click/tap. ArtWindow itself is
// unchanged and still exists for what it was actually built for — a second
// MONITOR — but it cannot be the primary answer: it is a second top-level
// window, which a phone does not have, so on Android the thumbnail simply
// swallowed the touch. One scene, drawn by this window, works everywhere.
void PlayerWindow::openArtOverlay(const std::string& path) {
    if (path.empty()) return;
    overlayArtPath_ = path;
    overlay_        = ContentOverlay::AlbumArt;
    applyCursor();                  // hide the pointer now, not on the next move
    invalidate();
}

// A swipe, in any of the four axis-aligned directions, hands the picture to a
// second screen and gives this window back to the player. Where no second
// screen can exist the call fails and NOTHING happens — the scene stays as it
// was. That silence is the design: a capability that cannot be had must not
// leave a trace in the interface (CLAUDE.md, "Optional capabilities").
bool PlayerWindow::ejectArtToSecondScreen() {
    if (!ArtWindow::isSupported() || artWinFailed_) return false;
    if (overlayArtPath_.empty()) return false;

    const std::string path = overlayArtPath_;   // closeOverlay() clears it
    ensureArtWindow();
    if (artWinFailed_) return false;            // create() just refused

    artWin_.show(path);
    closeOverlay();                             // back to the player, here
    return true;
}

void PlayerWindow::onDragEnd(int dx, int dy) {
    // Whatever else this stroke was, it was not a click. Disarmed before the
    // gate below, because the gate is about the ARTWORK and this is about
    // every scene: a host reports a drag from its own slop, which is a smaller
    // and earlier fact than "was this a deliberate throw".
    pressArmed_ = false;

    // The list has just RESTED on a page boundary. The next drag toward
    // that boundary turns the page: another disc, or the artist page.
    // A rest in the middle of a disc leaves the pager disarmed.
    if (trackPanelOpen_ && !settingsOpen_ && overlay_ == ContentOverlay::None &&
        albumWorld_ == AlbumWorld::Album) {
        const bool atEnd   = albumListAtEnd();
        const bool atStart = trackScrollY_ <= 0;
        const bool more    = albumDiscIndex_ + 1 < albumDiscCount_;
        const bool prev    = albumDiscIndex_ > 0;
        albumPagerArmed_ = (atEnd && (more || hasArtistWorldContent()))
                        || (atStart && prev);
    } else if (trackPanelOpen_ && !settingsOpen_ && overlay_ == ContentOverlay::None &&
               albumWorld_ == AlbumWorld::Artist) {
        // Rested at the portrait: the next drag upward leaves. Rested in
        // the text: this stroke only scrolled, and the arrow stays off.
        albumPagerArmed_ = artistScrollY_ <= 0;
        artistLeaveCue_ = albumPagerArmed_;
    }

    // The gesture belongs to the artwork scene and to nothing else. Everywhere
    // else a drag is already a scroll, and the host has been feeding it as
    // wheel deltas the whole way — this fires afterwards, on release.
    if (overlay_ != ContentOverlay::AlbumArt || settingsOpen_) return;

    // Threshold in AUTHORED units, so it means the same on a 27-inch monitor
    // and on a phone: the host's own slop only separates a tap from a drag,
    // which is a different question from "was this a deliberate throw".
    const int need = (int)metrics_.space(160.0f);
    if (std::abs(dx) < need && std::abs(dy) < need) return;

    // Direction is deliberately NOT read. Four directions would be four things
    // to learn and to document, and there is exactly one thing to do; a
    // diagonal would then also need a rule. One gesture, one meaning.
    ejectArtToSecondScreen();
}

void PlayerWindow::closeOverlay() {
    if (overlay_ == ContentOverlay::None) return;
    overlay_ = ContentOverlay::None;
    // The texture is sized for the scene's box and is worth ~one decode to
    // rebuild, so it goes rather than lingering per closed scene.
    releaseOverlayArtTexture();
    hoverScClose_ = false;
    hoverEsClose_ = false;
    esHoverRow_   = -1;
    applyCursor();                  // bring the pointer back where it sits
    invalidate();
}

void PlayerWindow::releaseOverlayArtTexture() {
    if (overlayArtTex_ != kInvalidTexture && renderer_)
        renderer_->destroy_texture(overlayArtTex_);
    overlayArtTex_  = kInvalidTexture;
    overlayArtTexW_ = overlayArtTexH_ = 0;
    overlayArtReqW_ = overlayArtReqH_ = 0;
    // The KEY goes with the handle. Leaving it set is the exact bug
    // onSurfaceLost() documents: a loader convinced it is already showing the
    // right thing, in front of an invalid handle, forever.
    overlayArtTexPath_.clear();
    // And the request, so a decode still in flight when the scene closed is
    // dropped (onArtDecoded matches overlayArtRequestPath_) rather than
    // applied to a scene that is no longer on screen.
    overlayArtRequestPath_.clear();
}

// ── The EqSwitcher scene ─────────────────────────────────────────────────────
// No EQ first, then the profile on trial (picked, not yet credited its sixty
// seconds -- see creditEqHeadphone), then the saved rows in their stored order
// (pinned, most used, most recent), then the route to the whole catalogue.
// The active row wears the accent tint: accent is state, never hover.
void PlayerWindow::drawEqSwitcher(Canvas& canvas, const LayoutRect& area) {
    const LayoutRect content = panels::drawHeader(canvas, area, "AutoEQ", metrics_.scale,
                                                  metrics_.text.header, rcEsClose_);
    rcEsContent_ = content;
    const Rect c = toRect(content);
    canvas.setClip(c.x, c.y, c.w, c.h);

    const float pad   = metrics_.space(SP_LG);
    const float inset = metrics_.space(SP_MD);
    const int   rowH  = (int)metrics_.space(SP_XL);
    const float sz    = metrics_.text.body;

    esEntries_.clear();
    esRows_.clear();
    const bool trialLeads = eqCurrentTentative_ && !eqCurrent_.name.empty();
    esEntries_.push_back({ EsEntry::NoEq, -1 });
    if (trialLeads) esEntries_.push_back({ EsEntry::Trial, -1 });
    for (int i = 0; i < (int)eqHeadphones_.size(); i++)
        esEntries_.push_back({ EsEntry::Saved, i });
    esEntries_.push_back({ EsEntry::All, -1 });

    int y = (int)(c.y + pad) - esScrollY_;
    for (size_t i = 0; i < esEntries_.size(); i++) {
        const EsEntry& e = esEntries_[i];
        const LayoutRect rc = { (int)(c.x + pad), y, (int)(c.x + c.w - pad), y + rowH };
        esRows_.push_back(rc);
        y += rowH;

        std::string label;
        bool active = false;
        ColorRef clr = CLR_TEXT_PRIMARY;
        FontStyle style = FontStyle::Roman;
        switch (e.kind) {
        case EsEntry::NoEq:
            label  = "No EQ";
            active = eqCurrent_.name.empty();
            break;
        case EsEntry::Trial:
            label  = eqCurrent_.name;
            active = true;
            break;
        case EsEntry::Saved: {
            const EqHeadphone& h = eqHeadphones_[e.idx];
            label = h.name;
            // name + source, not the full triple: the form is the one field a
            // regenerated catalogue can change (see findByKey's fallback).
            active = !trialLeads && h.name == eqCurrent_.name && h.source == eqCurrent_.source;
            break;
        }
        case EsEntry::All:
            label = "All profiles…";
            clr   = CLR_TEXT_DIM;
            style = FontStyle::Italic;
            break;
        }

        const Rect r = toRect(rc);
        if (active)
            canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_ACCENT, UI_SELECT_TINT_ALPHA),
                        UI_CORNER_RADIUS);
        else if ((int)i == esHoverRow_)
            canvas.rect(r.x, r.y, r.w, r.h, toColor(CLR_HOVER), UI_CORNER_RADIUS);
        canvas.textStyled(truncateToWidth(canvas, label, r.w - inset * 2, sz, style),
                          r.x + inset, r.y + r.h * 0.5f - sz * 0.5f, sz,
                          toColor(active ? CLR_ACCENT : clr), style);
    }
    canvas.clearClip();

    esContentH_ = (int)(y + esScrollY_ - c.y + pad);
    esViewH_    = content.bottom - content.top;
    const int esPitch = std::max(1, (int)metrics_.space(SP_XL));
    const int capped = snapScroll(esScrollY_, esContentH_, esViewH_, esPitch);
    if (capped != esScrollY_) { esScrollY_ = capped; markDirty(); }
    panels::drawScrollbar(canvas, content, esContentH_, esScrollY_, metrics_.scale);
    panels::drawButton(canvas, rcEsClose_, "Close", hoverEsClose_, metrics_.text.body);
}

// ── The signal chain, in full ────────────────────────────────────────────────
// This replaced a one-line readout that expanded under the pointer, which had
// two problems: it could only ever hold a sentence, and once bar B's text
// stopped rotating there was no line to expand into. A page can say what is
// actually happening, stage by stage — including the stages that are NOT
// running, because "no resampling" and "no dither" are the answers a listener
// came here to read.
//
// Every value is read from chain_, which onPlay() filled where the facts were
// still in scope. Nothing is recomputed here and nothing is guessed: a field
// left at zero means the backend does not publish it, and the row is dropped
// rather than filled with something plausible.
// ── Interface: how the app behaves, not what it plays ────────────────────────
//
// The first settings panel that is not about a device or a folder. It exists
// because a scrolling preference has nowhere else to go: the other four pages
// are each about one piece of hardware or one directory, and the Settings page
// itself has no scroll of its own and should not grow a column of toggles.
void PlayerWindow::onInterfaceSettings() {
    hoverSettingsItem_ = -1;
    panelFromSidebar_ = false;
    isHoverRow_   = -1;
    isHoverClose_ = false;
    activePanel_  = SettingsPanel::Interface;
    updateTimerNeed();
    invalidate();
}

void PlayerWindow::drawInterfaceSettings(Canvas& canvas, const LayoutRect& area) {
    LayoutRect content = panels::drawHeader(canvas, area, "Interface",
                                            metrics_.scale, metrics_.text.header, isCloseRc_, true,
                                            isHoverClose_, "Return", metrics_.text.body);
    Rect c = toRect(content);
    const float pad  = metrics_.space(SP_LG);
    const float rowH = panelRowH();
    const float maxW = c.w - 2.0f * pad;
    float y = c.y + pad;

    y = panels::drawTerminusLabel(canvas, "Scrolling", c.x + pad, y, metrics_.text.body,
                                  maxW, rowH, toColor(CLR_TEXT_DIM));

    // Two toggles, not one, and the reason is worth stating on screen as well
    // as in the code: a finger and a wheel start from opposite conventions, so
    // a single "reverse scrolling" switch is necessarily wrong on one of them.
    // Each row says which direction it currently means rather than making the
    // listener reason about the word "invert".
    struct Row { LayoutRect* rc; bool on; const char* title; const char* onS; const char* offS; };
    const Row rows[] = {
        { &isRowTouch_, scrollInvertTouch_, "Touch",
          "Reversed - the content moves against your finger",
          "Natural - the content follows your finger" },
        { &isRowWheel_, scrollInvertWheel_, "Mouse wheel",
          "Reversed - wheel away scrolls down",
          "Traditional - wheel away scrolls up" },
    };
    for (int i = 0; i < 2; i++) {
        LayoutRect rc = { (int)(c.x + pad), (int)y, (int)(c.x + c.w - pad), (int)(y + rowH) };
        *rows[i].rc = rc;
        if (isHoverRow_ == i)
            canvas.rect((float)rc.left, (float)rc.top, (float)(rc.right - rc.left),
                        (float)(rc.bottom - rc.top), toColor(CLR_HOVER), UI_CORNER_RADIUS);
        // Off draws the track's outline, so the idle colour has to be a text
        // ink. Separator filled the old vector pill; at a 2px stroke it is
        // the page.
        panels::drawTerminusToggle(canvas, rc, rows[i].on, rows[i].title, metrics_.text.body,
                                   toColor(CLR_ACCENT), toColor(CLR_TEXT_DIM),
                                   toColor(CLR_TEXT_PRIMARY), toColor(CLR_TEXT_PRIMARY));
        y += rowH;
        y = panels::drawTerminusLabel(canvas, rows[i].on ? rows[i].onS : rows[i].offS,
                                      c.x + pad + metrics_.space(SP_MD), y,
                                      metrics_.text.secondary, maxW - metrics_.space(SP_MD),
                                      rowH * 0.9f, toColor(CLR_TEXT_DIM));
    }

    y += rowH * 0.5f;
    panels::drawTerminusLabel(canvas, "A list jumps by whole rows. Lifting a finger stops it.",
                              c.x + pad, y, metrics_.text.secondary, maxW,
                              metrics_.text.secondary * 1.4f, toColor(CLR_TEXT_DIM));

    // Return is drawn by drawHeader, before this body. A second copy used to
    // be stamped here as well: two Terminus labels on the same pixels left
    // only the first row of the second "E", which a headless capture caught.
}

static bool artFileToken(const std::string& path, int64_t& size, int64_t& mtime) {
    std::error_code ec;
    const fsys::path p = fsys::u8path(path);
    const auto sz = fsys::file_size(p, ec);
    if (ec) return false;
    const auto mt = fsys::last_write_time(p, ec);
    if (ec) return false;
    size = (int64_t)sz;
    mtime = (int64_t)mt.time_since_epoch().count();
    return true;
}

static std::string albumThemeKey(const Album& a) {
    return a.name + "\x1f" + a.artist;
}

void PlayerWindow::setThemeAlbum(int album) {
    themeArtPath_.clear();
    themeAlbumKey_.clear();
    themeAlbumLabel_.clear();
    if (album < 0 || album >= (int)albums_.size()) return;
    const Album& a = albums_[(size_t)album];
    themeArtPath_ = a.artPath;
    if (!a.name.empty()) themeAlbumKey_ = albumThemeKey(a);
    themeAlbumLabel_ = !a.displayName.empty() ? a.displayName : a.name;
}

void PlayerWindow::rememberCoverTheme(const std::string& path, const uint8_t* rgba,
                                      int w, int h) {
    auto ready = coverColors_.find(path);
    if (ready == coverColors_.end() || !ready->second.ready) return;

    int64_t sz = 0, mt = 0;
    const bool statted = artFileToken(path, sz, mt);
    auto mem = coverThemeByPath_.find(path);
    if (mem != coverThemeByPath_.end() && mem->second.tried
        && mem->second.artSize == sz && mem->second.artMtime == mt)
        return;

    auto publish = [&](const Palette& pal) {
        CoverThemeMem kept;
        kept.artSize = sz;
        kept.artMtime = mt;
        kept.tried = true;
        kept.ok = true;
        kept.palette = pal;
        coverThemeByPath_[path] = std::move(kept);
    };

    if (statted) {
        for (const Album& a : albums_) {
            if (a.artPath != path || a.name.empty()) continue;
            CoverTheme row;
            if (!db_.loadCoverTheme(albumThemeKey(a), row)) continue;
            if (row.generator != kCoverThemeGenerator) continue;
            if (row.artSize != sz || row.artMtime != mt) continue;
            Palette pal;
            paletteReadSlots(row.color, pal);
            if (!paletteAcceptable(pal)) continue;
            pal.id = "cover";
            pal.group = themeDaypartId(themeDaypartFromLuma(themeLuma(pal.bgMain)));
            publish(pal);
            return;
        }
    }

    Palette pal;
    if (!paletteFromCover(rgba, w, h, pal)) {
        CoverThemeMem kept;
        kept.artSize = sz;
        kept.artMtime = mt;
        kept.tried = true;
        coverThemeByPath_[path] = std::move(kept);
        fprintf(stderr, "[Theme] cover kept the nearest theme: %s\n", path.c_str());
        return;
    }
    pal.id = "cover";
    if (statted) {
        CoverTheme row;
        row.artPath = path;
        row.artSize = sz;
        row.artMtime = mt;
        row.generator = kCoverThemeGenerator;
        paletteWriteSlots(pal, row.color);
        for (const Album& a : albums_) {
            if (a.artPath != path || a.name.empty()) continue;
            row.albumKey = albumThemeKey(a);
            db_.saveCoverTheme(row);
        }
    }
    publish(pal);
}

bool PlayerWindow::takeCoverPalette(Palette& out) {
    if (themeArtPath_.empty()) return false;
    int64_t sz = 0, mt = 0;
    const bool statted = artFileToken(themeArtPath_, sz, mt);
    auto mem = coverThemeByPath_.find(themeArtPath_);
    if (mem != coverThemeByPath_.end() && statted
        && mem->second.artSize == sz && mem->second.artMtime == mt) {
        if (!mem->second.ok) return false;
        out = mem->second.palette;
    } else if (mem != coverThemeByPath_.end() && mem->second.ok && !statted) {
        out = mem->second.palette;
    } else if (!themeAlbumKey_.empty() && statted) {
        CoverTheme row;
        if (!db_.loadCoverTheme(themeAlbumKey_, row)) return false;
        if (row.generator != kCoverThemeGenerator) return false;
        if (row.artSize != sz || row.artMtime != mt) return false;
        Palette pal;
        paletteReadSlots(row.color, pal);
        if (!paletteAcceptable(pal)) return false;
        pal.id = "cover";
        pal.group = themeDaypartId(themeDaypartFromLuma(themeLuma(pal.bgMain)));
        CoverThemeMem kept;
        kept.artSize = sz;
        kept.artMtime = mt;
        kept.tried = true;
        kept.ok = true;
        kept.palette = pal;
        coverThemeByPath_[themeArtPath_] = kept;
        out = pal;
    } else {
        return false;
    }
    out.name = themeAlbumLabel_.empty() ? std::string("Cover") : themeAlbumLabel_;
    return true;
}

void PlayerWindow::applyPlaybackTheme() {
    const CoverColors* cover = nullptr;
    if (!themeArtPath_.empty()) {
        auto it = coverColors_.find(themeArtPath_);
        if (it != coverColors_.end()) cover = &it->second;
    }
    const bool ready = cover && cover->ready;

    if (themeDynamic_ && themePlaying_) {
        Palette grown;
        if (takeCoverPalette(grown)) {
            themeHeldCover_ = true;
            themeHeldPalette_ = grown;
            themeHeldId_.clear();
            themeCoverName_ = grown.name;
            applyPalette(grown);
            return;
        }
        if (!ready && themeHeldCover_) {
            themeCoverName_ = themeHeldPalette_.name.empty()
                ? themeCoverName_ : themeHeldPalette_.name;
            applyPalette(themeHeldPalette_);
            return;
        }
        if (ready) themeHeldCover_ = false;
    } else {
        themeHeldCover_ = false;
        themeCoverName_.clear();
    }

    std::string matchId;
    if (ready) {
        std::vector<Palette> pals;
        pals.reserve((size_t)themeCount());
        for (int i = 0; i < themeCount(); ++i)
            pals.push_back(themeAt(i));
        const int idx = matchTheme(*cover, pals.data(), (int)pals.size());
        if (idx >= 0) matchId = pals[(size_t)idx].id;
    }
    themeCoverName_.clear();
    const char* id = chooseTheme(themeDynamic_ ? ThemeMode::Dynamic : ThemeMode::Static,
                                 themePlaying_, ready,
                                 matchId.c_str(), themeSavedId_.c_str(),
                                 themeHeldId_.c_str());
    if (themeDynamic_ && themePlaying_ && ready && id && matchId == id)
        themeHeldId_ = matchId;
    applyTheme(id);
}

void PlayerWindow::themePlaybackEnded() {
    themePlaying_ = false;
    themeHeldId_.clear();
    themeHeldCover_ = false;
    themeCoverName_.clear();
    setThemeAlbum(-1);
    applyPlaybackTheme();
    invalidate();
}

void PlayerWindow::noteCoverColors(const std::string& path, const uint8_t* rgba,
                                  int w, int h) {
    if (path.empty() || !rgba || w <= 0 || h <= 0) return;
    coverColors_[path] = coverColorsFromRgba(rgba, w, h);
    rememberCoverTheme(path, rgba, w, h);
    if (!(themeDynamic_ && themePlaying_ && path == themeArtPath_)) return;
    applyPlaybackTheme();
    invalidate();
}

void PlayerWindow::openThemeImport() {
    fpForThemes_ = true;
    fpLoadDir(fpCurrentDir_.empty() ? userHomeDir() : fpCurrentDir_);
    fpHoverClose_ = fpHoverSelect_ = false;
    fpHoverRow_ = -1;
    activePanel_ = SettingsPanel::FolderPicker;
    invalidate();
}

void PlayerWindow::reloadAllThemes() {
    // The listener's folder wins on a shared id. The shipped set fills in
    // everything they have not got, and a rebuild never writes into the
    // folder an import uses.
    const std::string user = app_paths::stateDir() + "themes";
    const std::string bundled = app_paths::exeDir() + "themes-bundled";
    reloadImportedThemes(user);
    if (bundled != user) addImportedThemes(bundled, false);
}

void PlayerWindow::onThemesSettings() {
    hoverSettingsItem_ = -1;
    panelFromSidebar_ = false;
    thHoverRow_ = -1;
    thHoverPlus_ = -1;
    thHoverClose_ = false;
    thHoverMode_ = false;
    thHoverImport_ = false;
    thGroup_ = -1;
    thScrollY_ = 0;
    thRowScroll_ = {};
    thSampleSeed_ = (uint32_t)std::chrono::steady_clock::now().time_since_epoch().count();
    if (thSampleSeed_ == 0) thSampleSeed_ = 1;
    thSampleCount_ = -1;
    // A file dropped while the page was closed shows up on the way in.
    // Opening again is the refresh; the page does not watch the directory.
    reloadAllThemes();
    activePanel_ = SettingsPanel::Themes;
    invalidate();
}

// Four parts, Morning through Night. Each part on this page is one row of
// swatches, picked when Themes opens, and a + when that part has more. The
// + opens the part on its own: every theme, A to Z, the name beside the
// swatches, and the next theme on the same row only when it fits. Return
// comes back to the same four rows. The stroke marks the saved static id,
// so a live cover match does not move it.
void PlayerWindow::drawThemes(Canvas& canvas, const LayoutRect& area) {
    const char* partTitle[] = { "Morning", "Afternoon", "Evening", "Night" };
    const bool inPart = thGroup_ >= 0 && thGroup_ < 4;
    const char* header = inPart ? partTitle[thGroup_] : "Themes";
    LayoutRect content = panels::drawHeader(canvas, area, header,
                                            metrics_.scale, metrics_.text.header,
                                            thCloseRc_, true, thHoverClose_,
                                            "Return", metrics_.text.body);
    Rect c = toRect(content);
    const float pad = metrics_.space(SP_LG);
    const float gap = metrics_.space(SP_SM);
    const float nameSz = metrics_.text.secondary;

    const char* how = (host_ && host_->inputIsTouch()) ? "TAP" : "CLICK";
    const std::string modeLabel =
        std::string(themeDynamic_ ? "DYNAMIC MODE - " : "STATIC MODE - ")
        + how + " TO SWITCH";
    std::string live;
    if (themeDynamic_) {
        if (!themeCoverName_.empty()) {
            live = themeCoverName_;
        } else {
            const int ai = activeThemeIndex();
            live = ai >= 0 ? themeAt(ai).name : std::string(activeThemeId());
        }
    }
    const float bodySz = metrics_.text.body;
    // drawTerminusText centers the CELL on `targetPx`. Capitals sit inside
    // that cell, so a box measured from the cell leaves the ink high. The
    // two lines are centered on the union of their ink.
    struct InkBox { float top = 0; float bot = 0; };
    auto inkBox = [](const std::string& text, float size) -> InkBox {
        if (text.empty()) return {};
        const TerminusInk ink = terminusInk(text, size);
        if (ink.bottom <= ink.top) return {};
        const float delta = terminus::origin(0.0f, 0.0f, size).top;
        return { delta + ink.top, delta + ink.bottom };
    };
    const float textMax = std::max(0.0f, c.w - 2.0f * pad - 2.0f * metrics_.space(SP_MD));
    const std::string shownMode = terminusEllipsize(modeLabel, bodySz, textMax);
    const std::string shownLive = live.empty() ? std::string()
                                               : terminusEllipsize(live, nameSz, textMax);
    const InkBox m1 = inkBox(shownMode, bodySz);
    const InkBox m2 = inkBox(shownLive, nameSz);
    const float inkGap = metrics_.space(SP_XS);
    const bool twoLines = m2.bot > m2.top;
    const float y2shift = twoLines ? (m1.bot + inkGap - m2.top) : 0.0f;
    const float visualH = twoLines ? (y2shift + m2.bot - m1.top) : (m1.bot - m1.top);
    const float modeH = std::max(metrics_.space(72.0f),
                                 visualH + 2.0f * metrics_.space(SP_MD));
    thModeRc_ = { (int)(c.x + pad), (int)(c.y + pad),
                  (int)(c.x + c.w - pad), (int)(c.y + pad + modeH) };
    {
        Rect r = toRect(thModeRc_);
        canvas.rect(r.x, r.y, r.w, r.h,
                    toColor(themeButtonFill(false, thHoverMode_)), UI_CORNER_RADIUS);
        const float y1 = r.y + (r.h - visualH) * 0.5f - m1.top;
        const float tw = terminusTextWidth(shownMode, bodySz);
        drawTerminusText(canvas, shownMode,
                         r.x + std::max(0.0f, (r.w - tw) * 0.5f),
                         y1, bodySz, toColor(CLR_TEXT_PRIMARY));
        if (twoLines) {
            const float sw = terminusTextWidth(shownLive, nameSz);
            drawTerminusText(canvas, shownLive,
                             r.x + std::max(0.0f, (r.w - sw) * 0.5f),
                             y1 + y2shift, nameSz, toColor(CLR_TEXT_DIM));
        }
    }

    thBody_ = { content.left, thModeRc_.bottom + (int)pad,
                content.right, content.bottom };
    if (thBody_.bottom < thBody_.top) thBody_.bottom = thBody_.top;
    Rect body = toRect(thBody_);
    canvas.setClip(body.x, body.y, std::max(0.0f, body.w), std::max(0.0f, body.h));

    const float maxW = std::max(1.0f, body.w - 2.0f * pad);
    const float x0 = body.x + pad;
    const float groupTarget = terminusTallerTarget(nameSz);
    const float groupLineH = std::max(terminusDrawnHeight(groupTarget), groupTarget);
    const char* savedId = themeSavedId_.empty() ? "matrix" : themeSavedId_.c_str();
    const float nameCell = std::max(nameSz, terminusDrawnHeight(nameSz));
    const float sqGap = std::max(1.0f, metrics_.stroke(2.0f));
    const float sqFloor = std::max(1.0f, metrics_.space(8.0f));
    int maxSw = 1;
    for (int i = 0; i < themeCount(); ++i) {
        ColorRef tmp[20];
        const int n = themeSwatches(themeAt(i), tmp, 20);
        if (n > maxSw) maxSw = n;
    }
    float sq = metrics_.space(22.0f);
    if (maxSw > 0) {
        const float room = maxW - (float)(maxSw - 1) * sqGap;
        const float fit = room / (float)maxSw;
        if (fit < sq) sq = fit;
    }
    if (sq < sqFloor) sq = sqFloor;
    const float rowH = std::max(sq, nameCell);
    thChipPitch_ = std::max(1, (int)std::lround(rowH + gap));

    thRowRc_.assign((size_t)themeCount(), LayoutRect{});
    for (int g = 0; g < 4; ++g) thPlusRc_[g] = {};
    thImportRc_ = {};

    const float hair = std::max(1.0f, metrics_.stroke(1.0f));
    const Color hairCol = toColor(CLR_TEXT_DIM);
    const float selBt = std::max(1.0f, metrics_.stroke(2.0f));
    const Color selCol = toColor(CLR_TEXT_PRIMARY);

    auto drawStrip = [&](float x, float y, const Palette& p, bool hover, float hoverW,
                         float hoverH) {
        ColorRef sw[20];
        int n = themeSwatches(p, sw, 20);
        if (n < 1) { sw[0] = p.bgMain; n = 1; }
        const float strip = themeStripWidth(n, sq, sqGap);
        if (hover)
            canvas.rect(x, y, std::max(strip, hoverW), hoverH, toColor(CLR_HOVER));
        const float sy = y + std::max(0.0f, (hoverH - sq) * 0.5f);
        for (int i = 0; i < n; ++i) {
            const float sx = x + (float)i * (sq + sqGap);
            canvas.rect(sx, sy, sq, sq, toColor(sw[i]));
            if (themeChannelDist(sw[i], CLR_BG_MAIN) < 48) {
                canvas.rect(sx, sy, sq, hair, hairCol);
                canvas.rect(sx, sy + sq - hair, sq, hair, hairCol);
                canvas.rect(sx, sy, hair, sq, hairCol);
                canvas.rect(sx + sq - hair, sy, hair, sq, hairCol);
            }
        }
        if (p.id == savedId) {
            canvas.rect(x, sy, strip, selBt, selCol);
            canvas.rect(x, sy + sq - selBt, strip, selBt, selCol);
            canvas.rect(x, sy, selBt, sq, selCol);
            canvas.rect(x + strip - selBt, sy, selBt, sq, selCol);
        }
        return strip;
    };

    float y = body.y + pad - (float)thScrollY_;

    auto heading = [&](const char* title) {
        y = panels::drawTerminusLabel(canvas, title, x0, y,
                                      groupTarget, maxW, groupLineH,
                                      toColor(CLR_TEXT_PRIMARY));
        const float rule = metrics_.stroke(2.0f);
        canvas.rect(x0, y, maxW, rule, toColor(CLR_TEXT_SECONDARY));
        y += rule + gap;
    };

    if (!inPart) {
        const int quantW = (int)std::lround(maxW) * 1000 + (int)std::lround(sq);
        if (thSampleCount_ != themeCount() || thSampleBuiltSeed_ != thSampleSeed_
            || thSampleW_ != quantW) {
            for (int g = 0; g < 4; ++g) {
                std::vector<int> ids;
                for (int i = 0; i < themeCount(); ++i)
                    if (themeDaypartOf(themeAt(i)) == (ThemeDaypart)g)
                        ids.push_back(i);
                themeSampleShuffle(ids, thSampleSeed_ + (uint32_t)g * 97u);
                std::vector<float> widths(ids.size(), sq);
                for (size_t k = 0; k < ids.size(); ++k) {
                    ColorRef sw[20];
                    int n = themeSwatches(themeAt(ids[k]), sw, 20);
                    if (n < 1) n = 1;
                    widths[k] = themeStripWidth(n, sq, sqGap);
                }
                std::vector<int> shown;
                bool plus = false;
                themeOverviewRow(widths.empty() ? nullptr : widths.data(),
                                 (int)widths.size(), maxW, gap, sq, shown, plus);
                thShown_[g].clear();
                for (int pos : shown)
                    thShown_[g].push_back(ids[(size_t)pos]);
                thPlusOn_[g] = plus;
            }
            thSampleCount_ = themeCount();
            thSampleBuiltSeed_ = thSampleSeed_;
            thSampleW_ = quantW;
        }
        for (int g = 0; g < 4; ++g) {
            heading(partTitle[g]);
            if (thShown_[g].empty()) continue;
            const float rowY = y;
            float x = x0;
            float rowUsed = 0.0f;
            for (size_t k = 0; k < thShown_[g].size(); ++k) {
                const int idx = thShown_[g][k];
                if (idx < 0 || idx >= themeCount()) continue;
                const Palette& p = themeAt(idx);
                const bool hover = thHoverRow_ == idx;
                const float strip = drawStrip(x, rowY, p, hover, 0.0f, rowH);
                thRowRc_[(size_t)idx] = { (int)x, (int)rowY,
                                          (int)(x + strip), (int)(rowY + rowH) };
                rowUsed = (x - x0) + strip;
                x += strip + gap;
            }
            float plusRow = rowY;
            float plusX = x0 + rowUsed + (rowUsed > 0.0f ? gap : 0.0f);
            if (thPlusOn_[g]) {
                if (plusX + sq > x0 + maxW) {
                    plusRow = rowY + rowH + gap;
                    plusX = x0;
                }
                const float py = plusRow + std::max(0.0f, (rowH - sq) * 0.5f);
                const bool ph = thHoverPlus_ == g;
                canvas.rect(plusX, py, sq, sq,
                            toColor(themeButtonFill(false, ph)), UI_CORNER_RADIUS);
                const std::string plus = "+";
                const InkBox pi = inkBox(plus, nameSz);
                const float pVis = pi.bot - pi.top;
                const float pyText = py + (sq - pVis) * 0.5f - pi.top;
                const float pw = terminusTextWidth(plus, nameSz);
                drawTerminusText(canvas, plus,
                                 plusX + std::max(0.0f, (sq - pw) * 0.5f),
                                 pyText, nameSz, toColor(CLR_TEXT_PRIMARY));
                thPlusRc_[g] = { (int)plusX, (int)py, (int)(plusX + sq), (int)(py + sq) };
            }
            y = (thPlusOn_[g] ? plusRow : rowY) + rowH + gap;
        }
    } else {
        std::vector<int> order;
        themeDisplayOrder(order);
        struct Item {
            int idx = 0;
            float w = 0;
            float strip = 0;
            float nameW = 0;
            std::string name;
        };
        std::vector<Item> items;
        const float nameGap = metrics_.space(SP_SM);
        for (int idx : order) {
            if (idx < 0 || idx >= themeCount()) continue;
            const Palette& p = themeAt(idx);
            if (themeDaypartOf(p) != (ThemeDaypart)thGroup_) continue;
            ColorRef sw[20];
            int n = themeSwatches(p, sw, 20);
            if (n < 1) n = 1;
            Item it;
            it.idx = idx;
            it.strip = themeStripWidth(n, sq, sqGap);
            const float allow = std::max(0.0f, maxW - it.strip - nameGap);
            if (allow > 0.0f && terminusTextWidth("...", nameSz) <= allow + 0.5f) {
                it.name = terminusEllipsize(p.name, nameSz, allow);
                it.nameW = terminusTextWidth(it.name, nameSz);
                it.w = it.strip + nameGap + it.nameW;
            } else {
                it.w = it.strip;
            }
            items.push_back(std::move(it));
        }
        std::vector<float> widths(items.size(), 0.0f);
        for (size_t k = 0; k < items.size(); ++k) widths[k] = items[k].w;
        std::vector<ThemeFlowSlot> slots;
        const float blockH = themeFlowPack(widths.empty() ? nullptr : widths.data(),
                                           (int)widths.size(), maxW, rowH, gap, slots);
        for (const ThemeFlowSlot& slot : slots) {
            const Item& it = items[(size_t)slot.index];
            const Palette& p = themeAt(it.idx);
            const float rx = x0 + slot.x;
            const float ry = y + slot.y;
            const bool hover = thHoverRow_ == it.idx;
            drawStrip(rx, ry, p, hover, it.w, rowH);
            if (!it.name.empty()) {
                const InkBox ni = inkBox(it.name, nameSz);
                const float nVis = ni.bot - ni.top;
                const float ny = ry + (rowH - nVis) * 0.5f - ni.top;
                drawTerminusText(canvas, it.name, rx + it.strip + nameGap, ny,
                                 nameSz, toColor(CLR_TEXT_PRIMARY));
            }
            thRowRc_[(size_t)it.idx] = { (int)rx, (int)ry,
                                         (int)(rx + it.w), (int)(ry + rowH) };
        }
        y += blockH;
        if (!items.empty()) y += gap;
    }

    y += gap;
    const float btnH = metrics_.space(58.0f);
    const float btnW = std::min(metrics_.space(280.0f), maxW);
    thImportRc_ = { (int)x0, (int)y, (int)(x0 + btnW), (int)(y + btnH) };
    panels::drawButton(canvas, thImportRc_, "Import themes", thHoverImport_,
                       metrics_.text.body, false, true);
    y += btnH + gap;

    std::string note;
    if (themeSkipCount() > 0)
        note += std::to_string(themeSkipCount()) + " LEFT OUT";
    if (themeAlready_ > 0) {
        if (!note.empty()) note += "   ";
        note += std::to_string(themeAlready_) + " ALREADY THERE";
    }
    if (!note.empty()) {
        const float lineH = std::max(nameSz * 1.45f, terminusDrawnHeight(nameSz));
        y = panels::drawTerminusLabel(canvas, note, x0, y, nameSz, maxW, lineH,
                                      toColor(CLR_TEXT_DIM));
    }

    canvas.clearClip();
    thContentH_ = (int)(y + (float)thScrollY_ - body.y + pad);
    if (thContentH_ < 0) thContentH_ = 0;
    const int viewH = std::max(0, thBody_.bottom - thBody_.top);
    const int pitch = std::max(1, thChipPitch_);
    // The wheel snaps to whole chip rows, and that division drops a remainder
    // shorter than one row. The import button lives in that tail. Lengthen
    // the scroll so the last stop shows the button, with empty space under it.
    if (viewH > 0 && thContentH_ > viewH) {
        const int slack = (thContentH_ - viewH) % pitch;
        if (slack) thContentH_ += pitch - slack;
    }
    const int maxOff = std::max(0, ((thContentH_ - viewH) / pitch) * pitch);
    if (thScrollY_ > maxOff) { thScrollY_ = maxOff; markDirty(); }
    panels::drawScrollbar(canvas, thBody_, thContentH_, thScrollY_, metrics_.scale);
}

void PlayerWindow::drawSignalChain(Canvas& canvas, const LayoutRect& area) {
    LayoutRect content = panels::drawHeader(canvas, area, "Signal chain",
                                            metrics_.scale, metrics_.text.header, rcScClose_);
    Rect c = toRect(content);
    canvas.setClip(c.x, c.y, c.w, c.h);

    const float pad     = metrics_.space(SP_LG);
    const float labelW  = metrics_.space(190.0f);
    const int   lineH   = std::max(1, (int)metrics_.space(30.0f));
    float y = c.y + pad - (float)scScrollY_;

    // ── The value column, and why anything here wraps at all ────────────────
    //
    // Every row used to be emitted at a fixed x with no width budget, on the
    // assumption that one row is one line. Several of these values come from
    // OUTSIDE the app and have no length limit worth trusting: an AutoEQ
    // profile name (69 characters in the shipped catalogue, ~103 once its
    // preamp/biquad suffix is added), btNotice_ (a fixed 76-character sentence
    // plus a headphone name the listener can rename to anything), a device name
    // that is a UAC descriptor string, an ALSA device string, or a BlueZ object
    // path. The clip is pixel-exact per glyph, so the overflow was not even an
    // ellipsis -- the text was sliced mid-letter at the edge with nothing on
    // screen saying it had been cut. In portrait this column holds about 46
    // characters.
    const float valueW = std::max(metrics_.space(60.0f),
                                  c.w - pad - labelW - pad);

    // The cache is flushed only when the width changes; every slot checks its
    // own text (see wrap_cache.hh), so no row has to be registered anywhere.
    if (scWrapW_ != valueW) {
        scWrapped_.clear();
        scWrapW_ = valueW;
    }
    size_t wrapIdx = 0;
    // Wrapped lines for the next value, built once and then reused. The rows
    // are visited in the same order every frame, so the running index is a
    // stable key -- and the cache is cleared whole whenever that order could
    // have changed.
    auto linesFor = [&](const std::string& str, float size,
                        FontStyle style) -> const std::vector<std::string>& {
        return wrapSlot(scWrapped_, wrapIdx++, str, size, (int)style,
                        [&](WrapEntry& e) {
                            wrapText(canvas, str, valueW, size, style, e.lines);
                            if (e.lines.empty()) e.lines.push_back(str);
                        });
    };

    auto section = [&](const char* title) {
        y += metrics_.space(SP_MD);
        canvas.textStyled(title, c.x + pad, y, metrics_.text.caption,
                          toColor(CLR_TEXT_DIM), FontStyle::Bold);
        y += lineH;
    };
    // label + value on one row; an empty label continues the previous one, so
    // a stage's detail lines up under its own text rather than under its name.
    // A value too long for the column runs on to further lines in the SAME
    // column, so continuation text stays under the value and never under the
    // label -- a hanging indent, which is what makes a wrapped row still read
    // as one row.
    auto row = [&](const std::string& label, const std::string& value, ColorRef clr) {
        if (value.empty()) return;
        const std::vector<std::string>& lines =
            linesFor(value, metrics_.text.body, FontStyle::Roman);
        if (!label.empty())
            canvas.textStyled(label, c.x + pad, y, metrics_.text.body,
                              toColor(CLR_TEXT_SECONDARY), FontStyle::Roman);
        for (const std::string& ln : lines) {
            canvas.textStyled(ln, c.x + pad + labelW, y, metrics_.text.body,
                              toColor(clr), FontStyle::Roman);
            y += lineH;
        }
    };
    auto note = [&](const std::string& s, ColorRef clr) {
        if (s.empty()) return;
        const std::vector<std::string>& lines =
            linesFor(s, metrics_.text.secondary, FontStyle::Italic);
        for (const std::string& ln : lines) {
            canvas.textStyled(ln, c.x + pad + labelW, y, metrics_.text.secondary,
                              toColor(clr), FontStyle::Italic);
            y += lineH;
        }
    };

    const SignalChain& s = chain_;
    if (!s.valid) {
        canvas.textStyled("Nothing is playing.", c.x + pad, y, metrics_.text.body,
                          toColor(CLR_TEXT_DIM), FontStyle::Italic);
        y += lineH;
    } else {
        auto fmtHz = [](int hz) {
            // Grouped, because 192000 and 19200 are one glance apart otherwise.
            std::string d = std::to_string(hz), out;
            int n = 0;
            for (int i = (int)d.size() - 1; i >= 0; i--) {
                out.insert(out.begin(), d[i]);
                if (++n % 3 == 0 && i > 0) out.insert(out.begin(), ' ');
            }
            return out + " Hz";
        };

        // ── SOURCE ──
        section("SOURCE");
        {
            std::string line = s.codec.empty() ? "unknown container" : s.codec;
            line += "  \xC2\xB7  " + fmtHz(s.srcRate);
            if (s.srcIsDsd)        line += "  \xC2\xB7  1-bit DSD";
            else if (s.srcIsFloat) line += "  \xC2\xB7  float32";
            else if (s.srcBits > 0) line += "  \xC2\xB7  " + std::to_string(s.srcBits) + "-bit";
            if (s.srcChannels > 0) line += "  \xC2\xB7  " + std::to_string(s.srcChannels) + " ch";
            row("File", line, CLR_TEXT_PRIMARY);
            // Bytes per sample ON THE WIRE is not the same number as the
            // significant bits, and the gap between them is real: 24 bits in a
            // 4-byte slot wastes a quarter of the bus and is not 32-bit audio.
            if (s.srcSubslotBytes > 0 && s.srcBits > 0 &&
                s.srcSubslotBytes * 8 != s.srcBits)
                note(std::to_string(s.srcBits) + " significant bits in a " +
                     std::to_string(s.srcSubslotBytes) + "-byte sample", CLR_TEXT_DIM);
            // Average rate, derived here because nothing stores it. Honest
            // about being an average: a VBR MP3 has no single bitrate.
            if (s.fileSize > 0 && s.durationMs > 0) {
                long long kbps = s.fileSize * 8 / s.durationMs;
                row("Average rate", std::to_string(kbps) + " kbps", CLR_TEXT_PRIMARY);
            }
            // The comparison nothing has ever made. The library row and the
            // decoder can disagree — the scan reads a header, the decoder opens
            // the stream — and when they do, every number the app shows about
            // that track came from the wrong one.
            std::string mismatch;
            if (s.declRate > 0 && s.declRate != s.srcRate)
                mismatch = "the library says " + fmtHz(s.declRate);
            else if (s.declBits > 0 && s.srcBits > 0 && s.declBits != s.srcBits)
                mismatch = "the library says " + std::to_string(s.declBits) + "-bit";
            else if (s.declChannels > 0 && s.declChannels != s.srcChannels)
                mismatch = "the library says " + std::to_string(s.declChannels) + " ch";
            if (!mismatch.empty())
                note("Scanned metadata disagrees: " + mismatch, CLR_WARNING);
        }

        // ── DSP ──
        section("DSP");
        if (s.bitperfect) {
            row("Mode", "Bit-perfect \xE2\x80\x94 no processing", CLR_ACCENT);
            note("EQ, resampling and dither are all bypassed by design.", CLR_TEXT_DIM);
        } else {
            row("Mode", "Reference EQ", CLR_TEXT_PRIMARY);
            if (s.eqActive && !s.eqProfile.empty()) {
                std::string hdr = s.eqProfile;
                char buf[64];
                snprintf(buf, sizeof(buf), "  \xC2\xB7  preamp %+.1f dB  \xC2\xB7  %d biquads",
                         s.eqPreamp, s.eqFilterCount);
                row("AutoEQ", hdr + buf, CLR_TEXT_PRIMARY);
                // The filters themselves. This is the one part of the page long
                // enough to need the scroll, and it is the point of the page:
                // "EQ is on" says nothing about what the EQ is DOING.
                for (const EqFilter& f : s.eqFilters) {
                    char fb[128];
                    snprintf(fb, sizeof(fb), "%-4s %8.0f Hz  %+5.1f dB  Q %.2f",
                             f.type.c_str(), f.fc, f.gain, f.q);
                    canvas.textStyled(fb, c.x + pad + labelW + metrics_.space(SP_MD), y,
                                      metrics_.text.secondary, toColor(CLR_TEXT_DIM),
                                      FontStyle::Math);
                    y += metrics_.space(24.0f);
                }
                y += metrics_.space(SP_XS);
                note("64-bit double precision, no FMA contraction.", CLR_TEXT_DIM);
            } else {
                row("AutoEQ", "none \xE2\x80\x94 no filters applied", CLR_TEXT_DIM);
            }
            if (s.resampled)
                row("Resampling", fmtHz(s.rsFrom) + " \xE2\x86\x92 " + fmtHz(s.rsTo) + "  \xC2\xB7  " +
                                  (s.rsQuality ? s.rsQuality : ""), CLR_TEXT_PRIMARY);
            else
                row("Resampling", "none \xE2\x80\x94 the device runs the file's own rate",
                    CLR_TEXT_DIM);
            switch (s.quant) {
            case Quant::NoiseShaped:
                row("Quantization", std::to_string(s.quantFromBits) + " \xE2\x86\x92 " +
                        std::to_string(s.quantToBits) + "-bit  \xC2\xB7  rounded to the " +
                        std::to_string(s.quantToBits) + "-bit grid, TPDF dither, noise-shaped",
                    CLR_TEXT_PRIMARY);
                break;
            case Quant::Tpdf:
                row("Quantization", std::to_string(s.quantFromBits) + " \xE2\x86\x92 " +
                        std::to_string(s.quantToBits) + "-bit  \xC2\xB7  flat TPDF dither",
                    CLR_TEXT_PRIMARY);
                break;
            case Quant::Rounded:
                row("Quantization", std::to_string(s.quantFromBits) + " \xE2\x86\x92 " +
                        std::to_string(s.quantToBits) + "-bit  \xC2\xB7  rounded to the " +
                        std::to_string(s.quantToBits) + "-bit grid, no dither needed",
                    CLR_TEXT_PRIMARY);
                break;
            case Quant::Truncated:
                row("Quantization", std::to_string(s.quantFromBits) + " \xE2\x86\x92 " +
                        std::to_string(s.quantToBits) + "-bit  \xC2\xB7  truncated, no dither",
                    CLR_WARNING);
                note("The EQ snaps once to 32-bit and the output narrows it with a "
                     "plain shift.", CLR_WARNING);
                break;
            case Quant::None:
                row("Quantization", s.quantToBits > 0 && s.quantToBits < 32
                        ? "none \xE2\x80\x94 samples already on the output's grid, passed untouched"
                        : "one rounded snap to 32-bit, no dither needed",
                    CLR_TEXT_DIM);
                break;
            }
        }

        // ── OUTPUT ──
        section("OUTPUT");
        {
            std::string line = s.backend;
            if (s.outRate > 0)     line += "  \xC2\xB7  " + fmtHz(s.outRate);
            if (s.outBits > 0)     line += "  \xC2\xB7  " + std::to_string(s.outBits) + "-bit";
            if (s.outChannels > 0) line += "  \xC2\xB7  " + std::to_string(s.outChannels) + " ch";
            row("Backend", line, CLR_TEXT_PRIMARY);
            row("Device", s.deviceName, CLR_TEXT_PRIMARY);
            row("Wire format", s.wire, CLR_TEXT_PRIMARY);
            // The badge's own sentence, in the one place with room for it.
            if (!bpDetail_.empty())
                note(bpDetail_, bpState_ == BpState::Degraded ? CLR_WARNING : CLR_TEXT_DIM);
        }

        // ── BLUETOOTH ──
        // Its own section, after OUTPUT, because that is where it happens: the
        // rows above describe the PCM handed to the OS, and the A2DP encode
        // takes place AFTER all of them, between the phone and the headphones.
        //
        // Not folded into "Device" for the same reason. This is a re-encode of
        // the finished signal — the one lossy step in a chain the rest of this
        // page is at pains to prove is not — and a readout that let it hide
        // inside a device name would be understating the largest thing that
        // happens to the audio on a phone.
        if (!s.btDevice.empty()) {
            section("BLUETOOTH");
            row("Headphones", s.btDevice, CLR_TEXT_PRIMARY);
            if (s.btCodec.empty()) {
                // Connected, but the codec could not be read. Said plainly:
                // the alternative is a blank where the honest answer is
                // "something is encoding this and I cannot tell you what".
                row("Codec", "unknown \xE2\x80\x94 the stack did not say", CLR_WARNING);
            } else {
                // Always CLR_WARNING: every A2DP codec is lossy, LDAC at 990
                // included. The colour is the point — nothing else on this page
                // is allowed to imply that a re-encode is free.
                row("Codec", s.btDetail, CLR_WARNING);
#ifdef MATRIX_HAVE_XBOOM
                {
                    // Always one of three honest answers once a link has been
                    // asked for; an absent row would read as "not an LG speaker".
                    if (speakerVol_.isOpen()) {
                        SpeakerVolume::Status sv = speakerVol_.status();
                        if (!sv.error.empty())
                            row("Speaker volume", sv.error, CLR_WARNING);
                        else if (sv.ready)
                            row("Speaker volume",
                                std::to_string(sv.level) + " / " + std::to_string(sv.max) +
                                " (speaker's own control; the stream is unchanged)",
                                CLR_TEXT_PRIMARY);
                        else
                            row("Speaker volume", "connecting\xE2\x80\xA6", CLR_TEXT_DIM);
                    }
                }
#endif
                note("Re-encoded by the Bluetooth stack after everything above.",
                     CLR_TEXT_DIM);
            }
            if (!btNotice_.empty()) note(btNotice_, CLR_WARNING);
        }
    }

    canvas.clearClip();
    // y has accumulated one lineH per DRAWN line, so this is the real height
    // now that a row can be more than one line -- it was a count of rows.
    scContentH_ = (int)(y + scScrollY_ - c.y + pad);
    // Same self-healing clamp the album view uses, and for the same reason:
    // the height is measured BY the draw, so recalcLayout() only ever sees the
    // previous frame's value.
    const int viewH  = content.bottom - content.top;
    scViewH_ = viewH;   // published for the wheel handler -- see the member
    const int capped = snapScroll(scScrollY_, scContentH_, viewH, lineH);
    if (capped != scScrollY_) { scScrollY_ = capped; markDirty(); }

    // The affordance every other scrolling surface already draws (design system
    // 8.8). It draws nothing when the content fits, so it is called
    // unconditionally -- and its absence here was half of why a page that could
    // not be scrolled also gave no hint that there was anything to scroll to.
    panels::drawScrollbar(canvas, content, scContentH_, scScrollY_, metrics_.scale);

    panels::drawButton(canvas, rcScClose_, "Close", hoverScClose_, metrics_.text.body);
}

void PlayerWindow::drawArtOverlay(Canvas& canvas, const LayoutRect& area) {
    Rect a = toRect(area);
    // Black. Plain, opaque, the whole window — a picture on a wall, and the
    // wall is not decorated. An attempt at "designing" the leftover (the same
    // artwork enlarged behind, dimmed) was built and thrown away: whatever the
    // dimming, it is a second image behind the first, and the sleeve stops
    // being the only thing on screen. That is the entire point of this view.
    //
    // Safe as an ordinary vector rect ONLY because nothing else is drawn
    // underneath — the art goes out on the FOREGROUND image layer, which
    // composites above this (renderer.cc's record order). A BACKGROUND image
    // would come out under it and be painted away.
    canvas.rect(a.x, a.y, a.w, a.h, toColor(RGB(0, 0, 0)));

    // No padding at all: as large as the window can hold it. The picture is
    // NOT cropped to the screen's shape — a sleeve is a square and cropping it
    // to a phone would throw away most of the artwork, which is the opposite
    // of what a fullscreen view is for. It fills one axis completely and the
    // other keeps whatever the aspect ratio leaves over.
    const int boxW = (int)std::max(1.0f, a.w);
    const int boxH = (int)std::max(1.0f, a.h);
    // Async, once per open: the scene is blank ("No artwork") until the full-res
    // frame lands, then onArtDecoded invalidates and this draws the texture.
    requestOverlayArtTexture(boxW, boxH);

    if (overlayArtTex_ != kInvalidTexture && overlayArtTexW_ > 0 && overlayArtTexH_ > 0) {
        // Already resampled to fit, so scale is 1 and this is a straight blit.
        // The min() is the one-frame safety net for a resize that has landed
        // before the rebuilt texture has. Whole-pixel destination on both axes:
        // at 1:1 a half-pixel offset puts every sample between two texels and
        // bilinear hands back the average, undoing the CPU resample entirely.
        float s = std::min(boxW / (float)overlayArtTexW_, boxH / (float)overlayArtTexH_);
        float dw = std::floor(overlayArtTexW_ * s), dh = std::floor(overlayArtTexH_ * s);
        float dx = std::floor(a.x + (a.w - dw) * 0.5f);
        float dy = std::floor(a.y + (a.h - dh) * 0.5f);

        canvas.imageFg(overlayArtTex_, dx, dy, dw, dh);
        rcOverlayImage_ = { (int)dx, (int)dy, (int)(dx + dw), (int)(dy + dh) };
    } else {
        canvas.textCentered("No artwork", a.x + a.w * 0.5f, a.y + a.h * 0.5f,
                            metrics_.text.body, toColor(CLR_TEXT_DIM));
        rcOverlayImage_ = {};
    }

    // Nothing else. No title, no artist, no button — see "Optional
    // capabilities" in CLAUDE.md. The caption was never asked for, and the
    // `Second screen` button broke rule 2 outright: it RESERVED SURFACE for a
    // capability one of the three platforms does not have, which is two
    // layouts to keep and a hole on the phone. Ejecting the art to a window of
    // its own is a SWIPE now (see onDragEnd) — it costs no pixels, so where
    // the capability is missing the screen is identical rather than different.
}

// Flip the now-playing display (title/artist/art/total + track-row highlight) to
// the given track. Called when the DAC crosses a gapless boundary (from onTimer)
// and on the non-seamless restart. Does NOT touch playedFrames_ (monotonic).
void PlayerWindow::applyTrackMetadata(int album, int track) {
    if (album < 0 || album >= (int)albums_.size() ||
        track < 0 || track >= (int)albums_[album].tracks.size()) return;
    const auto& nt = albums_[album].tracks[track];
    // Same ordering rule as onPlay(): bank the outgoing track while seekPosMs_
    // still describes it. At an ordinary gapless boundary it will be at ~full
    // duration, so it lands as a completed play rather than a skip.
    //
    // Natural, not Replaced: reaching here means the DAC crossed the boundary,
    // which is a track ending on its own. When onNext() routed a listener's
    // skip through this same path it already banked the outgoing track itself,
    // so this flush finds nothing and the verdict it set stands.
    flushTrackStats(EndCause::Natural);
    beginTrackStats(nt, gaplessStartCause_);
    // Consumed; back to the default — and inside a playlist the default is
    // Playlist, not Gapless. THIS IS LOAD-BEARING. The seamless path never
    // reaches onPlay(), so setting the cause there alone would exclude only
    // the FIRST track of a playlist and let every chained advance after it
    // feed the ranking — which is precisely the self-reinforcing loop
    // IS_AFFINITY exists to prevent. See db_stats.cpp.
    gaplessStartCause_ = queueActive() ? StartCause::Playlist
                                       : StartCause::Gapless;
    const int prevDisplayAlbum = displayAlbum_;
    displayAlbum_   = album;
    displayTrack_   = track;
    currentTitle_  = nt.title;
    currentArtist_ = nt.artist;
    seekTotalMs_    = nt.durationMs > 0 ? nt.durationMs : 0;
    seekPosMs_      = 0;
    loadTransportArtTexture(albums_[album].artPath);
    if (themePlaying_ && albums_[album].artPath != themeArtPath_) {
        setThemeAlbum(album);
        applyPlaybackTheme();
    }
    // Follow the music only where the page was already following it. A queue
    // crossing into another record while the listener is reading a DIFFERENT
    // album's page would swap that page out from under them mid-sentence —
    // same rule as onPlay()'s: the transport bar is what says what is playing.
    if (!trackPanelOpen_ || selectedAlbumIdx_ == prevDisplayAlbum) {
        selectedAlbumIdx_ = album;
        loadTrackPanelArtTexture(album);
    }
    // The lock screen changes track at the same instant bar B does. This is the
    // seamless path — it never reaches onPlay() — so without this line an
    // automatic advance would leave the notification naming the previous track
    // for the whole of the next one.
    media_session::update(nowPlayingForOs());
    invalidate();
}

// ── Background scan ──────────────────────────────────────────────────────────

void PlayerWindow::setupWatchers() {
    Host* host = host_.get();
    // Dropped wholesale rather than refreshed: these describe directories a
    // rescan may have moved or emptied, and a stale handle would answer with
    // a library that is no longer there. They reopen on demand.
    streamerDbs_.clear();
    streamerMissLogged_.clear();
    musicRoots_.clear();
    for (auto& root : db_.loadMusicRoots()) {
        watcher_.watchRoot(root, [host](const std::string&) {
            host->postAppEvent((int)AppEvent::ScanDone, 1);
        });
        musicRoots_.push_back(root);
    }
}

// Make the AutoEQ database safe to read, blocking if the parse is still going.
//
// Every read of eqProfiles_ goes through here. It is cheap after the first
// call — joining an already-finished thread, then a joinable() test that is
// false forever after — so call sites do not need to reason about whether they
// are the first.
//
// Note this can genuinely block, and that is the correct behaviour rather than
// a flaw: the alternative is answering a question about the listener's saved
// profile before the answer has been read off disk. The worst case is a
// listener who presses play within ~150 ms of launch, who waits exactly as long
// as they used to; everyone else waits for nothing, because the parse finished
// while the window was still being put on screen.
void PlayerWindow::ensureEqProfiles() const {
    if (eqProfilesThread_.joinable()) eqProfilesThread_.join();
}

// Build the art window the first time it is actually asked for.
//
// It used to be built in create(), which meant every launch paid for a second
// Vulkan instance/device/swapchain and a second full set of font faces —
// whether or not the listener ever opened fullscreen art. Its own faces are now
// opened over the main window's bytes (RasterFont::openSharedWith), so what
// remains is the Vulkan setup.
//
// The two windows genuinely cannot share more than the bytes: they have
// separate Renderers and therefore separate VkDevices, and an atlas image
// belongs to one device. Cells, packer and atlas stay per-window.
//
// A failure is remembered rather than retried. On the headless capture tool
// Host::secondaryWindowHandle() is null by design, so create() declines every
// time, and retrying on each show() would be a pointless stall.
void PlayerWindow::ensureArtWindow() {
    if (artWinReady_ || artWinFailed_) return;
    if (artWin_.create(host_.get(), &msdfFont_)) artWinReady_ = true;
    else                                         artWinFailed_ = true;
}

void PlayerWindow::startBackgroundScan() {
    if (scanning_.load()) return;
    if (scanThread_.joinable()) scanThread_.join();

    scanning_.store(true);
    Host* host = host_.get();

    scanThread_ = std::thread([this, host]() {
        const auto scanBegan = std::chrono::steady_clock::now();

        auto roots = db_.loadMusicRoots();

        // Every track the database already knows, keyed by path. This is what
        // lets the scan below open only the files that actually changed — the
        // rows carry the same metadata a re-parse would produce, because the
        // scan is the only thing that ever wrote them.
        std::map<std::string, Track> cache;
        for (auto& t : db_.loadTracks()) cache[t.filePath] = std::move(t);

        std::vector<Album> allAlbums;
        int totalScanned = 0, totalSkipped = 0, totalRemoved = 0;

        for (auto& root : roots) {
            auto result = scanLibraryIncremental(root, cache);
            totalScanned += result.filesScanned;
            totalSkipped += result.filesSkipped;

            for (auto& a : result.albums) {
                Album* ex = nullptr;
                for (auto& ea : allAlbums)
                    if (ea.name == a.name && ea.artist == a.artist) { ex = &ea; break; }
                if (!ex) { allAlbums.push_back(std::move(a)); continue; }
                for (auto& t : a.tracks) {
                    bool dup = false;
                    for (auto& et : ex->tracks)
                        if (et.filePath == t.filePath) { dup = true; break; }
                    if (!dup) ex->tracks.push_back(std::move(t));
                }
                ex->sortTracks();
            }
        }

        purgeStaleFiles(allAlbums, totalRemoved);

        // The duration is the point of the line, not decoration: this is the
        // one number that says whether a change to the scan helped, and until
        // it existed there was nothing to compare a phone against.
        const auto scanMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - scanBegan).count();
        printf("[Scan] Done: %d scanned, %d skipped, %d removed in %lld ms\n",
               totalScanned, totalSkipped, totalRemoved, (long long)scanMs);

        {
            std::lock_guard<std::mutex> lk(scanMu_);
            scanResult_ = std::move(allAlbums);
        }
        scanning_.store(false);
        host_->postAppEvent((int)AppEvent::ScanDone, 0);
    });
}

void PlayerWindow::onScanDone() {
    if (scanning_.load()) return;

    std::vector<Album> newAlbums;
    {
        std::lock_guard<std::mutex> lk(scanMu_);
        newAlbums = std::move(scanResult_);
    }

    if (newAlbums.empty() && albums_.empty()) return;

    // A scan that found exactly what was already loaded is not news, and
    // acting on it is expensive: everything below throws away every album-art
    // texture (clearGridArtTexCache) and re-points every index. On an
    // unchanged library that meant EVERY COVER WAS DECODED TWICE ON EVERY
    // LAUNCH — once from the DB restore, then again a second later when the
    // incremental scan reported in having changed nothing. Measured on a moto
    // g06: four covers, 12-62 ms each, done twice.
    //
    // The signature is deliberately cheap and structural — count, then name,
    // artist and track count per album. It is not a content hash: the scan
    // only ever rewrites these rows from the same files, so anything it could
    // change that this misses (a tag edit inside an existing track) still
    // reaches the screen on the NEXT launch through the DB restore, and the
    // incremental scanner's own mtime/size check is what decides a file was
    // touched in the first place.
    auto librarySignature = [](const std::vector<Album>& v) {
        std::string sig;
        sig.reserve(v.size() * 48);
        sig += std::to_string(v.size());
        for (const Album& a : v) {
            sig += '\x1f'; sig += a.name;
            sig += '\x1f'; sig += a.displayName;   // what the tile actually reads
            sig += '\x1f'; sig += a.artist;
            sig += '\x1f'; sig += std::to_string(a.tracks.size());
        }
        return sig;
    };
    if (!albums_.empty() && librarySignature(newAlbums) == librarySignature(albums_)) {
        // Still worth persisting nothing and redrawing nothing — the library
        // on screen is already the library on disk.
        return;
    }

    { std::lock_guard<std::mutex> lk(albumsMu_); albums_ = std::move(newAlbums); }

    std::vector<Track> allTracks;
    for (auto& a : albums_)
        for (auto& t : a.tracks) allTracks.push_back(t);
    db_.saveTracks(allTracks);
    db_.saveAlbums(albums_);

    clearGridArtTexCache();
    trackPanelArtTexAlbum_ = -1;
    if (trackPanelArtTex_ != kInvalidTexture) { renderer_->destroy_texture(trackPanelArtTex_); trackPanelArtTex_ = kInvalidTexture; }

    // A rescan can introduce text in a script never seen before (the first
    // Korean album added after launch). refreshGlyphs() is cheap when there is
    // nothing new — every cell already present is skipped — so it just always
    // re-checks here, and re-uploads only if it actually baked something.
    refreshGlyphs();

    rebuildAlbumGroups();  // albums_ changed — regroup before the tile mapping
    rebuildGridIndices();  // albums_ changed — refresh the (possibly filtered) tile mapping
    // The empty-state reason was computed against the library that just went
    // away; the same chips can easily have an answer now that they did not have
    // a moment ago.
    markSearchEmptyDirty();
    {
        // Every index into albums_ is dead now, the queue's included. Re-point
        // it by trackKey rather than dropping it: a background rescan finishing
        // mid-playlist is not a reason to stop the music the listener chose.
        // rebuildAlbumGroups() has just refreshed trackKeyIndex_, so this reads
        // the new mapping.
        std::lock_guard<std::mutex> lk(albumsMu_);
        reresolveQueueLocked();
    }
    // A playlist tile holds ALBUM INDICES, which every index above just
    // invalidated — stale ones would paint some other record's cover into a
    // rank quadrant. Rebuilt from the queries, same as the grid above.
    // (loadPlaylistCovers takes albumsMu_ itself, so it must run outside the
    // scope that just held it — the lock is not reentrant.)
    if (navSection_ == NavSection::Playlists) {
        loadPlaylistCovers();
        if (plKind_ != PlaylistKind::None) loadPlaylist(plKind_);
    }
    recalcLayout();
    invalidate();

    printf("[Library] Updated: %d albums, %d tracks\n",
           (int)albums_.size(), (int)allTracks.size());
}

// ── Message loop ─────────────────────────────────────────────────────────────

// Message-loop/WM_*-dispatch (wndProc/handleMsg) now lives in
// os/windows_host.cc / os/linux_host.cc — see host.hh. What follows are the
// portable pieces that used to be inline in handleMsg's switch: hotkey
// dispatch, search-box text entry, and playback-key handling, all called
// from both hosts' input-translation code, plus the once-WM_DESTROY teardown
// sequence (now shutdown(), called by both hosts before the window/renderer
// actually go away).

void PlayerWindow::onHotkey(int hotkeyId) {
    if (hotkeyId == kHotkeyToggleOrientation) { toggleOrientation(); return; }
    // The host deals in EDGES; which key asks for one is ours to say.
    switch (hotkeyId) {
    case kHotkeySnapLeft:    host_->snapToEdge(SnapEdge::Left);   break;
    case kHotkeySnapRight:   host_->snapToEdge(SnapEdge::Right);  break;
    case kHotkeySnapBottom:  host_->snapToEdge(SnapEdge::Bottom); break;
    case kHotkeySnapTop:     host_->snapToEdge(SnapEdge::Top);    break;
    // Alt+G and Alt+H both centre — two ids, one action.
    case kHotkeySnapCenterG:
    case kHotkeySnapCenterH: host_->snapToEdge(SnapEdge::Center); break;
    default: break;
    }
}

void PlayerWindow::onCharPortable(uint32_t codepoint) {
    if (activePanel_ != SettingsPanel::None) { onPanelChar(codepoint); return; }
    if (!searchFocused_) return;
    // Tab and Enter accept the highlighted suggestion (the first row when
    // nothing is highlighted, which is the one the ranking put there). Both
    // keys, because the box behaves like a completion field and there is no
    // reason to make the listener remember which of the two this one wants.
    if (codepoint == 0x09 || codepoint == 0x0D) {
        acceptSuggestion(searchSuggestSel_ >= 0 ? searchSuggestSel_ : 0);
        return;
    }
    if (codepoint == 0x08) {  // backspace: pop one UTF-8 codepoint
        // On an empty box, backspace takes back the last CHIP whole. A chip is
        // one indivisible choice — deleting it letter by letter would mean
        // passing through half-values that were never valid queries.
        if (searchQuery_.empty()) {
            if (!searchChips_.empty()) removeChip((int)searchChips_.size() - 1);
            return;
        }
        while (!searchQuery_.empty() && (searchQuery_.back() & 0xC0) == 0x80)
            searchQuery_.pop_back();
        if (!searchQuery_.empty()) searchQuery_.pop_back();
    } else if (codepoint >= 0x20 && codepoint != 0x7F) {
        // Encode the codepoint as UTF-8 directly — portable, no wide-char
        // detour (Windows' WM_CHAR delivers UTF-16 code units, which for the
        // BMP codepoints a search box actually sees are numerically the same
        // value this function receives).
        appendUtf8(searchQuery_, codepoint);
    } else {
        return;  // control chars: consumed, no query change
    }
    refreshSuggestions();
    rebuildGridIndices();
    gridScrollY_ = 0;
    recalcLayout();
    invalidate();
}

void PlayerWindow::onPanelChar(uint32_t codepoint) {
    if (activePanel_ != SettingsPanel::EqSettings || !eqSearchFocused_) return;
    if (codepoint == 0x08) {
        while (!eqSearch_.empty() && (eqSearch_.back() & 0xC0) == 0x80)
            eqSearch_.pop_back();
        if (!eqSearch_.empty()) eqSearch_.pop_back();
    } else if (codepoint >= 0x20 && codepoint != 0x7F) {
        appendUtf8(eqSearch_, codepoint);
    } else {
        return;
    }
    eqRefilter();
    eqScrollY_ = 0;
    invalidate();
}

// ── The on-screen keyboard ───────────────────────────────────────────────────
//
// Two text fields, one keyboard, and a platform that only raises it when asked.
// The rule is simply "whatever is focused owns the IME", which is why this is
// derived from the focus flags rather than driven from the taps that set them:
// a tap that blurs a field and a tap that focuses the other one then need no
// coordination, and neither does the Escape that blurs without a tap at all.
//
// Seeding matters. show_keyboard() hands Java the field's CURRENT contents,
// because while an input method composes it owns the buffer — raise it empty
// over a box that already says "bjork" and the first composed syllable replaces
// the word instead of extending it.
void PlayerWindow::syncKeyboard() {
    const ImeTarget want =
        (activePanel_ == SettingsPanel::EqSettings && eqSearchFocused_) ? ImeTarget::EqSearch
      : (activePanel_ == SettingsPanel::None && searchOpen_ && searchFocused_) ? ImeTarget::LibrarySearch
      : ImeTarget::None;

    if (want == imeTarget_ && (want != ImeTarget::None) == keyboardUp_) return;

    imeTarget_ = want;
    if (want == ImeTarget::None) {
        if (keyboardUp_) { host_->hideKeyboard(); keyboardUp_ = false; }
        return;
    }
    const std::string& seed =
        (want == ImeTarget::EqSearch) ? eqSearch_ : searchQuery_;
    host_->showKeyboard(seed, seed.size());   // cursor at the end
    keyboardUp_ = true;
}

// An input method reports the WHOLE field, not a keystroke. So this assigns
// rather than appends, and every edit — a letter, a backspace, a word the IME
// replaced wholesale, a paste — arrives the same way and needs no separate
// case. onCharPortable() stays exactly as it was for the desktop; the two never
// run on one platform.
//
// cursorByte is accepted and not stored: neither box draws a caret POSITION
// (drawSearchField puts a bar at the end of the text), so keeping it would be
// state nothing reads. Java owns the real cursor while composing.
void PlayerWindow::onTextEditPortable(const std::string& text, size_t cursorByte) {
    (void)cursorByte;

    // Aimed at the field that had focus when the keyboard went up, never at
    // whatever has it now: these arrive from Android's UI thread through a
    // slot that pump() drains, so a tap that moved focus can land between the
    // keystroke and its delivery.
    switch (imeTarget_) {
    case ImeTarget::EqSearch:
        if (activePanel_ != SettingsPanel::EqSettings || !eqSearchFocused_) return;
        if (text == eqSearch_) return;
        eqSearch_ = text;
        eqRefilter();
        eqScrollY_ = 0;
        invalidate();
        return;

    case ImeTarget::LibrarySearch: {
        if (!searchOpen_ || !searchFocused_) return;
        if (text == searchQuery_) return;
        searchQuery_ = text;
        refreshSuggestions();
        rebuildGridIndices();
        gridScrollY_ = 0;
        recalcLayout();
        invalidate();
        return;
    }

    case ImeTarget::None:
    default:
        return;
    }
}

bool PlayerWindow::onPanelKeyDown(int keyCode) {
    if (activePanel_ == SettingsPanel::None) return false;
    if (keyCode == key::Escape) {
        // A dismissed input method arrives here as an Escape (AndroidHost's
        // drainActivity() maps it), and a back gesture aimed at the KEYBOARD
        // must not also close the panel behind it — that would take away the
        // profile list the listener was about to read. Blur the field, drop the
        // keyboard, and stop. A second Escape, with no keyboard up, closes the
        // panel as it always did.
        if (keyboardUp_) {
            eqSearchFocused_ = false;
            syncKeyboard();
            invalidate();
            return true;
        }
        closeActivePanel();
        return true;
    }
    // Play/stop is NOT part of what a settings panel owns. Everything else is
    // swallowed (no search-box interaction bleeding through to the view behind
    // it — the native dialogs' EnableWindow(false) behaviour), but stopping
    // the music is a transport action, the transport bar is right there and
    // still drawn, and a dialog that takes the key away leaves a listener with
    // no way to silence the room without first closing it. The one exception
    // is a panel with a text field focused, where the space is a character.
    if (keyCode == key::Space && !eqSearchFocused_) return false;
    return true;
}

// ONE step out. Escape and the mouse's back button both come through here, so
// the two cannot describe different shapes of "back". Order is outermost
// first: the thing most recently laid over the view is the thing that leaves.
bool PlayerWindow::goBack() {
    ViewState before = captureViewState();
    bool moved = false;
    // ViewState describes the five sections and the two views inside them, not
    // which settings panel was open — so closing a panel is a step back that
    // has no forward. Recording one would send the forward button to the
    // Settings PAGE the panel was borrowing, which is not where it came from.
    bool recordForward = true;

    if (overlay_ != ContentOverlay::None && !settingsOpen_) {
        // Outermost first, and like a panel it has no FORWARD: ViewState
        // describes sections and the views inside them, so a forward entry
        // here would send the button to whatever was underneath the picture.
        closeOverlay();
        moved = true;
        recordForward = false;
    } else if (activePanel_ != SettingsPanel::None) {
        closeActivePanel();
        moved = true;
        recordForward = false;
    } else if (searchOpen_) {
        // Leave the box and clear the filter — the grid underneath is a
        // different grid while a query is live, so this IS a step back. Escape
        // and the X are one action: closeSearch() is both.
        closeSearch();
        moved = true;
    } else if (settingsOpen_) {
        // Settings replaces the content area, so leaving it hands back
        // whichever section was underneath — exactly what closeActivePanel()
        // does for a panel the sidebar opened. Exit is the on-screen control;
        // Escape and the back button take the same step.
        leaveSettings();
        moved = true;
    } else if (navSection_ == NavSection::Playlists && plKind_ != PlaylistKind::None) {
        // Two levels deep, same as the album section: leaving the LIST is not
        // leaving the section.
        plKind_ = PlaylistKind::None;
        plEntries_.clear();
        plDurationMs_.clear();
        plListRows_.clear();
        plScrollY_  = 0;
        plHoverRow_ = -1;
        recalcLayout();
        invalidate();
        moved = true;
    } else if (trackPanelOpen_ && albumWorld_ == AlbumWorld::Artist) {
        albumWorld_ = AlbumWorld::Album;
        artistScrollY_ = 0;
        artistRowScroll_ = {};
        artistLeaveCue_ = false;
        albumPagerArmed_ = false;
        // The hand that was scrolling should not fall straight back in.
        albumPager_ = {};
        albumPager_.arriving = true;
        albumPager_.tailUntilMs = steadyMs() + kAlbumPageGestureMs;
        invalidate();
        moved = true;
    } else if (trackPanelOpen_) {
        trackPanelOpen_ = false;
        albumWorld_ = AlbumWorld::Album;
        albumPagerArmed_ = false;
        albumDiscIndex_ = 0;
        albumDiscCount_ = 1;
        albumPager_ = {};
        recalcLayout();
        invalidate();
        moved = true;
    }

    if (moved && recordForward) {
        navForward_      = before;
        navForwardValid_ = true;
    } else if (moved) {
        navForwardValid_ = false;
    }
    return moved;
}

PlayerWindow::ViewState PlayerWindow::captureViewState() const {
    ViewState s;
    s.section        = navSection_;
    s.filter         = albumTypeFilter_;
    s.settingsOpen   = settingsOpen_;
    s.trackPanelOpen = trackPanelOpen_;
    s.artistWorld    = (albumWorld_ == AlbumWorld::Artist);
    s.selectedAlbum  = selectedAlbumIdx_;
    s.plKind         = plKind_;
    return s;
}

void PlayerWindow::applyViewState(const ViewState& s) {
    navSection_   = s.section;
    settingsOpen_ = s.settingsOpen;

    if (s.section == NavSection::Playlists) {
        trackPanelOpen_ = false;
        if (s.plKind != plKind_) {
            if (s.plKind == PlaylistKind::None) {
                plKind_ = PlaylistKind::None;
                plEntries_.clear();
                plDurationMs_.clear();
                plListRows_.clear();
                plScrollY_ = 0;
            } else {
                loadPlaylist(s.plKind);   // the query IS the list; re-run it
            }
        }
        if (plKind_ == PlaylistKind::None) loadPlaylistCovers();
        recalcLayout();
        invalidate();
        return;
    }

    if (s.filter != albumTypeFilter_) {
        albumTypeFilter_ = s.filter;
        rebuildGridIndices();
        gridScrollY_ = 0;
    }
    // The album may have gone (a rescan between the back and the forward) —
    // then there is nothing to re-enter, and the grid is the honest landing.
    if (s.trackPanelOpen && s.selectedAlbum >= 0 &&
        s.selectedAlbum < (int)albums_.size()) {
        openAlbumView(s.selectedAlbum);
        if (s.artistWorld && hasArtistWorldContent()) {
            // This page is left from the last disc, at its end. Re-entering
            // the artist page and then stepping back must land there.
            albumWorld_ = AlbumWorld::Artist;
            std::vector<AlbumDiscSpan> discs;
            collectDiscSpans(albums_[s.selectedAlbum].tracks, discs);
            if (!discs.empty()) {
                albumDiscIndex_ = (int)discs.size() - 1;
                albumDiscCount_ = (int)discs.size();
            }
            // The way back from the artist page is the last disc, at its
            // end. The strip under the tracks is part of that end, and its
            // height is measured when the page is painted.
            albumScrollToEnd_ = true;
            trackScrollY_ = 0;
            trackRowScroll_ = {};
            artistScrollY_ = 0;
            artistRowScroll_ = {};
            artistLeaveCue_ = false;
        }
    } else {
        trackPanelOpen_ = false;
        recalcLayout();
        invalidate();
    }
}

void PlayerWindow::onNavBack() {
    goBack();
}

void PlayerWindow::onNavForward() {
    if (!navForwardValid_) return;
    ViewState s = navForward_;
    navForwardValid_ = false;   // one step forward, then the stack is spent
    applyViewState(s);
}

// Move the guided search's keyboard highlight by `step`, skipping rows that
// cannot be accepted and wrapping at both ends. Returns false when there is
// nothing to move through, so the caller can let the key mean what it usually
// means.
//
// Two things decide the bounds. The suggestions are drawn as ONE ROW that does
// not wrap, so the draw pass stops pushing rects when the next one would
// overflow the strip (see drawFrame) — selecting past that point would put the
// highlight somewhere nobody can see, which is why this walks
// suggestRects_.size() and not searchSuggest_.size(). And a DISABLED row is
// skipped outright: acceptSuggestion() refuses it and the styling gives it no
// highlight either, so landing there would read as the key having done nothing.
bool PlayerWindow::moveSuggestSel(int step) {
    const int visible = suggestRects_.empty()
        ? (int)searchSuggest_.size()          // first key press after a redraw
        : std::min((int)suggestRects_.size(), (int)searchSuggest_.size());
    if (visible <= 0) return false;

    int selectable = 0;
    for (int i = 0; i < visible; i++)
        if (searchSuggest_[i].enabled) selectable++;
    if (selectable == 0) return false;

    int cur = searchSuggestSel_;
    for (int tries = 0; tries < visible; tries++) {
        cur = (cur < 0 && step < 0) ? visible - 1                 // ← from nothing: the last
            : (cur < 0)             ? 0                          // → from nothing: the first
            : ((cur + step) % visible + visible) % visible;       // and then wrap
        if (searchSuggest_[cur].enabled) {
            searchSuggestSel_ = cur;
            invalidate();
            return true;
        }
    }
    return false;
}

void PlayerWindow::onKeyDownPortable(int keyCode) {
    if (onPanelKeyDown(keyCode)) return;

    // The quit question is answered by Enter (yes) or Escape (stay); anything
    // else withdraws it, so a prompt left on screen cannot arm a later Enter.
    if (quitPromptActive()) {
        quitPrompt_ = false;
        if (keyCode == key::Enter) {
            audioNotice_.clear();
            printf("[Quit] confirmed\n"); fflush(stdout);
            shutdown();          // idempotent; the host's own call becomes a no-op
            running_ = false;
            return;
        }
        audioNotice_.clear();
        invalidate();
        if (keyCode == key::Escape) return;   // Escape = stay, and is consumed
    } else {
        quitPrompt_ = false;
    }
    if (!searchFocused_ && onSpeakerVolumeKey(keyCode)) return;

    // The suggestion strip is horizontal, so Left/Right are its real axis —
    // but Up/Down are aliased to it, because a completion box is a completion
    // box and nobody should have to notice which way this one happens to be
    // laid out. Nothing else in the app binds an arrow key, and the query box
    // has no caret to move, so all four are free.
    if (searchFocused_) {
        switch (keyCode) {
        case key::Right:
        case key::Down:
            if (moveSuggestSel(+1)) return;
            break;
        case key::Left:
        case key::Up:
            if (moveSuggestSel(-1)) return;
            break;
        }
    }

    switch (keyCode) {
    case key::Space:
        if (searchFocused_) return;  // typing a space, not play/stop
        if (isPlaying_) onStop(); else if (currentAlbum_ >= 0) onPlay();
        return;
    case key::Escape:
        // On a phone this Escape is usually not a key at all: AndroidHost turns
        // a dismissed input method into one (drainActivity), so a back gesture
        // aimed at the KEYBOARD arrives here. Taking it as navigation would
        // close the search box and throw away what was typed — one gesture
        // doing two things, the second of them destructive. Drop the caret and
        // stop; a second Escape, with no keyboard up, navigates as it always
        // did. onPanelKeyDown() guards the panel case the same way.
        if (keyboardUp_) {
            searchFocused_ = false;
            syncKeyboard();
            refreshSuggestions();   // the suggestion row exists only while focused
            recalcLayout();
            invalidate();
            return;
        }
        if (!goBack() && !searchFocused_) {
            // Nothing left to step out of: this is the home level. A lone
            // Escape here is more often a slip than a decision, so ask.
            quitPrompt_ = true;
            audioNotice_ = "Quit Matrix Player? Press Enter to quit, Escape to stay.";
            invalidate();
        }
        return;
    }
}

#ifdef MATRIX_HAVE_BLUETOOTH
bool PlayerWindow::ensureBtClaim() {
#ifndef _WIN32
    std::string err;
    if (btclaim::claim(err)) return true;
    audioNotice_ = err;
    return false;
#else
    return true;
#endif
}
#endif

bool PlayerWindow::speakerControlEligible() const {
#ifdef MATRIX_HAVE_XBOOM
    if (audioBackend_ != AudioBackend::Bluetooth || !output_) return false;
    // A pre-filter, not the authority: the RFCOMM probe is. It only keeps the
    // keys (and the keyboard grab) away from every pair of ordinary headphones.
    std::string name = output_->deviceName();
    for (char& c : name) c = (char)std::toupper((unsigned char)c);
    return name.rfind("LG", 0) == 0 || name.find("XBOOM") != std::string::npos;
#else
    return false;
#endif
}

bool PlayerWindow::onSpeakerVolumeKey(int keyCode) {
#ifdef MATRIX_HAVE_XBOOM
    int delta = 0;
    if (keyCode == key::VolumeUp   || keyCode == key::Up)   delta = +1;
    if (keyCode == key::VolumeDown || keyCode == key::Down) delta = -1;
    if (delta == 0 || !speakerControlEligible()) return false;

    std::string mac = speakervol::macFromBluezPath(btDevicePath_);
    if (mac.empty()) return false;
    if (!speakerVol_.isOpen() || speakerVol_.mac() != mac) {
        // Raised from the link's reader thread: postAppEvent is the one
        // thread-safe door into the UI thread, and the app is render-on-demand,
        // so without it nothing would repaint on the speaker's own echo or on
        // its own buttons.
        speakerVol_.setOnChange([this] {
            host_->postAppEvent((int)AppEvent::SpeakerVolumeChanged);
        });
        speakerVol_.open(mac);
    }
    speakerVol_.step(delta);
    SpeakerVolume::Status st = speakerVol_.status();
    if (!st.error.empty())      audioNotice_ = st.error;
    else if (st.connecting)     audioNotice_ = "Connecting to the speaker's volume control\xE2\x80\xA6";
    else if (st.ready)          audioNotice_ = "Speaker volume " + std::to_string(st.level) +
                                               " / " + std::to_string(st.max);
    invalidate();
    return true;
#else
    (void)keyCode;
    return false;
#endif
}

void PlayerWindow::shutdown() {
    // Reached from the host's close path AND from a confirmed Escape; the
    // second arrival must find nothing left to do.
    if (shutDown_) return;
    shutDown_ = true;
    // Hand the compositor its keys back before anything slow runs below.
    if (shortcutsGrab_) { shortcutsGrab_ = false; host_->setShortcutsGrab(false); }
    // Every step is timed and logged: a close that hangs must name the step.
    auto t0 = std::chrono::steady_clock::now();
    auto lap = [&](const char* what) {
        auto t1 = std::chrono::steady_clock::now();
        printf("[Shutdown] %s took %lld ms\n", what,
               (long long)std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count());
        fflush(stdout);
        t0 = t1;
    };
    // Banked before onStop() so the log says the app closed rather than that
    // the listener pressed stop — closing mid-track is not a verdict on the
    // music, and the queries treat the two differently. Doing it here rather
    // than leaving the row open for Db::open()'s crash repair also keeps the
    // real ms_heard, which that repair has no way to recover.
    flushTrackStats(EndCause::AppExit);
    // onStop() saves the resume point and would bank the stats itself (now a
    // no-op) — it must run while albums_/seekPosMs_ are still valid, which is
    // why it stays first.
    onStop();
    lap("stop playback");
    watcher_.unwatchAll();
    if (scanThread_.joinable()) scanThread_.join();
    lap("scan thread");
    // The EQ parse writes into eqProfiles_, which is a member: it must not
    // still be running when this object is destroyed, whether or not anything
    // ever read from it.
    if (eqProfilesThread_.joinable()) eqProfilesThread_.join();
    // Join the art-decode worker before tearing down textures/renderer — it
    // never touches the Renderer, but a decode completing after this point
    // would notify a dying window.
    stopArtDecodeThread();
    lap("workers");
    // Same rule as applyAudioSettingsPanel(): close the backend by name rather
    // than leaving it to ~PlayerWindow, so teardown order is stated here.
    if (output_) {
        output_->stop();
        output_->close();
    }
    output_.reset();
    lap("audio output");
#ifdef MATRIX_HAVE_XBOOM
    speakerVol_.close();
    lap("speaker link");
#endif
    usbDriver_.close();
#ifdef MATRIX_HAVE_BLUETOOTH
    {
        // Give Bluetooth back to the sound server so the speaker is usable by
        // other apps once this one is gone. After the backend is closed, so
        // nothing is streaming when PipeWire restarts.
        std::string err;
        if (!btclaim::release(err)) printf("[Bluetooth] release failed: %s\n", err.c_str());
    }
    lap("bluetooth release");
#endif

    // Texture caches must be torn down before the Renderer that owns their
    // VkImages/descriptor sets.
    clearGridArtTexCache();
    if (trackPanelArtTex_ != kInvalidTexture) renderer_->destroy_texture(trackPanelArtTex_);
    if (transportArtTex_ != kInvalidTexture) renderer_->destroy_texture(transportArtTex_);
    if (artistImgTex_ != kInvalidTexture) renderer_->destroy_texture(artistImgTex_);
    releaseOverlayArtTexture();

    // Destroy the Vulkan swapchain/renderer while the host's native window
    // still exists — host_ (and the SurfaceProvider it owns) is torn down
    // after this returns.
    // Before the device goes: the baker owns pipelines and ~150 MB of scratch.
    glyphBaker_.destroy();
    renderer_.reset();
}

// ── Surface loss / recreation ────────────────────────────────────────────────
//
// The GPU-only half of shutdown() and of create(), split out so a platform
// whose surface is transient can run just that half. Neither desktop host
// calls either one: on Windows and Linux the window outlives everything, so
// these are dead code there by construction, not by accident.
//
// What must NOT happen here is any app-state work. The database stays open,
// the library stays loaded, playback keeps running, the scan keeps scanning —
// the listener left the app for ten seconds, they did not restart it. Only
// the pixels are gone.

void PlayerWindow::onSurfaceLost() {
    if (!renderer_) return;

    // ── The surface is going, the DEVICE is not ──────────────────────────────
    //
    // Renderer::recreate_surface() rebuilds only what the surface owns and
    // keeps the device, the render pass, every pipeline, the glyph atlas and
    // every texture already uploaded — so there is nothing to tear down here
    // and nothing to reload on the way back. Returning from the notification
    // finds its artwork already on screen.
    //
    // What this replaces: destroying the Renderer whole and building it again,
    // measured at ~370 ms on a moto g06 between the window arriving and the
    // first frame, every single time.
    //
    // The full teardown below is the FALLBACK, taken only when the new surface
    // turns out to be incompatible with the pipelines (a format or colour-space
    // change). onSurfaceRecreated() decides that, because it is the first
    // moment the new surface exists to be asked.
    surfaceOnly_ = true;
    return;
}

// The teardown for the case where the device really cannot be kept. Kept as a
// separate function precisely so the fallback path stays the code that was
// already proven, rather than a second variant of it.
void PlayerWindow::destroyRendererForSurfaceLoss() {
    if (!renderer_) return;

    // Textures first, then the Renderer that owns their VkImages — the same
    // order shutdown() states, and for the same reason.
    clearGridArtTexCache();
    if (trackPanelArtTex_ != kInvalidTexture) renderer_->destroy_texture(trackPanelArtTex_);
    if (transportArtTex_  != kInvalidTexture) renderer_->destroy_texture(transportArtTex_);
    if (artistImgTex_     != kInvalidTexture) renderer_->destroy_texture(artistImgTex_);
    trackPanelArtTex_ = transportArtTex_ = artistImgTex_ = kInvalidTexture;
    // The keys these three cache against, too. A handle set back to invalid
    // without clearing what it was a texture OF leaves each loader convinced
    // it is already showing the right thing, so nothing reloads and the art
    // never comes back.
    trackPanelArtTexAlbum_ = -1;
    transportArtTexPath_.clear();
    artistImgCachePath_.clear();
    artistImgCachePx_ = 0;
    // Same rule, same trap: releaseOverlayArtTexture() clears handle AND key.
    // overlayArtPath_ is deliberately NOT cleared — that is CPU-side state
    // (which picture the scene is showing) and it must survive, so returning
    // to the app finds the scene still open on the same cover.
    releaseOverlayArtTexture();

    glyphBaker_.destroy();
    // The baker's pipelines died with the device. GPU baking is opt-in
    // (MATRIX_GPU_GLYPHS) and measured slower anyway, so it is dropped rather
    // than re-armed: nothing is lost but an experiment, and leaving the flag
    // set would point the font at a baker that no longer has a device.
    msdfFont_.useGpuBake(false);

    renderer_.reset();
    // The atlas image is gone with it. refreshGlyphs() re-uploads on the next
    // recreate because Renderer::msdfReady() is false on a fresh Renderer —
    // the CPU-side cells in msdfFont_ are kept and re-uploaded, not re-baked.
}

bool PlayerWindow::onSurfaceRecreated() {
    // The fast path: the device is still alive and only the surface changed.
    // Everything the app had a moment ago — pipelines, atlas, album art — is
    // still on the GPU, so this is a swapchain rebuild and a relayout, not a
    // Vulkan bring-up.
    if (renderer_ && surfaceOnly_) {
        surfaceOnly_ = false;
        if (renderer_->recreate_surface()) {
            // A rotation is a resize and Android delivers one on return as a
            // matter of course, so the layout is re-derived exactly as the
            // slow path does. refreshGlyphs() is cheap when nothing new is
            // needed and the atlas image is still resident.
            recalcLayout();
            refreshGlyphs();
            markDirty();
            return true;
        }
        // Incompatible surface: fall through to the full rebuild, which is why
        // that path was kept intact.
        destroyRendererForSurfaceLoss();
    }
    if (renderer_) return true;   // never lost it; nothing to do

    try {
        renderer_ = std::make_unique<Renderer>(host_->surfaceProvider(), host_->assetReader(),
                                               /*desiredSwapchainImages=*/3);
    } catch (const std::exception& e) {
        host_->showErrorMessage("Vulkan re-initialization failed", e.what());
        return false;
    }

    // Sizes may have changed while we were away (a rotation is a resize, and
    // Android delivers one on return as a matter of course), and the type
    // roles are what the atlas is baked at — so relayout BEFORE baking.
    recalcLayout();
    refreshGlyphs();

    // Album art is reloaded lazily: getGridArtTexture() finds the cache empty
    // and queues the decodes again. clearGridArtTexCache() already bumped
    // artCacheGen_, so any decode still in flight from before is discarded
    // rather than handed to a Renderer that never asked for it.
    //
    // The transport thumbnail is the one that CANNOT be lazy. It is not loaded
    // from drawFrame(); it is loaded when the track changes, and the track may
    // well have changed several times while we were away. transportArtPath_ is
    // the CPU-side record of what should be there, kept across the surface
    // loss for exactly this line. recalcLayout() above has already sized
    // rcTransportArt_, which loadTransportArtTexture() reads.
    if (!transportArtPath_.empty()) loadTransportArtTexture(transportArtPath_);
    // And the album view's cover, for the same reason: its three callers are
    // all events (a click, a jump, a track change), none of them drawing, so
    // nothing would ever ask for it again on its own.
    if (trackPanelOpen_) loadTrackPanelArtTexture(selectedAlbumIdx_);
    // The album-view artist photo likewise: it is requested when the album view
    // OPENS, not on every draw, so nothing asks for it again on its own. The
    // request survives in artistImgRequestPath_ (CPU-side, kept across the
    // loss); re-fire it now that a surface exists to upload into. The clear on
    // album change already stopped a request that outlived its album.
    if (trackPanelOpen_ && !artistImgRequestPath_.empty() &&
        artistImgTex_ == kInvalidTexture)
        requestArtistImage(artistImgRequestPath_, artistImageTargetSize());

    markDirty();
    return true;
}

#ifdef MATRIX_UI_CAPTURE
// ── Headless UI capture (tools/ui_capture) ───────────────────────────────────
//
// Compiled only into the capture tool. Everything here drives the app through
// its ORDINARY entry points — the same press/release pair the Wayland backend
// calls, the same drawFrame() run() calls — so a capture is a photograph of the
// app, not a re-staging of it. The one thing being a member buys is access to
// the rects recalcLayout() already computed; a tool that hardcoded sidebar
// coordinates would silently photograph the wrong pixels the first time the
// sidebar moved.

namespace {
// Center of a rect, which is where a user aims.
inline void centerOf(const LayoutRect& r, int& x, int& y) {
    x = (r.left + r.right) / 2;
    y = (r.top + r.bottom) / 2;
}
}

bool PlayerWindow::captureFrame(std::vector<uint8_t>& rgba, uint32_t& w, uint32_t& h) {
    // Album art is decoded on a worker thread and delivered by
    // host_->postAppEvent(AppEvent::ArtDecoded) — which a headless Host has
    // nowhere to deliver to. So settle the frame here instead: drawing is what
    // QUEUES the decodes (getGridArtTexture() enqueues for the tiles actually
    // on screen), onArtDecoded() takes delivery and uploads the textures, and
    // the next draw finally has them. Without this loop every screenshot shows
    // the placeholder rectangles — which is to say, none of the artwork the
    // grid is built around.
    //
    // Glyphs settle here too, and explicitly. A cell the layout asks for and
    // does not have is baked by the NEXT drawFrame() (see the top of it), so
    // the loop has to keep going until the cache has stopped asking — not
    // merely until the artwork has landed. This used to rest on the single
    // trailing drawFrame() below happening to be enough, which is true only
    // when a scenario needs exactly one bake and no more.
    for (int i = 0; i < 250; i++) {
        drawFrame();
        onArtDecoded();
        if (artDecodePending_.empty() && !msdfFont_.hasMisses()) break;
        if (artDecodePending_.empty()) continue;   // glyphs only: no need to sleep
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    drawFrame();
    const bool ok = renderer_->readbackLastFrame(rgba, w, h);
    if (captureThemeArmed_) {
        applyTheme(captureRestoreTheme_.c_str());
        captureThemeArmed_ = false;
    }
    return ok;
}

bool PlayerWindow::captureGoTo(const std::string& state) {
    // Every state starts from the grid, so a capture list is order-independent
    // (a panel left open by the previous scenario would otherwise leak into
    // the next screenshot).
    auto click = [&](const LayoutRect& r) {
        int x, y; centerOf(r, x, y);
        onMouseMove(x, y);       // hover first — the real pointer always does
        // Press AND release, because the action fires on the release now (see
        // onLButtonDown). A capture that only pressed would photograph the
        // screen it started on.
        onLButtonDown(x, y);
        onLButtonUp(x, y);
    };
    // A playlist tile lives on the album grid's geometry and is only a rect
    // while it draws, so there is nothing stored to click — the same math the
    // draw and the hit-test share (see drawPlaylistGrid/playlistTileHitTest).
    auto clickPlaylistTile = [&](int i) {
        int tileStepX = gridStepX_, tileStepY = gridStepY_;
        int col = i % gridCols_, row = i / gridCols_;
        int x = rcGrid_.left + gridPadXpx_ + col * tileStepX
                + (tileStepX - gridArtSize_) / 2 + gridArtSize_ / 2;
        int y = rcGrid_.top + gridPadYpx_ + row * tileStepY - gridScrollY_
                + gridArtSize_ / 2;
        onMouseMove(x, y);
        onLButtonDown(x, y);
        onLButtonUp(x, y);
    };
    auto reset = [&] {
        activePanel_    = SettingsPanel::None;
        settingsOpen_   = false;
        panelFromSidebar_ = false;
        trackPanelOpen_ = false;
        albumWorld_     = AlbumWorld::Album;
        overlay_        = ContentOverlay::None;
        navSection_     = NavSection::Albums;
        plKind_         = PlaylistKind::None;
        searchFocused_  = false;
        searchQuery_.clear();
        searchChips_.clear();
        searchSuggest_.clear();
        searchSuggestSel_ = -1;
        rebuildGridIndices();
        recalcLayout();
    };

    reset();

    if (state == "10-grid-albums")  { click(rcNavAlbum_);  return true; }
    if (state == "11-grid-eps")     { click(rcNavEp_);     return true; }
    if (state == "12-grid-singles") { click(rcNavSingle_); return true; }
    if (state == "13-grid-compilations") { click(rcNavCompilation_); return true; }
    if (state == "14-grid-live")    { click(rcNavLive_);   return true; }
    if (state == "15-grid-remixes") { click(rcNavRemix_);  return true; }

    if (state == "16-grid-hover") {
        // The grid tile hover state — one of the few pieces of the visual
        // language that never appears in a static shot otherwise.
        click(rcNavAlbum_);
        if (gridIndices_.empty()) return false;
        drawFrame();
        onMouseMove(rcGrid_.left + (rcGrid_.right - rcGrid_.left) / 4,
                    rcGrid_.top + gridTileSize_ / 2 + gridPadYpx_);
        return true;
    }

    // The multi-script tail of the grid. Latin sorts first, so on a real
    // library every Han/Hangul/Cyrillic title lands at the BOTTOM — the first
    // screenful is all Latin, and a shot of it says nothing about the scripts
    // most likely to be broken. That is not hypothetical: the atlas silently
    // stopped baking Japanese and Korean (both fallback faces rejected for
    // exceeding 4096px of sheet) and every capture still looked correct.
    // gridTotalHeight_ is already set by reset()'s recalcLayout(), so one
    // oversized wheel notch clamps straight to the end.
    if (state == "17-grid-multiscript") {
        click(rcNavAlbum_);
        if (gridIndices_.empty()) return false;
        int cx, cy; centerOf(rcGrid_, cx, cy);
        onMouseWheel(cx, cy, -1000000);
        return true;
    }

    if (state == "20-album-view") {
        click(rcNavAlbum_);
        if (gridIndices_.empty()) return false;
        onAlbumSelected(gridIndices_[0]);
        return true;
    }

    // The same view on a non-Latin record: its TRACK TITLES are the smallest
    // type role in the app, and a glyph the atlas never baked draws as nothing
    // at all — an empty row, not a wrong-looking one. Chosen by content rather
    // than by index so it keeps working on any library, and Hangul is
    // preferred over Han because the fallback faces are baked in the order
    // Chinese -> Japanese -> Korean (see ensureFallbackGlyphs): whatever runs
    // out of atlas does so from the BACK of that list, so Korean is the first
    // script to disappear and the last to come back.
    if (state == "21-album-view-multiscript") {
        click(rcNavAlbum_);
        auto scan = [](const std::string& s, uint32_t lo, uint32_t hi) {
            for (size_t i = 0; i < s.size(); ) {
                uint32_t cp = utf8::nextCodepoint(s, i);
                if (cp >= lo && cp <= hi) return true;
            }
            return false;
        };
        // displayName, not name: name is the raw folder key, which in a
        // downloader-managed library is an opaque hash and never carries the
        // script the record is actually titled in.
        auto pick = [&](uint32_t lo, uint32_t hi) {
            for (int idx : gridIndices_) {
                const Album& a = albums_[(size_t)idx];
                if (scan(a.displayName, lo, hi) || scan(a.artist, lo, hi)) return idx;
                for (const Track& t : a.tracks)
                    if (scan(t.title, lo, hi)) return idx;
            }
            return -1;
        };
        int idx = pick(0xAC00, 0xD7AF);                     // Hangul syllables
        if (idx < 0) idx = pick(0x3040, 0x30FF);            // Kana
        if (idx < 0) idx = pick(0x1100, 0x10FFFF);          // anything past Latin/Greek/Cyrillic
        if (idx < 0) return false;
        onAlbumSelected(idx);
        return true;
    }

    if (state == "30-settings") { click(rcNavSettings_); return true; }

    if (state == "31-manage-folders") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsManage_);
        return true;
    }
    if (state == "32-audio-settings") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsAudio_);
        return true;
    }
    // The other docked actions fill the strip. Apply used to be a short
    // button at the right, so the same click — the left end of that strip —
    // committed on every other submenu and did nothing here.
    if (state == "32-audio-apply") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsAudio_);
        drawFrame();
        const auto savedBackend = db_.loadSetting("audio_backend");
        const auto savedAlsa    = db_.loadSetting("alsa_device_id");
        const auto savedUsbV    = db_.loadSetting("usb_vid");
        const auto savedUsbP    = db_.loadSetting("usb_pid");
        const auto savedJack    = db_.loadSetting("jack_port");
        const auto savedBt      = db_.loadSetting("bt_device_path");
        const int x = asBodyArea_.left + (int)metrics_.space(SP_LG) + 8;
        const int y = (asBtnApply_.top + asBtnApply_.bottom) / 2;
        onMouseMove(x, y);
        onLButtonDown(x, y);
        onLButtonUp(x, y);
        const bool closed = activePanel_ == SettingsPanel::None &&
                            x >= asBtnApply_.left && x < asBtnApply_.right;
        if (!closed)
            printf("[apply-probe] dock click %d,%d missed btn (%d,%d)-(%d,%d) panel %d\n",
                   x, y, asBtnApply_.left, asBtnApply_.top,
                   asBtnApply_.right, asBtnApply_.bottom, (int)activePanel_);
        db_.saveSetting("audio_backend", savedBackend);
        db_.saveSetting("alsa_device_id", savedAlsa);
        db_.saveSetting("usb_vid", savedUsbV);
        db_.saveSetting("usb_pid", savedUsbP);
        db_.saveSetting("jack_port", savedJack);
        db_.saveSetting("bt_device_path", savedBt);
        return closed;
    }
    if (state == "33-eq-settings") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsEq_);
        return true;
    }
    if (state == "3b-interface") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsInterface_);
        return true;
    }
    // The gray row is a frozen hover index: the move onto Return happens
    // while the panel swallows mouse moves, so nothing clears it unless
    // closeActivePanel does. No further move after the click — that would
    // hide the bug.
    if (state == "3c-settings-return") {
        click(rcNavSettings_);
        drawFrame();
        click(rcSettingsInterface_);
        if (activePanel_ != SettingsPanel::Interface) return false;
        drawFrame();
        click(isCloseRc_);
        return hoverSettingsItem_ < 0 && settingsOpen_ &&
               activePanel_ == SettingsPanel::None;
    }
    if (state == "3d-theme-paper" || state == "3e-theme-hyper") {
        const char* id = state == "3d-theme-paper" ? "paper" : "hyper";
        captureRestoreTheme_ = db_.loadSetting("ui_theme");
        const std::string savedMode = db_.loadSetting("ui_theme_mode");
        click(rcNavSettings_);
        drawFrame();
        click(rcSettingsThemes_);
        if (activePanel_ != SettingsPanel::Themes) return false;
        drawFrame();
        int idx = -1;
        for (int i = 0; i < themeCount(); i++)
            if (themeAt(i).id == id) idx = i;
        if (idx < 0 || idx >= (int)thRowRc_.size()) return false;
        // The overview shows a sample. Paper and Hyper are reached by opening
        // their part, where every theme of that part has a rect.
        thGroup_ = (int)themeDaypartOf(themeAt(idx));
        thScrollY_ = 0;
        drawFrame();
        // Hyper sits further down once the list grew past one screen. A click
        // whose centre is outside the body never lands, so scroll the row's
        // top up to the body and draw once more before aiming.
        {
            const LayoutRect& row = thRowRc_[(size_t)idx];
            if (row.bottom > thBody_.bottom - 8 || row.top < thBody_.top + 8) {
                thScrollY_ += row.top - (thBody_.top + 8);
                if (thScrollY_ < 0) thScrollY_ = 0;
                drawFrame();
            }
        }
        if (idx >= (int)thRowRc_.size()) return false;
        click(thRowRc_[(size_t)idx]);
        // A chip writes both keys. Put them back before this returns; the
        // shot still shows the click, and a miss must not leave Static saved.
        db_.saveSetting("ui_theme", captureRestoreTheme_);
        db_.saveSetting("ui_theme_mode", savedMode);
        if (std::strcmp(activeThemeId(), id) != 0) return false;
        captureThemeArmed_ = true;
        return true;
    }
    if (state == "34-eq-all-profiles") {
        // The panel opens on "My Drivers" (33 above), so this is the other
        // tab: the full 8600-profile catalogue, which is the state that shows
        // what a long list looks like in this design.
        click(rcNavSettings_); drawFrame();
        click(rcSettingsEq_);
        // The tab rects are written while the panel draws (the same
        // draw-then-hit-test pattern the album view uses), so the panel has to
        // have been on screen once before its tabs can be clicked.
        drawFrame();
        click(eqTabAll_);
        return true;
    }
    if (state == "35-folder-picker") {
        click(rcNavSettings_); drawFrame();
        click(rcSettingsAddFolder_);
        return true;
    }

    // The tile grid, then each list. Reaching a list means clicking a tile, so
    // the grid has to have been drawn once first — the same draw-then-click
    // order the EQ tabs need.
    if (state == "36-playlists") { click(rcNavPlaylists_); return true; }
    if (state == "37-playlists-heavy-rotation") {
        click(rcNavPlaylists_); drawFrame();
        clickPlaylistTile(0);
        return true;
    }
    if (state == "38-playlists-forgotten-favourites") {
        click(rcNavPlaylists_); drawFrame();
        clickPlaylistTile(1);
        return true;
    }
    if (state == "39-playlists-never-heard") {
        click(rcNavPlaylists_); drawFrame();
        clickPlaylistTile(2);
        return true;
    }
    if (state == "3a-playlists-row-hover") {
        // The hover pill is the one thing a static shot cannot show, and it is
        // exactly where a wrong fitWidth collapses the highlight to a sliver.
        click(rcNavPlaylists_); drawFrame();
        clickPlaylistTile(2);            // Never Heard — the list with rows on a fresh log
        drawFrame();
        if (plListRows_.empty()) return false;
        const auto& r = plListRows_[0];
        onMouseMove((int)(r.rect.x + r.rect.w * 0.4f), (int)(r.rect.y + r.rect.h * 0.5f));
        return true;
    }

    if (state == "40-search") {
        click(rcSearch_);
        for (char c : std::string("love")) onCharPortable((uint32_t)c);
        return true;
    }
    // Both guided-search states are reached through the REAL input path —
    // click, type, press Tab — rather than by assigning to searchChips_. A
    // capture that set the state directly could not catch the suggestion
    // ranking or the accept path breaking.
    if (state == "41-search-suggest") {
        click(rcSearch_);
        for (char c : std::string("199")) onCharPortable((uint32_t)c);
        return true;
    }
    if (state == "42-search-chips") {
        click(rcSearch_);
        for (char c : std::string("199")) onCharPortable((uint32_t)c);
        onCharPortable(0x09);                       // Tab: accept the top row
        for (char c : std::string("24")) onCharPortable((uint32_t)c);
        onCharPortable(0x09);
        return true;
    }

    // Bar B's left label, which is otherwise never drawn by a capture: nothing
    // plays in a screenshot session (RequestPlay is swallowed on purpose), so
    // currentAlbum_ stays -1 and the label renders as an em dash. Pinning the
    // pair here is what puts "ALBUM · D2 · 7" on screen, and it is the only way
    // the fit ladder is visible to a diff at all.
    //
    // A DOUBLE album on its second disc, chosen by search rather than by index
    // so it keeps working if the fixture is reordered — that is the longest
    // form the label can take, and the one that used to run out under the Prev
    // button.
    if (state == "44-transport-ordinal") {
        click(rcNavAlbum_);
        int found = -1, trk = 0;
        for (size_t a = 0; a < albums_.size() && found < 0; a++) {
            int maxDisc = 0;
            for (const Track& t : albums_[a].tracks)
                maxDisc = std::max(maxDisc, t.discNumber);
            if (maxDisc < 2) continue;
            for (size_t t = 0; t < albums_[a].tracks.size(); t++)
                if (albums_[a].tracks[t].discNumber == 2) { found = (int)a; trk = (int)t; break; }
        }
        if (found < 0) return false;
        currentAlbum_ = displayAlbum_ = found;
        currentTrack_ = displayTrack_ = trk;
        return true;
    }

    if (state == "45-eq-switcher") {
        // Reached the way a listener reaches it: by touching the box. Search
        // comes earlier in the state list and hides the box, so put it back.
        closeSearch();
        drawFrame();
        if (rail_.eqBox.right <= rail_.eqBox.left) return false;   // bit-perfect
        click(rail_.eqBox);
        return overlay_ == ContentOverlay::EqSwitcher;
    }

    if (state == "46-search-empty-closes") {
        // A self-check through the REAL input path: open search, type nothing,
        // tap the grid. Reported FAILED while an empty search survives the tap.
        closeSearch();
        click(rcSearch_);                               // opens it
        if (!searchOpen_) return false;
        click(rcGrid_);                                 // a tap anywhere else
        return !searchOpen_;
    }

    return false;
}

// See the header for why this exists and why it is generated rather than read.
// Deterministic by construction: no clock, no RNG, no filesystem — the same
// binary produces byte-identical PNGs on two runs, which is the property the
// whole before/after diff rests on.
void PlayerWindow::captureLoadFixture(int albumCount) {
    // Five scripts. The Latin ones sort first (byte order), so the three
    // non-Latin families land at the tail of the grid — where the multiscript
    // states go looking, and where a missing fallback face shows up as blank
    // rows rather than as wrong-looking ones.
    static const char* kArtists[] = {
        "Arvo Part", "Bohren & der Club of Gore", "Colleen", "Deathprod",
        "Eluvium", "Fennesz", "Grouper", "Hania Rani", "Ital Tek",
        "Jon Hopkins", "Kali Malone", "Loscil", "Max Richter", "Nils Frahm",
        "Olafur Arnalds", "Penguin Cafe", "Rival Consoles", "Stars of the Lid",
        "Tim Hecker", "William Basinski",
        "Владимир Мартынов", "Ольга Бочихина",
        "坂本龍一", "細野晴臣",
        "김목인", "정재일",
    };
    static const char* kTitles[] = {
        "Tabula Rasa",
        "A Winged Victory for the Sullen and the Long Road Home",
        "Music for Nine Post Cards",
        "The Disintegration Loops IV",
        "An Empty Bliss Beyond This World",
        "Selected Ambient Works Volume II (Expanded Edition)",
        "Ravedeath, 1972",
        "Everywhere at the End of Time — Stage Six",
        "Immunity",
        "Spaces",
        "Живые и мёртвые",
        "音楽図鑑",
        "지금, 여기",
    };
    // Every ReleaseType, so 10-grid-albums through 15-grid-remixes all draw
    // something instead of five of them reporting themselves unreachable.
    static const Album::ReleaseType kTypes[] = {
        Album::ReleaseType::Album,       Album::ReleaseType::Album,
        Album::ReleaseType::Album,       Album::ReleaseType::Ep,
        Album::ReleaseType::Single,      Album::ReleaseType::Remix,
        Album::ReleaseType::Compilation, Album::ReleaseType::Live,
    };
    static const char* kQuality[] = { "", "16-44", "24-48", "24-96", "24-192" };

    const int nArtists = (int)(sizeof(kArtists) / sizeof(*kArtists));
    const int nTitles  = (int)(sizeof(kTitles)  / sizeof(*kTitles));
    const int nTypes   = (int)(sizeof(kTypes)   / sizeof(*kTypes));
    const int nQuality = (int)(sizeof(kQuality) / sizeof(*kQuality));

    std::vector<Album> fx;
    fx.reserve((size_t)std::max(0, albumCount));
    for (int i = 0; i < albumCount; i++) {
        Album a;
        a.artist      = kArtists[i % nArtists];
        a.displayName = kTitles[(i * 7 + i / nTitles) % nTitles];
        // Distinct raw names: `name` is the join key and the dedup key, so
        // reusing one would collapse the fixture down to a handful of albums
        // and quietly shrink the grid this is meant to fill.
        a.quality     = kQuality[i % nQuality];
        a.name        = a.displayName + (a.quality.empty()
                                         ? std::string()
                                         : " (" + a.quality + ")")
                      + " #" + std::to_string(i);
        a.mode        = "album";
        a.releaseType = kTypes[i % nTypes];
        a.avgSampleRate = (i % 3 == 0) ? 96000 : 44100;

        const int nTracks = 6 + (i % 7);
        for (int t = 0; t < nTracks; t++) {
            Track tr;
            tr.title       = kTitles[(i + t * 3) % nTitles];
            tr.artist      = a.artist;
            tr.albumArtist = a.artist;
            tr.album       = a.name;
            tr.filePath    = "/fixture/" + a.name + "/" +
                             std::to_string(t + 1) + ".flac";
            tr.trackNumber = t + 1;
            // Every fifth record is a DOUBLE, because the transport label's
            // longest form only exists on one: the "D2 · " prefix appears only
            // when an album actually has a second disc, and that is the form
            // that overran the bar. A fixture without one cannot photograph
            // the case the ladder was built for.
            if (i % 5 == 0) tr.discNumber = (t < nTracks / 2) ? 1 : 2;
            tr.durationMs  = 180000 + (i * 1000 + t * 7919) % 420000;
            tr.sampleRate  = a.avgSampleRate;
            tr.channels    = 2;
            tr.bitDepth    = (i % 3 == 0) ? 24 : 16;
            tr.year        = 1994 + (i % 31);
            tr.genre       = "Ambient";
            tr.trackKey    = tr.album + "|" + tr.title;
            a.tracks.push_back(std::move(tr));
        }
        a.sortTracks();
        fx.push_back(std::move(a));
    }

    { std::lock_guard<std::mutex> lk(albumsMu_); albums_ = std::move(fx); }

    // The same settle sequence onScanDone() runs, minus the DB writes — a
    // capture must never persist its fixture over the real library.
    clearGridArtTexCache();
    refreshGlyphs();          // the CJK/Cyrillic rows need faces baked for them
    rebuildAlbumGroups();     // must precede rebuildGridIndices — it feeds it
    rebuildGridIndices();
    markSearchEmptyDirty();
    recalcLayout();
}
#endif  // MATRIX_UI_CAPTURE
