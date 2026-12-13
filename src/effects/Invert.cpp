/**********************************************************************

  Audacity: A Digital Audio Editor

  Invert.cpp

  Mark Phillips


*******************************************************************//**

\class EffectInvert
\brief An Effect that inverts the selected audio.

*//*******************************************************************/


#include "Invert.h"

#include "LoadEffects.h"

const ComponentInterfaceSymbol EffectInvert::Symbol
{ XO("Invert") };

namespace {
BuiltinEffectsModule::Registration<EffectInvert> reg;

size_t InvertSamples(const float *const *input, float *const *output, size_t count)
{
   for (size_t i = 0; i < count; ++i)
      output[0][i] = -input[0][i];
   return count;
}

struct InvertInstance final : StatefulPerTrackEffect::Instance
{
   using StatefulPerTrackEffect::Instance::Instance;

   size_t SetBlockSize(size_t size) override { return blockSize = size; }
   size_t GetBlockSize() const override { return blockSize; }

   unsigned GetAudioInCount() const override { return 1; }
   unsigned GetAudioOutCount() const override { return 1; }
   bool NeedsDither() const override { return false; }

   size_t ProcessBlock(EffectSettings &, const float *const *input,
      float *const *output, size_t count) override
   {
      return InvertSamples(input, output, count);
   }

   bool RealtimeInitialize(EffectSettings &, double) override
   {
      SetBlockSize(512);
      return true;
   }

   bool RealtimeAddProcessor(EffectSettings &, EffectOutputs *, unsigned, float) override
   {
      return true;
   }

   bool RealtimeFinalize(EffectSettings &) noexcept override { return true; }

   size_t RealtimeProcess(size_t, EffectSettings &, const float *const *input,
      float *const *output, size_t count) override
   {
      return InvertSamples(input, output, count);
   }

private:
   size_t blockSize{};
};
}

auto EffectInvert::RealtimeSupport() const -> RealtimeSince
{
   return RealtimeSince::After_3_1;
}

std::shared_ptr<EffectInstance> EffectInvert::MakeInstance() const
{
   return std::make_shared<InvertInstance>(const_cast<EffectInvert &>(*this));
}

EffectInvert::EffectInvert()
{
}

EffectInvert::~EffectInvert()
{
}

// ComponentInterface implementation

ComponentInterfaceSymbol EffectInvert::GetSymbol() const
{
   return Symbol;
}

TranslatableString EffectInvert::GetDescription() const
{
   return XO("Flips the audio samples upside-down, reversing their polarity");
}

// EffectDefinitionInterface implementation

EffectType EffectInvert::GetType() const
{
   return EffectTypeProcess;
}

bool EffectInvert::IsInteractive() const
{
   return false;
}

unsigned EffectInvert::GetAudioInCount() const
{
   return 1;
}

unsigned EffectInvert::GetAudioOutCount() const
{
   return 1;
}

size_t EffectInvert::ProcessBlock(EffectSettings &,
   const float *const *inBlock, float *const *outBlock, size_t blockLen)
{
   return InvertSamples(inBlock, outBlock, blockLen);
}

bool EffectInvert::NeedsDither() const
{
   return false;
}
