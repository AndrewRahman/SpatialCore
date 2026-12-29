#pragma once

#include <array>
#include <vector>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>

#include <juce_dsp/juce_dsp.h>

#include <SpatialCore/Core/Types.h>
#include <SpatialCore/Core/DistanceCurves.h>
#include <SpatialCore/Core/SimpleBinauralCues.h>
#include <SpatialCore/Core/AirAbsorption.h>
#include <SpatialCore/Engine/TripleBufferIndex.h>
#include <SpatialCore/Algorithms/AllAlgorithms.h>
#include <SpatialCore/Binaural/HRTFDatabase.h>
#include <SpatialCore/Binaural/PartitionedConvolver.h>
#include <SpatialCore/Binaural/BinauralRenderer.h>
#include <SpatialCore/Binaural/HRTFProfile.h>
#include <SpatialCore/IO/OutputFormat.h>
#include <SpatialCore/IO/OutputFormatRegistry.h>
#include <SpatialCore/IO/SpeakerLayout.h>
#include <SpatialCore/IO/AmbisonicsCodec.h>

namespace spatialcore
{

//==============================================================================
// RenderEngine — per-object rendering engine facade (Phase 8 Plan 08-06, CORE-01)
//
// Wraps the 5 render paths formerly living as OpenSpatialDelayProcessor member
// functions (renderDirectBinauralHRTF, renderSimpleBinauralWoodworth,
// renderStereoVariant, renderAmbisonicsOutput, renderDiscreteSurround) into a
// single renderBlock(...) entry point, and owns the glitch-free three-slot
// (wait-free TripleBufferIndex) output-format switching machinery (locked IO-ownership decision — engine owns
// format switching, consumers just call setOutputFormat(...)).
//
// ENGINE BOUNDARY (D-02, locked): the engine receives per-object mono buffers
// that are ALREADY delayed, ALREADY feedback-processed, and ALREADY
// Doppler/pitch-shifted (the OSD-owned delay-line / feedback / Doppler /
// phase-vocoder pitch-shift engine stays OUTSIDE the engine, in the consumer).
// The engine does ONLY the spatialization step: HRTF convolution, binaural/
// stereo gain panning, ambisonics SH encode (plain AmbiX SN3D), or discrete-surround
// gain application — reproducing the EXACT 5-branch dispatch structure
// currently in OpenSpatialDelayProcessor::processBlock (D-09 — do not "clean
// up" or reorder the dispatch). The engine is latency-neutral: it introduces
// no delay lines and no phase vocoder of its own; the consumer's dry-path PDC
// wraps AROUND the engine, unaffected by this facade.
//
// Source hand-off shape is a C-style array / raw-pointer flat layout
// (RenderSources, mirroring OSD's sourceAccumBufPtrs[MAX_OBJECTS] +
// objDistGain[] arrays) — the least-diff shape against the existing call
// site. This is PROVISIONAL and flagged for ergonomic review in the
// Phase 10+ post-extraction refactor (locked decision, CONTEXT.md) — do not
// redesign it now.
//
// SC-13 (opt-in): when a consumer sets RenderBlockContext::engineComputesGains,
// the engine additionally owns per-object gain computation for the
// discrete-surround/Ambisonics path (objChannelGains, via the speaker
// algorithm chosen with setAlgorithmIndex(), VBAP by default — SC-18) and
// the simple-binaural path (objGains, via DirectBinauralAlgorithm +
// kDefaultBinauralProfiles) — the consumer no longer hand-builds a
// LayoutContext or dispatches an algorithm itself for those two fields. The flag defaults false, so a consumer that still
// precomputes these fields sees unchanged behaviour. SC-18 part 2: on a stereo-variant block
// the same flag also makes the engine fill objGainL, objGainR and stereoMode (the five stereo
// modes, indices 7..11 of the algorithm index map, scaled by the block's distance gain); with
// the flag false the consumer still supplies those three fields itself.
//
// Simple (Woodworth) binaural path (BUG-01, SpatialCore#15): the engine applies
// a position-blended rear/up/down cue bank (SimpleBinauralCues.h) to each mono
// source before the Woodworth pan gains, so sources behind, above and below the
// listener no longer sound identical to sources in front. The front half at
// ear level is bit-identical to the pre-change output, and there is no switch
// back to the flat sound (D-02).
//==============================================================================

//------------------------------------------------------------------------------
// Per-object mono source buffers + block-rate spatialization inputs, handed to
// renderBlock(...) by the consumer once per block. Every field here is a
// direct analog of a parameter/array the 5 render* methods previously read
// as either a function parameter or an OpenSpatialDelayProcessor member —
// enumerated in full in the 08-06-SUMMARY.md render-state dependency
// inventory (Pitfall 3 — nothing here may be dropped).
//------------------------------------------------------------------------------
struct RenderSources
{
    // Per-object ALREADY-delayed / ALREADY-feedback-processed / ALREADY-
    // Doppler-and-pitch-shifted mono buffers, one pointer per object slot,
    // each pointing at `numSamples` valid floats. Analog: sourceAccumBufPtrs
    // (direct-binaural path) generalized to every render path.
    const float* monoBuffers[MAX_SOURCES] = {};

    // Per-object enable/disable tap-fade envelope value, already advanced
    // per-sample by the consumer's tap-fade ramp — the engine reads this as
    // a per-sample gate/gain multiply exactly like the pre-move render
    // bodies did with tapFadeGain[t]. NOTE: per-sample values are supplied
    // via tapFadeGainPerSample below; this per-block array is unused by
    // renderBlock and retained only for symmetry with the pre-move
    // per-block enabled snapshot used to build sourceEnabled[] for the
    // direct-binaural HRTF path.
    bool sourceEnabledBlock[MAX_SOURCES] = {};

    // Per-sample tap-fade gain, one column per object, `numSamples` long,
    // pre-advanced by the consumer exactly as the old per-sample loops did
    // (tapFadeGain[t] ramped toward tapFadeTarget[t] each sample). Required
    // because every render path multiplies its spatialized output by this
    // envelope inside the per-sample loop, not just at block edges.
    const float* tapFadeGainPerSample[MAX_SOURCES] = {};

    // Per-object, per-sample distance-attenuation gain trajectory (already
    // interpolated block-start -> block-end by the consumer, matching the
    // pre-move `prevDistGain[t] + frac * (objDistGain[t] - prevDistGain[t])`
    // idiom). One pointer per object, `numSamples` long. Used by the direct-
    // binaural, ambisonics, and discrete-surround paths (NOT stereo/simple-
    // binaural, which fold distance into their own gain arrays already).
    const float* distGainPerSample[MAX_SOURCES] = {};

    // Positions this block (post-trajectory), used for HRTF HRIR updates
    // (direct-binaural) and per-sample SH coefficient computation
    // (ambisonics). Degrees, matching ObjectState.
    ObjectState objects[MAX_SOURCES] = {};

    // Whether each object slot is "live" this block (enabled OR still
    // fading out) — gates HRIR updates / SH coefficient recompute exactly
    // as the pre-move `if (objects[t].enabled)` guards did.
    bool objectLive[MAX_SOURCES] = {};

    int numSamples = 0;

    // --- Distance curves (DIST-01, SpatialCore#4) ---
    // The attenuation curve of each object, read only when
    // RenderBlockContext::engineComputesDistance is set. Every slot defaults to
    // DistanceCurve::Inverse, the curve the library has always used. It may change on any
    // block: the engine ramps to the new gain across that block.
    DistanceCurve distanceCurve[MAX_SOURCES] = {};
};

//------------------------------------------------------------------------------
// Block-rate gain/context data pre-computed by the consumer (identical to
// what OpenSpatialDelayProcessor::processBlock computed before dispatch) and
// handed to renderBlock(...) alongside RenderSources. Kept as a separate
// struct because these are per-format-branch, not universally required per
// source, mirroring the original 5 methods' distinct parameter lists.
//------------------------------------------------------------------------------
struct RenderBlockContext
{
    // Simple (Woodworth) binaural path: current-block target gains per
    // object (DirectBinauralAlgorithm::computeBinauralGains output).
    BinauralGains objGains[MAX_SOURCES] = {};

    // Stereo-variant path: current-block target L/R gains per object. By default
    // the consumer computes them (its stereoMode switch — VBAP/XY/MS/Blumlein/
    // Equal-Power); when engineComputesGains is set the engine fills objGainL,
    // objGainR and stereoMode itself on a stereo-variant block (SC-18 part 2,
    // OSP Phase 3 D-06), overwriting any values supplied here.
    float objGainL[MAX_SOURCES] = {};
    float objGainR[MAX_SOURCES] = {};
    int   stereoMode = 0;

    // Discrete-surround path: current-block target per-speaker gains per
    // object (algorithm->computeGains output, up to MAX_SPEAKERS=16).
    float objChannelGains[MAX_SOURCES][MAX_SPEAKERS] = {};

    // Ambisonics path inputs. The Ambisonics stream is plain AmbiX SN3D
    // (SpatialCore#32) and no longer reads sampleRate; the field stays for
    // the other paths and for source compatibility.
    int ambiOrder = 0;
    double sampleRate = 48000.0;

    // Active output format + dispatch flags for this block. By default the
    // consumer resolves these itself (the format-setting API below is what
    // POPULATES the engine's layout state across blocks; the per-block
    // snapshot is still handed in explicitly to keep renderBlock a pure
    // function of its inputs for testability). When engineDerivesDispatch is
    // set (SC-16, below), the engine overwrites activeFormat, isStereoVariant,
    // isBinaural, isAmbiOutput and ambiOrder from its own layout snapshot and
    // the consumer's values for those five fields are ignored.
    OutputFormat activeFormat = OutputFormat::Binaural;
    bool isStereoVariant = false;
    bool isBinaural = false;
    bool isAmbiOutput = false;
    bool useHRTF = false;

    // SC-13: when true, RenderEngine computes objChannelGains/objGains
    // internally (via the speaker algorithm selected with setAlgorithmIndex(),
    // VBAP by default, for surround/Ambisonics and DirectBinauralAlgorithm for
    // simple binaural) before dispatch, instead
    // of reading consumer-precomputed values. Defaults false so every
    // existing caller — including SpatialCore's own RenderEngineTests — sees
    // byte-for-byte unchanged behaviour; this is additive, not a major bump.
    // Fills objChannelGains/objGains and, on a stereo-variant block, objGainL,
    // objGainR and stereoMode (SC-18 part 2, D-06); with the flag false the
    // consumer supplies all of these.
    bool engineComputesGains = false;

    // SC-16: when true, renderBlock() acquires the engine's layout once for
    // the block and derives activeFormat, isStereoVariant, isBinaural,
    // isAmbiOutput and ambiOrder from that snapshot's format, so the dispatch
    // and the layout it renders against can never come from two different
    // output-format switches. The consumer's values for those five fields are
    // ignored. useHRTF, stereoMode, sampleRate, objGainL and objGainR stay
    // consumer-supplied. Defaults false so every existing caller — including
    // SpatialCore's own RenderEngineTests — sees byte-for-byte unchanged
    // behaviour; this is additive, not a major bump.
    bool engineDerivesDispatch = false;

    // SC-20: click-free output-format switching, opt-in. When true, a block that
    // sees a newly published layout (setOutputFormat() since the previous block)
    // does not take it yet: it renders once more with the layout the engine
    // already holds and fades its output linearly to zero (the last sample is
    // exactly 0). The next block takes the newest published layout, starts every
    // render path's gain interpolation at that block's own targets (no glide from
    // the stale gains of whenever that path last ran) and fades in from zero (the
    // first sample is exactly 0). The new format is therefore heard one block
    // later and a switch costs a two-block dip. Several setOutputFormat() calls
    // between two blocks still give one fade-out and one fade-in, of the last
    // format. A setOutputFormat() that lands while a block is choosing its
    // layout is taken up by the next block and fades the same way; it is never
    // heard unfaded. The first block after prepare() never fades, and getBlockLayout()
    // always reports the layout the block actually rendered (the held one during
    // the fade-out block). Only the channels the block's path writes are faded;
    // wait-free, no allocation, lock or logging. Defaults false so every existing
    // caller, including SpatialCore's own RenderEngineTests, sees byte-for-byte
    // unchanged behaviour; this is additive, not a major bump.
    bool engineFadesFormatSwitch = false;

    // D-15, engineSelectsHRTF: when true, renderBlock() sets useHRTF itself from its own active renderer
    // (useHRTF = ! isSimpleMode()) after claiming any ready profile, and the consumer's
    // useHRTF is ignored. While a switch between Simple (profile 0) and an HRTF profile is
    // fading, the engine renders the Woodworth path and the HRTF path and blends them with
    // the renderer crossfade's equal-power ramp, so a Simple <-> HRTF switch is as click-free
    // as an HRTF <-> HRTF one. The Woodworth path may therefore run during an HRTF fade and
    // reads objGains, so on a binaural, non-stereo-variant block this flag also makes the engine
    // compute objGains itself, as engineComputesGains does (WR-06): no flag combination can leave
    // the Simple path running on zero gains. objGains you supply on such a block are overwritten;
    // objChannelGains stay yours unless you also set engineComputesGains.
    // Only a binaural, non-stereo-variant block is affected; every other format renders as it
    // always did. Defaults false so every existing caller -- including OpenSpatialDelay's
    // derive-useHRTF-itself flow -- sees unchanged behaviour from this flag. It is NOT
    // byte-for-byte unchanged against the pre-Phase-3 engine: three changes apply to every
    // consumer regardless of any flag, namely the Simple path's rear/up/down cue bank (BUG-01),
    // the sample-based renderer crossfade (kMinRendererXfadeSamples) and the convolver warm-up
    // that now waits for one IR length of samples (see docs/integration-guide.md, "Fades and
    // warm-up are timed in samples"). The flag itself is additive, not a major bump.
    bool engineSelectsHRTF = false;

    // --- Distance curves (DIST-01, SpatialCore#4) ---
    // When true, the engine computes every object's distance gain itself, from
    // RenderSources::objects[t].distance and RenderSources::distanceCurve[t], and
    // distGainPerSample is ignored (it may stay null). While it stays set, the gain runs
    // linearly from the previous block's value to this block's, so a moving object or a
    // curve switch does not click.
    //
    // Set it together with engineComputesGains. The simple-binaural and stereo-variant gain
    // arrays carry the distance, so the curve takes effect there only where the engine fills
    // them: objGains with engineComputesGains or engineSelectsHRTF, objGainL/objGainR with
    // engineComputesGains. Arrays you supply yourself are used as they are.
    //
    // The first block after prepare(), or after a block without the flag:
    //   - HRTF, Ambisonics and discrete surround: the distance gain starts at that block's
    //     own value, with no ramp from what played before;
    //   - simple binaural and stereo variants: the gains ramp from the last ones that path
    //     rendered, which prepare() does not reset.
    // So set the flag once and leave it: toggling it during playback can step the level
    // within one sample on the first three paths, when the gain you supplied differs from
    // the curve's.
    //
    // Defaults false, so every existing caller renders byte-for-byte as before; this is
    // additive, not a major bump.
    bool engineComputesDistance = false;

    //--------------------------------------------------------------------------
    // DIST-02, SpatialCore#5: when true, each object's mono signal passes through its own
    // AirAbsorption filter (Core/AirAbsorption.h) before the render path, so its high
    // frequencies roll off as objects[t].distance grows. It runs once per object, ahead of
    // the distance gain and the tap fade, on all five paths; the consumer's buffers are only
    // read. Distance 0 is exactly transparent. Switching the flag on or off between blocks
    // glides, so it does not click: after it goes off the filters open over about 0.25 s and
    // the stage then stops. A block longer than prepare()'s maxBlockSize is rendered in
    // pieces while the stage runs, on every path (D-11). On the four paths other than direct
    // HRTF, that block's gain and position ramps then finish within its first piece
    // (maxBlockSize samples) instead of spanning the whole block. The engineComputesDistance ramp
    // on HRTF, Ambisonics and discrete surround still spans the whole block. Defaults false: a
    // consumer that never sets it renders byte for byte as before and runs no filter.
    //--------------------------------------------------------------------------
    bool engineAppliesAirAbsorption = false;
};

//==============================================================================
// SC-18: algorithm index map for RenderEngine::setAlgorithmIndex().
//
// This is the saved-preset contract shared with OpenSpatialDelay: its editor
// ids are index + 1 and its stereo modes are index - 7. Never renumber or
// reorder these.
//==============================================================================
inline constexpr int kAlgorithmIndexAmbisonics = 0;
inline constexpr int kAlgorithmIndexConstantPower = 1;
inline constexpr int kAlgorithmIndexDBAP = 2;
inline constexpr int kAlgorithmIndexKNN = 3;
inline constexpr int kAlgorithmIndexMDAP = 4;
inline constexpr int kAlgorithmIndexVBAP = 5;
inline constexpr int kAlgorithmIndexVBIP = 6;
inline constexpr int kAlgorithmIndexEqualPower = 7;
inline constexpr int kAlgorithmIndexStereoVBAP = 8;
inline constexpr int kAlgorithmIndexXYPair = 9;
inline constexpr int kAlgorithmIndexMSEncode = 10;
inline constexpr int kAlgorithmIndexBlumlein = 11;
inline constexpr int kNumAlgorithmIndices = 12;
inline constexpr int kNumSpeakerAlgorithmIndices = 7;

static_assert (kNumSpeakerAlgorithmIndices + 1 == NUM_ALGORITHMS,
               "The speaker algorithm list plus DirectBinaural must cover every algorithm in AllAlgorithms.h");

//==============================================================================
// EngineState — every implicit render-state dependency the 5 render* methods
// read or wrote as OpenSpatialDelayProcessor members, now owned by the engine
// instance instead (Pitfall 3 — every one of these is REQUIRED, none dropped).
// This is gain-interpolation / renderer / layout state that persists block to
// block, as opposed to RenderSources/RenderBlockContext above which are
// re-supplied fresh every renderBlock(...) call.
//==============================================================================
class RenderEngine
{
public:
    RenderEngine();
    ~RenderEngine();

    //--------------------------------------------------------------------------
    // Prepare engine-owned DSP state for a given sample rate / block size —
    // analog of the slice of OpenSpatialDelayProcessor::prepareToPlay that
    // touched engine-owned state: lfeFilter.prepare()/reset() + 120 Hz
    // low-pass coefficient set, and sizing the direct-binaural HRTF pass's
    // per-source accumulation + wet buffers. Does NOT touch delay lines,
    // phase vocoder, or any other OSD-owned DSP (out of the engine boundary).
    //
    // Thread contract (WR-04): call it from the same thread as setHRTFProfile()
    // (the message thread; JUCE's prepareToPlay on a host that calls it elsewhere
    // must not overlap a setHRTFProfile() call), and never while renderBlock() is
    // running. Once a profile has been requested, prepare() stops the engine's HRTF
    // loader thread and starts a new one, so it BLOCKS until a load already in
    // flight finishes (a built-in file is up to 36 MB, a shared-folder file up to
    // kMaxSharedHRTFFileBytes, 256 MB; the wait gives up after 15 s). It then
    // re-issues the current request; an unclaimed result from before the call is
    // discarded. An engine that never had a profile requested starts no thread
    // and never blocks.
    //--------------------------------------------------------------------------
    void prepare (double sampleRate, int maxBlockSize);

    //--------------------------------------------------------------------------
    // Per-block entry point. Reproduces the EXACT 5-branch dispatch structure
    // from the pre-move OpenSpatialDelayProcessor::processBlock (D-09 — do
    // not reorder or simplify):
    //   isStereoVariant                -> renderStereoVariant
    //   isBinaural && useHRTF          -> renderDirectBinauralHRTF
    //   isBinaural                     -> renderSimpleBinauralWoodworth
    //   isAmbiOutput                   -> renderAmbisonicsOutput
    //   else                           -> renderDiscreteSurround
    //
    // outL/outR/outChannels: raw write pointers into the consumer's output
    // buffer for this block (same shape as juce::AudioBuffer::getWritePointer
    // results in the pre-move code) — the engine does NOT own or allocate the
    // output buffer. numOutCh is the number of valid pointers in outChannels.
    //
    // Writes RAW WET signal only — no dry/wet mix, no output-gain, no
    // limiter, no dry-path PDC (all of that stays in the consumer, applied
    // once after renderBlock returns, exactly as processBlock's post-dispatch
    // single-point dry/wet mix block does today).
    //--------------------------------------------------------------------------
    void renderBlock (const RenderSources& sources,
                       const RenderBlockContext& blockCtx,
                       float* const* outChannels,
                       int numOutCh);

    //--------------------------------------------------------------------------
    // Format-setting API — owns the glitch-free three-slot layout handoff
    // (a wait-free TripleBufferIndex, SC-16) that replaced the two-slot swap
    // moved from OSD's OutputLayoutState/activateLayout (locked IO-ownership
    // decision: the engine owns glitch-free format switching so every future
    // consumer, e.g. OSP, gets it for free).
    //
    // setOutputFormat() thread contract:
    //   - message thread only, and single-writer: never call it from two
    //     threads at once. The engine does NOT serialise writers: a consumer
    //     with more than one non-realtime caller (for example a UI handler
    //     and the host's prepare callback, which some hosts run on a worker
    //     thread) must serialise them itself, with a mutex or by funnelling
    //     them onto one thread. Two overlapping calls fill the same layout
    //     slot concurrently, which is undefined behaviour. Debug builds
    //     jassert on overlapping entry;
    //   - allocating (it builds the speaker layout, decode matrix and VBAP
    //     triplets), so never from the audio thread;
    //   - safe to call any number of times between two blocks: the layout is
    //     filled in a slot the audio thread does not hold, superseded calls are
    //     skipped whole, and the next block renders the last call.
    //
    // getActiveOutputFormat() / getActiveLayout() are the WRITER-thread view:
    // the most recently published layout, callable only from the thread that
    // calls setOutputFormat(). A call made on the render thread while a
    // different thread is the writer is counted (getWriterViewOnRenderThreadCount())
    // and asserts in debug builds (SC-17). Audio-thread code reads the layout
    // through getBlockLayout() after renderBlock().
    //--------------------------------------------------------------------------
    void setOutputFormat (OutputFormat format);
    OutputFormat getActiveOutputFormat() const;

    //--------------------------------------------------------------------------
    // SC-13: selects which of kDefaultBinauralProfiles the engine-owned
    // simple-binaural gain computation uses when engineComputesGains is set.
    // Message-thread only, matching DirectBinauralAlgorithm.cpp's existing
    // index convention (1-based, clamped to 0..4 internally via index - 1).
    //--------------------------------------------------------------------------
    void setBinauralProfileIndex (int index) { binauralProfileIndex_ = index; }

    //--------------------------------------------------------------------------
    // SC-18: selects the algorithm that computes objChannelGains when
    // engineComputesGains is set. Callable from any non-audio thread; lock-free
    // (one relaxed atomic store). The value is clamped to
    // [0, kNumAlgorithmIndices - 1]. renderBlock() reads it once per block and
    // only when engineComputesGains is set. Indices 0..6 select the speaker
    // algorithm; 7..11 are the five stereo modes (Equal Power, Stereo VBAP, XY Pair,
    // MS Encode, Blumlein), whose gains the engine computes on a stereo-variant block
    // (SC-18 part 2). A speaker layout rendered with a stereo index uses VBAP, and the
    // Stereo format rendered with a speaker index uses Equal Power. The
    // default is VBAP, so a consumer that never calls this renders exactly as
    // before.
    //--------------------------------------------------------------------------
    void setAlgorithmIndex (int index);
    int getAlgorithmIndex() const;

    struct LayoutState
    {
        OutputFormat format = OutputFormat::Binaural;
        SpeakerLayout layout {};
        float ambiDecodeMatrix[MAX_SPEAKERS][MAX_SPEAKERS] = {};
        int ambiNumSpeakers = 0;
        // buildVBAPTripletsForLayout's regular triplets, then
        // appendLowerHemisphereTriplets' nadir caps and pair-pan wedges
        // (VBAPTriplet::kind(); empty for flat and non-speaker formats).
        std::vector<VBAPTriplet> vbapTriplets;
    };
    // Writer-thread view: the most recently published layout, callable only
    // from the thread that calls setOutputFormat(). Not a per-block snapshot —
    // the audio thread obtains its layout once per block inside renderBlock()
    // (SC-16) and must never use this accessor: a call from the render thread
    // while a different thread is the writer is counted and, in debug builds,
    // asserts (SC-17). Use getBlockLayout() on the audio thread.
    const LayoutState& getActiveLayout() const;

    //--------------------------------------------------------------------------
    // SC-17 / SpatialCore#24 ("A+"): the RENDER-thread view of the layout.
    //
    // Returns the layout snapshot the most recent renderBlock() acquired and
    // rendered with. It never acquires: a second acquire could hand back a slot
    // newer than the one the block used, and a consumer that chose a channel
    // map from it would pair one format's samples with another format's map.
    // Valid on the render thread until that thread's next renderBlock(). Before
    // the first renderBlock() it is the reader's initial slot (the default
    // Binaural layout). Call it AFTER renderBlock() to learn what the block
    // rendered.
    //
    // Wait-free: one pointer load, no allocation, no lock.
    //--------------------------------------------------------------------------
    const LayoutState& getBlockLayout() const noexcept;

    // Diagnostic for tests: how many times getActiveLayout() /
    // getActiveOutputFormat() was called on the render thread while a different
    // thread was the writer. 0 for a single-threaded harness that both writes
    // and renders.
    int getWriterViewOnRenderThreadCount() const noexcept;

    // Diagnostic (RTSF-03, D-09, D-04): how many times swapActiveRenderer() or
    // getPrepareRendererIndex() was called on the render thread while a different thread was
    // the writer (it called setOutputFormat(), or one of those two legacy methods). Same rule
    // as getWriterViewOnRenderThreadCount() (SC-17): 0 for a harness whose one thread both
    // renders and swaps. Every build counts; Debug builds also assert. The call still runs
    // exactly as before. Any thread, lock-free.
    int getLegacyRouteWrongThreadCount() const noexcept;

    // Diagnostic (D-11, D-04): how many renderBlock() calls carried more samples than
    // prepare()'s maxBlockSize. Such a block is rendered completely and nothing is dropped:
    // the direct-binaural HRTF path renders it in pieces of at most maxBlockSize, every other
    // path needs no block-sized buffer. It does not allocate and does not assert, because it is
    // handled. A zero-length block returns at once and is not counted. Any thread, lock-free.
    int getOversizedBlockCount() const noexcept;

    // Diagnostic (INTG-02, D-05, D-06, SpatialCore#14): how many renderBlock() calls rendered a
    // path that reads consumer-supplied gains while no gains were supplied. A block is counted
    // when (1) the consumer's engineComputesGains is false, (2) the block renders a gain-reading
    // path (the Simple binaural path reads objGains, a stereo variant reads objGainL and
    // objGainR, discrete surround reads objChannelGains for the layout's speakers), (3) at
    // least one object is active (live, with a mono and a tap-fade buffer, and a tap fade
    // above 0 at the first or last sample of the block) and (4) every active object's gains
    // on that path are exactly zero. A consumer that supplies gains for any object has chosen
    // the supplied mode, and one deliberately silent object is legitimate, so neither is
    // counted. Such a block still renders exactly what the consumer supplied (silence): the
    // engine never computes gains on the consumer's behalf. Every build counts every such
    // block; a Debug build also asserts on the first one of an engine. The direct-binaural
    // HRTF path, every Ambisonics format, a binaural block whose engineSelectsHRTF filled
    // objGains, a block with no active object and a zero-length block are never counted. The
    // check reads the finished per-block context, so with engineDerivesDispatch it judges the
    // path the engine actually renders. A consumer's own tests should assert this stays 0.
    // Any thread, lock-free; the render path allocates, locks and logs nothing for it.
    int getUnsuppliedGainsBlockCount() const noexcept;

#if JUCE_UNIT_TESTS
    //--------------------------------------------------------------------------
    // Test-only entry point (mirrors ADMOSCReceiver::testProcessOSCMessage).
    // Installs a function that renderBlock() calls once per
    // engineFadesFormatSwitch block, at the point where that block's single
    // fresh-bit load found nothing fresh, so a test can publish a layout
    // exactly inside the former SC-20 publish-after-check window. The members
    // are plain (not atomic): set it only while no renderBlock() is in flight
    // (tests set it from the rendering thread between blocks). nullptr clears.
    //--------------------------------------------------------------------------
    void setLayoutPeekHookForTesting (void (*hook) (void*), void* context) noexcept
    {
        layoutPeekHook_ = hook;
        layoutPeekHookContext_ = context;
    }
#endif

    //--------------------------------------------------------------------------
    // Escape hatches (D-02 -- leaf classes stay public). The LEGACY HRTF route, kept for
    // OpenSpatialDelay's current calls until the next major version (RTSF-03, D-09). The safe
    // route is setHRTFProfile() below; do not mix the two on one engine.
    //
    // Thread contract, one line per method:
    //   getBinauralRenderer (i)        any thread may call it and read the renderer. Mutating that
    //                                  renderer or its hrtfDatabase (a load, unload, setProfile)
    //                                  is allowed only on the renderer getPrepareRendererIndex()
    //                                  names, only once the crossfade that follows the last
    //                                  swapActiveRenderer() has started and ended (see "The
    //                                  documented flow" below), and never from the audio thread.
    //                                  A mutation of a renderer the audio thread is using (the
    //                                  active one, or the source of a running crossfade, as of
    //                                  the last rendered binaural block) still runs, but is
    //                                  counted by HRTFDatabase::getMutationWhileInUseCount() and
    //                                  asserts in Debug. A mutation of the renderer a swap just
    //                                  replaced, made before the next block, is counted too, but
    //                                  later: when that block starts the crossfade from it, not
    //                                  when the mutation runs (swapActiveRenderer() clears the
    //                                  mark, so the mark alone cannot see that window). No count
    //                                  is made if no block ever crossfades from that renderer
    //                                  (audio stopped, a format that does not use the HRTF
    //                                  renderers, or a swap back to the same renderer): nothing
    //                                  read it, and there is no assert in that case.
    //   getActiveRendererIndexAtomic() any thread (an atomic; only the audio thread and
    //                                  swapActiveRenderer() store to it).
    //   getPrepareRendererIndex()      message thread only.
    //   swapActiveRenderer()           message thread only. A call made on the render thread while
    //                                  another thread is the writer is counted by
    //                                  getLegacyRouteWrongThreadCount() and asserts in Debug (the
    //                                  SC-17 pattern); the call still runs.
    //   isRendererCrossfadeActive()    any thread (an atomic). True only while a crossfade runs.
    //   isPrepareRendererFree()        any thread (atomics). The question to ask before a load.
    //
    // The documented flow: load into getBinauralRenderer (getPrepareRendererIndex()), setProfile
    // on it, then swapActiveRenderer(). Do not start the next load straight after the swap:
    // swapActiveRenderer() flips the active index at once, but the old renderer is still the
    // crossfade source (or is still being rendered) until a block has run. Poll
    // isPrepareRendererFree() and load once it is true. It is false from the swap until a block
    // has completed that saw the swap and, if that block started a crossfade, until the
    // crossfade has ended. It turns true after ONE block on a path that does not use the HRTF
    // renderers (stereo variant, Ambisonics, discrete surround, the Simple path), where
    // isRendererCrossfadeActive() never turns true, and after the crossfade has ended on the
    // binaural HRTF path. Do not wait on isRendererCrossfadeActive() alone: it reads false
    // between the swap and the first block as well as after the crossfade. If the host is not
    // calling renderBlock() (transport stopped, plugin suspended) no block can complete, so
    // isPrepareRendererFree() stays false; nothing is reading either renderer then and a load
    // is safe, but the first binaural block after the host resumes crossfades from the renderer
    // you reloaded, and that is counted (see the mutation counter above). The answer is a
    // snapshot: it cannot stop a format switch to binaural from landing while a load is in
    // flight. The prepare-index bookkeeping mirrors setOutputFormat()'s layout swap; the
    // profile-load body itself (SOFA file IO via HRTFDatabase::loadFromFile) is consumer-side
    // glue, not engine logic. The route stays until the next major version.
    //--------------------------------------------------------------------------
    BinauralRenderer& getBinauralRenderer (int index) { return binauralRenderers[static_cast<size_t> (index)]; }
    std::atomic<int>& getActiveRendererIndexAtomic() { return activeRendererIndex; }

    int getPrepareRendererIndex() const;
    void swapActiveRenderer();
    bool isRendererCrossfadeActive() const { return rendererXfadeActive_.load (std::memory_order_acquire); }

    /** True when no block still has to read the renderer the last swapActiveRenderer() replaced:
        no crossfade is running and a block has completed since the swap (RTSF-03, WR-02). That
        is the condition for the next load into getBinauralRenderer (getPrepareRendererIndex()).
        True from the start and after prepare(). False after a swap until one block has completed
        (so it stays false while the host is not rendering). Any thread; acquire loads only, no lock. */
    bool isPrepareRendererFree() const noexcept
    {
        // The order of the two reads is load-bearing (WR-02). A block that starts a crossfade
        // stores the fade flag (release) during the block and stores swapGenerationHandled_
        // (release) at its end. Reading the generation pair FIRST: once this acquire load sees
        // handled == generation, the fade-start store of that block happens-before it, so the
        // fade-flag read after it sees true (or a later value). Reading the flag first would let a
        // poller see false, be preempted across a whole block, then see handled == generation
        // and answer true while that block's crossfade is reading the replaced renderer.
        if (swapGenerationHandled_.load (std::memory_order_acquire) != swapGeneration_.load (std::memory_order_acquire))
            return false;
        return ! rendererXfadeActive_.load (std::memory_order_acquire);
    }

    // Renderer crossfade length (a profile swap). Counted in elapsed SAMPLES, fixed when the
    // fade starts: max (kRendererXfadeBlocks x the block size at that moment,
    // kMinRendererXfadeSamples). A pure block count made the fade 8 x 32 = 256 samples long at
    // 32-sample blocks, shorter than the HRIRs it blends; the sample floor keeps it at least 85 ms
    // at 48 kHz at any block size. At 512-sample blocks and above it is the old 8-block fade.
    static constexpr int kRendererXfadeBlocks = 8;
    static constexpr int kMinRendererXfadeSamples = 4096;

    //--------------------------------------------------------------------------
    // Engine-owned HRTF profile switching (DATA-01, D-04, D-05, D-06).
    //
    // One call replaces the consumer's load / swap / timer glue. setHRTFProfile()
    // only stores the request and wakes one engine-owned worker thread; the worker
    // resolves the profile (shared folder, then the embedded copy, then a reported
    // error), loads it into the renderer the audio thread is not using, and hands
    // it over through a one-slot atomic mailbox. The audio thread claims it at the
    // top of a block and crossfades with the existing renderer crossfade. Audio
    // keeps playing the current profile until the new one is ready, and a failed
    // load never mutes anything: the current profile keeps playing and the status
    // says what went wrong.
    //
    // Thread contract:
    //   - setHRTFProfile(), waitForHRTFProfileIdle(), setSharedHRTFFolderForTesting():
    //     message thread (or the single test thread). Never the audio thread. prepare()
    //     shares the loader-thread bookkeeping with setHRTFProfile() and must not overlap it
    //     (see prepare() above); nothing here is guarded by a lock, by design, so the
    //     message thread is never made to wait on a join.
    //   - getHRTFProfileStatus(): any thread, lock-free.
    //   - The SOFA load (up to 36 MB built in, up to 256 MB
    //     from the shared folder) runs on the worker only. setHRTFProfile()
    //     returns at once. The worker is started by the first request after
    //     prepare(); an engine that never gets a request starts no thread.
    //   - Profile numbering is HRTFProfile.h's: 0 Simple, 1..5 the SOFA profiles.
    //
    // Most recent request wins. Requests made before the first prepare() are held
    // and served after it. Requesting the profile that is already active and
    // settled does nothing; requesting a profile whose last load failed retries it.
    //
    // Mixing these calls with swapActiveRenderer() / getPrepareRendererIndex() /
    // getBinauralRenderer() loads on one engine is unsupported: pick one way.
    //--------------------------------------------------------------------------
    void setHRTFProfile (int profileIndex);

    /** Lock-free snapshot, safe from any thread. Use describeHRTFProfileStatus()
        (allocates) on the reader's own thread to turn it into text. */
    HRTFProfileStatus getHRTFProfileStatus() const noexcept;

    /** True once no request is pending and no load is running (it does not wait for
        the audio thread to claim the result). Message or test thread only. */
    bool waitForHRTFProfileIdle (int timeoutMs);

    /** Overrides getSharedHRTFFolder() for this engine (the real folder is root-owned
        and shared by the whole machine). Message thread, before or between requests. */
    void setSharedHRTFFolderForTesting (const juce::File& folder);

    /** TEST-ONLY. Not part of the consumer API: a plugin must never call it. While enabled,
        the worker throws std::bad_alloc where a profile load would start, so a test can
        exercise the failure path that an out-of-memory load takes: the request settles as
        Failed / HRTFProfileProblem::LoadFailed and the current profile keeps playing. Any
        thread; the default is off. It is declared unconditionally, like
        setSharedHRTFFolderForTesting(), because a compile guard would change the class layout
        between SpatialCore's own build and a consumer's, which is an ODR hazard. */
    void setLoaderFailureForTesting (bool enabled);

private:
    class HRTFProfileLoader;   // defined in RenderEngine.cpp; a nested class sees the private state below

    //--------------------------------------------------------------------------
    // The 5 render paths (verbatim-transplanted bodies, Task 2). Internal —
    // renderBlock() is the only public entry point, matching the pre-move
    // shape where these were private OpenSpatialDelayProcessor members.
    //--------------------------------------------------------------------------
    // activeIdx is the one acquire-load of activeRendererIndex for this block. With simpleCtx
    // null this is the legacy path, bit for bit: both renderers are treated as HRTF renderers.
    // With simpleCtx set (engineSelectsHRTF, D-15) it also handles a fade in which exactly one
    // side is a Simple (profile 0) renderer: that side is the Woodworth path, run once into
    // simpleWetL_/simpleWetR_. Returns true when the Woodworth path ran this block.
    bool renderDirectBinauralHRTF (const RenderSources& sources, float* outL, float* outR, int numOutCh,
                                    int activeIdx, const RenderBlockContext* simpleCtx = nullptr);
    // D-11: renders one piece of at most preparedMaxBlock_ samples of an HRTF block. The
    // per-source work buffers are sized by prepare() for exactly that many samples, so a piece
    // never needs a grow. renderDirectBinauralHRTF calls it once for a block of at most the
    // prepared size (the consumer's own pointers) and once per piece for an oversized block.
    bool renderDirectBinauralHRTFChunk (const RenderSources& chunk, float* outL, float* outR,
                                         int activeIdx, const RenderBlockContext* simpleCtx);
    // D-15: the one function a binaural block goes through when engineSelectsHRTF is set. Plain
    // Simple and plain HRTF (including HRTF <-> HRTF) call exactly the path the flag-off dispatch
    // would, so the output is bit-identical; only a Simple <-> HRTF fade blends the two paths.
    // Returns true when the Woodworth path ran this block.
    bool renderBinauralWithProfileFade (const RenderSources& sources, const RenderBlockContext& ctx,
                                         float* outL, float* outR, int numOutCh);
    // Starts the renderer crossfade when the active renderer changed since the last block.
    void beginRendererFadeIfSwapped (int activeIdx, int numSamples);
    // Ends the renderer crossfade and hands the faded-out renderer back to the loader.
    void endRendererFade();
    // Simple binaural path: applies the position-blended rear/up/down cue bank
    // from SimpleBinauralCues.h before the Woodworth pan gains (BUG-01); the
    // front half at ear level is unchanged. Cue filter state is engine-owned
    // and zeroed when this path resumes after another one.
    void renderSimpleBinauralWoodworth (const RenderSources& sources, const RenderBlockContext& blockCtx,
                                         float* outL, float* outR, int numOutCh);
    void renderStereoVariant (const RenderSources& sources, const RenderBlockContext& blockCtx,
                               float* outL, float* outR, int numOutCh);
    void renderAmbisonicsOutput (const RenderSources& sources, const RenderBlockContext& blockCtx,
                                  float* const* outChannels, int numOutCh);
    void renderDiscreteSurround (const RenderSources& sources, const RenderBlockContext& blockCtx,
                                  const LayoutState& layout,
                                  float* const* outChannels, int numOutCh);

    // The 5-branch dispatch of renderBlock() (D-09). Returns true when the Woodworth path ran.
    bool dispatchRenderPath (const RenderSources& sources, const RenderBlockContext& ctx, const LayoutState& layout,
                              float* const* outChannels, int numOutCh);

    // DIST-02, SpatialCore#5: dispatchRenderPath() behind the per-object air-absorption filters,
    // in pieces of at most preparedMaxBlock_ samples (the size of airScratch_, D-11).
    bool renderWithAirAbsorption (const RenderSources& sources, const RenderBlockContext& ctx, const LayoutState& layout,
                                   float* const* outChannels, int numOutCh);

    void activateLayout (OutputFormat format);

    // INTG-02: true when this block renders a gain-reading path on gains the consumer never
    // supplied (the public unsupplied-gains diagnostic). ctx is the finished per-block context.
    // Fixed-size loops only: no allocation, lock or logging (DR-1).
    bool blockHasUnsuppliedGains (const RenderSources& src, const RenderBlockContext& ctx,
                                   const LayoutState& layout) const noexcept;

    //--------------------------------------------------------------------------
    // SC-13: engine-owned gain computation, used only when the consumer sets
    // RenderBlockContext::engineComputesGains. Fills ctx.objChannelGains (via
    // the algorithm chosen by algorithmIndex_) and ctx.objGains (via binauralAlgorithm_) for every
    // live object. On a stereo-variant block it also fills objGainL, objGainR
    // and stereoMode (SC-18 part 2, D-06), never when binauralOnly is set.
    //--------------------------------------------------------------------------
    // With binauralOnly set (engineSelectsHRTF without engineComputesGains, WR-06) only
    // ctx.objGains is filled and objChannelGains is left as the consumer supplied it.
    void computeObjectGains (const RenderSources& sources, const LayoutState& layout,
                              RenderBlockContext& ctx, bool binauralOnly = false);

    //--------------------------------------------------------------------------
    // SC-16: the one place a block obtains its layout. renderBlock() calls
    // this at most once per block (with engineFadesFormatSwitch, a block that
    // holds its layout or fades it out renders the reader's own slot without
    // acquiring) and passes the same snapshot to the dispatch derivation, the
    // SC-13 gain computation and the discrete-surround speaker routing; no
    // render path reads the active-layout state again.
    //--------------------------------------------------------------------------
    const LayoutState& acquireBlockLayout();

    // SC-20: linear fade over the block's samples on every channel the block's
    // render path wrote (fadeIn: 0 -> 1, otherwise 1 -> 0; a one-sample block uses
    // 1 for a fade-in and 0 for a fade-out). The endpoints are exact.
    void applySwitchFade (const RenderBlockContext& ctx, const LayoutState& layout,
                          float* const* outChannels, int numOutCh, int numSamples, bool fadeIn) const;

    // SC-16: overwrites the five dispatch fields in ctx from layout.format.
    // The format is clamped into [0, NUM_OUTPUT_FORMATS - 1] before it is
    // used as an OutputFormatRegistry index (the registry subscript has no
    // bounds check of its own).
    static void deriveDispatchFromLayout (const LayoutState& layout, RenderBlockContext& ctx);

    //--------------------------------------------------------------------------
    // D-06(a), extended by D-19(ii): hold-last-good position sanitiser.
    // renderBlock copies its RenderSources into sanitizedSources_ and replaces
    // any non-finite azimuth, elevation or distance with that object slot's
    // last finite value, field by field (ADM-OSC forwards NaN for "field not
    // set" on single-axis updates). Finite values pass through untouched. The
    // held values belong to the slot (IN-04): every slot updates every block,
    // live or not, and only the constructor and prepare() reset them. Bodies
    // live in RenderEngine.cpp so the non-finite checks cannot be folded
    // away by a consumer's -ffast-math (RESEARCH F9).
    //--------------------------------------------------------------------------
    const RenderSources& sanitizeSources (const RenderSources& sources);
    void resetLastGoodPositions();

    //==========================================================================
    // ENGINE-OWNED STATE — every field below is a required carry-forward of
    // an implicit render-state dependency found in the Task 1 inventory
    // (see 08-06-SUMMARY.md for the full per-method breakdown). None of these
    // may be dropped or the crossfade-pop bug classes (Spatial-Media-Lab/OpenSpatialDelay#90, Spatial-Media-Lab/OpenSpatialDelay#96) reappear.
    //==========================================================================

    // --- Direct-binaural HRTF renderer state (double-buffered for
    //     glitch-free profile swap, plus crossfade-on-swap state) ---
    BinauralRenderer binauralRenderers[2];
    std::atomic<int> activeRendererIndex { 0 };
    int  prepareRendererIndex_ = 1;
    int  prevActiveRendererIdx_ = 0;
    bool rendererXfading_ = false;
    int  rendererXfadeSamplesDone_ = 0;     // samples elapsed since the fade started
    int  rendererXfadeLengthSamples_ = 0;   // fixed when the fade starts
    int  rendererXfadeFromIdx_ = 0;
    float prevRxFadeOut_ = 1.0f;
    float prevRxFadeIn_  = 0.0f;
    std::vector<float> xfadeWetL_, xfadeWetR_;
    // D-15: the Woodworth path's output during a Simple <-> HRTF fade. Sized in prepare() like
    // the buffers above, so the fade allocates nothing on the audio thread (DR-1).
    std::vector<float> simpleWetL_, simpleWetR_;
    std::atomic<bool> rendererXfadeActive_ { false };

    // --- Legacy route: swap bookkeeping (RTSF-03, D-09). swapActiveRenderer() clears the replaced
    //     renderer's in-use mark (a stopped host would otherwise leave it stale), so the mark
    //     cannot see a load into that renderer before the next block starts the crossfade from it.
    //     Instead the swap snapshots the replaced database's mutation serial and bumps
    //     swapGeneration_; the block that starts the crossfade compares the serial and counts a
    //     difference (HRTFDatabase::countMutationBeforeFade). swapGenerationHandled_ is the
    //     generation the last completed block had already seen at its top: every block, on any
    //     path, releases the swaps it saw, because a block that does not crossfade from the old
    //     renderer is also a block that does not read it. Wait-free, relaxed/acquire/release
    //     atomics on the audio thread; nothing allocates or locks (DR-1). ---
    std::atomic<unsigned> swapMutationSerial_[2] { { 0u }, { 0u } };   // message thread only
    std::atomic<unsigned> swapGeneration_ { 0u };                      // message thread only
    std::atomic<unsigned> swapGenerationHandled_ { 0u };               // audio thread (prepare() resets)
    static_assert (std::atomic<unsigned>::is_always_lock_free,
                   "the legacy swap bookkeeping requires lock-free std::atomic<unsigned>");

    // --- Engine-owned profile switching (see setHRTFProfile above). The worker
    //     only ever writes a renderer that is neither the active one nor the
    //     source of a running crossfade: a free renderer, or its own unclaimed
    //     result. The audio thread is the only writer of activeRendererIndex on
    //     this path and only reads/writes the atomics below (DR-1). ---
    std::unique_ptr<HRTFProfileLoader> hrtfLoader_;
    std::atomic<int>      requestedProfile_ { 0 };
    std::atomic<uint32_t> requestSerial_ { 0 };      // bumped by setHRTFProfile
    std::atomic<uint32_t> handledSerial_ { 0 };      // set by the worker once a request is settled
    std::atomic<int>      readyRenderer_ { -1 };     // one-slot mailbox: worker -> audio thread
    std::atomic<bool>     rendererFree_[2] { { false }, { true } };   // audio thread -> worker
    std::atomic<uint32_t> rendererMeta_[2] { { 0u }, { 0u } };        // what each renderer was loaded from
    std::atomic<int>      activeHRTFProfile_ { 0 };
    std::atomic<uint32_t> loaderStatusWord_ { 0u };
    std::atomic<bool>     loaderBusy_ { false };
    std::atomic<bool>     forceReload_ { false };
    std::atomic<bool>     loaderThrowForTesting_ { false };   // TEST-ONLY hook, see setLoaderFailureForTesting()
    double preparedSampleRate_ = 0.0;
    int    preparedMaxBlock_ = 0;
    bool   hrtfEverRequested_ = false;               // message thread only

    mutable juce::CriticalSection sharedFolderLock_;         // message and worker threads only
    juce::File sharedFolderOverride_;
    bool hasSharedFolderOverride_ = false;

    /** Audio thread, once per block after the dispatch context is final. Takes a ready
        renderer from the mailbox, and ends a crossfade stranded by a path change. */
    void claimReadyRenderer (bool hrtfPathThisBlock);
    juce::File getSharedFolderForLoader() const;

    // Per-source accumulation buffers for the direct-binaural HRTF pass
    // (Pass 1 -> Pass 2 hand-off), contiguous allocation mirroring the
    // pre-move sourceAccumBufPtrs[MAX_OBJECTS] shape.
    std::vector<float> sourceAccumStorage_;
    float* sourceAccumBufPtrs[MAX_SOURCES] = {};
    std::vector<float> wetBufL_, wetBufR_;

    // --- Simple-path cue bank (BUG-01, SpatialCore#15, D-01). Three fixed
    //     filter branches (rear / up / down, tables in SimpleBinauralCues.h)
    //     designed in prepare() for the actual sample rate and run on the mono
    //     source before the Woodworth pan gains. Fixed-size members only: no
    //     allocation, lock or logging on the audio thread (DR-1). Biquads are
    //     transposed direct form II, state per source slot. Default
    //     coefficients are identity so an unprepared engine passes the signal
    //     through. ---
    struct CueBiquad { float b0 = 1.0f, b1 = 0.0f, b2 = 0.0f, a1 = 0.0f, a2 = 0.0f; };
    CueBiquad cueRear_[3];
    CueBiquad cueUp_[3];
    CueBiquad cueDown_[2];
    float cueStateRear_[MAX_SOURCES][3][2] = {};
    float cueStateUp_[MAX_SOURCES][3][2] = {};
    float cueStateDown_[MAX_SOURCES][2][2] = {};
    SimpleCueWeights prevCueWeights_[MAX_SOURCES] = {};
    // True when the previous block ran renderSimpleBinauralWoodworth. When it
    // did not, the cue state is stale (minutes-old audio possibly), so the
    // Simple path zeroes it and starts the weights at their targets on resume.
    bool simplePathRanLastBlock_ = false;

    void designSimpleCueBank (double sampleRate);
    void resetSimpleCueState();

    // --- Air absorption (DIST-02, SpatialCore#5): one filter per object slot and the filtered
    //     mono signals the render paths read instead of the consumer's. Sized and reset in
    //     prepare(). airFilterRunning_: the slot was filtered in the previous block.
    //     airSlotUnfiltered_: the stage ran, but the slot was heard unfiltered (it started while the
    //     other filters were gliding open), so its filter must glide in if the flag returns.
    //     airStageActive_: the previous block ran the stage (flag on, or gliding open after it). ---
    AirAbsorption airFilters_[MAX_SOURCES];
    std::vector<float> airScratch_;
    bool airFilterRunning_[MAX_SOURCES] = {};
    bool airSlotUnfiltered_[MAX_SOURCES] = {};
    bool airStageActive_ = false;

    // --- Gain-interpolation carry-forward state (per render path) ---
    // THE highest-risk field in this entire engine: dropping this
    // reintroduces the exact crossfade-pop class the harness's
    // rapid-position-change configs exist to catch.
    // NOTE: distance-gain (objDistGain) interpolation is NOT engine state —
    // the consumer pre-interpolates it into RenderSources::distGainPerSample
    // (already a per-sample array) before calling renderBlock(), since the
    // pre-move code computed it identically across 3 of the 5 render paths
    // from a single `prevDistGain` the consumer owns. Only per-path GAIN
    // interpolation (binaural/stereo/surround-channel/SH-coefficient) is
    // engine-owned, since those targets are format-branch-specific. The one
    // exception is engineComputesDistance (SpatialCore#4): see updateDistanceRamps.
    BinauralGains prevBinauralGains[MAX_SOURCES] = {};
    float prevStereoGainL[MAX_SOURCES] = {};
    float prevStereoGainR[MAX_SOURCES] = {};
    float prevChannelGains[MAX_SOURCES][MAX_SPEAKERS] = {};

    // --- Ambisonics state: the output is plain AmbiX (SpatialCore#32), so the
    //     only state is the previous block's SH coefficients (per-block
    //     interpolation). No near-field filter, no max-rE weights. ---
    static constexpr int kMaxAmbiOrder = 6;
    static constexpr int kMaxAmbiChannels = (kMaxAmbiOrder + 1) * (kMaxAmbiOrder + 1);
    float prevSHCoeffs[MAX_SOURCES][kMaxAmbiChannels] = {};

    // --- Discrete-surround LFE generation filter (stateful IIR — persists
    //     across blocks, must live with the render path that uses it).
    //     Double precision: a float32 120 Hz biquad enters a platform-dependent
    //     rounding limit cycle (see prepare()). ---
    juce::dsp::IIR::Filter<double> lfeFilter;

    // --- Output-format layout state (glitch-free three-slot handoff, moved
    //     INTO the engine per the locked IO-ownership decision). The message
    //     thread fills layoutBuffers[layoutSlots_.writeSlot()] then publishes;
    //     the audio thread reads layoutBuffers[layoutSlots_.acquireLatest()]
    //     once per block. The writer never holds the reader's slot (SC-16). ---
    LayoutState layoutBuffers[TripleBufferIndex::kNumSlots];
    TripleBufferIndex layoutSlots_;
    // SC-20: render-thread state of the opt-in switch fade (reset in prepare()).
    // fadeInPending_: the held layout has been faded out and the next block takes
    // the new one. renderedSincePrepare_: a block has rendered since prepare(), so
    // the held layout is one that actually played. snapInterpolation_: this block
    // is a fade-in block, so each render path starts its gain interpolation at its
    // own targets. Present in every build type, never #if'd.
    bool fadeInPending_ = false;
    bool renderedSincePrepare_ = false;
    bool snapInterpolation_ = false;
    // Test seam for the SC-20 publish-after-check race (OSP Phase 3 review WR-04).
    // Render thread only; null in every consumer. renderBlock() calls the hook
    // once per fade-on block, at the point where that block's single fresh-bit
    // load found nothing fresh, so a test can publish exactly inside the former
    // race window. Present in every build type and never #if'd (like
    // inSetOutputFormat_), so the class layout does not depend on
    // JUCE_UNIT_TESTS. A compile-time seam is not possible: RenderEngine.cpp is
    // compiled once into the shared SpatialCore static library that both the
    // plugin and SpatialCoreTests link, and JUCE_UNIT_TESTS is a PRIVATE define
    // of the test target only. Cost: one plain pointer load and a not-taken
    // branch per block, on the fade-on hold path only; no atomic, allocation,
    // lock or logging.
    void (*layoutPeekHook_) (void*) = nullptr;
    void* layoutPeekHookContext_ = nullptr;
    // Debug detector for the single-writer contract (WR-09): set while a
    // setOutputFormat() call is in flight so an overlapping second writer
    // trips a jassert. Present in every build type (never #if'd) so the class
    // layout does not depend on the consumer's JUCE_DEBUG setting.
    std::atomic<bool> inSetOutputFormat_ { false };

    // SC-17: render-thread view and writer-view misuse guard. Present in every
    // build type (never #if'd), like inSetOutputFormat_, so the class layout does
    // not depend on JUCE_DEBUG. blockLayout_ is touched by the render thread only
    // (set by renderBlock(), read by getBlockLayout()); the thread hashes are
    // relaxed bookkeeping, 0 meaning "not seen yet".
    const LayoutState* blockLayout_ = nullptr;   // set in the constructor
    std::atomic<std::size_t> renderThreadHash_ { 0 };
    std::atomic<std::size_t> writerThreadHash_ { 0 };
    mutable std::atomic<int> writerViewOnRenderThreadCount_ { 0 };
    // RTSF-03 (D-09): the legacy-route misuse guard. legacyWriterThreadHash_ is the last
    // non-render thread that called swapActiveRenderer() or getPrepareRendererIndex().
    mutable std::atomic<int> legacyRouteWrongThreadCount_ { 0 };
    mutable std::atomic<std::size_t> legacyWriterThreadHash_ { 0 };
    void noteLegacyRouteCall() const noexcept;
    // D-11: renderBlock() calls longer than preparedMaxBlock_ (relaxed, lock-free).
    std::atomic<int> oversizedBlockCount_ { 0 };
    // INTG-02: blocks that rendered a gain-reading path on zero consumer gains (relaxed, lock-free).
    std::atomic<int> unsuppliedGainsBlockCount_ { 0 };
    // A non-lock-free atomic would put a lock on the audio thread.
    static_assert (std::atomic<std::size_t>::is_always_lock_free,
                   "RenderEngine thread bookkeeping requires lock-free std::atomic<size_t>");
    static_assert (std::atomic<int>::is_always_lock_free,
                   "RenderEngine thread bookkeeping requires lock-free std::atomic<int>");
    // Never 0 (0 means unknown).
    static std::size_t currentThreadHash() noexcept;

    // --- SC-13: engine-owned gain computation state ---
    // Algorithms are stateless per the project convention, so a plain member
    // instance allocates nothing and is safe to call from the audio thread.
    // SC-18: the seven speaker algorithms are plain members chosen per block
    // through speakerAlgorithms_; algorithmIndex_ is the only thing the
    // audio thread reads (VBAP by default). DirectBinaural stays fixed for
    // the simple-binaural path.
    AmbisonicsAlgorithm ambisonicsAlgorithm_;
    ConstantPowerAlgorithm constantPowerAlgorithm_;
    DBAPAlgorithm dbapAlgorithm_;
    KNNAlgorithm knnAlgorithm_;
    MDAPAlgorithm mdapAlgorithm_;
    VBAPAlgorithm vbapAlgorithm_;
    VBIPAlgorithm vbipAlgorithm_;
    const SpatializationAlgorithm* speakerAlgorithms_[kNumSpeakerAlgorithmIndices] = {};
    std::atomic<int> algorithmIndex_ { kAlgorithmIndexVBAP };
    const SpatializationAlgorithm& speakerAlgorithmFor (int index) const;
    DirectBinauralAlgorithm binauralAlgorithm_;
    RenderBlockContext gainScratch_;
    int binauralProfileIndex_ = 1;

    // --- D-06(a) / D-19(ii): hold-last-good position state (preallocated,
    //     written only by sanitizeSources on the audio thread; reset to the
    //     ObjectState defaults 0, 0, 0.5 by the constructor and prepare()) ---
    RenderSources sanitizedSources_;
    float lastGoodAzimuthDeg_[MAX_SOURCES] = {};
    float lastGoodElevationDeg_[MAX_SOURCES] = {};
    float lastGoodDistance_[MAX_SOURCES] = {};

    // --- Distance curves (DIST-01, SpatialCore#4): the engine-computed distance gain, one
    //     linear ramp per object across the block. Kept as end points instead of per-sample
    //     buffers, so a block longer than prepared needs no extra memory. Audio thread only;
    //     prepare() resets distanceRampsActive_. ---
    void updateDistanceRamps (const RenderSources& sources, bool engineComputesDistance) noexcept;
    // Sample s of the block being rendered (of the current piece, when it is split): the ramp
    // when it is active, otherwise the consumer's distGainPerSample (1 when null).
    float distanceGainAt (const RenderSources& sources, int t, int s) const noexcept
    {
        if (distanceRampsActive_)
        {
            const float frac = static_cast<float> (distanceRampOffset_ + s) * distanceRampInvN_;
            return distanceRampStart_[t] + frac * (distanceRampEnd_[t] - distanceRampStart_[t]);
        }
        return (sources.distGainPerSample[t] != nullptr) ? sources.distGainPerSample[t][s] : 1.0f;
    }
    float distanceRampStart_[MAX_SOURCES] = {};
    float distanceRampEnd_[MAX_SOURCES] = {};
    float distanceRampInvN_ = 1.0f;
    int   distanceRampOffset_ = 0;         // samples of this block already rendered (pieces)
    bool  distanceRampsActive_ = false;    // the block in hand (or the last one) used the ramps
};

} // namespace spatialcore
