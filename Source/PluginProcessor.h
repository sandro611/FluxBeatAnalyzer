#pragma once
#include <memory>
#include <vector>
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "Analyzer.h"

class BeatToMidiProcessor : public juce::AudioProcessor,
                            private juce::Timer,
                            private juce::AudioProcessorValueTreeState::Listener
{
public:
    struct MidiNote { double pos; double len; int note; int velocity; int cls; };   // pos/len in quarter notes

    BeatToMidiProcessor();
    ~BeatToMidiProcessor() override;

    void prepareToPlay (double sampleRate, int samplesPerBlock) override;
    void releaseResources() override {}
    bool isBusesLayoutSupported (const BusesLayout& layouts) const override;
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override;

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }

    const juce::String getName() const override { return "Beat to MIDI"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return true; }
    bool isMidiEffect() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }

    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& destData) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

    // ---- message thread API -------------------------------------------------------------
    bool loadSampleFile (const juce::File& file);
    bool hasSample() const { return features.valid; }
    juce::String getSampleName() const { return sampleName; }
    double getDuration() const { return features.duration; }
    const std::vector<float>& getThumb() const { return thumb; }
    const std::vector<beat::Hit>& getHits() const { return hits; }
    const std::vector<MidiNote>& getNotes() const { return notes; }
    double getDetectedBpm() const { return features.detectedBpm; }
    double getEffectiveBpm() const { return effectiveBpm; }
    double getAlignOffset() const { return alignOffset; }
    int getLoopBars() const { return bars; }

    void setPreviewPlaying (bool shouldPlay);
    bool isPreviewPlaying() const { return previewPlaying.load(); }
    double getPreviewTime() const;

    static double quantGridBeats (int index);        // 0 = off
    bool exportMidi (const juce::File& target) const;
    juce::File getTempExportFile() const;

    juce::AudioProcessorValueTreeState apvts;

private:
    static juce::AudioProcessorValueTreeState::ParameterLayout createLayout();

    void timerCallback() override { if (dirty.exchange (false)) rebuild(); }
    void parameterChanged (const juce::String&, float) override { dirty = true; }

    void rebuild();
    void publishPlayNotes();

    struct SampleData { juce::AudioBuffer<float> audio; double sampleRate = 44100.0; };

    // analysis results (message thread only)
    beat::Features features;
    std::vector<float> thumb;
    std::vector<beat::Hit> hits;
    std::vector<MidiNote> notes;
    juce::String sampleName, samplePath;
    double effectiveBpm = 120.0, alignOffset = 0.0;
    int bars = 1;
    std::atomic<bool> dirty { false };

    // audio thread: sample preview
    juce::SpinLock sampleLock;
    std::shared_ptr<SampleData> sample;
    std::atomic<bool> previewPlaying { false };
    std::atomic<double> previewPos { 0.0 };   // in source samples
    std::atomic<double> previewRate { 44100.0 };

    // audio thread: MIDI loop playback (so the result can be auditioned with a drum synth)
    juce::SpinLock playLock;
    std::vector<MidiNote> playNotes;
    double playLoopLen = 4.0;
    bool wasPlayingMidi = false;

    std::atomic<float> *pPlayMidi, *pChannel;
    std::array<std::atomic<float>*, 5> pNote {};

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (BeatToMidiProcessor)
};
