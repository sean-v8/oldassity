/**********************************************************************

Audacity: A Digital Audio Editor

SqliteSampleBlock.cpp

Paul Licameli -- split from SampleBlock.cpp and SampleBlock.h

**********************************************************************/

#include <float.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <sqlite3.h>

#include "BasicUI.h"
#include "DBConnection.h"
#include "FileFormats.h"
#include "Dither.h"
#include "LinkedWav.h"
#include "Sequence.h"
#include "WaveClip.h"
#include "wxFileNameWrapper.h"
#include "wxArrayStringEx.h"

#include <wx/file.h>
#include <climits>
#include <set>
#include <iterator>
#include <list>
#include <locale>
#include <optional>
#include <sstream>
#include <tuple>
#include "ProjectFileIO.h"
#include "SampleFormat.h"
#include "AudioSegmentSampleView.h"
#include "XMLTagHandler.h"

#include "SampleBlock.h" // to inherit
#include "UndoManager.h"
#include "WaveTrack.h"

#include "SentryHelper.h"
#include <wx/log.h>

#include <mutex>
#include <future>
#include <wx/thread.h>
#include "BlockPacking.h"

static thread_local int previewWrite{};
ProjectFileIO::PreviewWrite::PreviewWrite(bool spareWorker) : prior{previewWrite}
{
   previewWrite = spareWorker ? 2 : 1;
}
ProjectFileIO::PreviewWrite::~PreviewWrite() { previewWrite = prior; }

wxString ProjectFileIO::PackingReport()
{
   auto &t = BlockPacking::totals;
   return wxString::Format(
      "Zstd (session, MiB)   %.1f -> %.1f in %.3f s, decoded %.1f in %.3f s",
      t.input.load() / 1048576., t.stored.load() / 1048576., t.encodeUs.load() / 1e6,
      t.decoded.load() / 1048576., t.decodeUs.load() / 1e6);
}

namespace {
struct WavReference
{
   FilePath path;
   long long bytes{};
   long long modified{};
   long long start{};
   unsigned channel{};
};

[[noreturn]] void LinkedWavError(const FilePath &path)
{
   throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
      XO("Cannot read linked audio: %s. Check that the original file is available at this path and has not changed.")
         .Format(path), XO("Linked WAV")};
}

bool IsSupportedLinkedAudio(const SF_INFO &info)
{
   const int type = info.format & SF_FORMAT_TYPEMASK;
   return (type == SF_FORMAT_WAV || type == SF_FORMAT_WAVEX
      || type == SF_FORMAT_RF64 || type == SF_FORMAT_W64 || type == SF_FORMAT_FLAC)
      && info.channels >= 1 && info.channels <= 2 && info.frames > 0
      && info.samplerate > 0 && info.seekable;
}

// Keep an absolute fallback for a project saved into a different folder.
FilePath PortableLinkedPath(const FilePath &path, const FilePath &projectPath)
{
   const auto directory = wxFileName{projectPath}.GetPath();
   wxFileName relative{path};
   if (directory.empty() || !relative.MakeRelativeTo(directory) ||
       relative.IsAbsolute())
      return {};
   for (const auto &part : relative.GetDirs())
      if (part == wxT(".."))
         return {};
   const auto result = relative.GetFullPath();
   return result.Contains(wxT("\n")) ? FilePath{} : result;
}

bool SourceMatches(const WavReference &ref)
{
   const wxFileName name{ref.path};
   if (!name.FileExists())
      return false;
   const auto modified = name.GetModificationTime();
   return modified.IsValid() && modified.GetValue().GetValue() == ref.modified
      && name.GetSize().GetValue() == static_cast<unsigned long long>(ref.bytes);
}

class LinkedWavReader
{
public:
   explicit LinkedWavReader(const WavReference &ref)
   {
      if (!SourceMatches(ref) || !mFile.Open(ref.path))
         LinkedWavError(ref.path);

      // wxFile owns the descriptor and outlives the decoder.
      mDecoder.reset(sf_open_fd(mFile.fd(), SFM_READ, &info, SF_FALSE));
      if (!mDecoder)
         LinkedWavError(ref.path);
   }

   sf_count_t Read(float *buffer, sf_count_t frames)
   {
      return sf_readf_float(mDecoder.get(), buffer, frames);
   }

   bool Seek(sf_count_t frame)
   {
      return sf_seek(mDecoder.get(), frame, SEEK_SET) == frame;
   }

   SF_INFO info{};

private:
   wxFile mFile;
   SFFile mDecoder;
};

// Share the decoder between a file's blocks and stereo channels. Seeking
// and reading use one lock because the decoder has a single file position.
class LinkedWavSource
{
public:
   size_t Read(const WavReference &reference, size_t blockSize,
      size_t offset, size_t count, samplePtr dest, sampleFormat format)
   {
      std::lock_guard lock{mMutex};
      if (!SourceMatches(reference))
         LinkedWavError(reference.path);
      if (!mReader)
         mReader.emplace(reference);

      const auto &info = mReader->info;
      if (!IsSupportedLinkedAudio(info)
          || reference.channel >= static_cast<unsigned>(info.channels)
          || reference.start > info.frames
          || blockSize > static_cast<unsigned long long>(info.frames - reference.start))
         LinkedWavError(reference.path);

      const auto available = offset < blockSize ? blockSize - offset : 0;
      const auto length = std::min(available, count);
      if (length) {
         mBuffer.resize(length * info.channels);
         if (!mReader->Seek(reference.start + static_cast<sf_count_t>(offset))
             || mReader->Read(mBuffer.data(), length) != static_cast<sf_count_t>(length))
            LinkedWavError(reference.path);
         CopySamples(reinterpret_cast<constSamplePtr>(mBuffer.data() + reference.channel),
            floatSample, dest, format, length, DitherType::none, info.channels);
      }
      ClearSamples(dest, format, length, count - length);
      return length;
   }

   void ReadFineSummary(const WavReference &reference, size_t blockSize,
      size_t first, size_t count, float *dest)
   {
      std::lock_guard lock{mSummaryMutex};
      if (!SourceMatches(reference))
         LinkedWavError(reference.path);
      const auto found = std::find_if(mFineSummaries.begin(), mFineSummaries.end(),
         [&](const auto &entry) {
            return entry.channel == reference.channel && entry.start == reference.start &&
               entry.samples == blockSize;
         });
      if (found != mFineSummaries.end())
         mFineSummaries.splice(mFineSummaries.begin(), mFineSummaries, found);
      else {
         constexpr size_t bucketSize = 256;
         std::vector<float> samples(blockSize);
         Read(reference, blockSize, 0, blockSize,
            reinterpret_cast<samplePtr>(samples.data()), floatSample);
         std::vector<std::array<float, 3>> peaks;
         peaks.reserve((blockSize + bucketSize - 1) / bucketSize);
         for (size_t start = 0; start < blockSize; start += bucketSize) {
            const auto end = std::min(start + bucketSize, blockSize);
            float minimum = samples[start], maximum = samples[start];
            float squares = minimum * minimum;
            for (size_t i = start + 1; i < end; ++i) {
               const float value = samples[i];
               minimum = std::min(minimum, value);
               maximum = std::max(maximum, value);
               squares += value * value;
            }
            peaks.push_back({minimum, maximum, std::sqrt(squares / (end - start))});
         }
         mFineSummaries.push_front(
            {reference.start, blockSize, reference.channel, std::move(peaks)});
         const auto &stored = mFineSummaries.front().peaks;
         mFineSummaryBytes += stored.capacity() * sizeof(stored.front());
         // Keep a stereo viewport near the 64K crossover resident.
         constexpr size_t budget = 16 * 1024 * 1024;
         while (mFineSummaryBytes > budget && mFineSummaries.size() > 1) {
            const auto &old = mFineSummaries.back().peaks;
            mFineSummaryBytes -= old.capacity() * sizeof(old.front());
            mFineSummaries.pop_back();
         }
      }

      const auto &cached = mFineSummaries.front();
      for (size_t i = 0; i < count; ++i) {
         const auto frame = first + i;
         const auto peak = frame < cached.peaks.size()
            ? cached.peaks[frame] : std::array<float, 3>{FLT_MAX, -FLT_MAX, 0.0f};
         std::copy(peak.begin(), peak.end(), dest + i * peak.size());
      }
   }

private:
   struct FineSummary
   {
      long long start{-1};
      size_t samples{};
      unsigned channel{};
      std::vector<std::array<float, 3>> peaks;
   };
   std::mutex mSummaryMutex;
   std::list<FineSummary> mFineSummaries;
   size_t mFineSummaryBytes{};

   std::mutex mMutex;
   std::optional<LinkedWavReader> mReader;
   std::vector<float> mBuffer;
};
}

class SqliteSampleBlockFactory;

///\brief Implementation of @ref SampleBlock using Sqlite database
class SqliteSampleBlock final : public SampleBlock
{
public:
   BlockSampleView GetFloatSampleView(bool mayThrow) override;

private:
   std::weak_ptr<std::vector<float>> mCache;
   std::mutex mCacheMutex;

public:
   explicit SqliteSampleBlock(
      const std::shared_ptr<SqliteSampleBlockFactory> &pFactory);
   ~SqliteSampleBlock() override;

   void CloseLock() noexcept override;

   void SetSamples(
      constSamplePtr src, size_t numsamples, sampleFormat srcformat);

   //! Numbers of bytes needed for 256 and for 64k summaries
   using Sizes = std::pair< size_t, size_t >;
   void Commit(Sizes sizes, const BlockPacking::Bytes &pcm, const BlockPacking::Bytes &fine);

   void Delete();

   SampleBlockID GetBlockID() const override;

   size_t DoGetSamples(samplePtr dest,
                       sampleFormat destformat,
                       size_t sampleoffset,
                       size_t numsamples) override;
   sampleFormat GetSampleFormat() const;
   size_t GetSampleCount() const override;

   bool GetSummary256(float *dest, size_t frameoffset, size_t numframes) override;
   bool GetSummary64k(float *dest, size_t frameoffset, size_t numframes) override;
   double GetSumMin() const;
   double GetSumMax() const;
   double GetSumRms() const;

   /// Gets extreme values for the specified region
   MinMaxRMS DoGetMinMaxRMS(size_t start, size_t len) override;

   /// Gets extreme values for the entire block
   MinMaxRMS DoGetMinMaxRMS() const override;

   size_t GetSpaceUsage() const override;
   SampleBlockPtr SliceLinked(size_t offset, size_t count, const float *known = nullptr) const override;
   wxString GetExternalAudioPath() const override
   {
      return mWav ? mWav->path : wxString{};
   }

   ExternalAudioSource GetExternalAudioSource() const override
   {
      return mWav ? ExternalAudioSource{mWav->path, mWav->bytes, mWav->modified}
                  : ExternalAudioSource{};
   }
   void SaveXML(XMLWriter &xmlFile) override;

private:
   bool IsSilent() const { return mBlockID <= 0; }
   void Load(SampleBlockID sbid);
   bool GetSummary(float *dest,
                   size_t frameoffset,
                   size_t numframes,
                   DBConnection::StatementID id,
                   const char *sql);
   size_t GetBlob(void *dest,
                  sampleFormat destformat,
                  sqlite3_stmt *stmt,
                  sampleFormat srcformat,
                  size_t srcoffset,
                  size_t srcbytes,
                  bool *empty = nullptr, bool fineSummary = false);

   enum {
      fields = 3, /* min, max, rms */
      bytesPerFrame = fields * sizeof(float),
   };
   Sizes SetSizes( size_t numsamples, sampleFormat srcformat );
   void CalcSummary(Sizes sizes);

private:
   //! This must never be called for silent blocks
   /*! @post return value is not null */
   DBConnection *Conn() const;
   sqlite3 *DB() const
   {
      return Conn()->DB();
   }

   friend SqliteSampleBlockFactory;

   const std::shared_ptr<SqliteSampleBlockFactory> mpFactory;
   bool mValid{ false };
   bool mPacked{}, mFinePacked{};
   const unsigned long long mPageKey{BlockPacking::nextKey.fetch_add(1)};
   bool mLocked = false;

   SampleBlockID mBlockID{ 0 };

   std::optional<WavReference> mWav;
   std::shared_ptr<LinkedWavSource> mWavSource;
   ArrayOf<char> mSamples;
   size_t mSampleBytes;
   size_t mSampleCount;
   sampleFormat mSampleFormat;

   ArrayOf<char> mSummary256;
   ArrayOf<char> mSummary64k;
   double mSumMin;
   double mSumMax;
   double mSumRms;

#if defined(WORDS_BIGENDIAN)
#error All sample block data is little endian...big endian not yet supported
#endif
};

// Silent blocks use nonpositive id values to encode a length
// and don't occupy any rows in the database; share blocks for repeatedly
// used length values
static std::map< SampleBlockID, std::shared_ptr<SqliteSampleBlock> >
   sSilentBlocks;

///\brief Implementation of @ref SampleBlockFactory using Sqlite database
class SqliteSampleBlockFactory final
   : public SampleBlockFactory
   , public std::enable_shared_from_this<SqliteSampleBlockFactory>
{
public:
   explicit SqliteSampleBlockFactory( AudacityProject &project );

   ~SqliteSampleBlockFactory() override;

   SampleBlockIDs GetActiveBlockIDs() override;
   SampleBlockPtr CreateLinked(const WavReference &reference,
      const float *samples, size_t count);
   SampleBlockPtr RelinkBlock(const SampleBlock &block, WavReference replacement,
      LinkedWavReader &reader);

   SampleBlockPtr DoCreate(constSamplePtr src,
      size_t numsamples,
      sampleFormat srcformat) override;

   SampleBlockPtr DoCreateSilent(
      size_t numsamples,
      sampleFormat srcformat) override;

   SampleBlockPtr DoCreateFromXML(
      sampleFormat srcformat,
      const AttributesList &attrs) override;

private:
   void OnBeginPurge(size_t begin, size_t end);
   void OnEndPurge();

   friend SqliteSampleBlock;

   std::shared_ptr<LinkedWavSource> GetWavSource(const WavReference &reference);
   std::map<std::tuple<FilePath, long long, long long>,
      std::weak_ptr<LinkedWavSource>> mWavSources;

   AudacityProject &mProject;
   Observer::Subscription mUndoSubscription;
   std::optional<SampleBlock::DeletionCallback::Scope> mScope;
   const std::shared_ptr<ConnectionPtr> mppConnection;

   // Track all blocks that this factory has created, but don't control
   // their lifetimes (so use weak_ptr)
   // (Must also use weak pointers because the blocks have shared pointers
   // to the factory and we can't have a leaky cycle of shared pointers)
   using AllBlocksMap =
      std::map< SampleBlockID, std::weak_ptr< SqliteSampleBlock > >;
   AllBlocksMap mAllBlocks;
};

SqliteSampleBlockFactory::SqliteSampleBlockFactory( AudacityProject &project )
   : mProject{ project }
   , mppConnection{ ConnectionPtr::Get(project).shared_from_this() }
{
   mUndoSubscription = UndoManager::Get(project)
      .Subscribe([this](UndoRedoMessage message){
         switch (message.type) {
         case UndoRedoMessage::BeginPurge:
            return OnBeginPurge(message.begin, message.end);
         case UndoRedoMessage::EndPurge:
            return OnEndPurge();
         default:
            return;
         }
      });
}

SqliteSampleBlockFactory::~SqliteSampleBlockFactory() = default;

SampleBlockPtr SqliteSampleBlockFactory::DoCreate(
   constSamplePtr src, size_t numsamples, sampleFormat srcformat )
{
   auto sb = std::make_shared<SqliteSampleBlock>(shared_from_this());
   sb->SetSamples(src, numsamples, srcformat);
   // block id has now been assigned
   mAllBlocks[ sb->GetBlockID() ] = sb;
   return sb;
}

std::shared_ptr<LinkedWavSource> SqliteSampleBlockFactory::GetWavSource(
   const WavReference &reference)
{
   auto &entry = mWavSources[{reference.path, reference.bytes, reference.modified}];
   if (auto source = entry.lock())
      return source;
   auto source = std::make_shared<LinkedWavSource>();
   entry = source;
   return source;
}

SampleBlockPtr SqliteSampleBlockFactory::CreateLinked(
   const WavReference &reference, const float *samples, size_t count)
{
   auto block = std::make_shared<SqliteSampleBlock>(shared_from_this());
   block->mWav = reference;
   block->mWavSource = GetWavSource(reference);
   block->SetSamples(reinterpret_cast<constSamplePtr>(samples), count, floatSample);
   mAllBlocks[block->GetBlockID()] = block;
   return block;
}

namespace {
WavReference ReadLinkedFileIdentity(const FilePath &path)
{
   wxFileName name{path};
   if (!name.MakeAbsolute() || !name.FileExists())
      LinkedWavError(path);
   const auto modified = name.GetModificationTime();
   const auto bytes = name.GetSize();
   if (!modified.IsValid() || bytes == wxInvalidSize
       || bytes.GetValue() > static_cast<unsigned long long>(LLONG_MAX))
      LinkedWavError(path);

   return {name.GetFullPath(),
      static_cast<long long>(bytes.GetValue()), modified.GetValue().GetValue()};
}
}

SampleBlockPtr SqliteSampleBlock::SliceLinked(size_t offset, size_t count, const float *known) const
{
   if (!mWav || !count)
      return {};
   if (offset > mSampleCount || count > mSampleCount - offset)
      THROW_INCONSISTENCY_EXCEPTION;

   auto reference = *mWav;
   reference.start += static_cast<long long>(offset);
   // Exact matches from the edit buffer already supply the summary input.
   if (known)
      return mpFactory->CreateLinked(reference, known, count);
   std::vector<float> samples(count);
   mWavSource->Read(*mWav, mSampleCount, offset, count,
      reinterpret_cast<samplePtr>(samples.data()), floatSample);
   return mpFactory->CreateLinked(reference, samples.data(), count);
}

static LinkedMeterFactory linkedMeterFactory{};
void SetLinkedMeterFactory(LinkedMeterFactory factory)
{
   linkedMeterFactory = factory;
}

TrackListHolder ImportLinkedWav(AudacityProject &project, const FilePath &path,
   std::optional<double> peakTargetDb, const std::function<bool(double)> &progress,
   LinkedMeter customMeter)
{
   auto reference = ReadLinkedFileIdentity(path);
   LinkedWavReader reader{reference};
   if (!IsSupportedLinkedAudio(reader.info))
      throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
         XO("Import by reference requires a seekable mono or stereo WAV, RF64, Wave64, or FLAC file: %s").Format(path),
         XO("Linked WAV")};
   auto &trackFactory = WaveTrackFactory::Get(project);
   auto &blockFactory = dynamic_cast<SqliteSampleBlockFactory &>(
      *trackFactory.GetSampleBlockFactory());
   auto tracks = trackFactory.Create(reader.info.channels, floatSample,
      reader.info.samplerate);

   std::vector<WaveClip *> clips;
   for (auto track : tracks->Any<WaveTrack>())
      for (auto channel : track->Channels())
         clips.push_back(channel->GetTrack().CreateClip());

   if (clips.size() != static_cast<size_t>(reader.info.channels))
      THROW_INCONSISTENCY_EXCEPTION;

   for (auto *clip : clips) {
      auto &sequence = *clip->GetSequence(0);
      sequence.SetImportedFileName(wxFileName(reference.path).GetFullName());
      sequence.SetImportedAudioSource({reference.path, reference.bytes, reference.modified,
         static_cast<long long>(reader.info.frames), reader.info.samplerate, reader.info.channels});
   }

   const auto chunkSize = clips.front()->GetSequence(0)->GetMaxBlockSize();
   std::vector<float> interleaved(chunkSize * clips.size());
   std::vector<float> mono(chunkSize);
   auto meter = std::move(customMeter);
   if (!meter && linkedMeterFactory && reader.info.samplerate >= 8000)
      meter = linkedMeterFactory(reader.info.samplerate, clips.size());
   double peak = 0.0;
   for (sf_count_t start = 0; start < reader.info.frames;) {
      const auto frames = std::min<sf_count_t>(chunkSize, reader.info.frames - start);
      if (reader.Read(interleaved.data(), frames) != frames)
         LinkedWavError(reference.path);

      if (meter)
         meter(interleaved.data(), frames);
      reference.start = start;
      for (unsigned channel = 0; channel < clips.size(); ++channel) {
         for (sf_count_t i = 0; i < frames; ++i)
            mono[i] = interleaved[i * clips.size() + channel];
         reference.channel = channel;
         auto block = blockFactory.CreateLinked(reference, mono.data(), frames);
         {
            const auto extrema = block->GetMinMaxRMS();
            peak = std::max({peak, -double(extrema.min), double(extrema.max)});
         }
         clips[channel]->AppendSharedBlock(block);
      }
      start += frames;
      if (!progress(static_cast<double>(start) / reader.info.frames))
         return {};
   }

   if (!SourceMatches(reference))
      LinkedWavError(reference.path);

   auto &fileIO = ProjectFileIO::Get(project);
   if (!fileIO.EnableLinkedAudio())
      throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
         XO("Unable to enable linked audio for this project."),
         XO("Linked WAV")};

   // One value for the file keeps the original L/R balance. The block
   // extrema were already calculated during import for waveform drawing.
   const auto gain = peakTargetDb && peak > 0.0 && std::isfinite(peak)
      ? std::pow(10.0, *peakTargetDb / 20.0) / peak : 1.0;
   for (auto clip : clips) {
      clip->SetClipGain(gain, peak > 0.0 && std::isfinite(peak) ? peakTargetDb : std::nullopt,
         false, 1.0);
      clip->UpdateEnvelopeTrackLen();
      clip->MarkChanged();
   }
   if (meter && reader.info.frames > 0) {
      const auto power = meter(nullptr, 0);
      if (std::isfinite(power) && power >= 0 && std::isfinite(peak)) {
         const auto left = clips[0]->GetSequence(0)->GetBlockArray().front().sb->GetBlockID();
         const auto right = clips.size() == 2
            ? clips[1]->GetSequence(0)->GetBlockArray().front().sb->GetBlockID() : 0;
         for (auto *clip : clips)
            clip->SetImportMeasurement({left, right, reader.info.frames,
               reader.info.samplerate, peak, power});
      }
   }
   return tracks;
}

TrackListHolder ImportLinkedAudioClips(AudacityProject &project,
   const std::vector<LinkedAudioClipPlacement> &files, std::optional<double> peakTargetDb,
   const std::function<bool(double)> &progress)
{
   TrackListHolder result;
   double previousEnd{};
   for (size_t index = 0; index < files.size(); ++index) {
      const auto &file = files[index];
      auto imported = ImportLinkedWav(project, file.path, peakTargetDb, [&](double fraction) {
         return progress((index + fraction) / files.size());
      });
      if (!imported)
         return {};
      auto *input = *imported->Any<WaveTrack>().begin();
      if (!result)
         result = WaveTrackFactory::Get(project).Create(
            input->NChannels(), floatSample, input->GetRate());
      auto *output = *result->Any<WaveTrack>().begin();
      if (input->GetRate() != output->GetRate() || input->NChannels() != output->NChannels())
         throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
            XO("Audio on one linked track must have the same sample rate and channel count."),
            XO("Linked Audio")};

      const auto rate = output->GetRate();
      const auto start = std::round(file.start.value_or(previousEnd) * rate) / rate;
      if (index > 0 && std::llround(start * rate) < std::llround(previousEnd * rate))
         throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
            XO("The exported regions overlap and cannot fit on one reference track."),
            XO("Linked Audio")};

      for (size_t channel = 0; channel < output->NChannels(); ++channel) {
         auto &source = input->GetChannel(channel)->GetTrack();
         auto clip = source.RemoveAndReturnClip(source.GetClips().front().get());
         clip->SetSequenceStartTime(start);
         clip->SetName(wxFileName(file.path).GetName());
         if (!output->GetChannel(channel)->GetTrack().AddClip(clip))
            THROW_INCONSISTENCY_EXCEPTION;
      }
      previousEnd = output->GetEndTime();
   }
   return result;
}

namespace {

template<typename Clip, typename Visitor>
void VisitLinkedSequences(Clip &clip, const Visitor &visit)
{
   for (size_t channel = 0; channel < clip.GetWidth(); ++channel)
      visit(*clip.GetSequence(channel), clip.GetRate());
   for (const auto &cut : clip.GetCutLines())
      VisitLinkedSequences(*cut, visit);
}

template<typename Track, typename Visitor>
void VisitTrackSequences(Track &leader, const Visitor &visit)
{
   for (const auto channel : leader.Channels())
      for (const auto &clip : channel->GetTrack().GetClips())
         VisitLinkedSequences(*clip, visit);
}

[[noreturn]] void ReplacementMismatch(const FilePath &path)
{
   throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
      XO("The replacement does not match the source audio's rate, channels or length: %s")
         .Format(path), XO("Locate Linked Audio")};
}

}

FilePaths GetLinkedAudioPaths(const AudacityProject &project)
{
   std::set<FilePath> paths;
   for (const auto *track : TrackList::Get(project).Any<const WaveTrack>())
      VisitTrackSequences(*track, [&](const Sequence &sequence, int) {
         for (const auto &entry : sequence.GetBlockArray()) {
            auto path = entry.sb->GetExternalAudioPath();
            if (!path.empty())
               paths.insert(std::move(path));
         }
      });
   FilePaths result;
   for (const auto &path : paths)
      result.Add(path);
   return result;
}

SampleBlockPtr SqliteSampleBlockFactory::RelinkBlock(const SampleBlock &block,
   WavReference replacement, LinkedWavReader &reader)
{
   const auto &old = static_cast<const SqliteSampleBlock &>(block).mWav;
   assert(old);
   const auto count = block.GetSampleCount();
   if (old->channel >= static_cast<unsigned>(reader.info.channels) ||
       old->start > reader.info.frames ||
       count > static_cast<unsigned long long>(reader.info.frames - old->start))
      ReplacementMismatch(replacement.path);
   replacement.start = old->start;
   replacement.channel = old->channel;
   std::vector<float> samples(count * reader.info.channels);
   if (!reader.Seek(old->start) || reader.Read(samples.data(), count) != static_cast<sf_count_t>(count))
      LinkedWavError(replacement.path);
   for (size_t index = 0; index < count; ++index)
      samples[index] = samples[index * reader.info.channels + old->channel];
   return CreateLinked(replacement, samples.data(), count);
}

bool RelinkAudioSources(AudacityProject &project,
   const std::vector<std::pair<FilePath, FilePath>> &replacements,
   const std::function<bool(double)> &progress)
{
   if (replacements.empty())
      return false;

   auto &tracks = TrackList::Get(project);
   auto &factory = static_cast<SqliteSampleBlockFactory &>(
      *WaveTrackFactory::Get(project).GetSampleBlockFactory());
   std::map<FilePath, size_t> sourceIndices;
   for (size_t index = 0; index < replacements.size(); ++index)
      sourceIndices.emplace(replacements[index].first, index);

   struct SequenceMatch {
      Sequence *sequence;
      int rate;
      ExternalAudioSource originalSource;
      BlockPtrArray blocks;
   };
   std::vector<std::vector<SequenceMatch>> matches(replacements.size());
   std::vector<std::pair<TrackId, TrackListHolder>> staged;
   for (auto *track : tracks.Any<WaveTrack>()) {
      bool affected = false;
      VisitTrackSequences(*track, [&](const Sequence &sequence, int) {
         for (const auto &entry : sequence.GetBlockArray())
            affected |= sourceIndices.count(entry.sb->GetExternalAudioPath()) != 0;
      });
      if (!affected)
         continue;

      auto copy = track->Duplicate();
      VisitTrackSequences(**copy->Any<WaveTrack>().begin(), [&](Sequence &sequence, int rate) {
         std::map<size_t, BlockPtrArray> matched;
         for (auto &entry : sequence.GetBlockArray()) {
            const auto found = sourceIndices.find(entry.sb->GetExternalAudioPath());
            if (found != sourceIndices.end())
               matched[found->second].push_back(&entry);
         }
         for (auto &[index, blocks] : matched)
            matches[index].push_back({&sequence, rate, sequence.GetImportedAudioSource(),
               std::move(blocks)});
      });
      staged.emplace_back(track->GetId(), std::move(copy));
   }
   if (staged.empty())
      return false;

   for (size_t index = 0; index < replacements.size(); ++index) {
      const auto &[oldPath, newPath] = replacements[index];
      const auto replacement = ReadLinkedFileIdentity(newPath);
      LinkedWavReader reader{replacement};
      if (!IsSupportedLinkedAudio(reader.info))
         ReplacementMismatch(replacement.path);

      const ExternalAudioSource newSource{replacement.path, replacement.bytes,
         replacement.modified, static_cast<long long>(reader.info.frames),
         reader.info.samplerate, reader.info.channels};
      size_t total{};
      for (const auto &match : matches[index]) {
         const auto &old = match.originalSource;
         const bool hasMetadata = old.path == oldPath && old.frames > 0 &&
            old.sampleRate > 0 && old.channels > 0;
         if ((hasMetadata && (old.frames != newSource.frames ||
                old.sampleRate != newSource.sampleRate || old.channels != newSource.channels)) ||
             (!hasMetadata && match.rate != newSource.sampleRate))
            ReplacementMismatch(replacement.path);
         total += match.blocks.size();
      }

      size_t completed{};
      std::map<SampleBlockID, SampleBlockPtr> relinked;
      for (const auto &match : matches[index]) {
         auto &sequence = *match.sequence;
         for (auto *entry : match.blocks) {
            auto &block = relinked[entry->sb->GetBlockID()];
            if (!block)
               block = factory.RelinkBlock(*entry->sb, replacement, reader);
            entry->sb = block;
            ++completed;
            if (!progress((index + static_cast<double>(completed) / total) / replacements.size()))
               return false;
         }
         if (match.originalSource.path == oldPath) {
            sequence.SetImportedAudioSource(newSource);
            sequence.SetImportedFileName(wxFileName(newSource.path).GetFullName());
         }
      }
      if (!SourceMatches(replacement))
         LinkedWavError(replacement.path);
   }

   // Replaced tracks need fresh waveform caches even though their clip lengths
   // and timeline positions stayed the same.
   for (const auto &[id, copy] : staged)
      if (!tracks.FindById(id))
         return false;
   for (auto &[id, copy] : staged) {
      auto *leader = *copy->Any<WaveTrack>().begin();
      for (const auto channel : leader->Channels())
         for (const auto &clip : channel->GetTrack().GetClips())
            clip->MarkChanged();
      tracks.ReplaceOne(*tracks.FindById(id), std::move(*copy));
   }
   return true;
}

auto SqliteSampleBlockFactory::GetActiveBlockIDs() -> SampleBlockIDs
{
   SampleBlockIDs result;
   for (auto end = mAllBlocks.end(), it = mAllBlocks.begin(); it != end;) {
      if (it->second.expired())
         // Tighten up the map
         it = mAllBlocks.erase(it);
      else {
         result.insert( it->first );
         ++it;
      }
   }
   return result;
}

SampleBlockPtr SqliteSampleBlockFactory::DoCreateSilent(
   size_t numsamples, sampleFormat )
{
   auto id = -static_cast< SampleBlockID >(numsamples);
   auto &result = sSilentBlocks[ id ];
   if ( !result ) {
      result = std::make_shared<SqliteSampleBlock>(nullptr);
      result->mBlockID = id;

      // Ignore the supplied sample format
      result->SetSizes(numsamples, floatSample);
      result->mValid = true;
   }

   return result;
}


SampleBlockPtr SqliteSampleBlockFactory::DoCreateFromXML(
   sampleFormat srcformat, const AttributesList &attrs )
{
   std::shared_ptr<SampleBlock> sb;

   int found = 0;

   // loop through attrs, which is a null-terminated list of attribute-value pairs
   for (auto pair : attrs)
   {
      auto attr = pair.first;
      auto value = pair.second;

      long long nValue;

      if (attr == "blockid" && value.TryGet(nValue))
      {
         if (nValue <= 0) {
            sb = DoCreateSilent( -nValue, floatSample );
         }
         else {
            // First see if this block id was previously loaded
            auto &wb = mAllBlocks[ nValue ];
            auto pb = wb.lock();
            if (pb)
               // Reuse the block
               sb = pb;
            else {
               // First sight of this id
               auto ssb =
                  std::make_shared<SqliteSampleBlock>(shared_from_this());
               wb = ssb;
               sb = ssb;
               ssb->mSampleFormat = srcformat;
               // This may throw database errors
               // It initializes the rest of the fields
               ssb->Load((SampleBlockID) nValue);
            }
         }
         found++;
      }
   }

  // Were all attributes found?
   if (found != 1)
   {
      return nullptr;
   }

   return sb;
}

BlockSampleView SqliteSampleBlock::GetFloatSampleView(bool mayThrow)
{
   assert(mSampleCount > 0);

   // Double-checked locking.
   // `weak_ptr::lock()` guarantees atomicity, which is important to make this
   // work without races.
   auto cache = mCache.lock();
   if (cache)
      return cache;
   std::lock_guard<std::mutex> lock(mCacheMutex);
   cache = mCache.lock();
   if (cache)
      return cache;

   const auto newCache =
      std::make_shared<std::vector<float>>(mSampleCount);
   try {
      const auto cachedSize = DoGetSamples(
         reinterpret_cast<samplePtr>(newCache->data()), floatSample, 0,
         mSampleCount);
      assert(cachedSize == mSampleCount);
   }
   catch (...)
   {
      if (mayThrow)
         std::rethrow_exception(std::current_exception());
      std::fill(newCache->begin(), newCache->end(), 0.f);
   }
   mCache = newCache;
   return newCache;
}

SqliteSampleBlock::SqliteSampleBlock(
   const std::shared_ptr<SqliteSampleBlockFactory> &pFactory)
:  mpFactory(pFactory)
{
   mSampleFormat = floatSample;
   mSampleBytes = 0;
   mSampleCount = 0;

   mSumMin = 0.0;
   mSumMax = 0.0;
   mSumRms = 0.0;
}

SqliteSampleBlock::~SqliteSampleBlock()
{
   DeletionCallback::Call(*this);

   if (IsSilent()) {
      // The block object was constructed but failed to Load() or Commit().
      // Or it's a silent block with no row in the database.
      // Just let the stack unwind.  Don't violate the assertion in
      // Delete(), which may do odd recursive things in debug builds when it
      // yields to the UI to put up a dialog, but then dispatches timer
      // events that try again to finish recording.
      return;
   }

   // See ProjectFileIO::Bypass() for a description of mIO.mBypass
   GuardedCall( [this]{
      if (!mLocked && !Conn()->ShouldBypass())
      {
         // In case Delete throws, don't let an exception escape a destructor,
         // but we can still enqueue the delayed handler so that an error message
         // is presented to the user.
         // The failure in this case may be a less harmful waste of space in the
         // database, which should not cause aborting of the attempted edit.
         Delete();
      }
   } );
}

DBConnection *SqliteSampleBlock::Conn() const
{
   if (!mpFactory)
      return nullptr;

   auto &pConnection = mpFactory->mppConnection->mpConnection;
   if (!pConnection) {
      throw SimpleMessageBoxException
      {
         ExceptionType::Internal,
         XO("Connection to project file is null"),
         XO("Warning"),
         "Error:_Disk_full_or_not_writable"
      };
   }
   return pConnection.get();
}

void SqliteSampleBlock::CloseLock() noexcept
{
   mLocked = true;
}

SampleBlockID SqliteSampleBlock::GetBlockID() const
{
   return mBlockID;
}

sampleFormat SqliteSampleBlock::GetSampleFormat() const
{
   return mSampleFormat;
}

size_t SqliteSampleBlock::GetSampleCount() const
{
   return mSampleCount;
}

size_t SqliteSampleBlock::DoGetSamples(samplePtr dest,
                                     sampleFormat destformat,
                                     size_t sampleoffset,
                                     size_t numsamples)
{
   if (IsSilent()) {
      auto size = SAMPLE_SIZE(destformat);
      memset(dest, 0, numsamples * size);
      return numsamples;
   }

   if (mWav)
      return mWavSource->Read(*mWav, mSampleCount, sampleoffset,
         numsamples, dest, destformat);

   // Prepare and cache statement...automatically finalized at DB close
   sqlite3_stmt *stmt = Conn()->Prepare(DBConnection::GetSamples,
      "SELECT samples FROM sampleblocks WHERE blockid = ?1;");

   return GetBlob(dest,
                  destformat,
                  stmt,
                  mSampleFormat,
                  sampleoffset * SAMPLE_SIZE(mSampleFormat),
                  numsamples * SAMPLE_SIZE(mSampleFormat)) / SAMPLE_SIZE(mSampleFormat);
}

void SqliteSampleBlock::SetSamples(constSamplePtr src,
                                   size_t numsamples,
                                   sampleFormat srcformat)
{
   auto sizes = SetSizes(numsamples, srcformat);
   mSamples.reinit(mSampleBytes);
   memcpy(mSamples.get(), src, mSampleBytes);

   const bool eligible = !mWav && wxIsMainThread() && mSampleBytes <= BlockPacking::maxBytes &&
      !ProjectFileIO::Get(mpFactory->mProject).IsTemporary() &&
      ProjectFileIO::Get(mpFactory->mProject).GetFileName().AfterLast('.').IsSameAs("olp", false);
   const bool pack = eligible && srcformat == floatSample &&
      gPrefs->ReadBool(previewWrite ? "/OLP/Preview" : "/OLP/Audio", false);
   std::future<BlockPacking::Bytes> pending;
   if (pack && previewWrite == 2 && mSampleBytes >= 65536) {
      try {
         pending = std::async(std::launch::async, BlockPacking::Encode,
            mSamples.get(), mSampleBytes);
      }
      catch (const std::system_error &) {} // Fall back to the owner thread.
   }
   CalcSummary(sizes);
   BlockPacking::Bytes pcm, fine;
   if (pack)
      pcm = pending.valid() ? pending.get() : BlockPacking::Encode(mSamples.get(), mSampleBytes);
   if (eligible && gPrefs->ReadBool("/OLP/Summaries", false))
      fine = BlockPacking::Encode(mSummary256.get(), sizes.first);
   if ((!pcm.empty() || !fine.empty()) &&
       !ProjectFileIO::Get(mpFactory->mProject).EnablePackedAudio()) {
      pcm.clear();
      fine.clear();
   }
   Commit(sizes, pcm, fine);
}

bool SqliteSampleBlock::GetSummary256(float *dest,
                                      size_t frameoffset,
                                      size_t numframes)
{
   return GetSummary(dest, frameoffset, numframes, DBConnection::GetSummary256,
      "SELECT summary256 FROM sampleblocks WHERE blockid = ?1;");
}

bool SqliteSampleBlock::GetSummary64k(float *dest,
                                      size_t frameoffset,
                                      size_t numframes)
{
   return GetSummary(dest, frameoffset, numframes, DBConnection::GetSummary64k,
      "SELECT summary64k FROM sampleblocks WHERE blockid = ?1;");
}

bool SqliteSampleBlock::GetSummary(float *dest,
                                   size_t frameoffset,
                                   size_t numframes,
                                   DBConnection::StatementID id,
                                   const char *sql)
{
   // Non-throwing, it returns true for success
   bool silent = IsSilent();
   if (!silent) {
      // Not a silent block
      try {
         // Prepare and cache statement...automatically finalized at DB close
         auto stmt = Conn()->Prepare(id, sql);
         // Note GetBlob returns a size_t, not a bool
         // REVIEW: An error in GetBlob() will throw an exception.
         bool empty{};
         GetBlob(dest,
                     floatSample,
                     stmt,
                     floatSample,
                     frameoffset * fields * SAMPLE_SIZE(floatSample),
                     numframes * fields * SAMPLE_SIZE(floatSample), &empty, id == DBConnection::GetSummary256);
         if (empty && mWav && id == DBConnection::GetSummary256)
            mWavSource->ReadFineSummary(*mWav, mSampleCount, frameoffset, numframes, dest);
         return true;
      }
      catch ( const AudacityException & ) {
      }
   }
   memset(dest, 0, 3 * numframes * sizeof( float ));
   // Return true for success only if we didn't catch
   return silent;
}

double SqliteSampleBlock::GetSumMin() const
{
   return mSumMin;
}

double SqliteSampleBlock::GetSumMax() const
{
   return mSumMax;
}

double SqliteSampleBlock::GetSumRms() const
{
   return mSumRms;
}

/// Retrieves the minimum, maximum, and maximum RMS of the
/// specified sample data in this block.
///
/// @param start The offset in this block where the region should begin
/// @param len   The number of samples to include in the region
MinMaxRMS SqliteSampleBlock::DoGetMinMaxRMS(size_t start, size_t len)
{
   if (IsSilent())
      return {};

   float min = FLT_MAX;
   float max = -FLT_MAX;
   float sumsq = 0;

   if (!mValid)
   {
      Load(mBlockID);
   }

   if (start < mSampleCount)
   {
      len = std::min(len, mSampleCount - start);

      // TODO: actually use summaries
      SampleBuffer blockData(len, floatSample);
      float *samples = (float *) blockData.ptr();

      size_t copied = DoGetSamples((samplePtr) samples, floatSample, start, len);
      for (size_t i = 0; i < copied; ++i, ++samples)
      {
         float sample = *samples;

         if (sample > max)
         {
            max = sample;
         }

         if (sample < min)
         {
            min = sample;
         }

         sumsq += (sample * sample);
      }
   }

   return { min, max, (float) sqrt(sumsq / len) };
}

/// Retrieves the minimum, maximum, and maximum RMS of this entire
/// block.  This is faster than the other GetMinMax function since
/// these values are already computed.
MinMaxRMS SqliteSampleBlock::DoGetMinMaxRMS() const
{
   return { (float) mSumMin, (float) mSumMax, (float) mSumRms };
}

size_t SqliteSampleBlock::GetSpaceUsage() const
{
   if (IsSilent())
      return 0;
   else
      return ProjectFileIO::GetDiskUsage(*Conn(), mBlockID);
}

size_t SqliteSampleBlock::GetBlob(void *dest,
                                  sampleFormat destformat,
                                  sqlite3_stmt *stmt,
                                  sampleFormat srcformat,
                                  size_t srcoffset,
                                  size_t srcbytes,
                                  bool *empty, bool fineSummary)
{
   auto db = DB();

   wxASSERT(!IsSilent());

   if (!mValid)
   {
      Load(mBlockID);
   }

   int rc;
   size_t minbytes = 0;

   // Bind statement parameters
   // Might return SQLITE_MISUSE which means it's our mistake that we violated
   // preconditions; should return SQL_OK which is 0
   if (sqlite3_bind_int64(stmt, 1, mBlockID))
   {
      ADD_EXCEPTION_CONTEXT(
         "sqlite3.rc", std::to_string(sqlite3_errcode(Conn()->DB())));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::GetBlob::bind");

      wxASSERT_MSG(false, wxT("Binding failed...bug!!!"));
   }

   // Execute the statement
   rc = sqlite3_step(stmt);
   if (rc != SQLITE_ROW)
   {
      ADD_EXCEPTION_CONTEXT("sqlite3.rc", std::to_string(rc));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::GetBlob::step");

      wxLogDebug(wxT("SqliteSampleBlock::GetBlob - SQLITE error %s"), sqlite3_errmsg(db));

      // Clear statement bindings and rewind statement
      sqlite3_clear_bindings(stmt);
      sqlite3_reset(stmt);

      // Just showing the user a simple message, not the library error too
      // which isn't internationalized
      // Actually this can lead to 'Could not read from file' error message
      // but it can also lead to no error message at all and a flat line,
      // depending on where GetBlob is called from.
      // The latter can happen when repainting the screen.
      // That possibly happens on a very slow machine.  Possibly that's the
      // right trade off when a machine can't keep up?
      // ANSWER-ME: Do we always report an error when we should here?
      Conn()->ThrowException( false );
   }

   // Retrieve returned data
   samplePtr src = (samplePtr) sqlite3_column_blob(stmt, 0);
   size_t blobbytes = (size_t) sqlite3_column_bytes(stmt, 0);
   // Only the fine summary has a packed representation.
   const bool fine = fineSummary && mFinePacked;
   if (fine || (!empty && mPacked)) {
      const auto expected = fine ? ((mSampleCount + 65535) / 65536) * 256 * bytesPerFrame
                                 : mSampleBytes;
      const char *decoded{};
      try {
         decoded = BlockPacking::Decode(mPageKey, fine, src, blobbytes, expected);
      }
      catch (...) {
         sqlite3_clear_bindings(stmt);
         sqlite3_reset(stmt);
         throw;
      }
      if (!decoded) {
         sqlite3_clear_bindings(stmt);
         sqlite3_reset(stmt);
         throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
            XO("A compressed project block failed validation."), XO("Project Storage")};
      }
      src = const_cast<char *>(decoded);
      blobbytes = expected;
   }
   if (empty)
      *empty = blobbytes == 0;

   srcoffset = std::min(srcoffset, blobbytes);
   minbytes = std::min(srcbytes, blobbytes - srcoffset);

   if (srcoffset != 0)
   {
      srcoffset += 0;
   }

   /*
    Will dithering happen in CopySamples?  Answering this as of 3.0.3 by
    examining all uses.

    As this function is called from GetSummary, no, because destination format
    is float.

    There is only one other call to this function, in DoGetSamples.  At one
    call to that function, in DoGetMinMaxRMS, again format is float always.

    There is only one other call to DoGetSamples, in SampleBlock::GetSamples().
    In one call to that function, in WaveformView.cpp, again format is float.

    That leaves two calls in Sequence.cpp.  One of those can be proved to be
    used only in copy and paste operations, always supplying the same sample
    format as the samples were stored in, therefore no dither.

    That leaves uses of Sequence::Read().  There are uses of Read() in internal
    operations also easily shown to use only the saved format, and
    GetWaveDisplay() always reads as float.

    The remaining use of Sequence::Read() is in Sequence::Get().  That is used
    by WaveClip::Resample(), always fetching float.  It is also used in
    WaveClip::GetSamples().

    There is only one use of that function not always fetching float, in
    WaveTrack::Get().

    It can be shown that the only paths to WaveTrack::Get() not specifying
    floatSample are in Benchmark, which is only a diagnostic test, and there
    the sample format is the same as what the track was constructed with.

    Therefore, no dithering even there!
    */
   wxASSERT(destformat == floatSample || destformat == srcformat);

   if (minbytes)
      CopySamples(src + srcoffset,
                  srcformat,
                  (samplePtr) dest,
                  destformat,
                  minbytes / SAMPLE_SIZE(srcformat));

   dest = ((samplePtr) dest) + minbytes;

   if (srcbytes - minbytes)
   {
      memset(dest, 0, srcbytes - minbytes);
   }

   // Clear statement bindings and rewind statement
   sqlite3_clear_bindings(stmt);
   sqlite3_reset(stmt);

   return srcbytes;
}

void SqliteSampleBlock::Load(SampleBlockID sbid)
{
   auto db = DB();
   int rc;

   wxASSERT(sbid > 0);

   mValid = false;
   mSampleCount = 0;
   mSampleBytes = 0;
   mSumMin = FLT_MAX;
   mSumMax = -FLT_MAX;
   mSumMin = 0.0;

   // Prepare and cache statement...automatically finalized at DB close
   sqlite3_stmt *stmt = Conn()->Prepare(DBConnection::LoadSampleBlock,
      "SELECT sampleformat, summin, summax, sumrms,"
      "       length(samples), CASE WHEN typeof(samples) = 'text' THEN samples END"
      "  FROM sampleblocks WHERE blockid = ?1;");

   // Bind statement parameters
   // Might return SQLITE_MISUSE which means it's our mistake that we violated
   // preconditions; should return SQL_OK which is 0
   if (sqlite3_bind_int64(stmt, 1, sbid))
   {

      ADD_EXCEPTION_CONTEXT("sqlite3.rc", std::to_string(sqlite3_errcode(Conn()->DB())));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::Load::bind");

      wxASSERT_MSG(false, wxT("Binding failed...bug!!!"));
   }

   // Execute the statement
   rc = sqlite3_step(stmt);
   if (rc != SQLITE_ROW)
   {

      ADD_EXCEPTION_CONTEXT("sqlite3.rc", std::to_string(rc));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::Load::step");


      wxLogDebug(wxT("SqliteSampleBlock::Load - SQLITE error %s"), sqlite3_errmsg(db));

      // Clear statement bindings and rewind statement
      sqlite3_clear_bindings(stmt);
      sqlite3_reset(stmt);

      // Just showing the user a simple message, not the library error too
      // which isn't internationalized
      Conn()->ThrowException( false );
   }

   // Retrieve returned data
   mBlockID = sbid;
   // SQLite INTEGER preserves the logical byte count in the high word.
   // No codec detection by inspecting arbitrary audio bytes.
   const auto format = sqlite3_column_int64(stmt, 0);
   const auto logical = format >> 32;
   mPacked = (format & 0x10000000) != 0;
   mFinePacked = (format & 0x20000000) != 0;
   mSampleFormat = static_cast<sampleFormat>(format & 0xffffff);
   mSumMin = sqlite3_column_double(stmt, 1);
   mSumMax = sqlite3_column_double(stmt, 2);
   mSumRms = sqlite3_column_double(stmt, 3);
   mSampleBytes = sqlite3_column_int(stmt, 4);
   const auto text = sqlite3_column_text(stmt, 5);
   const bool linked = text != nullptr;
   const std::string reference = text
      ? std::string{reinterpret_cast<const char *>(text),
                    static_cast<size_t>(sqlite3_column_bytes(stmt, 5))}
      : std::string{};

   sqlite3_clear_bindings(stmt);
   sqlite3_reset(stmt);

   if (!Sequence::IsValidSampleFormat(static_cast<int>(mSampleFormat)) ||
       (format & 0xcf000000LL))
      throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
         XO("Invalid project sample format."), XO("Project Storage")};
   if (mPacked || mFinePacked || logical) {
      if (linked || logical <= 0 || logical > static_cast<sqlite3_int64>(BlockPacking::maxBytes) ||
          (!mPacked && !mFinePacked) ||
          (mPacked && mSampleFormat != floatSample) ||
          (!mPacked && static_cast<size_t>(logical) != mSampleBytes) ||
          logical % SAMPLE_SIZE(mSampleFormat))
         throw SimpleMessageBoxException{ExceptionType::BadEnvironment,
            XO("Invalid compressed block metadata."), XO("Project Storage")};
      mSampleBytes = logical;
   }
   if (linked) {
      std::istringstream fields{reference};
      fields.imbue(std::locale::classic());
      WavReference ref;
      long long count{};
      char separator{};
      if (!(fields >> ref.bytes >> ref.modified >> ref.start >> ref.channel >> count)
          || !fields.get(separator) || separator != '\n'
          || ref.bytes <= 0 || ref.start < 0 || ref.channel > 1
          || count <= 0 || count > (1 << 22) || mSampleFormat != floatSample)
         THROW_INCONSISTENCY_EXCEPTION;
      const std::string path{std::istreambuf_iterator<char>{fields},
         std::istreambuf_iterator<char>{}};
      ref.path = wxString::FromUTF8(path.data(), path.size());
      if (ref.path.StartsWith(wxT("@relative:"))) {
         const auto newline = ref.path.Find(wxT('\n'));
         if (newline == wxNOT_FOUND)
            THROW_INCONSISTENCY_EXCEPTION;
         const auto fallback = ref.path.Mid(newline + 1);
         if (!wxFileName{fallback}.IsAbsolute())
            THROW_INCONSISTENCY_EXCEPTION;
         wxFileName local{ref.path.Mid(10, newline - 10)};
         const auto directory = wxFileName{
            ProjectFileIO::Get(mpFactory->mProject).GetFileName()}.GetPath();
         ref.path = fallback;
         if (!directory.empty() && !local.IsAbsolute() &&
             local.MakeAbsolute(directory) &&
             !PortableLinkedPath(local.GetFullPath(),
                ProjectFileIO::Get(mpFactory->mProject).GetFileName()).empty()) {
            auto candidate = ref;
            candidate.path = local.GetFullPath();
            if (SourceMatches(candidate))
               ref.path = std::move(candidate.path);
         }
      }
      if (!wxFileName{ref.path}.IsAbsolute())
         THROW_INCONSISTENCY_EXCEPTION;

      // A project and its original media may have been moved together.
      // Keep an existing source authoritative and only accept the nearby
      // file when it matches the same identity as the stored source.
      const wxFileName original{ref.path};
      if (!original.FileExists()) {
         const auto directory = wxFileName{
            ProjectFileIO::Get(mpFactory->mProject).GetFileName()}.GetPath();
         if (!directory.empty()) {
            auto candidate = ref;
            candidate.path = wxFileName{directory, original.GetFullName()}.GetFullPath();
            if (SourceMatches(candidate))
               ref.path = std::move(candidate.path);
         }
      }
      mWavSource = mpFactory->GetWavSource(ref);
      mWav = std::move(ref);
      mSampleBytes = count * SAMPLE_SIZE(mSampleFormat);
   }
   mSampleCount = mSampleBytes / SAMPLE_SIZE(mSampleFormat);
   mValid = true;
}

void SqliteSampleBlock::Commit(Sizes sizes, const BlockPacking::Bytes &pcm,
   const BlockPacking::Bytes &fine)
{
   mPacked = !pcm.empty();
   mFinePacked = !fine.empty();
   sqlite3_int64 format = static_cast<int>(mSampleFormat);
   if (mPacked || mFinePacked)
      format |= (static_cast<sqlite3_int64>(mSampleBytes) << 32) |
         (mPacked ? 0x10000000 : 0) | (mFinePacked ? 0x20000000 : 0);
   const auto mSummary256Bytes = sizes.first;
   const auto mSummary64kBytes = sizes.second;

   auto db = DB();
   int rc;

   // Prepare and cache statement...automatically finalized at DB close
   sqlite3_stmt *stmt = Conn()->Prepare(DBConnection::InsertSampleBlock,
      "INSERT INTO sampleblocks (sampleformat, summin, summax, sumrms,"
      "                          summary256, summary64k, samples)"
      "                         VALUES(?1,?2,?3,?4,?5,?6,?7);");

   // Keep descriptors in the existing samples column so block copying,
   // pruning and compaction carry them along with their waveform summaries.
   int samplesResult;
   if (mWav) {
      const auto &ref = *mWav;
      const auto &projectFile = ProjectFileIO::Get(mpFactory->mProject);
      const auto relative = projectFile.IsTemporary() ? FilePath{} :
         PortableLinkedPath(ref.path, projectFile.GetFileName());
      const auto path = relative.empty() ? ref.path :
         wxT("@relative:") + relative + wxT("\n") + ref.path;
      const wxString descriptor = wxString::Format("%lld %lld %lld %u %llu\n",
         ref.bytes, ref.modified, ref.start, ref.channel,
         static_cast<unsigned long long>(mSampleCount)) + path;
      const auto description = descriptor.utf8_str();
      samplesResult = sqlite3_bind_text(stmt, 7, description.data(),
         description.length(), SQLITE_TRANSIENT);
   }
   else if (mPacked)
      samplesResult = sqlite3_bind_blob(stmt, 7, pcm.data(), pcm.size(), SQLITE_STATIC);
   else
      samplesResult = sqlite3_bind_blob(stmt, 7, mSamples.get(), mSampleBytes, SQLITE_STATIC);

   const auto fineResult = mWav ? sqlite3_bind_zeroblob(stmt, 5, 0)
      : mFinePacked ? sqlite3_bind_blob(stmt, 5, fine.data(), fine.size(), SQLITE_STATIC)
      : sqlite3_bind_blob(stmt, 5, mSummary256.get(), mSummary256Bytes, SQLITE_STATIC);
   if (sqlite3_bind_int64(stmt, 1, format) ||
       sqlite3_bind_double(stmt, 2, mSumMin) ||
       sqlite3_bind_double(stmt, 3, mSumMax) ||
       sqlite3_bind_double(stmt, 4, mSumRms) ||
       fineResult != SQLITE_OK ||
       sqlite3_bind_blob(stmt, 6, mSummary64k.get(), mSummary64kBytes, SQLITE_STATIC) ||
       samplesResult != SQLITE_OK)
   {
      sqlite3_clear_bindings(stmt);
      sqlite3_reset(stmt);
      Conn()->ThrowException(true);
   }

   // Execute the statement
   rc = sqlite3_step(stmt);
   if (rc != SQLITE_DONE)
   {
      ADD_EXCEPTION_CONTEXT("sqlite3.rc", std::to_string(rc));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::Commit::step");

      wxLogDebug(wxT("SqliteSampleBlock::Commit - SQLITE error %s"), sqlite3_errmsg(db));

      // Clear statement bindings and rewind statement
      sqlite3_clear_bindings(stmt);
      sqlite3_reset(stmt);

      // Just showing the user a simple message, not the library error too
      // which isn't internationalized
      Conn()->ThrowException( true );
   }

   // Retrieve returned data
   mBlockID = sqlite3_last_insert_rowid(db);

   // Reset local arrays
   mSamples.reset();
   mSummary256.reset();
   mSummary64k.reset();
   {
      std::lock_guard<std::mutex> lock(mCacheMutex);
      mCache.reset();
   }

   // Clear statement bindings and rewind statement
   sqlite3_clear_bindings(stmt);
   sqlite3_reset(stmt);

   mValid = true;
}

void SqliteSampleBlock::Delete()
{
   auto db = DB();
   int rc;

   wxASSERT(!IsSilent());

   // Prepare and cache statement...automatically finalized at DB close
   sqlite3_stmt *stmt = Conn()->Prepare(DBConnection::DeleteSampleBlock,
      "DELETE FROM sampleblocks WHERE blockid = ?1;");

   // Bind statement parameters
   // Might return SQLITE_MISUSE which means it's our mistake that we violated
   // preconditions; should return SQL_OK which is 0
   if (sqlite3_bind_int64(stmt, 1, mBlockID))
   {
      ADD_EXCEPTION_CONTEXT(
         "sqlite3.rc", std::to_string(sqlite3_errcode(Conn()->DB())));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::Delete::bind");

      wxASSERT_MSG(false, wxT("Binding failed...bug!!!"));
   }

   // Execute the statement
   rc = sqlite3_step(stmt);
   if (rc != SQLITE_DONE)
   {
      ADD_EXCEPTION_CONTEXT("sqlite3.rc", std::to_string(rc));
      ADD_EXCEPTION_CONTEXT("sqlite3.context", "SqliteSampleBlock::Delete::step");

      wxLogDebug(wxT("SqliteSampleBlock::Load - SQLITE error %s"), sqlite3_errmsg(db));

      // Clear statement bindings and rewind statement
      sqlite3_clear_bindings(stmt);
      sqlite3_reset(stmt);

      // Just showing the user a simple message, not the library error too
      // which isn't internationalized
      Conn()->ThrowException( true );
   }

   // Clear statement bindings and rewind statement
   sqlite3_clear_bindings(stmt);
   sqlite3_reset(stmt);
}

void SqliteSampleBlock::SaveXML(XMLWriter &xmlFile)
{
   xmlFile.WriteAttr(wxT("blockid"), mBlockID);
}

auto SqliteSampleBlock::SetSizes(
   size_t numsamples, sampleFormat srcformat ) -> Sizes
{
   mSampleFormat = srcformat;
   mSampleCount = numsamples;
   mSampleBytes = mSampleCount * SAMPLE_SIZE(mSampleFormat);

   int frames64k = (mSampleCount + 65535) / 65536;
   int frames256 = frames64k * 256;
   return { frames256 * bytesPerFrame, frames64k * bytesPerFrame };
}

/// Calculates summary block data describing this sample data.
///
/// This method also has the side effect of setting the mSumMin,
/// mSumMax, and mSumRms members of this class.
///
void SqliteSampleBlock::CalcSummary(Sizes sizes)
{
   const auto mSummary256Bytes = sizes.first;
   const auto mSummary64kBytes = sizes.second;

   Floats samplebuffer;
   float *samples;

   if (mSampleFormat == floatSample)
   {
      samples = (float *) mSamples.get();
   }
   else
   {
      samplebuffer.reinit((unsigned) mSampleCount);
      SamplesToFloats(mSamples.get(), mSampleFormat,
         samplebuffer.get(), mSampleCount);
      samples = samplebuffer.get();
   }

   mSummary256.reinit(mSummary256Bytes);
   mSummary64k.reinit(mSummary64kBytes);

   float *summary256 = (float *) mSummary256.get();
   float *summary64k = (float *) mSummary64k.get();

   float min;
   float max;
   float sumsq;
   double totalSquares = 0.0;
   double fraction = 0.0;

   // Recalc 256 summaries
   int sumLen = (mSampleCount + 255) / 256;
   int summaries = 256;

   for (int i = 0; i < sumLen; ++i)
   {
      min = samples[i * 256];
      max = samples[i * 256];
      sumsq = min * min;

      int jcount = 256;
      if (jcount > mSampleCount - i * 256)
      {
         jcount = mSampleCount - i * 256;
         fraction = 1.0 - (jcount / 256.0);
      }

      for (int j = 1; j < jcount; ++j)
      {
         float f1 = samples[i * 256 + j];
         sumsq += f1 * f1;

         if (f1 < min)
         {
            min = f1;
         }
         else if (f1 > max)
         {
            max = f1;
         }
      }

      totalSquares += sumsq;

      summary256[i * fields] = min;
      summary256[i * fields + 1] = max;
      // The rms is correct, but this may be for less than 256 samples in last loop.
      summary256[i * fields + 2] = (float) sqrt(sumsq / jcount);
   }

   for (int i = sumLen, frames256 = mSummary256Bytes / bytesPerFrame;
        i < frames256; ++i)
   {
      // filling in the remaining bits with non-harming/contributing values
      // rms values are not "non-harming", so keep count of them:
      summaries--;
      summary256[i * fields] = FLT_MAX;        // min
      summary256[i * fields + 1] = -FLT_MAX;   // max
      summary256[i * fields + 2] = 0.0f;       // rms
   }

   // Calculate now while we can do it accurately
   mSumRms = sqrt(totalSquares / mSampleCount);

   // Recalc 64K summaries
   sumLen = (mSampleCount + 65535) / 65536;

   for (int i = 0; i < sumLen; ++i)
   {
      min = summary256[3 * i * 256];
      max = summary256[3 * i * 256 + 1];
      sumsq = summary256[3 * i * 256 + 2];
      sumsq *= sumsq;

      for (int j = 1; j < 256; ++j)
      {
         // we can overflow the useful summary256 values here, but have put
         // non-harmful values in them
         if (summary256[3 * (i * 256 + j)] < min)
         {
            min = summary256[3 * (i * 256 + j)];
         }

         if (summary256[3 * (i * 256 + j) + 1] > max)
         {
            max = summary256[3 * (i * 256 + j) + 1];
         }

         float r1 = summary256[3 * (i * 256 + j) + 2];
         sumsq += r1 * r1;
      }

      double denom = (i < sumLen - 1) ? 256.0 : summaries - fraction;
      float rms = (float) sqrt(sumsq / denom);

      summary64k[i * fields] = min;
      summary64k[i * fields + 1] = max;
      summary64k[i * fields + 2] = rms;
   }

   for (int i = sumLen, frames64k = mSummary64kBytes / bytesPerFrame;
        i < frames64k; ++i)
   {
      wxASSERT_MSG(false, wxT("Out of data for mSummaryInfo"));   // Do we ever get here?

      summary64k[i * fields] = 0.0f;     // probably should be FLT_MAX, need a test case
      summary64k[i * fields + 1] = 0.0f; // probably should be -FLT_MAX, need a test case
      summary64k[i * fields + 2] = 0.0f; // just padding
   }

   // Recalc block-level summary (mRMS already calculated)
   min = summary64k[0];
   max = summary64k[1];

   for (int i = 1; i < sumLen; ++i)
   {
      if (summary64k[i * fields] < min)
      {
         min = summary64k[i * fields];
      }

      if (summary64k[i * fields + 1] > max)
      {
         max = summary64k[i * fields + 1];
      }
   }

   mSumMin = min;
   mSumMax = max;
}

//! Just to find a denominator for a progress indicator.
/*! This estimate procedure should in fact be exact */
static size_t EstimateRemovedBlocks(
   AudacityProject &project, size_t begin, size_t end)
{
   auto &manager = UndoManager::Get(project);

   // Collect ids that survive
   SampleBlockIDSet wontDelete;
   auto f = [&](const UndoStackElem &elem) {
      if (auto pTracks = TrackList::FindUndoTracks(elem))
         InspectBlocks(*pTracks, {}, &wontDelete);
   };
   manager.VisitStates(f, 0, begin);
   manager.VisitStates(f, end, manager.GetNumStates());
   if (const auto saved = manager.GetSavedState(); saved >= 0)
      manager.VisitStates(f, saved, saved + 1);
   InspectBlocks(TrackList::Get(project), {}, &wontDelete);

   // Collect ids that won't survive (and are not negative pseudo ids)
   SampleBlockIDSet seen, mayDelete;
   manager.VisitStates([&](const UndoStackElem &elem) {
      if (auto pTracks = TrackList::FindUndoTracks(elem)) {
         InspectBlocks(*pTracks,
            [&](const SampleBlock &block){
               auto id = block.GetBlockID();
               if (id > 0 && !wontDelete.count(id))
                  mayDelete.insert(id);
            },
            &seen
         );
      }
   }, begin, end);
   return mayDelete.size();
}

void SqliteSampleBlockFactory::OnBeginPurge(size_t begin, size_t end)
{
   // Install a callback function that updates a progress indicator
   using namespace BasicUI;

   //Avoid showing dialog to the user if purge operation
   //does not take much time, as it will resign focus from main window
   //but dialog itself may not be presented to the user at all.
   //On MacOS 13 (bug #3975) focus isn't restored in that case.
   constexpr auto ProgressDialogShowDelay = std::chrono::milliseconds (200);
   const auto nToDelete = EstimateRemovedBlocks(mProject, begin, end);
   if(nToDelete == 0)
       return;
   auto purgeStartTime = std::chrono::system_clock::now();
   std::shared_ptr<BasicUI::ProgressDialog> progressDialog;
   mScope.emplace([=, nDeleted = 0](auto&) mutable {
      ++nDeleted;
      if(!progressDialog)
      {
         auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now() - purgeStartTime);
         if(elapsed >= ProgressDialogShowDelay)
            progressDialog = MakeProgress(XO("Progress"), XO("Discarding undo/redo history"), 0);
      }
      else
         progressDialog->Poll(nDeleted, nToDelete);
   });
}

void SqliteSampleBlockFactory::OnEndPurge()
{
   mScope.reset();
}

// Inject our database implementation at startup
static SampleBlockFactory::Factory::Scope scope{ []( AudacityProject &project )
{
   return std::make_shared<SqliteSampleBlockFactory>( project );
} };
