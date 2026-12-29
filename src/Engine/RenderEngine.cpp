#include <SpatialCore/Engine/RenderEngine.h>
#include "../Core/FloatSemanticsGuard.h"   // WR-04: no fast-math in this TU
#include <SpatialCore/Core/SpatialMath.h>
#include <SpatialCore/Core/SimpleBinauralCues.h>
#include <SpatialCore/Binaural/HRTFProfile.h>
#include <SpatialCore/Binaural/HRTFProfileResolver.h>

#include <array>
#include <cstdlib>
#include <new>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <thread>
#include <functional>
#include <type_traits>

namespace spatialcore
{

//==============================================================================
// Profile-status word (DATA-01, D-06). One 32-bit atomic carries {subject profile,
// state, source, problem} so a reader on any thread gets a consistent value without a
// lock. The worker is the only writer. The subject is the profile number clamped into
// 16 bits; the requested profile itself is reported from its own atomic.
//==============================================================================
namespace
{
    uint32_t packHRTFStatus (int subjectProfile, HRTFLoadState state,
                             HRTFProfileSource source, HRTFProfileProblem problem) noexcept
    {
        const int clamped = std::max (-32768, std::min (32767, subjectProfile));
        return (static_cast<uint32_t> (static_cast<uint16_t> (static_cast<int16_t> (clamped))))
             | (static_cast<uint32_t> (state)   << 16)
             | (static_cast<uint32_t> (source)  << 20)
             | (static_cast<uint32_t> (problem) << 24);
    }

    struct UnpackedHRTFStatus
    {
        int subjectProfile;
        HRTFLoadState state;
        HRTFProfileSource source;
        HRTFProfileProblem problem;
    };

    UnpackedHRTFStatus unpackHRTFStatus (uint32_t word) noexcept
    {
        return { static_cast<int> (static_cast<int16_t> (static_cast<uint16_t> (word & 0xFFFFu))),
                 static_cast<HRTFLoadState> ((word >> 16) & 0xFu),
                 static_cast<HRTFProfileSource> ((word >> 20) & 0xFu),
                 static_cast<HRTFProfileProblem> ((word >> 24) & 0xFu) };
    }
}

//==============================================================================
// HRTFProfileLoader -- the one worker thread behind setHRTFProfile (D-05).
//
// Protocol (T-03-14, T-03-15): the worker writes only a renderer that is not active and
// not the source of a running crossfade -- a free renderer (it clears the free flag to
// claim it) or its own unclaimed result (taken back from the mailbox with an exchange).
// It hands a finished renderer to the audio thread with a release store into the one-slot
// mailbox. It never signals the audio thread; when it needs a renderer back it polls.
//==============================================================================
class RenderEngine::HRTFProfileLoader : public juce::Thread
{
public:
    explicit HRTFProfileLoader (RenderEngine& engine)
        : juce::Thread ("SpatialCore HRTF loader"), owner (engine)
    {
        // What is playing right now, read from the active renderer's own record. Nothing is
        // in flight here: prepare() stops the worker and clears the mailbox before a new one starts.
        const auto active = unpackHRTFStatus (
            owner.rendererMeta_[owner.activeRendererIndex.load (std::memory_order_acquire)]
                .load (std::memory_order_acquire));
        activeProfile = active.subjectProfile;
        activeSource = active.source;
        activeProblem = active.problem;
        lastHandled = owner.handledSerial_.load (std::memory_order_acquire);
    }

    void run() override
    {
        while (! threadShouldExit())
        {
            const uint32_t serial = owner.requestSerial_.load (std::memory_order_acquire);
            if (serial == lastHandled)
            {
                wait (200);
                continue;
            }

            owner.loaderBusy_.store (true, std::memory_order_release);

            // A load can throw (std::bad_alloc from the decoded SOFA data or the convolver
            // buffers). Without a handler the exception would end this thread: loaderBusy_ and
            // the held renderer would never be released and the status would read Loading
            // forever. Settle the request as failed instead; the current profile keeps
            // playing and a later request retries (D-06).
            bool settled = false;
            try
            {
                settled = serveRequest (serial);
            }
            catch (...)
            {
                releaseHeld();
                publishStatus (owner.requestedProfile_.load (std::memory_order_acquire),
                               HRTFLoadState::Failed, HRTFProfileSource::None,
                               HRTFProfileProblem::LoadFailed);
                settle (serial);
                settled = true;
            }

            owner.loaderBusy_.store (false, std::memory_order_release);
            if (settled)
                lastHandled = serial;
        }

        releaseHeld();
    }

private:
    RenderEngine& owner;

    uint32_t lastHandled = 0;

    // The renderer this thread currently owns (loaded or not), -1 when none.
    int heldIdx = -1;
    int heldProfile = -1;                         // profile loaded into it, -1 when none
    HRTFProfileSource heldSource = HRTFProfileSource::None;
    HRTFProfileProblem heldProblem = HRTFProfileProblem::None;

    // The result most recently put into the mailbox and not yet known to be claimed.
    bool mailboxPending = false;
    int publishedProfile = 0;
    HRTFProfileSource publishedSource = HRTFProfileSource::None;
    HRTFProfileProblem publishedProblem = HRTFProfileProblem::None;

    // This thread's belief about what the audio thread is playing.
    int activeProfile = 0;
    HRTFProfileSource activeSource = HRTFProfileSource::Simple;
    HRTFProfileProblem activeProblem = HRTFProfileProblem::None;

    void releaseHeld()
    {
        if (heldIdx >= 0)
            owner.rendererFree_[static_cast<size_t> (heldIdx)].store (true, std::memory_order_release);
        heldIdx = -1;
        heldProfile = -1;
    }

    /** Settles what happened to the last published result: either the audio thread claimed it
        (it is now the active profile) or it is still in the mailbox and comes back to us. */
    void reclaimMailbox()
    {
        const int back = owner.readyRenderer_.exchange (-1, std::memory_order_acq_rel);

        if (back >= 0)
        {
            releaseHeld();
            heldIdx = back;
            heldProfile = publishedProfile;
            heldSource = publishedSource;
            heldProblem = publishedProblem;
            mailboxPending = false;
        }
        else if (mailboxPending)
        {
            activeProfile = publishedProfile;
            activeSource = publishedSource;
            activeProblem = publishedProblem;
            mailboxPending = false;
        }
    }

    void publishStatus (int subject, HRTFLoadState state, HRTFProfileSource source, HRTFProfileProblem problem)
    {
        owner.loaderStatusWord_.store (packHRTFStatus (subject, state, source, problem), std::memory_order_release);
    }

    void settle (uint32_t serial)
    {
        owner.handledSerial_.store (serial, std::memory_order_release);
    }

    /** True when the request is settled (a result or a failure was published), false when the
        thread should look again (a newer request arrived, or the thread is exiting). */
    bool serveRequest (uint32_t serial)
    {
        const int target = owner.requestedProfile_.load (std::memory_order_acquire);

        // Whatever the answer is, an older unclaimed result is stale now (latest request wins).
        reclaimMailbox();

        if (! isValidHRTFProfileIndex (target))
        {
            releaseHeld();
            publishStatus (target, HRTFLoadState::Failed, HRTFProfileSource::None, HRTFProfileProblem::InvalidIndex);
            settle (serial);
            return true;
        }

        const bool force = owner.forceReload_.load (std::memory_order_acquire);

        // Already playing it: nothing to load.
        if (target == activeProfile && ! force)
        {
            releaseHeld();
            publishStatus (target, HRTFLoadState::Ready, activeSource, activeProblem);
            settle (serial);
            return true;
        }

        // Get a renderer to write: our own result (taken back above) or a free one. Only the
        // audio thread frees one (and it must never signal this thread), so poll, backing off
        // from 2 ms to 50 ms: a host that has stopped calling the audio callback no longer
        // costs about 500 wakeups a second. wait() also returns at once on notify(), so a newer
        // request or shutdown is not delayed by the backoff.
        int pollMs = 2;
        while (heldIdx < 0)
        {
            if (threadShouldExit() || owner.requestSerial_.load (std::memory_order_acquire) != serial)
                return false;

            for (int i = 0; i < 2 && heldIdx < 0; ++i)
            {
                auto& flag = owner.rendererFree_[static_cast<size_t> (i)];
                if (flag.load (std::memory_order_relaxed) && flag.exchange (false, std::memory_order_acquire))
                {
                    heldIdx = i;
                    heldProfile = -1;
                }
            }

            if (heldIdx < 0)
            {
                wait (pollMs);
                pollMs = std::min (pollMs * 2, 50);
            }
        }

        if (heldProfile != target)
        {
            auto& renderer = owner.binauralRenderers[static_cast<size_t> (heldIdx)];
            renderer.prepare (owner.preparedSampleRate_, owner.preparedMaxBlock_);

            if (owner.loaderThrowForTesting_.load (std::memory_order_acquire))
                throw std::bad_alloc();

            const HRTFResolveResult result = resolveHRTFProfile (target, renderer.hrtfDatabase,
                                                                  static_cast<float> (owner.preparedSampleRate_),
                                                                  owner.getSharedFolderForLoader());
            if (! result.loaded)
            {
                // The current profile keeps playing; only this renderer was touched (D-06).
                releaseHeld();
                publishStatus (target, HRTFLoadState::Failed, HRTFProfileSource::None, result.problem);
                settle (serial);
                return true;
            }

            renderer.invalidateSources();
            renderer.setProfile (target);
            heldProfile = target;
            heldSource = result.source;
            heldProblem = result.problem;
            owner.forceReload_.store (false, std::memory_order_release);
        }

        // A newer request arrived while loading: keep the renderer and look again.
        if (threadShouldExit() || owner.requestSerial_.load (std::memory_order_acquire) != serial)
            return false;

        // Hand it over. The meta record is written first so the release store below carries it.
        owner.rendererMeta_[static_cast<size_t> (heldIdx)].store (
            packHRTFStatus (target, HRTFLoadState::Ready, heldSource, heldProblem), std::memory_order_relaxed);
        owner.readyRenderer_.store (heldIdx, std::memory_order_release);

        mailboxPending = true;
        publishedProfile = target;
        publishedSource = heldSource;
        publishedProblem = heldProblem;
        heldIdx = -1;
        heldProfile = -1;

        publishStatus (target, HRTFLoadState::Ready, publishedSource, publishedProblem);
        settle (serial);
        return true;
    }
};

RenderEngine::RenderEngine()
{
    // SC-17: before the first renderBlock() the render-thread view is the
    // reader's initial slot (the default Binaural layout).
    blockLayout_ = &layoutBuffers[static_cast<size_t> (layoutSlots_.readSlot())];

    resetLastGoodPositions();

    // SC-18: D-09 index order 0..6 (see kAlgorithmIndex* in RenderEngine.h).
    speakerAlgorithms_[kAlgorithmIndexAmbisonics] = &ambisonicsAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexConstantPower] = &constantPowerAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexDBAP] = &dbapAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexKNN] = &knnAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexMDAP] = &mdapAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexVBAP] = &vbapAlgorithm_;
    speakerAlgorithms_[kAlgorithmIndexVBIP] = &vbipAlgorithm_;

    // A fresh engine is playing profile 0 (Simple); both renderers start as that.
    const uint32_t simple = packHRTFStatus (0, HRTFLoadState::Ready, HRTFProfileSource::Simple, HRTFProfileProblem::None);
    rendererMeta_[0].store (simple, std::memory_order_relaxed);
    rendererMeta_[1].store (simple, std::memory_order_relaxed);
    loaderStatusWord_.store (packHRTFStatus (0, HRTFLoadState::Idle, HRTFProfileSource::Simple, HRTFProfileProblem::None),
                             std::memory_order_relaxed);
}

void RenderEngine::setAlgorithmIndex (int index)
{
    // SC-18: clamp on store; the audio thread additionally routes any index
    // outside the speaker table to VBAP (speakerAlgorithmFor).
    algorithmIndex_.store (juce::jlimit (0, kNumAlgorithmIndices - 1, index), std::memory_order_relaxed);
}

int RenderEngine::getAlgorithmIndex() const
{
    return algorithmIndex_.load (std::memory_order_relaxed);
}

const SpatializationAlgorithm& RenderEngine::speakerAlgorithmFor (int index) const
{
    // Stereo indices (7..11) and anything outside the table render as VBAP on a
    // speaker layout. An entry that cannot render to speakers also falls back
    // to VBAP (mirrors OpenSpatialDelay's supportsSurround() fallback).
    if (index < 0 || index >= kNumSpeakerAlgorithmIndices)
        return vbapAlgorithm_;

    const SpatializationAlgorithm* chosen = speakerAlgorithms_[index];
    return (chosen != nullptr && chosen->supportsSurround()) ? *chosen : vbapAlgorithm_;
}

RenderEngine::~RenderEngine()
{
    if (hrtfLoader_ != nullptr)
    {
        hrtfLoader_->signalThreadShouldExit();
        hrtfLoader_->notify();
        hrtfLoader_->stopThread (15000);
    }
}

//==============================================================================
// Engine-owned profile switching: message-thread side (D-04, D-05, D-06)
//==============================================================================
juce::File RenderEngine::getSharedFolderForLoader() const
{
    const juce::ScopedLock lock (sharedFolderLock_);
    return hasSharedFolderOverride_ ? sharedFolderOverride_ : getSharedHRTFFolder();
}

void RenderEngine::setSharedHRTFFolderForTesting (const juce::File& folder)
{
    const juce::ScopedLock lock (sharedFolderLock_);
    sharedFolderOverride_ = folder;
    hasSharedFolderOverride_ = true;
}

void RenderEngine::setLoaderFailureForTesting (bool enabled)
{
    loaderThrowForTesting_.store (enabled, std::memory_order_release);
}

void RenderEngine::setHRTFProfile (int profileIndex)
{
    hrtfEverRequested_ = true;

    // Settled on this very profile and playing it: nothing to do (no reload, no crossfade,
    // status unchanged). A request after a failure always goes through (retry).
    if (profileIndex == requestedProfile_.load (std::memory_order_acquire)
        && profileIndex == activeHRTFProfile_.load (std::memory_order_acquire)
        && requestSerial_.load (std::memory_order_acquire) == handledSerial_.load (std::memory_order_acquire)
        && unpackHRTFStatus (loaderStatusWord_.load (std::memory_order_acquire)).state == HRTFLoadState::Ready)
        return;

    requestedProfile_.store (profileIndex, std::memory_order_release);
    requestSerial_.fetch_add (1, std::memory_order_acq_rel);

    // Before the first prepare() the request is held; prepare() serves it.
    if (preparedSampleRate_ > 0.0)
    {
        if (hrtfLoader_ == nullptr)
        {
            hrtfLoader_ = std::make_unique<HRTFProfileLoader> (*this);
            hrtfLoader_->startThread (juce::Thread::Priority::low);
        }
        hrtfLoader_->notify();
    }
}

HRTFProfileStatus RenderEngine::getHRTFProfileStatus() const noexcept
{
    // handled before serial: if they are equal at the second read, nothing was pending then.
    const uint32_t handled = handledSerial_.load (std::memory_order_acquire);
    const uint32_t serial = requestSerial_.load (std::memory_order_acquire);
    const bool busy = loaderBusy_.load (std::memory_order_acquire);
    const auto word = unpackHRTFStatus (loaderStatusWord_.load (std::memory_order_acquire));

    HRTFProfileStatus status;
    status.requestedProfile = requestedProfile_.load (std::memory_order_acquire);
    status.activeProfile = activeHRTFProfile_.load (std::memory_order_acquire);

    if (serial != handled || busy)
    {
        status.state = HRTFLoadState::Loading;
        status.source = HRTFProfileSource::None;
        status.problem = HRTFProfileProblem::None;
    }
    else
    {
        status.state = word.state;
        status.source = word.source;
        status.problem = word.problem;
    }

    return status;
}

bool RenderEngine::waitForHRTFProfileIdle (int timeoutMs)
{
    const juce::uint32 start = juce::Time::getMillisecondCounter();

    for (;;)
    {
        if (handledSerial_.load (std::memory_order_acquire) == requestSerial_.load (std::memory_order_acquire)
            && ! loaderBusy_.load (std::memory_order_acquire))
            return true;

        if (static_cast<int> (juce::Time::getMillisecondCounter() - start) >= timeoutMs)
            return false;

        juce::Thread::sleep (2);
    }
}

//==============================================================================
// Audio-thread side: claim a ready renderer from the mailbox (atomics only, DR-1)
//==============================================================================
void RenderEngine::claimReadyRenderer (bool hrtfPathThisBlock)
{
    // A path change mid-fade: the crossfade cannot finish on a path that does not run it, and
    // its source renderer would never come back free. End it now. Only once engine-owned
    // switching is in use, so a legacy consumer keeps its crossfade state exactly as before.
    if (rendererXfading_ && ! hrtfPathThisBlock
        && requestSerial_.load (std::memory_order_relaxed) != 0)
        endRendererFade();

    if (rendererXfading_)
        return;

    if (readyRenderer_.load (std::memory_order_relaxed) < 0)
        return;

    const int idx = readyRenderer_.exchange (-1, std::memory_order_acq_rel);
    if (idx < 0)
        return;

    const int oldIdx = activeRendererIndex.load (std::memory_order_acquire);
    if (idx == oldIdx)
        return;

    activeRendererIndex.store (idx, std::memory_order_release);
    activeHRTFProfile_.store (binauralRenderers[static_cast<size_t> (idx)].getActiveProfile(),
                              std::memory_order_release);

    if (! hrtfPathThisBlock)
    {
        // No HRTF crossfade on this path: switch at once and give the old renderer back. The
        // in-use mark is cleared BEFORE the release store, so the loader never sees a free
        // renderer that is still marked (RTSF-03, T-05-13).
        binauralRenderers[static_cast<size_t> (oldIdx)].hrtfDatabase.setInUseByAudioThread (false);
        rendererFree_[static_cast<size_t> (oldIdx)].store (true, std::memory_order_release);
        prevActiveRendererIdx_ = idx;
    }
    // On the HRTF path the swap detection in renderDirectBinauralHRTF starts the crossfade
    // from the previous index and frees it where the crossfade ends.
}

//==============================================================================
// prepare() — engine-owned DSP setup slice of the pre-move
// OpenSpatialDelayProcessor::prepareToPlay (verbatim behavior, transplanted
// scope only: LFE filter, binaural renderers, crossfade
// buffers, direct-binaural accumulation buffers).
//==============================================================================
void RenderEngine::prepare (double sampleRate, int maxBlockSize)
{
    // Engine-owned switching: stop the worker before anything it could be writing is touched.
    // A load in flight finishes (it cannot be interrupted); its unclaimed result is discarded
    // below. The worker is started again at the end when a request was ever made.
    if (hrtfLoader_ != nullptr)
    {
        hrtfLoader_->signalThreadShouldExit();
        hrtfLoader_->notify();
        hrtfLoader_->stopThread (15000);
        hrtfLoader_.reset();
    }

    // RTSF-03: no block has rendered since this prepare, so no renderer is in use. The worker is
    // stopped and the audio thread is not running, so clearing the marks here is single-threaded;
    // prepare()'s own setProfile below then never counts.
    for (auto& renderer : binauralRenderers)
        renderer.hrtfDatabase.setInUseByAudioThread (false);
    // WR-01: a swap made before this prepare is settled too (prepare() resets the crossfade state
    // below), so the first block after it does not look back at that swap.
    swapGenerationHandled_.store (swapGeneration_.load (std::memory_order_acquire), std::memory_order_release);

    juce::dsp::ProcessSpec spec { sampleRate, static_cast<juce::uint32> (maxBlockSize), 1 };

    // v0.2: Configure LFE low-pass filter (120 Hz, 2nd order Butterworth).
    // Double precision state/coefficients: at 120 Hz / 48 kHz the poles sit
    // very close to z=1 and a float32 biquad amplifies rounding noise to ~1e-6,
    // which under block-periodic input falls into a rounding limit cycle whose
    // shape is compiler/platform dependent (macOS vs MSVC differ). Double keeps
    // the LFE deterministic across platforms; output is still rounded to float.
    //
    // Order matters: a default-constructed Filter holds order-1 coefficients,
    // makeLowPass is order 2. Filter::check() (run on every processSample)
    // calls reset() -> memory.malloc() whenever the coefficient order differs
    // from the state order. Assigning the order-2 coefficients FIRST means
    // prepare()/reset() size the state for order 2 here, so the audio thread
    // never reallocates on its first block.
    *lfeFilter.coefficients = *juce::dsp::IIR::Coefficients<double>::makeLowPass (sampleRate, 120.0);
    lfeFilter.prepare (spec);
    lfeFilter.reset();

    // SC-20: a fresh prepare has played nothing, so the first block takes the
    // published layout without a fade and no fade-in is owed.
    fadeInPending_ = false;
    renderedSincePrepare_ = false;
    snapInterpolation_ = false;
    distanceRampsActive_ = false;   // SpatialCore#4: the first block starts at its own gain

    // HRTF convolution: prepare both renderers (double-buffered)
    binauralRenderers[0].prepare (sampleRate, maxBlockSize);
    binauralRenderers[1].prepare (sampleRate, maxBlockSize);

    // Pre-allocate renderer crossfade buffers (issue Spatial-Media-Lab/OpenSpatialDelay#131: avoid audio-thread allocation)
    xfadeWetL_.resize (static_cast<size_t> (maxBlockSize), 0.0f);
    xfadeWetR_.resize (static_cast<size_t> (maxBlockSize), 0.0f);

    // D-15: scratch for the Woodworth path while it is blended with an HRTF renderer.
    simpleWetL_.resize (static_cast<size_t> (maxBlockSize), 0.0f);
    simpleWetR_.resize (static_cast<size_t> (maxBlockSize), 0.0f);

    // v0.5: Contiguous per-source accumulation buffers for direct binaural
    sourceAccumStorage_.resize (static_cast<size_t> (MAX_SOURCES * maxBlockSize), 0.0f);
    for (int src = 0; src < MAX_SOURCES; ++src)
        sourceAccumBufPtrs[src] = sourceAccumStorage_.data() + src * maxBlockSize;
    wetBufL_.resize (static_cast<size_t> (maxBlockSize), 0.0f);
    wetBufR_.resize (static_cast<size_t> (maxBlockSize), 0.0f);

    // SpatialCore#5: air-absorption filters and the filtered signals they write.
    airScratch_.resize (static_cast<size_t> (MAX_SOURCES * maxBlockSize), 0.0f);
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        airFilters_[t].prepare (sampleRate);
        airFilterRunning_[t] = false;
        airSlotUnfiltered_[t] = false;
    }
    airStageActive_ = false;

    // BUG-01: Simple-path cue bank for the actual sample rate.
    designSimpleCueBank (sampleRate);
    resetSimpleCueState();
    simplePathRanLastBlock_ = false;

    // D-06(a): a fresh prepare forgets every held position.
    resetLastGoodPositions();

    // Engine-owned switching bookkeeping (the worker is stopped, so this is single-threaded).
    const bool firstPrepare = preparedSampleRate_ <= 0.0;
    const bool settingsChanged = sampleRate != preparedSampleRate_ || maxBlockSize != preparedMaxBlock_;
    preparedSampleRate_ = sampleRate;
    preparedMaxBlock_ = maxBlockSize;

    // Discard an unclaimed result and recompute who is free: the active renderer is not, the other is.
    readyRenderer_.store (-1, std::memory_order_release);
    const int activeIdx = activeRendererIndex.load (std::memory_order_acquire);
    rendererFree_[static_cast<size_t> (activeIdx)].store (false, std::memory_order_release);
    rendererFree_[static_cast<size_t> (1 - activeIdx)].store (true, std::memory_order_release);

    // WR-01 (iteration 3): prepare() settles every swap and ends every crossfade on EVERY route,
    // not only once setHRTFProfile() has been used. A legacy consumer's swapActiveRenderer() leaves
    // prevActiveRendererIdx_ on the replaced renderer; without this reset the first block after a
    // prepare() would start a crossfade from it although swapGenerationHandled_ says the swap is
    // settled, and a load made in between would go unseen. No block runs during prepare(), so these
    // plain members are single-threaded here; the flag is the only one another thread reads.
    rendererXfading_ = false;
    rendererXfadeSamplesDone_ = 0;
    rendererXfadeLengthSamples_ = 0;
    rendererXfadeActive_.store (false, std::memory_order_release);
    prevActiveRendererIdx_ = activeIdx;

    if (hrtfEverRequested_)
    {
        if (settingsChanged && ! firstPrepare)
        {
            // The loaded profile is at the old rate: reload it at the new settings. Until the new
            // copy is claimed, keep the active renderer's convolvers sized for the new block size.
            forceReload_.store (true, std::memory_order_release);
            auto& active = binauralRenderers[static_cast<size_t> (activeIdx)];
            if (! active.isSimpleMode() && active.hrtfDatabase.isLoaded())
                active.setProfile (active.getActiveProfile());
        }

        // Re-issue the current request so the restarted worker serves it.
        requestSerial_.fetch_add (1, std::memory_order_acq_rel);
        hrtfLoader_ = std::make_unique<HRTFProfileLoader> (*this);
        hrtfLoader_->startThread (juce::Thread::Priority::low);
        hrtfLoader_->notify();
    }
}

//==============================================================================
// Simple-path cue bank design (BUG-01, SpatialCore#15, D-01). Runs in prepare()
// only; the audio thread reads the resulting fixed-size coefficient members.
//==============================================================================
namespace
{
    template <size_t N, typename Biquad>
    void designCueBranch (const SimpleCueStage (&stages)[N], Biquad (&out)[N], double sampleRate)
    {
        for (size_t i = 0; i < N; ++i)
        {
            const auto& st = stages[i];
            // Design frequencies are capped at 0.45 x the sample rate so a low
            // host rate (e.g. 22.05 kHz) never asks for a shelf above Nyquist.
            const float freq = static_cast<float> (std::min (static_cast<double> (st.frequencyHz),
                                                              0.45 * sampleRate));
            const float gain = juce::Decibels::decibelsToGain (st.gainDb);
            const auto coeffs = (st.kind == SimpleCueStage::Kind::HighShelf)
                ? juce::dsp::IIR::Coefficients<float>::makeHighShelf (sampleRate, freq, st.q, gain)
                : juce::dsp::IIR::Coefficients<float>::makePeakFilter (sampleRate, freq, st.q, gain);

            // JUCE stores [b0, b1, b2, a1, a2] already divided by a0.
            out[i].b0 = coeffs->coefficients[0];
            out[i].b1 = coeffs->coefficients[1];
            out[i].b2 = coeffs->coefficients[2];
            out[i].a1 = coeffs->coefficients[3];
            out[i].a2 = coeffs->coefficients[4];
        }
    }

    // One transposed-direct-form-II biquad step.
    template <typename Biquad>
    inline float cueBiquadStep (const Biquad& c, float (&z)[2], float x)
    {
        const float y = c.b0 * x + z[0];
        z[0] = c.b1 * x - c.a1 * y + z[1];
        z[1] = c.b2 * x - c.a2 * y;
        return y;
    }
}

void RenderEngine::designSimpleCueBank (double sampleRate)
{
    designCueBranch (kSimpleCueRearStages, cueRear_, sampleRate);
    designCueBranch (kSimpleCueUpStages, cueUp_, sampleRate);
    designCueBranch (kSimpleCueDownStages, cueDown_, sampleRate);
}

void RenderEngine::resetSimpleCueState()
{
    std::memset (cueStateRear_, 0, sizeof (cueStateRear_));
    std::memset (cueStateUp_, 0, sizeof (cueStateUp_));
    std::memset (cueStateDown_, 0, sizeof (cueStateDown_));
}

//==============================================================================
// D-06(a) / D-19(ii) hold-last-good sanitiser. See the header declaration.
//==============================================================================
static_assert (std::is_trivially_copyable_v<RenderSources>,
               "sanitizeSources copies RenderSources into the preallocated "
               "sanitizedSources_ member once per block; that must stay a plain "
               "memberwise copy -- no allocation, lock or log on the audio "
               "thread (DR-1)");

void RenderEngine::resetLastGoodPositions()
{
    // The ObjectState defaults, so a first-ever non-finite value renders at
    // the default position.
    const ObjectState defaults {};
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        lastGoodAzimuthDeg_[t]   = defaults.azimuthDeg;
        lastGoodElevationDeg_[t] = defaults.elevationDeg;
        lastGoodDistance_[t]     = defaults.distance;
    }
}

const RenderSources& RenderEngine::sanitizeSources (const RenderSources& sources)
{
    sanitizedSources_ = sources;

    // Each field is held independently: a finite value becomes the slot's
    // last good value and passes through untouched (never wrapped or clamped,
    // so finite input stays bit-identical); a non-finite one is replaced.
    auto hold = [] (float& value, float& lastGood)
    {
        if (std::isfinite (value))
            lastGood = value;
        else
            value = lastGood;
    };

    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        auto& obj = sanitizedSources_.objects[t];
        hold (obj.azimuthDeg,   lastGoodAzimuthDeg_[t]);
        hold (obj.elevationDeg, lastGoodElevationDeg_[t]);
        hold (obj.distance,     lastGoodDistance_[t]);
    }

    return sanitizedSources_;
}

//==============================================================================
// renderBlock() — reproduces the EXACT 5-branch dispatch from the pre-move
// OpenSpatialDelayProcessor::processBlock (D-09 — dispatch shape unchanged).
//==============================================================================
void RenderEngine::renderBlock (const RenderSources& sources,
                                 const RenderBlockContext& blockCtx,
                                 float* const* outChannels,
                                 int numOutCh)
{
    // A zero-length (or negative) block has nothing to render: it writes nothing, takes no fade
    // step and claims nothing, so a pending SC-20 format switch is still faded by the next real
    // block. Checked before anything else touches engine state.
    if (sources.numSamples <= 0)
        return;

    // D-11: a block longer than prepare()'s maxBlockSize is rendered completely (the HRTF path in
    // pieces, see renderDirectBinauralHRTF, and every path while the air-absorption stage runs, see
    // renderWithAirAbsorption) and counted, never asserted: it is handled.
    if (sources.numSamples > preparedMaxBlock_)
        oversizedBlockCount_.fetch_add (1, std::memory_order_relaxed);

    // RTSF-03 (WR-01): the legacy swaps this block can act on. Loaded before the active index is
    // read below; swapActiveRenderer() stores the index first and bumps the generation second, so
    // a block that sees the new index but the old generation can only have started before the
    // swap returned, when no load into the replaced renderer can have happened yet.
    const unsigned blockSwapGeneration = swapGeneration_.load (std::memory_order_acquire);

    // D-06(a) / D-19(ii): every render path and the engine's own gain
    // computation read this sanitised copy, never the raw parameter. The
    // algorithm-layer guards remain the protection for consumers that call
    // computeGains directly (RESEARCH F7); this does not replace them.
    const RenderSources& src = sanitizeSources (sources);

    // SC-16: one layout snapshot per block. It feeds the dispatch derivation,
    // the SC-13 gain computation and the discrete-surround speaker routing
    // below, so a message-thread format switch landing mid-block cannot pair
    // one format's dispatch with another format's layout.
    //
    // SC-20 (opt-in): a block that sees a newly published layout renders the
    // layout it already holds, faded out, and the following block takes the new
    // one, faded in. With the flag false this is exactly the old single acquire.
    //
    // SC-20 publish-after-check race (OSP Phase 3 review WR-04): ONE fresh-bit
    // load decides a fade-on block. A false result is never followed by an
    // acquire in the same block, because it can turn true at any instant (the
    // writer publishes from another thread), whereas a true result holds until
    // the reader's own acquire (only the reader clears the bit). A publish that
    // lands after the load keeps its fresh bit set, so the next block's load
    // sees it and fades out, then in; it is never heard unfaded. The hold and
    // fade-out blocks render the reader's own slot, which the writer never
    // touches, so they need no acquire.
    //
    // Two alternatives from the review are deliberately NOT used:
    //  (a) acquire first, then render the previously held slot faded out: after
    //      acquireLatest() that slot is the pending slot, and the next publish()
    //      hands it to the writer, whose activateLayout() rewrites it
    //      (reallocating vbapTriplets) while the fade-out renders it. A data race.
    //  (b) a fade-in-only block when the reader moved unexpectedly: the old
    //      layout's last block ended at full level, so starting the new one at 0
    //      is a step, which is still a click.
    bool fadeOutBlock = false;
    bool fadeInBlock = false;
    const LayoutState* layoutPtr = nullptr;
    if (blockCtx.engineFadesFormatSwitch && renderedSincePrepare_ && ! fadeInPending_)
    {
        const bool fresh = layoutSlots_.hasFresh();   // the one load for this block
        layoutPtr = &layoutBuffers[static_cast<size_t> (layoutSlots_.readSlot())];
        if (fresh)
        {
            fadeOutBlock = true;
            fadeInPending_ = true;
        }
        else if (layoutPeekHook_ != nullptr)
        {
            // Test seam: lets a test publish exactly inside the former race window.
            layoutPeekHook_ (layoutPeekHookContext_);
        }
    }
    else
    {
        layoutPtr = &acquireBlockLayout();
        fadeInBlock = blockCtx.engineFadesFormatSwitch && fadeInPending_;
        fadeInPending_ = false;
    }
    snapInterpolation_ = fadeInBlock;
    const LayoutState& layout = *layoutPtr;
    // SC-17: remember the snapshot this block renders with (getBlockLayout()) and
    // which thread is rendering (the writer-view misuse guard). Relaxed stores of
    // a pointer and a lock-free atomic: nothing here allocates, locks or logs.
    blockLayout_ = &layout;
    renderThreadHash_.store (currentThreadHash(), std::memory_order_relaxed);

    // SpatialCore#4: before the gain computation, which reads the ramps' end points.
    updateDistanceRamps (src, blockCtx.engineComputesDistance);

    // SC-13 / SC-16: when the consumer opts in to either, work on a scratch
    // copy of the context (an assignment into an existing member, no
    // allocation) and dispatch on that instead. The dispatch chain itself is
    // unchanged (selected once via pointer so it is never duplicated or
    // reordered, per D-09).
    const RenderBlockContext* dispatchCtx = &blockCtx;
    bool claimed = false;
    if (blockCtx.engineComputesGains || blockCtx.engineDerivesDispatch || blockCtx.engineSelectsHRTF)
    {
        gainScratch_ = blockCtx;
        if (blockCtx.engineDerivesDispatch)
            deriveDispatchFromLayout (layout, gainScratch_);
        if (blockCtx.engineComputesGains)
            computeObjectGains (src, layout, gainScratch_);
        else if (blockCtx.engineSelectsHRTF && gainScratch_.isBinaural && ! gainScratch_.isStereoVariant)
        {
            // WR-06: the Woodworth path (profile 0, and every Simple <-> HRTF blend) reads
            // objGains. The flag implies them, so a consumer that sets only engineSelectsHRTF
            // does not get silence on profile 0.
            computeObjectGains (src, layout, gainScratch_, true);
        }
        if (blockCtx.engineSelectsHRTF)
        {
            // D-15: claim any ready profile first, then read the path off the renderer that is
            // active for this block. A binaural block is renderer-crossfade-capable on both
            // paths (the fade blends Simple and HRTF too), so the claim must not switch at once.
            claimReadyRenderer (! gainScratch_.isStereoVariant && gainScratch_.isBinaural);
            gainScratch_.useHRTF = ! binauralRenderers[static_cast<size_t> (
                activeRendererIndex.load (std::memory_order_acquire))].isSimpleMode();
            claimed = true;
        }
        dispatchCtx = &gainScratch_;
    }
    const RenderBlockContext& ctx = *dispatchCtx;

    // INTG-02 (D-05, D-06): the consumer neither asked the engine to compute gains nor supplied
    // any on a path that reads them (SpatialCore#14). Count it, assert once per engine in Debug,
    // and never compute gains on the consumer's behalf: the block renders what was supplied.
    // ctx is the finished context, so engineDerivesDispatch and the engineSelectsHRTF objGains
    // fill are already applied. One relaxed atomic add, no allocation, lock or logging (DR-1).
    if (! blockCtx.engineComputesGains && blockHasUnsuppliedGains (src, ctx, layout))
    {
        if (unsuppliedGainsBlockCount_.fetch_add (1, std::memory_order_relaxed) == 0)
            jassertfalse;
    }

    // Engine-owned profile switching: pick up a ready renderer from the mailbox before the
    // dispatch. hrtfPath mirrors the dispatch chain below exactly.
    if (! claimed)
        claimReadyRenderer (! ctx.isStereoVariant && ctx.isBinaural && ctx.useHRTF);

    // BUG-01: the Simple path's cue filters hold state, which is only valid
    // while that path runs every block. Every other branch clears the flag so
    // the Simple path cold-starts when it resumes.
    //
    // SpatialCore#5: the air-absorption filters sit between the sources and the dispatch. The stage
    // keeps running after the flag goes off until every filter has glided open. An engine that was
    // never prepared has no buffers for it and renders unfiltered.
    const bool airStage = (ctx.engineAppliesAirAbsorption || airStageActive_) && preparedMaxBlock_ > 0;
    const bool ranSimple = airStage ? renderWithAirAbsorption (src, ctx, layout, outChannels, numOutCh)
                                    : dispatchRenderPath (src, ctx, layout, outChannels, numOutCh);

    simplePathRanLastBlock_ = ranSimple;

    if (fadeOutBlock || fadeInBlock)
        applySwitchFade (ctx, layout, outChannels, numOutCh, src.numSamples, fadeInBlock);

    snapInterpolation_ = false;

    // RTSF-03 (D-09): mark the renderers this block used (the active one, and the source of a
    // running crossfade) and clear the other, so a legacy load into a renderer the audio thread
    // is using is counted by that database. Runs after any fade bookkeeping, so a renderer
    // handed back free this block (endRendererFade, claimReadyRenderer) is already unmarked.
    // Two relaxed stores: no allocation, lock or logging (DR-1). WR-01: only a block that took
    // the binaural path uses a renderer. Any other block (stereo variant, Ambisonics, discrete
    // surround) leaves both unmarked, so a legacy load into the active renderer while the engine
    // renders another format is not flagged.
    const bool rendererPathRan = ! ctx.isStereoVariant && ctx.isBinaural
                                 && (ctx.engineSelectsHRTF || ctx.useHRTF);
    const auto markRendererUse = [this, rendererPathRan]
    {
        const int active = activeRendererIndex.load (std::memory_order_acquire);
        for (int i = 0; i < 2; ++i)
            binauralRenderers[static_cast<size_t> (i)].hrtfDatabase.setInUseByAudioThread (
                rendererPathRan && (i == active || (rendererXfading_ && i == rendererXfadeFromIdx_)));
    };
    markRendererUse();

    // RTSF-03 (WR-01): this block is done with every swap it saw, whatever path it took.
    swapGenerationHandled_.store (blockSwapGeneration, std::memory_order_release);

    renderedSincePrepare_ = true;
}

//==============================================================================
// updateDistanceRamps — DIST-01 (SpatialCore#4). Once per block, for every slot (live or not, so
// a slot moved while silent does not glide from an old position when it comes back). The distances
// are the sanitised ones, so the gains are always finite. Fixed-size loop: no allocation, lock or
// logging (DR-1).
//==============================================================================
void RenderEngine::updateDistanceRamps (const RenderSources& sources, bool engineComputesDistance) noexcept
{
    const bool continuing = distanceRampsActive_ && ! snapInterpolation_;
    distanceRampsActive_ = engineComputesDistance;
    if (! engineComputesDistance)
        return;

    distanceRampOffset_ = 0;
    distanceRampInvN_ = (sources.numSamples > 1) ? 1.0f / static_cast<float> (sources.numSamples - 1) : 1.0f;

    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        const float target = distanceCurveGain (sources.distanceCurve[t], sources.objects[t].distance);
        distanceRampStart_[t] = continuing ? distanceRampEnd_[t] : target;
        distanceRampEnd_[t] = target;
    }
}

//==============================================================================
// dispatchRenderPath — the 5-branch dispatch of renderBlock() (D-09: never reorder), for one
// block, or for one piece of an oversized block when the air-absorption stage runs.
//==============================================================================
bool RenderEngine::dispatchRenderPath (const RenderSources& src, const RenderBlockContext& ctx,
                                        const LayoutState& layout, float* const* outChannels, int numOutCh)
{
    float* outL = (numOutCh > 0) ? outChannels[0] : nullptr;
    float* outR = (numOutCh > 1) ? outChannels[1] : nullptr;
    bool ranSimple = false;

    if (ctx.isStereoVariant)
    {
        renderStereoVariant (src, ctx, outL, outR, numOutCh);
    }
    else if (ctx.isBinaural && ctx.engineSelectsHRTF)
    {
        // D-15: the engine owns the path choice and the Simple <-> HRTF blend.
        ranSimple = renderBinauralWithProfileFade (src, ctx, outL, outR, numOutCh);
    }
    else if (ctx.isBinaural && ctx.useHRTF)
    {
        renderDirectBinauralHRTF (src, outL, outR, numOutCh, activeRendererIndex.load (std::memory_order_acquire));
    }
    else if (ctx.isBinaural)
    {
        renderSimpleBinauralWoodworth (src, ctx, outL, outR, numOutCh);
        ranSimple = true;
    }
    else if (ctx.isAmbiOutput)
    {
        renderAmbisonicsOutput (src, ctx, outChannels, numOutCh);
    }
    else
    {
        renderDiscreteSurround (src, ctx, layout, outChannels, numOutCh);
    }

    return ranSimple;
}

//==============================================================================
// renderWithAirAbsorption — DIST-02, SpatialCore#5. Filters each object's mono signal into
// airScratch_ and dispatches on the filtered copy, so whichever path runs (a Simple <-> HRTF fade
// runs two) hears each object filtered exactly once. airScratch_ holds preparedMaxBlock_ samples per
// object, so a longer block is rendered in pieces, each as a block of that length would be (D-11).
//
// The distance is block-rate, like every other position input; the filter glides to it by samples.
// Whether a slot's filter starts with a glide is decided per slot: one that was heard unfiltered in
// the previous block glides from open, one that was silent or absent starts at its own distance. A
// slot can be unfiltered while the stage runs, when it started during the wind-down after the flag
// went off. While the stage is stopped nothing tracks the slots, so every slot glides when it starts.
// When the flag goes off every filter glides open and the stage stops. Neither switch clicks.
//==============================================================================
bool RenderEngine::renderWithAirAbsorption (const RenderSources& sources, const RenderBlockContext& ctx,
                                             const LayoutState& layout, float* const* outChannels, int numOutCh)
{
    const int numSamples = sources.numSamples;
    const bool enabled = ctx.engineAppliesAirAbsorption;
    const bool stageWasStopped = ! airStageActive_ && renderedSincePrepare_;

    bool stageNeeded = enabled;
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        // A slot no path will render keeps no history, so it starts afresh when it returns.
        const float* fade = sources.tapFadeGainPerSample[t];
        const bool audible = sources.monoBuffers[t] != nullptr && fade != nullptr
                             && (sources.objectLive[t] || fade[0] > 0.0f || fade[numSamples - 1] > 0.0f);
        auto& filter = airFilters_[t];
        const bool wasUnfiltered = stageWasStopped || airSlotUnfiltered_[t];
        airSlotUnfiltered_[t] = audible && ! enabled && ! airFilterRunning_[t];

        if (! audible || (! enabled && ! airFilterRunning_[t]))
        {
            airFilterRunning_[t] = false;
            continue;
        }

        if (! airFilterRunning_[t])
        {
            filter.reset();
            filter.setDistance (sources.objects[t].distance);
            if (! wasUnfiltered)
                filter.snapToTarget();
            airFilterRunning_[t] = true;
        }

        filter.setDistance (enabled ? sources.objects[t].distance : 0.0f);
        stageNeeded = stageNeeded || ! filter.isTransparent();
    }
    airStageActive_ = stageNeeded;

    // Stack copies (fixed arrays, no heap, DR-1) whose pointers advance piece by piece. No path
    // writes a channel past the 6th-order Ambisonics count.
    //
    // A renderer crossfade starts here, on the host block's length, so that it lasts as long as it
    // does without the stage; the HRTF path then finds it already started.
    if (! ctx.isStereoVariant && ctx.isBinaural && (ctx.engineSelectsHRTF || ctx.useHRTF))
        beginRendererFadeIfSwapped (activeRendererIndex.load (std::memory_order_acquire), numSamples);

    RenderSources piece = sources;
    float* pieceOut[kMaxAmbiChannels] = {};
    const int numPieceCh = std::min (numOutCh, kMaxAmbiChannels);
    bool ranSimple = false;

    for (int offset = 0; offset < numSamples; offset += preparedMaxBlock_)
    {
        piece.numSamples = std::min (preparedMaxBlock_, numSamples - offset);

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            if (sources.tapFadeGainPerSample[t] != nullptr)
                piece.tapFadeGainPerSample[t] = sources.tapFadeGainPerSample[t] + offset;
            if (sources.distGainPerSample[t] != nullptr)
                piece.distGainPerSample[t] = sources.distGainPerSample[t] + offset;
            if (sources.monoBuffers[t] == nullptr)
                continue;

            piece.monoBuffers[t] = sources.monoBuffers[t] + offset;
            if (airFilterRunning_[t])
            {
                float* filtered = airScratch_.data() + t * preparedMaxBlock_;
                airFilters_[t].process (piece.monoBuffers[t], filtered, piece.numSamples);
                piece.monoBuffers[t] = filtered;
            }
        }

        for (int ch = 0; ch < numPieceCh; ++ch)
            pieceOut[ch] = outChannels[ch] != nullptr ? outChannels[ch] + offset : nullptr;

        // SpatialCore#4: the engine's distance ramp is one line across the whole host block, so each
        // piece reads it from its own offset. (Set, not added: the HRTF path advances it as it goes.)
        distanceRampOffset_ = offset;
        ranSimple |= dispatchRenderPath (piece, ctx, layout, pieceOut, numPieceCh);

        // The SC-20 snap belongs to the start of the block, as the next block would see it.
        snapInterpolation_ = false;
    }

    return ranSimple;
}

//==============================================================================
// blockHasUnsuppliedGains — INTG-02. Mirrors the dispatch chain in renderBlock(): the same
// order, so it judges the path the block really renders. An object is active when the render
// paths would not skip it: live, with a mono and a tap-fade buffer, and a tap fade above 0 at
// the first or last sample (every path skips a sample whose fade is 0 or less). The block is
// unsupplied when at least one object is active and none of them has a non-zero gain on the
// path. Fixed-size loops over at most MAX_SOURCES x MAX_SPEAKERS floats.
//==============================================================================
bool RenderEngine::blockHasUnsuppliedGains (const RenderSources& src, const RenderBlockContext& ctx,
                                             const LayoutState& layout) const noexcept
{
    // The paths that read no consumer gains: the HRTF path (profile gains come from the HRIRs,
    // and a binaural block with engineSelectsHRTF had objGains filled by the engine, WR-06)
    // and Ambisonics (spherical-harmonic coefficients are computed from the positions).
    if (! ctx.isStereoVariant)
    {
        if (ctx.isBinaural && (ctx.engineSelectsHRTF || ctx.useHRTF))
            return false;
        if (! ctx.isBinaural && ctx.isAmbiOutput)
            return false;
    }

    if (src.numSamples <= 0)
        return false;

    const int last = src.numSamples - 1;
    const int numSpeakers = std::min (layout.layout.numSpeakers, MAX_SPEAKERS);
    bool anyActive = false;

    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        if (! src.objectLive[t] || src.monoBuffers[t] == nullptr || src.tapFadeGainPerSample[t] == nullptr)
            continue;
        if (! (src.tapFadeGainPerSample[t][0] > 0.0f || src.tapFadeGainPerSample[t][last] > 0.0f))
            continue;

        anyActive = true;

        if (ctx.isStereoVariant)
        {
            if (ctx.objGainL[t] != 0.0f || ctx.objGainR[t] != 0.0f)
                return false;
        }
        else if (ctx.isBinaural)
        {
            if (ctx.objGains[t].leftGain != 0.0f || ctx.objGains[t].rightGain != 0.0f)
                return false;
        }
        else
        {
            for (int sp = 0; sp < numSpeakers; ++sp)
                if (ctx.objChannelGains[t][sp] != 0.0f)
                    return false;
        }
    }

    return anyActive;
}

//==============================================================================
// applySwitchFade — SC-20. A linear ramp over the block on exactly the channels
// the block's render path wrote, so a consumer's other channels are untouched.
// The ramp endpoints are exact (0 and 1), and a one-sample block takes the
// endpoint the block is heading to (fade-out 0, fade-in 1). The channel set
// mirrors the dispatch chain in renderBlock(): stereo variant and binaural
// write channels 0-1, Ambisonics the first (order + 1)^2, discrete surround
// each speaker's channel plus the LFE.
//==============================================================================
void RenderEngine::applySwitchFade (const RenderBlockContext& ctx, const LayoutState& layout,
                                    float* const* outChannels, int numOutCh, int numSamples,
                                    bool fadeIn) const
{
    if (numSamples <= 0 || outChannels == nullptr)
        return;

    const float invN = (numSamples > 1) ? 1.0f / static_cast<float> (numSamples - 1) : 0.0f;
    const auto rampAt = [&] (int s)
    {
        if (numSamples == 1)
            return fadeIn ? 1.0f : 0.0f;
        if (s == numSamples - 1)
            return fadeIn ? 1.0f : 0.0f;   // exact endpoint, no rounding in s * invN
        const float frac = static_cast<float> (s) * invN;
        return fadeIn ? frac : 1.0f - frac;
    };
    const auto fadeChannel = [&] (int ch)
    {
        if (ch < 0 || ch >= numOutCh || outChannels[ch] == nullptr)
            return;
        float* out = outChannels[ch];
        for (int s = 0; s < numSamples; ++s)
            out[s] *= rampAt (s);
    };

    if (ctx.isStereoVariant || ctx.isBinaural)
    {
        fadeChannel (0);
        fadeChannel (1);
    }
    else if (ctx.isAmbiOutput)
    {
        const int numAmbiCh = std::min ((ctx.ambiOrder + 1) * (ctx.ambiOrder + 1), kMaxAmbiChannels);
        for (int c = 0; c < numAmbiCh; ++c)
            fadeChannel (c);
    }
    else
    {
        // A channel is faded once even if the layout names it twice.
        constexpr int kMaskChannels = 64;
        bool written[kMaskChannels] = {};
        const auto& surLayout = layout.layout;
        for (int sp = 0; sp < surLayout.numSpeakers; ++sp)
        {
            const int ch = surLayout.speakers[sp].channelIndex;
            if (ch >= 0 && ch < kMaskChannels)
                written[ch] = true;
        }
        if (surLayout.lfeChannelIndex >= 0 && surLayout.lfeChannelIndex < kMaskChannels)
            written[surLayout.lfeChannelIndex] = true;
        for (int ch = 0; ch < kMaskChannels && ch < numOutCh; ++ch)
            if (written[ch])
                fadeChannel (ch);
    }
}

//==============================================================================
// computeObjectGains — SC-13. Fills ctx.objChannelGains (surround/Ambisonics,
// via the algorithm chosen by algorithmIndex_) and ctx.objGains (simple binaural, via
// binauralAlgorithm_) for every object slot. Only called when the consumer
// sets RenderBlockContext::engineComputesGains, or (binauralOnly, objGains
// alone) engineSelectsHRTF on a binaural block (WR-06).
//
// SC-18 part 2: on a stereo-variant block it also fills ctx.objGainL/objGainR
// and ctx.stereoMode from the same algorithm index (indices 7..11 are the five
// stereo modes; any other index renders as Equal Power), scaled by the block's
// distance gain. With engineComputesGains false the consumer still supplies
// those three fields itself.
//==============================================================================
namespace
{
    // The five stereo modes' gain math, transcribed from OpenSpatialDelay
    // (PluginProcessor.cpp, stereoMode switch). Positive azimuth = left.
    // mode: 0 Equal Power, 1 Stereo VBAP, 2 XY Pair, 3 MS Encode, 4 Blumlein.
    // `dG` is the block distance gain, applied to both channels.
    void computeStereoModeGains (int mode, float azRad, float dG, float& gainL, float& gainR)
    {
        constexpr float halfPi = juce::MathConstants<float>::halfPi;
        constexpr float deg30 = juce::MathConstants<float>::pi / 6.0f;
        constexpr float deg45 = juce::MathConstants<float>::pi / 4.0f;

        switch (mode)
        {
            case 1: // Stereo VBAP: two virtual speakers at +/-30 degrees
            {
                const float lateralPos = -std::sin (azRad); // +1 = right, -1 = left
                const float tVal = juce::jlimit (0.0f, 1.0f, (lateralPos / std::sin (deg30) + 1.0f) * 0.5f);
                gainL = std::cos (tVal * halfPi) * dG;
                gainR = std::sin (tVal * halfPi) * dG;
                break;
            }
            case 2: // XY Pair: coincident cardioid pair at +/-45 degrees
                gainL = 0.5f * (1.0f + std::cos (azRad - deg45)) * dG;
                gainR = 0.5f * (1.0f + std::cos (azRad + deg45)) * dG;
                break;
            case 3: // MS Encode: subcardioid mid + figure-8 side, L = M + S, R = M - S
            {
                const float mid = (0.75f + 0.25f * std::cos (azRad)) * dG;
                const float side = std::sin (azRad) * dG;
                gainL = mid + side;
                gainR = mid - side;
                break;
            }
            case 4: // Blumlein: crossed figure-8 pair at +/-45 degrees
            {
                const float lateralPos = -std::sin (azRad);
                const float tVal = juce::jlimit (0.0f, 1.0f, (lateralPos / std::sin (deg45) + 1.0f) * 0.5f);
                gainL = std::cos (tVal * halfPi) * dG;
                gainR = std::sin (tVal * halfPi) * dG;
                break;
            }
            default: // 0: Equal Power pan law
            {
                const float pan = (-std::sin (azRad) + 1.0f) * 0.5f; // 0 = left, 1 = right
                gainL = std::cos (pan * halfPi) * dG;
                gainR = std::sin (pan * halfPi) * dG;
                break;
            }
        }
    }
}

void RenderEngine::computeObjectGains (const RenderSources& sources, const LayoutState& ls,
                                        RenderBlockContext& ctx, bool binauralOnly)
{
    LayoutContext layoutCtx { ls.layout, ls.vbapTriplets, ls.ambiDecodeMatrix, ls.ambiNumSpeakers };

    // SC-18: one relaxed load per block, resolved to one algorithm reference
    // (speaker layouts) and, on a stereo-variant block, to one stereo mode.
    const int algorithmIdx = algorithmIndex_.load (std::memory_order_relaxed);
    const SpatializationAlgorithm& surroundAlgorithm = speakerAlgorithmFor (algorithmIdx);

    // SC-18 part 2: the stereo gains are engine-owned only on a stereo-variant
    // block (never on the binauralOnly path, which fills objGains alone). A
    // speaker index (below Equal Power) renders as Equal Power, mode 0.
    const bool fillStereoGains = ctx.isStereoVariant && ! binauralOnly;
    if (fillStereoGains)
        ctx.stereoMode = juce::jlimit (kAlgorithmIndexEqualPower, kNumAlgorithmIndices - 1, algorithmIdx)
                         - kAlgorithmIndexEqualPower;

    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        // Zero the full speaker-wide row first so a stale value from a wider
        // previous layout cannot survive into this block.
        if (! binauralOnly)
            for (int sp = 0; sp < MAX_SPEAKERS; ++sp)
                ctx.objChannelGains[t][sp] = 0.0f;

        if (fillStereoGains)
        {
            ctx.objGainL[t] = 0.0f;
            ctx.objGainR[t] = 0.0f;
        }

        if (! sources.objectLive[t])
        {
            ctx.objGains[t] = {};
            continue;
        }

        SourcePosition pos {
            juce::degreesToRadians (sources.objects[t].azimuthDeg),
            juce::degreesToRadians (sources.objects[t].elevationDeg),
            sources.objects[t].distance
        };

        if (! binauralOnly)
            surroundAlgorithm.computeGains (pos, layoutCtx, ctx.objChannelGains[t], ls.layout.numSpeakers);

        BinauralContext binCtx { binauralProfileIndex_, ctx.sampleRate, kDefaultBinauralProfiles };
        if (distanceRampsActive_)
        {
            // SpatialCore#4: at the reference distance the algorithm's built-in law is exactly 1,
            // which leaves the pan alone; the object's own curve then scales both ears.
            SourcePosition unityPos = pos;
            unityPos.distance = kDistanceCurveReference;
            ctx.objGains[t] = binauralAlgorithm_.computeBinauralGains (unityPos, binCtx);
            ctx.objGains[t].leftGain  *= distanceRampEnd_[t];
            ctx.objGains[t].rightGain *= distanceRampEnd_[t];
        }
        else
        {
            ctx.objGains[t] = binauralAlgorithm_.computeBinauralGains (pos, binCtx);
        }

        if (fillStereoGains)
        {
            // Block-end target of the consumer's distance gain, matching the
            // block-rate objDistGain OSD folds into its stereo gains (Pitfall 9).
            float dG = (sources.distGainPerSample[t] != nullptr && sources.numSamples > 0)
                           ? sources.distGainPerSample[t][sources.numSamples - 1]
                           : 1.0f;
            if (distanceRampsActive_)
                dG = distanceRampEnd_[t];   // SpatialCore#4
            if (! std::isfinite (dG))
                dG = 0.0f; // T-03-07: a non-finite consumer gain must not poison the stereo ramp
            computeStereoModeGains (ctx.stereoMode, pos.azimuthRad, dG, ctx.objGainL[t], ctx.objGainR[t]);
        }
    }
}

//==============================================================================
// Renderer crossfade bookkeeping (shared by the legacy and the D-15 paths).
//==============================================================================
void RenderEngine::beginRendererFadeIfSwapped (int activeIdx, int numSamples)
{
    // Detect renderer swap -> start crossfade.
    if (activeIdx != prevActiveRendererIdx_ && ! rendererXfading_)
    {
        rendererXfading_ = true;
        rendererXfadeActive_.store (true, std::memory_order_release);
        // Sample-based, fixed now: the fade must outlast the HRIRs it blends at any block size.
        rendererXfadeSamplesDone_ = 0;
        rendererXfadeLengthSamples_ = std::max (kRendererXfadeBlocks * numSamples, kMinRendererXfadeSamples);
        rendererXfadeFromIdx_ = prevActiveRendererIdx_;

        // RTSF-03 (WR-01): a legacy swap since the last completed block cleared the replaced
        // renderer's in-use mark, so a load into it before this block went unseen. The crossfade
        // reads it now: if its database was mutated since the swap, count that mutation here.
        // Relaxed/acquire loads and one relaxed add: no allocation, lock or logging (DR-1).
        if (swapGeneration_.load (std::memory_order_acquire) != swapGenerationHandled_.load (std::memory_order_relaxed))
        {
            auto& fromDatabase = binauralRenderers[static_cast<size_t> (rendererXfadeFromIdx_)].hrtfDatabase;
            if (fromDatabase.getMutationSerial()
                != swapMutationSerial_[static_cast<size_t> (rendererXfadeFromIdx_)].load (std::memory_order_relaxed))
                fromDatabase.countMutationBeforeFade();
        }

        prevRxFadeOut_ = 1.0f;
        prevRxFadeIn_ = 0.0f;
        prevActiveRendererIdx_ = activeIdx;
        activeHRTFProfile_.store (binauralRenderers[static_cast<size_t> (activeIdx)].getActiveProfile(),
                                  std::memory_order_release);
    }
}

void RenderEngine::endRendererFade()
{
    // The renderer faded out is neither active nor fading any more. Clear its in-use mark FIRST,
    // before anything another thread can observe (the crossfade flag a legacy consumer waits on,
    // and the free flag the loader polls): a thread that sees the fade over, or the renderer
    // free, then never sees it still marked (RTSF-03, T-05-13).
    binauralRenderers[static_cast<size_t> (rendererXfadeFromIdx_)].hrtfDatabase.setInUseByAudioThread (false);

    rendererXfading_ = false;
    rendererXfadeSamplesDone_ = 0;
    rendererXfadeLengthSamples_ = 0;
    rendererXfadeActive_.store (false, std::memory_order_release);
    // The worker may use the faded-out renderer now.
    rendererFree_[static_cast<size_t> (rendererXfadeFromIdx_)].store (true, std::memory_order_release);
}

//==============================================================================
// renderDirectBinauralHRTF — verbatim-transplanted from
// OpenSpatialDelayProcessor::renderDirectBinauralHRTF. Engine-boundary change
// only: reads pre-delayed/pre-fed-back/pre-Doppler-pitched mono buffers from
// RenderSources instead of calling readObjectSample()/writeDelayLine()/
// processFeedbackSample() itself (those stay OSD-side, D-02).
//
// D-15 addition: with simpleCtx set, a Simple-mode renderer on either side of a fade is the
// Woodworth path (see the header declaration); with it null nothing changes. A caller that sets
// simpleCtx must have a fade running (renderBinauralWithProfileFade guarantees it).
//
// D-11 (CR-03): the per-source work buffers are sized by prepare() for preparedMaxBlock_ samples
// and are never grown on the audio thread. A block of at most that size is exactly one piece
// rendered with the consumer's own pointers. A longer block (a host that delivers more than it
// promised) is rendered completely, in consecutive pieces of at most preparedMaxBlock_ samples,
// each piece rendered exactly as a block of that length would be: no sample is dropped, nothing
// is allocated, and the state (convolvers, ITD lines, crossfade, Woodworth gains) advances piece
// by piece. This is the same approach PartitionedConvolver::process takes (WR-02).
//==============================================================================
bool RenderEngine::renderDirectBinauralHRTF (const RenderSources& sources, float* outL, float* outR, int numOutCh,
                                              int activeIdx, const RenderBlockContext* simpleCtx)
{
    const int numSamples = sources.numSamples;

    auto& activeRenderer = binauralRenderers[static_cast<size_t> (activeIdx)];

    beginRendererFadeIfSwapped (activeIdx, numSamples);

    // D-15: with simpleCtx set, a renderer in Simple mode is the Woodworth path, not a (silent)
    // convolver. At most one side of a fade is Simple here (see renderBinauralWithProfileFade).
    const bool activeIsSimple = simpleCtx != nullptr && activeRenderer.isSimpleMode();

    // Update per-source HRIRs at block boundary for any taps that moved
    // (new renderer only — old renderer keeps its existing HRIRs during crossfade).
    // A Simple-mode active renderer has no HRIRs to update.
    for (int t = 0; t < MAX_SOURCES && ! activeIsSimple; ++t)
    {
        if (sources.objectLive[t])
        {
            float azRad = juce::degreesToRadians (sources.objects[t].azimuthDeg);
            float elRad = juce::degreesToRadians (sources.objects[t].elevationDeg);
            activeRenderer.updateSourceHRIR (t, azRad, elRad);
        }
    }

    // An engine that was never prepared has no work buffers at all: write silence, touch nothing.
    const int pieceMax = preparedMaxBlock_;
    if (pieceMax <= 0)
    {
        if (outL != nullptr && numSamples > 0)
            std::memset (outL, 0, sizeof (float) * static_cast<size_t> (numSamples));
        if (outR != nullptr && numSamples > 0)
            std::memset (outR, 0, sizeof (float) * static_cast<size_t> (numSamples));
        (void) numOutCh;
        return false;
    }

    // A stack copy (fixed arrays, no heap, DR-1) whose per-sample pointers advance piece by piece.
    RenderSources chunk = sources;
    bool ranSimple = false;

    for (int offset = 0; offset < numSamples; offset += pieceMax)
    {
        const int pieceLen = std::min (pieceMax, numSamples - offset);
        chunk.numSamples = pieceLen;

        ranSimple |= renderDirectBinauralHRTFChunk (chunk,
                                                    outL != nullptr ? outL + offset : nullptr,
                                                    outR != nullptr ? outR + offset : nullptr,
                                                    activeIdx, simpleCtx);

        // The SC-20 snap belongs to the start of the block, as the next block would see it.
        snapInterpolation_ = false;
        distanceRampOffset_ += pieceLen;   // SpatialCore#4: the distance ramp spans the whole block

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            if (chunk.monoBuffers[t] != nullptr)           chunk.monoBuffers[t] += pieceLen;
            if (chunk.tapFadeGainPerSample[t] != nullptr)  chunk.tapFadeGainPerSample[t] += pieceLen;
            if (chunk.distGainPerSample[t] != nullptr)     chunk.distGainPerSample[t] += pieceLen;
        }
    }

    // Remaining channels (ch >= 2) are left untouched here; the consumer clears
    // them exactly as the pre-move code did (`buffer.clear(ch, ...)` on a
    // juce::AudioBuffer is a consumer-side concern, not engine state).
    (void) numOutCh;
    return ranSimple;
}

//==============================================================================
// renderDirectBinauralHRTFChunk — one piece (at most preparedMaxBlock_ samples) of the HRTF
// path: the body of the pre-D-11 renderDirectBinauralHRTF from the accumulation buffers on.
// The buffers are the ones prepare() sized, so nothing here grows.
//==============================================================================
bool RenderEngine::renderDirectBinauralHRTFChunk (const RenderSources& sources, float* outL, float* outR,
                                                   int activeIdx, const RenderBlockContext* simpleCtx)
{
    const int numSamples = sources.numSamples;

    auto& activeRenderer = binauralRenderers[static_cast<size_t> (activeIdx)];

    // Read from the live state at the top of every piece: a renderer crossfade can end inside an
    // oversized block, and the pieces after it are plain.
    const bool activeIsSimple = simpleCtx != nullptr && activeRenderer.isSimpleMode();
    const bool fromIsSimple = simpleCtx != nullptr && rendererXfading_
                              && binauralRenderers[static_cast<size_t> (rendererXfadeFromIdx_)].isSimpleMode();
    bool ranSimple = false;

    if (activeIsSimple && ! rendererXfading_)
    {
        // The fade that put a Simple renderer on this path ended in an earlier piece. Nothing is
        // left to blend: this is the plain Woodworth path, exactly as the block after it would run.
        renderSimpleBinauralWoodworth (sources, *simpleCtx, outL, outR, 2);
        return true;
    }

    // Zero per-source accumulation buffers (contiguous allocation)
    for (int src = 0; src < MAX_SOURCES; ++src)
        std::memset (sourceAccumBufPtrs[src], 0, sizeof (float) * static_cast<size_t> (numSamples));

    // v1.0: Per-sample distGain interpolation to prevent clicks on rapid position changes
    for (int s = 0; s < numSamples; ++s)
    {
        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            if (sources.tapFadeGainPerSample[t] == nullptr) continue;
            float tapFade = sources.tapFadeGainPerSample[t][s];
            if (tapFade <= 0.0f) continue;
            float objMono = (sources.monoBuffers[t] != nullptr) ? sources.monoBuffers[t][s] : 0.0f;
            float dist = distanceGainAt (sources, t, s);
            sourceAccumBufPtrs[t][s] = objMono * dist * tapFade;
        }
    }

    // (distGain interpolation-state carry-forward is the consumer's
    // responsibility — see RenderSources::distGainPerSample note in the
    // header; nothing to store here.)

    // === PASS 2: Per-block per-source HRTF convolution -> wet L/R ===
    bool sourceEnabled[MAX_SOURCES];
    for (int t = 0; t < MAX_SOURCES; ++t)
        sourceEnabled[t] = (sources.tapFadeGainPerSample[t] != nullptr && numSamples > 0
                             && sources.tapFadeGainPerSample[t][numSamples - 1] > 0.0f)
                            || sources.objectLive[t];

    const float* srcBufPtrs[MAX_SOURCES];
    for (int t = 0; t < MAX_SOURCES; ++t)
        srcBufPtrs[t] = sourceAccumBufPtrs[t];

    // Active (new) side. The Woodworth path's destination is simpleWetL_/R_, which prepare() sized
    // to the same preparedMaxBlock_ as every other buffer here, so a piece always fits (DR-1).
    const float* newL = wetBufL_.data();
    const float* newR = wetBufR_.data();
    if (activeIsSimple)
    {
        float* dstL = simpleWetL_.data();
        float* dstR = simpleWetR_.data();
        renderSimpleBinauralWoodworth (sources, *simpleCtx, dstL, dstR, 2);
        ranSimple = true;
        newL = dstL;
        newR = dstR;
    }
    else
    {
        activeRenderer.renderSourceBuffers (srcBufPtrs, sourceEnabled, MAX_SOURCES,
                                            numSamples, wetBufL_.data(), wetBufR_.data());
    }

    // Renderer-level crossfade.
    if (rendererXfading_)
    {
        const float* oldL = xfadeWetL_.data();
        const float* oldR = xfadeWetR_.data();
        if (fromIsSimple)
        {
            float* dstL = simpleWetL_.data();
            float* dstR = simpleWetR_.data();
            renderSimpleBinauralWoodworth (sources, *simpleCtx, dstL, dstR, 2);
            ranSimple = true;
            oldL = dstL;
            oldR = dstR;
        }
        else
        {
            auto& oldRenderer = binauralRenderers[static_cast<size_t> (rendererXfadeFromIdx_)];
            oldRenderer.renderSourceBuffers (srcBufPtrs, sourceEnabled, MAX_SOURCES,
                                              numSamples, xfadeWetL_.data(), xfadeWetR_.data());
        }

        // End-of-block progress from elapsed samples, so the fade length does not depend on how
        // the host splits the stream into blocks.
        rendererXfadeSamplesDone_ += numSamples;
        float progress = static_cast<float> (static_cast<double> (rendererXfadeSamplesDone_)
                                             / static_cast<double> (rendererXfadeLengthSamples_));
        if (progress > 1.0f) progress = 1.0f;

        constexpr float halfPi = juce::MathConstants<float>::halfPi;
        float fadeOutGain = std::cos (progress * halfPi);
        float fadeInGain  = std::sin (progress * halfPi);

        float fadeOutInc = (fadeOutGain - prevRxFadeOut_) / static_cast<float> (numSamples);
        float fadeInInc  = (fadeInGain  - prevRxFadeIn_)  / static_cast<float> (numSamples);
        float gOut = prevRxFadeOut_;
        float gIn  = prevRxFadeIn_;

        for (int i = 0; i < numSamples; ++i)
        {
            gOut += fadeOutInc;
            gIn  += fadeInInc;
            wetBufL_[static_cast<size_t> (i)] = oldL[i] * gOut + newL[i] * gIn;
            wetBufR_[static_cast<size_t> (i)] = oldR[i] * gOut + newR[i] * gIn;
        }

        prevRxFadeOut_ = fadeOutGain;
        prevRxFadeIn_  = fadeInGain;

        if (rendererXfadeSamplesDone_ >= rendererXfadeLengthSamples_)
            endRendererFade();
    }

    // === PASS 3: Write raw wet signal to output (dry/wet mix handled by consumer) ===
    if (outL != nullptr) std::memcpy (outL, wetBufL_.data(), sizeof (float) * static_cast<size_t> (numSamples));
    if (outR != nullptr) std::memcpy (outR, wetBufR_.data(), sizeof (float) * static_cast<size_t> (numSamples));

    return ranSimple;
}

//==============================================================================
// renderBinauralWithProfileFade -- D-15. Called for every binaural block of a consumer that
// set engineSelectsHRTF. The path is chosen from the engine's own active renderer, never from
// the consumer's useHRTF:
//   * Simple active, no fade       -> renderSimpleBinauralWoodworth, exactly the flag-off path
//   * HRTF active, no fade         -> renderDirectBinauralHRTF, exactly the flag-off path
//   * HRTF <-> HRTF fade           -> renderDirectBinauralHRTF, exactly the flag-off path
//   * Simple <-> HRTF fade         -> renderDirectBinauralHRTF in blend mode: the Woodworth path
//                                     runs once into simpleWetL_/R_ and is crossfaded with the
//                                     convolution output on the renderer crossfade's ramp
//==============================================================================
bool RenderEngine::renderBinauralWithProfileFade (const RenderSources& sources, const RenderBlockContext& ctx,
                                                   float* outL, float* outR, int numOutCh)
{
    const int activeIdx = activeRendererIndex.load (std::memory_order_acquire);
    beginRendererFadeIfSwapped (activeIdx, sources.numSamples);

    const bool activeSimple = binauralRenderers[static_cast<size_t> (activeIdx)].isSimpleMode();
    const bool fromSimple = rendererXfading_
                            && binauralRenderers[static_cast<size_t> (rendererXfadeFromIdx_)].isSimpleMode();

    if (activeSimple && (! rendererXfading_ || fromSimple))
    {
        // Two Simple renderers render the same signal, so there is nothing to blend: end the fade
        // and run the Woodworth path once.
        if (rendererXfading_)
            endRendererFade();
        renderSimpleBinauralWoodworth (sources, ctx, outL, outR, numOutCh);
        return true;
    }

    if (! rendererXfading_ || (! activeSimple && ! fromSimple))
    {
        renderDirectBinauralHRTF (sources, outL, outR, numOutCh, activeIdx);
        return false;
    }

    return renderDirectBinauralHRTF (sources, outL, outR, numOutCh, activeIdx, &ctx);
}

//==============================================================================
// renderSimpleBinauralWoodworth -- the Woodworth pan gains, preceded by the
// position-blended rear/up/down cue bank (BUG-01, SpatialCore#15, D-01):
//     y = x + wRear (R(x) - x) + wUp (U(x) - x) + wDown (D(x) - x)
// with the weights from the sanitised sources.objects position, interpolated
// per sample across the block like the pan gains. At ear level in the front
// half every weight is exactly 0, so y == x and the output is bit-identical
// to the pre-change engine.
//==============================================================================
void RenderEngine::renderSimpleBinauralWoodworth (const RenderSources& sources,
                                                    const RenderBlockContext& blockCtx,
                                                    float* outL, float* outR, int /*numOutCh*/)
{
    const int numSamples = sources.numSamples;
    float invN = (numSamples > 1) ? 1.0f / static_cast<float> (numSamples - 1) : 1.0f;

    // Block-rate target cue weights from the sanitised positions (finite by
    // construction: sanitizeSources replaced any non-finite value).
    SimpleCueWeights targetWeights[MAX_SOURCES];
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        targetWeights[t] = computeSimpleCueWeights (
            juce::degreesToRadians (sources.objects[t].azimuthDeg),
            juce::degreesToRadians (sources.objects[t].elevationDeg));
    }

    // Cold start: if the previous block ran another path, the cue state is
    // stale (possibly minutes-old audio). Zero it and start each source's
    // weights at its target so there is neither a decaying tail nor a glide
    // from a position the listener no longer hears.
    if (! simplePathRanLastBlock_)
    {
        resetSimpleCueState();
        for (int t = 0; t < MAX_SOURCES; ++t)
            prevCueWeights_[t] = targetWeights[t];
        simplePathRanLastBlock_ = true;
    }

    // SC-20: the fade-in block of a format switch starts at its own targets.
    if (snapInterpolation_)
        for (int t = 0; t < MAX_SOURCES; ++t)
            prevBinauralGains[t] = blockCtx.objGains[t];

    for (int s = 0; s < numSamples; ++s)
    {
        float frac = static_cast<float> (s) * invN;
        float wetL = 0.0f, wetR = 0.0f;

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            float tapFade = (sources.tapFadeGainPerSample[t] != nullptr) ? sources.tapFadeGainPerSample[t][s] : 0.0f;
            float objMono = (sources.monoBuffers[t] != nullptr) ? sources.monoBuffers[t][s] : 0.0f;

            // Run the cue filters for every slot that has a signal, before the
            // tapFade early-out, so the state never goes stale while a tap is
            // faded out. A non-finite input sample reaches the output exactly
            // as before but is fed to the filters as 0, so one bad sample can
            // never poison the recursive state for good.
            if (sources.monoBuffers[t] != nullptr)
            {
                const float xf = std::isfinite (objMono) ? objMono : 0.0f;
                float r = xf, u = xf, d = xf;
                for (int k = 0; k < 3; ++k)
                {
                    r = cueBiquadStep (cueRear_[k], cueStateRear_[t][k], r);
                    u = cueBiquadStep (cueUp_[k], cueStateUp_[t][k], u);
                }
                for (int k = 0; k < 2; ++k)
                    d = cueBiquadStep (cueDown_[k], cueStateDown_[t][k], d);

                const SimpleCueWeights& pw = prevCueWeights_[t];
                const SimpleCueWeights& tw = targetWeights[t];
                const float wRear = pw.rear + frac * (tw.rear - pw.rear);
                const float wUp   = pw.up   + frac * (tw.up   - pw.up);
                const float wDown = pw.down + frac * (tw.down - pw.down);

                // With all three weights exactly 0 this is x + 0 + 0 + 0 == x.
                objMono = objMono + wRear * (r - objMono)
                                  + wUp   * (u - objMono)
                                  + wDown * (d - objMono);
            }

            if (tapFade <= 0.0f) continue;

            // Interpolate between previous and current block gains
            float gL = prevBinauralGains[t].leftGain  + frac * (blockCtx.objGains[t].leftGain  - prevBinauralGains[t].leftGain);
            float gR = prevBinauralGains[t].rightGain + frac * (blockCtx.objGains[t].rightGain - prevBinauralGains[t].rightGain);
            wetL += objMono * gL * tapFade;
            wetR += objMono * gR * tapFade;
        }

        if (outL != nullptr) outL[s] = wetL;
        if (outR != nullptr) outR[s] = wetR;
    }

    // Store current gains as previous for next block
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        prevBinauralGains[t] = blockCtx.objGains[t];
        prevCueWeights_[t] = targetWeights[t];
    }
}

//==============================================================================
// renderStereoVariant — verbatim-transplanted. It renders whatever is in
// RenderBlockContext.objGainL/objGainR: the consumer's own values by default,
// or the engine's five stereo modes when engineComputesGains is set
// (computeObjectGains, SC-18 part 2). The gain math is not a
// SpatializationAlgorithm; the engine keeps it in computeStereoModeGains.
//==============================================================================
void RenderEngine::renderStereoVariant (const RenderSources& sources,
                                          const RenderBlockContext& blockCtx,
                                          float* outL, float* outR, int /*numOutCh*/)
{
    const int numSamples = sources.numSamples;
    float invN = (numSamples > 1) ? 1.0f / static_cast<float> (numSamples - 1) : 1.0f;

    // SC-20: the fade-in block of a format switch starts at its own targets.
    if (snapInterpolation_)
        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            prevStereoGainL[t] = blockCtx.objGainL[t];
            prevStereoGainR[t] = blockCtx.objGainR[t];
        }

    for (int s = 0; s < numSamples; ++s)
    {
        float frac = static_cast<float> (s) * invN;
        float wetL = 0.0f, wetR = 0.0f;

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            float tapFade = (sources.tapFadeGainPerSample[t] != nullptr) ? sources.tapFadeGainPerSample[t][s] : 0.0f;
            float objMono = (sources.monoBuffers[t] != nullptr) ? sources.monoBuffers[t][s] : 0.0f;
            if (tapFade <= 0.0f) continue;

            // Interpolate between previous and current block gains
            float gL = prevStereoGainL[t] + frac * (blockCtx.objGainL[t] - prevStereoGainL[t]);
            float gR = prevStereoGainR[t] + frac * (blockCtx.objGainR[t] - prevStereoGainR[t]);
            wetL += objMono * gL * tapFade;
            wetR += objMono * gR * tapFade;
        }

        if (outL != nullptr) outL[s] = wetL;
        if (outR != nullptr) outR[s] = wetR;
    }

    // Store current gains as previous for next block
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        prevStereoGainL[t] = blockCtx.objGainL[t];
        prevStereoGainR[t] = blockCtx.objGainR[t];
    }
}

//==============================================================================
// renderAmbisonicsOutput — plain AmbiX SN3D (SpatialCore#32).
//
// Every live object contributes evalSH (acn, az, el) x signal x the block's
// distance gain x tap fade to the Ambisonics channels, with the SH coefficients
// interpolated linearly per block. Nothing else is applied: IEM-style decoders
// assume a plane-wave encoding and apply their own max-rE, so the stream carries
// no per-order weighting and no near-field filter. Weighting for a decode belongs
// where SpatialCore itself decodes (AmbisonicsAlgorithm).
//==============================================================================
void RenderEngine::renderAmbisonicsOutput (const RenderSources& sources,
                                             const RenderBlockContext& blockCtx,
                                             float* const* outChannels, int numOutCh)
{
    const int numSamples = sources.numSamples;
    const int ambiOrder = blockCtx.ambiOrder;
    const int numAmbiCh = std::min ((ambiOrder + 1) * (ambiOrder + 1), kMaxAmbiChannels);

    // Pre-compute SH coefficients per enabled tap (block-rate)
    float objSHCoeffs[MAX_SOURCES][kMaxAmbiChannels] = {};
    for (int t = 0; t < MAX_SOURCES; ++t)
    {
        if (! sources.objectLive[t]) continue;
        float azRad = juce::degreesToRadians (sources.objects[t].azimuthDeg);
        float elRad = juce::degreesToRadians (sources.objects[t].elevationDeg);
        for (int c = 0; c < numAmbiCh; ++c)
            objSHCoeffs[t][c] = evalSH (c, azRad, elRad);
    }

    // SC-20: the fade-in block of a format switch starts at its own targets.
    if (snapInterpolation_)
        for (int t = 0; t < MAX_SOURCES; ++t)
            for (int c = 0; c < numAmbiCh; ++c)
                prevSHCoeffs[t][c] = objSHCoeffs[t][c];

    float invN = (numSamples > 1) ? 1.0f / static_cast<float> (numSamples - 1) : 1.0f;

    for (int s = 0; s < numSamples; ++s)
    {
        float frac = static_cast<float> (s) * invN;
        float ambiAccum[kMaxAmbiChannels] = {};

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            float tapFade = (sources.tapFadeGainPerSample[t] != nullptr) ? sources.tapFadeGainPerSample[t][s] : 0.0f;
            float objMono = (sources.monoBuffers[t] != nullptr) ? sources.monoBuffers[t][s] : 0.0f;
            if (tapFade <= 0.0f) continue;

            float dist = distanceGainAt (sources, t, s);
            float scaledMono = objMono * dist * tapFade;

            for (int c = 0; c < numAmbiCh; ++c)
            {
                const float shc = prevSHCoeffs[t][c] + frac * (objSHCoeffs[t][c] - prevSHCoeffs[t][c]);
                ambiAccum[c] += scaledMono * shc;
            }
        }

        for (int c = 0; c < numAmbiCh && c < numOutCh; ++c)
            if (outChannels[c] != nullptr)
                outChannels[c][s] = ambiAccum[c];
    }

    // Store current SH coefficients as previous for next block (distGain
    // interpolation-state carry-forward is the consumer's responsibility).
    for (int t = 0; t < MAX_SOURCES; ++t)
        for (int c = 0; c < numAmbiCh; ++c)
            prevSHCoeffs[t][c] = objSHCoeffs[t][c];
}

//==============================================================================
// renderDiscreteSurround — verbatim-transplanted.
//==============================================================================
void RenderEngine::renderDiscreteSurround (const RenderSources& sources,
                                             const RenderBlockContext& blockCtx,
                                             const LayoutState& layout,
                                             float* const* outChannels, int numOutCh)
{
    const int numSamples = sources.numSamples;
    const auto& surLayout = layout.layout;
    const int numSpeakers = surLayout.numSpeakers;
    const int lfeIdx = surLayout.lfeChannelIndex;

    float invN = (numSamples > 1) ? 1.0f / static_cast<float> (numSamples - 1) : 1.0f;

    // SC-20: the fade-in block of a format switch starts at its own targets.
    if (snapInterpolation_)
        for (int t = 0; t < MAX_SOURCES; ++t)
            for (int sp = 0; sp < numSpeakers; ++sp)
                prevChannelGains[t][sp] = blockCtx.objChannelGains[t][sp];

    for (int s = 0; s < numSamples; ++s)
    {
        float frac = static_cast<float> (s) * invN;
        float channelAccum[MAX_SPEAKERS] = {};
        float wetMono = 0.0f;  // For LFE generation

        for (int t = 0; t < MAX_SOURCES; ++t)
        {
            float tapFade = (sources.tapFadeGainPerSample[t] != nullptr) ? sources.tapFadeGainPerSample[t][s] : 0.0f;
            float objMono = (sources.monoBuffers[t] != nullptr) ? sources.monoBuffers[t][s] : 0.0f;
            if (tapFade <= 0.0f) continue;

            float dist = distanceGainAt (sources, t, s);

            for (int sp = 0; sp < numSpeakers; ++sp)
            {
                float g = prevChannelGains[t][sp] + frac * (blockCtx.objChannelGains[t][sp] - prevChannelGains[t][sp]);
                channelAccum[sp] += objMono * dist * g * tapFade;
            }

            wetMono += objMono * dist * tapFade;
        }

        for (int sp = 0; sp < numSpeakers; ++sp)
        {
            int ch = surLayout.speakers[sp].channelIndex;
            if (ch >= 0 && ch < numOutCh && outChannels[ch] != nullptr)
                outChannels[ch][s] = channelAccum[sp];
        }

        // LFE generation — low-pass filtered mono sum at -10 dB (raw, no dw/outGain)
        if (lfeIdx >= 0 && lfeIdx < numOutCh && outChannels[lfeIdx] != nullptr)
            outChannels[lfeIdx][s] = static_cast<float> (lfeFilter.processSample (static_cast<double> (wetMono))) * 0.316f;
    }

    // Store current channel gains as previous for next block (distGain
    // interpolation-state carry-forward is the consumer's responsibility).
    for (int t = 0; t < MAX_SOURCES; ++t)
        for (int sp = 0; sp < numSpeakers; ++sp)
            prevChannelGains[t][sp] = blockCtx.objChannelGains[t][sp];
}

//==============================================================================
// Output-format three-slot switching (glitch-free handoff via TripleBufferIndex,
// moved INTO the engine per the locked IO-ownership decision). Verbatim-transplanted from
// OpenSpatialDelayProcessor::activateLayout; the order-3 speaker decode now
// comes from AmbisonicsCodec::getDecodeMatrix, the library's one decoder
// (D-09), pinned to the transplanted original by the [ambi-pin] test.
//==============================================================================
void RenderEngine::setOutputFormat (OutputFormat format)
{
    // Single-writer detector (Debug jassert only; Release behaviour is
    // unchanged). The caller owns serialisation -- see RenderEngine.h.
    const bool overlapped = inSetOutputFormat_.exchange (true, std::memory_order_acquire);
    jassert (! overlapped);

    // SC-17: remember which thread is the writer (the writer-view misuse guard).
    writerThreadHash_.store (currentThreadHash(), std::memory_order_relaxed);

    activateLayout (format);

    // On overlap the other writer's call is still in flight and owns the flag.
    if (! overlapped)
        inSetOutputFormat_.store (false, std::memory_order_release);
}

OutputFormat RenderEngine::getActiveOutputFormat() const
{
    return getActiveLayout().format;
}

const RenderEngine::LayoutState& RenderEngine::getActiveLayout() const
{
    // SC-17: the caller is a known render thread and not the known writer ->
    // writer-view misuse. Count it (every build) and assert (debug). A harness
    // whose one thread both writes and renders is never flagged, and nothing is
    // flagged until both threads have been seen.
    const std::size_t me = currentThreadHash();
    const std::size_t renderer = renderThreadHash_.load (std::memory_order_relaxed);
    const std::size_t writer = writerThreadHash_.load (std::memory_order_relaxed);
    if (renderer != 0 && me == renderer && writer != 0 && me != writer)
    {
        writerViewOnRenderThreadCount_.fetch_add (1, std::memory_order_relaxed);
        jassertfalse;
    }

    // Writer-thread view: the slot most recently published. Audio-thread code
    // uses getBlockLayout().
    return layoutBuffers[static_cast<size_t> (layoutSlots_.lastPublishedSlot())];
}

const RenderEngine::LayoutState& RenderEngine::getBlockLayout() const noexcept
{
    // The stored snapshot and nothing else, no new snapshot is taken (SC-17).
    return *blockLayout_;
}

int RenderEngine::getWriterViewOnRenderThreadCount() const noexcept
{
    return writerViewOnRenderThreadCount_.load (std::memory_order_relaxed);
}

int RenderEngine::getLegacyRouteWrongThreadCount() const noexcept
{
    return legacyRouteWrongThreadCount_.load (std::memory_order_relaxed);
}

void RenderEngine::noteLegacyRouteCall() const noexcept
{
    // RTSF-03 (D-09), the SC-17 rule applied to the two message-thread-only legacy calls. The
    // caller is a known render thread and another thread is a known writer (it called
    // setOutputFormat(), or one of these two legacy methods) -> count it (every build) and
    // assert (Debug). The call itself still runs. A harness whose one thread renders and swaps
    // is never flagged, and nothing is flagged until both threads have been seen. A call from
    // any thread that is not the render thread makes that thread the legacy writer.
    const std::size_t me = currentThreadHash();
    const std::size_t renderer = renderThreadHash_.load (std::memory_order_relaxed);

    if (renderer != 0 && me == renderer)
    {
        const std::size_t writer = writerThreadHash_.load (std::memory_order_relaxed);
        const std::size_t legacyWriter = legacyWriterThreadHash_.load (std::memory_order_relaxed);
        if ((writer != 0 && writer != me) || (legacyWriter != 0 && legacyWriter != me))
        {
            legacyRouteWrongThreadCount_.fetch_add (1, std::memory_order_relaxed);
            jassertfalse;
        }
    }
    else
    {
        legacyWriterThreadHash_.store (me, std::memory_order_relaxed);
    }
}

int RenderEngine::getPrepareRendererIndex() const
{
    noteLegacyRouteCall();
    return prepareRendererIndex_;
}

void RenderEngine::swapActiveRenderer()
{
    noteLegacyRouteCall();
    const int newActive = prepareRendererIndex_;
    const int replaced = 1 - newActive;

    // WR-01: snapshot the replaced database's mutation serial BEFORE the new index is published,
    // so a block that acts on the new index also sees this snapshot. A mutation of the replaced
    // renderer from here on is what the crossfade-start check in beginRendererFadeIfSwapped counts.
    swapMutationSerial_[static_cast<size_t> (replaced)].store (
        binauralRenderers[static_cast<size_t> (replaced)].hrtfDatabase.getMutationSerial(),
        std::memory_order_relaxed);

    activeRendererIndex.store (newActive, std::memory_order_release);
    swapGeneration_.fetch_add (1u, std::memory_order_release);

    // WR-01 (iteration 1): re-derive the in-use marks now instead of leaving the ones the last
    // rendered block wrote. If no block renders after this swap (transport stopped, plugin
    // bypassed), the old active renderer would otherwise stay marked and the next legitimate load
    // into it would be counted as a mutation while in use. Clearing it also hides a load made
    // before the next block from the mark, which is why the swap snapshot above exists: that load
    // is counted when the next block starts the crossfade from this renderer. A crossfade that is
    // still running keeps its source marked (swapping during one breaks the contract anyway).
    // Relaxed atomic stores: no allocation, lock or logging.
    binauralRenderers[static_cast<size_t> (newActive)].hrtfDatabase.setInUseByAudioThread (true);
    if (! rendererXfadeActive_.load (std::memory_order_acquire))
        binauralRenderers[static_cast<size_t> (replaced)].hrtfDatabase.setInUseByAudioThread (false);

    prepareRendererIndex_ = 1 - prepareRendererIndex_;
}

int RenderEngine::getOversizedBlockCount() const noexcept
{
    return oversizedBlockCount_.load (std::memory_order_relaxed);
}

int RenderEngine::getUnsuppliedGainsBlockCount() const noexcept
{
    return unsuppliedGainsBlockCount_.load (std::memory_order_relaxed);
}

std::size_t RenderEngine::currentThreadHash() noexcept
{
    const std::size_t h = std::hash<std::thread::id> {} (std::this_thread::get_id());
    return h != 0 ? h : 1;
}

const RenderEngine::LayoutState& RenderEngine::acquireBlockLayout()
{
    // The one audio-thread entry into the handoff: wait-free, at most one
    // atomic exchange per block.
    return layoutBuffers[static_cast<size_t> (layoutSlots_.acquireLatest())];
}

void RenderEngine::deriveDispatchFromLayout (const LayoutState& layout, RenderBlockContext& ctx)
{
    // T-02-23 / ASVS V5: bound the format before it indexes the registry.
    const int clamped = juce::jlimit (0, NUM_OUTPUT_FORMATS - 1, static_cast<int> (layout.format));
    const auto fmt = static_cast<OutputFormat> (clamped);
    const auto& info = OutputFormatRegistry::getInfo (fmt);

    ctx.activeFormat = fmt;
    ctx.ambiOrder = info.ambiOrder;
    ctx.isStereoVariant = info.isStereoVariant;
    ctx.isBinaural = (fmt == OutputFormat::Binaural);
    ctx.isAmbiOutput = info.isAmbisonicsOutput;
}

void RenderEngine::activateLayout (OutputFormat format)
{
    auto& buf = layoutBuffers[static_cast<size_t> (layoutSlots_.writeSlot())];
    buf.format = format;

    switch (format)
    {
        case OutputFormat::Quad:          buf.layout = getLayoutDef (LayoutID::Quad);       break;
        case OutputFormat::Surround5_0:   buf.layout = getLayoutDef (LayoutID::S5_0);       break;
        case OutputFormat::Surround5_1:   buf.layout = getLayoutDef (LayoutID::S5_1);       break;
        case OutputFormat::Surround7_0:   buf.layout = getLayoutDef (LayoutID::S7_0);       break;
        case OutputFormat::Surround7_1:   buf.layout = getLayoutDef (LayoutID::S7_1);       break;
        case OutputFormat::Surround9_1:   buf.layout = getLayoutDef (LayoutID::S9_1);       break;
        case OutputFormat::Surround5_1_2: buf.layout = getLayoutDef (LayoutID::S5_1_2);     break;
        case OutputFormat::Surround5_1_4: buf.layout = getLayoutDef (LayoutID::S5_1_4);     break;
        case OutputFormat::Surround7_1_2: buf.layout = getLayoutDef (LayoutID::S7_1_2);     break;
        case OutputFormat::Surround7_1_4: buf.layout = getLayoutDef (LayoutID::S7_1_4);     break;
        case OutputFormat::Surround7_1_6: buf.layout = getLayoutDef (LayoutID::S7_1_6);     break;
        case OutputFormat::Surround9_1_4: buf.layout = getLayoutDef (LayoutID::S9_1_4);     break;
        case OutputFormat::Surround9_1_6: buf.layout = getLayoutDef (LayoutID::S9_1_6);     break;
        case OutputFormat::SurroundSML13_1: buf.layout = getLayoutDef (LayoutID::SML13_1); break;
        case OutputFormat::Octaphonic:    buf.layout = getLayoutDef (LayoutID::Octaphonic); break;

        case OutputFormat::AmbisonicsFOA:
        case OutputFormat::AmbisonicsSOA:
        case OutputFormat::AmbisonicsHOA:
        case OutputFormat::Ambisonics4OA:
        case OutputFormat::Ambisonics5OA:
        case OutputFormat::Ambisonics6OA:
        {
            // Ambisonics output: no speaker layout, just channel count
            int fmtIdx = static_cast<int> (format);
            buf.layout = {};
            buf.layout.numSpeakers = 0;
            buf.layout.lfeChannelIndex = -1;
            buf.layout.totalChannels = OutputFormatRegistry::table[static_cast<size_t> (fmtIdx)].requiredChannels;
            buf.ambiNumSpeakers = 0;
            buf.vbapTriplets.clear();
            layoutSlots_.publish();
            return;
        }

        case OutputFormat::Binaural:
        case OutputFormat::Stereo:
        default:
            buf.layout = {};
            buf.layout.numSpeakers = 0;
            buf.layout.lfeChannelIndex = -1;
            buf.layout.totalChannels = 2;
            buf.ambiNumSpeakers = 0;
            buf.vbapTriplets.clear();
            layoutSlots_.publish();
            return;
    }

    // Order-3 Ambisonics speaker decode through the one shared decoder (D-09).
    // getDecodeMatrix writes decodeMatrix[s * 16 + c], which is exactly
    // ambiDecodeMatrix[s][c] because the row width equals the order-3 channel
    // count. Message/prepare thread: DR-1 does not apply.
    static_assert (MAX_SPEAKERS == (3 + 1) * (3 + 1),
                   "ambiDecodeMatrix rows must equal the order-3 channel count");
    float speakerAz[MAX_SPEAKERS] = {};
    float speakerEl[MAX_SPEAKERS] = {};
    for (int s = 0; s < buf.layout.numSpeakers; ++s)
    {
        speakerAz[s] = buf.layout.speakers[s].azimuthRad;
        speakerEl[s] = buf.layout.speakers[s].elevationRad;
    }
    // Rows at or beyond the speaker count are cleared, not left stale from the
    // layout this buffer held two switches ago.
    std::memset (buf.ambiDecodeMatrix, 0, sizeof (buf.ambiDecodeMatrix));
    if (! AmbisonicsCodec::getDecodeMatrix (3, buf.layout.numSpeakers, speakerAz, speakerEl,
                                            &buf.ambiDecodeMatrix[0][0]))
        jassertfalse;   // cannot happen for a shipped layout (<= 15 speakers, order 3);
                        // the memset above leaves a silent decode if it ever did
    buf.ambiNumSpeakers = buf.layout.numSpeakers;

    // Build 3D VBAP triplets using the SpatialCore IO helper
    buildVBAPTripletsForLayout (buf.layout, buf.vbapTriplets);

    // D-02a: a height layout must yield regular triplets and a flat layout must
    // yield none. This is the layout-build path (message/prepare thread, already
    // allocating), reachable only by a SpatialCore developer editing layoutDefs
    // or the triplet builder: OutputFormat is a closed enum, activateLayout is
    // private, and there is no custom-layout entry point. DR-1 does not apply
    // here, so a crash in every build type is the correct loud failure (D-02).
    if (buf.vbapTriplets.empty() == layoutHasHeight (buf.layout))
    {
        jassertfalse;   // Debug: stop at the cause
        std::abort();   // Release: layout table / builder mismatch
    }

    // Append the ITU-R BS.2127 lower-hemisphere triplets (D-04) after the
    // guard above, so the guard still sees the regular list alone (F11).
    // Message/prepare thread: allocation is fine here.
    appendLowerHemisphereTriplets (buf.layout, buf.vbapTriplets);

    // Publish: the audio thread picks up the fully-populated slot at its next
    // block; a publish superseded before then is skipped whole.
    layoutSlots_.publish();
}

} // namespace spatialcore
