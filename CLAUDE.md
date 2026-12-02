# CLAUDE.md

Guidance for Claude Code (claude.ai/code) working in this repository.

## Goal of the app

**Play each track the most audiophile way the available hardware can.** That is
the single purpose every other decision here serves. Concretely:

- Take the most direct path to the DAC the hardware allows (USB direct first,
  then the least-processed secondary backend), and never let the OS mixer,
  resampler or volume stage touch the samples when a better path exists.
- Where the path is sample-exact, say so; where it is not, say that too and
  name the stage that alters it. The app never overclaims: if a mode cannot be
  bit-perfect it refuses (strict bit-perfect) or labels itself honestly
  (`ALTERED`, the signal-chain page) rather than quietly degrading.
- Degrade gracefully to the best the hardware offers: the ceiling differs per
  device (a USB DAC, ALSA/JACK/WASAPI, a phone over AAudio or Bluetooth), but
  the aim is always "as good as this hardware can do", never a lowest common
  denominator.
- Audio-path changes are gated by `dsp_null_test`; speed comes from removing
  overhead, never from touching the signal.

The library, GUI and analytics exist to serve listening; they must never trade
away signal integrity for convenience.

## What this project is

Matrix Player — a native C++17 music player that drives a USB DAC **directly**
via a first-party `audio_engine` library (libusbK/libusb, bypassing the OS
audio mixer entirely) and renders its GUI through a first-party Vulkan engine,
`vk_canvas`. **Windows and Linux are equal peers** — both build a real,
running GUI from this same source tree. ALSA and JACK2 are Linux's secondary
output backends (parallel to WASAPI on Windows); USB direct is primary and
bit-perfect everywhere. `android/` is a **third `Host`, not a third app**: the
phone runs this same `PlayerWindow` — same bars, same grid, same album view,
same panels — because `player_view.cc` includes no OS header and only ever
talks to the OS through `host.hh`. See its own section below.

Both engines are consumed as git submodules, each authored by "minervarr" and
developed independently — read their own `CLAUDE.md` files
(`framework/audio_engine/CLAUDE.md`, `framework/vk_canvas/CLAUDE.md`) before
touching anything inside them.

---

## Repository layout

```
matrix_player/
  core/                       — pure C++17 app logic, zero OS headers (one exception, see below)
    include/core/             — public headers: library.h, variants.h, decoder.h, db.h,
                                 stats.h, eq_manager.h, eq_profiles.h
    src/                      — library.cpp, variants.cpp, decoder.cpp, db.cpp,
                                 db_stats.cpp, eq_manager.cpp, eq_profiles.cpp
    src/variants.cpp           — album-variant grouping: one release held twice (another
                                 edition, another quality, or another remix set) becomes
                                 ONE grid tile, the rest listed in the album view. Also
                                 holds two things moved here to be testable —
                                 splitNameModifier() (out of player_view.cc: grouping and
                                 drawing must split names identically) and
                                 classifyReleaseType() (out of library.cpp), plus the
                                 multilingual edition/remix term tables classifyModifier()
                                 reads and the compilation table isCompilationAlbum()
                                 reads — a release type decided by NAME alone, because
                                 the two obvious signals (year spread, titles reused from
                                 other records) were measured on the real library and both
                                 rank ordinary albums ABOVE actual anthologies; see the
                                 comment on isCompilationAlbum() in core/variants.h.
                                 isLiveAlbum() is the sixth type and shares the REMIX
                                 machinery — everyDiscIsMajority(), the per-disc rule the
                                 Genesys II case forced — because "Edición Especial"
                                 reissues pair a studio disc with a live bonus disc and
                                 read 32-48% live when counted flat Also trackKey() — the stable identity the
                                 LISTENING LOG is recorded against, folded from
                                 albumArtist ⨯ album ⨯ title ⨯ disc ⨯ track with
                                 Edition modifiers stripped, so renaming a folder or
                                 re-ripping at a higher rate never orphans history.
                                 PURE: no OS, no Canvas, no sqlite — variants_test
                                 links it alone. Keep it that way
    include/core/facets.h      — GUIDED SEARCH's vocabulary: Chip/Suggestion/EmptyReason.
    src/facets.cpp             — ...and its whole implementation. The search box does not
                                 parse a sentence — the listener builds the query out of
                                 CHIPS accepted from suggestions computed against the REAL
                                 library, so a value that does not exist can never be
                                 typed in. Chips of the SAME kind OR together, chips of
                                 DIFFERENT kinds AND; the listener never picks the
                                 connective (sameGroup() only tells the UI which word to
                                 DRAW). Two rules carry the design: a value present
                                 nowhere is never suggested at all, and a value present
                                 but not ALONGSIDE the chips already placed IS suggested,
                                 disabled, and can name the chip that killed it — "24-bit
                                 (0)" alone cannot tell those two apart, which is the
                                 confusion the split exists to remove. albumYear() is here
                                 because Album carries no year: it is the modal non-zero
                                 Track::year, and 0 means UNKNOWN, never 1970. PURE — no
                                 sqlite, no Canvas, no OS; facets_test links this TU alone,
                                 and Android consumes the same code. Keep it that way
    include/core/streamer_db.h — read-only reader for a FOREIGN database:
    src/streamer_db.cpp          <download_dir>/.streamer/library.db, belonging to an
                                 external Qobuz-style download tool. Artist bios/photos
                                 and extra album metadata come from it, keyed by
                                 Album::name (== that DB's albums.id == the folder name).
                                 Never written, never migrated, never merged into Db's
                                 schema, and "no match" is the expected common case rather
                                 than an error — most libraries have no such folder at all.
                                 <download_dir> IS NOT ASSUMED TO BE A MUSIC ROOT, and
                                 that is the whole design: the downloader states where the
                                 file sits relative to ITS OWN tree, and where that tree
                                 sits under a music root is the listener's filing. This
                                 used to probe two fixed depths (<root>/.streamer and
                                 <root>/../.streamer) — which is a guess, and on Android it
                                 guessed wrong in the one direction it never looked: the
                                 downloader writes <external>/Music/streamer while the app
                                 is seeded with <external>/Music, so EVERY artist bio and
                                 photo was silently missing on the phone while album
                                 descriptions (a sidecar inside the album folder) kept
                                 working and made the page look merely sparse. So the
                                 depth is not assumed: streamerSearchPath() walks UP from
                                 the ALBUM's folder to one level above the music root —
                                 pure path arithmetic, no filesystem, asserted in
                                 core/tests/streamer_db_test.cc for all three real layouts
                                 — and openAt() opens an already-resolved directory with
                                 no probing of its own. PlayerWindow caches one per
                                 DOWNLOADER root (streamerDbs_, keyed by the directory
                                 holding .streamer, NOT by the music root), opened lazily
                                 on the first album view inside it. UI thread only — see
                                 the comment on streamerDbs_ before reaching it elsewhere
    include/core/stats.h       — listening-analytics vocabulary: StartCause/EndCause,
                                 the aggregate result types (Totals, TopEntry,
                                 HourBucket, DayBucket, PlayEvent, SessionStats) and
                                 the knobs the queries take (TopSort, RangePreset,
                                 StatsRange). No sqlite, no OS
    src/stats.cpp              — the PURE half of the above: Hinnant civil-date
                                 arithmetic plus rangeFor(), which turns "the last
                                 seven days" into unix seconds on LOCAL midnights.
                                 Integer math only — no <ctime>, no TZ database — so
                                 the answer is the same in every zone and can be
                                 asserted exactly. This is deliberately not in the
                                 GUI: a range boundary looks obvious, is not, and is
                                 invisible when wrong
    src/db_stats.cpp           — the play_events log and EVERY query derived from it.
                                 Split out of db.cpp, which was already carrying the
                                 library/settings/roots/EQ halves. Both define methods
                                 on the same Db over one connection; the seam is the
                                 src-private db_schema.h. The rule this file enforces:
                                 play_events is the ONLY stored truth about listening,
                                 so no derived counter is written anywhere and nothing
                                 can drift out of step with the log
    src/os/                   — the ONE platform split in core/: FolderWatcher's backend
                                 (windows_folder_watch.cpp: ReadDirectoryChangesW;
                                  linux_folder_watch.cpp: inotify) behind a PIMPL'd
                                 FolderWatcher::Impl — library.h itself has no OS types.
    tests/variants_test.cc     — assert-based, Debug-only, same convention as gui/'s two
    tests/stats_test.cc        — the listening log + its queries, over an in-memory DB.
                                 Links db.cpp + db_stats.cpp + variants.cpp + sqlite3
                                 and DELIBERATELY nothing else — no matrix_core, no
                                 ae_core, no library.cpp. The data layer must not need
                                 a decoder or a filesystem walk to answer a question
                                 about history; if this target ever needs another
                                 source, something leaked in
    tests/facets_test.cc       — guided search: what is suggested, what is suggested
                                 DISABLED, and which chip an empty result blames.
                                 Links src/facets.cpp and NOTHING else — not even
                                 variants.cpp
    tests/streamer_db_test.cc  — WHERE the foreign library.db is looked for: the
                                 three real layouts (root above the downloader
                                 library — the phone; root == it — this desktop;
                                 root below it), nearest-first ordering, and the
                                 refusal to climb when the root is not an ancestor.
                                 Pure: streamerSearchPath() opens nothing, so this
                                 needs no fixture and no downloader installed
    CMakeLists.txt             — builds matrix_core (STATIC), links ae_core + sqlite3
  gui/
    src/
      gui_main.cc              — portable entry point: env/self-test parsing, constructs
                                  PlayerWindow, calls create()/run()
      player_view.hh/.cc        — the app: layout, drawing (Canvas), hit-testing, playback
                                  orchestration, gapless coordinator. Never touches a raw
                                  HWND/HMONITOR/wl_* type directly — everything real-OS goes
                                  through host_ (a Host*) and app_view.hh — BOTH now in
                                  framework/app_shell, along with all three Host
                                  implementations. See that section below; what is left
                                  in gui/ is this application and nothing else
      os/alsa_output.cc/.hh     — Linux secondary output: thin AudioOutput adapter over
                                  audio_engine's AlsaSink (only built if ALSA was found —
                                  see MATRIX_HAVE_ALSA)
      os/jack_output.cc/.hh     — Linux secondary output: thin AudioOutput adapter over
                                  audio_engine's JackSink (MATRIX_HAVE_JACK)
      os/aaudio_output.cc/.hh   — Android's output: thin AudioOutput adapter over
                                  audio_engine's AAudioSink (MATRIX_HAVE_AAUDIO). No
                                  device list (the system owns the route) and always
                                  16-bit, so strictBitperfect on a deeper source is
                                  REFUSED rather than silently dithered
      wasapi_output.cc/.hh      — Windows secondary output (unchanged, Windows-only)
      panels/settings_panels.hh/.cc — shared row-list/button/panel-header widgets used by
                                  all four settings panels (see "Settings panels" below)
      theme.hh                  — the color palette; player_view.cc and the panels both
                                  draw from this one place
      hotkey_ids.hh             — WHICH KEY MEANS WHAT: Alt+F/J/C/U/G/H/L. Stays here
                                  because that is an application's decision — create()
                                  hands the table to host_->registerHotkey() and
                                  onHotkey() turns an id into a SnapEdge. The hosts used
                                  to hold these ids themselves
      rail_layout.hh/.cc        — where everything in BAR A goes: the seven filter
                                  initials, the search cell, Settings, the AutoEQ box.
                                  Computed once along the bar's LONG AXIS and mapped at
                                  the end, so horizontal is vertical rotated 90° CCW and
                                  there is one layout rather than two. Settings is pinned
                                  at the near end and never moves — opening search must
                                  not cost what was typed. Cells SHRINK uniformly when
                                  nine of them plus the box will not fit, which is the
                                  ordinary vertical bar (its long extent is the window's
                                  WIDTH). PURE: no Canvas, no theme, no metrics —
                                  rail_layout_test asserts every anchor in all states,
                                  including that the two orientations ARE that rotation
                                  of each other, rect by rect
      bar_a.hh/.cc              — bar A's DRAWING and HIT-TESTING, from plain values.
                                  Extracted when Android still had a UI of its own and
                                  needed the real rail; that caller is gone (the phone
                                  runs PlayerWindow now), but the split EARNED ITS KEEP
                                  and stays: it is the one part of the frame proven to
                                  draw from plain data, which is what the framework will
                                  want. It takes a Canvas and a struct and nothing
                                  else. The rule is checkable on its INCLUDES (the prose mentions
                                  player_view.cc on purpose, so a grep over the whole
                                  file would only ever match itself) and must stay empty:
                                    grep '^#include' gui/src/bar_a.* | grep -E 'player_view|host|core/db|audio_output'
                                  Anything it would need from those is APP STATE and
                                  belongs in the caller, arriving as a value. BarAItem is
                                  deliberately NOT PlayerWindow's integer kSidebar*Hit
                                  vocabulary, whose low end IS AlbumTypeFilter — an enum
                                  frozen by the albums table and meaningless to a layer
                                  that draws letters; PlayerWindow translates at its own
                                  edge (sidebarHitToPick/pickToSidebarHit). drawSearchField
                                  lives here too, because bar A's search and the EQ panel's
                                  must not drift apart. The extraction was verified by
                                  byte-comparing all 20 ui_capture states in BOTH
                                  orientations against the previous build: identical
      ui_fonts.hh               — the ONE place the UI face paths and the atlas cache
                                  name live. PlayerWindow and ArtWindow share that cache,
                                  so both must agree on it; they used to keep duplicate
                                  literals (three copies, counting ArtWindow's Windows
                                  branch). The cache name embeds the icon-set fingerprint
                                  so redrawn icons can't be served from a stale bake
      ui_icons.hh/.cc           — UI icons as MTSDF atlas glyphs: codepoint table +
                                  placement math. PURE (no Canvas/Vulkan) so
                                  ui_icons_test.cc links it directly — keep it that way
      ui_icons_draw.cc          — the Canvas-dependent half (drawUiIconGlyph), split off
                                  purely to keep the above testable
      ui_icons.gen.h            — GENERATED by tools/icon_font/build_icon_font.py
      hotkey_ids.hh, art_view.hh/.cc, audio_output.h, log_util.h
    CMakeLists.txt              — builds the matrix_player executable, per-platform source/lib lists
  framework/
    app_shell/                  — git submodule (github.com/minervarr/App_shell).
                                  The application shell: the Host/AppView seam
                                  and all THREE of its implementations (Win32,
                                  Wayland, Android), plus app_paths, ui_metrics,
                                  ui_orientation, layout_rect and color. Lifted out of
                                  gui/ so a second app can LINK the desktop+Android
                                  plumbing instead of copying it — vk_canvas makes the
                                  DRAWING portable, this makes the PROGRAM portable.
                                  Read its own CLAUDE.md first. Targets: app_shell
                                  (portable, links nothing) plus exactly one of
                                  app_shell_win32 / app_shell_wayland /
                                  app_shell_android. First-party, same as
                                  `audio_engine` and `vk_canvas` — a second app adds
                                  it the same way: `git submodule add` the repo, then
                                  `add_subdirectory()` it. Committed and pushed with
                                  its OWN `git_wrapper`, from inside the submodule,
                                  before the parent repo's own push — see its CLAUDE.md
    archive_engine/             — git submodule (github.com/minervarr/archive_engine).
                                  Only arc_fs is built here: the STORAGE vocabulary.
                                  arc::fs::Layout separates the listener's files
                                  (home/config/data) from the machine's
                                  (state/cache) — on Android the first group is
                                  shared storage, a FUSE mount since Android 11
                                  where every metadata operation is a round trip
                                  through a userspace daemon, and the second is
                                  the app's private directory, real ext4. The
                                  database belongs in the second, and the split
                                  is in the TYPE so it cannot be got wrong per
                                  caller. arc::fs::walk() is the scan's
                                  enumeration and CANNOT THROW (see the scanner
                                  note below); arc::fs::MediaIndex is the seam
                                  Android's MediaStore installs itself into, and
                                  ancestorsUpTo() is streamerSearchPath()'s walk,
                                  moved out because it is not about music. Its
                                  other three modules (net/tag/archive) are for
                                  the downloader stack and are FORCE'd OFF in
                                  both this repo's root CMakeLists.txt and
                                  android/CMakeLists.txt — arc_archive in
                                  particular downloads libarchive at configure
                                  time. Read its own CLAUDE.md. NOTE the target
                                  prefix: this library was ae_* until it collided
                                  with audio_engine below, which is why it is arc_*
    audio_engine/               — git submodule (github.com/minervarr/audio_engine).
                                  core/ (pure C++) + backends/{usb,alsa,jack,wasapi,flac,mp3,dsd}/
                                  + api/ (C ABI, not used by this app — we link the C++ targets
                                  ae_core/ae_usb/ae_alsa/ae_jack directly)
    vk_canvas/                  — git submodule (github.com/minervarr/Vk_Canvas_Lb_LAW).
                                  core/ (Renderer, Canvas, MSDF text, platform.hh seam) +
                                  platform/windows/ (Win32SurfaceProvider) +
                                  platform/linux/ (WaylandDisplay/WaylandWindow — real, not a stub)
  third_party/
    dr_wav.h                    — single-header WAV decoder (mackron/dr_libs), vendored
    dr_flac.h                   — no longer used by the player (decoding moved to
                                  audio_engine's libFLAC); still included by
                                  tools/ab_test.cpp, which is Windows-only and opt-in
    sqlite3.c/.h                — SQLite amalgamation, vendored
    soxr/                       — git submodule (resampler)
    libjpeg-turbo/              — git submodule (JPEG art decode, built via ExternalProject_Add)
  assets/fonts/                 — New Computer Modern (UI face; see gui/src/ui_fonts.hh, the ONE
                                  place font paths + the atlas cache name live) + multi-script
                                  fallback faces (CJK/Hangul). Greek/Cyrillic come from NewCM
                                  itself, so base and fallback text are one design
    icons/matrix-icons.otf      — the UI icon glyphs, generated (see tools/icon_font/)
  android/                      — the Android BUILD (see its own section below): Gradle +
                                  NDK, its own CMakeLists.txt reaching UP into core/,
                                  gui/ and framework/. src/ holds exactly ONE file now —
                                  main.cc, which constructs the desktop PlayerWindow,
                                  hands it an AndroidHost and runs it. AndroidHost and
                                  its JNI substrate (permissions, safe area, launch
                                  intent, app paths) moved to framework/app_shell/os/,
                                  none of it being about music. AndroidPlayerView, the
                                  flat-track-list lookalike this all used to be, is
                                  deleted
  packaging/
    arch/                        — PKGBUILD + .desktop + icon (Arch package)
    windows/matrix-player.iss    — Inno Setup installer script (built by
                                  scripts/windows/package.ps1)
  scripts/
    linux/build.sh               — cmake+ninja -> build/linux/ (see flags below)
    windows/build.ps1            — MSYS2/Clang -> cmake+ninja -> build/windows/ or build/windows_debug/
    windows/package.ps1          — Release build + Inno Setup -> the Windows installer
  docs/
    UI_DESIGN_SYSTEM.md          — the GUI's visual language (colors, type, layout rules) —
                                  single source of truth alongside theme.hh
    ref_eq_pipeline.md           — Reference EQ signal chain (biquad → resample → dither/quantize)
    superpowers/specs/*.md       — the design doc PER FEATURE, dated, written before the
                                  code. Read the matching one before reopening a decision:
                                  the release-type/quality colors, the two UI typography
                                  passes, the raster glyph cache, the Android port, the
                                  audio startup notice, fixture-gen, the Windows installer.
                                  2026-08-08-android-native-port-design.md is SUPERSEDED
                                  IN PART by 2026-08-14-android-runs-the-real-app.md and
                                  says so at the top — it is kept unedited because a spec
                                  with its history rewritten can no longer explain how the
                                  project got here
  tools/
    ab_test.cpp                  — Windows-only A/B EQ listening-test tool (matrix_ab_test),
                                  opt-in via -DMATRIX_BUILD_AB_TEST=ON — not built by default
    icon_font/                   — UI icon pipeline: Inkscape SVGs (icons/*.svg) ->
                                  build_icon_font.py -> assets/fonts/icons/matrix-icons.otf
                                  + gui/src/ui_icons.gen.h. Both outputs are COMMITTED, so
                                  the C++ build never needs Python. See its README.md —
                                  Path>Union is mandatory (MSDFGEN_USE_SKIA=OFF, no
                                  overlap resolver), and each icon's design box is sized
                                  to where it's drawn (denser is NOT better — over-baking
                                  causes minification smear)
    fixture_gen.cpp              — writes a small SYNTHETIC library (real sine-tone WAVs
                                  in a real folder layout) so every release-type view and
                                  the variant grouping can be exercised without a music
                                  collection. Debug-only, both platforms, built by
                                  core/CMakeLists.txt as matrix_fixture_gen — it links
                                  variants.cpp alone and self-verifies each album it
                                  writes against the REAL classifyReleaseType(), so the
                                  fixtures cannot drift from the classifier they exercise
    ui_capture/                  — headless screenshotter: injects its own Host into the
                                  REAL PlayerWindow (see create()'s injectedHost) and
                                  reaches a named UI state by SYNTHESIZING the clicks on
                                  the rects recalcLayout() itself computed, so captures
                                  follow the layout instead of drifting behind it.
                                  DETERMINISTIC GIVEN THE SAME BUILD *AND THE SAME
                                  HARDWARE*: 32-audio-settings enumerates real ALSA
                                  and USB devices, so plugging a DAC in between two
                                  runs changes that PNG and nothing else. A lone diff
                                  on that state is the machine talking, not the code —
                                  check it before hunting a regression
    icon_preview/                — Debug+Linux-only standalone window drawing ONLY the
                                  icons, at a size ladder + the app's real sizes. Run
                                  ./build/linux_debug/gui/icon_preview to judge icon
                                  sharpness without launching the player
  manifest.json                 — name/version/platforms/audio backends, machine-readable
  CMakeLists.txt                 — root: third-party targets (sqlite3/soxr/libjpeg-turbo/shaders),
                                  add_subdirectory(framework/...), add_subdirectory(core), add_subdirectory(gui)
  git_wrapper[.exe]              — mandatory commit tool, see USAGE_gitWrapper.md
```

**The `core/` rule**: zero OS headers, checked by `grep -rn "windows.h" core/` returning
nothing except inside `#ifdef _WIN32` blocks. The one intentional platform split is
`FolderWatcher`: its public interface (`core/include/core/library.h`) holds only an
opaque `std::unique_ptr<Impl>`; the real HANDLE/inotify-fd state lives in
`core/src/os/{windows,linux}_folder_watch.cpp`, picked by CMake's
`$<IF:$<PLATFORM_ID:Windows>,...>` generator expression.

---

## Build

**Linux** (this machine): needs cmake ≥ 3.22, ninja, GCC/Clang with C++17, ALSA
headers, jack2 dev headers (**never** pipewire-jack — verify with `ldd` + `pacman -Qo`
after building), wayland-client/wayland-cursor/xkbcommon dev headers, a Vulkan
loader + headers, and the Slang shader compiler (`slangc`).

```bash
scripts/linux/build.sh                 # interactive: prompts for microarch, then Release/Debug
scripts/linux/build.sh --release       # non-interactive Release -> build/linux/
scripts/linux/build.sh --debug         # non-interactive Debug -> build/linux_debug/
                                        #   (also builds audio_engine's smoke-test tools + matrix_ab_test)
scripts/linux/build.sh --clean         # wipe the target build dir first (combine with a mode flag)
scripts/linux/build.sh --share         # Release: universal + v3 + v4 + znver4 variants,
                                        #   packaged as tarballs under dist/linux/
```

Any non-interactive invocation (mode flag passed, or stdin not a TTY — e.g. CI)
defaults to Release/Universal. Extra args after the flags above pass straight
through to `cmake` (e.g. `-DMATRIX_ARCH_LEVEL=v4`, `-DMATRIX_BUILD_AB_TEST=ON`).

`vk_canvas`'s `VceShaders.cmake` has a hardcoded **Windows** SDK path as its fallback
(that cmake file belongs to the vk_canvas submodule — never patched in place). Both
top-level projects therefore call `cmake/MatrixSlangc.cmake` first, which resolves
`slangc` from (in order) `-DVCE_SLANGC`, `$SLANGC`, `PATH`, `$VULKAN_SDK`, the two Arch
prefixes (`/opt/shader-slang{,-bin}/bin`) and any installed Windows SDK. A plain
`cmake -S . -B build` works without `VULKAN_SDK`; pass
`-DVCE_SLANGC=/path/to/slangc` only if the compiler lives somewhere unusual.

Output: `build/linux/gui/matrix_player` (plus `matrix_player.log` and `eq_profiles.json`/
`fonts/`/`assets/` copied next to it by the build's POST_BUILD steps).

**Windows**: [MSYS2](https://www.msys2.org/) (UCRT64 environment) — Clang, not MSVC,
invoked directly (`clang.exe`/`clang++.exe` targeting `x86_64-w64-windows-gnu`, **not**
`clang-cl`; no Visual Studio involved at all). From an MSYS2 UCRT64 shell:

```bash
pacman -S mingw-w64-ucrt-x86_64-clang mingw-w64-ucrt-x86_64-cmake \
          mingw-w64-ucrt-x86_64-ninja mingw-w64-ucrt-x86_64-libc++ \
          mingw-w64-ucrt-x86_64-llvm mingw-w64-ucrt-x86_64-lld
```

`llvm` (for `llvm-ar`/`llvm-ranlib`) and `lld` are both required, not optional: Release
enables LTO (`-flto=thin` under Clang), and MSYS2's default GNU `ar`/`ranlib`/`ld` can't
archive or link the resulting LLVM-bitcode objects — confirmed by an actual failed
Release build (`CMAKE_CXX_COMPILER_AR-NOTFOUND`, then a `LLVMgold.dll` plugin-load
failure) before both packages were installed. Also needs the [Vulkan
SDK](https://vulkan.lunarg.com/) (`VULKAN_SDK` env var set — the installer does this)
and the **Microsoft Visual C++ Redistributable** (`winget install --id
Microsoft.VCRedist.2015+.x64 -e`) — the latter is a free runtime, not a build tool: the
Vulkan SDK's `slangc.exe` shader compiler is itself an MSVC-built binary and won't run
without it, regardless of what compiles the app itself. libusbK driver bound to the
target USB DAC via Zadig, same as always.

```bat
scripts\windows\build.ps1            :: no mode flag, interactive console -> asks microarch, then build type
scripts\windows\build.ps1 -Release   :: Release -> build\windows\ (skips both prompts)
scripts\windows\build.ps1 -Debug     :: Debug -> build\windows_debug\ (smoke-test tools + matrix_ab_test)
scripts\windows\build.ps1 -Clean     :: wipe the target build dir first
scripts\windows\build.ps1 -Native    :: -march=native, tuned to this exact CPU
scripts\windows\build.ps1 -V3        :: or -V4, x86-64 psABI microarch level
scripts\windows\build.ps1 -Custom znver4   :: any -march value CMake can validate
scripts\windows\build.ps1 -Msys2Root D:\msys64   :: only if MSYS2 isn't at the default C:\msys64
```

Bare `build.ps1` on an interactive console mirrors `scripts/linux/build.sh`'s two-question
prompt (microarch target, then build type) instead of defaulting silently — pass any mode
flag above (or run from a non-interactive caller, like `package.ps1`, which always passes
`-Release`) to skip straight to the build.

Output: `build\windows\gui\matrix_player.exe` (Release) or `build\windows_debug\gui\matrix_player.exe` (Debug),
plus three sibling DLLs (`libc++.dll`, `libgcc_s_seh-1.dll`, `libwinpthread-1.dll`) —
everything else the app itself needs (libgcc, libstdc++, winpthread, its own code)
links in fully static (`-static -static-libgcc -static-libstdc++`, confirmed by an
isolated `std::thread`/`mutex`/`condition_variable` smoke test to actually eliminate
those DLLs — see root `CMakeLists.txt`'s Windows/Clang block). The three DLLs survive
only because a vendored libFLAC CMake rule (`-Wl,-Bstatic ... -Wl,-Bdynamic -lm`,
untouched — see `framework/audio_engine/CLAUDE.md` on keeping libFLAC pristine) resets
the linker's static/dynamic mode without restoring it, so Clang's own auto-appended
C++ runtime resolves dynamically; shipping the three DLLs (`gui/CMakeLists.txt`'s
POST_BUILD step, resolved from wherever `clang++.exe` itself lives — not hardcoded)
was the pragmatic call over more invasive linker-ordering surgery for one DLL chain.
No MSYS2 install is needed on an end-user machine either way — only these three files
next to the exe, `vulkan-1.dll` (GPU-driver-provided), and the OS's own
`api-ms-win-crt-*.dll`/`KERNEL32.dll`.

`core/src/decoder.cpp`'s `openBinary()` uses `_wsopen_s`/`_SH_DENYNO` (needs
`<share.h>`, easy to miss since it's not needed for the sibling `<io.h>`/`<sys/stat.h>`
calls in the same block) and `gui/src/color.hh` `#undef`s `RGB`/`GetRValue`/
`GetGValue`/`GetBValue` before declaring its own portable versions of the same names —
`<windows.h>`'s `wingdi.h` macros of those names, if already in scope from an earlier
include in the same translation unit, collide by text substitution, not just shadow.
Both were latent bugs nobody had hit before this toolchain existed to compile them.

**Both platforms**: submodules first if empty —
`git submodule update --init --recursive`.

**And then, once**, or the player silently cannot decode MP3:

```bash
cd framework/audio_engine && python3 initialize_files.py
```

libmpg123 has no official Git repository (upstream is SVN + release tarballs),
so audio_engine downloads the pinned tarball instead of vendoring it. Without
that step `ae_mp3` is never defined, `core/CMakeLists.txt` degrades
`MATRIX_HAVE_MP3` to off, and **every** platform builds a player that opens no
MP3 at all. It is a `message(WARNING)` in a wall of configure output —
`third_party/mpg123 not fetched` followed by `will not decode MP3` — which is
exactly how it went unnoticed until an MP3 misnamed `.flac` surfaced it on a
phone. The generated `config.h` for both linux and android IS committed; only
the sources are fetched.

**Tests**: there is no ctest/gtest framework. The assert-based
pure-logic test executables are built **Debug-only** (see the bottom of
`gui/CMakeLists.txt` and of `core/CMakeLists.txt`) and run directly. Convention
matches `framework/vk_canvas/core/tests/*.cc`: plain `assert()`, `#undef NDEBUG`
in the test source so asserts survive an optimized build, no framework or
linkage against the engine.

```bash
scripts/linux/build.sh --debug
./build/linux_debug/app_shell_build/ui_metrics_test     # type scale + spacing/stroke
./build/linux_debug/gui/ui_icons_test      # icon codepoints + placement math
./build/linux_debug/gui/ui_text_test       # ordinal suffixes (the teens: 11th, not 11st)
./build/linux_debug/app_shell_build/ui_orientation_test # Horizontal/Vertical from shape
./build/linux_debug/app_shell_build/touch_hover_test    # finger highlight: follow, drop, stay dropped
./build/linux_debug/gui/rail_layout_test   # bar A's anchors, and the 90-degree rotation
./build/linux_debug/core/variants_test     # album-variant grouping, edition terms, trackKey()
./build/linux_debug/core/stats_test        # listening log, aggregate queries, schema migration
./build/linux_debug/core/facets_test       # guided search: suggestions, counts, empty reasons
./build/linux_debug/core/credits_test      # who a release names: composer, label, the rest
./build/linux_debug/core/streamer_db_test  # where the foreign .streamer/library.db is looked for
./build/linux_debug/core/scan_source_test  # the media index and the walk must agree
./build/linux_debug/gui/scroll_test        # scroll direction + discrete steps, one rule for every surface
./build/linux_debug/gui/grid_layout_test   # the grid's shape (whole rows) and its row-snapped scroll
./build/linux_debug/gui/terminus_glyph_test # the baked Terminus glyph, and its pixel runs
```

**Terminus is a BITMAP face, baked into a committed header.** Settings
panels are drawn from it (see the Settings-chrome paragraph). It cannot go
through the text engine — `RasterFont` bakes from outlines and `FontStyle`'s
four slots are all taken — so `tools/terminus/bake_glyphs.py` turns the glyphs
the UI needs into `gui/src/terminus_glyphs.gen.h`, one bit per pixel, and
`terminus_glyph.cc` draws them as run-length rectangles at an INTEGER scale
(a fractional one resamples a 1-bit face into grey, which is the whole thing
it must not be).
The header is committed, so a normal C++ build never needs Python; add a
character to `GLYPHS`, rerun, and commit both. Terminus is SIL OFL 1.1 —
`tools/terminus/LICENSE`.

`scan_source_test` is the one that would otherwise need a phone. The scan takes
its file list either from the platform's media catalogue (Android's MediaStore)
or from a directory walk, and the whole design rests on those being
interchangeable — the walk is what the index falls back to whenever it has
nothing useful to say. `arc::fs::MediaIndex` takes its backend as an INSTALLED
POINTER rather than a compile-time `#ifdef` precisely so a fake one can be
installed here and the Android path exercised on the desktop, over real WAV
files. Do not turn that seam into an `#ifdef`; the test dies with it.

Keep them pure. `ui_icons.cc` is deliberately split from `ui_icons_draw.cc`
precisely so the test links the real placement code without dragging in
Canvas/Vulkan — don't collapse them back together.

The audio_engine submodule adds two more, same convention, same Debug-only
gating:

```bash
./build/linux_debug/framework/audio_engine/dsp_null_test   # DSP bit-exactness gate
./build/linux_debug/framework/audio_engine/dsp_bench       # ns/sample for the same paths
```

**`dsp_null_test` is the gate for any change to the audio path.** It holds
frozen copies of the EQ, the USB wire packing, and the dither/quantize stage as
they stood before optimization, and asserts the live code still produces
identical output. If it fails, the audio changed — that is the whole point.
Speed on this path comes from removing overhead, never from touching the
signal; see rule 9 in `framework/audio_engine/CLAUDE.md`.

**`-ffp-contract=off` is why `MATRIX_ARCH_LEVEL` is safe** (root
`CMakeLists.txt`, next to `-fno-math-errno`). GCC defaults to
`-ffp-contract=fast`, which fuses `a*b + c` into a single FMA wherever the ISA
has one. At the generic baseline there is no FMA to fuse into; at v3/v4/native/
znver4 there is, and the EQ's biquad accumulator then carries a wider
intermediate than the frozen oracle. Measured, not assumed: `-march=native`
with contraction at the default **fails** `dsp_null_test` test [2] at
`dsp_null_test.cpp:481`; with the flag it passes all 15681922 checks. This was
found while packaging, and it means every `--share` v3/v4/znver4 tarball built
before this flag existed shipped an EQ that did not match the reference. The
flag is global rather than scoped to the `ae_*` targets on purpose — the DSP
primitives are headers, so they compile into consumers like `player_view.cc`
too, and a per-target flag would miss exactly the copies that matter.

Hardware smoke tests, when a DAC is plugged in:

```bash
MATRIX_ISO_TEST=1 ./build/linux/gui/matrix_player   # 20 s 440 Hz through the iso path
```

then check `matrix_player.log` for `underrun` / `Transfer status` lines — a
clean run logs neither.

Everything else is manual. `tools/ab_test.cpp` (`matrix_ab_test`, Windows-only,
opt-in via `-DMATRIX_BUILD_AB_TEST=ON` or the Debug build presets above) is an
A/B listening-comparison tool for EQ changes, not an automated check. Validate
audio/DSP changes by building and listening; validate GUI changes by building
and running `matrix_player`, then exercising the affected panel directly.

---

## The library scan (`core/src/library.cpp`)

Five things here are load-bearing and easy to undo by accident.

1. **`scanLibraryIncremental()` returns the WHOLE library, not the part it
   re-parsed.** It used to return only the changed albums, which is a partial
   view and unusable on its own — so `startBackgroundScan()` had no choice but
   to run a full `scanLibraryParallel()` straight after and discard the result.
   Every launch walked each root twice and re-opened every file. The counter it
   printed was the lie: on 2318 files with nothing changed it reported *2318
   skipped* and parsed 2318. An unchanged file now contributes the `Track` the
   database already holds, because metadata in a file nobody touched cannot have
   changed either. An empty cache therefore IS the full parallel scan;
   `scanLibraryParallel()` is only for a deliberate rebuild.

2. **The stat is taken ONCE, by the walk, and passed to the parsers.** They used
   to stat each file again to fill `fileSize`/`fileMtime`. Beyond the wasted
   syscall, the two answers had to agree exactly — a walk-derived mtime compared
   against a parser-derived one would never match, and the whole library would
   re-parse on every launch, looking exactly like the cache simply not working.

3. **`Track::fileMtime` is an opaque token, and its DOMAIN depends on the
   source.** The walk fills it with `std::filesystem` ticks; the media index
   fills it with unix seconds. They are not interchangeable, and that is safe
   only because a device uses one source or the other. A device that has the
   index and then loses it (a revoked storage grant) mismatches every token and
   re-parses once — one slow scan, then stable, which is the right trade. Do not
   "fix" this by converting between them; there is no portable conversion in
   C++17 and the comparison never crosses devices.

4. **The enumeration goes through `arc::fs::walk()`, which cannot throw.** The
   `std::filesystem` iterator it replaced throws on an unreadable directory —
   from the constructor and from `operator++` — and the caller is a detached
   scan thread with no `try`/`catch` above it. A permission change or a card
   pulled mid-scan took the process down. It also reports, rather than silently
   swallowing, directories it could not read: a scan that quietly skipped part
   of the library gets blamed on the library.

5. **The media index has THREE outcomes, not two, and they are different
   values.** An error means the query was refused (usually: no storage grant
   yet). An empty success means the index knows nothing under this root (a
   `.nomedia` folder, files copied over MTP moments ago). Both fall back to the
   walk — but collapsing them, or collapsing either into "no music", is how a
   working library renders as an empty screen. The walk is the floor the whole
   design rests on; an unindexed folder must be slower, never invisible.

See `docs/superpowers/specs/2026-09-04-storage-framework-design.md` for the
measurements and for why FUSE, not SAF, is what costs on Android.

## Listening analytics (`core/src/db_stats.cpp`, `core/include/core/stats.h`)

`play_events` is the **only stored truth** about listening — one row per
listen, opened when a track reaches the transport and closed when it leaves.
Nothing writes a derived counter anywhere, so no aggregate can drift out of
step with the log. Play counts, rankings and histograms are all computed on
demand from it.

These things are load-bearing and easy to undo by accident:

1. **Keyed on `trackKey()`, never on `file_path`.** A path is rewritten
   whenever a folder is renamed, and history keyed on it orphans silently and
   unrecoverably. `file_path` rides along as *provenance* — which copy of the
   track actually played — but it is not the identity.
2. **`utc_offset_min` is stored per event, not derived at query time.** "What
   hour do you listen at" is a question about local clocks; deriving it later
   smears every answer across a daylight-saving change or a move between
   timezones. `stats_test` pins this with two events at one UTC instant and
   two offsets.
3. **`start_cause` cannot be recovered after the fact.** A track the listener
   *chose* says far more about taste than one that merely played next, which
   is why it is recorded rather than inferred — and why `onNext()`'s seamless
   path has to bank its own outgoing event before handing off to the gapless
   coordinator (otherwise a listener's skip logs as an ordinary advance).
4. **Every join to `tracks` goes through `TRACK_REP`, never straight on
   `track_key`.** Because `trackKey()` merges editions and qualities on
   purpose, `tracks` holds several rows per key — so a plain
   `JOIN tracks ON track_key` fans out and counts one listen once per copy on
   disk. This is not hypothetical: on the test library it read 52 plays where
   the log held 43, and 27 of 518 track rows shared a key with another. The
   regression case in `stats_test` puts three copies of one track behind one
   key and asserts no ranking totals more than the log holds.
5. **A calendar day is grouped by its LOCAL DATE (`LOCAL_DAY`), never by the
   UTC instant of local midnight.** That instant *moves with the offset*, so
   grouping on it splits one calendar day into two rows whenever the offset
   changes inside it — a daylight-saving Sunday, or a day spent flying — and
   makes `Totals::activeDays` count that day twice. `DayBucket::dayLocal` is
   therefore a **local** second, already shifted, always a multiple of 86400:
   convert it with `statsCivilFromLocalDay()`, never with `localtime()`, which
   would shift it a second time. `stats_test` pins both directions — one
   calendar day stays one bucket across two offsets, and two genuinely
   different local dates still split.
6. **An album's identity is title AND artist.** `topAlbums()` groups on both.
   Two artists can each have a record called "Live", and grouping on the title
   alone merged them into one row whose artist column then read as whichever
   `MAX()` happened to pick — a wrong count under a misleading name. Same class
   of mistake as the fan-out above, in the other direction. `TopEntry::key`
   carries the pair joined by U+001F; `label`/`subLabel` carry the halves.
7. **Calendar arithmetic lives in `core/src/stats.cpp`, and is pure.** Integer
   math (Hinnant's civil algorithms), no `<ctime>`, no TZ database consulted
   behind its back — which is the only reason `rangeFor()`'s "last seven days"
   can be asserted to land on an exact local midnight. Range presets belong
   there and not in the GUI, where nothing can test them.

## The AutoEQ catalogue (`eq_profiles.json`, `tools/eq_index/`)

8850 profiles over **6033 headphone models**, generated from an AutoEq checkout
by `tools/eq_index/build_eq_index.py` — which lives here now precisely because
a 5 MB shipped asset whose generator was in a different project is an asset
nobody can reproduce or check.

**A model has several measurements and the app shows one, the same one
autoeq.app shows.** AutoEq ranks its sources by measured unit-to-unit standard
deviation in a 50-entry list, `ResultPath.priorities`
(`dbtools/update_result_indexes.py`), with oratory1990 first in all three form
factors; its website emits its JSON in that order and its dropdown keeps the
first of each repeated label. We read that list **out of the AutoEq checkout**
rather than copying it, stamp each profile with its `rank`, and emit the file
sorted `(name, rank)`. So the first row of a name IS the recommended
measurement, `eqRefilter()`'s Best-only view is a take-first-of-run, and
nothing sorts 8850 entries at startup. Verified against AutoEq's own
`results/README.md`: **6032 of 6032 models agree.**

Three things here are load-bearing:

1. **Nothing is hidden from the DATA, only from the default view.** `Best only`
   toggles to `Every source`, which is what the website's `all` button does —
   "which measurement" is a real question for someone who owns a rig or
   disagrees with a target. In that view the row label gains `· <source>` and
   the rig, because otherwise it is unreadable: 3036 rows of the old catalogue
   shared an identical on-screen label with another row.
2. **The rig is part of the directory name and must be split out of it.** AutoEq
   stores `results/<source>/<rig> <form>/<model>/` — `711 in-ear`,
   `HMS II.3 over-ear`. The previous generator looked for a path component that
   was exactly a form, so 2827 profiles (33%) shipped with **no form at all**,
   and two rigs of one form collided onto one key where whichever sorted first
   won — AutoEq's accuracy ranking silently replaced by alphabetical order.
   `split_form_rig()` does what AutoEq's own `ResultPath.__init__` does.
3. **`(name, source, form)` is a PERSISTED key** — `eq_assignments` and
   `eq_headphones` store it — so restoring those missing forms changed it for
   every crinacle/Rtings/HypetheSonics row. `findByKey` therefore falls back to
   `(name, source)`, which recovers a listener's saved profile instead of
   dropping it, and makes the next catalogue update non-breaking. Do not remove
   that fallback.

## Driver AutoEQ profiles (`eq_headphones`)

`eq_assignments` is keyed by **device** — VID:PID, `"alsa"`, `"jack"`. That was
never the real relationship: a DAC has no frequency response, the DRIVERS do, and
several pairs take turns on one output. So the two tables split the job:

- **`eq_assignments`** — which pair is on *this output* right now. Read by
  `applyDeviceEq()` on every track start; unchanged in shape.
- **`eq_headphones`** — the listener's inventory, global across outputs. What
  the sidebar quick-switcher lists. (Table and method names still say
  *headphone*; the UI says **DRIVER'S AUTOEQ**, because the list serves IEMs and
  speakers too and "drivers" alone would read as an output driver here. Renaming
  the schema would be a migration bought for nothing.)

Five things here are load-bearing:

1. **A row is earned, not selected.** `selectEqProfile()` applies a profile
   immediately, but `creditEqHeadphone()` only runs after `kEqCreditMs` (60 s)
   of audio that actually reached the DAC. This exists because the list is
   worthless once a stray click can occupy a row permanently. The gate rides on
   `statsMsHeard_`, which the listening log already accrues every 250 ms — there
   is no second timer, and adding one would be the wrong fix.
2. **`eqCreditBaselineMs_` is not optional.** `statsMsHeard_` counts the
   *track*, so swapping profiles three minutes in would credit the new pair
   instantly without a baseline taken at selection time.
3. **`creditEqHeadphone()` is two statements, never `INSERT OR REPLACE`.**
   Replacing the row would wipe `pinned` and `use_count`, silently unpinning a
   pair every time it played — and the prune would then be free to evict it.
4. **`clearEqProfile()` deletes the `"global"` assignment as well as the active
   device's.** It is the sidebar's `No AutoEQ` row and the EQ panel's `Clear`
   button, one implementation. `applyDeviceEq()` runs at EVERY track start and
   falls back to a `"global"` row when the device key has none, so clearing only
   the device key lets such a row put the profile back on the next song — "off"
   that un-sticks by itself. Nothing has ever *written* `"global"`
   (`saveEqAssignment` has one call site and it always passes
   `getActiveDeviceKey()`), so any such row is legacy.
5. **The switcher is a full-page SCENE, and bar A only carries its handle.**
   The box shows one thing — the active profile's NAME (`No AutoEQ` when there
   is none) — and touching it opens `ContentOverlay::EqSwitcher`
   (`drawEqSwitcher`), which replaces the content area with full-width rows:
   `No EQ`, the profile on trial, the saved pairs in their stored order, then
   `All profiles…` into the EQ panel. A pick applies and closes, touching the
   box again closes it, and so does Escape or any bar A navigation. It replaced
   a list that unfurled ALONG bar A, where every profile got a segment the size
   of a filter letter and a name drew as `S...` — sideways, in the horizontal
   layout. The discreet `×` that used to mean *no profile* is gone with it:
   `No EQ` is a row in the scene now, where it can say so in words. Order is
   still pinned → most-used → most-recent (`loadEqHeadphones`).
6. **Bar A navigation closes whatever scene is open.** The `closeOverlay()` at
   the top of the Playlists, Settings and filter branches is not tidiness: a
   filter tap under an open scene changed the grid while the scene stayed drawn
   over it, so the change was real and invisible. It is a no-op when nothing is
   open.

The prune keeps 12 unpinned rows; pinned rows are exempt and are not counted
against that budget. Pinning and removing happen only in the EQ panel's
`My Drivers` tab — the EqSwitcher scene is a switcher and nothing else, its
`No EQ` row being a switch position rather than an edit.

### Schema versioning

Two mechanisms in `db.cpp`, with a strict division of labour:

- **`MIGRATIONS[]`** — blind `ALTER TABLE ... ADD COLUMN`, fired one statement
  at a time with errors ignored, because a re-run failing with "duplicate
  column name" *is* the "already applied" signal. Right for adding a column
  and nothing else. **Never fold these into `SCHEMA`**: `sqlite3_exec` stops a
  multi-statement string at the first error, so one expected failure would
  silently skip everything after it.
- **`SCHEMA_STEPS[]`** — one-shot data work, gated on `PRAGMA user_version`,
  each step in its own transaction. Re-running the `play_history` backfill
  would duplicate the entire listening log on every launch, which is exactly
  what the version guard exists to prevent. Version 1 is the baseline (the
  schema before analytics); a fresh database is stamped current and skips
  every step.

### Documented gaps

- Only Vorbis comments are read, so **MP3s carry no genre and no year** —
  nothing parses ID3 yet. `topGenres()` excludes empty genres rather than
  bucketing them as "Unknown", which would otherwise top the chart meaning
  nothing.
- **The scanner indexes `.flac` and `.wav` and nothing else**, so a correctly
  named `.mp3` is never discovered — the same shape as the `.dsf`/`.dff` gap in
  the TODOs. The DECODER handles MP3 (verified on a phone: libmpg123 opens it
  and reports its rate), and the only reason an MP3 can reach it today is being
  misnamed `.flac`, which is how this was found. Fixing the extension list
  alone is not enough: `parseTracksParallel()` picks its metadata parser with
  `files[j].flac ? quickParseFLAC : quickParseWAV`, and there is no ID3 reader
  for a third branch to call — an indexed MP3 would list as its filename with
  no duration. The filter is now in TWO places that must agree:
  `forEachAudioFile()` for the walk, and `indexCandidates()` for the media
  index, which must also drop rows MediaStore lists but the parsers cannot read
  (a `cover.jpg` would otherwise become a silent one-track album — asserted in
  `scan_source_test`).
- `topAlbums`/`topArtists`/`topGenres` need the join to `tracks`, so a track
  deleted from the library drops out of *those* rankings. Its plays survive
  everywhere else, including `topTracks` — that is the one place a deletion
  costs history, and it is asserted in `stats_test`.
- `play_history` and `track_stats` are left on disk untouched, with no
  writers. They are the only remaining copy of the pre-migration aggregates,
  and a migration nothing can be checked against is one nobody can trust.
- `StartCause::Shuffle` has no producer yet — the app has no shuffle.
  (`StartCause::Playlist` DOES have one now: the Playlists panel, see below.)

## Playlists (`drawPlaylistSection` in `gui/src/player_view.cc`)

The consumer of the generated-playlist queries. Three lists — Heavy Rotation,
Forgotten Favourites, Never Heard — behind one sidebar row.

**It is a SECTION, not a panel.** `PlayerWindow::NavSection` says which of the
seven sidebar rows is showing; Albums/EPs/Singles/Compilations/Live/Remixes are
one section over six release types (`albumTypeFilter_`), Playlists is the
other. That row order is deliberate and is NOT the enum's order (the enum is
frozen by the `albums` table); it lives in `recalcLayout()`. It draws into
the same content area with the same two levels the album section has — a grid
of tiles, then one of them opened full-page — and everything outside that area
keeps working.

It used to be `SettingsPanel::Playlists`, borrowing the settings overlay. Do
not put it back: the panel dispatchers (`onPanelClick`/`onPanelMouseMove`/
`onPanelWheel`/`onPanelKeyDown`) divert every event before the sidebar or the
transport bar is hit-tested, so while a playlist was up you could not click
Singles, could not click Settings, and could not press Space to stop the music.
Deliberately NOT another `AlbumTypeFilter` value either — that enum is cast
straight to `Album::ReleaseType`, and a value with no release type behind it
would empty `gridIndices_`, which `nextAlbumInSection()` also reads.

A tile's artwork is generated (`drawPlaylistTileArt`): for an ordered list a
2×2 mosaic of its top entries' covers, **quadrant 1 = top-right = first place**,
then anticlockwise; the fourth quadrant is the fourth record's cover at exactly
four, and a fade to black past that. Covers are distinct RECORDS, not rows.
Unordered lists get a flat treatment instead (custom image / solid colour /
gradient — Never Heard is generated, so it gets the gradient).

Two more things here are load-bearing:

1. **`neverHeard()` takes `limit = 0` meaning UNLIMITED**, the opposite of every
   other query in `Db`, where `limit <= 0` returns nothing. The call sites use
   separate named constants precisely so a later edit cannot collapse the two
   conventions into one shared variable.
2. **Every manual track pick calls `clearQueue()` first.** Without it
   `queueActive()` stays true after the first playlist play, and every later
   manual choice is logged as `StartCause::Playlist` — which `IS_AFFINITY`
   excludes, so the generated lists quietly stop learning from real choices.
   Nothing crashes; only the history goes wrong.

3. **A tile's `albums[]` holds album INDICES, so `onScanDone()` has to rebuild
   it.** Every index into `albums_` dies on a rescan; a stale one paints some
   other record's cover into a rank quadrant, which looks like working art and
   is simply wrong. `loadPlaylistCovers()` takes `albumsMu_` itself, so it must
   run outside the scope that just held it — that lock is not reentrant.

`TopEntry` carries no duration, so each row's key is resolved through
`trackKeyIndex_` once per load under a single `albumsMu_` lock — never per row
per frame, since that lock is shared with the gapless thread.

**Playing from a playlist does not move the view.** `onPlay()` retargets the
album view at whatever started, but never while the listener is in this
section: starting a track from a list is not a request to leave the list, and
the transport bar already says what is playing. `applyTrackMetadata()` follows
the same rule at a gapless boundary — it only re-points the album view when
that view was already following the music.

---

## Guided search (`core/src/facets.cpp`, the sidebar's search box)

The box does **not** parse a sentence. The listener types, the app offers
values that exist in *this* library, and an accepted suggestion becomes a
**chip**:

```
[ Björk ]  AND  [ 1990–1999 ]  AND  [ 24-bit ]
```

Chips of the same **group** OR together, chips of different groups AND. The
listener never picks the connective — `matches()` applies it and the UI only
*draws* the word `sameGroup()` implies. Year and Decade are deliberately one
group: both answer "when".

What is load-bearing:

1. **Two kinds of nothing, and they must not be confused.** A value present
   nowhere in the library is never suggested at all; a value present but not
   *alongside the chips already placed* IS suggested, **disabled**, and can
   name the chip that killed it. `"24-bit (0)"` alone cannot tell those two
   apart — which is exactly the confusion the split exists to remove. Both
   rules are asserted in `core/tests/facets_test.cc`.
2. **A suggestion is counted against the chips NOT in its own group**
   (`withoutGroup()`). Counting it against its own siblings would make picking
   one option grey out all the alternatives to it, which is backwards.
3. **`explainEmpty()` blames the CONSTRAINT, not the wish.** The last chip is
   the subject of the sentence (it is what the listener just asked for); the
   culprit is whichever *earlier* chip, removed, brings results back. So the
   screen reads "No 24-bit in 1990s — your 24-bit releases are from 2002
   onward", never "24-bit matched nothing". When no single removal helps, the
   combination itself is impossible and it says so.
4. **The suggestions come from the WHOLE library, never from the section on
   screen.** Asking for "1990s" while Singles is open is a question about the
   library; filtering the menu by the open tab would hide most of the answer
   and report counts that mean nothing.
5. **A chip is indivisible.** Backspace on an empty box takes the last chip
   back *whole* — deleting it letter by letter would pass through half-values
   that were never valid queries. Tab and Enter both accept, because the box
   behaves like a completion field.
6. **`albumYear()` is derived and 0 means UNKNOWN.** `Album` carries no year;
   it is the modal non-zero `Track::year`. Nothing reads ID3, so an MP3-only
   album genuinely has none — it must render as "Unknown" and never as 1970.
7. **The grid filter matches ANY member of a variant group**
   (`rebuildGridIndices()`), for the same reason search always has: grouping
   must not HIDE a result whose track title only exists on the variant sitting
   behind the tile.
8. **`facets.cpp` links nothing.** Not even `variants.cpp`. It reads
   `Album`/`Track` as plain data, which is what lets the Android build consume
   the search unchanged.
9. **`normalize()` is the ONE definition of "matches by name"** — the
   suggestions and `rebuildGridIndices()`'s live filter both go through it.
   They did not always: the grid used to compare raw bytes, so typing `bjork`
   offered Björk as a chip while simultaneously filtering the grid to nothing.
   The needle is normalized once per rebuild, never per album.

### Why `suggest()` is shaped the way it is

It runs on the UI thread on **every keystroke**, so its cost is a UI
property, not an implementation detail. It was quadratic (measured: 344 ms per
keystroke at 2000 albums, 1443 ms at 4000, from re-deriving each album's
year/quality/genre once per *candidate*). Three things keep it linear, and all
three are easy to undo by accident:

- **`Facts` is derived once per album.** The public `matches()` is a one-album
  adapter over the same internal matcher the fast path uses — deliberately, so
  there is no second implementation that could drift from it and make the grid
  and the counts beside it disagree.
- **Counting is bucketed, one library pass per chip GROUP.** For every kind
  except Name a chip test is an equality on one derived value, so an album
  contributes to exactly one candidate of that group — two in the Year/Decade
  group, which is why those two kinds share a group *and* share a pass. Going
  back to "one full library scan per candidate" is what made it quadratic.
- **Name candidates are CAPPED (`kMaxNameCands`), and that is a real
  narrowing.** A fuzzy match cannot be bucketed, and one common letter typed
  into a large library matches most artists and most titles. The cap keeps the
  best matches by how well they match what was typed (prefix beats middle,
  shorter label beats longer, ties alphabetically) — and the survivors are the
  only rows built, because a row whose count was never computed would render as
  "exists but blocked", the one thing a disabled row is supposed to mean.

`explainEmpty()` walks the library once per chip, and the GUI's
`searchEmptyReason()` calls it again per blocked suggestion row — up to nine
scans. It used to run **every frame** the grid was empty; the sentence is now
cached behind `markSearchEmptyDirty()`, the same pattern as the EQ panel's
header lines. `refreshSuggestions()` is the funnel that invalidates it;
`onScanDone()` marks it separately, since a rescan changes the answer with
nothing typed.

---

## Audio engine (`framework/audio_engine/`)

**`UsbAudioDriver`** (`framework/audio_engine/backends/usb/usb_audio.h`) — the
primary, bit-perfect path on both platforms:

```cpp
UsbAudioDriver driver;
driver.open(0x32BB, 0x0004);   // Hiby FC4: VID=0x32BB PID=0x0004
driver.parseDescriptors();
driver.configure(44100, 2, 16);
driver.start();
driver.writeFloat32(pcmData, numSamples);  // call from the decode loop
driver.stop();
driver.close();
```

`open(vid, pid)` is the same signature on Windows and Linux (both go through
libusb/libusbK); this app wires it into `PlayerWindow::onPlay()` via the
`AudioOutput` interface (`gui/src/audio_output.h`) — see `UsbAudioOutput`.

### Secondary output backends (Audio Settings panel)

| Platform | Secondary backend(s) | Adapter |
|---|---|---|
| Windows | WASAPI (shared/exclusive) | `gui/src/wasapi_output.hh/.cc` |
| Linux | ALSA (system default device) | `gui/src/os/alsa_output.hh/.cc` — wraps `AlsaSink` |
| Linux | JACK (auto-connects to physical outputs) | `gui/src/os/jack_output.hh/.cc` — wraps `JackSink` |
| Linux | Bluetooth A2DP (our own BlueZ endpoint) | `gui/src/os/bt_output.hh/.cc` — wraps `ae::BluetoothSink` |

ALSA/JACK/Bluetooth are only compiled in when `audio_engine`'s own CMake found
their dev headers (`ae_alsa`/`ae_jack`/`ae_bluetooth` targets exist) —
`gui/CMakeLists.txt` checks `if(TARGET ae_alsa)` and defines
`MATRIX_HAVE_ALSA`/`MATRIX_HAVE_JACK`/`MATRIX_HAVE_BLUETOOTH` accordingly, so
the Audio Settings panel only ever offers backends this build actually has.

### Bluetooth A2DP on Linux (`AudioBackend::Bluetooth`)

We register **our own** `org.bluez.MediaEndpoint1` as an A2DP source, negotiate
SBC ourselves, encode in-process with libsbc, and write RTP packets to the
AVDTP socket. Not a client of PipeWire's A2DP — the same move the USB backend
makes against the OS mixer, for the same reason: a sound server's codec switch
means the samples reach the radio through its resampler, its mixer and its
volume stage.

The engine half is `framework/audio_engine/backends/bluetooth/`, in four files
that each do one thing: `a2dp_sbc` negotiates (PURE, and `a2dp_sbc_test` links
it alone against capability bytes read off real hardware), `sbc_encoder` wraps
libsbc, `bluez_a2dp` reads what BlueZ knows, `bluez_endpoint` owns the object
and the socket, and `bluetooth_sink` is where they meet.

Five things here are load-bearing:

1. **One transport per device, and its owner is whoever registered the endpoint
   BlueZ configured.** On an ordinary desktop PipeWire takes the headphones the
   moment they connect, and then this backend cannot have them. That is
   reported in words — the device list marks the row *in use by another app*,
   and `lastError()` names PipeWire — rather than discovered as silence.
   Releasing ONE card (`pactl set-card-profile bluez_card.XX_XX_… off`) does
   NOT work: measured 3 of 3 failures on PipeWire 1.6.12 / BlueZ 5.88, the
   transport stays configured with PipeWire's endpoint, which is registered
   adapter-wide.
   The reverse also bites: BlueZ publishes a remote's SBC endpoints only after
   the A2DP profile has connected, and PipeWire is normally what connects it.
   Disable the card in WirePlumber and the speaker is connected but has no
   endpoints, so it used to vanish from the list. `listSinks` therefore keeps a
   connected device whose UUIDs include Audio Sink (`offersSink`), and
   `BluetoothSink::open()` registers our endpoint, calls `ConnectProfile`
   itself and waits for the SBC endpoint to appear. `ConnectProfile` goes out on
   its OWN short-lived bus connection: BlueZ answers it only after calling
   `SelectConfiguration` back on our endpoint, and sending it on the pumped
   connection under `busMu_` deadlocked until BlueZ timed out (25 s).
   PipeWire must also not register A2DP *source* endpoints, or BlueZ gives it
   the stream first, so the app drops `a2dp_source` from `bluez5.roles` itself.
   `hfp_ag` must STAY in the roles (measured: without it this speaker's
   host-initiated connect fails 3/3 with `br-connection-create-socket`); instead
   a `monitor.bluez.rules` entry disables every `bluez_card.*`, so Handsfree
   cannot be switched to (that tears A2DP down), at the cost of no Bluetooth
   microphone for other apps while held. An older file of ours is rewritten by
   `claim()`:
   `gui/src/os/bt_claim.{hh,cc}` writes the WirePlumber drop-in
   `matrix-player-bt-release.conf` (first line `# managed by Matrix Player`, which
   IS the state: `btclaim::held()` reads it) and restarts WirePlumber. **Claim**
   runs only on Apply with Bluetooth chosen, after the panel's warning (a 1-2 s
   audio-server restart; other apps lose Bluetooth output). **Release** runs when
   another output is applied, on `shutdown()`, and at startup if a crash left the
   file behind with Bluetooth no longer the saved output. Never at launch for a
   Bluetooth user. No `disable-lg-audio`-style card hiding is needed, and no
   manual reconnect: `BluetoothSink::negotiate()` re-asks BlueZ on open.
   `bt_claim_test` covers the pure half (path, contents, marker).
2. **`Acquire()` must go out on the connection that registered the endpoint.**
   BlueZ authorises the transport by the registrant's unique name. That is why
   `bluez_endpoint.cpp` pumps the bus with `poll()` under a mutex instead of the
   one-line `sd_bus_wait()`: the loop has to be able to give the connection up.
3. **`SelectConfiguration` is only asked during profile connect**, so changing
   the rate means `DisconnectProfile` + `ConnectProfile`
   (`BluetoothSink::negotiate`). It deliberately does NOT do that when the
   current configuration already matches — otherwise every track boundary in an
   album at one rate would drop the stream.
4. **The pacing is ours and it lives on the decode thread.** An A2DP socket has
   no clock, so `write()` sleeps to stay `kBufferAheadMs` (400 ms) ahead and no
   further — the same trade `AlsaSink`'s blocking `snd_pcm_writei` makes, and
   the reason there is no writer thread and no second ring to get wrong on
   `flush()`. 120 ms was tried first and was too thin: a stall longer than the
   cushion was heard as a brief stop every ~30 s. Cushion-empty events log as
   `underrun #N`; a gap with no such line is the radio, not this buffer.
   **How to prove a gap** (do this before guessing): `bt_stream_probe <MAC>
   --seconds 120 --verify` streams a known tone with no decoder/UI and prints
   per-second worst-case telemetry (caller gap, sleep lateness, send time,
   socket queue, cushion); `scripts/linux/bt-capture.sh` records the HCI trace
   and RSSI on the same clock. `--stall 600@15` proves the instrument. It found
   the real cause of the ~30 s dropouts: RTP timestamps/pacing used a
   truncated frame duration (127 samples per SBC frame instead of 128), so
   audio was sent 0.78% fast and the speaker's buffer overflowed. Samples per
   frame is now `codeSize()/(2*channels)`; `--verify` asserts zero timestamp
   errors.
   **Start order matters:** `onPlay()` starts the decoder BEFORE
   `output_->start()`, and `BtOutput` has no ring, so anything written before
   the transport is acquired is refused. A decoder runs far faster than real
   time, so a manually started track began ~10 s in. `BtOutput::configure()`
   therefore acquires the transport itself (`start()` is then a no-op), and
   `BluetoothSink::write()` logs once if it is ever called before `start()`.
5. **This is the one output that cannot be bit-perfect, and it says so three
   times.** `strictBitperfect` is refused outright, `getConfiguredBits()`
   answers 16 (SBC's input is S16), and `wireFormat()` names the codec and the
   bitpool. The signal chain therefore reports the truncation and the encode
   instead of drawing a chain that stops at the socket.

`getActiveDeviceKey()` returns `a2dp:<MAC>` here, the **same key the Android
side produces**, so one AutoEQ profile follows a pair of headphones across the
phone and the desktop.

Bring-up tools, both Debug-only and both needing real hardware:
`list_bluetooth_sinks` (what BlueZ knows and what we would negotiate) and
`play_wav_to_bluetooth <MAC|name> <in.wav>` (a 16-bit WAV, encoded and streamed
by us). LDAC (`libldacBT_enc`) and aptX (`libfreeaptx`) slot in beside
`a2dp_sbc` behind the same two functions and are not built yet.

Three things about switching between them are load-bearing:

1. **A backend is closed by NAME, never by a destructor.**
   `applyAudioSettingsPanel()` and `shutdown()` call `output_->stop()` +
   `output_->close()` and then `reset()`. Leaving it to `unique_ptr`'s
   assignment ran a whole backend's teardown inside a Wayland click callback,
   and switching JACK → ALSA there killed the app outright. `onStop()` alone is
   not enough — it stops the output and never closes it.
2. **A JACK client handle can die while the pointer still looks fine.** When
   the server goes, libjack frees the client object; `client` is then dangling,
   every `if (client)` guard still passes, and the next `jack_*` call jumps
   through a freed vtable. `JackSink::live()` is the only legal way to reach
   that handle and deliberately **leaks** it once `serverGone` is set — read
   its comment before "fixing" the missing `jack_client_close()`.
   `jack_on_shutdown` is registered in `open()`, not `start()`, because a
   client opened only to enumerate ports (which the settings panel does) must
   learn about it too.
3. **An audio failure must reach the screen.** It goes through
   `audioNotice_` (§8.7 of `UI_DESIGN_SYSTEM.md`) carrying
   `AudioOutput::lastError()` — the driver's own words. `Host::showErrorMessage`
   is stderr-only on Linux and is the log-side companion, not the report. And
   stderr only survives because `openLogFile()` `dup2`s it onto stdout's
   descriptor: opening the same log path twice gave the two streams independent
   offsets, and stdout's writes silently erased every `[AlsaSink]`/`[JackSink]`
   line.

### Tested device

- Hiby FC4 — VID `0x32BB`, PID `0x0004`, UAC2, High-Speed USB
- Windows: MI_00 (interface 0) must have **libusbK** bound via Zadig
- Linux: no driver *binding* needed (libusb talks to the kernel's usbfs
  directly, and `UsbAudioDriver::open()` auto-detaches `snd-usb-audio` itself —
  don't blacklist the module), but the device node **does** need permissions:
  `/dev/bus/usb/*` is root:root 0664, so a normal user can't open it
  read-write and the USB backend fails with `LIBUSB_ERROR_ACCESS`. Install
  `scripts/linux/70-matrix-player-usb.rules` (one-time, needs root once — see
  the header comment in that file); adding another DAC is one line there.
- Supports: 44.1k–768kHz PCM, 16/24/32-bit, DSD native (alt=4)

### DoP (DSD-over-PCM)

The packing itself is already implemented — not a `UsbAudioDriver` method.
It happens one layer up, at the decoder: `DsdPackager::packDop`
(`framework/audio_engine/core/dsp/dsd/dsd_packager.h`, called from
`backends/dsd/dsd_decoder.cpp`) produces pre-packed DoP bytes, which flow
straight through `UsbAudioSink::write()`'s existing raw-passthrough branch
(`backends/usb/usb_sink.cpp`) — the same path any other pre-packed PCM takes.
`UsbAudioDriver` itself needs no DoP-specific method, and `core/src/decoder.cpp:203`
already instantiates `ae::DsdDecoder` for DSD magic bytes.

What's still genuinely missing is one layer further up: the library
**scanner** (`core/src/library.cpp`) does not index `.dsf`/`.dff` at all, so
no DSD track is ever discovered and no file ever reaches the decoder this
way — that's why `hasDsd` is hardcoded `false`
(`core/src/library.cpp:66`). See TODO.md's "MP3 and DSD are not indexed at
all" item; that's the real remaining gap, not a missing `writeDop()`.

### Reference EQ signal chain

Full detail in `docs/ref_eq_pipeline.md`: Reference EQ (the non-bit-perfect
playback mode) runs biquads in 64-bit double precision, then quantizes to
int32 exactly once — before soxr resampling if the device rate differs from
the source, never before it — to avoid a second rounding error. Bit-perfect
mode is unrelated to this path and aborts outright on any format mismatch
rather than resampling.

The DSP primitives it rests on live in `framework/audio_engine/core/dsp/`:
`eq_processor.h` (cascade, SSE2/NEON stereo, no FMA), `dither.h`
(`ae::TpdfQuantizer`), and `round.h` (exact inline `llround`/`lrint`
replacements — both are libm *calls* otherwise, once per sample). All of it is
pinned by `dsp_null_test`.

---

## GUI engine (`framework/vk_canvas/`)

The GUI is **entirely vk_canvas-rendered** — no native OS controls anywhere in
the app (the four settings panels, described below, replaced the last native
Win32 dialogs). `player_view.cc` draws through `Canvas` (rect/text/image
primitives, MSDF text) and never allocates a raw window/control itself — the
real window, message pump, and monitor queries live behind `Host`
(`framework/app_shell/host.hh`).

### The application shell (`framework/app_shell/`)

**The Host seam and all three of its implementations are not in this repository
any more** — they are a first-party library, because they are not about music.
Read `framework/app_shell/CLAUDE.md`; what follows is only what a reader of THIS
app needs.

`PlayerWindow` implements `AppView` (`app_shell/app_view.hh`) and calls
`host_->` for anything OS-real. `Host::pump()` dispatches back into those
`on*()` methods, so `player_view.cc`'s layout/drawing/hit-testing is identical
on all three platforms.

Three couplings had to be cut for that seam to be a library, and each left a
shape here worth knowing:

1. **`AppEvent` and `TimerId` are declared in `player_view.hh` now**, not in
   `host.hh`, and travel through `Host` as plain `int`. `PlayerWindow::
   onAppEvent()` is the ONE place either is decoded — that switch used to be
   written out four times over, once per backend plus once in `ui_capture`.
2. **`create()` registers this app's hotkeys** (`host_->registerHotkey(id,
   'F')`, seven of them, right after `host_->init()`), and `onHotkey()` turns
   an id into a `SnapEdge`. Both hosts used to hold the Alt+F/J/C/U/G/H/L table
   themselves. `hotkey_ids.hh` stays in `gui/src`, which is the point.
3. **`onHostReady()` is where the launch argument becomes a music root.**
   `AndroidHost` used to read the intent's `"scan_root"` extra and call
   `commitAddFolder()` itself; now it is TOLD that key by `android/src/main.cc`
   and merely states the string through `Host::launchArgument()`.

**Two rules this seam enforces, both learned by crashing on a phone:**

1. **Nothing decided before `pump()` may be trusted after it.** `pump()` is
   where a platform delivers "your surface is gone" (`APP_CMD_TERM_WINDOW` →
   `onSurfaceLost` → `renderer_.reset()`). `run()` caches nothing across that
   call; it re-tests `renderer_` after it. A `bool canDraw` computed before the
   pump and used after it segfaulted on the first launch that hid the system
   bars, because hiding them recreates the window.
2. **`safeInsets()` is the CUTOUT and never a system bar.** A bar is software
   and gets hidden (`enable_immersive`); insetting for one that is not on
   screen leaves a permanent empty strip. A cutout is glass. `recalcLayout()`
   applies it in exactly one place — the three frame rects — and everything
   else derives from those.

**Mouse back/forward** (the two thumb buttons) reach `PlayerWindow::onNavBack()`
/ `onNavForward()` from both hosts. Windows needs only `windows_host.cc`
(now `app_shell/os/win32_host.cc`), but Linux needed the vk_canvas submodule: `PointerEvent::
button` only knew left/right/middle, so `input.hh` gained `3 = back, 4 =
forward` and `wayland_display.cc` gained the `BTN_SIDE`/`BTN_EXTRA` mapping.
That is a submodule change — commit it with `git_wrapper`, which pushes
submodules before the parent.

**What has no Wayland equivalent, by design** (documented narrowing, not a
silent gap): the hotkeys this app registers (Alt+F/J/C/U/G/H edge-snap) become
system-wide `RegisterHotKey` calls on Windows but focused-window-only checks on
Linux (no cross-compositor equivalent); `adaptToCurrentMonitor()`/
`snapToEdge()` are no-ops on Linux (Wayland clients cannot query "which
monitor" or reposition themselves).

**Alt+L is NOT in that list any more**, and that is the point of the
orientation work: it used to ask the compositor for a window size and wait for
an asynchronous `configure`, which is why it felt slow on KDE. It now flips a
layout the app draws itself, and needs nothing from the OS.

### The frame: two symmetric bars (`ui_orientation.hh`, `rail_layout.hh`)

The GUI is **two bars of one thickness facing each other, with the content
centred between them**. Bar A is navigation, bar B is the transport. That
thickness is `space(130)` — the transport bar's own height, the value this app
has always drawn its now-playing strip at.

| | bar A (navigation) | bar B (transport) |
|---|---|---|
| Vertical | top | bottom |
| Horizontal | left | right |

**Horizontal is Vertical rotated 90° counter-clockwise, and that is enforced,
not intended.** `computeRailLayout()` places everything along the bar's long
axis and maps to window rects in exactly one function; `rail_layout_test`
asserts the two orientations are that rotation of each other rect by rect, so
an edit that special-cases one of them fails the test. Bar B does the same at
draw time — everything in it is LAID OUT once for a *wide* bar and mapped
through `authored()` in `drawFrame()`. **What the turn no longer does is
rotate glyphs:** it is a coordinate system for placement, and every string in
bar B is emitted upright (see rule 4).

Five things here are load-bearing:

1. **Orientation is derived, never requested.** It comes from the window's own
   width and height. Nothing asks the OS for a size, which is why it works
   identically on Wayland, Windows and Android — and why the old `Alt+L`
   sluggishness on KDE is gone: that path used to request a fullscreen and wait
   for an asynchronous `configure`.
2. **The old sidebar was `space(277)`, 2.1× the bar.** Nothing that lived in it
   survives at 130 with text, which is why bar A is a rail of *initials*
   (A E S C L R P) rather than a narrower list of words. `MATRIX PLAYER` has no
   home in it and is gone.
3. **One face on the music page: Computer Modern Regular.** Settings `S`,
   Find `F`, and the seven filters `A E S C L R P` are the same face and
   weight so the rail does not fight the album grid. They are told apart by
   **position** and `theme.hh`'s colour ladder: Settings DIM 128 (near end),
   Find SECONDARY 170, filters PRIMARY 242 (far end). Settings vs Singles
   (both `S`) is near-end DIM beside the filter-group PRIMARY. Terminus stays
   inside Settings panels, not on the rail.
   Find also MOVED, and that is the point of the pass: it sits beside Settings
   at the near end, two cells and a gap from Albums. It used to be the cell
   immediately beside Albums, the same size as a filter letter, so a
   slightly-off tap on the most-used cell opened search — and opening search
   collapses every letter.
4. **Text is turned only when its LENGTH runs along the bar** — today that is
   the AutoEQ profile name in bar A, and nothing else. Bar A's initials never
   rotated (a single capital reads the same either way), and since the bar B
   pass **nothing in bar B does either**: the now-playing title, which was the
   one long string there, is gone, and what replaced it is a track ORDINAL —
   the same case as an initial. The state tag and the clock are short enough
   to stand upright too, stacked in three lines.
   That stack is a MEASUREMENT, not a preference: upright text in the
   horizontal layout has the bar's thickness to live in, `130 − 2×SP_MD` =
   **92 units**, which `2:34 / 3:14` overruns and `2:34` does not. For the
   same reason the DSP tag carries a short form (`EXACT` / `EXACT*` /
   `ALTERED`) chosen by measuring against that budget — never by orientation,
   so a narrower screen serves itself and the vertical layout still shows the
   full words.
   `Canvas` honours `setRotation()` for text but **not** for `image()`, so
   nothing in either bar may depend on a rotated bitmap; the transport artwork
   is square and needs none. The three transport buttons are drawn unrotated
   on purpose: a Prev triangle turned on its side points up, which is a
   different instruction.
5. **Bar B is a BALANCE, and the play button is its fulcrum.** The three
   buttons are centred on the whole bar, so everything else is placed in
   mirrored pairs about them: a MASS and a LABEL on each side, the labels
   facing the centre — `[pad][artwork][gap][TYPE] ◀ ▮ ▶ [MODE][gap][clock][pad]`.
   The artwork (a square) and the clock (two rows) are the masses; the release
   type and the DSP tag are the labels, one line each. Both ends use the same
   pad and the same mass-to-label gap, so the symmetry does not depend on how
   long a word runs. Everything sits on the bar's centre line in the cross
   axis: `rcTransportInfo_` used to open with `space(26)` against a `space(19)`
   bottom, which put every label centred inside it 3.5 units low — a leftover
   from when a title and an artist lived there, not a decision. It is still
   ONE composition, authored for a wide bar and mapped; in the narrow bar the
   two halves simply run along its length.
   A label's CELL must be able to hold its text: the cells once stopped
   `space(76)` short of the buttons, leaving 28 units for a word 60 wide, and
   the DSP tag was drawn a few pixels outside its own hit rect — the word was
   visible and not clickable.
6. **Overlays inside a bar must HIDE what they cover, not float over it.** The
   renderer emits every rect before every glyph, so a panel drawn last still
   comes out under text drawn earlier. The open search field is handled in the
   geometry (`RailInput::searchOpen` returns empty rects for what it covers),
   which also stops the covered cells hit-testing underneath. Same trap
   `rcChips_` documents. The AutoEQ list was the second case; it is a full-page
   scene now (EqSwitcher, below) and the ordering problem cannot arise.

The **simple variant** of each orientation (thumbnail + play button) is
designed but deliberately not built — see
`docs/superpowers/specs/2026-08-12-orientation-modes-design.md`.

### Full-page scenes (`ContentOverlay` in `player_view.hh`)

The content area has **four** occupants, and the difference between them is
load-bearing rather than stylistic:

| | Intercepts input | Reached by | Example |
|---|---|---|---|
| **Panel** (`activePanel_`) | **Yes — everything** | dispatchers at the top of every handler | Audio Settings |
| **Section** (`navSection_`) | No | late `ptInRect` branches | Playlists |
| **View** (`trackPanelOpen_`) | No | late branches; Escape / `goBack()` | the album view |
| **Scene** (`overlay_`) | No | late branches; Escape / `goBack()` | fullscreen art, signal chain, the EQ switcher |

The rule `settings_panels.hh` records is *panel for configuring, everything
else for music*. All three scenes are for music — and the signal-chain page
exists to be read **while something is playing**, which a panel would make
impossible by swallowing the space bar. The EQ switcher is there for the same
reason: choosing which pair of drivers is being corrected is done WITH the
music on, comparing. One enum serves all three, because they differ only in
what they draw.

**Bar A navigation closes any open scene** (`closeOverlay()` at the top of the
Playlists, Settings and filter branches of `handleClick`). Without it a filter
tap changed the grid *underneath* a scene that stayed drawn over it.

Four things here will bite whoever adds the third scene:

1. **A scene REPLACES the content; it never floats over it.** The renderer
   records background images → the vector layer → foreground images → **glyphs
   last** (`renderer.cc`). So a backdrop rect laid over the grid still comes out
   *under* any `imageFg` art, and *under* text drawn earlier. Drawing the scene
   instead of the grid removes the ordering problem entirely — the same "hide
   it, don't float over it" rule bar A's search and AutoEQ list follow. An
   earlier attempt at the artist photo as a floating overlay failed on exactly
   this and is why `ArtWindow` was built.
2. **A texture handle is not enough — the SIZE is state too.** `drawArtOverlay()`
   guards on `overlayArtTex_ != kInvalidTexture && overlayArtTexW_ > 0 &&
   overlayArtTexH_ > 0` and then divides the box by those two. `onArtDecoded()`
   zeroes them before uploading and must set them from the result
   (`r.w`/`r.h`, which for `ImageFit::kContain` are already the contain-fit
   DRAWN size, not the file's native size). It did not, so the guard could
   never pass: the scene showed **"No artwork" on every platform** with a
   perfectly good picture already on the GPU. The decode was never the
   suspect and never at fault — `[Art] …/cover.jpg -> 720x720` was in the log
   the whole time, which is the line to check first if this screen ever looks
   empty again. `ui_capture` has no state for this scene (the synthetic
   fixtures carry no cover art), so nothing caught it; it is the one screen
   with no headless capture behind it.
3. **The art scene owns its own texture.** `transportArtTex_` is baked to the
   thumbnail's pixels and is unusable full size. The scene reuses
   `ArtWindow::loadArtTexture()`'s recipe — `ImageFit::kContain` + `mips=false`
   + a `floor()`ed 1:1 blit — so the CPU resamples once and no GPU filter ever
   scales it. `releaseOverlayArtTexture()` clears the cache KEY with the handle;
   `onSurfaceLost()` calls it and deliberately keeps `overlayArtPath_`, because
   GPU state dies and CPU state survives.
4. **`ArtWindow` still exists and is still right.** It is a second top-level
   window for a second MONITOR, which is why the Android branch declines it and
   why the thumbnail's touch used to vanish on a phone. It is now offered as
   *Second screen* from inside the scene, gated on `ArtWindow::isSupported()` —
   asked of that class rather than tested with an `#ifdef`, since the platform
   answer belongs to the file that already has the branches.

### The signal chain (`SignalChain` in `player_view.hh`, `drawSignalChain`)

Touching the DSP tag in bar B opens a per-stage readout: SOURCE, DSP, OUTPUT.
It replaced a hover expansion that could only ever hold one sentence.

`chain_` is filled **once, in `onPlay()`**, where every fact is still in scope,
and cleared in `onStop()` and at the top of `onPlay()` so it can never describe
a track that stopped. Nothing is derived at draw time. Four rules:

1. **Zero and empty mean "this backend does not know", and the page DROPS the
   row.** `AudioOutput::getConfiguredBits()/wireFormat()/deviceName()` are
   virtuals with neutral defaults for exactly this. A chain that overclaims is
   the one failure this readout exists to prevent.
2. **Every stage says what is NOT happening too.** "No resampling", "no
   filters", "no dither" are answers, not omissions.
3. **`Quant::Truncated` is not a fourth kind of dither — it is the absence of
   one where bits are still dropped.** On the Reference-EQ fast path (rates
   already match) the EQ snaps once to int32 and the OUTPUT ADAPTER narrows it
   with a plain shift: AAudio's `>> 16`, ALSA's `S16_LE` branch, a USB endpoint
   below 32. The page reports this in the warning colour. **The truncation
   itself is untouched** — changing the audio path is a `dsp_null_test`-gated
   decision, and this is a readout.
4. **Declared vs actual is compared here for the first time.** The scan reads a
   header, the decoder opens the stream, and nothing had ever checked they
   agree — when they don't, every number the app shows about that track came
   from the wrong one.

### Settings panels (`gui/src/panels/settings_panels.hh/.cc`)

The Settings panels replaced the app's last native OS chrome —
Manage Folders, Audio Settings, EQ Settings, a from-scratch subfolder
browser (replacing `SHBrowseForFolderW` on **both** platforms, not just
stubbing it on Linux), Interface, and Themes. They're full-page overlays over the content area
(the same pattern the album view already used), not modal popups — Wayland
has no child/owned-window primitive to build a real modal on. Shared
row-list/button/header widgets live in `settings_panels.cc`; per-panel
draw/click/hover logic lives in `player_view.cc` (`drawManageFolders`,
`drawAudioSettings`, `drawEqSettings`, `drawFolderPicker`, and the
`onPanel*` dispatchers).

The main Settings page fills the safe area in both orientations: bar A and
bar B are not drawn and do not hit-test. Its header button says Exit.
Opening that page stops playback once; a sub-menu does not stop it again,
and leaving does not resume. While that session is open, `onPlay()` returns
immediately. The AutoEQ switcher's catalogue is the exception
(`panelFromSidebar_`): the rails stay and the music keeps playing. Every
Settings sub-menu header says Return. Exit and Return use the body Terminus
strike, the same one the other Settings buttons use — a fraction of the
header role stayed on the 16 px strike after the body had stepped to 32.
Select Music Folder has no Cancel, and Music Folders has no Done: Return is
the way out, and leaving Music Folders rescans when a folder was removed.
Themes lists each palette as its own colors, one square per color, in
four parts: Morning, Afternoon, Evening, Night, by background luminance
(above 0.93, above 0.45, above 0.03, and the rest; a value on a bound
belongs to the darker part). The overview shows one sample row per part
and a `+` that opens the whole part, A to Z, with the name beside the
squares. Built-ins are placed by luminance. An import keeps a `group`
line of one of those four words. Matrix is the default and the original
eight ids are unchanged. Static, the default, saves `ui_theme`. Dynamic
(`ui_theme_mode`) rests on Matrix. While audio is underway it builds a
palette from the playing cover (`paletteFromCover`): the page is the
color that covers the most of the sleeve, shifted along its own hue only
as far as the text ladder needs; the ink is the sleeve's own light or
dark pigment, hue kept; the accent is the mark the eye separates from
the field — a red dot on black qualifies, a night blue on that black
does not. Further marks stay recognizable as the album title, the mosaic,
the hairline, and the washes. The accent is the transport's center
control in both poses; previous and next stay the ink. A red in the picture becomes
the error and an amber the warning. A result that fails
`paletteAcceptable`, or whose album-title color misses the page, is
discarded and that listen uses the nearest loaded palette.
A kept palette is one `cover_themes` row, keyed by folder name and artist,
missed when the cover file's size or mtime changes or
`kCoverThemeGenerator` changes, and read back on the next play. Dynamic
does not write `ui_theme`, and playback ending returns to Matrix. The
ground still picks the day or night side at `themeLuma` 0.45 for the
nearest-palette fallback. A second mass of at least 8% pulls that
fallback's accent when it is a color or an ink; a gray cover charges a
chromatic accent, so a white sleeve keeps a black accent. Import themes copies a folder of `.theme` / `.toml`
files into the themes directory beside the database. `tools/theme_pack`
does that placement offline and can export the folder again. Bundled
files ship in `themes-bundled` next to the executable and load after the
listener's folder. A file that fails contrast, or reuses a built-in id,
is refused.
Secondary button fills step the page toward the
primary text; a primary button's hover steps the accent back toward the
page. Structural hairlines go through `themeRule()`.

**Two atmospheres, and they do not mix.** The music surface — bars, grid,
filters, playlists, album view, signal chain, and the AutoEQ switcher
opened from the home bar — is New Computer Modern. Settings, and only
Settings, is Terminus. The same profile names wear the serif in the
switcher and the bitmap inside the EQ panel; that exception is the
boundary, written up in `docs/UI_DESIGN_SYSTEM.md` principle 2.

**Settings is a Terminus surface.** Everything inside the Settings
panels — titles, buttons, radio labels, descriptions, file-manager rows,
EQ profile names, search, toggles — draws in Terminus (1-bit bitmap,
integer scale, ALL CAPS), never Computer Modern. `pickStrike` draws one
step above the strike the type role would have picked, so at the 1080
reference body text is 32 px rather than 16. Still the 16 px strike;
a fractional scale is grey. Advance is optical (ink box + 1 px), not the
monospace cell. Unrepresentable codepoints fold (em dash / en dash → `-`,
middle dot / bullet → `/`) or become `?`. List inset is the panel pad, not
`canvas.pad()`. Terminus is one SDF-shape quad per pixel-run, and the
shape VBO in `vk_canvas` **grows** (`ensureShapeVboCapacity`) — a fixed
2048-quad ceiling used to drop later letters, list rows, and the
transport fill drawn after the panel. OverlayRasterizer's curve cap
(32768 / 256 per tile) is the other ceiling, for the compute path this
app does not use while `useShapes()` is on. Audio Output and EQ dock
action buttons below a scrollable body; the EQ catalogue scrolls inside
its list, not by stretching the list to every row. `terminusChrome =
false` by default so EqSwitcher and the signal chain stay serif. Bar A
is Computer Modern Regular, not Terminus.

The album view pages discs instead of stacking them. A serif down-arrow
(U+2193, the Computer Modern text arrow) centered on the track list means
another disc; the same arrow, lower and centered on the content area
between the bars, means the artist page. Both arrows are boundary cues:
the down-arrow appears once the track list has rested at its end, and the
up-arrow on the artist page appears once a scroll has rested at the top.
Neither is drawn while there is still room to move, and entering the
artist page does not show the up-arrow. The portrait is centred in the
padded content canvas, on both axes. Its centre is that canvas centre or
higher, and it is never lower — admiration for the artist, the regard
kept for the person who made the music. The name, the biography, the
album text and the credits sit below the portrait and are reached by
scrolling. A wheel turns the page on the second of two detents close
together, after the roll that arrived there has gone quiet
(`kAlbumPageGestureMs`); the second detent does not start another wait.
The same stop applies scrolling up off the artist page: a continuous roll
settles on the portrait, and the next gesture is what leaves. A touch
turns only on the drag after the one that arrived.
No hairline between the
cover and the list. The sleeve is the anchor — the only thing on the page
that came with the record. In the wide layout the track-list frame is
centred on the sleeve square (the picture, not the lines under it), a
short disc centres its rows inside that frame, and the sleeve, the lines,
the list and the optional ruler are one group centred between the bars
(`album_stage.hh`). The ruler is one column of vertical strokes to the
right of the durations, centred on the sleeve. Each stroke is one
track-row tall. Strokes of one disc sit closer together than the gap
before the next disc. A disc that fits is one stroke; a disc that
scrolls has one stroke per screen of that disc, and the screen on
screen is the primary-coloured stroke. Every stroke is the thin width;
lighting one does not widen it. A single disc that fits has no
column. The column is one width on every disc, so the sleeve does not
jump. It is not the arrow. In the tall
layout the sleeve, the lines, the list and the optional ruler are one
group centred between the side margins. The lines sit beside the sleeve
at a fixed `space(SP_MD)` gap, vertically centred on it, and each line is
centred in that column. The sleeve and the list share the reading
measure, so the block stays narrower than a wide panel and centres in
it. The list starts under the sleeve. The ruler is the right edge of
that group, centred on the list's full height. A tall single
is a different picture: the sleeve centred at the top, the lines under
it, and the one track centred in the area that remains, with no ruler.
A single draws its one track
without a number. Number, title, quality mark and duration share the
cap-height centre of the row. Detail is `docs/UI_DESIGN_SYSTEM.md` §8.4.

### Visual language

`docs/UI_DESIGN_SYSTEM.md` is the written map of colors, type, and layout
rules (dark/serif/single-accent, square corners everywhere except the radio
dot, green reserved for state — never for mere hover). It cites `file:line`
into `theme.hh`/`player_view.cc` and is meant to be updated alongside the code
whenever the look changes, not left to drift.

---

## Optional capabilities (the rule that keeps three platforms one app)

Some things one platform can do and another cannot: a second top-level window,
a physical keyboard, a cursor, a resizable window. The danger is not the gap —
it is designing against the RICHEST platform and discovering the gap later, at
which point the poorest platform needs an interface of its own and there are
two apps again. That is exactly how the fullscreen artwork went wrong once:
`ArtWindow` (the ceiling) was built first, the in-window scene (the floor)
arrived afterwards and came out second-class.

Four rules, in the order they bind:

1. **Design the FLOOR, not the ceiling.** What the app *is* must work on the
   poorest device; everything above that is an enhancement that changes
   nothing. Fullscreen art in the app's own window IS the feature. If second
   monitors vanished from every platform tomorrow, nothing would be missing.
2. **An optional capability may not occupy layout.** It is offered through a
   GESTURE, or an entry in a menu that already exists — never through a control
   that reserves surface. A button that exists here and not there is two
   layouts to keep, plus a hole on the platform that lacks it. A swipe costs no
   pixels: where the capability exists it does something, where it does not the
   screen is IDENTICAL. This is the rule that turns "it's different on Android"
   into "a gesture that doesn't answer", and it is the one that was broken —
   `drawArtOverlay()` used to draw a `Second screen` button.
3. **The capability is ASKED, never inferred from the platform.** The question
   goes to the class that already owns the platform branches
   (`ArtWindow::isSupported()`), so `player_view.cc` keeps not knowing Android
   exists. This alone is NOT enough — it was already true when the design split
   in two — which is why it is rule 3 and not rule 1.
4. **Every `Host` states what it can do, out loud, at startup.** One
   `[Caps]` line in the log (`logCapabilities()`, `player_view.cc`). Costs
   nothing and turns "it surprised me on the phone" into something read before
   the code is written.

The consequence worth naming: **Android stops being a case.** There is no
"whatever Android can manage". There is one app, plus a gesture that on some
devices also ejects the artwork into a window of its own. The day a foldable
supports it, `ArtWindow::isSupported()` returns true there and the gesture
starts answering — with no change to the interface.

**Where the rule does NOT reach**, stated so nobody assumes it does: a
capability that genuinely changes what there is to CONFIGURE. The Audio
Settings device list has no phone equivalent, because on Android the system
owns the route; that page really is different. The boundary is the one
`settings_panels.hh` already draws for another reason — **configuring belongs
to the device, looking at music belongs to the app.**

---

## Design decisions (don't change without reason)

| Decision | Choice | Why |
|---|---|---|
| App shell | `framework/app_shell` — the Host/AppView seam and all three of its implementations | Not about music, so not in this repository's `gui/`. vk_canvas makes the DRAWING portable; this makes the PROGRAM portable, which is what lets a second app get desktop + Android by linking rather than copying |
| GUI | vk_canvas (Vulkan) | Custom-rendered, no OS control chrome anywhere — "squeeze the most of every platform," not generic dialogs bolted onto custom UI |
| Platforms | Windows, Linux and Android run the SAME `PlayerWindow` | One UI, three `Host` implementations. No platform is "the" project, and none has its own copy of the app. Android's remaining gaps are the keyboard and touch ergonomics, not the interface — see its section above |
| Decoding | `audio_engine`'s own backends: libFLAC, libmpg123, DFF/DSF | First-party and already written for Android — one implementation decodes identically on every platform. Chosen by magic bytes, never by extension. Not FFmpeg |
| WAV | vendored dr_wav (single-header) | The one format the engine has no decoder for |
| DB | SQLite (embedded) | Single file; the same `Db` on all three platforms, from the same `core/` |
| USB driver | libusb/libusbK | Best isochronous support cross-platform; libusbK (Zadig) only needed on Windows |
| Audio stack | Bypassed entirely for the primary path | No WASAPI/PulseAudio mixer — raw USB isochronous to DAC |
| Linux secondary outputs | ALSA + JACK2 (never pipewire-jack) | Mirrors WASAPI's role: a fallback when no DAC is plugged in, or for testing without hardware |
| Album art (fullscreen) | An in-app SCENE on every platform; `ArtWindow` is the opt-in *Second screen* | A phone has no second top-level window, so a second window cannot be the primary answer. Dual-monitor is still served — art on one screen, controls on the other — it is just no longer the only way |
| Submodules | `app_shell`, `archive_engine`, `audio_engine`, `vk_canvas`, `soxr`, `libjpeg-turbo` | dr_flac + sqlite3 vendored directly (single-header / amalgamation, no submodule needed) |
| Storage | `archive_engine`'s `arc_fs` on all three platforms | One vocabulary for paths, enumeration and the platform's media catalogue. The database goes in machine-private storage (real ext4 on Android, not the FUSE-backed shared volume); the listener's files go under a visible `home/`. Not about music, so not in `core/` — the same reasoning that moved the Host seam into `app_shell` |
| Build | CMake + Ninja | Clang (MSYS2 UCRT64, targeting `x86_64-w64-windows-gnu`) on Windows, GCC/Clang on Linux — no MSVC, no Visual Studio, no `.sln`/Makefiles |
| `core/` | Zero OS headers (one PIMPL'd exception: FolderWatcher) | Portable app logic reusable without dragging in either platform's headers |

---

## Android (`android/`) — the same app, a third `Host`

There is a real Android target **in this repository** (Gradle + NDK,
`android/CMakeLists.txt` reaching up into `core/`, `gui/` and `framework/`;
build it with `android/gradlew`).

**It runs the REAL app.** `android/src/main.cc` constructs `PlayerWindow`,
hands it an `AndroidHost`, and calls `run()` — the same two lines
`gui/src/gui_main.cc` runs on the desktop. Bar A, bar B, the album grid, the
album view, guided search and the four settings panels are drawn on the phone
by `gui/src/player_view.cc` itself. There is no Android build of the UI and no
second implementation of anything on screen.

### Why this is possible, and why the old design was wrong

Until 2026-08-14 this section said Android was a *vertical slice*, that
`AndroidHost` must **not** implement `Host`, and that "a touch, phone-sized UI
is genuinely different from a sidebar-and-grid desktop one". That produced
`AndroidPlayerView` — a flat track list that had to be rebuilt feature by
feature to catch up with an app that already existed.

The premise did not survive being checked:

- **`player_view.cc` includes no OS header at all.** Its entire platform
  coupling is `Host` (a pure virtual interface), `AudioOutput` (another), and
  `art_view.hh`.
- **`PlayerWindow::run()` is a loop over `host_->pump()`.** Nothing more.
- Android already linked `matrix_core`, so `Db`, sqlite, the scanner and the
  guided search were all present and unused.

So `PlayerWindow` was already portable in fact. What was missing was the third
implementation of the seam — about 350 lines — not four thousand lines of
extracted drawing. `AndroidPlayerView` was deleted.

### The four things this rests on

1. **`AndroidHost : public Host`** — now
   `framework/app_shell/os/android_host.hh/.cc`, together with the JNI
   plumbing it needs (`launch_intent`, `safe_area`, `storage_permission`,
   `app_paths_android`), because none of that is about music. **All that is
   left in `android/src/` is `main.cc`.** The twenty methods are modelled
   directly on the Wayland host: bionic has `timerfd` and `eventfd`, so the
   seek timer and `postAppEvent()` are the same calls, just registered with
   `ALooper_addFd()` instead of a hand-rolled `poll()`. What a phone genuinely
   lacks is answered honestly and not faked — `snapToEdge`,
   `adaptToCurrentMonitor`, `setCursor`, `showWindow` are declared no-ops,
   exactly as several already are on Wayland.
2. **The surface can die and come back, and `PlayerWindow` knows it.**
   `onSurfaceLost()` / `onSurfaceRecreated()` (`player_view.cc`, right after
   `shutdown()`) are the GPU-only halves of `shutdown()` and `create()`.
   `APP_CMD_TERM_WINDOW` fires every time the listener leaves the app; the
   Renderer, the swapchain, every art texture and the glyph atlas go with it,
   while the database, the library and playback carry on untouched. **Neither
   desktop host ever calls either method** — they are dead code on Windows and
   Linux by construction. The split they enforce is CPU-side state survives,
   GPU-side state does not; getting it wrong is invisible until the second
   visit, when every string on screen is gone.
3. **`Host::dataReader()`.** Fonts are files next to the executable on the
   desktop and entries inside the APK on Android. Routing the face opens
   through the host is what lets `create()` load the typeface with no `#ifdef`:
   `exeDir()` is `""` on Android, so `exeDir() + "fonts/…"` IS the asset name.
   Deliberately separate from `assetReader()` (rooted at `<exe>/assets/` for
   shaders), and **not** for the music library — album art and audio files are
   ordinary absolute paths everywhere and still go through `FileByteReader`.
4. **Touch is translated, not pretended.** `AndroidHost`'s slop is **24 px**:
   under it the gesture is a tap and the press is delivered at contact (a
   stroke that turns into a scroll is retracted by `onDragEnd`); past it the
   gesture becomes wheel deltas 1:1 with the finger and the click is cancelled
   for good. There is no fling: a lift is a stop. Every surface then snaps
   that travel by its own pitch (`scrollDiscrete`). Hover follows the finger
   while the stroke is still a tap — a slide that has already left the control
   unlights it before the lift — and drops when the finger lifts, the gesture
   is cancelled, or the stroke becomes a scroll. A scroll does not light the
   rows it passes. Sampling the pointer only at contact left the control grey
   after the finger had gone, on every hoverable control, until the next touch.

`ArtWindow` gets a third branch in `art_view.hh` that declines: it is a second
top-level window for a second monitor, and a phone has neither. It declines
rather than being `#ifdef`'d out because `ensureArtWindow()` already treats a
refused `create()` as permanent — which keeps nine call sites in
`player_view.cc` free of any knowledge that Android exists.

`AAudioOutput` (`gui/src/os/aaudio_output.hh/.cc`) is the phone's secondary
backend, in ALSA's and WASAPI's role, over `ae::AAudioSink`. Two things differ
from the ALSA adapter and both are AAudio's doing: there is **no device list**
(the system owns the route and moves it when headphones are plugged in), and
the stream is **always 16-bit**, so `deviceMaxBits` is stated as 16.

**`AAudioOutput` refuses `strictBitperfect` OUTRIGHT** — not just a deeper
source, not just a granted rate that differs: every request, always. Two
independent reasons, either one fatal: `AAudioSink` opens
`AAUDIO_SHARING_MODE_SHARED`, so every sample crosses AudioFlinger's mixer and
its volume stage (measured on a moto g06: mixer thread at 48000 Hz, `PCM_FLOAT`
processing, so a 44.1 kHz stream is resampled downstream of anything this app
can see); and when the route is Bluetooth — on a phone, the common case — what
leaves the device is SBC/AAC/aptX/LDAC, all of them **lossy encoders**, LDAC at
990 kbps included.

It used to refuse only those two specific mismatches, so a 16/44.1 track the
phone happened to grant at 44.1 passed every check and lit the `BITPERFECT`
badge over a lossy LDAC link — the exact opposite of what `BtOutput` says about
the same headphones on Linux (`gui/src/os/bt_output.cc:61`), because Android
reaches A2DP through AAudio and `MATRIX_HAVE_BLUETOOTH` is Linux-only.

**One rule now, on all three platforms: if the path is not sample-exact, say so
and do not play it.** `onPlay()` also refuses a source deeper than the device
rather than playing it truncated and labelling it `ALTERED` — that case used to
play, which made bit-perfect mean "exact, or near enough" while a rate mismatch
three lines away aborted. On a phone, bit-perfect therefore plays through USB or
AOAS and nowhere else. The BLUETOOTH section of the signal-chain page
(`drawSignalChain`) is where the codec, rate, depth and bitrate are named, in
the warning colour, with "Re-encoded by the Bluetooth stack after everything
above." It only appears when `btDevice_` is populated — see the route-refresh
note below.

### The AOAS relay backend (`AudioBackend::Aoas`, `gui/src/os/aoas_output.hh/.cc`)

Matrix Player on the phone can be a **client of AOAS** (the sibling project
`AndroidOneAudioServer_AOAS`): a background service that owns the USB
permission grant and the live isochronous stream to one DAC and never closes
either — so switching apps never re-grants a dialog and never re-locks the
DAC's clock. This backend acquires ownership, maps the shared-memory ring
AOAS creates, and writes wire-format PCM into it; AOAS copies those exact
bytes to the endpoint. Zero DSP, zero resampling — bit-perfect by
construction. Read `docs/superpowers/specs/2026-08-28-aoas-client-backend.md`
and AOAS's own `CLAUDE.md` before changing anything here; what follows is
only what a reader of THIS repo must not undo:

1. **The server refuses a second `acquire()` outright — even from the current
   owner.** So EVERY format change and every `flush()` goes
   `release()` → `acquire()`. That is affordable because an identical format
   leaves the isochronous stream untouched (the silent handover the AIDL doc
   promises): `flush()` — what `onSeek` and a manual Next call — IS that
   self-handover. A different format re-locks the clock, accepted rather than
   hidden, the same as direct USB.
2. **The producer may not move `readPos`.** `ShmRing`'s indices have owners:
   this side owns `writePos`, AOAS owns `readPos`. There is no client-side
   discard — that is why rule 1's release-and-reacquire is the only flush.
   `ShmRing::clear()`/`read()` are never called from here.
3. **`munmap` under a concurrent ring write is a SIGSEGV**, and `onSeek`'s
   `flush()` can race the decode thread. Every entry that touches the ring
   takes a `RingTouch` (an atomic counter); `releaseOwned()` drains it —
   bounded at 50 ms — before unmapping, and would rather LEAK one mapping
   than unmap under a memcpy. Write paths also fail fast once `owned_` is
   false, so the blocking writes never park the decode thread behind a dead
   ring for the full timeout.
4. **The Java half is one file and holds no audio decisions.**
   `android/app/src/main/java/io/nava/matrixplayer/AoasClient.java` binds the
   service, hands the ring fd to native synchronously inside `acquire()`, and
   forwards `onOwnershipLost`. It exists because `IAoas` is an AIDL contract
   generated with the **Java** backend (the NDK ships only libbinder_ndk's C
   headers — AOAS's CLAUDE.md, open question 1). It needs
   `System.loadLibrary` in a static block even though the .so is already
   mapped (NativeActivity `dlopen()`s it from native code, which never
   registers it with the JVM), and native finds the class through the
   activity's **classloader**, never `FindClass()` — a native thread's
   default loader is the system one and cannot see app classes.
5. **The contract files are verbatim copies of AOAS's, and must stay so:**
   `third_party/aoas/shm_ring.hh` (from AOAS `native/`) and
   `android/app/src/main/aidl/io/nava/aoas/*.aidl` (from AOAS `aidl/`, which
   that repo keeps at its root precisely so clients can compile against it).
   `ShmRing::attach` verifies magic/version at runtime, but keep them in sync
   by hand when AOAS's contract changes.
6. **Binding requires the signature-level permission `io.nava.aoas.BIND_AOAS`:
   both APKs must be signed with the same key.** Two debug builds on one
   machine share `~/.android/debug.keystore`, so debug+debug binds; a release
   build signed with `bruno.jks` will not bind a debug-signed AOAS. The
   manifest's `<queries>` for `io.nava.aoas` is Android 11+ package
   visibility — without it, `bindService` fails as if the service did not
   exist.
7. **`getActiveDeviceKey()` returns `"aoas"`** — the DAC behind the relay is
   not addressable by VID:PID through `IAoas` (only `deviceInfo()`, a string),
   so AutoEQ gets one slot per output, the same model as `"alsa"`/`"jack"`.
   If AOAS ever exposes descriptors, the key should become VID:PID: the EQ
   profile follows the DAC's drivers, not the relay.

`AoasClient` is the FIRST client AOAS has ever had; AOAS itself needed no
changes. Still unverified on hardware (AOAS's own CLAUDE.md lists the same
gaps): the ring relay end to end, ownership handover, and the
silent-handover claim.

### What is still missing on the phone, and is not hidden

- ~~**No keyboard.**~~ **Done.** The activity is
  `MatrixPlayerActivity extends io.nava.appshell.AppShellActivity` (three
  lines, `android/app/src/main/java/`), named in the manifest and compiled
  from `framework/app_shell/platform/android/java` — added to `sourceSets` in
  `android/app/build.gradle`. `onCharPortable()` is STILL never fed on this
  platform and never will be: an input method is not a stream of key presses,
  so text arrives whole through `AppView::onTextEditPortable()`, which
  `PlayerWindow` implements for both search boxes. `syncKeyboard()` raises and
  drops the IME from the focus flags; a back gesture that dismisses the
  keyboard arrives as `key::Escape` and is caught in BOTH key handlers so it
  blurs the field instead of closing the panel or the search.
  The one part deliberately not wired: `Host::keyboardInset()`. Bar A and the
  EQ panel's field both sit at the TOP of their layout, so neither is covered;
  the list under the field is, and scrolls.
- **It will look identical and touch worse.** Hover exists, and the rail's
  letters are sized for a mouse. That is a design pass, not a seam problem.
- **The A2DP route must be PUSHED at the app, not polled.** `onBtRouteChanged()`
  is the only refresher, and `BluetoothA2dp.ACTION_CONNECTION_STATE_CHANGED`
  fires on a CHANGE — so headphones already connected when the app launched
  produced no event at all, and `getProfileProxy` being asynchronous meant every
  query before its callback answered "nothing connected". The Audio Settings
  panel read that once, on open, and had no reason to ask again: closing and
  reopening it was the only way to see the truth, and the signal chain's whole
  BLUETOOTH section stayed hidden. `BluetoothCodecManager.onServiceConnected`
  now enumerates `getConnectedDevices()` and fires `nativeOnA2dpReady` itself.
  `onBtRouteChanged()` also clears `asBtEditLoaded_` on a real MAC change, so a
  panel already on screen re-seeds its codec/rate/depth buttons instead of
  redrawing the heading over controls seeded from the empty route.
  **And the panel POLLS as well** (`pollBtRoute()`, once a second while it is
  the active panel), because the push path has four separate places to fail
  quietly — a system broadcast, an async Binder proxy, a delayed post, an
  eventfd — and it did fail: headphones switched on in front of an open panel
  still read "no Bluetooth headphones connected" until it was closed and
  reopened. Note the constraint that shapes this: `AndroidHost` keeps **one
  timerfd** and `stopTimer` ignores its id, so this is NOT a second timer —
  `updateTimerNeed()` computes the union of "playback wants the seek tick" and
  "the Audio Settings panel is open" and drives that single timer from both.
- **Setting an A2DP codec drops the link, so playback waits for it.**
  `applySavedBtCodec()` arms `btSettleUntilMs_` (4 s) whenever a request is
  actually SENT, and `onPlay()` refuses inside that window with the reason on
  screen. This only ever fires on the FIRST launch after the saved codec and the
  negotiated one diverge — every later launch matches and returns at guard 1 —
  which is why it presented as "the first time I open the app nothing plays,
  and after I close it and open it again everything works".
- **libjpeg-turbo is not built for the NDK** (its CMake refuses
  `add_subdirectory`), so JPEG art decodes through `img_decode_kit`'s
  `stb_image` fallback. Its one known cost is aspect distortion when the decode
  box is not square; grid artwork is square.

### Building it

```bash
cd android && sh gradlew assembleDebug --no-daemon
# SUCCESSFUL is not enough — check the APK carries its assets, and the app:
unzip -l app/build/outputs/apk/debug/app-arm64-v8a-debug.apk | grep -c "assets/fonts/"   # 11
# ...and the AutoEQ catalogue, or the EQ panel lists nothing (see below):
unzip -l app/build/outputs/apk/debug/app-arm64-v8a-debug.apk | grep -c "assets/eq_profiles.json"  # 1
nm -DC app/build/intermediates/cxx/*/*/obj/arm64-v8a/libmatrix_player_android.so \
  | grep -c 'PlayerWindow::'                                                             # 143
```

`gradlew` has no execute bit in the repo, hence `sh gradlew`.

**Debugging it, and why the log is worth more than it looks.** `android_main()`
logs five phases, because when that function RETURNS the activity finishes —
so every startup failure looks identical from outside (the app opens and
closes) and only the log tells "create() refused" from "something threw" from
"it ran and quit". And `redirect_stdio_to_logcat()` (`android_host.cc`) dup2s
stdout/stderr onto a pipe whose reader thread forwards whole lines to logcat
under the tag `matrix_player` — without it **every `printf` in the app goes to
/dev/null on Android**, which silences `[Audio]`, `[Scan]`, `[Decoder]` and the
USB driver's own errors, i.e. the entire diagnostic channel of a 7000-line
program, on the one platform with no terminal.

```bash
adb logcat MatrixMain:V AndroidHost:V matrix_player:V DEBUG:V libc:E '*:S'
```

`android/CMakeLists.txt` defines `sqlite3` itself, `add_subdirectory`s soxr,
and compiles the shader set from the **desktop** root list into
`app/src/main/assets/shaders/` (vk_canvas's own Android demo list omits MSDF,
and this app draws text). It `add_subdirectory`s `framework/app_shell` (which
brings the host, `app_paths`, `ui_metrics` and `ui_orientation`) and compiles
the rest of `gui/src` except the other platforms' audio backends,
`gui_main.cc`, `art_view.cc` and the tests — the exclusion list is written out
in place. Two variables must be set BEFORE that `add_subdirectory`:
`APP_SHELL_APP_NAME` (or the logcat tag stops being `matrix_player`) and
`APP_SHELL_NATIVE_APP_GLUE_DIR` (native_app_glue ships inside the NDK, so only
this file knows where it is).

**Storage, and the loop that is not there any more.** `APP_CMD_INIT_WINDOW` is
NOT "the app started" — it fires again every time another activity covers this
one and the listener returns. Firing `request_all_files_access()` there was an
infinite loop, and granting the permission did not break it because nothing
checked the answer. `ensureStoragePermission()` now asks at most once per
process AND only when `has_all_files_access()` says no; both halves are needed,
since a listener who declines would otherwise be re-asked on every resume.
`show_folder_picker_hint()` has **no caller on purpose** (its result cannot be
read without a Java `onActivityResult` override — see its own comment). The
scan root comes from the launch intent's `scan_root` extra, handed once to
`PlayerWindow::commitAddFolder()`, after which the ordinary incremental scan,
folder watch and `.streamer` sidecar are the desktop's own code.

**A frame that MISSES a glyph must arm the next one, AFTER the decrement.** `RasterFont` bakes on
demand and `layoutByKey()` returns the pen UNCHANGED for a cell it does not
have — so a missing glyph is not a tofu box, it is a letter that silently is
not there, with no gap where it was. The contract
(`raster_font.hh`, "Misses, and why they are the mechanism") is that this costs
*one frame*: `bakeGlyphMisses()` fills them at the top of the next
`drawFrame()`. But `run()` is render-on-demand and blocks in `pump()` the moment
`pendingFrames_` hits zero, so the frame that RECORDS the misses has to ask for
that next frame or it never comes.

**`markDirty()` ASSIGNS `pendingFrames_ = 1`, and `run()` decrements right after
`drawFrame()` returns — so anything that calls it from INSIDE a frame is
erased.** That is why the re-arm lives in `run()` and in
`ArtWindow::renderIfDirty()`, both immediately *after* `pendingFrames_--`:

```cpp
drawFrame();
pendingFrames_--;
if (msdfFont_.hasMisses()) markDirty();   // never inside drawFrame()
```

A first attempt put it at the end of `drawFrame()` and changed nothing on the
device, which is also the reason `bakeGlyphMisses()`'s own
"redraw now that the glyphs exist" had never once taken effect.

Without this, text appearing for the first time renders with letters missing —
a DIFFERENT subset each time. The cell key includes a **sub-pixel phase**
(`cellkey::kPhaseCount`, three of them), so the same letter at the same size is
a different cell at a different pen position: changing a label re-rolls which of
its glyphs exist. Observed as `LDAC` drawn `LAC`, `SBC` drawn `SC`, `Forget`
drawn `orget`, `990 kbps` drawn `9`, complete after reopening the panel and
broken again on the next tap. Nothing about that panel was wrong.

`hasMisses()` cannot spin: `bakeMisses()` clears the record, and a cell no face
can serve goes to `unservable_`, which `find()` then refuses to re-record.

**It is a `RasterFont`, not MTSDF, on BOTH platforms.** `Canvas::useMsdf()`,
`Renderer::initMsdf()` and the `.msdf.cache` filename all keep the name from
when it was `MsdfFont`; the class bakes per-size coverage instead
(`raster_font.hh:18`). Baking is on the CPU on both, too — the desktop's GPU
baker is opt-in behind `MATRIX_GPU_GLYPHS` and was *measured slower*
(`player_view.cc:362`).

### Two build facts that bit before, and still hold

1. **`ae_aaudio` had no CMake rule anywhere** — the sources were committed, the
   build rule never was. Fixed in the audio_engine submodule beside `ae_alsa`/
   `ae_jack`. **Sink only**: `aaudio_source.cpp` is capture, and
   `backends/mediacodec/` stays unbuilt on purpose, because this engine decodes
   FLAC and MP3 with its own vendored libraries everywhere — some phones ship
   no FLAC decoder, and a per-device decode path would make "bit-perfect
   everywhere" depend on the handset.
2. **`ui_min_text_size.gen.h` is COPIED from a desktop build tree**
   (`android/CMakeLists.txt`), because it cannot be regenerated under a
   cross-compiler. Any of the four desktop trees will do, and a desktop build
   must have happened first.

**Still not verified: none of this has run on a device.** It compiles, links,
packages its assets, and carries the real `PlayerWindow`. Nothing more is
claimed. The thing to check first on hardware is leaving the app and coming
back: that is the path §2 above exists for, and the one with the least evidence
behind it.

---

## Committing

Use `git_wrapper` (`./git_wrapper` on Linux, `git_wrapper.exe` on Windows) —
**never** plain `git commit`/`git push`. It forces author/committer identity to
`nava <nava@noreply.com>`, strips stray `Co-Authored-By:`/"Generated with"
trailers, and pushes submodules before the parent so fresh clones don't break.
See `USAGE_gitWrapper.md`. Three verbs: `commit` (commit only), `push`
(push only, submodule-order-aware), `save` (both).

---

## manifest.json

Machine-readable project metadata (name/version/platforms/language/audio
backends/database) — see the file itself. Folder names describe
*architecture* (`core/`, `framework/`, `gui/`); this file is where project
identity/metadata lives, never encoded into a folder name.

---

## Key TODOs (see TODO.md for the full list)

1. Parse FLAC Vorbis comment tags for metadata (title/artist/album/duration)
2. Index `.dsf`/`.dff` in the library scanner — DoP packing and decoder
   dispatch already exist (see "DoP (DSD-over-PCM)" above), the scanner just
   never finds these files today
3. Parallel folder scan (`std::thread` pool, one per CPU core)
4. The SIMPLE variant of each orientation (thumbnail + play button) — designed
   but deliberately not built yet, see the orientation spec
