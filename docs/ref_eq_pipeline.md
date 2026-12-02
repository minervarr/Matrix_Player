# Reference EQ Audio Pipeline

## Overview

Reference EQ is the non-bitperfect playback mode. It applies parametric EQ filters in
64-bit double precision on the decoded audio, then writes to the DAC at the highest
quality the output device supports. Bitperfect mode is unchanged — it aborts on any
format mismatch.

---

## Signal chain

### When source rate == device rate (no resampling needed)

```
FLAC file
    → dr_flac decode → int32 (left-justified, lossless)
    → EQ biquads in 64-bit double (in-place)
    → single quantize snap → int32
    → DAC at device's native rate and bit depth
```

### When source rate != device rate (resampling needed — e.g. Bluetooth)

```
FLAC file
    → dr_flac decode → int32 (left-justified, lossless)
    → EqManager::processToDouble() → double[] (EQ applied, no quantize yet)
    → soxr FLOAT64_I + SOXR_VHQ (28-bit precision, ~140 dB SNR)
    → double[] at device rate
    → TPDF dither + single quantize → int32 at device's max bit depth
    → DAC
```

The key design principle: **single quantization point**. All processing stays in 64-bit
double until the very last step. Quantizing before resampling would introduce a second
rounding error; here it happens exactly once.

---

## Device format negotiation

On `onPlay()`, the player negotiates the best format the device supports:

1. Try WASAPI exclusive at the file's native rate and 32-bit.
2. If that fails (non-bitperfect mode only):
   - WASAPI: call `WasapiOutput::probeRates()` — tests 8 standard rates
     `{44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000}` via
     `IsFormatSupported` (exclusive, no `Initialize` call).
   - USB Direct: use `usbDriver_.getOutputRates()` from UAC descriptor parsing.
   - `pickOutputRate()` selects the best match (prefers integer multiples of source rate).
   - Retry exclusive configure at the negotiated rate.
3. If exclusive still fails (e.g. Bluetooth, which never supports exclusive mode):
   fall back to WASAPI shared mode. The OS mix rate (typically 48 kHz) becomes
   `outSr`. The resample path handles the mismatch.
4. `WasapiOutput::getMaxBitDepth()` queries the device ceiling by probing
   Int32 → Int24In32 → Int16 in order. The first that passes becomes `capturedBits`.
   USB Direct uses `usbDriver_.getConfiguredBitDepth()`.

All of this is automatic — no user toggle needed. The same Ref EQ button works on a
hi-res USB DAC (exclusive, 32-bit, no resample) and on Bluetooth headphones
(shared, 16-bit, resampled).

---

## Word-length reduction (`ae::Requantizer`)

Everything upstream is 64-bit double, 1.0 = full scale. When the output is
narrower than 32 bits, `ae::Requantizer` (`core/dsp/requantize.h`) is the ONE
place the signal meets a finite grid:

- **Grid:** rounds to the output's own N-bit grid (step 2^(N-1), round-half-even,
  clamped to the grid ends) and returns it left-justified in an int32, so the
  adapters' shifts / sub-slot packing remove only zero bits. Unity gain: a
  left-justified N-bit source maps back to itself.
- **16-bit:** TPDF dither of +-1 LSB peak plus first-order error feedback
  (noise moves away from the ear's most sensitive region). Feedback is clamped
  so a clipped sample cannot start a runaway.
- **24-bit:** correct rounding, no dither (error ~-146 dBFS, below any DAC).
- **32-bit:** bypass.
- **Nothing to reduce:** rates match, EQ off, source no deeper than the output ->
  samples go out untouched. Dithering would add noise to a bit-exact stream.
- **State:** the dither sequence and per-channel feedback belong to one stream.
  `PlayerWindow::requant_` is reset at each track start; a generator restarted
  per buffer repeats its noise (heard as a tone).

History: this replaced `ae::TpdfQuantizer` / `NoiseShapedQuantizer` (`dither.h`),
which scaled by `kIntNNMax * 2^(32-NN)` and so rounded to the INT32 grid. Their
dither was ~1 int32 step (inert), the low bits stayed nonzero, and the adapter's
shift was the real, undithered truncation. They are no longer used by the app and
are kept only until their frozen oracle sections in `dsp_null_test` are retired.
`tests/requantize_test.cpp` asserts properties (on-grid, error bound, no bias,
sub-LSB linearity, channel independence, reproducibility), not a frozen copy.

---

## Key implementation locations

| What | Where |
|---|---|
| EQ biquad filters (double math) | `framework/audio_engine/core/include/core/dsp/eq_processor.h` — `processStereoCascade()`, `process32()` |
| EQ → double (no snap) | `eq_processor.h` — `processToDouble()` |
| EqManager resample-aware path | `core/src/eq_manager.cpp` — `processToDouble()` |
| soxr resampler setup + callback | `gui/src/player_view.cc` — Ref EQ branch in `onPlay()` |
| Word-length reduction | `framework/audio_engine/core/include/core/dsp/requantize.h` — `ae::Requantizer` (tests: `tests/requantize_test.cpp`) |
| Exact inline rounding (`llround`/`lrint` replacements) | `core/dsp/round.h` — `ae::roundHalfAway`, `ae::roundHalfEven` |
| Bit-exactness gate for all of the above | `framework/audio_engine/tests/dsp_null_test.cpp` |
| WASAPI rate probing | `gui/src/wasapi_output.cc` — `probeRates()`, `getMaxBitDepth()` |
| Rate selection logic | `gui/src/player_view.cc` — `pickOutputRate()` (prefers integer multiples) |

---

## Bitperfect mode (unchanged)

Bitperfect mode decodes via the same lossless int32 path but skips EQ entirely and
writes verbatim to the DAC. If the device doesn't support the file's native rate or
bit depth, playback is aborted with an error message — no resampling, no fallback.

---

## Known limitations

- Gapless transitions that require a rate change (e.g. 44.1 kHz → 96 kHz album) still
  trigger a full `onPlay()` restart with an audible gap. Only same-rate transitions
  are seamless.
- The soxr resampler has a small startup latency (~20 ms at VHQ quality) on the first
  callback. This is absorbed by the ring buffer pre-fill before `output_->start()`.
- DSD is not yet supported in either mode.
