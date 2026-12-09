#pragma once

#include <dsp/processor.h>
#include <array>
#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace sci_iq_notch {

    static_assert(std::atomic<float>::is_always_lock_free,
                  "The IQ notch bank requires lock-free float atomics");
    static_assert(std::atomic<bool>::is_always_lock_free,
                  "The IQ notch bank requires lock-free bool atomics");

    class IQNotchProcessor final : public dsp::Processor<dsp::complex_t, dsp::complex_t> {
    public:
        static constexpr int NOTCH_COUNT = 5;

        IQNotchProcessor() {
            init(nullptr);
        }

        void setSampleRate(float sampleRate) {
            if (std::isfinite(sampleRate) && sampleRate > 0.0f) {
                targetSampleRate.store(sampleRate, std::memory_order_relaxed);
            }
        }

        void setNotch(int index, bool enabled, float centerHz,
                      float widthHz, float depthDb) {
            if (index < 0 || index >= NOTCH_COUNT) { return; }

            NotchParameters& p = parameters[index];
            p.centerHz.store(std::isfinite(centerHz) ? centerHz : 0.0f,
                             std::memory_order_relaxed);
            p.widthHz.store(std::isfinite(widthHz) ? widthHz : 250.0f,
                            std::memory_order_relaxed);
            p.depthDb.store(std::isfinite(depthDb) ? std::clamp(depthDb, 0.0f, 100.0f) : 0.0f,
                            std::memory_order_relaxed);
            p.enabled.store(enabled, std::memory_order_release);
        }

        bool isIdle() const {
            return idle.load(std::memory_order_acquire);
        }

        int run() override {
            const int count = _in->read();
            if (count < 0) { return -1; }

            if (count > 0) {
                process(_in->readBuf, out.writeBuf, count);
            }

            _in->flush();
            if (count > 0 && !out.swap(count)) { return -1; }
            return count;
        }

    private:
        struct NotchParameters {
            std::atomic<bool> enabled { false };
            std::atomic<float> centerHz { 0.0f };
            std::atomic<float> widthHz { 250.0f };
            std::atomic<float> depthDb { 50.0f };
        };

        struct FilterState {
            dsp::complex_t x1 { 0.0f, 0.0f };
            dsp::complex_t x2 { 0.0f, 0.0f };
            dsp::complex_t y1 { 0.0f, 0.0f };
            dsp::complex_t y2 { 0.0f, 0.0f };

            dsp::complex_t b1 { 0.0f, 0.0f };
            dsp::complex_t b2 { 0.0f, 0.0f };
            dsp::complex_t a1 { 0.0f, 0.0f };
            dsp::complex_t a2 { 0.0f, 0.0f };

            float currentCenterHz = 0.0f;
            float currentWidthHz = 250.0f;
            float targetMix = 0.0f;
            float mix = 0.0f;
            bool coefficientsReady = false;
        };

        static inline dsp::complex_t zero() {
            return dsp::complex_t { 0.0f, 0.0f };
        }

        static inline dsp::complex_t multiply(const dsp::complex_t& a,
                                              const dsp::complex_t& b) {
            return dsp::complex_t {
                a.re * b.re - a.im * b.im,
                a.re * b.im + a.im * b.re
            };
        }

        static inline void resetState(FilterState& state) {
            state.x1 = zero();
            state.x2 = zero();
            state.y1 = zero();
            state.y2 = zero();
            state.mix = 0.0f;
            state.targetMix = 0.0f;
            state.coefficientsReady = false;
        }

        void updateCoefficients(FilterState& state, float sampleRate) {
            const float safeWidth = std::clamp(state.currentWidthHz, 5.0f,
                                                sampleRate * 0.40f);
            const float angle = 6.2831853071795864769f *
                                state.currentCenterHz / sampleRate;

            const dsp::complex_t rotation { std::cos(angle), std::sin(angle) };
            const dsp::complex_t rotation2 = multiply(rotation, rotation);

            // A conjugate-free complex biquad rejects only the requested IQ
            // frequency rather than creating a mirrored notch on the other side.
            const float radius = std::exp(-2.022f * safeWidth / sampleRate);
            const float radius2 = radius * radius;

            state.b1 = rotation * -2.0f;
            state.b2 = rotation2;
            state.a1 = rotation * (-2.0f * radius);
            state.a2 = rotation2 * radius2;
            state.coefficientsReady = true;
        }

        void process(const dsp::complex_t* input, dsp::complex_t* output, int count) {
            const float sampleRate = targetSampleRate.load(std::memory_order_relaxed);
            if (!std::isfinite(sampleRate) || sampleRate < 100.0f) {
                std::memcpy(output, input, (size_t)count * sizeof(dsp::complex_t));
                idle.store(true, std::memory_order_release);
                return;
            }

            // Reinitialize filter history when the demodulator changes IF rate.
            // The output mix then fades back in instead of exposing stale state.
            if (sampleRate != appliedSampleRate) {
                appliedSampleRate = sampleRate;
                for (auto& state : states) { resetState(state); }
            }

            // If no notch is requested, bypass the entire bank immediately.
            // Do not wait for an "idle" handshake with the IF-chain: all-off must
            // restore the original IQ stream on the very next processing block.
            bool anyTargetActive = false;
            for (int n = 0; n < NOTCH_COUNT; ++n) {
                const bool enabled = parameters[n].enabled.load(std::memory_order_acquire);
                const float depth = parameters[n].depthDb.load(std::memory_order_relaxed);
                const float targetMix = enabled
                    ? 1.0f - std::pow(10.0f, -std::clamp(depth, 0.0f, 100.0f) / 20.0f)
                    : 0.0f;
                if (targetMix > 0.00001f) {
                    anyTargetActive = true;
                    break;
                }
            }

            if (!anyTargetActive) {
                // Clear delay lines as well as passing IQ unchanged. This prevents
                // stale filter history from reappearing when a notch is re-enabled.
                for (auto& state : states) {
                    resetState(state);
                }
                std::memcpy(output, input, (size_t)count * sizeof(dsp::complex_t));
                idle.store(true, std::memory_order_release);
                return;
            }

            idle.store(false, std::memory_order_release);

            const float mixAlpha = 1.0f - std::exp(-1.0f / (sampleRate * 0.020f));
            constexpr int CONTROL_BLOCK = 128;
            const float controlAlpha = 1.0f - std::exp(
                -(float)CONTROL_BLOCK / (sampleRate * 0.020f));

            for (int base = 0; base < count; base += CONTROL_BLOCK) {
                // Refresh controls and coefficients every 128 samples rather
                // than doing trigonometry for every sample.
                for (int n = 0; n < NOTCH_COUNT; ++n) {
                    FilterState& state = states[n];
                    const NotchParameters& p = parameters[n];

                    const bool enabled = p.enabled.load(std::memory_order_acquire);
                    const float depth = std::clamp(
                        p.depthDb.load(std::memory_order_relaxed), 0.0f, 100.0f);
                    state.targetMix = enabled
                        ? 1.0f - std::pow(10.0f, -depth / 20.0f)
                        : 0.0f;

                    const float center = std::clamp(
                        p.centerHz.load(std::memory_order_relaxed),
                        -sampleRate * 0.45f, sampleRate * 0.45f);
                    const float width = std::clamp(
                        p.widthHz.load(std::memory_order_relaxed),
                        5.0f, sampleRate * 0.40f);

                    if (state.targetMix <= 0.0f && state.mix <= 0.0f) {
                        state.coefficientsReady = false;
                        continue;
                    }

                    if (!state.coefficientsReady) {
                        state.currentCenterHz = center;
                        state.currentWidthHz = width;
                    }
                    else {
                        state.currentCenterHz += controlAlpha * (center - state.currentCenterHz);
                        state.currentWidthHz += controlAlpha * (width - state.currentWidthHz);
                    }
                    updateCoefficients(state, sampleRate);
                }

                const int end = std::min(base + CONTROL_BLOCK, count);
                for (int i = base; i < end; ++i) {
                    dsp::complex_t sample = input[i];

                    for (int n = 0; n < NOTCH_COUNT; ++n) {
                        FilterState& state = states[n];

                        state.mix += mixAlpha * (state.targetMix - state.mix);
                        if (state.targetMix == 0.0f && state.mix < 0.00001f) {
                            state.mix = 0.0f;
                        }

                        if (state.mix <= 0.0f && state.targetMix <= 0.0f) {
                            state.x1 = zero();
                            state.x2 = zero();
                            state.y1 = zero();
                            state.y2 = zero();
                            continue;
                        }

                        if (!state.coefficientsReady) {
                            updateCoefficients(state, sampleRate);
                        }

                        const dsp::complex_t filtered =
                            sample +
                            state.b1 * state.x1 +
                            state.b2 * state.x2 -
                            state.a1 * state.y1 -
                            state.a2 * state.y2;

                        state.x2 = state.x1;
                        state.x1 = sample;
                        state.y2 = state.y1;
                        state.y1 = filtered;

                        sample += (filtered - sample) * state.mix;
                    }

                    output[i] = sample;
                }
            }

            bool stillActive = false;
            for (int n = 0; n < NOTCH_COUNT; ++n) {
                if (states[n].targetMix > 0.00001f || states[n].mix > 0.00001f) {
                    stillActive = true;
                    break;
                }
            }
            idle.store(!stillActive, std::memory_order_release);
        }

        std::array<NotchParameters, NOTCH_COUNT> parameters {};
        std::array<FilterState, NOTCH_COUNT> states {};
        std::atomic<float> targetSampleRate { 48000.0f };
        std::atomic<bool> idle { true };
        float appliedSampleRate = 0.0f;
    };

}