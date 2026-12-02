#include "PluginProcessor.h"
#include "PluginEditor.h"

namespace
{
    const char* const noteIds[5] = { "noteKick", "noteSnare", "noteHat", "noteOpen", "noteTom" };
    const char* const onIds[5]   = { "onKick", "onSnare", "onHat", "onOpen", "onTom" };
    const char* const sensIds[4] = { "sensKick", "sensSnare", "sensHat", "sensTom" };
    const int defaultNotes[5]    = { 36, 38, 42, 46, 45 };
    const char* const classNames[5] = { "Kick", "Snare", "Closed Hat", "Open Hat", "Tom" };

    // If the sample is a clean loop, its length tells the tempo more precisely than the audio analysis.
    double snapTempoToLoop (double bpm, double seconds)
    {
        for (int step : { 4, 2, 1 })
        {
            const double beats = std::round (seconds * bpm / 60.0 / step) * step;
            if (beats < step) continue;

            const double snapped = 60.0 * beats / seconds;
            if (std::abs (snapped - bpm) / bpm < 0.03) return snapped;
        }
        return bpm;
    }
}

//==============================================================================
juce::AudioProcessorValueTreeState::ParameterLayout BeatToMidiProcessor::createLayout()
{
    using namespace juce;
    std::vector<std::unique_ptr<RangedAudioParameter>> p;

    auto fl = [] (float lo, float hi) { return NormalisableRange<float> (lo, hi); };

    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { sensIds[0], 1 }, "Kick Sensitivity", fl (0.f, 1.f), 0.5f));
    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { sensIds[1], 1 }, "Snare Sensitivity", fl (0.f, 1.f), 0.5f));
    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { sensIds[2], 1 }, "Hat Sensitivity", fl (0.f, 1.f), 0.5f));
    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { sensIds[3], 1 }, "Tom Sensitivity", fl (0.f, 1.f), 0.4f));

    for (int i = 0; i < 5; ++i)
        p.push_back (std::make_unique<AudioParameterBool> (ParameterID { onIds[i], 1 }, String (classNames[i]) + " On", true));
    for (int i = 0; i < 5; ++i)
        p.push_back (std::make_unique<AudioParameterInt> (ParameterID { noteIds[i], 1 }, String (classNames[i]) + " Note", 0, 127, defaultNotes[i]));

    p.push_back (std::make_unique<AudioParameterChoice> (ParameterID { "quant", 1 }, "Quantize",
        StringArray { "Off", "1/8", "1/16", "1/32", "1/8 Triplet", "1/16 Triplet", "1/32 Triplet" }, 2));
    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "qStrength", 1 }, "Quantize Strength", fl (0.f, 1.f), 1.0f));
    p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "autoBpm", 1 }, "Auto Tempo", true));
    p.push_back (std::make_unique<AudioParameterFloat> (ParameterID { "bpm", 1 }, "Manual Tempo", fl (40.f, 300.f), 120.0f));
    p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "snapLoop", 1 }, "Snap Tempo To Loop Length", true));
    p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "align", 1 }, "Start At First Hit", true));
    p.push_back (std::make_unique<AudioParameterInt> (ParameterID { "channel", 1 }, "MIDI Channel", 1, 16, 10));
    p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "embedTempo", 1 }, "Embed Tempo In MIDI File", false));
    p.push_back (std::make_unique<AudioParameterBool> (ParameterID { "playMidi", 1 }, "Play MIDI With Host Transport", true));

    return { std::make_move_iterator (p.begin()), std::make_move_iterator (p.end()) };
}

//==============================================================================
BeatToMidiProcessor::BeatToMidiProcessor()
    : AudioProcessor (BusesProperties().withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "STATE", createLayout())
{
    pPlayMidi = apvts.getRawParameterValue ("playMidi");
    pChannel  = apvts.getRawParameterValue ("channel");
    for (int i = 0; i < 5; ++i)
        pNote[(size_t) i] = apvts.getRawParameterValue (noteIds[i]);

    // everything that changes the detected notes triggers a (cheap) re-pick
    for (auto* id : sensIds) apvts.addParameterListener (id, this);
    for (auto* id : onIds)   apvts.addParameterListener (id, this);
    for (auto* id : noteIds) apvts.addParameterListener (id, this);
    for (auto* id : { "quant", "qStrength", "autoBpm", "bpm", "snapLoop", "align" })
        apvts.addParameterListener (id, this);

    startTimerHz (15);
}

BeatToMidiProcessor::~BeatToMidiProcessor()
{
    stopTimer();
    for (auto* id : sensIds) apvts.removeParameterListener (id, this);
    for (auto* id : onIds)   apvts.removeParameterListener (id, this);
    for (auto* id : noteIds) apvts.removeParameterListener (id, this);
    for (auto* id : { "quant", "qStrength", "autoBpm", "bpm", "snapLoop", "align" })
        apvts.removeParameterListener (id, this);
}

void BeatToMidiProcessor::prepareToPlay (double, int) { wasPlayingMidi = false; }

bool BeatToMidiProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
}

double BeatToMidiProcessor::quantGridBeats (int index)
{
    static const double grids[7] = { 0.0, 0.5, 0.25, 0.125, 1.0 / 3.0, 1.0 / 6.0, 1.0 / 12.0 };
    return grids[juce::jlimit (0, 6, index)];
}

//==============================================================================
bool BeatToMidiProcessor::loadSampleFile (const juce::File& file)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();

    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
    if (reader == nullptr) return false;

    const double sr = reader->sampleRate;
    const int len = (int) std::min<juce::int64> (reader->lengthInSamples, (juce::int64) (sr * 90.0));   // max 90 s
    if (len < 4096 || sr < 8000.0) return false;

    auto data = std::make_shared<SampleData>();
    data->sampleRate = sr;
    data->audio.setSize (reader->numChannels >= 2 ? 2 : 1, len);
    reader->read (&data->audio, 0, len, 0, true, true);

    std::vector<float> mono ((size_t) len, 0.0f);
    const int chs = data->audio.getNumChannels();
    for (int c = 0; c < chs; ++c)
    {
        const float* src = data->audio.getReadPointer (c);
        for (int i = 0; i < len; ++i) mono[(size_t) i] += src[i] / (float) chs;
    }

    beat::analyse (mono, sr, features);
    if (! features.valid) return false;
    beat::estimateTempo (features);

    // waveform overview
    const int buckets = 2048;
    thumb.assign ((size_t) buckets, 0.0f);
    for (int i = 0; i < len; ++i)
    {
        const size_t b = (size_t) ((juce::int64) i * buckets / len);
        thumb[b] = std::max (thumb[b], std::abs (mono[(size_t) i]));
    }

    {
        const juce::SpinLock::ScopedLockType lock (sampleLock);
        sample = data;
    }

    previewPlaying = false;
    previewPos = 0.0;
    previewRate = sr;
    sampleName = file.getFileName();
    samplePath = file.getFullPathName();

    rebuild();
    return true;
}

//==============================================================================
void BeatToMidiProcessor::rebuild()
{
    hits.clear();
    notes.clear();
    alignOffset = 0.0;

    if (! features.valid)
    {
        publishPlayNotes();
        return;
    }

    beat::PickParams pp;
    for (int i = 0; i < 4; ++i) pp.sens[(size_t) i] = apvts.getRawParameterValue (sensIds[i])->load();
    for (int i = 0; i < 5; ++i) pp.enabled[(size_t) i] = apvts.getRawParameterValue (onIds[i])->load() > 0.5f;

    hits = beat::pickHits (features, pp);

    // start the loop at the first kick/snare (or first hit)
    if (apvts.getRawParameterValue ("align")->load() > 0.5f && ! hits.empty())
    {
        alignOffset = hits.front().time;
        for (const auto& h : hits)
            if (h.cls == beat::Kick || h.cls == beat::Snare) { alignOffset = h.time; break; }
    }

    const double usable = std::max (0.1, features.duration - alignOffset);

    const bool autoTempo = apvts.getRawParameterValue ("autoBpm")->load() > 0.5f;
    double bpm = autoTempo ? features.detectedBpm : (double) apvts.getRawParameterValue ("bpm")->load();
    if (autoTempo && apvts.getRawParameterValue ("snapLoop")->load() > 0.5f)
        bpm = snapTempoToLoop (bpm, usable);
    effectiveBpm = bpm;

    bars = juce::jlimit (1, 16, (int) std::lround (usable * bpm / 60.0 / 4.0));
    const double loopBeats = bars * 4.0;

    const double grid = quantGridBeats ((int) apvts.getRawParameterValue ("quant")->load());
    const double strength = apvts.getRawParameterValue ("qStrength")->load();

    for (const auto& h : hits)
    {
        double pos = (h.time - alignOffset) * bpm / 60.0;
        if (pos < -0.05) continue;
        pos = std::max (0.0, pos);

        if (grid > 0.0)
            pos += strength * (std::round (pos / grid) * grid - pos);

        if (pos >= loopBeats - 1.0e-6) continue;

        notes.push_back ({ pos, 0.12, juce::jlimit (0, 127, (int) pNote[(size_t) h.cls]->load()), h.velocity, h.cls });
    }

    std::sort (notes.begin(), notes.end(), [] (const MidiNote& a, const MidiNote& b) { return a.pos < b.pos; });

    // merge notes that ended up on the same grid position
    std::vector<MidiNote> merged;
    for (const auto& n : notes)
    {
        bool dup = false;
        for (auto it = merged.rbegin(); it != merged.rend() && n.pos - it->pos < 1.0e-3; ++it)
            if (it->cls == n.cls)
            {
                it->velocity = std::max (it->velocity, n.velocity);
                dup = true;
                break;
            }
        if (! dup) merged.push_back (n);
    }
    notes.swap (merged);

    publishPlayNotes();
}

void BeatToMidiProcessor::publishPlayNotes()
{
    const juce::SpinLock::ScopedLockType lock (playLock);
    playNotes = notes;
    playLoopLen = bars * 4.0;
}

//==============================================================================
void BeatToMidiProcessor::setPreviewPlaying (bool shouldPlay)
{
    if (shouldPlay) previewPos = 0.0;
    previewPlaying = shouldPlay && features.valid;
}

double BeatToMidiProcessor::getPreviewTime() const
{
    const double rate = previewRate.load();
    return rate > 0.0 ? previewPos.load() / rate : 0.0;
}

//==============================================================================
void BeatToMidiProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer& midi)
{
    juce::ScopedNoDenormals noDenormals;
    buffer.clear();
    midi.clear();

    const int numSamples = buffer.getNumSamples();

    // ---- audition the original sample through the plugin output --------------------------
    if (previewPlaying.load())
    {
        const juce::SpinLock::ScopedTryLockType lock (sampleLock);
        if (lock.isLocked() && sample != nullptr)
        {
            const auto& src = sample->audio;
            const int srcLen = src.getNumSamples();
            const double ratio = sample->sampleRate / std::max (1.0, getSampleRate());
            double pos = previewPos.load();

            for (int i = 0; i < numSamples; ++i)
            {
                if (pos >= (double) srcLen - 1.0)
                {
                    previewPlaying = false;
                    break;
                }

                const int i0 = (int) pos;
                const float frac = (float) (pos - (double) i0);

                for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
                {
                    const float* s = src.getReadPointer (juce::jmin (ch, src.getNumChannels() - 1));
                    buffer.setSample (ch, i, s[i0] * (1.0f - frac) + s[i0 + 1] * frac);
                }
                pos += ratio;
            }
            previewPos = pos;
        }
    }

    // ---- play the converted MIDI in a loop while the host transport runs -----------------
    bool playing = false;
    double startPpq = 0.0, bpm = 120.0;

    if (auto* ph = getPlayHead())
        if (auto pos = ph->getPosition())
        {
            playing = pos->getIsPlaying();
            if (auto pp = pos->getPpqPosition()) startPpq = *pp; else playing = false;
            bpm = pos->getBpm().orFallback (120.0);
        }

    const int channel = juce::jlimit (1, 16, (int) pChannel->load());

    if (! (playing && pPlayMidi->load() > 0.5f))
    {
        if (wasPlayingMidi)
        {
            for (size_t i = 0; i < 5; ++i)
                midi.addEvent (juce::MidiMessage::noteOff (channel, juce::jlimit (0, 127, (int) pNote[i]->load())), 0);
            wasPlayingMidi = false;
        }
        return;
    }
    wasPlayingMidi = true;

    if (bpm <= 0.0) bpm = 120.0;
    const double samplesPerPpq = getSampleRate() * 60.0 / bpm;
    const double endPpq = startPpq + numSamples / samplesPerPpq;

    const juce::SpinLock::ScopedTryLockType lock (playLock);
    if (! lock.isLocked() || playLoopLen <= 0.0) return;

    const int64_t k0 = (int64_t) std::floor (startPpq / playLoopLen) - 1;
    const int64_t k1 = (int64_t) std::floor (endPpq / playLoopLen);

    for (const auto& n : playNotes)
        for (int64_t k = k0; k <= k1; ++k)
        {
            const double on = (double) k * playLoopLen + n.pos;
            const double off = on + n.len;

            if (on >= startPpq && on < endPpq)
                midi.addEvent (juce::MidiMessage::noteOn (channel, n.note, (juce::uint8) n.velocity),
                               juce::jlimit (0, numSamples - 1, (int) ((on - startPpq) * samplesPerPpq)));
            if (off >= startPpq && off < endPpq)
                midi.addEvent (juce::MidiMessage::noteOff (channel, n.note),
                               juce::jlimit (0, numSamples - 1, (int) ((off - startPpq) * samplesPerPpq)));
        }
}

//==============================================================================
juce::File BeatToMidiProcessor::getTempExportFile() const
{
    auto stem = juce::File (samplePath).getFileNameWithoutExtension();
    if (stem.isEmpty()) stem = "Beat Pattern";

    return juce::File::getSpecialLocation (juce::File::tempDirectory)
               .getChildFile ("Beat to MIDI")
               .getChildFile (juce::File::createLegalFileName (stem) + ".mid");
}

bool BeatToMidiProcessor::exportMidi (const juce::File& target) const
{
    const int tpq = 960;
    const int channel = juce::jlimit (1, 16, (int) pChannel->load());
    const double loopBeats = bars * 4.0;

    juce::MidiMessageSequence seq;
    if (apvts.getRawParameterValue ("embedTempo")->load() > 0.5f)
        seq.addEvent (juce::MidiMessage::tempoMetaEvent ((int) std::lround (60000000.0 / std::max (1.0, effectiveBpm))));
    seq.addEvent (juce::MidiMessage::timeSignatureMetaEvent (4, 4));

    for (const auto& n : notes)
    {
        auto on = juce::MidiMessage::noteOn (channel, n.note, (juce::uint8) n.velocity);
        on.setTimeStamp (n.pos * tpq);
        auto off = juce::MidiMessage::noteOff (channel, n.note);
        off.setTimeStamp (std::min (n.pos + n.len, loopBeats) * tpq);
        seq.addEvent (on);
        seq.addEvent (off);
    }

    auto endMarker = juce::MidiMessage::endOfTrack();
    endMarker.setTimeStamp (loopBeats * tpq);
    seq.addEvent (endMarker);
    seq.updateMatchedPairs();

    juce::MidiFile file;
    file.setTicksPerQuarterNote (tpq);
    file.addTrack (seq);

    target.getParentDirectory().createDirectory();
    target.deleteFile();

    juce::FileOutputStream out (target);
    if (! out.openedOk()) return false;
    return file.writeTo (out);
}

//==============================================================================
juce::AudioProcessorEditor* BeatToMidiProcessor::createEditor()
{
    return createBeatToMidiEditor (*this);
}

void BeatToMidiProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    auto state = apvts.copyState();

    auto old = state.getChildWithName ("SAMPLE");
    if (old.isValid()) state.removeChild (old, nullptr);

    juce::ValueTree s ("SAMPLE");
    s.setProperty ("path", samplePath, nullptr);
    state.appendChild (s, nullptr);

    if (auto xml = state.createXml())
        copyXmlToBinary (*xml, destData);
}

void BeatToMidiProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
        {
            auto tree = juce::ValueTree::fromXml (*xml);
            apvts.replaceState (tree);

            const juce::File f (tree.getChildWithName ("SAMPLE")["path"].toString());
            if (f.existsAsFile() && f.getFullPathName() != samplePath)
                loadSampleFile (f);
        }
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new BeatToMidiProcessor();
}
