/**********************************************************************

  Audacity: A Digital Audio Editor

  @file LV2Instance.cpp

  Paul Licameli split from LV2Effect.cpp

  Audacity(R) is copyright (c) 1999-2008 Audacity Team.
  License: GPL v2 or later.  See License.txt.

**********************************************************************/
#if defined(USE_LV2)

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wparentheses"
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#elif defined(__clang__)
#pragma clang diagnostic ignored "-Wparentheses"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif

#include "LV2Instance.h"
#include "LV2Wrapper.h"
#include "AudacityException.h"
#include <cmath>

LV2Instance::LV2Instance(
   const PerTrackEffect &effect, const LV2FeaturesList &features,
   const LV2Ports &ports
)  : PerTrackEffect::Instance{ effect }
   , mFeatures{ features }
   , mPorts{ ports }
{
   LV2Preferences::GetUseLatency(effect, mUseLatency);

   int userBlockSize;
   LV2Preferences::GetBufferSize(effect, userBlockSize);
   mUserBlockSize = std::max(1, userBlockSize);
   auto *map = mFeatures.Base().URIDMapFeature();
   lv2_atom_forge_init(&mForge, map);
   if (!ports.mLspPluginURI.empty() && ports.mControlInIdx && ports.mControlOutIdx) {
      auto &state = *mPortStates.mAtomPortStates[*ports.mControlInIdx];
      state.mLspNotification = map->map(map->handle,
         "http://lsp-plug.in/types/lv2/types#UINotification");
      state.mLspConnect = map->map(map->handle,
         (ports.mLspPluginURI + "/ui_connect").c_str());
      state.mLspDisconnect = map->map(map->handle,
         (ports.mLspPluginURI + "/ui_disconnect").c_str());
   }
}

LV2Instance::~LV2Instance() = default;

void LV2Instance::MakeMaster(const EffectSettings &settings,
   double sampleRate)
{
   // Come here only when doing non-realtime application of the effect, in which
   // case, we don't care about capturing the output ports
   if (mMaster && sampleRate == mFeatures.mSampleRate) {
      // Already made but be sure to connect control ports to the right place
      mMaster->ConnectControlPorts(mPorts, GetSettings(settings), nullptr);
      return;
   }
   mMaster = MakeWrapper(settings, sampleRate, nullptr);
   SetBlockSize(mUserBlockSize);
}

std::unique_ptr<LV2Wrapper>
LV2Instance::MakeWrapper(const EffectSettings &settings,
   double sampleRate, EffectOutputs *pOutputs)
{
   return LV2Wrapper::Create(mFeatures, mPorts, mPortStates,
      GetSettings(settings), sampleRate, pOutputs);
}

size_t LV2Instance::SetBlockSize(size_t maxBlockSize)
{
   mFeatures.mBlockSize = std::max(mFeatures.mMinBlockSize,
      std::min({maxBlockSize, mUserBlockSize, mFeatures.mMaxBlockSize}));
   if (mMaster)
      mMaster->SendBlockSize();
   for (auto &pSlave : mSlaves)
      pSlave->SendBlockSize();
   return GetBlockSize();
}

size_t LV2Instance::GetBlockSize() const
{
   return mFeatures.mBlockSize;
}

unsigned LV2Instance::GetAudioInCount() const
{
   return mPorts.mAudioIn;
}

unsigned LV2Instance::GetAudioOutCount() const
{
   return mPorts.mAudioOut;
}

namespace {
size_t ReportedDelay(const LV2Wrapper &wrapper, double rate)
{
   const double frames = wrapper.GetLatency();
   // Reject invalid reports rather than turning a negative float into
   // a huge unsigned pre-roll. The host expects whole sample frames.
   if (!std::isfinite(frames) || frames <= 0 || frames > rate * 60)
      return 0;
   return static_cast<size_t>(std::llround(frames));
}
}

size_t LV2Instance::GetRealtimeLookahead(double rate) const
{
   if (mSlaves.empty() || mLspEnabledPort < 0)
      return 0;
   return std::max(mInitialLookahead, ReportedDelay(*mSlaves.front(), rate));
}

auto LV2Instance::GetLatency(const EffectSettings &, double rate) const
   -> SampleCount
{
   if (!mUseLatency || mPorts.mLatencyPort < 0)
      return 0;
   if (!mSlaves.empty())
      return mLspEnabledPort < 0 ? 0 : ReportedDelay(*mSlaves.front(), rate);
   return mMaster ? ReportedDelay(*mMaster, rate) : 0;
}

// Start of destructive processing path
bool LV2Instance::ProcessInitialize(EffectSettings &settings,
   double sampleRate, ChannelNames chanMap)
{
   MakeMaster(settings, sampleRate);
   if (!mMaster)
      return false;
   for (auto & state : mPortStates.mCVPortStates)
      state.mBuffer.reinit(GetBlockSize(), state.mpPort->mIsInput);
   mMaster->Activate();
   return true;
}

size_t LV2Instance::ProcessBlock(EffectSettings &,
   const float *const *inbuf, float *const *outbuf, size_t size)
{
   using namespace LV2Symbols;
   if (size > GetBlockSize())
      return 0;
   assert(mMaster); // else ProcessInitialize() returned false, I'm not called
   const auto instance = &mMaster->GetInstance();

   int i = 0;
   int o = 0;
   for (auto & port : mPorts.mAudioPorts)
      lilv_instance_connect_port(instance,
         port->mIndex,
         const_cast<float*>(port->mIsInput ? inbuf[i++] : outbuf[o++]));

   for (auto & state : mPortStates.mAtomPortStates)
      state->SendToInstance(mForge, mPositionFrame, mPositionSpeed);

   lilv_instance_run(instance, size);

   // Main thread consumes responses
   mMaster->ConsumeResponses();

   for (auto & state : mPortStates.mAtomPortStates)
      state->ResetForInstanceOutput();

   return size;
}

bool LV2Instance::RealtimeInitialize(EffectSettings &settings, double rate)
{
   mRolling = settings.extra.GetActive();
   mLspEnabledPort = -1;
   mInitialLookahead = 0;
   if (mUseLatency && mPorts.mLatencyPort >= 0 && !mPorts.mLspPluginURI.empty()) {
      const auto &values = GetSettings(settings).values;
      for (size_t i = 0; i < mPorts.mControlPorts.size() && i < values.size(); ++i) {
         const auto &port = *mPorts.mControlPorts[i];
         if (!port.mIsInput)
            continue;
         if (port.mSymbol == wxT("enabled")) {
            mLspEnabledPort = port.mIndex;
            mLspEnabledIndex = i;
         }
         // Allow a short selection to drain even before the first run
         // reports its actual latency. This only budgets trailing silence.
         if ((port.mSymbol == wxT("sla") || port.mSymbol.StartsWith(wxT("sla_"))) &&
             values[i] > 0 && values[i] <= 200)
            mInitialLookahead = std::max(mInitialLookahead,
               static_cast<size_t>(std::ceil(rate * values[i] / 1000.0)));
      }
   }
   for (auto & state : mPortStates.mCVPortStates)
      state.mBuffer.reinit(GetBlockSize(), state.mpPort->mIsInput);
   return true;
}

bool LV2Instance::RealtimeFinalize(EffectSettings &) noexcept
{
return GuardedCall<bool>([&]{
   mSlaves.clear();
   for (auto & state : mPortStates.mCVPortStates)
      state.mBuffer.reset();
   return true;
});
}

bool LV2Instance::RealtimeAddProcessor(EffectSettings &settings,
   EffectOutputs *pOutputs, unsigned, float sampleRate)
{
   // Connect to outputs only if this is the first processor for the track.
   // (What's right when a mono effect is on a stereo channel?  Unclear, but
   // this definitely causes connection with the first channel.)
   auto pInstance = LV2Wrapper::Create(mFeatures,
      mPorts, mPortStates, GetSettings(settings), sampleRate,
      mSlaves.empty() ? static_cast<LV2EffectOutputs *>(pOutputs) : nullptr);
   if (!pInstance)
      return false;
   pInstance->Activate();
   mSlaves.push_back(move(pInstance));
   return true;
}

bool LV2Instance::RealtimeSuspend()
{
   // Keep plugin state alive while transport processing is suspended.
   mPositionSpeed = 0.0;
   mPositionFrame = 0;
   mRolling = false;

   return true;
}

bool LV2Instance::RealtimeResume()
{
   mPositionSpeed = 1.0;
   mPositionFrame = 0;
   mRolling = true;

   return true;
}

bool LV2Instance::RealtimeProcessStart(MessagePackage &)
{
   mFirstRealtimeBlock = true;
   return true;
}

size_t LV2Instance::RealtimeProcess(size_t group, EffectSettings &settings,
   const float *const *inbuf, float *const *outbuf, size_t numSamples)
{
   if (group >= mSlaves.size())
      return 0;
   assert(numSamples <= (size_t) GetBlockSize());

   const auto slave = mSlaves[group].get();
   const auto instance = &slave->GetInstance();

   int i = 0;
   int o = 0;
   for (auto & port : mPorts.mAudioPorts)
      lilv_instance_connect_port(instance,
         port->mIndex,
         const_cast<float*>(port->mIsInput ? inbuf[i++] : outbuf[o++]));

   // In a delayed LSP chain, direct passthrough would advance the dry
   // track relative to the other tracks whenever the host bypasses it.
   const bool delayedDry = !mRolling && mLspEnabledPort >= 0 &&
      (mInitialLookahead || slave->GetLatency() > 0);
   if (delayedDry)
      lilv_instance_connect_port(instance, mLspEnabledPort, &mDisabled);
   if (mRolling || delayedDry) {
      // A processing scope may run no audio blocks while paused. Leave UI
      // messages queued until there is a processor ready to consume them.
      if (mFirstRealtimeBlock) {
         for (auto &state : mPortStates.mAtomPortStates)
            state->SendToInstance(mForge, mPositionFrame, mPositionSpeed);
         mFirstRealtimeBlock = false;
      }
      if (!mPorts.mLspPluginURI.empty() && mPorts.mControlInIdx) {
         auto &state = *mPortStates.mAtomPortStates[*mPorts.mControlInIdx];
         auto &sequence = *reinterpret_cast<LV2_Atom_Sequence *>(state.mBuffer.get());
         const auto sizeBeforeNotification = sequence.atom.size;
         state.AppendRealtimeUIConnection(sequence, slave->mLspUIConnected);
         lilv_instance_run(instance, numSamples);
         // The sequence is shared by all processors and blocks in this scope.
         sequence.atom.size = sizeBeforeNotification;
      }
      else
         lilv_instance_run(instance, numSamples);
   }
   else {
      for (int channel = 0; channel < o; ++channel) {
         if (channel < i)
            std::copy_n(inbuf[channel], numSamples, outbuf[channel]);
         else
            std::fill_n(outbuf[channel], numSamples, 0.0f);
      }
   }

   if (delayedDry)
      lilv_instance_connect_port(instance, mLspEnabledPort,
         &GetSettings(settings).values[mLspEnabledIndex]);

   // Background thread consumes responses from yet another worker thread
   slave->ConsumeResponses();

   // The realtime processors share these buffers. Queue each processor's
   // output before resetting the buffers for the next one.
   for (auto & state : mPortStates.mAtomPortStates) {
      if (mRolling)
         state->ReceiveFromInstance();
      state->ResetForInstanceOutput();
   }

   if (group == 0)
      mPositionFrame += numSamples;

   return numSamples;
}

#endif
