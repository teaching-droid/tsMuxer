// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef SINGLE_FILE_MUXER_H_
#define SINGLE_FILE_MUXER_H_

#include <types/types.h>
#include <deque>
#include <memory>
#include <set>
#include "bitmapSubtitles.h"
#include "pgsForcedFilter.h"

#include <map>
#include <string>
#include <vector>

#include "abstractMuxer.h"
#include "avPacket.h"

class SingleFileMuxer final : public AbstractMuxer
{
   public:
    SingleFileMuxer(MuxerManager* owner);
    ~SingleFileMuxer() override;
    bool muxPacket(MediaPacket& avPacket) override;
    void intAddStream(const std::string& streamName, const std::string& codecName, int streamIndex,
                      const std::map<std::string, std::string>& params, AbstractStreamReader* codecReader) override;
    bool doFlush() override;
    bool close() override;
    void openDstFile() override;

    // The demux of a --cut-start: the time of the first picture written, or of the cut where no picture is (atPicture
    // false). The name of a sound file says where its sound starts against it.
    void setCutStart(const int64_t time, const bool atPicture)
    {
        m_cut = atPicture ? Cut::AtPicture : Cut::AtTime;
        m_cutStart = time;
    }

   protected:
    void parseMuxOpt(const std::string& opts) override;

   private:
    static constexpr int ADD_DATA_SIZE = 2048;
    struct StreamInfo
    {
        File m_file;
        std::string m_fileName;
        int64_t m_dts;
        int64_t m_pts;
        uint8_t* m_buffer;
        int m_part;
        int m_bufLen;
        uint64_t m_totalWrited;
        AbstractStreamReader* m_codecReader;
        // Which packets of its track this file takes. A disc TrueHD track is an AC-3 core
        // interleaved with the lossless part, so one track can be written out as up to three
        // files: the pair as they stand, the lossless part alone, and the core alone.
        enum class Part
        {
            Everything,    // the disc form, .ac3+thd
            LosslessOnly,  // drop-ac3-core, .thd
            CoreOnly       // the core on its own, .ac3
        };
        Part m_part_of = Part::Everything;
        bool m_sound = false;
        bool m_begun = false;     // a packet was written,
        int64_t m_firstTime = 0;  // and the time of the first one
        [[nodiscard]] bool takes(const bool isCorePacket) const
        {
            return m_part_of == Part::Everything || (m_part_of == Part::CoreOnly) == isCorePacket;
        }
        StreamInfo(const int blockSize)
        {
            m_buffer = new uint8_t[blockSize + MAX_AV_PACKET_SIZE +
                                   ADD_DATA_SIZE];  // reserv extra ADD_DATA_SIZE bytes for stream additional data
            m_bufLen = 0;
            m_dts = -1;
            m_pts = -1;
            m_codecReader = nullptr;
            m_totalWrited = 0;
            m_part = 1;
        }
        ~StreamInfo() { delete[] m_buffer; }
    };
    int m_lastIndex;
    enum class Cut
    {
        None,
        AtTime,
        AtPicture
    };
    Cut m_cut = Cut::None;  // setCutStart
    int64_t m_cutStart = 0;
    // ** THE FORCED PICTURES OF A PGS TRACK AS A FILE OF THEIR OWN ** (pgsForcedFilter.h): <name>.forced.sup beside
    // <name>.sup, for a track that has forced pictures and others. The file is made when its first picture is
    // written, so a track without forced pictures, or of forced pictures alone, leaves none.
    struct ForcedPgs
    {
        PgsForcedTrack track;
        File file;
        std::string fileName;
        bool open = false;
        bool failed = false;
    };
    std::map<int, ForcedPgs> m_forcedPgs;        // by stream index
    std::map<int, std::string> m_pgsLanguage;    // the language of each PGS track of the demux
    std::set<std::string> m_forcedPgsLanguages;  // the languages that have a track marked forced already
    void writeForcedPgs(int streamIndex, std::deque<PgsForcedFilter::Segment>& segments);
    // ** THE FORCED PICTURES OF A DVD SUBTITLE TRACK AS A FILE PAIR OF THEIR OWN ** (VobSubForcedTrack in
    // bitmapSubtitles.h): <name>.forced.sub and .idx beside <name>.sub and .idx, for a track that has forced pictures
    // and others. The pair is made when its first unit is written. `packer` makes the packs and the index of the pair
    // as the reader of the track does for the whole track.
    struct ForcedVobSub
    {
        VobSubForcedTrack track;
        std::unique_ptr<AbstractStreamReader> packer;
        File file;
        std::string fileName;  // of the .sub file
        bool open = false;
        bool failed = false;
    };
    std::map<int, ForcedVobSub> m_forcedVobSub;  // by stream index
    void writeForcedVobSub(int streamIndex, const MediaPacket& avPacket);
    std::map<std::string, int> m_trackNameTmp;
    std::vector<std::string> m_partNames;  // the finished parts of split .wav files
    // Whether a file of this job has that name already, in any folder: those of `except` do not count
    [[nodiscard]] bool nameTaken(const std::string& name, const StreamInfo* except = nullptr) const;
    // The name a file of the demux has in the end, where the files are written into a temporary folder first
    [[nodiscard]] std::string finalName(const std::string& name) const;
    // The next part of a split .wav file: the number goes up past the names of other tracks and of the sources
    std::string nextPartName(StreamInfo* streamInfo);
    // std::map<int, std::string> m_fileNames;
    // std::map<int, File> m_file;
    // One track can write more than one file, so each index owns a list. Nearly every track has
    // exactly one entry in its list and behaves as it always did.
    std::map<int, std::vector<StreamInfo*>> m_streamInfo;
    void writeOutBuffer(StreamInfo* streamInfo);
    bool muxPacketTo(StreamInfo* streamInfo, MediaPacket& avPacket);
};

class SingleFileMuxerFactory final : public AbstractMuxerFactory
{
   public:
    [[nodiscard]] std::unique_ptr<AbstractMuxer> newInstance(MuxerManager* owner) const override
    {
        return std::make_unique<SingleFileMuxer>(owner);
    }
};

#endif
