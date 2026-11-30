// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2024-2026 FLAM Contributors
// See LICENSE in the repository root for full license text.

#include "SampleRateConverter.h"
#include <cmath>
#include <numeric>

// Output must not depend on whether the compiler fuses a * b + c: a fused multiply-add
// rounds once, so a platform that fuses would produce different bits. GCC builds get
// -ffp-contract=off for this file from CMake; this covers Clang and MSVC.
#if defined(__clang__)
 #pragma STDC FP_CONTRACT OFF
#elif defined(_MSC_VER)
 #pragma fp_contract(off)
#endif

namespace flam {

namespace {

constexpr double PI = 3.14159265358979323846;

// Passband edge: 20 kHz, or the same fraction of a lower Nyquist (20 / 22.05).
constexpr double AUDIBLE_LIMIT_HZ = 20000.0;
constexpr double PASSBAND_FRACTION = 20000.0 / 22050.0;

struct TierSpec
{
    double attenuationDb;      // Kaiser design target for the stopband
    bool aliasAboveAudible;    // stopband starts at 2 * nyquist - passband instead of nyquist
    int interpolationPhases;   // table rows per source frame for ratios without an exact table
};

// realtime: images and aliases may land only between the passband edge and the lower
// Nyquist (20-22.05 kHz at 44.1 <-> 48), which halves the transition width, so roughly
// half the taps of the best tier.
constexpr TierSpec REALTIME_SPEC { 96.0, true, 512 };
// best: nothing above the lower Nyquist survives.
constexpr TierSpec BEST_SPEC { 120.0, false, 2048 };

// ---- Deterministic maths --------------------------------------------------------------
// Only +, -, *, / and sqrt, which IEEE 754 rounds exactly everywhere, so the tables are
// bit-identical on every platform (libm's sin and exp are not).

double sinPi(double x) noexcept
{
    double r = x - 2.0 * std::floor(0.5 * x + 0.5);   // [-1, 1]: sin(pi x) has period 2
    double sign = 1.0;
    if (r < 0.0)
    {
        r = -r;
        sign = -1.0;
    }
    if (r > 0.5)
        r = 1.0 - r;                                   // sin(pi r) = sin(pi (1 - r))

    // Taylor series to t^25 (|t| <= pi/2: error below 1e-17), Horner form.
    const double t = PI * r;
    const double t2 = t * t;
    double s = 1.0;
    for (int k = 12; k >= 1; --k)
        s = 1.0 - t2 / (static_cast<double>(2 * k) * static_cast<double>(2 * k + 1)) * s;
    return sign * t * s;
}

double besselI0(double x) noexcept
{
    const double q = 0.25 * x * x;
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 500; ++k)
    {
        term *= q / (static_cast<double>(k) * static_cast<double>(k));
        sum += term;
        if (term < sum * 1.0e-21)
            break;
    }
    return sum;
}

/** Windowed-sinc kernel at offset t source frames. `cutoff` = 2 fc / source rate. */
double kernel(double t, double cutoff, double half, double beta, double i0Beta) noexcept
{
    const double u = t / half;
    if (u < -1.0 || u > 1.0)
        return 0.0;

    const double window = besselI0(beta * std::sqrt(1.0 - u * u)) / i0Beta;
    const double y = cutoff * t;
    const double sinc = juce::exactlyEqual(y, 0.0) ? 1.0 : sinPi(y) / (PI * y);
    return cutoff * sinc * window;
}

/** Fixed summation order (eight lanes, then a fixed tree), so the result is the same
 *  whether or not the compiler vectorises it. n is a multiple of 8. */
inline float dot(const float* c, const float* x, int n) noexcept
{
    float a[8] = {};
    for (int j = 0; j < n; j += 8)
        for (int k = 0; k < 8; ++k)
            a[k] += c[j + k] * x[j + k];
    return ((a[0] + a[1]) + (a[2] + a[3])) + ((a[4] + a[5]) + (a[6] + a[7]));
}

} // namespace

// ---- RateRatio --------------------------------------------------------------------------

juce::int64 RateRatio::rateKey(double rate) noexcept
{
    return rate > 0.0 ? static_cast<juce::int64>(std::llround(rate * 1000.0)) : 0;
}

RateRatio RateRatio::between(double sourceRate, double targetRate) noexcept
{
    const auto source = rateKey(sourceRate);
    const auto target = rateKey(targetRate);
    if (source <= 0 || target <= 0 || source == target)
        return {};

    const auto divisor = std::gcd(source, target);
    return { source / divisor, target / divisor };
}

juce::int64 RateRatio::targetLengthOf(juce::int64 frames) const noexcept
{
    if (isUnity() || frames <= 0)
        return juce::jmax(juce::int64{0}, frames);
    return (frames * targetFrames + sourceFrames - 1) / sourceFrames;
}

// ---- Design -----------------------------------------------------------------------------

SampleRateConverter::SampleRateConverter(double sourceRate, double targetRate, ConversionQuality q)
    : ratio(RateRatio::between(sourceRate, targetRate))
    , quality(q)
{
    const auto& spec = quality == ConversionQuality::best ? BEST_SPEC : REALTIME_SPEC;
    const double nyquist = 0.5 * juce::jmin(sourceRate, targetRate);

    passbandHz = juce::jmin(AUDIBLE_LIMIT_HZ, PASSBAND_FRACTION * nyquist);
    stopbandHz = spec.aliasAboveAudible ? 2.0 * nyquist - passbandHz : nyquist;
    attenuationDb = spec.attenuationDb;

    // Kaiser's estimate of the length for this attenuation and transition width, in
    // source frames (the kernel's time unit), rounded up to the dot product's 8 lanes.
    const double transition = (stopbandHz - passbandHz) / sourceRate;
    const auto estimate = static_cast<int>(std::ceil((attenuationDb - 7.95) / (14.357 * transition))) + 1;
    numTaps = juce::jlimit(16, MAX_TAPS, (estimate + 7) & ~7);
    half = numTaps / 2;

    // Too steep for MAX_TAPS: keep the band edges (a wider transition would alias into
    // the band) and shape the window for the attenuation this length can reach.
    achievedAttenuationDb = estimate > numTaps
        ? juce::jmin(attenuationDb, 7.95 + 14.357 * transition * static_cast<double>(numTaps - 1))
        : attenuationDb;

    const double cutoff = (passbandHz + stopbandHz) / sourceRate;   // 2 fc / source rate
    const double a = achievedAttenuationDb;
    const double beta = a > 50.0 ? 0.1102 * (a - 8.7)
                      : a > 21.0 ? 0.5842 * std::pow(a - 21.0, 0.4) + 0.07886 * (a - 21.0)
                                 : 0.0;
    const double i0Beta = besselI0(beta);

    exactPhases = ratio.targetFrames <= MAX_EXACT_PHASES;
    interpolationPhases = exactPhases ? 0 : spec.interpolationPhases;
    positionStep = ratio.sourceFrames / ratio.targetFrames;
    phaseStep = ratio.sourceFrames % ratio.targetFrames;

    // Row r holds the taps for a target time `phase` past a source frame, with
    // phase = r / L (exact) or r / P (interpolated; one extra row for phase 1).
    const int rows = exactPhases ? static_cast<int>(ratio.targetFrames) : interpolationPhases + 1;
    const double rowsPerFrame = exactPhases ? static_cast<double>(ratio.targetFrames)
                                            : static_cast<double>(interpolationPhases);
    table.resize(static_cast<size_t>(rows) * static_cast<size_t>(numTaps));

    std::vector<double> row(static_cast<size_t>(numTaps));
    for (int r = 0; r < rows; ++r)
    {
        const double phase = static_cast<double>(r) / rowsPerFrame;
        double sum = 0.0;
        for (int j = 0; j < numTaps; ++j)
        {
            // Tap j reads source frame (frame - half + 1 + j), at offset phase + half - 1 - j.
            row[static_cast<size_t>(j)] = kernel(phase + static_cast<double>(half - 1 - j),
                                                 cutoff, static_cast<double>(half), beta, i0Beta);
            sum += row[static_cast<size_t>(j)];
        }

        // Unity gain at DC for every phase, so no phase-dependent gain ripple.
        auto* out = table.data() + static_cast<size_t>(r) * static_cast<size_t>(numTaps);
        for (int j = 0; j < numTaps; ++j)
            out[j] = static_cast<float>(row[static_cast<size_t>(j)] / sum);
    }
}

juce::Range<juce::int64> SampleRateConverter::getSourceRange(juce::int64 targetStart, int count) const noexcept
{
    if (count <= 0)
        return {};

    const auto L = ratio.targetFrames, M = ratio.sourceFrames;
    const auto firstFrame = (targetStart * M) / L;
    const auto lastFrame = ((targetStart + count - 1) * M) / L;
    return { firstFrame - half + 1, lastFrame + half + 1 };
}

// ---- Processing -------------------------------------------------------------------------

void SampleRateConverter::process(const float* const* source, juce::int64 sourceStart, int numChannels,
                                  juce::int64 targetStart, int count, float* const* dest) const noexcept
{
    const auto L = ratio.targetFrames;
    const auto numerator = targetStart * ratio.sourceFrames;
    juce::int64 frame = numerator / L;   // source frame at or before the target time
    juce::int64 phase = numerator % L;   // ... and how far past it, in 1/L frames

    float interpolated[MAX_TAPS];
    const size_t rowSize = static_cast<size_t>(numTaps);

    for (int i = 0; i < count; ++i)
    {
        const float* coefficients;
        if (exactPhases)
        {
            coefficients = table.data() + static_cast<size_t>(phase) * rowSize;
        }
        else
        {
            const double position = static_cast<double>(phase) * static_cast<double>(interpolationPhases)
                                  / static_cast<double>(L);
            const auto r = static_cast<int>(position);
            const auto t = static_cast<float>(position - static_cast<double>(r));
            const float* row0 = table.data() + static_cast<size_t>(r) * rowSize;
            const float* row1 = row0 + rowSize;
            for (int j = 0; j < numTaps; ++j)
                interpolated[j] = row0[j] + t * (row1[j] - row0[j]);
            coefficients = interpolated;
        }

        const auto offset = static_cast<size_t>(frame - half + 1 - sourceStart);
        for (int ch = 0; ch < numChannels; ++ch)
            dest[ch][i] = dot(coefficients, source[ch] + offset, numTaps);

        frame += positionStep;
        phase += phaseStep;
        if (phase >= L)
        {
            phase -= L;
            ++frame;
        }
    }
}

// ---- ConverterBank ----------------------------------------------------------------------

const RateConverters* ConverterBank::find(double sourceRate) const noexcept
{
    const auto key = RateRatio::rateKey(sourceRate);
    for (const auto& entry : entries)
        if (entry->sourceKey == key)
            return entry.get();
    return nullptr;
}

const RateConverters* ConverterBank::add(double sourceRate)
{
    if (RateRatio::between(sourceRate, targetRate).isUnity())
        return nullptr;
    if (auto* existing = find(sourceRate))
        return existing;

    entries.push_back(std::make_unique<const RateConverters>(sourceRate, targetRate));
    return entries.back().get();
}

} // namespace flam
