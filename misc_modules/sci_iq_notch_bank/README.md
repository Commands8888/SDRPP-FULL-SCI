# SCI IQ Notch Bank

The module provides five independently configurable narrowband reject filters for each radio module instance.

- Processing is in complex IQ, after the selected VFO channelizer and before the demodulator.
- Each notch has an independent enable switch, center offset (relative to the selected passband center), width, depth, and FFT marker color.
- Drag a marker body in the FFT to move its center. Drag its left or right edge to resize it. Hovering reports the baseband offset, absolute RF center, width, and attenuation setting.
- The filter uses a complex second-order notch, so it targets the selected signed IQ frequency rather than automatically rejecting the mirrored frequency.
- Parameter exchange uses fixed-size lock-free atomics. DSP state is preallocated; no heap allocation or mutex is used in the sample-processing loop.
- Center, width, and depth changes are smoothed. When all notches are inactive, the processor fades to an exact sample copy and is then removed from the active IF chain.
- The radio IF-chain interface bypasses external IQ processors for DSD and oldDSD. The DSD audio/data paths themselves are not modified.

The displayed width is calibrated approximately to the full -3 dB bandwidth of the notch. The actual response depends slightly on sample rate and proximity to the passband limits.
