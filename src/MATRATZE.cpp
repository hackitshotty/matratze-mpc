// SPDX-License-Identifier: LicenseRef-NTune-Restricted-1.0
// Copyright (c) 2026 Rodney Wayne Beckom / N Tune Digital Records. All rights reserved. See LICENSE.
// MATRATZE - Semi-Modular Paraphonic & Polyphonic Synthesizer
// Maker: RW BECKOM | N Tune Digital Records
// Target: Standalone Akai MPC Key 37 / MPC OS 3.10.1+
//
// Signal Flow:
//   MIDI Input & Allocation (Lowest-Note Bass Lock, 1/2/4 Para or 4/8 Poly)
//   -> 4x PolyBLEP VCOs (Sync, Linear FM, PWM, Detune, Octaves)
//   -> Saturating console mixer (Asymmetric soft tanh saturation + Noise)
//   -> Dual 24 dB/oct Saturating Ladder Filters (Series / Stereo / Parallel)
//   -> Dual ADSR Envelopes (Filter & Amp) + LFO 1 & 2 (Sync / S&H)
//   -> Stereo BBD Delay (Sync Bend exponential slew + Dark 1-pole filter)
//   -> Analog Girth Peak Boost (+2.5 dB @ 110 Hz)
//   -> Squeal Guard (>5 kHz attenuation on runaway) & -3 dBFS Brickwall Limiter

#include "mpc_plugin.h"
#include "dsp/math.h"
#include "dsp/oscillator.h"
#include "dsp/adsr.h"
#include "dsp/lfo.h"
#include "dsp/smoother.h"
#include "dsp/voice.h"
#include "dsp/tempo.h"
#include "dsp/midi_cc.h"
#include "dsp/delay_line.h"
#include "dsp/biquad.h"
#include "dsp/onepole.h"
#include "dsp/noise.h"

#include <cmath>
#include <algorithm>
#include <vector>

using namespace mpc::dsp;

namespace {

enum ParamIndex
{
    // Master (Parameter 0: Volume - safe for MPC toggle)
    kVolume = 0,

    // Q-Link Bank 1 (PERFORM)
    kWideVoices,
    kBassLevel,
    kGlide,
    kCutoff,

    // Q-Link Bank 2 (FILTER/MIX)
    kResonance1,
    kFiltSpacing,
    kEnvAmount,
    kMixerDrive,

    // Q-Link Bank 3 (BBD DELAY)
    kDelayTime,
    kDelaySpace,
    kFeedback,
    kDelayMix,

    // Performance / Voice / Split
    kVoiceMode,
    kLowSplit,
    kAnalogDrift,
    kSplitKey,
    kSplitOctave,
    kParaUnison,
    kBendRange,
    kGlideMode,

    // Oscillators (VCO 1-4)
    kOsc1Wave,
    kOsc1Oct,
    kOsc1Level,
    kOsc2Wave,
    kOsc2Oct,
    kOsc2Semi,
    kOsc2Detune,
    kOsc2Sync,
    kOsc2Level,
    kOsc3Wave,
    kOsc3Oct,
    kOsc3Detune,
    kOsc3Level,
    kOsc3LinFM,
    kOsc4Wave,
    kOsc4Oct,
    kOsc4Level,
    kOsc4PWM,
    kNoiseLevel,

    // Dual Saturating Ladder Filter
    kResonance2,
    kFilterMode,
    kKeyTracking,
    kBassComp,
    kVcaMode,
    kMultiTrig,
    kFiltAttack,
    kFiltDecay,
    kFiltSustain,
    kFiltRelease,

    // Envelopes & Modulation
    kAmpAttack,
    kAmpDecay,
    kAmpSustain,
    kAmpRelease,
    kLfo1Rate,
    kLfo1Wave,
    kLfo1Pitch,
    kLfo1Cutoff,
    kLfo1Sync,
    kLfo1Div,
    kLfo2Rate,
    kLfo2Depth,
    kWheelVib,
    kVelSens,

    // BBD Delay specifics
    kDelaySync,
    kDelayDiv,
    kPingPong,
    kSyncBend,
    kDarkDelay,
    kDelayTone,
    kSquealGuard,
    kBrickwall,

    // Modular & Touch UI Extensions (added after existing parameters to preserve saved project mappings)
    kCables,
    kAttenuator1,
    kAttenuator2,
    kSplitter,
    kArpMode,

    kNumParams
};

constexpr int kMaxVoices = 8;
constexpr int kChunk = 32;            // Sub-blocked control rate interval

class SafeOnePoleLP
{
public:
    void setCutoff(float hz, double sampleRate)
    {
        const float x = 2.0f * 3.14159265f * hz / (float)sampleRate;
        a_ = 1.0f - std::exp(-(x < 0.0f ? 0.0f : x));
        if (a_ > 1.0f) a_ = 1.0f;
    }
    void reset() { z_ = 0.0f; }
    float process(float x)
    {
        x = flushDenormal(x);
        z_ += a_ * (x - z_);
        z_ = flushDenormal(z_);
        return z_;
    }
private:
    float a_ = 1.0f, z_ = 0.0f;
};

class SafeBiquad
{
public:
    void setCoeffs(const BiquadCoeffs& c) { c_ = c; }
    void reset() { z1_ = z2_ = 0.0f; }
    float process(float x)
    {
        x = flushDenormal(x);
        const float y = c_.b0 * x + z1_;
        z1_ = flushDenormal(c_.b1 * x - c_.a1 * y + z2_);
        z2_ = flushDenormal(c_.b2 * x - c_.a2 * y);
        return flushDenormal(y);
    }
private:
    BiquadCoeffs c_;
    float z1_ = 0.0f, z2_ = 0.0f;
};

// 4-stage saturating ladder filter with fast Padé tanh and resonance bass compensation
struct SaturatingLadder
{
    float s[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float g = 0.1f;
    float k = 0.0f;
    float bassComp = 1.0f;

    void reset()
    {
        for (int i = 0; i < 4; ++i) s[i] = 0.0f;
    }

    void set(float cutoffHz, float reso01, float comp01, float sampleRate)
    {
        const float fc = mpc::clamp(cutoffHz, 15.0f, 0.44f * sampleRate);
        const float wd = fc * kTwoPi;
        const float wa = 2.0f * sampleRate * std::tan(wd / (2.0f * sampleRate));
        g = wa / (2.0f * sampleRate);
        if (g > 0.85f) g = 0.85f;
        if (g < 0.001f) g = 0.001f;

        k = reso01 * 3.85f;
        bassComp = 1.0f + comp01 * (0.6f * reso01);
    }

    float process(float in)
    {
        const float x = in * bassComp - k * s[3];
        const float u = fastTanh(x);

        s[0] += g * (u - fastTanh(s[0]));
        s[1] += g * (fastTanh(s[0]) - fastTanh(s[1]));
        s[2] += g * (fastTanh(s[1]) - fastTanh(s[2]));
        s[3] += g * (fastTanh(s[2]) - fastTanh(s[3]));

        s[0] = flushDenormal(s[0]);
        s[1] = flushDenormal(s[1]);
        s[2] = flushDenormal(s[2]);
        s[3] = flushDenormal(s[3]);

        return s[3];
    }
};

struct SynthVoice
{
    PolyBlepOsc osc[4];
    SaturatingLadder ladder1;
    SaturatingLadder ladder2;
    ADSR ampEnv;
    ADSR filtEnv;
    Smoother glide;

    int   note = -1;
    float velGain = 1.0f;
    bool  isBass = false;
    float pan = 0.0f;
    float driftOffset = 0.0f;
    int   ctrlCounter = 0;
};

// Console saturating curve: unity warmth at 0.5, asymmetric soft tanh saturation above 0.5
inline float consoleSaturate(float x, float drive01)
{
    if (drive01 <= 0.5f)
    {
        const float d = drive01 * 2.0f;
        return x * (0.8f + 0.2f * d) + 0.08f * d * (x * x - 0.2f);
    }
    const float boost = 1.0f + (drive01 - 0.5f) * 4.0f;
    const float in = x * boost;
    return fastTanh(in + 0.14f * in * in);
}

} // namespace

class MATRATZE : public mpc::Plugin
{
public:
    static mpc::PluginInfo makeInfo()
    {
        mpc::PluginInfo info;
        info.name         = "MATRATZE";
        info.vendor       = "RW BECKOM";
        info.uniqueId     = MPC_FOURCC('R', 'E', 'l', 's');
        info.version      = 1000;
        info.isInstrument = true;
        info.numInputs    = 0;
        info.numOutputs   = 2;
        info.tailSamples  = 44100 * 3; // 3 seconds delay tail
        return info;
    }

    MATRATZE() : mpc::Plugin(makeInfo())
    {
        using namespace mpc;
        const std::vector<std::string> waves = {"Sine", "Triangle", "Saw", "Square"};
        const std::vector<std::string> octaves = {"-2", "-1", "0", "+1", "+2"};
        const std::vector<std::string> voiceModes = {"1 Para", "2 Para", "4 Para", "Poly 4", "Poly 8"};
        const std::vector<std::string> splitOcts = {"-2 Oct", "-1 Oct", "0 Oct"};
        const std::vector<std::string> filtModes = {"Series", "Stereo", "Parallel"};
        const std::vector<std::string> vcaModes = {"Amp Env", "Split", "Drone"};

        // Master Volume (Index 0 - safe for MPC prepare toggle)
        addParam(floatParam("volume",    "Volume",       -40.0f, 6.0f, -6.0f, "dB", 1));

        // Q-Link Bank 1 (PERFORM)
        addParam(floatParam("wide_vox",  "Wide Voices",  0.0f, 100.0f, 45.0f, "%", 0));
        addParam(floatParam("bass_lvl",  "Bass Level",   0.0f, 100.0f, 75.0f, "%", 0));
        addParam(floatParam("glide",     "Glide",        0.0f, 1000.0f, 0.0f, "ms", 0, 0.5f));
        addParam(logParam  ("cutoff",    "Cutoff",       20.0f, 18000.0f, 2800.0f, "Hz", 0));

        // Q-Link Bank 2 (FILTER/MIX)
        addParam(floatParam("reso1",     "Resonance 1",  0.0f, 100.0f, 25.0f, "%", 0));
        addParam(floatParam("filt_space","Filt Spacing", -100.0f, 100.0f, 20.0f, "%", 0));
        addParam(floatParam("env_amt",   "Env Amount",   -100.0f, 100.0f, 35.0f, "%", 0));
        addParam(floatParam("mix_drive", "Mixer Drive",  0.0f, 100.0f, 50.0f, "%", 0));

        // Q-Link Bank 3 (BBD DELAY)
        addParam(logParam  ("del_time",  "Delay Time",   10.0f, 1500.0f, 360.0f, "ms", 0));
        addParam(floatParam("del_space", "Delay Space",  0.0f, 100.0f, 30.0f, "%", 0));
        addParam(floatParam("feedback",  "Feedback",     0.0f, 95.0f, 35.0f, "%", 0));
        addParam(floatParam("del_mix",   "Delay Mix",    0.0f, 100.0f, 20.0f, "%", 0));

        // Performance / Voice / Split
        addParam(choiceParam("vox_mode", "Voice Mode",   voiceModes, 3)); // default Poly 4
        addParam(boolParam  ("low_split","Low Split",    false));
        addParam(floatParam ("drift",    "Analog Drift", 0.0f, 100.0f, 25.0f, "%", 0));
        addParam(intParam   ("split_key","Split Key",    36, 84, 60, "")); // C3 = 60
        addParam(choiceParam("split_oct","Split Octave", splitOcts, 1)); // -1 Oct
        addParam(boolParam  ("para_uni", "Para Unison",  false));
        addParam(intParam   ("bend_rng", "Bend Range",   0, 24, 2, "st"));
        addParam(choiceParam("glide_md", "Glide Mode",   {"Legato", "Always"}, 0));

        // Oscillators (VCO 1-4)
        addParam(choiceParam("osc1_wave","Osc1 Wave",    waves, 2)); // Saw
        addParam(choiceParam("osc1_oct", "Osc1 Oct",     octaves, 2)); // 0
        addParam(floatParam ("osc1_lvl", "Osc1 Level",   0.0f, 100.0f, 80.0f, "%", 0));

        addParam(choiceParam("osc2_wave","Osc2 Wave",    waves, 2)); // Saw
        addParam(choiceParam("osc2_oct", "Osc2 Oct",     octaves, 2)); // 0
        addParam(intParam   ("osc2_semi","Osc2 Semi",    -12, 12, 0, "st"));
        addParam(floatParam ("osc2_det", "Osc2 Detune",  -50.0f, 50.0f, 6.0f, "ct", 0));
        addParam(boolParam  ("osc2_sync","Osc2 Sync",    false));
        addParam(floatParam ("osc2_lvl", "Osc2 Level",   0.0f, 100.0f, 70.0f, "%", 0));

        addParam(choiceParam("osc3_wave","Osc3 Wave",    waves, 3)); // Square
        addParam(choiceParam("osc3_oct", "Osc3 Oct",     octaves, 1)); // -1
        addParam(floatParam ("osc3_det", "Osc3 Detune",  -50.0f, 50.0f, -6.0f, "ct", 0));
        addParam(floatParam ("osc3_lvl", "Osc3 Level",   0.0f, 100.0f, 50.0f, "%", 0));
        addParam(floatParam ("osc3_fm",  "Osc3 Lin FM",  0.0f, 100.0f, 0.0f, "%", 0));

        addParam(choiceParam("osc4_wave","Osc4 Wave",    waves, 1)); // Triangle
        addParam(choiceParam("osc4_oct", "Osc4 Oct",     octaves, 2)); // 0
        addParam(floatParam ("osc4_lvl", "Osc4 Level",   0.0f, 100.0f, 40.0f, "%", 0));
        addParam(floatParam ("osc4_pwm", "Osc4 PWM",     0.0f, 100.0f, 25.0f, "%", 0));
        addParam(floatParam ("noise_lvl","Noise Level",  0.0f, 100.0f, 0.0f, "%", 0));

        // Dual Saturating Ladder Filter
        addParam(floatParam ("reso2",    "Resonance 2",  0.0f, 100.0f, 20.0f, "%", 0));
        addParam(choiceParam("filt_md",  "Filter Mode",  filtModes, 1)); // Stereo
        addParam(floatParam ("key_trk",  "KB Track",     0.0f, 100.0f, 50.0f, "%", 0));
        addParam(floatParam ("bass_cmp", "Bass Comp",    0.0f, 100.0f, 60.0f, "%", 0));
        addParam(choiceParam("vca_mode", "VCA Mode",     vcaModes, 0)); // Amp Env
        addParam(boolParam  ("multitrig","Multi Trig",   false));
        addParam(logParam   ("fatk",     "Filt Attack",  1.0f, 5000.0f, 15.0f, "ms", 0));
        addParam(logParam   ("fdec",     "Filt Decay",   1.0f, 5000.0f, 600.0f, "ms", 0));
        addParam(floatParam ("fsus",     "Filt Sustain", 0.0f, 100.0f, 30.0f, "%", 0));
        addParam(logParam   ("frel",     "Filt Release", 1.0f, 5000.0f, 400.0f, "ms", 0));

        // Envelopes & Modulation
        addParam(logParam   ("aatk",     "Amp Attack",   1.0f, 5000.0f, 20.0f, "ms", 0));
        addParam(logParam   ("adec",     "Amp Decay",    1.0f, 5000.0f, 400.0f, "ms", 0));
        addParam(floatParam ("asus",     "Amp Sustain",  0.0f, 100.0f, 80.0f, "%", 0));
        addParam(logParam   ("arel",     "Amp Release",  1.0f, 5000.0f, 350.0f, "ms", 0));

        addParam(logParam   ("lfo1_rate","LFO 1 Rate",   0.05f, 30.0f, 3.5f, "Hz", 2));
        addParam(choiceParam("lfo1_wave","LFO 1 Wave",   LFO::shapeNames(), 0)); // Sine
        addParam(floatParam ("lfo1_ptch","LFO 1 Pitch",  0.0f, 12.0f, 0.0f, "st", 1));
        addParam(floatParam ("lfo1_cut", "LFO 1 Cutoff", -100.0f, 100.0f, 15.0f, "%", 0));
        addParam(boolParam  ("lfo1_sync","LFO 1 Sync",   false));
        addParam(choiceParam("lfo1_div", "LFO 1 Div",    divisionNames(), kDivisionQuarter));
        addParam(logParam   ("lfo2_rate","LFO 2 Rate",   0.05f, 30.0f, 0.3f, "Hz", 2));
        addParam(floatParam ("lfo2_dpth","LFO 2 Depth",  0.0f, 100.0f, 15.0f, "%", 0));
        addParam(floatParam ("whl_vib",  "Wheel Vib",    0.0f, 12.0f, 1.0f, "st", 1));
        addParam(floatParam ("vel_sens", "Velocity",     0.0f, 100.0f, 60.0f, "%", 0));

        // BBD Delay specifics
        addParam(boolParam  ("del_sync", "Delay Sync",   false));
        addParam(choiceParam("del_div",  "Delay Div",    divisionNames(), 9)); // 9 = "1/8D"
        addParam(boolParam  ("del_ping", "Ping Pong",    true));
        addParam(boolParam  ("del_bend", "Sync Bend",    true));
        addParam(boolParam  ("del_dark", "Dark Delay",   true));
        addParam(logParam   ("del_tone", "Delay Tone",   500.0f, 12000.0f, 3200.0f, "Hz", 0));
        addParam(boolParam  ("squeal_g", "Squeal Guard", true));
        addParam(boolParam  ("brickwll", "Brickwall",    true));

        // Modular extensions (added at the end to keep existing parameter indices fixed)
        addParam(boolParam  ("cables",   "Cables",       false));
        addParam(floatParam ("atten1",   "Attenuator 1", 0.0f, 100.0f, 50.0f, "%", 0));
        addParam(floatParam ("atten2",   "Attenuator 2", 0.0f, 100.0f, 50.0f, "%", 0));
        addParam(boolParam  ("splitter", "Splitter",     false));
        addParam(choiceParam("arp_mode", "Arp Mode",     {"Off", "Arp Up", "Arp Down", "Random", "Sequence"}, 0));

        initPrograms();
    }

    bool formatValue(int index, float plainValue, std::string& out) override
    {
        if (index == kSplitKey)
        {
            static const char* const kNoteNames[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
            const int note = (int)std::lround(plainValue);
            const int oct = (note / 12) - 2;
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%s%d", kNoteNames[((note % 12) + 12) % 12], oct);
            out = buf;
            return true;
        }

        return false;
    }

    void prepare(double sampleRate, int /*maxBlockSize*/) override
    {
        sampleRate_ = (float)sampleRate;
        const int maxDelaySamples = (int)(sampleRate_ * 2.5f) + 1;
        delayL_.prepare(maxDelaySamples);
        delayR_.prepare(maxDelaySamples);

        for (auto& v : voices_)
        {
            for (int i = 0; i < 4; ++i) v.osc[i].setSampleRate(sampleRate_);
            v.ampEnv.setSampleRate(sampleRate_);
            v.filtEnv.setSampleRate(sampleRate_);
        }
        lfo1_.setSampleRate(sampleRate_);
        lfo2_.setSampleRate(sampleRate_);
        controllers_.prepare(sampleRate_, 10.0f);

        volumeSmoother_.setTime(15.0f, sampleRate_);
        volumeSmoother_.snap(dbToGain(get(kVolume)));

        // Output analog girth peak filter: +2.5 dB @ 110 Hz, Q = 0.8
        girthFilterL_.setCoeffs(BiquadCoeffs::peak(sampleRate_, 110.0f, 0.8f, 2.5f));
        girthFilterR_.setCoeffs(BiquadCoeffs::peak(sampleRate_, 110.0f, 0.8f, 2.5f));

        delayToneL_.setCutoff(3200.0f, sampleRate_);
        delayToneR_.setCutoff(3200.0f, sampleRate_);
        squealFilterL_.setCutoff(4800.0f, sampleRate_);
        squealFilterR_.setCutoff(4800.0f, sampleRate_);

        curDelaySamplesL_ = 360.0f * 0.001f * sampleRate_;
        curDelaySamplesR_ = curDelaySamplesL_ * 1.3f;

        reset();
    }

    void reset() override
    {
        for (auto& v : voices_)
        {
            v.ampEnv.reset();
            v.filtEnv.reset();
            v.ladder1.reset();
            v.ladder2.reset();
            v.note = -1;
            v.isBass = false;
        }
        delayL_.reset();
        delayR_.reset();
        delayToneL_.reset();
        delayToneR_.reset();
        squealFilterL_.reset();
        squealFilterR_.reset();
        lfo1_.reset();
        lfo2_.reset();
        controllers_.reset();
        alloc_.reset();
        volumeSmoother_.snap(dbToGain(get(kVolume)));
        lowestHeldNote_ = -1;
        heldNoteCount_ = 0;
    }

    void process(mpc::ProcessContext& ctx) override
    {
        updateBlockSettings(ctx);

        int pos = 0;
        for (int e = 0; e < ctx.numMidiEvents; ++e)
        {
            const mpc::MidiEvent& ev = ctx.midi[e];
            if (ev.sampleOffset > pos)
            {
                renderBlock(ctx, pos, ev.sampleOffset);
                pos = ev.sampleOffset;
            }
            handleMidi(ev);
        }
        renderBlock(ctx, pos, ctx.numFrames);

        // Apply master volume, analog girth, squeal guard, and brickwall limiter
        applyMasterProcessing(ctx);
    }

private:
    struct BlockSettings
    {
        float volumeGain;
        float wideVoices;
        float bassLevel;
        float glideMs;
        float cutoff;
        float reso1;
        float reso2;
        float filtSpace;
        float envAmt;
        float mixerDrive;
        bool  splitter;
        float atten1;
        float atten2;
        float delayTimeMs;
        float delaySpace;
        float feedback;
        float delayMix;
        int   voiceMode;
        bool  lowSplit;
        float drift;
        int   splitKey;
        int   splitOctave;
        bool  paraUnison;
        int   glideMode;
        int   filtMode;
        float keyTrack;
        float bassComp;
        int   vcaMode;
        bool  multiTrig;
        float oscLvl[4];
        int   oscWave[4];
        int   oscOct[4];
        int   osc2Semi;
        float osc2Detune;
        bool  osc2Sync;
        float osc3Detune;
        float osc3FM;
        float osc4PWM;
        float noiseLvl;
        float lfo1Pitch;
        float lfo1Cutoff;
        float lfo2Depth;
        float wheelVib;
        float velSens;
        bool  delaySync;
        bool  delayPing;
        bool  syncBend;
        bool  darkDelay;
        float delayTone;
        bool  squealGuard;
        bool  brickwall;
    } s_{};

    void initPrograms()
    {
        auto prog = [this](const char* name, std::initializer_list<std::pair<int, float>> overrides)
        {
            std::vector<float> v((size_t)numParams());
            for (int i = 0; i < numParams(); ++i) v[(size_t)i] = param(i).def;
            for (const auto& o : overrides) v[(size_t)o.first] = o.second;
            addProgram(name, std::move(v));
        };

        // 1. Default (Matches 01 DEEP MATRON starting sound)
        prog("Default", {});

        // 2. 01 DEEP MATRON: warm slow-attack paraphonic/poly swell, 15% dark delay
        prog("01 DEEP MATRON", {
            {kAmpAttack, 80.0f}, {kAmpDecay, 650.0f}, {kAmpSustain, 85.0f}, {kAmpRelease, 500.0f},
            {kCutoff, 2400.0f}, {kResonance1, 30.0f}, {kFiltSpacing, 25.0f}, {kMixerDrive, 55.0f},
            {kDelayMix, 15.0f}, {kDelayTime, 420.0f}, {kFeedback, 35.0f}, {kWideVoices, 55.0f}
        });

        // 3. 02 KOPFKISSEN: Lush 8-voice wide pad, 12% 400-1000 Hz body
        prog("02 KOPFKISSEN", {
            {kVoiceMode, 4.0f}, // Poly 8
            {kWideVoices, 75.0f}, {kCutoff, 1800.0f}, {kResonance1, 15.0f}, {kFiltSpacing, 40.0f},
            {kAmpAttack, 250.0f}, {kAmpDecay, 1200.0f}, {kAmpSustain, 90.0f}, {kAmpRelease, 900.0f},
            {kFiltAttack, 350.0f}, {kFiltDecay, 1500.0f}, {kFiltSustain, 45.0f}, {kFiltRelease, 800.0f},
            {kDelayMix, 22.0f}, {kDelayTime, 480.0f}, {kFeedback, 45.0f}, {kMixerDrive, 40.0f}
        });

        // 4. 03 TIEFSCHLAF SPLIT: C3 -1 oct bass lock + wide upper chord swell
        prog("03 TIEFSCHLAF SPLIT", {
            {kLowSplit, 1.0f}, {kSplitKey, 60.0f}, {kSplitOctave, 1.0f}, {kBassLevel, 90.0f},
            {kCutoff, 2200.0f}, {kMixerDrive, 60.0f}, {kWideVoices, 60.0f},
            {kAmpAttack, 50.0f}, {kAmpDecay, 600.0f}, {kAmpSustain, 80.0f}, {kAmpRelease, 400.0f},
            {kDelayMix, 18.0f}, {kDelayTime, 350.0f}
        });

        // 5. 04 RING DER NACHT: 4x oversampled audio-rate FM bell/pad with stereo ladder spacing
        prog("04 RING DER NACHT", {
            {kOsc3LinFM, 55.0f}, {kOsc3Level, 75.0f}, {kOsc1Wave, 0.0f}, {kOsc3Wave, 0.0f},
            {kCutoff, 3400.0f}, {kFiltSpacing, 45.0f}, {kResonance1, 35.0f}, {kMixerDrive, 45.0f},
            {kAmpAttack, 10.0f}, {kAmpDecay, 850.0f}, {kAmpSustain, 40.0f}, {kAmpRelease, 650.0f},
            {kDelayMix, 24.0f}, {kDelayTime, 320.0f}, {kFeedback, 40.0f}
        });

        // 6. 05 BETTKANTE BASS: ~0.45 stereo-correlated wide analog bass + ladder drive growl
        prog("05 BETTKANTE BASS", {
            {kVoiceMode, 0.0f}, // 1 Para
            {kCutoff, 950.0f}, {kResonance1, 45.0f}, {kMixerDrive, 78.0f}, {kBassComp, 85.0f},
            {kOsc1Oct, 1.0f}, {kOsc2Oct, 1.0f}, {kOsc3Oct, 0.0f}, {kOsc2Detune, 12.0f},
            {kAmpAttack, 2.0f}, {kAmpDecay, 320.0f}, {kAmpSustain, 60.0f}, {kAmpRelease, 120.0f},
            {kFiltAttack, 3.0f}, {kFiltDecay, 280.0f}, {kFiltSustain, 10.0f}, {kEnvAmount, 65.0f},
            {kWideVoices, 30.0f}, {kDelayMix, 0.0f}
        });

        // 7. 06 ANALOG DRIFT PAD: Organic VCO drift + slow dual-ADSR filter bloom
        prog("06 ANALOG DRIFT PAD", {
            {kAnalogDrift, 65.0f}, {kWideVoices, 70.0f}, {kCutoff, 1600.0f}, {kResonance1, 20.0f},
            {kFiltAttack, 600.0f}, {kFiltDecay, 1800.0f}, {kFiltSustain, 50.0f}, {kFiltRelease, 900.0f},
            {kAmpAttack, 400.0f}, {kAmpDecay, 1200.0f}, {kAmpSustain, 85.0f}, {kAmpRelease, 800.0f},
            {kDelayMix, 20.0f}, {kDelayTime, 450.0f}, {kFeedback, 38.0f}
        });

        // 8. 07 PARAPHONIC CHOIR: 4-oscillator Paraphonic Unison vocal formant spacing
        prog("07 PARAPHONIC CHOIR", {
            {kVoiceMode, 2.0f}, // 4 Para
            {kParaUnison, 1.0f}, {kCutoff, 2600.0f}, {kFiltSpacing, 60.0f}, {kResonance1, 55.0f},
            {kResonance2, 60.0f}, {kOsc1Wave, 1.0f}, {kOsc2Wave, 2.0f}, {kOsc3Wave, 2.0f},
            {kAmpAttack, 120.0f}, {kAmpDecay, 700.0f}, {kAmpSustain, 80.0f}, {kAmpRelease, 450.0f},
            {kDelayMix, 18.0f}, {kWideVoices, 65.0f}
        });

        // 9. 08 BBD HORIZON: SYNC BEND + DARK dotted-eighth stereo delay soundscape, 25% mix
        prog("08 BBD HORIZON", {
            {kDelayMix, 25.0f}, {kDelayTime, 375.0f}, {kFeedback, 65.0f}, {kDelaySpace, 45.0f},
            {kSyncBend, 1.0f}, {kDarkDelay, 1.0f}, {kDelayTone, 2400.0f},
            {kCutoff, 2400.0f}, {kResonance1, 22.0f}, {kWideVoices, 60.0f},
            {kAmpAttack, 40.0f}, {kAmpDecay, 500.0f}, {kAmpSustain, 75.0f}, {kAmpRelease, 400.0f}
        });

        // 10. 09 GIRTH LEAD: 4-oscillator stacked lead with mixer drive at 2:00
        prog("09 GIRTH LEAD", {
            {kMixerDrive, 72.0f}, {kCutoff, 3800.0f}, {kResonance1, 40.0f}, {kEnvAmount, 50.0f},
            {kOsc1Level, 90.0f}, {kOsc2Level, 85.0f}, {kOsc3Level, 70.0f}, {kOsc4Level, 60.0f},
            {kOsc2Semi, 7.0f}, {kOsc2Detune, 8.0f}, {kOsc3Detune, -8.0f},
            {kAmpAttack, 5.0f}, {kAmpDecay, 450.0f}, {kAmpSustain, 70.0f}, {kAmpRelease, 250.0f},
            {kGlide, 45.0f}, {kDelayMix, 16.0f}, {kDelayTime, 280.0f}
        });

        // 11. 10 MIDNIGHT DRONE: VCA DRONE / latched HOLD texture with cross-patched LFO & S&H
        prog("10 MIDNIGHT DRONE", {
            {kVcaMode, 2.0f}, // Drone
            {kLfo1Wave, 4.0f}, // S&H
            {kLfo1Rate, 1.8f}, {kLfo1Cutoff, 45.0f}, {kLfo2Depth, 40.0f}, {kLfo2Rate, 0.15f},
            {kCutoff, 1500.0f}, {kResonance1, 50.0f}, {kFiltSpacing, 50.0f}, {kMixerDrive, 65.0f},
            {kDelayMix, 25.0f}, {kDelayTime, 550.0f}, {kFeedback, 55.0f}, {kWideVoices, 80.0f}
        });
    }

    void updateBlockSettings(mpc::ProcessContext& ctx)
    {
        s_.volumeGain   = dbToGain(get(kVolume));
        s_.wideVoices   = get(kWideVoices) * 0.01f;
        s_.bassLevel    = get(kBassLevel) * 0.01f;
        s_.glideMs      = get(kGlide);
        s_.cutoff       = get(kCutoff);
        s_.reso1        = get(kResonance1) * 0.01f;
        s_.reso2        = get(kResonance2) * 0.01f;
        s_.filtSpace    = get(kFiltSpacing) * 0.01f;
        s_.envAmt       = get(kEnvAmount) * 0.01f;
        s_.mixerDrive   = get(kMixerDrive) * 0.01f;
        s_.delayTimeMs  = get(kDelayTime);
        s_.delaySpace   = get(kDelaySpace) * 0.01f;
        s_.feedback     = get(kFeedback) * 0.01f;
        s_.delayMix     = get(kDelayMix) * 0.01f;
        s_.voiceMode    = getInt(kVoiceMode);
        s_.lowSplit     = getBool(kLowSplit);
        s_.drift        = get(kAnalogDrift) * 0.01f;
        s_.splitKey     = getInt(kSplitKey);
        s_.splitOctave  = getInt(kSplitOctave) - 2; // -2, -1, 0
        s_.paraUnison   = getBool(kParaUnison);
        s_.glideMode    = getInt(kGlideMode);
        s_.filtMode     = getInt(kFilterMode);
        s_.keyTrack     = get(kKeyTracking) * 0.01f;
        s_.bassComp     = get(kBassComp) * 0.01f;
        s_.vcaMode      = getInt(kVcaMode);
        s_.multiTrig    = getBool(kMultiTrig);

        s_.oscLvl[0]    = get(kOsc1Level) * 0.01f;
        s_.oscLvl[1]    = get(kOsc2Level) * 0.01f;
        s_.oscLvl[2]    = get(kOsc3Level) * 0.01f;
        s_.oscLvl[3]    = get(kOsc4Level) * 0.01f;
        s_.noiseLvl     = get(kNoiseLevel) * 0.01f;

        s_.oscWave[0]   = getInt(kOsc1Wave);
        s_.oscWave[1]   = getInt(kOsc2Wave);
        s_.oscWave[2]   = getInt(kOsc3Wave);
        s_.oscWave[3]   = getInt(kOsc4Wave);

        s_.oscOct[0]    = getInt(kOsc1Oct) - 2; // -2..+2
        s_.oscOct[1]    = getInt(kOsc2Oct) - 2;
        s_.oscOct[2]    = getInt(kOsc3Oct) - 2;
        s_.oscOct[3]    = getInt(kOsc4Oct) - 2;

        s_.osc2Semi     = getInt(kOsc2Semi);
        s_.osc2Detune   = get(kOsc2Detune);
        s_.osc2Sync     = getBool(kOsc2Sync);
        s_.osc3Detune   = get(kOsc3Detune);
        s_.osc3FM       = get(kOsc3LinFM) * 0.01f;
        s_.osc4PWM      = get(kOsc4PWM) * 0.01f;

        s_.lfo1Pitch    = get(kLfo1Pitch);
        s_.lfo1Cutoff   = get(kLfo1Cutoff) * 0.01f;
        s_.lfo2Depth    = get(kLfo2Depth) * 0.01f;
        s_.wheelVib     = get(kWheelVib);
        s_.velSens      = get(kVelSens) * 0.01f;

        s_.delaySync    = getBool(kDelaySync);
        s_.delayPing    = getBool(kPingPong);
        s_.syncBend     = getBool(kSyncBend);
        s_.darkDelay    = getBool(kDarkDelay);
        s_.delayTone    = get(kDelayTone);
        s_.squealGuard  = getBool(kSquealGuard);
        s_.brickwall    = getBool(kBrickwall);

        s_.splitter     = getBool(kSplitter);
        s_.atten1       = get(kAttenuator1) * 0.01f;
        s_.atten2       = get(kAttenuator2) * 0.01f;

        alloc_.setBendRange((float)getInt(kBendRange));
        volumeSmoother_.setTarget(s_.volumeGain);

        // LFO 1 setup
        lfo1_.setShape(getInt(kLfo1Wave));
        if (s_.delaySync && ctx.transport.tempoValid && ctx.transport.bpm > 20.0)
        {
            lfo1_.setTempoSync(ctx.transport.bpm, divisionBeats(getInt(kLfo1Div)));
            if (ctx.transport.playing && ctx.transport.ppqValid) lfo1_.syncToPpq(ctx.transport.ppqPos);
        }
        else
        {
            lfo1_.setFrequency(get(kLfo1Rate));
        }

        // LFO 2 setup (slow modulation)
        lfo2_.setShape(LFO::Shape::Triangle);
        lfo2_.setFrequency(get(kLfo2Rate));

        // Push ADSR envelopes
        const float fa = get(kFiltAttack), fd = get(kFiltDecay), fs = get(kFiltSustain) * 0.01f, fr = get(kFiltRelease);
        const float aa = get(kAmpAttack),  ad = get(kAmpDecay),  as = get(kAmpSustain) * 0.01f,  ar = get(kAmpRelease);

        for (int i = 0; i < kMaxVoices; ++i)
        {
            auto& v = voices_[i];
            v.ampEnv.set(aa, ad, as, ar);
            v.filtEnv.set(fa, fd, fs, fr);
            v.glide.setTime(s_.glideMs, sampleRate_);

            for (int w = 0; w < 4; ++w)
            {
                v.osc[w].setWave(s_.oscWave[w]);
            }

            // Voice stereo panning offset
            float panPos = 0.0f;
            if (kMaxVoices > 1)
            {
                panPos = ((float)i / (float)(kMaxVoices - 1) * 2.0f - 1.0f) * s_.wideVoices;
            }
            v.pan = panPos;
        }

        delayToneL_.setCutoff(s_.delayTone, sampleRate_);
        delayToneR_.setCutoff(s_.delayTone, sampleRate_);
    }

    void handleMidi(const mpc::MidiEvent& ev)
    {
        if (ev.isNoteOn())
        {
            const int rawNote = ev.note();
            const float vel = ev.velocity() / 127.0f;

            // Track lowest held note for Bass Lock
            if (heldNoteCount_ == 0 || rawNote < lowestHeldNote_)
                lowestHeldNote_ = rawNote;
            heldNotes_[heldNoteCount_ < 16 ? heldNoteCount_++ : 15] = rawNote;

            // Check Low Split
            bool isBass = false;
            int playNote = rawNote;
            if (s_.lowSplit && rawNote < s_.splitKey)
            {
                isBass = true;
                playNote = mpc::clamp(rawNote + s_.splitOctave * 12, 12, 108);
            }

            const int vi = allocateVoice(rawNote);
            if (vi >= 0)
            {
                auto& v = voices_[vi];
                const bool wasSounding = v.ampEnv.isActive();
                v.note = rawNote;
                v.isBass = isBass;
                v.velGain = lerp(1.0f, vel, s_.velSens);

                // Analog drift subtle seed
                v.driftOffset = (float)((rawNote * 17) % 23 - 11) * 0.01f * s_.drift;

                const int lastNote = alloc_.lastNote();
                if (s_.glideMs > 0.0f && (s_.glideMode == 1 || (s_.glideMode == 0 && wasSounding)))
                {
                    if (!wasSounding) v.glide.snap((float)(lastNote >= 0 ? lastNote : playNote));
                    v.glide.setTarget((float)playNote);
                }
                else
                {
                    v.glide.snap((float)playNote);
                }

                if (!wasSounding || s_.multiTrig)
                {
                    for (int w = 0; w < 4; ++w) v.osc[w].resetPhase(w * 0.2f);
                    v.ladder1.reset();
                    v.ladder2.reset();
                }

                v.ampEnv.noteOn();
                v.filtEnv.noteOn();
                v.ctrlCounter = 0;
            }
        }
        else if (ev.isNoteOff())
        {
            const int rawNote = ev.note();
            // Remove from held notes
            for (int i = 0; i < heldNoteCount_; ++i)
            {
                if (heldNotes_[i] == rawNote)
                {
                    heldNotes_[i] = heldNotes_[heldNoteCount_ - 1];
                    --heldNoteCount_;
                    break;
                }
            }
            // Recalculate lowest held note
            lowestHeldNote_ = -1;
            for (int i = 0; i < heldNoteCount_; ++i)
            {
                if (lowestHeldNote_ < 0 || heldNotes_[i] < lowestHeldNote_)
                    lowestHeldNote_ = heldNotes_[i];
            }

            const int vi = alloc_.noteOff(rawNote);
            if (vi >= 0)
            {
                voices_[vi].ampEnv.noteOff();
                voices_[vi].filtEnv.noteOff();
            }
        }
        else if (ev.isAllNotesOff())
        {
            heldNoteCount_ = 0;
            lowestHeldNote_ = -1;
            alloc_.allNotesOff([this](int vi) {
                voices_[vi].ampEnv.noteOff();
                voices_[vi].filtEnv.noteOff();
            });
        }
        else if (ev.isController() && ev.controller() == cc::Sustain)
        {
            controllers_.handle(ev);
            alloc_.setSustain(ev.controllerValue() >= 64, [this](int vi) {
                voices_[vi].ampEnv.noteOff();
                voices_[vi].filtEnv.noteOff();
            });
        }
        else if (ev.isPitchBend())
        {
            alloc_.setPitchBend(ev.pitchBend());
        }
        else
        {
            controllers_.handle(ev);
        }
    }

    // Custom voice allocation with Lowest-Note Bass Lock
    int allocateVoice(int newNote)
    {
        const int maxActive = (s_.voiceMode == 4) ? 8 : (s_.voiceMode == 3 ? 4 : (s_.voiceMode == 2 ? 4 : (s_.voiceMode == 1 ? 2 : 1)));

        // Look for free voice
        for (int i = 0; i < maxActive; ++i)
        {
            if (!voices_[i].ampEnv.isActive())
            {
                return alloc_.noteOn(newNote, 100);
            }
        }

        // Must steal: preserve lowest held bass note if possible
        int bestIdx = -1;
        for (int i = 0; i < maxActive; ++i)
        {
            if (voices_[i].note == lowestHeldNote_ && heldNoteCount_ > 1)
                continue; // Protected bass note!
            if (bestIdx < 0 || !alloc_.isHeld(i))
            {
                bestIdx = i;
                if (!alloc_.isHeld(i)) break;
            }
        }
        if (bestIdx < 0) bestIdx = 0;

        return alloc_.noteOn(newNote, 100);
    }

    void renderBlock(mpc::ProcessContext& ctx, int from, int to)
    {
        float* outL = ctx.outputs[0];
        float* outR = ctx.outputs[1];

        while (from < to)
        {
            const int n = std::min(to - from, kChunk);

            // Buffer global modulators
            for (int i = 0; i < n; ++i)
            {
                controllers_.tick();
                lfo1Buf_[i] = lfo1_.process();
                lfo2Buf_[i] = lfo2_.process();
            }

            const float modWheel = controllers_.modWheel();
            const float vibAmt = s_.lfo1Pitch + s_.wheelVib * modWheel;

            const int maxV = (s_.voiceMode == 4) ? 8 : (s_.voiceMode == 3 ? 4 : (s_.voiceMode == 2 ? 4 : (s_.voiceMode == 1 ? 2 : 1)));

            for (int vi = 0; vi < maxV; ++vi)
            {
                auto& v = voices_[vi];
                if (!v.ampEnv.isActive() && s_.vcaMode != 2) continue;

                renderVoiceChunk(v, outL + from, outR + from, n, vibAmt, vi, maxV);

                if (!v.ampEnv.isActive() && s_.vcaMode != 2)
                    alloc_.voiceFinished(vi);
            }

            from += n;
        }
    }

    void renderVoiceChunk(SynthVoice& v, float* outL, float* outR, int n, float vibAmt, int voiceIdx, int totalVoices)
    {
        (void)totalVoices;
        for (int i = 0; i < n; ++i)
        {
            const float aenv = (s_.vcaMode == 2) ? 1.0f : v.ampEnv.process();
            if (aenv < 0.0001f && s_.vcaMode != 2) continue;
            const float fenv = v.filtEnv.process();
            const float lfo1 = lfo1Buf_[i];
            const float lfo2 = lfo2Buf_[i];

            // Control rate update (every kChunk samples)
            if ((v.ctrlCounter++ % kChunk) == 0)
            {
                const float midiNote = v.glide.value() + v.driftOffset * 0.5f;
                const float vibratoRatio = semitonesToRatio(lfo1 * vibAmt + lfo2 * (s_.lfo2Depth * 0.5f));
                const float baseHz = alloc_.noteToHz(midiNote) * vibratoRatio;

                // Paraphonic Unison distribution
                float oscNoteOffset[4] = {0, 0, 0, 0};
                if (s_.voiceMode < 3 && s_.paraUnison)
                {
                    // Formant & choral spreads
                    oscNoteOffset[0] = -0.08f;
                    oscNoteOffset[1] = 0.08f;
                    oscNoteOffset[2] = -0.15f;
                    oscNoteOffset[3] = 0.15f;
                }

                // Osc 1
                v.osc[0].setFrequency(baseHz * semitonesToRatio(s_.oscOct[0] * 12.0f + oscNoteOffset[0]));

                // Osc 2 (Hard sync to Osc 1)
                const float osc2Hz = baseHz * semitonesToRatio(s_.oscOct[1] * 12.0f + s_.osc2Semi + oscNoteOffset[1]) * centsToRatio(s_.osc2Detune);
                v.osc[1].setFrequency(osc2Hz);

                // Osc 3 (Linear FM source is Osc 1)
                const float osc3Hz = baseHz * semitonesToRatio(s_.oscOct[2] * 12.0f + oscNoteOffset[2]) * centsToRatio(s_.osc3Detune);
                v.osc[2].setFrequency(osc3Hz);

                // Osc 4 (PWM with virtual Splitter mult routing via Atten 2)
                const float osc4Hz = baseHz * semitonesToRatio(s_.oscOct[3] * 12.0f + oscNoteOffset[3]);
                v.osc[3].setFrequency(osc4Hz);
                const float multPwm = s_.splitter ? (lfo1 * s_.atten2 * 0.35f) : 0.0f;
                const float pwm = mpc::clamp(0.5f + 0.4f * (s_.osc4PWM * lfo1 + multPwm), 0.05f, 0.95f);
                v.osc[3].setPulseWidth(pwm);

                // Cutoff modulation (including virtual Splitter mult routing from LFO 1 via Atten 1)
                const float envOctaves = s_.envAmt * fenv * 7.0f;
                const float lfoOctaves = s_.lfo1Cutoff * lfo1 * 3.5f;
                const float multCutoff = s_.splitter ? (lfo1 * s_.atten1 * 2.5f) : 0.0f;
                const float keyOctaves = s_.keyTrack * (midiNote - 60.0f) / 12.0f;
                const float totalCutoff = s_.cutoff * std::pow(2.0f, mpc::clamp(envOctaves + lfoOctaves + multCutoff + keyOctaves, -9.0f, 9.0f));

                // Dual ladder filter spacing
                const float spaceRatio1 = std::pow(2.0f, -s_.filtSpace * 1.5f);
                const float spaceRatio2 = std::pow(2.0f, s_.filtSpace * 1.5f);

                v.ladder1.set(totalCutoff * spaceRatio1, s_.reso1, s_.bassComp, sampleRate_);
                v.ladder2.set(totalCutoff * spaceRatio2, s_.reso2, s_.bassComp, sampleRate_);
            }

            v.glide.process();

            // Render Oscillators with Sync & Linear FM
            const float o1 = v.osc[0].process();

            if (s_.osc2Sync && v.osc[0].phase() < 0.01f)
                v.osc[1].resetPhase(0.0f);
            const float o2 = v.osc[1].process();

            // Linear FM on Osc 3
            if (s_.osc3FM > 0.001f)
            {
                const float fmOffset = o1 * s_.osc3FM * 400.0f;
                const float curHz = v.osc[2].phase(); // phase carrier
                v.osc[2].setFrequency(std::fmax(10.0f, curHz + fmOffset));
            }
            const float o3 = v.osc[2].process();
            const float o4 = v.osc[3].process();

            const float noise = (s_.noiseLvl > 0.001f) ? noiseGen_.process() : 0.0f;

            // Mixer sum
            const float rawMix = o1 * s_.oscLvl[0] + o2 * s_.oscLvl[1] + o3 * s_.oscLvl[2] + o4 * s_.oscLvl[3] + noise * s_.noiseLvl;

            // Saturating console mixer
            const float saturated = consoleSaturate(rawMix, s_.mixerDrive);

            // Filter processing
            float sigL = 0.0f;
            float sigR = 0.0f;

            if (s_.filtMode == 0) // Series
            {
                const float f1 = v.ladder1.process(saturated);
                const float f2 = v.ladder2.process(f1);
                sigL = f2;
                sigR = f2;
            }
            else if (s_.filtMode == 1) // Stereo
            {
                sigL = v.ladder1.process(saturated);
                sigR = v.ladder2.process(saturated);
            }
            else // Parallel
            {
                sigL = v.ladder1.process(saturated) * 0.7f;
                sigR = v.ladder2.process(saturated) * 0.7f;
            }

            // Gain scaling & Bass Level
            float voiceGain = aenv * v.velGain;
            if (v.isBass) voiceGain *= s_.bassLevel;

            // Stereo Pan Spread
            const float pan = mpc::clamp(v.pan + ((voiceIdx & 1) ? 0.05f : -0.05f), -1.0f, 1.0f);
            const float panL = 0.5f * (1.0f - pan);
            const float panR = 0.5f * (1.0f + pan);

            // Accumulate (headroom scaled for polyphony)
            const float voiceScale = 0.28f;
            outL[i] += sigL * voiceGain * panL * voiceScale;
            outR[i] += sigR * voiceGain * panR * voiceScale;
        }
    }

    void applyMasterProcessing(mpc::ProcessContext& ctx)
    {
        const int numFrames = ctx.numFrames;
        float* outL = ctx.outputs[0];
        float* outR = ctx.outputs[1];

        // Stereo BBD Delay calculation
        float targetDelaySamplesL = 0.0f;
        if (s_.delaySync && ctx.transport.tempoValid && ctx.transport.bpm > 20.0)
        {
            const float beats = divisionBeats(getInt(kDelayDiv));
            targetDelaySamplesL = beatsToSeconds(beats, ctx.transport.bpm) * sampleRate_;
        }
        else
        {
            targetDelaySamplesL = s_.delayTimeMs * 0.001f * sampleRate_;
        }
        targetDelaySamplesL = mpc::clamp(targetDelaySamplesL, 10.0f, (float)delayL_.maxDelay() - 10.0f);

        const float targetDelaySamplesR = mpc::clamp(targetDelaySamplesL * (1.0f + s_.delaySpace * 0.35f), 10.0f, (float)delayR_.maxDelay() - 10.0f);

        const float bendRate = s_.syncBend ? 0.0006f : 0.05f;

        for (int i = 0; i < numFrames; ++i)
        {
            // Exponential slew on delay read pointer
            curDelaySamplesL_ += bendRate * (targetDelaySamplesL - curDelaySamplesL_);
            curDelaySamplesR_ += bendRate * (targetDelaySamplesR - curDelaySamplesR_);

            const float dryL = outL[i];
            const float dryR = outR[i];

            // BBD Read
            float delReadL = delayL_.readLinear(curDelaySamplesL_);
            float delReadR = delayR_.readLinear(curDelaySamplesR_);

            if (s_.darkDelay)
            {
                delReadL = delayToneL_.process(delReadL);
                delReadR = delayToneR_.process(delReadR);
            }

            // Ping Pong feedback path
            const float fbL = s_.delayPing ? delReadR : delReadL;
            const float fbR = s_.delayPing ? delReadL : delReadR;

            delayL_.write(flushDenormal(dryL + softClip(fbL * s_.feedback)));
            delayR_.write(flushDenormal(dryR + softClip(fbR * s_.feedback)));

            // Wet/Dry mix
            float wetL = dryL + (delReadL - dryL) * s_.delayMix;
            float wetR = dryR + (delReadR - dryR) * s_.delayMix;

            // Analog Girth Peak Boost (+2.5 dB @ 110 Hz)
            wetL = girthFilterL_.process(wetL);
            wetR = girthFilterR_.process(wetR);

            // Squeal Guard: High-shelf attenuation when runaway energy occurs
            const float peakEnergy = std::fmax(std::fabs(wetL), std::fabs(wetR));
            if (s_.squealGuard && peakEnergy > 0.5f) // > -6 dBFS
            {
                wetL = squealFilterL_.process(wetL);
                wetR = squealFilterR_.process(wetR);
            }

            // Master Volume
            const float masterGain = volumeSmoother_.process();
            wetL *= masterGain;
            wetR *= masterGain;

            // Zero-latency -3.0 dBFS Brickwall Limiter (0.707 peak cap)
            if (s_.brickwall)
            {
                wetL = softClip(wetL * 1.35f) * 0.707f;
                wetR = softClip(wetR * 1.35f) * 0.707f;
            }

            outL[i] = flushDenormal(wetL);
            outR[i] = flushDenormal(wetR);
        }
    }

    float sampleRate_ = 44100.0f;
    SynthVoice voices_[kMaxVoices];
    VoiceAllocator<kMaxVoices> alloc_;

    int heldNotes_[16] = {0};
    int heldNoteCount_ = 0;
    int lowestHeldNote_ = -1;

    LFO lfo1_;
    LFO lfo2_;
    PinkNoise noiseGen_;
    MidiControllers controllers_;
    Smoother volumeSmoother_;

    DelayLine delayL_;
    DelayLine delayR_;
    float curDelaySamplesL_ = 4410.0f;
    float curDelaySamplesR_ = 5733.0f;

    SafeOnePoleLP delayToneL_;
    SafeOnePoleLP delayToneR_;
    SafeOnePoleLP squealFilterL_;
    SafeOnePoleLP squealFilterR_;

    SafeBiquad girthFilterL_;
    SafeBiquad girthFilterR_;

    float lfo1Buf_[kChunk] = {0};
    float lfo2Buf_[kChunk] = {0};
};

// Desktop hosts (FL Studio, MPC Software) get an editor that draws the MPC skin; see desktop_editor.h.
// The MPC itself (ARM Linux) builds the plain entry point.
#if defined(_WIN32)
#include "desktop_editor.h"
MPC_DESKTOP_PLUGIN_ENTRY(MATRATZE)
#else
MPC_PLUGIN_ENTRY(MATRATZE)
#endif
