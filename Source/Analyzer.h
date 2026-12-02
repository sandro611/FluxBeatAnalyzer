#pragma once
#include <array>
#include <vector>
#include <cmath>
#include <algorithm>
#include <juce_dsp/juce_dsp.h>

// Drum beat analysis: band-wise spectral flux onset detection, simple drum classification
// (kick / snare / closed hat / open hat / tom) and tempo estimation by autocorrelation.
namespace beat
{
    enum Cls { Kick = 0, Snare = 1, ClosedHat = 2, OpenHat = 3, Tom = 4, numClasses = 5 };

    // analysis bands: 0 low (kick), 1 low-mid (toms), 2 mid (snare / clap), 3 high (hats)
    struct Hit { double time; int cls; int velocity; };

    struct Features
    {
        double sampleRate = 44100.0;
        double duration = 0.0;
        int fftSize = 2048, hop = 256, numFrames = 0;
        std::array<std::vector<float>, 4> flux;     // onset strength per band, normalised so the strongest = 1
        std::array<std::vector<float>, 4> energy;   // linear band energy per frame
        std::vector<float> env;                     // combined onset envelope (used for tempo)
        double detectedBpm = 120.0;
        bool valid = false;

        double dt() const { return (double) hop / sampleRate; }
        double frameTime (int n) const { return std::max (0.0, (double) n * hop - hop * 0.5) / sampleRate; }
    };

    struct PickParams
    {
        std::array<float, 4> sens { 0.5f, 0.5f, 0.5f, 0.4f };            // kick, snare, hat, tom
        std::array<bool, 5> enabled { true, true, true, true, true };    // per class
    };

    //==========================================================================
    inline void analyse (const std::vector<float>& mono, double sr, Features& f)
    {
        f = Features();
        f.sampleRate = sr;
        f.duration = (double) mono.size() / sr;
        if (mono.size() < 2048) return;

        float peak = 0.0f;
        for (float s : mono) peak = std::max (peak, std::abs (s));
        if (peak < 1.0e-5f) return;
        const float gain = 1.0f / peak;

        f.fftSize = sr > 60000.0 ? 4096 : 2048;
        f.hop = f.fftSize / 8;
        const int N = f.fftSize, hop = f.hop;
        const int order = (N == 4096) ? 12 : 11;
        const int nyq = N / 2;
        const int numSamples = (int) mono.size();
        f.numFrames = numSamples / hop + 1;          // frame n is centred on sample n * hop

        juce::dsp::FFT fft (order);

        std::vector<float> window ((size_t) N);
        for (int i = 0; i < N; ++i)
            window[(size_t) i] = 0.5f - 0.5f * std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) N);

        const double binHz = sr / (double) N;
        auto bin = [&] (double hz) { return juce::jlimit (1, nyq - 1, (int) std::lround (hz / binHz)); };
        const int edges[5] = { bin (30.0), bin (130.0), bin (450.0), bin (6000.0), bin (std::min (16000.0, sr * 0.45)) };

        int lo[4], hi[4];
        for (int b = 0; b < 4; ++b)
        {
            lo[b] = edges[b];
            hi[b] = std::min (nyq, std::max (edges[b + 1], edges[b] + 1));
        }

        for (auto& v : f.flux)   v.assign ((size_t) f.numFrames, 0.0f);
        for (auto& v : f.energy) v.assign ((size_t) f.numFrames, 0.0f);

        std::vector<float> buf ((size_t) N * 2, 0.0f);
        std::vector<float> prev ((size_t) nyq + 1, 0.0f), cur ((size_t) nyq + 1, 0.0f);
        const float magScale = 1.0f / (0.25f * (float) N);   // a full-scale sine ~ 1.0

        for (int n = 0; n < f.numFrames; ++n)
        {
            const int start = n * hop - N / 2;
            for (int i = 0; i < N; ++i)
            {
                const int idx = start + i;
                const float s = (idx >= 0 && idx < numSamples) ? mono[(size_t) idx] * gain : 0.0f;
                buf[(size_t) i] = s * window[(size_t) i];
            }
            std::fill (buf.begin() + N, buf.end(), 0.0f);

            fft.performFrequencyOnlyForwardTransform (buf.data(), true);

            for (int k = 0; k <= nyq; ++k)
                cur[(size_t) k] = std::log1p (buf[(size_t) k] * magScale * 100.0f);

            for (int b = 0; b < 4; ++b)
            {
                float fl = 0.0f, en = 0.0f;
                for (int k = lo[b]; k < hi[b]; ++k)
                {
                    fl += std::max (0.0f, cur[(size_t) k] - prev[(size_t) k]);
                    en += buf[(size_t) k] * magScale;
                }
                f.flux[(size_t) b][(size_t) n] = (n == 0) ? 0.0f : fl;
                f.energy[(size_t) b][(size_t) n] = en;
            }

            std::swap (prev, cur);
        }

        // normalise every band to its own strongest onset (with a floor so that pure noise stays small)
        for (int b = 0; b < 4; ++b)
        {
            auto& fl = f.flux[(size_t) b];
            const float floorValue = 0.25f * (float) (hi[b] - lo[b]);
            const float ref = std::max (*std::max_element (fl.begin(), fl.end()), floorValue);
            for (auto& v : fl) v /= ref;
        }

        f.valid = true;
    }

    //==========================================================================
    inline void estimateTempo (Features& f)
    {
        const int n = f.numFrames;
        if (! f.valid || n < 64) return;

        f.env.assign ((size_t) n, 0.0f);
        static const float w[4] = { 1.0f, 0.4f, 0.8f, 0.4f };
        for (int b = 0; b < 4; ++b)
            for (int i = 0; i < n; ++i)
                f.env[(size_t) i] += w[b] * f.flux[(size_t) b][(size_t) i];

        // remove the slow trend
        const double dt = f.dt();
        const int r = std::max (2, (int) std::lround (0.15 / dt));
        std::vector<float> e ((size_t) n);
        std::vector<double> pre ((size_t) n + 1, 0.0);
        for (int i = 0; i < n; ++i) pre[(size_t) i + 1] = pre[(size_t) i] + f.env[(size_t) i];
        for (int i = 0; i < n; ++i)
        {
            const int a = std::max (0, i - r), b = std::min (n, i + r + 1);
            const float mean = (float) ((pre[(size_t) b] - pre[(size_t) a]) / (double) (b - a));
            e[(size_t) i] = std::max (0.0f, f.env[(size_t) i] - mean);
        }

        const int lagMin = std::max (2, (int) std::floor (60.0 / 190.0 / dt));
        const int lagMax = (int) std::ceil (60.0 / 70.0 / dt);
        const int maxLag = std::min (n - 2, lagMax * 4);
        if (lagMin >= maxLag / 2 || lagMax >= n / 2) return;

        std::vector<double> ac ((size_t) maxLag + 1, 0.0);
        for (int l = 1; l <= maxLag; ++l)
        {
            double s = 0.0;
            for (int i = 0; i + l < n; ++i) s += (double) e[(size_t) i] * (double) e[(size_t) (i + l)];
            ac[(size_t) l] = s / (double) (n - l);
        }

        auto at = [&] (int l) { return (l >= 1 && l <= maxLag) ? ac[(size_t) l] : 0.0; };
        auto score = [&] (int l) { return at (l) + 0.5 * at (2 * l) + 0.25 * at (4 * l); };

        double best = -1.0;
        int bestLag = -1;
        for (int l = lagMin; l <= std::min (lagMax, maxLag); ++l)
            if (score (l) > best) { best = score (l); bestLag = l; }

        if (bestLag < 0 || best <= 0.0) return;

        double lag = (double) bestLag;
        if (bestLag > lagMin && bestLag < lagMax)
        {
            const double y0 = score (bestLag - 1), y1 = score (bestLag), y2 = score (bestLag + 1);
            const double den = y0 - 2.0 * y1 + y2;
            if (std::abs (den) > 1.0e-12)
                lag += juce::jlimit (-0.5, 0.5, 0.5 * (y0 - y2) / den);
        }

        double bpm = 60.0 / (lag * dt);
        while (bpm < 80.0)  bpm *= 2.0;
        while (bpm > 175.0) bpm *= 0.5;
        f.detectedBpm = bpm;
    }

    //==========================================================================
    inline std::vector<Hit> pickHits (const Features& f, const PickParams& p)
    {
        std::vector<Hit> hits;
        if (! f.valid || f.numFrames < 8) return hits;

        const int n = f.numFrames;
        const double dt = f.dt();

        struct Cand { int frame; int cls; float strength; };
        std::vector<Cand> cands;

        // band, class, sensitivity index, refractory time, dominance factor, bands to compare against
        struct Def { int band, cls, sensIdx; double refractory; float dom; int others[3]; };
        const Def defs[4] = {
            { 0, Kick,      0, 0.06, 0.50f, { 1, 2, 3 } },
            { 2, Snare,     1, 0.05, 0.60f, { 0, 1, 3 } },
            { 3, ClosedHat, 2, 0.03, 0.85f, { 0, 2, 2 } },
            { 1, Tom,       3, 0.06, 0.90f, { 0, 2, 3 } }
        };

        const int R = std::max (4, (int) std::lround (0.25 / dt));

        for (const auto& d : defs)
        {
            const auto& fl = f.flux[(size_t) d.band];
            const float sens = juce::jlimit (0.0f, 1.0f, p.sens[(size_t) d.sensIdx]);
            const float minThr = 0.5f * std::pow (1.0f - sens, 1.5f) + 0.03f;
            const int refr = std::max (1, (int) std::lround (d.refractory / dt));

            std::vector<double> pre ((size_t) n + 1, 0.0);
            for (int i = 0; i < n; ++i) pre[(size_t) i + 1] = pre[(size_t) i] + fl[(size_t) i];

            int last = -1000000;

            for (int i = 1; i < n - 1; ++i)
            {
                const int a = std::max (0, i - R), b = std::min (n, i + R + 1);
                const float localMean = (float) ((pre[(size_t) b] - pre[(size_t) a]) / (double) (b - a));
                if (fl[(size_t) i] <= minThr + localMean) continue;

                bool isPeak = true;
                for (int j = std::max (0, i - 3); j <= std::min (n - 1, i + 3); ++j)
                    if (fl[(size_t) j] > fl[(size_t) i]) { isPeak = false; break; }
                if (! isPeak || i - last < refr) continue;

                // this band has to be close to the strongest competing band at this moment
                float strongest = 0.0f;
                for (int o : d.others)
                    for (int j = std::max (0, i - 2); j <= std::min (n - 1, i + 2); ++j)
                        strongest = std::max (strongest, f.flux[(size_t) o][(size_t) j]);
                if (fl[(size_t) i] < d.dom * strongest) continue;

                last = i;
                cands.push_back ({ i, d.cls, fl[(size_t) i] });
            }
        }

        std::sort (cands.begin(), cands.end(), [] (const Cand& a, const Cand& b) { return a.frame < b.frame; });

        const auto& hatE = f.energy[3];

        for (size_t c = 0; c < cands.size(); ++c)
        {
            int cls = cands[c].cls;
            const int fr = cands[c].frame;

            if (cls == ClosedHat)   // decide open or closed from how long the hat rings
            {
                int nextHat = -1;
                for (size_t d = c + 1; d < cands.size(); ++d)
                    if (cands[d].cls == ClosedHat) { nextHat = cands[d].frame; break; }

                const bool tooClose = nextHat >= 0 && (nextHat - fr) < (int) std::lround (0.09 / dt);
                if (! tooClose)
                {
                    float peakE = 0.0f, tailE = 0.0f;
                    int cnt = 0;
                    for (int j = std::max (0, fr - 1); j <= std::min (n - 1, fr + 2); ++j)
                        peakE = std::max (peakE, hatE[(size_t) j]);

                    const int t0 = fr + (int) std::lround (0.025 / dt), t1 = fr + (int) std::lround (0.05 / dt);
                    for (int j = t0; j <= t1 && j < n; ++j) { tailE += hatE[(size_t) j]; ++cnt; }

                    if (cnt > 0 && peakE > 0.0f && tailE / (float) cnt > 0.5f * peakE)
                        cls = OpenHat;
                }
            }

            if (! p.enabled[(size_t) cls]) continue;

            const float s = juce::jlimit (0.0f, 1.2f, cands[c].strength) / 1.2f;
            const int vel = juce::jlimit (35, 127, (int) (40.0f + 87.0f * std::pow (s, 0.6f)));
            hits.push_back ({ f.frameTime (fr), cls, vel });
        }

        return hits;
    }
}
