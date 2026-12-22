/**********************************************************************

  Audacity: A Digital Audio Editor

  Invert.h

  Mark Phillips

  This class inverts the selected audio.

**********************************************************************/

#ifndef __AUDACITY_EFFECT_INVERT__
#define __AUDACITY_EFFECT_INVERT__

#include "StatefulPerTrackEffect.h"

class EffectInvert final : public StatefulPerTrackEffect
{
public:
   static const ComponentInterfaceSymbol Symbol;

   EffectInvert();
   virtual ~EffectInvert();

   // ComponentInterface implementation

   ComponentInterfaceSymbol GetSymbol() const override;
   TranslatableString GetDescription() const override;

   // EffectDefinitionInterface implementation

   EffectType GetType() const override;
   bool IsInteractive() const override;
   RealtimeSince RealtimeSupport() const override;

   EffectSettings MakeSettings() const override
   {
      // Preview and offline rendering require a settings payload.
      struct Settings {};
      return EffectSettings::Make<Settings>();
   }
   std::shared_ptr<EffectInstance> MakeInstance() const override;

   unsigned GetAudioInCount() const override;
   unsigned GetAudioOutCount() const override;
   size_t ProcessBlock(EffectSettings &settings,
      const float *const *inBlock, float *const *outBlock, size_t blockLen)
      override;

   bool NeedsDither() const override;
};

#endif
