/**********************************************************************

  Audacity: A Digital Audio Editor

  ExportPluginHelpers.h
 
  Dominic Mazzoni

  Vitaly Sverchinsky split from ExportPlugin.h

**********************************************************************/

#pragma once

#include <functional>
#include <memory>

#include "ExportPlugin.h"
#include "ExportTypes.h"
#include "SampleFormat.h"

class TrackList;
class WaveTrack;
class Mixer;
namespace AudioGraph { class Buffers; }

namespace MixerOptions
{
class Downmix;
}

///\brief Utility class that provides helper functions for ExportPlugin
class IMPORT_EXPORT_API ExportPluginHelpers final 
{
public:

   // The caller keeps substituted audio alive until the mixer is destroyed.
   using PreparedInput = std::function<const WaveTrack *(const WaveTrack &, size_t &)>;

   // Export modules construct their mixer during synchronous initialization.
   // Limit substitutions to that call and to the requested project's tracks.
   class IMPORT_EXPORT_API PreparedInputScope final
   {
   public:
      PreparedInputScope(const TrackList &tracks, const PreparedInput &input,
         double start, double end, double rate);
      ~PreparedInputScope();
      PreparedInputScope(const PreparedInputScope &) = delete;
      PreparedInputScope &operator=(const PreparedInputScope &) = delete;

   private:
      friend class ExportPluginHelpers;
      static thread_local const PreparedInputScope *sCurrent;
      const TrackList &mTracks;
      const PreparedInput &mInput;
      const double mStart, mEnd, mRate;
      const PreparedInputScope *mPrevious;
   };

   using EffectObserver = std::function<void(const AudioGraph::Buffers &, size_t)>;
   static std::unique_ptr<Mixer> CreateMixer(const TrackList &tracks,
         bool selectionOnly,
         double startTime, double stopTime,
         unsigned numOutChannels, size_t outBufferSize, bool outInterleaved,
         double outRate, sampleFormat outFormat,
         MixerOptions::Downmix *mixerSpec, const PreparedInput &preparedInput = {},
         const std::function<EffectObserver(const WaveTrack &)> &observe = {});

   ///\brief Sends progress update to delegate and retrieves state update from it.
   ///Typically used inside each export iteration.
   static ExportResult UpdateProgress(ExportProcessorDelegate& delegate, Mixer& mixer, double t0, double t1);

   template<typename T>
   static T GetParameterValue(const ExportProcessor::Parameters& parameters, int id, T defaultValue = T())
   {
      auto it = std::find_if(
         parameters.begin(),
         parameters.end(),
         [=](const auto& t) { return std::get<0>(t) == id; });
      if(it != parameters.end())
      {
         if(auto value = std::get_if<T>(&std::get<1>(*it)))
            return *value;
      }
      return defaultValue;
   }
};
