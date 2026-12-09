# SCI IQ Notch Bank

The module provides five independently configurable narrowband reject filters for each radio module instance.

- Processing is in complex IQ, after the selected VFO channelizer and before the demodulator.
- Each notch has an independent enable switch, center offset (relative to the selected passband center), width, depth, and FFT marker color.
- Drag a marker body in the FFT to move its center. Drag its left or right edge to resize it. Hovering reports the baseband offset, absolute RF center, width, and attenuation setting.
- The filter uses a complex second-order notch, so it targets the selected signed IQ frequency rather than automatically rejecting the mirrored frequency.
- Parameter exchange uses fixed-size lock-free atomics. DSP state is preallocated; no heap allocation or mutex is used in the sample-processing loop.
- When all notches are disabled, the processor immediately restores a bit-transparent IQ copy and clears all filter delay-line state. The lightweight pass-through processor remains connected while the module is active, avoiding asynchronous IF-chain disconnect/reconnect when the last notch is toggled.
- Disabled notches are not drawn or hit-tested in the FFT. Visible marker width follows the configured bandwidth; mouse hit padding is handled separately.
- The radio IF-chain interface bypasses external IQ processors for DSD and oldDSD. The DSD audio/data paths themselves are not modified.

The displayed width corresponds to the full -3 dB bandwidth of the notch. The actual response depends slightly on sample rate and proximity to the passband limits.
