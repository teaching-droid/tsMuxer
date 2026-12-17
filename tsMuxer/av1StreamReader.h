// Largely rewritten by teaching-droid, 2026 (https://github.com/teaching-droid/tsMuxer).
// Apache License 2.0, see LICENSE and NOTICE.
#ifndef AV1_STREAM_READER_H_
#define AV1_STREAM_READER_H_

#include <vector>

#include "abstractDemuxer.h"
#include "av1.h"
#include "mpegStreamReader.h"

class AV1StreamReader final : public MPEGStreamReader
{
    friend class MatroskaMuxer;

   public:
    AV1StreamReader();
    ~AV1StreamReader() override = default;
    int getTSDescriptor(uint8_t* dstBuff, bool blurayMode, bool hdmvDescriptors) override;
    CheckStreamRez checkStream(uint8_t* buffer, int len);
    // The container declares the track AV1 (TrackInfo::m_av1Declared): its data may begin inside an OBU
    void setDeclaredAv1(const bool declared) { m_declaredAv1 = declared; }
    // A track the container says nothing of (TrackInfo::m_bareTrack), asked for AV1 by the listing: AV1 only in the
    // low overhead format, by a chain of 16 sized OBUs (lowOverheadLead), never by a start code found in it
    void setBareTrack(const bool bare) { m_bareTrack = bare; }
    void applyDiscoveryData(const StreamDiscoveryData& data) override;
    [[nodiscard]] bool needSPSForSplit() const override { return false; }
    void setBuffer(uint8_t* data, uint32_t dataLen, bool lastBlock = false) override;
    // From an IVF file, the bytes read from it, as for VP8 and VP9 (vpxStreamReader.cpp)
    int64_t getProcessedSize() override;
    // A later file of a join: an IVF file begins with its own file header, and a unit the file before ended in is
    // left out
    void onJoinedFileStart() override;
    int prepareDemuxPacket(uint8_t* data, int size, const uint8_t** outData) override;

    // The last sequence header OBU of the stream as a file stores it: with its size field, without emulation
    // prevention. Empty before one was found.
    [[nodiscard]] std::vector<uint8_t> sequenceHeaderObu() const;
    // The PES times around a loss (MPEGStreamReader::addTimeJump), placed by the data handed on: taken where the data
    // is read as it comes (start codes, as a transport stream carries AV1), not where it is converted first
    void addTimeJump(int64_t atByte, int64_t toNs, int64_t atNs, int64_t gapNs) override;

   protected:
    const CodecInfo& getCodecInfo() override;
    int intDecodeNAL(uint8_t* buff) override;

    double getStreamFPS(void* curNalUnit) override;
    [[nodiscard]] unsigned getStreamWidth() const override;
    [[nodiscard]] unsigned getStreamHeight() const override;
    bool getInterlaced() override { return false; }
    bool isIFrame() override { return m_lastIFrame; }

    void updateStreamFps(void* nalUnit, uint8_t* buff, uint8_t* nextNal, int oldSpsLen) override;
    int writeAdditionData(uint8_t* dstBuffer, uint8_t* dstEnd, MediaPacket& avPacket,
                          PriorityDataInfo* priorityData) override;
    void onSplitEvent() override
    {
        m_firstFileFrame = true;
        m_demuxSawTd = false;  // a new part is a new file and starts with a temporal delimiter too
    }

   private:
    void incTimings();
    [[nodiscard]] std::string emptyTrackReason() const override;
    void setHdrWcgIdc();  // m_hdrWcgIdc from m_seqHdr
    uint8_t* writeNalPrefix(uint8_t* curPos) const;
    uint8_t* writeBuffer(MemoryBlock& srcData, uint8_t* dstBuffer, const uint8_t* dstEnd) const;
    // The bytes of a packet of a demux to convert (prepareDemuxPacket): its own, those of the whole OBU it begins where
    // that OBU goes on behind it in the reader's buffer, or 0 for a later piece of such an OBU, written with the first
    int demuxObuLength(uint8_t* data, int size);

    /*
     * An AV1 elementary stream on disk is written in the low overhead bitstream format of the
     * AV1 specification: a bare chain of OBUs, each carrying obu_has_size_field and a leb128
     * length, with NO start codes anywhere. tsMuxeR frames AV1 internally the way it frames
     * H.264 and HEVC instead, a start code before every OBU with the size field cleared and an
     * emulation prevented payload, which is what matroskaParser and movDemuxer already build
     * out of container OBUs. These turn the one into the other as the file is read.
     */
    static bool isLowOverhead(const uint8_t* buf, const uint8_t* end);
    // Of a declared track in the low overhead format that begins inside an OBU (a cut transport stream): the offset
    // of the first byte from which a chain of sized OBUs reads, within the first MAX_DECLARED_LEAD bytes; 0 where the
    // data begins with a start code or an OBU chain already, -1 where none is found
    static int lowOverheadLead(const uint8_t* buf, const uint8_t* end);
    size_t convertPending(bool lastBlock);

    enum class Av1Framing
    {
        UNDECIDED,
        START_CODES,
        LOW_OVERHEAD,
        IVF,     // low overhead temporal units, each behind the 12 byte frame header of an IVF file
        ANNEX_B  // length delimited temporal units (Annex B of the AV1 specification), read as IVF is
    };
    static bool isAnnexB(const uint8_t* buf, const uint8_t* end);
    Av1Framing m_framing;
    bool m_brokenObuWarned;
    std::vector<uint8_t> m_pending;  // source bytes not yet converted, an OBU may span blocks
    std::vector<uint8_t> m_ivfRaw;   // IVF (or Annex B) bytes whose frame is not complete yet
    int m_ivfHeaderLeft = 0;         // bytes of the IVF file header still to skip
    int64_t m_ivfRead = 0;           // the bytes of an IVF file handed over so far
    int64_t m_ivfLeftOut = 0;        // of them, the bytes left out after a damaged frame size
    // the bytes of a low overhead stream left out (a cut's lead, the bytes of a break), counted as read: a damaged
    // stream read to its end is no mux that stopped early (getProcessedSize)
    int64_t m_lowLeftOut = 0;
    bool m_seekChain = false;   // convertPending: the chain broke and was not found again; it is looked for first
    bool m_ivfDamaged = false;  // a frame size no frame can have was met: the rest is left out
    bool m_ivfJoin = false;     // the next block begins a later IVF file of a join, with its file header
    bool m_joinForm = false;    // the next block begins a later file of a join: its form is checked
    int m_joinFile = 1;         // the file of a join being read, from 1
    bool m_ivfTdSeen = false;   // an IVF frame began with a temporal delimiter (takeIvfFrames)
    // Of an IVF frame or Annex B temporal unit not read whole yet, the first in the data: its OBUs read so far, in the
    // low overhead form
    [[nodiscard]] std::vector<uint8_t> heldUnitHead() const;
    std::vector<uint8_t> m_convBuffer;   // front pad plus the converted OBUs handed to the base
    std::vector<uint8_t> m_demuxBuffer;  // the same OBUs turned back into the on disk form
    bool m_demuxSeqHdrPending;           // a sequence header owed to the head of a demuxed part
    std::vector<uint8_t> m_demuxHeld;    // OBUs seen before the first temporal delimiter of a part
    bool m_demuxSawTd;                   // the part has begun, so nothing is held back any more
    // the bytes the later pieces of an OBU written whole with its first piece still bring (demuxObuLength)
    int m_demuxObuLeft = 0;

    Av1SequenceHeader m_seqHdr;
    bool m_seqHdrFound;
    bool m_firstFrame;
    bool m_lastIFrame;
    bool m_firstFileFrame;
    bool m_notAv1 = false;       // checkStream saw data that does not begin as AV1
    bool m_declaredAv1 = false;  // see setDeclaredAv1
    uint32_t m_leadSkip = 0;     // bytes before the first whole OBU of a cut low overhead stream, left out
    // a container track in the low overhead format: its OBUs before its first sequence header are left out
    // (convertPending), and how many were
    bool m_beforeSeq = false;
    int64_t m_leftBeforeSeq = 0;
    int64_t m_unitsBeforeSeq = 0;    // the shown frames among them: the first unit kept comes that many frames later
    std::vector<uint8_t> m_seqLead;  // the delimiter, metadata and padding after the last frame left out, as read
    int64_t m_framesWithoutSeq = 0;  // the frames of a track that ended before any sequence header (emptyTrackReason)
    bool m_bareTrack = false;        // see setBareTrack
    // A stream without temporal delimiters, which a temporal unit must begin with: -1 until its first frame is read,
    // then 1 when no delimiter came before it. Its temporal units are then found by their frames (intDecodeNAL), and
    // each gets a delimiter on output (writeAdditionData, prepareDemuxPacket).
    int m_noTd = -1;
    bool m_tdSeen = false;  // a temporal delimiter was read
    int m_frameNum;
    // the temporal unit being read: where it begins in the data given, and whether it shows a key frame (for
    // lossMove, at incTimings)
    int64_t m_unitByte = -1;
    bool m_unitKey = false;
    struct Jump
    {
        int64_t atByte;
        int64_t toNs;
        int64_t atNs;
    };
    std::vector<Jump> m_marksBeforeFraming;  // PES marks given before the framing was known (addTimeJump)

    MemoryBlock m_seqHdrBuffer;

    // Fields for the AV1 video descriptor (from sequence header or container config)
    uint8_t m_hdrWcgIdc;
};

#endif  // AV1_STREAM_READER_H_
