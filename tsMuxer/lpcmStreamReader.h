// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef LPCM_STREAM_READER_H_
#define LPCM_STREAM_READER_H_

#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "abstractDemuxer.h"
#include "avPacket.h"
#include "simplePacketizerReader.h"

class LPCMStreamReader final : public SimplePacketizerReader
{
    friend class MatroskaMuxer;

   public:
    enum class LPCMHeaderType
    {
        htNone,
        htM2TS,
        htWAVE,
        htWAVE64
    };

    LPCMStreamReader() : m_useNewStyleAudioPES(false), m_tmpFrameBuffer()
    {
        m_bitsPerSample = m_freq = m_channels = 0;
        m_lfeExists = false;
        m_headerType = LPCMHeaderType::htNone;
        m_testMode = false;
        m_firstFrame = true;
        m_demuxMode = false;
        // m_waveHeaderParsed = false;
        m_curChunkLen = 0;
        m_channels = 0;
        m_frameRest = 0;
        m_needPCMHdr = true;
        m_openSizeWaveFormat = false;  // WAVE data size unknown and zero
        m_lastChannelRemapPos = nullptr;
        m_demuxToW64 = false;
    }
    // Write the demuxed audio as Sony Wave64 instead of RIFF WAVE. A RIFF header states its sizes
    // in 32 bits, so it cannot describe a file past 4 GiB and a long LPCM track has to be written
    // as two. Wave64 is the same audio with 16 byte chunk ids and 64 bit sizes, and tsMuxeR has
    // always been able to READ it.
    void setDemuxToW64(const bool value) { m_demuxToW64 = value; }
    [[nodiscard]] bool isDemuxToW64() const { return m_demuxToW64; }
    void setNewStyleAudioPES(const bool value) { m_useNewStyleAudioPES = value; }
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    int getFreq() override { return m_freq; }
    // what a disc's clip information and descriptor give; a demux and a Matroska output keep the WAV's own count
    uint8_t getChannels() override { return m_demuxMode ? m_channels : static_cast<uint8_t>(bdChannels()); }
    void applyDiscoveryData(const StreamDiscoveryData& data) override;
    void fillDiscoveryData(StreamDiscoveryData& data) override;
    // void setDemuxMode(bool value) {m_demuxMode = value;}
    void setFirstFrame(const bool value) { m_firstFrame = value; }
    bool beforeFileCloseEvent(File& file) override;
    void setHeadersType(LPCMHeaderType value);
    // Why a disc or a TS cannot take the speaker layout of the WAV (planBdLayout), a sentence without the advice that
    // follows it, which names the output; empty when it can. A demux and a Matroska output keep the WAV's own channels
    // and take it.
    [[nodiscard]] const std::string& discLayoutRefusal() const { return m_bdRefusal; }
    // Why a disc or a TS cannot carry this track at its sample rate, empty where they can (48, 96 and 192 kHz)
    [[nodiscard]] const std::string& discRateRefusal() const { return m_rateRefusal; }
    // The output a disc or TS mux writes, as the refusal names it: "a Blu-ray disc", "an AVCHD disc", "a transport
    // stream"
    void setDiscOutputName(const std::string& name) { m_bdOutput = name; }

   protected:
    int getHeaderLen() override { return 4; }
    int decodeFrame(uint8_t* buff, uint8_t* end, int& skipBytes, int& skipBeforeBytes) override;
    uint8_t* findFrame(uint8_t* buff, uint8_t* end) override;
    double getFrameDuration() override;
    const CodecInfo& getCodecInfo() override;
    const std::string getStreamInfo() override;
    void writePESExtension(PESPacket* pesPacket, const MediaPacket& avPacket) override;
    void setTestMode(const bool value) override
    {
        m_testMode = value;
        m_testBeforeKnown = false;
    }
    void resetDecodeState() override { m_testBeforeKnown = false; }
    [[nodiscard]] bool declaredByContainer() const override;
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;
    int readPacket(MediaPacket& avPacket) override;
    // the frames as the source holds them (readPacket hands them on as they are, or as 5 ms frames for a disc)
    int readSourcePacket(MediaPacket& avPacket);
    int flushSourcePacket(MediaPacket& avPacket);
    // LPCM times its blocks by samples (readPacket): the gap, as before
    void addTimeJump(const int64_t atByte, int64_t, const int64_t atNs, const int64_t gapNs) override
    {
        if (gapNs >= 0)  // a PES mark is no gap
            addTimeGap(atNs, gapNs);
        else if (gapNs == AbstractDemuxer::HOLE_MARK)
            m_holes.emplace_back(atByte, atNs);
    }
    int flushPacket(MediaPacket& avPacket) override;
    void onSplitEvent() override { m_firstFrame = true; }
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    void afterWait() override { m_waitEnded = true; }
    // The samples as a demux and a Matroska output keep them: their size in bits, and whether they are floating point
    [[nodiscard]] int keptBits() const
    {
        return m_srcBits ? m_srcBits : (m_bitsPerSample == 20 ? 24 : m_bitsPerSample);
    }
    [[nodiscard]] bool keptFloat() const { return m_srcFloat; }

   private:
    // A frame of a disc's LPCM (the 4 byte header and its samples) that data lost from the track has damaged, and what
    // follows it up to the next whole frame, are left out (readPacket): 0 where m_curPos is at a frame to read,
    // NEED_MORE_DATA where more data is needed to tell
    int skipDamagedFrames();
    uint8_t m_lastHeader[4]{};  // the header of the last frame read
    bool m_lastHeaderKnown = false;
    // the check of a track for the listing (decodeFrame): the header of the frame read before in the chain
    uint8_t m_testBefore[4]{};
    bool m_testBeforeKnown = false;
    // and the first header of its data, whose layout the next frame behind damage has (findFrame)
    uint8_t m_testFirst[4]{};
    bool m_testFirstKnown = false;
    // decodeFrame reads the header and does not turn the samples into a WAV (readPacket)
    bool m_lookOnly = false;
    bool m_firstFrameCut = false;  // detectLPCMType: the data were one header and a part of its frame (readPacket)
    int m_damagedSaid = 0;
    // the frame last found whole, by its own header: the bytes of its samples and the bytes of a second of its sound
    int m_m2tsPayload = 0;
    // ** A DISC GETS LPCM IN FRAMES OF 5 MS. ** A transport stream can hold LPCM in frames of another length, as 240
    // samples a frame at 96 or 192 kHz, and they went onto a disc as they were, which is no form a disc has. For a
    // disc they are now laid into frames of 5 ms, each with the header of the source and the size of 5 ms; a time
    // the samples do not go on at (a hole) and a change of layout close the frame being filled with silence, and so
    // does the end of the track. Other outputs keep the frames of the source.
    bool m_reframe = false;            // the track is laid into 5 ms frames
    std::vector<uint8_t> m_rfSamples;  // the samples gathered for the next frame
    uint8_t m_rfHeader[4] = {};        // the header of the source they came with
    double m_rfPts = 0.0;              // the time of their first sample, as a packet has it
    int64_t m_rfPerSecond = 0;         // their bytes in a second
    std::vector<uint8_t> m_rfOut;      // the frame handed on last
    bool m_rfHeld = false;             // m_rfHeldPacket waits to be gathered behind the frame handed on
    std::vector<uint8_t> m_rfHeldData;
    int64_t m_rfHeldPts = 0;
    int reframedPacket(MediaPacket& avPacket, bool fill);
    bool gatherFrame(const MediaPacket& frame);
    int64_t m_m2tsPerSecond = 0;
    LPCMHeaderType m_headerType;
    bool m_useNewStyleAudioPES;
    bool m_testMode;
    bool m_firstFrame;
    // bool m_demuxMode;
    // bool m_waveHeaderParsed;
    uint8_t m_tmpFrameBuffer[17280 + 4];  // max PCM frame size
    int32_t m_frameRest;
    // ** THE PART OF A FRAME IN FRONT OF A LONG PAUSE IS NOT HELD OVER IT. ** PCM of a Matroska or MP4 file is cut
    // into frames of 5 ms, and where the samples in front of a pause end inside a frame, that part waits for the
    // samples behind the pause. Where the track waited for the other streams meanwhile (another track of the file
    // filled the room of the demuxer), the frame went out with its old time after everything written in the wait:
    // one sound packet lay up to minutes behind the pictures of its time, and a player can only drop it. Where the
    // pause the container gives begins inside such a frame, its part in front of the pause (under 5 ms) is left out
    // now, and the sound goes on behind the pause at its own time.
    bool m_waitEnded = false;  // afterWait: the next setBuffer brings the first data behind a wait
    int m_heldOverWait = 0;    // the bytes of a frame held over that wait (readPacket)
    // ** THE PAUSE IS FOUND BY ITS BYTE AS WELL. ** A short pause of the samples is closed, and the clock of the track
    // then runs behind that of the container by its length. A long pause after it began behind the frame held over the
    // wait then, by the time, and that frame was filled with samples from behind the pause, timed the length of the
    // pause early. Where samples are missing the container tells the byte (addTimeJump): the held part is in front of
    // the pause as well where it ends at such a byte and the pause is taken at the next frame.
    // ** THE HOLE IS THAT OF THE PAUSE, AND ONLY THE HOLES AHEAD ARE KEPT. ** A hole of a closed short pause just in
    // front of a long one could end the held part, and the samples between them were timed behind the pause: the
    // hole now counts only where the block behind it is the one behind the gap (its time is the gap's end). The
    // holes behind the place read are dropped at every packet, not only after a wait: a track with many short
    // pauses and no wait kept every one of them, and dropped them one by one from the front of a vector.
    // the bytes samples are missing in front of, and the time of the block there (0: not told)
    std::deque<std::pair<int64_t, int64_t>> m_holes;
    bool m_heldOverSaid = false;
    bool m_needPCMHdr;

    uint16_t m_bitsPerSample;
    // ** SAMPLES A DISC DOES NOT TAKE. ** A WAV of 8 bit, 32 bit or floating point samples: m_srcBits is their size (8,
    // 32, 64) and m_srcFloat says they are floating point, m_bitsPerSample then the size a disc gets (16 or 24). 0: the
    // samples are taken as they are. A demux and a Matroska output keep them; the disc and TS path converts them
    // (convertSamples).
    uint16_t m_srcBits = 0;
    bool m_srcFloat = false;
    std::vector<uint8_t> m_convBuffer;
    int64_t m_convSamples = 0;  // samples of one channel converted so far: the time of a warning
    int64_t m_clipped = 0;      // floating point samples above full scale, clipped
    bool m_lowBitsSaid = false;
    bool m_clipSaid = false;
    bool m_convertSaid = false;
    bool m_firstConverted = false;  // the first file of the join has samples that are converted
    uint64_t m_firstFormat = 0;     // rate, channels, sample size of the first file: the files of a join must have it
    [[nodiscard]] int sourceSampleBytes() const
    {
        return m_srcBits ? m_srcBits / 8 : (m_bitsPerSample == 20 ? 3 : m_bitsPerSample / 8);
    }
    void convertSamples(const uint8_t* start, const uint8_t* end);
    int32_t m_freq;
    uint8_t m_channels;
    bool m_lfeExists;
    // ** WHERE EACH CHANNEL GOES ON A DISC. ** A Blu-ray LPCM track has a fixed set of layouts. m_bdMap gives, for each
    // channel of the layout the WAV becomes, in WAV order, the WAV's own channel, or -1 for a silent one; empty when
    // the WAV is written as it is. m_backCentre: the single surround of the 2/1 and 3/1 layouts. A demux and a Matroska
    // output keep the WAV's own channels; only the disc and transport stream path use these.
    std::vector<int> m_bdMap;
    std::vector<uint8_t> m_bdBuffer;
    bool m_backCentre = false;
    std::string m_bdRefusal;    // discLayoutRefusal
    std::string m_rateRefusal;  // discRateRefusal
    // ** PCM AT ANY SAMPLE RATE, FOR MATROSKA AND A DEMUX. ** The sound is read in pieces of 5 ms, the frame of a
    // disc's LPCM, which 44100 Hz does not fill with whole samples (220.5). So every rate but those of a disc was
    // refused, for every output: a WAV ripped from a CD could not go into a Matroska file. A piece is now the shortest
    // of 5, 10, 20 ms and so on that holds whole samples (10 ms at 44100 Hz), and such a track is taken by a Matroska
    // output and a demux; a disc or a TS, whose LPCM has three rates, refuses it with the reason.
    [[nodiscard]] int piecesPerSecond() const
    {
        for (const int pieces : {200, 100, 50, 40, 25, 20, 10, 8, 5, 4, 2})
            if (m_freq % pieces == 0)
                return pieces;
        return 1;
    }
    std::string m_bdOutput = "a disc or a TS";
    bool m_noMaskSaid = false;  // the warning for a WAV of more than 2 channels without a channel mask was given
    // ** A DEMUX KEEPS THE SPEAKERS OF THE WAV. ** The channel mask of a WAV whose header names one speaker for each
    // channel, 0 for any other. A demux wrote a mask made from the number of channels, and 5.1 with back surrounds came
    // out as 5.1 with side ones.
    uint32_t m_srcMask = 0;
    [[nodiscard]] int bdChannels() const { return m_bdMap.empty() ? m_channels : static_cast<int>(m_bdMap.size()); }
    void planBdLayout(uint32_t mask);
    int64_t m_curChunkLen;
    bool m_openSizeWaveFormat;
    // An RF64 or BW64 file: its sizes are in the ds64 chunk, the data chunk saying 0xFFFFFFFF
    bool m_rf64 = false;
    // ** CODED SOUND IN THE SAMPLES IS SAID, FROM ANY SOURCE. ** IEC 61937 bursts of AC-3 or DTS in 16-bit stereo PCM
    // play as noise. Looked for in the first 64 KB of samples (lookForBursts): found, the listing says so, and the
    // reader of the track warns once.
    bool m_burstsSaid = false;
    bool m_burstsFound = false;
    int64_t m_burstScanLeft = 65536;
    void lookForBursts(const uint8_t* p, const uint8_t* end, bool bigEndian);
    // The data chunk's size was given, so m_curChunkLen reaching 0 is the end of the audio and not
    // "size unknown". m_afterData is set at that end: the bytes that follow are a pad byte, a chunk
    // of tags, another data chunk or another file, and are looked at before any is taken for audio.
    bool m_chunkSizeKnown = false;
    bool m_afterData = false;
    int m_dataPad = 0;       // pad bytes after the data chunk (an odd size in WAV; to 8 bytes in W64)
    int64_t m_skipRest = 0;  // bytes of a chunk after the audio still to step over

    void setDataChunkSize(int64_t size, bool known);
    int stepAfterData(uint8_t* buff, uint8_t* end);
    // A later file of a join whose header comes before the data chunk of the file in front of it has ended
    void findJoinedFileHeader();
    int m_joinPartial = 0;  // the part of a sample in front of that header, stepped over when the chunk ends
    uint8_t* m_lastChannelRemapPos;
    bool m_demuxToW64;

    bool detectLPCMType(uint8_t* buffer, int64_t len);
    int decodeLPCMHeader(const uint8_t* buff);
    int convertLPCMToWAV(uint8_t* start, uint8_t* end);
    int convertWavToPCM(uint8_t* start, uint8_t* end);

    void storeChannelData(const uint8_t* start, const uint8_t* end, int chNum, uint8_t* tmpData, int mch) const;
    void copyChannelData(uint8_t* start, const uint8_t* end, int chFrom, int chTo, int mch) const;
    void restoreChannelData(uint8_t* start, const uint8_t* end, int chNum, const uint8_t* tmpData, int mch) const;
    void removeChannel(uint8_t* start, const uint8_t* end, int cnNum, int mch) const;
    int decodeWaveHeader(uint8_t* buff, uint8_t* end);
    static uint8_t* findSubstr(const char* pattern, uint8_t* buff, const uint8_t* end);
};

#endif
