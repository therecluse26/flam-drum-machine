// sample_rate_converter_test.cpp — quality, exactness and determinism of the converter that
// moves kits to the host rate (SampleRateConverter), per tier.
//
// Quality is measured on bin-aligned tones over a 16384-frame window of converted output,
// in double precision:
//   - passband flatness: each tone's gain, fitted by exact projection (stepped sine sweep
//     from 20 Hz to the passband edge, plus a 16-tone multi-tone);
//   - alias / image rejection: the tones are fitted and removed, and what is left (images,
//     aliases, rounding noise) is measured through a Kaiser (beta 20) window. The best
//     tier must reject over the whole output band; the realtime tier over 0 - 20 kHz (it
//     may leave images between 20 kHz and the lower Nyquist, which no one hears);
//   - stopband: when downsampling, tones above the stopband must vanish from that band.
//
// The hidden [.benchmark] cases print the numbers behind the design choice (throughput
// per tier and the same measurements for JUCE's interpolators).

#include <catch2/catch_test_macros.hpp>

#include <juce_core/juce_core.h>
#include <juce_audio_basics/juce_audio_basics.h>

#include "Core/SampleRateConverter.h"

#include <chrono>
#include <cmath>
#include <complex>
#include <cstring>
#include <functional>
#include <vector>

#pragma GCC diagnostic ignored "-Wfloat-equal"   // exactness is the point

namespace {

using flam::ConversionQuality;
using flam::RateRatio;
using flam::SampleRateConverter;

constexpr int ANALYSIS_ORDER = 14;
constexpr int N = 1 << ANALYSIS_ORDER;   // analysis window, target frames
constexpr juce::int64 WINDOW_START = 4096;
constexpr double TWO_PI = 6.283185307179586476925286766559;

struct Tone
{
    double hz;
    double amplitude;
    double phase;
};

/** Nearest frequency that completes a whole number of cycles in the window. */
double binAligned(double hz, double targetRate)
{
    return std::round(hz * N / targetRate) * targetRate / N;
}

int binOf(double hz, double targetRate)
{
    return static_cast<int>(std::lround(hz * N / targetRate));
}

/** Source frames [start, end) of the tones sampled at sourceRate, as float. */
std::vector<float> sampleTones(const std::vector<Tone>& tones, double sourceRate, juce::Range<juce::int64> range)
{
    std::vector<float> out(static_cast<size_t>(range.getLength()));
    for (size_t i = 0; i < out.size(); ++i)
    {
        const double t = static_cast<double>(range.getStart() + static_cast<juce::int64>(i)) / sourceRate;
        double v = 0.0;
        for (const auto& tone : tones)
            v += tone.amplitude * std::sin(TWO_PI * tone.hz * t + tone.phase);
        out[i] = static_cast<float>(v);
    }
    return out;
}

/** Target frames [WINDOW_START, WINDOW_START + N) of the tones, converted. */
std::vector<double> convertTones(const SampleRateConverter& converter, double sourceRate,
                                 const std::vector<Tone>& tones)
{
    const auto range = converter.getSourceRange(WINDOW_START, N);
    const auto source = sampleTones(tones, sourceRate, range);
    std::vector<float> out(N);
    const float* in[] = { source.data() };
    float* dest[] = { out.data() };
    converter.process(in, range.getStart(), 1, WINDOW_START, N, dest);
    return { out.begin(), out.end() };
}

void fft(std::vector<std::complex<double>>& a)
{
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i)
    {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j)
            std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1)
    {
        const double angle = -TWO_PI / static_cast<double>(len);
        for (size_t i = 0; i < n; i += len)
            for (size_t k = 0; k < len / 2; ++k)
            {
                const std::complex<double> w(std::cos(angle * static_cast<double>(k)),
                                             std::sin(angle * static_cast<double>(k)));
                const auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
    }
}

double besselI0(double x)
{
    double sum = 1.0, term = 1.0;
    for (int k = 1; k < 500 && term > sum * 1e-21; ++k)
    {
        term *= (0.25 * x * x) / (static_cast<double>(k) * static_cast<double>(k));
        sum += term;
    }
    return sum;
}

/** Fits and removes a tone at an exact bin; returns its amplitude. */
double removeTone(std::vector<double>& y, int bin)
{
    double a = 0.0, b = 0.0;
    for (int n = 0; n < N; ++n)
    {
        const double theta = TWO_PI * static_cast<double>(bin) * n / N;
        a += y[static_cast<size_t>(n)] * std::cos(theta);
        b += y[static_cast<size_t>(n)] * std::sin(theta);
    }
    a *= 2.0 / N;
    b *= 2.0 / N;
    for (int n = 0; n < N; ++n)
    {
        const double theta = TWO_PI * static_cast<double>(bin) * n / N;
        y[static_cast<size_t>(n)] -= a * std::cos(theta) + b * std::sin(theta);
    }
    return std::sqrt(a * a + b * b);
}

/** Mean power of `y` between loHz and hiHz (sinusoid of amplitude a -> a^2 / 2). */
double bandPower(const std::vector<double>& y, double targetRate, double loHz, double hiHz)
{
    static const std::vector<double> window = []
    {
        std::vector<double> w(N);
        const double i0 = besselI0(20.0);
        for (int n = 0; n < N; ++n)
        {
            const double u = 2.0 * n / (N - 1) - 1.0;
            w[static_cast<size_t>(n)] = besselI0(20.0 * std::sqrt(juce::jmax(0.0, 1.0 - u * u))) / i0;
        }
        return w;
    }();

    std::vector<std::complex<double>> spectrum(N);
    double windowEnergy = 0.0;
    for (int n = 0; n < N; ++n)
    {
        spectrum[static_cast<size_t>(n)] = y[static_cast<size_t>(n)] * window[static_cast<size_t>(n)];
        windowEnergy += window[static_cast<size_t>(n)] * window[static_cast<size_t>(n)];
    }
    fft(spectrum);

    const int lo = juce::jmax(0, static_cast<int>(std::ceil(loHz * N / targetRate)));
    const int hi = juce::jmin(N / 2, static_cast<int>(std::floor(hiHz * N / targetRate)));
    double power = 0.0;
    for (int k = lo; k <= hi; ++k)
        power += (k == 0 || k == N / 2 ? 1.0 : 2.0) * std::norm(spectrum[static_cast<size_t>(k)]);
    return power / (static_cast<double>(N) * windowEnergy);
}

double db(double ratio) { return 10.0 * std::log10(ratio); }

struct Quality
{
    double worstGainDb{0.0};       // largest |gain| deviation over the tones, dB
    double worstRejectionDb{1e9};  // smallest tone-to-residual ratio in the checked band, dB
};

/** The band the residual must stay out of: everything audible for the realtime tier,
 *  the whole output band for the best tier. */
double checkedBandHz(ConversionQuality quality, double targetRate)
{
    return quality == ConversionQuality::realtime ? juce::jmin(20000.0, targetRate / 2.0) : targetRate / 2.0;
}

using Convert = std::function<std::vector<double>(const std::vector<Tone>&)>;

/** Stepped sweep of single tones (20 Hz .. passbandHz) through `convert`. */
Quality sweep(const Convert& convert, double targetRate, double passbandHz, double bandHz, int steps = 12)
{
    Quality q;
    for (int s = 0; s < steps; ++s)
    {
        const double hz = binAligned(20.0 * std::pow(passbandHz * 0.999 / 20.0, s / (steps - 1.0)), targetRate);
        const double amplitude = 0.5;
        auto y = convert({ { hz, amplitude, 0.3 + s } });
        const double gain = removeTone(y, binOf(hz, targetRate)) / amplitude;
        q.worstGainDb = juce::jmax(q.worstGainDb, std::abs(20.0 * std::log10(gain)));
        q.worstRejectionDb = juce::jmin(q.worstRejectionDb,
                                        db(amplitude * amplitude / 2.0 / bandPower(y, targetRate, 0.0, bandHz)));
    }
    return q;
}

/** 16 tones at once, log-spaced to the passband edge. */
Quality multiTone(const Convert& convert, double targetRate, double passbandHz, double bandHz)
{
    std::vector<Tone> tones;
    double signalPower = 0.0;
    for (int k = 0; k < 16; ++k)
    {
        const double hz = binAligned(25.0 * std::pow(passbandHz * 0.995 / 25.0, k / 15.0), targetRate);
        tones.push_back({ hz, 0.05, 0.7 * k });
        signalPower += 0.05 * 0.05 / 2.0;
    }
    auto y = convert(tones);

    Quality q;
    for (const auto& tone : tones)
    {
        const double gain = removeTone(y, binOf(tone.hz, targetRate)) / tone.amplitude;
        q.worstGainDb = juce::jmax(q.worstGainDb, std::abs(20.0 * std::log10(gain)));
    }
    q.worstRejectionDb = db(signalPower / bandPower(y, targetRate, 0.0, bandHz));
    return q;
}

/** Downsampling: tones between the stopband and the source Nyquist, which must not
 *  appear in the checked band. Returns the smallest attenuation, dB. */
double stopbandRejection(const Convert& convert, double sourceRate, double targetRate,
                         double stopbandHz, double bandHz)
{
    double worst = 1e9;
    for (const double fraction : { 0.0, 0.25, 0.5, 0.9 })
    {
        const double hz = binAligned(stopbandHz + 50.0 + fraction * (0.5 * sourceRate - stopbandHz - 100.0), targetRate);
        const auto y = convert({ { hz, 0.5, 1.1 } });
        worst = juce::jmin(worst, db(0.125 / bandPower(y, targetRate, 0.0, bandHz)));
    }
    return worst;
}

struct Thresholds
{
    double flatnessDb;     // |gain| deviation, 20 Hz .. passband edge
    double rejectionDb;    // tone-to-residual in the checked band
};

// The design targets: best = 120 dB Kaiser, realtime = 96 dB. Measured on Linux x86-64
// (worst case over the four ratios): best flat to 9e-6 dB, rejection >= 125 dB (stopband;
// 134 dB in band); realtime flat to 1.5e-4 dB, rejection >= 100 dB (stopband; 112 dB in
// band). Float rounding floors the residual near -135 dB.
constexpr Thresholds BEST_LIMITS     { 0.0001, 120.0 };
constexpr Thresholds REALTIME_LIMITS { 0.001, 96.0 };

struct RatePair
{
    double source, target;
};

void checkQuality(const RatePair& rates, ConversionQuality quality)
{
    const SampleRateConverter converter(rates.source, rates.target, quality);
    const auto& limits = quality == ConversionQuality::best ? BEST_LIMITS : REALTIME_LIMITS;
    const double band = checkedBandHz(quality, rates.target);
    const Convert convert = [&](const std::vector<Tone>& tones) { return convertTones(converter, rates.source, tones); };

    const auto swept = sweep(convert, rates.target, converter.getPassbandHz(), band);
    const auto multi = multiTone(convert, rates.target, converter.getPassbandHz(), band);

    INFO(rates.source << " -> " << rates.target << " Hz, "
         << (quality == ConversionQuality::best ? "best" : "realtime") << " tier: "
         << converter.getNumTaps() << " taps, " << (converter.hasExactPhases() ? "exact" : "interpolated")
         << " phases, passband " << converter.getPassbandHz() << " Hz, checked band 0-" << band << " Hz");
    INFO("swept sine: flatness +/-" << swept.worstGainDb << " dB, rejection " << swept.worstRejectionDb << " dB");
    INFO("multi-tone: flatness +/-" << multi.worstGainDb << " dB, rejection " << multi.worstRejectionDb << " dB");

    CHECK(converter.getPassbandHz() >= juce::jmin(20000.0, 0.5 * juce::jmin(rates.source, rates.target) * 20.0 / 22.05) - 1e-6);
    CHECK(swept.worstGainDb <= limits.flatnessDb);
    CHECK(multi.worstGainDb <= limits.flatnessDb);
    CHECK(swept.worstRejectionDb >= limits.rejectionDb);
    CHECK(multi.worstRejectionDb >= limits.rejectionDb);

    if (converter.getStopbandHz() < 0.5 * rates.source - 200.0)   // anything above it to reject
    {
        const double stop = stopbandRejection(convert, rates.source, rates.target, converter.getStopbandHz(), band);
        INFO("stopband (" << converter.getStopbandHz() << " Hz .. " << rates.source / 2 << " Hz): " << stop << " dB");
        CHECK(stop >= limits.rejectionDb);
    }
}

const std::vector<RatePair> QUALITY_RATES {
    { 44100.0, 48000.0 },   // fixed 160/147, the common case
    { 48000.0, 44100.0 },
    { 96000.0, 44100.0 },   // general exact path, 4:1-ish decimation
    { 47952.0, 44100.0 },   // 48 kHz pull-down: no exact table (L = 1225), interpolated rows
};

/** Deterministic noise in [-0.5, 0.5). */
float noise(juce::int64 frame, juce::uint32 seed)
{
    auto x = static_cast<juce::uint32>(frame) * 2654435761u ^ seed * 69069u;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x >> 15;
    return static_cast<float>(x & 0xFFFFFFu) / 16777216.0f - 0.5f;
}

} // namespace

// Recorded on Linux x86-64 (GCC); see "bit-identical to the recorded reference".
constexpr uint64_t FLAM_RESAMPLER_HASH_UP_BEST = 0x53ae3f2dfaa80fd6ull;
constexpr uint64_t FLAM_RESAMPLER_HASH_UP_REALTIME = 0xb653b5e838672583ull;
constexpr uint64_t FLAM_RESAMPLER_HASH_DOWN_BEST = 0x26c859d4baf8de08ull;
constexpr uint64_t FLAM_RESAMPLER_HASH_ODD_BEST = 0xc92e05761736c710ull;

// ---------------------------------------------------------------------------

TEST_CASE("RateRatio is exact and reduced", "[resampler]")
{
    const auto up = RateRatio::between(44100.0, 48000.0);
    REQUIRE(up.sourceFrames == 147);
    REQUIRE(up.targetFrames == 160);
    REQUIRE(RateRatio::between(48000.0, 44100.0).sourceFrames == 160);
    REQUIRE(RateRatio::between(96000.0, 44100.0).targetFrames == 147);
    REQUIRE(RateRatio::between(44100.0, 44100.0).isUnity());

    // Same duration: ceil(frames * L / M).
    REQUIRE(up.targetLengthOf(147) == 160);
    REQUIRE(up.targetLengthOf(148) == 162);
    REQUIRE(up.targetLengthOf(44100) == 48000);
    REQUIRE(up.targetLengthOf(1) == 2);
    REQUIRE(RateRatio::between(48000.0, 44100.0).targetLengthOf(48000) == 44100);
}

TEST_CASE("Converter quality: best tier", "[resampler][quality]")
{
    for (const auto& rates : QUALITY_RATES)
        checkQuality(rates, ConversionQuality::best);
}

TEST_CASE("Converter quality: realtime tier", "[resampler][quality]")
{
    for (const auto& rates : QUALITY_RATES)
        checkQuality(rates, ConversionQuality::realtime);
}

TEST_CASE("Extreme ratios: full design up to 384 kHz, a stated attenuation beyond MAX_TAPS", "[resampler][quality]")
{
    // 384 -> 44.1 kHz needs about 1464 best-tier taps: inside MAX_TAPS, so the design holds.
    const SampleRateConverter c384(384000.0, 44100.0, ConversionQuality::best);
    INFO("384 -> 44.1 kHz: " << c384.getNumTaps() << " taps");
    CHECK(c384.getNumTaps() >= 1464);
    CHECK(c384.getNumTaps() <= SampleRateConverter::MAX_TAPS);
    CHECK(c384.getAchievedAttenuationDb() == c384.getDesignAttenuationDb());
    checkQuality({ 384000.0, 44100.0 }, ConversionQuality::best);

    // 768 -> 22.05 kHz would need about 5850: clamped, and the window is redesigned for
    // the attenuation MAX_TAPS can reach, which the stopband then meets.
    const SampleRateConverter c768(768000.0, 22050.0, ConversionQuality::best);
    REQUIRE(c768.getNumTaps() == SampleRateConverter::MAX_TAPS);
    const double achieved = c768.getAchievedAttenuationDb();
    CHECK(achieved < c768.getDesignAttenuationDb());
    CHECK(achieved > 80.0);
    const Convert convert = [&](const std::vector<Tone>& tones) { return convertTones(c768, 768000.0, tones); };
    const double stop = stopbandRejection(convert, 768000.0, 22050.0, c768.getStopbandHz(), 11025.0);
    INFO("768 -> 22.05 kHz: achieved " << achieved << " dB (design " << c768.getDesignAttenuationDb()
                                       << " dB), stopband rejection " << stop << " dB");
    CHECK(stop >= achieved - 3.0);
}

TEST_CASE("Conversion is identical however it is chunked", "[resampler]")
{
    for (const auto& rates : QUALITY_RATES)
        for (const auto quality : { ConversionQuality::realtime, ConversionQuality::best })
        {
            const SampleRateConverter converter(rates.source, rates.target, quality);
            constexpr int TOTAL = 6000;
            const auto range = converter.getSourceRange(0, TOTAL);
            std::vector<float> source(static_cast<size_t>(range.getLength()));
            for (size_t i = 0; i < source.size(); ++i)
                source[i] = noise(range.getStart() + static_cast<juce::int64>(i), 9);

            std::vector<float> whole(TOTAL), pieces(TOTAL);
            const float* in[] = { source.data() };
            float* out[] = { whole.data() };
            converter.process(in, range.getStart(), 1, 0, TOTAL, out);

            // Odd chunk sizes, each from its own (minimal) source span.
            int done = 0;
            for (int chunk = 1; done < TOTAL; chunk = chunk * 3 + 1)
            {
                const int count = juce::jmin(chunk, TOTAL - done);
                const auto sub = converter.getSourceRange(done, count);
                const float* subIn[] = { source.data() + (sub.getStart() - range.getStart()) };
                float* subOut[] = { pieces.data() + done };
                converter.process(subIn, sub.getStart(), 1, done, count, subOut);
                done += count;
            }
            INFO(rates.source << " -> " << rates.target);
            REQUIRE(pieces == whole);
        }
}

TEST_CASE("Conversion output is bit-identical to the recorded reference", "[resampler][determinism]")
{
    // FNV-1a over the output bits for fixed noise. The tables use only IEEE basic
    // operations and sqrt, the dot product has a fixed order, and contraction is off, so
    // every platform must produce these bits. A mismatch means a build made the
    // converter non-deterministic (FMA contraction, fast-math, reordered sums).
    auto hashOf = [](double sourceRate, double targetRate, ConversionQuality quality)
    {
        const SampleRateConverter converter(sourceRate, targetRate, quality);
        constexpr int TOTAL = 4096;
        const auto range = converter.getSourceRange(0, TOTAL);
        std::vector<float> source(static_cast<size_t>(range.getLength()));
        for (size_t i = 0; i < source.size(); ++i)
            source[i] = noise(range.getStart() + static_cast<juce::int64>(i), 77);
        std::vector<float> out(TOTAL);
        const float* in[] = { source.data() };
        float* dest[] = { out.data() };
        converter.process(in, range.getStart(), 1, 0, TOTAL, dest);

        uint64_t hash = 14695981039346656037ull;
        for (const float v : out)
        {
            uint32_t bits;
            std::memcpy(&bits, &v, sizeof(bits));
            for (int b = 0; b < 4; ++b)
            {
                hash ^= (bits >> (8 * b)) & 0xFFu;
                hash *= 1099511628211ull;
            }
        }
        return hash;
    };

    const uint64_t upBest = hashOf(44100.0, 48000.0, ConversionQuality::best);
    const uint64_t upRealtime = hashOf(44100.0, 48000.0, ConversionQuality::realtime);
    const uint64_t downBest = hashOf(48000.0, 44100.0, ConversionQuality::best);
    const uint64_t oddBest = hashOf(47952.0, 44100.0, ConversionQuality::best);
    INFO(std::hex << "0x" << upBest << " 0x" << upRealtime << " 0x" << downBest << " 0x" << oddBest);
    REQUIRE(upBest == hashOf(44100.0, 48000.0, ConversionQuality::best));   // run to run
    REQUIRE(upBest == FLAM_RESAMPLER_HASH_UP_BEST);
    REQUIRE(upRealtime == FLAM_RESAMPLER_HASH_UP_REALTIME);
    REQUIRE(downBest == FLAM_RESAMPLER_HASH_DOWN_BEST);
    REQUIRE(oddBest == FLAM_RESAMPLER_HASH_ODD_BEST);
}

// ---- Benchmarks (hidden: run with "[.benchmark]") ------------------------------------------

namespace {

/** Throughput of `convert` on 13 channels, in source frames per second of one core. */
double sourceFramesPerSecond(const std::function<void(int numChannels, int targetFrames)>& convert,
                             double sourceRate, double targetRate)
{
    constexpr int CHANNELS = 13, TARGET_FRAMES = 1 << 16;
    convert(CHANNELS, TARGET_FRAMES);   // warm up
    int runs = 0;
    const auto start = std::chrono::steady_clock::now();
    std::chrono::duration<double> elapsed{};
    do
    {
        convert(CHANNELS, TARGET_FRAMES);
        ++runs;
        elapsed = std::chrono::steady_clock::now() - start;
    } while (elapsed.count() < 1.0);
    return runs * TARGET_FRAMES * (sourceRate / targetRate) / elapsed.count();
}

} // namespace

TEST_CASE("Converter throughput per tier", "[.benchmark][resampler]")
{
    for (const auto& rates : { RatePair{ 44100.0, 48000.0 }, RatePair{ 48000.0, 44100.0 },
                               RatePair{ 96000.0, 44100.0 }, RatePair{ 47952.0, 44100.0 } })
        for (const auto quality : { ConversionQuality::realtime, ConversionQuality::best })
        {
            const SampleRateConverter converter(rates.source, rates.target, quality);
            std::vector<std::vector<float>> source(13), dest(13);
            const double rate = sourceFramesPerSecond([&](int channels, int frames)
            {
                const auto range = converter.getSourceRange(0, frames);
                std::vector<const float*> in;
                std::vector<float*> out;
                for (int ch = 0; ch < channels; ++ch)
                {
                    auto& s = source[static_cast<size_t>(ch)];
                    if (s.size() != static_cast<size_t>(range.getLength()))
                    {
                        s.resize(static_cast<size_t>(range.getLength()));
                        for (size_t i = 0; i < s.size(); ++i)
                            s[i] = noise(static_cast<juce::int64>(i), static_cast<juce::uint32>(ch));
                    }
                    dest[static_cast<size_t>(ch)].resize(static_cast<size_t>(frames));
                    in.push_back(s.data());
                    out.push_back(dest[static_cast<size_t>(ch)].data());
                }
                converter.process(in.data(), range.getStart(), channels, 0, frames, out.data());
            }, rates.source, rates.target);

            WARN(rates.source << " -> " << rates.target << " "
                 << (quality == ConversionQuality::best ? "best    " : "realtime") << ": "
                 << converter.getNumTaps() << " taps, table " << converter.getTableBytes() / 1024 << " KiB, "
                 << rate / 1e6 << " M source frames/s/core (13 ch) = "
                 << rate / rates.source << " voice-seconds per second");
        }
}

TEST_CASE("JUCE interpolators, measured the same way", "[.benchmark][resampler]")
{
    // JUCE's GenericInterpolator: per-channel state, latency, no anti-alias cutoff when
    // downsampling (the kernel's cutoff is the source Nyquist). Fitted per tone, so
    // latency does not count against them.
    struct Candidate
    {
        const char* name;
        std::function<std::vector<double>(const std::vector<Tone>&, double, double)> convert;
    };

    auto runJuce = [](auto interpolator, const std::vector<Tone>& tones, double sourceRate, double targetRate)
    {
        const double speed = sourceRate / targetRate;
        const int total = static_cast<int>(WINDOW_START) + N;
        const auto source = sampleTones(tones, sourceRate, { 0, static_cast<juce::int64>(total * speed) + 1024 });
        std::vector<float> out(static_cast<size_t>(total));
        interpolator.reset();
        interpolator.process(speed, source.data(), out.data(), total);
        return std::vector<double>(out.begin() + WINDOW_START, out.end());
    };

    const std::vector<Candidate> candidates {
        { "juce::Interpolators::Lagrange", [&](const auto& t, double s, double d) { return runJuce(juce::Interpolators::Lagrange{}, t, s, d); } },
        { "juce::Interpolators::WindowedSinc", [&](const auto& t, double s, double d) { return runJuce(juce::Interpolators::WindowedSinc{}, t, s, d); } },
        { "flam realtime", [](const auto& t, double s, double d) { return convertTones(SampleRateConverter(s, d, ConversionQuality::realtime), s, t); } },
        { "flam best", [](const auto& t, double s, double d) { return convertTones(SampleRateConverter(s, d, ConversionQuality::best), s, t); } },
    };

    for (const auto& rates : { RatePair{ 44100.0, 48000.0 }, RatePair{ 48000.0, 44100.0 } })
        for (const auto& candidate : candidates)
        {
            const Convert convert = [&](const std::vector<Tone>& tones) { return candidate.convert(tones, rates.source, rates.target); };
            const auto audible = sweep(convert, rates.target, 20000.0, 20000.0);
            const auto whole = sweep(convert, rates.target, 20000.0, rates.target / 2.0);
            WARN(candidate.name << ", " << rates.source << " -> " << rates.target
                 << ": flatness to 20 kHz +/-" << audible.worstGainDb << " dB, rejection 0-20 kHz "
                 << audible.worstRejectionDb << " dB, whole band " << whole.worstRejectionDb << " dB");
        }

    // Throughput, 13 channels, 44.1 -> 48 kHz.
    auto juceRate = [](auto prototype)
    {
        std::vector<decltype(prototype)> interpolators(13);
        std::vector<float> source(70000), out(1 << 16);
        for (size_t i = 0; i < source.size(); ++i)
            source[i] = noise(static_cast<juce::int64>(i), 3);
        return sourceFramesPerSecond([&](int channels, int frames)
        {
            for (int ch = 0; ch < channels; ++ch)
            {
                interpolators[static_cast<size_t>(ch)].reset();
                interpolators[static_cast<size_t>(ch)].process(44100.0 / 48000.0, source.data(), out.data(), frames);
            }
        }, 44100.0, 48000.0);
    };
    WARN("juce Lagrange 44.1 -> 48: " << juceRate(juce::Interpolators::Lagrange{}) / 1e6 << " M source frames/s/core (13 ch)");
    WARN("juce WindowedSinc 44.1 -> 48: " << juceRate(juce::Interpolators::WindowedSinc{}) / 1e6 << " M source frames/s/core (13 ch)");
}
